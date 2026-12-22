// Change tracking, subscriptions and events (docs/DESIGN.md section 11).
#include <string.h>

#include <algorithm>

#include "tesser/api.h"
#include "tesser/budget.h"
#include "tesser/call.h"
#include "tesser/detail/forwarded.h"
#include "tesser/detail/lazy_patch.h"
#include "tesser/remote.h"

namespace tesser {

namespace {

constexpr uint32_t kNotifyBackoffMs = 50;      // a notification put off, first wait
constexpr uint32_t kNotifyBackoffMaxMs = 2000;  // and longest
// Tries the heap refuses in a row (at 0, 50, 150 and 350 ms) before an
// object's notification goes as an empty patch with "overflow".
constexpr uint8_t kNotifyMemoryTries = 4;

// Registry of live APIs, so an EventNode can find the tree it belongs to.
// Registration is a lock-free push: APIs are often globals, constructed
// before any mutex in another translation unit is guaranteed to exist.
std::atomic<Api*> g_apis{nullptr};

Mutex& apisMutex() { return detail::treeWalkMutex(); }

bool findPath(const Object& o, const Node* target, std::string& path) {
    for (const Node* c = o.first(); c; c = c->next()) {
        size_t len = path.size();
        path += '/';
        path += c->name();
        if (c == target) return true;
        if (c->type() == NodeType::Object && findPath(static_cast<const Object&>(*c), target, path)) return true;
        path.resize(len);
    }
    return false;
}

bool inList(std::string_view list, std::string_view name) {
    size_t pos = 0;
    while (pos <= list.size()) {
        size_t comma = list.find(',', pos);
        if (comma == std::string_view::npos) comma = list.size();
        std::string_view item = list.substr(pos, comma - pos);
        while (!item.empty() && item.front() == ' ') item.remove_prefix(1);
        while (!item.empty() && item.back() == ' ') item.remove_suffix(1);
        if (item == name) return true;
        pos = comma + 1;
    }
    return false;
}

bool passesFilter(const Subscription& sub, std::string_view name) {
    if (!sub.keys.empty() && !inList(sub.keys, name)) return false;
    if (!sub.exclude.empty() && inList(sub.exclude, name)) return false;
    return true;
}

void changesIn(const Object& o, uint32_t since, uint32_t now, int depth, const Subscription* top,
               const detail::RenderOptions& options, detail::LazyPatch& lp, JsonWriter& w) {
    if (depth <= 0) return;
    for (const Node* c = o.first(); c; c = c->next()) {
        if (!detail::hasValue(*c)) continue;
        if (c->type() == NodeType::Remote && !options.remotes) continue;
        if (c->readAccess() > options.access) continue;
        if (top && !passesFilter(*top, c->name())) continue;
        if (c->type() == NodeType::Object) {
            if (!lp.enter(c->name())) continue;
            changesIn(static_cast<const Object&>(*c), since, now, depth - 1, nullptr, options, lp, w);
            lp.leave();
        } else if (detail::isLeaf(*c) && changedSince(c->generation(), since, now)) {
            lp.key(c->name());
            detail::writeLeaf(w, *c, options);
        }
    }
}

// The level needed to read the node at `path`, its ancestors' included. A
// path leaving the local tree (below a remote node) stops at its last local
// node.
Access readNeed(const Object& root, std::string_view path) {
    Access need = Access::Public;
    detail::walkObjects(root, path, [&need](const Node& n) {
        if (n.readAccess() > need) need = n.readAccess();
        return true;
    });
    return need;
}

// Appends the closing of a notification envelope: the level of a
// subscription made with one ("sub@user"), so the gateway that made it
// knows which of its subscriptions it is for.
void closeEnvelope(std::string& msg, bool overflow, Access ceiling) {
    if (ceiling < Access::Admin) {
        msg += ",\"as\":\"";
        msg += toString(ceiling);
        msg += '"';
    }
    if (overflow) msg += ",\"overflow\":true";
    msg += '}';
}

}  // namespace

// ---- registry ---------------------------------------------------------------

Api::Api() : Object("") {
    remoteHooks_.reset(new RemoteHooks());
    Api* head = g_apis.load();
    do {
        nextApi_ = head;
    } while (!g_apis.compare_exchange_weak(head, this));
}

Api::~Api() {
    {
        MutexGuard guard(mutex_);
        for (Node* n : retired_) delete n;
        retired_.clear();
        for (Subscription& s : subs_) {
            if (s.waiting) s.waiting->release();
        }
        subs_.clear();
    }
    {
        MutexGuard guard(queueMutex_);
        for (QueuedRequest* q : queue_) {
            q->reply->release();
            delete q;
        }
        queue_.clear();
    }
    MutexGuard guard(apisMutex());
    Api* self = this;
    if (g_apis.compare_exchange_strong(self, nextApi_)) return;
    // Not the head (a push may have happened meanwhile): unlink in place.
    for (Api* p = g_apis.load(); p; p = p->nextApi_) {
        if (p->nextApi_ == this) {
            p->nextApi_ = nextApi_;
            break;
        }
    }
}

Api* Api::owner(const Node& node, std::string& path) {
    // Without any API's lock: trees only grow, by appends published whole
    // (Node::next_), so a walk sees a consistent tree. A caller holding its
    // own API's lock (an event's first emit()) mustn't take another's.
    MutexGuard guard(apisMutex());
    for (Api* a = g_apis.load(); a; a = a->nextApi_) {
        path.clear();
        if (&node == a) return a;
        if (findPath(*a, &node, path)) return a;
    }
    path.clear();
    return nullptr;
}

bool Api::changed(std::string_view path) {
    MutexGuard guard(mutex_);
    Node* node = detail::walkObjects(*this, path, [](const Node&) { return true; });
    if (!node) return false;
    node->changed();
    return true;
}

// ---- subscriptions ----------------------------------------------------------

Status Api::subscriptionAllowed(Subscriber* subscriber) const {
    MutexGuard guard(mutex_);
    if (subs_.size() >= config_.maxSubscriptions) return Status::Busy;
    size_t mine = 0;
    for (const Subscription& s : subs_) {
        if (s.subscriber == subscriber) mine++;
    }
    return mine >= config_.maxSubscriptionsPerClient ? Status::Busy : Status::Ok;
}

Status Api::evictChangesOnly(Subscriber* subscriber, std::string_view clientPath, const Query& query) {
    MutexGuard guard(mutex_);
    // Already held, identically (the dedup addSubscription applies):
    // the re-send adds nothing, so evicting would lose a changes-only
    // sub for nothing. Same identity as the dedup: client path, ceiling
    // and every option that shapes the notifications.
    for (const Subscription& s : subs_) {
        std::string_view have = s.wirePath.empty() ? std::string_view(s.path) : std::string_view(s.wirePath);
        if (s.subscriber != subscriber || have != clientPath || s.ceiling != query.ceiling) continue;
        if (std::string_view(s.keys) != query.keys || std::string_view(s.exclude) != query.exclude
            || s.depth != query.depth || s.interval != query.interval || s.changes != query.changes
            || s.events != query.events || std::string_view(s.eventHint) != query.eventHint
            || s.remotes != query.remotes) {
            continue;
        }
        return Status::Ok;
    }
    for (size_t i = subs_.size(); i > 0;) {
        --i;
        if (subs_[i].subscriber == subscriber && subs_[i].changes && !subs_[i].events) {
            std::vector<Subscription> gone;
            gone.push_back(std::move(subs_[i]));
            subs_.erase(subs_.begin() + static_cast<std::ptrdiff_t>(i));
            subscriptionsRemoved(gone, false);
            // Tell the victim's subscriber, in order, before the incoming
            // sub's snapshot reply (the caller renders it next): the path
            // it lost, as it knew it, so it can poll or re-subscribe once
            // a slot frees (docs/DESIGN.md section 11). Under the API lock,
            // as every notification; a refused frame leaves `missed`, so
            // the next notification carries "overflow" and it re-reads.
            std::string wire = gone.front().wirePath.empty() ? gone.front().path : gone.front().wirePath;
            if (wire.empty()) wire = "/";
            std::string msg;
            bool built = false;
            {
                StringSink sink(msg, 0, true);
                JsonWriter w(sink);
                w.beginObject();
                w.key("op");
                w.string("evicted");
                w.key("path");
                w.string(wire);
                built = w.ok() && !sink.lowMemory;
            }
            if (built) {
                closeEnvelope(msg, false, gone.front().ceiling);
                if (!subscriber->notifyOwned(std::move(msg), Delivery::Reliable)) subscriber->missed = true;
            }
            return Status::Ok;
        }
    }
    return Status::Busy;
}

void Api::addSubscription(Subscription&& sub) {
    MutexGuard guard(mutex_);
    // A second subscribe by the same subscriber identical to one it holds
    // adds nothing (docs/DESIGN.md section 11): it would notify twice per
    // change. Identical is the path and level removeSubscriptions() matches
    // on, so a single unsubscribe ends it, and every option that shapes the
    // notifications: one path with other options is another subscription
    // (TesserUI's events stream at / beside a page's subscription at /).
    std::string_view clientPath = sub.wirePath.empty() ? std::string_view(sub.path) : std::string_view(sub.wirePath);
    for (const Subscription& s : subs_) {
        std::string_view have = s.wirePath.empty() ? std::string_view(s.path) : std::string_view(s.wirePath);
        if (s.subscriber != sub.subscriber || have != clientPath || s.ceiling != sub.ceiling) continue;
        if (s.keys != sub.keys || s.exclude != sub.exclude || s.depth != sub.depth || s.interval != sub.interval
            || s.changes != sub.changes || s.events != sub.events || s.eventHint != sub.eventHint
            || s.remotes != sub.remotes) {
            continue;
        }
        // Already subscribed. A forwarded subscribe waiting for the remote's
        // snapshot resolves its own request here: the subscription already
        // held carries the client's interest, and the snapshot answers it.
        if (sub.waiting) {
            JsonWriter w(sub.waiting->begin(Status::Ok));
            w.null();
            detail::finishBody(*sub.waiting, w, sub.path);
            sub.waiting->release();
            sub.waiting = nullptr;
            pendingDone();
        }
        return;
    }
    sub.since = currentGeneration();
    subs_.push_back(std::move(sub));
}

size_t Api::removeSubscriptions(Subscriber* subscriber, std::string_view path, Access ceiling) {
    MutexGuard guard(mutex_);
    std::vector<Subscription> gone;
    for (size_t i = 0; i < subs_.size();) {
        const Subscription& s = subs_[i];
        std::string_view clientPath = s.wirePath.empty() ? std::string_view(s.path) : std::string_view(s.wirePath);
        if (s.subscriber == subscriber && clientPath == path && s.ceiling == ceiling) {
            gone.push_back(std::move(subs_[i]));
            subs_.erase(subs_.begin() + static_cast<std::ptrdiff_t>(i));
        } else {
            i++;
        }
    }
    subscriptionsRemoved(gone, false);
    return gone.size();
}

void Api::subscriptionsRemoved(std::vector<Subscription>& gone, bool clientGone) {
    for (Subscription& g : gone) {
        if (g.waiting) {
            if (!clientGone) writeError(*g.waiting, Status::NotFound, g.path, "unsubscribed before the remote answered");
            g.waiting->release();
            g.waiting = nullptr;
            pendingDone();
        }
    }
    for (const Subscription& g : gone) {
        if (!g.forwarded) continue;
        // Upstream subscriptions are per path and level.
        bool used = false;
        for (const Subscription& s : subs_) {
            used = used || (s.forwarded && s.node == g.node && s.path == g.path && s.access == g.access);
        }
        if (used) {
            // The others may need less: the upstream subscription narrows.
            static_cast<RemoteNode*>(g.node)->narrowed(g.path, g.access);
        } else {
            static_cast<RemoteNode*>(g.node)->released(g.path, g.access);
        }
    }
}

void Api::forwardedSubscriptions(const Node* node, const std::function<bool(Subscription&)>& fn) {
    MutexGuard guard(mutex_);
    for (size_t i = 0; i < subs_.size();) {
        if (subs_[i].forwarded && subs_[i].node == node && !fn(subs_[i])) {
            subs_.erase(subs_.begin() + static_cast<std::ptrdiff_t>(i));
        } else {
            i++;
        }
    }
}

void Api::tokensChanged() {
    MutexGuard guard(mutex_);
    tokenGeneration_++;
    // Each client's level, asked once; admin for those whose level doesn't
    // come from the check.
    std::vector<std::pair<Subscriber*, Access>> levels;
    auto levelOf = [&levels](Subscriber* s) {
        for (const auto& l : levels) {
            if (l.first == s) return l.second;
        }
        return Access::Admin;
    };
    for (const Subscription& s : subs_) {
        bool seen = false;
        for (const auto& l : levels) seen = seen || l.first == s.subscriber;
        Access level = Access::Admin;
        if (!seen && s.subscriber->recheckLevel(level)) levels.emplace_back(s.subscriber, level);
    }
    // Subscriptions keep the level they were made at: those above the new
    // one end, as when a line signs out.
    std::vector<Subscription> gone;
    std::vector<Subscriber*> lowered;
    for (size_t i = 0; i < subs_.size();) {
        Subscriber* s = subs_[i].subscriber;
        if (subs_[i].access <= levelOf(s)) {
            i++;
            continue;
        }
        if (std::find(lowered.begin(), lowered.end(), s) == lowered.end()) lowered.push_back(s);
        gone.push_back(std::move(subs_[i]));
        subs_.erase(subs_.begin() + static_cast<std::ptrdiff_t>(i));
    }
    subscriptionsRemoved(gone, false);
    for (Subscriber* s : lowered) s->levelLowered();
}

std::shared_ptr<Api::ParkedSubscriber> Api::parkSubscriber(Subscriber* subscriber,
                                                         const std::shared_ptr<detail::Forwarded>& call) {
    auto ticket = std::make_shared<ParkedSubscriber>();
    ticket->subscriber = subscriber;
    ticket->call = call;
    parked_.push_back(ticket);
    return ticket;
}

bool Api::takeParkedSubscriber(const std::shared_ptr<ParkedSubscriber>& ticket) {
    if (!ticket || ticket->cancelled) return false;
    for (size_t i = 0; i < parked_.size(); i++) {
        if (parked_[i].get() != ticket.get()) continue;
        parked_.erase(parked_.begin() + static_cast<std::ptrdiff_t>(i));
        return true;
    }
    return false;
}

bool Api::hasParkedSubscriber(const Subscriber* subscriber) const {
    MutexGuard guard(mutex_);
    for (const auto& ticket : parked_) {
        if (!ticket->cancelled && ticket->subscriber == subscriber) return true;
    }
    return false;
}

void Api::dropSubscriber(Subscriber* subscriber) {
    {
        // Queued requests from this client can't be answered any more. One
        // that runQueued() took out already runs under the API lock, taken
        // below: it is over before the client can be destroyed.
        MutexGuard guard(queueMutex_);
        for (size_t i = 0; i < queue_.size();) {
            if (queue_[i]->request.subscriber == subscriber) {
                queue_[i]->reply->release();
                delete queue_[i];
                queue_.erase(queue_.begin() + static_cast<std::ptrdiff_t>(i));
            } else {
                i++;
            }
        }
    }
    MutexGuard guard(mutex_);
    for (size_t i = 0; i < parked_.size();) {
        if (parked_[i]->subscriber != subscriber) {
            i++;
            continue;
        }
        std::shared_ptr<ParkedSubscriber> ticket = parked_[i];
        parked_.erase(parked_.begin() + static_cast<std::ptrdiff_t>(i));
        ticket->cancelled = true;
        if (auto call = ticket->call.lock()) call->cancel();
    }
    std::vector<Subscription> gone;
    for (size_t i = 0; i < subs_.size();) {
        if (subs_[i].subscriber == subscriber) {
            gone.push_back(std::move(subs_[i]));
            subs_.erase(subs_.begin() + static_cast<std::ptrdiff_t>(i));
        } else {
            i++;
        }
    }
    subscriptionsRemoved(gone, true);
}

size_t Api::subscriptionCount() const {
    MutexGuard guard(mutex_);
    return subs_.size();
}

size_t Api::subscriptionsOf(const Subscriber* subscriber) const {
    MutexGuard guard(mutex_);
    size_t n = 0;
    for (const Subscription& s : subs_) n += s.subscriber == subscriber;
    return n;
}

void Api::dropSubscriptionsLocked(const Node& node) {
    std::vector<Subscription> gone;
    for (size_t i = 0; i < subs_.size();) {
        if (subs_[i].node == &node) {
            gone.push_back(std::move(subs_[i]));
            subs_.erase(subs_.begin() + static_cast<std::ptrdiff_t>(i));
        } else {
            i++;
        }
    }
    subscriptionsRemoved(gone, false);
}

bool Api::subscribedLocked(const Node& node) const {
    for (const Subscription& s : subs_) {
        if (s.node == &node) return true;
    }
    return false;
}

void Api::retire(Node* node) {
    if (yielded_) {
        retired_.push_back(node);
    } else {
        delete node;
    }
}

void Api::poll() { poll(millis32()); }

void Api::poll(uint32_t nowMs) {
    runQueued();
    MutexGuard guard(mutex_);
    if (!yielded_ && !retired_.empty()) {
        for (Node* n : retired_) delete n;
        retired_.clear();
    }
    if (persistHook_) persistHook_(*this, nowMs);
    if (subs_.empty()) return;
    if (nowMs - lastWatchMs_ >= config_.watchIntervalMs) {
        lastWatchMs_ = nowMs;
        sampleWatched(*this);
    }
    for (Subscription& sub : subs_) {
        if (!sub.forwarded) flush(sub, nowMs);
    }
}

void Api::sampleWatched(Node& node) {
    if (node.type() == NodeType::Object) {
        for (Node* c = static_cast<Object&>(node).first(); c; c = c->next()) sampleWatched(*c);
        return;
    }
    NodeMeta::Extra* m = node.meta_ ? node.meta_->extra() : nullptr;
    if (node.type() != NodeType::Value || !node.watched() || !m) return;
    HashSink sink;
    JsonWriter w(sink);
    static_cast<ValueNode&>(node).write(w);
    if (m->hashed && m->hash != sink.hash) node.changed();
    m->hash = sink.hash;
    m->hashed = true;
}

void Api::flush(Subscription& sub, uint32_t nowMs) {
    if (!sub.changes) return;  // events only
    if (sub.interval && nowMs - sub.lastFlushMs < sub.interval) return;
    if (sub.backoffMs && static_cast<int32_t>(nowMs - sub.retryAtMs) < 0) return;
    uint32_t gen = currentGeneration();
    if (gen == sub.since) return;
    if (gen - sub.since > kGenerationHorizon) {
        // Undelivered for long: the window is narrowed, so stamps a lap old
        // can't fall into it. What is older is sent no more, and "overflow"
        // tells the client to re-read.
        sub.since = gen - kGenerationHorizon;
        sub.subscriber->missed = true;
    }

    // Put off: `since` stays, so the changes go with a later flush, merged
    // with newer ones; not at the next poll() but after a wait that grows,
    // rather than build the same notification every few milliseconds
    // while it can't go (docs/DESIGN.md section 15).
    auto putOff = [&] {
        sub.backoffMs = sub.backoffMs ? std::min<uint32_t>(sub.backoffMs * 2, kNotifyBackoffMaxMs) : kNotifyBackoffMs;
        sub.retryAtMs = nowMs + sub.backoffMs;
    };
    // Under the floor, even a small one waits: its allocations, unchecked
    // under 256 bytes, are what aborts on a heap taken by something else.
    if (!heapAbove(0)) {
        putOff();
        return;
    }

    // Rendered straight into the envelope (no separate body to copy), and
    // refused, to be tried again at the next flush, if the heap can't hold
    // it: an abort would take the device down.
    std::string_view wire = sub.wirePath.empty() ? std::string_view(sub.path) : std::string_view(sub.wirePath);
    auto writeHead = [&](JsonWriter& m) {
        m.beginObject();
        m.key("op");
        m.string("change");
        m.key("path");
        m.string(wire.empty() ? std::string_view("/") : wire);
        m.key("body");
    };
    std::string msg;
    {
        StringSink head(msg, 0, true);
        JsonWriter m(head);
        writeHead(m);
        if (head.lowMemory) {
            putOff();
            return;
        }
    }
    StringSink sink(msg, 0, true);
    JsonWriter w(sink);
    bool any = false;
    const Node& n = *sub.node;
    detail::RenderOptions options;
    options.remotes = sub.remotes;
    options.access = sub.access;
    if (n.type() == NodeType::Object) {
        detail::LazyPatch lp(w);
        int depth = sub.depth < 0 || sub.depth > config_.maxDepth ? config_.maxDepth : sub.depth;
        changesIn(static_cast<const Object&>(n), sub.since, gen, depth, &sub, options, lp, w);
        any = lp.finish();
    } else if (detail::isLeaf(n) && changedSince(n.generation(), sub.since, gen)) {
        detail::writeLeaf(w, n, options);
        any = true;
    }
    // The heap can't hold this one. Put off a few times, for a dip to pass;
    // then, for an object, an empty patch goes instead, with "overflow", and
    // the client re-reads (its get streams in pieces). A change larger than
    // any block the heap will have -- a long list, rendered whole into the
    // patch -- otherwise waited for ever, its client hearing nothing. A single
    // value has no empty patch: its subscription keeps waiting.
    auto refused = [&] {
        if (sub.memoryRefusals < kNotifyMemoryTries) sub.memoryRefusals++;
        if (sub.memoryRefusals < kNotifyMemoryTries || n.type() != NodeType::Object) {
            putOff();
            return;
        }
        std::string().swap(msg);  // the refused one's bytes go first
        StringSink small(msg, 0, true);
        JsonWriter m(small);
        writeHead(m);
        m.beginObject();
        m.endObject();
        if (small.lowMemory || !growFor(msg, msg.size() + 48)) {
            putOff();
            return;
        }
        sub.subscriber->missed = false;  // this one says it
        closeEnvelope(msg, true, sub.ceiling);
        if (sub.subscriber->notifyOwned(std::move(msg), Delivery::Reliable)) {
            sub.since = gen;
            sub.lastFlushMs = nowMs;
            sub.backoffMs = 0;
            sub.memoryRefusals = 0;
        } else {
            sub.subscriber->missed = true;
            putOff();
        }
    };
    if (sink.lowMemory) {
        refused();
        return;
    }
    if (!any) {
        sub.since = gen;
        sub.memoryRefusals = 0;
        return;
    }
    // Room for the envelope's end, through the accountant: a string the
    // sink grew to its exact size would otherwise double for one more byte
    // (libstdc++), unchecked.
    if (!growFor(msg, msg.size() + 48)) {
        refused();
        return;
    }
    sub.memoryRefusals = 0;
    bool overflow = sub.subscriber->missed.exchange(false);
    closeEnvelope(msg, overflow, sub.ceiling);
    if (sub.subscriber->notifyOwned(std::move(msg), Delivery::Reliable)) {
        sub.since = gen;
        sub.lastFlushMs = nowMs;
        sub.backoffMs = 0;
    } else {
        // Not advancing `since` makes a later flush resend these changes,
        // merged with newer ones.
        sub.subscriber->missed = true;
        putOff();
    }
}

// ---- events -----------------------------------------------------------------

void Api::emitEvent(std::string_view path, const std::function<void(JsonWriter&)>& write,
                    const std::function<bool(const Subscription&)>& accept, const Node* node) {
    MutexGuard guard(mutex_);
    if (subs_.empty()) return;
    // Under the floor, not even a small event goes: its allocations
    // (buffers under 256 bytes, the shared message, the lists below) would
    // live on what is left, which the network stack can take whole in a
    // burst. The subscribers it was for are marked missed.
    bool room = heapAbove(0);

    auto render = [&](JsonWriter& w, std::string_view wire) {
        w.beginObject();
        w.key("op");
        w.string("event");
        w.key("path");
        w.string(wire.empty() ? std::string_view("/") : wire);
        w.key("body");
        if (write) {
            write(w);
        } else {
            w.null();
        }
    };
    std::string base;
    StringSink sink(base, 0, true);  // guarded: refused on a short heap
    JsonWriter w(sink);
    bool built = false;
    if (room) {
        render(w, path);
        built = w.ok();
    }

    Access need = readNeed(*this, path);

    // One message per variant (level, overflow, path), shared by every
    // subscriber it goes to, with its bytes counted while any of them holds it.
    struct Held {
        std::string text;
        Reservation bytes;
    };
    struct Variant {
        Access ceiling;
        bool overflow;
        std::string wire;  // empty: the event's own path
        std::shared_ptr<const std::string> message;
    };
    std::vector<Variant> variants;
    auto messageFor = [&](Access ceiling, bool overflow,
                          std::string_view wire) -> std::shared_ptr<const std::string> {
        for (const Variant& v : variants) {
            if (v.ceiling == ceiling && v.overflow == overflow && v.wire == wire) return v.message;
        }
        if (!room) return nullptr;
        auto held = std::make_shared<Held>();
        if (wire.empty()) {
            if (!built || !growFor(held->text, base.size() + 48)) return nullptr;
            held->text = base;
        } else {
            StringSink alt(held->text, 0, true);
            JsonWriter aw(alt);
            render(aw, wire);
            if (!aw.ok() || !growFor(held->text, held->text.size() + 48)) return nullptr;
        }
        closeEnvelope(held->text, overflow, ceiling);
        held->bytes = memoryBudget().reserve(held->text.capacity(), 0, false, false);
        std::shared_ptr<const std::string> m(held, &held->text);
        variants.push_back(Variant{ceiling, overflow, std::string(wire), m});
        return m;
    };

    // Once per client and level: a gateway holding subscriptions at two
    // levels gets the event for each.
    struct Notified {
        Subscriber* subscriber;
        Access ceiling;
        std::string wire;
    };
    std::vector<Notified> notified;
    for (const Subscription& sub : subs_) {
        if (!sub.events || sub.waiting || sub.access < need) continue;
        if (accept && !accept(sub)) continue;
        if (!sub.eventHint.empty() && node && !(node->meta() && node->meta()->hint(sub.eventHint.c_str()))) continue;
        // The subscription's path must be a prefix of the event's, at a
        // segment boundary, within its depth and key filter.
        std::string_view ev(path);
        std::string_view sp(sub.path);
        if (ev.size() < sp.size() || ev.compare(0, sp.size(), sp) != 0) continue;
        std::string_view after = ev.substr(sp.size());
        std::string_view rest = after;
        if (!rest.empty() && rest.front() != '/') continue;
        if (!rest.empty()) {
            rest.remove_prefix(1);
            size_t slash = rest.find('/');
            std::string_view first = rest.substr(0, slash);
            if (!passesFilter(sub, first)) continue;
            int segments = 1;
            for (char c : rest) segments += c == '/';
            if (sub.depth >= 0 && segments > sub.depth) continue;
        }
        if (!room) {
            sub.subscriber->missed = true;
            continue;
        }
        std::string wireBuf;
        std::string_view wire;  // empty: the event's own path
        if (!sub.wirePath.empty()) {
            wireBuf = sub.wirePath;
            wireBuf.append(after.data(), after.size());
            wire = wireBuf;
        }
        bool seen = false;
        for (const auto& n : notified) {
            seen = seen || (n.subscriber == sub.subscriber && n.ceiling == sub.ceiling && n.wire == wire);
        }
        if (seen) continue;
        notified.push_back(Notified{sub.subscriber, sub.ceiling, std::string(wire)});

        bool overflow = sub.subscriber->missed.exchange(false);
        std::shared_ptr<const std::string> msg = messageFor(sub.ceiling, overflow, wire);
        if (!msg || !sub.subscriber->notifyShared(msg, Delivery::Reliable)) sub.subscriber->missed = true;
    }
}

void EventNode::emitWith(const std::function<void(JsonWriter&)>& write) {
    Api* api = api_.load(std::memory_order_acquire);
    if (!api) {
        // Two tasks may emit first at once: each finds the path into its
        // own string, and the first to take the lock publishes it.
        std::string path;
        api = Api::owner(*this, path);
        if (!api) return;
        MutexGuard guard(api->mutex());
        if (!api_.load(std::memory_order_relaxed)) {
            path_.reset(new char[path.size() + 1]);
            memcpy(path_.get(), path.c_str(), path.size() + 1);
            api_.store(api, std::memory_order_release);
        }
    }
    api->emitEvent(std::string_view(path_.get()), write, nullptr, this);
}

void EventNode::emit() { emitWith(nullptr); }

void EventNode::emit(JsonVariantConst payload) {
    emitWith([payload](JsonWriter& w) { w.variant(payload); });
}

}  // namespace tesser
