#pragma once

// ESP-IDF only: JSON envelopes over a UART, one per line. On Arduino, use
// StreamTransport with Serial instead.
//
// 32-bit length audit (2026-12-10): reads are capped at the 128-byte buffer,
// and every uart_read_bytes count is checked > 0 before its size_t cast.
// Safe.
#if defined(ESP_PLATFORM) && !defined(ARDUINO)

#include "driver/uart.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "tesser/line_transport.h"

namespace tesser {

class UartTransport {
public:
    explicit UartTransport(Api& api, uart_port_t port = UART_NUM_0);
    ~UartTransport();

    // Installs the UART driver if nobody did (with `rxBuffer` bytes of
    // receive buffer and an event queue), then starts the reader task.
    // Handlers run in that task, under the API lock. With the driver
    // installed here, bytes lost on the way in (the hardware FIFO overflowing
    // while flash writes stall the UART interrupt, or the buffer full) are
    // noticed: the line is answered busy (line_overrun) rather than parsed,
    // and overruns() counts them. A driver installed elsewhere gives no events.
    // The stack stays at the original 6144. At idle it uses about 636 B (the
    // 2026-12-06/07 census), but the transfers suite's settings restore — which
    // applies the whole settings tree in this task — overflowed a 4608 B build:
    // the canary caught it (core dump, task tesser_uart, backtrace smashed; the
    // dump's ELF has since been overwritten, so its exact used-at-panic count
    // can't be re-derived). The same restore on 6144 B does not crash across
    // the suites and the 2026-12-07 nightly, so the deep path is board-state
    // dependent and its true peak stays unmeasured from outside; 6144 is the
    // size those runs have carried without overflow.
    esp_err_t begin(uint32_t stackSize = 6144, UBaseType_t priority = 5, int rxBuffer = 2048);
    void end();

    // When this port is the console, installs the shared ESP_LOG hook
    // (console_log.h) that keeps log output out of a streaming reply,
    // before begin() -- and before anything else installs its own hook,
    // such as TesserKIT's Log service, whose hook chains to this one.
    // begin() installs the hook itself only when no other hook is there;
    // call holdLogs() early when another hook will be installed after
    // it. Idempotent; end() restores the previous hook. A second console
    // port (USB-Serial-JTAG) joins the same hook and fan-out.
    void holdLogs();

    LineTransport& lines() { return line_; }
    // UART overflows (FIFO or buffer) and frame or parity errors seen.
    uint32_t overruns() const { return overruns_; }

private:
    static void taskEntry(void* arg);
    void drain();
    // Joins the shared ESP_LOG hook (console_log.h), unless the port
    // isn't the console, this transport already joined or another hook
    // is already installed (in which case that hook is left alone).
    // Returns whether this transport joined.
    bool installLogHook();

    uart_port_t port_;
    LineTransport line_;
    TaskHandle_t task_ = nullptr;
    QueueHandle_t events_ = nullptr;
    volatile uint32_t overruns_ = 0;
    volatile bool running_ = false;
    bool logJoined_ = false;
};

}  // namespace tesser

#endif
