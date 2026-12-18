#pragma once

#include <stddef.h>
#include <stdint.h>

#include <atomic>
#include <functional>
#include <memory>
#include <string>
#include <string_view>

#include <ArduinoJson.h>

#include "tesser/request.h"

namespace tesser {

class Api;

// How an Upload runs (docs/DESIGN.md section 4.6).
struct UploadOptions {
    // The name the upload goes under, as a client's (FileRequest::filename).
    std::string filename;
    // The access the upload carries: the node's own, admin, by default.
    // Below a remote node it is the most the peer grants, as for a gateway's
    // client (docs/DESIGN.md section 13.1); the peer must still take this
    // node's requests (paired, or open).
    Access access = Access::Admin;
    // Runs each step of the upload, one at a time, in order: null is
    // tesser::background(). False if it can't take the step, which then runs
    // in the calling task.
    std::function<bool(std::function<void()>)> post;
    // A chunk refused busy (short of memory or of room in a queue, here or
    // at the peer) is read and sent again from where the file node got to,
    // up to `retries` times in a row, after `retryMs`, doubled each time.
    // The wait is a sleep in the step's task.
    uint8_t retries = 4;
    uint32_t retryMs = 250;
};

// An upload the device starts itself (docs/DESIGN.md section 4.6): `size`
// bytes of a local source, read a chunk at a time, to a file node of this
// tree or below a remote node (relayed to the peer, section 14), as a client
// would upload them. It runs in steps posted to the background task
// (UploadOptions::post), never holding the API lock across I/O: each step
// reads one chunk of the source and hands it on, to the file node's sink or
// to the relay, whose reply posts the next step. A file node's handler runs
// under the API lock, as for any transfer, and start() only posts the first
// step, so an action may start an upload under the lock. The API, and the
// remote node a relayed upload goes through, must outlive the upload.
// Local paths transfer like any client's, one per path; below a remote node
// the relay's rules apply: the peer's chunks, its timeouts and retries, one
// transfer per peer, the byte budget, Api::transferring() and the takeover
// after Config::transferIdleMs. Driven from one task; acknowledged() and
// active() from any.
class Upload {
public:
    // Reads up to `cap` bytes of the content at `offset` into `buf`: the
    // count read, at least 1, or 0 or less if it can't (the upload fails).
    // Called in the step's task, outside the API lock, one call at a time.
    // Offsets increase, except that a chunk refused busy is read again from
    // where the file node got to, so the source must read at any offset
    // (a partition, a file).
    using Source = std::function<int(uint64_t offset, uint8_t* buf, size_t cap)>;
    // The end: Status::Ok with the upload's reply (what the file node's sink
    // wrote; null by default), or the error, with its body (error, reason,
    // path, message: under the local path). Once, in the step's task,
    // unless the upload was cancelled.
    using Done = std::function<void(Status status, JsonVariantConst body)>;

    explicit Upload(Api& api);
    // Cancels an upload still running (cancel()).
    ~Upload();
    Upload(const Upload&) = delete;
    Upload& operator=(const Upload&) = delete;

    // Starts uploading `size` bytes from `source` to the file node at `path`.
    // Every outcome comes through `done`, opening errors too (not_found,
    // not_allowed, too_large, busy with transfer_busy for a path or peer
    // already transferring). False, without calling `done`, if this upload
    // is still running or `source` is empty.
    bool start(std::string_view path, uint64_t size, Source source, Done done,
               UploadOptions options = UploadOptions());
    // Ends a running upload: no more chunks go, and `done` isn't called
    // (unless another task is already calling it). A local file node's sink
    // is destroyed without finish(): aborted. A relayed upload is let go
    // here at once, and by the peer when it has been idle for the peer's
    // Config::transferIdleMs, or at this node's next transfer to it, as for
    // a relayed upload whose client went away (section 14). True if it was
    // running.
    bool cancel();
    // Started, and not yet ended or cancelled.
    bool active() const;
    // The bytes announced, and those the file node has acknowledged (for a
    // relayed upload, the peer's `received`).
    uint64_t size() const;
    uint64_t acknowledged() const;

private:
    struct State;
    Api& api_;
    std::shared_ptr<State> state_;
};

}  // namespace tesser
