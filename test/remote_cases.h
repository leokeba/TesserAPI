// Remote nodes: a gateway forwarding to a device over an in-memory link.
#pragma once

#include <atomic>
#include <chrono>
#include <mutex>
#include <string>
#include <thread>

#if defined(__GLIBC__)
#include <malloc.h>  // mallinfo2: what the C++ allocations hold (remote_copy_shrinks)
#endif

#include "core_cases.h"
#include "datagram_cases.h"
#include "subscription_cases.h"
#include "tesser/stream_subscriber.h"

namespace remote_cases {

using datagram_cases::addr;
using tesser::Status;

// A gateway at addr(1) mounting the device at addr(2) as /kitchen; requests
// to the gateway come in through a serial line.
// Declaration order matters: endpoints must outlive the trees holding remote
// nodes that use them.
struct Rig {
    cases::Device device;
    tesser::EventNode& pressed;
    datagram_cases::Net net;
    tesser::DatagramEndpoint deviceEnd;
    tesser::DatagramEndpoint gatewayEnd;
    tesser::Api gateway;
    tesser::RemoteNode& kitchen;
    cases::Lines lines;
    tesser::LineTransport line;
    int local = 1;

    Rig()
        : pressed(device.api.object("button").event("pressed")),
          deviceEnd(&device.api, tesser::TransportKind::NowTP, net.sender(addr(2)), net.clockFn()),
          gatewayEnd(&gateway, tesser::TransportKind::NowTP, net.sender(addr(1)), net.clockFn()),
          kitchen(gateway.remote("kitchen", gatewayEnd, addr(2))),
          line(gateway, [this](const char* d, size_t n) { lines.add(d, n); }) {
        gateway.value("local", local);
        net.nodes = {{addr(1), &gatewayEnd}, {addr(2), &deviceEnd}};
    }

    // The client's and the test's memory is exempt from a heap limit
    // (heap_cases.h); the gateway's and the device's work isn't.
    std::string ask(const std::string& envelope) {
        bool exempt = tesser::testing::heapExempt();
        tesser::testing::setHeapExempt(true);
        lines.out.clear();
        std::string l = envelope + "\n";
        tesser::testing::setHeapExempt(false);
        line.feed(l.data(), l.size());
        net.run();
        tesser::testing::setHeapExempt(true);
        std::string reply = lines.out.size() == 1 ? cases::withoutOwnId(lines.out[0], "body")
                                                  : "<" + std::to_string(lines.out.size()) + " lines>";
        tesser::testing::setHeapExempt(exempt);
        return reply;
    }
};

// A reply that can wait (the remote's snapshot), as transports' can.
struct WaitReply : tesser::Reply {
    std::shared_ptr<std::string> out = std::make_shared<std::string>();
    std::string buf;
    tesser::StringSink sink{buf};
    tesser::Sink& begin(Status) override {
        buf.clear();
        return sink;
    }
    void end() override { *out = buf; }
    tesser::Reply* detach() override {
        auto* r = new WaitReply();
        r->out = out;
        return r;
    }
    void release() override { delete this; }
};

// WaitReply that also records the status the detached copy was answered
// with: for a read the gateway parks (docs/DESIGN.md section 14.1), the
// answer lands on the detached copy, after handle() has returned.
struct ParkedReply : tesser::Reply {
    std::shared_ptr<Status> status = std::make_shared<Status>(Status::Internal);
    std::shared_ptr<std::string> out = std::make_shared<std::string>();
    std::string buf;
    tesser::StringSink sink{buf};
    tesser::Sink& begin(Status s) override {
        *status = s;
        buf.clear();
        return sink;
    }
    void end() override { *out = buf; }
    tesser::Reply* detach() override {
        auto* r = new ParkedReply();
        r->status = status;
        r->out = out;
        return r;
    }
    void release() override { delete this; }
};

// Subscribes `sub` through a reply that can wait, as a client at `level`;
// the body once it came.
inline std::string subscribeWaiting(Rig& r, tesser::Subscriber* sub, const char* path, tesser::Query q = tesser::Query(),
                                    tesser::Access level = tesser::Access::Admin) {
    tesser::Request req;
    req.op = tesser::Op::Subscribe;
    req.path = path;
    req.query = q;
    req.subscriber = sub;
    req.client.access = level;
    req.client.authenticated = level != tesser::Access::Public;
    WaitReply reply;
    std::shared_ptr<std::string> out = reply.out;
    r.gateway.handle(req, reply);
    r.net.run();
    return *out;
}

TEST(remote_forwarding) {
    Rig r;
    CHECK_EQ(r.ask("{\"id\":1,\"op\":\"get\",\"path\":\"/kitchen/lamp\",\"keys\":\"on\"}"),
             "{\"id\":1,\"status\":\"ok\",\"body\":{\"on\":false}}");
    CHECK_EQ(r.ask("{\"id\":2,\"op\":\"set\",\"path\":\"/kitchen/lamp/brightness\",\"body\":9}"),
             "{\"id\":2,\"status\":\"ok\",\"body\":9}");
    CHECK_EQ(r.device.lamp.brightness, 9);
    CHECK_EQ(r.ask("{\"id\":3,\"op\":\"get\",\"path\":\"/kitchen\",\"depth\":1}"),
             "{\"id\":3,\"status\":\"ok\",\"body\":{\"lamp\":{},\"sensors\":{},\"config\":{},\"button\":{}}}");
    // Error paths come back as local paths.
    CHECK_EQ(r.ask("{\"id\":4,\"op\":\"get\",\"path\":\"/kitchen/nope/x\"}"),
             "{\"id\":4,\"status\":\"not_found\",\"body\":{\"error\":\"not_found\",\"path\":\"/kitchen/nope\","
             "\"message\":\"no such node\"}}");
    CHECK_EQ(r.ask("{\"id\":5,\"op\":\"set\",\"path\":\"/kitchen/lamp\",\"body\":{\"brightness\":999}}"),
             "{\"id\":5,\"status\":\"invalid_value\",\"body\":{\"error\":\"invalid_value\","
             "\"path\":\"/kitchen/lamp/brightness\",\"message\":\"out of range\"}}");
    // Without a mirror, a parent read shows null; the schema says what it is.
    CHECK_EQ(r.ask("{\"id\":6,\"op\":\"get\",\"path\":\"/\"}"),
             "{\"id\":6,\"status\":\"ok\",\"body\":{\"kitchen\":null,\"local\":1}}");
    CHECK_EQ(r.ask("{\"id\":7,\"op\":\"get\",\"path\":\"/\",\"view\":\"schema\",\"depth\":1}"),
             "{\"id\":7,\"status\":\"ok\",\"body\":{\"type\":\"object\",\"children\":{\"kitchen\":{\"type\":\"remote\"},"
             "\"local\":{\"type\":\"integer\",\"writable\":true}}}}");
    CHECK_EQ(r.ask("{\"id\":8,\"op\":\"get\",\"path\":\"/kitchen/sensors/serial\",\"view\":\"schema\"}"),
             "{\"id\":8,\"status\":\"ok\",\"body\":{\"type\":\"integer\"}}");
    // Patches can't span the gateway and a remote node.
    CHECK(r.ask("{\"id\":9,\"op\":\"set\",\"path\":\"/\",\"body\":{\"kitchen\":{}}}").find("not_allowed") !=
          std::string::npos);
    // Transports that can't wait get an error instead of a hang.
    CHECK_EQ(cases::get(r.gateway, "/kitchen/lamp").status, Status::NotAllowed);
    CHECK_EQ(r.gateway.pending(), 0);
}

TEST(remote_subpath_and_timeout) {
    Rig r;
    r.gateway.remote("light", r.gatewayEnd, addr(2), "/lamp/");
    r.gateway.remote("ghost", r.gatewayEnd, addr(9)).timeout(500);
    CHECK_EQ(r.ask("{\"id\":1,\"op\":\"get\",\"path\":\"/light/on\"}"), "{\"id\":1,\"status\":\"ok\",\"body\":false}");
    CHECK_EQ(r.ask("{\"id\":2,\"op\":\"get\",\"path\":\"/light/x\"}"),
             "{\"id\":2,\"status\":\"not_found\",\"body\":{\"error\":\"not_found\",\"path\":\"/light/x\","
             "\"message\":\"no such node\"}}");
    CHECK_EQ(r.ask("{\"id\":3,\"op\":\"get\",\"path\":\"/light\"}"),
             "{\"id\":3,\"status\":\"ok\",\"body\":{\"on\":false,\"brightness\":128,\"label\":\"desk\"}}");

    CHECK_EQ(r.ask("{\"id\":4,\"op\":\"get\",\"path\":\"/ghost/a\"}"), "<0 lines>");
    r.net.clock += 600;
    r.gatewayEnd.process();
    CHECK_EQ(r.lines.out.size(), 1u);
    if (!r.lines.out.empty()) {
        CHECK_EQ(r.lines.out[0],
                 "{\"id\":4,\"status\":\"timeout\",\"body\":{\"error\":\"timeout\",\"reason\":\"no_answer\",\"path\":\"/ghost\","
                 "\"message\":\"remote node didn't answer\"}}");
    }
    CHECK_EQ(r.gateway.pending(), 0);
}

TEST(remote_mirror) {
    Rig r;
    r.kitchen.mirror(0, 30000);
    subscription_cases::FakeSubscriber local;
    // Below a remote node, subscriptions are forwarded, which needs a
    // transport that can wait; the mirrored node itself is subscribed locally.
    CHECK_EQ(subscription_cases::subscribe(r.gateway, &local, "/kitchen/lamp").status, Status::NotAllowed);
    r.net.run();  // the gateway's endpoint subscribes to the device
    CHECK(r.kitchen.hasCopy());
    CHECK_EQ(r.device.api.subscriptionCount(), 1u);
    CHECK(r.ask("{\"id\":1,\"op\":\"get\",\"path\":\"/\",\"keys\":\"kitchen\"}")
              .find("\"kitchen\":{\"lamp\":{\"on\":false,\"brightness\":128,") != std::string::npos);
    CHECK_EQ(subscription_cases::subscribe(r.gateway, &local, "/", cases::keys("kitchen")).status, Status::Ok);

    // A change on the device updates the copy and reaches local subscribers.
    cases::set(r.device.api, "/lamp/brightness", "42");
    r.device.api.poll(1000);
    r.net.run();
    CHECK(r.ask("{\"id\":2,\"op\":\"get\",\"path\":\"/\",\"keys\":\"kitchen\"}").find("\"brightness\":42") !=
          std::string::npos);
    r.gateway.poll(1000);
    CHECK(local.last().find("{\"op\":\"change\",\"path\":\"/\",\"body\":{\"kitchen\":{\"lamp\":") == 0);
    CHECK(local.last().find("\"brightness\":42") != std::string::npos);

    // Events on the device come out under the gateway's path.
    r.pressed.emit(7);
    r.net.run();
    CHECK_EQ(local.last(), "{\"op\":\"event\",\"path\":\"/kitchen/button/pressed\",\"body\":7}");

    // Renewal after refreshMs replaces the subscription instead of adding one.
    r.net.clock += 31000;
    r.net.run();
    CHECK_EQ(r.device.api.subscriptionCount(), 1u);
    CHECK_EQ(r.gatewayEnd.stats().timeouts, 0u);
}

TEST(remote_upstream_follows_subscribers) {
    // The upstream subscription asks for what its local subscribers need:
    // their keys and depth together, wider as one needing more joins,
    // narrower again as it leaves.
    Rig r;
    auto spec = [&](const char* path) {
        std::string keys, exclude;
        int depth = 0;
        if (!r.kitchen.upstreamSpec(path, keys, exclude, depth)) return std::string("none");
        return keys + "|" + exclude + "|" + std::to_string(depth);
    };
    subscription_cases::FakeSubscriber a, b, c;
    tesser::Query q = cases::keys("on");
    q.depth = 1;
    CHECK_EQ(subscribeWaiting(r, &a, "/kitchen/lamp", q), "{\"on\":false}");
    CHECK_EQ(spec("/kitchen/lamp"), "on||1");
    CHECK_EQ(subscribeWaiting(r, &b, "/kitchen/lamp", cases::keys("brightness,on")), "{\"on\":false,\"brightness\":128}");
    CHECK_EQ(spec("/kitchen/lamp"), "brightness,on||-1");
    tesser::Query all;
    all.exclude = "label";
    CHECK_EQ(subscribeWaiting(r, &c, "/kitchen/lamp", all), "{\"on\":false,\"brightness\":128}");
    CHECK_EQ(spec("/kitchen/lamp"), "|label|-1");  // every key but label: b's and a's are in it
    CHECK_EQ(r.device.api.subscriptionCount(), 1u);
    // Changes still reach each through its own filter.
    cases::set(r.device.api, "/lamp/brightness", "50");
    r.device.api.poll(1000);
    r.net.run();
    CHECK_EQ(a.messages.size(), 0u);
    CHECK_EQ(b.last(), "{\"op\":\"change\",\"path\":\"/kitchen/lamp\",\"body\":{\"brightness\":50}}");
    CHECK_EQ(c.last(), b.last());
    // The wide ones leave: narrower again, and nobody is told anything.
    size_t before = a.messages.size();
    r.gateway.dropSubscriber(&c);
    r.net.run();
    CHECK_EQ(spec("/kitchen/lamp"), "brightness,on||-1");
    r.gateway.dropSubscriber(&b);
    r.net.run();
    CHECK_EQ(spec("/kitchen/lamp"), "on||1");
    CHECK_EQ(a.messages.size(), before);
    CHECK_EQ(r.device.api.subscriptionCount(), 1u);
    cases::set(r.device.api, "/lamp/on", "true");
    r.device.api.poll(2000);
    r.net.run();
    CHECK_EQ(a.last(), "{\"op\":\"change\",\"path\":\"/kitchen/lamp\",\"body\":{\"on\":true}}");
    r.gateway.dropSubscriber(&a);
    r.net.run();
    CHECK_EQ(spec("/kitchen/lamp"), "none");
    CHECK_EQ(r.device.api.subscriptionCount(), 0u);
}

// A wide subscriber leaves, and before the narrower upstream subscription is
// answered another wide one joins (a page reloaded beside a narrower client):
// answered from the copy still held, it never heard of what the narrower
// subscription left out.
TEST(remote_upstream_widened_while_narrowing) {
    Rig r;
    subscription_cases::FakeSubscriber narrow, page, reloaded;
    subscribeWaiting(r, &narrow, "/kitchen/lamp", cases::keys("on"));
    subscribeWaiting(r, &page, "/kitchen/lamp");
    r.gateway.dropSubscriber(&page);  // the narrower request is on its way
    CHECK_EQ(subscribeWaiting(r, &reloaded, "/kitchen/lamp"), "{\"on\":false,\"brightness\":128,\"label\":\"desk\"}");
    cases::set(r.device.api, "/lamp/brightness", "50");
    r.device.api.poll(1000);
    r.net.run();
    CHECK_EQ(reloaded.last(), "{\"op\":\"change\",\"path\":\"/kitchen/lamp\",\"body\":{\"brightness\":50}}");
    CHECK_EQ(narrow.messages.size(), 0u);
    CHECK_EQ(r.gateway.pending(), 0);
    CHECK_EQ(r.device.api.subscriptionCount(), 1u);
}

// A renewal first ends the subscription it replaces. When the link then
// refuses the new one, or the device does, nothing is subscribed: it is tried
// again within 2 s (docs/DESIGN.md section 14), not after refreshMs with the
// copy stale meanwhile.
TEST(remote_renewal_refused_retries_soon) {
    Rig r;
    subscription_cases::FakeSubscriber a, wide;
    subscribeWaiting(r, &a, "/kitchen/lamp", cases::keys("on"));
    auto changed = [&](const char* value) {
        cases::set(r.device.api, "/lamp/on", value);
        r.device.api.poll(r.net.clock);
        r.net.run();
        return a.last();
    };
    auto check = [&] {
        r.net.run();
        CHECK_EQ(r.device.api.subscriptionCount(), 0u);
        r.net.room = -1;
        r.net.clock += 2100;
        r.net.run();
        CHECK_EQ(r.device.api.subscriptionCount(), 1u);
    };
    // The regular renewal.
    r.net.clock += 30100;
    r.net.room = 1;  // the unsubscribe, and no more
    check();
    CHECK_EQ(changed("true"), "{\"op\":\"change\",\"path\":\"/kitchen/lamp\",\"body\":{\"on\":true}}");
    // One narrower, as a wide subscriber leaves.
    subscribeWaiting(r, &wide, "/kitchen/lamp");
    r.net.room = 1;
    r.gateway.dropSubscriber(&wide);
    check();
    CHECK_EQ(changed("false"), "{\"op\":\"change\",\"path\":\"/kitchen/lamp\",\"body\":{\"on\":false}}");
}

TEST(remote_mirror_renewal_refused_retries_soon) {
    Rig r;
    r.kitchen.mirror(0, 30000);
    r.net.run();
    CHECK(r.kitchen.hasCopy());
    auto brightness = [&](const char* value) {
        cases::set(r.device.api, "/lamp/brightness", value);
        r.net.clock += 2100;
        r.net.run();
        r.device.api.poll(r.net.clock);
        r.net.run();
        return r.ask("{\"id\":1,\"op\":\"get\",\"path\":\"/\",\"keys\":\"kitchen\"}").find(
                   std::string("\"brightness\":") + value + ",") != std::string::npos;
    };
    // The link takes the unsubscribe and refuses the subscribe.
    r.net.clock += 30100;
    r.net.room = 1;
    r.net.run();
    r.net.room = -1;
    CHECK_EQ(r.device.api.subscriptionCount(), 0u);
    CHECK(r.kitchen.hasCopy());  // the last one known, meanwhile
    CHECK(brightness("41"));
    // The device refuses it: its subscriptions are all taken.
    subscription_cases::FakeSubscriber others;
    r.net.clock += 30100;
    CHECK_EQ(subscription_cases::subscribe(r.device.api, &others, "/config").status, Status::Ok);
    r.device.api.config().maxSubscriptions = 1;
    r.net.run();
    r.device.api.dropSubscriber(&others);
    CHECK(brightness("42"));
    // Changes were lost on the device's side: the copy goes, and the next
    // change, all there is of one then, doesn't pass for the whole state.
    for (const char* frame : {"{\"op\":\"change\",\"path\":\"/\",\"as\":\"public\",\"body\":{},\"overflow\":true}",
                              "{\"op\":\"change\",\"path\":\"/\",\"as\":\"public\",\"body\":{\"lamp\":{\"on\":false}}}"}) {
        r.gatewayEnd.receive(addr(2), frame, strlen(frame), true);
    }
    r.gatewayEnd.process();
    CHECK(r.ask("{\"id\":2,\"op\":\"get\",\"path\":\"/\",\"keys\":\"kitchen\"}").find("label") == std::string::npos);
    r.net.clock += 2100;
    r.net.run();
    CHECK(r.ask("{\"id\":2,\"op\":\"get\",\"path\":\"/\",\"keys\":\"kitchen\"}").find("\"label\":\"desk\"") !=
          std::string::npos);
}

// A forwarded subscription's copy gives back its unused slot pool:
// JsonVariant::set() grows the document's pool to the whole state and never
// shrinks it (a pool is ARDUINOJSON_POOL_CAPACITY slots: 4096 B on the
// 64-bit host, 1024 B on ESP32), so a lamp's three values keep the pool of
// a much larger state (DESIGN 15: the copies are held with their
// notifications). Measured here with the subscription and its reply: 7600 B
// before the shrink, 3600 B after -- the 4000 B the pool gave back. The
// subscription then holds less than the pool it used to keep: under 4096 B.
//
// mallinfo2() reads glibc's arena, and the pool is malloc()ed (the copies
// take jsonAllocator(Pool::Large), malloc on the host): the numbers only
// carry weight where glibc allocates. Under ASan (-DTESSER_SANITIZE=ON, the
// default) the allocator is ASan's own and the arena stays empty, so the
// check passes holding nothing and cannot fail there; run it with
// -DTESSER_SANITIZE=OFF to see it.
TEST(remote_copy_shrinks) {
    // Warm the arena first, with a throwaway subscription that is destroyed
    // before the baseline: on a cold arena (the case run alone at -O2) the
    // first subscription also pays first-time overhead, measuring 4160 B
    // over the 4096 B threshold, while the shrunk copy itself holds 3600 B
    // (as above). With the baseline taken after the warmup, the delta
    // measures the shrunk copy only.
    {
        Rig warm;
        subscription_cases::FakeSubscriber warmSub;
        CHECK_EQ(subscribeWaiting(warm, &warmSub, "/kitchen/lamp"),
                 "{\"on\":false,\"brightness\":128,\"label\":\"desk\"}");
    }
    Rig r;
    subscription_cases::FakeSubscriber sub;
#if defined(__GLIBC__)
    size_t before = mallinfo2().uordblks;
#endif
    CHECK_EQ(subscribeWaiting(r, &sub, "/kitchen/lamp"), "{\"on\":false,\"brightness\":128,\"label\":\"desk\"}");
#if defined(__GLIBC__)
    // The copy's pool, the subscription and the reply together.
    size_t held = mallinfo2().uordblks - before;
    CHECK(held < 4096);
#endif
}

// A mirrored copy gives back its unused slot pool too, where the forwarded
// copy does above: 8d6a22e shrank it after copy_.set() in
// UpstreamCache::notified() (src/tesser/remote_upstream.cpp:516). The
// mirror's copy usually arrives whole with its snapshot -- parsed straight
// from the reply's text, holding no pool -- and a change then merges into
// it; the set() path runs when the snapshot is refused because the heap has
// no room for 3 * the state's text, and the change's own smaller
// reservation (2 * the patch) still fits: as on a target whose heap is
// tight. The byte budget is limited to 400 here for that: the snapshot's
// 717 B reservation (3 * the device's 239 B state) is refused and the copy
// stays empty; the change to /lamp/on then fills it with set(), and the
// mallinfo2().uordblks delta around that notification measures the copy and
// what the notification keeps: 256 B with the shrink, 4288 B without it,
// the pool held whole. The copy then holds less than the pool it used to
// keep: under 4096 B.
//
// As above, the numbers only carry weight where glibc allocates: under the
// default ASan build the check passes holding nothing; run with
// -DTESSER_SANITIZE=OFF to see it fail with the shrink removed.
TEST(remote_mirror_copy_shrinks) {
    Rig r;
    tesser::ByteBudget& budget = tesser::memoryBudget();
    size_t oldLimit = budget.limit();
    budget.setLimit(400);
    r.kitchen.mirror(0, 30000);
    r.net.run();
    CHECK(!r.kitchen.hasCopy());
    cases::set(r.device.api, "/lamp/on", "true");
#if defined(__GLIBC__)
    size_t before = mallinfo2().uordblks;
#endif
    r.device.api.poll(1000);
    r.net.run();
    CHECK(r.kitchen.hasCopy());
    budget.setLimit(oldLimit);
#if defined(__GLIBC__)
    // The copy's pool and what the notification keeps.
    size_t held = mallinfo2().uordblks - before;
    CHECK(held < 4096);
#endif
}

// The mirror measurement above, after the forwarded-copy scenario in the
// same process: the suite-order context in which it was reported failing
// at -O2 without sanitizers (held >= 4096). Bisected on this base
// (gcc 12.2.0, RelWithDebInfo, -DTESSER_SANITIZE=OFF): it passes alone
// (held 192 B) and in the full suite (held 96 B, 578/578), and after a
// preceding forwarded copy too, so no preceding case inflates the delta --
// the shrink in notified() is what holds it under 4096 B (4288 B without
// it, as above). The forwarded copy run first is not itself asserted: alone
// it measures 4160 B, the shrunk pool plus overhead, which is why its own
// check only passes in suite context; here it only dirties the arena the
// way a preceding suite case does.
TEST(remote_mirror_copy_shrinks_after_a_copy) {
    {
        Rig first;
        subscription_cases::FakeSubscriber sub;
        CHECK_EQ(subscribeWaiting(first, &sub, "/kitchen/lamp"),
                 "{\"on\":false,\"brightness\":128,\"label\":\"desk\"}");
    }
    Rig r;
    tesser::ByteBudget& budget = tesser::memoryBudget();
    size_t oldLimit = budget.limit();
    budget.setLimit(400);
    r.kitchen.mirror(0, 30000);
    r.net.run();
    CHECK(!r.kitchen.hasCopy());
    cases::set(r.device.api, "/lamp/on", "true");
#if defined(__GLIBC__)
    size_t before = mallinfo2().uordblks;
#endif
    r.device.api.poll(1000);
    r.net.run();
    CHECK(r.kitchen.hasCopy());
    budget.setLimit(oldLimit);
#if defined(__GLIBC__)
    // The copy's pool and what the notification keeps.
    size_t held = mallinfo2().uordblks - before;
    CHECK(held < 4096);
#endif
}

// A subscriber that records which entry point each notification came through:
// notify() (a copy) or notifyOwned() (the message handed over, request.h;
// DESIGN 15). A transport that queues it takes the hand-over.
struct EntrySubscriber : tesser::Subscriber {
    std::vector<std::string> messages;
    int viaNotify = 0, viaOwned = 0;
    bool notify(const std::string& m, tesser::Delivery) override {
        viaNotify++;
        tesser::testing::HeapExempt client;  // the subscriber's own (heap_cases.h)
        messages.push_back(m);
        return true;
    }
    bool notifyOwned(std::string&& m, tesser::Delivery) override {
        viaOwned++;
        tesser::testing::HeapExempt client;
        messages.push_back(std::move(m));
        return true;
    }
    std::string last() const { return messages.empty() ? "" : messages.back(); }
};

TEST(remote_relayed_change_hands_over) {
    // A relayed change is built for its one subscriber and goes to that one:
    // the gateway hands the message over (Subscriber::notifyOwned()), as the
    // API's own change notifications do (subscription.cpp), rather than pass
    // it by const reference for the subscriber to copy before its bytes are
    // reserved (DESIGN 15).
    Rig r;
    EntrySubscriber client;
    CHECK_EQ(subscribeWaiting(r, &client, "/kitchen/lamp"),
             "{\"on\":false,\"brightness\":128,\"label\":\"desk\"}");
    cases::set(r.device.api, "/lamp/on", "true");
    r.device.api.poll(1000);
    r.net.run();
    CHECK_EQ(client.messages.size(), 1u);
    CHECK_EQ(client.last(), "{\"op\":\"change\",\"path\":\"/kitchen/lamp\",\"body\":{\"on\":true}}");
    CHECK_EQ(client.viaOwned, 1);
    CHECK_EQ(client.viaNotify, 0);
}

// A second way to the device (UDP, preferred), for a route changing under a
// forwarded subscription or a mirror.
struct TwoRoutes : Rig {
    tesser::DatagramEndpoint deviceUdp{&device.api, tesser::TransportKind::Udp, net.sender(addr(4)), net.clockFn()};
    tesser::DatagramEndpoint gatewayUdp{&gateway, tesser::TransportKind::Udp, net.sender(addr(3)), net.clockFn()};
    TwoRoutes() {
        deviceUdp.trust([](const tesser::PeerAddress&) { return true; });
        net.nodes.push_back({addr(3), &gatewayUdp});
        net.nodes.push_back({addr(4), &deviceUdp});
        kitchen.routeOrder({tesser::TransportKind::Udp, tesser::TransportKind::NowTP});
        kitchen.addRoute(gatewayUdp, addr(4));
    }
};

TEST(remote_upstream_rerouted) {
    // A subscription below a remote node survives the route changing under it:
    // the upstream is renewed on the new route at once, and notifications are
    // taken from the route in use only (docs/DESIGN.md section 14.3).
    TwoRoutes r;
    CHECK(r.kitchen.endpoint() == &r.gatewayUdp);  // UDP preferred
    subscription_cases::FakeSubscriber client;
    CHECK_EQ(subscribeWaiting(r, &client, "/kitchen/lamp"), "{\"on\":false,\"brightness\":128,\"label\":\"desk\"}");
    CHECK_EQ(r.device.api.subscriptionCount(), 1u);

    // The route in use goes offline — nothing flows it — and the upstream
    // re-subscribes on NowTP.
    r.kitchen.setRouteOnline(&r.gatewayUdp, addr(4), false, r.net.clock);
    r.net.setLinkDown(addr(3), addr(4), true);
    CHECK(r.kitchen.endpoint() == &r.gatewayEnd);
    r.net.run();
    // The lost route's subscription ends on its own (the device drops it when
    // it loses the peer): until then it is there too, though nothing flows it.
    CHECK_EQ(r.device.api.subscriptionCount(), 2u);

    // A change on the device still reaches the client, through NowTP, once:
    // the copy that would go by UDP is lost in transit, not relayed twice.
    cases::set(r.device.api, "/lamp/on", "true");
    r.device.api.poll(1000);
    r.net.run();
    CHECK_EQ(client.messages.size(), 1u);
    CHECK_EQ(client.last(), "{\"op\":\"change\",\"path\":\"/kitchen/lamp\",\"body\":{\"on\":true}}");

    // The first route comes back: the preferred one is in use again, and the
    // other's subscription is dropped. One change per change, no duplicates.
    r.kitchen.setRouteOnline(&r.gatewayUdp, addr(4), true, r.net.clock);
    r.net.setLinkDown(addr(3), addr(4), false);
    r.net.run();
    CHECK(r.kitchen.endpoint() == &r.gatewayUdp);
    CHECK_EQ(r.device.api.subscriptionCount(), 1u);
    cases::set(r.device.api, "/lamp/brightness", "50");
    r.device.api.poll(2000);
    r.net.run();
    CHECK_EQ(client.messages.size(), 2u);
    CHECK_EQ(client.last(), "{\"op\":\"change\",\"path\":\"/kitchen/lamp\",\"body\":{\"brightness\":50}}");
}

TEST(remote_change_mid_failback_relayed_once) {
    // A change made mid-failback is relayed once (docs/DESIGN.md section
    // 14.3, "Subscriptions follow"): the preferred route comes back while the
    // device still holds its old subscription (rerouted()'s Unsubscribe on the
    // other route not applied yet, or the peer loss not out), so one change on
    // the device notifies on both routes. The gateway takes notifications from
    // the route in use only — but a frame that re-onlines the preferred route
    // is markOnline'd (datagram.cpp) before its own notification is checked
    // (RemoteNode::handleNotification, remote.cpp), so the route-in-use test
    // can accept both frames and relay the change twice.
    //
    // The existing rerouted tests quiesce (net.run()) before changing again,
    // so they don't hit this window: this one schedules the change while both
    // routes still carry the device's subscription and the gateway is still
    // switching back to UDP.
    TwoRoutes r;
    subscription_cases::FakeSubscriber client;
    CHECK_EQ(subscribeWaiting(r, &client, "/kitchen/lamp"), "{\"on\":false,\"brightness\":128,\"label\":\"desk\"}");
    // Fail over to NowTP: the UDP route goes down, nothing flows it, and the
    // device's subscription on it is still there.
    r.kitchen.setRouteOnline(&r.gatewayUdp, addr(4), false, r.net.clock);
    r.net.setLinkDown(addr(3), addr(4), true);
    r.net.run();
    CHECK(r.kitchen.endpoint() == &r.gatewayEnd);
    CHECK_EQ(r.device.api.subscriptionCount(), 2u);
    // Failback: the link comes back, but the gateway's UDP route stays
    // offline until a frame from the device re-onlines it (setRouteOnline
    // from Mounter::markOnline, as in production, where the preferred route
    // comes back when it is heard again). The device still holds both
    // subscriptions; the gateway has not observed any switch yet.
    r.net.setLinkDown(addr(3), addr(4), false);

    // The change made mid-failback: the device notifies on both routes, and
    // the gateway takes both -- the NowTP one while NowTP is the route in
    // use, then the UDP frame's markOnline re-onlines the preferred route
    // before its own handleNotification is checked (datagram.cpp precedes
    // remote.cpp), so the route-in-use test passes for it too.
    cases::set(r.device.api, "/lamp/on", "true");
    r.device.api.poll(1000);
    r.net.run();

    // One change, one relay (docs/DESIGN.md section 14.3), and the switch
    // settles: the device is left with the one subscription on the route in
    // use, which carries the next change.
    CHECK_EQ(client.messages.size(), 1u);
    CHECK_EQ(client.last(), "{\"op\":\"change\",\"path\":\"/kitchen/lamp\",\"body\":{\"on\":true}}");
    CHECK(r.kitchen.endpoint() == &r.gatewayUdp);
    CHECK_EQ(r.device.api.subscriptionCount(), 1u);
    cases::set(r.device.api, "/lamp/brightness", "50");
    r.device.api.poll(2000);
    r.net.run();
    CHECK_EQ(client.messages.size(), 2u);
    CHECK_EQ(client.last(), "{\"op\":\"change\",\"path\":\"/kitchen/lamp\",\"body\":{\"brightness\":50}}");
}

TEST(remote_change_mid_failback_udp_lost) {
    // A change made mid-failback whose UDP copy is lost on air
    // (docs/DESIGN.md section 14.3, "Subscriptions follow"), copied from
    // remote_change_mid_failback_relayed_once above: fail over to NowTP,
    // then fail back to the preferred UDP route
    // while the device still holds its old NowTP subscription and the
    // renewed UDP subscription is still on its way. A change in that
    // window is notified on both routes; the FakeNet drops the UDP copy,
    // and the NowTP copy is declined once the route in use has moved to
    // UDP, so the client should still hear the change once via the old
    // route (docs/DESIGN.md section 14.3, "Subscriptions follow").
    TwoRoutes r;
    subscription_cases::FakeSubscriber client;
    CHECK_EQ(subscribeWaiting(r, &client, "/kitchen/lamp"), "{\"on\":false,\"brightness\":128,\"label\":\"desk\"}");
    // Fail over to NowTP: the UDP route goes down, nothing flows it, and the
    // device's subscription on it is still there.
    r.kitchen.setRouteOnline(&r.gatewayUdp, addr(4), false, r.net.clock);
    r.net.setLinkDown(addr(3), addr(4), true);
    r.net.run();
    CHECK(r.kitchen.endpoint() == &r.gatewayEnd);
    CHECK_EQ(r.device.api.subscriptionCount(), 2u);
    // Fail back: the preferred route is back in use. The FakeNet keeps the
    // link down during this window (the link is lossy), so the gateway's
    // renewal on UDP, and the UDP copy of the change below, never reach the
    // device. setRouteOnline + process() switches the route in use and
    // renews on UDP without any frame flowing the link.
    r.kitchen.setRouteOnline(&r.gatewayUdp, addr(4), true, r.net.clock);
    r.gatewayUdp.process();
    CHECK(r.kitchen.endpoint() == &r.gatewayUdp);
    CHECK_EQ(r.device.api.subscriptionCount(), 2u);
    // The change made mid-failback: the device notifies on both routes while
    // it still holds both subscriptions, and the FakeNet loses the UDP copy.
    cases::set(r.device.api, "/lamp/on", "true");
    r.device.api.poll(1000);
    r.net.run();
    // One change, one relay (docs/DESIGN.md section 14.3): the NowTP copy is
    // the one that lands, even though the route in use has moved to UDP.
    CHECK_EQ(client.messages.size(), 1u);
    if (!client.messages.empty())
        CHECK_EQ(client.last(), "{\"op\":\"change\",\"path\":\"/kitchen/lamp\",\"body\":{\"on\":true}}");
    // The link comes back and the renewal's retry lands: the switch settles
    // with one subscription on the route in use, and the change isn't relayed
    // again when the renewed copy arrives.
    r.net.setLinkDown(addr(3), addr(4), false);
    r.net.clock += 3100;
    r.net.run();
    r.net.run();  // the retry was queued by the timeout's tick; deliver it
    CHECK_EQ(client.messages.size(), 1u);
    CHECK_EQ(r.device.api.subscriptionCount(), 1u);
    cases::set(r.device.api, "/lamp/brightness", "50");
    r.device.api.poll(2000);
    r.net.run();
    CHECK_EQ(client.messages.size(), 2u);
    if (!client.messages.empty())
        CHECK_EQ(client.last(), "{\"op\":\"change\",\"path\":\"/kitchen/lamp\",\"body\":{\"brightness\":50}}");
}

TEST(remote_mirror_change_mid_failback_udp_lost) {
    // A change made mid-failback whose UDP copy is lost on air, on a
    // mirrored node with no forwarded subscriber (docs/DESIGN.md section
    // 14.3, "Subscriptions follow"), copied from
    // remote_change_mid_failback_udp_lost above: mirror the peer, fail over
    // to NowTP, then fail back to the preferred UDP route while the device
    // still holds its old NowTP mirror subscription and the renewed UDP
    // subscription is still on its way. The FakeNet keeps the UDP link
    // down during the window, so the renewal on UDP, and the UDP copy of
    // the change below, never reach the device. The change is notified on
    // both routes; the held old-route mirror subscription should still
    // carry the NowTP copy into the mirror's copy, even though no
    // forwarded subscription lives on the old route.
    TwoRoutes r;
    r.kitchen.mirror(0, 30000);
    r.net.run();
    CHECK(r.kitchen.hasCopy());
    CHECK_EQ(r.device.api.subscriptionCount(), 1u);
    // Fail over to NowTP: the UDP route goes down, nothing flows it, and
    // the device's mirror subscription on it is still there.
    r.kitchen.setRouteOnline(&r.gatewayUdp, addr(4), false, r.net.clock);
    r.net.setLinkDown(addr(3), addr(4), true);
    r.net.run();
    CHECK(r.kitchen.endpoint() == &r.gatewayEnd);
    CHECK_EQ(r.device.api.subscriptionCount(), 2u);
    // Fail back: the preferred route is back in use. The FakeNet keeps the
    // link down during this window (the link is lossy), so the gateway's
    // renewal on UDP, and the UDP copy of the change below, never reach
    // the device. setRouteOnline + process() switches the route in use
    // and renews on UDP without any frame flowing the link.
    r.kitchen.setRouteOnline(&r.gatewayUdp, addr(4), true, r.net.clock);
    r.gatewayUdp.process();
    CHECK(r.kitchen.endpoint() == &r.gatewayUdp);
    CHECK_EQ(r.device.api.subscriptionCount(), 2u);
    // The change made mid-failback: the device notifies on both routes
    // while it still holds both mirror subscriptions, and the FakeNet
    // loses the UDP copy.
    cases::set(r.device.api, "/lamp/on", "true");
    r.device.api.poll(1000);
    r.net.run();
    // The mirror's copy must have the change ("on":true), even though the
    // only copy that could arrive came on the held old route.
    CHECK(cases::get(r.gateway, "/", cases::keys("kitchen")).body.find("\"on\":true") != std::string::npos);
    // The link comes back and the renewal's retry lands: the switch settles
    // with one mirror subscription on the route in use, and the next change
    // updates the copy.
    r.net.setLinkDown(addr(3), addr(4), false);
    r.net.clock += 3100;
    r.net.run();
    r.net.run();  // the retry was queued by the timeout's tick; deliver it
    CHECK_EQ(r.device.api.subscriptionCount(), 1u);
    cases::set(r.device.api, "/lamp/brightness", "50");
    r.device.api.poll(2000);
    r.net.run();
    CHECK(cases::get(r.gateway, "/", cases::keys("kitchen")).body.find("\"brightness\":50") !=
          std::string::npos);
}

TEST(remote_failback_renewal_never_answers_drops_old) {
    // The held old-route subscription is bounded (docs/DESIGN.md section
    // 14.3, "Subscriptions follow"): the renewal on the new route never
    // answers (the FakeNet link stays down), so after the node's timeout
    // or one renewal retry, whichever is shorter, the gateway must drop
    // the old route's subscription anyway and stop accepting its
    // notifications, with the device's subscriptionCount() back to 1.
    // The fixture's effective call timeout is the endpoint default
    // (3000 ms; the node sets none) and a stale renewal retries every
    // 2000 ms, so the bound here is the 2000 ms retry.
    TwoRoutes r;
    subscription_cases::FakeSubscriber client;
    CHECK_EQ(subscribeWaiting(r, &client, "/kitchen/lamp"), "{\"on\":false,\"brightness\":128,\"label\":\"desk\"}");
    // Fail over to NowTP: the UDP route goes down, nothing flows it, and the
    // device's subscription on it is still there.
    r.kitchen.setRouteOnline(&r.gatewayUdp, addr(4), false, r.net.clock);
    r.net.setLinkDown(addr(3), addr(4), true);
    r.net.run();
    CHECK(r.kitchen.endpoint() == &r.gatewayEnd);
    CHECK_EQ(r.device.api.subscriptionCount(), 2u);
    // Fail back: the preferred route is back in use. The FakeNet keeps the
    // link down during this window (the link is lossy), so the gateway's
    // renewal on UDP, and the UDP copy of the change below, never reach the
    // device. setRouteOnline + process() switches the route in use and
    // renews on UDP without any frame flowing the link.
    r.kitchen.setRouteOnline(&r.gatewayUdp, addr(4), true, r.net.clock);
    r.gatewayUdp.process();
    CHECK(r.kitchen.endpoint() == &r.gatewayUdp);
    CHECK_EQ(r.device.api.subscriptionCount(), 2u);
    // Within the bound the hold is still live: the renewal is still in
    // flight (its call times out at 3000 ms), and the device still holds
    // both subscriptions.
    r.net.clock += 1000;
    r.net.run();
    CHECK_EQ(r.device.api.subscriptionCount(), 2u);
    // The change made mid-failback: the device notifies on both routes while
    // it still holds both subscriptions, and the FakeNet loses the UDP copy.
    cases::set(r.device.api, "/lamp/on", "true");
    r.device.api.poll(1000);
    r.net.run();
    // One change, one relay (docs/DESIGN.md section 14.3): the NowTP copy is
    // the one that lands, even though the route in use has moved to UDP.
    CHECK_EQ(client.messages.size(), 1u);
    if (!client.messages.empty())
        CHECK_EQ(client.last(), "{\"op\":\"change\",\"path\":\"/kitchen/lamp\",\"body\":{\"on\":true}}");
    // Past the bound (2500 ms since the failback, before the renewal's own
    // 3000 ms call timeout) the renewal still hasn't answered, so the old
    // NowTP subscription is dropped anyway: the device is left with one
    // subscription, and its notifications are no longer accepted.
    r.net.clock += 1500;
    r.net.run();
    r.net.run();  // the expiry was queued by the tick; deliver it
    CHECK_EQ(r.device.api.subscriptionCount(), 1u);
    cases::set(r.device.api, "/lamp/brightness", "50");
    r.device.api.poll(2000);
    r.net.run();
    CHECK_EQ(client.messages.size(), 1u);
    // The link comes back and a renewal retry lands: the switch settles
    // with one subscription on the route in use. The brightness change the
    // dropped route missed is recovered once, as the renewal's whole
    // state (answered()'s resync, not a second relay of the change).
    r.net.setLinkDown(addr(3), addr(4), false);
    r.net.clock += 3100;
    r.net.run();
    r.net.run();  // the retry was queued by the timeout's tick; deliver it
    CHECK_EQ(client.messages.size(), 2u);
    if (!client.messages.empty())
        CHECK_EQ(client.last(), "{\"op\":\"change\",\"path\":\"/kitchen/lamp\",\"body\":{\"on\":true,\"brightness\":50,\"label\":\"desk\"}}");
    CHECK_EQ(r.device.api.subscriptionCount(), 1u);
    cases::set(r.device.api, "/lamp/brightness", "42");
    r.device.api.poll(3000);
    r.net.run();
    CHECK_EQ(client.messages.size(), 3u);
    if (!client.messages.empty())
        CHECK_EQ(client.last(), "{\"op\":\"change\",\"path\":\"/kitchen/lamp\",\"body\":{\"brightness\":42}}");
}

TEST(remote_repeated_switch_during_renewal) {
    // STUB (phase 3): a second switch while the first renewal is in flight
    // must not forget the first old route (docs/DESIGN.md section 14.3,
    // "Subscriptions follow"). Fail over, fail back (renewal in flight on
    // UDP, link down), then switch back to NowTP before that renewal
    // answers; the NowTP renewal answers, and the device must be left
    // with one subscription, carrying the next change once.
    TwoRoutes r;
    subscription_cases::FakeSubscriber client;
    CHECK_EQ(subscribeWaiting(r, &client, "/kitchen/lamp"), "{\"on\":false,\"brightness\":128,\"label\":\"desk\"}");
    // Fail over to NowTP: the UDP route goes down, nothing flows it, and the
    // device's subscription on it is still there.
    r.kitchen.setRouteOnline(&r.gatewayUdp, addr(4), false, r.net.clock);
    r.net.setLinkDown(addr(3), addr(4), true);
    r.net.run();
    CHECK(r.kitchen.endpoint() == &r.gatewayEnd);
    CHECK_EQ(r.device.api.subscriptionCount(), 2u);
    // Fail back: the preferred route is back in use, the old NowTP
    // subscription is held, and the renewal on UDP is in flight (the link
    // stays down, so it never answers).
    r.kitchen.setRouteOnline(&r.gatewayUdp, addr(4), true, r.net.clock);
    r.gatewayUdp.process();
    CHECK(r.kitchen.endpoint() == &r.gatewayUdp);
    CHECK_EQ(r.device.api.subscriptionCount(), 2u);
    // Second switch while the first renewal is in flight: back to NowTP.
    // The renewal on NowTP can only go once the first renewal's call times
    // out (a renewal in flight blocks the next). The first old route (UDP,
    // held from the failback) must still be dropped when the link returns
    // and the retry goes, leaving one subscription.
    r.kitchen.setRouteOnline(&r.gatewayUdp, addr(4), false, r.net.clock);
    r.gatewayEnd.process();
    CHECK(r.kitchen.endpoint() == &r.gatewayEnd);
    r.net.setLinkDown(addr(3), addr(4), false);
    r.net.clock += 3100;
    r.net.run();
    r.net.run();  // the retry was queued by the timeout's tick; deliver it
    CHECK_EQ(r.device.api.subscriptionCount(), 1u);
    cases::set(r.device.api, "/lamp/on", "true");
    r.device.api.poll(1000);
    r.net.run();
    CHECK_EQ(client.messages.size(), 1u);
    if (!client.messages.empty())
        CHECK_EQ(client.last(), "{\"op\":\"change\",\"path\":\"/kitchen/lamp\",\"body\":{\"on\":true}}");
    cases::set(r.device.api, "/lamp/brightness", "50");
    r.device.api.poll(2000);
    r.net.run();
    CHECK_EQ(client.messages.size(), 2u);
    if (!client.messages.empty())
        CHECK_EQ(client.last(), "{\"op\":\"change\",\"path\":\"/kitchen/lamp\",\"body\":{\"brightness\":50}}");
}

TEST(remote_mirror_mid_failback_once) {
    // A change made mid-failback on a mirrored node notifies a subscriber on
    // the mirror once (docs/DESIGN.md section 14.3, "Subscriptions follow"):
    // the same window as remote_change_mid_failback_relayed_once, with
    // r.kitchen.mirror(0, 30000) and a local subscriber on the mirrored copy.
    // The device holds both mirror subscriptions (UDP old, NowTP renewed) and
    // notifies on both routes as the preferred route comes back; the mirror
    // branch of UpstreamCache::notified() merges the copy and calls
    // node.changed() per accepted frame, so measure what the client gets.
    TwoRoutes r;
    r.kitchen.mirror(0, 30000);
    r.net.run();
    CHECK(r.kitchen.hasCopy());
    CHECK_EQ(r.device.api.subscriptionCount(), 1u);
    subscription_cases::FakeSubscriber client;
    CHECK_EQ(subscribeWaiting(r, &client, "/", cases::keys("kitchen")),
             "{\"kitchen\":{\"lamp\":{\"on\":false,\"brightness\":128,\"label\":\"desk\"},"
             "\"sensors\":{\"temperature\":21.5,\"serial\":4242},"
             "\"config\":{\"gain\":0.25,\"level\":3,\"owner\":\"leo\",\"version\":\"1.2.0\","
             "\"numbers\":{\"big\":-9007199254740993,\"huge\":18446744073709551615}},\"button\":{}}}");
    CHECK_EQ(r.device.api.subscriptionCount(), 1u);

    // Fail over to NowTP: the UDP route goes down, nothing flows it, and the
    // device still holds the mirror's old UDP subscription.
    r.kitchen.setRouteOnline(&r.gatewayUdp, addr(4), false, r.net.clock);
    r.net.setLinkDown(addr(3), addr(4), true);
    r.net.run();
    CHECK(r.kitchen.endpoint() == &r.gatewayEnd);
    CHECK_EQ(r.device.api.subscriptionCount(), 2u);

    // Failback: the link comes back, but the gateway's UDP route stays
    // offline until a frame from the device re-onlines it, while the device
    // still holds both mirror subscriptions.
    r.net.setLinkDown(addr(3), addr(4), false);

    // The change made mid-failback: notified on both routes.
    cases::set(r.device.api, "/lamp/on", "true");
    r.device.api.poll(1000);
    r.net.run();
    r.gateway.poll(1000);

    // One change, one notification, and the switch settles: one mirror
    // subscription left, which carries the next change once.
    CHECK_EQ(client.messages.size(), 1u);
    if (!client.messages.empty())
        CHECK_EQ(client.last(),
                 "{\"op\":\"change\",\"path\":\"/\",\"body\":{\"kitchen\":{\"lamp\":{\"on\":true,\"brightness\":128,"
                 "\"label\":\"desk\"},\"sensors\":{\"temperature\":21.5,\"serial\":4242},"
                 "\"config\":{\"gain\":0.25,\"level\":3,\"owner\":\"leo\",\"version\":\"1.2.0\","
                 "\"numbers\":{\"big\":-9007199254740993,\"huge\":18446744073709551615}},\"button\":{}}}}");
    CHECK(r.kitchen.endpoint() == &r.gatewayUdp);
    CHECK_EQ(r.device.api.subscriptionCount(), 1u);
    cases::set(r.device.api, "/lamp/brightness", "50");
    r.device.api.poll(2000);
    r.net.run();
    r.gateway.poll(2000);
    CHECK_EQ(client.messages.size(), 2u);
    if (!client.messages.empty())
        CHECK_EQ(client.last(),
                 "{\"op\":\"change\",\"path\":\"/\",\"body\":{\"kitchen\":{\"lamp\":{\"on\":true,\"brightness\":50,"
                 "\"label\":\"desk\"},\"sensors\":{\"temperature\":21.5,\"serial\":4242},"
                 "\"config\":{\"gain\":0.25,\"level\":3,\"owner\":\"leo\",\"version\":\"1.2.0\","
                 "\"numbers\":{\"big\":-9007199254740993,\"huge\":18446744073709551615}},\"button\":{}}}}");
}

TEST(remote_mirror_held_route_expires_unanswered) {
    // The mirror's held old route is bounded as the forwarded subscriptions'
    // are (docs/DESIGN.md section 14.3, "Subscriptions follow"): the mirror
    // renewal on the new route never answers (the FakeNet link stays down),
    // so after one renewal retry (2000 ms, shorter than the 3000 ms call
    // timeout) the gateway drops the old route's mirror subscription anyway
    // and the device's subscriptionCount() returns to 1.
    TwoRoutes r;
    r.kitchen.mirror(0, 30000);
    r.net.run();
    CHECK(r.kitchen.hasCopy());
    CHECK_EQ(r.device.api.subscriptionCount(), 1u);
    // Fail over to NowTP: the UDP route goes down, nothing flows it, and the
    // device's mirror subscription on it is still there.
    r.kitchen.setRouteOnline(&r.gatewayUdp, addr(4), false, r.net.clock);
    r.net.setLinkDown(addr(3), addr(4), true);
    r.net.run();
    CHECK(r.kitchen.endpoint() == &r.gatewayEnd);
    CHECK_EQ(r.device.api.subscriptionCount(), 2u);
    // Fail back: the preferred route is back in use. The link stays down
    // during this window, so the mirror renewal on UDP never reaches the
    // device; setRouteOnline + process() switches the route in use and
    // renews on UDP without any frame flowing the link.
    r.kitchen.setRouteOnline(&r.gatewayUdp, addr(4), true, r.net.clock);
    r.gatewayUdp.process();
    CHECK(r.kitchen.endpoint() == &r.gatewayUdp);
    CHECK_EQ(r.device.api.subscriptionCount(), 2u);
    // Within the bound the hold is still live: the renewal is still in
    // flight (its call times out at 3000 ms), and the device still holds
    // both subscriptions.
    r.net.clock += 1000;
    r.net.run();
    CHECK_EQ(r.device.api.subscriptionCount(), 2u);
    // Past the bound (2500 ms since the failback, before the renewal's own
    // 3000 ms call timeout) the renewal still hasn't answered, so the old
    // NowTP mirror subscription is dropped anyway.
    r.net.clock += 1500;
    r.net.run();
    r.net.run();  // the expiry was queued by the tick; deliver it
    CHECK_EQ(r.device.api.subscriptionCount(), 1u);
}

TEST(remote_mirror_repeated_switch_during_renewal) {
    // A second switch while the first mirror renewal is in flight must not
    // forget the first old route (docs/DESIGN.md section 14.3, "Subscriptions
    // follow"): fail over, fail back (renewal in flight on UDP, link down),
    // then switch back to NowTP before that renewal answers; the NowTP
    // renewal answers, and the device must be left with one subscription,
    // carrying the next change into the copy.
    TwoRoutes r;
    r.kitchen.mirror(0, 30000);
    r.net.run();
    CHECK(r.kitchen.hasCopy());
    CHECK_EQ(r.device.api.subscriptionCount(), 1u);
    // Fail over to NowTP: the UDP route goes down, nothing flows it, and the
    // device's mirror subscription on it is still there.
    r.kitchen.setRouteOnline(&r.gatewayUdp, addr(4), false, r.net.clock);
    r.net.setLinkDown(addr(3), addr(4), true);
    r.net.run();
    CHECK(r.kitchen.endpoint() == &r.gatewayEnd);
    CHECK_EQ(r.device.api.subscriptionCount(), 2u);
    // Fail back: the preferred route is back in use, the old NowTP mirror
    // subscription is held, and the renewal on UDP is in flight (the link
    // stays down, so it never answers).
    r.kitchen.setRouteOnline(&r.gatewayUdp, addr(4), true, r.net.clock);
    r.gatewayUdp.process();
    CHECK(r.kitchen.endpoint() == &r.gatewayUdp);
    CHECK_EQ(r.device.api.subscriptionCount(), 2u);
    // Second switch while the first renewal is in flight: back to NowTP.
    // The renewal on NowTP can only go once the first renewal's call times
    // out (a renewal in flight blocks the next). The first old route (UDP,
    // held from the failback) must still be dropped when the link returns
    // and the retry goes, leaving one subscription.
    r.kitchen.setRouteOnline(&r.gatewayUdp, addr(4), false, r.net.clock);
    r.gatewayEnd.process();
    CHECK(r.kitchen.endpoint() == &r.gatewayEnd);
    CHECK_EQ(r.device.api.subscriptionCount(), 2u);
    r.net.setLinkDown(addr(3), addr(4), false);
    r.net.clock += 3100;
    r.net.run();
    r.net.run();  // the retry was queued by the timeout's tick; deliver it
    CHECK_EQ(r.device.api.subscriptionCount(), 1u);
    // A change now updates the copy, through NowTP.
    cases::set(r.device.api, "/lamp/brightness", "42");
    r.device.api.poll(1000);
    r.net.run();
    CHECK(r.ask("{\"id\":1,\"op\":\"get\",\"path\":\"/\",\"keys\":\"kitchen\"}").find("\"brightness\":42") != std::string::npos);
}

TEST(remote_event_mid_failback_delivered_once) {
    // An event fired mid-failback is delivered once: the same window as
    // remote_change_mid_failback_relayed_once, on the "event" branch of
    // UpstreamCache::notified() -- the device notifies on both routes while
    // it holds both subscriptions, and emitEvent() runs for each frame the
    // gateway's route-in-use test lets through as it moves (docs/DESIGN.md
    // section 14.3: an event isn't delivered twice).
    TwoRoutes r;
    subscription_cases::FakeSubscriber client;
    tesser::Query q;
    q.changes = false;  // events only
    q.snapshot = false;
    subscribeWaiting(r, &client, "/kitchen", q);
    // Fail over to NowTP, then bring the link back without re-onlining the
    // gateway's UDP route: it comes back when the device's frame re-onlines
    // it, and the device still holds both subscriptions.
    r.kitchen.setRouteOnline(&r.gatewayUdp, addr(4), false, r.net.clock);
    r.net.setLinkDown(addr(3), addr(4), true);
    r.net.run();
    CHECK_EQ(r.device.api.subscriptionCount(), 2u);
    r.net.setLinkDown(addr(3), addr(4), false);
    // The event mid-failback: notified on both routes.
    r.pressed.emit(5);
    r.device.api.poll(1000);
    r.net.run();
    // One event, one delivery (docs/DESIGN.md section 14.3).
    CHECK_EQ(client.messages.size(), 1u);
    if (!client.messages.empty())
        CHECK_EQ(client.last(), "{\"op\":\"event\",\"path\":\"/kitchen/button/pressed\",\"body\":5}");
}

TEST(remote_mirror_rerouted) {
    // A mirrored node re-mirrors on the new route at once, and drops the old
    // subscription when it switches back (docs/DESIGN.md section 14.3).
    TwoRoutes r;
    r.kitchen.mirror(0, 30000);
    r.net.run();
    CHECK(r.kitchen.hasCopy());
    CHECK_EQ(r.device.api.subscriptionCount(), 1u);

    // The route in use goes offline — nothing flows it — and the mirror
    // re-subscribes on NowTP.
    r.kitchen.setRouteOnline(&r.gatewayUdp, addr(4), false, r.net.clock);
    r.net.setLinkDown(addr(3), addr(4), true);
    r.net.run();
    CHECK(r.kitchen.hasCopy());
    CHECK_EQ(r.device.api.subscriptionCount(), 2u);

    // A change still updates the copy, through NowTP.
    cases::set(r.device.api, "/lamp/brightness", "42");
    r.device.api.poll(1000);
    r.net.run();
    CHECK(r.ask("{\"id\":1,\"op\":\"get\",\"path\":\"/\",\"keys\":\"kitchen\"}").find("\"brightness\":42") != std::string::npos);

    // The first route comes back: the copy is taken again over UDP, and the
    // other's subscription is dropped.
    r.kitchen.setRouteOnline(&r.gatewayUdp, addr(4), true, r.net.clock);
    r.net.setLinkDown(addr(3), addr(4), false);
    r.net.run();
    CHECK(r.kitchen.hasCopy());
    CHECK_EQ(r.device.api.subscriptionCount(), 1u);
    cases::set(r.device.api, "/lamp/on", "true");
    r.device.api.poll(2000);
    r.net.run();
    CHECK(r.ask("{\"id\":2,\"op\":\"get\",\"path\":\"/\",\"keys\":\"kitchen\"}").find("\"on\":true") != std::string::npos);
}

#if !defined(ESP_PLATFORM)
// Host only: its helper thread waits in 1 ms sleeps, which ESP-IDF turns into
// busy waits that starve the test task pinned to the same core.
TEST(remote_streamed_subscription_waits) {
    // An HTTP streamed subscription below a remote node waits for the
    // remote's snapshot, as a forwarded get does, then streams.
    Rig r;
    std::vector<std::string> lines;
    tesser::StreamSubscriber stream(r.gateway, [&](const tesser::StreamSubscriber::Piece& piece) {
        lines.push_back(piece.str());
        return true;
    });
    // The remote answers from another task while open() waits; it starts
    // once the request is out, so the two never share the network at once.
    auto answer = [&] {
        return std::thread([&] {
            while (r.gatewayEnd.pendingCalls() == 0) std::this_thread::sleep_for(std::chrono::milliseconds(1));
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
            for (int i = 0; i < 5; i++) r.net.run();
        });
    };
    tesser::Request req;
    req.path = "/kitchen/lamp";
    req.query.keys = "on";
    tesser::StringReply error;
    std::thread remote = answer();
    Status s = stream.open(req, error);
    remote.join();
    CHECK_EQ(s, Status::Ok);
    CHECK_EQ(lines.size(), 1u);
    if (!lines.empty()) CHECK_EQ(lines[0], "{\"op\":\"change\",\"path\":\"/kitchen/lamp\",\"body\":{\"on\":false}}\n");
    cases::set(r.device.api, "/lamp/on", "true");
    r.device.api.poll(1000);
    r.net.run();
    CHECK_EQ(lines.back(), "{\"op\":\"change\",\"path\":\"/kitchen/lamp\",\"body\":{\"on\":true}}\n");

    // A remote that doesn't answer: timeout, nothing streamed, nothing left.
    r.gateway.config().deferTimeoutMs = 50;
    r.net.dropAll = true;
    std::vector<std::string> none;
    tesser::StreamSubscriber silent(r.gateway, [&](const tesser::StreamSubscriber::Piece& piece) {
        none.push_back(piece.str());
        return true;
    });
    tesser::Request other;
    other.path = "/kitchen/sensors";
    tesser::StringReply timedOut;
    size_t subs = r.gateway.subscriptionCount();
    CHECK_EQ(silent.open(other, timedOut), Status::Timeout);
    CHECK_EQ(timedOut.status, Status::Timeout);
    CHECK(none.empty());
    CHECK_EQ(r.gateway.subscriptionCount(), subs);
    CHECK_EQ(r.gateway.pending(), 0);
}
#endif

// Arrays in a mirrored copy are values: whole at any depth, like local ones.
TEST(remote_mirror_arrays_whole) {
    Rig r;
    std::vector<int> nums = {1, 2};
    r.device.api.array("nums", nums);
    r.kitchen.mirror(0, 30000);
    r.net.run();
    CHECK(r.kitchen.hasCopy());
    std::string body = cases::get(r.gateway, "/", cases::depth(2)).body;
    CHECK(body.find("\"nums\":[1,2]") != std::string::npos);
    CHECK(body.find("\"lamp\":{}") != std::string::npos);
}

TEST(remote_forwarded_subscriptions) {
    Rig r;
    // The first subscriber waits for the upstream subscription's snapshot.
    CHECK_EQ(r.ask("{\"id\":1,\"op\":\"sub\",\"path\":\"/kitchen/lamp\",\"keys\":\"on\"}"),
             "{\"id\":1,\"status\":\"ok\",\"body\":{\"on\":false}}");
    CHECK_EQ(r.device.api.subscriptionCount(), 1u);
    CHECK_EQ(r.kitchen.upstreamCount(), 1u);
    // Later ones share it; one that needs more (every key) waits while it
    // is renewed wider. The serial client hears nothing of that.
    r.lines.out.clear();
    subscription_cases::FakeSubscriber local;
    CHECK_EQ(subscribeWaiting(r, &local, "/kitchen/lamp"), "{\"on\":false,\"brightness\":128,\"label\":\"desk\"}");
    CHECK_EQ(r.device.api.subscriptionCount(), 1u);
    CHECK_EQ(r.gateway.subscriptionCount(), 2u);
    CHECK_EQ(r.lines.out.size(), 0u);
    // One that needs no more gets its snapshot from the copy at once.
    subscription_cases::FakeSubscriber third;
    CHECK_EQ(subscription_cases::subscribe(r.gateway, &third, "/kitchen/lamp", cases::keys("label")).body,
             "{\"label\":\"desk\"}");
    r.gateway.dropSubscriber(&third);
    r.net.run();

    // Changes are relayed through each subscriber's own filter.
    r.lines.out.clear();
    cases::set(r.device.api, "/lamp/brightness", "42");
    r.device.api.poll(1000);
    r.net.run();
    CHECK_EQ(local.last(), "{\"op\":\"change\",\"path\":\"/kitchen/lamp\",\"body\":{\"brightness\":42}}");
    CHECK_EQ(r.lines.out.size(), 0u);  // keys=on: nothing for the serial client
    cases::set(r.device.api, "/lamp/on", "true");
    r.device.api.poll(1010);
    r.net.run();
    CHECK_EQ(r.lines.out.size(), 1u);
    if (!r.lines.out.empty()) {
        CHECK_EQ(r.lines.out[0], "{\"op\":\"change\",\"path\":\"/kitchen/lamp\",\"body\":{\"on\":true}}");
    }

    // The remote node itself, unmirrored: depth applies, events come through.
    CHECK_EQ(r.ask("{\"id\":2,\"op\":\"sub\",\"path\":\"/kitchen\",\"depth\":1,\"snapshot\":false}"),
             "{\"id\":2,\"status\":\"ok\",\"body\":null}");
    CHECK_EQ(r.kitchen.upstreamCount(), 2u);
    r.lines.out.clear();
    cases::set(r.device.api, "/lamp/brightness", "43");  // two levels down: not for depth 1
    r.device.api.poll(1020);
    r.net.run();
    CHECK_EQ(r.lines.out.size(), 0u);
    r.pressed.emit(4);  // two levels down too
    r.net.run();
    CHECK_EQ(r.lines.out.size(), 0u);
    CHECK_EQ(r.ask("{\"id\":4,\"op\":\"sub\",\"path\":\"/kitchen/button\"}"), "{\"id\":4,\"status\":\"ok\",\"body\":{}}");
    r.lines.out.clear();
    r.pressed.emit(5);
    r.net.run();
    CHECK_EQ(r.lines.out.size(), 1u);
    if (!r.lines.out.empty()) CHECK_EQ(r.lines.out[0], "{\"op\":\"event\",\"path\":\"/kitchen/button/pressed\",\"body\":5}");

    // Renewal replaces the upstream subscriptions; a change the remote never
    // announced comes out as the whole state.
    r.device.lamp.brightness = 77;  // no changed(): nobody is told
    r.net.clock += 31000;
    r.net.run();
    CHECK_EQ(r.device.api.subscriptionCount(), 3u);
    CHECK_EQ(local.last(),
             "{\"op\":\"change\",\"path\":\"/kitchen/lamp\",\"body\":{\"on\":true,\"brightness\":77,\"label\":\"desk\"}}");

    // The upstream subscription ends with its last local subscriber.
    CHECK_EQ(r.ask("{\"id\":3,\"op\":\"unsub\",\"path\":\"/kitchen/lamp\"}"), "{\"id\":3,\"status\":\"ok\",\"body\":1}");
    CHECK_EQ(r.kitchen.upstreamCount(), 3u);
    r.gateway.dropSubscriber(&local);
    r.net.run();
    CHECK_EQ(r.kitchen.upstreamCount(), 2u);
    CHECK_EQ(r.device.api.subscriptionCount(), 2u);
    CHECK_EQ(r.gateway.pending(), 0);
}

// An events-only forwarded subscription: relayed events, no relayed changes,
// no whole state after a renewal.
TEST(remote_forwarded_events_only) {
    Rig r;
    CHECK_EQ(r.ask("{\"id\":1,\"op\":\"sub\",\"path\":\"/kitchen\",\"changes\":false,\"snapshot\":false}"),
             "{\"id\":1,\"status\":\"ok\",\"body\":null}");
    r.lines.out.clear();
    cases::set(r.device.api, "/lamp/brightness", "42");
    r.device.api.poll(1000);
    r.net.run();
    CHECK_EQ(r.lines.out.size(), 0u);
    r.pressed.emit(5);
    r.net.run();
    CHECK_EQ(r.lines.out.size(), 1u);
    if (!r.lines.out.empty()) CHECK_EQ(r.lines.out[0], "{\"op\":\"event\",\"path\":\"/kitchen/button/pressed\",\"body\":5}");
    r.device.lamp.brightness = 77;  // no changed(): only a renewal finds it
    r.net.clock += 31000;
    r.net.run();
    CHECK_EQ(r.lines.out.size(), 1u);
}

// A page larger than the remote's replies: a subscriber that asks for no
// snapshot still gets its changes. The upstream subscription is taken without
// the state ("blind"), and one that wants the state is refused without costing
// the others theirs (2026-12-22: a motor node's /drivers, 16 KB, never loaded
// through a NowTP gateway).
TEST(remote_blind_subscription) {
    Rig r;
    r.device.api.config().maxResponse = 100;
    auto change = [&](const char* value, uint32_t at) {
        r.lines.out.clear();
        cases::set(r.device.api, "/lamp/brightness", value);
        r.device.api.poll(at);
        r.net.run();
        return r.lines.out.size() == 1 ? r.lines.out[0] : "<" + std::to_string(r.lines.out.size()) + " lines>";
    };
    std::string refused = "{\"id\":1,\"status\":\"too_large\",\"body\":{\"error\":\"too_large\",\"path\":\"/kitchen\","
                          "\"message\":\"response too large\"}}";
    CHECK_EQ(r.ask("{\"id\":1,\"op\":\"sub\",\"path\":\"/kitchen\"}"), refused);
    CHECK_EQ(r.gateway.subscriptionCount(), 0u);
    CHECK_EQ(r.ask("{\"id\":2,\"op\":\"sub\",\"path\":\"/kitchen\",\"snapshot\":false}"),
             "{\"id\":2,\"status\":\"ok\",\"body\":null}");
    CHECK_EQ(r.device.api.subscriptionCount(), 1u);
    CHECK_EQ(r.gateway.pending(), 0);
    CHECK_EQ(change("42", 1000), "{\"op\":\"change\",\"path\":\"/kitchen\",\"body\":{\"lamp\":{\"brightness\":42}}}");

    // Another client asks for the state: refused, and the first keeps its feed.
    subscription_cases::FakeSubscriber other;
    CHECK(subscribeWaiting(r, &other, "/kitchen").find("too_large") != std::string::npos);
    r.net.run();
    CHECK_EQ(r.gateway.subscriptionCount(), 1u);
    CHECK_EQ(r.device.api.subscriptionCount(), 1u);
    // Its subscription was taken again, a gap it can't see across: it is told
    // to read again.
    CHECK_EQ(change("43", 2000),
             "{\"op\":\"change\",\"path\":\"/kitchen\",\"body\":{\"lamp\":{\"brightness\":43}},\"overflow\":true}");

    // Renewed without a word, and without the state.
    r.lines.out.clear();
    r.net.clock += 31000;
    r.net.run();
    CHECK_EQ(r.lines.out.size(), 0u);
    CHECK_EQ(r.device.api.subscriptionCount(), 1u);
    CHECK_EQ(change("44", 40000), "{\"op\":\"change\",\"path\":\"/kitchen\",\"body\":{\"lamp\":{\"brightness\":44}}}");

    // The state fits now: a subscriber that wants it has it, the first its changes.
    r.device.api.config().maxResponse = 8192;
    CHECK(subscribeWaiting(r, &other, "/kitchen").find("\"brightness\":44") != std::string::npos);
    CHECK_EQ(change("45", 41000), "{\"op\":\"change\",\"path\":\"/kitchen\",\"body\":{\"lamp\":{\"brightness\":45}}}");
    CHECK(other.last().find("\"brightness\":45") != std::string::npos);
    r.gateway.dropSubscriber(&other);
    r.gateway.dropSubscriber(&r.line);
    r.net.run();
    CHECK_EQ(r.device.api.subscriptionCount(), 0u);
}

// A page that changes its mind: unsubscribed and subscribed again, without the
// state, before the first answer came. That answer (too_large) is the first
// one's, not the second's.
TEST(remote_blind_after_a_cancelled_subscribe) {
    Rig r;
    r.device.api.config().maxResponse = 100;
    for (const char* l : {"{\"id\":1,\"op\":\"sub\",\"path\":\"/kitchen\"}\n", "{\"id\":2,\"op\":\"unsub\",\"path\":\"/kitchen\"}\n",
                          "{\"id\":3,\"op\":\"sub\",\"path\":\"/kitchen\",\"snapshot\":false}\n"}) {
        r.line.feed(l, strlen(l));
    }
    r.net.run();
    CHECK_EQ(r.lines.out.size(), 3u);
    if (!r.lines.out.empty()) CHECK_EQ(r.lines.out.back(), "{\"id\":3,\"status\":\"ok\",\"body\":null}");
    CHECK_EQ(r.gateway.subscriptionCount(), 1u);
    CHECK_EQ(r.device.api.subscriptionCount(), 1u);
    CHECK_EQ(r.gateway.pending(), 0);
}

// "events": "toast" below a remote node isn't forwarded: the upstream
// subscription is the gateway's own, shared, with no "events" member, so a
// peer from before the option (which refuses a string there) still takes
// it. The peer's events reach the subscriber unfiltered: the gateway doesn't
// know the peer's hints.
TEST(remote_event_hint_stays_local) {
    Rig r;
    std::string l = "{\"id\":1,\"op\":\"sub\",\"path\":\"/kitchen\",\"changes\":false,\"events\":\"toast\"}\n";
    r.line.feed(l.data(), l.size());
    bool sent = false;
    for (const auto& f : r.net.frames) {
        if (f.to != addr(2) || f.text.find("\"op\":\"sub\"") == std::string::npos) continue;
        sent = true;
        CHECK(f.text.find("\"events\"") == std::string::npos);
    }
    CHECK(sent);
    r.net.run();
    CHECK_EQ(r.lines.out.size(), 1u);
    if (!r.lines.out.empty()) CHECK(r.lines.out[0].find("\"status\":\"ok\"") != std::string::npos);
    r.lines.out.clear();
    r.pressed.emit(5);  // no "toast" hint on the device: relayed all the same
    r.net.run();
    CHECK_EQ(r.lines.out.size(), 1u);
    if (!r.lines.out.empty()) CHECK_EQ(r.lines.out[0], "{\"op\":\"event\",\"path\":\"/kitchen/button/pressed\",\"body\":5}");
}

TEST(remote_forwarded_subscription_failures) {
    Rig r;
    r.gateway.remote("ghost", r.gatewayEnd, addr(9)).timeout(500);
    CHECK_EQ(r.ask("{\"id\":1,\"op\":\"sub\",\"path\":\"/ghost/a\"}"), "<0 lines>");
    CHECK_EQ(r.gateway.subscriptionCount(), 1u);  // waiting
    r.net.clock += 600;
    r.gatewayEnd.process();
    CHECK_EQ(r.lines.out.size(), 1u);
    if (!r.lines.out.empty()) {
        CHECK_EQ(r.lines.out[0],
                 "{\"id\":1,\"status\":\"timeout\",\"body\":{\"error\":\"timeout\",\"reason\":\"no_answer\",\"path\":\"/ghost\","
                 "\"message\":\"remote node didn't answer\"}}");
    }
    CHECK_EQ(r.gateway.subscriptionCount(), 0u);
    CHECK_EQ(r.gateway.pending(), 0);
    // A remote error comes back under the local path, and nothing is kept.
    CHECK_EQ(r.ask("{\"id\":2,\"op\":\"sub\",\"path\":\"/kitchen/nope\"}"),
             "{\"id\":2,\"status\":\"not_found\",\"body\":{\"error\":\"not_found\",\"path\":\"/kitchen/nope\","
             "\"message\":\"no such node\"}}");
    CHECK_EQ(r.gateway.subscriptionCount(), 0u);
    CHECK_EQ(r.kitchen.upstreamCount(), 0u);
    // A client that leaves while waiting is forgotten; the late upstream
    // subscription is undone.
    subscription_cases::FakeSubscriber gone;
    {
        // A detachable reply, as message transports have.
        struct Detached : tesser::StringReply {
            void release() override { delete this; }
        };
        struct Detachable : tesser::StringReply {
            Reply* detach() override { return new Detached(); }
        } reply;
        tesser::Request req;
        req.op = tesser::Op::Subscribe;
        req.path = "/kitchen/sensors";
        req.subscriber = &gone;
        r.gateway.handle(req, reply);
    }
    r.gateway.dropSubscriber(&gone);
    CHECK_EQ(r.gateway.pending(), 0);
    r.net.run();
    CHECK_EQ(r.device.api.subscriptionCount(), 0u);
    CHECK_EQ(r.kitchen.upstreamCount(), 0u);
}

// The card's scenario (gateway-reload-subleak): a launcher reload closes the
// serial line while its relayed subscriptions are still in flight, and the
// remote's answers are lost on the way back (the shared channel drops frames,
// as de3c's did on the air). The gateway forgets its subs without releasing
// the remote's — an upstream still subscribing is erased without an
// unsubscribe, and the answer that would have undone it never comes — so the
// remote's per-client cap fills with subs pointing at the gateway, and the
// next session's subs are refused subscription_limit. Four such sessions,
// then a new client on the line: it must still subscribe up to the cap.
TEST(sub_line_close_frees_the_cap) {
    Rig r;
    for (int i = 0; i < 4; i++) {
        std::string sub = "{\"id\":" + std::to_string(i + 1) + ",\"op\":\"sub\",\"path\":\"/kitchen/lamp\",\"keys\":\"on\"}\n";
        r.line.feed(sub.data(), sub.size());
        // The answer is lost on the way back: the device keeps the sub, the
        // gateway's waits for a snapshot that never comes.
        r.net.setLinkDown(addr(1), addr(2), true);
        r.net.run();  // the sub reaches the device; its answer is dropped
        r.net.setLinkDown(addr(1), addr(2), false);
        // The line's client goes away (a reload): the gateway forgets the sub.
        r.line.reset();
        r.net.run();
    }
    // The relays time out: each answer that never came unsubscribes then,
    // behind the subscribe it undoes.
    r.net.clock += 4000;
    r.gatewayEnd.process();
    r.net.run();
    // The remote holds nothing from the dead sessions...
    CHECK_EQ(r.device.api.subscriptionCount(), 0u);
    // ...and a new session can still subscribe up to the cap: four subs,
    // none refused (the gateway holds one: a duplicate subscribe to one path
    // adds nothing, docs/DESIGN.md section 11), sharing one upstream
    // subscription on the remote.
    cases::Lines fresh;
    tesser::LineTransport next(r.gateway, [&](const char* data, size_t n) { fresh.add(data, n); });
    for (int i = 0; i < 4; i++) {
        std::string sub = "{\"id\":" + std::to_string(i + 10) + ",\"op\":\"sub\",\"path\":\"/kitchen/lamp\",\"keys\":\"on\"}\n";
        next.feed(sub.data(), sub.size());
        r.net.run();
    }
    CHECK_EQ(r.gateway.subscriptionCount(), 1u);  // dedup: the four subscribes are one
    CHECK_EQ(r.device.api.subscriptionCount(), 1u);
    CHECK_EQ(fresh.out.size(), 4u);
    for (const std::string& out : fresh.out) CHECK(out.find("\"status\":\"ok\"") != std::string::npos);
}

// The card's second case (gateway-reload-subleak): the 27 not_found replies
// "unsubscribed before the remote answered" (subscription.cpp:199-207) — the
// client unsubscribes on a tab switch while the relayed answer is pending,
// and the gateway writes not_found into the sub's slot. This test PINs that
// the waiting reply is answered exactly once: one frame for the sub's id (the
// not_found), and nothing more when the late answer arrives — the sub is gone
// from the gateway's list, so the answer has no slot to write into. (Dropping
// the not_found reply instead is a behaviour change Leo decides — the proposed
// card unsub-race-silence; this card only pins answered-exactly-once.)
TEST(sub_removed_wait_answered_once) {
    Rig r;
    // The sub waits for the remote's snapshot: its request is on the wire,
    // the answer has not come.
    std::string sub = "{\"id\":1,\"op\":\"sub\",\"path\":\"/kitchen/lamp\",\"keys\":\"on\"}\n";
    r.line.feed(sub.data(), sub.size());
    CHECK_EQ(r.gateway.subscriptionCount(), 1u);
    CHECK_EQ(r.lines.out.size(), 0u);  // waiting: nothing written yet

    // The client unsubscribes before the remote answered (a tab switch):
    // the waiting reply is answered once — not_found under the sub's id —
    // and the unsub's own reply follows.
    std::string unsub = "{\"id\":2,\"op\":\"unsub\",\"path\":\"/kitchen/lamp\"}\n";
    r.line.feed(unsub.data(), unsub.size());
    CHECK_EQ(r.lines.out.size(), 2u);
    if (r.lines.out.size() == 2) {
        CHECK(r.lines.out[0].find("\"id\":1") != std::string::npos);
        CHECK(r.lines.out[0].find("\"status\":\"not_found\"") != std::string::npos);
        CHECK(r.lines.out[0].find("unsubscribed before the remote answered") != std::string::npos);
        CHECK(r.lines.out[1].find("\"id\":2") != std::string::npos);
    }

    // The remote answers late: the sub is gone from the gateway's list, so
    // the answer has no slot to write into — not one more frame on the line.
    r.net.run();
    CHECK_EQ(r.lines.out.size(), 2u);
    CHECK_EQ(r.gateway.subscriptionCount(), 0u);
    CHECK_EQ(r.device.api.subscriptionCount(), 0u);
    CHECK_EQ(r.kitchen.upstreamCount(), 0u);
}

// The same leak on the timeout path: a relayed sub whose answer is lost on
// the way back (the shared channel drops frames — the 2026-12-06 run measured
// 11 no_answer timeouts on the loopback paths). The gateway times out, gives
// up on the sub and erases its upstream entry — but the remote took the
// subscription already, and nothing unsubscribed it: it outlives the gateway's
// interest in it, and fills the remote's cap (the report's "sub/unsub churn"
// half of the subscription_limit refusals). The timeout must release the
// remote's subscription too, best effort: an unsubscribe for a subscription
// the remote never took costs it nothing.
TEST(sub_lost_answer_timeout_releases_the_remote) {
    Rig r;
    r.kitchen.timeout(500);
    std::string sub = "{\"id\":1,\"op\":\"sub\",\"path\":\"/kitchen/lamp\",\"keys\":\"on\"}\n";
    r.line.feed(sub.data(), sub.size());
    // The answer is lost on the way back: the device takes the sub, the
    // gateway never hears of it.
    r.net.setLinkDown(addr(1), addr(2), true);
    r.net.run();
    r.net.setLinkDown(addr(1), addr(2), false);
    CHECK_EQ(r.device.api.subscriptionCount(), 1u);
    // The gateway's relay times out: it answers the line and forgets the sub.
    r.net.clock += 4000;
    r.gatewayEnd.process();
    CHECK_EQ(r.gateway.subscriptionCount(), 0u);
    CHECK_EQ(r.lines.out.size(), 1u);
    if (!r.lines.out.empty()) CHECK(r.lines.out[0].find("\"status\":\"timeout\"") != std::string::npos);
    // The remote's subscription must go with it, or it outlives the
    // gateway's interest in it.
    r.net.run();
    CHECK_EQ(r.device.api.subscriptionCount(), 0u);
    CHECK_EQ(r.kitchen.upstreamCount(), 0u);
}

TEST(remote_discovered_peers) {
    Rig r;
    cases::Device other;
    tesser::DatagramEndpoint otherEnd(&other.api, tesser::TransportKind::NowTP, r.net.sender(addr(5)), r.net.clockFn());
    r.net.nodes.push_back({addr(5), &otherEnd});
    auto& peers = r.gateway.object("peers");
    r.gatewayEnd.mountPeers(peers);
    // A remote node's own reads are forwarded; its stub is in its parent's schema.
    auto stub = [&](const char* parent, const char* name) {
        tesser::Query q = cases::schema(1);
        q.keys = name;
        return cases::get(r.gateway, parent, q).body;
    };
    subscription_cases::FakeSubscriber watcher;
    CHECK_EQ(subscription_cases::subscribe(r.gateway, &watcher, "/peers", cases::depth(1)).body, "{}");

    // A peer declared elsewhere (as /kitchen) is mounted too; every remote
    // node of the peer shows the schema hash it advertises.
    r.gatewayEnd.peerSeen(addr(2), "kitchen", 0xabc);
    r.gatewayEnd.process();
    CHECK_EQ(stub("/", "kitchen"),
             "{\"type\":\"object\",\"children\":{\"kitchen\":{\"type\":\"remote\",\"schema\":\"00000abc\","
             "\"id\":\"10521c75f302\"}}}");
    r.gateway.poll(900);
    CHECK_EQ(watcher.last(), "{\"op\":\"change\",\"path\":\"/peers\",\"body\":{\"kitchen\":null}}");

    // An announcement mounts the peer under its name; repeats don't.
    r.gatewayEnd.peerSeen(addr(5), "kitchen lamp!", 0x1234abcd);
    r.gatewayEnd.process();
    r.gatewayEnd.peerSeen(addr(5), "kitchen lamp!", 0x1234abcd);
    r.gatewayEnd.process();
    CHECK_EQ(stub("/peers", "kitchen-lamp"),
             "{\"type\":\"object\",\"children\":{\"kitchen-lamp\":{\"type\":\"remote\",\"schema\":\"1234abcd\","
             "\"id\":\"10521c75f305\"}}}");
    r.gateway.poll(1000);
    CHECK_EQ(watcher.last(), "{\"op\":\"change\",\"path\":\"/peers\",\"body\":{\"kitchen-lamp\":null}}");
    // Remote nodes declared later know the hash too.
    r.gateway.remote("lamp2", r.gatewayEnd, addr(5));
    CHECK_EQ(stub("/", "lamp2"),
             "{\"type\":\"object\",\"children\":{\"lamp2\":{\"type\":\"remote\",\"schema\":\"1234abcd\"}}}");
    CHECK_EQ(r.ask("{\"id\":1,\"op\":\"get\",\"path\":\"/peers/kitchen-lamp/lamp/on\"}"),
             "{\"id\":1,\"status\":\"ok\",\"body\":false}");

    // A name already taken gets the address's last bytes; an empty one is
    // only those.
    r.gatewayEnd.peerSeen(addr(3), "kitchen-lamp", 1);
    r.gatewayEnd.peerSeen(addr(4), "", 0);
    r.gatewayEnd.process();
    CHECK_EQ(cases::get(r.gateway, "/peers", cases::depth(1)).body,
             "{\"kitchen\":null,\"kitchen-lamp\":null,\"kitchen-lamp-75f303\":null,\"75f304\":null}");

    // Lost peers show offline until they are heard from again.
    r.gateway.poll(1050);
    watcher.messages.clear();
    r.gatewayEnd.forgetPeer(addr(5));
    r.gatewayEnd.process();
    CHECK_EQ(stub("/peers", "kitchen-lamp"), "{\"type\":\"object\",\"children\":{\"kitchen-lamp\":"
                                             "{\"type\":\"remote\",\"online\":false,\"schema\":\"1234abcd\","
                                             "\"id\":\"10521c75f305\"}}}");
    r.gateway.poll(1100);
    CHECK_EQ(watcher.last(), "{\"op\":\"change\",\"path\":\"/peers\",\"body\":{\"kitchen-lamp\":null}}");
    // Requests fail at once while it is offline, and a probe finds it again.
    CHECK_EQ(r.ask("{\"id\":2,\"op\":\"get\",\"path\":\"/peers/kitchen-lamp/lamp/on\"}"),
             "{\"id\":2,\"status\":\"timeout\",\"body\":{\"error\":\"timeout\",\"reason\":\"peer_offline\",\"path\":\"/peers/kitchen-lamp\","
             "\"message\":\"peer offline\"}}");
    CHECK_EQ(r.gateway.pending(), 0);
    r.net.clock += 5000;
    r.net.run();
    CHECK_EQ(stub("/peers", "kitchen-lamp"),
             "{\"type\":\"object\",\"children\":{\"kitchen-lamp\":{\"type\":\"remote\",\"schema\":\"1234abcd\","
             "\"id\":\"10521c75f305\"}}}");
    // A new schema hash is shown as soon as it is announced.
    r.gatewayEnd.peerSeen(addr(5), "kitchen lamp!", 0xfeed);
    r.gatewayEnd.process();
    CHECK_EQ(stub("/peers", "kitchen-lamp"),
             "{\"type\":\"object\",\"children\":{\"kitchen-lamp\":{\"type\":\"remote\",\"schema\":\"0000feed\","
             "\"id\":\"10521c75f305\"}}}");

    // Advertisements.
    std::string ad = tesser::buildAdvertisement(84, 0xfeed);
    CHECK_EQ(ad, "{\"tesser\":84,\"schema\":\"0000feed\",\"v\":2}");
    uint8_t port = 0;
    uint32_t hash = 0;
    CHECK(tesser::parseAdvertisement(ad, port, hash));
    CHECK_EQ(port, 84);
    CHECK_EQ(hash, 0xfeedu);
    CHECK(!tesser::parseAdvertisement("{\"name\":\"x\"}", port, hash));
}

TEST(remote_peer_renamed_on_readvertise) {
    // a peer first advertises as "tesserkit-bde4" (as a
    // TesserKIT firmware does) and, after a reflash to test/hardware, the
    // same peer/device re-advertises as "tesser-bde4". The gateway must not
    // keep the stale "tesserkit-bde4" mount: the peer should end up mounted
    // once, under its new name, with its route intact.
    Rig r;
    cases::Device other;
    tesser::DatagramEndpoint otherEnd(&other.api, tesser::TransportKind::NowTP, r.net.sender(addr(5)), r.net.clockFn());
    r.net.nodes.push_back({addr(5), &otherEnd});
    auto& peers = r.gateway.object("peers");
    r.gatewayEnd.mountPeers(peers);
    r.gatewayEnd.peerSeen(addr(5), "tesserkit-bde4", 0x1234abcd);
    r.gatewayEnd.process();
    CHECK_EQ(cases::get(r.gateway, "/peers", cases::depth(1)).body, "{\"tesserkit-bde4\":null}");
    r.gatewayEnd.peerSeen(addr(5), "tesser-bde4", 0x1234abcd);
    r.gatewayEnd.process();
    CHECK_EQ(cases::get(r.gateway, "/peers", cases::depth(1)).body, "{\"tesser-bde4\":null}");
    CHECK_EQ(r.ask("{\"id\":1,\"op\":\"get\",\"path\":\"/peers/tesser-bde4/lamp/on\"}"),
             "{\"id\":1,\"status\":\"ok\",\"body\":false}");
}

TEST(remote_peer_renamed_via_device) {
    // over a link whose address is not the device (UDP),
    // a peer is first seen at one address as "tesserkit-bde4" and then at
    // another address, same device MAC, as "tesser-bde4". The mount should
    // be renamed, not duplicated, and gain the new address as a route.
    Rig r;
    auto& peers = r.gateway.object("peers");
    r.gatewayEnd.mountPeers(peers);
    r.gatewayEnd.peerSeen(addr(3), "tesserkit-bde4", 0x1234abcd, addr(5));
    r.gatewayEnd.process();
    CHECK_EQ(cases::get(r.gateway, "/peers", cases::depth(1)).body, "{\"tesserkit-bde4\":null}");
    r.gatewayEnd.peerSeen(addr(4), "tesser-bde4", 0x1234abcd, addr(5));
    r.gatewayEnd.process();
    CHECK_EQ(cases::get(r.gateway, "/peers", cases::depth(1)).body, "{\"tesser-bde4\":null}");
}

TEST(remote_peer_named_with_its_address_keeps_it) {
    // Two devices of one name: the second is mounted with its address. When
    // the first takes another name, the second doesn't take over its path,
    // where a client could still mean the first.
    Rig r;
    auto& peers = r.gateway.object("peers");
    r.gatewayEnd.mountPeers(peers);
    tesser::PeerAddress first = tesser::PeerAddress::fromBytes(reinterpret_cast<const uint8_t*>("\x02\x00\x00\x00\x00\x01"), 6);
    tesser::PeerAddress second = tesser::PeerAddress::fromBytes(reinterpret_cast<const uint8_t*>("\x02\x00\x00\x00\x00\x02"), 6);
    r.gatewayEnd.peerSeen(first, "lamp", 0x1234abcd);
    r.gatewayEnd.process();
    r.gatewayEnd.peerSeen(second, "lamp", 0x1234abcd);
    r.gatewayEnd.process();
    CHECK_EQ(cases::get(r.gateway, "/peers", cases::depth(1)).body, "{\"lamp\":null,\"lamp-000002\":null}");
    r.gatewayEnd.peerSeen(first, "desk", 0x1234abcd);
    r.gatewayEnd.process();
    r.gatewayEnd.peerSeen(second, "lamp", 0x1234abcd);
    r.gatewayEnd.process();
    CHECK_EQ(cases::get(r.gateway, "/peers", cases::depth(1)).body, "{\"desk\":null,\"lamp-000002\":null}");
    // A name taken by another node leaves the old one.
    r.gatewayEnd.peerSeen(second, "desk", 0x1234abcd);
    r.gatewayEnd.process();
    CHECK_EQ(cases::get(r.gateway, "/peers", cases::depth(1)).body, "{\"desk\":null,\"lamp-000002\":null}");
}

TEST(remote_mutual_mirrors_dont_loop) {
    // Two gateways mounting each other: each mirror leaves out the other
    // side's mirrors, so copies never nest.
    datagram_cases::Net net;
    tesser::Api x, y;
    tesser::DatagramEndpoint ex(&x, tesser::TransportKind::NowTP, net.sender(addr(1)), net.clockFn());
    tesser::DatagramEndpoint ey(&y, tesser::TransportKind::NowTP, net.sender(addr(2)), net.clockFn());
    net.nodes = {{addr(1), &ex}, {addr(2), &ey}};
    int vx = 1, vy = 2;
    x.value("v", vx);
    y.value("v", vy);
    {
        tesser::RemoteNode& toY = x.remote("y", ex, addr(2));
        tesser::RemoteNode& toX = y.remote("x", ey, addr(1));
        toY.mirror(0);
        toX.mirror(0);
        net.run();
        CHECK_EQ(cases::get(x, "/").body, "{\"v\":1,\"y\":{\"v\":2}}");
        CHECK_EQ(cases::get(y, "/").body, "{\"v\":2,\"x\":{\"v\":1}}");
        CHECK_EQ(cases::get(x, "/", cases::depth(1)).body, "{\"v\":1,\"y\":{}}");
        tesser::Query noRemotes;
        noRemotes.remotes = false;
        CHECK_EQ(cases::get(x, "/", noRemotes).body, "{\"v\":1}");

        cases::set(y, "/v", "5");
        y.poll(1000);
        net.run();
        CHECK_EQ(cases::get(x, "/").body, "{\"v\":1,\"y\":{\"v\":5}}");
    }
    // The endpoints are destroyed before the trees: they detach the remote
    // nodes first.
}

// The card's scenario (gateway-self-loopback, measured 2026-12-06 on bench),
// recognised by device id: the launcher reads each of a peer's peers' /led
// through the gateway, and one of those peers is the gateway itself, so the
// read is /peers/<peer>/peers/<gw>/led. 0cbf866 (not taken) recognised the
// loopback by the gateway's advertised name; a peer that mounted another
// device under that name first mounts the gateway as <gw>-<addr> (suffix),
// and the name check answers reads of the other device from the gateway's
// own tree. Instead the gateway tells, from the device id the peer's stub of
// that node shows (DESIGN 14.1, "A node's own id"), that the node is itself,
// and only then serves the read from the local tree: no relay frame, and no
// subscription counted against the relay cap.
TEST(remote_self_loopback_by_device_id) {
    // A gateway and a fake peer over the Rig's in-memory net, at addr(3); the
    // peer hears the gateway announce itself and mounts it back under its
    // /peers, as TesserKIT's boards do. The gateway's device id is addr(1)'s
    // MAC -- the same value the peer's stub of it shows. Endpoints are
    // declared after the trees they serve and are destroyed before them.
    Rig r;
    tesser::Api peerApi;
    tesser::DatagramEndpoint peerEnd(&peerApi, tesser::TransportKind::NowTP, r.net.sender(addr(3)), r.net.clockFn());
    r.net.nodes.push_back({addr(3), &peerEnd});
    int led = 3;
    r.gateway.value("led", led);
    r.gateway.setDeviceId(addr(1).bytes);
    r.gatewayEnd.mountPeers(r.gateway.object("peers"));
    r.gatewayEnd.peerSeen(addr(3), "peerx", 0x1234);
    peerEnd.mountPeers(peerApi.object("peers"));
    peerEnd.peerSeen(addr(1), "gw", 0x5678);
    r.net.run();
    r.gatewayEnd.process();
    peerEnd.process();
    r.net.run();

    // The launcher's read of the gateway itself through the peer, served from
    // the gateway's local tree: the read's rest never goes to peerx (it would
    // resolve its own remote node to the gateway and dial the gateway back),
    // and the reply is the gateway's own led. The first read asks the peer
    // once for the stub of "gw" -- the gateway cannot see the peer's tree --
    // and caches its device id; the ask is not the read, so no frame in
    // flight carries the read's rest.
    std::string env = "{\"id\":1,\"op\":\"get\",\"path\":\"/peers/peerx/peers/gw/led\"}\n";
    r.line.feed(env.data(), env.size());
    for (const datagram_cases::Net::Frame& f : r.net.frames)
        CHECK(f.text.find("gw/led") == std::string::npos);
    r.net.run();
    CHECK_EQ(r.lines.out.size(), 1u);
    if (!r.lines.out.empty()) {
        CHECK(r.lines.out[0].find("\"status\":\"ok\"") != std::string::npos);
        CHECK(r.lines.out[0].find("\"body\":3") != std::string::npos);
    }
    // With the id cached, the loopback is recognised without asking again: a
    // second read puts no frame on the wire at all (0cbf866's measured
    // behaviour: served locally, no relay frame).
    r.lines.out.clear();
    r.line.feed(env.data(), env.size());
    CHECK_EQ(r.net.frames.size(), 0u);  // no relay frame: served locally
    r.net.run();
    CHECK_EQ(r.lines.out.size(), 1u);
    if (!r.lines.out.empty()) {
        CHECK(r.lines.out[0].find("\"status\":\"ok\"") != std::string::npos);
        CHECK(r.lines.out[0].find("\"body\":3") != std::string::npos);
    }
    // And the peer took nothing for it: no subscription on it (the sub case
    // pins the relay-cap half of the same behaviour).
    CHECK_EQ(peerApi.subscriptionCount(), 0u);
}

TEST(remote_self_loopback_schema_change_reasks_id) {
    // The cached id is keyed to the schema hash the peer advertised when
    // it was learned (RemoteNode::knownDeviceId). Re-announce the peer
    // with a different hash and the cached id must be treated as stale:
    // the next read asks the peer for the id again, instead of serving
    // from the gateway's own tree on a stale id.
    Rig r;
    tesser::Api peerApi;
    tesser::DatagramEndpoint peerEnd(&peerApi, tesser::TransportKind::NowTP, r.net.sender(addr(3)), r.net.clockFn());
    r.net.nodes.push_back({addr(3), &peerEnd});
    int led = 3;
    r.gateway.value("led", led);
    r.gateway.setDeviceId(addr(1).bytes);
    r.gatewayEnd.mountPeers(r.gateway.object("peers"));
    r.gatewayEnd.peerSeen(addr(3), "peerx", 0x1234);
    peerEnd.mountPeers(peerApi.object("peers"));
    peerEnd.peerSeen(addr(1), "gw", 0x5678);
    r.net.run();
    r.gatewayEnd.process();
    peerEnd.process();
    r.net.run();

    std::string env = "{\"id\":1,\"op\":\"get\",\"path\":\"/peers/peerx/peers/gw/led\"}\n";
    r.line.feed(env.data(), env.size());
    for (const datagram_cases::Net::Frame& f : r.net.frames)
        CHECK(f.text.find("gw/led") == std::string::npos);
    r.net.run();
    CHECK_EQ(r.lines.out.size(), 1u);
    if (!r.lines.out.empty()) {
        CHECK(r.lines.out[0].find("\"status\":\"ok\"") != std::string::npos);
        CHECK(r.lines.out[0].find("\"body\":3") != std::string::npos);
    }
    // And the peer took nothing for it: no subscription on it (the sub case
    // pins the relay-cap half of the same behaviour).
    CHECK_EQ(peerApi.subscriptionCount(), 0u);

    // The peer advertises a changed schema: the id learned under 0x1234
    // no longer matches, so the next read must ask again -- a frame is
    // on the wire before the net runs (the cached-id path puts none).
    r.gatewayEnd.peerSeen(addr(3), "peerx", 0x9999);
    r.gatewayEnd.process();
    r.lines.out.clear();
    r.line.feed(env.data(), env.size());
    CHECK(!r.net.frames.empty());
    r.net.run();
    CHECK_EQ(r.lines.out.size(), 1u);
    if (!r.lines.out.empty()) {
        CHECK(r.lines.out[0].find("\"status\":\"ok\"") != std::string::npos);
        CHECK(r.lines.out[0].find("\"body\":3") != std::string::npos);
    }
}

TEST(remote_self_loopback_by_device_id_sub) {
    // The same loop as remote_self_loopback_by_device_id, but the client
    // subscribes the nested read instead of reading it once: the subscription
    // is served from the gateway's local tree too -- the sub's rest never goes
    // to the peer, and no subscription is counted against the peer's relay cap
    // (the bench's subscription_limit replies came from devkit-2's cap filling
    // with subs pointing back at the gateway).
    Rig r;
    tesser::Api peerApi;
    tesser::DatagramEndpoint peerEnd(&peerApi, tesser::TransportKind::NowTP, r.net.sender(addr(3)), r.net.clockFn());
    r.net.nodes.push_back({addr(3), &peerEnd});
    int led = 3;
    r.gateway.value("led", led);
    r.gateway.setDeviceId(addr(1).bytes);
    r.gatewayEnd.mountPeers(r.gateway.object("peers"));
    r.gatewayEnd.peerSeen(addr(3), "peerx", 0x1234);
    peerEnd.mountPeers(peerApi.object("peers"));
    peerEnd.peerSeen(addr(1), "gw", 0x5678);
    r.net.run();
    r.gatewayEnd.process();
    peerEnd.process();
    r.net.run();

    // The first sub asks the peer for the stub of "gw", as the first read
    // does; the ask is not the sub, so no frame in flight carries the sub's
    // rest. The subscription opens on the gateway's own tree.
    r.lines.out.clear();
    std::string env = "{\"id\":2,\"op\":\"sub\",\"path\":\"/peers/peerx/peers/gw/led\"}\n";
    r.line.feed(env.data(), env.size());
    for (const datagram_cases::Net::Frame& f : r.net.frames)
        CHECK(f.text.find("gw/led") == std::string::npos);
    r.net.run();
    CHECK_EQ(r.lines.out.size(), 1u);
    if (!r.lines.out.empty()) {
        CHECK(r.lines.out[0].find("\"status\":\"ok\"") != std::string::npos);
        CHECK(r.lines.out[0].find("\"body\":3") != std::string::npos);
    }
    CHECK_EQ(r.gateway.subscriptionCount(), 1u);  // the client's own, served locally
    CHECK_EQ(peerApi.subscriptionCount(), 0u);    // nothing counted against the relay cap
}

TEST(remote_self_loopback_other_device_at_name_relays) {
    // The collision the card is about: a peer mounted another device under
    // the gateway's advertised name first, so the gateway landed under a
    // suffixed name (the address's last bytes, DESIGN 14.1). A read of the
    // name must relay -- the other device answers, not the gateway -- while a
    // read of the suffixed name is served from the gateway's tree, by the
    // device id the peer's stub shows. The name alone cannot tell the two
    // apart; the id can.
    Rig r;
    tesser::Api peerApi;
    tesser::DatagramEndpoint peerEnd(&peerApi, tesser::TransportKind::NowTP, r.net.sender(addr(3)), r.net.clockFn());
    r.net.nodes.push_back({addr(3), &peerEnd});
    tesser::Api otherApi;
    int otherLed = 7;
    otherApi.value("led", otherLed);
    tesser::DatagramEndpoint otherEnd(&otherApi, tesser::TransportKind::NowTP, r.net.sender(addr(4)), r.net.clockFn());
    r.net.nodes.push_back({addr(4), &otherEnd});
    int led = 3;
    r.gateway.value("led", led);
    r.gateway.setDeviceId(addr(1).bytes);
    r.gatewayEnd.mountPeers(r.gateway.object("peers"));
    r.gatewayEnd.peerSeen(addr(3), "peerx", 0x1234);
    peerEnd.mountPeers(peerApi.object("peers"));
    peerEnd.peerSeen(addr(4), "gw", 0x9999);  // the other device takes the name first
    peerEnd.peerSeen(addr(1), "gw", 0x5678);  // the gateway lands as gw-75f301
    r.net.run();
    r.gatewayEnd.process();
    peerEnd.process();
    r.net.run();

    // The read of the name: the gateway asks the peer for the stub of "gw",
    // the answer shows the other device's id, and the read relays -- the
    // other device (led 7) answers, not the gateway (led 3).
    r.lines.out.clear();
    std::string env = "{\"id\":1,\"op\":\"get\",\"path\":\"/peers/peerx/peers/gw/led\"}\n";
    r.line.feed(env.data(), env.size());
    // The read is parked while the id is learned: no relay frame yet.
    for (const datagram_cases::Net::Frame& f : r.net.frames)
        CHECK(f.text.find("gw/led") == std::string::npos);
    r.net.run();
    CHECK_EQ(r.lines.out.size(), 1u);
    if (!r.lines.out.empty()) {
        CHECK(r.lines.out[0].find("\"status\":\"ok\"") != std::string::npos);
        CHECK(r.lines.out[0].find("\"body\":7") != std::string::npos);  // the other device's led
    }
    // With the other device's id cached, the next read of the name relays
    // without asking again: the relay frame is on the wire at once.
    r.lines.out.clear();
    r.line.feed(env.data(), env.size());
    bool relayed = false;
    for (const datagram_cases::Net::Frame& f : r.net.frames)
        if (f.text.find("gw/led") != std::string::npos) relayed = true;
    CHECK(relayed);
    r.net.run();
    CHECK_EQ(r.lines.out.size(), 1u);
    if (!r.lines.out.empty()) CHECK(r.lines.out[0].find("\"body\":7") != std::string::npos);

    // The read of the suffixed name: the stub shows the gateway's own id, and
    // the read is served from the gateway's tree -- no relay of its rest, and
    // the gateway's led (3) answers.
    r.lines.out.clear();
    std::string env2 = "{\"id\":2,\"op\":\"get\",\"path\":\"/peers/peerx/peers/gw-75f301/led\"}\n";
    r.line.feed(env2.data(), env2.size());
    for (const datagram_cases::Net::Frame& f : r.net.frames)
        CHECK(f.text.find("gw-75f301/led") == std::string::npos);
    r.net.run();
    CHECK_EQ(r.lines.out.size(), 1u);
    if (!r.lines.out.empty()) {
        CHECK(r.lines.out[0].find("\"status\":\"ok\"") != std::string::npos);
        CHECK(r.lines.out[0].find("\"body\":3") != std::string::npos);
    }
    // With the id cached, a second read puts nothing on the wire at all.
    r.lines.out.clear();
    r.line.feed(env2.data(), env2.size());
    CHECK_EQ(r.net.frames.size(), 0u);
    r.net.run();
    CHECK_EQ(r.lines.out.size(), 1u);
    if (!r.lines.out.empty()) CHECK(r.lines.out[0].find("\"body\":3") != std::string::npos);
    // The peer took nothing for any of it.
    CHECK_EQ(peerApi.subscriptionCount(), 0u);
}

TEST(remote_relay_with_offline_peer_answers_peer_offline) {
    // The peer holds another device under "gw", so answerParked relays
    // the parked read through relayWith -- the only relayWith caller
    // that can reach its !online() check (forward() refuses an offline
    // peer first, and a real answer re-onlines the peer as it arrives).
    // Let the ask expire unanswered while the peer is offline: the
    // relay must fail at once with timeout / peer_offline and send no
    // relay frame, rather than holding a pending slot until the
    // timeout.
    Rig r;
    tesser::Api peerApi;
    tesser::DatagramEndpoint peerEnd(&peerApi, tesser::TransportKind::NowTP, r.net.sender(addr(3)), r.net.clockFn());
    r.net.nodes.push_back({addr(3), &peerEnd});
    tesser::Api otherApi;
    int otherLed = 7;
    otherApi.value("led", otherLed);
    tesser::DatagramEndpoint otherEnd(&otherApi, tesser::TransportKind::NowTP, r.net.sender(addr(4)), r.net.clockFn());
    r.net.nodes.push_back({addr(4), &otherEnd});
    int led = 3;
    r.gateway.value("led", led);
    r.gateway.setDeviceId(addr(1).bytes);
    r.gatewayEnd.mountPeers(r.gateway.object("peers"));
    r.gatewayEnd.peerSeen(addr(3), "peerx", 0x1234);
    peerEnd.mountPeers(peerApi.object("peers"));
    peerEnd.peerSeen(addr(4), "gw", 0x9999);  // the other device takes the name first
    peerEnd.peerSeen(addr(1), "gw", 0x5678);  // the gateway lands as gw-75f301
    r.net.run();
    r.gatewayEnd.process();
    peerEnd.process();
    r.net.run();
    tesser::RemoteNode* peerNode = tesser::RemoteNode::byDevice(r.gateway.object("peers"), addr(3));
    CHECK(peerNode);
    if (!peerNode) return;
    // Park the read on the ask, with the ask itself dropped on the
    // wire: nothing is queued, and no answer can re-online the peer.
    peerNode->timeout(500);
    r.net.dropAll = true;
    r.lines.out.clear();
    std::string env = "{\"id\":1,\"op\":\"get\",\"path\":\"/peers/peerx/peers/gw/led\"}\n";
    r.line.feed(env.data(), env.size());
    CHECK_EQ(r.net.frames.size(), 0u);
    // The peer goes offline, the link comes back, and the clock passes
    // the ask's deadline: expiry drives answerParked into relayWith.
    r.net.dropAll = false;
    peerNode->setOnline(false);
    r.net.clock.store(2000);
    r.net.run();
    CHECK_EQ(r.net.frames.size(), 0u);  // the relay sent nothing
    CHECK_EQ(r.lines.out.size(), 1u);
    if (!r.lines.out.empty()) {
        CHECK(r.lines.out[0].find("\"status\":\"timeout\"") != std::string::npos);
        CHECK(r.lines.out[0].find("\"reason\":\"peer_offline\"") != std::string::npos);
    }
    CHECK_EQ(r.gateway.pending(), 0);
}

TEST(remote_self_loopback_unauthorized_is_refused) {
    // The recognition sits AFTER the access check (docs/DESIGN.md section
    // 14.1): a client the gateway doesn't take is refused before the gateway
    // asks the peer anything. With the hook before the check, a Public
    // client's read would ask, learn the id, and -- for another device under
    // the name -- relay a read past the gateway's own policy; for the gateway
    // itself it would serve the read from the local tree at the client's
    // level, which here is Public and would pass.
    Rig r;
    tesser::Api peerApi;
    tesser::DatagramEndpoint peerEnd(&peerApi, tesser::TransportKind::NowTP, r.net.sender(addr(3)), r.net.clockFn());
    r.net.nodes.push_back({addr(3), &peerEnd});
    int led = 3;
    r.gateway.value("led", led);
    r.gateway.setDeviceId(addr(1).bytes);
    r.gatewayEnd.mountPeers(r.gateway.object("peers"));
    r.gatewayEnd.peerSeen(addr(3), "peerx", 0x1234);
    peerEnd.mountPeers(peerApi.object("peers"));
    peerEnd.peerSeen(addr(1), "gw", 0x5678);
    r.net.run();
    r.gatewayEnd.process();
    peerEnd.process();
    r.net.run();

    // Reads under /peers need User: a Public client is refused.
    r.gateway.object("peers").readAccess(tesser::Access::User);
    tesser::Request req;
    req.op = tesser::Op::Get;
    req.path = "/peers/peerx/peers/gw/led";
    req.client.access = tesser::Access::Public;
    req.client.authenticated = false;
    ParkedReply reply;
    r.gateway.handle(req, reply);
    // The refusal comes before any frame: the gateway did not ask the peer
    // for the stub (with the recognition before the access check, the ask
    // would be on the wire here), and nothing was parked.
    CHECK_EQ(r.net.frames.size(), 0u);
    r.net.run();
    CHECK(*reply.status == tesser::Status::Unauthorized);
    CHECK_EQ(r.gateway.pending(), 0);
}

TEST(remote_self_loopback_offline_answers_peer_offline) {
    // The loopback hook doesn't change an offline peer's answer: a read
    // fails at once with peer_offline instead of being served from the local
    // tree (cached id) or parked for a timeout (unknown id), and sends
    // nothing on the wire.
    Rig r;
    tesser::Api peerApi;
    tesser::DatagramEndpoint peerEnd(&peerApi, tesser::TransportKind::NowTP, r.net.sender(addr(3)), r.net.clockFn());
    r.net.nodes.push_back({addr(3), &peerEnd});
    int led = 3;
    r.gateway.value("led", led);
    r.gateway.setDeviceId(addr(1).bytes);
    r.gatewayEnd.mountPeers(r.gateway.object("peers"));
    r.gatewayEnd.peerSeen(addr(3), "peerx", 0x1234);
    peerEnd.mountPeers(peerApi.object("peers"));
    peerEnd.peerSeen(addr(1), "gw", 0x5678);
    r.net.run();
    r.gatewayEnd.process();
    peerEnd.process();
    r.net.run();
    tesser::RemoteNode* peerNode = tesser::RemoteNode::byDevice(r.gateway.object("peers"), addr(3));
    CHECK(peerNode);
    if (!peerNode) return;
    std::string env = "{\"id\":1,\"op\":\"get\",\"path\":\"/peers/peerx/peers/gw/led\"}\n";
    peerNode->setOnline(false);
    r.lines.out.clear();
    r.line.feed(env.data(), env.size());
    CHECK_EQ(r.net.frames.size(), 0u);  // no ask either
    r.net.run();
    CHECK_EQ(r.lines.out.size(), 1u);
    if (!r.lines.out.empty()) {
        CHECK(r.lines.out[0].find("\"status\":\"timeout\"") != std::string::npos);
        CHECK(r.lines.out[0].find("\"reason\":\"peer_offline\"") != std::string::npos);
    }
    CHECK_EQ(r.gateway.pending(), 0);

    // Online again: the first read asks, learns the id and serves locally.
    peerNode->setOnline(true);
    r.lines.out.clear();
    r.line.feed(env.data(), env.size());
    r.net.run();
    CHECK_EQ(r.lines.out.size(), 1u);
    if (!r.lines.out.empty()) {
        CHECK(r.lines.out[0].find("\"status\":\"ok\"") != std::string::npos);
        CHECK(r.lines.out[0].find("\"body\":3") != std::string::npos);
    }
    // Cached id, peer offline: still peer_offline, not the local value.
    peerNode->setOnline(false);
    r.lines.out.clear();
    r.line.feed(env.data(), env.size());
    CHECK_EQ(r.net.frames.size(), 0u);
    r.net.run();
    CHECK_EQ(r.lines.out.size(), 1u);
    if (!r.lines.out.empty()) {
        CHECK(r.lines.out[0].find("\"status\":\"timeout\"") != std::string::npos);
        CHECK(r.lines.out[0].find("\"reason\":\"peer_offline\"") != std::string::npos);
    }
    CHECK_EQ(r.gateway.pending(), 0);
}

TEST(remote_self_loopback_set_is_not_served_locally) {
    // Loopback is for reads only. A set to the gateway's own name relays as
    // before (serving it locally through handleNested would skip Api's
    // unsaved/writers hooks); the relay reaches the gateway again and applies.
    Rig r;
    tesser::Api peerApi;
    tesser::DatagramEndpoint peerEnd(&peerApi, tesser::TransportKind::NowTP, r.net.sender(addr(3)), r.net.clockFn());
    r.net.nodes.push_back({addr(3), &peerEnd});
    int led = 3;
    r.gateway.value("led", led);
    r.gateway.setDeviceId(addr(1).bytes);
    r.gatewayEnd.mountPeers(r.gateway.object("peers"));
    r.gatewayEnd.peerSeen(addr(3), "peerx", 0x1234);
    peerEnd.mountPeers(peerApi.object("peers"));
    peerEnd.peerSeen(addr(1), "gw", 0x5678);
    r.net.run();
    r.gatewayEnd.process();
    peerEnd.process();
    r.net.run();
    // Cache the gateway's id with a read.
    std::string env = "{\"id\":1,\"op\":\"get\",\"path\":\"/peers/peerx/peers/gw/led\"}\n";
    r.lines.out.clear();
    r.line.feed(env.data(), env.size());
    r.net.run();
    CHECK_EQ(r.lines.out.size(), 1u);
    // A set with the id cached relays to the peer (a frame carries it).
    r.lines.out.clear();
    std::string setenv = "{\"id\":2,\"op\":\"set\",\"path\":\"/peers/peerx/peers/gw/led\",\"body\":9}\n";
    r.line.feed(setenv.data(), setenv.size());
    bool relayed = false;
    for (const datagram_cases::Net::Frame& f : r.net.frames)
        if (f.text.find("\"op\":\"set\"") != std::string::npos && f.text.find("gw/led") != std::string::npos) relayed = true;
    CHECK(relayed);
    r.net.run();
    CHECK_EQ(r.lines.out.size(), 1u);
    if (!r.lines.out.empty()) {
        CHECK(r.lines.out[0].find("\"status\":\"ok\"") != std::string::npos);
        CHECK(r.lines.out[0].find("\"body\":9") != std::string::npos);
    }
    CHECK_EQ(cases::get(r.gateway, "/led").body, "9");
}

TEST(remote_self_loopback_sub_through_datagram_peer) {
    // A subscription coming in over a datagram link (the peer's id is all
    // the gateway sees of it): the parked ask keeps the peer's Subscriber
    // alive past EndpointServer's idle cleanup, the local subscription takes
    // the client's snapshot reply, and later changes reach it over the link.
    Rig r;
    tesser::Api peerApi;
    tesser::DatagramEndpoint peerEnd(&peerApi, tesser::TransportKind::NowTP, r.net.sender(addr(3)), r.net.clockFn());
    r.net.nodes.push_back({addr(3), &peerEnd});
    tesser::Api clientApi;
    tesser::DatagramEndpoint clientEnd(&clientApi, tesser::TransportKind::NowTP, r.net.sender(addr(4)), r.net.clockFn());
    r.net.nodes.push_back({addr(4), &clientEnd});
    clientApi.remote("gw", clientEnd, addr(1));
    int led = 3;
    r.gateway.value("led", led);
    r.gateway.setDeviceId(addr(1).bytes);
    r.gatewayEnd.mountPeers(r.gateway.object("peers"));
    r.gatewayEnd.peerSeen(addr(3), "peerx", 0x1234);
    peerEnd.mountPeers(peerApi.object("peers"));
    peerEnd.peerSeen(addr(1), "gw", 0x5678);
    r.net.run();
    r.gatewayEnd.process();
    peerEnd.process();
    r.net.run();

    subscription_cases::FakeSubscriber clientSub;
    tesser::Request req;
    req.op = tesser::Op::Subscribe;
    req.path = "/gw/peers/peerx/peers/gw/led";
    req.subscriber = &clientSub;
    req.client.access = tesser::Access::Admin;
    req.client.authenticated = true;
    WaitReply reply;
    std::shared_ptr<std::string> out = reply.out;
    clientApi.handle(req, reply);
    r.net.run();
    CHECK_EQ(*out, "3");
    CHECK_EQ(r.gateway.subscriptionCount(), 1u);
    CHECK_EQ(peerApi.subscriptionCount(), 0u);
    CHECK_EQ(clientApi.subscriptionCount(), 1u);

    cases::set(r.gateway, "/led", "4");
    r.gateway.poll(1000);
    r.net.run();
    CHECK_EQ(clientSub.messages.size(), 1u);
    if (!clientSub.messages.empty())
        CHECK_EQ(clientSub.last(), "{\"op\":\"change\",\"path\":\"/gw/peers/peerx/peers/gw/led\",\"body\":4}");

    // The gateway's endpoint holds the client's Subscriber: drop it while
    // the gateway's Api lives. Rig destroys the Api before the endpoint,
    // whose destructor would otherwise drop it through the destroyed Api's
    // mutex (macOS's libc++ aborts on that lock; glibc lets it pass).
    r.gatewayEnd.forgetAll(tesser::PeerLoss::Stopped);
    r.gatewayEnd.process();
    CHECK_EQ(r.gateway.subscriptionCount(), 0u);
}

TEST(remote_self_loopback_parked_sub_cancelled_when_client_drops) {
    // A subscribe parked on the ask is cancelled by dropSubscriber (the line
    // reset here): no pending slot is left, and the late ask answer doesn't
    // open a subscription for the gone client.
    Rig r;
    tesser::Api peerApi;
    tesser::DatagramEndpoint peerEnd(&peerApi, tesser::TransportKind::NowTP, r.net.sender(addr(3)), r.net.clockFn());
    r.net.nodes.push_back({addr(3), &peerEnd});
    int led = 3;
    r.gateway.value("led", led);
    r.gateway.setDeviceId(addr(1).bytes);
    r.gatewayEnd.mountPeers(r.gateway.object("peers"));
    r.gatewayEnd.peerSeen(addr(3), "peerx", 0x1234);
    peerEnd.mountPeers(peerApi.object("peers"));
    peerEnd.peerSeen(addr(1), "gw", 0x5678);
    r.net.run();
    r.gatewayEnd.process();
    peerEnd.process();
    r.net.run();

    r.lines.out.clear();
    std::string env = "{\"id\":2,\"op\":\"sub\",\"path\":\"/peers/peerx/peers/gw/led\"}\n";
    r.line.feed(env.data(), env.size());
    CHECK_EQ(r.gateway.pending(), 1);
    r.line.reset();
    CHECK_EQ(r.gateway.pending(), 0);
    r.net.run();
    CHECK_EQ(r.gateway.pending(), 0);
    CHECK_EQ(r.gateway.subscriptionCount(), 0u);
    CHECK_EQ(peerApi.subscriptionCount(), 0u);
}

TEST(remote_self_loopback_other_device_sub_watches_upstream) {
    // Subscribing another device mounted under the gateway's name serves the
    // snapshot and keeps watching upstream: later changes reach the client.
    Rig r;
    tesser::Api peerApi;
    tesser::DatagramEndpoint peerEnd(&peerApi, tesser::TransportKind::NowTP, r.net.sender(addr(3)), r.net.clockFn());
    r.net.nodes.push_back({addr(3), &peerEnd});
    tesser::Api otherApi;
    int otherLed = 7;
    otherApi.value("led", otherLed);
    tesser::DatagramEndpoint otherEnd(&otherApi, tesser::TransportKind::NowTP, r.net.sender(addr(4)), r.net.clockFn());
    r.net.nodes.push_back({addr(4), &otherEnd});
    int led = 3;
    r.gateway.value("led", led);
    r.gateway.setDeviceId(addr(1).bytes);
    r.gatewayEnd.mountPeers(r.gateway.object("peers"));
    r.gatewayEnd.peerSeen(addr(3), "peerx", 0x1234);
    peerEnd.mountPeers(peerApi.object("peers"));
    peerEnd.peerSeen(addr(4), "gw", 0x9999);
    peerEnd.peerSeen(addr(1), "gw", 0x5678);
    r.net.run();
    r.gatewayEnd.process();
    peerEnd.process();
    r.net.run();

    subscription_cases::FakeSubscriber client;
    CHECK_EQ(subscribeWaiting(r, &client, "/peers/peerx/peers/gw/led"), "7");
    CHECK_EQ(r.gateway.subscriptionCount(), 1u);
    cases::set(otherApi, "/led", "8");
    otherApi.poll(1000);
    r.net.run();
    CHECK_EQ(client.messages.size(), 1u);
    if (!client.messages.empty())
        CHECK_EQ(client.last(), "{\"op\":\"change\",\"path\":\"/peers/peerx/peers/gw/led\",\"body\":8}");
}

// A relayed change a client couldn't take is gone (nothing sends it again):
// "overflow" goes with the next change of the same subscription, not only
// with whatever the client gets next, whose path doesn't cover it.
TEST(remote_lost_change_flagged_on_its_path) {
    Rig r;
    subscription_cases::FakeSubscriber sub;
    subscribeWaiting(r, &sub, "/kitchen/lamp");
    subscription_cases::request(r.gateway, &sub, tesser::Op::Subscribe, "/");
    auto change = [&](const char* path, const char* value, uint32_t at) {
        cases::set(r.device.api, path, value);
        r.device.api.poll(at);
        r.net.run();
    };
    sub.failNext = 1;
    change("/lamp/on", "true", 1000);
    cases::set(r.gateway, "/local", "2");
    r.gateway.poll(1000);
    CHECK(sub.last().find("\"local\":2") != std::string::npos);
    CHECK(sub.last().find("\"overflow\":true") != std::string::npos);
    change("/lamp/brightness", "42", 2000);
    CHECK_EQ(sub.last(), "{\"op\":\"change\",\"path\":\"/kitchen/lamp\",\"body\":{\"brightness\":42},\"overflow\":true}");
    change("/lamp/brightness", "43", 3000);
    CHECK_EQ(sub.last(), "{\"op\":\"change\",\"path\":\"/kitchen/lamp\",\"body\":{\"brightness\":43}}");
    r.gateway.dropSubscriber(&sub);
}

// A renewal ends the old subscription, then takes it again. With the
// endpoint's calls all but one in use (peers slow to answer), the unsubscribe
// went and the subscribe didn't: the device had no subscription left, and the
// gateway, not knowing, only tried again 30 s later.
TEST(remote_renewal_cut_short_goes_again_soon) {
    Rig r;
    CHECK(r.ask("{\"id\":1,\"op\":\"sub\",\"path\":\"/kitchen/lamp\"}").find("\"ok\"") != std::string::npos);
    r.net.clock += 29000;
    r.net.run();
    size_t others = tesser::DatagramEndpoint::Options().maxCalls - 1;
    for (size_t i = 0; i < others; i++) {
        CHECK(r.gatewayEnd.request(addr(9), tesser::Op::Get, "/", "", [](Status, JsonVariantConst) {},
                                   tesser::Query(), 1500));
    }
    r.net.clock += 1000;
    r.net.run();
    CHECK_EQ(r.device.api.subscriptionCount(), 0u);  // the unsubscribe alone
    cases::set(r.device.api, "/lamp/brightness", "42");
    r.device.api.poll(1000);
    r.lines.out.clear();
    r.net.clock += 2000;
    r.net.run();
    CHECK_EQ(r.device.api.subscriptionCount(), 1u);
    CHECK_EQ(r.lines.out.size(), 1u);
    if (!r.lines.out.empty()) CHECK(r.lines.out[0].find("\"brightness\":42") != std::string::npos);
}

// The mirror's likewise: a renewal the device doesn't answer has ended its
// old subscription, so it goes again in 2 s though there is a copy.
TEST(remote_mirror_failed_renewal_goes_again_soon) {
    Rig r;
    r.kitchen.mirror(0, 30000);
    r.net.run();
    CHECK(r.kitchen.hasCopy());
    CHECK_EQ(r.device.api.subscriptionCount(), 1u);
    r.net.clock += 30000;
    r.gatewayEnd.process();
    // The unsubscribe arrives, the subscribe is lost.
    CHECK_EQ(r.net.frames.size(), 2u);
    if (r.net.frames.size() == 2) r.net.frames.pop_back();
    r.net.run();
    CHECK_EQ(r.device.api.subscriptionCount(), 0u);
    r.net.clock += 3000;  // its timeout
    r.net.run();
    r.net.clock += 2000;
    r.net.run();
    CHECK_EQ(r.device.api.subscriptionCount(), 1u);
}

// A device that restarted, too quickly for the gateway to notice, holds none
// of its subscriptions. Followed without the state, there is no copy to
// compare at the renewal: the unsubscribe that goes before it, which found
// nothing, tells of the gap, and the subscriber is told to read again.
TEST(remote_blind_renewal_after_a_restart) {
    Rig r;
    r.device.api.config().maxResponse = 100;  // the state doesn't fit
    CHECK_EQ(r.ask("{\"id\":1,\"op\":\"sub\",\"path\":\"/kitchen\",\"snapshot\":false}"),
             "{\"id\":1,\"status\":\"ok\",\"body\":null}");
    r.deviceEnd.forgetPeer(addr(1));  // as a restart does
    r.deviceEnd.process();
    CHECK_EQ(r.device.api.subscriptionCount(), 0u);
    cases::set(r.device.api, "/lamp/on", "true");  // nobody hears of it
    r.device.api.poll(1000);
    r.net.run();
    r.net.clock += 30000;
    r.net.run();
    CHECK_EQ(r.device.api.subscriptionCount(), 1u);
    r.lines.out.clear();
    cases::set(r.device.api, "/lamp/brightness", "42");
    r.device.api.poll(2000);
    r.net.run();
    CHECK_EQ(r.lines.out.size(), 1u);
    if (!r.lines.out.empty()) {
        CHECK_EQ(r.lines.out[0],
                 "{\"op\":\"change\",\"path\":\"/kitchen\",\"body\":{\"lamp\":{\"brightness\":42}},\"overflow\":true}");
    }
}

// A device the gateway forgot (it restarted, or was silent too long) has
// forgotten its subscriptions, or is about to: they are taken again once it
// is back, not at the next renewal, up to 30 s later.
TEST(remote_renewed_once_a_lost_peer_is_back) {
    Rig r;
    CHECK(r.ask("{\"id\":1,\"op\":\"sub\",\"path\":\"/kitchen/lamp\"}").find("\"ok\"") != std::string::npos);
    r.net.clock += 5000;
    r.net.run();
    r.deviceEnd.forgetPeer(addr(1));
    r.deviceEnd.process();
    cases::set(r.device.api, "/lamp/brightness", "42");
    r.device.api.poll(1000);
    r.gatewayEnd.forgetPeer(addr(2), tesser::PeerLoss::Restarted);
    r.gatewayEnd.peerSeen(addr(2), "kitchen", 1);
    r.lines.out.clear();
    r.net.run();
    CHECK_EQ(r.device.api.subscriptionCount(), 1u);
    CHECK_EQ(r.lines.out.size(), 1u);
    if (!r.lines.out.empty()) CHECK(r.lines.out[0].find("\"brightness\":42") != std::string::npos);
}

// Renewals of what a page follows on a device that is away take two calls
// each, for as long as it is away: four of them held all the endpoint's
// calls, and a gateway's other devices were answered busy (unreachable).
TEST(remote_offline_peer_leaves_calls_to_others) {
    Rig r;
    int id = 1;
    for (const char* p : {"/kitchen/lamp", "/kitchen/config", "/kitchen/button", "/kitchen"}) {
        CHECK(r.ask("{\"id\":" + std::to_string(id++) + ",\"op\":\"sub\",\"path\":\"" + p + "\"}").find("\"ok\"") !=
              std::string::npos);
    }
    r.net.setLinkDown(addr(1), addr(2), true);
    r.gatewayEnd.forgetPeer(addr(2));
    size_t most = 0;
    for (int s = 0; s < 60; s++) {
        r.net.clock += 1000;
        r.net.run();
        if (r.gatewayEnd.pendingCalls() > most) most = r.gatewayEnd.pendingCalls();
    }
    // A probe, and one renewal's two.
    CHECK(most <= 3);
    // Back: every one is taken again at once.
    r.net.setLinkDown(addr(1), addr(2), false);
    r.deviceEnd.forgetPeer(addr(1));
    r.deviceEnd.process();
    r.net.clock += 3000;
    r.net.run();
    r.gatewayEnd.peerSeen(addr(2), "kitchen", 1);
    r.net.run();
    r.net.clock += 2000;
    r.net.run();
    CHECK_EQ(r.device.api.subscriptionCount(), 4u);
}

TEST(remote_renewals_are_deadlines) {
    Rig r;
    constexpr uint32_t none = 1000000;
    auto next = [&] {
        tesser::Deadline at(r.net.clock);
        r.kitchen.nextTick(r.gatewayEnd, at);
        return at.delay(none);
    };
    r.net.run();
    r.gatewayEnd.process();
    CHECK_EQ(next(), none);
    // A forwarded subscription: renewed every 30 s.
    CHECK(r.ask("{\"id\":1,\"op\":\"sub\",\"path\":\"/kitchen/lamp\",\"keys\":\"on\"}").find("\"ok\"") != std::string::npos);
    CHECK_EQ(next(), 30000u);
    r.net.clock += 1000;
    CHECK_EQ(next(), 29000u);
    // A mirror: at once, then after refreshMs, which the subscription now
    // goes by too, a second old.
    r.kitchen.mirror(0, 20000);
    CHECK_EQ(next(), 0u);
    r.gatewayEnd.process();
    r.net.run();
    CHECK(r.kitchen.hasCopy());
    CHECK_EQ(next(), 19000u);
    r.net.clock += 19000;
    r.gatewayEnd.process();
    r.net.run();
    CHECK_EQ(next(), 1000u);  // the mirror's
}

// Host-only: the same reason as udp_worker_serves_while_the_api_is_used
// (udp_cases.h) — on target a std::thread gets a 3 KB stack, which case code
// doesn't fit.
#if !defined(ESP_PLATFORM)
TEST(remote_worker_serves_while_the_api_is_used) {
    // On target a gateway's remote worker task runs the link
    // (DatagramEndpoint::process()/nextTick(): queued messages, call
    // timeouts, remote nodes' timers) on its own, while the application task
    // uses the gateway's Api: forwarded gets, sets and subscriptions reach
    // the device's tree through the worker, and local sets and reads go on
    // meanwhile. The suite drove the worker and the Api from one thread only
    // (the Rig fixture is synchronous; remote_renewals_are_deadlines above).
    // Here one thread does the worker's work — delivering and processing both
    // endpoints, the answers, renewals and peers' online state — while the
    // main thread sets, reads and subscribes on the gateway's Api under
    // ThreadSanitizer: no race between the link's state and the Api's.
    Rig r;
    std::atomic<bool> mainDone{false};
    std::atomic<bool> workerDone{false};
    std::thread worker([&] {
        auto limit = std::chrono::steady_clock::now() + std::chrono::seconds(10);
        while (!mainDone.load() && std::chrono::steady_clock::now() < limit) {
            r.net.run();  // the worker's work: deliver, process both endpoints
            r.device.api.poll();  // the device's task: flush its changes, as poll() does on target
            tesser::Deadline d(r.net.clock);
            r.gatewayEnd.nextTick(d);  // its timers: renewals, mirrors, call timeouts
            r.deviceEnd.nextTick(d);
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
        workerDone = true;
    });
    // The application's task meanwhile: a subscription open below a remote
    // node (it waits for the worker to deliver the snapshot), then local
    // sets and reads, a forwarded set of the device's lamp and a forwarded
    // get of a stable leaf — every remote op answered by the worker. Bounded
    // by the 5 s deadline should the worker hang, as
    // udp_worker_serves_while_the_api_is_used is.
    std::vector<std::string> lines;
    std::mutex linesMutex;  // the stream's callback runs on the worker's thread
    std::atomic<int> notified{0};
    tesser::StreamSubscriber stream(r.gateway, [&](const tesser::StreamSubscriber::Piece& piece) {
        {
            std::lock_guard<std::mutex> guard(linesMutex);
            lines.push_back(piece.str());
        }
        notified++;
        return true;
    });
    tesser::Request sub;
    sub.path = "/kitchen/lamp";
    sub.query.keys = "on";
    tesser::StringReply openError;
    auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
    CHECK_EQ(stream.open(sub, openError), Status::Ok);
    // The snapshot arrives before the worker's thread has finished the
    // open's forwarded subscription call, so pending() may still be 1:
    // wait for it to drop to 0, so the polls below wait for their own call.
    while (r.gateway.pending() > 0 && std::chrono::steady_clock::now() < deadline) {
        std::this_thread::yield();
    }
    CHECK_EQ(r.gateway.pending(), 0);
    int mainBad = 0;
    for (int k = 1; k <= 10 && std::chrono::steady_clock::now() < deadline; k++) {
        // The gateway's own tree: no worker involved.
        cases::set(r.gateway, "/local", std::to_string(k).c_str());
        auto lr = cases::get(r.gateway, "/local");
        if (lr.status != Status::Ok || lr.body != std::to_string(k)) mainBad++;
        // A forwarded set of the device's lamp, alternating: every set
        // changes the value, so the subscription hears it.
        bool on = (k % 2) == 1;
        JsonDocument doc;
        doc = on;
        WaitReply sr;
        tesser::Request sreq;
        sreq.op = tesser::Op::Set;
        sreq.path = "/kitchen/lamp/on";
        sreq.body = doc.as<JsonVariantConst>();
        sreq.client.access = tesser::Access::Admin;
        sreq.client.authenticated = true;
        r.gateway.handle(sreq, sr);
        // The answer lands on the worker's thread and pending() drops to 0
        // after it wrote (Forwarded::finish, remote.cpp), so reading out
        // once it is 0 is ordered.
        while (r.gateway.pending() > 0 && std::chrono::steady_clock::now() < deadline) {
            std::this_thread::yield();
        }
        if (*sr.out != (on ? "true" : "false")) mainBad++;
        // A forwarded get of a stable leaf.
        WaitReply gr;
        tesser::Request greq;
        greq.op = tesser::Op::Get;
        greq.path = "/kitchen/sensors/serial";
        greq.client.access = tesser::Access::Admin;
        greq.client.authenticated = true;
        r.gateway.handle(greq, gr);
        while (r.gateway.pending() > 0 && std::chrono::steady_clock::now() < deadline) {
            std::this_thread::yield();
        }
        if (*gr.out != "4242") mainBad++;  // the device's serial
        // The change the set caused, answered through the worker: the
        // snapshot plus one change per set, in order.
        while (notified.load() < k + 1 && std::chrono::steady_clock::now() < deadline) {
            std::this_thread::yield();
        }
        if (notified.load() < k + 1) mainBad++;
    }
    mainDone = true;
    worker.join();
    CHECK(workerDone.load());
    CHECK_EQ(mainBad, 0);
    {
        std::lock_guard<std::mutex> guard(linesMutex);
        CHECK_EQ(lines.size(), 11u);  // the snapshot and the ten changes
        if (!lines.empty()) {
            CHECK_EQ(lines[0], "{\"op\":\"change\",\"path\":\"/kitchen/lamp\",\"body\":{\"on\":false}}\n");
        }
        for (size_t i = 1; i <= 10 && i < lines.size(); i++) {
            bool on = (i % 2) == 1;
            CHECK_EQ(lines[i], std::string("{\"op\":\"change\",\"path\":\"/kitchen/lamp\",\"body\":{\"on\":") +
                                   (on ? "true" : "false") + "}}\n");
        }
    }
}
// Host-only: the same reason as remote_worker_serves_while_the_api_is_used
// above — on target a std::thread gets a 3 KB stack, which case code doesn't
// fit.
//
// Scenario (card tsan-remote-renewals): a worker thread advances net.clock
// atomically (+100 ms per loop) while the main thread holds a forwarded
// subscription — a StreamSubscriber open on /kitchen/lamp — and does local
// sets and reads and forwarded gets. After 30 s of clock the gateway renews
// the upstream subscription: observable through RemoteNode::nextTick's delay
// going back to 30000 (remote_renewals_are_deadlines above) and the device
// endpoint's stats().requests. The link then stops hearing the device (as
// NowTP's discovery does: linkLost), and the advancing clock carries past
// the loss grace (kLossGraceMs), so the deferred loss matures and the peer
// is dropped: forwarded gets then answer Status::Timeout "peer offline"
// (RemoteNode::forward's !online() branch, remote.cpp) instead of hanging.
// The advance carries to the route's next probe, whose reply puts the route
// back; the case then ceases the advance and the gets succeed again. Every
// wait bounded, as in the first case.
TEST(remote_worker_renews_and_peer_goes_offline_while_the_api_is_used) {
    // On target a gateway's remote worker task runs the link
    // (DatagramEndpoint::process()/nextTick(): queued messages, call
    // timeouts, remote nodes' timers — the forwarded subscriptions' renewals
    // and the routes' probes) on its own, while the application task uses
    // the gateway's Api. The suite drove the worker and the Api from one
    // thread only (the Rig fixture is synchronous; remote_renewals_are_deadlines
    // above). Here one thread does the worker's work and advances the link's
    // clock (+100 ms per loop, atomically) while the main thread holds a
    // forwarded subscription and does local sets and reads and forwarded gets
    // on the gateway's Api under ThreadSanitizer: the renewals fire, and the
    // peer goes offline and comes back while the two race.
    Rig r;
    std::atomic<bool> mainDone{false};
    std::atomic<bool> workerDone{false};
    std::atomic<bool> advancing{true};  // the worker advances the clock until the case ceases it
    std::thread worker([&] {
        auto limit = std::chrono::steady_clock::now() + std::chrono::seconds(60);
        while (!mainDone.load() && std::chrono::steady_clock::now() < limit) {
            r.net.run();  // the worker's work: deliver, process both endpoints
            r.device.api.poll();  // the device's task: flush its changes, as poll() does on target
            if (advancing.load()) r.net.clock += 100;  // the clock the renewals and probes go by
            tesser::Deadline d(r.net.clock);
            r.gatewayEnd.nextTick(d);  // its timers: renewals, probes, call timeouts
            r.deviceEnd.nextTick(d);
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
        workerDone = true;
    });
    // The application's task meanwhile: a subscription open below the remote
    // node (it waits for the worker to deliver the snapshot), held through
    // the case, then local sets and reads and forwarded gets — every remote
    // op answered by the worker. Bounded by the 20 s deadline should the
    // worker hang, as udp_worker_serves_while_the_api_is_used is.
    std::vector<std::string> lines;
    std::mutex linesMutex;  // the stream's callback runs on the worker's thread
    std::atomic<int> notified{0};
    tesser::StreamSubscriber stream(r.gateway, [&](const tesser::StreamSubscriber::Piece& piece) {
        {
            std::lock_guard<std::mutex> guard(linesMutex);
            lines.push_back(piece.str());
        }
        notified++;
        return true;
    });
    tesser::Request sub;
    sub.path = "/kitchen/lamp";
    sub.query.keys = "on";
    tesser::StringReply openError;
    auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(20);
    CHECK_EQ(stream.open(sub, openError), Status::Ok);
    // The snapshot arrives before the worker's thread has finished the
    // open's forwarded subscription call, so pending() may still be 1:
    // wait for it to drop to 0, so the polls below wait for their own call.
    while (r.gateway.pending() > 0 && std::chrono::steady_clock::now() < deadline) {
        std::this_thread::yield();
    }
    CHECK_EQ(r.gateway.pending(), 0);
    const uint32_t openedAt = r.net.clock.load();
    // A forwarded get of a stable leaf: the answer lands on the worker's
    // thread and pending() drops to 0 after it wrote (Forwarded::finish,
    // remote.cpp), so reading out once it is 0 is ordered.
    auto forwardedGet = [&](std::string& out) {
        WaitReply gr;
        tesser::Request greq;
        greq.op = tesser::Op::Get;
        greq.path = "/kitchen/sensors/serial";
        greq.client.access = tesser::Access::Admin;
        greq.client.authenticated = true;
        r.gateway.handle(greq, gr);
        auto d = std::chrono::steady_clock::now() + std::chrono::seconds(5);
        while (r.gateway.pending() > 0 && std::chrono::steady_clock::now() < d) {
            std::this_thread::yield();
        }
        out = *gr.out;
    };
    // Local sets and reads of the gateway's own tree (no worker involved)
    // and forwarded gets, until the clock is a second short of the
    // subscription's 30 s — the renewal's due.
    int mainBad = 0;
    for (int k = 1; r.net.clock.load() < openedAt + 29000 && std::chrono::steady_clock::now() < deadline; k++) {
        cases::set(r.gateway, "/local", std::to_string(k).c_str());
        auto lr = cases::get(r.gateway, "/local");
        if (lr.status != Status::Ok || lr.body != std::to_string(k)) mainBad++;
        std::string out;
        forwardedGet(out);
        if (out != "4242") mainBad++;  // the device's serial
    }
    CHECK_EQ(mainBad, 0);
    // The renewal: the clock carries 30 s past the open and the gateway
    // renews the upstream subscription (UpstreamCache::renew, every
    // refreshMs: the Unsubscribe and the Subscribe go to the device).
    // Observable through RemoteNode::nextTick's delay going back to 30000
    // (remote_renewals_are_deadlines pins it; before the renewal the delay
    // counts down to 0, and nextProbe adds nothing while the route is
    // online) and the device endpoint's stats().requests: the renewal's
    // requests arriving there, with nothing else crossing the link meanwhile.
    const uint32_t requestsBase = r.deviceEnd.stats().requests;
    bool renewed = false;
    auto renewDeadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
    while (!renewed && std::chrono::steady_clock::now() < renewDeadline) {
        tesser::Deadline at(r.net.clock);
        r.kitchen.nextTick(r.gatewayEnd, at);
        renewed = at.delay(1000000) >= 29000u;
        if (!renewed) std::this_thread::yield();
    }
    CHECK(renewed);
    bool grew = false;
    auto grewDeadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
    while (!grew && std::chrono::steady_clock::now() < grewDeadline) {
        grew = r.deviceEnd.stats().requests > requestsBase;
        if (!grew) std::this_thread::yield();
    }
    CHECK(grew);
    // The loss: the link stops hearing the device — as NowTP's discovery
    // does when it loses a peer (DatagramEndpoint::linkLost) — and the
    // worker's advancing clock carries past the loss grace (kLossGraceMs):
    // the deferred loss matures and dropDeferred() drops the peer
    // (deferLoss/dropDeferred, datagram_peers.cpp).
    //
    // The window the node shows offline is between the drop and the route's
    // first probe's answer (any answer from the device puts it back). The
    // drop happens kLossGraceMs after the device was last heard; the probe
    // is due one probeMs after the loss marks the route down. Letting the
    // clock carry kStaleMs first — nothing crossing the link meanwhile, so
    // the last answer goes stale within the grace — the drop precedes the
    // probe's due by kStaleMs and the window is kStaleMs of clock wide
    // instead of a single worker loop.
    const uint32_t kStaleMs = 3000;
    uint32_t staleUntil = r.net.clock.load() + kStaleMs;
    bool staleReached = false;
    auto staleDeadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
    while (!staleReached && std::chrono::steady_clock::now() < staleDeadline) {
        staleReached = r.net.clock.load() >= staleUntil;  // the worker kept advancing
        if (!staleReached) std::this_thread::yield();
    }
    CHECK(staleReached);
    r.gatewayEnd.linkLost(addr(2));
    bool dropped = false;
    auto dropDeadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
    while (!dropped && std::chrono::steady_clock::now() < dropDeadline) {
        // lossPending cleared and the node offline: the grace elapsed on
        // the advancing clock and the peer was dropped — a state neither
        // the deferred loss nor the probe's answer leaves.
        dropped = !r.kitchen.online() && !r.gatewayEnd.lossPending(addr(2));
        if (!dropped) std::this_thread::yield();
    }
    CHECK(dropped);
    // A forwarded get now answers at once — the gateway knows the peer is
    // gone (RemoteNode::forward's !online() branch, remote.cpp) — instead
    // of hanging on a call the peer will never answer: nothing is sent and
    // no pending slot is held.
    {
        WaitReply gr;
        tesser::Request greq;
        greq.op = tesser::Op::Get;
        greq.path = "/kitchen/sensors/serial";
        greq.client.access = tesser::Access::Admin;
        greq.client.authenticated = true;
        r.gateway.handle(greq, gr);
        CHECK_EQ(r.gateway.pending(), 0);  // answered at once: nothing was sent
        const std::string out = *gr.out;
        CHECK(out.find("\"error\":\"timeout\"") != std::string::npos);
        CHECK(out.find("\"reason\":\"peer_offline\"") != std::string::npos);
        CHECK(out.find("\"message\":\"peer offline\"") != std::string::npos);
    }
    // Back: the advancing clock carries to the route's first probe — due
    // one probeMs after the loss marked the route down (dueProbes,
    // remote_routes.cpp) — and the device's answer to it puts the route
    // back. Then the case ceases the advance and the gets succeed again,
    // and stay succeeding with the clock no longer running.
    bool back = false;
    auto backDeadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
    while (!back && std::chrono::steady_clock::now() < backDeadline) {
        back = r.kitchen.online();
        if (!back) std::this_thread::yield();
    }
    CHECK(back);
    advancing = false;
    for (int k = 0; k < 3 && std::chrono::steady_clock::now() < deadline; k++) {
        std::string out;
        forwardedGet(out);
        CHECK_EQ(out, "4242");
    }
    mainDone = true;
    worker.join();
    CHECK(workerDone.load());
}
#endif  // !ESP_PLATFORM: a std::thread's 3 KB stack cannot hold case code

}  // namespace remote_cases
