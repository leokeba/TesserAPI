#include "tesser/line_transport.h"

#include <cstdlib>
#include <string.h>

#include "tesser/api.h"
#include "tesser/budget.h"
#include "tesser/call.h"
#include "tesser/json_scan.h"
#include "tesser/sink.h"

namespace tesser {

LineTransport::LineTransport(Api& api, Output output) : api_(api), output_(std::move(output)), files_(api) {}

LineTransport::~LineTransport() {
    leaveLogFanout();
    free(deferredLog_);
    api_.dropSubscriber(this);
}

namespace {
// Lines taking part in the ESP_LOG fan-out (see LineTransport::joinLogFanout).
// Function-local statics: no initialisation-order dependence on another
// translation unit's globals (Arduino sketches declare transports globally).
// A fixed table: deferLogAll() copies it for every log line, often on a
// heap that just ran short, where a vector's copy would abort.
struct LogFanout {
    LineTransport* line[LineTransport::kMaxLogFanout] = {};
    // Log lines on their way to each: leaveLogFanout() waits for them.
    uint16_t calls[LineTransport::kMaxLogFanout] = {};
};
LogFanout& logFanoutLines() {
    static LogFanout lines;
    return lines;
}
Mutex& logFanoutMutex() {
    static Mutex mutex(kRankLeaf, "line log fan-out");
    return mutex;
}

// Calls `fn` on each joined line, without the registry lock: deferLog()
// takes each line's own output lock, and a logging task must not hold the
// registry while a streaming reply's end is waiting on that lock.
template <class Fn>
void eachLogLine(Fn fn) {
    LogFanout& lines = logFanoutLines();
    for (size_t i = 0; i < LineTransport::kMaxLogFanout; i++) {
        LineTransport* l;
        {
            MutexGuard guard(logFanoutMutex());
            l = lines.line[i];
            if (!l) continue;
            lines.calls[i]++;
        }
        fn(*l);
        MutexGuard guard(logFanoutMutex());
        lines.calls[i]--;
    }
}
}  // namespace

bool LineTransport::joinLogFanout() {
    MutexGuard guard(logFanoutMutex());
    LogFanout& lines = logFanoutLines();
    size_t room = kMaxLogFanout;
    for (size_t i = 0; i < kMaxLogFanout; i++) {
        if (lines.line[i] == this) return true;
        // Not a place a line is still leaving: its calls aren't this one's.
        if (!lines.line[i] && !lines.calls[i] && room == kMaxLogFanout) room = i;
    }
    if (room == kMaxLogFanout) return false;
    lines.line[room] = this;
    return true;
}

void LineTransport::leaveLogFanout() {
    LogFanout& lines = logFanoutLines();
    for (size_t i = 0; i < kMaxLogFanout; i++) {
        {
            MutexGuard guard(logFanoutMutex());
            if (lines.line[i] != this) continue;
            lines.line[i] = nullptr;  // no new call starts
        }
        for (;;) {
            {
                MutexGuard guard(logFanoutMutex());
                if (!lines.calls[i]) return;
            }
            sleepMs(1);
        }
    }
}

bool LineTransport::deferLogAll(const char* data, size_t len) {
    bool held = false;
    eachLogLine([&](LineTransport& l) { held = l.deferLog(data, len) || held; });
    return held;
}

size_t LineTransport::logFanoutCount() {
    MutexGuard guard(logFanoutMutex());
    size_t count = 0;
    for (const LineTransport* l : logFanoutLines().line)
        if (l) count++;
    return count;
}

void LineTransport::countDroppedLogBytesAll(size_t bytes) {
    eachLogLine([bytes](LineTransport& l) { l.countDroppedLogBytes(bytes); });
}

size_t LineTransport::maxLine() const { return api_.config().maxRequestBody + 256; }

bool LineTransport::notify(const std::string& message, Delivery) { return send(message, true); }

// A change notification the API hands over (subscription.cpp, DESIGN 15):
// taken rather than copied -- moved into the queue when the line waits.
bool LineTransport::notifyOwned(std::string&& message, Delivery) { return send(std::move(message), true); }

// Api::tokensChanged(): an unauthenticated line's level comes from its token.
bool LineTransport::recheckLevel(Access& out) { return token_.recheck(api_, client(), out); }

void LineTransport::feed(const char* data, size_t len) {
    for (size_t i = 0; i < len; i++) feed(data[i]);
}

namespace {

// What a line discarded keeps of its start: room for its id.
constexpr size_t kKept = 64;

// Room for one more byte: grown by half again, within the byte accountant
// and the largest block, and never past maxLine() -- a line is refused
// there, so the end of a growth past it would never be used. Unlike
// growFor(), no room for a copy of the line: nothing copies it on
// (docs/DESIGN.md section 15).
bool growLine(std::string& s, size_t maxCapacity) {
    if (s.size() < s.capacity()) return true;
    size_t capacity = s.capacity() + s.capacity() / 2;
    if (capacity < 64) capacity = 64;
    if (capacity > maxCapacity) capacity = maxCapacity;
    Reservation room;
    if (capacity > 256) {
        room = memoryBudget().reserve(capacity, 0, true, true, mallocPool(capacity));
        if (!room) return false;
    }
    reserveExactly(s, capacity);
    return true;
}

}  // namespace

// The id at the start of the line, if it is still there.
EnvelopeId LineTransport::keptId() const { return rawEnvelopeId(line_); }

void LineTransport::lineDamaged() { damaged_ = true; }

void LineTransport::feed(char c) {
    if (c == '\n') {
        if (damaged_) {
            // Bytes of this line were lost (lineDamaged()): what is left may
            // still parse, wrongly. Answered under its id, to be sent again.
            damaged_ = discarding_ = starved_ = false;
            overruns_++;
            EnvelopeReply reply(keptId(), 0, [this](std::string& m) { send(std::move(m), false); });
            writeError(reply, Status::Busy, Reason::LineOverrun, std::string_view(),
                       "bytes of the line were lost: send it again");
        } else if (discarding_) {
            discarding_ = false;
            overflows_++;
            // The line's start was kept: its id, so the client hears which
            // request failed rather than waiting it out.
            EnvelopeReply reply(keptId(), 0, [this](std::string& m) { send(std::move(m), false); });
            if (starved_)
                writeError(reply, Status::Busy, Reason::LowMemory, std::string_view(), "not enough memory for the line");
            else
                writeError(reply, Status::TooLarge, std::string_view(), "line too long");
            starved_ = false;
        } else {
            handleLine();
        }
        line_.clear();
        // An upload line takes a few KB: give them back between lines, so
        // the reply to the next one (a download) finds them.
        if (line_.capacity() > 512) line_.shrink_to_fit();
        return;
    }
    if (discarding_) return;
    if (line_.size() >= maxLine() || !growLine(line_, maxLine())) {
        // Too long, or the heap can't hold it: the rest of the line goes,
        // and its end gets an error (busy when it was the heap). Its start
        // is kept for the id.
        starved_ = line_.size() < maxLine();
        discarding_ = true;
        // Swapped, not shrink_to_fit(): without exceptions libstdc++ does
        // nothing for a string that isn't empty, and the heap may be short.
        std::string(line_, 0, kKept).swap(line_);
        return;
    }
    line_ += c;
}

// The line's token, for "auth".
struct LineTransport::Token : TokenClient {
    explicit Token(LineTransport& l) : line(l) {}
    Access tokenLevel() override { return line.level(); }
    void setToken(std::string_view token) override {
        MutexGuard guard(line.api_.mutex());  // recheckLevel() reads it from another task
        line.token_.token.assign(token.data(), token.size());
    }
    void levelFell() override {
        line.api_.dropSubscriber(&line);
        line.files_.reset();
    }
    LineTransport& line;
};

void LineTransport::handleLine() {
    // Skip whitespace and the noise a UART picks up while the peer resets
    // (control bytes, 0xff, ...), which would otherwise hide the request.
    size_t start = 0;
    while (start < line_.size()) {
        unsigned char c = static_cast<unsigned char>(line_[start]);
        if (c > ' ' && c < 0x7f) break;
        start++;
    }
    if (start >= line_.size() || line_[start] != '{') return;
    std::string_view text(line_.data() + start, line_.size() - start);
    if (!text.empty() && text.back() == '\r') text.remove_suffix(1);

    JsonDocument doc;
    EnvelopeCall call;
    parseEnvelope(text, doc, api_.config().maxDepth, kTakesAuth | kTakesFiles, call);
    EnvelopeReply reply(call.id, api_.config().maxResponse, [this](std::string& m) { send(std::move(m), false); });
    // A short window: a serial line drains slowly, and what waits for it
    // is heap the next request may need.
    reply.stream([this](const char* data, size_t len, bool first, bool final) { return sendPiece(data, len, first, final); },
                 512, 1024);
    // A relayed reply's owned body goes out in parts from the received
    // buffer, not copied (docs/DESIGN.md section 15); detach() keeps it.
    reply.parts([this](std::string_view h, OwnedBody& b) { return sendParts(h, b); });
    if (call.failed(reply)) return;
    if (call.kind == EnvelopeCall::Kind::Auth) {
        Token token(*this);
        answerAuth(doc.as<JsonObjectConst>(), token, reply);
        return;
    }
    Request& req = call.request;
    req.client.transport = kind_;
    req.client.access = level();
    req.client.authenticated = req.client.access != Access::Public;
    if (call.kind == EnvelopeCall::Kind::File) {
        files_.handle(doc.as<JsonObjectConst>(), req.client, reply, text);
        return;
    }
    req.subscriber = this;
    api_.handle(req, reply);
}

Access LineTransport::level() const {
    Access level = Access::Admin;
    token_.recheck(api_, client(), level);
    return level;
}

Client LineTransport::client() const {
    Client client;
    client.transport = kind_;
    return client;
}

void LineTransport::reset() {
    api_.dropSubscriber(this);
    line_.clear();
    line_.shrink_to_fit();
    discarding_ = starved_ = damaged_ = false;
    {
        MutexGuard guard(api_.mutex());
        token_.token.clear();
    }
    files_.reset();
}

// A streamed response line: from its first piece to its last, the line is
// its own (streaming_), so nothing lands in the middle of it, and its pieces
// are written without any lock: a slow line (Bluetooth waits for room)
// holds up no other task.
bool LineTransport::sendPiece(const char* data, size_t len, bool first, bool final) {
    if (first) {
        MutexGuard guard(outputMutex_);
        startMessage();
        streaming_ = true;
    }
    write(data, len);
    if (!final) return true;
    endMessage();
    // What came meanwhile, in order, still without the lock: a task that
    // notifies this line, often under the API lock, queues behind it.
    std::vector<Pending> waited;
    {
        MutexGuard guard(outputMutex_);
        waited.swap(pending_);
    }
    for (const Pending& p : waited) writePending(p);
    bool wake;
    {
        MutexGuard guard(outputMutex_);
        streaming_ = false;
        // What came while that went out: the line's own task writes it, or
        // this one if the line has none.
        wake = wake_ && !pending_.empty();
        if (!wake) {
            for (const Pending& p : pending_) writePending(p);
            pending_.clear();
        }
        // Then log output held while the line streamed (deferLog()), still
        // under this lock, so no reply can start inside it.
        if (deferredLogLen_) {
            writeLogLocked(deferredLog_, deferredLogLen_);
            deferredLogLen_ = 0;
        }
    }
    if (wake) wake_();
    return true;
}

void LineTransport::startMessage() {
    dropped_ = false;
    if (midLine_ && output_) {
        midLine_ = false;
        output_("\n", 1);
        if (dropped_) midLine_ = true;  // and the message goes with it
    }
}

void LineTransport::write(const char* data, size_t len) {
    if (output_ && len && !dropped_) output_(data, len);
}

bool LineTransport::endMessage(const char* end, size_t len) {
    if (!output_) return true;
    bool whole = !dropped_;
    // Cut, the line keeps its newline but not its end, so it can't parse.
    if (!whole && len > 1) {
        end += len - 1;
        len = 1;
    }
    dropped_ = false;
    output_(end, len);
    if (dropped_) midLine_ = true;  // the next message ends the line first
    return whole && !dropped_;
}

void LineTransport::writeLogLocked(const char* data, size_t len) {
    const Output& out = logOutput_ ? logOutput_ : output_;
    if (!len || !out) return;
    dropped_ = false;
    out(data, len);
    // From what was written, not what was logged: held output cut at the
    // bound stops mid-line whatever the log line ended with.
    midLine_ = dropped_ || data[len - 1] != '\n';
    dropped_ = false;
}

// Log output on the same stream (see the header): held while a reply
// streams, written at once otherwise, both under the output lock. The
// idle write takes the lock too, so a reply cannot start in the middle
// of a log line; a reply's first piece takes it for the same reason.
bool LineTransport::deferLog(const char* data, size_t len) {
    MutexGuard guard(outputMutex_);
    if (!streaming_) {
        writeLogLocked(data, len);
        return false;
    }
    if (!len) return true;
    if (!deferredLog_) {
        deferredLog_ = static_cast<char*>(malloc(kMaxDeferredLog));
        if (!deferredLog_) {
            droppedLogBytes_ += len;
            return true;
        }
    }
    size_t room = kMaxDeferredLog - deferredLogLen_;
    if (len > room) {
        droppedLogBytes_ += len - room;
        len = room;
    }
    if (len) {
        memcpy(deferredLog_ + deferredLogLen_, data, len);
        deferredLogLen_ += len;
    }
    return true;
}

void LineTransport::writePending(const Pending& p) {
    startMessage();
    if (p.owned) {
        write(p.head.data(), p.head.size());
        write(p.body.body().data(), p.body.body().size());
        endMessage("}\n", 2);
    } else {
        write(p.text.data(), p.text.size());
        endMessage();
    }
}

// The heap can hold `bytes` and a copy further down, and the floor left to
// everything else (as growFor() checks a buffer's growth, docs/DESIGN.md
// section 15). The reservation is only a check: it is released at once.
bool LineTransport::roomFor(size_t bytes) {
    Reservation held = memoryBudget().reserve(bytes + bytes + 1024, 0, false, true, Pool::Internal);
    return static_cast<bool>(held);
}

size_t LineTransport::pendingBytes() const {
    size_t n = 0;
    for (const Pending& p : pending_) n += p.owned ? p.head.size() + p.body.body().size() : p.text.size();
    return n;
}

bool LineTransport::sendParts(std::string_view head, OwnedBody& body) {
    if (!output_) return true;
    bool wake = false;
    {
        MutexGuard guard(outputMutex_);
        if (!streaming_ && pending_.empty() && !wake_) {
            // The line is free and written in the caller's task: the three
            // parts go straight out, the body from the received buffer, no
            // copy (docs/DESIGN.md section 15). A queued line (queueOutput(),
            // Bluetooth) is written by its own task only, so the buffer waits
            // for its flush() as below, as send() does.
            startMessage();
            write(head.data(), head.size());
            write(body.body().data(), body.body().size());
            endMessage("}\n", 2);
            return true;
        }
        // The line is busy or queued: the buffer waits as it is -- moved, not copied --
        // if the heap can hold it; a buffer it can't ends the call busy
        // (low_memory) under its id, never an abort (the 2026-12-08 soak,
        // report §3). Built under this lock -- outputMutex_ is not recursive
        // -- so the refusal's end appends to pending_ itself.
        if (roomFor(body.body().size() + head.size() + 2)) {
            Pending p;
            p.head.assign(head.data(), head.size());
            p.body = std::move(body);
            p.owned = true;
            pending_.push_back(std::move(p));
        } else {
            EnvelopeReply refusal(rawEnvelopeId(head), 0, [this](const std::string& m) {
                if (roomFor(m.size() + 1)) {
                    pending_.push_back(Pending{m, std::string(), OwnedBody(), false});
                } else {
                    overflows_++;
                }
            });
            writeError(refusal, Status::Busy, Reason::LowMemory, std::string_view(), "not enough memory for the reply");
        }
        wake = !streaming_;  // else the reply's end writes it
    }
    if (wake && wake_) wake_();
    return true;
}

// A message handed over (notifyOwned()) is moved into the queue, another is
// copied; the rest is the same.
template <class Message>
bool LineTransport::sendMessage(Message&& message, bool mayDrop) {
    if (!output_) return true;
    bool wake = false;
    {
        MutexGuard guard(outputMutex_);
        if (!streaming_ && pending_.empty() && !wake_) {
            startMessage();
            write(message.data(), message.size());
            // A notification the output dropped is told as one that didn't
            // fit: its subscriber hears "overflow" with the next.
            return endMessage() || !mayDrop;
        }
        // A notification that would take more than 2 KB waiting is dropped
        // (its subscriber is told "overflow" next), unless it would wait
        // alone. A deferred reply waits too, but the heap says how much of
        // it: nothing is held unchecked (the 2026-12-08 soak aborted there,
        // report §3).
        if (mayDrop && !pending_.empty() && pendingBytes() + message.size() > 2048)
            return false;
        if (roomFor(message.size() + 1)) {
            pending_.push_back(Pending{std::forward<Message>(message), std::string(), OwnedBody(), false});
        } else if (mayDrop) {
            return false;
        } else {
            // The heap can't hold the deferred reply: the client's call ends
            // busy (low_memory) under its id, as the line's own refusals do
            // (feed()'s damaged and discarding paths). Built under this lock
            // -- outputMutex_ is not recursive -- so the reply's end appends
            // to pending_ itself, not through send(). If even the refusal
            // won't fit, it is dropped and counted with the line's other
            // drops.
            EnvelopeReply refusal(rawEnvelopeId(message), 0, [this](const std::string& m) {
                if (roomFor(m.size() + 1)) {
                    pending_.push_back(Pending{m, std::string(), OwnedBody(), false});
                } else {
                    overflows_++;
                }
            });
            writeError(refusal, Status::Busy, Reason::LowMemory, std::string_view(), "not enough memory for the reply");
        }
        wake = !streaming_;  // else the reply's end writes it
    }
    if (wake && wake_) wake_();
    return true;
}

bool LineTransport::send(const std::string& message, bool mayDrop) { return sendMessage(message, mayDrop); }

bool LineTransport::send(std::string&& message, bool mayDrop) { return sendMessage(std::move(message), mayDrop); }

void LineTransport::flush() {
    std::vector<Pending> out;
    {
        MutexGuard guard(outputMutex_);
        if (streaming_ || pending_.empty()) return;
        out.swap(pending_);
    }
    // Without the lock: only this task writes meanwhile (a reply it streams
    // comes after), and other tasks' messages wait for the next flush().
    for (const Pending& p : out) writePending(p);
}

void LineTransport::tick(uint32_t nowMs) {
    // Read under the API lock, which a caller changing it holds, but never
    // waiting for it: end() waits for the task that ticks, and may be called
    // with the lock held. Taken by another task, the next tick looks.
    if (!api_.mutex().tryLock()) return;
    uint32_t idleMs = api_.config().transferIdleMs;
    api_.mutex().unlock();
    files_.expireIfIdle(nowMs, idleMs);
}

}  // namespace tesser
