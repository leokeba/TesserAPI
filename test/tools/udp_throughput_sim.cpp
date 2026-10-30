// Throughput of UdpLink, whatever is behind it: one client writes a value of `size` bytes, over and
// over, to a server over a simulated network, each set waiting for its reply.
// usage: tp <Mbit/s> <one-way latency us> <loss %> <message bytes> <total KB> [txQueue]
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <deque>
#include <map>
#include <random>
#include <vector>
#include "tesser/api.h"
#include "tesser/udp_link.h"
using namespace tesser;
static PeerAddress ip(uint8_t i) { return udpAddress(192, 168, 1, i, 8484); }
struct Sim {
    struct D { PeerAddress from, to; std::vector<uint8_t> data; };
    std::multimap<uint64_t, D> air;
    uint64_t us = 1000000, busyUntil = 0;
    double bps; uint64_t latency; double loss; size_t queue;
    std::mt19937 rng{getenv("SEED") ? unsigned(atoi(getenv("SEED"))) : 12345u}; std::uniform_real_distribution<double> uni{0, 1};
    size_t sent = 0, dropped = 0, refused = 0; uint64_t bytes = 0;
    uint32_t ms() const { return uint32_t(us / 1000); }
    bool send(PeerAddress from, const PeerAddress& to, const uint8_t* d, size_t n) {
        // The sender's buffers: what can't start within `queue` datagrams' time is refused (ENOMEM).
        uint64_t tx = uint64_t((n + 60) * 8.0 / bps * 1e6);
        uint64_t start = busyUntil > us ? busyUntil : us;
        if (busyUntil > us + queue * tx) { refused++; return false; }
        busyUntil = start + tx;
        sent++; bytes += n;
        if (uni(rng) < loss) { dropped++; return true; }
        D g{from, to, std::vector<uint8_t>(d, d + n)};
        air.emplace(busyUntil + latency, std::move(g));
        return true;
    }
};
struct SimNode {
    UdpLink* link; PeerAddress addr; uint64_t wakeAtUs = 0; bool woken = true; int ticks = 0;
    void tick(Sim& s) { woken = false; link->tick(); ticks++; wakeAtUs = s.us + uint64_t(link->nextDelayMs()) * 1000; }
};
int main(int argc, char** argv) {
    Sim sim; sim.bps = atof(argv[1]) * 1e6; sim.latency = strtoull(argv[2], 0, 10); sim.loss = atof(argv[3]) / 100;
    size_t size = strtoul(argv[4], 0, 10); size_t total = strtoul(argv[5], 0, 10) * 1024; sim.queue = argc > 6 ? strtoul(argv[6], 0, 10) : 16;
    Api server, client;
    server.config().maxRequestBody = 16000; server.config().maxResponse = 16000;
    std::string blob; server.value("blob", blob);
    auto parts = [&sim](PeerAddress self) { return UdpLink::PacketFn([&sim, self](const PeerAddress& to, const uint8_t* d, size_t n) { return sim.send(self, to, d, n); }); };
    auto clock = [&sim] { return sim.ms(); };
    UdpLink::Options o;
    if (getenv("FRAG")) o.fragmentSize = uint16_t(atoi(getenv("FRAG")));
    UdpLink a(&server, parts(ip(2)), clock, o), b(&client, parts(ip(1)), clock, o);
    SimNode nodes[2] = {{&a, ip(2)}, {&b, ip(1)}};
    a.onQueued([&] { nodes[0].woken = true; }); b.onQueued([&] { nodes[1].woken = true; });
    a.endpoint().setPeerAccess(Access::Admin);
    a.start(0x1234); b.start(0x5678);
    std::string body = "\"" + std::string(size, 'x') + "\"";
    size_t done = 0, ok = 0, failed = 0, attempts = 0; bool waiting = false;
    uint64_t startUs = sim.us, lastDone = sim.us;
    uint64_t limitUs = sim.us + 600ull * 1000000;
    auto ask = [&] {
        attempts++;
        waiting = b.endpoint().request(ip(2), Op::Set, "/blob", std::string_view(body), [&](Status s, JsonVariantConst) {
            waiting = false; if (s == Status::Ok) { ok++; done += size; } else { failed++; } lastDone = sim.us;
        });
    };
    while (done < total && sim.us < limitUs) {
        if (!waiting) ask();
        auto it = sim.air.begin();
        while (it != sim.air.end() && it->first <= sim.us) {
            Sim::D d = std::move(it->second); it = sim.air.erase(it);
            for (SimNode& n : nodes) if (n.addr == d.to) n.link->packet(d.from, d.data.data(), d.data.size());
        }
        bool any = false;
        for (SimNode& n : nodes) if (n.woken || sim.us >= n.wakeAtUs) { n.tick(sim); any = true; }
        if (any) continue;
        // On to the next thing that happens, at least to the next millisecond's tick.
        uint64_t next = sim.us + 1000;
        if (!sim.air.empty() && sim.air.begin()->first < next) next = sim.air.begin()->first;
        for (SimNode& n : nodes) if (n.wakeAtUs > sim.us && n.wakeAtUs < next) next = n.wakeAtUs;
        sim.us = next > sim.us ? next : sim.us + 1;
    }
    double secs = (lastDone - startUs) / 1e6;
    auto as = a.stats(), bs = b.stats();
    printf("%7.1f KB/s  %zu ok %zu failed  datagrams %zu (lost %zu refused %zu) overhead %.1f%%  retrans %u+%u  ticks %d+%d  %.2f s\n", done / 1024.0 / secs, ok, failed, sim.sent, sim.dropped, sim.refused,
           100.0 * (double(sim.bytes) / double(done ? done : 1) - 1), as.retransmits, bs.retransmits, nodes[0].ticks, nodes[1].ticks, secs);
    fflush(stdout); _Exit(0);
}
