// Uploads the device starts itself (tesser::Upload, docs/DESIGN.md section
// 4.6): a local source to a file node of the tree, or relayed below a
// remote node (section 14).
#pragma once

#include <deque>
#include <functional>
#include <string>
#include <vector>

#include "background_cases.h"
#include "file_cases.h"
#include "relay_cases.h"

namespace upload_cases {

using datagram_cases::addr;
using tesser::Status;
using tesser::Upload;

// The steps, run when the test says: an executor in the test's thread.
struct Jobs {
    std::deque<std::function<void()>> q;
    bool refuse = false;  // the executor is full

    tesser::UploadOptions options(uint32_t retryMs = 0) {
        tesser::UploadOptions o;
        o.post = [this](std::function<void()> job) {
            if (refuse) return false;
            q.push_back(std::move(job));
            return true;
        };
        o.retryMs = retryMs;
        return o;
    }
    bool runOne() {
        if (q.empty()) return false;
        std::function<void()> job = std::move(q.front());
        q.pop_front();
        job();
        return true;
    }
    void drain() {
        while (runOne()) {
        }
    }
};

struct Outcome {
    int calls = 0;
    Status status = Status::Internal;
    std::string body;
};

inline Upload::Done record(Outcome& o) {
    return [&o](Status s, JsonVariantConst body) {
        o.calls++;
        o.status = s;
        o.body.clear();
        serializeJson(body, o.body);
    };
}

// Reads `content`, noting each offset asked for.
inline Upload::Source reader(const std::string& content, std::vector<uint64_t>* offsets = nullptr) {
    return [&content, offsets](uint64_t offset, uint8_t* buf, size_t cap) {
        if (offsets) offsets->push_back(offset);
        if (offset >= content.size()) return 0;
        size_t n = content.size() - offset < cap ? content.size() - static_cast<size_t>(offset) : cap;
        memcpy(buf, content.data() + offset, n);
        return static_cast<int>(n);
    };
}

inline std::string pattern(size_t n) {
    std::string s;
    for (size_t i = 0; i < n; i++) s += char('A' + i % 23);
    return s;
}

// A node with a file node for images larger than one chunk.
struct Local {
    file_cases::Fixture f;
    file_cases::Ram image;
    Local() {
        f.api.file("image")
            .upload([this](tesser::FileRequest&) -> std::unique_ptr<tesser::FileSink> {
                image.partial.clear();
                return std::unique_ptr<tesser::FileSink>(new file_cases::RamSink(image));
            })
            .maxSize(100000);
        f.api.config().maxRequestBody = 512;  // chunks of 192 bytes
    }
};

TEST(upload_local) {
    Local l;
    Jobs j;
    Upload up(l.f.api);
    Outcome o;
    std::string fw = "0123456789abcdef";
    CHECK(up.start("/sys/firmware", fw.size(), reader(fw), record(o), j.options()));
    CHECK(up.active());
    CHECK_EQ(up.size(), 16u);
    // Busy until it ends.
    CHECK(!up.start("/sys/firmware", fw.size(), reader(fw), record(o), j.options()));
    j.drain();
    CHECK_EQ(o.calls, 1);
    CHECK_EQ(o.status, Status::Ok);
    CHECK_EQ(o.body, "{\"bytes\":16}");
    CHECK_EQ(l.f.ram.data, fw);
    CHECK_EQ(up.acknowledged(), 16u);
    CHECK(!up.active());
    CHECK(!up.cancel());

    // In the node's chunks, one per step, read in order.
    std::string img = pattern(1000);
    std::vector<uint64_t> offsets;
    Outcome o2;
    CHECK(up.start("/image/", img.size(), reader(img, &offsets), record(o2), j.options()));
    CHECK(j.runOne());  // the opening
    CHECK(j.runOne());  // the first chunk
    CHECK_EQ(up.acknowledged(), 192u);
    CHECK(l.f.api.transferring());
    j.drain();
    CHECK_EQ(o2.status, Status::Ok);
    CHECK_EQ(l.image.data, img);
    CHECK_EQ(offsets.size(), 6u);
    for (size_t i = 0; i < offsets.size(); i++) CHECK_EQ(offsets[i], i * 192);
    CHECK(!l.f.api.transferring());

    // Nothing to send: the sink finishes at once.
    Outcome o3;
    CHECK(up.start("/image", 0, reader(img), record(o3), j.options()));
    j.drain();
    CHECK_EQ(o3.status, Status::Ok);
    CHECK_EQ(l.image.data, "");
    CHECK(!up.start("/image", 1, nullptr, record(o3), j.options()));
}

TEST(upload_local_errors) {
    Local l;
    Jobs j;
    Upload up(l.f.api);
    auto attempt = [&](const char* path, const std::string& data, tesser::UploadOptions options) {
        Outcome o;
        CHECK(up.start(path, data.size(), reader(data), record(o), std::move(options)));
        j.drain();
        CHECK_EQ(o.calls, 1);
        return o.body;
    };
    CHECK_EQ(attempt("/sys/level", "abcd", j.options()),
             "{\"error\":\"not_allowed\",\"path\":\"/sys/level\",\"message\":\"not a file\"}");
    CHECK_EQ(attempt("/sys/nope", "abcd", j.options()),
             "{\"error\":\"not_found\",\"path\":\"/sys/nope\",\"message\":\"no such node\"}");
    CHECK_EQ(attempt("/sys/firmware", std::string(100, 'x'), j.options()),
             "{\"error\":\"too_large\",\"path\":\"/sys/firmware\",\"message\":\"file too large\"}");
    CHECK_EQ(attempt("/sys/firmware", "ab", j.options()),
             "{\"error\":\"invalid_value\",\"path\":\"/sys/firmware\",\"message\":\"not an image\"}");
    // The access it carries.
    tesser::UploadOptions user = j.options();
    user.access = tesser::Access::User;
    CHECK(attempt("/sys/firmware", "abcdef", std::move(user)).find("\"error\":\"unauthorized\"") != std::string::npos);
    // A failed write aborts the sink.
    l.f.ram.failAt = 0;
    CHECK_EQ(attempt("/sys/firmware", "abcdef", j.options()),
             "{\"error\":\"internal\",\"path\":\"/sys/firmware\",\"message\":\"flash write failed\"}");
    CHECK_EQ(l.f.ram.aborted, 1);
    l.f.ram.failAt = -1;
    // A source that fails, or ends early, too.
    Outcome o;
    CHECK(up.start("/image", 500, [](uint64_t offset, uint8_t*, size_t) { return offset ? -1 : 192; }, record(o),
                   j.options()));
    j.drain();
    CHECK_EQ(o.body, "{\"error\":\"internal\",\"path\":\"/image\",\"message\":\"can't read the source\"}");
    CHECK_EQ(l.image.aborted, 1);
    std::string shorter = pattern(300);
    CHECK(up.start("/image", 500, reader(shorter), record(o), j.options()));
    j.drain();
    CHECK_EQ(o.body, "{\"error\":\"internal\",\"path\":\"/image\",\"message\":\"the source ended before its size\"}");
    CHECK_EQ(l.image.aborted, 2);
    CHECK(!l.f.api.transferring());
    // One transfer per path: a client's holds it.
    {
        tesser::FileTransfer t(l.f.api);
        tesser::StringReply reply;
        CHECK(t.openUpload("/image", l.f.admin(), 10, reply) == tesser::FileTransfer::Open::Ok);
        CHECK_EQ(attempt("/image", "abcdef", j.options()),
                 "{\"error\":\"busy\",\"reason\":\"transfer_busy\",\"path\":\"/image\",\"message\":\"another transfer is in "
                 "progress\"}");
    }
    // An executor that refuses a step: it runs in the calling task.
    j.refuse = true;
    Outcome inline_;
    CHECK(up.start("/sys/firmware", 6, reader(std::string("uvwxyz")), record(inline_), j.options()));
    CHECK_EQ(inline_.status, Status::Ok);
    CHECK_EQ(l.f.ram.data, "uvwxyz");
}

TEST(upload_local_cancel) {
    Local l;
    Jobs j;
    std::string img = pattern(1000);
    Outcome o;
    {
        Upload up(l.f.api);
        CHECK(up.start("/image", img.size(), reader(img), record(o), j.options()));
        CHECK(j.runOne());
        CHECK(j.runOne());
        CHECK_EQ(up.acknowledged(), 192u);
        CHECK(up.cancel());
        CHECK(!up.active());
        CHECK(!up.cancel());
        j.drain();
        CHECK_EQ(o.calls, 0);
        CHECK_EQ(l.image.aborted, 1);
        CHECK(!l.f.api.transferring());
        // The path is free for the next.
        CHECK(up.start("/image", img.size(), reader(img), record(o), j.options()));
        CHECK(j.runOne());
        // Destroyed while running: cancelled.
    }
    j.drain();
    CHECK_EQ(o.calls, 0);
    CHECK_EQ(l.image.aborted, 2);
    CHECK(!l.f.api.transferring());
    CHECK_EQ(l.image.data, "");
}

// Relayed: the gateway of relay_cases::Rig uploads to its device's nodes.
inline void drive(relay_cases::Rig& r, Jobs& j, const Outcome& o, int rounds = 200) {
    for (int i = 0; i < rounds && !o.calls; i++) {
        j.drain();
        r.net.run();
    }
}

TEST(upload_relayed) {
    relay_cases::Rig r;
    Jobs j;
    Upload up(r.gateway);
    Outcome o;
    std::vector<uint64_t> offsets;
    tesser::UploadOptions options = j.options();
    options.filename = "b.txt";
    CHECK(up.start("/dev/big", r.big.size(), reader(r.big, &offsets), record(o), std::move(options)));
    j.drain();
    CHECK(r.gateway.transferring());  // the relay claims the peer
    r.net.run();
    // In the device's chunks: the source is read one at a time, after each
    // acknowledgement.
    j.drain();
    CHECK_EQ(offsets.size(), 1u);
    r.net.run();
    CHECK_EQ(up.acknowledged(), 576u);
    drive(r, j, o);
    CHECK_EQ(o.calls, 1);
    CHECK_EQ(o.status, Status::Ok);
    CHECK_EQ(o.body, "null");
    CHECK_EQ(r.got, r.big);
    CHECK_EQ(up.acknowledged(), 3000u);
    CHECK_EQ(offsets.size(), 6u);
    for (size_t i = 0; i < offsets.size(); i++) CHECK_EQ(offsets[i], i * 576);
    CHECK(!r.gateway.transferring());
    CHECK_EQ(r.gateway.pending(), 0);
    CHECK_EQ(r.gatewayEnd.pendingCalls(), 0u);

    // A sink's reply comes back.
    Outcome o2;
    std::string fw = "0123456789abcdef";
    CHECK(up.start("/dev/sys/firmware", fw.size(), reader(fw), record(o2), j.options()));
    drive(r, j, o2);
    CHECK_EQ(o2.body, "{\"bytes\":16}");
    CHECK_EQ(r.device.ram.data, fw);
    // Nothing to send.
    Outcome o3;
    CHECK(up.start("/dev/big", 0, reader(fw), record(o3), j.options()));
    drive(r, j, o3);
    CHECK_EQ(o3.status, Status::Ok);
    CHECK_EQ(r.got, "");
}

TEST(upload_relayed_errors) {
    relay_cases::Rig r;
    Jobs j;
    Upload up(r.gateway);
    auto attempt = [&](const char* path, const std::string& data, tesser::UploadOptions options) {
        Outcome o;
        CHECK(up.start(path, data.size(), reader(data), record(o), std::move(options)));
        drive(r, j, o);
        CHECK_EQ(o.calls, 1);
        return o.body;
    };
    // The device's errors, under the local path.
    CHECK_EQ(attempt("/dev/sys/firmware", std::string(100, 'x'), j.options()),
             "{\"error\":\"too_large\",\"path\":\"/dev/sys/firmware\",\"message\":\"file too large\"}");
    CHECK_EQ(attempt("/dev/sys/level", "abcd", j.options()),
             "{\"error\":\"not_allowed\",\"path\":\"/dev/sys/level\",\"message\":\"not a file\"}");
    r.device.ram.failAt = 0;
    CHECK_EQ(attempt("/dev/sys/firmware", "abcdef", j.options()),
             "{\"error\":\"internal\",\"path\":\"/dev/sys/firmware\",\"message\":\"flash write failed\"}");
    r.device.ram.failAt = -1;
    // The access it carries is the ceiling the device applies.
    tesser::UploadOptions user = j.options();
    user.access = tesser::Access::User;
    CHECK(attempt("/dev/sys/firmware", "abcdef", std::move(user)).find("\"error\":\"unauthorized\"") !=
          std::string::npos);
    CHECK(!r.gateway.transferring());

    // One transfer per peer: the gateway is one client of the device.
    Outcome first;
    CHECK(up.start("/dev/big", r.big.size(), reader(r.big), record(first), j.options()));
    j.drain();
    r.net.run();
    Upload second(r.gateway);
    Outcome busy;
    CHECK(second.start("/dev/sys/firmware", 6, reader(r.big), record(busy), j.options()));
    j.drain();
    CHECK_EQ(busy.body,
             "{\"error\":\"busy\",\"reason\":\"transfer_busy\",\"path\":\"/dev/sys/firmware\",\"message\":\"another "
             "transfer to this node is in progress\"}");
    drive(r, j, first);
    CHECK_EQ(first.status, Status::Ok);
    CHECK_EQ(r.got, r.big);

    // A peer known to be offline fails at once.
    r.gateway.remote("ghost", r.gatewayEnd, addr(9));
    r.gatewayEnd.forgetPeer(addr(9));
    r.gatewayEnd.process();
    CHECK_EQ(attempt("/ghost/f", "abcd", j.options()),
             "{\"error\":\"timeout\",\"reason\":\"peer_offline\",\"path\":\"/ghost\",\"message\":\"peer offline\"}");
    CHECK_EQ(r.gateway.pending(), 0);
}

TEST(upload_relayed_timeout) {
    // The device goes quiet mid-upload: each part is sent three times, then
    // the upload fails, and the peer is free again.
    relay_cases::Rig r;
    Jobs j;
    Upload up(r.gateway);
    Outcome o;
    CHECK(up.start("/dev/big", r.big.size(), reader(r.big), record(o), j.options()));
    j.drain();
    r.net.run();
    j.drain();
    r.net.run();
    CHECK_EQ(up.acknowledged(), 576u);
    r.net.dropAll = true;
    j.drain();
    for (int i = 0; i < 4 && !o.calls; i++) {
        r.net.clock += 3001;
        r.gatewayEnd.process();
        j.drain();
    }
    CHECK_EQ(o.calls, 1);
    CHECK_EQ(o.body, "{\"error\":\"timeout\",\"reason\":\"no_answer\",\"path\":\"/dev\",\"message\":\"remote node didn't "
                     "answer\"}");
    CHECK(!r.gateway.transferring());
    CHECK_EQ(r.gateway.pending(), 0);
}

TEST(upload_relayed_busy_retries) {
    // The link refuses parts (its queue to the device is full): each refused
    // part is read again from where the device got to, after a wait.
    relay_cases::Rig* rig = nullptr;
    int refuse = 0;
    int refused = 0;
    int refuseOpen = 1;
    relay_cases::Rig r(nullptr, [&](const tesser::PeerAddress& to, std::string m, tesser::Delivery d) {
        if (to == addr(2) && m.find("\"offset\"") != std::string::npos && refuse > 0) {
            refuse--;
            refused++;
            return false;
        }
        if (to == addr(2) && m.find("\"size\"") != std::string::npos && refuseOpen > 0) {
            refuseOpen--;
            return false;
        }
        return rig->net.sender(addr(1))(to, m, d);
    });
    rig = &r;
    Jobs j;
    Upload up(r.gateway);
    Outcome o;
    std::vector<uint64_t> offsets;
    // The opening is refused once: it goes again before any part.
    CHECK(up.start("/dev/big", r.big.size(), reader(r.big, &offsets), record(o), j.options(1)));
    j.drain();
    CHECK_EQ(refuseOpen, 0);
    r.net.run();
    j.drain();
    r.net.run();
    refuse = 2;  // the second part, twice
    drive(r, j, o);
    CHECK_EQ(o.status, Status::Ok);
    CHECK_EQ(refused, 2);
    CHECK_EQ(r.got, r.big);
    CHECK_EQ(offsets.size(), 8u);
    CHECK_EQ(offsets[1], 576u);
    CHECK_EQ(offsets[2], 576u);
    CHECK_EQ(offsets[3], 576u);

    // More refusals than retries: the upload ends busy.
    Outcome o2;
    tesser::UploadOptions options = j.options(1);
    options.retries = 2;
    refuse = 100;
    refused = 0;
    CHECK(up.start("/dev/big", r.big.size(), reader(r.big), record(o2), std::move(options)));
    drive(r, j, o2);
    CHECK_EQ(refused, 3);
    CHECK_EQ(o2.body, "{\"error\":\"busy\",\"reason\":\"unreachable\",\"path\":\"/dev\",\"message\":\"couldn't reach "
                      "the remote node\"}");
    CHECK(!r.gateway.transferring());
    CHECK_EQ(r.gateway.pending(), 0);
}

TEST(upload_read_without_room) {
    // The chunk read from the source has no room in the byte budget: tried
    // again after a wait, then busy (low_memory), and the sink aborted.
    Local l;
    Jobs j;
    Upload up(l.f.api);
    Outcome o;
    std::string img = pattern(1000);
    std::vector<uint64_t> offsets;
    tesser::UploadOptions options = j.options(1);
    options.retries = 2;
    CHECK(up.start("/image", img.size(), reader(img, &offsets), record(o), std::move(options)));
    CHECK(j.runOne());  // opened
    tesser::ByteBudget& root = tesser::memoryBudget();
    root.setLimit(root.used() + 16);
    j.drain();
    root.setLimit(0);
    CHECK_EQ(o.calls, 1);
    CHECK_EQ(o.body, "{\"error\":\"busy\",\"reason\":\"low_memory\",\"path\":\"/image\",\"message\":\"not enough "
                     "memory to read the source\"}");
    CHECK(offsets.empty());
    CHECK_EQ(l.image.aborted, 1);
    CHECK(!l.f.api.transferring());
}

TEST(upload_relayed_cancel) {
    relay_cases::Rig r;
    Jobs j;
    Outcome o;
    {
        Upload up(r.gateway);
        CHECK(up.start("/dev/big", r.big.size(), reader(r.big), record(o), j.options()));
        j.drain();
        r.net.run();
        j.drain();
        r.net.run();
        CHECK_EQ(up.acknowledged(), 576u);
        CHECK(up.cancel());
        j.drain();
        r.net.run();
        j.drain();
        CHECK_EQ(o.calls, 0);
        CHECK(!r.gateway.transferring());
        // The next transfer to the device replaces the one it still has:
        // the text it was collecting is dropped.
        Outcome next;
        std::string fw = "0123456789abcdef";
        CHECK(up.start("/dev/sys/firmware", fw.size(), reader(fw), record(next), j.options()));
        drive(r, j, next);
        CHECK_EQ(next.body, "{\"bytes\":16}");
        CHECK_EQ(r.got, "");
        // Destroyed while running: cancelled too.
        CHECK(up.start("/dev/big", r.big.size(), reader(r.big), record(o), j.options()));
        j.drain();
        r.net.run();
    }
    drive(r, j, o, 20);
    CHECK_EQ(o.calls, 0);
    CHECK(!r.gateway.transferring());
    CHECK_EQ(r.got, "");
    CHECK_EQ(r.gateway.pending(), 0);
}

TEST(upload_through_a_gateway) {
    // A node uploads to the device through a gateway: its relay sends
    // envelopes to the gateway, whose own relay (FileSession) sends them on
    // to the device.
    relay_cases::Rig r;
    struct Node {
        tesser::DatagramEndpoint end;
        tesser::Api api;
        explicit Node(datagram_cases::Net& net)
            : end(&api, tesser::TransportKind::NowTP, net.sender(addr(3)), net.clockFn()) {}
    } node(r.net);
    node.api.remote("gw", node.end, addr(1));
    r.net.nodes.push_back({addr(3), &node.end});
    r.gatewayEnd.trust([](const tesser::PeerAddress&) { return true; });
    Jobs j;
    Upload up(node.api);
    Outcome o;
    std::vector<uint64_t> offsets;
    CHECK(up.start("/gw/dev/big", r.big.size(), reader(r.big, &offsets), record(o), j.options()));
    for (int i = 0; i < 200 && !o.calls; i++) {
        j.drain();
        r.net.run();
    }
    CHECK_EQ(o.status, Status::Ok);
    CHECK_EQ(r.got, r.big);
    // The gateway's chunk is the device's: one part each, all the way.
    CHECK_EQ(offsets.size(), 6u);
    CHECK(!node.api.transferring());
    CHECK(!r.gateway.transferring());
    // The device's errors come back under this node's path.
    Outcome refused;
    CHECK(up.start("/gw/dev/sys/firmware", 100, reader(std::string(100, 'x')), record(refused), j.options()));
    for (int i = 0; i < 200 && !refused.calls; i++) {
        j.drain();
        r.net.run();
    }
    CHECK_EQ(refused.body, "{\"error\":\"too_large\",\"path\":\"/gw/dev/sys/firmware\",\"message\":\"file too large\"}");
    CHECK_EQ(node.api.pending(), 0);
    CHECK_EQ(r.gateway.pending(), 0);
}

TEST(upload_on_the_background_task) {
    // The default executor: tesser::background(), with the endpoints
    // processed in a task of their own, as on a device.
    relay_cases::Threaded t;
    relay_cases::Rig& r = *t.rig;
    std::atomic<int> calls{0};
    std::atomic<int> status{-1};
    {
        Upload up(r.gateway);
        tesser::UploadOptions options;
        options.retryMs = 1;
        CHECK(up.start("/dev/big", r.big.size(), reader(r.big),
                       [&](Status s, JsonVariantConst) {
                           status = static_cast<int>(s);
                           calls++;
                       },
                       options));
        for (int i = 0; i < 10000 && !calls; i++) std::this_thread::sleep_for(std::chrono::milliseconds(1));
        CHECK_EQ(calls.load(), 1);
        CHECK_EQ(status.load(), static_cast<int>(Status::Ok));
        CHECK_EQ(up.acknowledged(), 3000u);
        // Wait until the terminal end() step has started (ended is set
        // before done() fires), then drain: a sentinel posted while a
        // step is still running can land ahead of the successor that
        // step posts, so one sentinel after done() alone is not enough.
        for (int i = 0; i < 10000 && up.active(); i++) std::this_thread::sleep_for(std::chrono::milliseconds(1));
        CHECK(!up.active());
        background_cases::drainBackground();
    }
    // The destructor above posted its stop() step; drain again, behind it.
    background_cases::drainBackground();
    {
        std::lock_guard<std::recursive_mutex> lock(t.mutex);
        CHECK_EQ(r.got, r.big);
    }
    CHECK(!r.gateway.transferring());
}

TEST(upload_posts_next_step_when_queue_full) {
    // The default executor: tesser::background(). A local file node, so
    // each chunk's step posts its successor from the background task
    // itself. The source's first call queues 8 jobs, filling the queue
    // before that step posts its successor: the successor must still be
    // taken (the posting job is ending), all 8 jobs must run before the
    // upload ends, and the stack address seen in `source` must not move
    // from chunk to chunk (a refused successor would run nested, one
    // frame deeper per chunk).
    Local l;
    std::string img = pattern(3000);
    std::vector<const void*> addrs;
    std::atomic<int> calls{0};
    std::atomic<int> status{-1};
    std::atomic<int> jobsRan{0};
    std::atomic<int> posted{0};
    std::atomic<int> jobsRanAtDone{-1};
    std::atomic<bool> queued{false};
    auto source = [&](uint64_t offset, uint8_t* buf, size_t cap) -> int {
        char marker;
        addrs.push_back(&marker);
        if (!queued.exchange(true)) {
            for (int i = 0; i < 8; i++) {
                if (tesser::background([&] { jobsRan++; })) posted++;
            }
        }
        if (offset >= img.size()) return 0;
        size_t n = img.size() - offset < cap ? img.size() - static_cast<size_t>(offset) : cap;
        memcpy(buf, img.data() + offset, n);
        return static_cast<int>(n);
    };
    {
        Upload up(l.f.api);
        tesser::UploadOptions options;
        options.retryMs = 1;
        CHECK(up.start("/image/", img.size(), source,
                       [&](Status s, JsonVariantConst) {
                           jobsRanAtDone = jobsRan.load();
                           status = static_cast<int>(s);
                           calls++;
                       },
                       options));
        for (int i = 0; i < 10000 && !calls; i++) std::this_thread::sleep_for(std::chrono::milliseconds(1));
        CHECK_EQ(calls.load(), 1);
        CHECK_EQ(status.load(), static_cast<int>(Status::Ok));
        CHECK_EQ(up.acknowledged(), img.size());
        // Wait until the terminal end() step has started (ended is set
        // before done() fires), then drain: a sentinel posted while a
        // step is still running can land ahead of the successor that
        // step posts, so one sentinel after done() alone is not enough.
        for (int i = 0; i < 10000 && up.active(); i++) std::this_thread::sleep_for(std::chrono::milliseconds(1));
        CHECK(!up.active());
        background_cases::drainBackground();
    }
    // The destructor above posted its stop() step; drain again, behind it.
    background_cases::drainBackground();
    CHECK_EQ(posted.load(), 8);
    CHECK_EQ(jobsRanAtDone.load(), 8);
    CHECK_EQ(jobsRan.load(), 8);
    CHECK(!addrs.empty());
    for (const void* a : addrs) CHECK(a == addrs.front());
    CHECK_EQ(l.image.data, img);
}

TEST(background_refuses_ninth_job_from_another_task) {
    // Block the background task on a first job, then fill the queue with
    // 8 more: a ninth posted from this thread must be refused. The
    // own-task exemption in background() is for the background task
    // itself, not for other posters.
    std::atomic<bool> started{false};
    std::atomic<bool> release{false};
    std::atomic<int> ran{0};
    CHECK(tesser::background([&] {
        started.store(true);
        while (!release.load()) std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }));
    for (int i = 0; i < 10000 && !started.load(); i++) std::this_thread::sleep_for(std::chrono::milliseconds(1));
    CHECK(started.load());
    // The first job is running, so the queue is empty: fill all 8 slots.
    for (int i = 0; i < 8; i++) CHECK(tesser::background([&] { ran++; }));
    CHECK(!tesser::background([&] { ran += 100; }));
    release.store(true);
    background_cases::drainBackground();
    CHECK_EQ(ran.load(), 8);
}

}  // namespace upload_cases
