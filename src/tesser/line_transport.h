#pragma once

#include <stddef.h>

#include <functional>
#include <string>
#include <vector>

#include "tesser/envelope.h"
#include "tesser/file_session.h"
#include "tesser/platform.h"

namespace tesser {

class Api;

// Newline-delimited JSON envelopes over a byte stream (serial, TCP, ...).
// Platform-independent: feed it received bytes, and it calls `output` with
// each complete response line (including the trailing '\n'). Lines that
// don't start with '{' are ignored, so log output on a shared port is
// harmless. Responses are written atomically with respect to each other, so
// deferred replies from other tasks never interleave.
//
// The line is one client: it can subscribe, and notifications are written to
// the output like responses. Responses are streamed to the output as they
// are rendered, so Config::maxResponse doesn't limit them; deferred replies
// are buffered and limited by it. File nodes transfer with "upload" and
// "download" envelopes (docs/DESIGN.md section 10.1.1).
class LineTransport : public Subscriber {
public:
    using Output = std::function<void(const char* data, size_t len)>;

    LineTransport(Api& api, Output output);
    ~LineTransport() override;

    bool notify(const std::string& message, Delivery delivery) override;
    // A change notification the caller hands over (Subscriber::notifyOwned(),
    // docs/DESIGN.md section 15): the line takes the buffer rather than copy
    // it -- moved into the queue when it waits, written as it is when free.
    bool notifyOwned(std::string&& message, Delivery delivery) override;
    bool recheckLevel(Access& level) override;

    void feed(const char* data, size_t len);
    void feed(char c);

    // Requests on the line count as authenticated (physical access), with
    // full access, unless this is set to false; see Api::authorize(). Then
    // the line's level is the one the API's token check (Api::authenticate())
    // gives its token, like an HTTP request's: the empty token until the
    // client sends {"op":"auth","token":"..."} (docs/DESIGN.md section 10.4).
    void setAuthenticated(bool authenticated) { token_.fixed = authenticated; }
    // The transport its clients are shown with (Client::transport), for the
    // token check and the authorizer: Serial by default, Ble on Bluetooth.
    void setTransport(TransportKind kind) { kind_ = kind; }

    // The line's client is gone (a Bluetooth disconnection): drops its
    // subscriptions, any partial line, its token and its file transfer.
    void reset();

    // For an output that may wait (Bluetooth waits for room): whole messages
    // (notifications and deferred replies, which come from other tasks,
    // under the API lock) wait in a queue, `wake` is called, and the
    // transport's own task writes them with flush(), without the lock
    // (docs/DESIGN.md section 9). Without it, they are written in the
    // caller's task. Before the first feed().
    void queueOutput(std::function<void()> wake) { wake_ = std::move(wake); }
    // Writes what waits. From the task that feeds the line only, between
    // feed() calls.
    void flush();
    // The line's time-driven work: expires its file transfer if it has moved
    // nothing for Config::transferIdleMs, so a client that went quiet without
    // going away (a host that died mid-upload) stops holding the path, and an
    // interrupted update leaves the device no longer Updating. From the task
    // that feeds the line, between feed() calls, like flush().
    void tick(uint32_t nowMs);

    // For an output that may drop bytes (a port nobody reads), called from
    // inside the output function when it does: the rest of the message isn't
    // written, only its newline, so what arrives can't parse as a whole one,
    // and a notification is told as refused (its subscriber hears "overflow"
    // with the next). From the log output too: the next message then starts
    // on its own line.
    void outputDropped() { dropped_ = true; }

    // The longest line taken: Config::maxRequestBody + 256.
    size_t maxLine() const;
    // Lines dropped for exceeding it.
    size_t overflows() const { return overflows_; }

    // Bytes were lost on the way in (a UART overrun): the line being read
    // is answered busy (line_overrun) under its id at its end, rather than
    // parsed. From the task that feeds the line, between feed() calls;
    // allocates nothing.
    void lineDamaged();
    // A damaged line whose end hasn't come yet.
    bool damagedPending() const { return damaged_; }
    // Lines answered so.
    size_t overruns() const { return overruns_; }

    // Log output on the same byte stream as the replies (ESP_LOG when the
    // UART is also the console, via UartTransport's hook). While a reply
    // streams, the output is held (2 KB at most, in a malloc'd buffer) and
    // written after the line's end, still under the output lock; returns
    // true if held. When no reply streams it is written at once, under the
    // same lock, and returns false. Past the bound -- or if the buffer
    // cannot be allocated -- the excess is dropped and counted by
    // droppedLogBytes(), never held without bound and never an abort.
    bool deferLog(const char* data, size_t len);
    // Counts log bytes dropped before deferLog() could take them (the
    // hook's format buffer could not be allocated).
    void countDroppedLogBytes(size_t bytes) { droppedLogBytes_ += bytes; }
    // The same, for every line in the log fan-out (the shared ESP_LOG
    // hook formats once, so it cannot tell which line would have taken
    // the line).
    static void countDroppedLogBytesAll(size_t bytes);
    // Where deferLog() writes, when it isn't the line's own output: the
    // console (UartTransport), which works before the UART's driver is
    // installed and may have a second output (USB). Set before any log.
    void logOutput(Output output) { logOutput_ = std::move(output); }
    // ESP_LOG fan-out: a line whose port is a console joins, so one hook
    // formats a log line once and deferLogAll() offers it to every joined
    // line, each held by its own streaming state (docs/DESIGN.md, "When
    // the UART is also the console"). Join/leave from the transport's
    // begin()/end() (the destructor leaves too); deferLogAll() from
    // logging tasks. Lines that never join get no log output. Leaving waits
    // for the log lines on their way to this one, so it must not be called
    // from a log output.
    // False when kMaxLogFanout lines have joined already.
    static constexpr size_t kMaxLogFanout = 4;
    bool joinLogFanout();
    void leaveLogFanout();
    // True if any joined line held the line (it was streaming).
    static bool deferLogAll(const char* data, size_t len);
    static size_t logFanoutCount();
    size_t droppedLogBytes() const { return droppedLogBytes_; }

private:
    struct Token;
    void handleLine();
    EnvelopeId keptId() const;
    Access level() const;
    Client client() const;  // for the token check
    // A whole message (a notification, `mayDrop`, or a deferred reply):
    // waits in `pending_` while a reply streams, if the heap can hold it. A
    // notification that can't is dropped (false); a deferred reply that can't
    // ends its call busy (low_memory) under its id.
    bool send(const std::string& message, bool mayDrop);
    // The same, for a message the caller hands over (notifyOwned()): the same
    // checks, but the queued message is moved into pending_, not copied.
    bool send(std::string&& message, bool mayDrop);
    template <class Message>
    bool sendMessage(Message&& message, bool mayDrop);
    bool sendPiece(const char* data, size_t len, bool first, bool final);
    // Under outputMutex_: writes log output, and notes whether it stopped
    // mid-line.
    void writeLogLocked(const char* data, size_t len);
    // One message's bytes, from the task the output belongs to meanwhile
    // (streaming_, outputMutex_, or a queued line's flush()). It starts on
    // its own line, whatever the last write left (midLine_); once the output
    // drops something, nothing more of it is written but its newline.
    void startMessage();
    void write(const char* data, size_t len);
    // `end` is what closes the message, its newline last. False if any of
    // the message was dropped.
    bool endMessage(const char* end = "\n", size_t len = 1);
    // A relayed reply's owned body, as the EnvelopeReply's parts path hands
    // it: `head` ({"id":...,"status":"ok","body":), the body taken from the
    // received buffer, and the closing "}". Written from the buffer when the
    // line is free; when it is busy the buffer is queued as it is (no copy)
    // and written at the next flush, in order with the other waiting messages.
    // A buffer the heap can't hold ends the call busy (low_memory), never an
    // abort (docs/DESIGN.md section 15).
    bool sendParts(std::string_view head, OwnedBody& body);
    // One waiting message: a plain one (`text`, without its '\n'), or a
    // relayed reply's owned body (`head` + `body`, written as head+body+"}").
    struct Pending {
        std::string text;
        std::string head;
        OwnedBody body;
        bool owned = false;
    };
    // Writes one waiting message to output_ (under the lock, or from the
    // swapped-out vector in flush()).
    void writePending(const Pending& p);
    // The heap can hold `bytes` and a copy further down, as growFor() checks
    // a buffer's growth; false refuses rather than risks the abort.
    static bool roomFor(size_t bytes);
    // Bytes waiting in pending_ (for a notification's 2 KB overflow rule).
    size_t pendingBytes() const;

    Api& api_;
    Output output_;
    std::string line_;
    // Held only briefly: a streamed reply sets streaming_ and writes its
    // pieces without it (and without the API lock, docs/DESIGN.md section
    // 9); whole messages wait in pending_ meanwhile, written after its end.
    Mutex outputMutex_{kRankLeaf, "line output"};
    bool streaming_ = false;
    // Log output held while a reply streams (deferLog()); malloc'd once,
    // at most kMaxDeferredLog bytes, written at the reply's end.
    static constexpr size_t kMaxDeferredLog = 2048;
    char* deferredLog_ = nullptr;
    size_t deferredLogLen_ = 0;
    size_t droppedLogBytes_ = 0;
    Output logOutput_;  // empty: output_
    // The last write stopped mid-line (a log fragment without a trailing
    // '\n', or a newline the output dropped): the next message begins with a
    // newline, so it starts on its own line.
    bool midLine_ = false;
    bool dropped_ = false;  // outputDropped(), during the message being written
    std::vector<Pending> pending_;  // ordered: plain messages and owned bodies
    std::function<void()> wake_;  // queueOutput()
    bool discarding_ = false;
    bool starved_ = false;  // discarding_ because the heap couldn't hold the line
    bool damaged_ = false;  // lineDamaged(): bytes of this line were lost
    TransportKind kind_ = TransportKind::Serial;
    ClientToken token_;  // from the last "auth" envelope; written under the API lock
    FileSession files_;
    size_t overflows_ = 0;
    size_t overruns_ = 0;
};

}  // namespace tesser
