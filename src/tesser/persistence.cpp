// Persistence (docs/DESIGN.md section 12).
#include <algorithm>
#include <optional>

#include "tesser/api.h"
#include "tesser/budget.h"
#include "tesser/detail/lazy_patch.h"
#include "tesser/envelope.h"
#include "tesser/storage.h"

namespace tesser {

namespace {

bool isLeaf(const Node& n) {
    return n.type() == NodeType::Value || n.type() == NodeType::Custom || n.type() == NodeType::List ||
           n.type() == NodeType::Array;
}

// Whether `n` holds persisted state: a persisted leaf, or an object with one
// below it.
bool holdsPersisted(const Node& n, bool inherited) {
    bool p = inherited || n.persisted();
    if (n.type() != NodeType::Object) return p && isLeaf(n);
    for (const Node* c = static_cast<const Object&>(n).first(); c; c = c->next()) {
        if (holdsPersisted(*c, p)) return true;
    }
    return false;
}

// Newest change after `since` (as of `now`) among persisted values at or
// below `n`; `newest` stays 0 when there is none.
void newestPersisted(const Node& n, bool inherited, uint32_t since, uint32_t now, uint32_t& newest) {
    bool p = inherited || n.persisted();
    if (n.type() == NodeType::Object) {
        for (const Node* c = static_cast<const Object&>(n).first(); c; c = c->next()) {
            newestPersisted(*c, p, since, now, newest);
        }
    } else if (p && isLeaf(n)) {
        uint32_t g = n.generation();
        if (changedSince(g, since, now) && (newest == 0 || g - since > newest - since)) newest = g;
    }
}

// `backupOnly`: render as a backup, leaving backup(false) nodes out —
// inside a list rendered whole, the filter must reach its elements, not
// just the children writePersisted walks.
void writeLeaf(const Node& n, JsonWriter& w, bool backupOnly = false) {
    detail::RenderOptions options;
    options.secrets = true;
    options.backupOnly = backupOnly;
    detail::writeLeaf(w, n, options);
}

uint32_t hashOf(const Node& n) {
    HashSink sink;
    JsonWriter w(sink);
    writeLeaf(n, w);
    return sink.hash;
}

// `skip(n)`: a value left out (at its default). `backup`: nodes marked
// backup(false) are left out, with their subtrees.
template <class Skip>
void writePersisted(const Object& o, bool inherited, bool backup, detail::LazyPatch& lp, JsonWriter& w,
                    const Skip& skip) {
    for (const Node* c = o.first(); c; c = c->next()) {
        if (backup && !c->backedUp()) continue;
        bool p = inherited || c->persisted();
        if (c->type() == NodeType::Object) {
            if (!lp.enter(c->name())) continue;
            writePersisted(static_cast<const Object&>(*c), p, backup, lp, w, skip);
            lp.leave();
        } else if (p && isLeaf(*c) && !skip(*c)) {
            lp.key(c->name());
            writeLeaf(*c, w, backup);
        }
    }
}

// A top-level node's record: its value, or for an object the sparse object
// of its persisted values; empty when all are at their defaults.
template <class Skip>
void writeRecord(const Node& top, bool inherited, JsonWriter& w, const Skip& skip, bool& any) {
    if (top.type() == NodeType::Object) {
        detail::LazyPatch lp(w);
        writePersisted(static_cast<const Object&>(top), inherited || top.persisted(), false, lp, w, skip);
        any = lp.finish();
    } else {
        any = !skip(top);
        if (any) writeLeaf(top, w);
    }
}

constexpr const char* kVersionKey = "@version";  // no node can be named so
// A record that carries its own version: {"@version":2,"@value":<record>}.
constexpr const char* kValueKey = "@value";

// The record, wrapped with its version when `stamp` is set.
template <class Skip>
void writeStamped(const Node& top, bool inherited, JsonWriter& w, const Skip& skip, bool& any,
                  const uint32_t* stamp) {
    if (!stamp) return writeRecord(top, inherited, w, skip, any);
    w.beginObject();
    w.key(kVersionKey);
    w.uinteger(*stamp);
    w.key(kValueKey);
    writeRecord(top, inherited, w, skip, any);
    w.endObject();
}

enum class Record : uint8_t { Written, Empty, NoRoom };

// Measured first, then written in one allocation of its exact size, from
// the byte budget (docs/DESIGN.md section 15): a record never grows by
// doubling on a short heap.
template <class Skip>
Record record(const Node& top, bool inherited, const Skip& skip, const uint32_t* stamp, std::string& out,
              Reservation& held) {
    bool any = false;
    CountingSink counter;
    {
        JsonWriter w(counter);
        writeStamped(top, inherited, w, skip, any, stamp);
    }
    if (!any) return Record::Empty;
    held = memoryBudget().reserve(counter.count + 1, 0, true, true, mallocPool(counter.count + 1));
    if (!held) return Record::NoRoom;
    out.clear();
    out.reserve(counter.count + 1);
    held.settle();
    StringSink sink(out);
    JsonWriter w(sink);
    writeStamped(top, inherited, w, skip, any, stamp);
    return Record::Written;
}

// Persisted leaves at or below `n`.
void persistedLeaves(const Node& n, bool inherited, std::vector<const Node*>& out) {
    bool p = inherited || n.persisted();
    if (n.type() == NodeType::Object) {
        for (const Node* c = static_cast<const Object&>(n).first(); c; c = c->next()) persistedLeaves(*c, p, out);
    } else if (p && isLeaf(n)) {
        out.push_back(&n);
    }
}

// "<version>:<name>,<name>": the records a migration to that version
// rewrote before its rewrite failed, as releases before record stamps
// stored it. Still read, so such a device doesn't migrate them twice.
constexpr const char* kMigratedKey = "@migrated";

bool inList(std::string_view list, std::string_view name) {
    while (!list.empty()) {
        size_t comma = list.find(',');
        if (list.substr(0, comma) == name) return true;
        if (comma == std::string_view::npos) break;
        list.remove_prefix(comma + 1);
    }
    return false;
}

// Applies stored state leniently: whatever doesn't fit the current tree is
// skipped, so renamed or removed fields never break a boot. `notify` marks
// what it applies changed (a restore at run time; a boot load needn't).
struct Applier {
    bool notify = false;
    bool backup = false;  // a restore: nodes marked backup(false) are left alone
    std::vector<std::string>* skipped = nullptr;
    std::string path;

    void skip(const char* problem) {
        logWarning("stored state: %s %s, skipped", path.c_str(), problem);
        if (skipped) skipped->push_back(path);
    }

    // `c` is the node at `path` (null if there is none).
    void apply(Node* c, JsonVariantConst value, bool inherited) {
        bool p = c && (inherited || c->persisted());
        if (!c) return skip("no longer exists");
        if (backup && !c->backedUp()) return;  // an older backup's copy of a key: ignored
        if (c->type() == NodeType::Object) {
            if (!value.is<JsonObjectConst>()) return skip("is now an object");
            for (JsonPairConst kv : value.as<JsonObjectConst>()) {
                std::string_view key(kv.key().c_str(), kv.key().size());
                size_t len = path.size();
                path += '/';
                path.append(key.data(), key.size());
                apply(static_cast<Object*>(c)->child(key), kv.value(), p);
                path.resize(len);
            }
            return;
        }
        if (!p) return skip("is not persisted");
        applyOther(c, value);
    }

    // Everything but objects, out of line: the recursion through objects
    // then keeps small frames (with -Og, the ESP-IDF default).
    __attribute__((noinline)) void applyOther(Node* c, JsonVariantConst value) {
        if (c->type() == NodeType::Value) {
            auto& v = static_cast<ValueNode&>(*c);
            Check chk = v.check(value);
            if (chk.isOk()) chk = v.apply(value);  // readOnly() values are restored too
            if (!chk.isOk()) return skip(chk.message ? chk.message : "rejected");
        } else if (c->type() == NodeType::List) {
            auto& list = static_cast<ListNode&>(*c);
            if (!value.is<JsonArrayConst>()) return skip("is now a list");
            JsonArrayConst items = value.as<JsonArrayConst>();
            const char* field = list.keyField();
            std::vector<JsonVariantConst> kept;  // items that make it into the list
            if (field) {
                // Matched by key, like a write: elements keep what the stored
                // state doesn't say.
                std::vector<std::string> keys;
                list.keys(keys);
                std::vector<int> from;
                std::vector<std::string> seen;
                size_t n = 0;
                for (JsonVariantConst item : items) {
                    size_t at = path.size();
                    path += '/';
                    path += std::to_string(n++);
                    const char* key = item[field].as<const char*>();
                    bool dup = false;
                    for (const std::string& k : seen) dup = dup || (key && k == key);
                    if (!ListNode::checkKey(item[field]).isOk() || dup) {
                        skip("has no valid key");
                    } else if (kept.size() < list.maxSize()) {
                        int index = -1;
                        for (size_t k = 0; k < keys.size(); k++) {
                            if (keys[k] == key) index = static_cast<int>(k);
                        }
                        from.push_back(index);
                        seen.push_back(key);
                        kept.push_back(item);
                    }
                    path.resize(at);
                }
                list.reorder(from);
            } else {
                for (JsonVariantConst item : items) {
                    if (kept.size() < list.maxSize()) kept.push_back(item);
                }
                list.resize(kept.size());
            }
            size_t i = 0;
            for (JsonVariantConst item : kept) {
                size_t at = path.size();
                path += '/';
                path += field ? std::string(item[field].as<const char*>()) : std::to_string(i);
                if (item.is<JsonObjectConst>()) {
                    bool was = notify;
                    notify = false;  // the list is marked as a whole
                    apply(list.element(i).get(), item, true);
                    notify = was;
                }
                path.resize(at);
                i++;
            }
        } else if (c->type() == NodeType::Array) {
            auto& arr = static_cast<ArrayNode&>(*c);
            Check chk = arr.check(value);  // readOnly() arrays are restored too
            if (!chk.isOk()) return skip(chk.message ? chk.message : "rejected");
            arr.apply(value);
        } else if (c->type() == NodeType::Custom) {
            auto& cu = static_cast<CustomNode&>(*c);
            Check chk = cu.check(value);
            if (!chk.isOk() || cu.apply(value) != Status::Ok) return skip("rejected");
        } else {
            return skip("can't be restored");
        }
        if (notify) c->changed();
    }
};

}  // namespace

void Api::persistence(Storage& storage, uint32_t debounceMs) {
    MutexGuard guard(mutex_);
    storage_ = &storage;
    debounceMs_ = debounceMs;
    persistHook_ = [](Api& api, uint32_t nowMs) { api.checkPersistence(nowMs); };
    unsavedHook_ = [](Api& api, uint32_t before) { api.unsavedSet(before); };
    savedGen_ = seenGen_ = currentGeneration();
    captureDefaults();
}

void Api::persistVersion(uint32_t version, Migration migrate) {
    MutexGuard guard(mutex_);
    persistVersion_ = version;
    migrate_ = std::move(migrate);
}

void Api::captureDefaults() {
    std::vector<const Node*> leaves;
    persistedLeaves(*this, persisted(), leaves);
    bool added = false;
    for (const Node* n : leaves) {
        auto at = std::lower_bound(defaults_.begin(), defaults_.end(), n,
                                   [](const std::pair<const Node*, uint32_t>& d, const Node* k) { return d.first < k; });
        if (at != defaults_.end() && at->first == n) continue;  // the first one seen stays
        defaults_.emplace_back(n, hashOf(*n));
        added = true;
    }
    if (added) {
        std::sort(defaults_.begin(), defaults_.end());
        // Give back the slack emplace_back's doubling keeps. vector::shrink_to_fit()
        // is a no-op under -fno-exceptions (libstdc++ copies-and-swaps only inside a
        // try/catch), so do that copy-and-swap here: a vector of exactly size(), in.
        std::vector<std::pair<const Node*, uint32_t>>(defaults_).swap(defaults_);
    }
}

bool Api::atDefault(const Node& n) const {
    auto at = std::lower_bound(defaults_.begin(), defaults_.end(), &n,
                               [](const std::pair<const Node*, uint32_t>& d, const Node* k) { return d.first < k; });
    return at != defaults_.end() && at->first == &n && at->second == hashOf(n);
}

// Writes the backup to `sink`.
void Api::writePersistedState(Sink& sink) {
    JsonWriter w(sink);
    detail::LazyPatch lp(w);
    if (persistVersion_) {
        lp.key(kVersionKey);
        w.uinteger(persistVersion_);
    }
    // Every value, defaults included, unlike the records: a restore must
    // bring back the backed-up state whatever changed since, defaults too.
    // Nodes marked backup(false) (keys) stay on this device.
    writePersisted(*this, persisted(), true, lp, w, [](const Node&) { return false; });
    if (!lp.finish()) w.raw("{}");
}

std::string Api::persistedState() {
    std::string out;
    Reservation unused;
    persistedState(out, unused, false);
    return out;
}

bool Api::persistedState(std::string& out, Reservation& held) { return persistedState(out, held, true); }

bool Api::persistedState(std::string& out, Reservation& held, bool reserve) {
    out.clear();
    MutexGuard guard(mutex_);
    // Measured, then written once at that size: grown by doubling, the text
    // took one block of up to twice its size.
    CountingSink counted;
    writePersistedState(counted);
    if (reserve) {
        held = memoryBudget().reserve(counted.count + 1, 0, true, true, mallocPool(counted.count + 1));
        if (!held) return false;
    }
    reserveExactly(out, counted.count);
    StringSink sink(out);
    writePersistedState(sink);
    held.settle();
    return true;
}

bool Api::saveRecords(bool all, bool yield) {
    if (!storage_) return false;
    uint32_t gen = currentGeneration();
    bool ok = true;
    auto skip = [this](const Node& n) { return atDefault(n); };
    auto dirty = [&](const Node& c) {
        if (!holdsPersisted(c, persisted())) return false;
        if (all) return true;
        uint32_t newest = 0;
        newestPersisted(c, persisted(), savedGen_, gen, newest);
        return newest != 0;  // else its record is current
    };
    // By name: with the lock let go, the tree may change between records.
    std::vector<std::string> names;
    for (const Node* c = first(); c; c = c->next()) {
        if (dirty(*c)) names.emplace_back(c->name());
    }
    for (const std::string& name : names) {
        const Node* c = child(name);
        if (!c || !dirty(*c)) continue;
        std::string text;
        Reservation held;
        // Until the storage's "@version" is this one, each record carries
        // its own: written in the same write as its shape, it can't be
        // migrated twice whichever write fails (docs/DESIGN.md section 12).
        uint32_t version = persistVersion_;
        bool stamp = storedVersion_ != version;
        stamped_ = stamped_ || stamp;
        Record r = record(*c, persisted(), skip, stamp ? &version : nullptr, text, held);
        if (r == Record::NoRoom) {
            logWarning("no memory to save state %s now; trying again", name.c_str());
            ok = false;
            continue;
        }
        // Writing flash takes tens of ms: without the API lock, so requests
        // and timed sets don't wait for it. Another save renders under the
        // API lock and waits here, so records are written in the order they
        // were rendered.
        bool done;
        storageMutex_.lock();
        {
            std::optional<MutexRelease> unlocked;
            if (yield) unlocked.emplace(mutex_);
            // Every value at its default: no record, so a new default
            // reaches this device.
            done = r == Record::Empty ? storage_->remove(name) : storage_->save(name, text);
            storageMutex_.unlock();  // before the API lock is taken again
        }
        if (!done) {
            logError(r == Record::Empty ? "removing state %s failed" : "saving state %s failed", name.c_str());
            ok = false;
        }
    }
    // After a failure the dirty records stay dirty and are written again. A
    // save that ran meanwhile, with the lock let go, may have gone further.
    if (ok && static_cast<int32_t>(gen - savedGen_) >= 0) savedGen_ = seenGen_ = gen;
    return ok;
}

bool Api::save() {
    MutexGuard guard(mutex_);
    return saveRecords(true, true);
}

bool Api::load() {
    MutexGuard guard(mutex_);
    if (!storage_) return false;
    captureDefaults();  // nodes declared since persistence()
    uint32_t stored = 0;
    std::string data;
    if (storage_->load(kVersionKey, data)) stored = static_cast<uint32_t>(strtoul(data.c_str(), nullptr, 10));
    storedVersion_ = stored;
    bool older = stored != persistVersion_;
    // Records an unfinished migration to this version rewrote already, as
    // an earlier release listed them.
    std::string rewritten;
    migratedList_ = older && storage_->load(kMigratedKey, data);
    if (migratedList_) {
        size_t colon = data.find(':');
        if (colon != std::string::npos && strtoul(data.c_str(), nullptr, 10) == persistVersion_) {
            rewritten = data.substr(colon + 1);
        }
    }
    bool any = false;
    bool migrated = false;
    Applier a;
    for (Node* c = first(); c; c = c->next()) {
        if (!holdsPersisted(*c, persisted())) continue;
        data.clear();
        if (!storage_->load(c->name(), data) || data == "null") continue;
        JsonDocument doc(jsonAllocator(Pool::Large));  // a whole subtree: PSRAM when the chip has it
        a.path = "/";
        a.path += c->name();
        if (parseJson(doc, data, kWrittenNesting)) {
            logWarning("stored state %s doesn't parse; keeping defaults", a.path.c_str());
            continue;
        }
        any = true;
        // A record written during an unfinished migration carries its
        // version; the others were stored under the storage's.
        JsonVariant root = doc.as<JsonVariant>();
        bool stamped = root.is<JsonObject>() && root[kVersionKey].is<uint32_t>();
        stamped_ = stamped_ || stamped;
        JsonVariant value = stamped ? root[kValueKey].as<JsonVariant>() : root;
        uint32_t version = stamped ? root[kVersionKey].as<uint32_t>()
                           : inList(rewritten, c->name()) ? persistVersion_
                                                          : stored;
        // Stored under another version: brought up to this one first.
        if (version != persistVersion_ && migrate_) {
            migrated = true;
            if (!migrate_(c->name(), version, value)) continue;
        }
        a.apply(c, value, persisted());
    }
    // Rewritten under this version: migrated, and sparse.
    if (older || migrated) {
        migrating_ = Migrating::Records;
        finishMigration();
    } else if (stamped_) {  // the plain rewrite didn't finish
        migrating_ = Migrating::Unstamp;
        finishMigration();
    }
    savedGen_ = seenGen_ = currentGeneration();
    return any;
}

void Api::finishMigration() {
    // Each record carries its version until "@version" is written: a
    // rewrite cut short leaves every record marked with its shape.
    if (migrating_ == Migrating::Records && !saveRecords(true)) return;  // poll() tries again
    if (migrating_ != Migrating::Unstamp) {
        migrating_ = Migrating::Version;
        if (storedVersion_ != persistVersion_) {
            if (!storage_->save(kVersionKey, std::to_string(persistVersion_))) {
                logError("saving the state's version failed");
                return;
            }
            storedVersion_ = persistVersion_;
        }
        if (migratedList_ && storage_->remove(kMigratedKey)) migratedList_ = false;
        migrating_ = Migrating::Unstamp;
    }
    // Then once more, plain: stamps exist only during a migration, so
    // firmware from before them, flashed back later, reads every record.
    if (stamped_) {
        stamped_ = false;
        if (!saveRecords(true)) {
            stamped_ = true;
            return;
        }
    }
    migrating_ = Migrating::No;
}

Status Api::restore(std::string_view json, std::vector<std::string>* skipped) {
    MutexGuard guard(mutex_);
    JsonDocument doc(jsonAllocator(Pool::Large));  // a whole backup: PSRAM when the chip has it
    if (parseJson(doc, json, kWrittenNesting) ||
        !doc.is<JsonObjectConst>()) {
        return Status::BadRequest;
    }
    // A backup from an older version goes through the migration first.
    JsonObject root = doc.as<JsonObject>();
    uint32_t version = root[kVersionKey] | 0u;
    root.remove(kVersionKey);
    if (version != persistVersion_ && migrate_) {
        std::vector<std::string> dropped;
        for (JsonPair kv : root) {
            if (!migrate_(kv.key().c_str(), version, kv.value())) dropped.emplace_back(kv.key().c_str());
        }
        for (const std::string& k : dropped) root.remove(k);
    }
    Applier a;
    a.notify = true;
    a.backup = true;
    a.skipped = skipped;
    a.apply(this, doc.as<JsonVariantConst>(), persisted());
    if (storage_) {
        if (!saveRecords(true)) return Status::Internal;
        // Every record is in this version's shape: the storage's version
        // follows (they carry it until then).
        migrating_ = Migrating::Version;
        finishMigration();
    }
    return Status::Ok;
}

// Under the API lock. A save due already (a persisted change before the
// set) takes the set's change along: the records hold current values.
void Api::unsavedSet(uint32_t before) {
    uint32_t newest = 0;
    newestPersisted(*this, persisted(), savedGen_, before, newest);
    if (!newest) savedGen_ = seenGen_ = currentGeneration();
}

void Api::checkPersistence(uint32_t nowMs) {
    // A walk over the tree: at most every 50 ms.
    if (nowMs - lastPersistCheckMs_ < 50) return;
    lastPersistCheckMs_ = nowMs;
    if (migrating_ != Migrating::No && nowMs - migrateTryMs_ >= debounceMs_) {
        migrateTryMs_ = nowMs;
        finishMigration();
    }
    uint32_t gen = currentGeneration();
    uint32_t newest = 0;
    newestPersisted(*this, persisted(), savedGen_, gen, newest);
    if (!newest) {
        // Nothing to save while other values keep changing: savedGen_
        // follows the counter, so the window stays narrow and a stamp a
        // whole lap old can't fall into it. A margin behind, in case a
        // change has taken its generation but not stamped it yet.
        if (gen - savedGen_ > kGenerationHorizon) savedGen_ = seenGen_ = gen - (uint32_t(1) << 16);
        return;
    }
    if (newest != seenGen_) {  // a new change: restart the debounce
        seenGen_ = newest;
        changedAtMs_ = nowMs;
        return;
    }
    if (nowMs - changedAtMs_ >= debounceMs_) saveRecords(false, true);
}

}  // namespace tesser
