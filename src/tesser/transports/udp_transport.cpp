#include "tesser/transports/udp_transport.h"

#if defined(ESP_PLATFORM)

#include <errno.h>
#include <stdio.h>
#include <string.h>

#include "esp_idf_version.h"
#include "esp_mac.h"
#include "esp_netif.h"
#include "esp_random.h"
#include "esp_timer.h"
#include "lwip/inet.h"
#include "lwip/sockets.h"

namespace tesser {

namespace {

uint32_t nowMs() { return static_cast<uint32_t>(esp_timer_get_time() / 1000); }

PeerAddress fromSockaddr(const sockaddr_in& a) {
    uint8_t b[6];
    memcpy(b, &a.sin_addr.s_addr, 4);  // network order: a.b.c.d
    uint16_t port = ntohs(a.sin_port);
    b[4] = static_cast<uint8_t>(port >> 8);
    b[5] = static_cast<uint8_t>(port);
    return PeerAddress::fromBytes(b, 6);
}

sockaddr_in toSockaddr(const PeerAddress& p) {
    sockaddr_in a = {};
    a.sin_family = AF_INET;
    memcpy(&a.sin_addr.s_addr, p.bytes, 4);
    a.sin_port = htons(static_cast<uint16_t>(p.bytes[4] << 8 | p.bytes[5]));
    return a;
}

constexpr size_t kMaxInterfaces = 6;

struct Netifs {
    esp_netif_t* list[kMaxInterfaces];
    size_t count = 0;
};

#if ESP_IDF_VERSION >= ESP_IDF_VERSION_VAL(5, 2, 0)
bool collect(esp_netif_t* netif, void* ctx) {
    auto* found = static_cast<Netifs*>(ctx);
    if (found->count < kMaxInterfaces) found->list[found->count++] = netif;
    return false;  // visit them all
}
#endif

Netifs allNetifs() {
    Netifs found;
#if ESP_IDF_VERSION >= ESP_IDF_VERSION_VAL(5, 2, 0)
    esp_netif_find_if(&collect, &found);
#else
    for (esp_netif_t* n = esp_netif_next(nullptr); n && found.count < kMaxInterfaces; n = esp_netif_next(n)) {
        found.list[found.count++] = n;
    }
#endif
    return found;
}

bool startsWith(const char* s, const char* prefix) { return s && strncmp(s, prefix, strlen(prefix)) == 0; }

// What an esp_netif is, by its key (ESP-IDF's and Arduino's defaults:
// WIFI_STA_DEF, WIFI_AP_DEF, ETH_DEF, ...) or its description.
NetInterface typeOf(esp_netif_t* n) {
    const char* key = esp_netif_get_ifkey(n);
    const char* desc = esp_netif_get_desc(n);
    if (startsWith(key, "WIFI_STA") || startsWith(desc, "sta")) return NetInterface::Wifi;
    if (startsWith(key, "WIFI_AP") || startsWith(desc, "ap")) return NetInterface::Ap;
    if (startsWith(key, "ETH") || startsWith(desc, "eth")) return NetInterface::Ethernet;
    return NetInterface::Any;
}

}  // namespace

uint8_t UdpTransport::interfaceBit(NetInterface iface) {
    switch (iface) {
        case NetInterface::Ethernet: return kEthernet;
        case NetInterface::Wifi: return kWifi;
        case NetInterface::Ap: return kAp;
        case NetInterface::Tunnel: return kTunnel;
        case NetInterface::Any: break;
    }
    return 0;
}

uint8_t UdpTransport::candidates(const PeerAddress& peer) const {
    NetInterface bound = bound_.load();
    if (bound != NetInterface::Any) return interfaceBit(bound);
    if (peer.length < 4) return 0;
    // Not among ESP-IDF's interfaces: the link was told of it.
    if (link_.tunnelled(peer)) return kTunnel;
    uint32_t ip;
    memcpy(&ip, peer.bytes, 4);  // network order, like esp_netif's
    Netifs found = allNetifs();
    uint8_t bits = 0;
    for (size_t i = 0; i < found.count; i++) {
        esp_netif_ip_info_t info;
        if (!esp_netif_is_netif_up(found.list[i]) || esp_netif_get_ip_info(found.list[i], &info) != ESP_OK ||
            info.ip.addr == 0) {
            continue;
        }
        if (((ip ^ info.ip.addr) & info.netmask.addr) == 0) bits |= interfaceBit(typeOf(found.list[i]));
    }
    if (!bits) {
        // Beyond every subnet: the default route's interface.
        if (esp_netif_t* d = esp_netif_get_default_netif()) bits = interfaceBit(typeOf(d));
    }
    return bits;
}

NetInterface UdpTransport::interfaceOf(const PeerAddress& peer) const {
    switch (candidates(peer)) {
        case kEthernet: return NetInterface::Ethernet;
        case kWifi: return NetInterface::Wifi;
        case kAp: return NetInterface::Ap;
        case kTunnel: return NetInterface::Tunnel;
        default: return NetInterface::Any;  // several, or none known
    }
}

// A peer reached only by interfaces UDP mustn't use is ignored both ways.
bool UdpTransport::allowed(const PeerAddress& peer) const {
    uint8_t mask = interfaces_.load();
    if (mask == kAllInterfaces || bound_.load() != NetInterface::Any) return true;
    uint8_t c = candidates(peer);
    return !c || (c & mask);
}

UdpTransport::UdpTransport(Api* api, UdpLink::Options options, DatagramEndpoint::Options endpointOptions)
    : link_(
          api,
          [this](const PeerAddress& to, const uint8_t* head, size_t headLen, const uint8_t* body, size_t bodyLen) {
              return sendTo(to, head, headLen, body, bodyLen);
          },
          &nowMs, options, endpointOptions) {
    link_.endpoint().classifyInterfaces([this](const PeerAddress& p) { return interfaceOf(p); });
    link_.setMicros([] { return static_cast<uint64_t>(esp_timer_get_time()); });
}

UdpTransport::~UdpTransport() {
    end();
    while (workTask_) vTaskDelay(pdMS_TO_TICKS(5));
}

std::vector<PeerAddress> UdpTransport::broadcastAddresses(uint16_t port, uint8_t mask) {
    Netifs found = allNetifs();
    std::vector<PeerAddress> out;
    for (size_t i = 0; i < found.count; i++) {
        esp_netif_ip_info_t info;
        if (!esp_netif_is_netif_up(found.list[i]) || esp_netif_get_ip_info(found.list[i], &info) != ESP_OK ||
            info.ip.addr == 0) {
            continue;
        }
        // An interface of no known kind goes with "all" only.
        uint8_t bit = interfaceBit(typeOf(found.list[i]));
        if (mask != kAllInterfaces && !(bit & mask)) continue;
        // Both in network order, so the bits line up either way.
        uint32_t b = info.ip.addr | ~info.netmask.addr;
        uint8_t ip[4];
        memcpy(ip, &b, 4);
        PeerAddress a = udpAddress(ip[0], ip[1], ip[2], ip[3], port);
        bool again = false;
        for (const PeerAddress& o : out) again = again || o == a;
        if (!again) out.push_back(a);
    }
    return out;
}

bool UdpTransport::sendTo(const PeerAddress& to, const uint8_t* head, size_t headLen, const uint8_t* body,
                          size_t bodyLen) {
    std::vector<PeerAddress> targets;  // broadcasts only: a unicast doesn't allocate
    NetInterface bound = bound_.load();
    if (to.length == 0) {
        targets = broadcastAddresses(port_, bound != NetInterface::Any ? interfaceBit(bound) : interfaces_.load());
        if (targets.empty()) return false;
    } else if (to.length != 6 || !allowed(to)) {
        return false;
    }
    iovec parts[2];
    parts[0].iov_base = const_cast<uint8_t*>(head);
    parts[0].iov_len = headLen;
    parts[1].iov_base = const_cast<uint8_t*>(body);
    parts[1].iov_len = bodyLen;
    MutexGuard guard(socketMutex_);
    int s = socket_.load();
    if (s < 0) return false;
    // Tried once: Wi-Fi refuses bursts with ENOMEM while its buffers are
    // full, and sleeping here held the link's lock (often the API's) and
    // stopped the receive task, so lwIP's mailbox overflowed. A refused
    // reliable fragment goes again by the retransmission timer; an
    // acknowledgement is asked for again by its sender's.
    auto sendOne = [&](const PeerAddress& t) {
        sockaddr_in a = toSockaddr(t);
        msghdr m = {};
        m.msg_name = &a;
        m.msg_namelen = sizeof(a);
        m.msg_iov = parts;
        m.msg_iovlen = bodyLen ? 2 : 1;
        return sendmsg(s, &m, 0) >= 0;
    };
    if (targets.empty()) return sendOne(to);
    bool ok = true;
    for (const PeerAddress& t : targets) ok = sendOne(t) && ok;
    return ok;
}

bool UdpTransport::begin(uint16_t port, Tasks tasks, uint32_t stackSize, UBaseType_t priority) {
    MutexGuard taskGuard(taskMutex_);
    if (running_) return false;
    int s = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    if (s < 0) return false;
    int yes = 1;
    setsockopt(s, SOL_SOCKET, SO_BROADCAST, &yes, sizeof(yes));
    setsockopt(s, SOL_SOCKET, SO_REUSEADDR, &yes, sizeof(yes));
    // One interface: bound to it, so traffic can't leave by another one on
    // the same subnet. Not there yet: filtered by subnet instead.
    bound_ = NetInterface::Any;
    uint8_t mask = interfaces_.load();
    if (mask == kEthernet || mask == kWifi || mask == kAp) {
        Netifs found = allNetifs();
        for (size_t i = 0; i < found.count; i++) {
            NetInterface type = typeOf(found.list[i]);
            if (interfaceBit(type) != mask) continue;
            struct ifreq ifr = {};
            if (esp_netif_get_netif_impl_name(found.list[i], ifr.ifr_name) == ESP_OK &&
                setsockopt(s, SOL_SOCKET, SO_BINDTODEVICE, &ifr, sizeof(ifr)) == 0) {
                bound_ = type;
            }
            break;
        }
    }
    sockaddr_in a = {};
    a.sin_family = AF_INET;
    a.sin_port = htons(port);
    a.sin_addr.s_addr = htonl(INADDR_ANY);
    if (bind(s, reinterpret_cast<sockaddr*>(&a), sizeof(a)) < 0) {
        close(s);
        return false;
    }
    // The receive task checks for end() this often.
    timeval tv = {0, 100000};
    setsockopt(s, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    buffer_.resize(link_.options().fragmentSize + 20u > 1472u ? link_.options().fragmentSize + 20u : 1472u);

    uint8_t mac[6];
    esp_read_mac(mac, ESP_MAC_WIFI_STA);
    link_.setDeviceId(mac);
    if (!named_) {
        char name[16];
        snprintf(name, sizeof(name), "tesser-%02x%02x", mac[4], mac[5]);
        link_.setName(name);
    }
    port_ = port;
    socket_ = s;
    tasks_ = tasks;
    running_ = true;
    link_.start(esp_random());
    if (tasks != Tasks::Both) {
        // Our previous worker's: the application's own hook is left alone.
        link_.clearOwnedOnQueued(ownHook_);
    }
    // A worker end() left behind sees what it is to do now, not at its next deadline.
    if (tasks != Tasks::Both && workTask_) xTaskNotifyGive(workTask_);
    if (tasks == Tasks::None) return true;
    bool worker = tasks == Tasks::Both;
    // A worker that end() let finish may still be there: it carries on
    // (with Tasks::Both; otherwise it exits).
    if (worker && !workTask_ &&
        xTaskCreate(&UdpTransport::workEntry, "tesser_udp", stackSize, this, priority, &workTask_) != pdPASS) {
        workTask_ = nullptr;
    }
    if (worker && workTask_) {
        // Not itself: it looks at what is due after each tick anyway.
        TaskHandle_t task = workTask_;
        link_.onQueued([task] {
            if (task != xTaskGetCurrentTaskHandle()) xTaskNotifyGive(task);
        });
        ownHook_ = true;
    }
    // The receive task's stack: the 2026-12-06/07 TesserKIT census peaked it
    // at 1888 B under the e2e suites. 1888 + 1 KB, more than its 25%.
    if ((worker && !workTask_) ||
        xTaskCreate(&UdpTransport::receiveEntry, "tesser_udp_rx", 2912, this, priority + 1, &receiveTask_) != pdPASS) {
        receiveTask_ = nullptr;
        // A worker installed above (or left from a previous begin()) goes
        // once running_ is false: its hook is cleared first, so that it
        // can't wake a dead task. An application's own hook (no worker
        // installed one) is left alone.
        link_.clearOwnedOnQueued(ownHook_);
        running_ = false;
        link_.stop();
        MutexGuard guard(socketMutex_);
        close(s);
        socket_ = -1;
        return false;
    }
    return true;
}

void UdpTransport::end() {
    if (!running_) return;
    link_.stop();  // the goodbye goes out before the socket closes
    // The worker exits on its own once running_ is false, freeing its task
    // handle: its hook is cleared first, so a wake() while it is going (or
    // after it has gone) can't notify a dead task. An application's own hook
    // is left alone.
    link_.clearOwnedOnQueued(ownHook_);
    running_ = false;
    while (receiveTask_) vTaskDelay(pdMS_TO_TICKS(10));
    {
        MutexGuard guard(socketMutex_);
        int s = socket_.exchange(-1);
        if (s >= 0) close(s);
    }
    // The worker exits on its own after one more tick, which forgets the
    // peers; waiting for it here could deadlock a caller holding the API.
    MutexGuard guard(taskMutex_);
    if (workTask_) xTaskNotifyGive(workTask_);
}

void UdpTransport::receiveWaiting() {
    int s = socket_.load();
    if (s < 0) return;
    for (;;) {
        sockaddr_in from;
        socklen_t fromLen = sizeof(from);
        int n = recvfrom(s, buffer_.data(), buffer_.size(), MSG_DONTWAIT, reinterpret_cast<sockaddr*>(&from),
                         &fromLen);
        if (n <= 0) return;
        uint64_t rxUs = static_cast<uint64_t>(esp_timer_get_time());  // before anything else: side datagrams' times
        PeerAddress peer = fromSockaddr(from);
        if (allowed(peer)) link_.packet(peer, buffer_.data(), static_cast<size_t>(n), rxUs);
    }
}

void UdpTransport::poll() {
    if (running_ && tasks_ == Tasks::None) receiveWaiting();
    link_.tick();
}

uint32_t UdpTransport::pollDelayMs() {
    return link_.nextDelayMs(tasks_ == Tasks::None ? kSocketPollMs : UdpLink::kMaxDelayMs);
}

void UdpTransport::receiveEntry(void* arg) {
    auto* self = static_cast<UdpTransport*>(arg);
    int s = self->socket_.load();
    while (self->running_) {
        sockaddr_in from;
        socklen_t fromLen = sizeof(from);
        int n = recvfrom(s, self->buffer_.data(), self->buffer_.size(), 0, reinterpret_cast<sockaddr*>(&from),
                         &fromLen);
        if (n > 0) {
            uint64_t rxUs = static_cast<uint64_t>(esp_timer_get_time());  // before anything else: side datagrams' times
            PeerAddress peer = fromSockaddr(from);
            if (self->allowed(peer)) self->link_.packet(peer, self->buffer_.data(), static_cast<size_t>(n), rxUs);
        } else if (n < 0 && errno != EAGAIN && errno != EWOULDBLOCK) {
            vTaskDelay(pdMS_TO_TICKS(10));
        }
    }
    self->receiveTask_ = nullptr;
    vTaskDelete(nullptr);
}

void UdpTransport::workEntry(void* arg) {
    auto* self = static_cast<UdpTransport*>(arg);
    for (;;) {
        // Sleep until the next retransmission or timeout, or until a message
        // or a send from another task wakes it (what wakes it between here
        // and the sleep is kept: the sleep ends at once). Rounded up, and a
        // tick at least: early, it would find nothing due and look again.
        uint32_t ms = self->link_.nextDelayMs();
        TickType_t ticks = static_cast<TickType_t>((uint64_t(ms) * configTICK_RATE_HZ + 999) / 1000);
        ulTaskNotifyTake(pdTRUE, ticks ? ticks : 1);
        if (self->running_ && self->tasks_ != Tasks::Both) {
            // begin() came again without a worker: poll() does the work now.
            MutexGuard guard(self->taskMutex_);
            if (self->running_ && self->tasks_ != Tasks::Both) {
                self->workTask_ = nullptr;
                break;
            }
        }
        // Never under taskMutex_: a request may wait for a task that holds
        // the API lock and calls begin().
        self->link_.tick();
        if (self->running_) continue;
        self->link_.tick();  // the peers end() forgot
        MutexGuard guard(self->taskMutex_);
        if (!self->running_) {
            self->workTask_ = nullptr;
            break;
        }
    }
    vTaskDelete(nullptr);
}

}  // namespace tesser

#endif
