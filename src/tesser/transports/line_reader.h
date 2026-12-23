#pragma once

// The polling reader loop for a LineTransport, shared by the transports
// with a byte source that has no event queue: the UART transport's
// fallback path and the USB-Serial-JTAG transport. `read` blocks at
// most `timeoutMs` for the first byte, then is called with a 0 timeout
// to drain what is already buffered; a timeout ticks the line, so an
// idle file transfer expires (docs/DESIGN.md, abandoned transfers)
// without waiting for a next request. Runs until `running` goes false.

#include <cstddef>
#include <cstdint>
#include <functional>

#include "tesser/line_transport.h"

namespace tesser {
namespace detail {

inline void readLineLoop(LineTransport& line,
                         const std::function<size_t(char* buf, size_t max, uint32_t timeoutMs)>& read,
                         volatile bool& running, uint32_t timeoutMs = 50) {
    char buf[128];
    while (running) {
        // Block for the first byte only, then drain what's already
        // buffered: asking for a full buffer would add the timeout to
        // every request.
        size_t n = read(buf, 1, timeoutMs);
        if (n == 0) {
            line.tick(millis32());
            continue;
        }
        line.feed(buf, n);
        while (size_t chunk = read(buf, sizeof(buf), 0)) {
            line.feed(buf, chunk);
        }
    }
}

}  // namespace detail
}  // namespace tesser
