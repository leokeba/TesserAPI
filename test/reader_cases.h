// The shared polling reader loop (src/tesser/transports/line_reader.h):
// the UART transport's fallback path and the USB-Serial-JTAG transport
// both feed a LineTransport through it.
#pragma once

#include <cstring>
#include <string>

#include "core_cases.h"
#include "tesser/transports/line_reader.h"

namespace reader_cases {

using tesser::Api;

TEST(line_reader_drains_buffered_bytes_and_stops) {
    // Scenario: a byte source delivers a request one byte at a time for
    // the first read, then has the rest buffered. The loop must drain
    // the buffered bytes, answer the request, poll again (ticking the
    // line on a timeout), and stop when `running` goes false.
    Api api;
    int x = 5;
    api.value("x", x);
    std::string out;
    tesser::LineTransport line(api, [&](const char* d, size_t n) { out.append(d, n); });
    const std::string wire = "{\"id\":1,\"op\":\"get\",\"path\":\"/x\"}\n";
    size_t pos = 0;
    int emptyReads = 0;
    volatile bool running = true;
    auto read = [&](char* buf, size_t max, uint32_t timeoutMs) -> size_t {
        (void)timeoutMs;
        if (pos < wire.size()) {
            size_t n = max < wire.size() - pos ? max : wire.size() - pos;
            std::memcpy(buf, wire.data() + pos, n);
            pos += n;
            return n;
        }
        if (++emptyReads >= 3) running = false;
        return 0;
    };
    tesser::detail::readLineLoop(line, read, running);
    CHECK_EQ(pos, wire.size());  // every byte fed, buffered ones drained
    CHECK(emptyReads >= 1);      // polled again after the request
    size_t nl = out.find('\n');
    CHECK(nl != std::string::npos);
    if (nl != std::string::npos) {
        JsonDocument doc;
        CHECK(!deserializeJson(doc, out.substr(0, nl)));
        CHECK_EQ(doc["status"].as<const char*>(), "ok");
        CHECK_EQ(doc["id"].as<int>(), 1);
        CHECK_EQ(doc["body"].as<int>(), 5);
    }
}

}  // namespace reader_cases
