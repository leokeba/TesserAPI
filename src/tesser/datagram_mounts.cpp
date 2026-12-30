#include "tesser/datagram.h"

#include <stdio.h>
#include <stdlib.h>

#include "tesser/api.h"
#include "tesser/remote.h"

// The remote nodes routed through a datagram endpoint, and the nodes it
// mounts for peers that announce themselves (detail::Mounter, docs/DESIGN.md
// section 14.1).

namespace tesser {
namespace detail {

void Mounter::addRemote(RemoteNode* remote) {
    MutexGuard guard(ep_.mutex_);
    for (RemoteNode* r : remotes_) {
        if (r == remote) return;
    }
    remotes_.push_back(remote);
}

void Mounter::routeAdded(RemoteNode* remote, const PeerAddress& peer) {
    MutexGuard guard(ep_.mutex_);
    const PeerTable::Peer* p = ep_.peers_.find(peer);
    if (p && p->advertised) {
        remote->setAdvertisedSchema(p->schemaHash);
        remote->setProtocol(p->protocol);
    }
    // What this endpoint knows of the peer holds for the new route too.
    if (p && p->known) remote->setRouteOnline(&ep_, peer, p->online, p->online ? p->heardMs : 0);
}

void Mounter::removeRemote(RemoteNode* remote) {
    for (;;) {
        {
            MutexGuard guard(ep_.mutex_);
            unlistLocked(remote);
            if (!pinnedLocked(remote)) return;
        }
        // Another task is calling the node (it is out of remotes_ now, so
        // no new call starts): its destruction waits for the call to end.
        unpinned_.take(10);
    }
}

void Mounter::unlistLocked(const RemoteNode* remote) {
    for (size_t i = 0; i < remotes_.size(); i++) {
        if (remotes_[i] == remote) {
            remotes_.erase(remotes_.begin() + static_cast<std::ptrdiff_t>(i));
            return;
        }
    }
}

bool Mounter::pinnedLocked(const RemoteNode* node) const {
    for (const RemoteNode* p : pinned_) {
        if (p == node) return true;
    }
    return false;
}

bool Mounter::pinned(const RemoteNode* node) const {
    MutexGuard guard(ep_.mutex_);
    return pinnedLocked(node);
}

void Mounter::detachAll() {
    for (RemoteNode* r : remotes_) r->detach(&ep_);
    remotes_.clear();
}

void Mounter::Pinned::all() {
    if (nodes.empty() && !scratch_ && !mounter_.pinScratchBusy_) {
        nodes.swap(mounter_.pinScratch_);
        mounter_.pinScratchBusy_ = scratch_ = true;
    }
    for (RemoteNode* r : mounter_.remotes_) add(r);
}

void Mounter::Pinned::add(RemoteNode* node) {
    nodes.push_back(node);
    mounter_.pinned_.push_back(node);
}

Mounter::Pinned::~Pinned() {
    if (nodes.empty() && !scratch_) return;
    bool any = !nodes.empty();
    {
        MutexGuard guard(mounter_.ep_.mutex_);
        std::vector<RemoteNode*>& pinned = mounter_.pinned_;
        for (RemoteNode* n : nodes) {
            for (size_t i = 0; i < pinned.size(); i++) {
                if (pinned[i] == n) {
                    pinned.erase(pinned.begin() + static_cast<std::ptrdiff_t>(i));
                    break;
                }
            }
        }
        if (scratch_) {
            nodes.clear();
            nodes.swap(mounter_.pinScratch_);
            mounter_.pinScratchBusy_ = false;
        }
    }
    if (any) mounter_.unpinned_.give();
}

void Mounter::mountPeers(Object& parent, uint32_t mirrorIntervalMs) {
    MutexGuard guard(ep_.mutex_);
    for (auto& m : mounts_) {
        if (m.first == &parent) {
            m.second = mirrorIntervalMs;
            return;
        }
    }
    mounts_.emplace_back(&parent, mirrorIntervalMs);
}

void Mounter::peerSeen(const PeerAddress& peer, std::string_view name, uint32_t schemaHash,
                                const PeerAddress& device, uint8_t protocol, size_t maxMessage, std::string_view group) {
    {
        MutexGuard guard(ep_.mutex_);
        for (SeenPeer& s : seen_) {
            if (s.peer == peer) {  // coalesce repeated announcements
                s.name.assign(name.data(), name.size());
                s.schemaHash = schemaHash;
                s.device = device;
                s.protocol = protocol;
                s.maxMessage = maxMessage;
                s.group.assign(group.data(), group.size());
                return;
            }
        }
        seen_.push_back(
            SeenPeer{peer, std::string(name), schemaHash, device, protocol, maxMessage, std::string(group)});
    }
    ep_.wake();
}

void Mounter::markOnline(const PeerAddress& peer, bool online) {
    uint32_t now = ep_.now();
    MutexGuard guard(ep_.mutex_);
    if (online) ep_.peers_.learn(peer, now);
    for (RemoteNode* r : remotes_) r->setRouteOnline(&ep_, peer, online, now);
}

namespace {

// "-75f303", the last three bytes of its device's address (or its own):
// added to a peer's name that is taken or empty. "" for a short address.
std::string nameSuffix(const PeerAddress& peer, const PeerAddress& device) {
    const PeerAddress& a = device.length ? device : peer;
    char text[8] = "";
    if (a.length >= 3) {
        const uint8_t* b = a.bytes + a.length - 3;
        snprintf(text, sizeof(text), "-%02x%02x%02x", b[0], b[1], b[2]);
    }
    return text;
}

// A node name from an advertised name: characters names can't hold become
// '-', and leading or trailing dashes go.
std::string nodeName(std::string_view advertised) {
    std::string n;
    for (char c : advertised) {
        bool ok = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '_' ||
                  c == '-' || c == '.';
        n += ok ? c : '-';
    }
    while (!n.empty() && n.front() == '-') n.erase(n.begin());
    while (!n.empty() && n.back() == '-') n.pop_back();
    return n;
}

}  // namespace

bool Mounter::applySeen() {
    std::vector<SeenPeer> seen;
    {
        MutexGuard guard(ep_.mutex_);
        seen.swap(seen_);
    }
    for (const SeenPeer& s : seen) apply(s);
    return !seen.empty();
}

void Mounter::apply(const SeenPeer& seen) {
    std::vector<std::pair<Object*, uint32_t>> mounts;
    // The device: a NowTP address is its MAC; other links advertise it.
    const PeerAddress& device = seen.device.length || ep_.kind_ != TransportKind::NowTP ? seen.device : seen.peer;
    Pinned routed(*this);  // nodes with a route through the peer
    {
        MutexGuard guard(ep_.mutex_);
        uint32_t now = ep_.now();
        PeerTable::Peer& k = ep_.peers_.learn(seen.peer, now);
        if (device.length) k.device = device;
        k.maxMessage = seen.maxMessage;
        for (RemoteNode* r : remotes_) {
            if (!r->hasRoute(&ep_, seen.peer)) continue;
            r->setRouteOnline(&ep_, seen.peer, true, now);
            r->setAdvertisedSchema(seen.schemaHash);
            r->setProtocol(seen.protocol);
            r->setGroup(seen.group);
            routed.add(r);
        }
        ep_.peers_.setAdvertised(seen.peer, seen.schemaHash, seen.protocol);
        mounts = mounts_;
    }
    if (!ep_.api_) return;
    MutexGuard apiGuard(ep_.api_->mutex());
    for (RemoteNode* r : routed.nodes) {
        // A node declared with this address learns the device it reaches.
        if (device.length && !r->device().length) r->setDevice(device);
        // A mounted peer that left the group loses its route here. Checked
        // at each announcement, not only when the node's group changes:
        // another endpoint it is mounted through may have heard first.
        if (r->autoMounted() && !admits(seen.peer, r->device(), r->name(), seen.group)) recheck_ = true;
    }
    for (auto& m : mounts) mount(*m.first, m.second, seen, device);
}

// Under the API lock.
void Mounter::mount(Object& parentRef, uint32_t mirrorMs, const SeenPeer& seen, const PeerAddress& device) {
    Object* parent = &parentRef;
    // A parent mounts each device once: the first transport to announce it
    // mounts it, and the others add their routes to that node.
    // A peer re-advertising under a new name (a reflash, say) renames its
    // auto-mounted node instead of leaving the old name mounted beside
    // nothing; a name taken by another node keeps the old one. One mounted
    // with its address for want of its name keeps it once the name is free:
    // the device that had it may come back, and two devices must not trade
    // paths.
    auto renameIfNeeded = [&](RemoteNode* r) {
        if (!r->autoMounted()) return;
        std::string desired = nodeName(seen.name);
        if (desired.empty() || desired == r->name() || desired + nameSuffix(seen.peer, device) == r->name()) return;
        Node* taken = parent->child(desired);
        if (taken && taken != r) return;
        r->rename(desired);
        r->changed();
    };
    for (const Node* c = parent->first(); c; c = c->next()) {
        if (c->type() != NodeType::Remote) continue;
        auto* r = const_cast<RemoteNode*>(static_cast<const RemoteNode*>(c));
        if (r->hasRoute(&ep_, seen.peer)) {
            renameIfNeeded(r);
            return;
        }
        if (device.length && r->device() == device) {
            // A node the application declared takes every route; one
            // mounted for a peer, only those this endpoint's group takes.
            if (r->autoMounted() && !admits(seen.peer, device, seen.name, seen.group)) return;
            // Bounded however many addresses announce the device (over UDP
            // the device is what the peer says): an offline route makes
            // room, else the address isn't added.
            if (!ep_.options_.maxRoutesPerNode || r->routeCount(&ep_) < ep_.options_.maxRoutesPerNode) {
                r->addRoute(ep_, seen.peer, true);
            } else if (!r->replaceOfflineRoute(ep_, seen.peer)) {
                return;
            }
            r->setAdvertisedSchema(seen.schemaHash);
            r->setProtocol(seen.protocol);
            r->setGroup(seen.group);
            renameIfNeeded(r);
            return;
        }
    }
    if (!admits(seen.peer, device, seen.name, seen.group)) {
        MutexGuard guard(ep_.mutex_);
        ep_.stats_.filtered++;
        return;
    }
    // Named after the peer; when that is taken or empty, the last three bytes
    // of its device's address (or its own) are added.
    std::string name = nodeName(seen.name);
    if (name.empty() || parent->child(name)) {
        std::string suffix = nameSuffix(seen.peer, device);
        name = name.empty() && !suffix.empty() ? suffix.substr(1) : name + suffix;
    }
    if (name.empty() || parent->child(name)) return;
    if (!roomToMount()) return;
    RemoteNode& node = parent->add(new RemoteNode(std::move(name), ep_, seen.peer, "/"));
    node.markRouteAdvertised(&ep_, seen.peer);
    node.setAutoMounted();
    node.setDevice(device);
    node.setGroup(seen.group);
    if (mirrorMs) node.mirror(mirrorMs);
    node.changed();  // subscribers of the parent see the new key
}

bool Mounter::admits(const PeerAddress& peer, const PeerAddress& device, std::string_view name,
                     std::string_view group) {
    std::string mine;
    DatagramEndpoint::MountFilter filter;
    {
        MutexGuard guard(ep_.mutex_);
        mine = ep_.group_;
        filter = ep_.mountFilter_;
    }
    // Without a group of its own, a node takes every peer of its networks, but
    // not of a tunnel's: a VPN may hold everything its owner has.
    bool in = mine.empty() ? ep_.interfaceOf(peer) != NetInterface::Tunnel : groupsMeet(mine, group);
    DatagramEndpoint::Announced a{peer, device, name, group, in};
    return filter ? filter(a) : a.inGroup;
}

bool Mounter::takeRecheck() {
    bool r = recheck_;
    recheck_ = false;
    return r;
}

bool Mounter::refilter() {
    if (!ep_.api_) return false;
    std::vector<std::pair<Object*, uint32_t>> mounts;
    {
        MutexGuard guard(ep_.mutex_);
        mounts = mounts_;
    }
    bool retry = false;
    Api& api = *ep_.api_;
    MutexGuard apiGuard(api.mutex());
    for (auto& m : mounts) {
        Object* parent = m.first;
        for (Node* c = parent->first(); c;) {
            Node* n = c;
            c = c->next();
            if (n->type() != NodeType::Remote) continue;
            auto* r = static_cast<RemoteNode*>(n);
            if (!r->autoMounted() || !r->routeCount(&ep_)) continue;
            PeerAddress peer;
            for (const RemoteNode::Route& route : r->routes()) {
                if (route.endpoint == &ep_) {
                    peer = route.peer;
                    break;
                }
            }
            if (admits(peer, r->device(), r->name(), r->group())) continue;
            // This endpoint's routes go; the node goes with its last one.
            // Not while a relayed transfer or another task holds it: the
            // next process() tries again.
            if (r->relays()) {
                retry = true;
                continue;
            }
            bool last = r->onlyThrough(&ep_);
            {
                MutexGuard guard(ep_.mutex_);
                if (pinnedLocked(r)) {
                    retry = true;
                    continue;
                }
                unlistLocked(r);
                ep_.stats_.filtered++;
            }
            if (last) api.dropSubscriptionsLocked(*r);
            ep_.calls_.cancel(r);
            r->detach(&ep_);
            if (last) {
                // As an evicted node: a reply that let go of the API lock
                // may still stand on it (Api::retire()).
                parent->unlink(r);
                api.retire(r);
            }
        }
    }
    return retry;
}

// Under the API lock: room for one more node mounted for a peer
// (Options::maxMounted). Past it, the node that was heard longest ago among
// those nothing uses is evicted: mounted here, offline, reached through this
// endpoint only (no other endpoint's task holds it), and without a
// subscription, a call in flight, a relayed transfer or a task calling it
// (pinned) (docs/DESIGN.md section 14.1).
bool Mounter::roomToMount() {
    if (!ep_.options_.maxMounted) return true;
    std::vector<std::pair<Object*, uint32_t>> mounts;
    {
        MutexGuard guard(ep_.mutex_);
        mounts = mounts_;
    }
    size_t count = 0;
    Object* evictParent = nullptr;
    RemoteNode* evict = nullptr;
    uint32_t evictHeard = 0;
    for (auto& m : mounts) {
        for (Node* c = m.first->first(); c; c = c->next()) {
            if (c->type() != NodeType::Remote) continue;
            auto* r = static_cast<RemoteNode*>(c);
            if (!r->autoMounted() || !r->routeCount(&ep_)) continue;
            count++;
            if (r->online() || !r->onlyThrough(&ep_) || r->relays() || ep_.calls_.has(r) || ep_.api_->subscribedLocked(*r) ||
                pinned(r)) {
                continue;
            }
            uint32_t heard = r->lastHeardMs();
            if (!evict || static_cast<int32_t>(heard - evictHeard) < 0) {
                evict = r;
                evictParent = m.first;
                evictHeard = heard;
            }
        }
    }
    if (count < ep_.options_.maxMounted) return true;
    if (!evict) {
        MutexGuard guard(ep_.mutex_);
        ep_.stats_.unmounted++;
        return false;
    }
    {
        // Out of remotes_ first, so no call into it starts any more: unless
        // one started since (another task's process()), it goes now. Only a
        // concurrent task trips the refusal below: the loop skips pinned
        // nodes and this thread pins none between the loop and here (the
        // announcing apply()'s Pinned was filled before mount()), so no host
        // case reaches it deterministically.
        MutexGuard guard(ep_.mutex_);
        if (pinnedLocked(evict)) {
            ep_.stats_.unmounted++;
            return false;
        }
        unlistLocked(evict);
    }
    // A reply that let go of the API lock may still stand on it: it leaves
    // this endpoint now, and is destroyed once no reply has (Api::retire()).
    evictParent->unlink(evict);
    ep_.calls_.cancel(evict);
    evict->detach(&ep_);
    ep_.api_->retire(evict);
    MutexGuard guard(ep_.mutex_);
    ep_.stats_.evicted++;
    return true;
}

}  // namespace detail

bool DatagramEndpoint::setGroup(std::string_view groups) {
    if (!validGroups(groups)) return false;
    {
        MutexGuard guard(mutex_);
        if (group_ == groups) return true;
        group_.assign(groups.data(), groups.size());
        refilter_ = true;
    }
    wake();
    return true;
}

std::string DatagramEndpoint::group() const {
    MutexGuard guard(mutex_);
    return group_;
}

void DatagramEndpoint::setMountFilter(MountFilter fn) {
    {
        MutexGuard guard(mutex_);
        mountFilter_ = std::move(fn);
        refilter_ = true;
    }
    wake();
}

void DatagramEndpoint::refilterMounts() {
    {
        MutexGuard guard(mutex_);
        refilter_ = true;
    }
    wake();
}

}  // namespace tesser
