#include "tesser/upload.h"

#include <vector>

#include "tesser/api.h"
#include "tesser/budget.h"
#include "tesser/file.h"
#include "tesser/file_session.h"

// An upload the device starts itself (docs/DESIGN.md section 4.6): a local
// source to a file node of the tree, or below a remote node.

namespace tesser {

// One upload: shared by its steps and the relay's callbacks, so a handle
// destroyed meanwhile leaves them something to stand on. Its steps run one
// at a time, each posting the next (or the relay's reply posting it).
struct Upload::State : std::enable_shared_from_this<Upload::State> {
    State(Api& a, std::string_view p, uint64_t s, Source src, Done d, UploadOptions o)
        : api(a),
          transfer(a, FileTransfer::Remotes::Return),
          path(p.data(), p.size()),
          size(s),
          source(std::move(src)),
          done(std::move(d)),
          options(std::move(o)) {
        client.transport = TransportKind::Local;
        client.access = options.access;
        client.authenticated = options.access != Access::Public;
    }

    Api& api;
    FileTransfer transfer;
    std::shared_ptr<FileRelay> relay;  // below a remote node: set by open(), before any reply
    const std::string path;
    const uint64_t size;
    Source source;
    Done done;
    const UploadOptions options;
    Client client;
    bool opened = false;    // the peer took the opening envelope
    uint8_t failures = 0;   // busy in a row
    std::atomic<bool> cancelled{false};
    std::atomic<bool> ended{false};
    std::atomic<uint64_t> acknowledged{0};

    // Runs `job` through the options' poster, or in this task if it can't.
    void post(const std::function<void()>& job) {
        bool posted = options.post ? options.post(job) : background(job);
        if (!posted) job();
    }
    void post(void (State::*step)()) {
        auto self = shared_from_this();
        post([self, step] { ((*self).*step)(); });
    }

    // ---- the steps ----------------------------------------------------------

    void open() {
        if (cancelled) return stop();
        StringReply reply;
        switch (transfer.openUpload(path, client, size, reply, options.filename)) {
            case FileTransfer::Open::NotFile:
                writeError(reply, Status::NotAllowed, path, "not a file");
                return end(reply);
            case FileTransfer::Open::Failed:
                return end(reply);
            case FileTransfer::Open::Ok:
                if (!size) return finishLocal();
                return post(&State::writeLocal);
            case FileTransfer::Open::Remote:
                relay = transfer.relay();
                return openRemote();
        }
    }

    // A local file node: one chunk per step, the sink's write() in it.
    void writeLocal() {
        if (cancelled) return stop();
        uint64_t offset = transfer.received();
        size_t n = FileSession::uploadChunk(api.config());
        if (size - offset < n) n = static_cast<size_t>(size - offset);
        n = FileSession::chunkInRoom(n, FileSession::kLocalUploadThirds);
        std::vector<uint8_t> data;
        if (!read(offset, n, data, &State::writeLocal)) return;
        StringReply reply;
        if (!transfer.write(data.data(), data.size(), reply)) return end(reply);
        failures = 0;
        acknowledged = transfer.received();
        if (transfer.received() == size) return finishLocal();
        post(&State::writeLocal);
    }

    void finishLocal() {
        StringReply reply;
        transfer.finish(reply);
        if (reply.status == Status::Ok) acknowledged = size;
        end(reply);
    }

    // Below a remote node: the opening envelope, then a chunk per reply.
    void openRemote() {
        if (cancelled) return stop();
        relay->openUpload(size, options.filename, callback());
    }

    void sendRemote() {
        if (cancelled) return stop();
        if (!relay->open()) return closed();
        uint64_t offset = relay->received();
        // The peer's chunk: one part each, unless the relay has to split it.
        size_t n = relay->chunk() ? relay->chunk() : FileSession::uploadChunk(api.config());
        if (size - offset < n) n = static_cast<size_t>(size - offset);
        n = FileSession::chunkInRoom(n, FileSession::kRelayedUploadThirds);
        std::vector<uint8_t> data;
        if (!read(offset, n, data, &State::sendRemote)) return;
        relay->write(std::move(data), callback());
    }

    // The relay's reply, from the endpoint's task: copied, and handled in a
    // step of its own.
    FileRelay::Done callback() {
        auto self = shared_from_this();
        return [self](Status s, JsonVariantConst body) {
            if (self->cancelled) return self->post(&State::stop);
            if (s == Status::Ok && !self->relay->finished()) self->acknowledged = self->relay->received();
            auto copy = std::make_shared<JsonDocument>();
            copy->set(body);
            self->post([self, s, copy] { self->replied(s, copy->as<JsonVariantConst>()); });
        };
    }

    void replied(Status s, JsonVariantConst b) {
        if (cancelled) return stop();
        if (s == Status::Ok) {
            opened = true;
            failures = 0;
            if (relay->finished()) {
                acknowledged = size;
                StringReply out;
                relay->writeReply(out, s, b);
                return end(out);
            }
            acknowledged = relay->received();
            return sendRemote();
        }
        if (!relay->open() && relay->expired()) return closed();
        StringReply out;
        relay->writeReply(out, s, b);
        // Busy, the transfer kept open: the same bytes again, or the opening
        // if the peer hadn't taken it.
        if (s == Status::Busy && relay->open()) return retry(out, opened ? &State::sendRemote : &State::openRemote);
        end(out);
    }

    // The relay was closed under the upload: taken over while idle.
    void closed() {
        StringReply out;
        if (relay->expired()) {
            writeError(out, Status::Timeout, Reason::Idle, path, "the transfer was idle too long");
        } else {
            writeError(out, Status::Internal, path, "no upload in progress");
        }
        end(out);
    }

    // `n` bytes of the source at `offset` into `data`, within the byte
    // budget. False if the upload ended, or `again` will run after a wait.
    bool read(uint64_t offset, size_t n, std::vector<uint8_t>& data, void (State::*again)()) {
        {
            Reservation room = memoryBudget().reserve(n, 0, true, true, mallocPool(n));
            if (!room) {
                StringReply out;
                writeError(out, Status::Busy, Reason::LowMemory, path, "not enough memory to read the source");
                retry(out, again);
                return false;
            }
            data.resize(n);
            room.settle();
        }
        int got = source(offset, data.data(), n);
        if (got <= 0 || static_cast<size_t>(got) > n) {
            StringReply out;
            writeError(out, Status::Internal, path,
                       got == 0 ? "the source ended before its size" : "can't read the source");
            end(out);
            return false;
        }
        data.resize(static_cast<size_t>(got));
        return true;
    }

    // Busy: `again` after a wait, or the upload ends with `failure`.
    void retry(const StringReply& failure, void (State::*again)()) {
        if (failures >= options.retries) return end(failure);
        uint32_t wait = failures < 16 ? options.retryMs << failures : options.retryMs << 16;
        failures++;
        if (wait) sleepMs(wait);
        ((*this).*again)();
    }

    // The end: the transfer is let go, and `done` told unless cancelled.
    void end(const StringReply& reply) {
        if (ended.exchange(true)) return;
        transfer.cancel();
        // What they hold goes with this step, `done`'s after it returns.
        Source src = std::move(source);
        Done d = std::move(done);
        source = nullptr;
        done = nullptr;
        if (cancelled || !d) return;
        JsonDocument body;
        if (!reply.body.empty()) deserializeJson(body, reply.body);
        d(reply.status, body.as<JsonVariantConst>());
    }

    // Cancelled: the transfer is let go in a step, not in cancel(), which
    // may be called under the API lock while a step opening the transfer
    // holds the transfer and waits for that lock. Every step that finds the
    // upload cancelled calls it too.
    void stop() {
        if (ended.exchange(true)) return;
        transfer.cancel();
        source = nullptr;
        done = nullptr;
    }
};

Upload::Upload(Api& api) : api_(api) {}

Upload::~Upload() { cancel(); }

bool Upload::start(std::string_view path, uint64_t size, Source source, Done done, UploadOptions options) {
    if (active() || !source) return false;
    state_ = std::make_shared<State>(api_, path, size, std::move(source), std::move(done), std::move(options));
    state_->post(&State::open);
    return true;
}

bool Upload::cancel() {
    if (!active()) return false;
    std::shared_ptr<State> s = state_;
    s->cancelled = true;
    std::function<void()> job = [s] { s->stop(); };
    bool posted = s->options.post ? s->options.post(job) : background(job);
    // Refused: let go here, unless under the API lock (State::stop()); then
    // the upload's next step, or its relay's reply, does it.
    if (!posted && !api_.mutex().heldByMe()) s->stop();
    return true;
}

bool Upload::active() const { return state_ && !state_->ended && !state_->cancelled; }

uint64_t Upload::size() const { return state_ ? state_->size : 0; }

uint64_t Upload::acknowledged() const { return state_ ? state_->acknowledged.load() : 0; }

}  // namespace tesser
