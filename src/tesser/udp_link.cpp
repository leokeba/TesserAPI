#include "tesser/udp_link.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "tesser/api.h"
#include "tesser/json_writer.h"

namespace tesser {

// Wire format (docs/DESIGN.md section 10.7): every datagram starts with a
// 20-byte header, multi-byte fields little-endian:
//   0 magic 'T'   1 version << 4 | type   2 flags   3 index (data) or status (ack)
//   4 sender's nonce   8 message id   12 fragment count   13 reserved
//   14 fragment size   16 message length   20 payload
namespace {

constexpr uint8_t kMagic = 0x54;
constexpr uint8_t kVersion = 1;
// Side datagrams (UdpLink::sendSide()): this, the version in the high
// nibble (the low one for later), the sender's nonce (as in Header), then
// the payload.
constexpr uint8_t kSideMagic = 0x55;
constexpr uint8_t kSideVersion = 1;
constexpr size_t kSideHeader = 6;
constexpr size_t kHeader = 20;
constexpr unsigned kMaxFragments = 64;

constexpr uint8_t kData = 0;
constexpr uint8_t kAck = 1;
constexpr uint8_t kAdvert = 2;

// data flags
constexpr uint8_t kReliable = 0x01;
constexpr uint8_t kAckRequest = 0x02;
constexpr uint8_t kBroadcast = 0x04;
// advertisement flags
constexpr uint8_t kQuery = 0x01;
constexpr uint8_t kBye = 0x02;
// acknowledgement and advertisement flag: this node keeps a peer's
// broadcasts and its other messages in separate windows, so the peer may
// number its messages to this node on their own
constexpr uint8_t kSplitIds = 0x80;
// acknowledgement status
constexpr uint8_t kComplete = 0;
constexpr uint8_t kPartial = 1;
constexpr uint8_t kRejected = 2;

struct Header {
    uint8_t type = 0;
    uint8_t flags = 0;
    uint8_t index = 0;
    uint8_t count = 0;
    uint32_t nonce = 0;
    uint32_t id = 0;
    uint16_t chunk = 0;
    uint32_t length = 0;
};

void put16(uint8_t* p, uint16_t v) {
    p[0] = static_cast<uint8_t>(v);
    p[1] = static_cast<uint8_t>(v >> 8);
}
void put32(uint8_t* p, uint32_t v) {
    for (int i = 0; i < 4; i++) p[i] = static_cast<uint8_t>(v >> (8 * i));
}
void put64(uint8_t* p, uint64_t v) {
    for (int i = 0; i < 8; i++) p[i] = static_cast<uint8_t>(v >> (8 * i));
}
uint16_t get16(const uint8_t* p) { return static_cast<uint16_t>(p[0] | (p[1] << 8)); }
uint32_t get32(const uint8_t* p) {
    uint32_t v = 0;
    for (int i = 3; i >= 0; i--) v = (v << 8) | p[i];
    return v;
}
uint64_t get64(const uint8_t* p) {
    uint64_t v = 0;
    for (int i = 7; i >= 0; i--) v = (v << 8) | p[i];
    return v;
}

void writeHeader(uint8_t* p, const Header& h) {
    p[0] = kMagic;
    p[1] = static_cast<uint8_t>(kVersion << 4 | h.type);
    p[2] = h.flags;
    p[3] = h.index;
    put32(p + 4, h.nonce);
    put32(p + 8, h.id);
    p[12] = h.count;
    p[13] = 0;
    put16(p + 14, h.chunk);
    put32(p + 16, h.length);
}

bool readHeader(const uint8_t* p, size_t len, Header& h) {
    if (len < kHeader || p[0] != kMagic || (p[1] >> 4) != kVersion) return false;
    h.type = p[1] & 0x0f;
    h.flags = p[2];
    h.index = p[3];
    h.nonce = get32(p + 4);
    h.id = get32(p + 8);
    h.count = p[12];
    h.chunk = get16(p + 14);
    h.length = get32(p + 16);
    return true;
}

uint64_t flag(unsigned i) { return uint64_t(1) << i; }
uint64_t allOf(unsigned count) { return count >= 64 ? ~uint64_t(0) : flag(count) - 1; }
uint32_t bits(uint64_t v) { return static_cast<uint32_t>(__builtin_popcountll(v)); }

}  // namespace

PeerAddress udpAddress(uint8_t a, uint8_t b, uint8_t c, uint8_t d, uint16_t port) {
    uint8_t bytes[6] = {a, b, c, d, static_cast<uint8_t>(port >> 8), static_cast<uint8_t>(port)};
    return PeerAddress::fromBytes(bytes, 6);
}

bool parseUdpAddress(std::string_view text, uint16_t defaultPort, PeerAddress& out) {
    uint8_t ip[4];
    size_t i = 0;
    for (int part = 0; part < 4; part++) {
        if (part && (i >= text.size() || text[i++] != '.')) return false;
        unsigned v = 0;
        size_t digits = 0;
        while (i < text.size() && text[i] >= '0' && text[i] <= '9' && digits < 4) {
            v = v * 10 + unsigned(text[i++] - '0');
            digits++;
        }
        if (!digits || v > 255) return false;
        ip[part] = static_cast<uint8_t>(v);
    }
    unsigned port = defaultPort;
    if (i < text.size()) {
        if (text[i++] != ':' || i == text.size()) return false;
        port = 0;
        for (; i < text.size(); i++) {
            if (text[i] < '0' || text[i] > '9') return false;
            port = port * 10 + unsigned(text[i] - '0');
            if (port > 65535) return false;
        }
    }
    out = udpAddress(ip[0], ip[1], ip[2], ip[3], static_cast<uint16_t>(port));
    return true;
}

std::string formatUdpAddress(const PeerAddress& a) {
    if (a.length != 6) return std::string();
    char s[24];
    snprintf(s, sizeof(s), "%u.%u.%u.%u:%u", a.bytes[0], a.bytes[1], a.bytes[2], a.bytes[3],
             unsigned(a.bytes[4] << 8 | a.bytes[5]));
    return s;
}

UdpLink::PartsFn UdpLink::joined(PacketFn send) {
    if (!send) return PartsFn();
    return [send](const PeerAddress& to, const uint8_t* head, size_t headLen, const uint8_t* body, size_t bodyLen) {
        if (!bodyLen) return send(to, head, headLen);
        std::vector<uint8_t> datagram(headLen + bodyLen);
        memcpy(datagram.data(), head, headLen);
        memcpy(datagram.data() + headLen, body, bodyLen);
        return send(to, datagram.data(), datagram.size());
    };
}

UdpLink::UdpLink(Api* api, PartsFn send, DatagramEndpoint::ClockFn clock, Options options,
                 DatagramEndpoint::Options endpointOptions)
    : send_(std::move(send)),
      clock_(clock),
      options_(options),
      outgoingBytes_("udp outgoing", options.outgoingBytes, options.outgoingBytesPerPeer),
      reassembly_("udp reassembly", options.reassemblyBytes, options.reassemblyBytesPerPeer),
      endpoint_(
          api, TransportKind::Udp,
          [this](const PeerAddress& to, std::string&& m, Delivery d) { return sendMessage(to, std::move(m), d); },
          std::move(clock), withLink(endpointOptions, options)),
      api_(api) {
    if (options_.fragmentSize < 64) options_.fragmentSize = 64;
    if (!options_.maxPeers) options_.maxPeers = endpointOptions.maxMounted + 8;
    // A new group or mount filter: the advertising peers answer a query.
    endpoint_.onRequery([this] {
        std::string group = endpoint_.group();  // not under mutex_: a leaf
        MutexGuard guard(mutex_);
        group_ = std::move(group);
        seekAgain(now());
        if (running_) sendAdvert(PeerAddress(), kQuery);
    });
    size_t most = size_t(options_.fragmentSize) * kMaxFragments;
    if (options_.maxMessage > most) options_.maxMessage = most;
}

UdpLink::~UdpLink() { running_ = false; }

DatagramEndpoint::Options UdpLink::withLink(DatagramEndpoint::Options o, const Options& link) {
    size_t most = size_t(link.fragmentSize < 64 ? 64 : link.fragmentSize) * kMaxFragments;
    o.maxMessage = link.maxMessage < most ? link.maxMessage : most;
    return o;
}

void UdpLink::start(uint32_t nonce) {
    MutexGuard guard(mutex_);
    nonce_ = nonce;
    nextId_ = 1;
    peers_.clear();
    running_ = true;
    seekAgain(now());
    // Advertising nodes answer the query; ours goes with it.
    sendAdvert(PeerAddress(), kQuery);
}

void UdpLink::stop() {
    std::vector<PeerAddress> peers;
    {
        MutexGuard guard(mutex_);
        if (!running_) return;
        if (advertising_) {
            sendAdvert(PeerAddress(), kBye);
            tellFound(kBye);
        }
        running_ = false;
        for (const Peer& p : peers_) peers.push_back(p.address);
        for (const Outgoing& o : outgoing_) peers.push_back(o.to);
        peers_.clear();
        outgoing_.clear();
        partials_.clear();
    }
    for (const PeerAddress& p : peers) endpoint_.forgetPeer(p, PeerLoss::Stopped);
}

void UdpLink::setName(std::string_view name) {
    MutexGuard guard(mutex_);
    name_.assign(name.data(), name.size());
}

void UdpLink::setDeviceId(const uint8_t mac[6]) {
    MutexGuard guard(mutex_);
    device_ = PeerAddress::fromBytes(mac, 6);
}

bool UdpLink::advertise() {
    if (!api_) return false;
    uint32_t hash = api_->schemaHash();
    std::string group = endpoint_.group();
    {
        MutexGuard guard(mutex_);
        advertising_ = true;
        hash_ = hash;
        group_ = std::move(group);
        if (running_) sendAdvert(PeerAddress(), 0);
    }
    // From now on tick() re-advertises when the tree changes.
    endpoint_.autoAdvertise(
        [this](uint32_t h) {
            MutexGuard guard(mutex_);
            hash_ = h;
            if (!running_) return;
            sendAdvert(PeerAddress(), 0);
            tellFound(0);
        },
        hash);
    return true;
}

void UdpLink::mountPeers(Object& parent, uint32_t mirrorIntervalMs) {
    endpoint_.mountPeers(parent, mirrorIntervalMs);
    MutexGuard guard(mutex_);
    if (running_) sendAdvert(PeerAddress(), kQuery);
}

void UdpLink::setTunnel(uint32_t ip, uint8_t prefix, uint16_t mtu) {
    // IPv4's and UDP's headers, then ours.
    constexpr uint16_t kAround = 28 + kHeader;
    uint16_t room = mtu > kAround + 64 ? static_cast<uint16_t>(mtu - kAround) : 64;
    tunnelMask_ = 0;  // none while the rest changes
    tunnelIp_ = ip;
    tunnelChunk_ = room < options_.fragmentSize ? room : options_.fragmentSize;
    if (prefix) tunnelMask_ = prefix >= 32 ? ~uint32_t(0) : ~(~uint32_t(0) >> prefix);
}

bool UdpLink::tunnelled(const PeerAddress& peer) const {
    uint32_t mask = tunnelMask_;
    if (!mask || peer.length != 6) return false;
    uint32_t ip = uint32_t(peer.bytes[0]) << 24 | uint32_t(peer.bytes[1]) << 16 | uint32_t(peer.bytes[2]) << 8 |
                  peer.bytes[3];
    return ((ip ^ tunnelIp_) & mask) == 0;
}

// A datagram larger than the tunnel's packets would be cut into IP
// fragments, which ESP-IDF's lwIP doesn't put together by default.
uint16_t UdpLink::chunkFor(const PeerAddress& to) const {
    return tunnelled(to) ? tunnelChunk_.load() : options_.fragmentSize;
}

UdpLink::Sought* UdpLink::sought(const PeerAddress& address) {
    for (Sought& s : sought_) {
        if (s.address == address) return &s;
    }
    return nullptr;
}

void UdpLink::seek(const std::vector<PeerAddress>& addresses, size_t atOnce) {
    {
        MutexGuard guard(mutex_);
        uint32_t t = now();
        std::vector<Sought> next;
        uint32_t fresh = 0;
        for (const PeerAddress& a : addresses) {
            if (const Sought* known = sought(a)) {
                next.push_back(*known);
            } else {
                next.push_back(Sought{a, t + kSeekApartMs * fresh++, options_.advertiseMs, false});
            }
        }
        sought_ = std::move(next);
        atOnce_ = atOnce;
    }
    endpoint_.wake();
}

void UdpLink::seekAgain(uint32_t t) {
    uint32_t i = 0;
    for (Sought& s : sought_) s = Sought{s.address, t + kSeekApartMs * i++, options_.advertiseMs, false};
}

UdpLink::Peer* UdpLink::peerAt(const PeerAddress& address) {
    for (Peer& p : peers_) {
        if (p.address == address) return &p;
    }
    return nullptr;
}

bool UdpLink::beside(const PeerAddress& device) const {
    if (!device.length) return false;
    for (const Peer& p : peers_) {
        if (p.advertised && p.device == device && !tunnelled(p.address)) return true;
    }
    return false;
}

// Each exchange with a VPN's node may cost both ends a handshake (a third of
// a second of a classic ESP32), once the VPN has more of them than it keeps
// sessions: they are then spread to one in advertiseMs, all nodes together.
uint32_t UdpLink::wantedMs(const PeerAddress& device) {
    if (beside(device)) return kSeekBesideMs;
    if (!atOnce_ || sought_.size() <= atOnce_) return options_.advertiseMs;
    size_t only = 0;
    for (const Sought& s : sought_) {
        const Peer* p = s.ours ? peerAt(s.address) : nullptr;
        if (p && p->advertised && !beside(p->device)) only++;
    }
    if (only <= atOnce_) return options_.advertiseMs;
    uint64_t ms = uint64_t(options_.advertiseMs) * only;
    return ms < kSeekBesideMs ? static_cast<uint32_t>(ms) : kSeekBesideMs;
}

uint32_t UdpLink::timeoutMs(const Peer& p) const {
    return p.everyMs > options_.advertiseMs ? p.everyMs + options_.peerTimeoutMs : options_.peerTimeoutMs;
}

void UdpLink::besideLost(const PeerAddress& address, uint32_t t) {
    if (sought_.empty() || tunnelled(address)) return;
    const Peer* lost = peerAt(address);
    if (!lost || !lost->device.length) return;
    uint32_t i = 0;
    for (Sought& s : sought_) {
        if (s.now) i++;
        const Peer* p = s.ours && !s.now ? peerAt(s.address) : nullptr;
        if (!p || !p->advertised || p->device != lost->device) continue;
        s.now = true;
        s.dueMs = t + kSeekApartMs * i++;  // a whole network may be gone
    }
}

// Under mutex_. A query carries our advertisement and is answered with the
// other's, so one exchange keeps both nodes known to each other, and the one
// that asked last spares the other its turn. The nonce sets two nodes'
// turns apart.
void UdpLink::seekDue(uint32_t t) {
    if (!seeking()) return;
    for (Sought& s : sought_) {
        if (static_cast<int32_t>(t - s.dueMs) < 0) continue;
        if (s.ours) {
            const Peer* peer = peerAt(s.address);
            if (!peer || !peer->advertised) {
                s.ours = s.now = false;  // lost: looked for again
                s.waitMs = options_.advertiseMs;
            } else if (!s.now && t - peer->heardMs < peer->everyMs) {
                s.dueMs = peer->heardMs + peer->everyMs + nonce_ % kSeekApartMs;
                continue;
            }
        }
        sendAdvert(s.address, kQuery);
        s.dueMs = t + s.waitMs;
        if (!s.ours) s.waitMs = s.waitMs * 2 < kSeekMaxMs ? s.waitMs * 2 : kSeekMaxMs;
    }
}

void UdpLink::tellFound(uint8_t flags) {
    for (const Sought& s : sought_) {
        if (s.ours) sendAdvert(s.address, flags);
    }
}

bool UdpLink::sendDatagram(const PeerAddress& to, const uint8_t* head, size_t headLen, const uint8_t* body,
                           size_t bodyLen) {
    bool ok = send_ && send_(to, head, headLen, body, bodyLen);
    if (ok) {
        stats_.sent++;
    } else {
        stats_.refused++;
    }
    return ok;
}

// Sends the fragments in `mask`; a reliable message asks for an
// acknowledgement with the last one. A reliable message's fragments go only
// as far as the heap holds the network stack's copies of them above the
// floor (lwIP's, then the radio's: about twice a datagram each), at least
// one: the rest go when that acknowledgement says what is missing, so a
// large message is paced rather than all in flight at once (docs/DESIGN.md
// section 10.7). Measured on DEVKIT-V3: a peer's mirror snapshot, sent all
// at once, took the gateway 2 KB below its floor.
void UdpLink::transmit(const PeerAddress& to, uint32_t id, const std::string& data, uint16_t chunk, uint8_t count,
                       uint64_t mask, uint8_t flags, uint8_t* burst) {
    size_t size = chunk;
    if (flags & kReliable) {
        unsigned room = 0;
        while (heapAbove(2 * (room + 1) * (kHeader + size)) && room < count) room++;
        if (burst && *burst && room > *burst) room = *burst;
        unsigned sent = 0;
        for (unsigned i = 0; i < count; i++) {
            if (!(mask & flag(i))) continue;
            if (sent >= (room ? room : 1)) mask &= ~flag(i);
            sent++;
        }
    }
    unsigned last = 0;
    for (unsigned i = 0; i < count; i++) {
        if (mask & flag(i)) last = i;
    }
    uint8_t taken = 0;
    for (unsigned i = 0; i < count; i++) {
        if (!(mask & flag(i))) continue;
        Header h;
        h.type = kData;
        h.flags = static_cast<uint8_t>(flags | ((flags & kReliable) && i == last ? kAckRequest : 0));
        h.index = static_cast<uint8_t>(i);
        h.count = count;
        h.nonce = nonce_;
        h.id = id;
        h.chunk = chunk;
        h.length = static_cast<uint32_t>(data.size());
        size_t offset = i * size;
        size_t n = data.size() - offset < size ? data.size() - offset : size;
        uint8_t head[kHeader];
        writeHeader(head, h);
        if (sendDatagram(to, head, kHeader, reinterpret_cast<const uint8_t*>(data.data()) + offset, n)) {
            taken++;
        } else if (flags & kReliable) {
            // Refused (the network stack's buffers are full): the rest would
            // be too. The retransmission timer sends what is missing, rather
            // than retrying here under the link's lock, often the API's too.
            // Its bursts are cut to what was taken: refused, the fragment
            // asking for an acknowledgement never goes, and without one a
            // burst would start over from the same fragment for good.
            if (burst) *burst = taken ? taken : 1;
            break;
        }
    }
}

bool UdpLink::sendMessage(const PeerAddress& to, std::string&& message, Delivery delivery) {
    if (!running_ || message.size() > options_.maxMessage) {
        message.clear();  // never: only a full link is worth another try
        return false;
    }
    uint16_t size = chunkFor(to);
    if (message.size() > size_t(size) * kMaxFragments) {
        message.clear();
        return false;
    }
    uint8_t count = static_cast<uint8_t>(message.empty() ? 1 : (message.size() + size - 1) / size);
    // Broadcasts can't be acknowledged; LatestOnly and a probe go once too.
    bool broadcast = to.length == 0 || delivery == Delivery::BestEffort;
    bool reliable = delivery == Delivery::Reliable && !broadcast;
    {
        MutexGuard guard(mutex_);
        if (!running_) return false;
        if (reliable && outgoing_.size() >= options_.maxOutgoing) return false;
        // Kept until acknowledged: counted (allocated already).
        Reservation held;
        if (reliable) {
            held = outgoingBytes_.reserve(message.size(), budgetKey(to), true, false);
            if (!held) return false;
        }
        uint32_t id = takeId(to, broadcast);
        if (!reliable) {
            // Copies of a broadcast keep its id: receivers apply the first.
            uint8_t copies = broadcast && options_.broadcastCopies ? options_.broadcastCopies : 1;
            for (uint8_t c = 0; c < copies; c++) {
                transmit(to, id, message, size, count, allOf(count), broadcast ? kBroadcast : 0);
            }
            return true;
        }
        uint32_t t = now();
        // Kept for retransmissions: taken, not copied (a large reply on a
        // fragmented heap had no room for a second block).
        outgoing_.push_back(Outgoing{to, id, std::move(message), count, size, 0, 0, t + options_.ackTimeoutMs,
                                     options_.ackTimeoutMs, t + options_.sendTimeoutMs, std::move(held)});
        Outgoing& o = outgoing_.back();
        transmit(to, id, o.data, size, count, allOf(count), kReliable, &o.burst);
    }
    // Its retransmission is due before a sleeping worker would look.
    endpoint_.wake();
    return true;
}

// A receiver's window holds the 64 ids behind the newest message it
// completed. Numbered from one counter, a peer's messages to us would leave
// gaps for those it sends to others (64 go by in 200 ms on a gateway
// notifying 15 peers at 20 Hz): a later message completing first would push
// one awaiting its retransmission out of the window, and it would be taken
// for a repeat. So a peer that keeps broadcasts apart (the only messages it
// gets from us on another counter) gets its own count; one that doesn't,
// an older node, would take that count's ids, below the broadcasts', for
// repeats, and gets the common one.
uint32_t UdpLink::takeId(const PeerAddress& to, bool broadcast) {
    Peer* peer = nullptr;
    if (!broadcast) {
        for (Peer& p : peers_) {
            if (p.address == to) peer = &p;
        }
    }
    if (!peer || !peer->split) return nextId_++;
    // From the common count at first, so it lies above every id already
    // used, even after the peer was forgotten.
    if (!peer->nextId) peer->nextId = nextId_;
    uint32_t id = peer->nextId++;
    if (static_cast<int32_t>(peer->nextId - nextId_) > 0) nextId_ = peer->nextId;
    return id;
}

void UdpLink::sendAck(const PeerAddress& to, uint32_t id, uint8_t status, uint64_t got) {
    uint8_t buf[kHeader + 8];
    Header h;
    h.type = kAck;
    h.flags = kSplitIds;
    h.index = status;
    h.nonce = nonce_;
    h.id = id;
    writeHeader(buf, h);
    size_t len = kHeader;
    if (status == kPartial) {
        put64(buf + kHeader, got);
        len += 8;
    }
    sendDatagram(to, buf, len);
}

// {"name":"...","schema":"<8 hex digits>","id":"<MAC, 12 hex digits>","v":<protocol>,"max":...,
//  "group":"...","every":<seconds>} (the group when the endpoint has one, and
// then, through a tunnel, how often this node wants the exchange)
void UdpLink::sendAdvert(const PeerAddress& to, uint8_t flags) {
    std::string payload;
    if (advertising_ && !(flags & kBye)) {
        StringSink sink(payload);
        JsonWriter w(sink);
        w.beginObject();
        w.key("name");
        w.string(name_);
        char hex[16];
        snprintf(hex, sizeof(hex), "%08lx", static_cast<unsigned long>(hash_));
        w.key("schema");
        w.string(hex);
        if (device_.length == 6) {
            snprintf(hex, sizeof(hex), "%02x%02x%02x%02x%02x%02x", device_.bytes[0], device_.bytes[1],
                     device_.bytes[2], device_.bytes[3], device_.bytes[4], device_.bytes[5]);
            w.key("id");
            w.string(hex);
        }
        w.key("v");
        w.integer(kProtocolVersion);
        w.key("max");  // the largest message this node takes (docs/DESIGN.md section 14.1)
        w.uinteger(options_.maxMessage);
        if (!group_.empty()) {
            w.key("group");  // docs/DESIGN.md section 14.1
            w.string(group_);
            if (tunnelled(to)) {
                const Peer* p = peerAt(to);
                w.key("every");
                w.uinteger(wantedMs(p ? p->device : PeerAddress()) / 1000);
            }
        }
        w.endObject();
    }
    std::vector<uint8_t> buf(kHeader + payload.size());
    Header h;
    h.type = kAdvert;
    h.flags = static_cast<uint8_t>(flags | kSplitIds);
    h.nonce = nonce_;
    writeHeader(buf.data(), h);
    if (!payload.empty()) memcpy(buf.data() + kHeader, payload.data(), payload.size());
    // Periodic advertisements repeat anyway; queries and goodbyes don't.
    uint8_t copies = to.length == 0 && flags && options_.broadcastCopies ? options_.broadcastCopies : 1;
    for (uint8_t c = 0; c < copies; c++) sendDatagram(to, buf.data(), buf.size());
    if (to.length == 0 && !(flags & kBye)) advertisedMs_ = now();
}

bool UdpLink::needed(const Peer& p, uint32_t t) const {
    // Its window, while one of its messages may still be sent again.
    if ((p.unicast.any || p.broadcast.any) && t - p.heardMs < options_.sendTimeoutMs) return true;
    for (const Outgoing& o : outgoing_) {
        if (o.to == p.address) return true;
    }
    for (const Partial& q : partials_) {
        if (q.from == p.address) return true;
    }
    return false;
}

UdpLink::Peer* UdpLink::peerFor(const PeerAddress& from, uint32_t nonce, uint32_t t, bool& restarted,
                                PeerAddress& forgotten) {
    for (Peer& p : peers_) {
        if (p.address != from) continue;
        if (p.nonce != nonce) {
            restarted = true;
            p.nonce = nonce;
            p.unicast = Window();
            p.broadcast = Window();
            p.nextId = 0;
            p.split = false;
        }
        p.heardMs = t;
        return &p;
    }
    size_t most = options_.maxPeers;
    for (const Sought& s : sought_) most += s.ours;
    if (peers_.size() >= most && !peers_.empty()) {
        // Room: never a peer whose window a retransmission may need (it would
        // run again) or with messages in flight. Of the others, one that
        // doesn't advertise first, one without a window next (a bare query),
        // then the one heard from longest ago. An advertised peer forgotten
        // is reported silent: without its nonce, its restart would go
        // unseen.
        size_t pick = peers_.size();
        auto rank = [](const Peer& p) { return (p.advertised ? 2 : 0) + (p.unicast.any || p.broadcast.any ? 1 : 0); };
        for (size_t i = 0; i < peers_.size(); i++) {
            if (needed(peers_[i], t)) continue;
            if (pick == peers_.size() || rank(peers_[i]) < rank(peers_[pick]) ||
                (rank(peers_[i]) == rank(peers_[pick]) &&
                 static_cast<int32_t>(peers_[i].heardMs - peers_[pick].heardMs) < 0)) {
                pick = i;
            }
        }
        if (pick == peers_.size()) return nullptr;
        if (peers_[pick].advertised) forgotten = peers_[pick].address;
        peers_.erase(peers_.begin() + static_cast<std::ptrdiff_t>(pick));
    }
    Peer p;
    p.address = from;
    p.nonce = nonce;
    p.heardMs = t;
    peers_.push_back(p);
    return &peers_.back();
}

// Message ids grow by one per message; a 64-message window behind the newest
// one completed remembers which arrived. Older ones count as repeats.
bool UdpLink::seen(const Window& w, uint32_t id) {
    if (!w.any) return false;
    int32_t d = static_cast<int32_t>(w.newest - id);
    if (d < 0) return false;
    if (d >= 64) return true;
    return (w.bits & flag(static_cast<unsigned>(d))) != 0;
}

void UdpLink::markSeen(Window& w, uint32_t id) {
    if (!w.any) {
        w.any = true;
        w.newest = id;
        w.bits = 1;
        return;
    }
    int32_t d = static_cast<int32_t>(w.newest - id);
    if (d < 0) {
        uint32_t shift = id - w.newest;
        w.bits = shift >= 64 ? 0 : w.bits << shift;
        w.bits |= 1;
        w.newest = id;
    } else if (d < 64) {
        w.bits |= flag(static_cast<unsigned>(d));
    }
}

void UdpLink::dropPartials(const PeerAddress& from) {
    for (size_t i = 0; i < partials_.size();) {
        if (partials_[i].from == from) {
            partials_.erase(partials_.begin() + static_cast<std::ptrdiff_t>(i));
        } else {
            i++;
        }
    }
}

Reservation UdpLink::makeRoom(const PeerAddress& from, size_t bytes) {
    for (;;) {
        // About to be allocated: the heap floor and one block too.
        Reservation r = reassembly_.reserve(bytes, budgetKey(from), true, true, mallocPool(bytes));
        if (r || partials_.empty()) return r;
        // The sender's own oldest first, so one peer can't push out others.
        size_t oldest = partials_.size();
        for (int pass = 0; pass < 2 && oldest == partials_.size(); pass++) {
            for (size_t i = 0; i < partials_.size(); i++) {
                if (pass == 0 && partials_[i].from != from) continue;
                if (oldest == partials_.size() ||
                    static_cast<int32_t>(partials_[i].touchedMs - partials_[oldest].touchedMs) < 0) {
                    oldest = i;
                }
            }
        }
        partials_.erase(partials_.begin() + static_cast<std::ptrdiff_t>(oldest));
        stats_.dropped++;
    }
}

void UdpLink::handleData(const PeerAddress& from, Peer& peer, const uint8_t* data, size_t len, uint32_t t,
                         std::vector<Inbound>& out) {
    Header h;
    readHeader(data, len, h);
    const uint8_t* payload = data + kHeader;
    size_t n = len - kHeader;
    // Every fragment but the last holds `chunk` bytes, the last 1 to `chunk`.
    bool ok = h.count >= 1 && h.count <= kMaxFragments && h.index < h.count;
    if (ok && h.count == 1) {
        ok = n == h.length;
    } else if (ok) {
        uint64_t before = uint64_t(h.count - 1) * h.chunk;
        ok = h.chunk > 0 && h.length > before && h.length <= before + h.chunk &&
             n == (h.index + 1u < h.count ? h.chunk : h.length - before);
    }
    if (!ok) {
        stats_.dropped++;
        return;
    }
    bool reliable = h.flags & kReliable;
    Window& window = (h.flags & kBroadcast) ? peer.broadcast : peer.unicast;
    if (h.length > options_.maxMessage) {
        stats_.dropped++;
        if (reliable) sendAck(from, h.id, kRejected, 0);
        return;
    }
    if (seen(window, h.id)) {
        stats_.duplicates++;
        if (reliable && (h.flags & kAckRequest || h.count == 1)) sendAck(from, h.id, kComplete, 0);
        return;
    }
    if (h.count == 1) {
        markSeen(window, h.id);
        if (reliable) sendAck(from, h.id, kComplete, 0);
        out.push_back(Inbound{from, std::string(reinterpret_cast<const char*>(payload), n), reliable,
                              (h.flags & kBroadcast) != 0});
        return;
    }
    Partial* p = nullptr;
    for (Partial& q : partials_) {
        if (q.from == from && q.nonce == h.nonce && q.id == h.id) p = &q;
    }
    if (p && (p->count != h.count || p->chunk != h.chunk || p->data.size() != h.length)) {
        stats_.dropped++;
        return;
    }
    if (!p) {
        // A heap too fragmented for the message: dropped, and the sender
        // tries again, rather than an abort.
        Reservation held = makeRoom(from, h.length);
        if (!held) {
            stats_.dropped++;
            return;
        }
        partials_.push_back(Partial{from, h.nonce, h.id, std::string(h.length, '\0'), 0, h.chunk, h.count,
                                    static_cast<uint8_t>(h.flags & (kReliable | kBroadcast)), t, std::move(held)});
        p = &partials_.back();
        p->held.settle();
    }
    memcpy(&p->data[size_t(h.index) * h.chunk], payload, n);
    p->got |= flag(h.index);
    p->touchedMs = t;
    if (p->got == allOf(p->count)) {
        markSeen(window, h.id);
        bool rel = p->flags & kReliable;
        if (rel) sendAck(from, h.id, kComplete, 0);
        out.push_back(Inbound{from, std::move(p->data), rel, (p->flags & kBroadcast) != 0});
        partials_.erase(partials_.begin() + (p - partials_.data()));
    } else if (reliable && (h.flags & kAckRequest)) {
        sendAck(from, h.id, kPartial, p->got);
    }
}

void UdpLink::handleAck(const PeerAddress& from, const uint8_t* data, size_t len, uint32_t t) {
    Header h;
    readHeader(data, len, h);
    for (size_t i = 0; i < outgoing_.size(); i++) {
        Outgoing& o = outgoing_[i];
        if (o.id != h.id || o.to != from) continue;
        if (h.index == kPartial && len >= kHeader + 8) {
            o.acked |= get64(data + kHeader) & allOf(o.count);
            uint64_t missing = allOf(o.count) & ~o.acked;
            if (missing) {
                // Only what is missing goes again, at once.
                transmit(o.to, o.id, o.data, o.chunk, o.count, missing, kReliable, &o.burst);
                stats_.retransmits += bits(missing);
                o.probeMs = t + o.backoffMs;
                return;
            }
        } else if (h.index == kRejected) {
            stats_.failed++;
        } else if (h.index != kComplete) {
            return;
        }
        outgoing_.erase(outgoing_.begin() + static_cast<std::ptrdiff_t>(i));
        return;
    }
}

void UdpLink::onSide(SideFn fn) { onSide_ = std::move(fn); }

void UdpLink::setMicros(std::function<uint64_t()> micros) { micros_ = std::move(micros); }

uint64_t UdpLink::micros() const { return micros_ ? micros_() : uint64_t(now()) * 1000u; }

bool UdpLink::sendSide(const PeerAddress& to, const uint8_t* data, size_t len, uint64_t* sentUs) {
    if (len > options_.fragmentSize || (len && !data)) return false;
    MutexGuard guard(mutex_);
    if (!running_) return false;
    uint8_t head[kSideHeader];
    head[0] = kSideMagic;
    head[1] = static_cast<uint8_t>(kSideVersion << 4);
    put32(head + 2, nonce_);
    bool ok = sendDatagram(to, head, sizeof(head), data, len);
    if (sentUs) *sentUs = micros();
    if (ok) stats_.sideSent++;
    return ok;
}

void UdpLink::sideDatagram(const PeerAddress& from, const uint8_t* data, size_t len, uint64_t rxUs) {
    if (len < kSideHeader || (data[1] >> 4) != kSideVersion) {
        MutexGuard guard(mutex_);
        stats_.dropped++;
        return;
    }
    {
        MutexGuard guard(mutex_);
        if (!running_ || get32(data + 2) == nonce_) return;  // our own broadcast, looped back
        stats_.received++;
        if (!onSide_) {
            stats_.dropped++;
            return;
        }
        stats_.sideReceived++;
    }
    onSide_(from, endpoint_.deviceOf(from), data + kSideHeader, len - kSideHeader, rxUs);
}

void UdpLink::packet(const PeerAddress& from, const uint8_t* data, size_t len) {
    packet(from, data, len, len && data[0] == kSideMagic ? micros() : 0);
}

void UdpLink::packet(const PeerAddress& from, const uint8_t* data, size_t len, uint64_t rxUs) {
    Header h;
    if (!running_) return;
    if (len && data[0] == kSideMagic) return sideDatagram(from, data, len, rxUs);
    if (!readHeader(data, len, h)) {
        MutexGuard guard(mutex_);
        stats_.dropped++;
        return;
    }
    std::vector<Inbound> inbound;
    bool restarted = false, announced = false, bye = false;
    PeerAddress forgotten;
    std::string name;
    uint32_t hash = 0;
    PeerAddress device;
    uint8_t protocol = 1;
    size_t maxMessage = 0;
    std::string group;
    {
        MutexGuard guard(mutex_);
        if (!running_ || h.nonce == nonce_) return;  // our own broadcast, looped back
        stats_.received++;
        uint32_t t = now();
        Peer* peer = peerFor(from, h.nonce, t, restarted, forgotten);
        if (!peer) {
            // The table holds only peers it must keep: the sender tries again.
            stats_.dropped++;
            return;
        }
        if (restarted) {
            // What we were sending to its previous run is moot.
            dropPartials(from);
            for (size_t i = 0; i < outgoing_.size();) {
                if (outgoing_[i].to == from) {
                    outgoing_.erase(outgoing_.begin() + static_cast<std::ptrdiff_t>(i));
                } else {
                    i++;
                }
            }
        }
        // A peer that keeps our broadcasts apart says so in what it sends
        // back: from then on, our messages to it are numbered on their own.
        if ((h.type == kAck || h.type == kAdvert) && (h.flags & kSplitIds)) peer->split = true;
        if (h.type == kData) {
            handleData(from, *peer, data, len, t, inbound);
        } else if (h.type == kAck) {
            handleAck(from, data, len, t);
        } else if (h.type == kAdvert) {
            if (h.flags & kBye) {
                peer->advertised = false;
                bye = true;
            } else if (len > kHeader) {
                detail::Advert a;
                if (detail::parseAdvert(std::string_view(reinterpret_cast<const char*>(data + kHeader), len - kHeader),
                                        a) &&
                    a.hasName && a.hasSchema) {
                    name = std::move(a.name);
                    protocol = a.protocol;
                    maxMessage = a.maxMessage;
                    hash = a.schemaHash;
                    device = a.device;
                    group = std::move(a.group);
                    peer->advertised = true;
                    announced = true;
                    peer->device = device;
                    peer->everyMs = options_.advertiseMs;
                    if (a.everyS && tunnelled(from)) {
                        uint32_t theirs = uint32_t(a.everyS) * 1000, ours = wantedMs(device);
                        if (theirs > kSeekBesideMs) theirs = kSeekBesideMs;
                        peer->everyMs = theirs > ours ? theirs : ours;
                    }
                    if (Sought* s = sought(from)) {
                        s->ours = groupsMeet(group_, group);
                        s->now = false;
                        s->waitMs = s->ours ? options_.advertiseMs : kSeekMaxMs;
                        s->dueMs = t + (s->ours ? peer->everyMs : kSeekMaxMs) + nonce_ % kSeekApartMs;
                    }
                } else {
                    stats_.dropped++;
                }
            }
            if ((h.flags & kQuery) && advertising_) sendAdvert(from, 0);
        } else {
            stats_.dropped++;
        }
    }
    if (forgotten.length) endpoint_.forgetPeer(forgotten, PeerLoss::Silent);
    // A peer that restarted lost its calls and subscriptions: forget them.
    if (restarted) endpoint_.forgetPeer(from, PeerLoss::Restarted);
    for (Inbound& in : inbound) endpoint_.receive(in.from, std::move(in.data), in.reliable, in.broadcast);
    if (announced) endpoint_.peerSeen(from, name, hash, device, protocol, maxMessage, group);
    if (bye) endpoint_.forgetPeer(from, PeerLoss::Goodbye);
}

bool UdpLink::tick() {
    std::vector<std::pair<PeerAddress, PeerLoss>> lost;
    {
        MutexGuard guard(mutex_);
        uint32_t t = now();
        if (running_) {
            for (size_t i = 0; i < outgoing_.size();) {
                Outgoing& o = outgoing_[i];
                if (static_cast<int32_t>(t - o.deadlineMs) >= 0) {
                    // Unreachable: what else waits for it fails with it.
                    stats_.failed++;
                    PeerAddress to = o.to;
                    lost.emplace_back(to, PeerLoss::Failed);
                    besideLost(to, t);
                    for (size_t j = 0; j < outgoing_.size();) {
                        if (outgoing_[j].to == to) {
                            outgoing_.erase(outgoing_.begin() + static_cast<std::ptrdiff_t>(j));
                        } else {
                            j++;
                        }
                    }
                    i = 0;
                    continue;
                }
                if (static_cast<int32_t>(t - o.probeMs) >= 0) {
                    uint64_t missing = allOf(o.count) & ~o.acked;
                    transmit(o.to, o.id, o.data, o.chunk, o.count, missing, kReliable, &o.burst);
                    stats_.retransmits += bits(missing);
                    o.backoffMs = o.backoffMs * 2 > 1000 ? 1000 : o.backoffMs * 2;
                    o.probeMs = t + o.backoffMs;
                }
                i++;
            }
            for (size_t i = 0; i < partials_.size();) {
                if (t - partials_[i].touchedMs >= options_.sendTimeoutMs) {
                    partials_.erase(partials_.begin() + static_cast<std::ptrdiff_t>(i));
                    stats_.dropped++;
                } else {
                    i++;
                }
            }
            for (Peer& p : peers_) {
                if (p.advertised && t - p.heardMs >= timeoutMs(p)) {
                    p.advertised = false;
                    besideLost(p.address, t);
                    lost.emplace_back(p.address, PeerLoss::Silent);
                }
            }
            if (advertising_ && t - advertisedMs_ >= options_.advertiseMs) sendAdvert(PeerAddress(), 0);
            seekDue(t);
        }
    }
    for (const auto& p : lost) endpoint_.forgetPeer(p.first, p.second);
    return endpoint_.process() || !lost.empty();
}

uint32_t UdpLink::nextDelayMs(uint32_t most) {
    Deadline d(now());
    {
        MutexGuard guard(mutex_);
        if (running_) {
            for (const Outgoing& o : outgoing_) {
                d.at(o.probeMs);
                d.at(o.deadlineMs);
            }
            for (const Partial& p : partials_) d.at(p.touchedMs + options_.sendTimeoutMs);
            for (const Peer& p : peers_) {
                if (p.advertised) d.at(p.heardMs + timeoutMs(p));
            }
            if (advertising_) d.at(advertisedMs_ + options_.advertiseMs);
            if (seeking()) {
                for (const Sought& s : sought_) d.at(s.dueMs);
            }
        }
    }
    endpoint_.nextTick(d);
    uint32_t delay = d.delay(most);
    return delay < most ? delay : most;
}

UdpLink::Stats UdpLink::stats() const {
    MutexGuard guard(mutex_);
    return stats_;
}

}  // namespace tesser
