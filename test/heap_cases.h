// Client-reachable paths on a heap with a size (tesser/testing/heap_limit.h):
// each scenario runs with the heap limited to every size from what it holds
// to 24 KB more, the library's free-heap probes reading what is left, and a
// floor of 4 KB (half the target's, for what the network stack takes, which
// isn't modeled). A C++ allocation past the limit aborts, as on ESP-IDF; a
// path that checks its room answers busy instead. So these tests pass when
// nothing a client can send makes the library allocate unchecked past what
// the floor leaves.
#pragma once

#include <stdio.h>
#include <stdlib.h>

#include <functional>
#include <string>
#include <vector>

#include "relay_cases.h"
#include "remote_cases.h"
#include "subscription_cases.h"
#include "tesser/testing/heap_limit.h"

#if defined(__APPLE__) || defined(__GLIBC__)
#include <execinfo.h>
#define TESSER_HEAP_BACKTRACE 1
#endif

namespace heap_cases {

using datagram_cases::addr;
using tesser::Status;
using tesser::testing::HeapExempt;
using tesser::testing::HeapLimit;

constexpr size_t kFloor = 2048;

// TESSER_HEAP_DISCOVER=1 prints where each allocation past the limit came
// from, and lets it go, instead of aborting at the first.
inline size_t g_above = 0;  // the sweep's step, for reports
inline void report(size_t bytes, size_t used, size_t limit) {
    fprintf(stderr, "heap_limit: new(%zu) past the limit: %zu held of %zu (at %zu above; free %zu, floor %zu, unsettled %zu)\n",
            bytes, used, limit, g_above, tesser::freeHeap(), tesser::heapFloor(), tesser::unsettledBytes());
#if defined(TESSER_HEAP_BACKTRACE)
    void* frames[24];
    int n = backtrace(frames, 24);
    backtrace_symbols_fd(frames, n, 2);
#endif
}

// The heap limited to `above` more than is held, as the library sees it.
struct Tight {
    size_t floorBefore = tesser::heapFloor();
    HeapLimit limit;
    Tight(size_t above, size_t floor) : limit(above) {
        tesser::setFreeHeapProbe(&tesser::testing::heapLeft);
        tesser::setLargestFreeBlockProbe(&tesser::testing::heapLeft);
        tesser::setHeapFloor(floor);
        // A checked allocation over 256 bytes leaves the floor free; give or
        // take what the allocator rounds up (libc++ asks 264 bytes for a
        // 250-byte string), as the target's heap has block headers too.
        tesser::testing::setHeapFloorRule(floor - 64, 320);
        const char* d = getenv("TESSER_HEAP_DISCOVER");
        if (d && *d == '1') tesser::testing::onExceeded(&report);
    }
    ~Tight() {
        tesser::testing::onExceeded(nullptr);
        tesser::testing::setHeapFloorRule(0);
        tesser::setFreeHeapProbe(nullptr);
        tesser::setLargestFreeBlockProbe(nullptr);
        tesser::setHeapFloor(floorBefore);
    }
};

// Runs `scenario` with a fresh `T` (built before the limit) at every heap
// size from the floor to 24 KB more than what it holds: a device starts with
// at least its floor free, which is what small allocations, never refused,
// live on. `scenario` says whether everything went through: not at the
// smallest heap (so the refusals were exercised), and at the largest.
template <typename T>
void sweep(const std::function<bool(T&)>& scenario, size_t floor = kFloor, size_t step = 128) {
    bool first = true, last = false;
    size_t start = floor;
    for (size_t above = start; above <= floor + 24 * 1024; above += step) {
        T t;
        g_above = above;
        bool done;
        {
            Tight tight(above, floor);
            done = scenario(t);
        }
        if (above == start) first = done;
        last = done;
    }
    CHECK(!first);
    CHECK(last);
}

// Under ThreadSanitizer there are no replacement operators to count or
// limit with, so every case in this file but heap_limit_disabled_under_tsan
// (which asserts exactly that) is skipped there.
#if !defined(TESSER_HEAP_LIMIT_TSAN)
TEST(heap_limit_counts_and_limits) {
    size_t before = tesser::testing::heapUsed();
    {
        std::string s(5000, 'x');
        CHECK(tesser::testing::heapUsed() >= before + 5000);
    }
    CHECK_EQ(tesser::testing::heapUsed(), before);
    static size_t seen = 0;
    tesser::testing::onExceeded([](size_t bytes, size_t, size_t) { seen = bytes; });
    {
        HeapLimit limit(1000);
        std::string s(5000, 'x');
    }
    tesser::testing::onExceeded(nullptr);
    CHECK(seen >= 5000);
}

#endif  // !TESSER_HEAP_LIMIT_TSAN

#if !defined(TESSER_HEAP_LIMIT_NO_MALLOC_COUNTING)
TEST(heap_limit_counts_malloc) {
    // Direct malloc()/calloc()/realloc() calls, counted beside
    // heapAllocations(): a JsonDocument's pools use them, so this is
    // the counter that sees a parse's churn. operator new must not
    // move it (it goes to __libc_malloc directly), and free() must
    // give the bytes back.
    size_t before = tesser::testing::mallocAllocations();
    size_t usedBefore = tesser::testing::mallocUsed();
    tesser::testing::resetMallocPeak();
    void* p = malloc(100);
    CHECK(p != nullptr);
    CHECK_EQ(tesser::testing::mallocAllocations(), before + 1);
    CHECK_EQ(tesser::testing::mallocUsed(), usedBefore + 100);
    CHECK_EQ(tesser::testing::mallocPeak(), usedBefore + 100);
    void* q = calloc(4, 25);
    CHECK(q != nullptr);
    CHECK_EQ(tesser::testing::mallocAllocations(), before + 2);
    CHECK_EQ(tesser::testing::mallocUsed(), usedBefore + 200);
    p = realloc(p, 50);
    CHECK(p != nullptr);
    CHECK_EQ(tesser::testing::mallocAllocations(), before + 3);
    CHECK_EQ(tesser::testing::mallocUsed(), usedBefore + 150);
    size_t mallocs = tesser::testing::mallocAllocations();
    {
        std::string s(500, 'x');  // operator new, not malloc()
        CHECK_EQ(tesser::testing::mallocAllocations(), mallocs);
    }
    free(p);
    free(q);
    CHECK_EQ(tesser::testing::mallocUsed(), usedBefore);
    // A block made while exempt is freed without accounting, and an
    // overflow-sized calloc fails without counting.
    tesser::testing::HeapExempt exempt;
    void* r = malloc(64);
    CHECK(r != nullptr);
    CHECK_EQ(tesser::testing::mallocAllocations(), before + 3);
    free(r);
    CHECK_EQ(tesser::testing::mallocUsed(), usedBefore);
    size_t nmemb = SIZE_MAX / 2 + 1, elem = 2;
    CHECK(calloc(nmemb, elem) == nullptr);
    CHECK_EQ(tesser::testing::mallocAllocations(), before + 3);
}
#endif  // !TESSER_HEAP_LIMIT_NO_MALLOC_COUNTING

// Scenario: the clang TSan recipe (clang, -fsanitize=thread, ASan off)
// must link and run this suite. The replacement operator new/delete in
// tesser/testing/heap_limit.h collide with clang's TSan runtime, so in a
// TSan build the operators must not be emitted and the heap-limit controls
// must be inert (heapUsed() stays 0, a HeapLimit never aborts), while a
// non-TSan build keeps counting and limiting as the case above checks.
TEST(heap_limit_disabled_under_tsan) {
#if defined(TESSER_HEAP_LIMIT_TSAN)
    // Inert: no replacement operators, so nothing is counted and a limit
    // never aborts or reports.
    static size_t seen = 0;
    tesser::testing::onExceeded([](size_t bytes, size_t, size_t) { seen = bytes; });
    {
        HeapLimit limit(1000);
        std::string s(5000, 'x');
    }
    tesser::testing::onExceeded(nullptr);
    CHECK_EQ(tesser::testing::heapUsed(), size_t(0));
    CHECK_EQ(seen, size_t(0));
#else
    size_t before = tesser::testing::heapUsed();
    {
        std::string s(5000, 'x');
        CHECK(tesser::testing::heapUsed() >= before + 5000);
    }
    CHECK_EQ(tesser::testing::heapUsed(), before);
    static size_t seen = 0;
    tesser::testing::onExceeded([](size_t bytes, size_t, size_t) { seen = bytes; });
    {
        HeapLimit limit(1000);
        std::string s(5000, 'x');
    }
    tesser::testing::onExceeded(nullptr);
    CHECK(seen >= 5000);
#endif
}

#if !defined(TESSER_HEAP_LIMIT_TSAN)
// Uploads and downloads through a gateway, relayed to its device, over a
// serial line, as a client would. The gateway and the device share this
// heap, so both nodes' bookkeeping during a relay (call slots, callbacks,
// the transfer's state: each under 256 bytes, never refused) lives on the
// one floor: twice the floor of one node.
TEST(heap_relayed_transfers) {
    sweep<relay_cases::Rig>([](relay_cases::Rig& r) {
        r.device.api.config().maxResponse = 4096;
        r.device.api.config().maxRequestBody = 4096;
        bool up = r.uploadAll("/dev/big", r.big, 2880).find("\"status\":\"ok\"") != std::string::npos;
        bool down = r.downloadAll("/dev/big", 100000) == r.big;
        bool config = r.downloadAll("/dev/sys/config", 100000) == "{\"level\":3}";
        tesser::testing::HeapExempt test;
        return up && r.got == r.big && down && config;
    }, 2 * kFloor);
}

// Change notifications and snapshots of a large value.
struct Subs {
    cases::Device d;
    std::string big = std::string(6000, 'x');
    tesser::ValueNode* node = nullptr;
    subscription_cases::FakeSubscriber sub;
    Subs() { node = &d.api.value("big", big); }
};

TEST(heap_subscriptions) {
    sweep<Subs>([](Subs& s) {
        bool snapshot = subscription_cases::subscribe(s.d.api, &s.sub, "/").status == Status::Ok;
        for (uint32_t t = 0; t < 5; t++) {
            s.big[t] = 'y';
            s.node->changed();
            s.d.api.poll(1000 + t * 3000);
        }
        return snapshot && s.sub.messages.size() == 5;
    });
}

// Events and change notifications on a heap taken by something else (the
// network stack in a burst): nothing left above the floor, or almost
// nothing at all. They wait rather than abort.
TEST(heap_notifications_on_an_exhausted_heap) {
    for (size_t above : {size_t(0), size_t(64), size_t(512), kFloor - 1}) {
        cases::Device d;
        tesser::EventNode& pressed = d.api.object("button").event("pressed");
        pressed.emit();  // finds its path (a string), once, as at boot
        subscription_cases::FakeSubscriber sub;
        subscription_cases::subscribe(d.api, &sub, "/");
        d.lamp.brightness = 7;
        d.api.changed("/lamp/brightness");
        {
            Tight tight(above, kFloor);
            pressed.emit();
            d.api.poll(1000);
        }
        CHECK(sub.messages.empty());
        CHECK(sub.missed.load());
        d.api.poll(2000);
        CHECK_EQ(sub.messages.size(), 1u);
    }
}

// A client of a gateway subscribed below a remote node: the gateway
// forwards the subscription and relays the device's changes, holding a
// copy of its state. Two nodes on this heap, as for the relay.
struct Gateway : remote_cases::Rig {
    std::string big = std::string(3000, 'x');
    tesser::ValueNode* node = nullptr;
    Gateway() { node = &device.api.value("big", big); }
};

TEST(heap_forwarded_subscriptions) {
    sweep<Gateway>([](Gateway& g) {
        bool sub = g.ask("{\"id\":1,\"op\":\"sub\",\"path\":\"/kitchen\",\"keys\":\"big,lamp\"}").find("\"ok\"") !=
                   std::string::npos;
        size_t changes = 0;
        for (uint32_t t = 0; t < 5; t++) {
            g.big[t] = 'y';
            g.node->changed();
            {
                HeapExempt test;
                g.lines.out.clear();
            }
            g.device.api.poll(1000 + t * 3000);
            g.net.run();
            g.gateway.poll(1000 + t * 3000);
            HeapExempt test;
            for (const std::string& l : g.lines.out) changes += l.find("\"op\":\"change\"") != std::string::npos;
        }
        return sub && changes == 5;
    }, 2 * kFloor);
}

// Envelopes over a serial line: reads of the whole tree, its schema and a
// 6 KB value, and a 3.5 KB write.
struct Lines {
    cases::Device d;
    int ok = 0;
    std::string big = std::string(6000, 'x');
    cases::Lines out;
    tesser::LineTransport line{d.api, [this](const char* p, size_t n) { out.add(p, n); }};
    Lines() { d.api.value("big", big); }
    void ask(const std::string& envelope) {
        std::string l;
        {
            HeapExempt client;
            l = envelope + "\n";
        }
        size_t before = out.out.size();
        line.feed(l.data(), l.size());
        HeapExempt client;
        if (out.out.size() > before && out.out.back().find("\"status\":\"ok\"") != std::string::npos) ok++;
    }
};

TEST(heap_envelopes) {
    sweep<Lines>([](Lines& l) {
        std::string set;
        {
            HeapExempt client;
            set = "{\"id\":3,\"op\":\"set\",\"path\":\"/big\",\"body\":\"" + std::string(3500, 'z') + "\"}";
        }
        l.ask("{\"id\":1,\"op\":\"get\",\"path\":\"/\"}");
        l.ask("{\"id\":2,\"op\":\"get\",\"path\":\"/\",\"view\":\"schema\"}");
        l.ask(set);
        l.ask("{\"id\":4,\"op\":\"get\",\"path\":\"/big\"}");
        return l.ok == 4;
    });
}

// File sessions straight to a local file node (docs/DESIGN.md section
// 10.1.1): an upload and a download of a text file over the line, as a
// client sends them. The client's envelopes and parsing are exempt; what the
// device does with each chunk is what the heap limit watches.
struct FileSessions {
    cases::Device d;
    std::string big;
    std::string got;
    cases::Lines out;
    tesser::LineTransport line{d.api, [this](const char* p, size_t n) { out.add(p, n); }};
    FileSessions() {
        for (int i = 0; i < 3000; i++) big += char('a' + i % 26);
        d.api.file("big")
            .maxSize(100000)
            .text([this] {
                    HeapExempt app;  // the application's copy
                    return big;
                },
                [this](std::string_view text, tesser::JsonWriter&) {
                    HeapExempt app;  // the application's copy
                    got.assign(text.data(), text.size());
                    return tesser::Check::ok();
                });
    }
    std::string ask(const std::string& envelope) {
        bool exempt = tesser::testing::heapExempt();
        tesser::testing::setHeapExempt(true);
        out.out.clear();
        std::string l = envelope + "\n";
        tesser::testing::setHeapExempt(false);
        line.feed(l.data(), l.size());
        tesser::testing::setHeapExempt(true);
        std::string reply = out.out.size() == 1 ? out.out[0] : "<" + std::to_string(out.out.size()) + " lines>";
        tesser::testing::setHeapExempt(exempt);
        return reply;
    }
    std::string uploadAll(const char* path, const std::string& data, size_t chunk) {
        HeapExempt client;
        std::string r;
        size_t at = 0;
        do {
            size_t n = data.size() - at < chunk ? data.size() - at : chunk;
            std::string env = "{\"id\":1,\"op\":\"upload\",\"path\":\"" + std::string(path) + "\",\"offset\":" +
                              std::to_string(at) + ",\"data\":\"" + file_envelope_cases::b64(data.substr(at, n)) + "\"";
            if (at == 0) env += ",\"size\":" + std::to_string(data.size());
            r = ask(env + "}");
            at += n;
            if (r.find("\"status\":\"ok\"") == std::string::npos) return r;
        } while (at < data.size());
        return r;
    }
    std::string downloadAll(const char* path, size_t length) {
        HeapExempt client;
        std::string received;
        for (int i = 0; i < 100; i++) {
            std::string r = ask("{\"id\":1,\"op\":\"download\",\"path\":\"" + std::string(path) + "\",\"offset\":" +
                                std::to_string(received.size()) + ",\"length\":" + std::to_string(length) + "}");
            JsonDocument doc;
            deserializeJson(doc, r);
            if (doc["status"] != "ok") return r;
            if (doc["body"]["offset"].as<size_t>() != received.size()) return "bad offset: " + r;
            std::vector<uint8_t> bytes;
            if (!tesser::detail::base64Decode(doc["body"]["data"].as<const char*>(), bytes)) return "bad base64: " + r;
            received.append(bytes.begin(), bytes.end());
            if (doc["body"]["end"] == true) return received;
        }
        return "no end";
    }
};

TEST(heap_file_sessions) {
    sweep<FileSessions>([](FileSessions& f) {
        bool up = f.uploadAll("/big", f.big, 2880).find("\"status\":\"ok\"") != std::string::npos;
        bool down = f.downloadAll("/big", 100000) == f.big;
        return up && f.got == f.big && down;
    });
}

// The gateway's abort (2026-12-08 fragmentation soak, report §3): a relayed
// peer reply arrived while the line streamed another reply, and waited in
// LineTransport::waiting_ with plain string growth — "a deferred reply
// always waits" (line_transport.cpp's send()) — so it never went through
// the growFor() check notifications get, and operator new(12739) aborted
// the process. The line must check the room for what it waits: without it,
// the client's call ends busy (low_memory) under its id, or the reply is
// dropped and counted — never an abort.
//
// A gateway rig whose line delivers the device's held-back answer from
// within its own output, as the answer — arriving on the link's task — does
// on target while the line streams a reply. The device itself answered
// before the stream (its api lock, as on target, is the device's own and
// not held by the gateway's line).
struct Deferred : remote_cases::Rig {
    std::string devSmall = std::string(2000, 's');   // the device's small value, relayed
    std::string devBig = std::string(8000, 'x');     // the device's large value, relayed
    std::string streamBig = std::string(3000, 'y');  // the gateway's value, streamed
    cases::Lines out;
    tesser::LineTransport wire;
    std::vector<std::string> held;  // the device's answers, held back for the stream
    bool pump = false;
    Deferred()
        : wire(gateway, [this](const char* d, size_t n) {
              out.add(d, n);
              if (pump && !held.empty()) {
                  for (const auto& h : held) gatewayEnd.receive(addr(2), h.data(), h.size(), true);
                  held.clear();
                  gatewayEnd.process();
              }
          }) {
        device.api.value("small", devSmall);
        device.api.value("big", devBig);
        gateway.value("stream", streamBig);
        device.api.config().maxResponse = 12288;
        gateway.config().maxResponse = 12288;
    }
    void feed(const std::string& envelope) {  // the client's own memory is exempt
        HeapExempt client;
        std::string l = envelope + "\n";
        wire.feed(l.data(), l.size());
    }
    // A request is forwarded to the device and answered; its reply waits in
    // the link, held back for the stream.
    void askAndHold(const std::string& envelope) {
        feed(envelope);
        while (!net.frames.empty()) {  // the forwarded request goes to the device
            auto f = net.frames.front();
            net.frames.pop_front();
            deviceEnd.receive(f.from, f.text.data(), f.text.size(), f.delivery == tesser::Delivery::Reliable);
        }
        deviceEnd.process();  // the device answers
        while (!net.frames.empty()) {
            auto f = net.frames.front();
            net.frames.pop_front();
            HeapExempt link;  // the link's buffer, as Net's are
            held.push_back(f.text);
        }
    }
};

// Scenario: a client asks the gateway's line for two remote values (the
// gateway forwards them to the device; their replies wait); while the line
// streams a local reply, the device's answers are relayed in, and the
// deferred replies wait in the line's buffer. With a heap holding the
// relayed replies but not the line's copy of the large one, the large
// call must end busy (low_memory) and the process must go on.
TEST(heap_deferred_reply_needs_room) {
    // The mechanism, before the heap limit: the relays wait in the line's
    // buffer while the reply streams, and go out after it — had they been
    // written straight out (the line idle), they would land inside the
    // streamed reply instead.
    Deferred d;
    d.askAndHold("{\"id\":1,\"op\":\"get\",\"path\":\"/kitchen/small\"}");
    d.askAndHold("{\"id\":2,\"op\":\"get\",\"path\":\"/kitchen/big\"}");
    d.pump = true;
    d.feed("{\"id\":3,\"op\":\"get\",\"path\":\"/stream\"}");
    d.pump = false;
    CHECK_EQ(d.out.out.size(), 3u);
    if (d.out.out.size() == 3) {
        CHECK_EQ(d.out.out[0].substr(0, 25), "{\"id\":3,\"status\":\"ok\",\"bo");
        CHECK_EQ(d.out.out[1].substr(0, 25), "{\"id\":1,\"status\":\"ok\",\"bo");
        CHECK_EQ(d.out.out[2].substr(0, 25), "{\"id\":2,\"status\":\"ok\",\"bo");
        CHECK_EQ(d.out.out[0].size(), 3032u);  // {"id":3,...,"body":"<3000>"}
        CHECK_EQ(d.out.out[1].size(), 2032u);  // {"id":1,...,"body":"<2000>"}
        CHECK_EQ(d.out.out[2].size(), 8032u);  // {"id":2,...,"body":"<8000>"}
    }

    // The heap, then: the small relay queues, and the heap holds the large
    // relayed reply but not the line's copy of it. The large call ends busy
    // (low_memory) under its id; the small one and the stream go through.
    // (Floor's probe is the free heap the library sees. The host has no
    // heap limit here, so before the fix the unguarded waiting_ append
    // takes the reply and the case fails on the checks below — on target
    // the same append aborted the process, report §3.)
    Deferred m;
    {
        memory_cases::Floor floor(2048, 19000);
        m.askAndHold("{\"id\":1,\"op\":\"get\",\"path\":\"/kitchen/small\"}");
        m.askAndHold("{\"id\":2,\"op\":\"get\",\"path\":\"/kitchen/big\"}");
        m.pump = true;
        m.feed("{\"id\":3,\"op\":\"get\",\"path\":\"/stream\"}");
        m.pump = false;
        CHECK_EQ(m.out.out.size(), 3u);
        if (m.out.out.size() == 3) {
            CHECK_EQ(m.out.out[0].substr(0, 25), "{\"id\":3,\"status\":\"ok\",\"bo");
            CHECK_EQ(m.out.out[1].substr(0, 25), "{\"id\":1,\"status\":\"ok\",\"bo");
            CHECK(m.out.out[2].find("\"status\":\"busy\"") != std::string::npos);
            CHECK(m.out.out[2].find("\"reason\":\"low_memory\"") != std::string::npos);
            CHECK(m.out.out[2].find("not enough memory for the reply") != std::string::npos);
            CHECK(m.out.out[2].find('x') == std::string::npos);  // not the relayed value
        }
    }
}
#endif  // !TESSER_HEAP_LIMIT_TSAN

}  // namespace heap_cases
