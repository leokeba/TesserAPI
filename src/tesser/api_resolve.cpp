#include "tesser/detail/api_handler.h"

#include <stdio.h>
#include <stdlib.h>

#include "tesser/detail/fan_out.h"
#include "tesser/detail/forwarded.h"
#include "tesser/envelope.h"
#include "tesser/file.h"
#include "tesser/remote.h"

// A request's walk down the path, and how it fails (detail::Handler).

namespace tesser {
namespace detail {

bool parseIndex(std::string_view s, size_t& out) {
    if (s.empty() || s.size() > 9 || (s.size() > 1 && s[0] == '0')) return false;
    size_t v = 0;
    for (char c : s) {
        if (c < '0' || c > '9') return false;
        v = v * 10 + static_cast<size_t>(c - '0');
    }
    out = v;
    return true;
}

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
// returned, so every view into it is owned here.
struct ParkedRead {
    std::shared_ptr<detail::Forwarded> call;
    std::shared_ptr<std::string> name, below, rest, base, self;
    std::shared_ptr<std::string> keys, exclude, eventHint;
    std::shared_ptr<JsonDocument> body;
    Op op = Op::Get;
    Client client;
    Subscriber* subscriber = nullptr;
    std::shared_ptr<Api::ParkedSubscriber> parked;  // Subscribe: keeps subscriber alive until the answer
    Query query;  // shallow: its views are replaced from the owned strings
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

// The query the parked read carries, with its views over the owned strings.
Query parkedQuery(const ParkedRead& p) {
    Query q = p.query;
    q.keys = *p.keys;
    q.exclude = *p.exclude;
    q.eventHint = *p.eventHint;
    return q;
}

// The first read of a name the gateway hasn't learned: ask the peer for its
// stub of the node once -- it answers from its own tree, so nothing is
// dialled back -- learn the device id, and answer the parked read: served
// from the local tree when the node is this one, relayed as forward() would
// otherwise. True: the reply is parked; the ask's answer completes it.
bool askLoopbackId(Api& api, RemoteNode& remote, const Request& req, std::string_view rest, std::string_view base,
                   Reply& reply, std::string_view name, std::string_view below, std::string_view self) {
    RemoteNode::Route r;
    if (!remote.route(r)) return false;  // forward() answers "no endpoint"
    if (!api.pendingBegin()) return false;  // forward() answers busy
    Reply* parked = reply.detach();
    if (!parked) {
        api.pendingDone();
        return false;  // forward() answers "this transport can't wait"
    }
    ParkedRead p;
    p.call = std::make_shared<detail::Forwarded>(parked, &api, std::string(base));
    p.name = std::make_shared<std::string>(name);
    p.below = std::make_shared<std::string>(below);
    p.rest = std::make_shared<std::string>(rest);
    p.base = std::make_shared<std::string>(base);
    p.self = std::make_shared<std::string>(self);
    p.keys = std::make_shared<std::string>(req.query.keys);
    p.exclude = std::make_shared<std::string>(req.query.exclude);
    p.eventHint = std::make_shared<std::string>(req.query.eventHint);
    p.body = std::make_shared<JsonDocument>();
    if (!req.body.isNull()) p.body->set(req.body);
    p.op = req.op;
    p.client = req.client;
    p.subscriber = req.subscriber;
    p.query = req.query;
    if (p.op == Op::Subscribe && p.subscriber) p.parked = api.parkSubscriber(p.subscriber, p.call);
    auto done = [&api, &remote, p](Status s, JsonVariantConst answer) {
        MutexGuard guard(api.mutex());
        if (p.parked && !api.takeParkedSubscriber(p.parked)) return;  // the client went meanwhile
        bool isSelf = false;
        if (s == Status::Ok) {
            std::string id;
            JsonVariantConst child = answer["children"][p.name->c_str()];
            if (!child.isNull() && child["id"].is<const char*>()) id = child["id"].as<std::string>();
            remote.learnedDeviceId(*p.name, id);
            isSelf = id == *p.self;
        }
        if (isSelf) {
            // The node is this one: serve the read from the local tree.
            Reply* to = p.call->take();
            if (!to) return;  // dropped: the last copy to go answered it
            Request local;
            local.op = p.op;
            local.path = *p.below;
            if (p.op == Op::Subscribe) local.clientPath = *p.base;
            local.query = parkedQuery(p);
            local.body = *p.body;
            local.client = p.client;
            local.subscriber = p.subscriber;
            detail::handleNested(api, local, *to);
            p.call->finish();
            return;
        }
        if (p.op == Op::Subscribe) {
            // Another device under the name, or no answer: subscribe the way
            // remote.subscribe() would, so later changes reach the client too.
            Reply* to = p.call->take();
            if (!to) return;
            Request relay;
            relay.op = p.op;
            relay.path = *p.base;
            relay.query = parkedQuery(p);
            relay.body = *p.body;
            relay.client = p.client;
            relay.subscriber = p.subscriber;
            TransferReply transfer(p.call, to);
            remote.subscribe(api, relay, *p.rest, *p.base, transfer);
            if (!transfer.detached()) p.call->finish();
            return;
        }
        // Another device under the name, or no answer: relay the read as
        // forward() would. The reply is not taken here: relayWith's handlers
        // take it (Forwarded::take() is once), and a relayWith that fails at
        // once answers it through fail().
        Request relay;
        relay.op = p.op;
        relay.path = *p.rest;
        relay.query = parkedQuery(p);
        relay.body = *p.body;
        relay.client = p.client;
        relay.subscriber = p.subscriber;
        remote.relayWith(relay, *p.rest, *p.base, p.call);
    };
    // The ask: the peer's stub of the node -- schema view at depth 1,
    // filtered to the name -- answered from the peer's own tree. It reads no
    // more than the client may (docs/DESIGN.md section 13.1).
    Query q;
    q.view = View::Schema;
    q.depth = 1;
    q.keys = name;
    q.ceiling = req.client.level();
    std::string askPath = remote.remotePathOf("/peers");
    if (!r.endpoint->request(r.peer, Op::Get, askPath, JsonVariantConst(), done, q, remote.timeoutMs(), &remote)) {
        if (p.parked) api.takeParkedSubscriber(p.parked);
        p.call->fail(Status::Busy, Reason::Unreachable, "couldn't send to the remote node");
    }
    return true;
}

// A read of this node itself through a peer, recognised by device id
// (docs/DESIGN.md section 14.1): peers mount a node under its advertised
// name, and the stub the peer shows for it carries the device's id -- when
// that is this node's, the read is served from the local tree instead of
// relayed, which would have the peer dial this node back over the link the
// read came in on. A peer that mounted another device under the name shows
// that device's id, and the read relays as before: the name alone doesn't
// say. True when the read was handled here -- answered, or parked for the
// ask's answer; false when it goes on as before.
bool loopbackByDeviceId(Api& api, RemoteNode& remote, const Request& req, std::string_view rest, std::string_view base,
                        Reply& reply) {
    // Offline: let forward()/subscribe() answer peer_offline at once, as
    // they would without the loopback (a cached id would serve the read
    // locally, and an unknown one would park it for a timeout).
    if (!remote.online()) return false;
    std::string self = api.deviceIdHex();
    if (self.empty()) return false;  // the node doesn't know its device id
    std::string_view name, below;
    if (!splitPeerMount(rest, name, below)) return false;
    std::string id;
    if (remote.knownDeviceId(name, id)) {
        if (id != self) return false;  // another device under this name
        Request local = req;
        local.path = below;
        if (local.op == Op::Subscribe) local.clientPath = base;
        detail::handleNested(api, local, reply);
        return true;
    }
    return askLoopbackId(api, remote, req, rest, base, reply, name, below, self);
}

}  // namespace

void Handler::run() {
    if (req_.query.at && req_.op != Op::Set) return replyError(Status::BadRequest, "at is for set", base_);
    Node* target = resolve();
    if (!target) return;
    if (star_) {
        if (req_.query.at) return replyError(Status::BadRequest, "at doesn't take a '*' path", base_);
        return fanOut(*target);
    }
    if (req_.op != Op::Unsubscribe) {
        Access need = req_.op == Op::Set ? writeNeed_ : readNeed_;
        if (level_ < need || !allowed(*target)) return replyError(Status::Unauthorized, Reason::NotAuthorized, "not authorized", base_);
    }
    // A read of this node itself through a peer, recognised by device id
    // (docs/DESIGN.md section 14.1): the peer's stub of the node shows the
    // device's id, and when it is this node's, the read is served from the
    // local tree instead of relayed -- relaying it would have the peer dial
    // this node back over the link the read came in on. After the access
    // check above: an unauthorized client is refused before the gateway asks
    // the peer anything, and a read of another device under the name relays
    // only for a client the gateway takes.
    if (target->type() == NodeType::Remote && !remoteRest_.empty() &&
        (req_.op == Op::Get || (req_.op == Op::Subscribe && req_.subscriber)) &&
        loopbackByDeviceId(api_, static_cast<RemoteNode&>(*target), req_, remoteRest_, base_, reply_))
        return;
    if (target->type() == NodeType::Remote) {
        auto& remote = static_cast<RemoteNode&>(*target);
        bool itself = remoteRest_.empty();
        if (req_.op == Op::Get || req_.op == Op::Set) return forward(remote);  // Query::at goes along
        // A mirrored remote node itself is subscribed to locally, like a
        // value, by clients the copy is for; anything else is forwarded.
        // Unsubscribing is local.
        bool local = itself && remote.mirrored() && level_ >= remote.mirrorLevel();
        if (req_.op == Op::Subscribe && !local) {
            return remote.subscribe(api_, req_, remoteRest_, base_, reply_);
        }
    }
    switch (req_.op) {
        case Op::Get: get(*target); break;
        case Op::Set: req_.query.at ? timedSet(*target) : set(*target); break;
        case Op::Subscribe: subscribe(*target); break;
        case Op::Unsubscribe: unsubscribe(); break;
    }
}

// The file node a transfer targets (FileTransfer), or null with the error
// written; `notFile` (no error) when the path resolves to something else.
// The elements on the path move to `elements`, which the node lives in.
// Below a remote node, `remote` (if given) is set instead, with nothing
// written: the transfer is relayed.
FileNode* Handler::file(bool& notFile, std::vector<std::unique_ptr<Node>>& elements, Api::RemoteTarget* remote) {
    Node* target = resolve();
    elements = std::move(temps_);
    if (!target) return nullptr;
    if (star_) {
        replyError(Status::BadRequest, "'*' doesn't apply to files", base_);
        return nullptr;
    }
    bool relayed = remote && target->type() == NodeType::Remote && !remoteRest_.empty();
    if (target->type() != NodeType::File && !relayed) {
        notFile = true;
        return nullptr;
    }
    Access need = req_.op == Op::Set ? writeNeed_ : readNeed_;
    if (level_ < need || !allowed(*target)) {
        replyError(Status::Unauthorized, Reason::NotAuthorized, "not authorized", base_);
        return nullptr;
    }
    if (relayed) {
        remote->node = static_cast<RemoteNode*>(target);
        remote->rest.assign(remoteRest_.data(), remoteRest_.size());
        remote->base.assign(base_.data(), base_.size());
        remote->level = level_;
        return nullptr;
    }
    return static_cast<FileNode*>(target);
}

std::string Handler::trailPath() const {
    std::string p(base_.data(), base_.size());
    for (int i = 0; i < trailLen_; i++) {
        p += '/';
        if (indexMask_ & (uint32_t(1) << i)) {
            char buf[8];
            snprintf(buf, sizeof(buf), "%u", unsigned(indexes_[i]));
            p += buf;
        } else {
            p.append(trail_[i].data(), trail_[i].size());
        }
    }
    if (p.empty()) p = "/";
    return p;
}

bool Handler::push(std::string_view name) {
    if (trailLen_ >= kMaxTrail) return false;
    indexMask_ &= ~(uint32_t(1) << trailLen_);
    trail_[trailLen_++] = name;
    return true;
}

// A list index in the trail: stored as a number, formatted on error only.
bool Handler::pushIndex(size_t i) {
    if (trailLen_ >= kMaxTrail) return false;
    indexMask_ |= uint32_t(1) << trailLen_;
    indexes_[trailLen_++] = static_cast<uint16_t>(i);
    return true;
}

// Records the first error; the reply is written once the walk unwinds.
bool Handler::error(Status s, const char* message, Reason reason) {
    if (!failed_) {
        failed_ = true;
        errStatus_ = s;
        errReason_ = reason;
        errMessage_ = message;
        errPath_ = trailPath();
    }
    return false;
}

Node* Handler::resolve() {
    std::string_view path = req_.path;
    require(api_);
    if (path.empty() || path == "/") return &api_;
    if (path.front() != '/') {
        replyError(Status::BadRequest, "path must start with '/'", path);
        return nullptr;
    }
    Node* node = &api_;
    size_t pos = 1;
    std::string_view p = base_;
    while (pos < p.size()) {
        if (node->type() == NodeType::Remote) {
            remoteRest_ = p.substr(pos - 1);  // forwarded as is
            break;
        }
        size_t slash = p.find('/', pos);
        if (slash == std::string_view::npos) slash = p.size();
        std::string_view seg = p.substr(pos, slash - pos);
        if (seg.empty()) {
            replyError(Status::BadRequest, "empty path segment", p);
            return nullptr;
        }
        if (seg == "*") {
            if (req_.op != Op::Set) {
                replyError(Status::BadRequest, "only set takes '*'", p);
                return nullptr;
            }
            star_ = pos;  // fanOut() expands it
            return node;
        }
        Node* next = nullptr;
        if (node->type() == NodeType::Object) {
            next = static_cast<Object*>(node)->child(seg);
        } else if (node->type() == NodeType::List) {
            auto* list = static_cast<ListNode*>(node);
            size_t index = list->size();
            if (list->keyField()) {
                index = list->find(seg);
            } else if (!parseIndex(seg, index)) {
                index = list->size();
            }
            if (index < list->size()) {
                std::unique_ptr<Object> element = list->element(index);
                if (list->keyField()) keyRefs_.push_back({element->child(list->keyField()), list, index});
                temps_.push_back(std::move(element));
                containers_.push_back(list);
                next = temps_.back().get();
            }
        } else if (node->type() == NodeType::Array) {
            auto* array = static_cast<ArrayNode*>(node);
            size_t index;
            if (parseIndex(seg, index) && index < array->size()) {
                temps_.push_back(array->element(index));
                containers_.push_back(array);
                next = temps_.back().get();
            }
        }
        if (!next) {
            replyError(Status::NotFound, "no such node", p.substr(0, slash));
            return nullptr;
        }
        require(*next);
        node = next;
        pos = slash + 1;
    }
    return node;
}
void Handler::forward(RemoteNode& remote) { remote.forward(api_, req_, remoteRest_, base_, reply_); }

}  // namespace detail
}  // namespace tesser
