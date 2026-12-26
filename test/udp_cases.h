// UdpLink over an in-memory packet network: the UDP transport's protocol
// (fragments, acknowledgements, broadcasts, discovery), tested without
// sockets.
#pragma once

#include <algorithm>
#include <atomic>
#include <chrono>
#include <deque>
#include <functional>
#include <map>
#include <memory>
#include <string>
#include <thread>
#include <vector>

#include "core_cases.h"
#include "datagram_cases.h"

namespace udp_cases {

using tesser::PeerAddress;
using tesser::Status;
using tesser::UdpLink;

inline PeerAddress ip(uint8_t last, uint16_t port = 8484) { return tesser::udpAddress(192, 168, 1, last, port); }

// A bounded condition-wait, as in lock_cases.h: polls `ready` with a 1 ms
// delay until it holds or the deadline passes, and reports which. Callers
// fail the case on a deadline instead of hanging on a fixed sleep that
// assumes the other thread has run by then. The delay is a sleep, not a
// yield: a yielding thread above the test task's priority would starve it
// on target.
inline bool waitUntil(const std::function<bool()>& ready, std::chrono::milliseconds budget) {
    auto deadline = std::chrono::steady_clock::now() + budget;
    while (!ready()) {
        if (std::chrono::steady_clock::now() >= deadline) return false;
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    return true;
}

TEST(udp_waitUntil_deadline) {
    // waitUntil reports whether the condition held, and a deadline that
    // runs out returns false instead of waiting for ever.
    CHECK(waitUntil([] { return true; }, std::chrono::milliseconds(10)));
    auto start = std::chrono::steady_clock::now();
    CHECK(!waitUntil([] { return false; }, std::chrono::milliseconds(50)));
    CHECK(std::chrono::steady_clock::now() - start < std::chrono::seconds(1));
}

// Datagrams in flight. An empty destination reaches every node, the sender
// included, as a real stack may loop a broadcast back; x.x.x.255 reaches
// every node on that port.
struct Net {
    struct Datagram {
        PeerAddress from, to;
        std::vector<uint8_t> data;
    };
    std::deque<Datagram> air;
    std::vector<std::pair<PeerAddress, UdpLink*>> nodes;
    uint32_t clock = 1000;
    // Returns true to lose a datagram.
    std::function<bool(const Datagram&)> lose;
    // Changes a datagram on its way, before lose.
    std::function<void(Datagram&)> alter;
    int lost = 0;
    // Returns true for the sender's adapter to refuse a datagram (its
    // buffers full): the link sees false, nothing goes on the air.
    std::function<bool(const PeerAddress& from)> refuse;
    int refused = 0;

    UdpLink::PartsFn sender(PeerAddress self) {
        return [this, self](const PeerAddress& to, const uint8_t* h, size_t hn, const uint8_t* b, size_t bn) {
            if (refuse && refuse(self)) {
                refused++;
                return false;
            }
            Datagram d{self, to, std::vector<uint8_t>(h, h + hn)};
            d.data.insert(d.data.end(), b, b + bn);
            air.push_back(std::move(d));
            return true;
        };
    }
    // The same through a PacketFn, whole datagrams (the parts joined).
    UdpLink::PacketFn wholeSender(PeerAddress self) {
        return [this, self](const PeerAddress& to, const uint8_t* d, size_t n) {
            air.push_back(Datagram{self, to, std::vector<uint8_t>(d, d + n)});
            return true;
        };
    }
    tesser::DatagramEndpoint::ClockFn clockFn() {
        return [this] { return clock; };
    }
    static bool broadcast(const PeerAddress& a) { return a.length == 0 || (a.length == 6 && a.bytes[3] == 255); }
    void deliver() {
        while (!air.empty()) {
            Datagram d = air.front();
            air.pop_front();
            if (alter) alter(d);
            if (lose && lose(d)) {
                lost++;
                continue;
            }
            for (auto& n : nodes) {
                bool to = d.to.length == 0 || n.first == d.to ||
                          (broadcast(d.to) && n.first.bytes[4] == d.to.bytes[4] && n.first.bytes[5] == d.to.bytes[5]);
                if (to) n.second->packet(d.from, d.data.data(), d.data.size());
            }
        }
    }
    // Delivers and ticks until quiet.
    void run() {
        for (int round = 0; round < 50; round++) {
            deliver();
            bool any = false;
            for (auto& n : nodes) any = n.second->tick() || any;
            if (air.empty() && !any) break;
        }
    }
    // Lets `ms` pass in 10 ms steps. Each node runs as UdpTransport's worker
    // does: it sleeps for nextDelayMs(), and only what onQueued() fires for
    // (start() sets it) ends the sleep early.
    void advance(uint32_t ms) {
        for (uint32_t t = 0; t < ms; t += 10) {
            clock += 10;
            settle();
        }
    }
    // What the workers do at this time.
    void settle() {
        for (int round = 0; round < 50; round++) {
            deliver();
            bool any = false;
            for (auto& n : nodes) {
                Worker& w = workers[n.second];
                if (!w.woken && static_cast<int32_t>(clock - w.wakeAt) < 0) continue;
                w.woken = false;
                any = n.second->tick() || any;
                w.wakeAt = clock + n.second->nextDelayMs();
                ticks++;
            }
            if (air.empty() && !any) break;
        }
    }
    struct Worker {
        uint32_t wakeAt = 0;
        bool woken = false;
    };
    std::map<UdpLink*, Worker> workers;  // advance()
    int ticks = 0;
    void start() {
        uint32_t nonce = 0x1000;
        for (auto& n : nodes) {
            UdpLink* link = n.second;
            link->onQueued([this, link] { workers[link].woken = true; });
            workers[link].wakeAt = clock;
            link->start(nonce++);
        }
        run();
    }
};

struct Result {
    int calls = 0;
    Status status = Status::Internal;
    std::string body;
};

inline tesser::DatagramEndpoint::ResponseHandler capture(Result& r) {
    return [&r](Status s, JsonVariantConst body) {
        r.calls++;
        r.status = s;
        r.body.clear();
        serializeJson(body, r.body);
    };
}

// A device serving its API, and a client without one.
struct Pair {
    cases::Device dev;
    Net net;
    UdpLink server;
    UdpLink client;

    explicit Pair(UdpLink::Options o = UdpLink::Options())
        : server(&dev.api, net.sender(ip(2)), net.clockFn(), o),
          client(nullptr, net.sender(ip(1)), net.clockFn(), o) {
        net.nodes = {{ip(1), &client}, {ip(2), &server}};
        net.start();
    }
    Result call(tesser::Op op, const char* path, const char* body = "", tesser::Query q = tesser::Query()) {
        Result r;
        client.endpoint().request(ip(2), op, path, body, capture(r), q);
        net.run();
        return r;
    }
};

TEST(udp_addresses) {
    PeerAddress a;
    CHECK(tesser::parseUdpAddress("192.168.1.59", 8484, a));
    CHECK(a == ip(59));
    CHECK_EQ(tesser::formatUdpAddress(a), "192.168.1.59:8484");
    CHECK(tesser::parseUdpAddress("10.0.0.255:9", 8484, a));
    CHECK_EQ(tesser::formatUdpAddress(a), "10.0.0.255:9");
    CHECK(!tesser::parseUdpAddress("10.0.0", 1, a));
    CHECK(!tesser::parseUdpAddress("10.0.0.256", 1, a));
    CHECK(!tesser::parseUdpAddress("10.0.0.1:", 1, a));
    CHECK(!tesser::parseUdpAddress("10.0.0.1:70000", 1, a));
    CHECK(!tesser::parseUdpAddress("10.0.0.1x", 1, a));
    CHECK_EQ(tesser::formatUdpAddress(PeerAddress()), "");
}

TEST(udp_request_response) {
    Pair p;
    Result r = p.call(tesser::Op::Get, "/lamp", "", cases::keys("on,brightness"));
    CHECK_EQ(r.calls, 1);
    CHECK_EQ(r.status, Status::Ok);
    CHECK_EQ(r.body, "{\"on\":false,\"brightness\":128}");
    r = p.call(tesser::Op::Set, "/lamp/brightness", "7");
    CHECK_EQ(r.status, Status::Ok);
    CHECK_EQ(p.dev.lamp.brightness, 7);
    CHECK_EQ(p.server.endpoint().stats().requests, 2u);
    CHECK_EQ(p.client.stats().failed, 0u);
}

TEST(udp_onqueued_cleared_after_stop) {
    // Scenario: UdpTransport::begin(Tasks::Both) installs a link_.onQueued()
    // hook capturing the worker's TaskHandle_t and xTaskNotifyGive()-ing it
    // (udp_transport.cpp:276-282, ownHook_ = true). end() lets the worker
    // exit, freeing its TCB, but never clears the hook; a later wake() from
    // another route (RemoteNode::wakeEndpoints(), peer loss, a failed send)
    // then notifies a dead task handle. Modelled here after Net::start()
    // (:128-137), whose onQueued hook stands in for the worker wake: queue
    // work, then what end() must do, then wake again and see the hook gone.
    Pair p;
    int wakes = 0;
    bool own = true;  // begin(Tasks::Both) installed the worker's hook
    p.server.onQueued([&wakes] { wakes++; });
    p.server.endpoint().wake();
    CHECK_EQ(wakes, 1);
    // end(): the worker is going away, so its hook is cleared.
    p.server.clearOwnedOnQueued(own);
    CHECK(!own);
    p.server.endpoint().wake();
    CHECK_EQ(wakes, 1);  // no hook left to notify a dead task
    // An application's own hook (Tasks::None/Receive, own == false) stays:
    // clearing with own false is a no-op, and wake() still fires it.
    own = false;
    p.server.onQueued([&wakes] { wakes++; });
    p.server.clearOwnedOnQueued(own);
    CHECK(!own);
    p.server.endpoint().wake();
    CHECK_EQ(wakes, 2);
}

TEST(udp_onqueued_clear_waits_for_a_wake) {
    // A route lost on another endpoint, or a request from another task, may
    // be in the hook when end() clears it: clearing returns only once that
    // call is over, since the hook notifies a worker that goes next, and
    // destroying it during the call is undefined.
    Pair p;
    std::atomic<bool> inside{false}, start{false}, go{false}, cleared{false}, clearing{false};
    std::atomic<int> wakes{0};
    bool own = true;
    p.server.onQueued([&] {
        wakes++;
        inside = true;
        // Bounded: on ESP-IDF (100 Hz tick) a 1 ms sleep is a busy
        // esp_rom_delay_us loop, so waitUntil's delay is a sleep, not a
        // yield spin (three spinning tasks would starve each other until
        // the main task never gets to set go). Returning on a deadline
        // lets the case fail cleanly instead of hanging the waker.
        waitUntil([&] { return go.load(); }, std::chrono::seconds(2));
    });
    // The ender waits for `start` before clearing, so the clear only ever
    // runs while a wake() is in flight. `clearing` is set immediately
    // before the call: the hook's mutex (held by wake() for the whole
    // hook) is not observable from here, and `own`/`cleared` only change
    // once clearOwnedOnQueued returns, so this flag is the observable
    // that the ender has reached the call while the wake is in flight.
    std::thread ender([&] {
        if (waitUntil([&] { return start.load(); }, std::chrono::seconds(2))) {
            clearing = true;
            p.server.clearOwnedOnQueued(own);
            cleared = true;
        }
    });
    std::thread waker([&] { p.server.endpoint().wake(); });
    CHECK(waitUntil([&] { return inside.load(); }, std::chrono::seconds(2)));
    start = true;
    // The ender is at clearOwnedOnQueued, blocked on the hook's mutex
    // held by the wake() still in flight — wait for that, not for a
    // fixed interval to elapse.
    CHECK(waitUntil([&] { return clearing.load(); }, std::chrono::seconds(2)));
    CHECK(!cleared.load());
    go = true;
    ender.join();
    waker.join();
    CHECK(cleared.load());
    p.server.endpoint().wake();
    CHECK_EQ(wakes.load(), 1);
}

TEST(udp_onqueued_app_hook_survives_failed_begin) {
    // Scenario: a failed begin() — the receive task would not start, after
    // the worker's hook was installed (udp_transport.cpp, failed-begin
    // cleanup) — must clear that hook, as end() does. But a failed begin()
    // that never installed a worker hook (Tasks::None/Receive, or the
    // worker itself would not start) must leave an application's own
    // onQueued hook alone, or poll() never hears of queued work.
    Pair p;
    int wakes = 0;
    bool own = true;  // begin(Tasks::Both) installed the worker's hook
    p.server.onQueued([&wakes] { wakes++; });
    p.server.endpoint().wake();
    CHECK_EQ(wakes, 1);
    CHECK(own);
    // Failed begin(): the receive task would not start, so the cleanup
    // clears the worker's hook it had just installed.
    p.server.clearOwnedOnQueued(own);
    CHECK(!own);
    p.server.endpoint().wake();
    CHECK_EQ(wakes, 1);
    // Failed begin() with no worker hook installed (Tasks::None/Receive,
    // or the worker itself would not start): the application's own hook
    // is left alone by the same cleanup.
    own = false;
    p.server.onQueued([&wakes] { wakes++; });
    p.server.clearOwnedOnQueued(own);
    CHECK(!own);
    p.server.endpoint().wake();
    CHECK_EQ(wakes, 2);
}

TEST(udp_fragments) {
    // Small fragments: the schema takes many datagrams each way.
    UdpLink::Options o;
    o.fragmentSize = 64;
    Pair p(o);
    tesser::StringReply local;
    tesser::Request req;
    req.path = "/";
    req.query = cases::schema();
    p.dev.api.handle(req, local);
    uint32_t sent = p.server.stats().sent;
    Result r = p.call(tesser::Op::Get, "/", "", cases::schema());
    CHECK_EQ(r.status, Status::Ok);
    CHECK_EQ(r.body, local.body);
    CHECK(p.server.stats().sent - sent > local.body.size() / 64);
    // A body that spans fragments, in a request.
    std::string label = "\"abcdefghijklmnopqrstuvwxyz0123456789abcdefghijklmnopqrstuvwxyz\"";
    r = p.call(tesser::Op::Set, "/config/owner", label.c_str());
    CHECK_EQ(r.status, Status::Ok);
    CHECK_EQ(p.dev.owner, label.substr(1, label.size() - 2));
}

// An adapter that refuses datagrams (Wi-Fi's ENOMEM while its buffers are
// full): the link doesn't wait for it, stops the burst at the first refusal,
// and the retransmission timer sends what is missing.
TEST(udp_refused_datagrams_go_again) {
    UdpLink::Options o;
    o.fragmentSize = 64;
    Pair p(o);
    tesser::StringReply local;
    tesser::Request req;
    req.path = "/";
    req.query = cases::schema();
    p.dev.api.handle(req, local);
    // The server's adapter refuses everything for a while: the reply's
    // first fragment, and nothing after it is tried.
    bool full = true;
    p.net.refuse = [&](const PeerAddress& from) { return full && from == ip(2); };
    Result r;
    p.client.endpoint().request(ip(2), tesser::Op::Get, "/", "", capture(r), cases::schema());
    p.net.run();
    CHECK_EQ(r.calls, 0);
    // The request's acknowledgement and the reply's first fragment, of
    // more than local.body.size() / 64 the reply takes.
    CHECK_EQ(p.net.refused, 2);
    CHECK_EQ(p.server.stats().refused, 2u);
    // Room again: the timer sends the reply.
    full = false;
    p.net.advance(1500);
    CHECK_EQ(r.calls, 1);
    CHECK_EQ(r.status, Status::Ok);
    CHECK_EQ(r.body, local.body);
    CHECK_EQ(p.client.stats().failed + p.server.stats().failed, 0u);

    // A link given whole-datagram sends gets its parts joined.
    cases::Device dev;
    Net net;
    UdpLink server(&dev.api, net.wholeSender(ip(2)), net.clockFn(), o);
    UdpLink client(nullptr, net.wholeSender(ip(1)), net.clockFn(), o);
    net.nodes = {{ip(1), &client}, {ip(2), &server}};
    net.start();
    Result whole;
    client.endpoint().request(ip(2), tesser::Op::Get, "/", "", capture(whole), cases::schema());
    net.run();
    CHECK_EQ(whole.status, Status::Ok);
    CHECK_EQ(whole.body, local.body);
}

// Buffers that take only part of a burst, every time: the fragment that asks
// for an acknowledgement never goes, so a burst that started over at each
// retransmission never got anywhere, and the message failed.
TEST(udp_message_larger_than_the_adapters_buffers) {
    UdpLink::Options o;
    o.fragmentSize = 64;
    Pair p(o);
    tesser::StringReply local;
    tesser::Request req;
    req.path = "/";
    req.query = cases::schema();
    p.dev.api.handle(req, local);
    CHECK(local.body.size() > 8 * 64);
    // The server's adapter takes 3 datagrams between two of its ticks.
    int taken = 0;
    p.net.refuse = [&](const PeerAddress& from) { return from == ip(2) && ++taken > 3; };
    Result r;
    p.client.endpoint().request(ip(2), tesser::Op::Get, "/", "", capture(r), cases::schema());
    for (int i = 0; i < 300 && !r.calls; i++) {
        taken = 0;
        p.net.advance(10);
    }
    CHECK_EQ(r.status, Status::Ok);
    CHECK_EQ(r.body, local.body);
    CHECK_EQ(p.server.stats().failed, 0u);
}

TEST(udp_losses_and_repeats) {
    UdpLink::Options o;
    o.fragmentSize = 64;
    Pair p(o);
    // Every third datagram is lost, whatever it carries: fragments, acks,
    // whole small messages. Calls still complete, each applied once.
    int n = 0;
    p.net.lose = [&n](const Net::Datagram&) { return ++n % 3 == 0; };
    for (int i = 0; i < 5; i++) {
        Result r;
        p.client.endpoint().request(ip(2), tesser::Op::Set, "/lamp/toggle", "", capture(r));
        p.net.advance(1500);
        CHECK_EQ(r.calls, 1);
        CHECK_EQ(r.status, Status::Ok);
    }
    CHECK_EQ(p.dev.toggles, 5);
    Result r;
    p.client.endpoint().request(ip(2), tesser::Op::Get, "/", "", capture(r), cases::schema());
    p.net.advance(1500);
    CHECK_EQ(r.status, Status::Ok);
    CHECK(p.net.lost > 0);
    CHECK(p.client.stats().retransmits > 0);
    CHECK(p.server.stats().retransmits > 0);
    CHECK_EQ(p.client.stats().failed + p.server.stats().failed, 0u);

    // A lost acknowledgement: the request comes again and is acknowledged,
    // not applied twice.
    p.net.lose = [](const Net::Datagram& d) { return d.from == ip(2) && d.data[1] == 0x11 && d.data[3] == 0; };
    Result t;
    p.client.endpoint().request(ip(2), tesser::Op::Set, "/lamp/toggle", "", capture(t));
    p.net.run();
    p.net.lose = nullptr;
    p.net.advance(500);
    CHECK_EQ(t.status, Status::Ok);
    CHECK_EQ(p.dev.toggles, 6);
    CHECK(p.server.stats().duplicates > 0);
}

TEST(udp_unreachable_peer) {
    Pair p;
    // A peer that never answers: the call times out, the message fails and
    // the peer is forgotten.
    Result r;
    p.client.endpoint().request(ip(9), tesser::Op::Get, "/", "", capture(r));
    p.net.advance(3500);
    CHECK_EQ(r.calls, 1);
    CHECK_EQ(r.status, Status::Timeout);
    CHECK_EQ(p.client.stats().failed, 1u);
    // Too large to send: refused at once.
    UdpLink::Options o;
    o.maxMessage = 100;
    Pair small(o);
    std::string big = "\"" + std::string(200, 'x') + "\"";
    CHECK(!small.client.endpoint().request(ip(2), tesser::Op::Set, "/config/owner", big, capture(r)));
    // Stopped: nothing goes out.
    p.client.stop();
    CHECK(!p.client.endpoint().request(ip(2), tesser::Op::Get, "/", "", capture(r)));
}

TEST(udp_subscriptions) {
    Pair p;
    std::vector<std::string> notes;
    p.client.endpoint().onNotification([&](const PeerAddress& from, JsonObjectConst env) {
        CHECK(from == ip(2));
        std::string s;
        serializeJson(env, s);
        notes.push_back(s);
    });
    Result r = p.call(tesser::Op::Subscribe, "/lamp", "", cases::keys("brightness"));
    CHECK_EQ(r.body, "{\"brightness\":128}");
    p.dev.lamp.brightness = 3;
    p.dev.api.changed("/lamp/brightness");
    p.dev.api.poll(2000);
    p.net.run();
    CHECK_EQ(notes.size(), 1u);
    CHECK_EQ(notes.back(), "{\"op\":\"change\",\"path\":\"/lamp\",\"body\":{\"brightness\":3}}");
    // A client that went away: its notifications fail, and it is forgotten
    // with its subscriptions.
    p.net.nodes.pop_back();
    p.net.nodes.erase(p.net.nodes.begin());
    p.net.nodes.push_back({ip(2), &p.server});
    p.dev.lamp.brightness = 4;
    p.dev.api.changed("/lamp/brightness");
    p.dev.api.poll(2100);
    p.net.advance(3500);
    CHECK_EQ(p.server.stats().failed, 1u);
    p.dev.lamp.brightness = 5;
    p.dev.api.changed("/lamp/brightness");
    uint32_t sent = p.server.stats().sent;
    p.dev.api.poll(6000);
    p.net.run();
    CHECK_EQ(p.server.stats().sent, sent);
}

// Three devices and a sender, which serves an API too.
struct Fleet {
    cases::Device devs[3];
    cases::Device own;
    Net net;
    UdpLink a, b, c;
    UdpLink sender;

    Fleet()
        : a(&devs[0].api, net.sender(ip(10)), net.clockFn()),
          b(&devs[1].api, net.sender(ip(11)), net.clockFn()),
          c(&devs[2].api, net.sender(ip(12)), net.clockFn()),
          sender(&own.api, net.sender(ip(1)), net.clockFn()) {
        net.nodes = {{ip(10), &a}, {ip(11), &b}, {ip(12), &c}, {ip(1), &sender}};
        net.start();
    }
};

TEST(udp_broadcast_set) {
    Fleet f;
    // One datagram (twice) to every network: applied once by every node
    // but the sender, and answered by none.
    uint32_t sent = f.sender.stats().sent;
    CHECK(f.sender.broadcastSet(PeerAddress(), "/lamp/brightness", "77"));
    CHECK_EQ(f.sender.stats().sent - sent, 2u);
    f.net.run();
    for (auto& d : f.devs) CHECK_EQ(d.lamp.brightness, 77);
    CHECK_EQ(f.own.lamp.brightness, 128);
    CHECK_EQ(f.devs[0].api.subscriptionCount(), 0u);
    CHECK_EQ(f.a.endpoint().stats().requests, 1u);
    CHECK_EQ(f.a.stats().duplicates, 1u);
    CHECK_EQ(f.sender.endpoint().stats().responses, 0u);
    CHECK_EQ(f.a.stats().sent + f.b.stats().sent + f.c.stats().sent, 6u);  // their start queries only
    // A lost first copy: the second is applied, once.
    int toggles = f.devs[1].toggles;
    bool first = true;
    f.net.lose = [&](const Net::Datagram& d) {
        if (d.from == ip(1) && first) {
            first = false;
            return true;
        }
        return false;
    };
    CHECK(f.sender.broadcastSet(PeerAddress(), "/lamp/toggle", ""));
    f.net.run();
    f.net.lose = nullptr;
    for (auto& d : f.devs) CHECK_EQ(d.toggles, toggles + 1);
    // A directed broadcast address works the same.
    CHECK(f.sender.broadcastSet(ip(255), "/lamp", "{\"on\":true}"));
    f.net.run();
    for (auto& d : f.devs) CHECK(d.lamp.on);

    // Replies collected for a window, then the end.
    std::vector<std::string> replies;
    bool ended = false;
    CHECK(f.sender.endpoint().broadcast(
        PeerAddress(), tesser::Op::Set, "/lamp/brightness", "5",
        [&](const PeerAddress& from, Status s, JsonVariantConst body) {
            if (from.length == 0) {
                CHECK_EQ(s, Status::Timeout);
                ended = true;
                return;
            }
            std::string b;
            serializeJson(body, b);
            replies.push_back(tesser::formatUdpAddress(from) + " " + tesser::toString(s) + " " + b);
        },
        200));
    f.net.run();
    CHECK_EQ(replies.size(), 3u);
    CHECK(!ended);
    f.net.advance(250);
    CHECK(ended);
    CHECK_EQ(f.sender.endpoint().pendingCalls(), 0u);
    for (auto& d : f.devs) CHECK_EQ(d.lamp.brightness, 5);
    CHECK_EQ(f.sender.endpoint().stats().timeouts, 0u);

    // Errors aren't answered either, and only set is applied by broadcast.
    CHECK(f.sender.broadcastSet(PeerAddress(), "/lamp/brightness", "999"));
    CHECK(f.sender.endpoint().broadcast(PeerAddress(), tesser::Op::Subscribe, "/lamp", ""));
    f.net.run();
    CHECK_EQ(f.devs[0].lamp.brightness, 5);
    CHECK_EQ(f.sender.endpoint().stats().responses, 3u);
    CHECK_EQ(f.devs[0].api.subscriptionCount(), 0u);
}

TEST(udp_peer_access_and_tokens) {
    Pair p;
    p.dev.api.object("sys").readAccess(tesser::Access::Admin).value("secret", p.dev.level);
    p.dev.api.object("user").writeAccess(tesser::Access::User).value("x", p.dev.gain);
    p.dev.api.authenticate([](std::string_view token) {
        if (token == "root") return tesser::Access::Admin;
        return tesser::Access::Public;
    });
    auto auth = [&](const char* token) {
        Result r;
        std::string fields = std::string("\"op\":\"auth\",\"token\":\"") + token + "\"";
        p.client.endpoint().requestFields(ip(2), fields, capture(r));
        p.net.run();
        return r.body;
    };
    CHECK_EQ(p.call(tesser::Op::Set, "/user/x", "1").status, Status::Unauthorized);
    p.server.endpoint().setPeerAccess(tesser::Access::User);
    CHECK_EQ(p.call(tesser::Op::Set, "/user/x", "1").status, Status::Ok);
    CHECK_EQ(p.call(tesser::Op::Get, "/sys/secret").status, Status::Unauthorized);
    // A broadcast write is at the same level.
    CHECK(p.client.broadcastSet(PeerAddress(), "/sys/secret", "9"));
    p.net.run();
    CHECK_EQ(p.dev.level, 3);
    CHECK_EQ(auth("root"), "{\"access\":\"admin\"}");
    CHECK_EQ(p.call(tesser::Op::Get, "/sys/secret").body, "3");
    CHECK(p.client.broadcastSet(PeerAddress(), "/sys/secret", "9"));
    p.net.run();
    CHECK_EQ(p.dev.level, 9);
    // Subscriptions made as admin end when the level drops.
    CHECK_EQ(p.call(tesser::Op::Subscribe, "/sys").status, Status::Ok);
    CHECK_EQ(p.dev.api.subscriptionCount(), 1u);
    CHECK_EQ(auth("wrong"), "{\"access\":\"user\"}");
    CHECK_EQ(p.dev.api.subscriptionCount(), 0u);
    CHECK_EQ(p.call(tesser::Op::Get, "/sys/secret").status, Status::Unauthorized);
    CHECK_EQ(auth("root"), "{\"access\":\"admin\"}");
    CHECK_EQ(auth(""), "{\"access\":\"user\"}");
    // A restarted client starts over without its token.
    CHECK_EQ(auth("root"), "{\"access\":\"admin\"}");
    p.client.stop();
    p.client.start(0x9999);
    p.net.run();
    CHECK_EQ(p.call(tesser::Op::Get, "/sys/secret").status, Status::Unauthorized);
}

// The bench-to-board silence (card udp-bench-silence, 2026-12-09): valid
// TesserAPI envelopes ({"op":"get",...}, a set, and a bad op) sent as UDP
// unicast from the bench (wlo1, 192.168.10.59/24) to devkit-2
// (192.168.10.28:8484) got no reply within 3 s, and the board's
// /sys/clock/writes counters stayed at 0, on both the classic and full probe
// builds, while HTTP, WebSocket, BLE and serial to the same board worked.
// The board's /sys/udp showed enabled, port 8484, interfaces 7, peerAccess
// "auto": on a board without an account, auto is Access::User
// (TesserKIT's UdpApi::effectiveAccess), and the bench's client sent no
// token, so it is an unauthenticated peer at the User floor. A denial still
// answers, so silence points past the access and interface filtering; this
// is the server side of that scenario: under the board's resolved
// configuration, every unicast envelope from the unauthenticated peer — a
// get, a set, a bad op — gets an answer, never silence (calls == 0 after
// the run is the host's 3 s of silence). Which layer actually drops is
// decided by the board's and the bench's counters, in REPORT.md.
TEST(udp_bench_unicast_get_set_badop_answered) {
    Pair p;
    p.dev.api.object("sys").readAccess(tesser::Access::Admin).value("secret", p.dev.level);
    p.dev.api.object("user").writeAccess(tesser::Access::User).value("x", p.dev.gain);
    p.dev.api.authenticate([](std::string_view token) {
        if (token == "root") return tesser::Access::Admin;
        return tesser::Access::Public;
    });
    // The board's peerAccess "auto", resolved on a board without an account.
    p.server.endpoint().setPeerAccess(tesser::Access::User);

    // The bench's get of a public path: the value, as HTTP's would give it.
    Result r = p.call(tesser::Op::Get, "/lamp/on");
    CHECK_EQ(r.calls, 1);
    CHECK_EQ(r.status, Status::Ok);
    CHECK_EQ(r.body, "false");
    // A get above the peer's level: a denial, which still answers.
    r = p.call(tesser::Op::Get, "/sys/secret");
    CHECK_EQ(r.calls, 1);
    CHECK_EQ(r.status, Status::Unauthorized);
    // The bench's sets, at the peer's level: applied, as a write the board's
    // /sys/clock/writes would count.
    r = p.call(tesser::Op::Set, "/lamp/on", "true");
    CHECK_EQ(r.calls, 1);
    CHECK_EQ(r.status, Status::Ok);
    CHECK(p.dev.lamp.on);
    r = p.call(tesser::Op::Set, "/user/x", "1");
    CHECK_EQ(r.calls, 1);
    CHECK_EQ(r.status, Status::Ok);
    CHECK_EQ(p.dev.gain, 1);
    // A bad op: an error, not silence.
    Result bad;
    p.client.endpoint().requestFields(ip(2), "\"op\":\"frobnicate\",\"path\":\"/lamp\"", capture(bad));
    p.net.run();
    CHECK_EQ(bad.calls, 1);
    CHECK_EQ(bad.status, Status::BadRequest);
    // The server saw every envelope: its requests counter, the host of the
    // board's received counter.
    CHECK_EQ(p.server.endpoint().stats().requests, 5u);
}

// Api::tokensChanged(): a peer's token is checked again; a trusted peer
// keeps its subscriptions.
TEST(udp_tokens_changed) {
    Pair p;
    p.dev.api.object("sys").readAccess(tesser::Access::Admin).value("secret", p.dev.level);
    bool valid = true;
    p.dev.api.authenticate([&](std::string_view token) {
        return valid && token == "root" ? tesser::Access::Admin : tesser::Access::Public;
    });
    Result r;
    p.client.endpoint().requestFields(ip(2), "\"op\":\"auth\",\"token\":\"root\"", capture(r));
    p.net.run();
    CHECK_EQ(r.body, "{\"access\":\"admin\"}");
    CHECK_EQ(p.call(tesser::Op::Subscribe, "/sys").status, Status::Ok);
    valid = false;
    p.dev.api.tokensChanged();
    CHECK_EQ(p.dev.api.subscriptionCount(), 0u);
    CHECK_EQ(p.call(tesser::Op::Get, "/sys/secret").status, Status::Unauthorized);
    p.server.endpoint().trust([](const PeerAddress&) { return true; });
    CHECK_EQ(p.call(tesser::Op::Subscribe, "/sys").status, Status::Ok);
    p.dev.api.tokensChanged();
    CHECK_EQ(p.dev.api.subscriptionCount(), 1u);
}

// The token check is given the peer: transport and address.
TEST(udp_token_check_sees_peer) {
    Pair p;
    p.dev.api.object("user").writeAccess(tesser::Access::User).value("x", p.dev.gain);
    tesser::Client last;
    p.dev.api.authenticate([&](std::string_view, const tesser::Client& client) {
        last = client;
        // Open to one address only.
        return client.addressLength == ip(1).length && memcmp(client.address, ip(1).bytes, ip(1).length) == 0
                   ? tesser::Access::User
                   : tesser::Access::Public;
    });
    CHECK_EQ(p.call(tesser::Op::Set, "/user/x", "1").status, Status::Ok);
    CHECK(last.transport == tesser::TransportKind::Udp);
    CHECK(!last.authenticated && last.access == tesser::Access::Public);  // not decided yet
}

TEST(udp_discovery) {
    cases::Device lamp, fan;
    tesser::Api gateway;
    Net net;
    UdpLink::Options small;
    small.maxMessage = 4000;  // the lamp takes less than the gateway
    UdpLink lampLink(&lamp.api, net.sender(ip(20)), net.clockFn(), small);
    UdpLink fanLink(&fan.api, net.sender(ip(21)), net.clockFn());
    UdpLink gw(&gateway, net.sender(ip(1)), net.clockFn());
    auto& peers = gateway.object("peers");
    net.nodes = {{ip(20), &lampLink}, {ip(21), &fanLink}, {ip(1), &gw}};
    lampLink.setName("lamp");
    uint8_t mac[6] = {0x10, 0x52, 0x1c, 0x75, 0xf3, 0x7c};
    lampLink.setDeviceId(mac);
    lampLink.advertise();
    fanLink.setName("lamp");  // the same name: a suffix tells them apart
    fanLink.advertise();
    net.start();
    gw.mountPeers(peers);
    net.run();
    CHECK_EQ(cases::get(gateway, "/peers", cases::depth(1)).body, "{\"lamp\":null,\"lamp-152124\":null}");
    // Each advertises the largest message it takes (docs/DESIGN.md section 14.1).
    CHECK_EQ(gw.endpoint().peerLimit(ip(20)), 4000u);
    CHECK_EQ(gw.endpoint().peerLimit(ip(21)), 16384u);
    tesser::Query q = cases::schema(1);
    q.keys = "lamp";
    char hash[9];
    snprintf(hash, sizeof(hash), "%08lx", static_cast<unsigned long>(lamp.api.schemaHash()));
    CHECK_EQ(cases::get(gateway, "/peers", q).body,
             std::string("{\"type\":\"object\",\"children\":{\"lamp\":{\"type\":\"remote\",\"schema\":\"") + hash +
                 "\",\"id\":\"10521c75f37c\",\"protocol\":2}}}");

    // Forwarded through the mounted node.
    tesser::LocalClient client(gateway);
    Result r;
    client.get("/peers/lamp/lamp/brightness", [&](Status s, JsonVariantConst body) {
        r.calls++;
        r.status = s;
        serializeJson(body, r.body);
    });
    for (int i = 0; i < 5; i++) {
        net.run();
        client.process();
    }
    CHECK_EQ(r.status, Status::Ok);
    CHECK_EQ(r.body, "128");

    // Leaving says goodbye: offline at once.
    lampLink.stop();
    net.run();
    auto online = [&](const char* name) {
        auto* node = static_cast<const tesser::RemoteNode*>(peers.child(name));
        return node && node->online();
    };
    CHECK(!online("lamp"));
    CHECK(online("lamp-152124"));
    // Back with a new run: online again.
    lampLink.start(0x7777);
    net.run();
    CHECK(online("lamp"));
    // Silent for peerTimeoutMs: lost. Periodic advertisements keep the
    // others online.
    net.nodes.erase(net.nodes.begin());
    net.advance(14000);
    CHECK(online("lamp"));
    net.advance(2000);
    CHECK(!online("lamp"));
    CHECK(online("lamp-152124"));
    // A node that changes its tree advertises the new hash: its worker sees
    // the change within nextDelayMs()'s limit, then waits out the debounce.
    fan.api.value("extra", fan.level);
    net.advance(UdpLink::kMaxDelayMs + 1100);
    q.keys = "lamp-152124";
    snprintf(hash, sizeof(hash), "%08lx", static_cast<unsigned long>(fan.api.schemaHash()));
    CHECK(cases::get(gateway, "/peers", q).body.find(hash) != std::string::npos);
}

TEST(udp_discovery_groups) {
    // A gateway in the group "ballet" mounts only the peers that advertise
    // it (docs/DESIGN.md section 14.1): the groups' text.
    using tesser::groupsMeet;
    using tesser::validGroups;
    CHECK(tesser::detail::validGroups("ballet"));  // the name 6e78e58 gave it
    CHECK(validGroups("") && validGroups("ballet") && validGroups("ballet,fluante_2.x"));
    CHECK(!validGroups("a b") && !validGroups("a,,b") && !validGroups(",a") && !validGroups("a,"));
    CHECK(!validGroups("sixteen-chars-xx") && !validGroups("abcdefghij,abcdefghij,abcdefghij,a"));
    CHECK(groupsMeet("ballet", "fluante,ballet") && !groupsMeet("ballet", "") && !groupsMeet("", "ballet"));
    CHECK(!groupsMeet("ballet", "balle"));
    CHECK_EQ(tesser::buildAdvertisement(84, 0x1a2b3c4d, 0, "ballet"),
             "{\"tesser\":84,\"schema\":\"1a2b3c4d\",\"v\":2,\"group\":\"ballet\"}");
    tesser::detail::Advert advert;
    CHECK(tesser::detail::parseAdvert("{\"tesser\":84,\"schema\":\"1\",\"group\":\"a,b\"}", advert));
    CHECK_EQ(advert.group, "a,b");
    tesser::detail::Advert bad;
    CHECK(tesser::detail::parseAdvert("{\"tesser\":84,\"schema\":\"1\",\"group\":\"a b\"}", bad));
    CHECK_EQ(bad.group, "");  // not a group: none
}

// Four nodes and a gateway: on the heap, as they are too large for a test's
// frame on target (see udp_worker_keeps_time).
struct GroupsNet {
    cases::Device lamp, motor, other, declared;
    tesser::Api gateway;
    Net net;
    UdpLink lampLink{&lamp.api, net.sender(ip(20)), net.clockFn()};
    UdpLink motorLink{&motor.api, net.sender(ip(21)), net.clockFn()};
    UdpLink otherLink{&other.api, net.sender(ip(22)), net.clockFn()};
    UdpLink declaredLink{&declared.api, net.sender(ip(23)), net.clockFn()};
    UdpLink gw{&gateway, net.sender(ip(1)), net.clockFn()};
    GroupsNet() {
        net.nodes = {{ip(20), &lampLink}, {ip(21), &motorLink}, {ip(22), &otherLink}, {ip(23), &declaredLink},
                     {ip(1), &gw}};
    }
};

TEST(udp_discovery_groups_mounted) {
    using Announced = tesser::DatagramEndpoint::Announced;
    std::unique_ptr<GroupsNet> f(new GroupsNet);
    tesser::Api& gateway = f->gateway;
    Net& net = f->net;
    UdpLink &lampLink = f->lampLink, &motorLink = f->motorLink, &otherLink = f->otherLink,
            &declaredLink = f->declaredLink, &gw = f->gw;
    auto& peers = gateway.object("peers");
    CHECK(lampLink.endpoint().setGroup("ballet"));
    CHECK(motorLink.endpoint().setGroup("fluante,ballet"));
    lampLink.setName("lamp");
    motorLink.setName("motor");
    otherLink.setName("other");
    declaredLink.setName("declared");
    for (UdpLink* l : {&lampLink, &motorLink, &otherLink, &declaredLink}) l->advertise();
    // Declared by the application: there whatever its group.
    peers.remote("far", gw.endpoint(), ip(23));
    CHECK(!gw.endpoint().setGroup("not valid"));
    CHECK(gw.endpoint().setGroup("ballet"));
    net.start();
    gw.mountPeers(peers);
    net.run();
    auto mounted = [&]() { return cases::get(gateway, "/peers", cases::depth(1)).body; };
    CHECK_EQ(mounted(), "{\"far\":null,\"lamp\":null,\"motor\":null}");
    CHECK(gw.endpoint().stats().filtered > 0);
    tesser::Query q = cases::schema(1);
    q.keys = "motor";
    CHECK(cases::get(gateway, "/peers", q).body.find("\"group\":\"fluante,ballet\"") != std::string::npos);

    // A filter can take others too (a device declared by MAC, say).
    std::vector<std::string> asked;
    gw.endpoint().setMountFilter([&asked](const Announced& a) {
        asked.push_back(std::string(a.name) + (a.inGroup ? "+" : "-"));
        return a.inGroup || a.name == "other";
    });
    net.run();
    CHECK_EQ(mounted(), "{\"far\":null,\"lamp\":null,\"motor\":null,\"other\":null}");
    CHECK(std::find(asked.begin(), asked.end(), "other-") != asked.end());

    // A subscription below a node that goes ends with it.
    tesser::LocalClient client(gateway);
    CHECK(client.subscribe("/peers/lamp/lamp", [](Status, JsonVariantConst) {}));
    for (int i = 0; i < 5; i++) {
        net.run();
        client.process();
    }
    CHECK_EQ(gateway.subscriptionCount(), 1u);
    // Another group, at run time: the lamp goes, the motor and the filter's stay.
    CHECK(gw.endpoint().setGroup("fluante"));
    net.run();
    CHECK_EQ(mounted(), "{\"far\":null,\"motor\":null,\"other\":null}");
    CHECK_EQ(gateway.subscriptionCount(), 0u);
    gw.endpoint().setMountFilter(nullptr);
    net.run();
    CHECK_EQ(mounted(), "{\"far\":null,\"motor\":null}");
    // No group: everyone, as before groups.
    CHECK(gw.endpoint().setGroup(""));
    net.run();
    CHECK_EQ(mounted(), "{\"far\":null,\"motor\":null,\"lamp\":null,\"other\":null}");
    // A peer that leaves the group is unmounted when it advertises it.
    CHECK(gw.endpoint().setGroup("ballet"));
    net.run();
    CHECK_EQ(mounted(), "{\"far\":null,\"motor\":null,\"lamp\":null}");
    CHECK(motorLink.endpoint().setGroup("fluante"));
    net.run();
    CHECK_EQ(mounted(), "{\"far\":null,\"lamp\":null}");
}

// Two nodes a broadcast doesn't join (a VPN's devices): what one sends the
// other goes by its address only.
struct TunnelNet {
    cases::Device lamp, motor;
    Net net;
    UdpLink a{&lamp.api, net.sender(far(1)), net.clockFn()};
    UdpLink b{&motor.api, net.sender(far(2)), net.clockFn()};
    int asked = 0;  // datagrams to b, delivered or not
    size_t largest = 0;
    static PeerAddress far(uint8_t last) { return tesser::udpAddress(100, 64, 0, last, 8484); }
    static constexpr uint32_t kTailnet = 0x64400000;
    TunnelNet() {
        net.nodes = {{far(1), &a}, {far(2), &b}};
        net.lose = [this](const Net::Datagram& d) {
            if (Net::broadcast(d.to)) return true;
            if (d.to == far(2)) asked++;
            if (d.data.size() > largest) largest = d.data.size();
            return false;
        };
        a.setName("lamp");
        b.setName("motor");
        for (UdpLink* l : {&a, &b}) {
            l->setTunnel(kTailnet, 10, 1280);
            l->endpoint().classifyInterfaces([l](const PeerAddress& p) {
                return l->tunnelled(p) ? tesser::NetInterface::Tunnel : tesser::NetInterface::Any;
            });
            l->advertise();
        }
        a.mountPeers(lamp.api.object("peers"));
        b.mountPeers(motor.api.object("peers"));
    }
    std::string mountedOn(cases::Device& d) { return cases::get(d.api, "/peers", cases::depth(1)).body; }
};

TEST(udp_seek_finds_the_group) {
    std::unique_ptr<TunnelNet> f(new TunnelNet);
    f->a.endpoint().setGroup("ballet");
    f->b.endpoint().setGroup("ballet");
    f->net.start();
    f->net.advance(1000);
    CHECK_EQ(f->mountedOn(f->lamp), "{}");
    // One asks: both know each other, though the other seeks nobody.
    f->a.seek({TunnelNet::far(2)});
    f->net.advance(100);
    CHECK_EQ(f->mountedOn(f->lamp), "{\"motor\":null}");
    CHECK_EQ(f->mountedOn(f->motor), "{\"lamp\":null}");
    auto* motor = static_cast<tesser::RemoteNode*>(f->lamp.api.object("peers").child("motor"));
    CHECK(motor && motor->online());
    CHECK_EQ(motor->routes()[0].name(), "udp/tunnel");
    // Kept, with about one question every advertisement period.
    f->asked = 0;
    f->net.advance(60000);
    CHECK(motor->online());
    CHECK(f->asked >= 9 && f->asked <= 13);
    // Both seeking: still one exchange a period, not two.
    // (Their nonces, random on a board, set their turns apart.)
    f->b.stop();
    f->b.start(4500);
    f->b.seek({TunnelNet::far(1)});
    f->net.advance(6000);
    CHECK(motor->online());
    f->asked = 0;
    f->net.advance(60000);
    CHECK(f->asked >= 9 && f->asked <= 14);
    // Stopped: it says goodbye to the nodes it found.
    f->b.stop();
    f->net.advance(100);
    CHECK(!motor->online());
}

TEST(udp_seek_leaves_others_alone) {
    std::unique_ptr<TunnelNet> f(new TunnelNet);
    // No group: a tunnel's nodes aren't looked for, nor mounted when they ask.
    f->b.endpoint().setGroup("ballet");
    f->net.start();
    f->a.seek({TunnelNet::far(2)});
    f->net.advance(20000);
    CHECK_EQ(f->asked, 0);
    f->b.seek({TunnelNet::far(1)});
    f->net.advance(1000);
    CHECK_EQ(f->mountedOn(f->lamp), "{}");
    CHECK_EQ(f->mountedOn(f->motor), "{}");
    // Another group: asked once, then left alone for minutes.
    f->b.seek({});
    f->a.endpoint().setGroup("fluante");
    f->net.advance(1000);
    f->asked = 0;
    f->net.advance(300000);
    CHECK_EQ(f->asked, 0);
    CHECK_EQ(f->mountedOn(f->lamp), "{}");
    // Its group at last: a new group asks again.
    f->a.endpoint().setGroup("fluante,ballet");
    f->net.advance(1000);
    CHECK_EQ(f->mountedOn(f->lamp), "{\"motor\":null}");
}

TEST(udp_seek_backs_off_and_finds_again) {
    std::unique_ptr<TunnelNet> f(new TunnelNet);
    f->a.endpoint().setGroup("ballet");
    f->b.endpoint().setGroup("ballet");
    f->net.start();
    f->b.stop();
    f->a.seek({TunnelNet::far(2)});
    f->net.advance(600000);
    // 0, 5, 15, 35, 75, 155, 315 s: not every period.
    CHECK_EQ(f->asked, 7);
    f->b.start(0x7777);
    f->b.seek({TunnelNet::far(1)});
    f->net.advance(1000);
    auto* motor = static_cast<tesser::RemoteNode*>(f->lamp.api.object("peers").child("motor"));
    CHECK(motor && motor->online());
    // Gone without a word, then back: found within the first periods.
    auto lose = f->net.lose;
    f->net.lose = [](const Net::Datagram&) { return true; };
    f->net.advance(30000);
    CHECK(!motor->online());
    f->net.lose = lose;
    f->net.advance(41000);
    CHECK(motor->online());
}

// Nodes in one group and one VPN, each also on a local network (`site`; -1:
// on none).
struct GroupNet {
    struct One {
        cases::Device dev;
        std::unique_ptr<UdpLink> link;
        int site = -1;
    };
    Net net;
    std::vector<std::unique_ptr<One>> all;
    int tunnelled = 0;   // datagrams through the VPN
    bool lanUp = true;
    static PeerAddress near(size_t i) { return tesser::udpAddress(192, 168, 1, static_cast<uint8_t>(i + 1), 8484); }
    static PeerAddress far(size_t i) { return TunnelNet::far(static_cast<uint8_t>(i + 1)); }
    explicit GroupNet(const std::vector<int>& sites, size_t atOnce) {
        for (size_t i = 0; i < sites.size(); i++) {
            all.emplace_back(new One);
            One& n = *all.back();
            n.site = sites[i];
            auto viaNear = net.sender(near(i)), viaFar = net.sender(far(i));
            n.link.reset(new UdpLink(
                &n.dev.api,
                [viaNear, viaFar](const PeerAddress& to, const uint8_t* h, size_t hn, const uint8_t* b, size_t bn) {
                    return to.length && to.bytes[0] == 100 ? viaFar(to, h, hn, b, bn) : viaNear(to, h, hn, b, bn);
                },
                net.clockFn()));
            UdpLink* l = n.link.get();
            net.nodes.push_back({near(i), l});
            net.nodes.push_back({far(i), l});
            const uint8_t mac[6] = {2, 0, 0, 0, 0, static_cast<uint8_t>(i)};
            l->setDeviceId(mac);
            l->setName("n" + std::to_string(i));
            l->setTunnel(TunnelNet::kTailnet, 10, 1280);
            l->endpoint().classifyInterfaces([l](const PeerAddress& p) {
                return l->tunnelled(p) ? tesser::NetInterface::Tunnel : tesser::NetInterface::Any;
            });
            l->endpoint().setGroup("ballet");
            l->advertise();
            l->mountPeers(n.dev.api.object("peers"));
        }
        net.lose = [this](const Net::Datagram& d) {
            if (d.to.length && d.to.bytes[0] == 100) {
                tunnelled++;
                return false;
            }
            // Local: to the nodes of the sender's site, one at a time.
            if (!Net::broadcast(d.to)) return !lanUp || site(d.from) != site(d.to);
            for (size_t i = 0; lanUp && i < all.size(); i++) {
                if (near(i) != d.from && all[i]->site >= 0 && all[i]->site == site(d.from)) {
                    all[i]->link->packet(d.from, d.data.data(), d.data.size());
                }
            }
            return true;
        };
        net.start();
        for (size_t i = 0; i < all.size(); i++) {
            std::vector<PeerAddress> others;
            for (size_t k = 0; k < all.size(); k++) {
                if (k != i) others.push_back(far(k));
            }
            all[i]->link->seek(others, atOnce);
        }
    }
    int site(const PeerAddress& a) const { return all[a.bytes[3] - 1u]->site; }
    // Nodes online everywhere, over all pairs.
    size_t online() {
        size_t n = 0;
        for (auto& one : all) {
            for (tesser::Node* c = one->dev.api.object("peers").first(); c; c = c->next()) {
                n += static_cast<tesser::RemoteNode*>(c)->online();
            }
        }
        return n;
    }
};

TEST(udp_seek_spares_nodes_a_local_network_reaches) {
    std::unique_ptr<GroupNet> f(new GroupNet({0, 0}, 0));
    f->net.advance(20000);
    CHECK_EQ(f->online(), size_t(2));
    auto* other = static_cast<tesser::RemoteNode*>(f->all[0]->dev.api.object("peers").first());
    CHECK_EQ(other->routes().size(), size_t(2));
    // One exchange in five minutes, and the tunnel's route still there.
    f->tunnelled = 0;
    f->net.advance(900000);
    CHECK(f->tunnelled >= 4 && f->tunnelled <= 12);  // both ask: their nonces are too close here
    for (const auto& r : other->routes()) CHECK(r.online);
    // The local network goes: never offline, and the tunnel is kept as one
    // that is the only way.
    f->lanUp = false;
    for (int i = 0; i < 60; i++) {
        f->net.advance(1000);
        CHECK_EQ(f->online(), size_t(2));
    }
    f->tunnelled = 0;
    f->net.advance(60000);
    CHECK(f->tunnelled >= 18 && f->tunnelled <= 50);
    // And back.
    f->lanUp = true;
    f->net.advance(20000);
    f->tunnelled = 0;
    f->net.advance(300000);
    CHECK(f->tunnelled <= 6);
    CHECK_EQ(f->online(), size_t(2));
}

TEST(udp_seek_paces_a_large_group) {
    // Twelve nodes that only the VPN joins, each with room for six at once.
    std::unique_ptr<GroupNet> f(new GroupNet(std::vector<int>(12, -1), 6));
    f->net.advance(120000);
    CHECK_EQ(f->online(), size_t(12 * 11));
    // 66 pairs, an exchange (two datagrams) in 55 s each: about one in five
    // seconds at each node, not eleven.
    f->tunnelled = 0;
    f->net.advance(300000);
    CHECK_EQ(f->online(), size_t(12 * 11));
    CHECK(f->tunnelled > 600 && f->tunnelled < 1000);
    // One gone without a word: lost within a period and the usual timeout.
    f->net.nodes.pop_back();
    f->net.nodes.pop_back();
    f->net.advance(75000);
    CHECK_EQ(f->online(), size_t(11 * 10 + 11));  // the lost one ran no more
    // With room for all, the usual pace.
    std::unique_ptr<GroupNet> g(new GroupNet(std::vector<int>(4, -1), 6));
    g->net.advance(20000);
    g->tunnelled = 0;
    g->net.advance(60000);
    CHECK(g->tunnelled > 120);
}

TEST(udp_seek_a_full_house) {
    // The most an endpoint mounts, each known at two addresses.
    std::unique_ptr<GroupNet> f(new GroupNet(std::vector<int>(17, 0), 6));
    f->net.advance(60000);
    CHECK_EQ(f->online(), size_t(17 * 16));
    for (auto& one : f->all) {
        CHECK_EQ(one->link->stats().dropped, 0u);
        for (tesser::Node* c = one->dev.api.object("peers").first(); c; c = c->next()) {
            CHECK_EQ(static_cast<tesser::RemoteNode*>(c)->routes().size(), size_t(2));
        }
    }
}

TEST(udp_seek_keeps_an_older_nodes_pace) {
    // Its advertisements don't say "every" (as one without a tunnel set):
    // it takes 15 s of silence for a loss.
    std::unique_ptr<GroupNet> f(new GroupNet({0, 0}, 0));
    f->all[1]->link->setTunnel(0, 0, 0);
    f->all[1]->link->seek({});
    f->net.advance(20000);
    f->tunnelled = 0;
    f->net.advance(60000);
    CHECK(f->tunnelled >= 18);
    for (const auto& r : static_cast<tesser::RemoteNode*>(f->all[1]->dev.api.object("peers").first())->routes()) {
        CHECK(r.online);
    }
}

TEST(udp_tunnel_datagrams_fit) {
    std::unique_ptr<TunnelNet> f(new TunnelNet);
    f->net.start();
    std::string big(5000, 'x');
    Result r;
    std::string body = "\"" + big + "\"";
    f->a.endpoint().request(TunnelNet::far(2), tesser::Op::Set, "/none", body, capture(r));
    f->net.run();
    CHECK_EQ(r.calls, 1);
    CHECK(r.status == Status::NotFound);
    CHECK_EQ(f->largest, size_t(1280 - 28));
    // No tunnel any more: whole datagrams again.
    f->a.setTunnel(0, 0, 0);
    CHECK(!f->a.tunnelled(TunnelNet::far(2)));
    f->a.endpoint().request(TunnelNet::far(2), tesser::Op::Set, "/none", body, capture(r));
    f->net.run();
    CHECK_EQ(f->largest, size_t(1420));
}

TEST(udp_device_mounted_once) {
    // A gateway reaching the same device over NowTP and UDP mounts it once,
    // whichever announces it first.
    cases::Device dev;
    tesser::Api gateway;
    auto& peers = gateway.object("peers");
    datagram_cases::Net radio;
    tesser::DatagramEndpoint now(&gateway, tesser::TransportKind::NowTP, radio.sender(datagram_cases::addr(1)),
                                 radio.clockFn());
    Net net;
    UdpLink devLink(&dev.api, net.sender(ip(20)), net.clockFn());
    UdpLink gw(&gateway, net.sender(ip(1)), net.clockFn());
    net.nodes = {{ip(20), &devLink}, {ip(1), &gw}};
    PeerAddress mac = datagram_cases::addr(0x7c);
    devLink.setName("lamp");
    devLink.setDeviceId(mac.bytes);
    devLink.advertise();
    now.mountPeers(peers);
    gw.mountPeers(peers);
    now.peerSeen(mac, "lamp", 1);
    now.process();
    net.start();
    CHECK_EQ(cases::get(gateway, "/peers", cases::depth(1)).body, "{\"lamp\":null}");
    CHECK(static_cast<const tesser::RemoteNode*>(peers.child("lamp"))->endpoint() == &now);

    // UDP first, then NowTP.
    tesser::Api gateway2;
    auto& peers2 = gateway2.object("peers");
    tesser::DatagramEndpoint now2(&gateway2, tesser::TransportKind::NowTP, radio.sender(datagram_cases::addr(2)),
                                  radio.clockFn());
    UdpLink gw2(&gateway2, net.sender(ip(2)), net.clockFn());
    net.nodes.push_back({ip(2), &gw2});
    gw2.start(0x4242);
    now2.mountPeers(peers2);
    gw2.mountPeers(peers2);
    net.run();
    now2.peerSeen(mac, "lamp", 1);
    now2.process();
    CHECK_EQ(cases::get(gateway2, "/peers", cases::depth(1)).body, "{\"lamp\":null}");
    CHECK(static_cast<const tesser::RemoteNode*>(peers2.child("lamp"))->endpoint() == &gw2.endpoint());
    // Another device of the same name over NowTP is a different one.
    now2.peerSeen(datagram_cases::addr(0x7d), "lamp", 1);
    now2.process();
    CHECK_EQ(cases::get(gateway2, "/peers", cases::depth(1)).body, "{\"lamp\":null,\"lamp-75f37d\":null}");
}

TEST(udp_restarted_peer) {
    Pair p;
    CHECK_EQ(p.call(tesser::Op::Subscribe, "/lamp").status, Status::Ok);
    CHECK_EQ(p.dev.api.subscriptionCount(), 1u);
    // The client comes back with a new nonce: its old subscriptions go.
    p.client.stop();
    p.client.start(0x5555);
    p.net.run();
    CHECK_EQ(p.dev.api.subscriptionCount(), 0u);
    CHECK_EQ(p.call(tesser::Op::Get, "/lamp/on").body, "false");
}

// A restart is told even when this endpoint already had the peer offline (an
// earlier loss having put it there): a restart is final and ends any grace
// wait (docs/DESIGN.md section 14.4, "Peer lost"). TesserKIT covers it
// through Peers' watchDevices rig (test/peers_cases.h,
// peers_restart_after_a_loss_is_told); this is the layer-local case for
// TesserAPI's own guarantee.
TEST(udp_restarted_told_after_a_silent_loss) {
    // The Pair rig, as udp_restarted_peer above: a server with a device, a
    // client without one.
    Pair p;
    std::vector<tesser::PeerLoss> lost;
    p.server.endpoint().onPeerLost(
        [&](const PeerAddress&, const PeerAddress&, tesser::PeerLoss why) { lost.push_back(why); });
    // The scenario, modelled on udp_restart_forgets_only_that_peers_partials
    // with a loss told first:
    // - the server hears the client (a subscribe), so the peer is online;
    // - the server forgets the client's peer with PeerLoss::Silent and the
    //   net runs: process() drops it and the handler hears "silent"; the
    //   peer is offline at this endpoint, though still known;
    // - the client restarts with a new nonce (stop(), start(0x5555)): its
    //   broadcast query arrives with the new nonce, the server queues
    //   PeerLoss::Restarted, and dropPeer() tells the handler though
    //   wasHeard is false.
    CHECK_EQ(p.call(tesser::Op::Subscribe, "/lamp").status, Status::Ok);
    p.server.endpoint().forgetPeer(ip(1), tesser::PeerLoss::Silent);
    p.net.run();
    CHECK_EQ(lost.size(), 1u);
    CHECK(lost[0] == tesser::PeerLoss::Silent);
    p.client.stop();
    p.client.start(0x5555);
    p.net.run();
    CHECK_EQ(lost.size(), 2u);
    if (lost.size() == 2) CHECK(lost[1] == tesser::PeerLoss::Restarted);
}

// A restart is the exception, "told every time" (docs/DESIGN.md section
// 14.4, "Peer lost"): a restart finding this endpoint already with the
// peer offline - the previous restart's own loss having put it there - is
// told too, not swallowed as a repeat.
TEST(udp_every_restart_is_told) {
    // The Pair rig, as udp_restarted_peer above: a server with a device, a
    // client without one.
    Pair p;
    std::vector<tesser::PeerLoss> lost;
    p.server.endpoint().onPeerLost(
        [&](const PeerAddress&, const PeerAddress&, tesser::PeerLoss why) { lost.push_back(why); });
    // The scenario:
    // - the server hears the client (a subscribe), so the peer is online;
    // - the client restarts with a new nonce (stop(), start(0x5555)): the
    //   restart is told (the peer was heard), and the peer is left offline
    //   at the endpoint, though still known;
    // - the client restarts again with another new nonce (stop(),
    //   start(0x7777)), without being heard in between (a bare query is
    //   no data): the second restart is told too.
    CHECK_EQ(p.call(tesser::Op::Subscribe, "/lamp").status, Status::Ok);
    p.client.stop();
    p.client.start(0x5555);
    p.net.run();
    CHECK_EQ(lost.size(), 1u);
    CHECK(lost[0] == tesser::PeerLoss::Restarted);
    p.client.stop();
    p.client.start(0x7777);
    p.net.run();
    CHECK_EQ(lost.size(), 2u);
    if (lost.size() == 2) {
        CHECK(lost[0] == tesser::PeerLoss::Restarted);
        CHECK(lost[1] == tesser::PeerLoss::Restarted);
    }
}

// A restart is told after a Failed loss too: a delivery not acknowledged
// within sendTimeoutMs puts the peer offline through unreachable() ->
// dropPeer(Failed), leaving it known, so a later restart must still go
// through dropPeer's fixed branch (src/tesser/datagram_peers.cpp:378).
TEST(udp_restarted_told_after_a_failed_loss) {
    // The Pair rig, as udp_restarted_peer above: a server with a device, a
    // client without one.
    Pair p;
    std::vector<tesser::PeerLoss> lost;
    p.client.endpoint().onPeerLost(
        [&](const PeerAddress&, const PeerAddress&, tesser::PeerLoss why) { lost.push_back(why); });
    // The scenario:
    // - the server advertises and the net runs, so the client's endpoint
    //   learns the server's peer (a bare query is no data; peerSeen needs
    //   name + schema);
    // - net.lose drops datagrams from ip(2) (the server's acks and reply):
    //   the client's Get /lamp/on request lands, the reply is lost, the link
    //   retransmits until sendTimeoutMs, and net.advance(3200) lets the
    //   client's endpoint tell the server peer as Failed;
    // - net.lose is cleared, the server stops and starts with a new nonce
    //   (0x5555): its kBye is not told (the peer is already offline;
    //   Goodbye is no exception), then its query advert carries the new
    //   nonce, the client's link sees the restart (peerFor,
    //   src/tesser/udp_link.cpp:472) and queues PeerLoss::Restarted, which
    //   dropPeer must tell through the fixed branch.
    p.server.advertise();
    p.net.run();
    p.net.lose = [](const Net::Datagram& d) { return d.from == ip(2); };
    // The request lands; the reply (and its ack) never arrive. The Result
    // stays in this scope: Pair::call's is local, and its handler fires
    // only when the advance below expires the delivery.
    Result r;
    p.client.endpoint().request(ip(2), tesser::Op::Get, "/lamp/on", "", capture(r));
    p.net.run();
    p.net.advance(3200);
    CHECK_EQ(lost.size(), 1u);
    if (lost.size() == 1) CHECK(lost[0] == tesser::PeerLoss::Failed);
    p.net.lose = nullptr;
    p.server.stop();
    p.server.start(0x5555);
    p.net.run();
    CHECK_EQ(lost.size(), 2u);
    if (lost.size() == 2) {
        CHECK(lost[0] == tesser::PeerLoss::Failed);
        CHECK(lost[1] == tesser::PeerLoss::Restarted);
    }
}

TEST(udp_side_channel) {
    // Datagrams of another protocol on the link's socket (a network clock's
    // exchanges), with when each left and arrived (docs/DESIGN.md section
    // 10.7).
    Pair p;
    uint64_t serverUs = 5000000, clientUs = 7000000;
    p.server.setMicros([&] { return serverUs; });
    p.client.setMicros([&] { return clientUs; });
    struct Got {
        PeerAddress from, device;
        std::string data;
        uint64_t rxUs;
    };
    std::vector<Got> atServer, atClient;
    p.server.onSide([&](const PeerAddress& from, const PeerAddress& device, const uint8_t* d, size_t n, uint64_t rx) {
        atServer.push_back(Got{from, device, std::string(reinterpret_cast<const char*>(d), n), rx});
    });
    p.client.onSide([&](const PeerAddress& from, const PeerAddress& device, const uint8_t* d, size_t n, uint64_t rx) {
        atClient.push_back(Got{from, device, std::string(reinterpret_cast<const char*>(d), n), rx});
    });

    uint64_t sent = 0;
    CHECK(p.client.sendSide(ip(2), reinterpret_cast<const uint8_t*>("ping"), 4, &sent));
    CHECK_EQ(sent, 7000000u);
    serverUs = 5000250;
    p.net.run();
    CHECK_EQ(atServer.size(), 1u);
    if (atServer.size() == 1) {
        CHECK(atServer[0].from == ip(1));
        CHECK_EQ(atServer[0].device.length, 0);  // the client doesn't advertise
        CHECK_EQ(atServer[0].data, "ping");
        CHECK_EQ(atServer[0].rxUs, 5000250u);  // the adapter didn't stamp it: the link's µs clock
    }
    // An adapter's own stamp wins.
    const uint8_t raw[] = {0x55, 0x10, 0x01, 0x02, 0x03, 0x04, 'x'};
    p.server.packet(ip(9), raw, sizeof(raw), 1234);
    CHECK_EQ(atServer.size(), 2u);
    if (atServer.size() == 2) CHECK_EQ(atServer[1].rxUs, 1234u);

    // The server advertises its device: the client learns it, both ways.
    const uint8_t mac[6] = {0xc8, 0xf0, 0x9e, 0xf4, 0xa6, 0x7c};
    p.server.setDeviceId(mac);
    p.server.advertise();
    p.net.run();
    PeerAddress device = PeerAddress::fromBytes(mac, 6), at;
    CHECK(p.client.deviceOf(ip(2)) == device);
    CHECK(p.client.addressOf(device, at));
    CHECK(at == ip(2));
    CHECK(!p.client.addressOf(PeerAddress::fromBytes(raw, 6), at));

    // A broadcast goes once (not broadcastCopies times: the protocol on
    // top decides): the client hears it, the server not its own copy.
    uint32_t sideSent = p.server.stats().sideSent;
    CHECK(p.server.sendSide(PeerAddress(), reinterpret_cast<const uint8_t*>("beacon"), 6));
    p.net.run();
    CHECK_EQ(p.server.stats().sideSent - sideSent, 1u);
    CHECK_EQ(atServer.size(), 2u);
    CHECK_EQ(atClient.size(), 1u);
    if (atClient.size() == 1) {
        CHECK(atClient[0].device == device);
        CHECK_EQ(atClient[0].data, "beacon");
    }

    // Too long, or not running: not sent.
    std::vector<uint8_t> big(UdpLink::Options().fragmentSize + 1, 0);
    CHECK(!p.client.sendSide(ip(2), big.data(), big.size()));
    big.pop_back();
    CHECK(p.client.sendSide(ip(2), big.data(), big.size()));
    p.net.run();
    CHECK_EQ(atServer.size(), 3u);

    // A node without a handler drops them; the link's own messages are
    // unaffected throughout.
    p.server.onSide(nullptr);
    uint32_t dropped = p.server.stats().dropped;
    CHECK(p.client.sendSide(ip(2), reinterpret_cast<const uint8_t*>("x"), 1));
    p.net.run();
    CHECK_EQ(p.server.stats().dropped - dropped, 1u);
    CHECK_EQ(p.call(tesser::Op::Get, "/lamp/on").body, "false");
    // A wrong version is malformed.
    const uint8_t v2[] = {0x55, 0x20, 0, 0, 0, 0};
    p.client.packet(ip(2), v2, sizeof(v2), 1);
    CHECK_EQ(atClient.size(), 1u);
    p.client.stop();
    CHECK(!p.client.sendSide(ip(2), reinterpret_cast<const uint8_t*>("x"), 1));
}

TEST(udp_malformed) {
    Pair p;
    uint32_t dropped = p.server.stats().dropped;
    uint8_t junk[40] = {0x54, 0x10, 0, 5, 1, 2, 3, 4, 1, 0, 0, 0, 2};  // index past count
    p.server.packet(ip(7), junk, sizeof(junk));
    uint8_t shortOne[5] = {0x54, 0x10};
    p.server.packet(ip(7), shortOne, sizeof(shortOne));
    uint8_t other[24] = {'G', 'E', 'T'};
    p.server.packet(ip(7), other, sizeof(other));
    p.net.run();
    CHECK_EQ(p.server.stats().dropped - dropped, 3u);
    CHECK_EQ(p.call(tesser::Op::Get, "/lamp/on").body, "false");
}

}  // namespace udp_cases

namespace udp_cases {

// A peer mirroring this node subscribes (again, when it comes back): this
// node's snapshot goes in fragments. Returns the most of its full-size
// fragments in flight at once, and whether the peer got its copy.
inline size_t mirrorSnapshotInFlight(size_t limitAbove, size_t floor, bool& mirrored) {
    cases::Device v;
    std::string blob(3000, 'x');
    v.api.value("blob", blob);
    tesser::Api r;
    Net net;
    UdpLink vLink(&v.api, net.sender(ip(20)), net.clockFn());
    UdpLink rLink(&r, net.sender(ip(21)), net.clockFn());
    net.nodes = {{ip(20), &vLink}, {ip(21), &rLink}};
    vLink.setName("v");
    rLink.setName("r");
    vLink.advertise();
    rLink.advertise();
    net.start();
    rLink.mountPeers(r.object("peers"), 1000);
    size_t most = 0;
    size_t floorBefore = tesser::heapFloor();
    for (int round = 0; round < 200; round++) {
        net.deliver();
        rLink.tick();
        {
            // This node's free heap is what its limit leaves; the air's
            // datagrams count too, as the stack's copies do on target.
            tesser::testing::HeapLimit limit(limitAbove);
            // Only the probe's reading matters here: what goes past the
            // limit (the air's copies) isn't an abort.
            tesser::testing::onExceeded(+[](size_t, size_t, size_t) {});
            if (limitAbove) {
                tesser::setFreeHeapProbe(&tesser::testing::heapLeft);
                tesser::setHeapFloor(floor);
            }
            vLink.tick();
            tesser::testing::onExceeded(nullptr);
            tesser::setFreeHeapProbe(nullptr);
            tesser::setHeapFloor(floorBefore);
        }
        size_t inFlight = 0;
        for (const Net::Datagram& d : net.air) inFlight += d.from == ip(20) && d.data.size() > 1000;
        if (inFlight > most) most = inFlight;
        net.clock += 20;
    }
    auto* node = static_cast<tesser::RemoteNode*>(r.object("peers").child("v"));
    mirrored = node && node->hasCopy();
    return most;
}

TEST(udp_fragments_paced_on_a_tight_heap) {
    // A reliable message's fragments go only as far as the heap holds the
    // stack's copies of them above the floor; the rest follow the
    // acknowledgements. On target, a mirror snapshot sent all at once took
    // a gateway 2 KB below its floor.
    bool mirrored = false;
    CHECK_EQ(mirrorSnapshotInFlight(0, 0, mirrored), 2u);  // all at once with room (the third is short)
    CHECK(mirrored);
#if !defined(ESP_PLATFORM) && !defined(TESSER_HEAP_LIMIT_TSAN)
    // A limit on operator new: HeapLimit does nothing on target, and
    // nothing under ThreadSanitizer either (no replacement operators).
    mirrored = false;
    CHECK_EQ(mirrorSnapshotInFlight(11000, 4000, mirrored), 1u);
    CHECK(mirrored);
#endif
}

// The message id of a datagram (header bytes 8-11).
inline uint32_t datagramId(const std::vector<uint8_t>& d) {
    return uint32_t(d[8]) | uint32_t(d[9]) << 8 | uint32_t(d[10]) << 16 | uint32_t(d[11]) << 24;
}

TEST(udp_window_gap_after_broadcasts) {
    // A reliable message to the server is lost; more than 64 broadcasts go
    // by (that the server doesn't get, as to another subnet); a later message
    // completes first. The first one's retransmission is still delivered:
    // the server keeps broadcasts in their own window, and the client numbers
    // its messages to the server on their own.
    Pair p;
    bool dropFirst = true;
    std::vector<uint32_t> ids;
    p.net.lose = [&](const Net::Datagram& d) {
        if (d.to == ip(2)) {
            if ((d.data[1] & 0x0f) == 0) ids.push_back(datagramId(d.data));  // data
            return dropFirst;
        }
        return d.to.length == 0 || d.to.bytes[3] == 255;
    };
    Result r1, r2;
    CHECK(p.client.endpoint().request(ip(2), tesser::Op::Set, "/lamp/brightness", "77", capture(r1)));
    p.net.deliver();
    dropFirst = false;
    for (int i = 0; i < 70; i++) {
        p.client.endpoint().broadcast(tesser::udpAddress(10, 0, 0, 255, 8484), tesser::Op::Set, "/x", "1");
    }
    CHECK(p.client.endpoint().request(ip(2), tesser::Op::Get, "/lamp/on", "", capture(r2)));
    p.net.run();
    CHECK_EQ(r2.calls, 1);
    CHECK_EQ(r2.status, Status::Ok);
    p.net.advance(500);  // the set goes again
    CHECK_EQ(r1.calls, 1);
    CHECK_EQ(r1.status, Status::Ok);
    CHECK_EQ(p.dev.lamp.brightness, 77);
    CHECK_EQ(p.server.stats().duplicates, 0u);
    CHECK(ids.size() >= 2);
    if (ids.size() >= 2) CHECK_EQ(ids[1], ids[0] + 1);  // the broadcasts' ids aren't in between
}

// The receiver-side half of udp_window_gap_after_broadcasts: a reliable set
// to the server is lost, more than 64 broadcasts reach the server (unlike
// there, on its own subnet) and push its broadcast window past the set's id,
// a later unicast completes first, and the set's retransmission is still
// delivered through the unicast window.
TEST(udp_retransmission_after_many_broadcasts) {
    Pair p;
    bool dropFirst = true;
    p.net.lose = [&](const Net::Datagram& d) { return dropFirst && d.to == ip(2); };
    Result r1, r2;
    CHECK(p.client.endpoint().request(ip(2), tesser::Op::Set, "/lamp/brightness", "77", capture(r1)));
    p.net.deliver();  // the set is lost
    dropFirst = false;
    for (int i = 0; i < 70; i++) {
        p.client.endpoint().broadcast(ip(255), tesser::Op::Set, "/x", "1");
        p.net.run();  // the server applies it before the next one (its queue is small)
    }
    CHECK(p.client.endpoint().request(ip(2), tesser::Op::Get, "/lamp/on", "", capture(r2)));
    p.net.run();
    CHECK_EQ(r2.calls, 1);
    CHECK_EQ(r2.status, Status::Ok);
    p.net.advance(500);  // the set goes again
    CHECK_EQ(r1.calls, 1);
    CHECK_EQ(r1.status, Status::Ok);
    CHECK_EQ(p.dev.lamp.brightness, 77);
    // One per broadcast: its second copy (broadcastCopies is 2), applied
    // first. The set's retransmission was none of them.
    CHECK_EQ(p.server.stats().duplicates, 70u);
}

TEST(udp_ids_for_an_older_peer) {
    // A peer that doesn't say it keeps broadcasts apart (an older node) has
    // one window for everything: messages to it take the common count, above
    // the broadcasts' ids, or it would take them for repeats.
    Pair p;
    UdpLink older(&p.dev.api, p.net.sender(ip(3)), p.net.clockFn());
    p.net.nodes.push_back({ip(3), &older});
    std::vector<uint32_t> ids;
    p.net.alter = [&](Net::Datagram& d) {
        if (d.from == ip(3)) d.data[2] &= 0x7f;  // its flag doesn't arrive
        if (d.to == ip(3) && (d.data[1] & 0x0f) == 0) ids.push_back(datagramId(d.data));  // data
    };
    older.start(0x3000);
    p.net.run();
    Result r1, r2;
    p.client.endpoint().request(ip(3), tesser::Op::Get, "/lamp/on", "", capture(r1));
    p.net.run();
    for (int i = 0; i < 70; i++) p.client.endpoint().broadcast(PeerAddress(), tesser::Op::Set, "/x", "1");
    p.net.run();
    p.client.endpoint().request(ip(3), tesser::Op::Get, "/lamp/on", "", capture(r2));
    p.net.run();
    CHECK_EQ(r1.status, Status::Ok);
    CHECK_EQ(r2.status, Status::Ok);
    CHECK(ids.size() >= 2);
    if (ids.size() >= 2) CHECK(ids.back() > ids.front() + 70);
}

TEST(udp_peer_table_keeps_windows) {
    // More peers than maxPeers talk to the server while the client's
    // acknowledgement is lost: the client's entry, whose window the
    // retransmission needs, stays, and the set runs once. A newcomer that
    // finds no room is dropped, as if lost.
    cases::Device dev;
    Net net;
    UdpLink::Options o;
    o.maxPeers = 4;
    UdpLink client(nullptr, net.sender(ip(1)), net.clockFn(), o);
    UdpLink server(&dev.api, net.sender(ip(2)), net.clockFn(), o);
    std::vector<std::unique_ptr<UdpLink>> others;
    net.nodes = {{ip(1), &client}, {ip(2), &server}};
    for (uint8_t i = 0; i < 5; i++) {
        others.emplace_back(new UdpLink(nullptr, net.sender(ip(uint8_t(10 + i))), net.clockFn(), o));
        net.nodes.push_back({ip(uint8_t(10 + i)), others.back().get()});
    }
    net.start();
    net.advance(4000);  // the start's queries are old news
    bool dropAcks = true;
    net.lose = [&](const Net::Datagram& d) { return dropAcks && d.from == ip(2) && d.to == ip(1); };
    Result r;
    uint32_t before = server.endpoint().stats().requests;
    CHECK(client.endpoint().request(ip(2), tesser::Op::Set, "/lamp/brightness", "77", capture(r)));
    net.run();
    CHECK_EQ(server.endpoint().stats().requests, before + 1);
    std::vector<Result> theirs(others.size());
    for (size_t i = 0; i < others.size(); i++) {
        others[i]->endpoint().request(ip(2), tesser::Op::Get, "/lamp/on", "", capture(theirs[i]));
    }
    net.run();
    dropAcks = false;
    net.advance(200);  // the client's retransmission
    CHECK_EQ(r.calls, 1);
    CHECK_EQ(r.status, Status::Ok);
    CHECK_EQ(server.stats().duplicates, 1u);
    // Three newcomers found room; two found the table full for as long as
    // they tried, and failed. Later, there is room again.
    net.advance(4000);
    size_t ok = 0;
    for (const Result& t : theirs) ok += t.status == Status::Ok;
    CHECK_EQ(ok, 3u);
    CHECK_EQ(server.endpoint().stats().requests, before + 4);
    Result again;
    others.back()->endpoint().request(ip(2), tesser::Op::Get, "/lamp/on", "", capture(again));
    net.advance(200);
    CHECK_EQ(again.status, Status::Ok);
}

TEST(udp_forgotten_advertised_peer_reported) {
    // An advertised peer the table forgets to make room is reported silent:
    // its restart would otherwise go unseen.
    tesser::Api gateway;
    Net net;
    UdpLink::Options o;
    o.maxPeers = 2;
    UdpLink gw(&gateway, net.sender(ip(1)), net.clockFn(), o);
    std::vector<std::unique_ptr<cases::Device>> devs;
    std::vector<std::unique_ptr<UdpLink>> links;
    net.nodes = {{ip(1), &gw}};
    for (uint8_t i = 0; i < 3; i++) {
        devs.emplace_back(new cases::Device);
        links.emplace_back(new UdpLink(&devs.back()->api, net.sender(ip(uint8_t(20 + i))), net.clockFn()));
        links.back()->setName(std::string("d") + char('0' + i));
        net.nodes.push_back({ip(uint8_t(20 + i)), links.back().get()});
    }
    std::vector<std::pair<PeerAddress, tesser::PeerLoss>> lost;
    gw.endpoint().onPeerLost([&](const PeerAddress& peer, const PeerAddress&, tesser::PeerLoss why) {
        lost.emplace_back(peer, why);
    });
    gw.start(0x100);
    links[0]->start(0x200);
    links[1]->start(0x201);
    links[0]->advertise();
    links[1]->advertise();
    net.run();
    net.advance(4000);
    CHECK(lost.empty());
    links[2]->start(0x202);
    links[2]->advertise();
    net.run();
    CHECK_EQ(lost.size(), 1u);
    if (!lost.empty()) CHECK(lost[0].second == tesser::PeerLoss::Silent);
}

TEST(deadline_takes_the_earliest) {
    tesser::Deadline none(100);
    CHECK_EQ(none.delay(77), 77u);
    tesser::Deadline d(100);
    d.at(500);
    d.in(50);
    d.at(900);
    CHECK_EQ(d.delay(77), 50u);
    d.at(99);  // past: due
    CHECK_EQ(d.delay(77), 0u);
    tesser::Deadline wrapped(0xfffffff0u);
    wrapped.at(0x10);  // across the clock's wrap
    CHECK_EQ(wrapped.delay(77), 0x20u);
}

// Two nodes that know each other, for the worker's timing.
struct WorkerPair {
    cases::Device device;
    tesser::Api client;
    Net net;
    UdpLink server;
    UdpLink link;
    explicit WorkerPair(UdpLink::Options o = UdpLink::Options())
        : server(&device.api, net.sender(ip(20)), net.clockFn(), o), link(&client, net.sender(ip(1)), net.clockFn(), o) {
        net.nodes = {{ip(20), &server}, {ip(1), &link}};
        net.start();
    }
    bool woken() {
        bool w = net.workers[&link].woken;
        net.workers[&link].woken = false;
        return w;
    }
};

TEST(udp_worker_sleeps_when_idle) {
    WorkerPair p;
    p.server.setName("s");
    p.link.setName("c");
    p.server.advertise();
    p.link.advertise();
    p.link.mountPeers(p.client.object("peers"));
    p.net.advance(1000);
    auto* node = static_cast<tesser::RemoteNode*>(p.client.object("peers").child("s"));
    CHECK(node && node->online());
    // A minute of advertisements: about one wake-up a second per node,
    // against 3000 at a fixed 20 ms.
    p.net.ticks = 0;
    p.net.advance(60000);
    CHECK(node && node->online());
    CHECK(p.net.ticks <= 2 * 80);
}

TEST(udp_worker_sleeps_as_long_as_it_may) {
    // Nothing to do at all.
    WorkerPair idle;
    CHECK_EQ(idle.link.nextDelayMs(), UdpLink::kMaxDelayMs);
    CHECK_EQ(idle.link.nextDelayMs(250), 250u);
}

// Host-only: the test runs case-level code on a std::thread worker, and
// ESP-IDF gives a std::thread only CONFIG_PTHREAD_TASK_STACK_SIZE_DEFAULT=3072
// bytes at the pthread default priority. The suite budgets one test's frame up
// to 7.8 KB of the main task's 16 KB (test/hardware/main/CMakeLists.txt caps
// frames at 10 KB), so case code cannot fit a 3 KB thread stack: on devkit-2
// every boot panicked "Interrupt wdt timeout on CPU0" in the worker's
// teardown — pthread_exit -> _lock_acquire(s_threads_lock) ->
// xQueueSemaphoreTake -> vPortEnterCritical -> spinlock_acquire, spinning with
// interrupts disabled, CPU1 idle (2026-12-13, monitor-vanilla.log: 4/4 boot
// cycles, backtraces decoded against build-hw-vanilla). Yielding does not fix
// it; esp_pthread_set_cfg() could give the suite's std::threads a bigger stack,
// at a heap cost on every board running it, so the case runs on the host only
// instead — its concurrency stress (the worker's link work against the
// served API) is what the host's ThreadSanitizer build covers; on target the
// neighbouring udp_worker_* cases drive the same fixtures synchronously.
#if !defined(ESP_PLATFORM)
TEST(udp_worker_serves_while_the_api_is_used) {
    // On target UdpTransport's worker task runs the link (packet(), tick())
    // on its own, while the application task uses the served API: requests
    // reach the device's tree from the worker, sets and reads go on meanwhile.
    // The suite drove the worker and the API from one thread only (the Net
    // fixture is synchronous; udp_worker_sleeps_when_idle above). Here one
    // thread does the worker's work — delivering, ticking, and issuing
    // requests into the served tree — while another reads and sets that tree
    // under ThreadSanitizer: no race between the link's state and the API's.
    int x = 0;  // declared first: destroyed last, the tree holds its reference
    WorkerPair p;
    p.device.api.value("x", x);
    p.server.setName("s");
    p.link.setName("c");
    p.server.advertise();
    p.link.advertise();
    p.link.mountPeers(p.client.object("peers"));
    tesser::Api& served = p.device.api;
    std::atomic<bool> workerDone{false};
    std::atomic<int> answered{0};
    std::atomic<int> workerBad{0};
    std::atomic<int> mainBad{0};
    std::thread worker([&] {
        for (int i = 0; i < 10; i++) {
            Result r;
            p.link.endpoint().request(ip(20), tesser::Op::Get, "/x", std::string_view(), capture(r));
            p.net.advance(200);  // the worker's work: deliver, tick, answer
            if (r.calls == 1 && r.status == Status::Ok) {
                answered++;
            } else {
                workerBad++;
            }
        }
        workerDone = true;
    });
    // The application's task meanwhile: sets and reads of the served tree,
    // each set answered by its own get (only this thread writes /x). Bounded
    // by the worker finishing, and by 5 s should the worker hang.
    auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
    for (int k = 1; !workerDone.load() && std::chrono::steady_clock::now() < deadline; k++) {
        cases::Resp sr = cases::request(served, tesser::Op::Set, "/x", std::to_string(k).c_str());
        if (sr.status != Status::Ok) {
            mainBad++;
            continue;
        }
        cases::Resp gr = cases::get(served, "/x");
        if (gr.body != std::to_string(k)) mainBad++;
    }
    worker.join();
    CHECK(workerDone.load());
    CHECK_EQ(answered.load(), 10);  // every request answered, on a clean net
    CHECK_EQ(workerBad.load(), 0);
    CHECK_EQ(mainBad.load(), 0);
}
#endif  // !ESP_PLATFORM: a std::thread's 3 KB stack cannot hold case code

// One WorkerPair a test: two links and their trees are about 3.6 KB of a test's
// frame on target, whose main task has 16 KB (see test/hardware/main/CMakeLists.txt).
TEST(udp_worker_keeps_time) {
    // With a worker that sleeps between timers: to a peer that doesn't
    // answer, attempts go at 100, 300, 700, 1500 and 2500 ms, and the
    // message fails at 3000.
    WorkerPair p;
    p.net.lose = [](const Net::Datagram&) { return true; };
    int done = 0;
    Status s = Status::Ok;
    uint32_t start = p.net.clock;
    CHECK(p.link.endpoint().request(ip(20), tesser::Op::Get, "/", std::string_view(), [&](Status st, JsonVariantConst) {
        done++;
        s = st;
    }));
    CHECK_EQ(p.link.nextDelayMs(), 100u);
    p.net.advance(90);
    CHECK_EQ(p.link.stats().retransmits, 0u);
    p.net.advance(20);
    CHECK_EQ(p.link.stats().retransmits, 1u);
    p.net.advance(180);
    CHECK_EQ(p.link.stats().retransmits, 1u);
    p.net.advance(20);
    CHECK_EQ(p.link.stats().retransmits, 2u);
    p.net.advance(2670);  // to 2980
    CHECK_EQ(p.link.stats().retransmits, 5u);
    CHECK_EQ(done, 0);
    p.net.advance(40);
    CHECK_EQ(done, 1);
    CHECK_EQ(s, Status::Timeout);
    CHECK_EQ(p.link.stats().failed, 1u);
    CHECK(p.net.clock - start <= 3020);
}

TEST(udp_worker_gives_up_a_partial_message) {
    WorkerPair q;
    q.net.lose = [](const Net::Datagram& d) { return d.data.size() > 20 && d.data[3] == 1; };  // fragment 1
    std::string large(2000, 'x');
    CHECK(q.link.endpoint().broadcast(ip(20), tesser::Op::Set, "/none", "\"" + large + "\""));
    q.net.settle();
    CHECK_EQ(q.server.stats().dropped, 0u);
    CHECK(q.server.nextDelayMs(10000) > 0);
    q.net.advance(2980);
    CHECK_EQ(q.server.stats().dropped, 0u);
    q.net.advance(40);
    CHECK_EQ(q.server.stats().dropped, 1u);
}

// Several peers' large messages, their last fragments held back: the
// reassembly's bytes fill up and the oldest partial goes (docs/DESIGN.md
// section 15), counted in dropped. Only what fits is delivered.
TEST(udp_reassembly_full_drops_the_oldest) {
    cases::Device dev;
    Net net;
    UdpLink::Options o;
    o.reassemblyBytes = 5500;  // one ~3 KB message, not two
    o.broadcastCopies = 1;
    UdpLink server(&dev.api, net.sender(ip(2)), net.clockFn(), o);
    std::vector<std::unique_ptr<UdpLink>> senders;
    const PeerAddress who[3] = {ip(10), ip(11), ip(12)};
    net.nodes = {{ip(2), &server}};
    for (size_t i = 0; i < 3; i++) {
        senders.emplace_back(new UdpLink(nullptr, net.sender(who[i]), net.clockFn(), o));
        net.nodes.push_back({who[i], senders.back().get()});
    }
    net.start();
    // A multi-fragment message's last fragment is lost while its sender is
    // held: the partial stays incomplete (a broadcast asks no retransmit).
    std::vector<PeerAddress> hold = {ip(10), ip(11)};
    net.lose = [&](const Net::Datagram& d) {
        if (d.data.size() <= 20 || d.data[12] < 2) return false;  // the 20-byte header; one fragment
        if (d.data[3] + 1 != d.data[12]) return false;            // index, count: not the last
        for (const PeerAddress& h : hold)
            if (d.from == h) return true;
        return false;
    };
    uint32_t dropped = server.stats().dropped;
    uint32_t requests = server.endpoint().stats().requests;
    CHECK(senders[0]->endpoint().broadcast(ip(2), tesser::Op::Set, "/config/owner", "\"" + std::string(2900, 'a') + "\""));
    net.run();
    CHECK_EQ(server.stats().dropped - dropped, 0u);
    // The second message's reassembly no longer fits: the oldest partial goes.
    CHECK(senders[1]->endpoint().broadcast(ip(2), tesser::Op::Set, "/config/owner", "\"" + std::string(2900, 'b') + "\""));
    net.run();
    CHECK_EQ(server.stats().dropped - dropped, 1u);
    CHECK_EQ(server.endpoint().stats().requests, requests);
    // The third evicts the second and completes: it alone is delivered.
    CHECK(senders[2]->endpoint().broadcast(ip(2), tesser::Op::Set, "/config/owner", "\"" + std::string(2900, 'c') + "\""));
    net.run();
    CHECK_EQ(server.stats().dropped - dropped, 2u);
    CHECK_EQ(server.endpoint().stats().requests, requests + 1);
    CHECK_EQ(dev.owner, std::string(2900, 'c'));
}

// A message's last fragment, held back from the air: pulled out right after
// its sender sent it (its only multi-fragment message on the air), to be
// pushed back later. False when there is none.
inline bool holdBack(Net& net, const PeerAddress& from, Net::Datagram& held) {
    for (auto it = net.air.begin(); it != net.air.end();) {
        if (it->from == from && it->data.size() > 20 && it->data[12] > 1 && it->data[3] + 1 == it->data[12]) {
            held = *it;
            it = net.air.erase(it);
            return true;
        }
        ++it;
    }
    return false;
}

// The reassembly is full and the sender already has a partial in it: its own
// oldest goes, not another peer's (docs/DESIGN.md section 15).
TEST(udp_reassembly_full_drops_the_sender_s_own) {
    cases::Device dev;
    Net net;
    UdpLink::Options o;
    o.reassemblyBytes = 8000;  // two ~3 KB messages, not three
    o.broadcastCopies = 1;
    UdpLink server(&dev.api, net.sender(ip(2)), net.clockFn(), o);
    std::vector<std::unique_ptr<UdpLink>> senders;
    const PeerAddress who[2] = {ip(10), ip(11)};
    net.nodes = {{ip(2), &server}};
    for (size_t i = 0; i < 2; i++) {
        senders.emplace_back(new UdpLink(nullptr, net.sender(who[i]), net.clockFn(), o));
        net.nodes.push_back({who[i], senders.back().get()});
    }
    net.start();
    uint32_t dropped = server.stats().dropped;
    uint32_t requests = server.endpoint().stats().requests;
    Net::Datagram heldA, heldB, heldD;
    // ip(11)'s message first, then ip(10)'s: two fit.
    CHECK(senders[1]->endpoint().broadcast(ip(2), tesser::Op::Set, "/config/owner", "\"" + std::string(2900, 'b') + "\""));
    CHECK(holdBack(net, ip(11), heldB));
    net.run();
    CHECK(senders[0]->endpoint().broadcast(ip(2), tesser::Op::Set, "/config/owner", "\"" + std::string(2900, 'a') + "\""));
    CHECK(holdBack(net, ip(10), heldA));
    net.run();
    CHECK_EQ(server.stats().dropped - dropped, 0u);
    // ip(10)'s second message doesn't fit: its own oldest partial goes, the
    // other peer's (older still) stays.
    CHECK(senders[0]->endpoint().broadcast(ip(2), tesser::Op::Set, "/config/owner", "\"" + std::string(2900, 'd') + "\""));
    CHECK(holdBack(net, ip(10), heldD));
    net.run();
    CHECK_EQ(server.stats().dropped - dropped, 1u);
    CHECK_EQ(server.endpoint().stats().requests, requests);
    // What stays completes when its last fragment comes; the evicted one never does.
    net.air.push_back(heldB);
    net.air.push_back(heldD);
    net.run();
    CHECK_EQ(server.endpoint().stats().requests, requests + 2);
    CHECK_EQ(dev.owner, std::string(2900, 'd'));
}

// A peer that restarts is forgotten: its in-flight partial goes with it,
// so the reassembly's bytes don't stay taken by a message that will never
// complete (its sender sent it to the previous run).
TEST(udp_restarted_peer_drops_its_partial) {
    cases::Device dev;
    Net net;
    UdpLink::Options o;
    o.reassemblyBytes = 5500;  // one ~3 KB message, not two
    o.broadcastCopies = 1;
    UdpLink server(&dev.api, net.sender(ip(2)), net.clockFn(), o);
    std::vector<std::unique_ptr<UdpLink>> senders;
    const PeerAddress who[2] = {ip(10), ip(11)};
    net.nodes = {{ip(2), &server}};
    for (size_t i = 0; i < 2; i++) {
        senders.emplace_back(new UdpLink(nullptr, net.sender(who[i]), net.clockFn(), o));
        net.nodes.push_back({who[i], senders.back().get()});
    }
    net.start();
    uint32_t dropped = server.stats().dropped;
    uint32_t requests = server.endpoint().stats().requests;
    Net::Datagram heldA, heldB;
    CHECK(senders[0]->endpoint().broadcast(ip(2), tesser::Op::Set, "/config/owner", "\"" + std::string(2900, 'a') + "\""));
    CHECK(holdBack(net, ip(10), heldA));
    net.run();
    // The sender comes back with a new nonce: its partial goes.
    senders[0]->stop();
    senders[0]->start(0x5555);
    net.run();
    CHECK_EQ(server.stats().dropped - dropped, 0u);
    // Room for another peer's message now: if the partial had stayed, this
    // would evict it.
    CHECK(senders[1]->endpoint().broadcast(ip(2), tesser::Op::Set, "/config/owner", "\"" + std::string(2900, 'b') + "\""));
    CHECK(holdBack(net, ip(11), heldB));
    net.run();
    CHECK_EQ(server.stats().dropped - dropped, 0u);
    net.air.push_back(heldB);
    net.run();
    CHECK_EQ(server.endpoint().stats().requests, requests + 1);
    CHECK_EQ(dev.owner, std::string(2900, 'b'));
}

// A message longer than the receiver takes is refused fragment by
// fragment; a reliable sender counts the refusal as a failed send, and its
// call ends in a timeout (docs/DESIGN.md section 10.7).
TEST(udp_refused_message_fails_the_sender) {
    cases::Device dev;
    Net net;
    UdpLink::Options os;
    os.maxMessage = 2000;  // the server takes small messages only
    UdpLink server(&dev.api, net.sender(ip(2)), net.clockFn(), os);
    UdpLink client(nullptr, net.sender(ip(1)), net.clockFn(), UdpLink::Options());
    net.nodes = {{ip(2), &server}, {ip(1), &client}};
    // The server's advertisement would say it takes 2000 bytes, and the
    // client would then refuse to send more than that at all: keep it in.
    net.lose = [](const Net::Datagram& d) { return d.from == ip(2) && d.data.size() > 20 && (d.data[1] & 0x0f) == 2; };
    net.start();
    uint32_t dropped = server.stats().dropped;
    uint32_t failed = client.stats().failed;
    uint32_t requests = server.endpoint().stats().requests;
    Result r;
    CHECK(client.endpoint().request(ip(2), tesser::Op::Set, "/config/owner", "\"" + std::string(2900, 'a') + "\"",
                                    capture(r), tesser::Query(), 400));
    net.run();
    CHECK_EQ(server.stats().dropped - dropped, 3u);  // every fragment refused
    CHECK_EQ(client.stats().failed - failed, 1u);    // the refusal, counted once
    CHECK_EQ(server.endpoint().stats().requests, requests);
    // Nothing will come back: the call ends in a timeout.
    net.advance(500);
    CHECK_EQ(r.calls, 1);
    CHECK_EQ(r.status, Status::Timeout);
}

// The reassembly has no room for a message even when it is empty: nothing
// to evict, so every fragment is dropped outright (docs/DESIGN.md section
// 15) and the sender of a reliable one would try again.
TEST(udp_reassembly_without_room_drops_outright) {
    cases::Device dev;
    Net net;
    UdpLink::Options o;
    o.reassemblyBytes = 1500;  // less than one ~3 KB message
    o.reassemblyBytesPerPeer = 1500;
    o.broadcastCopies = 1;
    UdpLink server(&dev.api, net.sender(ip(2)), net.clockFn(), o);
    UdpLink sender(nullptr, net.sender(ip(10)), net.clockFn(), o);
    net.nodes = {{ip(2), &server}, {ip(10), &sender}};
    net.start();
    uint32_t dropped = server.stats().dropped;
    uint32_t requests = server.endpoint().stats().requests;
    CHECK(sender.endpoint().broadcast(ip(2), tesser::Op::Set, "/config/owner", "\"" + std::string(2900, 'a') + "\""));
    net.run();
    CHECK_EQ(server.stats().dropped - dropped, 3u);  // every fragment, nothing held
    CHECK_EQ(server.endpoint().stats().requests, requests);
}

// A fragment that matches a partial's sender, nonce and id but not its
// shape is dropped: the reassembly would be corrupt (docs/DESIGN.md
// section 10.7), and the partial itself is untouched.
TEST(udp_fragment_with_wrong_metadata_is_dropped) {
    cases::Device dev;
    Net net;
    UdpLink::Options o;
    o.broadcastCopies = 1;
    UdpLink server(&dev.api, net.sender(ip(2)), net.clockFn(), o);
    UdpLink sender(nullptr, net.sender(ip(7)), net.clockFn(), o);
    net.nodes = {{ip(2), &server}, {ip(7), &sender}};
    net.start();
    uint32_t dropped = server.stats().dropped;
    Net::Datagram held;
    CHECK(sender.endpoint().broadcast(ip(2), tesser::Op::Set, "/config/owner", "\"" + std::string(2900, 'a') + "\""));
    CHECK(holdBack(net, ip(7), held));
    net.run();
    // The same message's last fragment, claiming a different chunk size.
    const uint8_t* h = held.data.data();
    auto le32 = [](const uint8_t* p) { return uint32_t(p[0]) | uint32_t(p[1]) << 8 | uint32_t(p[2]) << 16 | uint32_t(p[3]) << 24; };
    uint32_t length = le32(h + 16);
    uint8_t count = h[12];
    uint16_t chunk = 1000;  // the real one is 1400
    std::vector<uint8_t> bad(20 + (length - uint32_t(count - 1) * chunk));
    for (size_t i = 0; i < 20; i++) bad[i] = h[i];
    bad[3] = count - 1;  // the last fragment, which has not arrived yet
    bad[14] = uint8_t(chunk);
    bad[15] = uint8_t(chunk >> 8);
    server.packet(ip(7), bad.data(), bad.size());
    net.run();
    CHECK_EQ(server.stats().dropped - dropped, 1u);
    // The partial is untouched: the message still completes.
    net.air.push_back(held);
    net.run();
    CHECK_EQ(dev.owner, std::string(2900, 'a'));
}

// The peer table holds only peers it must keep (docs/DESIGN.md section
// 14): one with a message in flight goes no further, so a newcomer that
// finds no room is dropped, as if lost.
TEST(udp_partial_keeps_its_peer_when_the_table_is_full) {
    cases::Device dev;
    Net net;
    UdpLink::Options o;
    o.maxPeers = 2;
    o.broadcastCopies = 1;
    UdpLink server(&dev.api, net.sender(ip(2)), net.clockFn(), o);
    std::vector<std::unique_ptr<UdpLink>> senders;
    const PeerAddress who[2] = {ip(10), ip(11)};
    net.nodes = {{ip(2), &server}};
    for (size_t i = 0; i < 2; i++) {
        senders.emplace_back(new UdpLink(nullptr, net.sender(who[i]), net.clockFn(), o));
        net.nodes.push_back({who[i], senders.back().get()});
    }
    net.start();
    uint32_t dropped = server.stats().dropped;
    uint32_t requests = server.endpoint().stats().requests;
    Net::Datagram heldA, heldB;
    CHECK(senders[0]->endpoint().broadcast(ip(2), tesser::Op::Set, "/config/owner", "\"" + std::string(2900, 'a') + "\""));
    CHECK(holdBack(net, ip(10), heldA));
    net.run();
    CHECK(senders[1]->endpoint().broadcast(ip(2), tesser::Op::Set, "/config/owner", "\"" + std::string(2900, 'b') + "\""));
    CHECK(holdBack(net, ip(11), heldB));
    net.run();
    CHECK_EQ(server.stats().dropped - dropped, 0u);
    // A newcomer: the table is full, and both peers have messages in flight.
    UdpLink newcomer(nullptr, net.sender(ip(12)), net.clockFn(), o);
    net.nodes.push_back({ip(12), &newcomer});
    newcomer.start(0x7777);
    net.run();
    CHECK_EQ(server.stats().dropped - dropped, 1u);  // its query, as if lost
    // Its messages go nowhere while the partials live.
    CHECK(newcomer.endpoint().broadcast(ip(2), tesser::Op::Set, "/config/owner", "\"" + std::string(2900, 'c') + "\""));
    net.run();
    CHECK_EQ(server.stats().dropped - dropped, 4u);
    CHECK_EQ(server.endpoint().stats().requests, requests);
}

// Two peers' partials are in flight and a third message no longer fits: the
// reassembly evicts the oldest of the others', by when it was last touched
// (docs/DESIGN.md section 15).
TEST(udp_reassembly_full_drops_the_older_of_two_partials) {
    cases::Device dev;
    Net net;
    UdpLink::Options o;
    o.reassemblyBytes = 8000;  // two ~3 KB messages, not three
    o.broadcastCopies = 1;
    UdpLink server(&dev.api, net.sender(ip(2)), net.clockFn(), o);
    std::vector<std::unique_ptr<UdpLink>> senders;
    const PeerAddress who[3] = {ip(10), ip(11), ip(12)};
    net.nodes = {{ip(2), &server}};
    for (size_t i = 0; i < 3; i++) {
        senders.emplace_back(new UdpLink(nullptr, net.sender(who[i]), net.clockFn(), o));
        net.nodes.push_back({who[i], senders.back().get()});
    }
    net.start();
    uint32_t dropped = server.stats().dropped;
    uint32_t requests = server.endpoint().stats().requests;
    Net::Datagram heldA, heldB;
    CHECK(senders[0]->endpoint().broadcast(ip(2), tesser::Op::Set, "/config/owner", "\"" + std::string(2900, 'a') + "\""));
    CHECK(holdBack(net, ip(10), heldA));
    net.run();
    net.advance(10);  // so B's partial is strictly newer than A's
    CHECK(senders[1]->endpoint().broadcast(ip(2), tesser::Op::Set, "/config/owner", "\"" + std::string(2900, 'b') + "\""));
    CHECK(holdBack(net, ip(11), heldB));
    net.run();
    CHECK_EQ(server.stats().dropped - dropped, 0u);
    // The third message no longer fits: the oldest of the others' partials goes.
    CHECK(senders[2]->endpoint().broadcast(ip(2), tesser::Op::Set, "/config/owner", "\"" + std::string(2900, 'c') + "\""));
    net.run();
    CHECK_EQ(server.stats().dropped - dropped, 1u);
    CHECK_EQ(server.endpoint().stats().requests, requests + 1);
    CHECK_EQ(dev.owner, std::string(2900, 'c'));
    // A was evicted and B survived: releasing both last fragments shows it.
    net.air.push_back(heldA);
    net.air.push_back(heldB);
    net.run();
    CHECK_EQ(server.endpoint().stats().requests, requests + 2);
    CHECK_EQ(dev.owner, std::string(2900, 'b'));
}

// A peer that restarts is forgotten only for itself: another peer's
// in-flight partial stays and completes when its last fragment arrives.
TEST(udp_restart_forgets_only_that_peers_partials) {
    cases::Device dev;
    Net net;
    UdpLink::Options o;
    o.broadcastCopies = 1;
    UdpLink server(&dev.api, net.sender(ip(2)), net.clockFn(), o);
    std::vector<std::unique_ptr<UdpLink>> senders;
    const PeerAddress who[2] = {ip(10), ip(11)};
    net.nodes = {{ip(2), &server}};
    for (size_t i = 0; i < 2; i++) {
        senders.emplace_back(new UdpLink(nullptr, net.sender(who[i]), net.clockFn(), o));
        net.nodes.push_back({who[i], senders.back().get()});
    }
    net.start();
    uint32_t dropped = server.stats().dropped;
    uint32_t requests = server.endpoint().stats().requests;
    Net::Datagram heldA, heldB;
    CHECK(senders[0]->endpoint().broadcast(ip(2), tesser::Op::Set, "/config/owner", "\"" + std::string(2900, 'a') + "\""));
    CHECK(holdBack(net, ip(10), heldA));
    net.run();
    CHECK(senders[1]->endpoint().broadcast(ip(2), tesser::Op::Set, "/config/owner", "\"" + std::string(2900, 'b') + "\""));
    CHECK(holdBack(net, ip(11), heldB));
    net.run();
    // ip(10) comes back with a new nonce: its partial goes, the other's stays.
    senders[0]->stop();
    senders[0]->start(0x5555);
    net.run();
    CHECK_EQ(server.stats().dropped - dropped, 0u);
    // The survivor completes when its last fragment comes.
    net.air.push_back(heldB);
    net.run();
    CHECK_EQ(server.endpoint().stats().requests, requests + 1);
    CHECK_EQ(dev.owner, std::string(2900, 'b'));
    // The restarted peer's old message is dead: its last fragment never completes.
    net.air.push_back(heldA);
    net.run();
    CHECK_EQ(server.endpoint().stats().requests, requests + 1);
}

TEST(udp_worker_loses_a_silent_peer) {
    // After peerTimeoutMs.
    WorkerPair r;
    r.server.setName("s");
    r.server.advertise();
    r.net.settle();
    std::vector<tesser::PeerLoss> lost;
    r.link.endpoint().onPeerLost([&](const PeerAddress&, const PeerAddress&, tesser::PeerLoss why) { lost.push_back(why); });
    r.net.advance(1000);
    r.net.lose = [](const Net::Datagram&) { return true; };
    r.net.advance(13900);
    CHECK(lost.empty());
    r.net.advance(1200);
    CHECK_EQ(lost.size(), 1u);
}

// What each timer asks of a worker, without nextDelayMs()'s limit.
constexpr uint32_t kNoLimit = 1000000;

TEST(udp_worker_sleeps_until_each_timer) {
    // Nothing at all.
    WorkerPair idle;
    CHECK_EQ(idle.link.nextDelayMs(kNoLimit), kNoLimit);
}

TEST(udp_worker_sleeps_until_advertisements_and_losses) {
    // The next advertisement.
    WorkerPair a;
    a.server.setName("s");
    a.server.advertise();
    a.net.settle();
    CHECK_EQ(a.server.nextDelayMs(kNoLimit), 5000u);
    a.net.advance(1000);
    CHECK_EQ(a.server.nextDelayMs(kNoLimit), 4000u);

    // An advertising peer going silent.
    CHECK_EQ(a.link.nextDelayMs(kNoLimit), 14000u);

    // A loss a link reported, held for its grace.
    a.link.endpoint().linkLost(ip(20));
    a.link.tick();
    CHECK(a.link.endpoint().lossPending(ip(20)));
    tesser::Deadline d(a.net.clock);
    a.link.endpoint().nextTick(d);
    CHECK_EQ(d.delay(kNoLimit), tesser::DatagramEndpoint::kLossGraceMs - 1000);
}

TEST(udp_worker_sleeps_until_a_partial_message_expires) {
    WorkerPair q;
    q.net.lose = [](const Net::Datagram& g) { return g.data.size() > 20 && g.data[3] == 1; };  // fragment 1
    CHECK(q.link.endpoint().broadcast(ip(20), tesser::Op::Set, "/none", "\"" + std::string(2000, 'x') + "\""));
    q.net.settle();
    CHECK_EQ(q.server.nextDelayMs(kNoLimit), 3000u);
}

TEST(udp_worker_sleeps_until_a_retransmission) {
    // Before the call's timeout.
    WorkerPair c;
    c.net.lose = [](const Net::Datagram&) { return true; };
    CHECK(c.link.endpoint().request(ip(20), tesser::Op::Get, "/", std::string_view(), [](Status, JsonVariantConst) {}));
    CHECK_EQ(c.link.nextDelayMs(kNoLimit), 100u);
}

TEST(udp_worker_is_woken_by_what_comes_due) {
    WorkerPair p;
    p.net.settle();
    CHECK(!p.woken());
    // A request from another task: its retransmission and timeout.
    CHECK(p.link.endpoint().request(ip(20), tesser::Op::Get, "/", std::string_view(), [](Status, JsonVariantConst) {}));
    CHECK(p.woken());
    p.net.advance(50);
    p.woken();
    // A broadcast leaves the link nothing to do, but its window closes.
    bool closed = false;
    CHECK(p.link.endpoint().broadcast(
        tesser::udpAddress(192, 168, 1, 255, 8484), tesser::Op::Get, "/",  std::string_view(),
        [&](const PeerAddress& from, Status, JsonVariantConst) { closed = closed || !from.length; }, 40));
    CHECK(p.woken());
    CHECK(p.link.nextDelayMs() <= 40);
    p.net.advance(50);
    CHECK(closed);
    p.woken();
    // A request held for a token's answer goes nowhere yet: its timeout counts.
    p.link.endpoint().setPeerToken(ip(20), "t");
    p.net.lose = [](const Net::Datagram&) { return true; };
    CHECK(p.link.endpoint().request(ip(20), tesser::Op::Get, "/", std::string_view(), [](Status, JsonVariantConst) {}));
    CHECK(p.woken());
    // And another that waits for the same answer, with less time.
    CHECK(p.link.endpoint().request(ip(20), tesser::Op::Get, "/", std::string_view(), [](Status, JsonVariantConst) {},
                                    tesser::Query(), 40));
    CHECK(p.woken());
    CHECK_EQ(p.link.nextDelayMs(), 40u);
    p.net.advance(50);
    p.woken();
    p.net.lose = nullptr;
    // A datagram sent without an acknowledgement: nothing to wait for.
    CHECK(p.link.endpoint().broadcast(PeerAddress(), tesser::Op::Set, "/none", "1"));
    CHECK(!p.woken());
}

TEST(udp_ack_of_unknown_status_is_ignored) {
    // An acknowledgement whose status is none of complete, partial or
    // rejected is ignored: the message stays in flight and goes again.
    Pair p;
    bool once = true;
    p.net.alter = [&](Net::Datagram& d) {
        if (once && d.from == ip(2) && d.to == ip(1) && (d.data[1] & 0x0f) == 1) {  // the server's ack
            once = false;
            d.data[3] = 3;  // a status no node knows
        }
    };
    uint32_t dropped = p.client.stats().dropped;
    Result r;
    p.client.endpoint().request(ip(2), tesser::Op::Set, "/lamp/brightness", "77", capture(r));
    p.net.run();
    CHECK_EQ(r.status, Status::Ok);  // its reply needs no acknowledgement
    p.net.advance(200);  // the ignored ack left the message in flight: it goes again
    CHECK_EQ(p.client.stats().retransmits, 1u);
    CHECK_EQ(p.server.stats().duplicates, 1u);  // and arrives as a repeat
    CHECK_EQ(p.client.stats().dropped, dropped);  // the frame parsed; its status was unknown
    CHECK_EQ(p.dev.lamp.brightness, 77);
}

TEST(udp_restarted_peer_with_messages_in_flight) {
    // A peer that restarts while we still have a message for it in flight:
    // what was going to its previous run is erased with the peer, not failed
    // at its deadline. Another peer's entry, kept in the same sweep, fails
    // when its own deadline comes.
    Pair p;
    bool holdAcks = true;
    p.net.lose = [&](const Net::Datagram& d) {
        return holdAcks && d.from == ip(2) && d.to == ip(1) && (d.data[1] & 0x0f) == 1;  // the server's acks
    };
    Result r9, r;
    p.client.endpoint().request(ip(9), tesser::Op::Get, "/", "", capture(r9));  // in flight, unreachable
    p.net.deliver();
    p.client.endpoint().request(ip(2), tesser::Op::Set, "/lamp/brightness", "77", capture(r));  // in flight, ack held
    p.net.run();
    CHECK_EQ(r.status, Status::Ok);  // its reply needs no acknowledgement
    // The server comes back with a new nonce before the set is acknowledged.
    p.server.stop();
    p.server.start(0x2001);
    holdAcks = false;
    uint32_t failed = p.client.stats().failed;
    p.net.run();  // its query advert reaches the client: the set's entry goes with the peer
    CHECK_EQ(p.client.stats().failed, failed);  // nothing has timed out yet
    p.net.advance(3500);  // the unreachable one fails at its deadline; the set's entry is gone
    CHECK_EQ(p.client.stats().failed - failed, 1u);
    CHECK_EQ(r9.status, Status::Timeout);
    CHECK_EQ(p.dev.lamp.brightness, 77);
    CHECK_EQ(p.call(tesser::Op::Get, "/lamp/on").body, "false");  // the server is reachable again
}

TEST(udp_advert_that_cant_be_parsed_is_dropped) {
    // An advertisement whose payload fails to parse, or lacks a name or a
    // schema, is dropped: the peer stays unannounced.
    Pair p;
    p.server.setName("s");
    bool once = true;
    p.net.alter = [&](Net::Datagram& d) {
        if (once && d.from == ip(2) && (d.data[1] & 0x0f) == 2 && d.data.size() > 20) {  // an advert with a payload
            once = false;
            d.data[20] = 'x';  // the payload is no longer JSON
        }
    };
    p.server.advertise();
    uint32_t dropped = p.client.stats().dropped;
    p.net.run();
    CHECK_EQ(p.client.stats().dropped - dropped, 1u);
    CHECK_EQ(p.call(tesser::Op::Get, "/lamp/on").body, "false");  // the link is otherwise fine
}

TEST(udp_datagram_of_unknown_type_is_dropped) {
    // A datagram whose type is none of data, acknowledgement or
    // advertisement is dropped.
    Pair p;
    p.server.setName("s");
    bool once = true;
    p.net.alter = [&](Net::Datagram& d) {
        if (once && d.from == ip(2) && (d.data[1] & 0x0f) == 2 && d.data.size() > 20) {  // an advert with a payload
            once = false;
            d.data[1] = static_cast<uint8_t>((d.data[1] & 0xf0) | 3);  // a type no node knows
        }
    };
    p.server.advertise();
    uint32_t dropped = p.client.stats().dropped;
    p.net.run();
    CHECK_EQ(p.client.stats().dropped - dropped, 1u);
    CHECK_EQ(p.call(tesser::Op::Get, "/lamp/on").body, "false");  // the link is otherwise fine
}

TEST(udp_deadline_sweep_keeps_other_peers) {
    // When one peer's message hits its deadline, what fails with it are
    // only the messages for that peer: another peer's entry, still within
    // its own deadline, is skipped by the sweep and goes on.
    Pair p;
    bool holdAcks = true;
    p.net.lose = [&](const Net::Datagram& d) {
        return holdAcks && d.from == ip(2) && d.to == ip(1) && (d.data[1] & 0x0f) == 1;  // the server's acks
    };
    Result r9, r;
    p.client.endpoint().request(ip(9), tesser::Op::Get, "/", "", capture(r9));  // in flight, unreachable
    p.net.advance(1000);
    p.client.endpoint().request(ip(2), tesser::Op::Set, "/lamp/brightness", "77", capture(r));  // in flight, ack held
    uint32_t failed = p.client.stats().failed;
    p.net.advance(2000);  // the unreachable one hits its deadline: only it fails
    holdAcks = false;
    uint32_t retransmits = p.client.stats().retransmits;
    p.net.advance(600);  // the set goes again at its next probe, and is acknowledged for real
    CHECK_EQ(r.status, Status::Ok);
    CHECK_EQ(r9.status, Status::Timeout);
    CHECK_EQ(p.client.stats().failed - failed, 1u);  // the sweep took only the unreachable peer's message
    CHECK_EQ(p.client.stats().retransmits - retransmits, 1u);  // the set's entry survived the sweep
    CHECK_EQ(p.dev.lamp.brightness, 77);
}

TEST(udp_setpeer_token_cleared_without_one_presented) {
    // Clearing the token of a peer we never presented one to does nothing:
    // no "auth" goes on the wire, and requests go straight.
    Pair p;
    p.client.endpoint().setPeerToken(ip(2), "");
    Result r = p.call(tesser::Op::Get, "/lamp", "", cases::keys("on,brightness"));
    CHECK_EQ(r.calls, 1);
    CHECK_EQ(r.status, Status::Ok);
    CHECK_EQ(r.body, "{\"on\":false,\"brightness\":128}");
    CHECK_EQ(p.server.endpoint().stats().requests, 1u);  // the get only: no "auth"
    CHECK_EQ(p.client.endpoint().pendingCalls(), 0u);
    CHECK(p.client.endpoint().grantedAccess(ip(2)) == tesser::Access::Public);
}

TEST(udp_setpeer_token_clear_releases_held_calls) {
    // The token's answer is still on its way when the token is cleared:
    // nothing waits for it any more, and what was held goes now.
    Pair p;
    p.client.endpoint().setPeerToken(ip(2), "t");
    Result r;
    CHECK(p.client.endpoint().request(ip(2), tesser::Op::Get, "/lamp", std::string_view(), capture(r),
                                      cases::keys("on,brightness")));
    // The "auth" is answered (its reply is on the air); the get waits for it.
    p.net.deliver();
    p.server.tick();
    CHECK_EQ(p.client.endpoint().pendingCalls(), 2u);  // the in-flight auth and the held get
    // The token is cleared before the answer comes back.
    p.client.endpoint().setPeerToken(ip(2), "");
    p.net.run();
    CHECK_EQ(r.calls, 1);
    CHECK_EQ(r.status, Status::Ok);
    CHECK_EQ(r.body, "{\"on\":false,\"brightness\":128}");
    CHECK_EQ(p.server.endpoint().stats().requests, 2u);  // the auth and the get: no second auth
    CHECK_EQ(p.client.endpoint().pendingCalls(), 0u);
    CHECK(p.client.endpoint().grantedAccess(ip(2)) == tesser::Access::Public);
}

TEST(udp_setpeer_token_changed_while_auth_in_flight) {
    // The token changes while the old one's answer is on its way: that
    // answer doesn't count, the new token is presented first, and only
    // when it has been taken does what was held go.
    Pair p;
    std::vector<std::string> checked;  // non-empty tokens the device checked, in order
    p.dev.api.authenticate([&](std::string_view t) {
        if (!t.empty()) checked.push_back(std::string(t));
        return t == "old" ? tesser::Access::Admin : t == "new" ? tesser::Access::User : tesser::Access::Public;
    });
    std::vector<std::string> answers;  // the client's onAuth(), as "status level"
    p.client.endpoint().onAuth([&](const PeerAddress&, Status s, tesser::Access level) {
        answers.push_back(std::string(tesser::toString(s)) + " " + tesser::toString(level));
    });
    p.client.endpoint().setPeerToken(ip(2), "old");
    Result r;
    CHECK(p.client.endpoint().request(ip(2), tesser::Op::Get, "/lamp", std::string_view(), capture(r),
                                      cases::keys("on,brightness")));
    // The "auth" for the old token is answered (its reply is on the air);
    // the get waits for it.
    p.net.deliver();
    p.server.tick();
    CHECK_EQ(p.client.endpoint().pendingCalls(), 2u);  // the in-flight auth and the held get
    // The token changes before the answer comes back.
    p.client.endpoint().setPeerToken(ip(2), "new");
    p.net.run();
    CHECK_EQ(r.calls, 1);
    CHECK_EQ(r.status, Status::Ok);
    CHECK_EQ(r.body, "{\"on\":false,\"brightness\":128}");
    // The old answer was swallowed by the renewal: one onAuth(), for the
    // new token's level.
    CHECK((answers == std::vector<std::string>{"ok user"}));
    CHECK(p.client.endpoint().grantedAccess(ip(2)) == tesser::Access::User);
    auto itOld = std::find(checked.begin(), checked.end(), "old");
    auto itNew = std::find(checked.begin(), checked.end(), "new");
    CHECK(itOld != checked.end() && itNew != checked.end() && itOld < itNew);  // new presented after old
    CHECK_EQ(p.server.endpoint().stats().requests, 3u);  // the two auths and the get
    CHECK_EQ(p.client.endpoint().pendingCalls(), 0u);
}

TEST(udp_setpeer_token_auth_that_cant_be_sent) {
    // The link can't carry the "auth" (it stopped): its answer is busy at
    // once, and what was held for it goes on waiting for its own timeout.
    Pair p;
    std::vector<std::string> answers;  // the client's onAuth(), as "status level"
    p.client.endpoint().onAuth([&](const PeerAddress&, Status s, tesser::Access level) {
        answers.push_back(std::string(tesser::toString(s)) + " " + tesser::toString(level));
    });
    p.client.endpoint().setPeerToken(ip(2), "t");
    // The link stops; the peer was never heard of it, so nothing is forgotten.
    p.client.stop();
    Result r;
    CHECK(p.client.endpoint().request(ip(2), tesser::Op::Get, "/lamp", std::string_view(), capture(r)));
    // The "auth" wasn't sent: its answer is busy, and the get, released but
    // unsent, waits for its deadline.
    CHECK((answers == std::vector<std::string>{"busy public"}));
    CHECK_EQ(p.client.endpoint().pendingCalls(), 1u);  // the get only: the failed auth left no call
    p.net.advance(3500);  // past the call's 3 s timeout
    CHECK_EQ(r.calls, 1);
    CHECK_EQ(r.status, Status::Timeout);
}

}  // namespace udp_cases
