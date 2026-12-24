#pragma once

// What the parts of HttpServer share (docs/DESIGN.md section 16): one server,
// in a file per concern, http_server.cpp holding its life and the dispatch of
// requests.
//
// 32-bit length audit (2026-12-10): the wire-length arithmetic of the HTTP
// transports (http_request, http_files, http_websocket, http_server,
// http_streams, http_async, http_mdns) was checked for wraps at 32 bits,
// under the rule: compute wide (in uint64_t), or compare a > limit - b;
// never let a wire value truncate into size_t. Findings and verdicts:
//
// - ESP-IDF's httpd_parse.c assigns a request's 64-bit Content-Length to
//   content_len (size_t) truncated mod 2^32, except values whose low 32
//   bits are 0xFFFFFFFF, whose (int) cast maps them to 0. So content_len
//   is never SIZE_MAX, and the content_len + 1 of the body's reservation
//   (http_server.cpp) cannot wrap; every read is bounded by the truncated
//   value, and the bytes a truncated body leaves behind go to the next
//   request's parse. The truncation is ESP-IDF's, upstream of this code.
// - Transfer-Encoding request bodies: httpd decodes no coding on the
//   request path (content_len stays 0 and httpd_req_recv returns 0); a
//   handler would see an empty body, and the unread bytes poison the next
//   request's parse. Not this code's arithmetic: serve() refuses any
//   non-empty coding list with 501 before any body path
//   (http::bodyFramingUnderstood, http_checks.h, host-tested) and closes
//   the connection, the length being unknown.
// - httpd_ws.c assigns a frame's 64-bit wire length to frame.len (size_t)
//   without a check, so on a 32-bit target a 2^32 - 1 wire length arrives
//   as SIZE_MAX. http::admitWsFrame() (http_checks.h, host-tested) refuses
//   it and computes the frame's room (len + 1) wide of the wrap, where the
//   inline frame.len + 1 used to reserve nothing and then allocate 4 GB —
//   an abort — when maxRequestBody is SIZE_MAX.
// - The rest is safe: recvBody/drain/sendAll and the file loops subtract an
//   n checked > 0 from a size_t; readQuery's malloc(queryLen + 1),
//   requestToken's lengths and header()'s are bounded by httpd's URI,
//   header and token limits; sendFile's remainder is uint64_t against the
//   file's int64_t size, checked; the send paths narrow size_t to
//   httpd_ws_frame_t's len only on values a successful reservation bounds
//   below the heap; http_streams' chunk length is an snprintf count plus a
//   heap-bounded piece, and its socket send length a reserved chunk's.

#if defined(ESP_PLATFORM)

#include <stdint.h>
#include <string.h>

#include <atomic>
#include <memory>
#include <string>

#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "tesser/envelope.h"
#include "tesser/file.h"
#include "tesser/file_session.h"
#include "tesser/http_checks.h"
#include "tesser/query_options.h"
#include "tesser/stream_subscriber.h"
#include "tesser/transports/http_server.h"

namespace tesser {

namespace http {

constexpr size_t kChunk = 512;
constexpr size_t kFileChunk = 2048;  // file transfers, on the heap
// A refused upload's body is read and dropped up to this size, so the client
// (which sends it all before reading) gets the error. Beyond it, the refusal
// goes out with Connection: close and the body is dropped for a bounded time
// before the connection closes (lingeringClose, docs/DESIGN.md section 10.2).
constexpr size_t kDrainLimit = 256 * 1024;

// The stack copies what is sent (TCP's segments, then the radio's buffers)
// and holds it until the client acknowledges it: about twice it. A large
// piece waits, up to 500 ms, for the heap to hold that above the floor,
// while what went before is acknowledged (docs/DESIGN.md section 15).
// Measured on DEVKIT-V3: a 3.9 KB WebSocket frame took about 6.5 KB to
// send, and a 100 KB file download held 4-6 KB free for 2.5 s, 2 KB
// pieces sent as fast as the socket took them.
inline void waitForRoom(size_t bytes) {
    for (int i = 0; bytes > 1024 && i < 50 && !heapAbove(2 * bytes); i++) vTaskDelay(pdMS_TO_TICKS(10));
}

// ---- http_request.cpp: reading a request ---------------------------------------
// Reads what there is of a request's body, up to `len`: a client that stalls
// is given up on after a few socket timeouts (0 or less: closed, or given up
// on), or it would hold the httpd task, and every other client, for good.
int recvBody(httpd_req_t* req, char* buf, size_t len);
// Reads and drops `left` bytes of request body. False if the client went away.
bool drain(httpd_req_t* req, size_t left);
// After a refusal went out on a request whose body the client is still
// sending: half-close, then drop what arrives for up to 500 ms, so the close
// that follows finds no backlog for lwIP to answer with RST (the client, which
// sends the whole body before reading, would lose the refusal).
void lingeringClose(httpd_req_t* req);
bool sendAll(httpd_req_t* req, const char* data, size_t len);
const char* statusLine(Status s);
// What a request's query says beyond Query's members, which point into it
// (query_options.h): the same type, named here as the transports use it.
using QueryText = ::tesser::QueryText;
// Reads the query string into `request`: false, with the error answered, if
// it can't. `query` must outlive the request.
bool readQuery(httpd_req_t* req, Request& request, QueryText& query, Reply& reply, std::string_view path);
// A request header's value; empty when it is absent.
std::string header(httpd_req_t* req, const char* name);
// The token a request presents ("Authorization: Bearer <token>" or
// ?token=<token>), empty if none or too long.
std::string requestToken(httpd_req_t* req);
// The address of the client on socket `fd`.
void peerAddress(int fd, Client& client);
// A refusal of the strict mode, with an error body like any other.
void refuse(httpd_req_t* req, const char* statusLine, Status status, Reason reason, const char* message,
            const char* corsOrigin);

}  // namespace http

// Shared between a parked HTTP handler and the deferred reply that completes
// it. Whoever lets go last frees it. With async handlers, the handler doesn't
// park: the request is answered later, from the httpd task.
struct HttpServer::DeferredState {
    SemaphoreHandle_t done = xSemaphoreCreateBinary();
    std::atomic<int> refs{2};
    Status status = Status::Internal;
    std::string body;  // the reply's: written by it, read once it ended
    // The timeout's answer, apart: a reply arriving at the same moment may
    // still be writing `body` from another task.
    std::string timeoutBody;
    // Async (docs/DESIGN.md section 10.2): set before the handoff.
    httpd_req_t* async = nullptr;
    HttpServer* server = nullptr;
    uint32_t deadlineMs = 0;
    std::string path;
    // The reply and the handler hand off through this one atomic: exactly
    // one of replyEnded()/handlerReady() answers (see http_checks.h).
    http::AsyncHandoff handoff;
    std::atomic<bool> answered{false};

    void unref() {
        if (refs.fetch_sub(1) == 1) {
            vSemaphoreDelete(done);
            delete this;
        }
    }
};

// Streams the body: what is written waits, up to a window, for drain(),
// which the core calls without the API lock (docs/DESIGN.md section 9);
// beyond the window it goes at once. A response that fits the window when it
// ends goes out whole with a Content-Length; a larger one is chunked. If a
// piece of a chunked reply fails to send, nothing more goes out on its
// connection and the connection is closed (docs/DESIGN.md section 10.2).
class HttpReply : public Reply {
public:
    using DeferredState = HttpServer::DeferredState;
    static constexpr size_t kWindow = 2048;

    HttpReply(HttpServer& server, httpd_req_t* req) : server_(server), req_(req) {}
    ~HttpReply() override;

    Sink& begin(Status s) override;
    void end() override;
    bool rollback() override;
    bool wantsDrain() const override { return !failed_ && (ended_ || pending_.size() >= http::kChunk); }
    void drain() override;
    Reply* detach() override;  // http_async.cpp

    DeferredState* deferred() const { return deferred_; }

    // Sends a complete response produced elsewhere (deferred replies).
    void sendWhole(Status s, const std::string& body);

private:
    class ChunkSink : public Sink {
    public:
        explicit ChunkSink(HttpReply& r) : r_(r) {}
        bool write(const char* data, size_t len) override { return r_.append(data, len); }

    private:
        HttpReply& r_;
    };

    void sendHeaders();
    void finish();
    bool sendChunk();
    void fail();  // a piece failed: nothing more goes out; the connection closes
    bool append(const char* data, size_t len);

    HttpServer& server_;
    httpd_req_t* req_;
    ChunkSink sink_{*this};
    std::string pending_;
    Status status_ = Status::Ok;
    bool chunked_ = false;
    bool ended_ = false;  // end() came under the API lock: drain() finishes
    bool failed_ = false;
    DeferredState* deferred_ = nullptr;
};

// One WebSocket connection: a client that can subscribe and transfer files.
class HttpServer::WsClient : public Subscriber {
public:
    WsClient(HttpServer& server, int socket) : server_(server), fd(socket), files(server.api_) {}
    // Decided at the handshake, from its token; asked again when the token
    // check's answers change (Api::tokensChanged()).
    Access access = Access::Public;
    ClientToken token;      // the handshake's, set before any request
    Client client;          // the handshake's
    uint32_t generation = 0;  // Api::tokenGeneration() when access was decided
    bool notify(const std::string& message, Delivery) override { return server_.wsSend(fd, message); }
    bool notifyOwned(std::string&& message, Delivery) override { return server_.wsSend(fd, std::move(message)); }
    bool notifyShared(const std::shared_ptr<const std::string>& message, Delivery) override {
        return server_.wsSendShared(fd, message);
    }
    bool recheckLevel(Access& level) override { return token.recheck(server_.api_, client, level); }
    // Subscriptions ended: closed, so the client notices and connects again.
    void levelLowered() override {
        if (server_.server_) httpd_sess_trigger_close(server_.server_, fd);
    }

private:
    HttpServer& server_;

public:
    int fd;
    FileSession files;  // used in the httpd task
};

// One streamed subscription: the socket it holds and its subscriber. It is
// the socket's session context, so it goes when the socket closes
// (freeStream()).
class HttpServer::Stream {
public:
    Stream(HttpServer& owner, httpd_handle_t httpd, int socket)
        : server(&owner),
          handle(httpd),
          fd(socket),
          subscriber(owner.api_, [this](const StreamSubscriber::Piece& piece) {
              HttpServer* s = this->server.load();
              return s && s->streamSend(this, piece);
          }) {}

    std::atomic<HttpServer*> server;  // null once the server ended
    httpd_handle_t handle;
    int fd;
    StreamSubscriber subscriber;
};

}  // namespace tesser

#endif
