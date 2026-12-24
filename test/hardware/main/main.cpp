// On-target test for TesserAPI. Needs a single board.
//
// 1. Runs the core test cases (shared with the host tests) on the chip:
//    real compiler, no exceptions, no RTTI, real heap.
// 2. Measures heap per node, request latency and heap stability.
// 3. Serves a demo API over UART0 (test/e2e_serial.py), HTTP when
//    test/secrets.h provides Wi-Fi credentials (test/e2e_http.py), and NowTP
//    (test/e2e_nowtp.py, two boards).
//
// Results are printed as "PASS <name>" / "FAIL <name>: ..." lines followed by
// "DONE pass=<n> fail=<n>", then "MEM ..." / "PERF ..." lines and "SERVING".
#include <stdio.h>

#include "core_cases.h"
#include "datagram_cases.h"
#include "subscription_cases.h"
#include "persistence_cases.h"
#include "list_cases.h"
#include "remote_cases.h"
#include "client_cases.h"
#include "access_cases.h"
#include "stream_cases.h"
#include "housekeeping_cases.h"
#include "action_cases.h"
#include "array_cases.h"
#include "keyed_cases.h"
#include "file_cases.h"
#include "file_envelope_cases.h"
#include "validate_cases.h"
#include "wildcard_cases.h"
#include "stream_sub_cases.h"
#include "udp_cases.h"
#include "ceiling_cases.h"
#include "protocol_cases.h"
#include "link_failure_cases.h"
#include "budget_cases.h"
#include "lock_cases.h"
#include "storage_cases.h"
#include "esp_chip_info.h"
#include "esp_heap_caps.h"
#include "esp_idf_version.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "soc/soc_caps.h"
#include "freertos/task.h"

void startNetwork(tesser::Api& api);

#ifdef PROBE_LOGGER
// For test/probe_uart_log.py: one ESP_LOGW line every 100 ms, on the
// console UART, while serial clients read.
void loggerTask(void*) {
    uint32_t n = 0;
    while (true) {
        ESP_LOGW("probe", "logger tick %u", n++);
        vTaskDelay(pdMS_TO_TICKS(100));
    }
}
#endif

namespace {

size_t freeHeap() { return heap_caps_get_free_size(MALLOC_CAP_8BIT); }

constexpr int kNodes = 100;
char g_names[kNodes][8];
int g_ints[kNodes];

void measureNodes() {
    for (int i = 0; i < kNodes; i++) snprintf(g_names[i], sizeof(g_names[i]), "n%d", i);

    size_t h0 = freeHeap();
    auto* api = new tesser::Api();
    size_t h1 = freeHeap();
    for (int i = 0; i < kNodes; i++) api->value(g_names[i], g_ints[i]);
    size_t h2 = freeHeap();
    delete api;

    api = new tesser::Api();
    size_t h3 = freeHeap();
    for (int i = 0; i < kNodes; i++) {
        int* p = &g_ints[i];
        api->value(
            g_names[i], [p] { return *p; }, [p](int v) { *p = v; });
    }
    size_t h4 = freeHeap();
    delete api;

    api = new tesser::Api();
    size_t h5 = freeHeap();
    for (int i = 0; i < kNodes; i++) api->object(g_names[i]);
    size_t h6 = freeHeap();
    delete api;

    api = new tesser::Api();
    size_t h7 = freeHeap();
    for (int i = 0; i < kNodes; i++) api->value(g_names[i], g_ints[i]).range(0, 100);
    size_t h8 = freeHeap();
    delete api;
    size_t h9 = freeHeap();

    printf("MEM api=%u bytes\n", unsigned(h0 - h1));
    printf("MEM value_ref=%u bytes/node\n", unsigned((h1 - h2) / kNodes));
    printf("MEM value_fn=%u bytes/node\n", unsigned((h3 - h4) / kNodes));
    printf("MEM object=%u bytes/node\n", unsigned((h5 - h6) / kNodes));
    printf("MEM value_ref_range=%u bytes/node\n", unsigned((h7 - h8) / kNodes));
    printf("MEM leak_after_delete=%d bytes\n", int(h0) - int(h9));
}

void measureLatency() {
    cases::Device d;
    tesser::Request req;
    req.path = "/";
    const int n = 200;
    tesser::StringReply reply;
    size_t heapBefore = freeHeap();
    int64_t t0 = esp_timer_get_time();
    for (int i = 0; i < n; i++) d.api.handle(req, reply);
    int64_t t1 = esp_timer_get_time();
    printf("PERF get_root=%lld us (%u bytes)\n", (long long)((t1 - t0) / n), unsigned(reply.body.size()));

    JsonDocument doc;
    deserializeJson(doc, "{\"lamp\":{\"on\":true,\"brightness\":10},\"config\":{\"level\":7}}");
    req.op = tesser::Op::Set;
    req.body = doc.as<JsonVariantConst>();
    t0 = esp_timer_get_time();
    for (int i = 0; i < n; i++) d.api.handle(req, reply);
    t1 = esp_timer_get_time();
    printf("PERF patch=%lld us\n", (long long)((t1 - t0) / n));

    tesser::LineTransport lines(d.api, [](const char*, size_t) {});
    const char* line = "{\"id\":1,\"op\":\"get\",\"path\":\"/lamp\",\"keys\":\"on,brightness\"}\n";
    size_t len = strlen(line);
    t0 = esp_timer_get_time();
    for (int i = 0; i < n; i++) lines.feed(line, len);
    t1 = esp_timer_get_time();
    printf("PERF envelope_get=%lld us\n", (long long)((t1 - t0) / n));
    // A long run must not leak: request handling allocates nothing that survives it.
    printf("MEM heap_drift_after_requests=%d bytes\n", int(heapBefore) - int(freeHeap()));
}

// ---- demo API served over UART0 -------------------------------------------

cases::Device* g_demo;
bool g_running = false;
uint32_t g_counter = 0;
uint32_t g_ticks = 0;
uint32_t g_seq = 0;
uint32_t g_seqBackwards = 0;
tesser::ValueNode* g_ticksNode;
tesser::EventNode* g_fired;
char g_settingName[24] = "unnamed";
uint32_t g_boots = 0;
int g_secret = 0;
tesser::Node* g_secureNode;
tesser::Node* g_secretNode;
tesser::NvsStorage* g_storage;
tesser::UartTransport* g_uart;
// Guarded like the transport itself (usb_serial_jtag_transport.h):
// ESP-IDF only, chips with a USB-Serial-JTAG port, ESP-IDF 5.3 or later.
#if defined(ESP_PLATFORM) && !defined(ARDUINO) && defined(SOC_USB_SERIAL_JTAG_SUPPORTED) && \
    ESP_IDF_VERSION >= ESP_IDF_VERSION_VAL(5, 3, 0)
tesser::UsbSerialJtagTransport* g_usb;
#endif

// Rows of a table whose full read (about 11 KB at 300 rows) exceeds
// Config::maxResponse:
// streamed over serial and WebSocket, chunked over HTTP.
struct Row {
    int id;
    char name[16];
    float gain;
};
std::vector<Row> g_table;
std::string g_blob;  // /files/blob

void delayedReply(void* arg) {
    auto* pending = static_cast<tesser::Pending*>(arg);
    vTaskDelay(pdMS_TO_TICKS(200));
    pending->reply("done");
    delete pending;
    vTaskDelete(nullptr);
}

void serveDemo() {
    g_demo = new cases::Device();
    auto& sys = g_demo->api.object("system");
    sys.value("heap", [] { return uint32_t(freeHeap()); });
    sys.value("minHeap", [] { return uint32_t(heap_caps_get_minimum_free_size(MALLOC_CAP_8BIT)); });
    sys.value("uptimeMs", [] { return int64_t(esp_timer_get_time() / 1000); });
    sys.value("idf", esp_get_idf_version());
    // Runs in the UART task: reports that task's unused stack.
    sys.action("stackFree", [] { return uint32_t(uxTaskGetStackHighWaterMark(nullptr) * sizeof(StackType_t)); });
    sys.action("later", [](tesser::Call& call) {
        tesser::Pending p = call.defer();
        if (!p) return;
        xTaskCreate(delayedReply, "later", 3072, new tesser::Pending(p), 5, nullptr);
    });
    sys.value("subscriptions", [] { return uint32_t(g_demo->api.subscriptionCount()); });

    // Change sources for the subscription tests: a counter only watch() notices,
    // a value reported with changed(), and an event.
    auto& demo = g_demo->api.object("demo");
    demo.value("running", g_running);
    demo.value("counter", g_counter).watch();
    g_ticksNode = &demo.value("ticks", g_ticks);
    g_fired = &demo.event("fired");
    demo.action("fire", [](JsonVariantConst payload) { g_fired->emit(payload); });
    // Streamed sets land here (test/e2e_routes.py): a write older than the
    // one before it is counted.
    demo.value(
        "seq", [] { return g_seq; },
        [](uint32_t v) {
            if (v < g_seq) g_seqBackwards++;
            g_seq = v;
        });
    demo.value("seqBackwards", [] { return g_seqBackwards; });
    // Empty until a test sets tableRows, so whole-tree reads (the gateway's
    // mirror over NowTP) stay small.
    demo.list("table", g_table, [](tesser::Object& o, Row& r) {
            o.value("id", r.id);
            o.value("name", r.name);
            o.value("gain", r.gain);
        }).maxSize(300);
    demo.value(
            "tableRows", [] { return uint32_t(g_table.size()); },
            [](uint32_t n) {
                g_table.resize(n);
                for (size_t i = 0; i < g_table.size(); i++) {
                    g_table[i].id = int(i);
                    snprintf(g_table[i].name, sizeof(g_table[i].name), "row%u", unsigned(i % 1000));
                    g_table[i].gain = 0.5f;
                }
            })
        .range(0, 300);
    esp_timer_create_args_t timer = {};
    timer.callback = [](void*) {
        if (!g_running) return;
        g_counter++;
        if (g_counter % 10 == 0) {
            g_ticks++;
            g_ticksNode->changed();
        }
    };
    timer.name = "demo";
    esp_timer_handle_t handle;
    esp_timer_create(&timer, &handle);
    esp_timer_start_periodic(handle, 100 * 1000);
    g_demo->api.startTask(20);

    // Persistence: /settings survives reboots (NVS, saved 500 ms after a change).
    auto& settings = g_demo->api.object("settings").persist();
    settings.value("name", g_settingName);
    settings.value("boots", g_boots).readOnly();
    // Access control: writes under /secure need an authenticated client
    // (HTTP/WebSocket token "test-token", serial; no NowTP peer is trusted).
    auto& secure = g_demo->api.object("secure");
    g_secureNode = &secure;
    g_secretNode = &secure.value("secret", g_secret);
    g_demo->api.authorize([](const tesser::Client& c, tesser::Op op, const tesser::Node& n) {
        if (op == tesser::Op::Get || op == tesser::Op::Subscribe || c.authenticated) return true;
        return &n != g_secureNode && &n != g_secretNode;
    });

    // File nodes (over HTTP, and in envelopes over the other transports): a
    // blob kept in RAM, and a backup of the persisted state (Admin-only to
    // read, since it holds secrets).
    auto& files = g_demo->api.object("files");
    files.file("blob")
        .upload([](tesser::FileRequest& r) -> std::unique_ptr<tesser::FileSink> {
            struct Sink : tesser::FileSink {
                // Reserved whole: grown by doubling next to the last blob,
                // it ran a board without PSRAM out of memory.
                explicit Sink(size_t size) { data.reserve(size); }
                std::string data;
                tesser::Check write(const uint8_t* d, size_t n) override {
                    data.append(reinterpret_cast<const char*>(d), n);
                    return tesser::Check::ok();
                }
                tesser::Check finish(tesser::JsonWriter& reply) override {
                    g_blob = std::move(data);
                    reply.beginObject();
                    reply.key("bytes");
                    reply.uinteger(g_blob.size());
                    reply.endObject();
                    return tesser::Check::ok();
                }
            };
            return std::unique_ptr<tesser::FileSink>(new Sink(static_cast<size_t>(r.size)));
        })
        .download([](tesser::FileRequest& r) -> std::unique_ptr<tesser::FileSource> {
            r.filename = "blob.bin";
            struct Source : tesser::FileSource {
                size_t at = 0;
                int64_t size() const override { return int64_t(g_blob.size()); }
                int read(uint8_t* buf, size_t cap) override {
                    size_t n = g_blob.size() - at < cap ? g_blob.size() - at : cap;
                    memcpy(buf, g_blob.data() + at, n);
                    at += n;
                    return int(n);
                }
            };
            return std::unique_ptr<tesser::FileSource>(new Source());
        })
        .maxSize(32768)
        .accept(".bin");
    // A file node whose sink refuses mid-upload: every other sink in the
    // test firmware answers every write, so this is the only board trigger
    // for receiveFile's over-limit write-failure branch
    // (http_files.cpp:20-31) and the graceful close behind it. e2e_http.py's
    // mid-body refusal case PUTs 300 KB here: the sink takes the first chunk
    // and refuses the next, over kDrainLimit (256 KB) left. maxSize is 0, so
    // the open passes for any size (file.cpp checks it only when nonzero)
    // and the sink is what refuses, the way an application's own node would.
    files.file("refusal")
        .upload([](tesser::FileRequest&) -> std::unique_ptr<tesser::FileSink> {
            struct Sink : tesser::FileSink {
                std::string data;
                tesser::Check write(const uint8_t* d, size_t n) override {
                    // Refuse once a kilobyte is in: the chunk is kFileChunk
                    // (2048 B), so an upload over the chunk size fails its
                    // write with the whole remainder left.
                    if (data.size() >= 1024) {
                        return tesser::Check::fail(tesser::Status::TooLarge, "file too large");
                    }
                    data.append(reinterpret_cast<const char*>(d), n);
                    return tesser::Check::ok();
                }
                tesser::Check finish(tesser::JsonWriter& reply) override {
                    // Reached only by an upload that fits under the refusal.
                    reply.beginObject();
                    reply.key("bytes");
                    reply.uinteger(data.size());
                    reply.endObject();
                    return tesser::Check::ok();
                }
            };
            return std::unique_ptr<tesser::FileSink>(new Sink());
        })
        .maxSize(0);
    files.file("backup")
        .text([] { return g_demo->api.persistedState(); },
              [](std::string_view text, tesser::JsonWriter& reply) {
                  std::vector<std::string> skipped;
                  tesser::Status st = g_demo->api.restore(text, &skipped);
                  if (st != tesser::Status::Ok) return tesser::Check::fail(st, "not a backup");
                  reply.beginObject();
                  reply.key("skipped");
                  reply.beginArray();
                  for (const std::string& p : skipped) reply.string(p);
                  reply.endArray();
                  reply.endObject();
                  return tesser::Check::ok();
              })
        .contentType("application/json")
        .readAccess(tesser::Access::Admin);
    // A directory in RAM (TesserKIT's Files service): /files/entries, a
    // read-only keyed list whose elements' file nodes transfer, and
    // /files/upload?filename=, and /files/file?filename= for any file both
    // ways.
    new file_cases::Dir(g_demo->api);

    startNetwork(g_demo->api);  // NVS is initialized there
    g_storage = new tesser::NvsStorage("tesser_test");
    g_demo->api.persistence(*g_storage, 500);
    bool loaded = g_demo->api.load();
    g_boots++;
    g_demo->api.save();
    printf("PERSIST loaded=%d boots=%u name=%s\n", int(loaded), unsigned(g_boots), g_settingName);
    g_uart = new tesser::UartTransport(g_demo->api);
    esp_err_t err = g_uart->begin();
#if defined(ESP_PLATFORM) && !defined(ARDUINO) && defined(SOC_USB_SERIAL_JTAG_SUPPORTED) && \
    ESP_IDF_VERSION >= ESP_IDF_VERSION_VAL(5, 3, 0)
    // The chip's own USB port, beside UART0 (test/probe_usb_log.py).
    // begin() joins the console log hook itself, so a log line never
    // lands inside a USB reply either.
    g_usb = new tesser::UsbSerialJtagTransport(g_demo->api);
    printf("USB err=%d\n", int(g_usb->begin()));
#endif
    // UART0 is also the console: keep logs from interleaving with replies.
    esp_log_level_set("*", ESP_LOG_WARN);
    printf("SERVING err=%d\n", int(err));
#ifdef PROBE_LOGGER
    xTaskCreate(loggerTask, "probe_logger", 3072, nullptr, 4, nullptr);
#endif
}

}  // namespace

// The self-test's console filter: CMake's HW_TEST_FILTER
// (test/hardware/main/CMakeLists.txt) defines this to a non-empty substring,
// and check::run then runs only the cases whose name contains it -- so one
// case can be run on-target without a source edit. Undefined (the default)
// keeps every case.
#if defined(HW_TEST_FILTER)
constexpr const char* kTestFilter = HW_TEST_FILTER;
#else
constexpr const char* kTestFilter = nullptr;
#endif

extern "C" void app_main() {
    vTaskDelay(pdMS_TO_TICKS(300));
    esp_chip_info_t chip;
    esp_chip_info(&chip);
    printf("TESSER hardware test: model=%d cores=%d idf=%s heap=%u\n", int(chip.model), chip.cores,
           esp_get_idf_version(), unsigned(freeHeap()));

    size_t heap0 = freeHeap();
    check::run(kTestFilter);
    size_t heap1 = freeHeap();
    printf("MEM heap_drift_after_cases=%d bytes\n", int(heap0) - int(heap1));
    // A second run tells one-time initialization (newlib buffers, the orphans
    // of the duplicate-name test) apart from leaks.
    printf("SECOND RUN\n");
    check::run(kTestFilter);
    printf("MEM heap_drift_second_run=%d bytes\n", int(heap1) - int(freeHeap()));
    measureNodes();
    measureLatency();
    printf("MEM main_stack_free=%u bytes\n", unsigned(uxTaskGetStackHighWaterMark(nullptr) * sizeof(StackType_t)));
    serveDemo();
}
