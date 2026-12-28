// Timed sets (docs/DESIGN.md sections 10.1.3 and 14.3): a set carrying the
// network time to apply it, checked when it arrives, held by the node's
// scheduler and applied at its time; streamed ones never merged, kept in
// order, several in flight.
#pragma once

#include <atomic>
#include <chrono>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "core_cases.h"
#include "route_cases.h"

namespace timed_cases {

using cases::Resp;
using tesser::Op;
using tesser::Query;
using tesser::Status;
using tesser::TimedWrite;

inline Query at(uint64_t us) {
    Query q;
    q.at = us;
    return q;
}

// A device whose scheduler keeps what it is given, and answers `answer`.
struct Scheduled {
    cases::Device d;
    std::vector<TimedWrite> writes;
    Status answer = Status::Ok;
    Scheduled() {
        d.api.setScheduler([this](TimedWrite&& w) {
            if (answer == Status::Ok) writes.push_back(std::move(w));
            return answer;
        });
    }
};

TEST(timed_set_on_the_wire) {
    // Strict: a node that predates "at" refuses the set rather than apply
    // it on arrival.
    CHECK_EQ(tesser::buildRequestEnvelope(1, Op::Set, "/a", at(1234567890123ULL), "1"),
             "{\"id\":1,\"op\":\"set\",\"path\":\"/a\",\"at\":1234567890123,\"v\":2,\"body\":1}");
    CHECK_EQ(tesser::buildRequestEnvelope(2, Op::Get, "/a", at(5), ""), "{\"id\":2,\"op\":\"get\",\"path\":\"/a\"}");

    cases::Device d;
    // No scheduler: refused.
    CHECK(cases::roundTrip(d.api, "{\"id\":3,\"op\":\"set\",\"path\":\"/lamp/on\",\"body\":true,\"at\":5,\"v\":2}")
              .find("\"error\":\"not_allowed\"") != std::string::npos);
    CHECK(!d.lamp.on);
    CHECK(cases::roundTrip(d.api, "{\"id\":4,\"op\":\"set\",\"path\":\"/lamp/on\",\"body\":true,\"at\":0}")
              .find("\"error\":\"bad_request\"") != std::string::npos);
    CHECK(cases::roundTrip(d.api, "{\"id\":5,\"op\":\"set\",\"path\":\"/lamp/on\",\"body\":true,\"at\":\"5\"}")
              .find("\"error\":\"bad_request\"") != std::string::npos);
    CHECK(cases::roundTrip(d.api, "{\"id\":6,\"op\":\"get\",\"path\":\"/lamp/on\",\"at\":5}")
              .find("\"message\":\"at is for set\"") != std::string::npos);
    // Over HTTP a GET's ?at= reaches the handler: refused there too.
    CHECK_EQ(cases::request(d.api, Op::Get, "/lamp/on", nullptr, at(5)).status, Status::BadRequest);
    CHECK(cases::roundTrip(d.api, "{\"op\":\"get\",\"path\":\"/\",\"view\":\"info\"}").find("\"at\"") !=
          std::string::npos);
}

TEST(timed_set_checked_then_scheduled) {
    Scheduled s;
    tesser::Api& api = s.d.api;
    Resp r = cases::request(api, Op::Set, "/lamp/on", "true", at(1000));
    CHECK_EQ(r.status, Status::Ok);
    CHECK_EQ(r.body, "null");
    CHECK(!s.d.lamp.on);  // not yet
    CHECK_EQ(s.writes.size(), 1u);
    if (s.writes.size() == 1) {
        CHECK_EQ(s.writes[0].path, "/lamp/on");
        CHECK_EQ(s.writes[0].body, "true");
        CHECK_EQ(s.writes[0].at, 1000u);
        CHECK(s.writes[0].persist);
        CHECK_EQ(api.applyTimed(s.writes[0]), Status::Ok);
        CHECK(s.d.lamp.on);
    }

    // Checked on arrival, as a set would be: nothing scheduled.
    CHECK_EQ(cases::request(api, Op::Set, "/lamp/brightness", "999", at(1)).status, Status::InvalidValue);
    CHECK_EQ(cases::request(api, Op::Set, "/sensors/serial", "1", at(1)).status, Status::ReadOnly);
    CHECK_EQ(cases::request(api, Op::Set, "/lamp/nothing", "1", at(1)).status, Status::NotFound);
    CHECK_EQ(cases::request(api, Op::Set, "/lamp", "{\"on\":1}", at(1)).status, Status::InvalidValue);
    CHECK_EQ(cases::request(api, Op::Set, "/lamp/*", "true", at(1)).status, Status::BadRequest);
    api.authorize(tesser::authorizers::readOnlyUnlessAuthenticated());
    CHECK_EQ(cases::request(api, Op::Set, "/lamp/on", "false", at(1)).status, Status::Unauthorized);
    api.authorize(nullptr);
    CHECK_EQ(s.writes.size(), 1u);

    // A patch and an action, applied later.
    Query q = at(2000);
    q.persist = false;
    CHECK_EQ(cases::request(api, Op::Set, "/lamp", "{\"on\":false,\"brightness\":10}", q).status, Status::Ok);
    CHECK_EQ(cases::request(api, Op::Set, "/lamp/toggle", "null", at(3000)).status, Status::Ok);
    CHECK_EQ(s.writes.size(), 3u);
    if (s.writes.size() == 3) {
        CHECK(!s.writes[1].persist);
        CHECK_EQ(api.applyTimed(s.writes[1]), Status::Ok);
        CHECK(!s.d.lamp.on);
        CHECK_EQ(s.d.lamp.brightness, 10);
        CHECK_EQ(s.d.toggles, 0);
        CHECK_EQ(api.applyTimed(s.writes[2]), Status::Ok);
        CHECK_EQ(s.d.toggles, 1);
        // Checked again when applied: the tree may have changed since.
        TimedWrite bad = s.writes[1];
        bad.body = "{\"brightness\":999}";
        CHECK_EQ(api.applyTimed(bad), Status::InvalidValue);
    }

    // What the scheduler answers.
    s.answer = Status::Timeout;
    r = cases::request(api, Op::Set, "/lamp/on", "true", at(4000));
    CHECK_EQ(r.status, Status::Timeout);
    CHECK(r.body.find("\"reason\":\"late\"") != std::string::npos);
    s.answer = Status::Busy;
    CHECK_EQ(cases::request(api, Op::Set, "/lamp/on", "true", at(4000)).status, Status::Busy);
    s.answer = Status::NotAllowed;
    CHECK_EQ(cases::request(api, Op::Set, "/lamp/on", "true", at(4000)).status, Status::NotAllowed);
    CHECK_EQ(s.writes.size(), 3u);
    CHECK(api.hasScheduler());
    api.setScheduler(nullptr);
    CHECK(!api.hasScheduler());
}

TEST(timed_sets_and_clock_from_two_threads) {
    // On a device the scheduler is the clock's: a timed set is checked under
    // the API lock and handed to the scheduler (Handler::timedSet), the
    // device holds the write, and its clock task applies it later with
    // applyTimed() while requests go on meanwhile. The suite ran both ends
    // from one thread (timed_set_checked_then_scheduled above). Here one
    // thread issues timed sets while another applies what the scheduler
    // recorded, under ThreadSanitizer: no race on the handover, the tree or
    // the writes' copies (a TimedWrite is a copy of everything, client
    // included).
    //
    // Lock order: the scheduler runs under the API lock and takes the
    // scheduler's own mutex; the clock copies the pending writes out under
    // that mutex and releases it before applyTimed() takes the API lock, so
    // the mutex is never held while the API lock is taken (the reverse of
    // the scheduler's order).
    cases::Device d;
    tesser::Api& api = d.api;
    constexpr int kSets = 24;
    std::vector<int> values(kSets, 0);     // the tree's values, by reference
    std::vector<std::string> names(kSets); // the API keeps the name's pointer:
                                           // they must outlive it (node.h)
    for (int i = 0; i < kSets; i++) {
        names[i] = "v" + std::to_string(i);
        api.object("s").value(names[i].c_str(), values[i]);
    }
    std::vector<tesser::TimedWrite> pending;
    std::mutex schedMutex;
    api.setScheduler([&pending, &schedMutex](tesser::TimedWrite&& w) {
        std::lock_guard<std::mutex> guard(schedMutex);
        pending.push_back(std::move(w));
        return Status::Ok;
    });
    std::atomic<bool> issued{false};
    std::atomic<int> applied{0};
    std::atomic<int> bad{0};
    std::atomic<bool> clockTimedOut{false};
    auto pendingLeft = [&] {  // under the mutex: the scheduler writes it
        std::lock_guard<std::mutex> guard(schedMutex);
        return !pending.empty();
    };
    std::thread clock([&] {
        auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
        while ((!issued.load() || pendingLeft()) && std::chrono::steady_clock::now() < deadline) {
            std::vector<tesser::TimedWrite> batch;
            {
                std::lock_guard<std::mutex> guard(schedMutex);
                batch.swap(pending);
            }
            for (const tesser::TimedWrite& w : batch) {
                // Outside the mutex: applyTimed() takes the API lock.
                if (api.applyTimed(w) == Status::Ok) {
                    applied++;
                } else {
                    bad++;
                }
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
        if (pendingLeft()) clockTimedOut = true;
    });
    for (int i = 0; i < kSets; i++) {
        std::string path = "/s/v" + std::to_string(i);
        std::string body = std::to_string(i + 1);
        Resp r = cases::request(api, Op::Set, path.c_str(), body.c_str(),
                                at(static_cast<uint64_t>(1000) + static_cast<uint64_t>(i)));
        if (r.status != Status::Ok) bad++;
    }
    issued = true;
    clock.join();
    CHECK(!clockTimedOut.load());
    CHECK_EQ(applied.load(), kSets);  // every write applied, once
    for (int i = 0; i < kSets; i++) {
        std::string path = "/s/v" + std::to_string(i);
        CHECK_EQ(cases::get(api, path.c_str()).body, std::to_string(i + 1));
    }
    CHECK_EQ(bad.load(), 0);
    api.setScheduler(nullptr);
}

// A timed set is checked on arrival (checkSet): like a plain set it takes
// no query options, so one carrying `at` plus another option is refused at
// once with "set takes no query options" and nothing reaches the scheduler.
// The fan-out path ('*' in the path) refuses the same way for a plain set.
TEST(timed_set_rejects_query_options) {
    Scheduled s;
    tesser::Api& api = s.d.api;
    Query q = at(1000);
    q.view = tesser::View::Schema;
    Resp r = cases::request(api, Op::Set, "/lamp/on", "true", q);
    CHECK_EQ(r.status, Status::BadRequest);
    CHECK(r.body.find("\"message\":\"set takes no query options\"") != std::string::npos);
    CHECK_EQ(s.writes.size(), 0u);
    CHECK(!s.d.lamp.on);

    // The fan-out path ('*' in the path) refuses the same way for a plain set.
    Query q2;
    q2.view = tesser::View::Schema;
    r = cases::request(api, Op::Set, "/lamp/*", "true", q2);
    CHECK_EQ(r.status, Status::BadRequest);
    CHECK(r.body.find("\"message\":\"set takes no query options\"") != std::string::npos);
}

// A timed set on an object is checked on arrival (checkSet): the body must
// be an object patching its children, so a scalar is refused at once with
// InvalidValue "expected object" and nothing reaches the scheduler.
TEST(timed_set_object_expects_object) {
    Scheduled s;
    tesser::Api& api = s.d.api;
    Resp r = cases::request(api, Op::Set, "/lamp", "5", at(1000));
    CHECK_EQ(r.status, Status::InvalidValue);
    CHECK(r.body.find("\"path\":\"/lamp\"") != std::string::npos);
    CHECK(r.body.find("\"message\":\"expected object\"") != std::string::npos);
    CHECK_EQ(s.writes.size(), 0u);
}

// A timed set on an Event is refused at arrival, as a plain set would be:
// events can't be set, and nothing reaches the scheduler.
TEST(timed_set_refuses_event_node) {
    Scheduled s;
    tesser::Api& api = s.d.api;
    api.event("pressed");
    Resp r = cases::request(api, Op::Set, "/pressed", "null", at(1000));
    CHECK_EQ(r.status, Status::NotAllowed);
    CHECK(r.body.find("\"path\":\"/pressed\"") != std::string::npos);
    CHECK(r.body.find("\"message\":\"events can't be set\"") != std::string::npos);
    CHECK_EQ(s.writes.size(), 0u);
}

// A timed set on a File node is refused at arrival, as a plain set would
// be: files aren't uploaded over HTTP, and nothing reaches the scheduler.
TEST(timed_set_refuses_file_node) {
    Scheduled s;
    tesser::Api& api = s.d.api;
    api.file("blob").text([] { return std::string("x"); }, nullptr);
    Resp r = cases::request(api, Op::Set, "/blob", "\"data\"", at(1000));
    CHECK_EQ(r.status, Status::NotAllowed);
    CHECK(r.body.find("\"path\":\"/blob\"") != std::string::npos);
    CHECK(r.body.find("\"message\":\"upload files over HTTP\"") != std::string::npos);
    CHECK_EQ(s.writes.size(), 0u);
}

// A timed set on a writable Custom node is checked on arrival by its
// validator and then scheduled; nothing is applied until its time.
TEST(timed_set_checks_custom_node) {
    Scheduled s;
    tesser::Api& api = s.d.api;
    std::vector<int> items{1};
    api.custom(
           "items",
           [&](tesser::JsonWriter& w) {
               w.beginArray();
               for (int i : items) w.integer(i);
               w.endArray();
           },
           [&](JsonVariantConst v) {
               items.clear();
               for (JsonVariantConst e : v.as<JsonArrayConst>()) items.push_back(e.as<int>());
               return Status::Ok;
           })
        .validate([](JsonVariantConst v) {
            return v.is<JsonArrayConst>() ? tesser::Check::ok()
                                          : tesser::Check::fail(Status::InvalidValue, "expected array");
        });
    Resp r = cases::request(api, Op::Set, "/items", "[2,3]", at(1000));
    CHECK_EQ(r.status, Status::Ok);
    CHECK_EQ(items.size(), 1u);  // checked only, not yet applied
    CHECK_EQ(s.writes.size(), 1u);
    if (s.writes.size() == 1) {
        CHECK_EQ(s.writes[0].path, "/items");
        CHECK_EQ(s.writes[0].body, "[2,3]");
        CHECK_EQ(api.applyTimed(s.writes[0]), Status::Ok);
    }
    CHECK_EQ(items.size(), 2u);
    if (items.size() == 2) {
        CHECK_EQ(items[0], 2);
        CHECK_EQ(items[1], 3);
    }

    // A body the validator refuses is refused at arrival, as a set would be.
    CHECK_EQ(cases::request(api, Op::Set, "/items", "7", at(1)).status, Status::InvalidValue);
    CHECK_EQ(s.writes.size(), 1u);
}

// A timed set on an Array is checked on arrival like a patch: each element
// against its validator. A body that fails is refused at once with the
// error and nothing reaches the scheduler; a valid one is scheduled, and
// applied at its time.
TEST(timed_set_checks_array_node) {
    Scheduled s;
    tesser::Api& api = s.d.api;
    std::vector<int> days = {1, 2};
    api.array("days", days).range(0, 6).maxSize(7);
    Resp r = cases::request(api, Op::Set, "/days", "[9]", at(1));
    CHECK_EQ(r.status, Status::InvalidValue);
    CHECK(r.body.find("\"path\":\"/days/0\"") != std::string::npos);
    CHECK(r.body.find("\"message\":\"out of range\"") != std::string::npos);
    CHECK_EQ(s.writes.size(), 0u);
    CHECK((days == std::vector<int>{1, 2}));  // checked only, nothing applied
    r = cases::request(api, Op::Set, "/days", "[0,3]", at(1000));
    CHECK_EQ(r.status, Status::Ok);
    CHECK_EQ(r.body, "null");
    CHECK((days == std::vector<int>{1, 2}));  // checked only, not yet applied
    CHECK_EQ(s.writes.size(), 1u);
    if (s.writes.size() == 1) {
        CHECK_EQ(s.writes[0].path, "/days");
        CHECK_EQ(s.writes[0].body, "[0,3]");
        CHECK_EQ(api.applyTimed(s.writes[0]), Status::Ok);
    }
    CHECK((days == std::vector<int>{0, 3}));
}

// A timed set on a List is checked on arrival like a patch: each element
// against its own values. A body that fails is refused at once with the
// error and nothing reaches the scheduler; a valid one is scheduled, and
// applied at its time.
TEST(timed_set_checks_list_node) {
    Scheduled s;
    tesser::Api& api = s.d.api;
    struct Row {
        int value = 0;
    };
    std::vector<Row> rows(2);
    api.list("rows", rows, [](tesser::Object& e, Row& r) {
        e.value("value", r.value).range(0, 10);
    });
    Resp r = cases::request(api, Op::Set, "/rows", "[{\"value\":99}]", at(1));
    CHECK_EQ(r.status, Status::InvalidValue);
    CHECK(r.body.find("\"path\":\"/rows/0/value\"") != std::string::npos);
    CHECK(r.body.find("\"message\":\"out of range\"") != std::string::npos);
    CHECK_EQ(s.writes.size(), 0u);
    CHECK((rows[0].value == 0 && rows[1].value == 0));  // checked only, nothing applied
    r = cases::request(api, Op::Set, "/rows", "[{\"value\":5},{\"value\":6}]", at(1000));
    CHECK_EQ(r.status, Status::Ok);
    CHECK_EQ(r.body, "null");
    CHECK((rows[0].value == 0 && rows[1].value == 0));  // checked only, not yet applied
    CHECK_EQ(s.writes.size(), 1u);
    if (s.writes.size() == 1) {
        CHECK_EQ(s.writes[0].path, "/rows");
        CHECK_EQ(s.writes[0].body, "[{\"value\":5},{\"value\":6}]");
        CHECK_EQ(api.applyTimed(s.writes[0]), Status::Ok);
    }
    CHECK((rows[0].value == 5 && rows[1].value == 6));
}

// A timed set on the root object: its path is stored as "/", and the patch
// may name objects inside it; applied at its time like any set.
TEST(timed_set_on_root_object) {
    Scheduled s;
    tesser::Api& api = s.d.api;
    Resp r = cases::request(api, Op::Set, "/", "{\"config\":{\"level\":7}}", at(1000));
    CHECK_EQ(r.status, Status::Ok);
    CHECK_EQ(s.d.level, 3);  // checked only, not yet applied
    CHECK_EQ(s.writes.size(), 1u);
    if (s.writes.size() == 1) {
        CHECK_EQ(s.writes[0].path, "/");
        CHECK_EQ(s.writes[0].body, "{\"config\":{\"level\":7}}");
        CHECK_EQ(api.applyTimed(s.writes[0]), Status::Ok);
    }
    CHECK_EQ(s.d.level, 7);
}

TEST(timed_stream_in_order) {
    // A master streams timed sets to a device: each one reaches the
    // scheduler, none merged, their times strictly increasing; several in
    // flight at once; applied as the master (writer tracking).
    route_cases::Defaults d;
    route_cases::Rig r;
    std::vector<TimedWrite> writes;
    Status answer = Status::Ok;
    r.dev.setScheduler([&](TimedWrite&& w) {
        if (answer == Status::Ok) writes.push_back(std::move(w));
        return answer;
    });
    std::vector<std::string> released;
    tesser::Object& out = *static_cast<tesser::Object*>(r.dev.child("out"));
    r.dev.trackWriter(out, [&](tesser::Node&, tesser::PeerLoss) { released.push_back("out"); });
    tesser::RemoteNode::setDefaultRouteOrder({tesser::TransportKind::Udp});
    tesser::RemoteNode& n = r.node();

    Query q = at(1000);
    q.persist = false;
    for (int i = 1; i <= 6; i++) CHECK_EQ(n.stream("/out/level", std::to_string(i), q), Status::Ok);
    CHECK_EQ(n.streamStats().sent, uint32_t(tesser::detail::SetStream::kTimedWindow));  // the rest wait
    r.advance(200);
    CHECK_EQ(n.streamStats().sent, 6u);
    CHECK_EQ(n.streamStats().merged, 0u);
    CHECK_EQ(n.streaming(), 0u);
    CHECK_EQ(writes.size(), 6u);
    uint64_t last = 0;
    bool ordered = true;
    for (size_t i = 0; i < writes.size(); i++) {
        ordered = ordered && writes[i].at > last && writes[i].body == std::to_string(i + 1);
        last = writes[i].at;
    }
    CHECK(ordered);
    if (writes.size() == 6) {
        CHECK_EQ(writes[0].at, 1000u);
        CHECK_EQ(writes[5].at, 1005u);  // one µs apart
        CHECK(!writes[0].persist);
        CHECK_EQ(writes[0].path, "/out/level");
        CHECK_EQ(r.level, 0);  // nothing applied on arrival
        for (const TimedWrite& w : writes) CHECK_EQ(r.dev.applyTimed(w), Status::Ok);
        CHECK_EQ(r.level, 6);
        CHECK((r.applied == std::vector<int>{1, 2, 3, 4, 5, 6}));
        CHECK_EQ(r.writer, "10521c75f301");  // the master's device
        tesser::PeerAddress writer;
        CHECK(r.dev.writerOf(out, writer));
    }

    // A later time keeps its own; an untimed set still merges as before.
    CHECK_EQ(n.stream("/out/level", "7", at(5000)), Status::Ok);
    r.advance(100);
    CHECK_EQ(writes.size(), 7u);
    if (writes.size() == 7) CHECK_EQ(writes[6].at, 5000u);

    // Late on the device: counted, reported, not sent again.
    std::vector<std::string> errors;
    n.onStreamError([&](const std::string& path, Status s, JsonVariantConst body) {
        errors.push_back(path + " " + tesser::toString(s) + " " + (body["reason"] | ""));
    });
    answer = Status::Timeout;
    CHECK_EQ(n.stream("/out/level", "8", at(6000)), Status::Ok);
    r.advance(200);
    CHECK_EQ(n.streamStats().late, 1u);
    CHECK_EQ(n.streamStats().failed, 1u);
    CHECK((errors == std::vector<std::string>{"/out/level timeout late"}));
    CHECK_EQ(n.streaming(), 0u);
    CHECK_EQ(writes.size(), 7u);
}

TEST(timed_set_through_a_gateway) {
    // A client's timed set to a remote node goes on with its time.
    route_cases::Defaults d;
    route_cases::Rig r;
    std::vector<TimedWrite> writes;
    r.dev.setScheduler([&](TimedWrite&& w) {
        writes.push_back(std::move(w));
        return Status::Ok;
    });
    tesser::LocalClient local(r.master);
    Status got = Status::Internal;
    CHECK(local.request(Op::Set, "/peers/lamp/out/level", "4",
                        [&](Status s, JsonVariantConst) { got = s; }, at(777)));
    r.advance(200);
    local.process();
    CHECK_EQ(got, Status::Ok);
    CHECK_EQ(writes.size(), 1u);
    if (writes.size() == 1) {
        CHECK_EQ(writes[0].at, 777u);
        CHECK_EQ(writes[0].path, "/out/level");
    }
    CHECK_EQ(r.level, 0);
}

TEST(timed_set_says_which_local_client_sent_it) {
    // A scheduler can take back what one of the firmware's clients queued.
    Scheduled s;
    tesser::LocalClient a(s.d.api), b(s.d.api);
    CHECK(a.id() != 0);
    CHECK(a.id() != b.id());
    a.set("/lamp/on", "true", nullptr, at(1000));
    b.set("/lamp/on", "false", nullptr, at(2000));
    cases::request(s.d.api, Op::Set, "/lamp/on", "true", at(3000));
    CHECK_EQ(s.writes.size(), 3u);
    if (s.writes.size() != 3) return;
    CHECK_EQ(s.writes[0].client.local, a.id());
    CHECK_EQ(s.writes[1].client.local, b.id());
    CHECK_EQ(s.writes[2].client.local, 0u);  // a transport's
}

TEST(local_client_writes_for_a_device) {
    // What a player writes for the device that started it is that device's:
    // at once or at a time, and released with it.
    Scheduled s;
    tesser::Api& api = s.d.api;
    tesser::Object& lamp = *static_cast<tesser::Object*>(api.child("lamp"));
    int released = 0;
    api.trackWriter(lamp, [&](tesser::Node&, tesser::PeerLoss) { released++; });
    const uint8_t mac[6] = {0x10, 0x52, 0x1c, 0x75, 0xf3, 0x01};
    const tesser::PeerAddress master = tesser::PeerAddress::fromBytes(mac, 6);
    tesser::PeerAddress writer;
    tesser::LocalClient c(api);

    c.set("/lamp/on", "true");
    CHECK(!api.writerOf(lamp, writer));
    c.setDevice(master);
    c.set("/lamp/on", "false");
    CHECK(api.writerOf(lamp, writer));
    CHECK(writer == master);
    api.writerLost(master, tesser::PeerLoss::Lost);
    CHECK_EQ(released, 1);

    c.set("/lamp/on", "true", nullptr, at(1000));
    CHECK(!api.writerOf(lamp, writer));  // only queued
    CHECK_EQ(s.writes.size(), 1u);
    if (s.writes.size() == 1) CHECK_EQ(api.applyTimed(s.writes[0]), Status::Ok);
    CHECK(api.writerOf(lamp, writer));
    CHECK(writer == master);

    c.setDevice(tesser::PeerAddress());  // this node's own again
    c.set("/lamp/on", "false");
    CHECK(!api.writerOf(lamp, writer));
    api.untrackWriter(lamp);
}

}  // namespace timed_cases
