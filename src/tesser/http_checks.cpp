#include "tesser/http_checks.h"

#include <ctype.h>
#include <string.h>

#if defined(ESP_PLATFORM)
#include "lwip/sockets.h"
#elif !defined(__XTENSA__)
// Host (POSIX) sockets. The Xtensa syntax check compiles portable sources
// without ESP_PLATFORM and without POSIX headers; it does not link.
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <sys/socket.h>
#endif

namespace tesser {
namespace http {

namespace {

char lower(char c) { return c >= 'A' && c <= 'Z' ? static_cast<char>(c - 'A' + 'a') : c; }

bool equalsNoCase(std::string_view a, std::string_view b) {
    if (a.size() != b.size()) return false;
    for (size_t i = 0; i < a.size(); i++) {
        if (lower(a[i]) != lower(b[i])) return false;
    }
    return true;
}

// Where the port starts in host[:port] (an IPv6 literal is bracketed), or
// npos.
size_t portAt(std::string_view host) {
    size_t colon = host.rfind(':');
    if (colon == std::string_view::npos) return colon;
    size_t bracket = host.rfind(']');
    if (bracket != std::string_view::npos && bracket > colon) return std::string_view::npos;
    return colon;
}

// host[:port] without a default port.
std::string_view withoutDefaultPort(std::string_view authority, std::string_view port) {
    size_t at = portAt(authority);
    if (at != std::string_view::npos && authority.substr(at + 1) == port) return authority.substr(0, at);
    return authority;
}

}  // namespace

std::string_view hostName(std::string_view host) {
    size_t at = portAt(host);
    return at == std::string_view::npos ? host : host.substr(0, at);
}

bool sameOrigin(std::string_view origin, std::string_view host) {
    size_t sep = origin.find("://");
    if (sep == std::string_view::npos || host.empty()) return false;
    std::string_view scheme = origin.substr(0, sep);
    std::string_view authority = origin.substr(sep + 3);
    if (authority.empty() || authority.find('/') != std::string_view::npos) return false;
    std::string_view port = equalsNoCase(scheme, "https") ? "443" : equalsNoCase(scheme, "http") ? "80" : "";
    if (port.empty()) return false;
    return equalsNoCase(withoutDefaultPort(authority, port), withoutDefaultPort(host, port));
}

bool originAllowed(std::string_view origin, const char* allowed, std::string_view host) {
    if (allowed && strcmp(allowed, "*") == 0) return true;
    if (allowed && equalsNoCase(origin, allowed)) return true;
    return sameOrigin(origin, host);
}

bool isJsonType(std::string_view contentType) {
    size_t end = contentType.find(';');
    std::string_view type = contentType.substr(0, end);
    while (!type.empty() && (type.back() == ' ' || type.back() == '\t')) type.remove_suffix(1);
    while (!type.empty() && (type.front() == ' ' || type.front() == '\t')) type.remove_prefix(1);
    return equalsNoCase(type, "application/json");
}

namespace {

int hexValue(char c) {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

}  // namespace

size_t urlDecode(char* s, size_t len, bool plusIsSpace) {
    size_t out = 0;
    for (size_t i = 0; i < len; i++) {
        char c = s[i];
        if (c == '%' && i + 2 < len && hexValue(s[i + 1]) >= 0 && hexValue(s[i + 2]) >= 0) {
            c = static_cast<char>(hexValue(s[i + 1]) * 16 + hexValue(s[i + 2]));
            i += 2;
        } else if (c == '+' && plusIsSpace) {
            c = ' ';
        }
        s[out++] = c;
    }
    return out;
}

std::string contentDisposition(std::string_view name) {
    std::string d = "attachment; filename=\"";
    bool ascii = true;
    for (char c : name) {
        auto u = static_cast<unsigned char>(c);
        if (u >= 0x80) ascii = false;
        d += (u < 0x20 || u >= 0x7f || c == '"' || c == '\\') ? '_' : c;
    }
    d += '"';
    if (!ascii) {
        static const char kHex[] = "0123456789ABCDEF";
        d += "; filename*=UTF-8''";
        for (char c : name) {
            auto u = static_cast<unsigned char>(c);
            if (isalnum(u) || (c && strchr("!#$&+-.^_`|~", c))) {
                d += c;
            } else {
                d += '%';
                d += kHex[u >> 4];
                d += kHex[u & 15];
            }
        }
    }
    return d;
}

bool admitWsFrame(size_t len, size_t limit, size_t& room) {
    if (len > limit) return false;
    // The +1 must still fit size_t, compared wide of the add (a > limit - b)
    // so the check itself cannot wrap at any width: len == SIZE_MAX would
    // wrap the room to 0, reserving nothing before len bytes are allocated.
    if (len > SIZE_MAX - 1) return false;
    room = len + 1;
    return true;
}

size_t wsFrameHeader(uint8_t* header, uint8_t type, bool final, bool fragmented, size_t len) {
    header[0] = static_cast<uint8_t>((fragmented && !final ? 0x00 : 0x80) | type);
    if (len <= 125) {
        header[1] = static_cast<uint8_t>(len);
        return 2;
    }
    if (len <= 65535) {
        header[1] = 126;
        header[2] = static_cast<uint8_t>(len >> 8);
        header[3] = static_cast<uint8_t>(len & 0xFF);
        return 4;
    }
    header[1] = 127;
    // Widen first: shifting a 32-bit size_t by 56..32 is undefined
    // behaviour, and on Xtensa the shift amount is taken modulo 32, so
    // both 32-bit halves of the length came out as the low bits of len.
    const uint64_t wide = static_cast<uint64_t>(len);
    for (int i = 0; i < 8; i++) {
        header[2 + i] = static_cast<uint8_t>(wide >> (56 - 8 * i));
    }
    return 10;
}

bool bodyFramingUnderstood(std::string_view te) {
    while (!te.empty()) {
        size_t comma = te.find(',');
        std::string_view coding = te.substr(0, comma);
        while (!coding.empty() && (coding.back() == ' ' || coding.back() == '\t')) coding.remove_suffix(1);
        while (!coding.empty() && (coding.front() == ' ' || coding.front() == '\t')) coding.remove_prefix(1);
        // Any coding at all: esp_http_server decodes none on the request
        // path, so the framing is not understood and serve() refuses it.
        if (!coding.empty()) return false;
        if (comma == std::string_view::npos) return true;
        te.remove_prefix(comma + 1);
    }
    return true;
}

std::string webSocketOffWarning(const char* uri) {
    if (!uri) return std::string();
    return std::string("WebSocket requested at ") + uri +
           " but CONFIG_HTTPD_WS_SUPPORT is off; enable it (menuconfig on ESP-IDF) or WebSocket clients will poll over HTTP";
}

bool webSocketAdvertised(const char* uri, bool compiledIn) { return uri != nullptr && compiledIn; }

#if defined(ESP_PLATFORM) || !defined(__XTENSA__)
bool setNoDelay(int fd) {
    int on = 1;
    return fd >= 0 && setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &on, sizeof(on)) == 0;
}

bool noDelayOnOpen(int sockfd) { return setNoDelay(sockfd); }
#endif

bool AsyncHandoff::replyEnded() {
    // Set the reply bit; answer only if the handler's bit was already set.
    return (bits_.fetch_or(0x1) & 0x2) != 0;
}

bool AsyncHandoff::handlerReady() {
    // Set the handler bit; answer only if the reply's bit was already set.
    return (bits_.fetch_or(0x2) & 0x1) != 0;
}

}  // namespace http
}  // namespace tesser
