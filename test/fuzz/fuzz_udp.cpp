// Datagrams as a peer on the UDP link sends them (docs/DESIGN.md section
// 10.7), kept stateful: the input is a sequence of records -- datagrams from
// several fake addresses, the clock moving between them, the session
// restarting, side datagrams sent -- into one UdpLink, so fragments meet
// their siblings, the duplicate windows see ids arrive in order and out of
// it, and the endpoint's queue, calls and timed sets pile up across records.
// What goes out is checked: every datagram a well-formed header, every
// reassembled message JSON. The probe -- one reliable set, then
// the same datagram again -- must be delivered exactly once, whatever the
// input did before (T-API 2 and 3 were bugs in the window there).
#include "fuzz_common.h"

#include <memory>
#include <string>
#include <vector>

#include "tesser/api.h"
#include "tesser/udp_link.h"

namespace {

using tesser::PeerAddress;
using tesser::UdpLink;

// The wire (udp_link.cpp): a datagram starts with the magic 'T', the version
// in the high nibble of the next byte; the side channel's with 0x55.
constexpr uint8_t kMagic = 0x54;
constexpr uint8_t kVersion = 1;
constexpr uint8_t kSideMagic = 0x55;
constexpr size_t kHeader = 20;
constexpr size_t kSideHeader = 6;
constexpr uint8_t kTypeData = 0;
constexpr uint8_t kTypeAck = 1;
constexpr uint8_t kTypeAdvert = 2;
constexpr size_t kMaxFragments = 64;
constexpr size_t kFragmentSize = 1400;  // Options::fragmentSize's default

// The fake peers: the input names one of these by index; the probe's address
// it cannot name, so what the probe sees is the harness's alone.
constexpr size_t kAddrCount = 4;
PeerAddress peerAddress(size_t i) {
    return tesser::udpAddress(10, 0, 0, static_cast<uint8_t>(i + 1), 8484);
}
PeerAddress probeAddress() { return tesser::udpAddress(10, 0, 9, 9, 8484); }
constexpr uint32_t kLinkNonce = 0x20261207;   // the session start() takes
constexpr uint32_t kProbeNonce = 0x41573041;  // the probe's; the input never uses it
constexpr uint32_t kProbeId = 0x50524f42;     // "PROB"

constexpr size_t kMaxRecords = 512;  // bounded work per input

void put16(uint8_t* p, uint16_t v) {
    p[0] = static_cast<uint8_t>(v);
    p[1] = static_cast<uint8_t>(v >> 8);
}
void put32(uint8_t* p, uint32_t v) {
    for (int i = 0; i < 4; i++) p[i] = static_cast<uint8_t>(v >> (8 * i));
}
uint16_t read16(const uint8_t* p) { return static_cast<uint16_t>(p[0] | (p[1] << 8)); }
uint32_t read32(const uint8_t* p) {
    return static_cast<uint32_t>(p[0]) | (static_cast<uint32_t>(p[1]) << 8) |
           (static_cast<uint32_t>(p[2]) << 16) | (static_cast<uint32_t>(p[3]) << 24);
}

// A datagram the link sent to its adapter.
struct Sent {
    PeerAddress to;
    std::vector<uint8_t> data;
};

// A message going out in fragments, being reassembled from what was sent.
struct OutMessage {
    PeerAddress to;
    uint32_t nonce = 0;
    uint32_t id = 0;
    uint8_t count = 0;
    uint16_t chunk = 0;
    uint32_t length = 0;
    std::vector<std::string> parts;
    uint64_t got = 0;
    bool complete = false;
};

// One session: the tree, the link, the clock, and what crossed the adapter.
struct Session {
    int hits = 0;                        // the probe action's runs
    std::vector<tesser::TimedWrite> timed;  // the scheduler holds a few at most
    bool on = false;                     // /lamp/on's storage
    tesser::Api api;
    uint32_t clock = 1000;               // ms, as UdpTransport's worker sees it
    uint32_t nonce = kLinkNonce;         // the running session's, as start() took it
    size_t restarts = 0;                 // start() called again: a new nonce each time
    std::vector<Sent> sent;
    size_t sideHeard = 0;                // side datagrams onSide() got
    uint64_t sideRxUs = 0;               // the last one's arrival time
    std::unique_ptr<UdpLink> link;

    Session() {
        tesser::Object& lamp = api.object("lamp");
        lamp.value("on", on);
        api.object("probe").action("ping", [this] { hits++; });
        api.setScheduler([this](tesser::TimedWrite&& w) {
            if (timed.size() < 8) timed.push_back(std::move(w));
            return tesser::Status::Ok;
        });
        UdpLink::PartsFn sender = [this](const PeerAddress& to, const uint8_t* head, size_t headLen,
                                         const uint8_t* body, size_t bodyLen) {
            Sent d{to, {}};
            d.data.insert(d.data.end(), head, head + headLen);
            d.data.insert(d.data.end(), body, body + bodyLen);
            sent.push_back(std::move(d));
            return true;
        };
        link = std::make_unique<UdpLink>(&api, std::move(sender), [this] { return clock; });
        link->onSide([this](const PeerAddress&, const PeerAddress&, const uint8_t*, size_t, uint64_t rxUs) {
            sideHeard++;
            sideRxUs = rxUs;
        });
        link->setName("fuzz");
        const uint8_t mac[6] = {0x02, 0x00, 0x00, 0x00, 0x00, 0x42};
        link->setDeviceId(mac);
        link->start(kLinkNonce);
        // Advertising, and mounting what announces itself: the calls and
        // forwarding a mounted peer's paths reach, and the discovery the
        // input's advertisements drive.
        link->advertise();
        link->mountPeers(api);
    }

    // A datagram from `from`, the arrival time the adapter reads off the µs
    // clock as it takes the datagram off the socket (UdpTransport does).
    void feed(const PeerAddress& from, const uint8_t* data, size_t len) {
        link->packet(from, data, len, uint64_t(clock) * 1000);
    }

    // Whether a datagram is a side one the link must hand to onSide(): its
    // magic, a version it speaks, and not this session's own nonce.
    bool isSide(const uint8_t* data, size_t len) const {
        return len >= kSideHeader && data[0] == kSideMagic && (data[1] >> 4) == kVersion &&
               read32(data + 2) != nonce;
    }

    // Ticks until the link is quiet, the clock moving to each deadline.
    void settle() {
        for (int round = 0; round < 32; round++) {
            uint32_t delay = link->nextDelayMs();
            if (delay == 0) {
                if (!link->tick()) break;
            } else {
                clock += delay;
                link->tick();
            }
        }
    }

    // The probe's set: one reliable datagram, one fragment, calling the
    // action that counts.
    std::vector<uint8_t> probeDatagram() const {
        static const char body[] = "{\"id\":1,\"op\":\"set\",\"path\":\"/probe/ping\",\"body\":{}}";
        const size_t n = sizeof(body) - 1;
        std::vector<uint8_t> dg(kHeader + n, 0);
        dg[0] = kMagic;
        dg[1] = static_cast<uint8_t>(kVersion << 4 | kTypeData);
        dg[2] = 0x01;  // reliable
        dg[3] = 0;     // index
        put32(&dg[4], kProbeNonce);
        put32(&dg[8], kProbeId);
        dg[12] = 1;  // count
        put16(&dg[14], static_cast<uint16_t>(kFragmentSize));
        put32(&dg[16], static_cast<uint32_t>(n));
        memcpy(&dg[kHeader], body, n);
        return dg;
    }

    // Every datagram the link sent: a well-formed header; every message it
    // reassembles from the fragments sent: the sender's own arithmetic, and
    // JSON, whatever the input made it reply.
    void checkSent() {
        std::vector<OutMessage> messages;
        for (const Sent& d : sent) {
            const std::vector<uint8_t>& b = d.data;
            if (!b.empty() && b[0] == kSideMagic) {  // the side channel's own header, no message to reassemble
                if (b.size() < kSideHeader || (b[1] >> 4) != kVersion) {
                    fuzz::fail("a side datagram sent has no well-formed header", std::string(b.begin(), b.end()));
                }
                continue;
            }
            if (b.size() < kHeader || b[0] != kMagic || (b[1] >> 4) != kVersion) {
                fuzz::fail("a datagram sent has no well-formed header", std::string(b.begin(), b.end()));
            }
            uint8_t type = static_cast<uint8_t>(b[1] & 0x0f);
            if (type > kTypeAdvert) {
                fuzz::fail("a datagram sent has an unknown type", std::to_string(type));
            }
            if (type == kTypeAck || type == kTypeAdvert) continue;  // no payload to reassemble
            uint8_t index = b[3];
            uint8_t count = b[12];
            uint16_t chunk = read16(&b[14]);
            uint32_t length = read32(&b[16]);
            uint32_t nonce = read32(&b[4]);
            uint32_t id = read32(&b[8]);
            size_t n = b.size() - kHeader;
            // The sender's arithmetic (transmit()): every fragment but the
            // last holds `chunk` bytes, the last 1 to `chunk`.
            bool ok = count >= 1 && count <= kMaxFragments && index < count;
            if (ok && count == 1) {
                ok = n == length;
            } else if (ok) {
                uint64_t before = static_cast<uint64_t>(count - 1) * chunk;
                ok = chunk > 0 && length > before && length <= before + chunk &&
                     n == (index + 1u < count ? chunk : length - static_cast<uint32_t>(before));
            }
            if (!ok) {
                fuzz::fail("a fragmented datagram sent breaks its header's arithmetic",
                           std::to_string(index) + "/" + std::to_string(count) + " of " + std::to_string(length));
            }
            OutMessage* m = nullptr;
            for (OutMessage& q : messages) {
                if (q.to == d.to && q.nonce == nonce && q.id == id && q.count == count && q.chunk == chunk &&
                    q.length == length) {
                    m = &q;
                    break;
                }
            }
            if (!m) {
                // Beyond the cap the reassembly check stops; the header and
                // arithmetic checks above still run on every datagram.
                if (messages.size() >= 4 * kMaxRecords + 64) continue;
                messages.push_back(OutMessage{d.to, nonce, id, count, chunk, length,
                                              std::vector<std::string>(count), 0, false});
                m = &messages.back();
            }
            if (m->complete) continue;  // retransmissions repeat what completed
            m->parts[index].assign(reinterpret_cast<const char*>(&b[kHeader]), n);
            m->got |= uint64_t(1) << index;
            uint64_t all = count >= 64 ? ~uint64_t(0) : (uint64_t(1) << count) - 1;
            if (m->got == all) {
                std::string joined;
                for (const std::string& p : m->parts) joined += p;
                JsonDocument doc;
                DeserializationError err = tesser::parseJson(doc, joined, tesser::kWrittenNesting);
                if (err) fuzz::fail("a reassembled message is not JSON", joined);
                m->complete = true;
            }
        }
    }
};

}  // namespace

extern "C" int LLVMFuzzerTestOneInput(const uint8_t* data, size_t size) {
    Session s;
    size_t i = 0;
    for (size_t record = 0; record < kMaxRecords && i < size; record++) {
        uint8_t kind = data[i++];
        if (kind == 0) {  // a datagram from one of the fake peers
            if (i + 3 > size) break;
            size_t addr = data[i++] % kAddrCount;
            size_t len = read16(&data[i]);
            i += 2;
            if (len > size - i) len = size - i;
            size_t sideHeardBefore = s.sideHeard;
            s.feed(peerAddress(addr), &data[i], len);
            i += len;
            if (s.isSide(&data[i - len], len)) {
                if (s.sideHeard != sideHeardBefore + 1) {
                    fuzz::fail("a side datagram was not handed to onSide()", std::to_string(len));
                }
                if (s.sideRxUs != uint64_t(s.clock) * 1000) {
                    fuzz::fail("a side datagram's arrival time is not the clock's",
                               std::to_string(s.sideRxUs) + " vs " + std::to_string(uint64_t(s.clock) * 1000));
                }
            }
        } else if (kind == 1) {  // the clock moves, the worker wakes
            if (i + 2 > size) break;
            s.clock += read16(&data[i]);
            i += 2;
            s.link->tick();
        } else if (kind == 2) {  // the worker wakes
            s.link->tick();
        } else if (kind == 3) {  // the worker asks when to wake next
            if (s.link->nextDelayMs() > UdpLink::kMaxDelayMs) {
                fuzz::fail("nextDelayMs() went past its own maximum", std::to_string(s.link->nextDelayMs()));
            }
        } else if (kind == 4) {  // the session restarts: a new nonce, the peers gone.
            // The nonce is the harness's, one above the last: a nonce the
            // input could reuse would let two sessions' message ids collide
            // in the checks below, and the probe's own nonce stay unique.
            s.link->stop();
            s.nonce = kLinkNonce + uint32_t(++s.restarts);
            s.link->start(s.nonce);
        } else if (kind == 5) {  // the node sends a side datagram
            if (i + 3 > size) break;
            size_t addr = data[i++] % kAddrCount;
            size_t len = read16(&data[i]);
            i += 2;
            if (len > size - i) len = size - i;
            size_t sentBefore = s.sent.size();
            uint64_t sentUs = 0;
            bool ok = s.link->sendSide(peerAddress(addr), &data[i], len, &sentUs);
            i += len;
            if (ok) {
                if (s.sent.size() != sentBefore + 1) {
                    fuzz::fail("sendSide() went out as no datagram", std::to_string(len));
                }
                const std::vector<uint8_t>& b = s.sent.back().data;
                if (b.size() < kSideHeader || b[0] != kSideMagic || (b[1] >> 4) != kVersion ||
                    read32(&b[2]) != s.nonce) {
                    fuzz::fail("sendSide()'s datagram has no side header", std::string(b.begin(), b.end()));
                }
                if (memcmp(&b[kSideHeader], &data[i - len], len) != 0) {
                    fuzz::fail("sendSide()'s datagram does not carry the payload", std::to_string(len));
                }
                if (sentUs != uint64_t(s.clock) * 1000) {
                    fuzz::fail("sendSide()'s time is not the clock's",
                               std::to_string(sentUs) + " vs " + std::to_string(uint64_t(s.clock) * 1000));
                }
            } else if (s.sent.size() != sentBefore) {
                fuzz::fail("a sendSide() the link refused still went out", std::to_string(len));
            }
        } else {
            break;  // nothing after an unknown record
        }
    }

    // Whatever the input did, the link settles: retransmissions, timeouts,
    // the endpoint's queue drained.
    s.settle();

    // The probe: one reliable set, delivered; the same datagram again, a
    // repeat the duplicate window must suppress. The input never names the
    // probe's address, nonce or id, so nothing it did can collide.
    std::vector<uint8_t> dg = s.probeDatagram();
    int before = s.hits;
    s.feed(probeAddress(), dg.data(), dg.size());
    for (int round = 0; round < 8 && s.link->tick(); round++) {}
    if (s.hits != before + 1) {
        fuzz::fail("the probe's set was not delivered", "hits " + std::to_string(s.hits) + " from " +
                                                           std::to_string(before));
    }
    s.feed(probeAddress(), dg.data(), dg.size());
    for (int round = 0; round < 8 && s.link->tick(); round++) {}
    if (s.hits != before + 1) {
        fuzz::fail("the probe's repeat was delivered again", "hits " + std::to_string(s.hits) + " from " +
                                                                 std::to_string(before));
    }

    s.checkSent();
    return 0;
}