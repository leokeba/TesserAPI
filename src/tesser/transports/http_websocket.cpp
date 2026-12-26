#include "tesser/transports/http_internal.h"

#if defined(ESP_PLATFORM)

#include "lwip/sockets.h"

#include "esp_log.h"
#include "esp_timer.h"

// WebSocket connections on HttpServer (docs/DESIGN.md section 10.5).

namespace tesser {

using namespace http;

// Sends a reply to a WebSocket client: one type, for one std::function manager.
struct HttpServer::WsReply {
    HttpServer* server;
    int fd;
    void operator()(std::string& message) const {
        // Refused (too much queued for the connection, or in all), the
        // client hears busy under its id: it would wait out its own timeout.
        EnvelopeId id = rawEnvelopeId(message);
        if (server->wsSend(fd, std::move(message)) || !id.length) return;
        EnvelopeReply refusal(id, 0, [this](std::string& m) {
            server->wsSendShared(fd, std::make_shared<const std::string>(std::move(m)), true);
        });
        writeError(refusal, Status::Busy, Reason::LowMemory, std::string_view(), "too much waiting for the connection");
    }
};

size_t HttpServer::webSocketClients() const {
    MutexGuard guard(wsMutex_);
    return wsClients_.size();
}

HttpServer::WsClient* HttpServer::wsClient(int fd, bool create) {
    MutexGuard guard(wsMutex_);
    for (WsClient* c : wsClients_) {
        if (c->fd == fd) return c;
    }
    if (!create) return nullptr;
    auto* c = new WsClient(*this, fd);
    wsClients_.push_back(c);
    return c;
}

void HttpServer::dropWsClient(int fd) {
    WsClient* gone = nullptr;
    {
        MutexGuard guard(wsMutex_);
        for (size_t i = 0; i < wsClients_.size(); i++) {
            if (wsClients_[i]->fd == fd) {
                gone = wsClients_[i];
                wsClients_.erase(wsClients_.begin() + static_cast<std::ptrdiff_t>(i));
                break;
            }
        }
    }
    if (!gone) return;
    // wsIdlePump() is using it: only when end() drops it from another task,
    // since the pump and the other callers share the httpd task.
    while (wsPumped_.load() == gone) sleepMs(1);
    api_.dropSubscriber(gone);  // waits for any notify() in progress
    delete gone;
}

// Expires the file sessions of connections that went quiet without closing
// (a browser tab dies mid-upload): the httpd task, where their envelopes are
// handled (FileSession's task contract), pumped by the server's keep-alive
// timer (http_streams.cpp), as the line's reader ticks LineTransport
// (uart_transport.cpp). The idle session's sink is dropped without finish(),
// so an interrupted update leaves the device no longer Updating, and the
// path is free for the next upload (docs/DESIGN.md section 4.6).
void HttpServer::wsIdlePump() {
    // Snapshot under the API lock, as in datagram_server.cpp: a caller
    // changing Config::transferIdleMs takes that lock (Api::Lock), so this
    // read must too, or it races the write from another task.
    uint32_t idleMs = 0;
    {
        MutexGuard guard(api_.mutex());
        idleMs = api_.config().transferIdleMs;
    }
    if (!idleMs) return;  // 0: never
    uint32_t now = millis32();
    // Expiring takes the API lock (FileTransfer::close()), and an
    // application's getter may call webSocketClients() under it: wsMutex_ is
    // let go meanwhile. Clients are deleted in this task only, but for
    // end()'s, which waits for the one named here (dropWsClient()).
    for (size_t i = 0;; i++) {
        WsClient* c = nullptr;
        {
            MutexGuard guard(wsMutex_);
            if (i >= wsClients_.size()) break;
            c = wsClients_[i];
            wsPumped_ = c;
        }
        c->files.expireIfIdle(now, idleMs);
        wsPumped_ = nullptr;
    }
}

#if CONFIG_HTTPD_WS_SUPPORT
namespace {
struct WsWork {
    HttpServer* server;
    httpd_handle_t handle;
    int fd;
    std::shared_ptr<const std::string> message;  // shared with other clients' frames (events)
    Reservation held;
};

// How long a frame's write waits for congestion to clear before the frame
// fails (docs/DESIGN.md section 10.5): the socket's send timeout is 5 s per
// send (the server's default), so this is a few of those -- long enough for
// a burst of loss to pass while the client's window is shut, bounded so a
// stalled client can't hold the httpd task for good.
constexpr int64_t kWsSendWaitUs = 15000000;
}  // namespace
#endif

// Frames are written only from the httpd task (httpd_queue_work), so
// notifications and deferred replies from other tasks never interleave
// with the server's own writes.
bool HttpServer::wsSend(int fd, const std::string& message) {
    return wsSendShared(fd, std::make_shared<const std::string>(message));
}

bool HttpServer::wsSend(int fd, std::string&& message) {
    // Taken, not copied: a reply isn't on a short heap twice while it waits
    // for the httpd task (docs/DESIGN.md section 15).
    return wsSendShared(fd, std::make_shared<const std::string>(std::move(message)));
}

bool HttpServer::wsSendShared(int fd, std::shared_ptr<const std::string> message, bool refusal) {
#if CONFIG_HTTPD_WS_SUPPORT
    httpd_handle_t handle = server_;
    if (!handle) return false;
    // Counted until the httpd task has sent it (docs/DESIGN.md section 15).
    // A refusal is small, and always goes: at most one a request.
    Reservation held;
    if (!refusal) held = queued_.reserve(message->size(), static_cast<uintptr_t>(fd) + 1, false, false);
    if (!held && !refusal) {
        workRefused_++;
        return false;
    }
    auto* work = new WsWork{this, handle, fd, std::move(message), std::move(held)};
    esp_err_t err = httpd_queue_work(
        handle,
        [](void* arg) {
            auto* w = static_cast<WsWork*>(arg);
            w->server->workRun_++;
            bool live = httpd_ws_get_fd_info(w->handle, w->fd) == HTTPD_WS_CLIENT_WEBSOCKET;
            if (live) waitForRoom(w->message->size());
            // Whole, or not at all: the frame is retried while the socket
            // times out, and one that can't finish fails (below) rather than
            // go out truncated.
            bool ok = live && w->server->wsWriteFrame(w->fd, HTTPD_WS_TYPE_TEXT, true, false,
                                                      w->message->data(), w->message->size());
            if (!ok) {
                w->server->dropWsClient(w->fd);
                // A frame that failed mid-write must not leave the client
                // waiting for the rest of it: the connection closes, as a
                // failed streamed piece does (DESIGN.md section 10.1). Only
                // when the write itself failed -- a descriptor that is no
                // longer this client's may already serve another connection
                // (http_streams.cpp).
                if (live) httpd_sess_trigger_close(w->handle, w->fd);
            }
            delete w;
        },
        work);
    if (err != ESP_OK) {
        workRefused_++;
        delete work;
        return false;
    }
    workQueued_++;
    return true;
#else
    (void)fd;
    (void)message;
    (void)refusal;
    return false;
#endif
}

#if CONFIG_HTTPD_WS_SUPPORT
// Writes one frame: its header and its payload as one unbroken run of socket
// writes, the way the stream transport writes its lines (http_streams.cpp).
// httpd's own frame writer sends the header and the payload as two separate
// sends and checks them only for a negative result, so a send that times out
// mid-frame -- the socket's 5 s send timeout, while a congested client's
// window is shut -- leaves the frame truncated on the wire, and the next
// frame's header lands inside the previous frame's declared length: the
// client desynchronises and must reconnect (ws-change-frame-misframed).
// Here a timed-out send is retried for the bytes left, within kWsSendWaitUs
// of the frame's start; a frame that cannot finish fails, and its caller
// closes the connection rather than leave a partial frame behind
// (docs/DESIGN.md section 10.5).
bool HttpServer::wsWriteFrame(int fd, httpd_ws_type_t type, bool final, bool fragmented,
                              const void* payload, size_t len) {
    // The header httpd would build (RFC 6455, unmasked), from the
    // host-tested helper (http_checks.h).
    uint8_t header[10];
    const size_t hlen = wsFrameHeader(header, static_cast<uint8_t>(type), final, fragmented, len);
    const int64_t deadline = esp_timer_get_time() + kWsSendWaitUs;
    auto writeAll = [&](const char* data, size_t left) {
        while (left) {
            int n = httpd_socket_send(server_, fd, data, left, 0);
            if (n > 0) {
                data += n;
                left -= static_cast<size_t>(n);
            } else if (n != HTTPD_SOCK_ERR_TIMEOUT || esp_timer_get_time() >= deadline) {
                return false;  // a hard error, or the budget is spent
            }
        }
        return true;
    };
    return writeAll(reinterpret_cast<const char*>(header), hlen) &&
           (len == 0 || writeAll(static_cast<const char*>(payload), len));
}
#endif

void HttpServer::onClose(httpd_handle_t server, int fd) {
    auto* self = static_cast<HttpServer*>(httpd_get_global_user_ctx(server));
    if (self) self->dropWsClient(fd);
    close(fd);
}

esp_err_t HttpServer::onWebSocket(httpd_req_t* req) {
    return static_cast<HttpServer*>(req->user_ctx)->serveWebSocket(req);
}

// The handshake's headers and query are only readable here. ESP-IDF calls
// this before switching protocols (pre-handshake callback); before 6.1 it
// also called the WebSocket handler with the handshake's GET.
esp_err_t HttpServer::onWebSocketHandshake(httpd_req_t* req) {
    auto* self = static_cast<HttpServer*>(req->user_ctx);
    // Refused: answered, and the connection closes without switching.
    std::shared_ptr<const StrictOptions> strict = self->strictOptions();
    if (strict && !self->admitted(req, *strict)) return ESP_FAIL;
    // A new connection: with attach(), whose server's close_fn isn't ours, a
    // closed socket's client may still be there under the reused descriptor,
    // with its subscriptions and level.
    int fd = httpd_req_to_sockfd(req);
    // wsWriteFrame() sends a frame's header and payload in two sends; with
    // Nagle on, the payload waits for the client's acknowledgement of the
    // header, so every small reply pays that round trip. Turn Nagle off
    // (http::setNoDelay, host-tested). begin()'s default open_fn does this
    // for every connection; the call stays for servers attach()ed to, whose
    // own open_fn (if any) may not.
    if (!setNoDelay(fd)) {
        ESP_LOGW("tesser", "WebSocket: TCP_NODELAY failed for fd %d", fd);
    }
    self->dropWsClient(fd);
    WsClient* ws = self->wsClient(fd, true);
    // With no stream ever served, the handshake starts the keep-alive timer:
    // it pumps this connection's file session (wsIdlePump(), http_streams.cpp).
    self->startKeepAlive();
    ws->client.transport = TransportKind::WebSocket;
    peerAddress(fd, ws->client);
    ws->generation = self->api_.tokenGeneration();
    ws->token.token = requestToken(req);
    // The server's own token is admin, whatever the check says.
    ws->token.fixed = self->token_ && *self->token_ && secretEquals(ws->token.token, self->token_);
    if (ws->token.fixed) ws->token.token.clear();
    ws->access = Access::Admin;
    ws->token.recheck(self->api_, ws->client, ws->access);
    return ESP_OK;
}

esp_err_t HttpServer::serveWebSocket(httpd_req_t* req) {
#if CONFIG_HTTPD_WS_SUPPORT
    int fd = httpd_req_to_sockfd(req);
    if (req->method == HTTP_GET) return onWebSocketHandshake(req);  // ESP-IDF before 6.1
    httpd_ws_frame_t frame = {};
    if (httpd_ws_recv_frame(req, &frame, 0) != ESP_OK) return ESP_FAIL;
    // The frame's length is httpd's, truncated from the wire's 64-bit length
    // without a check: admit it, and compute the room its reservation needs,
    // wide of any wrap (http_checks, host-tested).
    size_t need = 0;
    if (!admitWsFrame(frame.len, api_.config().maxRequestBody, need)) {
        EnvelopeId noId;
        EnvelopeReply reply(noId, 0, WsReply{this, fd});
        writeError(reply, Status::TooLarge, std::string_view(), "message too large");
        // The payload is still unread: drop the connection.
        return ESP_FAIL;
    }
    // Room for the frame first (docs/DESIGN.md section 15): above the floor,
    // in one block with 256 bytes to spare rather than a reservation's 1 KB
    // (its bytes are in the network stack's buffers already, and it goes
    // once handled: on a fragmented gateway, 11 KB free with no block over
    // 4.6 KB refused a 3.9 KB frame). On a short heap the client hears busy,
    // and the payload is read and dropped a piece at a time, so the
    // connection stays. httpd holds no bytes of it ahead: only an HTTP
    // request's parser does.
    Reservation room = memoryBudget().reserve(need, 0, false, true, mallocPool(need));
    if (room && need > 1024 &&
        static_cast<uint64_t>(largestFreeBlock(room.pool())) < static_cast<uint64_t>(need) + 256)
        room.release();
    if (!room) {
        EnvelopeId noId;
        EnvelopeReply reply(noId, 0, WsReply{this, fd});
        writeError(reply, Status::Busy, Reason::LowMemory, std::string_view(), "not enough memory for the message");
        char drop[128];
        for (size_t left = frame.len; left;) {
            int n = httpd_socket_recv(req->handle, fd, drop, left < sizeof(drop) ? left : sizeof(drop), 0);
            if (n <= 0) return ESP_FAIL;
            left -= static_cast<size_t>(n);
        }
        return ESP_OK;
    }
    std::string text(frame.len, '\0');
    room.settle();
    if (frame.len) {
        frame.payload = reinterpret_cast<uint8_t*>(&text[0]);
        if (httpd_ws_recv_frame(req, &frame, frame.len) != ESP_OK) return ESP_FAIL;
    }
    if (frame.type != HTTPD_WS_TYPE_TEXT) return ESP_OK;

    Client client;
    client.transport = TransportKind::WebSocket;
    peerAddress(fd, client);
    WsClient* ws = wsClient(fd, false);
    if (!ws) {
        // The handshake went unseen, so its token can't count.
        if (token_ && *token_ && !wsAuthWarned_) {
            wsAuthWarned_ = true;
            logWarning("WebSocket handshakes aren't visible: enable CONFIG_HTTPD_WS_PRE_HANDSHAKE_CB_SUPPORT "
                       "for token authentication");
        }
        ws = wsClient(fd, true);
    }
    // The token check's answers changed since: asked again.
    uint32_t generation = api_.tokenGeneration();
    if (ws->generation != generation) {
        ws->generation = generation;
        ws->token.recheck(api_, ws->client, ws->access);
    }
    client.access = ws->access;
    client.authenticated = ws->access != Access::Public;
    // The reply streams: a large one goes out as a fragmented message, sent
    // from this (the httpd) task, so no queued frame can come in between. A
    // reply that fits in one piece is queued like any frame, which keeps it
    // in order with the notifications queued before it.
    handleEnvelope(
        api_, text, client, WsReply{this, fd}, ws,
        [this, req, fd](const char* data, size_t len, bool first, bool final) {
            if (first && final) return wsSend(fd, std::string(data, len));
            bool ok = wsWriteFrame(fd, first ? HTTPD_WS_TYPE_TEXT : HTTPD_WS_TYPE_CONTINUE,
                                   final, true, data, len);
            if (!ok) {
                // A piece that fails: nothing more goes out on this connection
                // and it is closed (DESIGN.md section 10.1), as a chunked HTTP
                // reply's failed piece does; without it the client would wait
                // for fragments of a message that never ends.
                httpd_sess_trigger_close(req->handle, fd);
            }
            return ok;
        },
        &ws->files);
    return ESP_OK;
#else
    (void)req;
    return ESP_FAIL;
#endif
}

}  // namespace tesser

#endif
