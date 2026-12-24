// A fragmented heap without PSRAM: large replies and notifications are
// refused, or put off, instead of aborting the device.
#pragma once

#include <string>

#include "core_cases.h"
#include "remote_cases.h"
#include "subscription_cases.h"
#include "udp_cases.h"

namespace memory_cases {

using tesser::Status;

inline size_t g_largest = SIZE_MAX;
inline size_t probe() { return g_largest; }
inline size_t g_free = SIZE_MAX;
inline size_t freeProbe() { return g_free; }

// A chip without PSRAM, whatever this one has, while it lives (and any
// other lives); budget_cases::Psram, made after it, gives one PSRAM.
inline int g_noPsram = 0;
struct NoPsram {
    NoPsram() {
        g_noPsram++;
        tesser::setPsramProbe([] { return false; });
    }
    ~NoPsram() {
        if (--g_noPsram == 0) tesser::setPsramProbe(nullptr);
    }
    NoPsram(const NoPsram&) = delete;
    NoPsram& operator=(const NoPsram&) = delete;
};

// A heap floor and the free heap the library sees; restored after.
struct Floor {
    NoPsram noPsram;
    size_t before = tesser::heapFloor();
    Floor(size_t floor, size_t free) {
        g_free = free;
        tesser::setFreeHeapProbe(&freeProbe);
        tesser::setHeapFloor(floor);
    }
    ~Floor() {
        tesser::setFreeHeapProbe(nullptr);
        tesser::setHeapFloor(before);  // the device's own, on target
    }
    void free(size_t bytes) { g_free = bytes; }
};

// Sets the largest free block the library sees, and restores the platform's.
struct Heap {
    NoPsram noPsram;
    explicit Heap(size_t largest) {
        g_largest = largest;
        tesser::setLargestFreeBlockProbe(&probe);
    }
    ~Heap() { tesser::setLargestFreeBlockProbe(nullptr); }
    void set(size_t largest) { g_largest = largest; }
};

TEST(memory_reply_refused_when_heap_is_short) {
    udp_cases::Pair p;
    std::string big(3000, 'x');
    p.dev.api.value("big", big);
    Heap heap(10000);
    // Room for the reply (grown by half again at a time), a copy and
    // headroom: it goes.
    udp_cases::Result r = p.call(tesser::Op::Get, "/big");
    CHECK_EQ(r.status, Status::Ok);
    CHECK_EQ(r.body.size(), 3002u);
    // Not enough: "busy", not an abort, and small replies still go.
    heap.set(5000);
    r = p.call(tesser::Op::Get, "/big");
    CHECK_EQ(r.status, Status::Busy);
    CHECK_EQ(r.body, "{\"error\":\"busy\",\"reason\":\"low_memory\",\"path\":\"/big\",\"message\":\"not enough memory for the response\"}");
    CHECK_EQ(p.call(tesser::Op::Get, "/lamp/on").body, "false");
    // Replies under 1 KB aren't checked at all.
    heap.set(0);
    CHECK_EQ(p.call(tesser::Op::Get, "/lamp/brightness").body, "128");
}

// A largest-free-block probe that counts the calls, and the block it
// reports: growFor() walks the heap once per call, so the count says how
// much a reply's growth churned (the case below). Restored after.
inline size_t g_countedLargest = SIZE_MAX;
inline size_t g_largestCalls = 0;
inline size_t countedProbe() {
    g_largestCalls++;
    return g_countedLargest;
}
struct CountedHeap {
    NoPsram noPsram;
    explicit CountedHeap(size_t largest) {
        g_countedLargest = largest;
        g_largestCalls = 0;
        tesser::setLargestFreeBlockProbe(&countedProbe);
    }
    ~CountedHeap() { tesser::setLargestFreeBlockProbe(nullptr); }
};

// A free-heap probe that counts its calls, as CountedHeap does for the
// largest block: growFor()'s check for a buffer under 256 bytes asks
// freeHeap() once per growth (and the accountant once per growth past
// 256), so the count says how much a reply's growth churned the heap (the
// case below). Restored after.
inline size_t g_freeCalls = 0;
inline size_t countedFreeProbe() {
    g_freeCalls++;
    return 100000;
}
struct CountedFree {
    NoPsram noPsram;
    CountedFree() {
        g_freeCalls = 0;
        tesser::setFreeHeapProbe(&countedFreeProbe);
    }
    ~CountedFree() { tesser::setFreeHeapProbe(nullptr); }
};

TEST(memory_growfor_exact_churn) {
    // A buffer short of the 1.5x growth jumps once, not once per write:
    // when the half doesn't fit but the need does, growFor() takes exactly
    // the need, so every write past it walks the heap, reserves and copies
    // the whole buffer again. Measured on the host with the probes below
    // (largest block 7,000, free heap 100 KB, floor 8,192): a reply of
    // nearly its final size (an Api with 300 int values v0..v299, GET /)
    // made 443 largestFreeBlock() calls and 231 allocations, where with
    // room it is 4 calls and 13. The middle capacity growFor() tries
    // (the largest the block allows, clamped to [need, grown]) ends the
    // churn; the call count is its measurable part.
    CountedHeap heap(7000);
    Floor floor(8192, 100000);
    cases::Resp r;
    {
        std::vector<int> values(300);
        std::vector<std::string> names;
        names.reserve(300);  // the names outlive the API, which keeps them
        tesser::Api api;
        for (int i = 0; i < 300; i++) {
            values[i] = i;
            names.push_back("v" + std::to_string(i));
            api.value(names.back().c_str(), values[i]);
        }
        r = cases::request(api, tesser::Op::Get, "/");
    }
    printf("memory_growfor_exact_churn: status=%d body=%u bytes, %u largestFreeBlock calls\n",
           (int)r.status, (unsigned)r.body.size(), (unsigned)g_largestCalls);
    // The reply went out one way or the other, and the growth was really
    // attempted (not a pass on an empty count)...
    CHECK(r.status == Status::Ok || r.status == Status::Busy);
    CHECK(g_largestCalls >= 1);
    // ...that did not churn: at most 10 heap walks for the whole reply.
    CHECK(g_largestCalls <= 10);
}

TEST(memory_growfor_first_growth_floors) {
    // A guarded buffer's first growth takes 128 bytes, not the inline
    // buffer's half again (15 -> 22 -> 33 -> ... -> 244): every growth
    // under 256 bytes asks freeHeap() once and allocates, so the steps up
    // to 256 cost more heap walks and copies than one block. Measured on
    // the host with the probe above, a GET of a 260-byte object (31 int
    // values v0..v30) through StringReply: 7 freeHeap() calls before the
    // floor, 3 after. On TesserKIT's tree, measured the same way: a get of
    // /sys/status 7 -> 3 allocations (961 -> 611 B allocated), a change
    // notification with 16 subscribers 67 -> 17.6 per change (4,251 ->
    // 2,148 B), a whole-tree get 17 -> 13.
    CountedFree counted;
    cases::Resp r;
    {
        std::vector<int> values(31);
        std::vector<std::string> names;
        names.reserve(31);  // the names outlive the API, which keeps them
        tesser::Api api;
        for (int i = 0; i < 31; i++) {
            values[i] = i;
            names.push_back("v" + std::to_string(i));
            api.value(names.back().c_str(), values[i]);
        }
        r = cases::request(api, tesser::Op::Get, "/");
    }
    printf("memory_growfor_first_growth_floors: status=%d body=%u bytes, %u freeHeap calls\n",
           (int)r.status, (unsigned)r.body.size(), (unsigned)g_freeCalls);
    CHECK_EQ(r.status, Status::Ok);
    CHECK(r.body.size() > 244);  // past the last under-256 growth step
    // The steps from the inline buffer to 256 are gone: the reply grows
    // 128, 192, then past the small check in one reservation.
    CHECK(g_freeCalls <= 4);
}

TEST(memory_growfor_reply_fits_at_9000) {
    // The same reply at a 9,000-byte block still goes out whole: the middle
    // capacity must not refuse what fits today (the need stays the last
    // resort, and fits() still has the last word). At 9,000 the 1.5x growths
    // all fit the block, so the reply grows the old way and completes.
    Heap heap(9000);
    Floor floor(8192, 100000);
    cases::Resp r;
    {
        std::vector<int> values(300);
        std::vector<std::string> names;
        names.reserve(300);  // the names outlive the API, which keeps them
        tesser::Api api;
        for (int i = 0; i < 300; i++) {
            values[i] = i;
            names.push_back("v" + std::to_string(i));
            api.value(names.back().c_str(), values[i]);
        }
        r = cases::request(api, tesser::Op::Get, "/");
    }
    printf("memory_growfor_reply_fits_at_9000: status=%d body=%u bytes\n",
           (int)r.status, (unsigned)r.body.size());
    CHECK_EQ(r.status, Status::Ok);
    // The whole reply, not the busy error: the last value is there.
    CHECK(r.body.find("\"v299\":299") != std::string::npos);
}

TEST(memory_notification_waits_for_room) {
    cases::Device d;
    std::string big(3000, 'x');
    auto& bigNode = d.api.value("big", big);
    subscription_cases::FakeSubscriber sub;
    CHECK_EQ(subscription_cases::subscribe(d.api, &sub, "/", cases::keys("big,lamp")).status, Status::Ok);
    Heap heap(5000);
    big.assign(3000, 'y');
    bigNode.changed();
    d.api.poll(100);
    CHECK(sub.messages.empty());  // put off
    d.lamp.brightness = 7;
    d.api.changed("/lamp/brightness");
    d.api.poll(200);
    CHECK(sub.messages.empty());
    // Room again: one notification with both changes.
    heap.set(SIZE_MAX);
    d.api.poll(300);
    CHECK_EQ(sub.messages.size(), 1u);
    CHECK(sub.last().find("yyyy") != std::string::npos);
    CHECK(sub.last().find("\"overflow\"") == std::string::npos);
}

TEST(memory_notification_backs_off) {
    // A notification the heap can't hold isn't built again at every poll()
    // (every 10 ms on target) while it can't go: the wait doubles, from
    // 50 ms. Measured on DEVKIT-R1 before this: a 5-6 KB change
    // notification rebuilt and refused every 10 ms. After the fourth try an
    // empty patch with "overflow" goes instead (next case).
    cases::Device d;
    std::string big(3000, 'x');
    auto& bigNode = d.api.value("big", big);
    subscription_cases::FakeSubscriber sub;
    CHECK_EQ(subscription_cases::subscribe(d.api, &sub, "/", cases::keys("big")).status, Status::Ok);
    uint32_t tries = 0;
    {
        Floor floor(8000, 9000);
        big.assign(3000, 'y');
        bigNode.changed();
        uint32_t before = tesser::memoryBudget().refused();
        for (uint32_t t = 1000; t < 1350; t += 10) d.api.poll(t);
        CHECK(sub.messages.empty());
        for (uint32_t t = 1350; t <= 11000; t += 10) d.api.poll(t);
        tries = tesser::memoryBudget().refused() - before;
    }
    // 1000, 1050, 1150, 1350: 4, not 1001; then nothing more is built.
    CHECK_EQ(tries, 4u);
    CHECK_EQ(sub.messages.size(), 1u);
    CHECK_EQ(sub.last(), std::string("{\"op\":\"change\",\"path\":\"/\",\"body\":{},\"overflow\":true}"));
    // The next change goes at once, whole, without the flag.
    big.assign(3000, 'z');
    bigNode.changed();
    d.api.poll(11010);
    CHECK_EQ(sub.messages.size(), 2u);
    CHECK(sub.last().find("zzzz") != std::string::npos);
    CHECK(sub.last().find("\"overflow\"") == std::string::npos);
}

TEST(memory_notification_too_large_overflows) {
    // A change no block of the heap will hold -- a long list, rendered whole
    // into the patch (ballet-photophonique's /recorder/notes, ~70 KB against
    // a 36 KB block) -- waited for ever before this, its client hearing
    // nothing. Now an empty patch with "overflow" goes after the fourth try,
    // and the client re-reads; the subscription moves on.
    cases::Device d;
    std::vector<int> notes;
    auto& rec = d.api.object("recorder");
    int length = 0;
    rec.value("length", length);
    auto& list = rec.list("notes", notes, [](tesser::Object& e, int& n) { e.value("n", n); });
    subscription_cases::FakeSubscriber sub;
    CHECK_EQ(subscription_cases::subscribe(d.api, &sub, "/recorder").status, Status::Ok);
    Heap heap(4000);
    notes.assign(1000, 60);
    list.changed();
    for (uint32_t t = 100; t <= 600; t += 10) d.api.poll(t);
    CHECK_EQ(sub.messages.size(), 1u);
    CHECK_EQ(sub.last(), std::string("{\"op\":\"change\",\"path\":\"/recorder\",\"body\":{},\"overflow\":true}"));
    // Advanced: nothing more for that change, and a small one goes plainly.
    for (uint32_t t = 610; t <= 3000; t += 10) d.api.poll(t);
    CHECK_EQ(sub.messages.size(), 1u);
    length = 5;
    d.api.changed("/recorder/length");
    d.api.poll(3010);
    CHECK_EQ(sub.messages.size(), 2u);
    CHECK_EQ(sub.last(), std::string("{\"op\":\"change\",\"path\":\"/recorder\",\"body\":{\"length\":5}}"));
    // The re-read streams: a get of the list doesn't need it in one block.
}

TEST(memory_value_notification_keeps_waiting) {
    // Subscribed to the list itself, the body is the value: there is no empty
    // patch to send, so it waits for room as before.
    cases::Device d;
    std::vector<int> notes;
    auto& list = d.api.list("notes", notes, [](tesser::Object& e, int& n) { e.value("n", n); });
    subscription_cases::FakeSubscriber sub;
    CHECK_EQ(subscription_cases::subscribe(d.api, &sub, "/notes").status, Status::Ok);
    Heap heap(4000);
    notes.assign(1000, 60);
    list.changed();
    for (uint32_t t = 100; t <= 5000; t += 10) d.api.poll(t);
    CHECK(sub.messages.empty());
    heap.set(SIZE_MAX);
    for (uint32_t t = 5010; t <= 7100 && sub.messages.empty(); t += 10) d.api.poll(t);
    CHECK_EQ(sub.messages.size(), 1u);
    CHECK(sub.last().find("\"overflow\"") == std::string::npos);
}

TEST(memory_gateway_overflow_takes_the_copy_again) {
    // The device couldn't build a change for the gateway's mirror and sent
    // an empty patch with "overflow" instead: the copy is behind, so it goes,
    // and is taken again whole within 2 s, with the change.
    remote_cases::Rig r;
    std::string big(3000, 'x');
    auto& bigNode = r.device.api.value("big", big);
    r.kitchen.mirror(0, 30000);
    r.net.run();
    CHECK(r.kitchen.hasCopy());
    {
        Heap heap(2000);
        big.assign(3000, 'y');
        bigNode.changed();
        for (uint32_t t = 1000; t <= 1400; t += 10) r.device.api.poll(t);
        r.net.run();
    }
    CHECK(!r.kitchen.hasCopy());
    r.net.clock += 2100;
    r.net.run();
    CHECK(r.kitchen.hasCopy());
    CHECK(r.ask("{\"id\":1,\"op\":\"get\",\"path\":\"/kitchen/big\"}").find("yyyy") != std::string::npos);
}

TEST(memory_gateway_overflow_renews_a_relayed_subscription) {
    // The same for a subscription forwarded below the remote node: its copy
    // is renewed within 2 s, and the client gets the change from that.
    remote_cases::Rig r;
    std::string big(3000, 'x');
    auto& bigNode = r.device.api.object("rec").value("big", big);
    int n = 0;
    r.device.api.object("rec").value("n", n);
    subscription_cases::FakeSubscriber client;
    CHECK(remote_cases::subscribeWaiting(r, &client, "/kitchen/rec").find("xxxx") != std::string::npos);
    size_t before = client.messages.size();
    {
        Heap heap(2000);
        big.assign(3000, 'y');
        bigNode.changed();
        for (uint32_t t = 1000; t <= 1400; t += 10) r.device.api.poll(t);
        r.net.run();
    }
    r.net.clock += 2100;
    r.net.run();
    r.device.api.poll(5000);
    r.net.run();
    CHECK(client.messages.size() > before);
    CHECK(client.last().find("yyyy") != std::string::npos);
}

TEST(memory_json_member) {
    std::string_view out;
    CHECK(tesser::jsonMember("{\"id\":3,\"status\":\"ok\",\"body\":{\"a\":[1,{\"b\":\"}\"}]}}", "body", out));
    CHECK_EQ(std::string(out), "{\"a\":[1,{\"b\":\"}\"}]}");
    // Spaced out (another implementation), the body not last, escapes.
    CHECK(tesser::jsonMember("{ \"body\" : \"x\\\"y,}\" , \"id\" : 1 }", "body", out));
    CHECK_EQ(std::string(out), "\"x\\\"y,}\"");
    CHECK(tesser::jsonMember("{\"status\":\"ok\",\"body\":-12.5e3}", "body", out));
    CHECK_EQ(std::string(out), "-12.5e3");
    CHECK(tesser::jsonMember("{\"body\":null}", "body", out));
    CHECK_EQ(std::string(out), "null");
    CHECK(!tesser::jsonMember("{\"id\":1,\"status\":\"ok\"}", "body", out));
    CHECK(!tesser::jsonMember("{}", "body", out));
    CHECK(!tesser::jsonMember("[1]", "body", out));
    // A key that only looks like it, inside a value, doesn't count.
    CHECK(tesser::jsonMember("{\"x\":{\"body\":1},\"body\":2}", "body", out));
    CHECK_EQ(std::string(out), "2");
}

TEST(memory_gateway_relays_bodies_raw) {
    // An "ok" body goes from the remote to the client as the remote wrote
    // it; errors still map their paths.
    remote_cases::Rig r;
    std::string big = "q\"uo\\te\u00e9 " + std::string(2000, 'z');
    r.device.api.value("big", big);
    std::string reply = r.ask("{\"id\":1,\"op\":\"get\",\"path\":\"/kitchen/big\"}");
    std::string direct = cases::get(r.device.api, "/big").body;
    CHECK_EQ(reply, "{\"id\":1,\"status\":\"ok\",\"body\":" + direct + "}");
    CHECK(r.ask("{\"id\":2,\"op\":\"get\",\"path\":\"/kitchen/nope\"}").find("\"path\":\"/kitchen/nope\"") !=
          std::string::npos);
    CHECK_EQ(r.gateway.pending(), 0);
}

TEST(memory_gateway_relay_refused_when_heap_is_short) {
    // The device answers; then the gateway's heap is short: its client
    // gets "busy" for the relayed reply, and the gateway lives on.
    remote_cases::Rig r;
    std::string big(3000, 'x');
    r.device.api.value("big", big);
    auto deliver = [&] {
        while (!r.net.frames.empty()) {
            auto f = r.net.frames.front();
            r.net.frames.pop_front();
            for (auto& n : r.net.nodes) {
                if (n.first == f.to) {
                    n.second->receive(f.from, f.text.data(), f.text.size(), f.delivery == tesser::Delivery::Reliable);
                }
            }
        }
    };
    r.lines.out.clear();
    std::string line = "{\"id\":5,\"op\":\"get\",\"path\":\"/kitchen/big\"}\n";
    r.line.feed(line.data(), line.size());  // forwarded
    deliver();
    r.deviceEnd.process();  // the device answers
    Heap heap(5000);
    deliver();
    r.gatewayEnd.process();  // the relay
    CHECK_EQ(r.lines.out.size(), 1u);
    if (!r.lines.out.empty()) {
        CHECK_EQ(r.lines.out[0], "{\"id\":5,\"status\":\"busy\",\"body\":{\"error\":\"busy\",\"reason\":\"low_memory\",\"path\":\"/kitchen\","
                                 "\"message\":\"not enough memory for the response\"}}");
    }
    CHECK_EQ(r.gateway.pending(), 0);
}

TEST(memory_heap_floor) {
    // Under the floor, a reply past 256 bytes is refused even though some
    // block could hold it: the heap as a whole is short. Errors still go.
    udp_cases::Pair p;
    std::string mid(600, 'm');
    p.dev.api.value("mid", mid);
    Floor floor(8000, 8500);
    udp_cases::Result r = p.call(tesser::Op::Get, "/mid");
    CHECK_EQ(r.status, Status::Busy);
    CHECK(r.body.find("not enough memory") != std::string::npos);
    CHECK_EQ(p.call(tesser::Op::Get, "/nope").status, Status::NotFound);
    CHECK_EQ(p.call(tesser::Op::Get, "/lamp/on").body, "false");
    floor.free(20000);
    CHECK_EQ(p.call(tesser::Op::Get, "/mid").status, Status::Ok);
}

TEST(memory_small_growth_needs_the_heap) {
    // Under 256 bytes, a growth skips the floor (error replies always go),
    // but not a heap that can't hold it: there the allocation would abort.
    Floor floor(0, 1100);
    std::string s;
    CHECK(!tesser::growFor(s, 140));
    CHECK(s.capacity() < 140);
    floor.free(1200);
    CHECK(tesser::growFor(s, 140));
    CHECK(s.capacity() >= 140);
}

TEST(memory_notifications_wait_under_the_floor) {
    // Under the floor, even small notifications wait: their allocations
    // would live on what the network stack can take whole in a burst.
    // Measured on a Gledopto (classic ESP32) running TesserKIT under sACN
    // multicast before this: a 140-byte event's growth aborted it.
    cases::Device d;
    tesser::EventNode& pressed = d.api.object("button").event("pressed");
    subscription_cases::FakeSubscriber sub;
    CHECK_EQ(subscription_cases::subscribe(d.api, &sub, "/").status, Status::Ok);
    Floor floor(8000, 7000);
    pressed.emit();
    CHECK(sub.messages.empty());
    CHECK(sub.missed.load());
    d.lamp.brightness = 7;
    d.api.changed("/lamp/brightness");
    d.api.poll(100);
    CHECK(sub.messages.empty());  // put off
    floor.free(20000);
    d.api.poll(200);
    CHECK_EQ(sub.last(), "{\"op\":\"change\",\"path\":\"/\",\"body\":{\"lamp\":{\"brightness\":7}},\"overflow\":true}");
    pressed.emit();
    CHECK_EQ(sub.last(), "{\"op\":\"event\",\"path\":\"/button/pressed\",\"body\":null}");
}

TEST(memory_remote_subscription_admission) {
    // A forwarded subscription that needs its own copy of the remote's
    // state wants twice the floor free; one the shared copy covers doesn't.
    remote_cases::Rig r;
    Floor floor(8000, 12000);
    CHECK_EQ(r.ask("{\"id\":1,\"op\":\"sub\",\"path\":\"/kitchen/lamp\"}"),
             "{\"id\":1,\"status\":\"busy\",\"body\":{\"error\":\"busy\",\"reason\":\"low_memory\",\"path\":\"/kitchen/lamp\","
             "\"message\":\"not enough memory for another remote subscription\"}}");
    CHECK_EQ(r.device.api.subscriptionCount(), 0u);
    floor.free(20000);
    CHECK(r.ask("{\"id\":2,\"op\":\"sub\",\"path\":\"/kitchen/lamp\"}").find("\"status\":\"ok\"") != std::string::npos);
    floor.free(12000);
    subscription_cases::FakeSubscriber covered;
    CHECK_EQ(subscription_cases::subscribe(r.gateway, &covered, "/kitchen/lamp", cases::keys("on")).body,
             "{\"on\":false}");
    r.gateway.dropSubscriber(&covered);
}

TEST(memory_large_receive_dropped_under_floor) {
    // A link's lent buffer (NowTP) isn't copied when the heap can't spare
    // it above the floor: a request is answered busy at once, anything else
    // is lost, as datagrams can be. The reason says it was the heap, not
    // the endpoint's queue.
    cases::Device dev;
    datagram_cases::Net net;
    tesser::DatagramEndpoint ep(&dev.api, tesser::TransportKind::NowTP, net.sender(datagram_cases::addr(2)),
                                net.clockFn());
    std::string big = "{\"id\":1,\"op\":\"get\",\"path\":\"/lamp\",\"pad\":\"" + std::string(600, 'p') + "\"}";
    Floor floor(8000, 8500);
    ep.receive(datagram_cases::addr(1), big.data(), big.size(), true);
    CHECK_EQ(ep.stats().dropped, 1u);
    CHECK_EQ(net.frames.size(), 1u);
    if (!net.frames.empty()) CHECK(net.frames[0].text.find("\"reason\":\"low_memory\"") != std::string::npos);
    net.frames.clear();
    std::string small = "{\"id\":2,\"op\":\"get\",\"path\":\"/lamp/on\"}";
    ep.receive(datagram_cases::addr(1), small.data(), small.size(), true);
    ep.process();
    CHECK_EQ(ep.stats().requests, 1u);
    floor.free(20000);
    ep.receive(datagram_cases::addr(1), big.data(), big.size(), true);
    ep.process();
    CHECK_EQ(ep.stats().requests, 2u);
}

TEST(memory_receive_refused_to_a_link_that_can) {
    // A link that can refuse a message (NowTP's Message::refused) is told to,
    // for a reliable one the endpoint can't take: nothing answers it, and
    // the sender sends it again. A request answered busy, or a reply failing
    // its call, would lose what a retry gets.
    cases::Device dev;
    datagram_cases::Net net;
    tesser::DatagramEndpoint ep(&dev.api, tesser::TransportKind::NowTP, net.sender(datagram_cases::addr(2)),
                                net.clockFn());
    ep.linkRefuses(true);
    std::string big = "{\"id\":1,\"op\":\"get\",\"path\":\"/lamp\",\"pad\":\"" + std::string(600, 'p') + "\"}";
    {
        Floor floor(8000, 8500);
        CHECK(!ep.receive(datagram_cases::addr(1), big.data(), big.size(), true));
        CHECK(net.frames.empty());
        CHECK_EQ(ep.stats().dropped, 1u);
        // Unreliable (or broadcast): the link can't refuse it; answered as before.
        CHECK(ep.receive(datagram_cases::addr(1), big.data(), big.size(), false));
        CHECK_EQ(net.frames.size(), 1u);
        net.frames.clear();
        // A buffer handed over costs nothing more: taken under the floor.
        char* owned = static_cast<char*>(malloc(big.size()));
        memcpy(owned, big.data(), big.size());
        CHECK(ep.receiveOwned(datagram_cases::addr(1), owned, big.size(), true));
    }
    // Sent again with room: taken.
    CHECK(ep.receive(datagram_cases::addr(1), big.data(), big.size(), true));
    ep.process();
    CHECK_EQ(ep.stats().requests, 2u);
    // A full queue is refused the same way.
    tesser::DatagramEndpoint::Options small;
    small.queueLimit = 1;
    tesser::DatagramEndpoint narrow(&dev.api, tesser::TransportKind::NowTP, net.sender(datagram_cases::addr(2)),
                                    net.clockFn(), small);
    narrow.linkRefuses(true);
    std::string get = "{\"id\":2,\"op\":\"get\",\"path\":\"/lamp/on\"}";
    CHECK(narrow.receive(datagram_cases::addr(1), get.data(), get.size(), true));
    CHECK(!narrow.receive(datagram_cases::addr(1), get.data(), get.size(), true));
    net.frames.clear();
    narrow.process();
    CHECK_EQ(narrow.stats().requests, 1u);
}

TEST(memory_refusal_parses_once) {
    // A request refused for a full per-peer queue is answered busy by
    // EndpointServer::refuse(), which must parse the text once (docs/DESIGN.md
    // section 15): the second parse, in reject(), cost the same again on a
    // heap already short. Same rig as budget_incoming_per_peer: two requests
    // fill the per-peer share, the third is refused.
    cases::Device dev;
    datagram_cases::Net net;
    tesser::DatagramEndpoint::Options o;
    o.queueBytes = 1000;
    o.queueBytesPerPeer = 600;
    tesser::DatagramEndpoint ep(&dev.api, tesser::TransportKind::NowTP, net.sender(datagram_cases::addr(2)),
                                net.clockFn(), o);
    std::string req = "{\"id\":1,\"op\":\"get\",\"path\":\"/lamp\",\"pad\":\"" + std::string(200, 'p') + "\"}";
    ep.receive(datagram_cases::addr(1), req.data(), req.size(), true);
    ep.receive(datagram_cases::addr(1), req.data(), req.size(), true);
    ep.receive(datagram_cases::addr(1), req.data(), req.size(), true);  // refused: warm-up
    net.frames.clear();
    size_t before = tesser::testing::heapAllocations();
    size_t mallocBefore = tesser::testing::mallocAllocations();
    ep.receive(datagram_cases::addr(1), req.data(), req.size(), true);  // refused, measured
    size_t refused = tesser::testing::heapAllocations() - before;
    size_t mallocRefused = tesser::testing::mallocAllocations() - mallocBefore;
    printf("memory_refusal_parses_once: %u operator-new and %u malloc allocations\n", (unsigned)refused,
           (unsigned)mallocRefused);
    CHECK_EQ(ep.stats().dropped, 2u);
    CHECK_EQ(net.frames.size(), 1u);
    if (!net.frames.empty()) CHECK(net.frames[0].text.find("\"reason\":\"queue_full\"") != std::string::npos);
#if !defined(ESP_PLATFORM)
    // On target heapAllocations() counts nothing (host only). The parses
    // themselves allocate with malloc(), not operator new(), so this
    // pins only the error reply's operator-new cost (4 settled; the first
    // refusal costs one more, one-time, hence the warm-up above).
    // libstdc++'s std::function small-object buffer is 8 bytes on 32-bit
    // hosts (16 on 64-bit), so the two copies of the link's send closure
    // allocate there too (6 settled). Upper bounds: libc++ settles at 3.
#if defined(__SIZEOF_POINTER__) && __SIZEOF_POINTER__ == 4
    CHECK(refused <= size_t(6));
#else
    CHECK(refused <= size_t(4));
#endif
#endif
#if !defined(ESP_PLATFORM) && !defined(TESSER_HEAP_LIMIT_NO_MALLOC_COUNTING)
    // Where malloc() is counted, the parse itself is visible: one
    // JsonDocument and its filter document (measured 4 malloc
    // allocations, two pools each; the second parse, before the
    // one-parse change, made it 8, with the operator-new count
    // unchanged at 4 both times). A bound, not a pin. The reply above
    // is built through operator new, so it adds nothing here.
    CHECK(mallocRefused <= size_t(5));
#endif
}

TEST(memory_remote_state_needs_room) {
    // Admitted while there was room, the remote's state then finds none:
    // the waiting subscriber hears "busy", and nothing is copied.
    remote_cases::Rig r;
    auto deliver = [&] {
        while (!r.net.frames.empty()) {
            auto f = r.net.frames.front();
            r.net.frames.pop_front();
            for (auto& n : r.net.nodes) {
                if (n.first == f.to) {
                    n.second->receive(f.from, f.text.data(), f.text.size(), f.delivery == tesser::Delivery::Reliable);
                }
            }
        }
    };
    Floor floor(8000, 20000);
    r.lines.out.clear();
    std::string line = "{\"id\":7,\"op\":\"sub\",\"path\":\"/kitchen/lamp\"}\n";
    r.line.feed(line.data(), line.size());
    deliver();
    r.deviceEnd.process();
    floor.free(8050);
    deliver();
    r.gatewayEnd.process();
    CHECK_EQ(r.lines.out.size(), 1u);
    if (!r.lines.out.empty()) {
        CHECK(r.lines.out[0].find("\"status\":\"busy\"") != std::string::npos);
        CHECK(r.lines.out[0].find("not enough memory for the remote's state") != std::string::npos);
    }
    CHECK_EQ(r.gateway.pending(), 0);
}

TEST(memory_mirror_copy_needs_room) {
    // A mirror's snapshot is parsed straight into its copy, from the reply's
    // text, only with room for about three times that text in the byte
    // budget; without, there is no copy until the next try, 2 s later.
    remote_cases::Rig r;
    r.kitchen.mirror(0, 30000);
    {
        Floor floor(8000, 8100);
        r.net.run();
        CHECK(!r.kitchen.hasCopy());
    }
    r.net.clock += 2000;
    r.net.run();
    CHECK(r.kitchen.hasCopy());
    CHECK(r.ask("{\"id\":1,\"op\":\"get\",\"path\":\"/\",\"keys\":\"kitchen\"}")
              .find("\"kitchen\":{\"lamp\":{\"on\":false,\"brightness\":128,") != std::string::npos);
}

TEST(memory_receive_owned_buffer) {
    // A link hands its malloc'd reassembly buffer over: answered like any
    // message, freed by the endpoint (ASan checks), also when it is dropped.
    cases::Device dev;
    datagram_cases::Net net;
    tesser::DatagramEndpoint::Options o;
    o.queueLimit = 1;
    tesser::DatagramEndpoint server(&dev.api, tesser::TransportKind::NowTP, net.sender(datagram_cases::addr(2)),
                                    net.clockFn(), o);
    tesser::DatagramEndpoint client(nullptr, tesser::TransportKind::NowTP, net.sender(datagram_cases::addr(1)),
                                    net.clockFn());
    net.nodes = {{datagram_cases::addr(1), &client}, {datagram_cases::addr(2), &server}};
    datagram_cases::Result r;
    client.request(datagram_cases::addr(2), tesser::Op::Get, "/lamp/brightness", "", datagram_cases::capture(r));
    // Taken off the network by hand, as a link would, and handed over.
    CHECK_EQ(net.frames.size(), 1u);
    std::string text = net.frames.front().text;
    net.frames.pop_front();
    auto handOver = [&](const std::string& t) {
        char* buffer = static_cast<char*>(malloc(t.size()));
        memcpy(buffer, t.data(), t.size());
        server.receiveOwned(datagram_cases::addr(1), buffer, t.size(), true);
    };
    handOver(text);
    handOver("{\"id\":99,\"op\":\"get\",\"path\":\"/lamp/on\"}");  // the queue is full: dropped, and freed
    CHECK_EQ(server.stats().dropped, 1u);
    net.run();
    CHECK(r.called);
    CHECK_EQ(r.body, "128");
}

TEST(memory_line_buffer_capped_at_max_line) {
    // A line's buffer grows by half again, but a line is refused past
    // maxLine(), so the end of a 1.5x growth past it is never used: the
    // buffer is held for the whole request. A 4300-byte line held
    // 5547 bytes (3698 -> 5547) before the cap; capped at maxLine()
    // (4352 with the default config) it holds 4369, the reserve's
    // rounding of 4352.
    cases::Device d;
    cases::Lines lines;
    tesser::LineTransport t(d.api, [&](const char* data, size_t n) { lines.add(data, n); });
    const char head[] = "{\"id\":1,\"op\":\"get\",\"path\":\"/lamp\",\"pad\":\"";
    const char tail[] = "\"}";
    auto padded = [&](const char* headText, size_t total) {
        std::string line(headText);
        line.append(total - line.size() - (sizeof(tail) - 1), 'p');
        line.append(tail, sizeof(tail) - 1);
        return line;
    };
    std::string line = padded(head, 4300);
    CHECK_EQ(line.size(), 4300u);
    CHECK(line.size() < t.maxLine());
    size_t before = tesser::testing::heapUsed();
    t.feed(line.data(), line.size());  // no newline yet: the line is held
    size_t held = tesser::testing::heapUsed() - before;
    printf("memory_line_buffer_capped_at_max_line: maxLine=%u, held %u B for a %u-byte line\n",
           (unsigned)t.maxLine(), (unsigned)held, (unsigned)line.size());
#if !defined(ESP_PLATFORM)
    // heapUsed() is 0 on target; on the host the capped buffer holds
    // 4369 bytes, well under the uncapped 5547.
    CHECK(held < 4600);
#endif
    t.feed('\n');
    CHECK_EQ(lines.out.size(), 1u);
    if (!lines.out.empty()) {
        CHECK(lines.out[0].find("\"id\":1,\"status\":\"ok\"") != std::string::npos);
        CHECK(lines.out[0].find("\"on\":false") != std::string::npos);
    }
    // Past maxLine() the line is still refused, under its id, as before.
    lines.out.clear();
    std::string tooLong = padded(head, t.maxLine() + 1);
    CHECK_EQ(tooLong.size(), t.maxLine() + 1);
    t.feed(tooLong.data(), tooLong.size());
    t.feed('\n');
    CHECK_EQ(lines.out.size(), 1u);
    if (!lines.out.empty()) {
        CHECK(lines.out[0].find("\"status\":\"too_large\"") != std::string::npos);
        CHECK(lines.out[0].find("line too long") != std::string::npos);
    }
    CHECK_EQ(t.overflows(), 1u);
}

}  // namespace memory_cases
