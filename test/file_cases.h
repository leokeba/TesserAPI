// File nodes and transfers (docs/DESIGN.md section 4.6).
#pragma once

#include <memory>
#include <string>
#include <vector>

#include "core_cases.h"

namespace file_cases {

using tesser::Access;
using tesser::Api;
using tesser::FileTransfer;
using tesser::Status;

// The free heap an upload case makes the library see (fileFreeProbe).
inline size_t g_fileFree = SIZE_MAX;
inline size_t fileFreeProbe() { return g_fileFree; }

// Collects an upload; can fail on a given chunk or in finish().
struct Ram {
    std::string data;
    std::string partial;
    int aborted = 0;
    int finished = 0;
    int failAt = -1;
    bool failFinish = false;
};

class RamSink : public tesser::FileSink {
public:
    explicit RamSink(Ram& r) : r_(r) {}
    ~RamSink() override {
        if (!done_) r_.aborted++;
    }
    tesser::Check write(const uint8_t* data, size_t len) override {
        if (r_.failAt >= 0 && chunks_++ == r_.failAt) return tesser::Check::fail(Status::Internal, "flash write failed");
        r_.partial.append(reinterpret_cast<const char*>(data), len);
        return tesser::Check::ok();
    }
    tesser::Check finish(tesser::JsonWriter& reply) override {
        if (r_.failFinish) return tesser::Check::fail(Status::Internal, "flash commit failed");
        done_ = true;
        r_.data = r_.partial;
        r_.finished++;
        reply.beginObject();
        reply.key("bytes");
        reply.uinteger(r_.data.size());
        reply.endObject();
        return tesser::Check::ok();
    }

private:
    Ram& r_;
    int chunks_ = 0;
    bool done_ = false;
};

struct Fixture {
    Api api;
    Ram ram;
    int level = 3;
    std::string config = "{\"level\":3}";

    Fixture() {
        auto& sys = api.object("sys");
        sys.file("firmware")
            .upload([this](tesser::FileRequest& r) -> std::unique_ptr<tesser::FileSink> {
                if (r.size < 4) {
                    r.refuse(Status::InvalidValue, "not an image");
                    return nullptr;
                }
                ram.partial.clear();
                return std::unique_ptr<tesser::FileSink>(new RamSink(ram));
            })
            .maxSize(64)
            .accept(".bin")
            .writeAccess(Access::Admin);
        sys.file("coredump").download([this](tesser::FileRequest& r) -> std::unique_ptr<tesser::FileSource> {
            r.filename = "core.elf";
            struct Src : tesser::FileSource {
                std::string s;
                size_t at = 0;
                int read(uint8_t* buf, size_t cap) override {
                    size_t n = s.size() - at < cap ? s.size() - at : cap;
                    memcpy(buf, s.data() + at, n);
                    at += n;
                    return static_cast<int>(n);
                }
            };
            auto* src = new Src();
            src->s = ram.data;
            return std::unique_ptr<tesser::FileSource>(src);
        });
        sys.file("config")
            .text([this] { return config; },
                  [this](std::string_view text, tesser::JsonWriter& reply) {
                      if (text.empty() || text.front() != '{') return tesser::Check::fail(Status::InvalidValue, "not JSON");
                      config.assign(text.data(), text.size());
                      reply.string("saved");
                      return tesser::Check::ok();
                  })
            .contentType("application/json");
        sys.value("level", level);
    }

    tesser::Client admin() const {
        tesser::Client c;
        c.authenticated = true;
        return c;
    }
};

inline std::string upload(Api& api, const char* path, const std::string& data, const tesser::Client& client,
                          size_t chunk = 8, std::string_view filename = std::string_view()) {
    FileTransfer t(api);
    tesser::StringReply reply;
    FileTransfer::Open o = t.openUpload(path, client, data.size(), reply, filename);
    if (o == FileTransfer::Open::NotFile) return "not a file";
    if (o == FileTransfer::Open::Failed) return reply.body;
    for (size_t at = 0; at < data.size(); at += chunk) {
        size_t n = data.size() - at < chunk ? data.size() - at : chunk;
        if (!t.write(reinterpret_cast<const uint8_t*>(data.data() + at), n, reply)) return reply.body;
    }
    t.finish(reply);
    return std::string(tesser::toString(reply.status)) + " " + reply.body;
}

inline std::string download(Api& api, const char* path, const tesser::Client& client, std::string* name = nullptr,
                            std::string_view filename = std::string_view()) {
    FileTransfer t(api);
    tesser::StringReply reply;
    FileTransfer::Open o = t.openDownload(path, client, reply, filename);
    if (o == FileTransfer::Open::NotFile) return "not a file";
    if (o == FileTransfer::Open::Failed) return reply.body;
    if (name) *name = t.filename();
    std::string out;
    uint8_t buf[5];
    int n;
    while ((n = t.read(buf, sizeof(buf))) > 0) out.append(reinterpret_cast<char*>(buf), static_cast<size_t>(n));
    return n < 0 ? "read error" : out;
}

TEST(file_schema_and_values) {
    Fixture f;
    CHECK_EQ(cases::get(f.api, "/sys/firmware", cases::schema()).body,
             "{\"type\":\"file\",\"readable\":false,\"writable\":true,\"maxSize\":64,"
             "\"contentType\":\"application/octet-stream\",\"accept\":\".bin\",\"access\":\"admin\"}");
    CHECK_EQ(cases::get(f.api, "/sys/config", cases::schema()).body,
             "{\"type\":\"file\",\"readable\":true,\"writable\":true,\"maxSize\":16384,\"contentType\":\"application/json\"}");
    // No value: left out of reads, and JSON requests can't transfer them.
    CHECK_EQ(cases::get(f.api, "/sys").body, "{\"level\":3}");
    CHECK_EQ(cases::get(f.api, "/sys/config").status, Status::NotAllowed);
    CHECK_EQ(cases::set(f.api, "/sys/config", "\"x\"").status, Status::NotAllowed);
    CHECK_EQ(cases::set(f.api, "/sys", "{\"level\":1,\"config\":\"x\"}").status, Status::NotAllowed);
    CHECK_EQ(f.level, 3);
}

TEST(file_upload) {
    Fixture f;
    std::string image = "IMAGE-0123456789-abcdefghij";
    CHECK_EQ(upload(f.api, "/sys/firmware", image, f.admin()), "ok {\"bytes\":27}");
    CHECK_EQ(f.ram.data, image);
    CHECK_EQ(f.ram.finished, 1);
    // Too large (announced), refused by the handler, not writable, not a file.
    CHECK(upload(f.api, "/sys/firmware", std::string(65, 'x'), f.admin()).find("too_large") != std::string::npos);
    std::string r = upload(f.api, "/sys/firmware", "ab", f.admin());
    CHECK_EQ(r, "{\"error\":\"invalid_value\",\"path\":\"/sys/firmware\",\"message\":\"not an image\"}");
    CHECK(upload(f.api, "/sys/coredump", "abcd", f.admin()).find("not_allowed") != std::string::npos);
    CHECK_EQ(upload(f.api, "/sys/level", "abcd", f.admin()), "not a file");
    CHECK(upload(f.api, "/sys/nope", "abcd", f.admin()).find("not_found") != std::string::npos);
    // Access levels apply.
    CHECK(upload(f.api, "/sys/firmware", image, tesser::Client()).find("unauthorized") != std::string::npos);
    CHECK_EQ(f.ram.finished, 1);
}

TEST(file_upload_failures) {
    Fixture f;
    // A failing write ends the upload: the sink is dropped, not finished.
    f.ram.failAt = 1;
    std::string r = upload(f.api, "/sys/firmware", "0123456789abcdefghij", f.admin());
    CHECK_EQ(r, "{\"error\":\"internal\",\"path\":\"/sys/firmware\",\"message\":\"flash write failed\"}");
    CHECK_EQ(f.ram.aborted, 1);
    CHECK_EQ(f.ram.finished, 0);
    f.ram.failAt = -1;
    {
        // A transfer abandoned midway (the client went away) aborts too, and
        // one at a time per node.
        FileTransfer t(f.api);
        tesser::StringReply reply;
        CHECK(t.openUpload("/sys/firmware", f.admin(), 10, reply) == FileTransfer::Open::Ok);
        CHECK(t.write(reinterpret_cast<const uint8_t*>("01234"), 5, reply));
        CHECK(upload(f.api, "/sys/firmware", "abcdef", f.admin()).find("\"busy\"") != std::string::npos);
        // Fewer bytes than announced.
        t.finish(reply);
        CHECK_EQ(reply.status, Status::BadRequest);
    }
    CHECK_EQ(f.ram.aborted, 2);
    CHECK_EQ(upload(f.api, "/sys/firmware", "abcdef", f.admin()), "ok {\"bytes\":6}");
    {
        // More bytes than announced.
        FileTransfer t(f.api);
        tesser::StringReply reply;
        CHECK(t.openUpload("/sys/firmware", f.admin(), 4, reply) == FileTransfer::Open::Ok);
        CHECK(!t.write(reinterpret_cast<const uint8_t*>("01234"), 5, reply));
        CHECK_EQ(reply.status, Status::TooLarge);
    }
}

// A chunk or finish sent with no upload in progress is refused as the client
// sees it (internal, "no upload in progress"), and a new transfer on the path
// works afterwards; once the transfer has expired, the same calls are refused
// with timeout/idle, "the transfer was idle too long" (file.cpp noTransfer()).
TEST(file_write_without_upload) {
    // Scenario: a FileTransfer that is never opened receives a write. It must
    // be refused without touching any node; then an upload of /sys/firmware
    // succeeds as usual.
    Fixture f;
    FileTransfer t(f.api);
    tesser::StringReply reply;
    CHECK(!t.write(reinterpret_cast<const uint8_t*>("abcd"), 4, reply));
    CHECK_EQ(reply.status, Status::Internal);
    CHECK_EQ(reply.body, "{\"error\":\"internal\",\"path\":\"/\",\"message\":\"no upload in progress\"}");
    // A new transfer on the path works afterwards.
    CHECK_EQ(upload(f.api, "/sys/firmware", "abcdef", f.admin()), "ok {\"bytes\":6}");
    CHECK_EQ(f.ram.finished, 1);
}

// A finish sent with no upload in progress is refused the same way as a
// stray chunk (internal, "no upload in progress"), and a new transfer on
// the path works afterwards.
TEST(file_finish_without_upload) {
    // Scenario: a FileTransfer that is never opened receives a finish. It must
    // be refused without touching any node; then an upload of /sys/firmware
    // succeeds as usual.
    Fixture f;
    FileTransfer t(f.api);
    tesser::StringReply reply;
    t.finish(reply);
    CHECK_EQ(reply.status, Status::Internal);
    CHECK_EQ(reply.body, "{\"error\":\"internal\",\"path\":\"/\",\"message\":\"no upload in progress\"}");
    // A new transfer on the path works afterwards.
    CHECK_EQ(upload(f.api, "/sys/firmware", "abcdef", f.admin()), "ok {\"bytes\":6}");
    CHECK_EQ(f.ram.finished, 1);
}

// A transfer left idle past Config::transferIdleMs is taken over by the next
// claim on its path; a chunk or finish it then receives is refused with the
// expired message (timeout/idle, "the transfer was idle too long"), and the
// new transfer works.
TEST(file_expired_transfer_refused) {
    // Scenario: an upload of /sys/firmware goes idle beyond transferIdleMs; a
    // second openUpload on the path takes it over. write() and finish() on the
    // old transfer must be refused with the expired message; the new transfer
    // completes normally.
    Fixture f;
    f.api.config().transferIdleMs = 5;
    FileTransfer t(f.api);
    tesser::StringReply reply;
    CHECK(t.openUpload("/sys/firmware", f.admin(), 10, reply) == FileTransfer::Open::Ok);
    CHECK(t.write(reinterpret_cast<const uint8_t*>("0123"), 4, reply));
    // Let it go idle past the window: the next claim on the path takes over.
    std::this_thread::sleep_for(std::chrono::milliseconds(20));
    FileTransfer t2(f.api);
    tesser::StringReply reply2;
    CHECK(t2.openUpload("/sys/firmware", f.admin(), 6, reply2) == FileTransfer::Open::Ok);
    CHECK_EQ(f.ram.aborted, 1);  // the abandoned sink was dropped without finish
    // A chunk or finish on the expired transfer is refused with the idle message.
    CHECK(!t.write(reinterpret_cast<const uint8_t*>("4567"), 4, reply));
    CHECK_EQ(reply.status, Status::Timeout);
    CHECK_EQ(reply.body,
             "{\"error\":\"timeout\",\"reason\":\"idle\",\"path\":\"/sys/firmware\","
             "\"message\":\"the transfer was idle too long\"}");
    t.finish(reply);
    CHECK_EQ(reply.status, Status::Timeout);
    CHECK_EQ(reply.body,
             "{\"error\":\"timeout\",\"reason\":\"idle\",\"path\":\"/sys/firmware\","
             "\"message\":\"the transfer was idle too long\"}");
    // The new transfer completes normally.
    CHECK(t2.write(reinterpret_cast<const uint8_t*>("abcdef"), 6, reply2));
    t2.finish(reply2);
    CHECK_EQ(reply2.status, Status::Ok);
    CHECK_EQ(f.ram.data, "abcdef");
}

// A write whose sink fails ends the upload with the sink's error and closes
// the transfer; the next chunk on it is a stray one, refused with "no upload
// in progress", and a new transfer on the path works afterwards.
TEST(file_failing_sink_next_chunk_refused) {
    // Scenario: the /sys/firmware sink fails on its first chunk (failAt=0). The
    // write answers with the sink's error and the transfer closes; a further
    // chunk on the same transfer is refused; then an upload succeeds as usual.
    Fixture f;
    f.ram.failAt = 0;
    FileTransfer t(f.api);
    tesser::StringReply reply;
    CHECK(t.openUpload("/sys/firmware", f.admin(), 8, reply) == FileTransfer::Open::Ok);
    CHECK(!t.write(reinterpret_cast<const uint8_t*>("0123"), 4, reply));
    CHECK_EQ(reply.status, Status::Internal);
    CHECK_EQ(reply.body, "{\"error\":\"internal\",\"path\":\"/sys/firmware\",\"message\":\"flash write failed\"}");
    CHECK_EQ(f.ram.aborted, 1);  // the transfer closed: the sink was dropped without finish
    // The next chunk on the same transfer is a stray one.
    CHECK(!t.write(reinterpret_cast<const uint8_t*>("4567"), 4, reply));
    CHECK_EQ(reply.status, Status::Internal);
    CHECK_EQ(reply.body, "{\"error\":\"internal\",\"path\":\"/sys/firmware\",\"message\":\"no upload in progress\"}");
    f.ram.failAt = -1;
    // A new transfer on the path works afterwards.
    CHECK_EQ(upload(f.api, "/sys/firmware", "abcdef", f.admin()), "ok {\"bytes\":6}");
    CHECK_EQ(f.ram.data, "abcdef");
}

// A finish whose sink fails ends the upload with the sink's error and closes
// the transfer; a further chunk or finish on it is refused, and a new
// transfer on the path works afterwards.
TEST(file_failing_finish_sink) {
    // Scenario: all chunks of an upload are written fine, but the /sys/firmware
    // sink fails in finish (failFinish). The finish answers with the sink's
    // error and the transfer closes; a further chunk on it is refused; then an
    // upload succeeds as usual.
    Fixture f;
    f.ram.failFinish = true;
    FileTransfer t(f.api);
    tesser::StringReply reply;
    CHECK(t.openUpload("/sys/firmware", f.admin(), 4, reply) == FileTransfer::Open::Ok);
    CHECK(t.write(reinterpret_cast<const uint8_t*>("0123"), 4, reply));
    t.finish(reply);
    CHECK_EQ(reply.status, Status::Internal);
    CHECK_EQ(reply.body, "{\"error\":\"internal\",\"path\":\"/sys/firmware\",\"message\":\"flash commit failed\"}");
    CHECK_EQ(f.ram.aborted, 1);  // the transfer closed: the sink was dropped without finish
    CHECK_EQ(f.ram.finished, 0);
    // A further chunk on the same transfer is a stray one.
    CHECK(!t.write(reinterpret_cast<const uint8_t*>("4567"), 4, reply));
    CHECK_EQ(reply.status, Status::Internal);
    CHECK_EQ(reply.body, "{\"error\":\"internal\",\"path\":\"/sys/firmware\",\"message\":\"no upload in progress\"}");
    f.ram.failFinish = false;
    // A new transfer on the path works afterwards.
    CHECK_EQ(upload(f.api, "/sys/firmware", "abcdef", f.admin()), "ok {\"bytes\":6}");
    CHECK_EQ(f.ram.data, "abcdef");
}

TEST(file_download) {
    Fixture f;
    upload(f.api, "/sys/firmware", "core-dump-bytes", f.admin());
    std::string name;
    CHECK_EQ(download(f.api, "/sys/coredump", tesser::Client(), &name), "core-dump-bytes");
    CHECK_EQ(name, "core.elf");
    CHECK_EQ(download(f.api, "/sys/config", tesser::Client(), &name), "{\"level\":3}");
    CHECK_EQ(name, "config");  // the node's name by default
    CHECK(download(f.api, "/sys/firmware", f.admin()).find("not_allowed") != std::string::npos);
    CHECK_EQ(download(f.api, "/sys/level", f.admin()), "not a file");
}

TEST(file_text_upload) {
    Fixture f;
    CHECK_EQ(upload(f.api, "/sys/config", "{\"level\":9}", f.admin()), "ok \"saved\"");
    CHECK_EQ(f.config, "{\"level\":9}");
    CHECK_EQ(upload(f.api, "/sys/config", "nope", f.admin()),
             "invalid_value {\"error\":\"invalid_value\",\"path\":\"/sys/config\",\"message\":\"not JSON\"}");
    CHECK(upload(f.api, "/sys/config", std::string(16385, ' '), f.admin()).find("too_large") != std::string::npos);
}

// An announced size that doesn't fit in a 32-bit size_t is refused on every
// architecture: on the ESP32, where size_t is 32 bits, casting it truncated
// to a small number, and the upload was accepted with a reservation for the
// wrong bytes. Found by running the host tests with a 32-bit size_t.
TEST(file_upload_announced_size_beyond_32bit) {
    Fixture f;
    std::string stored;
    f.api.object("sys").file("big")
        .text([] { return ""; }, [&stored](std::string_view t, tesser::JsonWriter&) {
            stored.assign(t);
            return tesser::Check::ok();
        })
        .maxSize(0);  // no limit: the announced size alone decides
    // A board's heap, as the memory cases set it: a floor and free bytes far
    // short of the announced size. Restored after.
    struct Heap {
        size_t floorBefore = tesser::heapFloor();
        Heap() {
            g_fileFree = 1u << 20;
            tesser::setFreeHeapProbe(&fileFreeProbe);
            tesser::setHeapFloor(65536);
        }
        ~Heap() {
            tesser::setFreeHeapProbe(nullptr);
            tesser::setHeapFloor(floorBefore);
        }
    } heap;
    FileTransfer t(f.api);
    tesser::StringReply reply;
    CHECK(t.openUpload("/sys/big", f.admin(), 0x100000000ULL, reply) != FileTransfer::Open::Ok);
    CHECK_EQ(reply.status, Status::Busy);
    CHECK(reply.body.find("not enough memory") != std::string::npos);
    CHECK(stored.empty());
}

// A text() node that announces no size grows as the bytes come; when the
// heap can't give a write's growth, the write is refused (busy) and the
// upload is over, and a new transfer on the path works afterwards.
TEST(file_text_write_refused_for_memory) {
    // Scenario: /sys/note is a text node with no limit; the upload announces
    // no size, so its sink grows as it comes. The heap holds the first write's
    // growth (300 bytes, 600 reserved with the copy further down) but not the
    // second's (750 at the half-again growth): the write answers busy, "not
    // enough memory for the file"; then an upload succeeds as usual.
    Fixture f;
    std::string stored;
    f.api.object("sys").file("note")
        .text([] { return ""; }, [&stored](std::string_view t, tesser::JsonWriter&) {
            stored.assign(t);
            return tesser::Check::ok();
        })
        .maxSize(0);  // no limit: the heap alone decides
    struct Heap {
        size_t floorBefore = tesser::heapFloor();
        Heap() {
            g_fileFree = 8700;
            tesser::setFreeHeapProbe(&fileFreeProbe);
            tesser::setHeapFloor(8000);
        }
        ~Heap() {
            tesser::setFreeHeapProbe(nullptr);
            tesser::setHeapFloor(floorBefore);
        }
    };
    {
        Heap heap;
        FileTransfer t(f.api);
        tesser::StringReply reply;
        CHECK(t.openUpload("/sys/note", f.admin(), 0, reply) == FileTransfer::Open::Ok);
        std::string first(300, 'a');
        CHECK(t.write(reinterpret_cast<const uint8_t*>(first.data()), first.size(), reply));
        std::string second(300, 'b');
        CHECK(!t.write(reinterpret_cast<const uint8_t*>(second.data()), second.size(), reply));
        CHECK_EQ(reply.status, Status::Busy);
        CHECK_EQ(reply.body, "{\"error\":\"busy\",\"path\":\"/sys/note\",\"message\":\"not enough memory for the file\"}");
    }
    // A new transfer on the path works afterwards.
    CHECK_EQ(upload(f.api, "/sys/note", "afterwards", f.admin()), "ok null");
    CHECK_EQ(stored, "afterwards");
}

TEST(file_backup_and_restore) {
    // A backup file: the persisted state down, a restore up (TesserKIT's
    // /sys/backup), reporting the skipped paths.
    Api api;
    int a = 1, b = 2;
    api.object("cfg").persist();
    api.object("cfg").value("a", a);
    api.object("cfg").value("b", b);
    api.file("backup").contentType("application/json").text(
        [&api] { return api.persistedState(); },
        [&api](std::string_view text, tesser::JsonWriter& reply) {
            std::vector<std::string> skipped;
            Status s = api.restore(text, &skipped);
            if (s != Status::Ok) return tesser::Check::fail(s, "not a backup");
            reply.beginObject();
            reply.key("skipped");
            reply.beginArray();
            for (const std::string& p : skipped) reply.string(p);
            reply.endArray();
            reply.endObject();
            return tesser::Check::ok();
        });
    tesser::Client admin;
    admin.authenticated = true;
    std::string backup = download(api, "/backup", admin);
    CHECK_EQ(backup, "{\"cfg\":{\"a\":1,\"b\":2}}");
    CHECK_EQ(upload(api, "/backup", "{\"cfg\":{\"a\":5,\"gone\":1}}", admin), "ok {\"skipped\":[\"/cfg/gone\"]}");
    CHECK_EQ(a, 5);
    CHECK_EQ(upload(api, "/backup", "{oops", admin),
             "bad_request {\"error\":\"bad_request\",\"path\":\"/backup\",\"message\":\"not a backup\"}");
}

// A directory listing (TesserKIT's Files service): a read-only keyed list
// whose elements' file nodes transfer the files they name.
struct Dir {
    struct Entry {
        std::string name;
        int64_t size = 0;
    };
    std::vector<std::pair<std::string, std::string>> files;  // name, content
    std::vector<Entry> entries;
    int aborted = 0;
    Api& api;

    std::string* find(const std::string& name) {
        for (auto& f : files) {
            if (f.first == name) return &f.second;
        }
        return nullptr;
    }
    void list() {
        entries.clear();
        for (auto& f : files) entries.push_back({f.first, int64_t(f.second.size())});
    }

    struct Source : tesser::FileSource {
        std::string data;
        size_t at = 0;
        int64_t size() const override { return int64_t(data.size()); }
        int read(uint8_t* buf, size_t cap) override {
            size_t n = data.size() - at < cap ? data.size() - at : cap;
            memcpy(buf, data.data() + at, n);
            at += n;
            return static_cast<int>(n);
        }
    };
    // Writes the file named when the upload started.
    struct Sink : tesser::FileSink {
        Dir& dir;
        std::string name, data;
        bool done = false;
        Sink(Dir& d, std::string n) : dir(d), name(std::move(n)) {}
        ~Sink() override {
            if (!done) dir.aborted++;
        }
        tesser::Check write(const uint8_t* d, size_t n) override {
            data.append(reinterpret_cast<const char*>(d), n);
            return tesser::Check::ok();
        }
        tesser::Check finish(tesser::JsonWriter& reply) override {
            done = true;
            tesser::Lock lock(dir.api);  // finish() runs outside the API lock
            if (std::string* f = dir.find(name)) {
                *f = data;
            } else {
                dir.files.push_back({name, data});
            }
            dir.list();
            reply.string(name);
            return tesser::Check::ok();
        }
    };

    explicit Dir(Api& a) : api(a) {
        files = {{"notes.txt", "hello"}, {"cal.json", "{\"k\":1}"}};
        list();
        auto& dir = api.object("files");
        dir.list("entries", entries, [this](tesser::Object& o, Entry& e) {
               o.value("name", e.name);
               o.value("size", e.size);
               // Handlers capture the key by value: the element is gone
               // once the transfer runs.
               std::string name = e.name;
               o.file("content")
                   .download([this, name](tesser::FileRequest& r) -> std::unique_ptr<tesser::FileSource> {
                       std::string* f = find(name);
                       if (!f) {
                           r.refuse(Status::NotFound, "no such file");
                           return nullptr;
                       }
                       r.filename = name;
                       auto* src = new Source();
                       src->data = *f;
                       return std::unique_ptr<tesser::FileSource>(src);
                   })
                   .upload([this, name](tesser::FileRequest&) {
                       return std::unique_ptr<tesser::FileSink>(new Sink(*this, name));
                   })
                   .maxSize(64);
               o.file("text").text([] { return std::string("t"); },
                                   [this, name](std::string_view text, tesser::JsonWriter& reply) {
                                       tesser::Lock lock(api);  // also outside the lock
                                       std::string* f = find(name);
                                       if (!f) return tesser::Check::fail(Status::NotFound, "no such file");
                                       *f = std::string(text);
                                       reply.string("saved");
                                       return tesser::Check::ok();
                                   });
           })
            .key("name")
            .readOnly();
        // New files, under the name the client gave.
        dir.file("upload").upload([this](tesser::FileRequest& r) -> std::unique_ptr<tesser::FileSink> {
            if (r.filename.empty() || r.filename.find('/') != std::string::npos) {
                r.refuse(Status::InvalidValue, "bad file name");
                return nullptr;
            }
            return std::unique_ptr<tesser::FileSink>(new Sink(*this, r.filename));
        });
        // Any file, both ways, by the name the client gave.
        dir.file("file")
            .download([this](tesser::FileRequest& r) -> std::unique_ptr<tesser::FileSource> {
                std::string* f = find(r.filename);
                if (!f) {
                    r.refuse(r.filename.empty() ? Status::InvalidValue : Status::NotFound,
                             r.filename.empty() ? "the file has no name" : "no such file");
                    return nullptr;
                }
                auto* src = new Source();
                src->data = *f;
                return std::unique_ptr<tesser::FileSource>(src);
            })
            .upload([this](tesser::FileRequest& r) -> std::unique_ptr<tesser::FileSink> {
                if (r.filename.empty() || r.filename.find('/') != std::string::npos) {
                    r.refuse(Status::InvalidValue, "bad file name");
                    return nullptr;
                }
                return std::unique_ptr<tesser::FileSink>(new Sink(*this, r.filename));
            });
    }
};

TEST(file_in_list_element) {
    Api api;
    Dir dir(api);
    tesser::Client admin;
    admin.authenticated = true;
    std::string name;
    CHECK_EQ(download(api, "/files/entries/notes.txt/content", admin, &name), "hello");
    CHECK_EQ(name, "notes.txt");
    CHECK_EQ(download(api, "/files/entries/cal.json/content/", admin), "{\"k\":1}");
    CHECK(download(api, "/files/entries/gone.txt/content", admin).find("not_found") != std::string::npos);
    // The handler runs while the element exists and may refuse.
    dir.files.erase(dir.files.begin());
    CHECK_EQ(download(api, "/files/entries/notes.txt/content", admin),
             "{\"error\":\"not_found\",\"path\":\"/files/entries/notes.txt/content\",\"message\":\"no such file\"}");
    dir.list();
    // An upload to a read-only list's element: the handler's decision, not a
    // list write. Sizes still apply.
    CHECK_EQ(upload(api, "/files/entries/cal.json/content", "{\"k\":2}", admin), "ok \"cal.json\"");
    CHECK_EQ(*dir.find("cal.json"), "{\"k\":2}");
    CHECK(upload(api, "/files/entries/cal.json/content", std::string(65, 'x'), admin).find("too_large") !=
          std::string::npos);
    // text() in an element: the setter outlives the element.
    CHECK_EQ(upload(api, "/files/entries/cal.json/text", "{}", admin), "ok \"saved\"");
    CHECK_EQ(*dir.find("cal.json"), "{}");
    // The list stays read-only for JSON writes.
    CHECK_EQ(cases::set(api, "/files/entries/cal.json/name", "\"x\"").status, Status::ReadOnly);

    // Indexed lists too.
    struct Item {
        int x = 0;
    };
    std::vector<Item> items(2);
    api.list("items", items, [](tesser::Object& o, Item& i) {
        o.value("x", i.x);
        int x = i.x;
        o.file("blob").text([x] { return std::to_string(x); }, nullptr);
    });
    items[1].x = 7;
    CHECK_EQ(download(api, "/items/1/blob", admin), "7");
    CHECK(download(api, "/items/2/blob", admin).find("not_found") != std::string::npos);
}

TEST(file_busy_per_path) {
    Api api;
    Dir dir(api);
    tesser::Client admin;
    admin.authenticated = true;
    // Heap-allocated, not on the stack: TSan's lock-order graph is keyed by
    // mutex address, and a stack FileTransfer here reused the address a
    // DatagramEndpoint's mutex took in ceiling_fan_out, merging the two into
    // a false lock-order-inversion cycle in full-suite TSan runs.
    auto a = std::make_unique<FileTransfer>(api);
    tesser::StringReply reply;
    CHECK(a->openUpload("/files/entries/cal.json/content", admin, 4, reply) == FileTransfer::Open::Ok);
    // The same file is busy (with or without a trailing slash), another isn't.
    CHECK(upload(api, "/files/entries/cal.json/content", "abcd", admin).find("\"busy\"") != std::string::npos);
    CHECK(download(api, "/files/entries/cal.json/content/", admin).find("\"busy\"") != std::string::npos);
    CHECK_EQ(download(api, "/files/entries/notes.txt/content", admin), "hello");
    CHECK(a->write(reinterpret_cast<const uint8_t*>("abcd"), 4, reply));
    a->finish(reply);
    CHECK_EQ(reply.body, "\"cal.json\"");
    CHECK_EQ(download(api, "/files/entries/cal.json/content", admin), "abcd");
    {
        // An abandoned transfer frees the path too.
        auto b = std::make_unique<FileTransfer>(api);
        CHECK(b->openUpload("/files/entries/cal.json/content", admin, 4, reply) == FileTransfer::Open::Ok);
    }
    CHECK_EQ(dir.aborted, 1);
    CHECK_EQ(download(api, "/files/entries/cal.json/content", admin), "abcd");
}

TEST(file_upload_name) {
    Api api;
    Dir dir(api);
    tesser::Client admin;
    admin.authenticated = true;
    CHECK_EQ(upload(api, "/files/upload", "new", admin, 8, "new.txt"), "ok \"new.txt\"");
    CHECK_EQ(*dir.find("new.txt"), "new");
    CHECK_EQ(download(api, "/files/entries/new.txt/content", admin), "new");
    // The handler validates the name; none given is empty.
    CHECK(upload(api, "/files/upload", "x", admin, 8, "a/b").find("bad file name") != std::string::npos);
    CHECK(upload(api, "/files/upload", "x", admin).find("bad file name") != std::string::npos);
    // Downloads still suggest the node's name by default.
    Fixture f;
    std::string name;
    download(f.api, "/sys/config", tesser::Client(), &name);
    CHECK_EQ(name, "config");
    // Or the name the handler sets, whatever the client gave.
    download(f.api, "/sys/coredump", tesser::Client(), &name, "x.bin");
    CHECK_EQ(name, "core.elf");
}

TEST(file_download_name) {
    // One node transfers any file, by the name the client gives, both ways.
    Api api;
    Dir dir(api);
    tesser::Client admin;
    admin.authenticated = true;
    std::string name;
    CHECK_EQ(download(api, "/files/file", admin, &name, "notes.txt"), "hello");
    CHECK_EQ(name, "notes.txt");  // the client's, which the handler left
    CHECK_EQ(upload(api, "/files/file", "abc", admin, 8, "b.txt"), "ok \"b.txt\"");
    CHECK_EQ(download(api, "/files/file", admin, &name, "b.txt"), "abc");
    CHECK_EQ(download(api, "/files/file", admin, nullptr, "nope.txt"),
             "{\"error\":\"not_found\",\"path\":\"/files/file\",\"message\":\"no such file\"}");
    // None given is empty.
    CHECK(download(api, "/files/file", admin).find("the file has no name") != std::string::npos);
    // A node that names nothing suggests its own name.
    api.file("plain").text([] { return std::string("p"); }, nullptr);
    CHECK_EQ(download(api, "/plain", admin, &name), "p");
    CHECK_EQ(name, "plain");
}

}  // namespace file_cases
