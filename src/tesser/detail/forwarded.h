// A forwarded request's detached reply and pending slot, shared by the
// call's two handlers: answered once, by whichever runs. If the endpoint
// drops the call without running either (the node or the endpoint
// destroyed), the last copy to go answers it, so the client hears and the
// slot comes back.
#pragma once

#include <atomic>
#include <string>

#include "tesser/api.h"
#include "tesser/call.h"

namespace tesser {
namespace detail {

class Forwarded {
public:
    Forwarded(Reply* detached, Api* api, std::string path) : detached_(detached), api_(api), path_(std::move(path)) {}
    ~Forwarded() { fail(Status::Internal, Reason::None, "the call to the remote node was dropped"); }
    Forwarded(const Forwarded&) = delete;
    Forwarded& operator=(const Forwarded&) = delete;

    // The reply, once: null if it went already. finish() after writing.
    Reply* take() { return answered_.exchange(true) ? nullptr : detached_; }
    void finish() {
        if (finished_.exchange(true)) return;
        detached_->release();
        api_->pendingDone();
    }
    // Releases the reply without writing: the client is gone (dropSubscriber).
    void cancel() {
        if (!take()) return;
        finish();
    }
    void fail(Status s, Reason reason, const char* message) {
        Reply* r = take();
        if (!r) return;
        writeError(*r, s, reason, path_, message);
        finish();
    }

private:
    Reply* detached_;
    Api* api_;
    std::string path_;
    std::atomic<bool> answered_{false};
    std::atomic<bool> finished_{false};
};

}  // namespace detail
}  // namespace tesser
