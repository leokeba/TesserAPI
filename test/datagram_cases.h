// DatagramEndpoint over an in-memory link: the logic behind the NowTP
// transport, tested without radios.
#pragma once

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <deque>
#include <functional>
#include <mutex>
#include <string>
#include <vector>

#include "core_cases.h"

namespace datagram_cases {

using tesser::DatagramEndpoint;
using tesser::Delivery;
using tesser::PeerAddress;
using tesser::Status;

inline PeerAddress addr(uint8_t last) {
    uint8_t mac[6] = {0x10, 0x52, 0x1c, 0x75, 0xf3, last};
    return PeerAddress::fromBytes(mac, 6);
}

// Messages in flight between endpoints; deliver() hands them over.
struct Net {
    struct Frame {
        PeerAddress from, to;
        std::string text;
        Delivery delivery;
    };
    std::deque<Frame> frames;
    std::mutex mutex;  // the link: sender() and run() may run on different threads
    // Woken by sender() when a frame lands, so a pump thread waits on a
    // condition (waitForWork) instead of sleeping a fixed interval between
    // passes. Guarded by mutex, like frames.
    std::condition_variable framesCv;
    std::vector<std::pair<PeerAddress, DatagramEndpoint*>> nodes;
    // The link's clock: a case's worker thread may advance it while the
    // endpoint reads it (its clock function), as on target the worker task
    // and the application task race there.
    std::atomic<uint32_t> clock{1000};
    bool dropAll = false;
    int room = -1;  // messages the link still takes before it refuses (full); -1: any

    // A link down between two endpoints: its frames are lost, as with
    // dropAll, but only on that pair. Models a route going offline — nothing
    // flows it, so no endpoint re-onlines it from traffic.
    std::vector<std::pair<PeerAddress, PeerAddress>> downLinks;  // mutex held
    bool linkDown(const PeerAddress& a, const PeerAddress& b) const {  // mutex held
        for (const auto& l : downLinks)
            if ((l.first == a && l.second == b) || (l.first == b && l.second == a)) return true;
        return false;
    }
    void setLinkDown(const PeerAddress& a, const PeerAddress& b, bool down) {
        std::lock_guard<std::mutex> lock(mutex);
        for (size_t i = 0; i < downLinks.size(); i++) {
            if ((downLinks[i].first == a && downLinks[i].second == b) ||
                (downLinks[i].first == b && downLinks[i].second == a)) {
                if (!down) downLinks.erase(downLinks.begin() + static_cast<std::ptrdiff_t>(i));
                return;
            }
        }
        if (down) downLinks.emplace_back(a, b);
    }

    DatagramEndpoint::SendFn sender(PeerAddress self) {
        return [this, self](const PeerAddress& to, const std::string& m, Delivery d) {
            tesser::testing::HeapExempt link;  // the link's buffers (heap_cases.h)
            if (room == 0) return false;
            if (room > 0) room--;
            if (!dropAll) {
                std::lock_guard<std::mutex> lock(mutex);
                if (!linkDown(self, to)) {
                    frames.push_back(Frame{self, to, m, d});
                    framesCv.notify_all();
                }
            }
            return true;
        };
    }
    // Waits until a frame is waiting, `stopped()` is true, or `maxWait`
    // passes — whichever comes first. A deadline, not a fixed sleep: a
    // sender wakes the wait at once, and the cap only bounds how long a
    // pump waits before re-checking deadlines (a clock it advances, a
    // call expiring) while the link is idle.
    void waitForWork(const std::function<bool()>& stopped, std::chrono::milliseconds maxWait) {
        std::unique_lock<std::mutex> lock(mutex);
        framesCv.wait_for(lock, maxWait, [&] { return stopped() || !frames.empty(); });
    }
    DatagramEndpoint::ClockFn clockFn() {
        return [this] { return clock.load(); };
    }
    // Delivers and processes until quiet. The link's lock is only held while
    // popping, so a reply sent from within a delivery can re-enter sender().
    void run() {
        for (int round = 0; round < 20; round++) {
            bool any = false;
            while (true) {
                Frame f;
                {
                    tesser::testing::HeapExempt link;
                    std::lock_guard<std::mutex> lock(mutex);
                    if (frames.empty()) break;
                    f = std::move(frames.front());
                    frames.pop_front();
                }
                for (auto& n : nodes) {
                    if (n.first == f.to) n.second->receive(f.from, f.text.data(), f.text.size(), f.delivery == Delivery::Reliable);
                }
                any = true;
            }
            for (auto& n : nodes) any = n.second->process() || any;
            if (!any) break;
        }
    }
};

struct Result {
    bool called = false;
    Status status = Status::Internal;
    std::string body;
};

inline DatagramEndpoint::ResponseHandler capture(Result& r) {
    return [&r](Status s, JsonVariantConst body) {
        r.called = true;
        r.status = s;
        r.body.clear();
        serializeJson(body, r.body);
    };
}

TEST(datagram_request_response) {
    cases::Device dev;
    Net net;
    DatagramEndpoint server(&dev.api, tesser::TransportKind::NowTP, net.sender(addr(2)), net.clockFn());
    DatagramEndpoint client(nullptr, tesser::TransportKind::NowTP, net.sender(addr(1)), net.clockFn());
    net.nodes = {{addr(1), &client}, {addr(2), &server}};

    Result r;
    tesser::Query q;
    q.keys = "on,brightness";
    CHECK(client.request(addr(2), tesser::Op::Get, "/lamp", std::string_view(), capture(r), q));
    net.run();
    CHECK(r.called);
    CHECK_EQ(r.status, Status::Ok);
    CHECK_EQ(r.body, "{\"on\":false,\"brightness\":128}");

    Result w;
    CHECK(client.request(addr(2), tesser::Op::Set, "/lamp/brightness", std::string_view("77"), capture(w)));
    net.run();
    CHECK_EQ(w.status, Status::Ok);
    CHECK_EQ(dev.lamp.brightness, 77);

    Result e;
    CHECK(client.request(addr(2), tesser::Op::Set, "/lamp/brightness", std::string_view("777"), capture(e)));
    net.run();
    CHECK_EQ(e.status, Status::InvalidValue);
    CHECK(e.body.find("out of range") != std::string::npos);
    CHECK_EQ(client.pendingCalls(), 0u);
    CHECK_EQ(server.stats().requests, 3u);
}

TEST(datagram_unreliable_set_rejected) {
    cases::Device dev;
    Net net;
    DatagramEndpoint server(&dev.api, tesser::TransportKind::NowTP, net.sender(addr(2)), net.clockFn());
    const char* req = "{\"id\":4,\"op\":\"set\",\"path\":\"/lamp/on\",\"body\":true}";
    server.receive(addr(1), req, strlen(req), false);
    server.process();
    CHECK_EQ(net.frames.size(), 1u);
    if (!net.frames.empty()) {
        CHECK(net.frames[0].text.find("\"status\":\"not_allowed\"") != std::string::npos);
        CHECK(net.frames[0].to == addr(1));
    }
    CHECK(!dev.lamp.on);

    // A broadcast get is fine.
    net.frames.clear();
    const char* get = "{\"id\":5,\"op\":\"get\",\"path\":\"/lamp/on\"}";
    server.receive(addr(1), get, strlen(get), false);
    server.process();
    CHECK_EQ(net.frames.size(), 1u);
    if (!net.frames.empty()) CHECK_EQ(net.frames[0].text, "{\"id\":5,\"status\":\"ok\",\"body\":false}");
}

// Request bodies nest no deeper than over HTTP, though the endpoint parses
// replies of any depth a node writes.
TEST(datagram_request_nesting) {
    tesser::Api api;
    int x = 0;
    api.object("a").object("b").object("c").value("x", x);
    api.config().maxDepth = 3;
    Net net;
    DatagramEndpoint server(&api, tesser::TransportKind::NowTP, net.sender(addr(2)), net.clockFn());
    const char* ok = "{\"id\":1,\"op\":\"set\",\"path\":\"/\",\"body\":{\"a\":{\"b\":{\"c\":{\"x\":1}}}}}";
    server.receive(addr(1), ok, strlen(ok), true);
    server.process();
    CHECK_EQ(x, 1);
    const char* deep = "{\"id\":2,\"op\":\"set\",\"path\":\"/\",\"body\":{\"a\":{\"b\":{\"c\":{\"x\":[2]}}}}}";
    server.receive(addr(1), deep, strlen(deep), true);
    server.process();
    CHECK_EQ(net.frames.size(), 2u);
    if (net.frames.size() == 2) CHECK(net.frames[1].text.find("envelope nested too deeply") != std::string::npos);
    CHECK_EQ(x, 1);
}

TEST(datagram_timeouts_and_forget) {
    Net net;
    net.dropAll = true;
    DatagramEndpoint client(nullptr, tesser::TransportKind::NowTP, net.sender(addr(1)), net.clockFn());
    Result r1, r2;
    CHECK(client.request(addr(9), tesser::Op::Get, "/", std::string_view(), capture(r1), tesser::Query(), 500));
    CHECK(client.request(addr(8), tesser::Op::Get, "/", std::string_view(), capture(r2), tesser::Query(), 5000));
    net.clock += 499;
    client.process();
    CHECK(!r1.called);
    net.clock += 1;
    client.process();
    CHECK(r1.called);
    CHECK_EQ(r1.status, Status::Timeout);
    CHECK(!r2.called);
    client.forgetPeer(addr(8));
    CHECK(!r2.called);  // takes effect in process(), never inside a link callback
    client.process();
    CHECK(r2.called);
    CHECK_EQ(r2.status, Status::Timeout);
    CHECK_EQ(client.stats().timeouts, 2u);
}

TEST(datagram_limits) {
    cases::Device dev;
    Net net;
    DatagramEndpoint::Options opts;
    opts.queueLimit = 2;
    opts.maxCalls = 1;
    DatagramEndpoint server(&dev.api, tesser::TransportKind::NowTP, net.sender(addr(2)), net.clockFn(), opts);
    const char* req = "{\"id\":1,\"op\":\"get\",\"path\":\"/lamp/on\"}";
    for (int i = 0; i < 3; i++) server.receive(addr(1), req, strlen(req), true);
    // The third was answered "busy" immediately, from receive().
    CHECK_EQ(net.frames.size(), 1u);
    if (!net.frames.empty()) CHECK(net.frames[0].text.find("\"status\":\"busy\"") != std::string::npos);
    server.process();
    CHECK_EQ(net.frames.size(), 3u);

    // Garbage and stray responses are counted, not answered.
    net.frames.clear();
    server.receive(addr(1), "nope", 4, true);
    const char* stray = "{\"id\":99,\"status\":\"ok\",\"body\":1}";
    server.receive(addr(1), stray, strlen(stray), true);
    server.process();
    CHECK_EQ(net.frames.size(), 0u);
    CHECK_EQ(server.stats().unmatched, 1u);

    Result r;
    CHECK(server.request(addr(3), tesser::Op::Get, "/", std::string_view(), capture(r)));
    CHECK(!server.request(addr(3), tesser::Op::Get, "/", std::string_view(), capture(r)));  // maxCalls
}

// The call table counts its own fullness (docs/DESIGN.md section 10.3): the
// calls it refused because it was full, and the most it ever held. The
// refusals are silent (a gateway's console is shared with its frames), so a
// running board shows them nowhere else.
TEST(datagram_call_table_stats) {
    cases::Device dev;
    Net net;
    DatagramEndpoint::Options opts;
    opts.maxCalls = 2;
    DatagramEndpoint client(nullptr, tesser::TransportKind::NowTP, net.sender(addr(1)), net.clockFn(), opts);
    DatagramEndpoint server(&dev.api, tesser::TransportKind::NowTP, net.sender(addr(2)), net.clockFn(), opts);
    net.nodes = {{addr(1), &client}, {addr(2), &server}};

    CHECK_EQ(client.stats().callsFull, 0u);
    CHECK_EQ(client.stats().callsPeak, 0u);
    CHECK_EQ(client.pendingCalls(), 0u);

    Result r1, r2, r3;
    CHECK(client.request(addr(2), tesser::Op::Get, "/lamp/on", std::string_view(), capture(r1)));
    CHECK(client.request(addr(2), tesser::Op::Get, "/lamp/off", std::string_view(), capture(r2)));
    CHECK_EQ(client.pendingCalls(), 2u);
    CHECK_EQ(client.stats().callsPeak, 2u);

    // Full: the next call is refused without taking a slot, and counted.
    CHECK(!client.request(addr(2), tesser::Op::Get, "/lamp", std::string_view(), capture(r3)));
    CHECK_EQ(client.stats().callsFull, 1u);
    CHECK_EQ(client.pendingCalls(), 2u);

    // So is a broadcast keeping its slot for the replies (one without a
    // handler has no id to match, and never takes a slot).
    int broadcastReplies = 0;
    CHECK(!client.broadcast(addr(2), tesser::Op::Get, "/lamp", std::string_view(),
                            [&broadcastReplies](const PeerAddress&, Status, JsonVariantConst) { broadcastReplies++; }));
    CHECK_EQ(client.stats().callsFull, 2u);

    // The replies free the slots: the current count drops, the peak stays.
    net.run();
    CHECK(r1.called);
    CHECK(r2.called);
    CHECK_EQ(client.pendingCalls(), 0u);
    CHECK_EQ(client.stats().callsPeak, 2u);
    CHECK_EQ(client.stats().callsFull, 2u);
}

TEST(datagram_deferred) {
    tesser::Api api;
    tesser::Pending held;
    api.action("slow", [&](tesser::Call& call) { held = call.defer(); });
    Net net;
    DatagramEndpoint server(&api, tesser::TransportKind::NowTP, net.sender(addr(2)), net.clockFn());
    DatagramEndpoint client(nullptr, tesser::TransportKind::NowTP, net.sender(addr(1)), net.clockFn());
    net.nodes = {{addr(1), &client}, {addr(2), &server}};
    Result r;
    CHECK(client.request(addr(2), tesser::Op::Set, "/slow", std::string_view(), capture(r)));
    net.run();
    CHECK(!r.called);
    held.replyWith([](tesser::JsonWriter& w) {
        w.beginObject();
        w.key("done");
        w.boolean(true);
        w.endObject();
    });
    net.run();
    CHECK(r.called);
    CHECK_EQ(r.body, "{\"done\":true}");
}

TEST(datagram_envelope_builder) {
    tesser::Query q;
    q.depth = 2;
    q.keys = "a,b";
    q.view = tesser::View::Schema;
    CHECK_EQ(tesser::buildRequestEnvelope(7, tesser::Op::Get, "/x", q, std::string_view()),
             "{\"id\":7,\"op\":\"get\",\"path\":\"/x\",\"depth\":2,\"keys\":\"a,b\",\"view\":\"schema\",\"v\":2}");
    CHECK_EQ(tesser::buildRequestEnvelope(8, tesser::Op::Set, "", tesser::Query(), "{\"a\":1}"),
             "{\"id\":8,\"op\":\"set\",\"path\":\"/\",\"body\":{\"a\":1}}");
}

TEST(datagram_subscribe_events_envelope) {
    // Subscribe's "events" key on the wire (docs/DESIGN.md section 10.1.2):
    // false keeps events out; a string keeps only the events with that ui
    // hint (section 11), and goes without "v", since a node that predates
    // it refuses a string there rather than ignore it.
    tesser::Query off;
    off.events = false;
    CHECK_EQ(tesser::buildRequestEnvelope(9, tesser::Op::Subscribe, "/x", off, std::string_view()),
             "{\"id\":9,\"op\":\"sub\",\"path\":\"/x\",\"events\":false,\"v\":2}");
    tesser::Query hinted;
    hinted.eventHint = "toast";
    CHECK_EQ(tesser::buildRequestEnvelope(10, tesser::Op::Subscribe, "/x", hinted, std::string_view()),
             "{\"id\":10,\"op\":\"sub\",\"path\":\"/x\",\"events\":\"toast\"}");
}

TEST(datagram_request_built_held_for_auth) {
    // A requestBuilt() call to a peer whose token isn't answered yet waits
    // for the "auth" answer, then goes with its envelope rebuilt from its
    // builder (docs/DESIGN.md section 13.3).
    cases::Device dev;
    dev.api.authenticate([](std::string_view t) {
        return t == "secret" ? tesser::Access::Admin : tesser::Access::Public;
    });
    Net net;
    DatagramEndpoint server(&dev.api, tesser::TransportKind::NowTP, net.sender(addr(2)), net.clockFn());
    DatagramEndpoint client(nullptr, tesser::TransportKind::NowTP, net.sender(addr(1)), net.clockFn());
    net.nodes = {{addr(1), &client}, {addr(2), &server}};

    client.setPeerToken(addr(2), "secret");
    Result r;
    CHECK(client.requestBuilt(addr(2),
                              [](uint32_t id, DatagramEndpoint::EnvelopeOut& out) {
                                  // A plain get: no options in the envelope.
                                  out.append(tesser::buildRequestEnvelope(id, tesser::Op::Get, "/lamp", tesser::Query(),
                                                                          std::string_view()));
                                  return true;
                              },
                              capture(r)));
    CHECK_EQ(client.pendingCalls(), 2u);  // the in-flight "auth" and the held call

    net.run();
    CHECK(r.called);
    CHECK_EQ(r.status, Status::Ok);
    CHECK_EQ(r.body, "{\"on\":false,\"brightness\":128,\"label\":\"desk\"}");
    CHECK(client.grantedAccess(addr(2)) == tesser::Access::Admin);
    CHECK_EQ(server.stats().requests, 2u);  // the "auth" and the rebuilt get
    CHECK_EQ(client.pendingCalls(), 0u);
}

TEST(datagram_broadcast_send_failure) {
    // A broadcast whose send fails: the call never went out, so no node can
    // answer it. CallTable::broadcast() drops it again -- the slot is erased,
    // not left to expire as a timeout -- and returns false without calling
    // onReply (docs/DESIGN.md section 13.3).
    uint32_t clock = 1000;
    bool attempted = false;
    DatagramEndpoint client(nullptr, tesser::TransportKind::NowTP,
                            [&](const PeerAddress&, const std::string&, Delivery) {
                                attempted = true;
                                return false;  // the link is down: nothing goes out
                            },
                            [&clock] { return clock; });
    bool replied = false;
    CHECK(!client.broadcast(addr(2), tesser::Op::Set, "/lamp", "",
                            [&](const PeerAddress&, Status, JsonVariantConst) { replied = true; }));
    CHECK(attempted);
    CHECK(!replied);
    CHECK_EQ(client.pendingCalls(), 0u);  // the failed call left nothing behind
}

TEST(datagram_request_json_variant_body) {
    // request() with a JsonVariantConst body: the body is serialized into the
    // envelope's "body" and sent as a text body would be (docs/DESIGN.md
    // section 10.1), so the node applies it as if it had been written out.
    cases::Device dev;
    Net net;
    DatagramEndpoint server(&dev.api, tesser::TransportKind::NowTP, net.sender(addr(2)), net.clockFn());
    DatagramEndpoint client(nullptr, tesser::TransportKind::NowTP, net.sender(addr(1)), net.clockFn());
    net.nodes = {{addr(1), &client}, {addr(2), &server}};
    Result r;
    JsonDocument doc;
    doc["on"] = true;
    CHECK(client.request(addr(2), tesser::Op::Set, "/lamp", doc, capture(r)));
    net.run();
    CHECK(r.called);
    CHECK_EQ(r.status, Status::Ok);
    CHECK(dev.lamp.on);
    CHECK_EQ(dev.lamp.brightness, 128);  // untouched: the body set only "on"
}

// A typed object argument for the datagram cases: the shape of action_cases'
// Target/Fixture (test/action_cases.h), kept local so the datagram cases need
// nothing from action_cases.h.
struct Target {
    std::string name = "New target";
    float az = 180;
    float el = 30;
};

inline void describe(tesser::Object& o, Target& t) {
    o.value("name", t.name);
    o.value("az", t.az).range(0, 360).unit("°");
    o.value("el", t.el).range(-90, 90);
}

struct Fixture {
    tesser::Api api;
    std::vector<Target> added;

    Fixture() { api.object("helio").action("add", [this](const Target& t) { added.push_back(t); }); }
};

TEST(datagram_object_arg_body) {
    // A typed object action over a datagram request: the client's Op::Set
    // carries the argument as the envelope's JSON object body, and the server
    // Api fills the typed argument and runs the action (docs/DESIGN.md
    // sections 4.2 and 10.1). Until this case the object-body delivery on
    // this path was verified only by code reading: object_arg_envelope_body
    // covers the LineTransport and object_arg_call the direct cases::set.
    Fixture f;
    Net net;
    DatagramEndpoint server(&f.api, tesser::TransportKind::NowTP, net.sender(addr(2)), net.clockFn());
    DatagramEndpoint client(nullptr, tesser::TransportKind::NowTP, net.sender(addr(1)), net.clockFn());
    net.nodes = {{addr(1), &client}, {addr(2), &server}};
    Result r;
    JsonDocument doc;
    doc["name"] = "Mercury";
    doc["az"] = 90;
    CHECK(client.request(addr(2), tesser::Op::Set, "/helio/add", doc, capture(r)));
    net.run();
    CHECK(r.called);
    CHECK_EQ(r.status, Status::Ok);
    CHECK_EQ(r.body, "null");  // the action returns nothing
    CHECK_EQ(f.added.size(), 1u);
    if (f.added.size() == 1u) {
        CHECK_EQ(f.added[0].name, "Mercury");
        CHECK_EQ(f.added[0].az, 90.0f);
        CHECK_EQ(f.added[0].el, 30.0f);  // omitted: the default
    }
}

TEST(datagram_queued_subscribe_keeps_subscriber) {
    // In queued mode a peer's first sub waits for poll() with the peer's
    // subscriber: it isn't deleted for having no subscription yet. A queued
    // sub that is refused leaves nothing behind once process() looks again.
    cases::Device dev;
    dev.api.config().queued = true;
    Net net;
    DatagramEndpoint server(&dev.api, tesser::TransportKind::NowTP, net.sender(addr(2)), net.clockFn());
    DatagramEndpoint client(nullptr, tesser::TransportKind::NowTP, net.sender(addr(1)), net.clockFn());
    net.nodes = {{addr(1), &client}, {addr(2), &server}};
    Result r;
    CHECK(client.request(addr(2), tesser::Op::Subscribe, "/lamp", std::string_view(), capture(r)));
    net.run();
    CHECK_EQ(dev.api.queuedRequests(), 1u);
    CHECK_EQ(server.peerSubscribers(), 1u);
    dev.api.poll();
    net.run();
    CHECK(r.called);
    CHECK_EQ(r.status, Status::Ok);
    CHECK_EQ(dev.api.subscriptionCount(), 1u);
    {
        tesser::Lock lock(dev.api);
        dev.lamp.brightness = 9;
    }
    dev.api.changed("/lamp/brightness");
    dev.api.poll();
    net.run();
    CHECK_EQ(server.peerSubscribers(), 1u);

    Result refused;
    DatagramEndpoint other(nullptr, tesser::TransportKind::NowTP, net.sender(addr(3)), net.clockFn());
    net.nodes.push_back({addr(3), &other});
    CHECK(other.request(addr(2), tesser::Op::Subscribe, "/nothing", std::string_view(), capture(refused)));
    net.run();
    CHECK_EQ(server.peerSubscribers(), 2u);
    dev.api.poll();
    net.run();
    CHECK_EQ(refused.status, Status::NotFound);
    CHECK_EQ(server.peerSubscribers(), 1u);
}

TEST(datagram_dropped_forward_answers) {
    // A forwarded request in flight when its remote node's endpoint is
    // destroyed: the call goes without its handlers running, yet the client
    // hears, and the pending slot comes back.
    cases::Device gw;
    Net net;
    DatagramEndpoint client(nullptr, tesser::TransportKind::NowTP, net.sender(addr(1)), net.clockFn());
    DatagramEndpoint server(&gw.api, tesser::TransportKind::NowTP, net.sender(addr(2)), net.clockFn());
    auto* far = new DatagramEndpoint(
        nullptr, tesser::TransportKind::NowTP,
        [](const tesser::PeerAddress&, std::string, tesser::Delivery) { return true; }, net.clockFn());
    net.nodes = {{addr(1), &client}, {addr(2), &server}};
    {
        tesser::Lock lock(gw.api);
        gw.api.object("peers").remote("far", *far, addr(9));
    }
    Result r;
    CHECK(client.request(addr(2), tesser::Op::Get, "/peers/far/x", std::string_view(), capture(r)));
    net.run();
    CHECK_EQ(gw.api.pending(), 1);
    delete far;
    CHECK_EQ(gw.api.pending(), 0);
    net.run();
    CHECK(r.called);
    CHECK_EQ(r.status, Status::Internal);
}

TEST(datagram_forget_all) {
    // A link that stops forgets every peer it knows: heard from, called,
    // holding a subscription. Calls fail and each lost peer is reported.
    cases::Device dev;
    Net net;
    DatagramEndpoint server(&dev.api, tesser::TransportKind::NowTP, net.sender(addr(2)), net.clockFn());
    DatagramEndpoint client(nullptr, tesser::TransportKind::NowTP, net.sender(addr(1)), net.clockFn());
    net.nodes = {{addr(1), &client}, {addr(2), &server}};
    Result sub;
    CHECK(client.request(addr(2), tesser::Op::Subscribe, "/lamp", std::string_view(), capture(sub)));
    net.run();
    CHECK_EQ(dev.api.subscriptionCount(), 1u);
    std::vector<tesser::PeerLoss> lost;
    client.onPeerLost([&](const tesser::PeerAddress&, const tesser::PeerAddress&, tesser::PeerLoss why) { lost.push_back(why); });
    Result call;
    net.dropAll = true;
    CHECK(client.request(addr(2), tesser::Op::Get, "/lamp", std::string_view(), capture(call)));
    client.forgetAll(tesser::PeerLoss::Stopped);
    server.forgetAll(tesser::PeerLoss::Stopped);
    client.process();
    server.process();
    CHECK(call.called);
    CHECK(call.status != Status::Ok);
    CHECK_EQ(lost.size(), 1u);
    if (!lost.empty()) CHECK(lost[0] == tesser::PeerLoss::Stopped);
    CHECK_EQ(dev.api.subscriptionCount(), 0u);
    CHECK_EQ(server.peerSubscribers(), 0u);
}

TEST(peer_table_parts_last_apart) {
    using Table = tesser::detail::PeerTable;
    Table t(tesser::TransportKind::Udp);
    PeerAddress a = addr(1);
    // One record, whatever it was first known by.
    t.setAdvertised(a, 0x11, 2);
    CHECK_EQ(t.peers().size(), 1u);
    CHECK(t.known(a) == nullptr);
    t.learn(a, 100).maxMessage = 512;
    CHECK_EQ(t.peers().size(), 1u);
    CHECK(t.known(a) != nullptr && t.known(a)->online);
    CHECK_EQ(t.find(a)->schemaHash, 0x11u);
    CHECK_EQ(t.find(a)->device.length, 0u);  // only NowTP's addresses are devices
    t.present(a).token = "out";
    t.holdToken(a, "in", 8);
    std::string token;
    CHECK(t.heldToken(a, token));
    CHECK_EQ(token, "in");
    CHECK_EQ(t.presented(a)->token, "out");

    // Forgotten as heard, it is still what it advertised and its tokens.
    for (uint8_t i = 2; i < 50; i++) t.learn(addr(i), 200 + i);
    CHECK(t.known(a) == nullptr);
    CHECK(t.find(a) != nullptr);
    CHECK(t.find(a)->advertised);
    CHECK_EQ(t.find(a)->device.length, 0u);
    CHECK_EQ(t.find(a)->maxMessage, 0u);
    CHECK(t.presented(a) != nullptr);
    CHECK(t.heldToken(a, token));
    // The last part gone, the record goes.
    t.dropHeldToken(a);
    CHECK(!t.heldToken(a, token));
    CHECK(t.presented(a) != nullptr);
    t.stopPresenting(a);
    CHECK(t.presented(a) == nullptr);
    CHECK(t.find(a) != nullptr);  // advertised
    for (uint8_t i = 60; i < 108; i++) t.setAdvertised(addr(i), i, 2);
    CHECK(t.find(a) == nullptr);
    CHECK_EQ(t.peers().size(), 96u);  // 48 heard, 48 advertised

    // On NowTP, an address is the device.
    Table now(tesser::TransportKind::NowTP);
    CHECK(now.learn(a, 1).device == a);
}

TEST(peer_table_evicts_as_each_part_says) {
    using Table = tesser::detail::PeerTable;
    // Heard: an offline peer goes first, then the one silent longest.
    Table heard(tesser::TransportKind::Udp);
    for (uint8_t i = 0; i < 32; i++) heard.learn(addr(uint8_t(i + 1)), 1000u + i);
    heard.known(addr(9))->online = false;
    heard.learn(addr(100), 5000);
    CHECK(heard.known(addr(9)) == nullptr);
    CHECK(heard.known(addr(1)) != nullptr);
    heard.learn(addr(101), 5001);
    CHECK(heard.known(addr(1)) == nullptr);
    CHECK(heard.known(addr(2)) != nullptr);
    // Heard again: back online, what was deferred or reported cleared.
    heard.known(addr(2))->online = false;
    heard.known(addr(2))->lossPending = true;
    heard.known(addr(2))->authFailed = true;
    heard.learn(addr(2), 6000);
    CHECK(heard.known(addr(2))->online && !heard.known(addr(2))->lossPending && !heard.known(addr(2))->authFailed);
    CHECK_EQ(heard.known(addr(2))->heardMs, 6000u);

    // Advertised: the first to advertise goes, an update doesn't move it.
    Table adverts(tesser::TransportKind::Udp);
    for (uint8_t i = 0; i < 32; i++) adverts.setAdvertised(addr(uint8_t(i + 1)), i, 2);
    adverts.setAdvertised(addr(1), 77, 3);
    CHECK_EQ(adverts.find(addr(1))->schemaHash, 77u);
    adverts.setAdvertised(addr(100), 1, 2);
    CHECK(adverts.find(addr(1)) == nullptr);
    CHECK(adverts.find(addr(2)) != nullptr);

    // Tokens: the oldest goes; a new token from a peer makes it the newest.
    Table tokens(tesser::TransportKind::Udp);
    std::string t;
    tokens.holdToken(addr(1), "a", 2);
    tokens.holdToken(addr(2), "b", 2);
    tokens.holdToken(addr(1), "c", 2);
    tokens.holdToken(addr(3), "d", 2);
    CHECK(!tokens.heldToken(addr(2), t));
    CHECK(tokens.heldToken(addr(1), t));
    CHECK_EQ(t, "c");
    CHECK(tokens.heldToken(addr(3), t));
    // None kept with no room, and an empty one signs out.
    tokens.holdToken(addr(4), "e", 0);
    CHECK(!tokens.heldToken(addr(4), t));
    tokens.holdToken(addr(1), "", 2);
    CHECK(!tokens.heldToken(addr(1), t));
    CHECK(tokens.find(addr(1)) == nullptr);
}

// What NowTpTransport's worker sleeps between wake-ups (taskEntry in
// transports/nowtp_transport.cpp, ESP-side): DatagramEndpoint::
// nextDelayMs(), the method taskEntry() calls, capped for what has no
// deadline to tell — as udp_worker_sleeps_as_long_as_it_may pins for
// UdpLink::nextDelayMs(). The worker task itself is not compiled on the
// host; the answer here is what it takes, down to the product's formula.
// At rest the node wakes about once a second, against the 20 a second
// a fixed 50 ms poll woke it (measured on the host rig, 2026-12-16).
TEST(nowtp_worker_sleeps_as_long_as_it_may) {
    // The worker's cap (kSleepCapMs in nowtp_transport.cpp, as
    // UdpLink::kMaxDelayMs caps the UDP worker's).
    constexpr uint32_t cap = 1000;
    constexpr uint32_t none = 1000000;  // "nothing set", as the tests use

    // A gateway node with a remote mounted, quiet: no call pending, its
    // route online, nothing in flight.
    Net net;
    cases::Device device;
    tesser::Api gateway;
    DatagramEndpoint gwEnd(&gateway, tesser::TransportKind::NowTP, net.sender(addr(1)), net.clockFn());
    DatagramEndpoint devEnd(&device.api, tesser::TransportKind::NowTP, net.sender(addr(2)), net.clockFn());
    net.nodes = {{addr(1), &gwEnd}, {addr(2), &devEnd}};
    tesser::RemoteNode& kitchen = gateway.object("peers").remote("kitchen", gwEnd, addr(2));
    net.run();
    // The node's Api is looked up and the route observed in its ticks, as
    // the worker's process() runs them (RemoteNode::tick).
    for (int i = 0; i < 5; i++) {
        net.clock += 250;
        net.run();
    }
    CHECK(kitchen.online());

    // Nothing to do at all: nextTick() tells nothing — no call to expire, no
    // probe due, no advertisement pending — and the worker sleeps the cap.
    tesser::Deadline at(net.clock);
    gwEnd.nextTick(at);
    CHECK_EQ(at.delay(none), none);
    CHECK_EQ(gwEnd.nextDelayMs(cap), cap);

    // A deadline past the cap — a client call's timeout, a remote's probe —
    // is slept as the cap: the worker looks within it, and does what is due
    // when it comes. A 30 s call is pending: its timeout is the deadline.
    Result r;
    CHECK(gwEnd.request(addr(2), tesser::Op::Get, "/lamp/on", std::string_view(), capture(r), tesser::Query(),
                        30000));
    at = tesser::Deadline(net.clock);
    gwEnd.nextTick(at);
    CHECK_EQ(at.delay(none), 30000u);
    CHECK_EQ(gwEnd.nextDelayMs(cap), cap);
    net.run();  // the call is answered and gone
    CHECK(r.called);
    CHECK_EQ(gwEnd.nextDelayMs(cap), cap);
}

}  // namespace datagram_cases
