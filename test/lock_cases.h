// The API lock and I/O (docs/DESIGN.md section 9): replies are sent without
// it, slow work runs off it, and lock ranks are checked.
#pragma once

#include <atomic>
#include <chrono>
#include <functional>
#include <memory>
#include <string>
#include <thread>
#include <vector>

#include "background_cases.h"
#include "core_cases.h"
#include "subscription_cases.h"

namespace lock_cases {

using tesser::Api;
using tesser::Status;

inline std::atomic<int> g_violations{0};
inline void countViolation(const char*, const char*) { g_violations++; }

// A bounded condition-wait: polls `ready` with a 1 ms delay until it holds
// or the deadline passes, and reports which. Callers act on the result (or
// fail the case) instead of hanging on a fixed sleep that assumes the
// other thread has run by then. The delay is a sleep, not a yield: a
// yielding thread above the test task's priority would starve it on target.
inline bool waitUntil(const std::function<bool()>& ready, std::chrono::milliseconds budget) {
    auto deadline = std::chrono::steady_clock::now() + budget;
    while (!ready()) {
        if (std::chrono::steady_clock::now() >= deadline) return false;
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    return true;
}

TEST(lock_waitUntil_deadline) {
    // waitUntil reports whether the condition held, and a deadline that
    // runs out returns false instead of waiting for ever.
    CHECK(waitUntil([] { return true; }, std::chrono::milliseconds(10)));
    auto start = std::chrono::steady_clock::now();
    CHECK(!waitUntil([] { return false; }, std::chrono::milliseconds(50)));
    CHECK(std::chrono::steady_clock::now() - start < std::chrono::seconds(1));
    std::atomic<bool> flag{false};
    std::thread setter([&] {
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
        flag = true;
    });
    CHECK(waitUntil([&] { return flag.load(); }, std::chrono::seconds(2)));
    setter.join();
}

TEST(lock_ranks_checked) {
#if defined(TESSER_LOCK_CHECK)
    tesser::setLockOrderHandler(&countViolation);
    g_violations = 0;
    tesser::Mutex api(tesser::kRankApi, "test api");
    tesser::Mutex remote(tesser::kRankRemote, "test remote");
    tesser::Mutex plain;  // unranked: never checked
    // Fresh instances for the violation below: reusing api and remote would
    // also trip TSan's global lock-order graph (a potential deadlock), a false
    // positive here — the inversion is deliberate. Same ranks, same check.
    tesser::Mutex api2(tesser::kRankApi, "test api 2");
    tesser::Mutex remote2(tesser::kRankRemote, "test remote 2");
    {
        tesser::MutexGuard a(api);
        tesser::MutexGuard r(remote);
        tesser::MutexGuard again(api);  // recursive: fine
        tesser::MutexGuard p(plain);
    }
    CHECK_EQ(g_violations.load(), 0);
    {
        tesser::MutexGuard r(remote2);
        tesser::MutexGuard a(api2);  // the API lock after a remote node's
    }
    CHECK_EQ(g_violations.load(), 1);
    tesser::setLockOrderHandler(nullptr);
#endif
    // Released only when held once: an outer holder still counts on it.
    tesser::Mutex m(tesser::kRankApi, "test release");
    m.lock();
    {
        tesser::MutexRelease r(m);
        CHECK(r.released());
        CHECK(!m.heldByMe());
    }
    CHECK_EQ(m.depth(), 1);
    m.lock();
    {
        tesser::MutexRelease r(m);
        CHECK(!r.released());
        CHECK_EQ(m.depth(), 2);
    }
    m.unlock();
    m.unlock();
    CHECK_EQ(m.depth(), 0);
}

// A tree of many objects: a reply long enough to go out in pieces.
struct Wide {
    Api api;
    std::vector<int> values = std::vector<int>(120, 7);
    Wide() {
        for (size_t i = 0; i < values.size(); i++) {
            names.push_back("node" + std::to_string(i));
        }
        for (size_t i = 0; i < values.size(); i++) {
            api.object(names[i].c_str()).value("value", values[i]).doc("a value to make the reply long");
        }
        api.value("x", x);
    }
    std::vector<std::string> names;
    int x = 0;
};

TEST(lock_released_while_sending) {
    // A line's reply goes out between an object's children without the API
    // lock: another task isn't held up by a slow line.
    Wide w;
    std::vector<bool> lockedDuring;
    std::string out;
    tesser::LineTransport line(w.api, [&](const char* d, size_t n) {
        lockedDuring.push_back(w.api.mutex().heldByMe());
        out.append(d, n);
    });
    std::string req = "{\"id\":1,\"op\":\"get\",\"path\":\"/\",\"view\":\"schema\"}\n";
    line.feed(req.data(), req.size());
    CHECK(out.size() > 8000);
    CHECK(lockedDuring.size() > 3);
    size_t unlocked = 0;
    for (bool b : lockedDuring) unlocked += !b;
    CHECK_EQ(unlocked, lockedDuring.size());
    JsonDocument doc;
    CHECK(!deserializeJson(doc, out));
}

TEST(lock_notification_waits_for_the_line) {
    // A notification that comes while a reply streams lands after it, never
    // inside the line.
    Wide w;
    std::string out;
    bool once = true;
    std::atomic<bool> blocked{false};
    tesser::LineTransport line(w.api, [&](const char* d, size_t n) {
        out.append(d, n);
        if (once && out.size() > 2000) {
            once = false;
            // Another task, meanwhile: a change and its notification. (It
            // gives up after a second rather than hang if the line held the
            // API lock.)
            std::thread([&] {
                // 10 ms: shorter sleeps busy-wait on ESP-IDF.
                for (int i = 0; i < 100 && !w.api.mutex().tryLock(); i++) {
                    std::this_thread::sleep_for(std::chrono::milliseconds(10));
                }
                if (!w.api.mutex().heldByMe()) {
                    blocked = true;
                    return;
                }
                w.x = 5;
                w.api.changed("/x");
                w.api.poll(1000);
                w.api.mutex().unlock();
            }).join();
        }
    });
    std::string sub = "{\"id\":1,\"op\":\"sub\",\"path\":\"/x\"}\n";
    line.feed(sub.data(), sub.size());
    out.clear();
    std::string req = "{\"id\":2,\"op\":\"get\",\"path\":\"/\",\"view\":\"schema\"}\n";
    line.feed(req.data(), req.size());
    CHECK(!blocked.load());
    size_t nl = out.find('\n');
    CHECK(nl != std::string::npos);
    if (nl != std::string::npos) {
        JsonDocument doc;
        CHECK(!deserializeJson(doc, out.substr(0, nl)));
        CHECK_EQ(out.substr(nl + 1), "{\"op\":\"change\",\"path\":\"/x\",\"body\":5}\n");
    }
}

TEST(uart_log_held_out_of_streaming_reply) {
    // Scenario: the UART is also the console (docs/DESIGN.md, "When the UART
    // is also the console"). A reply streams in pieces through
    // LineTransport::sendPiece(), but ESP_LOG from another task writes the
    // same UART directly, bypassing LineTransport's output lock that holds
    // notifications out of the line. Between two pieces, a log line lands
    // inside the reply, so the client sees unparseable fragments instead of
    // one JSON line. The fix routes such log output through a gate that
    // holds it while the line streams and writes it after the line's end.
    // Modelled here by deferring a log line mid-stream, from inside the
    // output callback, as a foreign writer would.
    Wide w;
    std::string out;
    bool once = true;
    bool held = false;
    bool heldBeforeEnd = false;
    tesser::LineTransport line(w.api, [&](const char* d, size_t n) {
        out.append(d, n);
        if (once && out.size() > 2000) {
            once = false;
            // Another task's log output, on the same UART, between pieces.
            const char logLine[] = "I (12345) wifi:sta sta:retry\n";
            held = line.deferLog(logLine, sizeof(logLine) - 1);
            // Held, not written into the line yet.
            heldBeforeEnd = out.find(logLine) == std::string::npos;
        }
    });
    std::string req = "{\"id\":2,\"op\":\"get\",\"path\":\"/\",\"view\":\"schema\"}\n";
    line.feed(req.data(), req.size());
    CHECK(out.size() > 8000);
    CHECK(held);  // mid-stream: held, not written into the line
    CHECK(heldBeforeEnd);
    size_t nl = out.find('\n');
    CHECK(nl != std::string::npos);
    if (nl != std::string::npos) {
        JsonDocument doc;
        CHECK(!deserializeJson(doc, out.substr(0, nl)));  // the whole reply, one line
        CHECK_EQ(out.substr(nl + 1), "I (12345) wifi:sta sta:retry\n");  // log after it
    }
    CHECK_EQ(line.droppedLogBytes(), size_t(0));
}

TEST(usb_log_fanout_held_only_on_streaming_line) {
    // Scenario: both serial ports serve envelopes at once -- UART0 and the
    // chip's own USB-Serial-JTAG (docs/DESIGN.md, "When the UART is also
    // the console", extended to the USB port). One ESP_LOG line must go to
    // both ports, each held by its own line: held in the streaming line's
    // 2 KB buffer while its reply streams, written at once on the idle
    // line. Neither reply may be corrupted, and nothing is dropped.
    // Modelled here by one deferLogAll() call, from inside the UART line's
    // output callback, as the shared ESP_LOG hook would make it.
    Wide w;
    std::string uartOut;
    std::string usbOut;
    bool once = true;
    bool uartHeld = false;
    bool uartHeldBeforeEnd = false;
    tesser::LineTransport usbLine(w.api, [&](const char* d, size_t n) { usbOut.append(d, n); });
    tesser::LineTransport uartLine(w.api, [&](const char* d, size_t n) {
        uartOut.append(d, n);
        if (once && uartOut.size() > 2000) {
            once = false;
            // One log line, fanned out to both lines, between pieces.
            const char logLine[] = "I (12345) wifi:sta sta:retry\n";
            uartHeld = tesser::LineTransport::deferLogAll(logLine, sizeof(logLine) - 1);
            // Held on the UART line, not written into its reply yet.
            uartHeldBeforeEnd = uartOut.find(logLine) == std::string::npos;
        }
    });
    usbLine.joinLogFanout();
    uartLine.joinLogFanout();
    CHECK_EQ(tesser::LineTransport::logFanoutCount(), size_t(2));
    std::string req = "{\"id\":2,\"op\":\"get\",\"path\":\"/\",\"view\":\"schema\"}\n";
    uartLine.feed(req.data(), req.size());
    CHECK(uartOut.size() > 8000);
    CHECK(uartHeld);  // mid-stream: held on the UART line
    CHECK(uartHeldBeforeEnd);
    CHECK_EQ(usbOut, std::string("I (12345) wifi:sta sta:retry\n"));  // idle USB line: at once
    size_t nl = uartOut.find('\n');
    CHECK(nl != std::string::npos);
    if (nl != std::string::npos) {
        JsonDocument doc;
        CHECK(!deserializeJson(doc, uartOut.substr(0, nl)));  // the whole reply, one line
        CHECK_EQ(uartOut.substr(nl + 1), "I (12345) wifi:sta sta:retry\n");  // log after it
    }
    CHECK_EQ(uartLine.droppedLogBytes(), size_t(0));
    CHECK_EQ(usbLine.droppedLogBytes(), size_t(0));
    usbLine.leaveLogFanout();
    uartLine.leaveLogFanout();
    CHECK_EQ(tesser::LineTransport::logFanoutCount(), size_t(0));
}

TEST(log_fanout_leave_waits_for_the_log_lines_under_way) {
    // A transport's destructor leaves the fan-out while another task's log
    // line is on its way to that line: the line lives until it is written.
    // The place it leaves is free again afterwards.
    Wide w;
    std::atomic<bool> inside{false}, go{false}, gone{false};
    auto line = std::make_unique<tesser::LineTransport>(w.api, [](const char*, size_t) {});
    line->logOutput([&](const char*, size_t) {
        inside = true;
        // Bounded: on ESP-IDF a yield spin here starves the main task
        // before it can set go (as in udp_onqueued_clear_waits_for_a_wake),
        // so waitUntil polls with a real delay. Returning on a deadline
        // lets the case fail cleanly instead of hanging the logger.
        waitUntil([&] { return go.load(); }, std::chrono::seconds(2));
    });
    CHECK(line->joinLogFanout());
    std::thread logger([] { tesser::LineTransport::deferLogAll("hello\n", 6); });
    CHECK(waitUntil([&] { return inside.load(); }, std::chrono::seconds(2)));
    std::thread ender([&] {
        line.reset();
        gone = true;
    });
    // The ender has reached leave() (and is blocked on the log line
    // under way) once the line is out of the fan-out — wait for that,
    // not for a fixed interval to elapse.
    CHECK(waitUntil([] { return tesser::LineTransport::logFanoutCount() == size_t(0); },
                    std::chrono::seconds(2)));
    CHECK(!gone.load());
    CHECK_EQ(tesser::LineTransport::logFanoutCount(), size_t(0));  // no new log line reaches it
    go = true;
    ender.join();
    logger.join();
    CHECK(gone.load());
    std::string out;
    tesser::LineTransport next(w.api, [&](const char* d, size_t n) { out.append(d, n); });
    CHECK(next.joinLogFanout());
    tesser::LineTransport::deferLogAll("again\n", 6);
    CHECK_EQ(out, "again\n");
}

TEST(uart_log_fragment_before_reply) {
    // Scenario: ESP_LOG reaches vprintf in fragments (header, then body),
    // so a log line can stop mid-line, without a '\n', just before a reply
    // starts. The reply must begin on its own line: the line's first piece
    // terminates the partial log line with a newline first, so the client
    // sees the fragment, then the whole reply as one parseable line.
    Wide w;
    std::string out;
    tesser::LineTransport line(w.api, [&](const char* d, size_t n) { out.append(d, n); });
    const char fragment[] = "I (12345) wifi:sta sta";
    CHECK(!line.deferLog(fragment, sizeof(fragment) - 1));  // idle: written at once
    CHECK_EQ(out, std::string(fragment));
    std::string req = "{\"id\":2,\"op\":\"get\",\"path\":\"/\",\"view\":\"schema\"}\n";
    line.feed(req.data(), req.size());
    CHECK(out.size() > 8000);
    size_t nl = out.find('\n');
    CHECK(nl != std::string::npos);
    if (nl != std::string::npos) {
        CHECK_EQ(out.substr(0, nl), std::string(fragment));  // fragment, ended by the newline
        JsonDocument doc;
        CHECK(!deserializeJson(doc, out.substr(nl + 1)));  // the reply, on its own line
    }
    // A complete log line afterwards is written at once, unaltered.
    const char complete[] = "I (12346) wifi:sta retry\n";
    CHECK(!line.deferLog(complete, sizeof(complete) - 1));
    CHECK_EQ(out.substr(out.size() - (sizeof(complete) - 1)), std::string(complete));
}

TEST(uart_log_defer_bounds) {
    // Scenario: deferLog() is the gate UartTransport's ESP_LOG hook calls.
    // With no reply streaming it writes at once, buffering nothing; while
    // one streams, log output past the 2 KB hold bound is dropped (and
    // counted), never held without bound, so a chatty logger cannot grow
    // the line's heap use without limit.
    Wide w;
    std::string out;
    tesser::LineTransport line(w.api, [&](const char* d, size_t n) { out.append(d, n); });
    CHECK(!line.deferLog("I (1) idle\n", 11));
    CHECK_EQ(out, std::string("I (1) idle\n"));
    bool once = true;
    bool held = false;
    bool heldBeforeEnd = false;
    std::string big(3000, 'L');
    tesser::LineTransport streaming(w.api, [&](const char* d, size_t n) {
        out.append(d, n);
        if (once && out.size() > 2000) {
            once = false;
            held = streaming.deferLog(big.data(), big.size());
            heldBeforeEnd = out.find('L') == std::string::npos;
        }
    });
    out.clear();
    std::string req = "{\"id\":2,\"op\":\"get\",\"path\":\"/\",\"view\":\"schema\"}\n";
    streaming.feed(req.data(), req.size());
    CHECK(held);
    CHECK(heldBeforeEnd);
    size_t nl = out.find('\n');
    CHECK(nl != std::string::npos);
    if (nl != std::string::npos) {
        JsonDocument doc;
        CHECK(!deserializeJson(doc, out.substr(0, nl)));
        // The 2 KB hold bound (LineTransport::kMaxDeferredLog).
        CHECK_EQ(out.size() - nl - 1, size_t(2048));
        CHECK(out.compare(nl + 1, 2048, std::string(2048, 'L')) == 0);
    }
    CHECK_EQ(streaming.droppedLogBytes(), size_t(3000 - 2048));
}

TEST(uart_log_cut_at_the_bound_ends_before_the_next_reply) {
    // A log line cut at the 2 KB bound stops mid-line although the line
    // logged ended with a newline: the next reply still starts on its own
    // line. Log output goes to its own output when it has one.
    Wide w;
    std::string out;
    size_t logged = 0;
    bool once = true;
    std::string big(3000, 'L');
    big += '\n';
    tesser::LineTransport line(w.api, [&](const char* d, size_t n) {
        out.append(d, n);
        if (once && out.size() > 2000) {
            once = false;
            line.deferLog(big.data(), big.size());
        }
    });
    line.logOutput([&](const char* d, size_t n) {
        logged += n;
        out.append(d, n);
    });
    std::string req = "{\"id\":2,\"op\":\"get\",\"path\":\"/\",\"view\":\"schema\"}\n";
    line.feed(req.data(), req.size());
    CHECK_EQ(logged, size_t(2048));
    std::string get = "{\"id\":3,\"op\":\"get\",\"path\":\"/x\"}\n";
    line.feed(get.data(), get.size());
    CHECK(out.find("L\n{\"id\":3,") != std::string::npos);
    CHECK(!line.deferLog("I (2) idle\n", 11));
    CHECK_EQ(logged, size_t(2048 + 11));
}

TEST(lock_events_of_two_apis) {
    // An event's first emit() finds its API without taking another's lock:
    // each thread holds its own API and emits its own event, at once.
#if defined(TESSER_LOCK_CHECK)
    tesser::setLockOrderHandler(&countViolation);
    g_violations = 0;
#endif
    Api a, b;
    tesser::EventNode& ea = a.object("x").event("ping");
    tesser::EventNode& eb = b.object("y").event("pong");
    subscription_cases::FakeSubscriber sa, sb;
    subscription_cases::subscribe(a, &sa, "/");
    subscription_cases::subscribe(b, &sb, "/");
    std::atomic<int> ready{0};
    auto run = [&ready](Api& api, tesser::EventNode& ev) {
        tesser::Lock lock(api);
        ready++;
        // Both threads must be holding their own lock before either emits.
        // Bounded: a deadline that runs out fails the case rather than
        // hanging the other thread's emit.
        if (waitUntil([&] { return ready.load() >= 2; }, std::chrono::seconds(2))) ev.emit(1);
    };
    std::thread ta(run, std::ref(a), std::ref(ea));
    std::thread tb(run, std::ref(b), std::ref(eb));
    ta.join();
    tb.join();
    CHECK_EQ(sa.last(), "{\"op\":\"event\",\"path\":\"/x/ping\",\"body\":1}");
    CHECK_EQ(sb.last(), "{\"op\":\"event\",\"path\":\"/y/pong\",\"body\":1}");
#if defined(TESSER_LOCK_CHECK)
    CHECK_EQ(g_violations.load(), 0);
    tesser::setLockOrderHandler(nullptr);
#endif
    a.dropSubscriber(&sa);
    b.dropSubscriber(&sb);
}

TEST(lock_background_work) {
    // A slow action defers, and its work runs on the background task without
    // the API lock: requests go on meanwhile.
    Api api;
    int x = 1;
    api.value("x", x);
    std::atomic<bool> release{false};
    std::atomic<bool> lockFree{false};
    api.action("slow", [&](tesser::Call& call) {
        tesser::Pending p = call.defer();
        CHECK(tesser::background([&api, &release, &lockFree, p]() mutable {
            lockFree = !api.mutex().heldByMe();
            // Bounded: if release never comes, no reply goes out and the
            // case's bounded poll below fails it, rather than hanging here.
            if (waitUntil([&] { return release.load(); }, std::chrono::seconds(2))) p.reply(42);
        }));
    });
    tesser::LocalClient c(api);
    std::string got;
    c.set("/slow", "null", [&](Status s, JsonVariantConst v) {
        got = std::string(tesser::toString(s)) + v.as<std::string>();
    });
    CHECK_EQ(cases::get(api, "/x").body, "1");  // the API isn't held
    release = true;
    for (int i = 0; i < 300 && got.empty(); i++) {
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
        c.process();
    }
    CHECK_EQ(got, "ok42");
    CHECK(lockFree.load());
    CHECK(!tesser::background(nullptr));
    background_cases::drainBackground();
}

TEST(lock_background_concurrent) {
    // The suite drove tesser::background() from a single thread
    // (lock_background_work above), but a device queues work off the API
    // lock from several threads at once: two requests deferring slow
    // actions, a save running while another request polls. The background
    // task runs those jobs while the API lock is held elsewhere, and the
    // jobs answer through their Pending. Four threads defer and wait for
    // their replies while a fifth client reads the tree, under
    // ThreadSanitizer: no race on the jobs queue, the Pending replies or
    // the API's nodes; the jobs still run without the API lock.
    // Heap-allocated: the upload background thread can still be running when
    // this case runs, and a stack Api would reuse its stack slot, merging
    // TSan history for two different objects (tsan-fp-isolate pattern).
    auto api = std::make_unique<Api>();
    int x = 1;
    api->value("x", x);
    std::atomic<bool> lockFree{true};
    api->action("slow", [&](tesser::Call& call) {
        tesser::Pending p = call.defer();
        CHECK(tesser::background([&api, &lockFree, p]() mutable {
            if (api->mutex().heldByMe()) lockFree = false;  // the work runs off the lock
            p.reply(7);
        }));
    });
    constexpr int kThreads = 4;
    constexpr int kPer = 8;
    std::atomic<int> bad{0};
    auto run = [&](int) {
        tesser::LocalClient c(*api);
        for (int i = 0; i < kPer; i++) {
            std::string got;
            c.set("/slow", "null", [&](Status s, JsonVariantConst v) {
                got = std::string(tesser::toString(s)) + v.as<std::string>();
            });
            // Bounded: the reply comes from the background task's Pending.
            for (int t = 0; t < 500 && got.empty(); t++) {
                std::this_thread::sleep_for(std::chrono::milliseconds(1));
                c.process();
            }
            if (got != "ok7") bad++;
        }
    };
    std::vector<std::thread> threads;
    for (int i = 0; i < kThreads; i++) threads.emplace_back(run, i);
    CHECK_EQ(cases::get(*api, "/x").body, "1");  // the API isn't held for long
    for (auto& t : threads) t.join();
    CHECK_EQ(bad.load(), 0);
    CHECK(lockFree.load());
    CHECK(!tesser::background(nullptr));
    background_cases::drainBackground();
}

TEST(lock_queued_replies_from_several_threads) {
    // Scenario: queued mode is the host's async-httpd-reply pattern: the
    // handler enqueues the request with its reply detached and returns;
    // poll() runs it and the reply goes out later, off the API lock — and an
    // action that defers hands its reply to the background task
    // (QueuedReply::detach, "the detached reply changes hands"). The suite
    // ran queued mode from one thread only (queued_reparse_nesting,
    // deep_reply_too_large). Here four threads enqueue at once — half
    // deferred actions whose replies change hands to the background task,
    // half plain queued sets — while every thread polls and processes, under
    // ThreadSanitizer: no race on the queue, the detached replies or the
    // handover.
    Api api;
    int x = 1;
    api.value("x", x);
    api.action("defer", [&](tesser::Call& call) {
        tesser::Pending p = call.defer();
        CHECK(tesser::background([p]() mutable { p.reply(7); }));
    });
    api.config().queued = true;
    constexpr int kThreads = 4;
    constexpr int kPer = 6;
    std::atomic<int> bad{0};
    auto run = [&](int) {
        tesser::LocalClient c(api);
        // Replies issued and not answered yet. One runs a request another
        // thread queued and answers it, and the background task answers the
        // deferred ones, so a reply can land late: its callback keeps the
        // result alive until it lands (a stack-local would die with the
        // iteration), and the callback runs on this thread's process().
        int pending = 0;
        for (int i = 0; i < kPer; i++) {
            bool deferred = (i % 2) == 0;
            auto got = std::make_shared<std::string>();
            auto done = std::make_shared<std::atomic<bool>>(false);
            c.set(deferred ? "/defer" : "/x", deferred ? "null" : "2",
                  [&, got, done](Status s, JsonVariantConst v) {
                      *got = std::string(tesser::toString(s)) + v.as<std::string>();
                      done->store(true);
                      pending--;
                  });
            pending++;
            // Bounded wait: 2 s is far beyond the milliseconds a reply takes;
            // a wait that runs out fails the case rather than hang it.
            auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(2);
            while (!done->load() && std::chrono::steady_clock::now() < deadline) {
                api.poll(5);
                c.process();
            }
            if (!done->load() || *got != (deferred ? "ok7" : "ok2")) bad++;
        }
        // Whatever lands after a deadline: let it out before the client goes,
        // so it never answers into nothing.
        for (int t = 0; t < 100 && pending > 0; t++) {
            api.poll(5);
            c.process();
        }
    };
    std::vector<std::thread> threads;
    for (int i = 0; i < kThreads; i++) threads.emplace_back(run, i);
    for (auto& t : threads) t.join();
    CHECK_EQ(bad.load(), 0);
    CHECK_EQ(api.queuedRequests(), 0u);
    CHECK_EQ(x, 2);
    CHECK(!tesser::background(nullptr));
    background_cases::drainBackground();
}

TEST(lock_remote_node_destroyed_during_its_tick) {
    // A remote node destroyed while its endpoint's process() calls it from
    // another task: the destructor waits for the call to end.
    datagram_cases::Net net;
    // Heap-allocated: a stack endpoint would reuse the stack slot of the
    // still-running background thread from upload_on_the_background_task,
    // merging TSan history for two different objects (tsan-fp-isolate).
    auto end = std::make_unique<tesser::DatagramEndpoint>(nullptr, tesser::TransportKind::NowTP,
                                                          net.sender(datagram_cases::addr(1)),
                                                          net.clockFn());
    auto* node = new tesser::RemoteNode("lamp", *end, datagram_cases::addr(2), "/");
    std::atomic<bool> once{false}, destroyed{false}, destroyedDuringCall{false};
    std::thread destroyer;
    tesser::RemoteNode::onStateChange([&](tesser::RemoteNode& n) {
        if (&n != node || once.exchange(true)) return;
        destroyer = std::thread([&] {
            delete node;
            destroyed = true;
        });
        // Time enough for the destructor to finish, had it not waited.
        for (int i = 0; i < 10 && !destroyed; i++) std::this_thread::sleep_for(std::chrono::milliseconds(10));
        destroyedDuringCall = destroyed.load();
    });
    std::thread ticking([&] { end->process(); });
    ticking.join();
    if (destroyer.joinable()) destroyer.join();
    tesser::RemoteNode::onStateChange(nullptr);
    CHECK(once.load());
    CHECK(destroyed.load());
    CHECK(!destroyedDuringCall.load());
}

TEST(lock_line_free_while_writing_what_waited) {
    // What waited for a streamed reply is written after it without the
    // line's lock: a slow line (Bluetooth waits up to 2 s for room) would
    // hold up a task notifying it, and the API lock that one holds.
    for (bool queued : {false, true}) {
        Api api;
        int x = 1;
        api.value("x", x);
        tesser::LineTransport* self = nullptr;
        std::string out;
        std::atomic<bool> notified{false};
        std::thread other;
        int stage = 0;
        tesser::LineTransport line(api, [&](const char* d, size_t n) {
            std::string_view piece(d, n);
            out.append(d, n);
            if (stage == 0 && piece.find("\"id\":1") != std::string_view::npos) {
                stage = 1;
                self->notify("{\"first\":1}", tesser::Delivery::Reliable);  // waits for the reply's end
            } else if (stage == 1 && piece.find("first") != std::string_view::npos) {
                stage = 2;
                other = std::thread([&] {
                    self->notify("{\"second\":2}", tesser::Delivery::Reliable);
                    notified = true;
                });
                CHECK(waitUntil([&] { return notified.load(); }, std::chrono::seconds(2)));
            }
        });
        self = &line;
        if (queued) line.queueOutput([] {});
        std::string req = "{\"id\":1,\"op\":\"get\",\"path\":\"/x\"}\n";
        line.feed(req.data(), req.size());
        line.flush();
        CHECK_EQ(stage, 2);
        if (other.joinable()) other.join();
        CHECK_EQ(out, "{\"id\":1,\"status\":\"ok\",\"body\":1}\n{\"first\":1}\n{\"second\":2}\n");
    }
}

}  // namespace lock_cases
