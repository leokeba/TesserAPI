#pragma once

// ESP-IDF only, on chips with a USB-Serial-JTAG port (S3, C3) and ESP-IDF
// 5.1 or later: JSON envelopes over the chip's own USB port, one per
// line, on the same LineTransport as UartTransport. Opening or closing
// the host port does not reset the board (unlike a UART auto-reset
// circuit), and the same port flashes firmware over JTAG.
//
// Compiles to nothing elsewhere, so an application that does not use it
// links nothing of it. The reader task is the shared polling loop
// (line_reader.h): block for one byte, drain what is buffered, tick the
// line on a timeout.
//
// Writes are bounded: nobody may be listening, or a host may not read,
// and the driver then takes the timeout rather than the write -- the
// rest of the output call is dropped and droppedWrites() counts it, so
// no lock (output, API or a logging task's) is held without bound.
#if defined(ESP_PLATFORM) && !defined(ARDUINO)

#include "esp_idf_version.h"
#include "soc/soc_caps.h"

#if defined(SOC_USB_SERIAL_JTAG_SUPPORTED) && ESP_IDF_VERSION >= ESP_IDF_VERSION_VAL(5, 1, 0)

#include "esp_err.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "tesser/line_transport.h"

namespace tesser {

class UsbSerialJtagTransport {
public:
    explicit UsbSerialJtagTransport(Api& api);
    ~UsbSerialJtagTransport();

    // Installs the USB-Serial-JTAG driver if nobody did, then starts the
    // reader task. Handlers run in that task, under the API lock.
    // Stack stays at the UART transport's 6144.
    esp_err_t begin(uint32_t stackSize = 6144, UBaseType_t priority = 5);
    void end();

    // When the USB port is a console output (primary or secondary),
    // installs the shared ESP_LOG hook that keeps log output out of a
    // streaming reply, before begin() -- and before anything else
    // installs its own hook. begin() installs it itself only when no
    // other hook is there. Idempotent; end() restores the previous hook.
    void holdLogs();

    LineTransport& lines() { return line_; }
    // Output calls that did not finish within kWriteTimeoutMs because
    // no host was reading: the rest of the call was dropped.
    uint32_t droppedWrites() const { return droppedWrites_; }
    // Per output call, not per reply: a streaming reply is many calls.
    // writeBounded() retries until the deadline, so a host that reads
    // normally never sees a drop; a host that never reads costs at
    // most this much per call.
    static constexpr uint32_t kWriteTimeoutMs = 50;

private:
    static void taskEntry(void* arg);
    void writeBounded(const char* data, size_t len);
    bool installLogHook();

    LineTransport line_;
    TaskHandle_t task_ = nullptr;
    volatile uint32_t droppedWrites_ = 0;
    volatile bool running_ = false;
    bool installedByUs_ = false;
    bool logJoined_ = false;
};

}  // namespace tesser

#endif
#endif
