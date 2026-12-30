#include "tesser/remote.h"

#include <algorithm>
#include <stdio.h>

#include "tesser/api.h"
#include "tesser/budget.h"
#include "tesser/call.h"
#include "tesser/detail/forwarded.h"
#include "tesser/detail/remote_json.h"
#include "tesser/envelope.h"
#include "tesser/file.h"

namespace tesser {

namespace detail {

void mergeJson(JsonVariant dst, JsonVariantConst patch) {
    if (patch.is<JsonObjectConst>() && dst.is<JsonObject>()) {
        for (JsonPairConst kv : patch.as<JsonObjectConst>()) {
            JsonVariant child = dst[kv.key().c_str()];
            if (kv.value().is<JsonObjectConst>() && child.is<JsonObject>()) {
                mergeJson(child, kv.value());
            } else {
                dst[kv.key().c_str()].set(kv.value());
            }
        }
        return;
    }
    dst.set(patch);
}

void writeMapped(Reply& reply, Status s, JsonVariantConst body, const std::string& localBase,
                 const std::string& remoteBase) {
    std::string_view localPath = localBase.empty() ? std::string_view("/") : std::string_view(localBase);
    // A node that predates ceilings refuses an op like "get@user"
    // (docs/DESIGN.md section 13.1): this client may not reach it.
    std::string_view message(body["message"] | "");
    if (s == Status::BadRequest && message.compare(0, 11, "op must be ") == 0) {
        return writeError(reply, Status::Unauthorized, Reason::CeilingUnsupported, localPath,
                          "the remote node can't limit a client's access: only admins reach it through a gateway");
    }
    JsonWriter w(reply.begin(s));
    if (s != Status::Ok && body.isNull()) {
        w.beginObject();
        w.key("error");
        w.string(toString(s));
        if (s == Status::Timeout || s == Status::Busy) {
            w.key("reason");
            w.string(toString(s == Status::Timeout ? Reason::NoAnswer : Reason::Unreachable));
        }
        w.key("path");
        w.string(localPath);
        w.key("message");
        w.string(s == Status::Timeout ? "remote node didn't answer" : "couldn't reach the remote node");
        w.endObject();
    } else if (s != Status::Ok && body.is<JsonObjectConst>()) {
        w.beginObject();
        for (JsonPairConst kv : body.as<JsonObjectConst>()) {
            w.key(std::string_view(kv.key().c_str(), kv.key().size()));
            if (kv.key() == "path" && kv.value().is<const char*>()) {
                std::string_view p(kv.value().as<const char*>());
                if (p.compare(0, remoteBase.size(), remoteBase) == 0) p.remove_prefix(remoteBase.size());
                if (p == "/") p = std::string_view();
                std::string local = localBase + std::string(p);
                w.string(local.empty() ? std::string_view("/") : std::string_view(local));
            } else {
                w.variant(kv.value());
            }
        }
        w.endObject();
    } else {
        w.variant(body);
    }
    detail::finishBody(reply, w, localPath);
}

}  // namespace detail

namespace {

Mutex& sharedMutex() { return detail::remoteSharedMutex(); }
RemoteNode::StateHandler& sharedStateHandler() {
    static RemoteNode::StateHandler fn;
    return fn;
}
RemoteNode::AccessHandler& sharedAccessHandler() {
    static RemoteNode::AccessHandler fn;
    return fn;
}

}  // namespace

RemoteNode::RemoteNode(const char* name, DatagramEndpoint& endpoint, const PeerAddress& peer, std::string remotePath)
    : Annotated(name, NodeType::Remote), remotePath_(std::move(remotePath)) {
    if (remotePath_.empty() || remotePath_.front() != '/') remotePath_.insert(0, "/");
    while (remotePath_.size() > 1 && remotePath_.back() == '/') remotePath_.pop_back();
    addRoute(endpoint, peer);
}

RemoteNode::RemoteNode(std::string name, DatagramEndpoint& endpoint, const PeerAddress& peer, std::string remotePath)
    : RemoteNode(static_cast<const char*>(nullptr), endpoint, peer, std::move(remotePath)) {
    ownedName_ = std::move(name);
    name_ = ownedName_.c_str();
    flags_ &= static_cast<uint8_t>(~kTemporary);  // named after all
}

void RemoteNode::rename(std::string name) {
    ownedName_ = std::move(name);
    name_ = ownedName_.c_str();
    touch();
}

RemoteNode::~RemoteNode() {
    for (DatagramEndpoint* e : routes_.endpoints()) {
        e->removeRemote(this);
        e->cancelCalls(this);
    }
    delete upstreamIf();
    delete setsIf();
}

detail::UpstreamCache& RemoteNode::upstream() {
    detail::UpstreamCache* p = upstreamIf();
    if (!p) {
        auto* made = new detail::UpstreamCache();
        if (upstream_.compare_exchange_strong(p, made, std::memory_order_acq_rel)) {
            p = made;
        } else {
            delete made;  // another task's came first: `p` is it
        }
    }
    return *p;
}

detail::SetStream& RemoteNode::sets() {
    detail::SetStream* p = setsIf();
    if (!p) {
        auto* made = new detail::SetStream(leaf_);
        if (stream_.compare_exchange_strong(p, made, std::memory_order_acq_rel)) {
            p = made;
        } else {
            delete made;
        }
    }
    return *p;
}

// ---- routes -----------------------------------------------------------------

uint32_t RemoteNode::lastHeardMs() const { return routes_.lastHeardMs(); }

bool RemoteNode::onlyThrough(const DatagramEndpoint* endpoint) const { return routes_.onlyThrough(endpoint); }

size_t RemoteNode::routeCount(const DatagramEndpoint* endpoint) const { return routes_.count(endpoint); }

bool RemoteNode::replaceOfflineRoute(DatagramEndpoint& endpoint, const PeerAddress& peer) {
    if (!routes_.replaceOffline(endpoint, peer, endpoint.interfaceOf(peer))) return false;
    endpoint.routeAdded(this, peer);
    std::string token = this->token();
    if (!token.empty()) endpoint.setPeerToken(peer, token);
    routes_.announce();
    return true;
}

void RemoteNode::addRoute(DatagramEndpoint& endpoint, const PeerAddress& peer) {
    addRoute(endpoint, peer, false);
}

void RemoteNode::addRoute(DatagramEndpoint& endpoint, const PeerAddress& peer, bool advertised) {
    bool registered = false;
    if (!routes_.add(endpoint, peer, endpoint.interfaceOf(peer), registered, advertised)) return;
    if (!registered) endpoint.addRemote(this);
    endpoint.routeAdded(this, peer);
    std::string token = this->token();
    if (!token.empty()) endpoint.setPeerToken(peer, token);
    routes_.announce();  // mounted, or a route added: tick() tells onStateChange()
    endpoint.wake();
}

void RemoteNode::markRouteAdvertised(const DatagramEndpoint* endpoint, const PeerAddress& peer) {
    routes_.markAdvertised(endpoint, peer);
}

void RemoteNode::setToken(std::string_view token) {
    for (const Route& r : routes_.setToken(token)) r.endpoint->setPeerToken(r.peer, token);
}

std::string RemoteNode::token() const { return routes_.token(); }

Access RemoteNode::access() const {
    Route r;
    return route(r) ? r.endpoint->grantedAccess(r.peer) : Access::Public;
}

Api* RemoteNode::api() const { return api_.load(); }

// ---- RemoteNode ----------------------------------------------------------------

void RemoteNode::onAccess(AccessHandler fn) {
    MutexGuard guard(sharedMutex());
    sharedAccessHandler() = std::move(fn);
}

void RemoteNode::tokenAnswered(Status status, Access level) {
    AccessHandler fn;
    {
        MutexGuard guard(sharedMutex());
        fn = sharedAccessHandler();
    }
    if (fn) fn(*this, status, level);
    if (Api* api = api_.load()) api->remoteHooks().accessAnswered(*this, status, level);
}

bool RemoteNode::hasRoute(const DatagramEndpoint* endpoint, const PeerAddress& peer) const {
    return routes_.has(endpoint, peer);
}

bool RemoteNode::routeUp(const DatagramEndpoint* endpoint, const PeerAddress& peer) const {
    return routes_.up(endpoint, peer);
}

std::vector<RemoteNode::Route> RemoteNode::routes() const { return routes_.list(api_.load()); }

bool RemoteNode::route(Route& out) const { return routes_.active(out, api_.load()); }

DatagramEndpoint* RemoteNode::endpoint() const {
    Route r;
    return route(r) ? r.endpoint : nullptr;
}

PeerAddress RemoteNode::peer() const {
    Route r;
    return route(r) ? r.peer : PeerAddress();
}

RemoteNode& RemoteNode::routeOrder(std::vector<RouteKind> order) {
    routes_.setOrder(std::move(order));
    return *this;
}

std::vector<RouteKind> RemoteNode::routeOrder() const { return routes_.order(); }

void RemoteNode::setDefaultRouteOrder(std::vector<RouteKind> order) {
    detail::RouteTable::setDefaultOrder(std::move(order));
}

std::vector<RouteKind> RemoteNode::defaultRouteOrder() { return detail::RouteTable::defaultOrder(); }

void RemoteNode::onStateChange(StateHandler fn) {
    MutexGuard guard(sharedMutex());
    sharedStateHandler() = std::move(fn);
}

RemoteNode* RemoteNode::byDevice(const Object& parent, const PeerAddress& device) {
    if (!device.length) return nullptr;
    for (const Node* c = parent.first(); c; c = c->next()) {
        if (c->type() != NodeType::Remote) continue;
        auto* r = const_cast<RemoteNode*>(static_cast<const RemoteNode*>(c));
        if (r->device() == device) return r;
    }
    return nullptr;
}

PeerAddress RemoteNode::device() const { return routes_.device(); }

void RemoteNode::setDevice(const PeerAddress& device) {
    if (routes_.setDevice(device)) changed();  // shown in the schema
}

// The node's online state is shown in the schema, but not part of its hash
// (docs/DESIGN.md section 7): subscribers of the parent hear about it as a
// change.
void RemoteNode::setOnline(bool online) {
    if (routes_.setAll(online)) changed();
}

void RemoteNode::setRouteOnline(const DatagramEndpoint* endpoint, const PeerAddress& peer, bool online,
                                uint32_t nowMs) {
    // Back online: the interface may have changed (addresses come and go).
    bool back = online && routes_.down(endpoint, peer);
    NetInterface iface = back ? endpoint->interfaceOf(peer) : NetInterface::Any;
    bool flipped = online ? back : routes_.up(endpoint, peer);
    if (routes_.setOnline(endpoint, peer, online, nowMs, back, iface)) changed();
    // The route in use may move to another endpoint, whose tick does the rest.
    if (flipped) wakeEndpoints(endpoint);
}

void RemoteNode::peerForgotten(const DatagramEndpoint& endpoint, const PeerAddress& peer) {
    detail::UpstreamCache* u = upstreamIf();
    if (u && hasRoute(&endpoint, peer)) u->forgotten(endpoint, peer);
}

void RemoteNode::wakeEndpoints(const DatagramEndpoint* except) const {
    for (DatagramEndpoint* e : routes_.endpoints()) {
        if (e != except) e->wake();
    }
}

void RemoteNode::routeRoundTrip(const DatagramEndpoint* endpoint, const PeerAddress& peer, uint32_t rttMs) {
    routes_.roundTrip(endpoint, peer, rttMs);
}

void RemoteNode::setProtocol(uint8_t version) {
    if (version && protocol_.exchange(version) != version) changed();
}

bool RemoteNode::knownFile(std::string_view remotePath, bool& isFile) const {
    uint32_t hash = advertisedSchema_.load();
    if (!hash) return false;
    MutexGuard guard(leaf_);
    for (const KnownPath& k : knownPaths_) {
        if (k.schemaHash == hash && k.path == remotePath) {
            isFile = k.file;
            return true;
        }
    }
    return false;
}

void RemoteNode::learnedFile(std::string_view remotePath, bool isFile) {
    uint32_t hash = advertisedSchema_.load();
    if (!hash) return;  // nothing would tell it went stale
    MutexGuard guard(leaf_);
    for (KnownPath& k : knownPaths_) {
        if (k.path == remotePath) {
            k.schemaHash = hash;
            k.file = isFile;
            return;
        }
    }
    if (knownPaths_.size() >= kKnownPaths) knownPaths_.erase(knownPaths_.begin());
    knownPaths_.push_back(KnownPath{std::string(remotePath), hash, isFile});
}

bool RemoteNode::knownDeviceId(std::string_view name, std::string& id) const {
    uint32_t hash = advertisedSchema_.load();
    if (!hash) return false;
    MutexGuard guard(leaf_);
    for (const KnownId& k : knownIds_) {
        if (k.schemaHash == hash && k.name == name) {
            id = k.deviceId;
            return true;
        }
    }
    return false;
}

void RemoteNode::learnedDeviceId(std::string_view name, std::string_view id) {
    uint32_t hash = advertisedSchema_.load();
    if (!hash) return;  // nothing would tell it went stale
    MutexGuard guard(leaf_);
    for (KnownId& k : knownIds_) {
        if (k.name == name) {
            k.schemaHash = hash;
            k.deviceId = id;
            return;
        }
    }
    if (knownIds_.size() >= kKnownPaths) knownIds_.erase(knownIds_.begin());
    knownIds_.push_back(KnownId{std::string(name), hash, std::string(id)});
}

void RemoteNode::setAdvertisedSchema(uint32_t hash) {
    if (advertisedSchema_.exchange(hash) != hash) changed();
}

std::string RemoteNode::group() const {
    MutexGuard guard(leaf_);
    return group_;
}

void RemoteNode::setGroup(std::string_view group) {
    {
        MutexGuard guard(leaf_);
        if (group_ == group) return;
        group_.assign(group.data(), group.size());
    }
    changed();
}

void RemoteNode::detach(const DatagramEndpoint* endpoint) {
    if (routes_.detach(endpoint)) changed();
}

RemoteNode& RemoteNode::mirror(uint32_t intervalMs, uint32_t refreshMs, Access level) {
    upstream().mirror(intervalMs, refreshMs, level);
    touch();
    wakeEndpoints();
    return *this;
}
bool RemoteNode::hasCopy() const { return upstreamIf() && upstreamIf()->hasCopy(); }
bool RemoteNode::localCopyAt(Access level) const { return mirrored() && level >= mirrorLevel(); }
size_t RemoteNode::upstreamCount() const { return upstreamIf() ? upstreamIf()->count() : 0; }
void RemoteNode::writeCopy(JsonWriter& w, int depth) const {
    if (detail::UpstreamCache* u = upstreamIf()) {
        u->writeCopy(w, depth);
    } else {
        w.null();
    }
}
void RemoteNode::writeValue(JsonWriter& w, int depth, Access access) const {
    // The copy holds what a client at the mirror's level reads: nothing for
    // one below it (docs/DESIGN.md section 14).
    if (access < mirrorLevel()) {
        w.null();
    } else {
        writeCopy(w, depth);
    }
}
void RemoteNode::writeSchemaInfo(JsonWriter& w, bool hashing) const {
    w.string("remote");
    if (mirrored()) {
        w.key("mirror");
        w.boolean(true);
    }
    if (!online() && !hashing) {
        w.key("online");
        w.boolean(false);
    }
    // The device and the transport in use (docs/DESIGN.md section 14.3):
    // state, not part of the hash.
    Route active;
    if (!hashing && routes().size() > 1 && route(active)) {
        w.key("route");
        w.string(active.name());
    }
    if (uint32_t hash = hashing ? 0 : advertisedSchema()) {
        char hex[9];
        snprintf(hex, sizeof(hex), "%08lx", static_cast<unsigned long>(hash));
        w.key("schema");
        w.string(hex);
    }
    PeerAddress addr = hashing ? PeerAddress() : device();
    if (addr.length == 6) {
        char hex[13];
        snprintf(hex, sizeof(hex), "%02x%02x%02x%02x%02x%02x", addr.bytes[0], addr.bytes[1], addr.bytes[2],
                 addr.bytes[3], addr.bytes[4], addr.bytes[5]);
        w.key("id");
        w.string(hex);
    }
    if (uint8_t v = hashing ? 0 : protocol()) {  // docs/DESIGN.md section 10.1.2
        w.key("protocol");
        w.integer(v);
    }
    if (!hashing) {  // docs/DESIGN.md section 14.1
        std::string groupName = group();
        if (!groupName.empty()) {
            w.key("group");
            w.string(groupName);
        }
    }
}
std::string RemoteNode::remotePathOf(std::string_view rest) const {
    std::string p = remotePath_ == "/" ? std::string() : remotePath_;
    p.append(rest.data(), rest.size());
    if (p.empty()) p = "/";
    return p;
}

std::vector<std::shared_ptr<FileRelay>> RemoteNode::relayTransfers() const {
    std::vector<std::shared_ptr<FileRelay>> live;
    MutexGuard guard(leaf_);
    relayTransfers_.erase(std::remove_if(relayTransfers_.begin(), relayTransfers_.end(),
                                         [&live](const std::weak_ptr<FileRelay>& weak) {
                                             auto relay = weak.lock();
                                             if (!relay) return true;
                                             live.push_back(std::move(relay));
                                             return false;
                                         }),
                          relayTransfers_.end());
    return live;
}

void RemoteNode::tick(const DatagramEndpoint& by, uint32_t nowMs) {
    // Its Api, for its hooks and route order: found once, walking the
    // trees, at most once a second while it isn't in one.
    if (!api_.load() && (!apiLookupMs_ || nowMs - apiLookupMs_ >= 1000)) {
        apiLookupMs_ = nowMs ? nowMs : 1;
        std::string path;
        localPath(path);
    }
    // A transfer stays on the route it started on, which needn't be the one
    // in use: a chunk waiting for its route is looked at by every endpoint.
    for (auto& relay : relayTransfers()) relay->tick(nowMs);
    // Every endpoint of the node ticks it; the one in use does the work.
    Route cur;
    if (!route(cur) || cur.endpoint != &by) return;
    detail::RouteTable::Observed seen = routes_.observe(cur, online());
    if (seen.switched) {
        changed();  // the schema shows the route
        if (detail::UpstreamCache* u = upstreamIf()) u->rerouted(*this, seen.from, nowMs);
    }
    if (seen.stateChanged) {
        StateHandler fn;
        {
            MutexGuard guard(sharedMutex());
            fn = sharedStateHandler();
        }
        if (fn) fn(*this);
        if (Api* api = api_.load()) api->remoteHooks().stateChanged(*this);
    }

    // Offline routes: does the device answer? Any reply puts the route back.
    // The probe goes out once, unacknowledged (Delivery::Probe): a route's
    // offline state — not the link's failed count — shows the peer is gone
    // (the 2026-12-10 HIL run: probes of a restarting peer tripped
    // e2e_udp's nothing_failed while every check of the suite passed).
    routes_.inheritProbe(api_.load());
    routes_.expire(nowMs);
    for (const Route& r : routes_.dueProbes(nowMs)) {
        Query q;
        q.depth = 0;
        r.endpoint->request(r.peer, Op::Get, remotePath_, std::string_view(), [](Status, JsonVariantConst) {}, q,
                            timeoutMs_, this, Delivery::Probe);
    }

    detail::UpstreamCache* u = upstreamIf();
    if (u) u->renew(*this, nowMs);
    // Streamed sets that couldn't be sent (no call slot, a busy peer).
    pump();
    if (u) u->refreshMirror(*this, cur, nowMs);
}

void RemoteNode::nextTick(const DatagramEndpoint& by, Deadline& d) const {
    if (!api_.load()) {
        uint32_t looked = apiLookupMs_.load();
        d.at(looked ? looked + 1000 : d.now());
    }
    for (auto& relay : relayTransfers()) relay->nextTick(d);
    Route cur;
    if (!route(cur) || cur.endpoint != &by) return;
    if (routes_.unobserved(cur, online())) d.in(0);
    routes_.nextProbe(d);
    if (detail::UpstreamCache* u = upstreamIf()) u->nextTick(d, online());
    detail::SetStream* stream = setsIf();
    if (stream && stream->waiting()) d.in(DatagramEndpoint::kRetryMs);
}

bool RemoteNode::localPath(std::string& out) {
    out.clear();
    Api* api = api_.load();
    if (!api) {
        // Found without a lock (Api::owner() walks trees only appended to),
        // into a local: localPath_ is written and read under the API lock.
        std::string path;
        api = Api::owner(*this, path);
        if (!api) return false;
        MutexGuard guard(api->mutex());
        if (localPath_.empty()) localPath_ = std::move(path);
        api_ = api;
    }
    MutexGuard guard(api->mutex());
    out = localPath_;
    return true;
}

bool RemoteNode::handleNotification(const DatagramEndpoint& by, const PeerAddress& from, JsonObjectConst envelope) {
    // The route in use, or the route a forwarded subscription still lives on
    // while its old subscription is held until the renewal delivers
    // (docs/DESIGN.md section 14.3).
    Route cur;
    if (!route(cur) || cur.endpoint != &by || cur.peer != from) {
        detail::UpstreamCache* u = upstreamIf();
        if (!u || !u->liveOn(by, from)) return false;
    }
    JsonVariantConst p = envelope["path"];
    if (!p.is<const char*>()) return false;
    std::string_view path(p.as<const char*>());
    std::string_view base(remotePath_);
    if (base == "/") base = std::string_view();
    if (path.compare(0, base.size(), base) != 0 || (path.size() > base.size() && path[base.size()] != '/')) {
        return false;
    }
    std::string_view rest = path.substr(base.size());
    if (rest == "/") rest = std::string_view();
    // The level of the subscription it comes from ("as"; none: admin).
    Access level = Access::Admin;
    if (envelope["as"].is<const char*>() && !parseAccess(envelope["as"].as<const char*>(), level)) return false;
    std::string_view op(envelope["op"] | "");
    detail::UpstreamCache* u = upstreamIf();
    return u && u->notified(*this, by, from, rest, level, op, envelope);
}

void RemoteNode::forward(Api& api, const Request& request, std::string_view rest, std::string_view base,
                         Reply& reply) {
    std::string_view basePath = base.empty() ? std::string_view("/") : base;
    Route r;
    if (!route(r)) return writeError(reply, Status::Internal, basePath, "no endpoint");
    // The local path of this node: error paths in the remote's replies are
    // mapped back under it.
    std::string localBase(base.substr(0, base.size() - rest.size()));
    // Known to be unreachable: fail now rather than hold a pending slot
    // until the timeout, as fan-out and file relays do.
    if (!online()) {
        return writeError(reply, Status::Timeout, Reason::PeerOffline, localBase.empty() ? std::string_view("/") : localBase,
                          "peer offline");
    }
    // Larger than the peer takes (docs/DESIGN.md section 14.1): too large
    // now, not sent to be lost or refused. The envelope adds its id, op,
    // path and query to the body.
    size_t takes = r.endpoint->peerLimit(r.peer);
    if (takes && !request.body.isNull() && measureJson(request.body) + request.path.size() + 128 > takes) {
        // The longest output fits: 46 characters of text + up to 20 digits
        // (%lu) + the NUL is 67, the upper bound gcc's -Wformat-truncation
        // computes at -O2. 64 failed -Werror=format-truncation there.
        char message[72];
        snprintf(message, sizeof(message), "the remote node takes messages of up to %lu bytes",
                 static_cast<unsigned long>(takes));
        return writeError(reply, Status::TooLarge, basePath, message);
    }
    if (!api.pendingBegin()) return writeError(reply, Status::Busy, Reason::PendingLimit, basePath, "too many pending calls");
    Reply* detached = reply.detach();
    if (!detached) {
        api.pendingDone();
        return writeError(reply, Status::NotAllowed, Reason::CannotWait, basePath, "this transport can't wait for remote nodes");
    }
    auto call = std::make_shared<detail::Forwarded>(detached, &api, std::string(basePath));
    relayWith(request, rest, base, call);
}

// Relays `request`'s `rest` to the peer with the reply `call` holds -- already
// detached, its pending slot taken. forward() calls it with a reply it just
// detached; the loopback ask (docs/DESIGN.md section 14.1) calls it from the
// ask's answer with the read it parked while it learned the device id. Under
// the API lock.
void RemoteNode::relayWith(const Request& request, std::string_view rest, std::string_view base,
                           const std::shared_ptr<detail::Forwarded>& call) {
    Route r;
    if (!route(r)) return call->fail(Status::Internal, Reason::None, "no endpoint");
    // Known to be unreachable: fail now rather than hold a pending slot
    // until the timeout, as fan-out and file relays do.
    if (!online()) return call->fail(Status::Timeout, Reason::PeerOffline, "peer offline");
    // Larger than the peer takes (docs/DESIGN.md section 14.1): too large
    // now, not sent to be lost or refused. The envelope adds its id, op,
    // path and query to the body.
    size_t takes = r.endpoint->peerLimit(r.peer);
    if (takes && !request.body.isNull() && measureJson(request.body) + request.path.size() + 128 > takes) {
        // The longest output fits: 46 characters of text + up to 20 digits
        // (%lu) + the NUL is 67, the upper bound gcc's -Wformat-truncation
        // computes at -O2. 64 failed -Werror=format-truncation there.
        char message[72];
        snprintf(message, sizeof(message), "the remote node takes messages of up to %lu bytes",
                 static_cast<unsigned long>(takes));
        return call->fail(Status::TooLarge, Reason::None, message);
    }
    std::string localBase(base.substr(0, base.size() - rest.size()));
    std::string remoteBase = remotePath_ == "/" ? std::string() : remotePath_;
    std::string okPath = localBase.empty() ? std::string("/") : localBase;
    auto done = [call, localBase, remoteBase](Status s, JsonVariantConst body) {
        Reply* to = call->take();
        if (!to) return;
        detail::writeMapped(*to, s, body, localBase, remoteBase);
        call->finish();
    };
    // An "ok" body goes on as the remote wrote it: the received buffer is
    // handed over, not copied, and the reply ends with it in parts (docs/
    // DESIGN.md section 15). Parsed and rewritten, a large one would be on
    // the heap twice.
    auto raw = [call, okPath](OwnedBody body) {
        Reply* to = call->take();
        if (!to) return;
        if (!to->endOwned(body)) {
            if (to->outOfMemory()) {
                writeError(*to, Status::Busy, Reason::LowMemory, okPath, "not enough memory for the response");
            } else {
                writeError(*to, Status::TooLarge, okPath, "response too large");
            }
        }
        call->finish();
    };
    // No more than the client may (docs/DESIGN.md section 13.1).
    Query q = request.query;
    q.ceiling = request.client.level();
    if (!r.endpoint->requestRaw(r.peer, request.op, remotePathOf(rest), request.body, raw, done, q, timeoutMs_,
                                this)) {
        call->fail(Status::Busy, Reason::Unreachable, "couldn't send to the remote node");
    }
}

// ---- streamed sets -----------------------------------------------------------

Status RemoteNode::stream(std::string_view path, std::string_view bodyJson, const Query& query) {
    if (!online()) return Status::Timeout;
    JsonDocument body;
    if (parseJson(body, bodyJson, kWrittenNesting)) {
        return Status::BadRequest;
    }
    Status s = sets().push(path, std::move(body), query.persist, query.at);
    if (s == Status::Ok) pump();
    return s;
}

void RemoteNode::onStreamError(StreamErrorHandler fn) { sets().onError(std::move(fn)); }

RemoteNode::StreamStats RemoteNode::streamStats() const { return setsIf() ? setsIf()->stats() : StreamStats(); }

size_t RemoteNode::streaming() const { return setsIf() ? setsIf()->size() : 0; }

uint32_t RemoteNode::streamTimeoutMs() const {
    // Longer than the link takes to give up on a message (UDP's sendTimeoutMs
    // is the endpoint's default timeout): a set that times out can't still
    // arrive after the one sent in its place.
    uint32_t t = timeoutMs_;
    if (!t) {
        DatagramEndpoint* ep = endpoint();
        t = ep ? ep->timeoutMs() : 3000;
    }
    return t * 2;
}

// Sends the next streamed set if none is in flight; drops them all if the
// node is offline.
void RemoteNode::pump() {
    detail::SetStream* stream = setsIf();
    if (!stream || !stream->size()) return;
    Route r;
    bool reachable = route(r) && online();
    std::string path, body;
    Query q;
    if (stream->next(reachable, path, body, q.persist)) {
        bool sent = r.endpoint->request(
            r.peer, Op::Set, remotePathOf(path), std::string_view(body),
            [this, stream](Status s, JsonVariantConst reply) {
                if (stream->done(s, reply)) pump();
            },
            q, streamTimeoutMs(), this);
        if (!sent) stream->unsent();  // tick() tries again
    }
    // Timed sets go without waiting for one another: the device applies
    // them by time (docs/DESIGN.md section 14.3).
    uint32_t token = 0;
    while (stream->nextTimed(reachable, path, body, q.persist, q.at, token)) {
        bool sent = r.endpoint->request(
            r.peer, Op::Set, remotePathOf(path), std::string_view(body),
            [this, stream, token](Status s, JsonVariantConst reply) {
                stream->doneTimed(token, s, reply);
                pump();
            },
            q, streamTimeoutMs(), this);
        if (!sent) {
            stream->unsentTimed(token);
            break;
        }
    }
}

// ---- forwarded subscriptions ------------------------------------------------

void RemoteNode::subscribe(Api& api, const Request& req, std::string_view rest, std::string_view base,
                           Reply& reply) {
    upstream().subscribe(*this, api, req, rest, base, reply);
}

void RemoteNode::narrowed(std::string_view localPath, Access level) {
    if (localPath.size() < localPath_.size()) return;
    if (detail::UpstreamCache* u = upstreamIf()) u->narrowed(*this, std::string(localPath.substr(localPath_.size())), localPath, level);
}

bool RemoteNode::upstreamSpec(std::string_view localPath, std::string& keys, std::string& exclude, int& depth,
                              Access level) const {
    if (localPath.size() < localPath_.size()) return false;
    Spec sent;
    detail::UpstreamCache* u = upstreamIf();
    if (!u || !u->sent(localPath.substr(localPath_.size()), level, sent)) return false;
    keys = sent.keys;
    exclude = sent.exclude;
    depth = sent.depth;
    return true;
}

void RemoteNode::released(std::string_view localPath, Access level) {
    if (localPath.size() < localPath_.size()) return;
    if (detail::UpstreamCache* u = upstreamIf()) u->released(*this, std::string(localPath.substr(localPath_.size())), level);
}

RemoteNode& Object::remote(const char* name, DatagramEndpoint& endpoint, const PeerAddress& peer,
                           const char* remotePath) {
    return add(new RemoteNode(name, endpoint, peer, remotePath ? remotePath : "/"));
}

RemoteNode& Object::remote(std::string name, DatagramEndpoint& endpoint, const PeerAddress& peer,
                           const char* remotePath) {
    return add(new RemoteNode(std::move(name), endpoint, peer, remotePath ? remotePath : "/"));
}

}  // namespace tesser
