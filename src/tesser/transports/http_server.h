#pragma once

// HTTP transport on esp_http_server (ESP-IDF, and Arduino-ESP32 3.x, which
// ships it). See docs/DESIGN.md section 10.2.
#if defined(ESP_PLATFORM)

#include <stdint.h>

#include <atomic>
#include <cstddef>
#include <functional>
#include <memory>
#include <string_view>

#include <string>
#include <vector>

#include "esp_http_server.h"
#include "tesser/api.h"
#include "tesser/budget.h"
#include "tesser/stream_subscriber.h"

struct esp_timer;  // esp_timer.h, kept out of applications' include path

namespace tesser {

class FileTransfer;

class HttpServer {
public:
    explicit HttpServer(Api& api);
    ~HttpServer();
    HttpServer(const HttpServer&) = delete;
    HttpServer& operator=(const HttpServer&) = delete;

    // Starts a dedicated server (wildcard URI matching, 8 KB stack) and
    // serves the API under basePath ("/api" → GET /api/lamp/on).
    esp_err_t begin(uint16_t port = 80, const char* basePath = "/api");
    // Same, with a custom configuration. uri_match_fn is forced to
    // httpd_uri_match_wildcard.
    esp_err_t begin(httpd_config_t config, const char* basePath = "/api");
    // Registers on an existing server, e.g. one shared with a web UI or
    // PsychicHttp. That server must use httpd_uri_match_wildcard and should
    // have a stack of at least 8 KB. Uses 4 URI handler slots (5 with CORS).
    esp_err_t attach(httpd_handle_t server, const char* basePath = "/api");
    // Unregisters the handlers, and stops the server if begin() started it.
    void end();

    // Adds Access-Control-Allow-* headers and answers OPTIONS preflights.
    // Call before begin()/attach().
    void enableCors(const char* origin = "*") { corsOrigin_ = origin; }

    // Hardening against pages in the browsers of the same network
    // (docs/DESIGN.md section 10.2): off by default.
    struct StrictOptions {
        // Sets and actions with a body need "Content-Type: application/json"
        // (uploads to file nodes keep their own types): another site's page
        // can't send one without a CORS preflight. Else 415.
        bool jsonBodies = true;
        // A request, preflight or WebSocket handshake that carries Origin
        // must come from the CORS origin (enableCors(); "*": any) or from
        // the device's own page (the Origin's host and port are the Host
        // header's). Else 403.
        bool checkOrigin = true;
        // The names the device answers to (its name.local, its addresses,
        // its access point's): a request whose Host is another is refused
        // with 421, against DNS rebinding. Given the host without its port.
        // Requests without Host (HTTP/1.0 tools) pass. Null: any host. Runs
        // in the httpd task, without the API lock.
        std::function<bool(std::string_view host)> allowHost;
    };
    // Turns the strict mode on, or changes its options; strict(nullptr)
    // turns it off. Any time, from any task: a request sees the options it
    // started with.
    void strict(StrictOptions options);
    void strict(std::nullptr_t);

    // Serves the JSON envelope protocol, including subscriptions, over
    // WebSocket at `uri` (one more handler slot). Needs
    // CONFIG_HTTPD_WS_SUPPORT (on in Arduino-ESP32 3.x; enable it in
    // menuconfig on ESP-IDF). Call before begin()/attach(). With attach(),
    // closed connections are noticed on the next send to them.
    void enableWebSocket(const char* uri = "/ws") { wsUri_ = uri; }
    size_t webSocketClients() const;

    // Streamed subscriptions (docs/DESIGN.md section 10.2): GET with ?sub
    // keeps the response open and sends one notification per line. Each
    // stream holds one of the server's sockets; past `n` streams, requests
    // get busy. A stream idle for `keepAliveMs` gets a bare "\n", so a gone
    // client is noticed. Call before begin()/attach().
    void setMaxStreams(uint8_t n) { maxStreams_ = n; }
    void setStreamKeepAlive(uint32_t ms) { keepAliveMs_ = ms; }
    size_t streams() const;

    // Requests carrying "Authorization: Bearer <token>" (or ?token=<token>,
    // for WebSocket handshakes from browsers) count as authenticated, with
    // full access; see Api::authorize(). Other tokens go to the API's token
    // check (Api::authenticate()). A WebSocket connection is authenticated
    // by its handshake; since ESP-IDF 6.1 that needs
    // CONFIG_HTTPD_WS_PRE_HANDSHAKE_CB_SUPPORT, which TesserAPI's component
    // selects. The string must outlive the server.
    void setToken(const char* token) { token_ = token; }

    // Announces the node on the local network with mDNS (docs/DESIGN.md
    // section 10.2): a "_tesser._tcp" service named `instance`, with the
    // API's base path and WebSocket path in its TXT record ("api", "ws"),
    // and <hostname>.local when a hostname is given. After begin() or
    // attach(). Needs the mdns component: Arduino-ESP32 ships it; on ESP-IDF,
    // add espressif/mdns to the application. ESP_ERR_NOT_SUPPORTED otherwise.
    esp_err_t advertise(const char* instance, const char* hostname = nullptr);

    httpd_handle_t handle() const { return server_; }
    Api& api() { return api_; }

    // Frames and stream chunks handed to the httpd task (httpd_queue_work)
    // hold their bytes here (docs/DESIGN.md section 15): 16 KB in all, 8 KB
    // per connection by default; beyond, a notification is refused and the
    // next says "overflow".
    ByteBudget& queueBudget() { return queued_; }
    struct WorkStats {
        uint32_t queued = 0;   // items httpd accepted
        uint32_t run = 0;      // items that ran: queued - run are waiting (or lost)
        uint32_t refused = 0;  // by the budget or by httpd
    };
    WorkStats workStats() const;

    // How often a file op below a remote node took the relayAsync fallback:
    // both tesser_remote workers were busy (section 10.2), so the transfer ran
    // on a tesser_relay task instead of a worker. The path logs nothing, so
    // this is the only view a running board has of how often it was taken.
    uint32_t relayFallbacks() const { return relayFallbacks_.load(); }

    // Used by deferred replies.
    struct DeferredState;
    void answerAsync(DeferredState* st, bool timedOut);

private:
    class WsClient;
    class Stream;
    struct WsReply;

    static esp_err_t onRequest(httpd_req_t* req);
    static esp_err_t onOptions(httpd_req_t* req);
    static esp_err_t onWebSocket(httpd_req_t* req);
    static esp_err_t onWebSocketHandshake(httpd_req_t* req);
    static void onClose(httpd_handle_t server, int fd);
    // `inWorker`: on a remote worker (the request is async already).
    esp_err_t serve(httpd_req_t* req, bool inWorker = false);
    // Hands a request below a remote node to a worker task; false (pool
    // busy, no task): serve it here.
    bool dispatchRemote(httpd_req_t* req);
    static void remoteTask(void* arg);
    esp_err_t receiveFile(httpd_req_t* req, FileTransfer& file, Reply& reply);
    esp_err_t sendFile(httpd_req_t* req, FileTransfer& file);
    esp_err_t serveWebSocket(httpd_req_t* req);
    void addCorsHeaders(httpd_req_t* req);
    // The same on a head written by hand (without a response from httpd).
    void appendCors(std::string& head) const;
    WsClient* wsClient(int fd, bool create);
    void dropWsClient(int fd);
    // Expires the file sessions of connections that went quiet without
    // closing, once idle for Config::transferIdleMs (httpd task).
    void wsIdlePump();
    bool wsSend(int fd, const std::string& message);
    bool wsSend(int fd, std::string&& message);
    // `refusal`: a short error for a reply the queue refused: always queued.
    bool wsSendShared(int fd, std::shared_ptr<const std::string> message, bool refusal = false);
#if CONFIG_HTTPD_WS_SUPPORT
    // Writes one frame -- header and payload -- as one unbroken run of socket
    // writes (http_websocket.cpp): false when the frame can't go out whole.
    // httpd_ws_type_t exists only with WebSocket support.
    bool wsWriteFrame(int fd, httpd_ws_type_t type, bool final, bool fragmented,
                      const void* payload, size_t len);
#endif
    Access access(httpd_req_t* req, const Client& client) const;
    std::shared_ptr<const StrictOptions> strictOptions() const;
    // The strict mode's Host and Origin checks: false, with the refusal sent,
    // when the request mustn't go on.
    bool admitted(httpd_req_t* req, const StrictOptions& strict);
    esp_err_t serveStream(httpd_req_t* req, const Request& request, Reply& reply);
    bool streamSend(Stream* stream, const StreamSubscriber::Piece& piece);
    static void freeStream(void* ctx);
    static void onKeepAlive(void* arg);
    // Starts the keep-alive timer (shared by streams and WebSocket
    // connections); called by the first of either.
    void startKeepAlive();
    void watchAsync(DeferredState* st);
    // Hands a relayed transfer to its own task; false: do it here.
    bool relayAsync(httpd_req_t* req, std::unique_ptr<FileTransfer>& file, bool upload);
    static void relayTask(void* arg);
    static void onAsyncTimer(void* arg);

    Api& api_;
    ByteBudget queued_{"httpd queue", 16384, 8192};
    std::atomic<uint32_t> workQueued_{0}, workRun_{0}, workRefused_{0};
    httpd_handle_t server_ = nullptr;
    bool ownsServer_ = false;
    uint16_t port_ = 80;
    std::string base_;
    std::string pattern_;
    const char* corsOrigin_ = nullptr;
    const char* wsUri_ = nullptr;
    const char* token_ = nullptr;
    mutable Mutex strictMutex_{kRankLeaf, "http strict"};
    std::shared_ptr<const StrictOptions> strict_;  // null: off
    mutable Mutex wsMutex_{kRankLeaf, "http websockets"};  // never held while taking the API lock
    std::vector<WsClient*> wsClients_;
    std::atomic<WsClient*> wsPumped_{nullptr};  // the client wsIdlePump() is using
    bool wsAuthWarned_ = false;
    mutable Mutex streamsMutex_{kRankLeaf, "http streams"};  // never held while taking the API lock
    std::vector<Stream*> streams_;
    uint8_t maxStreams_ = 2;
    uint32_t keepAliveMs_ = 15000;
    struct esp_timer* keepAliveTimer_ = nullptr;
    // Async deferred replies waiting for their answer (docs/DESIGN.md
    // section 10.2), each holding its handler's reference.
    mutable Mutex asyncMutex_{kRankLeaf, "http async"};
    std::vector<DeferredState*> async_;
    std::atomic<int> remoteJobs_{0};  // requests below remote nodes on workers
    std::atomic<uint32_t> relayFallbacks_{0};  // relayAsync fallbacks taken (relayFallbacks())
    struct esp_timer* asyncTimer_ = nullptr;
    friend class HttpReply;
};

}  // namespace tesser

#endif
