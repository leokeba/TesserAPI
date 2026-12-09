// What ESP's readQuery() decides of an HTTP query string
// (src/tesser/query_options.cpp, docs/DESIGN.md section 10.2), driven by a
// host copy of ESP-IDF's splitter (test/query_split.h): depth, keys,
// exclude, view, the streamed subscription (?sub, and its interval, changes,
// events hint and snapshot), remotes, persist, at, shape and filename. The
// real splitter is ESP-IDF's httpd_query_key_value; this feeds it whatever a
// client can put between the '?' and the end of the request line.
//
// The input is the query string itself; the harness NUL-terminates it, as
// the request line is a C string on the target.
#include "fuzz_common.h"

#include <string.h>

#include "query_split.h"
#include "tesser/query_options.h"

namespace {

using tesser::parseQueryOptions;
using tesser::Query;
using tesser::QueryText;
using tesser::Request;
using tesser::test::httpdLookup;
using tesser::View;

// What a parse left behind: every field the query can set.
struct Snapshot {
    int depth;
    uint32_t interval;
    uint64_t at;
    bool changes, events, snapshot, remotes, persist, sub;
    View view;
    std::string keys, exclude, shape, filename, eventHint;
};

bool same(const Snapshot& a, const Snapshot& b) {
    return a.depth == b.depth && a.interval == b.interval && a.at == b.at && a.changes == b.changes &&
           a.events == b.events && a.snapshot == b.snapshot && a.remotes == b.remotes && a.persist == b.persist &&
           a.sub == b.sub && a.view == b.view && a.keys == b.keys && a.exclude == b.exclude &&
           a.shape == b.shape && a.filename == b.filename && a.eventHint == b.eventHint;
}

Snapshot snapshot(const Request& request, const QueryText& text) {
    return Snapshot{request.query.depth,      request.query.interval, request.query.at,
                    request.query.changes,    request.query.events,   request.query.snapshot,
                    request.query.remotes,    request.query.persist,  text.sub,
                    request.query.view,       std::string(request.query.keys),
                    std::string(request.query.exclude), std::string(text.shape),
                    std::string(text.filename), std::string(request.query.eventHint)};
}

void check(const std::string& query) {
    Request request;
    QueryText text;
    bool ok = parseQueryOptions(query.c_str(), httpdLookup(query.c_str()), request, text);
    Snapshot a = snapshot(request, text);

    // A query that parses leaves depth alone or within its limit. A refused
    // one (ok false: the caller answers bad_request and drops the request)
    // can leave anything it had read before the refusal.
    if (ok && request.query.depth != Query::kUnlimited && (request.query.depth < 0 || request.query.depth > 255))
        fuzz::fail("depth out of range", query);
    // The Query's views say what the text holds: the text keeps the decoded
    // value (or nothing), and the view points at all of it.
    if (std::string(request.query.keys) != text.keys) fuzz::fail("keys view", query);
    if (std::string(request.query.exclude) != text.exclude) fuzz::fail("exclude view", query);
    if (std::string(request.query.eventHint) != text.eventHint) fuzz::fail("events hint view", query);
    // A hint that stayed is not one of the booleans events takes.
    if (text.eventHint == "true" || text.eventHint == "1" || text.eventHint == "false" || text.eventHint == "0") {
        fuzz::fail("events hint kept a boolean", query);
    }
    // The same query parses the same way twice.
    Request again;
    QueryText againText;
    bool againOk = parseQueryOptions(query.c_str(), httpdLookup(query.c_str()), again, againText);
    if (againOk != ok || !same(snapshot(again, againText), a)) {
        fuzz::fail("parse is not deterministic", query);
    }
}

}  // namespace

extern "C" int LLVMFuzzerTestOneInput(const uint8_t* data, size_t size) {
    std::string query(reinterpret_cast<const char*>(data), size);
    query.push_back('\0');
    check(query);
    return 0;
}