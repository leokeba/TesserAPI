#include "tesser/transports/console_log.h"

#if defined(ESP_PLATFORM) && !defined(ARDUINO)

#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>

#include "esp_log.h"

namespace tesser {
namespace {
int owners_ = 0;
bool installed_ = false;
vprintf_like_t previous_ = nullptr;
volatile bool usbServed_ = false;

int logHook(const char* fmt, va_list ap) {
    if (!installed_) return vprintf(fmt, ap);
    // Size the line, then format into a malloc'd buffer: no fixed buffer
    // on every logging task's stack, and a failure drops the line
    // (counted by LineTransport) instead of aborting.
    va_list copy;
    va_copy(copy, ap);
    int needed = vsnprintf(nullptr, 0, fmt, copy);
    va_end(copy);
    if (needed < 0) return needed;
    char* buf = static_cast<char*>(malloc(static_cast<size_t>(needed) + 1));
    if (!buf) {
        LineTransport::countDroppedLogBytesAll(static_cast<size_t>(needed));
        return needed;
    }
    vsnprintf(buf, static_cast<size_t>(needed) + 1, fmt, ap);
    LineTransport::deferLogAll(buf, static_cast<size_t>(needed));
    free(buf);
    return needed;
}
}  // namespace

bool consoleLogJoin(LineTransport& line, LineTransport::Output logOutput) {
    if (installed_) {
        line.logOutput(std::move(logOutput));
        if (!line.joinLogFanout()) return false;
        owners_++;
        return true;
    }
    vprintf_like_t previous = esp_log_set_vprintf(&logHook);
    if (previous != nullptr && previous != reinterpret_cast<vprintf_like_t>(&vprintf)) {
        // Someone else already hooked vprintf (TesserKIT's Log service
        // after a late begin(), say): leave their hook alone; holdLogs()
        // is the early call that makes them chain to this one instead.
        esp_log_set_vprintf(previous);
        return false;
    }
    previous_ = previous;
    line.logOutput(std::move(logOutput));
    line.joinLogFanout();  // the first line: there is room
    installed_ = true;
    owners_ = 1;
    return true;
}

void consoleLogLeave(LineTransport& line) {
    line.leaveLogFanout();
    if (--owners_ == 0 && installed_) {
        esp_log_set_vprintf(previous_);
        previous_ = nullptr;
        installed_ = false;
    }
}

void consoleUsbServed(bool served) { usbServed_ = served; }
bool consoleUsbServed() { return usbServed_; }

}  // namespace tesser

#endif
