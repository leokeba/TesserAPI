// NvsStorage's on-target cases: src/tesser/storage.cpp's NVS paths are
// #if defined(ESP_PLATFORM), so no host coverage number sees them and no
// host test asserts their behaviour. Included only by test/hardware's
// firmware, never by the host suite.
#pragma once

#include "check.h"
#include "nvs_flash.h"
#include "tesser/storage.h"

namespace storage_cases {

// Scenario: NvsStorage("tesser_cov") saves a key longer than NVS's 15
// characters and one of 15 or fewer, loads both back and compares them,
// then erases the namespace and loads a key that is gone. Covers both
// nvsKey() branches (storage.cpp:97 short, :98-105 hashed),
// NvsStorage::save (:125), NvsStorage::load (:110) and erase() on an
// existing namespace (:149). The namespace is its own: "tesser_test"
// holds the demo firmware's persisted /settings, which e2e_persist.py
// checks across a reboot.
TEST(nvs_key_roundtrip) {
    // The cases run before the demo firmware's startNetwork() initializes
    // NVS (main.cpp:310); nvs_flash_init() is idempotent, so the case may
    // do it, and startNetwork()'s later call still returns ESP_OK.
    CHECK_EQ(nvs_flash_init(), ESP_OK);
    tesser::NvsStorage storage("tesser_cov");
    std::string out;
    // 19 characters: nvsKey() keeps the first 7 and appends an FNV-1a hash,
    // and the record still loads back under the same logical key.
    CHECK(storage.save("tesser_cov/long_key", "long value"));
    CHECK(storage.load("tesser_cov/long_key", out));
    CHECK_EQ(out, "long value");
    // 9 characters: stored as-is.
    CHECK(storage.save("cov_short", "short value"));
    CHECK(storage.load("cov_short", out));
    CHECK_EQ(out, "short value");
    // erase() clears the existing namespace: both records are gone.
    CHECK(storage.erase());
    CHECK(!storage.load("tesser_cov/long_key", out));
    CHECK(!storage.load("cov_short", out));
}

}  // namespace storage_cases