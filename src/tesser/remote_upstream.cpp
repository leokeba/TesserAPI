#include "tesser/detail/remote_upstream.h"

#include <algorithm>

#include "tesser/api.h"
#include "tesser/budget.h"
#include "tesser/call.h"
#include "tesser/detail/comma_list.h"
#include "tesser/detail/lazy_patch.h"
#include "tesser/detail/remote_json.h"
#include "tesser/envelope.h"
#include "tesser/remote.h"

namespace tesser {
namespace detail {

Api* RemoteContext::api() const { return node_->api_.load(); }
const std::string& RemoteContext::localPath() const { return node_->localPath_; }
bool RemoteContext::findLocalPath(std::string& out) const { return node_->localPath(out); }
void RemoteContext::adopt(Api& api, std::string_view localPath) const {
    node_->api_ = &api;
    if (node_->localPath_.empty()) node_->localPath_.assign(localPath.data(), localPath.size());
}
const std::string& RemoteContext::remotePath() const { return node_->remotePath_; }
std::string RemoteContext::remotePathOf(std::string_view rest) const { return node_->remotePathOf(rest); }
bool RemoteContext::route(RemoteRoute& out) const { return node_->route(out); }
bool RemoteContext::online() const { return node_->online(); }
uint32_t RemoteContext::timeoutMs() const { return node_->timeoutMs(); }
void RemoteContext::changed() const { node_->changed(); }
UpstreamCache& RemoteContext::upstream() const { return node_->upstream(); }

namespace {

// A copy rendered like the value view: objects below `depth` levels as {}.
void writeLimited(JsonWriter& w, JsonVariantConst v, int depth) {
    if (v.is<JsonObjectConst>()) {
        w.beginObject();
        if (depth > 0) {
            for (JsonPairConst kv : v.as<JsonObjectConst>()) {
                w.key(std::string_view(kv.key().c_str(), kv.key().size()));
                writeLimited(w, kv.value(), depth - 1);
            }
        }
        w.endObject();
    } else if (v.is<JsonArrayConst>()) {
        // A remote list or array: one value, whole at any depth.
        int d = depth > detail::kWholeDepth ? depth : detail::kWholeDepth;
        w.beginArray();
        for (JsonVariantConst e : v.as<JsonArrayConst>()) writeLimited(w, e, d);
        w.endArray();
    } else {
        w.variant(v);
    }
}

bool passes(const Subscription& sub, JsonString key) {
    return passesKeys(sub.keys, sub.exclude, std::string_view(key.c_str(), key.size()));
}

int depthOf(const Subscription& sub) { return sub.depth < 0 ? 255 : sub.depth; }

std::vector<std::string> listItems(std::string_view list) {
    std::vector<std::string> out;
    detail::forEachItem(list, [&](std::string_view item) {
        out.emplace_back(item);
        return true;
    });
    return out;
}

std::string joinSorted(std::vector<std::string> items) {
    std::sort(items.begin(), items.end());
    items.erase(std::unique(items.begin(), items.end()), items.end());
    std::string s;
    for (const std::string& i : items) {
        if (!s.empty()) s += ',';
        s += i;
    }
    return s;
}

// A subscription's snapshot, cut from the shared copy: keys and exclude at the
// top level, then depth, as for a get.
void writeSnapshot(JsonWriter& w, JsonVariantConst v, const Subscription& sub) {
    int depth = depthOf(sub);
    if (!v.is<JsonObjectConst>() || (sub.keys.empty() && sub.exclude.empty())) return writeLimited(w, v, depth);
    w.beginObject();
    if (depth > 0) {
        for (JsonPairConst kv : v.as<JsonObjectConst>()) {
            if (!passes(sub, kv.key())) continue;
            w.key(std::string_view(kv.key().c_str(), kv.key().size()));
            writeLimited(w, kv.value(), depth - 1);
        }
    }
    w.endObject();
}

// Change notifications follow the local rule (subscription.cpp): values up
// to `depth` levels down, nothing from objects beyond it.
bool hasChanges(JsonVariantConst v, int depth, const Subscription* top) {
    if (depth <= 0) return false;
    for (JsonPairConst kv : v.as<JsonObjectConst>()) {
        if (top && !passes(*top, kv.key())) continue;
        if (!kv.value().is<JsonObjectConst>() || hasChanges(kv.value(), depth - 1, nullptr)) return true;
    }
    return false;
}

void writeChanges(JsonWriter& w, JsonVariantConst v, int depth, const Subscription* top) {
    w.beginObject();
    for (JsonPairConst kv : v.as<JsonObjectConst>()) {
        if (top && !passes(*top, kv.key())) continue;
        bool object = kv.value().is<JsonObjectConst>();
        if (object && !hasChanges(kv.value(), depth - 1, nullptr)) continue;
        w.key(std::string_view(kv.key().c_str(), kv.key().size()));
        if (object) {
            writeChanges(w, kv.value(), depth - 1, nullptr);
        } else {
            w.variant(kv.value());
        }
    }
    w.endObject();
}

// Sends one change notification to a forwarded subscriber.
void notifyChange(Subscription& sub, const std::function<void(JsonWriter&)>& body) {
    // Under the floor, even a small one: its allocations, unchecked under
    // 256 bytes, are what aborts on a heap taken by something else.
    if (!heapAbove(0)) {
        sub.subscriber->missed = sub.missed = true;
        return;
    }
    std::string msg;
    StringSink sink(msg, 0, true);
    JsonWriter m(sink);
    m.beginObject();
    m.key("op");
    m.string("change");
    m.key("path");
    m.string(sub.path);
    m.key("body");
    body(m);
    if (sub.ceiling < Access::Admin) {  // made with one: "sub@user"
        m.key("as");
        m.string(toString(sub.ceiling));
    }
    if (sub.subscriber->missed.exchange(false) || sub.missed) {
        m.key("overflow");
        m.boolean(true);
    }
    m.endObject();
    // There is nothing to resend from later: "overflow" tells the client to
    // re-read. So it is when the heap couldn't hold this one. The message was
    // built for this one subscriber and goes to it alone: it is handed over
    // (Subscriber::notifyOwned(), DESIGN 15), as the API's own change
    // notifications are, rather than copied before its bytes are reserved.
    // Kept on this subscription too: the client's next notification may be
    // another path's.
    sub.missed = !m.ok() || !sub.subscriber->notifyOwned(std::move(msg), Delivery::Reliable);
    if (sub.missed) sub.subscriber->missed = true;
}

// The answer to an unsubscribe is never read: one named no-op for all of them.
void ignoreUnsubscribe(Status, JsonVariantConst) {}

// Sends one remote unsubscribe at `level`, on one route. Callers keep their
// own route checks (hasRoute, route()) around it.
void unsubscribeAt(const RemoteContext& node, DatagramEndpoint* e, const PeerAddress& peer, std::string_view path,
                   Access level) {
    Query unsub;
    unsub.ceiling = level;
    e->request(peer, Op::Unsubscribe, path, std::string_view(), ignoreUnsubscribe, unsub, node.timeoutMs(),
               &node.node());
}

}  // namespace

// ---- upstream specs ------------------------------------------------------------

UpstreamSpec specOf(const Subscription& sub) {
    UpstreamSpec s;
    std::vector<std::string> keys = listItems(sub.keys);
    s.keys = joinSorted(keys);
    if (keys.empty()) s.exclude = joinSorted(listItems(sub.exclude));
    s.depth = sub.depth < 0 ? -1 : sub.depth;
    s.snapshot = sub.snapshot;
    return s;
}

UpstreamSpec unionOf(const std::vector<UpstreamSpec>& specs) {
    UpstreamSpec u;
    if (specs.empty()) return u;
    bool unlimited = false, allKeyed = true, anyUnkeyed = false;
    int depth = 0;
    std::vector<std::string> keys, exclude;
    for (const UpstreamSpec& s : specs) {
        u.snapshot = u.snapshot || s.snapshot;
        if (s.depth < 0) {
            unlimited = true;
        } else if (s.depth > depth) {
            depth = s.depth;
        }
        std::vector<std::string> k = listItems(s.keys);
        if (!k.empty()) {
            keys.insert(keys.end(), k.begin(), k.end());
            continue;
        }
        allKeyed = false;
        std::vector<std::string> e = listItems(s.exclude);
        if (!anyUnkeyed) {
            exclude = e;
            anyUnkeyed = true;
        } else {
            std::vector<std::string> both;
            for (const std::string& x : exclude) {
                if (std::find(e.begin(), e.end(), x) != e.end()) both.push_back(x);
            }
            exclude = both;
        }
    }
    u.depth = unlimited ? -1 : depth;
    if (allKeyed) {
        u.keys = joinSorted(keys);
    } else {
        std::vector<std::string> left;
        for (const std::string& x : exclude) {
            if (std::find(keys.begin(), keys.end(), x) == keys.end()) left.push_back(x);
        }
        u.exclude = joinSorted(left);
    }
    return u;
}

bool covers(const UpstreamSpec& have, const UpstreamSpec& need) { return unionOf({have, need}) == have; }

// ---- the mirror -------------------------------------------------------------------

void UpstreamCache::mirror(uint32_t intervalMs, uint32_t refreshMs, Access level) {
    mirror_ = true;
    mirrorLevel_ = level;
    mirrorIntervalMs_ = intervalMs;
    refreshMs_ = refreshMs;
}

bool UpstreamCache::hasCopy() const {
    MutexGuard guard(mutex_);
    return hasCopy_;
}

size_t UpstreamCache::count() const {
    MutexGuard guard(mutex_);
    return upstreams_.size();
}

void UpstreamCache::writeCopy(JsonWriter& w, int depth) const {
    MutexGuard guard(mutex_);
    if (hasCopy_) {
        writeLimited(w, copy_.as<JsonVariantConst>(), depth);
    } else {
        w.null();
    }
}

UpstreamCache::Upstream* UpstreamCache::find(std::string_view rest, Access level) {
    for (auto& u : upstreams_) {
        if (u->rest == rest && u->level == level) return u.get();
    }
    return nullptr;
}

void UpstreamCache::renew(RemoteContext node, uint32_t nowMs) {
    // Forwarded subscriptions: renewed every refreshMs in case the remote
    // node restarted, every 2 s after a failed renewal.
    struct Renewal {
        std::string rest;
        Access level;
        uint32_t interval;
    };
    struct Expired {
        std::string rest;
        Access level;
        DatagramEndpoint* oldE;
        PeerAddress oldP;
    };
    std::vector<Expired> expired;
    std::vector<Renewal> renew;
    RemoteRoute cur;
    bool haveCur = node.route(cur);
    uint32_t callTimeout = node.timeoutMs();
    if (!callTimeout && haveCur) callTimeout = cur.endpoint->timeoutMs();
    uint32_t bound = holdBoundMs(callTimeout);
    bool online = node.online();
    {
        MutexGuard guard(mutex_);
        for (auto& u : upstreams_) {
            if (u->ready && !u->oldRoutes.empty()) {
                std::vector<HeldRoute> kept;
                for (const auto& h : u->oldRoutes) {
                    // Never expire the route in use: a second switch may
                    // have brought a held route back (its entry stays
                    // until the renewal on it answers).
                    if (haveCur && h.endpoint == cur.endpoint && h.peer == cur.peer) {
                        kept.push_back(h);
                        continue;
                    }
                    if (nowMs - h.heldSinceMs >= bound) {
                        // The renewal on the new route hasn't answered
                        // within the hold's bound: drop the old route
                        // anyway, and take notifications from the pending
                        // route from here on (its subscription may be
                        // taken by the renewal still in flight, or by the
                        // next retry) (docs/DESIGN.md 14.3).
                        expired.push_back(Expired{u->rest, u->level, h.endpoint, h.peer});
                        if (haveCur && u->pendingE == cur.endpoint && u->pendingP == cur.peer) {
                            u->routeE = u->pendingE;
                            u->routeP = u->pendingP;
                        }
                    } else {
                        kept.push_back(h);
                    }
                }
                u->oldRoutes = std::move(kept);
            }
            if (!online || u->subscribing || !u->ready) continue;
            uint32_t every = u->stale ? 2000 : refreshMs_;
            if (nowMs - u->lastSubscribeMs < every) continue;
            u->subscribing = true;
            u->lastSubscribeMs = nowMs;
            renew.push_back(Renewal{u->rest, u->level, u->interval});
        }
        // Away: one at a time, the oldest first. Each takes two calls until
        // it fails, and all of them would leave the endpoint none for its
        // other peers. The rest go once it is back.
        if (Upstream* u = online ? nullptr : nextOffline()) {
            if (nowMs - u->lastSubscribeMs >= (u->stale ? 2000 : refreshMs_)) {
                u->subscribing = true;
                u->lastSubscribeMs = nowMs;
                renew.push_back(Renewal{u->rest, u->level, u->interval});
            }
        }
    }
    for (const auto& e : expired) {
        if (node.node().hasRoute(e.oldE, e.oldP)) unsubscribeAt(node, e.oldE, e.oldP, node.remotePathOf(e.rest), e.level);
    }
    for (auto& r : renew) {
        if (!send(node, r.rest, r.level, r.interval, true)) unsent(r.rest, r.level);
    }
}

// Under mutex_: the upstream renewed next while the node is offline; none
// while one is in flight.
UpstreamCache::Upstream* UpstreamCache::nextOffline() const {
    Upstream* next = nullptr;
    for (auto& u : upstreams_) {
        if (!u->ready) continue;
        if (u->subscribing) return nullptr;
        if (!next || static_cast<int32_t>(u->lastSubscribeMs - next->lastSubscribeMs) < 0) next = u.get();
    }
    return next;
}

// The endpoint forgot the peer (it restarted, or was silent too long), and
// the peer its subscriptions with it: renewed as soon as it is back.
void UpstreamCache::forgotten(const DatagramEndpoint& by, const PeerAddress& peer) {
    MutexGuard guard(mutex_);
    for (auto& u : upstreams_) {
        if (u->ready && u->routeE == &by && u->routeP == peer) u->stale = true;
    }
    if (mirror_) copyWhole_ = false;
}

void UpstreamCache::nextTick(Deadline& d, bool online) const {
    MutexGuard guard(mutex_);
    const Upstream* away = online ? nullptr : nextOffline();
    for (auto& u : upstreams_) {
        if (u->ready && !u->subscribing && (online || u.get() == away)) d.at(u->lastSubscribeMs + (u->stale ? 2000 : refreshMs_));
        // A held old route expires within its bound (at most one renewal
        // retry, 2 s); wake then even while its renewal is in flight, so
        // renew() can drop it (a shorter call timeout wakes earlier, on
        // the call's own deadline).
        if (u->ready)
            for (const auto& h : u->oldRoutes) d.at(h.heldSinceMs + 2000);
    }
    for (const auto& h : mirrorOldRoutes_) d.at(h.heldSinceMs + 2000);  // held old routes: as above
    if (!mirror_ || subscribing_) return;
    if (subscribedOnce_) {
        d.at(lastSubscribeMs_ + (hasCopy_ && copyWhole_ ? refreshMs_ : 2000));
    } else {
        d.in(0);
    }
}

void UpstreamCache::refreshMirror(RemoteContext node, const RemoteRoute& cur, uint32_t nowMs) {
    // A held old mirror route expires within its bound, as for the
    // forwarded subscriptions (docs/DESIGN.md section 14.3): drop it
    // anyway when the renewal hasn't answered in time.
    {
        std::vector<HeldRoute> expired;
        {
            MutexGuard guard(mutex_);
            std::vector<HeldRoute> kept;
            uint32_t bound = holdBoundMs(node.timeoutMs() ? node.timeoutMs() : cur.endpoint->timeoutMs());
            for (const auto& h : mirrorOldRoutes_) {
                if (nowMs - h.heldSinceMs >= bound) expired.push_back(h);
                else kept.push_back(h);
            }
            mirrorOldRoutes_ = std::move(kept);
        }
        for (const auto& h : expired) {
            if (node.node().hasRoute(h.endpoint, h.peer)) unsubscribeAt(node, h.endpoint, h.peer, node.remotePath(), mirrorLevel_);
        }
    }
    if (!mirror_ || subscribing_) return;
    if (subscribedOnce_) {
        // Renew: after refreshMs with a copy, every 2 s while there is none,
        // or its last renewal failed.
        uint32_t every = hasCopy() && copyWhole_ ? refreshMs_ : 2000;
        if (nowMs - lastSubscribeMs_ < every) return;
    }
    subscribedOnce_ = true;
    lastSubscribeMs_ = nowMs;
    subscribing_ = true;
    copyWhole_ = false;  // until the answer
    // Drop any previous subscription first, so renewals don't pile up.
    unsubscribeAt(node, cur.endpoint, cur.peer, node.remotePath(), mirrorLevel_);
    std::vector<HeldRoute> oldRoutes;
    Access mirrorLevel = mirrorLevel_;
    {
        MutexGuard guard(mutex_);
        for (const auto& h : mirrorOldRoutes_)
            if (h.endpoint != cur.endpoint || !(h.peer == cur.peer)) oldRoutes.push_back(h);
    }
    Query q;
    q.interval = mirrorIntervalMs_;
    q.remotes = false;  // never mirror the peer's own mirrors: no loops between gateways
    q.ceiling = mirrorLevel_;  // the copy is what a client at that level reads
    // The snapshot is parsed once, from the reply's text, straight into the
    // copy (the old one goes first), and only with room for it in the byte
    // budget: parsed as a reply, then copied, it was held three ways at
    // once, and a peer coming back after a restart took a gateway's free
    // heap 2 KB below its floor (DEVKIT-V3 mirroring DEVKIT-R1).
    bool sent = cur.endpoint->requestRaw(
        cur.peer, Op::Subscribe, node.remotePath(), JsonVariantConst(),
        [node, oldRoutes, mirrorLevel](OwnedBody body) {
            // The reply's body, a view into the received buffer (valid for
            // this call; parsed synchronously below).
            std::string_view text = body.body();
            UpstreamCache& c = node.upstream();
            c.subscribing_ = false;
            // A document takes up to about three times its text in small
            // values, in PSRAM when the chip has it.
            Reservation room = memoryBudget().reserve(3 * text.size(), 0, false, true, Pool::Large);
            if (!room) return;  // retried in 2 s
            {
                MutexGuard guard(c.mutex_);
                c.copy_.clear();
                c.hasCopy_ = !parseJson(c.copy_, text, kWrittenNesting);
                if (!c.hasCopy_) c.copy_.clear();
                c.copyWhole_ = c.hasCopy_;
            }
            node.changed();
            // The renewed subscription has delivered: drop the held old
            // routes' mirror subscriptions (docs/DESIGN.md section 14.3).
            {
                std::vector<HeldRoute> drop;
                {
                    MutexGuard guard(c.mutex_);
                    for (const auto& h : oldRoutes) {
                        for (size_t i = 0; i < c.mirrorOldRoutes_.size(); i++) {
                            if (c.mirrorOldRoutes_[i].endpoint == h.endpoint && c.mirrorOldRoutes_[i].peer == h.peer) {
                                drop.push_back(h);
                                c.mirrorOldRoutes_.erase(c.mirrorOldRoutes_.begin() +
                                                         static_cast<std::ptrdiff_t>(i));
                                break;
                            }
                        }
                    }
                }
                for (const auto& h : drop) unsubscribeAt(node, h.endpoint, h.peer, node.remotePath(), mirrorLevel);
            }
        },
        [this](Status, JsonVariantConst) { subscribing_ = false; },  // retried in 2 s
        q, node.timeoutMs(), &node.node());
    if (!sent) subscribing_ = false;
}

void UpstreamCache::rerouted(RemoteContext node, const RemoteRoute& from, uint32_t nowMs) {
    // Back to a preferred route while the other one still works: keep the old
    // route's subscriptions until the renewed ones deliver on the new route,
    // so a change made while the new subscription is on its way still has one
    // to arrive on. answered() and refreshMirror() drop them then. (A lost
    // route's subscriptions end on their own: the device fails to deliver.)
    bool dropOld = from.endpoint && from.online && node.node().hasRoute(from.endpoint, from.peer);
    // A switch while a previous renewal is still in flight: the route left
    // is the one that renewal was heading to, and its subscription is still
    // held from the first switch. Hold it too, so it isn't forgotten when
    // the new renewal answers (a lost route's subscription, with no hold
    // in flight, ends on its own: the device fails to deliver).
    bool holdLeft = from.endpoint && node.node().hasRoute(from.endpoint, from.peer);
    // The new route in use: a held entry for it is no longer old -- its
    // subscription is renewed on the way in, and its hold starts afresh
    // if a later switch leaves it again.
    RemoteRoute cur;
    bool haveCur = node.route(cur);
    MutexGuard guard(mutex_);
    for (auto& u : upstreams_) {
        if (!u->ready) continue;
        u->stale = true;  // renewed below, on the new route
        u->lastSubscribeMs = nowMs - 2000;
        if (dropOld || (holdLeft && !u->oldRoutes.empty())) holdRoute(u->oldRoutes, from.endpoint, from.peer, nowMs);
        if (haveCur) {
            std::vector<HeldRoute> kept;
            for (const auto& h : u->oldRoutes)
                if (h.endpoint != cur.endpoint || !(h.peer == cur.peer)) kept.push_back(h);
            u->oldRoutes = std::move(kept);
        }
    }
    if (mirror_) {
        subscribedOnce_ = false;  // refreshMirror() subscribes again at once
        if (dropOld || (holdLeft && !mirrorOldRoutes_.empty()))
            holdRoute(mirrorOldRoutes_, from.endpoint, from.peer, nowMs);
        if (haveCur) {
            std::vector<HeldRoute> kept;
            for (const auto& h : mirrorOldRoutes_)
                if (h.endpoint != cur.endpoint || !(h.peer == cur.peer)) kept.push_back(h);
            mirrorOldRoutes_ = std::move(kept);
        }
    }
}

bool UpstreamCache::notified(RemoteContext node, const DatagramEndpoint& by, const PeerAddress& from,
                             std::string_view rest, Access level, std::string_view op, JsonObjectConst envelope) {
    bool forMirror = mirror_ && level == mirrorLevel_;
    if (op == "change") {
        // "overflow": the device lost changes on the way (a notification it
        // couldn't build or deliver), so the copy can't be patched up to date.
        bool lost = envelope["overflow"] | false;
        if (!forMirror || !rest.empty()) return relayChange(node, by, from, rest, level, envelope["body"], lost);
        {
            MutexGuard guard(mutex_);
            // Merged, the change takes about twice its text more in the
            // copy: only within the budget (docs/DESIGN.md section 15). Else,
            // or when changes were lost, the copy goes, and is taken again
            // whole within 2 s.
            Reservation room;
            if (!lost) room = memoryBudget().reserve(2 * measureJson(envelope["body"]), 0, false, true, Pool::Large);
            if (!room) {
                copy_.clear();
                hasCopy_ = false;
                copyWhole_ = false;
            } else if (hasCopy_) {
                mergeJson(copy_.as<JsonVariant>(), envelope["body"]);
            } else {
                copy_.set(envelope["body"]);
                copy_.shrinkToFit();  // set() keeps the pool of the biggest state seen
                hasCopy_ = true;
            }
        }
        node.changed();
        return true;
    }
    if (op == "event") {
        if (!forMirror && count() == 0) return false;
        // The subscriptions this event is relayed for live on one route:
        // while a switch settles the device notifies on both, and both frames
        // pass the route-in-use test as it moves (as for a change above, and
        // docs/DESIGN.md section 14.3: an event isn't delivered twice). A
        // level with no subscription of its own -- the mirror's alone -- keeps
        // what the route-in-use test let through.
        {
            MutexGuard guard(mutex_);
            bool anyAtLevel = false, onRoute = false;
            for (const auto& u : upstreams_) {
                if (u->level != level || !u->ready) continue;
                anyAtLevel = true;
                if (u->routeE == &by && u->routeP == from) onRoute = true;
            }
            if (anyAtLevel && !onRoute) return true;
        }
        std::string local;
        if (!node.findLocalPath(local)) return true;
        local.append(rest.data(), rest.size());
        JsonVariantConst body = envelope["body"];
        // It came at `level`, once for every subscription of this node's at
        // that level it concerns: for the local subscribers at that level
        // below this node, and, from the mirror, for those of the copy.
        const Node* self = &node.node();
        node.api()->emitEvent(
            local, [body](JsonWriter& w) { w.variant(body); },
            [self, level, forMirror](const Subscription& sub) {
                if (sub.forwarded) return sub.node == self && sub.access == level;
                return forMirror && sub.access >= level;
            });
        return true;
    }
    return false;
}

// ---- shared subscriptions ----------------------------------------------------------

void UpstreamCache::subscribe(RemoteContext node, Api& api, const Request& req, std::string_view rest,
                              std::string_view base, Reply& reply) {
    std::string_view basePath = base.empty() ? std::string_view("/") : base;
    if (!req.subscriber) return writeError(reply, Status::NotAllowed, Reason::CannotWait, basePath, "this transport can't deliver notifications");
    if (!req.body.isNull()) {
        return writeError(reply, Status::BadRequest, basePath, "subscriptions take keys, exclude and depth, not shapes");
    }
    if (req.query.view != View::Value) return writeError(reply, Status::BadRequest, basePath, "subscriptions are on values");
    RemoteRoute route;
    if (!node.route(route)) return writeError(reply, Status::Internal, basePath, "no endpoint");
    Status allowed = api.subscriptionAllowed(req.subscriber);
    if (allowed != Status::Ok) return writeError(reply, allowed, Reason::SubscriptionLimit, basePath, "too many subscriptions");

    node.adopt(api, base.substr(0, base.size() - rest.size()));

    Subscription sub;
    sub.subscriber = req.subscriber;
    sub.node = &node.node();
    sub.path.assign(base.data(), base.size());
    sub.keys.assign(req.query.keys.data(), req.query.keys.size());
    sub.exclude.assign(req.query.exclude.data(), req.query.exclude.size());
    sub.depth = req.query.depth;
    sub.interval = req.query.interval;
    sub.changes = req.query.changes;
    sub.events = req.query.events;
    sub.eventHint.assign(req.query.eventHint.data(), req.query.eventHint.size());
    sub.remotes = req.query.remotes;
    sub.forwarded = true;
    sub.snapshot = req.query.snapshot;
    // Shared only with subscribers at the same level, which the upstream
    // subscription asks the remote for (docs/DESIGN.md section 13.1).
    sub.access = req.client.level();
    sub.ceiling = req.query.ceiling;
    Access level = sub.access;

    bool start = false, renew = false;
    uint32_t interval = 0;
    // What the upstream subscription must hold once this one joins.
    UpstreamSpec want = wanted(node, sub.path, level, &sub);
    {
        MutexGuard guard(mutex_);
        Upstream* u = find(rest, level);
        // Not from a copy about to narrow: with a request in flight that
        // leaves out what this one needs, it waits for a wider one.
        if (u && u->ready && covers(u->copySpec, specOf(sub)) && (!u->subscribing || covers(u->sent, specOf(sub)))) {
            // Shared: the snapshot comes from the copy, right away.
            need(*u, want);  // narrowed since, and not sent yet: wide again
            JsonWriter w(reply.begin(Status::Ok));
            if (sub.snapshot) {
                writeSnapshot(w, u->copy.as<JsonVariantConst>(), sub);
            } else {
                w.null();
            }
            detail::finishBody(reply, w, basePath);
            api.addSubscription(std::move(sub));
            return;
        }
        if (!node.online()) {
            std::string localBase(base.substr(0, base.size() - rest.size()));
            return writeError(reply, Status::Timeout, Reason::PeerOffline, localBase.empty() ? std::string_view("/") : localBase,
                              "peer offline");
        }
        // A new or wider copy of the remote's state, and the snapshots
        // rendered from it: only with room to spare above the heap floor,
        // in internal RAM and in PSRAM, where the copy goes when the chip
        // has it.
        if (!heapAbove(heapFloor()) || !heapAbove(heapFloor(Pool::Large), Pool::Large)) {
            return writeError(reply, Status::Busy, Reason::LowMemory, basePath, "not enough memory for another remote subscription");
        }
        if (!api.pendingBegin()) return writeError(reply, Status::Busy, Reason::PendingLimit, basePath, "too many pending calls");
        Reply* detached = reply.detach();
        if (!detached) {
            api.pendingDone();
            return writeError(reply, Status::NotAllowed, Reason::CannotWait, basePath, "this transport can't wait for remote nodes");
        }
        sub.waiting = detached;
        if (!u) {
            upstreams_.emplace_back(new Upstream());
            u = upstreams_.back().get();
            u->rest.assign(rest.data(), rest.size());
            u->level = level;
            // An events-only subscriber doesn't pace the others' changes.
            u->interval = sub.changes ? req.query.interval : 0;
        }
        // A copy that doesn't hold what this one needs: subscribed again,
        // wider; this one waits for that snapshot.
        need(*u, want);
        interval = u->interval;
        if (!u->subscribing) {
            u->subscribing = true;
            u->lastSubscribeMs = route.endpoint->now();
            start = true;
            renew = u->ready;
        }
    }
    std::string r(rest);
    api.addSubscription(std::move(sub));  // waiting for the upstream snapshot
    if (start && !send(node, r, level, interval, renew)) answered(node, r, level, Status::Busy, JsonVariantConst());
}

UpstreamSpec UpstreamCache::wanted(RemoteContext node, const std::string& local, Access level,
                                   const Subscription* extra) {
    std::vector<UpstreamSpec> specs;
    if (extra) specs.push_back(specOf(*extra));
    if (Api* api = node.api()) {
        api->forwardedSubscriptions(&node.node(), [&](Subscription& sub) {
            if (sub.path == local && sub.access == level) specs.push_back(specOf(sub));
            return true;
        });
    }
    return unionOf(specs);
}

void UpstreamCache::narrowed(RemoteContext node, const std::string& rest, std::string_view localPath, Access level) {
    UpstreamSpec want = wanted(node, std::string(localPath), level, nullptr);
    uint32_t interval;
    {
        MutexGuard guard(mutex_);
        Upstream* u = find(rest, level);
        if (!u) return;
        want.snapshot = want.snapshot || !u->blind;
        if (u->spec == want) return;
        u->spec = want;
        // In flight: its reply sees the new spec and asks again.
        if (u->subscribing || !u->ready) return;
        u->subscribing = true;
        interval = u->interval;
    }
    if (!send(node, rest, level, interval, true)) unsent(rest, level);
}

// A renewal the link refused, the subscription it replaces already ended:
// renew() tries again within 2 s.
void UpstreamCache::unsent(std::string_view rest, Access level) {
    MutexGuard guard(mutex_);
    Upstream* u = find(rest, level);
    if (!u) return;
    u->subscribing = false;
    u->stale = true;
}

bool UpstreamCache::sent(std::string_view rest, Access level, UpstreamSpec& out) const {
    MutexGuard guard(mutex_);
    for (const auto& u : upstreams_) {
        if (u->rest != rest || u->level != level) continue;
        out = u->sent;
        return true;
    }
    return false;
}

bool UpstreamCache::liveOn(const DatagramEndpoint& by, const PeerAddress& from) const {
    MutexGuard guard(mutex_);
    for (const auto& u : upstreams_) {
        if (u->ready && u->routeE == &by && u->routeP == from) return true;
    }
    // The mirror's held old route, until its renewal on the new route
    // delivers (docs/DESIGN.md section 14.3).
    for (const auto& h : mirrorOldRoutes_) {
        if (h.endpoint == &by && h.peer == from) return true;
    }
    return false;
}

// Ends the subscription a renewal replaces. Without a copy to compare, its
// answer tells of a gap: a remote that restarted, too quickly to be seen
// offline, had none to end.
void UpstreamCache::endRenewed(RemoteContext node, const RemoteRoute& r, const std::string& path,
                               const std::string& rest, Access level) {
    bool blind = false;
    {
        MutexGuard guard(mutex_);
        if (Upstream* u = find(rest, level)) blind = u->blind;
    }
    if (!blind) return unsubscribeAt(node, r.endpoint, r.peer, path, level);
    Query unsub;
    unsub.ceiling = level;
    r.endpoint->request(
        r.peer, Op::Unsubscribe, path, std::string_view(),
        [node, rest, level](Status s, JsonVariantConst body) {
            Api* api = node.api();
            if (!api || s != Status::Ok || !body.is<int>() || body.as<int>() != 0) return;
            MutexGuard guard(api->mutex());
            std::string localPath = node.localPath() + rest;
            api->forwardedSubscriptions(&node.node(), [&](Subscription& sub) {
                if (sub.path == localPath && sub.access == level && !sub.waiting && sub.changes) sub.missed = true;
                return true;
            });
        },
        unsub, node.timeoutMs(), &node.node());
}

bool UpstreamCache::send(RemoteContext node, const std::string& rest, Access level, uint32_t interval, bool renew) {
    RemoteRoute r;
    if (!node.route(r)) return false;
    std::string path = node.remotePathOf(rest);
    if (renew) endRenewed(node, r, path, rest, level);
    UpstreamSpec spec;
    uint32_t call = 0;
    {
        MutexGuard guard(mutex_);
        if (Upstream* u = find(rest, level)) {
            if (!++calls_) ++calls_;
            u->call = call = calls_;
            u->sent = u->spec;
            spec = u->spec;
        }
    }
    // Only what the local subscribers need (keys, depth): a whole tree
    // would cost the remote, the link and this node's heap.
    Query q;
    q.interval = interval;
    q.keys = spec.keys;
    q.exclude = spec.exclude;
    q.depth = spec.depth;
    q.snapshot = spec.snapshot;
    q.ceiling = level;  // the remote filters as for these subscribers
    bool sent = r.endpoint->request(
        r.peer, Op::Subscribe, path, std::string_view(),
        [node, rest, level, call](Status s, JsonVariantConst body) {
            node.upstream().answered(node, rest, level, s, body, call);
        },
        q, node.timeoutMs(), &node.node());
    if (sent) {
        // The route the subscribe in flight went on becomes the one
        // relayChange() takes notifications from once its answer arrives; until
        // then the old route stays (docs/DESIGN.md section 14.3). Not on a
        // refusal: the old route's subscription may still be the one the device
        // holds.
        MutexGuard guard(mutex_);
        if (Upstream* u = find(rest, level)) {
            u->pendingE = r.endpoint;
            u->pendingP = r.peer;
        }
    }
    return sent;
}

void UpstreamCache::answered(RemoteContext node, const std::string& rest, Access level, Status s,
                             JsonVariantConst body, uint32_t call) {
    Api* api = node.api();
    if (!api) return;
    bool again = false;
    uint32_t interval = 0;
    std::vector<HeldRoute> unsubOld;
    {
        // Lock order: the API, then this cache.
        MutexGuard apiGuard(api->mutex());
        MutexGuard guard(mutex_);
        Upstream* u = find(rest, level);
        if (!u) {
            // Released while subscribing: drop the subscription it made. On
            // a timeout too: the remote may have taken it and its answer been
            // lost on the way back (the channel drops frames), and then
            // nothing else would undo it; the remote's cap would fill with
            // subs outliving the last local subscriber (the 2026-12-06 reload
            // run). Unsubscribing here rather than at the release keeps the
            // unsubscribe behind the subscribe it undoes, and sends one. An
            // unsubscribe for a subscription the remote never took costs it
            // nothing.
            RemoteRoute r;
            if ((s == Status::Ok || s == Status::Timeout) && node.route(r))
                unsubscribeAt(node, r.endpoint, r.peer, node.remotePathOf(rest), level);
            return;
        }
        // One released while it was asked for, and subscribed to again since:
        // the answer to come is the last subscribe's (its unsubscribe would
        // end that one too).
        if (call && call != u->call) return;
        u->subscribing = false;
        // The remote may have taken the subscription even when this answer
        // does not leave it ready: the answer can be lost on the way back
        // (the channel drops frames), or the heap refused the copy it did
        // send. Both are caught below when the entry is erased without any
        // subscriber left.
        bool remoteTook = (s == Status::Ok);
        // A copy of the remote's state takes about twice its text: only
        // above the heap floor; else as if the remote were busy (kept stale,
        // tried again soon).
        JsonDocument noRoom;
        if (s == Status::Ok && !heapAbove(2 * measureJson(body), Pool::Large)) {
            noRoom["error"] = "busy";
            noRoom["reason"] = "low_memory";
            noRoom["path"] = node.remotePathOf(rest);
            noRoom["message"] = "not enough memory for the remote's state";
            s = Status::Busy;
            body = noRoom.as<JsonVariantConst>();
        }
        bool wasReady = u->ready;
        bool changedCopy = false;
        bool reshaped = false;  // the copy now holds more or less, not newer state
        bool missed = false;    // renewed after a gap, without the state
        if (s == Status::Ok) {
            // Without a snapshot there is no state to compare: what was
            // missed isn't known, only that something may have been.
            missed = wasReady && u->stale && !u->sent.snapshot;
            reshaped = wasReady && u->copySpec != u->sent;
            // Compared in place: two serialized copies of a large state could
            // exhaust a fragmented heap.
            changedCopy = !wasReady || (!reshaped && u->sent.snapshot && u->copy.as<JsonVariantConst>() != body);
            u->copy.set(body);
            u->copy.shrinkToFit();  // set() keeps the pool of the biggest state seen
            u->copySpec = u->sent;
            u->blind = !u->sent.snapshot;
            u->ready = true;
            u->stale = false;
            // The renewed subscription has delivered on the new route: take
            // notifications from there and drop what the old route held
            // (docs/DESIGN.md section 14.3).
            if (u->pendingE) {
                u->routeE = u->pendingE;
                u->routeP = u->pendingP;
            }
            // The renewal has delivered on the new route: drop every held
            // old route except the one it just took over.
            for (const auto& h : u->oldRoutes) {
                if (h.endpoint != u->routeE || !(h.peer == u->routeP)) unsubOld.push_back(h);
            }
            u->oldRoutes.clear();
        } else if (wasReady) {
            u->stale = true;  // keep the copy and the subscribers; retry soon
        }

        std::string localPath = node.localPath() + rest;
        std::string remoteBase = node.remotePath() == "/" ? std::string() : node.remotePath();
        std::string localBase = node.localPath();
        bool anyLeft = false, stillWaiting = false;
        JsonVariantConst copy = u->copy.as<JsonVariantConst>();
        api->forwardedSubscriptions(&node.node(), [&](Subscription& sub) {
            if (sub.path != localPath || sub.access != level) return true;
            if (sub.waiting) {
                if (s == Status::TooLarge && u->sent.snapshot && !sub.snapshot) {
                    // It didn't ask for the state: subscribed without, below.
                    stillWaiting = true;
                    anyLeft = true;
                    return true;
                }
                if (s == Status::Ok && !covers(u->copySpec, specOf(sub))) {
                    // Joined while a narrower request was in flight: next one.
                    stillWaiting = true;
                    anyLeft = true;
                    return true;
                }
                if (s == Status::Ok) {
                    JsonWriter w(sub.waiting->begin(Status::Ok));
                    if (sub.snapshot) {
                        writeSnapshot(w, copy, sub);
                    } else {
                        w.null();
                    }
                    detail::finishBody(*sub.waiting, w, sub.path);
                } else {
                    writeMapped(*sub.waiting, s, body, localBase, remoteBase);
                }
                sub.waiting->release();
                sub.waiting = nullptr;
                api->pendingDone();
                if (s != Status::Ok) return false;
            } else if (s == Status::Ok && wasReady && changedCopy && sub.changes) {
                // Renewed after the remote changed without telling us (it
                // restarted, or notifications were lost): send the whole state.
                notifyChange(sub, [&](JsonWriter& w) { writeSnapshot(w, copy, sub); });
            }
            // Its next notification says so ("overflow"), and it reads again.
            if (missed && sub.changes) sub.missed = true;
            anyLeft = true;
            return true;
        });
        if (s != Status::Ok && anyLeft) {
            // What the refused one asked for is no longer needed: the others'
            // subscription, given up for the wider one, is taken again at once
            // rather than asking for the same in 2 s, for ever.
            UpstreamSpec left = wanted(node, localPath, level, nullptr);
            if (s == Status::TooLarge && !left.snapshot) u->blind = true;
            need(*u, left);
            if (u->spec != u->sent) {
                u->subscribing = true;
                interval = u->interval;
                again = true;
            }
        }
        if (!anyLeft && !u->ready) {
            for (size_t i = 0; i < upstreams_.size(); i++) {
                if (upstreams_[i].get() == u) {
                    upstreams_.erase(upstreams_.begin() + static_cast<std::ptrdiff_t>(i));
                    break;
                }
            }
            // The remote may have taken the subscription already — its
            // answer lost on the way back, or a copy the heap refused — so
            // release it best effort, or it outlives the gateway's interest
            // in it and fills the remote's cap (the 2026-12-06 run's 11
            // no_answer timeouts). An unsubscribe for a subscription the
            // remote never took costs it nothing.
            RemoteRoute r;
            if ((remoteTook || s == Status::Timeout) && node.route(r))
                unsubscribeAt(node, r.endpoint, r.peer, node.remotePathOf(rest), level);
            return;
        }
        // The subscribers' needs changed while it was in flight.
        if (s == Status::Ok && (stillWaiting || u->spec != u->sent)) {
            u->subscribing = true;
            interval = u->interval;
            again = true;
        }
    }
    for (const auto& h : unsubOld) {
        if (node.node().hasRoute(h.endpoint, h.peer)) unsubscribeAt(node, h.endpoint, h.peer, node.remotePathOf(rest), level);
    }
    if (again && !send(node, rest, level, interval, true)) unsent(rest, level);
}

bool UpstreamCache::relayChange(RemoteContext node, const DatagramEndpoint& by, const PeerAddress& from,
                                std::string_view rest, Access level, JsonVariantConst patch, bool lost) {
    Api* api = node.api();
    if (!api) return false;
    MutexGuard apiGuard(api->mutex());
    MutexGuard guard(mutex_);
    Upstream* u = find(rest, level);
    if (!u || !u->ready) return false;
    // Its subscription lives on one route: a change from another one is the
    // same change arriving twice while a switch settles -- the device held
    // both subscriptions for a moment, and both routes' notifications pass
    // the route-in-use test as it moves (docs/DESIGN.md section 14.3: taken
    // from the route in use only, so a change isn't delivered twice). The
    // copy already holds the first one's; renew() takes the state again.
    if (u->routeE && (u->routeE != &by || u->routeP != from)) return true;
    // Changes lost on the device's side: the copy is renewed within 2 s, its
    // subscribers getting the state if it differs. What came is relayed.
    if (lost) u->stale = true;
    // Only within the budget (docs/DESIGN.md section 15): else the change
    // isn't relayed, and the subscription is renewed soon, its subscribers
    // getting the whole state if it differs.
    Reservation room = memoryBudget().reserve(2 * measureJson(patch), 0, false, true, Pool::Large);
    if (!room) {
        u->stale = true;  // renewed within 2 s
        return true;
    }
    if (u->copySpec.snapshot) mergeJson(u->copy.as<JsonVariant>(), patch);
    std::string localPath = node.localPath() + std::string(rest);
    api->forwardedSubscriptions(&node.node(), [&](Subscription& sub) {
        if (sub.path != localPath || sub.access != level || sub.waiting || !sub.changes) return true;
        if (!patch.is<JsonObjectConst>()) {
            notifyChange(sub, [&](JsonWriter& w) { w.variant(patch); });
        } else if (hasChanges(patch, depthOf(sub), &sub)) {
            notifyChange(sub, [&](JsonWriter& w) { writeChanges(w, patch, depthOf(sub), &sub); });
        }
        return true;
    });
    return true;
}

void UpstreamCache::released(RemoteContext node, const std::string& rest, Access level) {
    bool found = false;
    std::vector<HeldRoute> oldRoutes;
    {
        MutexGuard guard(mutex_);
        for (size_t i = 0; i < upstreams_.size(); i++) {
            if (upstreams_[i]->rest != rest || upstreams_[i]->level != level) continue;
            found = upstreams_[i]->ready;  // still subscribing: answered() unsubscribes
            oldRoutes = upstreams_[i]->oldRoutes;  // held while a renewal is in flight
            upstreams_.erase(upstreams_.begin() + static_cast<std::ptrdiff_t>(i));
            break;
        }
    }
    RemoteRoute r;
    if (found && node.route(r)) {
        unsubscribeAt(node, r.endpoint, r.peer, node.remotePathOf(rest), level);
        for (const auto& h : oldRoutes) {
            if ((h.endpoint != r.endpoint || !(h.peer == r.peer)) && node.node().hasRoute(h.endpoint, h.peer))
                unsubscribeAt(node, h.endpoint, h.peer, node.remotePathOf(rest), level);
        }
    }
}

}  // namespace detail
}  // namespace tesser
