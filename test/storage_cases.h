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

// Scenario: remove() and erase() on a namespace that was never written:
// nvs_open() returns ESP_ERR_NVS_NOT_FOUND for it (storage.cpp:136, :147)
// and both report that as "nothing to do": true. The namespace "tesser_never"
// must stay never-created: no case may save into it, or nvs_open() would
// find it and the NOT_FOUND path would not run.
TEST(nvs_missing_namespace) {
    // The cases run before the demo firmware's startNetwork() initializes
    // NVS (main.cpp:310); nvs_flash_init() is idempotent, so the case may
    // do it, and startNetwork()'s later call still returns ESP_OK.
    CHECK_EQ(nvs_flash_init(), ESP_OK);
    tesser::NvsStorage storage("tesser_never");
    // Nothing was ever saved into "tesser_never", so nvs_open() returns
    // ESP_ERR_NVS_NOT_FOUND and remove() reports "nothing to do": true
    // (storage.cpp:136). erase() takes the same path (:147).
    CHECK(storage.remove("tesser_never_key"));
    CHECK(storage.erase());
}

// Scenario: load() of a blob that is not there, in a namespace that is:
// the save below creates "tesser_miss", so load()'s nvs_open() succeeds
// and the miss comes from nvs_get_blob()'s ESP_ERR_NVS_NOT_FOUND
// (storage.cpp:115), not from the open (:112). load() must report false.
TEST(nvs_load_missing_blob) {
    // The cases run before the demo firmware's startNetwork() initializes
    // NVS (main.cpp:310); nvs_flash_init() is idempotent, so the case may
    // do it, and startNetwork()'s later call still returns ESP_OK.
    CHECK_EQ(nvs_flash_init(), ESP_OK);
    tesser::NvsStorage storage("tesser_miss");
    // This save creates "tesser_miss", so load()'s nvs_open() succeeds and
    // the miss comes from nvs_get_blob()'s ESP_ERR_NVS_NOT_FOUND
    // (storage.cpp:115), not from the open (:112): load() reports false.
    CHECK(storage.save("present_key", "stored value"));
    std::string out;
    CHECK(!storage.load("absent_key", out));
    // The miss left the record that is there alone.
    CHECK(storage.load("present_key", out));
    CHECK_EQ(out, "stored value");
}

}  // namespace storage_cases