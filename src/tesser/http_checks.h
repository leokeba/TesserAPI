#pragma once

// The header checks of HttpServer's strict mode (docs/DESIGN.md section
// 10.2), what it does to text, and the admission of a WebSocket frame:
// platform-independent, so they are host-tested.

#include <stddef.h>
#include <stdint.h>

#include <atomic>
#include <string>
#include <string_view>

namespace tesser {
namespace http {

// The host of a Host header, without its port: "dev.local:8080" →
// "dev.local", "[fe80::1]:80" → "[fe80::1]".
std::string_view hostName(std::string_view host);
// Whether `origin` ("http://dev.local:8080") is the page of the server a
// request with Host `host` reached: the same host and port, without case, a
// scheme's default port left out of either.
bool sameOrigin(std::string_view origin, std::string_view host);
// Whether a request carrying Origin `origin` may go on: it is `allowed` (the
// CORS origin, without case; "*": any), or the server's own page
// (sameOrigin()). "null" (a sandboxed page, a file) is only allowed by "*".
bool originAllowed(std::string_view origin, const char* allowed, std::string_view host);
// Whether a Content-Type is JSON: "application/json", without case, with or
// without parameters ("; charset=utf-8").
bool isJsonType(std::string_view contentType);
// Percent-decodes in place ('+' means space in query values only), and gives
// the length left. A '%' without two hex digits stays as it is.
size_t urlDecode(char* s, size_t len, bool plusIsSpace);
// attachment; filename="<ASCII>", plus filename*=UTF-8''<percent-encoded>
// (RFC 6266) for other names. Names may come from a file system: quotes,
// backslashes and control bytes would break the header.
std::string contentDisposition(std::string_view name);
// Whether a WebSocket frame of `len` bytes may be admitted: within the body
// limit, and with room for the +1 the frame's reservation needs. `len` is
// httpd's, which assigns a frame's 64-bit wire length to a size_t without a
// check (httpd_ws.c): on a 32-bit target a wire length of 2^32 - 1 arrives
// as SIZE_MAX, where len + 1 would wrap to 0 — a reservation of nothing,
// then an allocation of len bytes. `room` receives len + 1 when admitted.
bool admitWsFrame(size_t len, size_t limit, size_t& room);
// The header a WebSocket frame goes out with (RFC 6455, unmasked): FIN
// unless this is a fragment that isn't the message's end, then the length
// in the smallest of the three encodings. Writes the header into `header`
// and returns its length (2, 4 or 10). The 64-bit length is shifted from
// a uint64_t, not from `len`: on a 32-bit target shifting a 32-bit
// size_t by 56..32 is undefined behaviour and writes the low 32 bits in
// both halves of the length.
size_t wsFrameHeader(uint8_t* header, uint8_t type, bool final, bool fragmented, size_t len);
// One-shot handoff between a deferred reply ending and the handler turning
// async: each side sets its own bit and returns true only if the other bit
// was already set, so exactly one of the two calls answers, whatever the
// order. (A check-then-act on separate flags lets both sides miss each
// other and neither answer.)
class AsyncHandoff {
public:
    bool replyEnded();
    bool handlerReady();

private:
    std::atomic<uint8_t> bits_{0};
};
// Whether a request's Transfer-Encoding announces a body the server can
// read: understood when the coding list is empty or blank, and not
// understood -- so serve() refuses the request with 501 -- when it names any
// coding, without case, alone or among others, with or without surrounding
// whitespace. esp_http_server (IDF 6.1) decodes no coding on the request
// path: an announced body's unknown length reads as content_len = 0
// (httpd_parse.c), so the body would read as empty and the unread bytes
// would poison the next request's parse on the connection. RFC 9112 section
// 6.1: refuse a Transfer-Encoding the server does not understand.
bool bodyFramingUnderstood(std::string_view transferEncoding);
// The warning for a WebSocket requested at `uri` (enableWebSocket()) but not
// compiled in (CONFIG_HTTPD_WS_SUPPORT off), empty when no WebSocket was
// requested. HttpServer::attach() logs it from the branch taken only when
// the support is off, so an application that forgot the option hears about
// it at boot instead of silently serving no WebSocket.
std::string webSocketOffWarning(const char* uri);
// Whether a WebSocket requested at `uri` may be advertised (as an mDNS
// "ws" TXT record): only when it was requested and
// CONFIG_HTTPD_WS_SUPPORT is compiled in, so a discovered route is one
// that actually answers.
bool webSocketAdvertised(const char* uri, bool compiledIn);
// Turn Nagle's algorithm off on a connected TCP socket. HttpServer's
// WebSocket handshake calls it so a frame's payload is not held back waiting
// for the client's acknowledgement of its header; false when the socket
// refuses the option (or the descriptor is invalid).
bool setNoDelay(int fd);
// The body of the default open_fn HttpServer::begin() installs when the
// caller gave none: turn Nagle's algorithm off on a newly accepted socket,
// so httpd_resp_send()'s separate header and body sends are not held back
// waiting for the client's acknowledgement of the header. Same contract as
// setNoDelay(); the caller warns on false and accepts the connection anyway.
bool noDelayOnOpen(int sockfd);

}  // namespace http
}  // namespace tesser
