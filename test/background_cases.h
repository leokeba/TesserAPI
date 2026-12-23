// Shared helper for cases that queue work on the background task
// (tesser::background()). No cases of its own: lock_cases.h and
// upload_cases.h include this, rather than each keeping a copy of the
// sentinel drain.
#pragma once

#include <atomic>
#include <chrono>
#include <thread>

#include "check.h"
#include "tesser/platform.h"

namespace background_cases {

// Wait until every background job posted so far has finished: a sentinel
// behind them in the FIFO queue, waited for. Waiting for a reply's
// delivery is not enough -- Pending::finish() calls pendingDone() after
// releasing the reply, so the job can still be running when the test
// returns and its Api is destroyed. The background queue is FIFO, so
// waiting for the sentinel gives a happens-before edge from all those
// jobs, and later tests reusing this case's stack or heap slots do not
// race the still-running background thread in TSan. A full queue refuses
// the post, so retry until the sentinel is actually queued.
inline void drainBackground() {
    std::atomic<bool> drained{false};
    while (!tesser::background([&] { drained.store(true); })) std::this_thread::sleep_for(std::chrono::milliseconds(1));
    for (int i = 0; i < 10000 && !drained.load(); i++) std::this_thread::sleep_for(std::chrono::milliseconds(1));
    CHECK(drained.load());
}

}  // namespace background_cases
