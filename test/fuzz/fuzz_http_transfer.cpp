// HTTP file transfers as HttpServer drives them (docs/DESIGN.md sections
// 10.2 and 4.6): the platform-independent half -- FileTransfer over the host
// tests' file fixture -- with a request's body as a byte stream split at
// random points into reads. An upload announces a size (Content-Length) and
// a filename (?filename=, decoded but otherwise unchecked), and its body is
// written in the pieces the plan picks: slow, a byte at a time; truncated,
// fewer bytes than announced at finish(), more than announced, or the client
// gone mid-body -- the transfer destroyed without finish(), as receiveFile()'s
// ESP_FAIL leaves it. A download is read in pieces of a size of its own, as
// sendFile()'s kFileChunk loop reads. Stateful: the records share one tree,
// so one record's abort or takeover meets the next record's open, and the
// API's claim on the path is checked across them. Every reply written is
// JSON; expected()/received()/active() agree with the calls that ran.
#include "fuzz_common.h"

#include <stdint.h>

#include <memory>
#include <new>
#include <string>
#include <vector>

#include "file_cases.h"
#include "tesser/file.h"

namespace {

using tesser::Client;
using tesser::FileTransfer;
using tesser::Status;
using tesser::TransportKind;

// The fixture's file nodes (test/file_cases.h): /sys/firmware takes uploads
// (at most 64 bytes, an image of at least 4, admin), /sys/coredump serves
// downloads of what was uploaded (its source is ram.data at the open),
// /sys/config is a text file. A path's trailing slash is the same path
// (FileTransfer::open() strips it), so it claims the same transfer.
constexpr size_t kNodes = 3;
constexpr uint8_t kCoredump = 1;  // the download node whose source is known
std::string nodePath(uint8_t node, bool slash) {
    static const char* paths[kNodes] = {"/sys/firmware", "/sys/coredump", "/sys/config"};
    std::string path = node < kNodes ? paths[node] : paths[0];
    if (slash) path += '/';
    return path;
}

// A client at a level: an HTTP client carries the transport and its token's
// level (Api::authenticate() gives the rest); an authenticated client
// without one has full access (Client::level()).
Client clientAt(uint8_t level) {
    Client c;
    c.transport = TransportKind::Http;
    if (level == 1) {
        c.authenticated = true;
        c.access = tesser::Access::User;
    } else if (level >= 2) {
        c.authenticated = true;
    }
    return c;
}

// FileTransfer has virtuals (TransferHolder) and a non-virtual destructor:
// the library keeps it on the stack and never deletes it through the base.
// The harness ends one where a vanished client's request ends, so it frees
// it the same way -- the concrete destructor, named in full (clang's
// -Wdelete-non-abstract-non-virtual-dtor accepts the qualified call), then
// the memory.
void destroyTransfer(FileTransfer* p) {
    p->tesser::FileTransfer::~FileTransfer();
    ::operator delete(p);
}
using TransferPtr = std::unique_ptr<FileTransfer, void (*)(FileTransfer*)>;
TransferPtr newTransfer(tesser::Api& api) {
    return TransferPtr(new FileTransfer(api, FileTransfer::Remotes::Wait), destroyTransfer);
}

// One plan step: a call on the transfer, as the pieces of a request arrive.
enum : uint8_t {
    kWrite = 1,     // u16 length: the body's next bytes, clamped to its end
    kWriteAll = 2,  // the rest of the body, in one call
    kFinish = 3,    // finish(): ok only when every announced byte arrived
    kCancel = 4,    // cancel(): ends the transfer, writes nothing
    kVanish = 5,    // the client went away: destroy the transfer, end the record
    kTakeover = 6,  // a second transfer opens the same path: busy while open
    kRead = 7,      // download: u8 cap + 1: read up to that many bytes
    kArm = 8,       // u16 when: the sink fails -- that write's number, or
                    // 0xFFFF its finish(); disarmed when the record ends
};
constexpr uint16_t kArmFinish = 0xFFFF;
constexpr size_t kReadCap = 256;  // the largest cap kRead asks for
constexpr int kMaxRecords = 64;   // bounded work per input

// The input reader: every read is bounds-checked, so a truncated input ends
// the harness's work where it was cut (libFuzzer cuts inputs at random
// points, as a client's body can be cut).
struct Reader {
    const uint8_t* p;
    size_t n;
    size_t at = 0;

    bool left(size_t k) const { return n - at >= k; }
    bool u8(uint8_t& out) {
        if (!left(1)) return false;
        out = p[at++];
        return true;
    }
    bool u16(uint16_t& out) {
        if (!left(2)) return false;
        out = static_cast<uint16_t>(p[at] | (p[at + 1] << 8));
        at += 2;
        return true;
    }
    bool u32(uint32_t& out) {
        if (!left(4)) return false;
        out = static_cast<uint32_t>(p[at]) | (static_cast<uint32_t>(p[at + 1]) << 8) |
              (static_cast<uint32_t>(p[at + 2]) << 16) | (static_cast<uint32_t>(p[at + 3]) << 24);
        at += 4;
        return true;
    }
    bool str(std::string& out) {
        uint8_t len;
        if (!u8(len) || !left(len)) return false;
        out.assign(reinterpret_cast<const char*>(p) + at, len);
        at += len;
        return true;
    }
    bool blob(std::string& out) {
        uint16_t len;
        if (!u16(len) || !left(len)) return false;
        out.assign(reinterpret_cast<const char*>(p) + at, len);
        at += len;
        return true;
    }
};

// An HTTP reply is one JSON value: writeError()'s object, or a finish's body.
void checkReply(const tesser::StringReply& reply, const char* what) {
    if (reply.body.empty()) return;
    JsonDocument doc;
    DeserializationError err = tesser::parseJson(doc, reply.body, tesser::kWrittenNesting);
    if (err) fuzz::fail(what, std::string("reply is not JSON: ") + reply.body);
    if (reply.status == Status::Ok) return;
    if (!doc.is<JsonObject>() || !doc["error"].is<const char*>())
        fuzz::fail(what, std::string("a failed reply names no error: ") + reply.body);
}

// One record's state as the harness believes it: `open` while a sink or a
// source is, `announced` the size the request carried, `sent` the bytes the
// writes took. Every call is checked against it, against the transfer's own
// bookkeeping, and against the API's claim on the path.
struct Record {
    bool open = false;
    uint64_t announced = 0;
    uint64_t sent = 0;
    size_t cursor = 0;  // the body's next byte
};

void checkState(const Record& r, const FileTransfer& t, const tesser::Api& api, const char* what) {
    if (r.open) {
        if (!t.active()) fuzz::fail(what, "an open transfer is not active");
        if (t.expected() != r.announced) fuzz::fail(what, "expected() is not the announced size");
        if (t.received() != r.sent) fuzz::fail(what, "received() is not what the writes took");
        if (!api.transferring()) fuzz::fail(what, "the API does not know an open transfer");
    } else {
        if (t.active()) fuzz::fail(what, "an ended transfer is still active");
        if (api.transferring()) fuzz::fail(what, "the API holds a claim no transfer holds");
    }
}

// The fixture's sink, armed or not, is put back between records: an armed
// failure would otherwise land in the next record's upload.
struct Disarm {
    file_cases::Ram& ram;
    ~Disarm() {
        ram.failAt = -1;
        ram.failFinish = false;
    }
};

void runUpload(Reader& in, file_cases::Fixture& f) {
    uint8_t node = 0, level = 0, slash = 0;
    uint32_t size = 0;
    std::string name, body;
    if (!in.u8(node) || !in.u8(level) || !in.u8(slash) || !in.u32(size) || !in.str(name) || !in.blob(body))
        return;  // the input ends here: nothing more to drive
    std::string path = nodePath(node, slash != 0);
    Client client = clientAt(level);
    Disarm disarm{f.ram};
    TransferPtr owned = newTransfer(f.api);
    FileTransfer& t = *owned;
    Record r;
    r.announced = size;

    tesser::StringReply reply;
    FileTransfer::Open o = t.openUpload(path, client, size, reply, name);
    checkReply(reply, "an upload's open");
    if (o == FileTransfer::Open::Ok) {
        r.open = true;
        if (t.expected() != size || t.received() != 0) fuzz::fail("an open upload's counts", path);
    } else if (t.active()) {
        fuzz::fail("a refused upload is active", path);
    }
    checkState(r, t, f.api, "an upload's open");

    uint8_t op;
    while (in.u8(op)) {
        switch (op) {
            case kWrite: {
                uint16_t len;
                if (!in.u16(len)) return;
                size_t take = len < body.size() - r.cursor ? len : body.size() - r.cursor;
                r.cursor += take;
                tesser::StringReply wr;
                bool ok = t.write(reinterpret_cast<const uint8_t*>(body.data()) + (r.cursor - take), take, wr);
                checkReply(wr, "an upload's write");
                if (ok) {
                    r.sent += take;
                    // A write past an announced size is refused (TooLarge):
                    // what the transfer took never passes it. An announced
                    // size of 0 means no size was announced, and a text
                    // node's sink then grows as the bytes come (its own
                    // heap check bounds it), so there is nothing to pin.
                    if (r.announced && r.sent > r.announced)
                        fuzz::fail("more bytes than announced were taken", path);
                } else {
                    r.open = false;  // the overflow or the sink closed it
                }
                checkState(r, t, f.api, "an upload's write");
                break;
            }
            case kWriteAll: {
                size_t take = body.size() - r.cursor;
                r.cursor += take;
                tesser::StringReply wr;
                bool ok = t.write(reinterpret_cast<const uint8_t*>(body.data()) + (r.cursor - take), take, wr);
                checkReply(wr, "an upload's write");
                if (ok) {
                    r.sent += take;
                    if (r.announced && r.sent > r.announced)
                        fuzz::fail("more bytes than announced were taken", path);
                } else {
                    r.open = false;
                }
                checkState(r, t, f.api, "an upload's write");
                break;
            }
            case kFinish: {
                bool wasOpen = r.open;
                uint64_t sent = r.sent;
                tesser::StringReply fr;
                t.finish(fr);
                checkReply(fr, "an upload's finish");
                if (fr.status == Status::Ok && !(wasOpen && sent == r.announced))
                    fuzz::fail("an upload finished ok without every announced byte", path);
                r.open = false;
                checkState(r, t, f.api, "an upload's finish");
                break;
            }
            case kCancel: {
                tesser::StringReply cr;
                t.cancel();
                if (!cr.body.empty()) fuzz::fail("a cancel wrote a reply", path);
                r.open = false;
                checkState(r, t, f.api, "an upload's cancel");
                break;
            }
            case kVanish:
                // The client went away mid-body: the transfer is destroyed
                // without finish(), its sink aborted (receiveFile()'s
                // ESP_FAIL leaves it so). The record ends here.
                owned.reset();
                if (f.api.transferring()) fuzz::fail("a vanished transfer still holds its claim", path);
                return;
            case kTakeover: {
                bool wasOpen = r.open;
                {
                    TransferPtr other = newTransfer(f.api);
                    tesser::StringReply tr;
                    FileTransfer::Open oo = other->openUpload(path, client, size, tr, name);
                    checkReply(tr, "a takeover's open");
                    if (wasOpen) {
                        // One transfer per path at a time: the second hears busy
                        // (Reason::TransferBusy), and the first goes on.
                        if (oo != FileTransfer::Open::Failed || tr.status != Status::Busy)
                            fuzz::fail("a takeover of an open transfer was not refused busy", path);
                        JsonDocument doc;
                        // DeserializationError is true on an error.
                        if (tesser::parseJson(doc, tr.body, tesser::kWrittenNesting) ||
                            !doc["reason"].is<const char*>() ||
                            doc["reason"].as<std::string>() != "transfer_busy")
                            fuzz::fail("a takeover's refusal does not say transfer_busy", path + " / " + tr.body);
                        if (other->active()) fuzz::fail("a refused takeover is active", path);
                    } else if (oo == FileTransfer::Open::Ok && !other->active()) {
                        fuzz::fail("a takeover that opened is not active", path);
                    }
                }  // the takeover ends here: its claim released, its sink aborted
                checkState(r, t, f.api, "a takeover");
                break;
            }
            case kArm: {
                uint16_t when;
                if (!in.u16(when)) return;
                if (when == kArmFinish) {
                    f.ram.failFinish = true;
                } else {
                    f.ram.failAt = when;
                }
                break;
            }
            default:
                break;  // a download's step, or noise: nothing to do on an upload
            }
    }
    owned.reset();
    if (f.api.transferring()) fuzz::fail("a transfer outlived its record", path);
}

void runDownload(Reader& in, file_cases::Fixture& f) {
    uint8_t node = 0, level = 0, slash = 0;
    std::string name;
    if (!in.u8(node) || !in.u8(level) || !in.u8(slash) || !in.str(name)) return;
    std::string path = nodePath(node, slash != 0);
    Client client = clientAt(level);
    TransferPtr owned = newTransfer(f.api);
    FileTransfer& t = *owned;
    Record r;

    // The coredump's source is ram.data at the open: what the reads must
    // give back, byte for byte, when they run to the end.
    std::string snapshot;
    bool known = node == kCoredump;
    tesser::StringReply reply;
    FileTransfer::Open o = t.openDownload(path, client, reply, name);
    checkReply(reply, "a download's open");
    if (o == FileTransfer::Open::Ok) {
        r.open = true;
        if (known) {
            snapshot = f.ram.data;
            if (t.size() != -1) fuzz::fail("the coredump's size is not unknown", path);
        }
    } else if (t.active()) {
        fuzz::fail("a refused download is active", path);
    }
    checkState(r, t, f.api, "a download's open");

    uint8_t op;
    std::vector<uint8_t> buf(kReadCap);
    std::string collected;
    while (in.u8(op)) {
        switch (op) {
            case kRead: {
                uint8_t capByte;
                if (!in.u8(capByte)) return;
                size_t cap = static_cast<size_t>(capByte) + 1;
                int n = t.read(buf.data(), cap);
                if (!r.open) {
                    // Ended (its end or an error closed it): every read after
                    // one is -1, the source gone.
                    if (n != -1) fuzz::fail("a read after the end did not fail", path);
                    break;
                }
                if (n < -1 || static_cast<size_t>(n) > cap) fuzz::fail("a read out of its cap", path);
                if (n > 0) {
                    if (known) {
                        // The fixture's source gives min(cap, what is left).
                        size_t left = snapshot.size() - collected.size();
                        size_t want = left < cap ? left : cap;
                        if (static_cast<size_t>(n) != want) fuzz::fail("a read did not give the source's bytes", path);
                    }
                    collected.append(reinterpret_cast<char*>(buf.data()), static_cast<size_t>(n));
                } else {
                    r.open = false;  // 0: the end; -1: an error. Both close it.
                    if (known) {
                        if (n < 0) fuzz::fail("the fixture's source errored", path);
                        if (collected != snapshot) fuzz::fail("a download's bytes are not the source", path);
                    }
                }
                checkState(r, t, f.api, "a download's read");
                break;
            }
            case kTakeover: {
                bool wasOpen = r.open;
                {
                    TransferPtr other = newTransfer(f.api);
                    tesser::StringReply tr;
                    FileTransfer::Open oo = other->openDownload(path, client, tr, name);
                    checkReply(tr, "a takeover's open");
                    if (wasOpen) {
                        if (oo != FileTransfer::Open::Failed || tr.status != Status::Busy)
                            fuzz::fail("a takeover of an open download was not refused busy", path);
                        if (other->active()) fuzz::fail("a refused takeover is active", path);
                    }
                }  // the takeover ends here: its claim released, its source closed
                checkState(r, t, f.api, "a takeover");
                break;
            }
            default:
                break;  // an upload's step, or noise: nothing to do on a download
            }
    }
    owned.reset();
    if (f.api.transferring()) fuzz::fail("a transfer outlived its record", path);
}

}  // namespace

extern "C" int LLVMFuzzerTestOneInput(const uint8_t* data, size_t size) {
    file_cases::Fixture f;
    Reader in{data, size};
    uint8_t kind;
    for (int rec = 0; rec < kMaxRecords && in.u8(kind); rec++) {
        if (kind == 'U')
            runUpload(in, f);
        else if (kind == 'D')
            runDownload(in, f);
        // Another kind: a record the harness does not know, skipped as the
        // server skips what it does not serve.
    }
    return 0;
}