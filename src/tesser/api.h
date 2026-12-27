#pragma once

#include <stddef.h>
#include <stdint.h>

#include <atomic>
#include <cstddef>
#include <functional>
#include <memory>
#include <string>
#include <vector>

#include "tesser/call.h"
#include "tesser/budget.h"
#include "tesser/node.h"
#include "tesser/platform.h"
#include "tesser/request.h"

namespace tesser {

class RemoteHooks;
struct PeerAddress;
enum class PeerLoss : uint8_t;

struct Config {
    size_t maxRequestBody = 4096;  // bytes of request text a transport accepts
    size_t maxResponse = 8192;     // bytes, for transports that buffer responses
    uint8_t maxDepth = 16;         // deepest level rendered or patched
    uint32_t deferTimeoutMs = 10000;
    uint8_t maxPending = 4;  // deferred calls in flight
    uint8_t maxSubscriptions = 16;          // in total
    uint8_t maxSubscriptionsPerClient = 4;  // per Subscriber
    uint32_t watchIntervalMs = 200;         // sampling period for watch()ed values
    // Queued mode (docs/DESIGN.md section 9): requests wait in a queue and run
    // in poll(), in the application's task, instead of in the transport's.
    bool queued = false;
    uint8_t maxQueued = 8;
    // A file transfer that has moved no bytes for this long is taken over by
    // the next one to the same path (its client went quiet without going
    // away). 0: never.
    uint32_t transferIdleMs = 30000;
};

// One client's interest in a subtree (see docs/DESIGN.md section 11).
struct Subscription {
    Subscriber* subscriber = nullptr;
    Node* node = nullptr;  // the subscribed node: never removed while subscribed
    std::string path;      // normalized, "" for the root
    // The path reported to the client when it differs from path: a loopback
    // subscription served from this node's tree through a peer (docs/DESIGN.md
    // section 14.1). Empty: path.
    std::string wirePath;
    std::string keys;
    std::string exclude;
    int depth = Query::kUnlimited;
    uint32_t interval = 0;
    bool changes = true;
    bool events = true;
    std::string eventHint;  // only events whose node has this ui hint; empty: all
    bool remotes = true;
    uint32_t since = 0;  // generation of the last flush
    uint32_t lastFlushMs = 0;
    // A notification put off (no memory for it, or the subscriber refused
    // it) waits backoffMs, from 50 ms doubling to 2 s, before it is built
    // again; 0 when the last one went.
    uint32_t backoffMs = 0;
    uint32_t retryAtMs = 0;
    // Tries in a row whose notification the heap couldn't hold. At
    // kNotifyMemoryTries, an object's goes as an empty patch with
    // "overflow" instead, and the client re-reads (docs/DESIGN.md
    // section 11, "Failure").
    uint8_t memoryRefusals = 0;
    // Changes of this one were lost: its next change says "overflow".
    // Subscriber::missed goes with the client's next notification, perhaps
    // an event's or another path's, whose client reads that path again.
    bool missed = false;
    // Forwarded below a remote node (docs/DESIGN.md section 14): the remote
    // node relays its changes; poll() leaves it alone.
    bool forwarded = false;
    bool snapshot = true;
    Access access = Access::Admin;  // the client's level: what notifications may include
    // The level the client asked to act at ("sub@user", docs/DESIGN.md
    // section 13.1): its notifications carry it as "as", and only an unsub
    // at the same level ends it. Admin: none.
    Access ceiling = Access::Admin;
    Reply* waiting = nullptr;  // detached reply awaiting the remote's snapshot
};

class Storage;
class FileTransfer;
class RemoteNode;
class TransferHolder;
class Api;
namespace detail {
class Forwarded;
void handleNested(Api& api, const Request& request, Reply& reply);
}

// Decides whether a client may perform an operation on a node. Consulted for
// the target of every request, and for every node a patch touches.
using Authorizer = std::function<bool(const Client& client, Op op, const Node& node)>;

// Gives the access level of a token presented by a client (HTTP and
// WebSocket: "Authorization: Bearer" or ?token=; lines and datagram peers:
// an "auth" envelope); empty when it presented none. `client` is who
// presents it, as far as its transport knows (transport, address, device),
// before its level is decided: a check can open a device without accounts
// to some clients and not to others. See Api::authenticate().
using TokenCheck = std::function<Access(std::string_view token, const Client& client)>;
// Whether a presented secret (a token, a password's hash) equals the
// expected one, in a time that depends only on their lengths, not on how
// much of a guess was right: a client timing replies can't find a token a
// byte at a time. For TokenCheck implementations; the library's own
// comparisons use it.
bool secretEquals(std::string_view presented, std::string_view expected);

// A set to apply at a network time (Query::at), checked and waiting for
// it (docs/DESIGN.md section 10.1.3): what Api::setScheduler()'s scheduler
// holds and gives back to Api::applyTimed(). A copy of everything: the
// client that sent it may be gone by then.
struct TimedWrite {
    std::string path;  // as requested
    std::string body;  // JSON
    uint64_t at = 0;   // network time, µs
    // Who wrote it, at the level it had (a gateway's ceiling applied): its
    // device goes to writer tracking (Api::trackWriter()) when it is applied.
    Client client;
    bool persist = true;  // Query::persist
};

namespace authorizers {
// Anyone may read and subscribe; writes and actions need an authenticated
// client (HTTP/WebSocket bearer token, trusted NowTP peer, serial line).
inline Authorizer readOnlyUnlessAuthenticated() {
    return [](const Client& c, Op op, const Node&) { return op != Op::Set || c.authenticated; };
}
// Every request needs an authenticated client.
inline Authorizer authenticatedOnly() {
    return [](const Client& c, Op, const Node&) { return c.authenticated; };
}
}  // namespace authorizers

// The root of the tree and the request handler. All requests run under one
// recursive mutex; see docs/DESIGN.md section 9.
class Api : public Object {
public:
    Api();
    ~Api() override;

    Config& config() { return config_; }
    const Config& config() const { return config_; }

    // Handles a request and completes `reply` (or detaches it for a deferred
    // action). Thread-safe.
    void handle(const Request& request, Reply& reply);

    Mutex& mutex() { return mutex_; }

    // The device this API runs on (docs/DESIGN.md section 14.1), shown as
    // "id" at the root of the schema (not hashed) and in the HTTP server's
    // mDNS record: the station MAC on target, or what setDeviceId() set
    // (a node reached by its soft-AP MAC, tests). False when unknown.
    void setDeviceId(const uint8_t mac[6]);
    bool deviceId(uint8_t mac[6]) const;
    // "c8f09ef4a67c"; empty when unknown.
    std::string deviceIdHex() const;

    // The client whose request is being handled, for setters, actions and
    // validators that want to know who writes (its transport, address and
    // device); null outside a request. Valid under the API lock, until the
    // handler returns.
    const Client* currentClient() const { return current_; }

    // ---- writers (docs/DESIGN.md section 14.4) -----------------------------
    // What a tracked node does when the device that last wrote it is lost:
    // `node` is the tracked node, `reason` why its writer was lost. Called
    // under the API lock.
    using WriterLost = std::function<void(Node& node, PeerLoss reason)>;
    // Tracks who writes `node` (an object: as one unit, anything below it).
    // A set that changes it, whatever path it was made to (the node, below
    // it, or a patch above it), records its client's device
    // (Client::device), or none for a client without one (local, HTTP,
    // serial). Through a gateway, that is the gateway's device. Then
    // writerLost() of that device calls `release`. Tracking a node again
    // replaces its release. Untrack a node before removing it from the tree.
    void trackWriter(Node& node, WriterLost release);
    void untrackWriter(Node& node);
    // A write that doesn't come through a set on the node (an action's
    // handler writing state, a task of the application): records the
    // current client's device for the tracked nodes at, above or below
    // `node`, or none outside a request or for a client without a device.
    void wrote(Node& node);
    // The device that last wrote tracked `node`: false when none, or when it
    // isn't tracked.
    bool writerOf(const Node& node, PeerAddress& device) const;
    // `device` is gone (watchDevices(), TesserKIT's peers.onDeviceLost()):
    // calls the release of every tracked node it last wrote, which then has
    // no writer. Takes the API lock.
    void writerLost(const PeerAddress& device, PeerLoss reason);

    // ---- timed sets (docs/DESIGN.md section 10.1.3) ------------------------
    // Takes a timed set (Query::at) whose access and value were checked, to
    // apply it at its time with applyTimed(): TesserKIT's clock queues it.
    // Answers Ok (taken), Timeout (its time is past: the client gets
    // timeout, reason late), Busy (no room) or NotAllowed (no clock, or not
    // synchronized). Called under the API lock: it only queues. Without a
    // scheduler, timed sets are refused (not_allowed).
    using Scheduler = std::function<Status(TimedWrite&& write)>;
    void setScheduler(Scheduler fn);
    bool hasScheduler() const;
    // Under the API lock (the request handler).
    const Scheduler& scheduler() const { return scheduler_; }
    // Applies a timed set now, as the client that sent it: checked again
    // (the tree may have changed), its writer recorded, saved unless it
    // wasn't to be. Takes the API lock. The status of the set.
    Status applyTimed(const TimedWrite& write);

    // Deferred calls in flight.
    int pending() const { return pending_.load(); }

    // Marks the node at `path` changed (see Node::changed()). Returns false
    // if there is no such node.
    bool changed(std::string_view path);

    // Delivers change notifications and samples watch()ed values. Call it
    // regularly (from loop(), or let startTask() do it); it does nothing
    // while nobody is subscribed. `nowMs` is a millisecond clock.
    void poll();
    void poll(uint32_t nowMs);

#if defined(ESP_PLATFORM)
    // Runs poll() every periodMs in a FreeRTOS task.
    bool startTask(uint32_t periodMs = 20, uint32_t stackSize = 4096, unsigned priority = 3);
#endif

    // What this Api's remote nodes tell the application, and their route
    // order (docs/DESIGN.md section 14.3): its own, beside the process-wide
    // RemoteNode hooks. Any task.
    RemoteHooks& remoteHooks() { return *remoteHooks_; }

    // Access control (docs/DESIGN.md section 13). Without an authorizer,
    // everything is allowed.
    void authorize(Authorizer fn);
    const Authorizer& authorizer() const { return authorizer_; }

    // Token authentication (docs/DESIGN.md section 13): transports that carry
    // tokens ask `fn` for each client's level, under the API lock. Without
    // it, only a transport's own token (HttpServer::setToken) authenticates.
    void authenticate(TokenCheck fn);
    // The same, for a check that doesn't look at the client.
    void authenticate(std::function<Access(std::string_view token)> fn);
    void authenticate(std::nullptr_t) { authenticate(TokenCheck()); }
    // The level the check gives `token` presented by `client`; Public
    // without a check. Without a client: as a local one's.
    Access tokenAccess(std::string_view token, const Client& client) const;
    Access tokenAccess(std::string_view token) const { return tokenAccess(token, Client()); }
    // The check's answers changed: a token revoked (signing everyone out,
    // an account removed, a password or role changed) or an account created.
    // Every client whose level came from the check is checked again with the
    // token it presented: its subscriptions made above its new level end
    // (a WebSocket or an HTTP stream that loses some is closed), and its
    // next request or file chunk is at the new level (docs/DESIGN.md
    // section 13.4). Any task.
    void tokensChanged();
    // Moves with every tokensChanged(): a transport that keeps a client's
    // level (a WebSocket's, from its handshake) asks the check again when it
    // did.
    uint32_t tokenGeneration() const { return tokenGeneration_.load(); }

    // Persistence (docs/DESIGN.md section 12): values and objects marked
    // persist() are saved to `storage` by poll(), debounceMs after the last
    // change to one of them, one record per top-level node; a change
    // rewrites only the records it touched. A record holds only the values
    // that differ from their defaults: what they were when persistence()
    // (or, for nodes declared since, load()) was first called. So declare
    // the tree first, then call persistence() and load().
    void persistence(Storage& storage, uint32_t debounceMs = 2000);
    // Called with each stored record older than the current version (see
    // persistVersion()), before it is applied: `record` is its top-level
    // node's name, `version` the version it was stored under (0: before
    // versions), `value` the record itself, which the migration may change
    // (rename keys, drop values equal to an old default). False drops the
    // record.
    using Migration = std::function<bool(std::string_view record, uint32_t version, JsonVariant value)>;
    // The version of the stored state's shape, stored with it, and how to
    // bring older state up to it. load() and restore() run `migrate` on
    // older records, then save them all under `version`. Before load().
    void persistVersion(uint32_t version, Migration migrate = nullptr);
    // Applies the stored records. Unknown keys and invalid values are skipped
    // with a warning. Returns false if nothing was stored.
    bool load();
    // Saves every record now. Returns false on a storage error.
    bool save();
    // The whole persisted state as one JSON document (the records under
    // their names, and "@version" when persistVersion() set one), secrets
    // included: a backup. Unlike the records, it holds every value, defaults
    // included, so restoring it gives exactly that state. Measured first, so
    // the text is allocated once at its size.
    std::string persistedState();
    // Same, with the text's bytes reserved from the byte budget before it is
    // allocated (docs/DESIGN.md section 15), kept in `held` while the caller
    // uses it: false, and `out` empty, without room.
    bool persistedState(std::string& out, Reservation& held);
    // Applies a document like persistedState()'s (a backup), leniently like
    // load(): what doesn't fit the tree is skipped and its path added to
    // `skipped`. An older one goes through the migration first. What is
    // applied is marked changed, then everything is saved. BadRequest if it
    // doesn't parse, Internal if saving failed.
    Status restore(std::string_view json, std::vector<std::string>* skipped = nullptr);

    // Removes every subscription of a client. Transports call it when a
    // connection closes and before destroying a Subscriber.
    void dropSubscriber(Subscriber* subscriber);
    // A deferred read parked while it waits on a peer (docs/DESIGN.md section
    // 14.1): the client's Subscriber must stay alive until the ask's answer
    // takes the ticket, and dropSubscriber() cancels the parked call if it
    // goes first. Under the API lock: parkSubscriber(), takeParkedSubscriber().
    // hasParkedSubscriber(): any task (transports' idle subscriber cleanup).
    struct ParkedSubscriber {
        Subscriber* subscriber = nullptr;
        std::weak_ptr<detail::Forwarded> call;
        bool cancelled = false;
    };
    std::shared_ptr<ParkedSubscriber> parkSubscriber(Subscriber* subscriber,
                                                     const std::shared_ptr<detail::Forwarded>& call);
    bool takeParkedSubscriber(const std::shared_ptr<ParkedSubscriber>& ticket);
    bool hasParkedSubscriber(const Subscriber* subscriber) const;
    size_t subscriptionCount() const;
    // Whether a subscription is on `node`, or forwarded below it (a remote
    // node). Under the API lock.
    bool subscribedLocked(const Node& node) const;
    // Ends the subscriptions on `node`, or forwarded below it, as a node
    // about to be removed (an unmounted peer, docs/DESIGN.md section 14.1).
    // Under the API lock.
    void dropSubscriptionsLocked(const Node& node);
    // How many subscriptions `subscriber` holds. Any task.
    size_t subscriptionsOf(const Subscriber* subscriber) const;
    // The link lost a notification it had taken for `subscriber`: the next
    // change of each of its subscriptions says "overflow".
    void changesLost(const Subscriber* subscriber);

    // Used by the request handler and EventNode.
    // Status::Ok, or Busy when a limit is reached.
    Status subscriptionAllowed(Subscriber* subscriber) const;
    // Frees one of `subscriber`'s changes-only subscriptions (changes true,
    // events false) for an events-only one at the per-client cap: the most
    // recent goes first, and `subscriber` is sent an "evicted" frame naming
    // the victim's path. Ok when one went; Busy when there is none to give.
    // A re-send identical to a subscription `subscriber` already holds
    // (client path and options, as addSubscription dedups on) needs no
    // slot: Ok without evicting, so the dedup adds nothing for nothing.
    Status evictChangesOnly(Subscriber* subscriber, std::string_view clientPath, const Query& query);
    void addSubscription(Subscription&& sub);
    // Samples the watch()ed values at and below `node`, marking those that
    // changed since the last sample. A subscription samples its subtree
    // before its snapshot, so the snapshot is the baseline.
    void sampleWatched(Node& node);
    // The subscriptions of `subscriber` to `path` made at `ceiling`.
    size_t removeSubscriptions(Subscriber* subscriber, std::string_view path, Access ceiling = Access::Admin);
    // Sends an event to the subscriptions it concerns; with `accept`, only
    // to those it accepts (a remote node's events, docs/DESIGN.md section 14).
    // `node`: the event's own, for subscriptions that keep only events with a
    // ui hint (null for a relayed event: those go to them unfiltered).
    void emitEvent(std::string_view path, const std::function<void(JsonWriter&)>& write,
                   const std::function<bool(const Subscription&)>& accept = nullptr, const Node* node = nullptr);

    // Calls fn for each forwarded subscription to `node`, under the API lock;
    // fn returns false to remove the subscription. Used by RemoteNode.
    void forwardedSubscriptions(const Node* node, const std::function<bool(Subscription&)>& fn);
    // Finds the API whose tree holds `node`, and the node's path.
    static Api* owner(const Node& node, std::string& path);
    // Whether `path` reaches a remote node (it or below it): a request there
    // may wait on a peer (HttpServer serves those off its task).
    bool belowRemote(std::string_view path) const;

    // Used by Call/Pending.
    bool pendingBegin();
    void pendingDone() { pending_.fetch_sub(1); }

    // Used by FileTransfer, under the API lock: the file node at request.path
    // that the client may transfer (op Get: download, Set: upload), or null
    // with the error written to `reply`. `notFile` is set, with nothing
    // written, when the path resolves to another kind of node. The temporary
    // list and array elements on the path move to `elements`: an element's
    // file node lives as long as they do. With `remote`, a path below a
    // remote node that the client may transfer is null with nothing written,
    // and `remote` set: the transfer is relayed (docs/DESIGN.md section 14).
    struct RemoteTarget {
        RemoteNode* node = nullptr;
        std::string rest;  // the path below it
        std::string base;  // the full local path
        Access level = Access::Admin;  // the client's: the most the remote grants it
    };
    FileNode* fileNode(const Request& request, Reply& reply, bool& notFile,
                       std::vector<std::unique_ptr<Node>>& elements, RemoteTarget* remote = nullptr);
    // Used by FileTransfer and FileRelay, under the API lock: one transfer
    // per path (a relay claims a peer's key). A claim held by a transfer idle
    // for Config::transferIdleMs is taken over.
    bool claimTransfer(std::string_view path, TransferHolder* holder);
    void releaseTransfer(std::string_view path);
    // Whether a file transfer, local or relayed (docs/DESIGN.md sections
    // 4.6 and 14), is under way: in a call, or one that has moved bytes
    // within Config::transferIdleMs. An abandoned one doesn't count. For
    // optional work that would compete with it for the heap (TesserKIT's
    // automatic release check). Any task.
    bool transferring() const;

    // Under the API lock. A handler that lets go of the lock mid-reply
    // (docs/DESIGN.md section 9) brackets the release with these; a node
    // unlinked from the tree meanwhile goes to retire(), which destroys it
    // at once when no handler has let go, and otherwise from poll() once
    // none has: the handler may still stand on it when it comes back.
    void yieldBegin() { yielded_++; }
    void yieldEnd() { yielded_--; }
    void retire(Node* node);

    // Requests waiting for poll() in queued mode; of them, those from
    // `subscriber`'s client.
    size_t queuedRequests() const;
    size_t queuedRequests(const Subscriber* subscriber) const;

    // FNV-1a hash of the full schema (view=hash at the root, full access):
    // changes whenever the tree's shape, types or constraints do, but not
    // with remote nodes' online state or advertised hashes. Clients can cache
    // a schema under it.
    uint32_t schemaHash();

    // The root schema hash cache (docs/DESIGN.md section 7): the hash
    // is a function of the schema revision and the client's access level,
    // so view=hash and view=info at the root reuse the last hash computed
    // for that level while the revision still matches, instead of rendering
    // the whole schema again (TesserUI asks view=info twice after every
    // action). Handler::hashHex; under the API lock.
    bool cachedRootHash(Access level, uint32_t revision, uint32_t& hash) const;
    void rememberRootHash(Access level, uint32_t revision, uint32_t hash);

    // Host tests only: the room the persisted defaults' vector holds.
    // captureDefaults() gives back the slack emplace_back's doubling keeps
    // (docs/DESIGN.md section 12); a test pins that it equals the entry count.
    size_t defaultsCapacity() const { return defaults_.capacity(); }

    // A request copied out of the transport's buffers, with its detached reply.
    struct QueuedRequest {
        Request request;
        std::string path, keys, exclude, body;
        Reply* reply = nullptr;
        Reservation held;  // the copies' bytes (docs/DESIGN.md section 15)
    };

private:
    bool enqueue(const Request& request, Reply& reply);
    void runQueued();
    void handleNow(const Request& request, Reply& reply);
    void flush(Subscription& sub, uint32_t nowMs);
    // After subscriptions were removed: answers the waiting ones, and lets
    // remote nodes drop upstream subscriptions nobody uses any more.
    void subscriptionsRemoved(std::vector<Subscription>& gone, bool clientGone);
    void checkPersistence(uint32_t nowMs);
    // Writes the records of top-level nodes (all, or those changed since
    // the last save). `yield`: each record is written with the API lock let
    // go (when the caller holds it once), under storageMutex_
    // (docs/DESIGN.md section 12).
    bool saveRecords(bool all, bool yield = false);
    void writePersistedState(Sink& sink);
    bool persistedState(std::string& out, Reservation& held, bool reserve);
    // After a migration: every record rewritten under this version (each
    // carrying it), then the storage's version, then the records again,
    // plain. A step that fails is tried again by poll().
    void finishMigration();
    // Records the defaults of persisted values not yet recorded.
    void captureDefaults();
    // Whether `n` holds its default (as captureDefaults() saw it).
    bool atDefault(const Node& n) const;

    Config config_;
    // Root schema hash, one per access level (Access: Public, User, Admin):
    // the hash is a function of the schema revision and the level, so the
    // handler reuses it while both match (cachedRootHash()/rememberRootHash(),
    // docs/DESIGN.md section 7). Under mutex_, like the requests that
    // fill it.
    struct RootHashEntry {
        uint32_t revision = 0;
        uint32_t hash = 0;
        bool valid = false;
    };
    RootHashEntry rootHashes_[3];
    mutable Mutex mutex_{kRankApi, "api"};
    std::atomic<int> pending_{0};
    std::vector<Subscription> subs_;
    std::vector<std::shared_ptr<ParkedSubscriber>> parked_;  // under mutex_
    struct Transfer {
        std::string path;
        TransferHolder* holder;
    };
    std::vector<Transfer> transfers_;  // the file transfers in progress
    uint32_t lastWatchMs_ = 0;
    Authorizer authorizer_;
    TokenCheck tokenCheck_;
    Scheduler scheduler_;
    std::atomic<uint32_t> tokenGeneration_{0};
    std::unique_ptr<RemoteHooks> remoteHooks_;
    Storage* storage_ = nullptr;
    // Storage writes, in the order their records were rendered: taken under
    // the API lock, which is let go while the record is written.
    Mutex storageMutex_{kRankStorage, "api storage"};
    uint32_t debounceMs_ = 2000;
    // Persisted values' defaults: node, hash of its value; sorted by node.
    std::vector<std::pair<const Node*, uint32_t>> defaults_;
    uint32_t persistVersion_ = 0;
    Migration migrate_;
    uint32_t savedGen_ = 0;  // generation when the state was last saved or loaded
    uint32_t seenGen_ = 0;   // newest persisted change seen by poll()
    uint32_t changedAtMs_ = 0;
    uint32_t lastPersistCheckMs_ = 0;
    uint32_t storedVersion_ = 0;  // the storage's "@version", as load() found it or since written
    // What finishMigration() has left to do: rewrite the records (stamped),
    // write the version, rewrite them plain.
    enum class Migrating : uint8_t { No, Records, Version, Unstamp };
    Migrating migrating_ = Migrating::No;
    bool stamped_ = false;  // records may carry their version (written or loaded so)
    bool migratedList_ = false;  // an earlier release's "@migrated" is stored
    uint32_t migrateTryMs_ = 0;
    // Set by persistence(): poll() reaches the persistence code through it,
    // so applications that don't persist don't link it.
    void (*persistHook_)(Api& api, uint32_t nowMs) = nullptr;
    // Also: after a set with Query::persist false (handleNow()).
    void (*unsavedHook_)(Api& api, uint32_t before) = nullptr;
    // What that set changed counts as saved, unless a save was due already
    // (`before`: the generation before it).
    void unsavedSet(uint32_t before);
    mutable Mutex queueMutex_{kRankLeaf, "api queue"};  // a leaf: runQueued() takes it under the API lock
    std::vector<QueuedRequest*> queue_;  // a vector: an empty deque allocates
    int yielded_ = 0;               // under mutex_: handlers that let go of it
    std::vector<Node*> retired_;    // under mutex_: unlinked, destroyed by poll()
    Api* nextApi_ = nullptr;  // registry used by EventNode
    const Client* current_ = nullptr;  // under mutex_: see currentClient()
    // Tracked nodes and their last writer's device (trackWriter()), under
    // mutex_. Set by trackWriter(): handleNow() reaches the code through
    // it, so applications that don't track writers don't link it.
    struct Tracked {
        Node* node;
        WriterLost release;
        uint8_t device[6];
        uint8_t deviceLength;
    };
    std::vector<Tracked> tracked_;
    void (*writersHook_)(Api& api, const Client& client, uint32_t before) = nullptr;
    // After a set: the tracked nodes it changed (`before`: the generation
    // before it) have its client as their writer.
    void writersSet(const Client& client, uint32_t before);
    uint8_t deviceId_[6] = {};
    bool hasDeviceId_ = false;
    friend void detail::handleNested(Api&, const Request&, Reply&);
};

// Holds the API lock: use it when another task changes bound state while
// transports are running.
class Lock {
public:
    explicit Lock(Api& api) : mutex_(api.mutex()) { mutex_.lock(); }
    ~Lock() { mutex_.unlock(); }
    Lock(const Lock&) = delete;
    Lock& operator=(const Lock&) = delete;

private:
    Mutex& mutex_;
};

}  // namespace tesser
