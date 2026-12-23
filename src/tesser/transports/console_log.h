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
// to this one).
//
// stdout reaches both the primary console and a secondary USB one, so who
// writes where depends on what is served: until the USB transport runs,
// the UART's line writes stdout for both ports (an application that never
// starts the USB transport keeps its USB console); from then on each line
// writes its own port's driver. When only the USB transport is used, logs
// go to USB alone once it runs.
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

// Whether the USB transport writes the USB console's copy itself; set by
// its begin() and end().
void consoleUsbServed(bool served);
bool consoleUsbServed();

}  // namespace tesser

#endif
