// Relayed transfers refused by the gateway itself: the chunk's decode buffer
// won't fit (busy), the data isn't base64 (internal), a second transfer to
// the node is refused (busy), and a write after the relay expired (timeout).
#pragma once

#include <atomic>
#include <chrono>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <thread>

#include "relay_cases.h"

namespace file_refusal_relay_cases {

using datagram_cases::addr;
using relay_cases::Rig;
using tesser::Client;
using tesser::FileTransfer;
using tesser::Status;

// A rig whose endpoints a pump thread serves while the test drives its
// transfers on its own thread, as on a device. The clock stays put: nothing
// here is allowed to time out.
struct Pumped {
    std::atomic<bool> stop{false};
    std::unique_ptr<Rig> rig;
    std::thread pump;

    Pumped() : rig(new Rig) {
        pump = std::thread([this] {
            while (!stop.load(std::memory_order_relaxed)) {
                rig->net.run();
                // Wake on the next frame, not after a fixed interval; the
                // cap only bounds how long an idle pass waits.
                rig->net.waitForWork([this] { return stop.load(std::memory_order_relaxed); },
                                     std::chrono::milliseconds(1));
            }
        });
    }
    ~Pumped() {
        stop.store(true);
        pump.join();
    }
};

// The free heap a ShortRig's test can move while the pump is running.
inline std::atomic<size_t> g_shortFree{SIZE_MAX};
inline size_t shortFreeProbe() { return g_shortFree.load(std::memory_order_relaxed); }

struct ShortHeap {
    memory_cases::NoPsram noPsram;
    size_t floorBefore = tesser::heapFloor();

    ShortHeap(size_t floor, size_t free) {
        g_shortFree.store(free);
        tesser::setFreeHeapProbe(&shortFreeProbe);
        tesser::setHeapFloor(floor);
    }
    ~ShortHeap() {
        tesser::setFreeHeapProbe(nullptr);
        tesser::setHeapFloor(floorBefore);
    }
    ShortHeap(const ShortHeap&) = delete;
    ShortHeap& operator=(const ShortHeap&) = delete;

    void free(size_t bytes) { g_shortFree.store(bytes); }
};

// A rig whose pump hands each frame to its endpoint one at a time: before
// receive() the test may rewrite the frame, and after it (before process())
// it may change the heap — between the reply's hold() and its processing.
struct ShortRig {
    struct Hook {
        std::function<void(datagram_cases::Net::Frame&)> before;
        std::function<void()> after;
    };
    std::atomic<bool> stop{false};
    std::unique_ptr<Rig> rig;
    std::mutex hookMutex;
    Hook hook;
    std::thread pump;

    ShortRig() : rig(new Rig) {
        pump = std::thread([this] {
            while (!stop.load(std::memory_order_relaxed)) {
                bool any = false;
                for (int round = 0; round < 20 && !stop.load(std::memory_order_relaxed); round++) {
                    bool delivered = true;
                    while (delivered) {
                        delivered = false;
                        datagram_cases::Net::Frame f;
                        {
                            std::lock_guard<std::mutex> g(rig->net.mutex);
                            if (rig->net.frames.empty()) break;
                            f = std::move(rig->net.frames.front());
                            rig->net.frames.pop_front();
                            delivered = true;
                        }
                        for (auto& n : rig->net.nodes) {
                            if (n.first != f.to) continue;
                            bool chunkReply = f.from == addr(2) &&
                                              f.text.find("\"data\":\"") != std::string::npos;
                            {
                                std::lock_guard<std::mutex> g(hookMutex);
                                if (chunkReply && hook.before) hook.before(f);
                            }
                            n.second->receive(f.from, f.text.data(), f.text.size(),
                                              f.delivery == tesser::Delivery::Reliable);
                            {
                                std::lock_guard<std::mutex> g(hookMutex);
                                if (chunkReply && hook.after) hook.after();
                            }
                            n.second->process();
                        }
                        any = true;
                    }
                    for (auto& n : rig->net.nodes) any = n.second->process() || any;
                    if (!any) break;
                }
                // Wake on the next frame, not after a fixed interval; the
                // cap only bounds how long an idle pass waits.
                rig->net.waitForWork([this] { return stop.load(std::memory_order_relaxed); },
                                     std::chrono::milliseconds(1));
            }
        });
    }
    ~ShortRig() {
        stop.store(true);
        pump.join();
    }

    void setHook(Hook h) {
        std::lock_guard<std::mutex> g(hookMutex);
        hook = std::move(h);
    }
};

// A relayed download whose first chunk the gateway can't hold is refused
// (busy, "not enough memory for the chunk"), and a new download works after.
TEST(relay_download_chunk_refused_for_memory) {
    // The reply's hold() passes with 30 KB above the floor; by the time the
    // transfer reserves its 576-byte decode buffer only 500 B are left, so
    // that reservation is what runs short.
    ShortRig h;
    Rig& r = *h.rig;
    ShortHeap heap(8192, 30000);
    tesser::Client admin;
    admin.authenticated = true;
    h.setHook({nullptr, [&heap] { heap.free(8692); }});
    FileTransfer f(r.gateway, FileTransfer::Remotes::Wait);
    tesser::StringReply reply;
    CHECK(f.openDownload("/dev/big", admin, reply) == FileTransfer::Open::Failed);
    // Free the heap again before the next transfer's frames are received.
    heap.free(30000);
    h.setHook({nullptr, nullptr});
    CHECK_EQ(reply.status, Status::Busy);
    CHECK_EQ(reply.body, "{\"error\":\"busy\",\"reason\":\"low_memory\",\"message\":\"not enough memory for the chunk\"}");
    // A new download works afterwards.
    {
        FileTransfer f2(r.gateway, FileTransfer::Remotes::Wait);
        tesser::StringReply r2;
        CHECK(f2.openDownload("/dev/big", admin, r2) == FileTransfer::Open::Ok);
        std::string out;
        uint8_t buf[700];
        int n;
        while ((n = f2.read(buf, sizeof(buf))) > 0) out.append(reinterpret_cast<char*>(buf), static_cast<size_t>(n));
        CHECK_EQ(n, 0);
        CHECK_EQ(out, r.big);
    }
}

// A relayed download whose data isn't base64 is refused (internal, "bad
// download reply"), and a new download works after.
TEST(relay_download_chunk_not_base64) {
    ShortRig h;
    Rig& r = *h.rig;
    tesser::Client admin;
    admin.authenticated = true;
    // Rewrite the chunk reply's data to a string that isn't base64, on the
    // wire, before the gateway parses it.
    h.setHook({[](datagram_cases::Net::Frame& f) {
                   size_t at = f.text.find("\"data\":\"");
                   if (at == std::string::npos) return;
                   at += 8;
                   size_t end = f.text.find('"', at);
                   if (end != std::string::npos) f.text.replace(at, end - at, "!!!!");
               },
               nullptr});
    FileTransfer f(r.gateway, FileTransfer::Remotes::Wait);
    tesser::StringReply reply;
    CHECK(f.openDownload("/dev/big", admin, reply) == FileTransfer::Open::Failed);
    h.setHook({nullptr, nullptr});
    CHECK_EQ(reply.status, Status::Internal);
    CHECK_EQ(reply.body, "{\"error\":\"internal\",\"message\":\"bad download reply\"}");
    // A new download works afterwards.
    {
        FileTransfer f2(r.gateway, FileTransfer::Remotes::Wait);
        tesser::StringReply r2;
        CHECK(f2.openDownload("/dev/big", admin, r2) == FileTransfer::Open::Ok);
        std::string out;
        uint8_t buf[700];
        int n;
        while ((n = f2.read(buf, sizeof(buf))) > 0) out.append(reinterpret_cast<char*>(buf), static_cast<size_t>(n));
        CHECK_EQ(n, 0);
        CHECK_EQ(out, r.big);
    }
}

// A second transfer to a node that is mid-transfer is refused (busy,
// "another transfer to this node is in progress"), and a new one works
// after the first ends.
TEST(relay_second_transfer_to_the_node_refused) {
    Pumped p;
    Rig& r = *p.rig;
    tesser::Client admin;
    admin.authenticated = true;
    FileTransfer f(r.gateway, FileTransfer::Remotes::Wait);
    tesser::StringReply reply;
    CHECK(f.openUpload("/dev/big", admin, r.big.size(), reply) == FileTransfer::Open::Ok);
    // The node is claimed by the upload: a second transfer to it, on any
    // path, is refused before anything reaches the device.
    {
        FileTransfer g(r.gateway, FileTransfer::Remotes::Wait);
        tesser::StringReply r2;
        CHECK(g.openDownload("/dev/sys/config", admin, r2) == FileTransfer::Open::Failed);
        CHECK_EQ(r2.status, Status::Busy);
        CHECK_EQ(r2.body, "{\"error\":\"busy\",\"reason\":\"transfer_busy\",\"path\":\"/dev/sys/config\","
                          "\"message\":\"another transfer to this node is in progress\"}");
    }
    f.cancel();
    // A new transfer works afterwards. The device keeps the aborted upload's
    // session until an offset-0 download ends it.
    {
        FileTransfer g(r.gateway, FileTransfer::Remotes::Wait);
        tesser::StringReply r2;
        CHECK(g.openDownload("/dev/big", admin, r2) == FileTransfer::Open::Ok);
        std::string out;
        uint8_t buf[700];
        int n;
        while ((n = g.read(buf, sizeof(buf))) > 0) out.append(reinterpret_cast<char*>(buf), static_cast<size_t>(n));
        CHECK_EQ(n, 0);
        CHECK_EQ(out, r.big);
    }
}

}  // namespace file_refusal_relay_cases
