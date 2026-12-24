// Persistence and access control.
#pragma once

#include <algorithm>
#include <chrono>
#include <functional>
#include <thread>

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#if !defined(ESP_PLATFORM)
#include <unistd.h>
#endif

#include <string>

#include "core_cases.h"
#include "datagram_cases.h"
#include "subscription_cases.h"

namespace persistence_cases {

using tesser::Api;
using tesser::MemoryStorage;
using tesser::Status;

struct Settings {
    int brightness = 128;
    double gain = 0.5;
    char name[12] = "lamp";
    bool on = false;  // not persisted
    int calibration = 0;
    Api api;

    explicit Settings(tesser::Storage* storage = nullptr, uint32_t debounceMs = 1000) {
        auto& cfg = api.object("config").persist();
        cfg.value("brightness", brightness).range(0, 255);
        cfg.value("name", name);
        auto& n = cfg.object("tuning");
        n.value("gain", gain);
        api.value("on", on);
        api.value("calibration", calibration).readOnly().persist();
        if (storage) api.persistence(*storage, debounceMs);
    }
};

// A backup's text is measured before it is written: one allocation of its
// size (grown by doubling, it took up to twice that), reserved first when
// the caller asks for that.
TEST(persist_state_sized_once) {
    Settings s(nullptr);
    std::string expected = s.api.persistedState();
    CHECK(expected.capacity() < expected.size() + 24);
    std::string out = "old";
    tesser::Reservation held;
    CHECK(s.api.persistedState(out, held));
    CHECK_EQ(out, expected);
    CHECK(held && held.bytes() > out.size());
    held = tesser::Reservation();
    // Without room in the budget: refused, nothing allocated.
    tesser::ByteBudget& root = tesser::memoryBudget();
    root.setLimit(root.used() + 16);
    CHECK(!s.api.persistedState(out, held));
    CHECK(out.empty() && !held);
    root.setLimit(0);
    // An Api with nothing persisted gives an empty object, as before.
    tesser::Api empty;
    CHECK_EQ(empty.persistedState(), "{}");
}

TEST(persist_state_and_roundtrip) {
    MemoryStorage storage;
    {
        Settings s(&storage);
        // A backup holds every value, defaults included.
        CHECK_EQ(s.api.persistedState(),
                 "{\"config\":{\"brightness\":128,\"name\":\"lamp\",\"tuning\":{\"gain\":0.5}},\"calibration\":0}");
        CHECK(!s.api.load());  // nothing stored yet
        cases::set(s.api, "/config", "{\"brightness\":7,\"name\":\"desk\",\"tuning\":{\"gain\":2}}");
        cases::set(s.api, "/on", "true");
        s.calibration = 42;  // read-only through the API, but persisted
        CHECK(s.api.save());
        // One record per top-level node holding persisted state.
        CHECK_EQ(storage.records.size(), 2u);
        CHECK_EQ(storage.records["config"], "{\"brightness\":7,\"name\":\"desk\",\"tuning\":{\"gain\":2}}");
        CHECK_EQ(storage.records["calibration"], "42");
    }
    Settings fresh(&storage);
    CHECK(fresh.api.load());
    CHECK_EQ(fresh.brightness, 7);
    CHECK_EQ(std::string(fresh.name), "desk");
    CHECK_EQ(fresh.gain, 2.0);
    CHECK_EQ(fresh.calibration, 42);
    CHECK(!fresh.on);
}

// Stored records nest as deep as they were written, past maxDepth + 1.
TEST(persist_deep_records) {
    MemoryStorage storage;
    std::string state;
    {
        cases::DeepTree t;
        t.api.persistence(storage);
        t.networks[0].ip = 7;
        CHECK(t.api.save());
        state = t.api.persistedState();
    }
    cases::DeepTree fresh;
    fresh.api.persistence(storage);
    CHECK(fresh.api.load());
    CHECK_EQ(fresh.networks[0].ip, 7);
    fresh.networks[0].ip = 0;
    CHECK_EQ(fresh.api.restore(state), Status::Ok);
    CHECK_EQ(fresh.networks[0].ip, 7);
}

TEST(persist_lenient_load) {
    MemoryStorage storage;
    storage.records["config"] = "{\"brightness\":999,\"name\":\"kitchen\",\"removed\":1,\"tuning\":5}";
    storage.records["on"] = "true";
    storage.records["calibration"] = "3";
    storage.records["ghost"] = "{\"x\":1}";
    Settings s(&storage);
    CHECK(s.api.load());
    CHECK_EQ(s.brightness, 128);  // out of range: default kept
    CHECK_EQ(std::string(s.name), "kitchen");
    CHECK_EQ(s.gain, 0.5);  // "tuning" is now an object
    CHECK(!s.on);           // not persisted: its record isn't even read
    CHECK_EQ(s.calibration, 3);

    // A record that doesn't parse keeps its node's defaults; the others load.
    storage.records["config"] = "{not json";
    Settings broken(&storage);
    CHECK(broken.api.load());
    CHECK_EQ(broken.brightness, 128);
    CHECK_EQ(broken.calibration, 3);
}

TEST(persist_autosave_debounce) {
    MemoryStorage storage;
    Settings s(&storage, 1000);
    s.api.poll(10000);
    CHECK_EQ(storage.saves, 0);  // nothing changed

    cases::set(s.api, "/config/brightness", "1");
    s.api.poll(10100);  // change noticed: debounce starts
    s.api.poll(10600);
    CHECK_EQ(storage.saves, 0);
    cases::set(s.api, "/config/brightness", "2");  // restarts the debounce
    s.api.poll(10700);
    s.api.poll(11600);
    CHECK_EQ(storage.saves, 0);
    s.api.poll(11800);
    // Only the record that changed is written.
    CHECK_EQ(storage.saves, 1);
    CHECK_EQ(storage.records.count("calibration"), 0u);
    CHECK(storage.records["config"].find("\"brightness\":2") != std::string::npos);
    s.api.poll(13000);
    CHECK_EQ(storage.saves, 1);  // nothing new

    // Non-persisted changes never trigger a save.
    cases::set(s.api, "/on", "true");
    s.api.poll(14000);
    s.api.poll(16000);
    CHECK_EQ(storage.saves, 1);

    // A change elsewhere writes its own record only.
    s.calibration = 5;
    s.api.changed("/calibration");
    s.api.poll(17000);
    s.api.poll(18100);
    CHECK_EQ(storage.saves, 2);
    CHECK_EQ(storage.records["calibration"], "5");
}

TEST(persist_restore) {
    MemoryStorage storage;
    Settings s(&storage);
    subscription_cases::FakeSubscriber watcher;
    subscription_cases::subscribe(s.api, &watcher, "/config");
    std::vector<std::string> skipped;
    Status st = s.api.restore(
        "{\"config\":{\"brightness\":9,\"name\":\"attic\",\"old\":1,\"tuning\":{\"gain\":\"x\"}},\"on\":true,"
        "\"calibration\":12}",
        &skipped);
    CHECK_EQ(st, Status::Ok);
    CHECK_EQ(s.brightness, 9);
    CHECK_EQ(std::string(s.name), "attic");
    CHECK_EQ(s.gain, 0.5);
    CHECK(!s.on);
    CHECK_EQ(s.calibration, 12);
    CHECK_EQ(skipped.size(), 3u);
    if (skipped.size() == 3) {
        CHECK_EQ(skipped[0], "/config/old");
        CHECK_EQ(skipped[1], "/config/tuning/gain");
        CHECK_EQ(skipped[2], "/on");
    }
    // Saved at once, and subscribers hear about it.
    CHECK_EQ(storage.records["config"], "{\"brightness\":9,\"name\":\"attic\"}");  // gain at its default
    s.api.poll(100);
    CHECK_EQ(watcher.last(), "{\"op\":\"change\",\"path\":\"/config\",\"body\":{\"brightness\":9,\"name\":\"attic\"}}");

    CHECK_EQ(s.api.restore("{nope"), Status::BadRequest);
    CHECK_EQ(s.api.restore("[1]"), Status::BadRequest);
}

TEST(persist_erase) {
    MemoryStorage storage;
    Settings s(&storage);
    cases::set(s.api, "/config/brightness", "3");
    CHECK(s.api.save());
    CHECK(!storage.records.empty());
    CHECK(storage.erase());
    Settings fresh(&storage);
    CHECK(!fresh.api.load());
}

#if !defined(ESP_PLATFORM)
TEST(persist_file_storage) {
    char dir[] = "/tmp/tesser_state_XXXXXX";
    CHECK(mkdtemp(dir) != nullptr);
    std::string path = std::string(dir) + "/state";
    tesser::FileStorage file(path);
    std::string out;
    CHECK(!file.load("config", out));
    CHECK(file.erase());  // nothing yet: fine
    CHECK(file.save("config", "{\"a\":1}"));  // creates the directory
    CHECK(file.save("config", "{\"a\":2}"));  // replaces
    CHECK(file.save("other", "3"));
    CHECK(file.load("config", out));
    CHECK_EQ(out, "{\"a\":2}");
    // A record larger than a read piece comes back whole, in one string
    // sized from the file (unbuffered, docs/DESIGN.md section 12).
    std::string big = "\"" + std::string(3000, 'r') + "\"";
    CHECK(file.save("big", big));
    CHECK(file.load("big", out));
    CHECK_EQ(out, big);
    CHECK_EQ(out.capacity() < 2 * big.size(), true);
    CHECK(file.remove("big"));
    CHECK(file.remove("big"));  // none stored: fine
    CHECK(!file.load("big", out));
    CHECK(file.load("other", out));
    CHECK_EQ(out, "3");
    CHECK(file.erase());
    CHECK(!file.load("config", out));
    CHECK(!file.load("other", out));
    rmdir(path.c_str());
    rmdir(dir);
}

// The error returns a caller can hit on a VFS that fights back
// (docs/DESIGN.md section 12): an empty record, a write the driver
// refuses, and a rename it won't do over an existing file.
TEST(persist_file_storage_errors) {
    const char* base = getenv("TMPDIR");
    char dir[300];
    snprintf(dir, sizeof(dir), "%s/tesser_state_XXXXXX", (base && *base) ? base : "/tmp");
    CHECK(mkdtemp(dir) != nullptr);
    std::string path = std::string(dir) + "/state";
    tesser::FileStorage file(path);
    std::string out = "stale";

    // An empty record: read back as none.
    CHECK(file.save("empty", ""));
    CHECK(!file.load("empty", out));
    CHECK(out.empty());

    // A write the VFS refuses (a full device): the temp name goes away,
    // no record left. /dev/full fails every write with ENOSPC; skipped
    // where it doesn't exist (macOS).
    if (access("/dev/full", F_OK) == 0) {
        std::string tmp = path + "/full.json.tmp";
        CHECK(symlink("/dev/full", tmp.c_str()) == 0);
        CHECK(!file.save("full", "data"));
        CHECK(access(tmp.c_str(), F_OK) != 0);
        CHECK(!file.load("full", out));
    }

    // A rename the VFS refuses over an existing file: refused, nothing left.
    std::string target = path + "/taken.json";
    CHECK(mkdir(target.c_str(), 0755) == 0);
    {
        FILE* f = fopen((target + "/inner").c_str(), "wb");
        CHECK(f != nullptr);
        if (f) CHECK(fclose(f) == 0);
    }
    CHECK(!file.save("taken", "data"));

    ::remove((target + "/inner").c_str());
    rmdir(target.c_str());
    CHECK(file.erase());  // the empty record
    rmdir(path.c_str());
    rmdir(dir);
}
#endif

// ---- access control -------------------------------------------------------

TEST(auth_read_only_unless_authenticated) {
    cases::Device d;
    d.api.authorize(tesser::authorizers::readOnlyUnlessAuthenticated());
    CHECK_EQ(cases::get(d.api, "/lamp").status, Status::Ok);
    cases::Resp r = cases::set(d.api, "/lamp/on", "true");
    CHECK_EQ(r.status, Status::Unauthorized);
    CHECK_EQ(r.body, "{\"error\":\"unauthorized\",\"reason\":\"not_authorized\",\"path\":\"/lamp/on\",\"message\":\"not authorized\"}");
    CHECK_EQ(cases::set(d.api, "/lamp/toggle", nullptr).status, Status::Unauthorized);
    CHECK(!d.lamp.on);

    JsonDocument doc;
    deserializeJson(doc, "true");
    tesser::Request req;
    req.op = tesser::Op::Set;
    req.path = "/lamp/on";
    req.body = doc.as<JsonVariantConst>();
    req.client.authenticated = true;
    tesser::StringReply reply;
    d.api.handle(req, reply);
    CHECK_EQ(reply.status, Status::Ok);
    CHECK(d.lamp.on);
}

TEST(auth_per_node_in_patches) {
    cases::Device d;
    // Only "config" needs authentication.
    d.api.authorize([](const tesser::Client& c, tesser::Op op, const tesser::Node& n) {
        return op == tesser::Op::Get || c.authenticated || strcmp(n.name(), "config") != 0;
    });
    cases::Resp r = cases::set(d.api, "/", "{\"lamp\":{\"on\":true},\"config\":{\"level\":9}}");
    CHECK_EQ(r.status, Status::Unauthorized);
    CHECK(r.body.find("\"path\":\"/config\"") != std::string::npos);
    CHECK(!d.lamp.on);  // validated before anything was applied
    CHECK_EQ(cases::set(d.api, "/", "{\"lamp\":{\"on\":true}}").status, Status::Ok);
}

TEST(auth_by_transport) {
    cases::Device d;
    d.api.authorize(tesser::authorizers::readOnlyUnlessAuthenticated());
    // Serial: authenticated unless told otherwise.
    cases::Lines lines;
    tesser::LineTransport t(d.api, [&](const char* data, size_t n) { lines.add(data, n); });
    const char* set = "{\"id\":1,\"op\":\"set\",\"path\":\"/lamp/brightness\",\"body\":3}\n";
    t.feed(set, strlen(set));
    t.setAuthenticated(false);
    t.feed(set, strlen(set));
    CHECK_EQ(lines.out.size(), 2u);
    if (lines.out.size() == 2) {
        CHECK(lines.out[0].find("\"status\":\"ok\"") != std::string::npos);
        CHECK(lines.out[1].find("\"status\":\"unauthorized\"") != std::string::npos);
    }

    // Datagram: only trusted peers.
    using datagram_cases::addr;
    datagram_cases::Net net;
    tesser::DatagramEndpoint server(&d.api, tesser::TransportKind::NowTP, net.sender(addr(2)), net.clockFn());
    server.trust([](const tesser::PeerAddress& p) { return p == addr(7); });
    const char* req = "{\"id\":1,\"op\":\"set\",\"path\":\"/lamp/brightness\",\"body\":4}";
    server.receive(addr(1), req, strlen(req), true);
    server.receive(addr(7), req, strlen(req), true);
    server.process();
    CHECK_EQ(net.frames.size(), 2u);
    if (net.frames.size() == 2) {
        CHECK(net.frames[0].text.find("unauthorized") != std::string::npos);
        CHECK(net.frames[1].text.find("\"status\":\"ok\"") != std::string::npos);
    }
    CHECK_EQ(d.lamp.brightness, 4);

    // Untrusted peers get the token check's level for no token, like HTTP.
    d.api.authenticate([](std::string_view token) { return token.empty() ? tesser::Access::Admin : tesser::Access::Public; });
    net.frames.clear();
    const char* req5 = "{\"id\":1,\"op\":\"set\",\"path\":\"/lamp/brightness\",\"body\":5}";
    server.receive(addr(1), req5, strlen(req5), true);
    server.process();
    CHECK_EQ(net.frames.size(), 1u);
    if (!net.frames.empty()) CHECK(net.frames[0].text.find("\"status\":\"ok\"") != std::string::npos);
    CHECK_EQ(d.lamp.brightness, 5);
}

// The generation counter wraps (docs/DESIGN.md section 11): a persisted
// change is saved however many other changes came before it.
TEST(persist_generation_wraparound) {
    MemoryStorage storage;
    Settings s(&storage, 1000);
    s.api.poll(10000);
    // Many changes to values that aren't persisted, past half of what 16
    // bits held, then a persisted one.
    for (int i = 0; i < 40000; i++) s.api.changed("/on");
    cases::set(s.api, "/config/brightness", "1");
    s.api.poll(10100);
    s.api.poll(11200);
    CHECK_EQ(storage.saves, 1);
    // More than half the 32-bit counter later, and across its wrap.
    tesser::detail::setGeneration(0xfffffff0u);
    for (int i = 0; i < 40; i++) s.api.changed("/on");
    cases::set(s.api, "/config/brightness", "2");
    s.api.poll(12000);
    s.api.poll(13100);
    CHECK_EQ(storage.saves, 2);
    CHECK(storage.records["config"].find("\"brightness\":2") != std::string::npos);
    tesser::detail::setGeneration(tesser::currentGeneration() + 0x80000000u + 40000);
    s.api.poll(14000);  // nothing to save
    cases::set(s.api, "/config/brightness", "3");
    s.api.poll(14100);
    s.api.poll(15200);
    CHECK_EQ(storage.saves, 3);
    s.api.poll(17000);
    CHECK_EQ(storage.saves, 3);
}

// Records hold what differs from the defaults (docs/DESIGN.md section 12),
// so a release that changes a default reaches every device whose user never
// changed that value.
TEST(persist_sparse_defaults) {
    MemoryStorage storage;
    {
        Settings s(&storage);
        cases::set(s.api, "/config/brightness", "7");
        CHECK(s.api.save());
        CHECK_EQ(storage.records["config"], "{\"brightness\":7}");
        CHECK_EQ(storage.records.count("calibration"), 0u);
        // Back to its default: the record goes.
        cases::set(s.api, "/config/brightness", "128");
        CHECK(s.api.save());
        CHECK_EQ(storage.records.count("config"), 0u);
        cases::set(s.api, "/config/brightness", "9");
        CHECK(s.api.save());
    }
    // A later release with another default for gain: it applies.
    Settings next;
    next.gain = 0.75;
    next.api.persistence(storage);
    CHECK(next.api.load());
    CHECK_EQ(next.brightness, 9);
    CHECK_EQ(next.gain, 0.75);
    // An old full backup restores; what equals today's defaults isn't stored.
    CHECK_EQ(next.api.restore("{\"config\":{\"brightness\":128,\"name\":\"lamp\",\"tuning\":{\"gain\":0.75}},"
                              "\"calibration\":0}"),
             Status::Ok);
    CHECK_EQ(next.brightness, 128);
    CHECK_EQ(storage.records.count("config"), 0u);
}

// captureDefaults() records each persisted default with emplace_back, which
// doubles the vector's capacity and keeps it: for TesserKIT's /sys that is a
// 2048 B block (128 pairs of node pointer and hash) on the 64-bit host for
// fewer entries, and on ESP32 up to ~0.5 KB of a 1 KB block sits unused.
// persistence() now gives the slack back, so the vector holds exactly its
// entries (docs/DESIGN.md section 12: 8 bytes per persisted value, no more).
TEST(persist_defaults_have_no_slack) {
    MemoryStorage storage;
    int a = 1, b = 2, c = 3, d = 4, e = 5;
    Api api;
    api.value("a", a).persist();
    api.value("b", b).persist();
    api.value("c", c).persist();
    api.value("d", d).persist();
    api.value("e", e).persist();
    api.persistence(storage);
    // Five persisted leaves: the vector holds five, and so its capacity (it
    // was eight before the shrink: emplace_back grew 1, 2, 4, 8).
    CHECK_EQ(api.defaultsCapacity(), 5u);
}

// A restore gives exactly the backed-up state, whatever changed since:
// values set back to their defaults included (docs/DESIGN.md section 12).
TEST(persist_restore_is_exact) {
    MemoryStorage storage;
    Settings s(&storage);
    cases::set(s.api, "/config/brightness", "7");        // A
    cases::set(s.api, "/config/name", "\"desk\"");        // B
    std::string backup = s.api.persistedState();
    cases::set(s.api, "/config/name", "\"attic\"");       // B again
    cases::set(s.api, "/config/tuning/gain", "2");       // C
    CHECK(s.api.save());
    CHECK_EQ(s.api.restore(backup), Status::Ok);
    CHECK_EQ(s.brightness, 7);
    CHECK_EQ(std::string(s.name), "desk");
    CHECK_EQ(s.gain, 0.5);  // C back at its default
    CHECK_EQ(storage.records["config"], "{\"brightness\":7,\"name\":\"desk\"}");  // still sparse
    // Undoing a restore with the backup taken just before it.
    std::string before = s.api.persistedState();
    cases::set(s.api, "/config/brightness", "128");
    CHECK_EQ(s.api.restore(before), Status::Ok);
    CHECK_EQ(s.brightness, 7);
}

// A key persisted on the device but kept out of backups: a backup restored
// on another device mustn't clone it, and an older backup carrying it
// leaves the current one alone.
TEST(persist_not_in_backups) {
    MemoryStorage storage;
    std::string key = "k1", fleet = "f1";
    int level = 1;
    {
        Settings s(&storage);
        auto& sys = s.api.object("sys").persist();
        sys.value("key", key).secret().backup(false);
        auto& peers = sys.object("peers").backup(false);  // a subtree
        peers.value("password", fleet).secret();
        sys.value("level", level);
        s.api.persistence(storage);  // defaults of the nodes declared since
        cases::set(s.api, "/sys", "{\"key\":\"k2\",\"peers\":{\"password\":\"f2\"},\"level\":3}");
        CHECK(s.api.save());
        CHECK_EQ(storage.records["sys"], "{\"key\":\"k2\",\"peers\":{\"password\":\"f2\"},\"level\":3}");
        std::string backup = s.api.persistedState();
        CHECK(backup.find("k2") == std::string::npos);
        CHECK(backup.find("f2") == std::string::npos);
        CHECK(backup.find("\"sys\":{\"level\":3}") != std::string::npos);

        // An older backup's key is ignored, not listed as skipped.
        std::vector<std::string> skipped;
        CHECK_EQ(s.api.restore("{\"sys\":{\"key\":\"old\",\"peers\":{\"password\":\"old\"},\"level\":2}}", &skipped),
                 Status::Ok);
        CHECK_EQ(key, "k2");
        CHECK_EQ(fleet, "f2");
        CHECK_EQ(level, 2);
        CHECK_EQ(skipped.size(), 0u);
        CHECK_EQ(storage.records["sys"], "{\"key\":\"k2\",\"peers\":{\"password\":\"f2\"},\"level\":2}");
    }
    // Loaded from storage as usual.
    key = fleet = "";
    Settings fresh(&storage);
    auto& sys = fresh.api.object("sys").persist();
    sys.value("key", key).backup(false);
    sys.object("peers").backup(false).value("password", fleet);
    sys.value("level", level);
    CHECK(fresh.api.load());
    CHECK_EQ(key, "k2");
    CHECK_EQ(fleet, "f2");
    CHECK(sys.child("key")->backedUp() == false);
    CHECK(sys.backup(true).backedUp());
}

// backup(false) on a field inside a list element: lists render whole, so the
// filter must reach inside the elements, not just the list's children.
// The storage record keeps the password; a backup does not.
TEST(persist_list_element_not_in_backups) {
    struct NodeEntry {
        std::string id;
        std::string user;
        std::string password;
    };
    MemoryStorage storage;
    Api api;
    std::vector<NodeEntry> nodes;
    auto& sys = api.object("sys").persist();
    sys.list("nodes", nodes, [](tesser::Object& o, NodeEntry& n) {
        o.value("id", n.id);
        o.value("user", n.user);
        o.value("password", n.password).secret().backup(false);
    }).key("id");
    api.persistence(storage);
    CHECK_EQ(cases::set(api, "/sys/nodes", "[{\"id\":\"10521c75f37c\",\"user\":\"show\",\"password\":\"device-pw\"}]").status,
             Status::Ok);
    CHECK(api.save());
    CHECK(storage.records["sys"].find("\"device-pw\"") != std::string::npos);
    std::string backup = api.persistedState();
    CHECK(backup.find("\"device-pw\"") == std::string::npos);
    CHECK(backup.find("\"10521c75f37c\"") != std::string::npos);
    CHECK(backup.find("\"show\"") != std::string::npos);
}

// Stored state from before a version goes through the migration first:
// TesserKIT drops values its devices froze at old defaults.
TEST(persist_migration) {
    MemoryStorage storage;
    storage.records["config"] = "{\"brightness\":128,\"label\":\"desk\",\"tuning\":{\"gain\":0.5}}";
    storage.records["calibration"] = "3";
    Settings s;
    s.gain = 0.75;  // this release's default
    std::vector<std::string> seen;
    s.api.persistVersion(1, [&](std::string_view record, uint32_t version, JsonVariant value) {
        seen.push_back(std::string(record) + "@" + std::to_string(version));
        if (record != "config") return true;
        if (value["tuning"]["gain"] == 0.5) value["tuning"].as<JsonObject>().remove("gain");  // the old default
        if (value["label"].is<const char*>()) {  // renamed
            value["name"] = value["label"];
            value.as<JsonObject>().remove("label");
        }
        return true;
    });
    s.api.persistence(storage);
    CHECK(s.api.load());
    CHECK_EQ(seen.size(), 2u);
    if (seen.size() == 2) CHECK_EQ(seen[0], "config@0");
    CHECK_EQ(s.gain, 0.75);
    CHECK_EQ(std::string(s.name), "desk");
    CHECK_EQ(s.calibration, 3);
    // Rewritten under the version, sparse: each record carrying it, then
    // "@version", then the records again, plain.
    CHECK_EQ(storage.records["@version"], "1");
    CHECK_EQ(storage.records["config"], "{\"name\":\"desk\"}");
    CHECK_EQ(storage.records["calibration"], "3");
    CHECK_EQ(storage.saves, 5);
    CHECK_EQ(s.api.persistedState(),
             "{\"@version\":1,\"config\":{\"brightness\":128,\"name\":\"desk\",\"tuning\":{\"gain\":0.75}},"
             "\"calibration\":3}");
    // Loaded again: current, no migration.
    seen.clear();
    Settings again;
    again.gain = 0.75;
    again.api.persistVersion(1, [&](std::string_view, uint32_t, JsonVariant) {
        seen.push_back("x");
        return true;
    });
    again.api.persistence(storage);
    CHECK(again.api.load());
    CHECK(seen.empty());
    CHECK_EQ(std::string(again.name), "desk");
    CHECK_EQ(again.calibration, 3);
    // A backup from before versions is migrated too; one record can be dropped.
    again.api.persistVersion(1, [&](std::string_view record, uint32_t, JsonVariant) { return record != "calibration"; });
    CHECK_EQ(again.api.restore("{\"calibration\":8,\"config\":{\"brightness\":5}}"), Status::Ok);
    CHECK_EQ(again.calibration, 3);
    CHECK_EQ(again.brightness, 5);
}

TEST(persist_unsaved_set) {
    // A set with Query::persist false (a DMX input driving a persisted
    // value) changes the value and notifies, but doesn't rewrite the record.
    MemoryStorage storage;
    Settings s(&storage);
    tesser::LocalClient local(s.api);
    tesser::Query q;
    q.persist = false;
    Status got = Status::Internal;
    auto done = [&got](Status st, JsonVariantConst) { got = st; };
    for (int i = 0; i < 20; i++) {
        CHECK(local.set("/config/brightness", std::to_string(i), done, q));
        s.api.poll(uint32_t(1000 + 100 * i));
    }
    local.process();
    CHECK_EQ(got, Status::Ok);
    CHECK_EQ(s.brightness, 19);
    s.api.poll(10000);
    CHECK_EQ(storage.saves, 0);
    // A save due already takes it along: the record holds current values.
    CHECK_EQ(cases::set(s.api, "/config/name", "\"desk\"").status, Status::Ok);
    CHECK(local.request(tesser::Op::Set, "/config/brightness", "5", done, q));
    s.api.poll(20000);
    s.api.poll(30000);
    CHECK_EQ(storage.saves, 1);
    CHECK_EQ(storage.records["config"], "{\"brightness\":5,\"name\":\"desk\"}");
}

// Notes whether each write ran under the API lock, and lets a test act
// from another task while one is being written.
struct WatchedStorage : MemoryStorage {
    tesser::Api* api = nullptr;
    std::vector<std::string> log;  // "<key> locked" or "<key> free"
    std::function<void(std::string_view key)> during;
    bool save(std::string_view key, const std::string& data) override {
        log.push_back(std::string(key) + (api && api->mutex().heldByMe() ? " locked" : " free"));
        if (during) during(key);
        return MemoryStorage::save(key, data);
    }
};

TEST(persist_writes_without_the_api_lock) {
    // A save renders its records under the API lock and writes them with
    // it let go: writing flash takes tens of ms, and requests (timed sets
    // most of all) would wait on it (docs/DESIGN.md section 12).
    WatchedStorage storage;
    Settings s(&storage, 1000);
    storage.api = &s.api;
    cases::set(s.api, "/config/brightness", "1");
    s.calibration = 5;
    s.api.changed("/calibration");
    // Another task takes the lock while a record is written, and changes
    // the record just written.
    storage.during = [&](std::string_view key) {
        if (key != "config") return;
        bool took = false;
        std::thread other([&] {
            for (int i = 0; i < 200 && !took; i++) {
                if (s.api.mutex().tryLock()) {
                    took = true;
                    s.brightness = 9;
                    s.api.changed("/config/brightness");
                    s.api.mutex().unlock();
                } else {
                    std::this_thread::sleep_for(std::chrono::milliseconds(5));
                }
            }
        });
        other.join();
        CHECK(took);
    };
    s.api.poll(10000);
    s.api.poll(11100);
    CHECK((storage.log == std::vector<std::string>{"config free", "calibration free"}));
    CHECK(storage.records["config"].find("\"brightness\":1") != std::string::npos);
    // The change made meanwhile is still unsaved: the next save writes it.
    storage.during = nullptr;
    s.api.poll(11200);
    s.api.poll(12300);
    CHECK_EQ(storage.log.size(), 3u);
    CHECK(storage.records["config"].find("\"brightness\":9") != std::string::npos);

    // save() too, unless the caller holds the lock already.
    // (calibration, every record, is written last.)
    CHECK(s.api.save());
    CHECK_EQ(storage.log.back(), "calibration free");
    {
        tesser::MutexGuard held(s.api.mutex());
        CHECK(s.api.save());
    }
    CHECK_EQ(storage.log.back(), "calibration locked");
    // A restore writes under the lock, as before.
    CHECK_EQ(s.api.restore("{\"config\":{\"brightness\":3}}"), Status::Ok);
    CHECK_EQ(storage.log.back(), "calibration locked");
}

// Refuses to save the keys in `refused` while `failing`, and those in
// `refusePlain` unless the record carries its version; with `full`, any
// key not stored yet too (NVS full, or LittleFS out of blocks).
struct RefusingStorage : MemoryStorage {
    std::vector<std::string> refused;
    std::vector<std::string> refusePlain;
    bool full = false;
    bool failing = true;
    bool save(std::string_view key, const std::string& data) override {
        if (failing && std::find(refused.begin(), refused.end(), key) != refused.end()) return false;
        if (failing && std::find(refusePlain.begin(), refusePlain.end(), key) != refusePlain.end() &&
            data.rfind("{\"@version\"", 0) != 0) {
            return false;
        }
        if (failing && full && !records.count(std::string(key))) return false;
        return MemoryStorage::save(key, data);
    }
};

// A migration whose rename isn't guarded: run twice on a record, it writes
// null over the renamed field (TesserKIT review 2026-10-27, T-API 10).
struct Renaming {
    std::vector<std::string> seen;
    bool operator()(std::string_view record, uint32_t version, JsonVariant value) {
        seen.push_back(std::string(record) + "@" + std::to_string(version));
        if (record == "config") {
            value["name"] = value["label"];
            value.as<JsonObject>().remove("label");
        }
        return true;
    }
};

void storeVersion0(MemoryStorage& storage) {
    storage.records["config"] = "{\"brightness\":128,\"label\":\"desk\"}";
    storage.records["calibration"] = "3";
}

TEST(persist_migration_partly_saved) {
    // The rewrite after a migration fails for one record, on a partition
    // that takes no new key either: the record it rewrote carries the new
    // version, so the next boot doesn't migrate it again, and poll()
    // finishes the rewrite once the storage takes it.
    RefusingStorage storage;
    storeVersion0(storage);
    storage.refused = {"calibration"};
    storage.full = true;
    Renaming migrate;
    {
        Settings s;
        s.api.persistVersion(1, std::ref(migrate));
        s.api.persistence(storage);
        CHECK(s.api.load());
        CHECK_EQ(storage.records.count("@version"), 0u);
        CHECK_EQ(storage.records["config"], "{\"@version\":1,\"@value\":{\"name\":\"desk\"}}");
        CHECK_EQ(storage.records["calibration"], "3");
    }
    // Rebooted before it could finish: config is in the new shape already.
    migrate.seen.clear();
    Settings s;
    s.api.persistVersion(1, std::ref(migrate));
    s.api.persistence(storage);
    CHECK(s.api.load());
    CHECK((migrate.seen == std::vector<std::string>{"calibration@0"}));
    CHECK_EQ(std::string(s.name), "desk");
    CHECK_EQ(s.calibration, 3);
    s.api.poll(100000);  // still refused: tried again later
    CHECK_EQ(storage.records.count("@version"), 0u);
    storage.failing = false;
    s.api.poll(102000);
    CHECK_EQ(storage.records["@version"], "1");
    CHECK_EQ(storage.records["config"], "{\"name\":\"desk\"}");
    CHECK_EQ(storage.records["calibration"], "3");
    // Done: nothing more to write.
    int saves = storage.saves;
    s.api.poll(110000);
    CHECK_EQ(storage.saves, saves);
}

TEST(persist_migration_version_unsaved) {
    // Every record rewritten, then "@version" refused: the records carry
    // the version, so the next boot migrates none of them; poll() writes
    // only the version, not the records again.
    RefusingStorage storage;
    storeVersion0(storage);
    storage.refused = {"@version"};
    Renaming migrate;
    {
        Settings s;
        s.api.persistVersion(1, std::ref(migrate));
        s.api.persistence(storage);
        CHECK(s.api.load());
        CHECK_EQ(migrate.seen.size(), 2u);
        CHECK_EQ(storage.records.count("@version"), 0u);
    }
    migrate.seen.clear();
    Settings s;
    s.api.persistVersion(1, std::ref(migrate));
    s.api.persistence(storage);
    CHECK(s.api.load());
    CHECK(migrate.seen.empty());
    CHECK_EQ(std::string(s.name), "desk");
    CHECK_EQ(s.calibration, 3);
    // A change saved meanwhile still carries the version.
    CHECK_EQ(cases::set(s.api, "/config/brightness", "9").status, Status::Ok);
    s.api.poll(100000);
    s.api.poll(102000);
    CHECK_EQ(storage.records["config"], "{\"@version\":1,\"@value\":{\"brightness\":9,\"name\":\"desk\"}}");
    int saves = storage.saves;
    storage.failing = false;
    s.api.poll(110000);
    CHECK_EQ(storage.records["@version"], "1");
    CHECK_EQ(storage.saves, saves + 3);  // the version, then both records plain
    CHECK_EQ(storage.records["config"], "{\"brightness\":9,\"name\":\"desk\"}");
    CHECK_EQ(storage.records["calibration"], "3");
}

TEST(persist_migration_plain_rewrite_fails) {
    // The plain rewrite after "@version" fails: the stamped records are
    // still right, and the rewrite is tried again, by poll() or, after a
    // reboot, by load().
    RefusingStorage storage;
    storeVersion0(storage);
    storage.refusePlain = {"config"};
    Renaming migrate;
    {
        Settings s;
        s.api.persistVersion(1, std::ref(migrate));
        s.api.persistence(storage);
        CHECK(s.api.load());
        CHECK_EQ(storage.records["@version"], "1");
        CHECK_EQ(storage.records["config"], "{\"@version\":1,\"@value\":{\"name\":\"desk\"}}");
        CHECK_EQ(storage.records["calibration"], "3");
        storage.failing = false;
        s.api.poll(100000);
        CHECK_EQ(storage.records["config"], "{\"name\":\"desk\"}");
        int saves = storage.saves;
        s.api.poll(110000);
        CHECK_EQ(storage.saves, saves);  // done
    }
    // Rebooted with a stamped record left: load() rewrites it plain,
    // without migrating it.
    storage.records["config"] = "{\"@version\":1,\"@value\":{\"name\":\"hall\"}}";
    migrate.seen.clear();
    Settings t;
    t.api.persistVersion(1, std::ref(migrate));
    t.api.persistence(storage);
    CHECK(t.api.load());
    CHECK(migrate.seen.empty());
    CHECK_EQ(std::string(t.name), "hall");
    CHECK_EQ(storage.records["config"], "{\"name\":\"hall\"}");
}

TEST(persist_migration_list_from_before_stamps) {
    // An unfinished migration as an earlier release recorded it: the
    // records it rewrote listed in "@migrated", unstamped. They aren't
    // migrated again; the list goes once "@version" is written.
    MemoryStorage storage;
    storage.records["config"] = "{\"name\":\"desk\"}";
    storage.records["calibration"] = "3";
    storage.records["@migrated"] = "1:config";
    Renaming migrate;
    Settings s;
    s.api.persistVersion(1, std::ref(migrate));
    s.api.persistence(storage);
    CHECK(s.api.load());
    CHECK((migrate.seen == std::vector<std::string>{"calibration@0"}));
    CHECK_EQ(std::string(s.name), "desk");
    CHECK_EQ(storage.records["@version"], "1");
    CHECK_EQ(storage.records.count("@migrated"), 0u);
    // A list for another version doesn't count.
    storeVersion0(storage);
    storage.records.erase("@version");
    storage.records["@migrated"] = "2:config";
    migrate.seen.clear();
    Settings t;
    t.api.persistVersion(1, std::ref(migrate));
    t.api.persistence(storage);
    CHECK(t.api.load());
    CHECK_EQ(migrate.seen.size(), 2u);
    CHECK_EQ(std::string(t.name), "desk");
}

TEST(persist_restore_version_unsaved) {
    // A restore whose "@version" write fails: the records it wrote carry
    // the version, and poll() writes it later.
    RefusingStorage storage;
    storage.failing = false;
    Renaming migrate;
    Settings s;
    s.api.persistVersion(1, std::ref(migrate));
    s.api.persistence(storage);
    s.api.load();
    CHECK_EQ(storage.records["@version"], "1");
    storage.records.erase("@version");  // as if lost
    storage.failing = true;
    storage.refused = {"@version"};
    Settings t;
    t.api.persistVersion(1, std::ref(migrate));
    t.api.persistence(storage);
    t.api.load();
    CHECK_EQ(t.api.restore("{\"@version\":0,\"config\":{\"label\":\"hall\"},\"calibration\":4}"), Status::Ok);
    CHECK_EQ(std::string(t.name), "hall");
    CHECK_EQ(storage.records["config"], "{\"@version\":1,\"@value\":{\"name\":\"hall\"}}");
    migrate.seen.clear();
    Settings u;
    u.api.persistVersion(1, std::ref(migrate));
    u.api.persistence(storage);
    u.api.load();
    CHECK(migrate.seen.empty());
    CHECK_EQ(std::string(u.name), "hall");
    CHECK_EQ(u.calibration, 4);
    storage.failing = false;
    t.api.poll(100000);
    CHECK_EQ(storage.records["@version"], "1");
    CHECK_EQ(storage.records["config"], "{\"name\":\"hall\"}");
}

inline size_t g_free = SIZE_MAX;
inline size_t freeProbe() { return g_free; }

// A record is written in one allocation of its exact size, from the byte
// budget: on a short heap it waits, still dirty.
TEST(persist_record_needs_room) {
    MemoryStorage storage;
    std::string notes;
    Settings s;
    s.api.value("notes", notes).persist();
    s.api.persistence(storage);
    notes = std::string(600, 'n');
    s.api.changed("/notes");
    size_t floor = tesser::heapFloor();
    tesser::setHeapFloor(8000);
    tesser::setFreeHeapProbe(&freeProbe);
    g_free = 8300;
    CHECK(!s.api.save());
    CHECK_EQ(storage.records.count("notes"), 0u);
    g_free = 20000;
    CHECK(s.api.save());
    tesser::setFreeHeapProbe(nullptr);
    tesser::setHeapFloor(floor);
    CHECK_EQ(storage.records["notes"].size(), 602u);
}

}  // namespace persistence_cases
