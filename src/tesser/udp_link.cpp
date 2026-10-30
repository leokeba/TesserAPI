#include "tesser/udp_link.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "nowtp/engine.h"
#include "tesser/api.h"
#include "tesser/json_writer.h"

namespace tesser {

// PROTOTYPE: UdpLink over NowTP's Engine (2026-10-27 review, Flash). Not wire
// compatible with version 1. Every datagram starts with an 8-byte header:
//   0 magic 'T'   1 version << 4 | type   2 flags   3 reserved   4 sender's nonce
// then, for a frame, one NowTP frame; for an advertisement, its JSON. The
// engine does fragments, acknowledgements, retransmissions and duplicates;
// what is left here is what it doesn't know of: peers' restarts, discovery,
// broadcasts to every network, and locking (it is single-threaded).
namespace {

constexpr uint8_t kMagic = 0x54;
constexpr uint8_t kVersion = 2;
constexpr size_t kHeader = 8;
constexpr uint8_t kFrame = 0;
constexpr uint8_t kAdvert = 2;
constexpr uint8_t kPort = 1;

// advertisement flags
constexpr uint8_t kQuery = 0x01;
constexpr uint8_t kBye = 0x02;

struct Header {
    uint8_t type = 0;
    uint8_t flags = 0;
    uint32_t nonce = 0;
};

void writeHeader(uint8_t* p, const Header& h) {
    p[0] = kMagic;
    p[1] = static_cast<uint8_t>(kVersion << 4 | h.type);
    p[2] = h.flags;
    p[3] = 0;
    for (int i = 0; i < 4; i++) p[4 + i] = static_cast<uint8_t>(h.nonce >> (8 * i));
}

bool readHeader(const uint8_t* p, size_t len, Header& h) {
    if (len < kHeader || p[0] != kMagic || (p[1] >> 4) != kVersion) return false;
    h.type = p[1] & 0x0f;
    h.flags = p[2];
    h.nonce = 0;
    for (int i = 3; i >= 0; i--) h.nonce = (h.nonce << 8) | p[4 + i];
    return true;
}

nowtp::Mac macOf(const PeerAddress& a) { return a.length ? nowtp::Mac::from(a.bytes) : nowtp::Mac::broadcast(); }
PeerAddress addressOf(const nowtp::Mac& m) { return m.isBroadcast() ? PeerAddress() : PeerAddress::fromBytes(m.bytes, 6); }

}  // namespace

// A UDP socket as the engine's radio: a frame "sent" is delivered as far as
// it knows, as soon as it is handed over, so the engine paces nothing.
class UdpLink::FrameLink : public nowtp::Link {
public:
    explicit FrameLink(UdpLink& link) : link_(link) {}
    nowtp::Status sendFrame(const nowtp::Mac& dst, const uint8_t* data, size_t len) override {
        if (!link_.sendFrame(addressOf(dst), data, len)) return nowtp::Status::QueueFull;
        sent = true;
        return nowtp::Status::Ok;
    }
    size_t maxFrameSize(const nowtp::Mac&) const override {
        return size_t(link_.options_.fragmentSize) + nowtp::wire::kFragmentHeaderSize;
    }
    bool sent = false;

private:
    UdpLink& link_;
};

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
      endpoint_(
          api, TransportKind::Udp,
          [this](const PeerAddress& to, std::string m, Delivery d) { return sendMessage(to, std::move(m), d); },
          std::move(clock), withLink(endpointOptions, options)),
      api_(api) {
    if (options_.fragmentSize < 64) options_.fragmentSize = 64;
    if (!options_.maxPeers) options_.maxPeers = endpointOptions.maxMounted + 8;
    link_.reset(new FrameLink(*this));
}

UdpLink::~UdpLink() { running_ = false; }

DatagramEndpoint::Options UdpLink::withLink(DatagramEndpoint::Options o, const Options& link) {
    o.maxMessage = link.maxMessage;
    return o;
}

void UdpLink::start(uint32_t nonce) {
    MutexGuard guard(mutex_);
    nonce_ = nonce;
    peers_.clear();
    nowtp::Config c;
    c.maxMessageSize = options_.maxMessage;
    c.maxTxMessages = static_cast<uint8_t>(options_.maxOutgoing);
    c.maxTxMessagesPerPeer = static_cast<uint8_t>(options_.maxOutgoing);
    if (options_.outgoingBytes) c.maxTxBytes = options_.outgoingBytes;
    if (options_.outgoingBytesPerPeer) c.maxTxBytesPerPeer = options_.outgoingBytesPerPeer;
    if (options_.reassemblyBytes) c.maxRxBytes = options_.reassemblyBytes;
    c.rxTimeoutMs = options_.sendTimeoutMs;
    c.sendTimeoutMs = options_.sendTimeoutMs;
    c.ackTimeoutMs = options_.ackTimeoutMs;
    c.frameSentTimeoutMs = 50;
    c.recentSenders = static_cast<uint8_t>(options_.maxPeers > 255 ? 255 : options_.maxPeers);
    engine_.reset(new nowtp::Engine(*link_, c, static_cast<uint16_t>(nonce)));
    engine_->listen(kPort, [this](const nowtp::Message& m) {
        // Under mutex_: for the endpoint after it. What isn't reliable was
        // sent BestEffort, or to everyone: both count as broadcast.
        inbound_.push_back(Inbound{addressOf(m.src), std::string(reinterpret_cast<const char*>(m.data), m.len),
                                   m.reliable, !m.reliable});
    });
    running_ = true;
    // Advertising nodes answer the query; ours goes with it.
    sendAdvert(PeerAddress(), kQuery);
}

void UdpLink::stop() {
    std::vector<PeerAddress> peers;
    {
        MutexGuard guard(mutex_);
        if (!running_) return;
        if (advertising_) sendAdvert(PeerAddress(), kBye);
        running_ = false;
        for (const Peer& p : peers_) peers.push_back(p.address);
        peers_.clear();
        if (engine_) engine_->cancelAll();
        undelivered_.clear();
        inbound_.clear();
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
    {
        MutexGuard guard(mutex_);
        advertising_ = true;
        hash_ = hash;
        if (running_) sendAdvert(PeerAddress(), 0);
    }
    // From now on tick() re-advertises when the tree changes.
    endpoint_.autoAdvertise(
        [this](uint32_t h) {
            MutexGuard guard(mutex_);
            hash_ = h;
            if (running_) sendAdvert(PeerAddress(), 0);
        },
        hash);
    return true;
}

void UdpLink::mountPeers(Object& parent, uint32_t mirrorIntervalMs) {
    endpoint_.mountPeers(parent, mirrorIntervalMs);
    MutexGuard guard(mutex_);
    if (running_) sendAdvert(PeerAddress(), kQuery);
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

bool UdpLink::sendFrame(const PeerAddress& to, const uint8_t* frame, size_t len) {
    Header h;
    h.type = kFrame;
    h.nonce = nonce_;
    uint8_t head[kHeader];
    writeHeader(head, h);
    uint8_t copies = to.length == 0 && options_.broadcastCopies ? options_.broadcastCopies : 1;
    bool ok = true;
    for (uint8_t c = 0; c < copies; c++) ok = sendDatagram(to, head, kHeader, frame, len) && ok;
    return ok;
}

void UdpLink::settle(uint32_t t) {
    while (link_->sent) {
        link_->sent = false;
        engine_->onFrameSent(true, t);
    }
}

bool UdpLink::sendMessage(const PeerAddress& to, std::string message, Delivery delivery) {
    if (!running_ || message.size() > options_.maxMessage) return false;
    bool broadcast = to.length == 0 || delivery == Delivery::BestEffort;
    bool reliable = delivery == Delivery::Reliable && !broadcast;
    {
        MutexGuard guard(mutex_);
        if (!running_) return false;
        nowtp::SendOptions o;
        o.reliable = reliable;
        uint32_t t = now();
        PeerAddress peer = to;
        nowtp::CompletionHandler done;
        if (reliable) {
            done = [this, peer](nowtp::Status s) {
                if (s == nowtp::Status::Ok || s == nowtp::Status::Cancelled) return;
                stats_.failed++;
                undelivered_.push_back(peer);
            };
        }
        nowtp::Status s = engine_->send(macOf(to), kPort, reinterpret_cast<const uint8_t*>(message.data()),
                                        message.size(), o, std::move(done), t);
        if (s != nowtp::Status::Ok) return false;
        settle(t);
    }
    if (reliable) endpoint_.wake();
    return true;
}

// {"name":"...","schema":"<8 hex digits>","id":"<MAC, 12 hex digits>","v":<protocol>}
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
        w.endObject();
    }
    std::vector<uint8_t> buf(kHeader + payload.size());
    Header h;
    h.type = kAdvert;
    h.flags = flags;
    h.nonce = nonce_;
    writeHeader(buf.data(), h);
    if (!payload.empty()) memcpy(buf.data() + kHeader, payload.data(), payload.size());
    // Periodic advertisements repeat anyway; queries and goodbyes don't.
    uint8_t copies = to.length == 0 && flags && options_.broadcastCopies ? options_.broadcastCopies : 1;
    for (uint8_t c = 0; c < copies; c++) sendDatagram(to, buf.data(), buf.size());
    if (to.length == 0 && !(flags & kBye)) advertisedMs_ = now();
}

UdpLink::Peer* UdpLink::peerFor(const PeerAddress& from, uint32_t nonce, uint32_t t, bool& restarted,
                                PeerAddress& forgotten) {
    for (Peer& p : peers_) {
        if (p.address != from) continue;
        if (p.nonce != nonce) {
            restarted = true;
            p.nonce = nonce;
        }
        p.heardMs = t;
        return &p;
    }
    if (peers_.size() >= options_.maxPeers && !peers_.empty()) {
        // The engine keeps its own memory of senders: here, one that
        // doesn't advertise goes first, then the one heard from longest ago.
        size_t pick = 0;
        auto rank = [](const Peer& p) { return p.advertised ? 1 : 0; };
        for (size_t i = 1; i < peers_.size(); i++) {
            if (rank(peers_[i]) < rank(peers_[pick]) ||
                (rank(peers_[i]) == rank(peers_[pick]) &&
                 static_cast<int32_t>(peers_[i].heardMs - peers_[pick].heardMs) < 0)) {
                pick = i;
            }
        }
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

void UdpLink::packet(const PeerAddress& from, const uint8_t* data, size_t len) {
    Header h;
    if (!running_) return;
    if (!readHeader(data, len, h)) {
        MutexGuard guard(mutex_);
        stats_.dropped++;
        return;
    }
    std::vector<Inbound> inbound;
    std::vector<PeerAddress> undelivered;
    bool restarted = false, announced = false, bye = false;
    PeerAddress forgotten;
    std::string name;
    uint32_t hash = 0;
    PeerAddress device;
    uint8_t protocol = 1;
    size_t maxMessage = 0;
    {
        MutexGuard guard(mutex_);
        if (!running_ || h.nonce == nonce_) return;  // our own broadcast, looped back
        stats_.received++;
        uint32_t t = now();
        Peer* peer = peerFor(from, h.nonce, t, restarted, forgotten);
        if (h.type == kFrame) {
            engine_->onFrameReceived(macOf(from), data + kHeader, len - kHeader, t);
            settle(t);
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
                    peer->advertised = true;
                    announced = true;
                } else {
                    stats_.dropped++;
                }
            }
            if ((h.flags & kQuery) && advertising_) sendAdvert(from, 0);
        } else {
            stats_.dropped++;
        }
        inbound.swap(inbound_);
        undelivered.swap(undelivered_);
    }
    if (forgotten.length) endpoint_.forgetPeer(forgotten, PeerLoss::Silent);
    // A peer that restarted lost its calls and subscriptions: forget them.
    if (restarted) endpoint_.forgetPeer(from, PeerLoss::Restarted);
    for (Inbound& in : inbound) {
        endpoint_.receive(in.from, std::move(in.data), in.reliable, in.broadcast);
    }
    for (const PeerAddress& p : undelivered) endpoint_.forgetPeer(p, PeerLoss::Failed);
    if (announced) endpoint_.peerSeen(from, name, hash, device, protocol, maxMessage);
    if (bye) endpoint_.forgetPeer(from, PeerLoss::Goodbye);
}

bool UdpLink::tick() {
    std::vector<PeerAddress> silent;
    std::vector<PeerAddress> undelivered;
    std::vector<Inbound> inbound;
    {
        MutexGuard guard(mutex_);
        uint32_t t = now();
        if (running_) {
            engine_->tick(t);
            settle(t);
            for (Peer& p : peers_) {
                if (p.advertised && t - p.heardMs >= options_.peerTimeoutMs) {
                    p.advertised = false;
                    silent.push_back(p.address);
                }
            }
            if (advertising_ && t - advertisedMs_ >= options_.advertiseMs) sendAdvert(PeerAddress(), 0);
            undelivered.swap(undelivered_);
            inbound.swap(inbound_);
        }
    }
    for (Inbound& in : inbound) endpoint_.receive(in.from, std::move(in.data), in.reliable, in.broadcast);
    for (const PeerAddress& p : silent) endpoint_.forgetPeer(p, PeerLoss::Silent);
    for (const PeerAddress& p : undelivered) endpoint_.forgetPeer(p, PeerLoss::Failed);
    return endpoint_.process() || !silent.empty() || !undelivered.empty();
}

uint32_t UdpLink::nextDelayMs(uint32_t most) {
    Deadline d(now());
    {
        MutexGuard guard(mutex_);
        if (running_) {
            nowtp::Deadline e(d.now());
            engine_->nextTick(e);
            if (e.delay(UINT32_MAX) != UINT32_MAX) d.in(e.delay(0));
            for (const Peer& p : peers_) {
                if (p.advertised) d.at(p.heardMs + options_.peerTimeoutMs);
            }
            if (advertising_) d.at(advertisedMs_ + options_.advertiseMs);
        }
    }
    endpoint_.nextTick(d);
    uint32_t delay = d.delay(most);
    return delay < most ? delay : most;
}

UdpLink::Stats UdpLink::stats() const {
    MutexGuard guard(mutex_);
    Stats s = stats_;
    if (engine_) {
        s.retransmits = engine_->stats().retransmissions;
        s.duplicates = 0;  // the engine doesn't count them
    }
    return s;
}

}  // namespace tesser
