#pragma once

// Shared ESP_LOG hook for the serial transports whose port is a console
// output (ESP-IDF only, not Arduino): UartTransport and, on chips that
// have the port, UsbSerialJtagTransport. The first console transport to
// join installs one vprintf hook that formats a log line once (malloc'd,
// no fixed buffer on every logging task's stack) and fans it out with
// LineTransport::deferLogAll(), so each joined line holds it while its
// own reply streams and writes it to its own port otherwise. The last
// transport to leave restores the previous hook.
//
// A transport joins only when its port is a console output (primary or
// secondary) and no foreign hook is already installed (holdLogs() early,
// before another hook such as TesserKIT's Log service, whose hook chains
// to this one). Its `logOutput` writes to its own port's driver, falling
// back to stdout while that driver is not installed yet -- so lines
// logged before begin() still reach the console, possibly on both
// ports; once installed, each port gets exactly one copy.
#if defined(ESP_PLATFORM) && !defined(ARDUINO)

#include "tesser/line_transport.h"

namespace tesser {

// Joins `line` to the log fan-out, setting its `logOutput` to `logOutput`.
// Returns whether the line joined (the hook is ours, or now is).
bool consoleLogJoin(LineTransport& line, LineTransport::Output logOutput);
// Leaves the fan-out; restores the previous hook when the last line
// leaves. Only call for a line that joined (consoleLogJoin() returned
// true); the transports remember that.
void consoleLogLeave(LineTransport& line);

}  // namespace tesser

#endif
