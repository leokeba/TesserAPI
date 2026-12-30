// File transfers over the message transports: "upload" and "download"
// envelopes (docs/DESIGN.md section 10.1.1), through FileSession.
#pragma once

#include <atomic>
#include <chrono>
#include <string>
#include <thread>
#include <vector>

#include "datagram_cases.h"
#include "file_cases.h"

namespace file_envelope_cases {

using file_cases::Fixture;
using tesser::Api;
using tesser::FileSession;
using tesser::Status;

// A line transport and what it wrote.
struct Line {
    cases::Lines lines;
    tesser::LineTransport t;
    explicit Line(Api& api) : t(api, [this](const char* d, size_t n) { lines.add(d, n); }) {}
    std::string send(const std::string& text) {
        size_t before = lines.out.size();
        t.feed(text.data(), text.size());
        t.feed('\n');
        if (lines.out.size() != before + 1) return "<" + std::to_string(lines.out.size() - before) + " lines>";
        return lines.out.back();
    }
};

inline std::string b64(const std::string& s) {
    std::string out;
    tesser::detail::base64Encode(reinterpret_cast<const uint8_t*>(s.data()), s.size(), out);
    return out;
}

// Downloads `path` over the line in chunks of `length`, checking offsets.
inline std::string downloadAll(Line& line, const char* path, size_t length) {
    std::string out;
    for (int i = 0; i < 100; i++) {
        std::string r = line.send("{\"op\":\"download\",\"path\":\"" + std::string(path) +
                                  "\",\"offset\":" + std::to_string(out.size()) +
                                  ",\"length\":" + std::to_string(length) + "}");
        JsonDocument doc;
        deserializeJson(doc, r);
        if (doc["status"] != "ok") return r;
        if (doc["body"]["offset"].as<size_t>() != out.size()) return "bad offset: " + r;
        std::vector<uint8_t> bytes;
        if (!tesser::detail::base64Decode(doc["body"]["data"].as<const char*>(), bytes)) return "bad base64: " + r;
        out.append(bytes.begin(), bytes.end());
        if (doc["body"]["end"] == true) return out;
    }
    return "no end";
}

// Uploads `data` over the line in chunks of `chunk`; returns the last reply.
inline std::string uploadAll(Line& line, const char* path, const std::string& data, size_t chunk) {
    std::string r;
    size_t at = 0;
    do {
        size_t n = data.size() - at < chunk ? data.size() - at : chunk;
        std::string env = "{\"id\":" + std::to_string(at) + ",\"op\":\"upload\",\"path\":\"" + path +
                          "\",\"offset\":" + std::to_string(at) + ",\"data\":\"" + b64(data.substr(at, n)) + "\"";
        if (at == 0) env += ",\"size\":" + std::to_string(data.size());
        r = line.send(env + "}");
        at += n;
        if (r.find("\"status\":\"ok\"") == std::string::npos) return r;
    } while (at < data.size());
    return r;
}

TEST(file_base64) {
    // RFC 4648's vectors.
    const char* plain[] = {"", "f", "fo", "foo", "foob", "fooba", "foobar"};
    const char* coded[] = {"", "Zg==", "Zm8=", "Zm9v", "Zm9vYg==", "Zm9vYmE=", "Zm9vYmFy"};
    for (int i = 0; i < 7; i++) {
        CHECK_EQ(b64(plain[i]), coded[i]);
        std::vector<uint8_t> out;
        CHECK(tesser::detail::base64Decode(coded[i], out));
        CHECK_EQ(std::string(out.begin(), out.end()), plain[i]);
    }
    std::string all;
    for (int c = 0; c < 256; c++) all += char(c);
    std::vector<uint8_t> out;
    CHECK(tesser::detail::base64Decode(b64(all), out));
    CHECK_EQ(std::string(out.begin(), out.end()), all);
    CHECK(!tesser::detail::base64Decode("Zm9", out));     // length
    CHECK(!tesser::detail::base64Decode("Zm9!", out));    // alphabet
    CHECK(!tesser::detail::base64Decode("Zg==Zg==", out));  // padding inside
    CHECK(!tesser::detail::base64Decode("====", out));
}

TEST(file_envelope_download_again_for_less) {
    // A chunk asked again with a smaller length (a gateway short of memory)
    // sends its start; the rest, already read, goes first with the next.
    Fixture f;
    Line line(f.api);
    CHECK(line.send("{\"id\":1,\"op\":\"download\",\"path\":\"/sys/config\",\"length\":2}").find("\"data\":\"eyI=\"") !=
          std::string::npos);
    CHECK_EQ(line.send("{\"id\":2,\"op\":\"download\",\"path\":\"/sys/config\",\"offset\":2,\"length\":6}"),
             "{\"id\":2,\"status\":\"ok\",\"body\":{\"offset\":2,\"data\":\"bGV2ZWwi\",\"end\":false}}");
    CHECK_EQ(line.send("{\"id\":3,\"op\":\"download\",\"path\":\"/sys/config\",\"offset\":2,\"length\":3}"),
             "{\"id\":3,\"status\":\"ok\",\"body\":{\"offset\":2,\"data\":\"bGV2\",\"end\":false}}");
    CHECK_EQ(line.send("{\"id\":4,\"op\":\"download\",\"path\":\"/sys/config\",\"offset\":8}"),
             "{\"id\":4,\"status\":\"bad_request\",\"body\":{\"error\":\"bad_request\",\"path\":\"/sys/config\","
             "\"message\":\"offset must be 5\"}}");
    CHECK_EQ(line.send("{\"id\":5,\"op\":\"download\",\"path\":\"/sys/config\",\"offset\":5}"),
             "{\"id\":5,\"status\":\"ok\",\"body\":{\"offset\":5,\"data\":\"ZWwiOjN9\",\"end\":true}}");
}

TEST(file_envelope_download) {
    Fixture f;
    Line line(f.api);
    // The opening reply describes the file; each chunk gives its offset.
    CHECK_EQ(line.send("{\"id\":1,\"op\":\"download\",\"path\":\"/sys/config\",\"length\":4}"),
             "{\"id\":1,\"status\":\"ok\",\"body\":{\"size\":11,\"filename\":\"config\",\"contentType\":"
             "\"application/json\",\"chunk\":4096,\"offset\":0,\"data\":\"eyJsZQ==\",\"end\":false}}");
    CHECK_EQ(line.send("{\"id\":2,\"op\":\"download\",\"path\":\"/sys/config\",\"offset\":4,\"length\":4}"),
             "{\"id\":2,\"status\":\"ok\",\"body\":{\"offset\":4,\"data\":\"dmVsIg==\",\"end\":false}}");
    // Only the next offset, or the last chunk's again (its reply was lost).
    CHECK_EQ(line.send("{\"id\":3,\"op\":\"download\",\"path\":\"/sys/config\",\"offset\":4,\"length\":4}"),
             "{\"id\":3,\"status\":\"ok\",\"body\":{\"offset\":4,\"data\":\"dmVsIg==\",\"end\":false}}");
    CHECK_EQ(line.send("{\"id\":4,\"op\":\"download\",\"path\":\"/sys/config\",\"offset\":2}"),
             "{\"id\":4,\"status\":\"bad_request\",\"body\":{\"error\":\"bad_request\",\"path\":\"/sys/config\","
             "\"message\":\"offset must be 8\"}}");
    // Another client finds the path busy meanwhile.
    CHECK(file_cases::download(f.api, "/sys/config", f.admin()).find("\"busy\"") != std::string::npos);
    CHECK_EQ(line.send("{\"id\":5,\"op\":\"download\",\"path\":\"/sys/config/\",\"offset\":8}"),
             "{\"id\":5,\"status\":\"ok\",\"body\":{\"offset\":8,\"data\":\"OjN9\",\"end\":true}}");
    // The end releases the path; the last chunk can still be asked again.
    CHECK_EQ(file_cases::download(f.api, "/sys/config", f.admin()), "{\"level\":3}");
    CHECK_EQ(line.send("{\"id\":6,\"op\":\"download\",\"path\":\"/sys/config\",\"offset\":8}"),
             "{\"id\":6,\"status\":\"ok\",\"body\":{\"offset\":8,\"data\":\"OjN9\",\"end\":true}}");
    CHECK_EQ(line.send("{\"id\":7,\"op\":\"download\",\"path\":\"/sys/config\",\"offset\":11}"),
             "{\"id\":7,\"status\":\"ok\",\"body\":{\"offset\":11,\"data\":\"\",\"end\":true}}");

    // Whole files, in any chunk size; unknown sizes end with an empty chunk.
    CHECK_EQ(downloadAll(line, "/sys/config", 3), "{\"level\":3}");
    CHECK_EQ(downloadAll(line, "/sys/config", 100), "{\"level\":3}");
    file_cases::upload(f.api, "/sys/firmware", "core-dump-bytes", f.admin());
    CHECK_EQ(downloadAll(line, "/sys/coredump", 5), "core-dump-bytes");
    CHECK_EQ(line.send("{\"op\":\"download\",\"path\":\"/sys/coredump\"}"),
             "{\"status\":\"ok\",\"body\":{\"filename\":\"core.elf\",\"contentType\":\"application/octet-stream\","
             "\"chunk\":4096,\"offset\":0,\"data\":\"Y29yZS1kdW1wLWJ5dGVz\",\"end\":true}}");
    // In list elements too.
    Api api;
    file_cases::Dir dir(api);
    Line l2(api);
    CHECK_EQ(downloadAll(l2, "/files/entries/notes.txt/content", 2), "hello");

    // Refusals.
    CHECK(line.send("{\"id\":8,\"op\":\"download\",\"path\":\"/sys/firmware\"}").find("not_allowed") !=
          std::string::npos);
    CHECK_EQ(line.send("{\"id\":9,\"op\":\"download\",\"path\":\"/sys/level\"}"),
             "{\"id\":9,\"status\":\"not_allowed\",\"body\":{\"error\":\"not_allowed\",\"path\":\"/sys/level\","
             "\"message\":\"not a file\"}}");
    CHECK(line.send("{\"id\":10,\"op\":\"download\",\"path\":\"/sys/nope\"}").find("not_found") != std::string::npos);
    CHECK(line.send("{\"id\":11,\"op\":\"download\",\"path\":\"/sys/config\",\"length\":0}").find("bad_request") !=
          std::string::npos);
    CHECK(line.send("{\"id\":12,\"op\":\"download\",\"path\":\"/sys/coredump\",\"offset\":5}")
              .find("no download in progress") != std::string::npos);
    CHECK(line.send("{\"id\":13,\"op\":\"download\",\"path\":\"/sys/config\",\"offset\":-1}").find("bad_request") !=
          std::string::npos);
    CHECK_EQ(line.send("{\"id\":[1],\"op\":\"download\",\"path\":\"/sys/config\"}"),
             "{\"status\":\"bad_request\",\"body\":{\"error\":\"bad_request\",\"path\":\"/\",\"message\":\"id must be a scalar\"}}");
}

TEST(file_envelope_download_name) {
    // The opening envelope's filename goes to the handler
    // (FileRequest::filename), as an upload's does.
    Api api;
    file_cases::Dir dir(api);
    Line line(api);
    CHECK_EQ(line.send("{\"id\":1,\"op\":\"download\",\"path\":\"/files/file\",\"filename\":\"notes.txt\"}"),
             "{\"id\":1,\"status\":\"ok\",\"body\":{\"size\":5,\"filename\":\"notes.txt\",\"contentType\":"
             "\"application/octet-stream\",\"chunk\":4096,\"offset\":0,\"data\":\"aGVsbG8=\",\"end\":true}}");
    CHECK_EQ(line.send("{\"id\":2,\"op\":\"download\",\"path\":\"/files/file\",\"filename\":\"nope\"}"),
             "{\"id\":2,\"status\":\"not_found\",\"body\":{\"error\":\"not_found\",\"path\":\"/files/file\","
             "\"message\":\"no such file\"}}");
    CHECK(line.send("{\"op\":\"download\",\"path\":\"/files/file\"}").find("the file has no name") !=
          std::string::npos);
    CHECK_EQ(line.send("{\"op\":\"download\",\"path\":\"/files/file\",\"filename\":3}"),
             "{\"status\":\"bad_request\",\"body\":{\"error\":\"bad_request\",\"path\":\"/files/file\","
             "\"message\":\"filename must be a string\"}}");
    // Only the opening envelope's counts: a later one's is ignored.
    CHECK(line.send("{\"op\":\"download\",\"path\":\"/files/file\",\"filename\":\"cal.json\",\"length\":2}")
              .find("\"data\":\"eyI=\"") != std::string::npos);
    CHECK(line.send("{\"op\":\"download\",\"path\":\"/files/file\",\"filename\":\"notes.txt\",\"offset\":2}")
              .find("\"data\":\"ayI6MX0=\"") != std::string::npos);
}

TEST(file_envelope_chunk_limits) {
    Fixture f;
    Line line(f.api);
    // Chunks fit the transports' limits: a download reply maxResponse, an
    // upload envelope maxRequestBody, each with room for the rest.
    CHECK_EQ(FileSession::downloadChunk(f.api.config()), 4096u);
    CHECK_EQ(FileSession::uploadChunk(f.api.config()), 2880u);
    f.api.config().maxResponse = 1024;
    CHECK_EQ(FileSession::downloadChunk(f.api.config()), 576u);
    std::string r = line.send("{\"op\":\"download\",\"path\":\"/sys/config\",\"length\":100000}");
    CHECK(r.find("\"chunk\":576") != std::string::npos);
    CHECK(r.find("\"end\":true") != std::string::npos);
    // A large file in the largest chunks: base64 of 2880 bytes fits a line.
    std::string big;
    for (int i = 0; i < 6000; i++) big += char('a' + i % 26);
    Api api;
    std::string got;
    api.file("big").maxSize(10000).text([&big] { return big; },
                                        [&got](std::string_view text, tesser::JsonWriter&) {
                                            got = std::string(text);
                                            return tesser::Check::ok();
                                        });
    Line l2(api);
    CHECK_EQ(uploadAll(l2, "/big", big, FileSession::uploadChunk(api.config())), "{\"id\":5760,\"status\":\"ok\",\"body\":null}");
    CHECK_EQ(got, big);
    CHECK_EQ(l2.t.overflows(), 0u);
    CHECK_EQ(downloadAll(l2, "/big", 100000), big);
}

TEST(file_envelope_crc32) {
    // The check value of CRC-32 (IEEE, as zlib's), and of base64 text.
    const char* nine = "123456789";
    CHECK_EQ(tesser::detail::crc32(reinterpret_cast<const uint8_t*>(nine), 9), 0xCBF43926u);
    uint32_t sum = 0;
    CHECK(tesser::detail::crc32OfBase64("eyJsZQ==", sum));
    CHECK_EQ(sum, 1378081651u);
    CHECK(!tesser::detail::crc32OfBase64("eyJsZQ=", sum));

    Fixture f;
    Line line(f.api);
    // An upload chunk with a crc32 that doesn't match its data (bytes lost
    // on a line, still base64) is refused, and the transfer stays open.
    CHECK_EQ(line.send("{\"id\":1,\"op\":\"upload\",\"path\":\"/sys/firmware\",\"size\":6}"),
             "{\"id\":1,\"status\":\"ok\",\"body\":{\"received\":0,\"chunk\":2880}}");
    CHECK_EQ(line.send("{\"id\":2,\"op\":\"upload\",\"path\":\"/sys/firmware\",\"offset\":0,\"data\":\"YWJjZGVm\","
                       "\"crc32\":3094309647}"),
             "{\"id\":2,\"status\":\"bad_request\",\"body\":{\"error\":\"bad_request\",\"reason\":\"checksum\","
             "\"path\":\"/sys/firmware\",\"message\":\"the data doesn't match its crc32: send the chunk again\"}}");
    CHECK(line.send("{\"id\":3,\"op\":\"upload\",\"path\":\"/sys/firmware\",\"offset\":0,\"data\":\"YWJjZGVm\","
                    "\"crc32\":-1}")
              .find("crc32 must be") != std::string::npos);
    CHECK_EQ(line.send("{\"v\":2,\"id\":4,\"op\":\"upload\",\"path\":\"/sys/firmware\",\"offset\":0,"
                       "\"data\":\"YWJjZGVm\",\"crc32\":1267612143}"),
             "{\"id\":4,\"status\":\"ok\",\"body\":{\"bytes\":6}}");
    CHECK_EQ(f.ram.data, "abcdef");
    // A download reply carries its chunk's crc32 when asked.
    CHECK_EQ(line.send("{\"v\":2,\"id\":5,\"op\":\"download\",\"path\":\"/sys/config\",\"length\":4,\"crc32\":true}"),
             "{\"id\":5,\"status\":\"ok\",\"body\":{\"size\":11,\"filename\":\"config\",\"contentType\":"
             "\"application/json\",\"chunk\":4096,\"offset\":0,\"data\":\"eyJsZQ==\",\"crc32\":1378081651,\"end\":false}}");
    CHECK(line.send("{\"id\":6,\"op\":\"download\",\"path\":\"/sys/config\",\"crc32\":1}").find("crc32 must be a boolean") !=
          std::string::npos);
}

TEST(file_envelope_upload) {
    Fixture f;
    Line line(f.api);
    // The open gives the size (and a name); replies count the bytes received
    // and give the largest chunk; the last one is the sink's reply.
    CHECK_EQ(line.send("{\"id\":1,\"op\":\"upload\",\"path\":\"/sys/firmware\",\"size\":16,\"filename\":\"fw.bin\","
                       "\"data\":\"SU1BR0Ut\"}"),
             "{\"id\":1,\"status\":\"ok\",\"body\":{\"received\":6,\"chunk\":2880}}");
    CHECK_EQ(line.send("{\"id\":2,\"op\":\"upload\",\"path\":\"/sys/firmware\",\"offset\":6,\"data\":\"MDEyMzQ1\"}"),
             "{\"id\":2,\"status\":\"ok\",\"body\":{\"received\":12}}");
    // A chunk sent again is acknowledged; only new bytes are written.
    CHECK_EQ(line.send("{\"id\":3,\"op\":\"upload\",\"path\":\"/sys/firmware\",\"offset\":6,\"data\":\"MDEyMzQ1\"}"),
             "{\"id\":3,\"status\":\"ok\",\"body\":{\"received\":12}}");
    // A gap isn't.
    CHECK_EQ(line.send("{\"id\":4,\"op\":\"upload\",\"path\":\"/sys/firmware\",\"offset\":13,\"data\":\"Njc4OQ==\"}"),
             "{\"id\":4,\"status\":\"bad_request\",\"body\":{\"error\":\"bad_request\",\"path\":\"/sys/firmware\","
             "\"message\":\"offset must be at most 12\"}}");
    CHECK(line.send("{\"id\":5,\"op\":\"upload\",\"path\":\"/sys/firmware\",\"offset\":12,\"data\":\"Njc\"}")
              .find("data must be base64") != std::string::npos);
    CHECK(line.send("{\"id\":6,\"op\":\"upload\",\"path\":\"/sys/config\",\"offset\":12,\"data\":\"Njc4OQ==\"}")
              .find("no upload in progress") != std::string::npos);
    CHECK_EQ(f.ram.finished, 0);
    CHECK_EQ(line.send("{\"id\":7,\"op\":\"upload\",\"path\":\"/sys/firmware\",\"offset\":12,\"data\":\"Njc4OQ==\"}"),
             "{\"id\":7,\"status\":\"ok\",\"body\":{\"bytes\":16}}");
    CHECK_EQ(f.ram.data, "IMAGE-0123456789");
    CHECK_EQ(f.ram.finished, 1);
    // Over: the last chunk sent again (its reply was lost) is acknowledged,
    // not written. Other bytes, another offset or path find nothing open.
    const char* last = "{\"id\":8,\"op\":\"upload\",\"path\":\"/sys/firmware\",\"offset\":12,\"data\":\"Njc4OQ==\"}";
    CHECK_EQ(line.send(last), "{\"id\":8,\"status\":\"ok\",\"body\":{\"received\":16}}");
    CHECK_EQ(line.send(last), "{\"id\":8,\"status\":\"ok\",\"body\":{\"received\":16}}");
    CHECK_EQ(f.ram.finished, 1);
    for (const char* other : {"\"path\":\"/sys/firmware\",\"offset\":12,\"data\":\"Njc4OA==\"",
                              "\"path\":\"/sys/firmware\",\"offset\":6,\"data\":\"MDEyMzQ1\"",
                              "\"path\":\"/sys/config\",\"offset\":12,\"data\":\"Njc4OQ==\""}) {
        CHECK(line.send(std::string("{\"op\":\"upload\",") + other + "}").find("no upload in progress") !=
              std::string::npos);
    }
    // Another transfer, even one refused, forgets it.
    line.send("{\"op\":\"download\",\"path\":\"/none\"}");
    CHECK(line.send(last).find("no upload in progress") != std::string::npos);

    // Opened without data (to learn the chunk size), then sent from offset 0:
    // only "size" opens an upload.
    CHECK_EQ(line.send("{\"op\":\"upload\",\"path\":\"/sys/firmware\",\"size\":4}"),
             "{\"status\":\"ok\",\"body\":{\"received\":0,\"chunk\":2880}}");
    CHECK_EQ(line.send("{\"op\":\"upload\",\"path\":\"/sys/firmware\",\"offset\":0,\"data\":\"YWJjZA==\"}"),
             "{\"status\":\"ok\",\"body\":{\"bytes\":4}}");
    CHECK(line.send("{\"op\":\"upload\",\"path\":\"/sys/firmware\",\"data\":\"YWI=\"}")
              .find("no upload in progress") != std::string::npos);

    // In one envelope; with the data in any chunks; a text() file.
    CHECK_EQ(line.send("{\"id\":9,\"op\":\"upload\",\"path\":\"/sys/firmware\",\"size\":16,"
                       "\"data\":\"SU1BR0UtMDEyMzQ1Njc4OQ==\"}"),
             "{\"id\":9,\"status\":\"ok\",\"body\":{\"bytes\":16}}");
    CHECK_EQ(uploadAll(line, "/sys/firmware", "abcdefghijklmnopqrstuvwxyz", 5),
             "{\"id\":25,\"status\":\"ok\",\"body\":{\"bytes\":26}}");
    CHECK_EQ(f.ram.data, "abcdefghijklmnopqrstuvwxyz");
    CHECK_EQ(uploadAll(line, "/sys/config", "{\"level\":7}", 4), "{\"id\":8,\"status\":\"ok\",\"body\":\"saved\"}");
    CHECK_EQ(f.config, "{\"level\":7}");
    // A name, for the handler.
    Api api;
    file_cases::Dir dir(api);
    Line l2(api);
    CHECK_EQ(l2.send("{\"op\":\"upload\",\"path\":\"/files/upload\",\"size\":2,\"filename\":\"n.txt\",\"data\":\"YWI=\"}"),
             "{\"status\":\"ok\",\"body\":\"n.txt\"}");
    CHECK_EQ(*dir.find("n.txt"), "ab");

    // Refusals: size, access, the handler, the sink.
    CHECK(line.send("{\"op\":\"upload\",\"path\":\"/sys/firmware\",\"size\":4,\"offset\":2}").find("offset 0") !=
          std::string::npos);
    CHECK(line.send("{\"op\":\"upload\",\"path\":\"/sys/firmware\",\"size\":\"4\"}").find("size must be") !=
          std::string::npos);
    CHECK(line.send("{\"op\":\"upload\",\"path\":\"/sys/firmware\",\"size\":65}").find("too_large") != std::string::npos);
    CHECK(line.send("{\"op\":\"upload\",\"path\":\"/sys/firmware\",\"size\":2,\"data\":\"YWI=\"}").find("not an image") !=
          std::string::npos);
    CHECK(line.send("{\"op\":\"upload\",\"path\":\"/sys/coredump\",\"size\":4}").find("not_allowed") != std::string::npos);
    CHECK(line.send("{\"op\":\"upload\",\"path\":\"/sys/level\",\"size\":4}").find("not a file") != std::string::npos);
    CHECK(line.send("{\"op\":\"upload\",\"path\":\"/sys/firmware\",\"size\":4,\"data\":\"YWJjZGU=\"}")
              .find("more bytes than announced") != std::string::npos);
    f.ram.failAt = 0;
    int aborted = f.ram.aborted;
    CHECK(line.send("{\"op\":\"upload\",\"path\":\"/sys/firmware\",\"size\":8,\"data\":\"YWJjZA==\"}")
              .find("flash write failed") != std::string::npos);
    CHECK_EQ(f.ram.aborted, aborted + 1);
    f.ram.failAt = -1;
    Line guest(f.api);
    guest.t.setAuthenticated(false);
    CHECK(guest.send("{\"op\":\"upload\",\"path\":\"/sys/firmware\",\"size\":4}").find("unauthorized") !=
          std::string::npos);
}

TEST(file_envelope_session_lifetime) {
    Fixture f;
    f.api.authenticate([](std::string_view token) { return token == "t" ? tesser::Access::Admin : tesser::Access::Public; });
    Line line(f.api);
    line.t.setAuthenticated(false);
    CHECK(line.send("{\"op\":\"auth\",\"token\":\"t\"}").find("admin") != std::string::npos);
    CHECK(line.send("{\"op\":\"upload\",\"path\":\"/sys/firmware\",\"size\":8,\"data\":\"YWJjZA==\"}")
              .find("\"received\":4") != std::string::npos);
    // A new transfer replaces the last: the upload is aborted.
    CHECK(line.send("{\"op\":\"download\",\"path\":\"/sys/config\",\"length\":1}").find("\"end\":false") !=
          std::string::npos);
    CHECK_EQ(f.ram.aborted, 1);
    CHECK(line.send("{\"op\":\"upload\",\"path\":\"/sys/firmware\",\"size\":8,\"data\":\"YWJjZA==\"}")
              .find("\"received\":4") != std::string::npos);
    // Signing out ends it: it was opened at the higher level.
    CHECK(line.send("{\"op\":\"auth\"}").find("public") != std::string::npos);
    CHECK_EQ(f.ram.aborted, 2);
    CHECK(line.send("{\"op\":\"upload\",\"path\":\"/sys/firmware\",\"offset\":4,\"data\":\"YWJjZA==\"}")
              .find("no upload in progress") != std::string::npos);
    // reset() (a Bluetooth disconnection) and the transport's end too.
    line.send("{\"op\":\"auth\",\"token\":\"t\"}");
    line.send("{\"op\":\"upload\",\"path\":\"/sys/firmware\",\"size\":8,\"data\":\"YWJjZA==\"}");
    line.t.reset();
    CHECK_EQ(f.ram.aborted, 3);
    {
        Line other(f.api);
        other.send("{\"op\":\"upload\",\"path\":\"/sys/firmware\",\"size\":8,\"data\":\"YWJjZA==\"}");
        CHECK(line.send("{\"op\":\"auth\",\"token\":\"t\"}").find("admin") != std::string::npos);
        CHECK(line.send("{\"op\":\"upload\",\"path\":\"/sys/firmware\",\"size\":8}").find("\"busy\"") !=
              std::string::npos);
    }
    CHECK_EQ(f.ram.aborted, 4);
    CHECK(line.send("{\"op\":\"upload\",\"path\":\"/sys/firmware\",\"size\":8}").find("\"received\":0") !=
          std::string::npos);
}

// A transfer opened at a level the client lost (its token revoked,
// Api::tokensChanged()) ends at its next chunk.
TEST(file_envelope_token_revoked) {
    Fixture f;
    bool valid = true;
    f.api.authenticate([&](std::string_view token) {
        return valid && token == "t" ? tesser::Access::Admin : tesser::Access::Public;
    });
    Line line(f.api);
    line.t.setAuthenticated(false);
    CHECK(line.send("{\"op\":\"auth\",\"token\":\"t\"}").find("admin") != std::string::npos);
    CHECK(line.send("{\"op\":\"upload\",\"path\":\"/sys/firmware\",\"size\":8,\"data\":\"YWJjZA==\"}")
              .find("\"received\":4") != std::string::npos);
    valid = false;
    f.api.tokensChanged();
    CHECK(line.send("{\"op\":\"upload\",\"path\":\"/sys/firmware\",\"offset\":4,\"data\":\"YWJjZA==\"}")
              .find("no upload in progress") != std::string::npos);
    CHECK_EQ(f.ram.aborted, 1);
    // Valid again: a transfer opened since goes on.
    valid = true;
    CHECK(line.send("{\"op\":\"upload\",\"path\":\"/sys/firmware\",\"size\":8,\"data\":\"YWJjZA==\"}")
              .find("\"received\":4") != std::string::npos);
    f.api.tokensChanged();
    CHECK(line.send("{\"op\":\"upload\",\"path\":\"/sys/firmware\",\"offset\":4,\"data\":\"YWJjZA==\"}")
              .find("\"error\"") == std::string::npos);  // finished
    CHECK_EQ(f.ram.aborted, 1);
}

TEST(file_envelope_idle_takeover) {
    Fixture f;
    Line a(f.api), b(f.api);
    CHECK(a.send("{\"op\":\"upload\",\"path\":\"/sys/firmware\",\"size\":8,\"data\":\"YWJjZA==\"}")
              .find("\"received\":4") != std::string::npos);
    // A transfer that moved nothing for transferIdleMs is taken over by the
    // next one to the same path; its client learns it on its next chunk.
    f.api.config().transferIdleMs = 0;  // never
    CHECK(b.send("{\"op\":\"upload\",\"path\":\"/sys/firmware\",\"size\":4}").find("\"busy\"") != std::string::npos);
    f.api.config().transferIdleMs = 1;
    uint32_t t0 = tesser::millis32();
    while (tesser::millis32() - t0 < 3) {
    }
    CHECK(b.send("{\"op\":\"upload\",\"path\":\"/sys/firmware\",\"size\":4}").find("\"received\":0") !=
          std::string::npos);
    CHECK_EQ(f.ram.aborted, 1);
    CHECK_EQ(a.send("{\"op\":\"upload\",\"path\":\"/sys/firmware\",\"offset\":4,\"data\":\"YWJjZA==\"}"),
             "{\"status\":\"timeout\",\"body\":{\"error\":\"timeout\",\"reason\":\"idle\",\"path\":\"/sys/firmware\",\"message\":"
             "\"the transfer was idle too long\"}}");
    // A busy transfer isn't idle, however long ago it started.
    f.api.config().transferIdleMs = 30000;
    CHECK_EQ(b.send("{\"op\":\"upload\",\"path\":\"/sys/firmware\",\"offset\":0,\"size\":4,\"data\":\"YWJjZA==\"}"),
             "{\"status\":\"ok\",\"body\":{\"bytes\":4}}");
}

TEST(file_envelope_resume) {
    Fixture f;
    Line line(f.api);
    // Opened with a name, and 4 bytes received.
    CHECK(line.send("{\"op\":\"upload\",\"path\":\"/sys/firmware\",\"size\":8,\"filename\":\"fw.bin\",\"data\":\"YWJjZA==\"}")
              .find("\"received\":4") != std::string::npos);
    // Opened again by the same session, same size and name: it goes on from
    // 4. The opening's data is a chunk at 0: its first 4 bytes are already
    // held, so nothing is written.
    CHECK_EQ(line.send("{\"op\":\"upload\",\"path\":\"/sys/firmware\",\"size\":8,\"filename\":\"fw.bin\","
                       "\"data\":\"YWJjZA==\"}"),
             "{\"status\":\"ok\",\"body\":{\"received\":4,\"chunk\":2880}}");
    CHECK_EQ(f.ram.aborted, 0);
    // A name left out on a reopen doesn't match "fw.bin": it starts again.
    CHECK(line.send("{\"op\":\"upload\",\"path\":\"/sys/firmware\",\"size\":8}").find("\"received\":0") !=
          std::string::npos);
    CHECK_EQ(f.ram.aborted, 1);
    // The upload goes on from where it was: 4 bytes sent again, then the rest.
    CHECK(line.send("{\"op\":\"upload\",\"path\":\"/sys/firmware\",\"offset\":0,\"data\":\"YWJjZA==\"}")
              .find("\"received\":4") != std::string::npos);
    CHECK(line.send("{\"op\":\"upload\",\"path\":\"/sys/firmware\",\"offset\":4,\"data\":\"ZWZnaA==\"}")
              .find("\"bytes\":8") != std::string::npos);
    CHECK_EQ(f.ram.data, "abcdefgh");
    CHECK_EQ(f.ram.finished, 1);
    // A reopen with the whole upload's data, after 4 bytes arrived, writes
    // the rest and ends it with the upload's reply.
    CHECK(line.send("{\"op\":\"upload\",\"path\":\"/sys/firmware\",\"size\":8,\"data\":\"YWJjZA==\"}")
              .find("\"received\":4") != std::string::npos);
    CHECK_EQ(line.send("{\"op\":\"upload\",\"path\":\"/sys/firmware\",\"size\":8,\"data\":\"YWJjZGVmZ2g=\"}"),
             "{\"status\":\"ok\",\"body\":{\"bytes\":8}}");
    CHECK_EQ(f.ram.finished, 2);

    // Another size, or another name, starts again.
    CHECK(line.send("{\"op\":\"upload\",\"path\":\"/sys/firmware\",\"size\":8,\"filename\":\"a.bin\",\"data\":\"YWJjZA==\"}")
              .find("\"received\":4") != std::string::npos);
    CHECK(line.send("{\"op\":\"upload\",\"path\":\"/sys/firmware\",\"size\":8,\"filename\":\"b.bin\"}")
              .find("\"received\":0") != std::string::npos);
    CHECK(line.send("{\"op\":\"upload\",\"path\":\"/sys/firmware\",\"size\":9,\"filename\":\"b.bin\"}")
              .find("\"received\":0") != std::string::npos);
    CHECK_EQ(f.ram.aborted, 3);

    // A session that didn't open the upload is refused, as before: busy
    // while the upload is active (transferIdleMs is 30 s in the fixture).
    Line other(f.api);
    CHECK(other.send("{\"op\":\"upload\",\"path\":\"/sys/firmware\",\"size\":9,\"filename\":\"b.bin\"}")
              .find("\"busy\"") != std::string::npos);
    // An opening at an offset isn't a reopen: it is refused, as before.
    CHECK(line.send("{\"op\":\"upload\",\"path\":\"/sys/firmware\",\"offset\":4,\"size\":9,\"filename\":\"b.bin\"}")
              .find("offset 0") != std::string::npos);
}

// A writer thread changes Config::transferIdleMs at runtime under
// tesser::Lock (Api::Lock), while this line's session reopens its upload
// (FileSession::upload's resume check) and ticks LineTransport::tick()
// repeatedly. The reads of transferIdleMs must snapshot under the API lock
// (as datagram_server.cpp does), so under ThreadSanitizer there is no race
// between the write and either read.
TEST(file_envelope_transfer_idle_ms_under_lock) {
    Fixture f;
    Line line(f.api);
    // Opened with a name, and 4 bytes received.
    CHECK(line.send("{\"op\":\"upload\",\"path\":\"/sys/firmware\",\"size\":8,\"filename\":\"fw.bin\",\"data\":\"YWJjZA==\"}")
              .find("\"received\":4") != std::string::npos);
    // A writer thread flips transferIdleMs under tesser::Lock while this
    // thread reopens the upload (FileSession::upload's resume check reads
    // it) and ticks the line (LineTransport::tick reads it). Both values
    // are far past the elapsed time, so every reopen must resume from 4
    // and no tick may expire the upload; under ThreadSanitizer the locked
    // snapshots in the library are what keep the reads race-free.
    std::atomic<bool> stop{false};
    std::thread writer([&] {
        bool high = false;
        while (!stop.load()) {
            {
                tesser::Lock lock(f.api);
                f.api.config().transferIdleMs = high ? 60000 : 30000;
            }
            high = !high;
            // At least one scheduler tick (10 ms): below that ESP-IDF's
            // usleep busy-waits (esp_rom_delay_us) and the writer never
            // yields, starving the main task on the chip (it hung here
            // before SERVING). The host is unaffected either way.
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
        }
    });
    for (int i = 0; i < 200; i++) {
        CHECK_EQ(line.send("{\"op\":\"upload\",\"path\":\"/sys/firmware\",\"size\":8,\"filename\":\"fw.bin\","
                           "\"data\":\"YWJjZA==\"}"),
                 "{\"status\":\"ok\",\"body\":{\"received\":4,\"chunk\":2880}}");
        line.t.tick(tesser::millis32());
    }
    stop = true;
    writer.join();
    {
        tesser::Lock lock(f.api);
        f.api.config().transferIdleMs = 30000;
    }
    CHECK_EQ(f.ram.aborted, 0);
    CHECK(line.send("{\"op\":\"upload\",\"path\":\"/sys/firmware\",\"offset\":4,\"data\":\"ZWZnaA==\"}")
              .find("\"bytes\":8") != std::string::npos);
    CHECK_EQ(f.ram.data, "abcdefgh");
    CHECK_EQ(f.ram.finished, 1);
}

// A transport's end() waits for the task that ticks its line, and may be
// called with the API lock held: a tick that waited for the lock would
// deadlock (it did on a board, with UartTransport).
TEST(file_envelope_tick_never_waits_for_the_lock) {
    Fixture f;
    f.api.config().transferIdleMs = 1;
    Line line(f.api);
    CHECK(line.send("{\"op\":\"upload\",\"path\":\"/sys/firmware\",\"size\":8,\"data\":\"YWJjZA==\"}")
              .find("\"received\":4") != std::string::npos);
    std::this_thread::sleep_for(std::chrono::milliseconds(20));
    std::atomic<bool> ticked{false};
    std::thread ticker;
    bool returned = false;
    {
        tesser::Lock lock(f.api);
        ticker = std::thread([&] {
            line.t.tick(tesser::millis32());
            ticked = true;
        });
        for (int i = 0; i < 100 && !ticked; i++) std::this_thread::sleep_for(std::chrono::milliseconds(10));
        returned = ticked;
    }
    ticker.join();
    CHECK(returned);
    CHECK_EQ(f.ram.aborted, 0);  // skipped: the lock was taken
    line.t.tick(tesser::millis32());
    CHECK_EQ(f.ram.aborted, 1);
}

TEST(file_envelope_transferring) {
    // transferring(): a transfer under way, not one abandoned.
    Fixture f;
    Line a(f.api);
    CHECK(!f.api.transferring());
    CHECK(a.send("{\"op\":\"upload\",\"path\":\"/sys/firmware\",\"size\":8,\"data\":\"YWJjZA==\"}")
              .find("\"received\":4") != std::string::npos);
    CHECK(f.api.transferring());
    // Idle for transferIdleMs: abandoned, though it holds its path until
    // taken over.
    f.api.config().transferIdleMs = 1;
    uint32_t t0 = tesser::millis32();
    while (tesser::millis32() - t0 < 3) {
    }
    CHECK(!f.api.transferring());
    f.api.config().transferIdleMs = 0;  // never idle
    CHECK(f.api.transferring());
    f.api.config().transferIdleMs = 30000;
    CHECK(a.send("{\"op\":\"upload\",\"path\":\"/sys/firmware\",\"offset\":4,\"data\":\"YWJjZA==\"}")
              .find("\"error\"") == std::string::npos);  // finished
    CHECK(!f.api.transferring());
}

// An upload over the line that goes quiet without disconnecting (the host
// dies mid-upload) must expire on its own once idle for
// Config::transferIdleMs: the sink is dropped (the upload is aborted, the
// device stops being Updating), the path is free for the next upload, and a
// client that comes back learns on its next chunk that the transfer was idle
// too long. Today nothing expires it: expiry runs only on the next claim of
// the same path (Api::claimTransfer).
TEST(file_envelope_idle_expiry) {
    // Scenario: an upload of /sys/firmware over the line sends one chunk,
    // then goes quiet. Pump past the idle bound: the transfer must have
    // expired on its own -- the sink dropped, the path free for a new
    // upload, the quiet client's next chunk answered timeout/idle.
    Fixture f;
    f.api.config().transferIdleMs = 1;
    Line line(f.api);
    CHECK(line.send("{\"op\":\"upload\",\"path\":\"/sys/firmware\",\"size\":8,\"data\":\"YWJjZA==\"}")
              .find("\"received\":4") != std::string::npos);
    // Go quiet past the idle bound, then tick the line: the transfer expires
    // on its own, without a next claim on the path.
    uint32_t t0 = tesser::millis32();
    while (tesser::millis32() - t0 < 3) {
    }
    line.t.tick(tesser::millis32());
    CHECK_EQ(f.ram.aborted, 1);  // the abandoned sink was dropped, not finished
    // The quiet client learns the transfer expired on its next chunk.
    CHECK_EQ(line.send("{\"op\":\"upload\",\"path\":\"/sys/firmware\",\"offset\":4,\"data\":\"ZWZjZA==\"}"),
             "{\"status\":\"timeout\",\"body\":{\"error\":\"timeout\",\"reason\":\"idle\",\"path\":\"/sys/firmware\","
             "\"message\":\"the transfer was idle too long\"}}");
    // The path is free: a new upload opens and completes.
    CHECK_EQ(line.send("{\"op\":\"upload\",\"path\":\"/sys/firmware\",\"size\":6,\"data\":\"YWJjZGVm\"}"),
             "{\"status\":\"ok\",\"body\":{\"bytes\":6}}");
    CHECK_EQ(f.ram.data, "abcdef");
    CHECK_EQ(f.ram.finished, 1);
}

// A line's idle expiry is tick-driven: FileSession::expireIfIdle() runs from
// LineTransport::tick(), which the task that feeds the line calls between
// feed() calls -- the UART task (uart_transport.cpp), the Arduino stream's
// poll() (StreamTransport), and the BLE transport's poll() and request task
// (BleTransport): a client that goes quiet without closing or disconnecting
// expires within Config::transferIdleMs instead of holding its path until
// the next claim. This case pins both sides of that contract on the host:
// a quiet upload with the line fed but never ticked keeps holding its path
// (the stale-upload bug those owners had), and once the owner's periodic
// path ticks the line the transfer expires on its own. The owners' wiring is
// platform code (Arduino/ESP-IDF only); this case pins the mechanism they
// call.
TEST(line_idle_expiry_needs_tick) {
    // Scenario: an upload of /sys/firmware over the line sends one chunk,
    // then goes quiet without closing -- the StreamTransport and BLE owner
    // pattern. Its owner keeps feeding the line but never ticks it: past the
    // idle bound the transfer still holds the path (nothing has run
    // expireIfIdle()). When the owner's periodic path ticks the line, the
    // transfer expires on its own: the sink dropped, the path free for a new
    // upload, the quiet client's next chunk answered timeout/idle.
    Fixture f;
    f.api.config().transferIdleMs = 1;
    Line line(f.api);
    CHECK(line.send("{\"op\":\"upload\",\"path\":\"/sys/firmware\",\"size\":8,\"data\":\"YWJjZA==\"}")
              .find("\"received\":4") != std::string::npos);
    // Quiet past the idle bound, the line fed but never ticked: the transfer
    // is idle (api.transferring() says so) but nothing has expired it -- the
    // sink is still open, holding the path (the bug the owners had).
    uint32_t t0 = tesser::millis32();
    while (tesser::millis32() - t0 < 3) {
    }
    CHECK(!f.api.transferring());
    CHECK_EQ(f.ram.aborted, 0);  // no tick: the abandoned sink was not dropped
    // The owner's periodic path ticks the line (as UartTransport's task
    // already does): the transfer expires on its own, without a next claim
    // on the path.
    line.t.tick(tesser::millis32());
    CHECK_EQ(f.ram.aborted, 1);  // the abandoned sink was dropped, not finished
    // The quiet client learns the transfer expired on its next chunk.
    CHECK_EQ(line.send("{\"op\":\"upload\",\"path\":\"/sys/firmware\",\"offset\":4,\"data\":\"ZWZjZA==\"}"),
             "{\"status\":\"timeout\",\"body\":{\"error\":\"timeout\",\"reason\":\"idle\",\"path\":\"/sys/firmware\","
             "\"message\":\"the transfer was idle too long\"}}");
    // The path is free: a new upload opens and completes.
    CHECK_EQ(line.send("{\"op\":\"upload\",\"path\":\"/sys/firmware\",\"size\":6,\"data\":\"YWJjZGVm\"}"),
             "{\"status\":\"ok\",\"body\":{\"bytes\":6}}");
    CHECK_EQ(f.ram.data, "abcdef");
    CHECK_EQ(f.ram.finished, 1);
}

TEST(file_envelope_websocket) {
    // handleEnvelope() (WebSocket) takes the session of the connection.
    Fixture f;
    FileSession files(f.api);
    std::string out;
    auto send = [&](const char* text, FileSession* session) {
        out.clear();
        tesser::handleEnvelope(f.api, text, f.admin(), [&](const std::string& m) { out = m; }, nullptr, nullptr,
                               session);
        return out;
    };
    CHECK_EQ(send("{\"id\":1,\"op\":\"download\",\"path\":\"/sys/config\",\"offset\":0,\"length\":8}", &files),
             "{\"id\":1,\"status\":\"ok\",\"body\":{\"size\":11,\"filename\":\"config\",\"contentType\":"
             "\"application/json\",\"chunk\":4096,\"offset\":0,\"data\":\"eyJsZXZlbCI=\",\"end\":false}}");
    CHECK(files.busy());
    CHECK_EQ(send("{\"id\":2,\"op\":\"download\",\"path\":\"/sys/config\",\"offset\":8,\"length\":8}", &files),
             "{\"id\":2,\"status\":\"ok\",\"body\":{\"offset\":8,\"data\":\"OjN9\",\"end\":true}}");
    // Without a session, they aren't ops.
    CHECK(send("{\"id\":3,\"op\":\"download\",\"path\":\"/sys/config\"}", nullptr).find("bad_request") !=
          std::string::npos);
    files.reset();
    CHECK(!files.busy());
}

// An upload over a WebSocket connection that goes quiet without closing (a
// browser tab dies mid-upload) expires on its own once idle for
// Config::transferIdleMs: the sink is dropped (the upload is aborted, the
// device stops being Updating), the path is free for the next upload, and
// the client's next chunk learns the transfer was idle too long. The
// server's keep-alive timer, which the handshake starts, pumps every open
// connection's session from the httpd task (HttpServer::wsIdlePump()), as
// the line's reader ticks LineTransport::tick().
TEST(file_envelope_websocket_idle_expiry) {
    // Scenario: a WebSocket upload of /sys/firmware sends one chunk, then
    // goes quiet. Pump past the idle bound -- the call the server's keep-alive
    // pump makes for each open WsClient (FileSession::expireIfIdle()) -- then
    // the transfer must have expired on its own: the sink dropped, the path
    // free for a new upload, the quiet client's next chunk answered
    // timeout/idle.
    Fixture f;
    f.api.config().transferIdleMs = 1;
    FileSession files(f.api);
    std::string out;
    auto send = [&](const char* text) {
        out.clear();
        tesser::handleEnvelope(f.api, text, f.admin(), [&](const std::string& m) { out = m; }, nullptr, nullptr,
                               &files);
        return out;
    };
    CHECK(send("{\"id\":1,\"op\":\"upload\",\"path\":\"/sys/firmware\",\"size\":8,\"data\":\"YWJjZA==\"}")
              .find("\"received\":4") != std::string::npos);
    // Go quiet past the idle bound, then pump the session, as the server's
    // keep-alive pump does per open WebSocket: the transfer expires on its
    // own, without a next claim on the path.
    uint32_t t0 = tesser::millis32();
    while (tesser::millis32() - t0 < 3) {
    }
    CHECK(files.expireIfIdle(tesser::millis32(), f.api.config().transferIdleMs));
    CHECK_EQ(f.ram.aborted, 1);  // the abandoned sink was dropped, not finished
    // The quiet client learns the transfer expired on its next chunk.
    CHECK_EQ(send("{\"id\":2,\"op\":\"upload\",\"path\":\"/sys/firmware\",\"offset\":4,\"data\":\"ZWZjZA==\"}"),
             "{\"id\":2,\"status\":\"timeout\",\"body\":{\"error\":\"timeout\",\"reason\":\"idle\","
             "\"path\":\"/sys/firmware\",\"message\":\"the transfer was idle too long\"}}");
    // The path is free: a new upload opens and completes.
    CHECK_EQ(send("{\"id\":3,\"op\":\"upload\",\"path\":\"/sys/firmware\",\"size\":6,\"data\":\"YWJjZGVm\"}"),
             "{\"id\":3,\"status\":\"ok\",\"body\":{\"bytes\":6}}");
    CHECK_EQ(f.ram.data, "abcdef");
    CHECK_EQ(f.ram.finished, 1);
}

TEST(file_envelope_nowtp) {
    using datagram_cases::addr;
    using datagram_cases::Net;
    using datagram_cases::Result;
    Fixture f;
    Net net;
    tesser::DatagramEndpoint server(&f.api, tesser::TransportKind::NowTP, net.sender(addr(2)), net.clockFn());
    tesser::DatagramEndpoint client(nullptr, tesser::TransportKind::NowTP, net.sender(addr(1)), net.clockFn());
    server.trust([](const tesser::PeerAddress&) { return true; });
    net.nodes = {{addr(1), &client}, {addr(2), &server}};
    auto call = [&](const char* envelope) {
        JsonDocument doc;
        deserializeJson(doc, envelope);
        Result r;
        CHECK(client.request(addr(2), doc.as<JsonObjectConst>(), datagram_cases::capture(r)));
        net.run();
        return std::string(tesser::toString(r.status)) + " " + r.body;
    };
    // The client sends any envelope under its own id.
    CHECK_EQ(call("{\"id\":99,\"op\":\"download\",\"path\":\"/sys/config\",\"length\":8}"),
             "ok {\"size\":11,\"filename\":\"config\",\"contentType\":\"application/json\",\"chunk\":4096,"
             "\"offset\":0,\"data\":\"eyJsZXZlbCI=\",\"end\":false}");
    CHECK_EQ(call("{\"op\":\"download\",\"path\":\"/sys/config\",\"offset\":8}"),
             "ok {\"offset\":8,\"data\":\"OjN9\",\"end\":true}");
    CHECK_EQ(call("{\"op\":\"upload\",\"path\":\"/sys/firmware\",\"size\":8,\"data\":\"YWJjZA==\"}"),
             "ok {\"received\":4,\"chunk\":2880}");
    CHECK_EQ(call("{\"op\":\"upload\",\"path\":\"/sys/firmware\",\"offset\":4,\"data\":\"ZWZnaA==\"}"),
             "ok {\"bytes\":8}");
    CHECK_EQ(f.ram.data, "abcdefgh");
    // Uploads must arrive reliably, like sets.
    net.frames.clear();
    const char* up = "{\"id\":4,\"op\":\"upload\",\"path\":\"/sys/firmware\",\"size\":4}";
    server.receive(addr(3), up, strlen(up), false);
    server.process();
    CHECK_EQ(net.frames.size(), 1u);
    if (!net.frames.empty()) CHECK(net.frames[0].text.find("\"status\":\"not_allowed\"") != std::string::npos);
    // A lost peer's transfer is aborted, and so is an idle one.
    CHECK_EQ(call("{\"op\":\"upload\",\"path\":\"/sys/firmware\",\"size\":8,\"data\":\"YWJjZA==\"}"),
             "ok {\"received\":4,\"chunk\":2880}");
    server.forgetPeer(addr(1));
    server.process();
    CHECK_EQ(f.ram.aborted, 1);
    CHECK_EQ(call("{\"op\":\"upload\",\"path\":\"/sys/firmware\",\"size\":8,\"data\":\"YWJjZA==\"}"),
             "ok {\"received\":4,\"chunk\":2880}");
    net.clock += 29000;
    server.process();
    CHECK_EQ(f.ram.aborted, 1);
    net.clock += 1000;
    server.process();
    CHECK_EQ(f.ram.aborted, 2);
    CHECK(call("{\"op\":\"upload\",\"path\":\"/sys/firmware\",\"offset\":4,\"data\":\"ZWZnaA==\"}")
              .find("no upload in progress") != std::string::npos);
}

// A NowTP peer that goes quiet without going away (its route stays up, it
// just has nothing more to send) must not hold its file session past
// Config::transferIdleMs: DESIGN.md section 13.3 drops a peer's session
// "when the peer is lost (below) or after transferIdleMs without a request".
// file_envelope_idle_expiry and file_envelope_websocket_idle_expiry pin the
// line and WebSocket sides; this pins the datagram (NowTP) side. The worker
// (transports/nowtp_transport.cpp taskEntry) calls DatagramEndpoint::process()
// at every wake, which drops idle sessions (EndpointServer::dropFiles,
// datagram_server.cpp); the endpoint's nextTick() wakes the worker at
// usedMs + transferIdleMs, so expiry needs no traffic.
//
// Scenario: a trusted peer uploads the first chunk of /sys/firmware, then
// goes quiet. The endpoint's nextTick() must report the idle bound as its
// next deadline (what the worker sleeps on). Past the bound, one process() --
// what the worker does at each wake -- must drop the peer's session: the sink
// dropped (aborted, not finished), api.transferring() false, a continuation
// chunk answered "no upload in progress", and the path free for the next
// upload, which opens and completes.
TEST(datagram_peer_files_idle_expiry) {
    using datagram_cases::addr;
    using datagram_cases::Net;
    using datagram_cases::Result;
    using tesser::DatagramEndpoint;
    constexpr uint32_t idleMs = 1000;
    constexpr uint32_t none = 1000000;  // "nothing set", as the tests use
    Fixture f;
    f.api.config().transferIdleMs = idleMs;
    Net net;
    DatagramEndpoint server(&f.api, tesser::TransportKind::NowTP, net.sender(addr(2)), net.clockFn());
    DatagramEndpoint client(nullptr, tesser::TransportKind::NowTP, net.sender(addr(1)), net.clockFn());
    server.trust([](const tesser::PeerAddress&) { return true; });
    net.nodes = {{addr(1), &client}, {addr(2), &server}};
    auto call = [&](const char* envelope) {
        JsonDocument doc;
        deserializeJson(doc, envelope);
        Result r;
        CHECK(client.request(addr(2), doc.as<JsonObjectConst>(), datagram_cases::capture(r)));
        net.run();
        return std::string(tesser::toString(r.status)) + " " + r.body;
    };
    // The peer uploads the first chunk of /sys/firmware, then goes quiet.
    CHECK_EQ(call("{\"op\":\"upload\",\"path\":\"/sys/firmware\",\"size\":8,\"data\":\"YWJjZA==\"}"),
             "ok {\"received\":4,\"chunk\":2880}");
    CHECK_EQ(server.fileSessions(), 1u);
    // The endpoint tells the worker when to look again: the idle bound
    // (EndpointServer::nextTick()'s d.at(usedMs + idleMs)), not "nothing set"
    // -- the worker sleeps until then even with no traffic (nowtp_transport's
    // taskEntry caps it at kSleepCapMs).
    tesser::Deadline at(net.clock);
    server.nextTick(at);
    CHECK_EQ(at.delay(none), idleMs);
    // Quiet past the bound: one process() -- what the worker does at each
    // wake -- drops the peer's session on its own, without a next request.
    net.clock += idleMs + 1;
    server.process();
    CHECK_EQ(server.fileSessions(), 0u);
    CHECK_EQ(f.ram.aborted, 1);  // the abandoned sink was dropped, not finished
    CHECK(!f.api.transferring());
    // The quiet client learns the transfer was dropped on its next chunk.
    CHECK(call("{\"op\":\"upload\",\"path\":\"/sys/firmware\",\"offset\":4,\"data\":\"ZWZjZA==\"}")
              .find("no upload in progress") != std::string::npos);
    // The path is free: a new upload opens and completes.
    CHECK_EQ(call("{\"op\":\"upload\",\"path\":\"/sys/firmware\",\"size\":6,\"data\":\"YWJjZGVm\"}"),
             "ok {\"bytes\":6}");
    CHECK_EQ(f.ram.data, "abcdef");
    CHECK_EQ(f.ram.finished, 1);
}

TEST(file_envelope_kept_through_a_link_loss) {
    // NowTP loses a peer whose announcements it missed, though its chunks
    // keep coming (measured relaying a firmware image from DEVKIT-V3 to
    // DEVKIT-R1): a peer heard within the grace keeps its transfer, and one
    // silent that long is forgotten (docs/DESIGN.md section 10.3).
    using datagram_cases::addr;
    using datagram_cases::Net;
    using datagram_cases::Result;
    using tesser::DatagramEndpoint;
    Fixture f;
    Net net;
    DatagramEndpoint server(&f.api, tesser::TransportKind::NowTP, net.sender(addr(2)), net.clockFn());
    DatagramEndpoint client(nullptr, tesser::TransportKind::NowTP, net.sender(addr(1)), net.clockFn());
    server.trust([](const tesser::PeerAddress&) { return true; });
    net.nodes = {{addr(1), &client}, {addr(2), &server}};
    auto call = [&](const char* envelope) {
        JsonDocument doc;
        deserializeJson(doc, envelope);
        Result r;
        CHECK(client.request(addr(2), doc.as<JsonObjectConst>(), datagram_cases::capture(r)));
        net.run();
        return std::string(tesser::toString(r.status)) + " " + r.body;
    };
    const char* first = "{\"op\":\"upload\",\"path\":\"/sys/firmware\",\"size\":8,\"data\":\"YWJjZA==\"}";
    const char* second = "{\"op\":\"upload\",\"path\":\"/sys/firmware\",\"offset\":4,\"data\":\"ZWZnaA==\"}";
    CHECK_EQ(call(first), "ok {\"received\":4,\"chunk\":2880}");
    server.linkLost(addr(1));
    server.process();
    CHECK(server.lossPending(addr(1)));
    CHECK_EQ(f.ram.aborted, 0);
    CHECK_EQ(server.fileSessions(), 1u);
    CHECK_EQ(call(second), "ok {\"bytes\":8}");
    CHECK_EQ(f.ram.data, "abcdefgh");
    CHECK(!server.lossPending(addr(1)));  // heard again
    // Silent for the grace: forgotten after all, and its transfer with it.
    CHECK_EQ(call(first), "ok {\"received\":4,\"chunk\":2880}");
    server.linkLost(addr(1));
    server.process();
    net.clock += DatagramEndpoint::kLossGraceMs - 1;
    server.process();
    CHECK_EQ(f.ram.aborted, 0);
    net.clock += 1;
    server.process();
    CHECK_EQ(f.ram.aborted, 1);
    CHECK(!server.lossPending(addr(1)));
    CHECK_EQ(server.fileSessions(), 0u);
    // A peer already silent that long is forgotten at once.
    CHECK_EQ(call(first), "ok {\"received\":4,\"chunk\":2880}");
    net.clock += DatagramEndpoint::kLossGraceMs;
    server.linkLost(addr(1));
    server.process();
    CHECK_EQ(f.ram.aborted, 2);
    CHECK(!server.lossPending(addr(1)));
    // forgetPeer() doesn't wait.
    CHECK_EQ(call(first), "ok {\"received\":4,\"chunk\":2880}");
    server.forgetPeer(addr(1));
    server.process();
    CHECK_EQ(f.ram.aborted, 3);
}

}  // namespace file_envelope_cases
