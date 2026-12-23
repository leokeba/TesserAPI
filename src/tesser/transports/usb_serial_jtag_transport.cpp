#include "tesser/transports/usb_serial_jtag_transport.h"

#if defined(ESP_PLATFORM) && !defined(ARDUINO) && defined(SOC_USB_SERIAL_JTAG_SUPPORTED) && \
    ESP_IDF_VERSION >= ESP_IDF_VERSION_VAL(5, 1, 0)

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

esp_err_t UsbSerialJtagTransport::begin(uint32_t stackSize, UBaseType_t priority) {
    if (task_) return ESP_ERR_INVALID_STATE;
    if (!usb_serial_jtag_is_driver_installed()) {
        // Bigger than the 256-byte defaults: a reply piece larger than
        // the ring would otherwise wait on the host for every piece.
        usb_serial_jtag_driver_config_t config = {.tx_buffer_size = 1024, .rx_buffer_size = 1024};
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
    installLogHook();
    return ESP_OK;
}

void UsbSerialJtagTransport::end() {
    if (logJoined_) {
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
    logJoined_ = consoleLogJoin(line_, [](const char* data, size_t len) {
        if (usb_serial_jtag_is_driver_installed()) {
            usb_serial_jtag_write_bytes(data, len, pdMS_TO_TICKS(kWriteTimeoutMs));
        } else {
            // Before begin(): the console driver reaches this port, and
            // a reply cannot stream yet, so interleaving is harmless.
            fwrite(data, 1, len, stdout);
            fflush(stdout);
        }
    });
    return logJoined_;
}

void UsbSerialJtagTransport::writeBounded(const char* data, size_t len) {
    if (!usb_serial_jtag_is_driver_installed()) return;
    // Retry until the deadline: one write_bytes() call stops at a full
    // ring, and dropping the rest of a piece on every full ring garbles
    // a streaming reply. The deadline bounds the wait when no host
    // reads, so the caller never blocks without limit.
    TickType_t end = xTaskGetTickCount() + pdMS_TO_TICKS(kWriteTimeoutMs);
    size_t sent = 0;
    while (sent < len && static_cast<TickType_t>(end - xTaskGetTickCount()) > 0) {
        TickType_t remain = static_cast<TickType_t>(end - xTaskGetTickCount());
        int n = usb_serial_jtag_write_bytes(data + sent, len - sent, remain);
        if (n > 0) sent += static_cast<size_t>(n);
    }
    if (sent < len) droppedWrites_ = droppedWrites_ + 1;
}

void UsbSerialJtagTransport::taskEntry(void* arg) {
    auto* self = static_cast<UsbSerialJtagTransport*>(arg);
    detail::readLineLoop(self->line_,
                         [](char* buf, size_t max, uint32_t timeoutMs) -> size_t {
                             int n = usb_serial_jtag_read_bytes(buf, static_cast<uint32_t>(max),
                                                                pdMS_TO_TICKS(timeoutMs));
                             return n > 0 ? static_cast<size_t>(n) : 0;
                         },
                         self->running_);
    self->task_ = nullptr;
    vTaskDelete(nullptr);
}

}  // namespace tesser

#endif
