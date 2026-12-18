#include <memory>
#include <string>

#include "tesser/api.h"
#include "tesser/datagram.h"
#include "tesser/detail/fan_out.h"
#include "tesser/detail/forwarded.h"
#include "tesser/remote.h"

// A read of the gateway itself through a peer (docs/DESIGN.md section 14.1).
// Its own file, reached only through RemoteNode's vtable like forward(): an
// application without remote nodes links none of it.

namespace tesser {

namespace {

// Splits a rest below a peer of "/peers/<name>/..." -- the peer's peers --
// into the name it mounted the node under and the path below it. Peers name
// mounts with nodeName()-sanitized names, which hold no '/', so a segment
// ends at the next '/'. False for any other rest.
bool splitPeerMount(std::string_view rest, std::string_view& name, std::string_view& below) {
    static constexpr std::string_view kPeers = "/peers/";
    if (rest.compare(0, kPeers.size(), kPeers) != 0) return false;
    size_t slash = rest.find('/', kPeers.size());
    if (slash == std::string_view::npos) {
        name = rest.substr(kPeers.size());
        below = "/";
    } else {
        name = rest.substr(kPeers.size(), slash - kPeers.size());
        below = rest.substr(slash);
    }
    return !name.empty();
}

// What the ask's answer needs of the request it parks: the answer arrives
// from the endpoint's task, after the request that carries these has
// returned, so every view into it is owned here (one allocation, shared by
// the answer's handler).
struct ParkedRead {
    std::shared_ptr<detail::Forwarded> call;
    std::string name, below, rest, base, self;
    std::string keys, exclude, eventHint;
    JsonDocument body;
    Op op = Op::Get;
    Client client;
    Subscriber* subscriber = nullptr;
    std::shared_ptr<Api::ParkedSubscriber> parked;  // Subscribe: keeps subscriber alive until the answer
    Query query;  // shallow: its views are replaced from the owned strings

    // The parked request again, at `path`, its views over the owned strings.
    Request request(std::string_view path) const {
        Request r;
        r.op = op;
        r.path = path;
        r.query = query;
        r.query.keys = keys;
        r.query.exclude = exclude;
        r.query.eventHint = eventHint;
        r.body = body;
        r.client = client;
        r.subscriber = subscriber;
        return r;
    }
};

// The reply a parked Subscribe hands to RemoteNode::subscribe() once the ask
// says the node is another device (or the ask failed): answers go to the
// parked call's reply, and its release() finishes the parked call (the reply
// and the ask's pending slot). UpstreamCache detaches it when the snapshot
// has to wait for the upstream subscription.
class TransferReply : public Reply {
public:
    TransferReply(std::shared_ptr<detail::Forwarded> call, Reply* inner)
        : call_(std::move(call)), inner_(inner) {}
    Sink& begin(Status s) override { return inner_->begin(s); }
    void end() override { inner_->end(); }
    bool endOwned(OwnedBody& body) override { return inner_->endOwned(body); }
    bool rollback() override { return inner_->rollback(); }
    Reply* detach() override {
        if (detached_) return nullptr;
        detached_ = true;
        return new TransferReply(call_, inner_, true);
    }
    void release() override {
        call_->finish();
        delete this;
    }
    bool outOfMemory() const override { return inner_->outOfMemory(); }
    size_t limit() const override { return inner_->limit(); }
    bool wantsDrain() const override { return inner_->wantsDrain(); }
    void drain() override { inner_->drain(); }
    bool detached() const { return detached_; }

private:
    TransferReply(std::shared_ptr<detail::Forwarded> call, Reply* inner, bool detached)
        : call_(std::move(call)), inner_(inner), detached_(detached) {}
    std::shared_ptr<detail::Forwarded> call_;
    Reply* inner_;
    bool detached_ = false;
};

// The ask's answer: serve the parked read from the local tree when the
// peer's stub shows this node's device id, relay it as forward() would
// otherwise. Under the API lock.
void answerParked(Api& api, RemoteNode& remote, const ParkedRead& p, Status s, JsonVariantConst answer) {
    if (p.parked && !api.takeParkedSubscriber(p.parked)) return;  // the client went meanwhile
    bool isSelf = false;
    if (s == Status::Ok) {
        std::string id;
        JsonVariantConst child = answer["children"][p.name.c_str()];
        if (!child.isNull() && child["id"].is<const char*>()) id = child["id"].as<std::string>();
        remote.learnedDeviceId(p.name, id);
        isSelf = id == p.self;
    }
    if (isSelf) {
        // The node is this one: serve the read from the local tree.
        Reply* to = p.call->take();
        if (!to) return;  // dropped: the last copy to go answered it
        Request local = p.request(p.below);
        if (p.op == Op::Subscribe) local.clientPath = p.base;
        detail::handleNested(api, local, *to);
        p.call->finish();
        return;
    }
    if (p.op == Op::Subscribe) {
        // Another device under the name, or no answer: subscribe the way
        // remote.subscribe() would, so later changes reach the client too.
        Reply* to = p.call->take();
        if (!to) return;
        TransferReply transfer(p.call, to);
        remote.subscribe(api, p.request(p.base), p.rest, p.base, transfer);
        if (!transfer.detached()) p.call->finish();
        return;
    }
    // Another device under the name, or no answer: relay the read as
    // forward() would. The reply is not taken here: relayWith's handlers
    // take it (Forwarded::take() is once), and a relayWith that fails at
    // once answers it through fail().
    remote.relayWith(p.request(p.rest), p.rest, p.base, p.call);
}

}  // namespace

// The first read of a name the gateway hasn't learned: ask the peer for its
// stub of the node once -- it answers from its own tree, so nothing is
// dialled back -- learn the device id, and answer the parked read: served
// from the local tree when the node is this one, relayed as forward() would
// otherwise. True: the reply is parked; the ask's answer completes it.
bool RemoteNode::loopback(Api& api, const Request& req, std::string_view rest, std::string_view base, Reply& reply) {
    // Offline: let forward()/subscribe() answer peer_offline at once, as
    // they would without the loopback (a cached id would serve the read
    // locally, and an unknown one would park it for a timeout).
    if (!online()) return false;
    std::string self = api.deviceIdHex();
    if (self.empty()) return false;  // the node doesn't know its device id
    std::string_view name, below;
    if (!splitPeerMount(rest, name, below)) return false;
    std::string id;
    if (knownDeviceId(name, id)) {
        if (id != self) return false;  // another device under this name
        Request local = req;
        local.path = below;
        if (local.op == Op::Subscribe) local.clientPath = base;
        detail::handleNested(api, local, reply);
        return true;
    }

    Route r;
    if (!route(r)) return false;  // forward() answers "no endpoint"
    if (!api.pendingBegin()) return false;  // forward() answers busy
    Reply* parked = reply.detach();
    if (!parked) {
        api.pendingDone();
        return false;  // forward() answers "this transport can't wait"
    }
    auto p = std::make_shared<ParkedRead>();
    p->call = std::make_shared<detail::Forwarded>(parked, &api, std::string(base));
    p->name = name;
    p->below = below;
    p->rest = rest;
    p->base = base;
    p->self = std::move(self);
    p->keys = req.query.keys;
    p->exclude = req.query.exclude;
    p->eventHint = req.query.eventHint;
    if (!req.body.isNull()) p->body.set(req.body);
    p->op = req.op;
    p->client = req.client;
    p->subscriber = req.subscriber;
    p->query = req.query;
    if (p->op == Op::Subscribe && p->subscriber) p->parked = api.parkSubscriber(p->subscriber, p->call);
    RemoteNode& remote = *this;
    auto done = [&api, &remote, p](Status s, JsonVariantConst answer) {
        MutexGuard guard(api.mutex());
        answerParked(api, remote, *p, s, answer);
    };
    // The ask: the peer's stub of the node -- schema view at depth 1,
    // filtered to the name -- answered from the peer's own tree. It reads no
    // more than the client may (docs/DESIGN.md section 13.1).
    Query q;
    q.view = View::Schema;
    q.depth = 1;
    q.keys = name;
    q.ceiling = req.client.level();
    std::string askPath = remotePathOf("/peers");
    if (!r.endpoint->request(r.peer, Op::Get, askPath, JsonVariantConst(), done, q, timeoutMs(), this)) {
        if (p->parked) api.takeParkedSubscriber(p->parked);
        p->call->fail(Status::Busy, Reason::Unreachable, "couldn't send to the remote node");
    }
    return true;
}

}  // namespace tesser
