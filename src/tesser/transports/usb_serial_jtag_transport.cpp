#include "tesser/transports/usb_serial_jtag_transport.h"

// Nested as in the header: ESP_IDF_VERSION_VAL isn't defined on Arduino.
#if defined(ESP_PLATFORM) && !defined(ARDUINO)
#if defined(SOC_USB_SERIAL_JTAG_SUPPORTED) && ESP_IDF_VERSION >= ESP_IDF_VERSION_VAL(5, 3, 0)

#include <stdio.h>

#include "driver/usb_serial_jtag.h"
#include "sdkconfig.h"
#include "tesser/transports/console_log.h"
#include "tesser/transports/line_reader.h"

namespace tesser {

namespace {
bool isConsolePort() {
#if defined(CONFIG_ESP_CONSOLE_USB_SERIAL_JTAG) && CONFIG_ESP_CONSOLE_USB_SERIAL_JTAG
    return true;
#elif defined(CONFIG_ESP_CONSOLE_SECONDARY_USB_SERIAL_JTAG) && CONFIG_ESP_CONSOLE_SECONDARY_USB_SERIAL_JTAG
    return true;
#else
    return false;
#endif
}
}  // namespace

UsbSerialJtagTransport::UsbSerialJtagTransport(Api& api)
    : line_(api, [this](const char* data, size_t len) { writeBounded(data, len); }) {}

UsbSerialJtagTransport::~UsbSerialJtagTransport() { end(); }

esp_err_t UsbSerialJtagTransport::begin(uint32_t stackSize, UBaseType_t priority, size_t rxBuffer) {
    if (task_) return ESP_ERR_INVALID_STATE;
    if (!usb_serial_jtag_is_driver_installed()) {
        // Bigger than the 256-byte defaults, so most reply pieces fit
        // without waiting for the host.
        usb_serial_jtag_driver_config_t config = {};
        config.tx_buffer_size = 1024;
        // The driver's interrupt drops packets, silently, when this is
        // full, and the port doesn't hold the host back: room for a whole
        // request line, so that a late reader loses nothing of it.
        config.rx_buffer_size = static_cast<uint32_t>(rxBuffer ? rxBuffer : line_.maxLine() + 256);
        esp_err_t err = usb_serial_jtag_driver_install(&config);
        if (err != ESP_OK) return err;
        installedByUs_ = true;
    }
    running_ = true;
    if (xTaskCreate(&UsbSerialJtagTransport::taskEntry, "tesser_usb", stackSize, this, priority, &task_) != pdPASS) {
        running_ = false;
        task_ = nullptr;
        if (installedByUs_) {
            usb_serial_jtag_driver_uninstall();
            installedByUs_ = false;
        }
        return ESP_ERR_NO_MEM;
    }
    // Keep ESP_LOG out of a streaming reply (console_log.h), unless
    // holdLogs() already installed it or another hook is there.
    consoleUsbServed(installLogHook());
    return ESP_OK;
}

void UsbSerialJtagTransport::end() {
    if (logJoined_) {
        consoleUsbServed(false);
        consoleLogLeave(line_);
        logJoined_ = false;
    }
    if (!task_) {
        if (installedByUs_) {
            usb_serial_jtag_driver_uninstall();
            installedByUs_ = false;
        }
        return;
    }
    running_ = false;
    // The task notices within one read timeout and deletes itself.
    while (task_) vTaskDelay(pdMS_TO_TICKS(10));
    if (installedByUs_) {
        usb_serial_jtag_driver_uninstall();
        installedByUs_ = false;
    }
}

void UsbSerialJtagTransport::holdLogs() { installLogHook(); }

bool UsbSerialJtagTransport::installLogHook() {
    if (logJoined_) return true;
    if (!isConsolePort()) return false;  // logs go elsewhere
    logJoined_ = consoleLogJoin(line_, [this](const char* data, size_t len) {
        if (consoleUsbServed()) {
            writeBounded(data, len);
        } else if (LineTransport::logFanoutCount() < 2) {
            // Before begin(), alone: through the console. With the UART's
            // line joined, its stdout copy reaches this port already.
            fwrite(data, 1, len, stdout);
            fflush(stdout);
        }
    });
    return logJoined_;
}

void UsbSerialJtagTransport::writeBounded(const char* data, size_t len) {
    if (!usb_serial_jtag_is_driver_installed()) return;
    while (len) {
        // The driver takes a write whole or not at all, and never one
        // larger than its ring: in pieces.
        size_t n = len < kWriteChunk ? len : kWriteChunk;
        TickType_t wait = stalled_ ? 0 : pdMS_TO_TICKS(kWriteTimeoutMs);
        if (usb_serial_jtag_write_bytes(data, n, wait) <= 0) {
            stalled_ = true;
            droppedWrites_ = droppedWrites_ + 1;
            line_.outputDropped();
            return;
        }
        stalled_ = false;
        data += n;
        len -= n;
    }
}

void UsbSerialJtagTransport::taskEntry(void* arg) {
    auto* self = static_cast<UsbSerialJtagTransport*>(arg);
    detail::readLineLoop(self->line_,
                         [self](char* buf, size_t max, uint32_t timeoutMs) -> size_t {
                             int n = usb_serial_jtag_read_bytes(buf, static_cast<uint32_t>(max),
                                                                pdMS_TO_TICKS(timeoutMs));
                             if (n <= 0) return 0;
                             self->stalled_ = false;  // a host that writes is there to read
                             return static_cast<size_t>(n);
                         },
                         self->running_);
    self->task_ = nullptr;
    vTaskDelete(nullptr);
}

}  // namespace tesser

#endif
#endif
