#include "tesser/query_options.h"

#include <stdlib.h>
#include <string.h>
#include <strings.h>

#include "tesser/http_checks.h"

namespace tesser {
namespace {

// Reads one query parameter into buf (decoded). Returns false when absent;
// sets `bad` when present but too long.
bool queryParam(const QueryLookup& lookup, const char* key, char* buf, size_t cap, size_t& len, bool& bad) {
    switch (lookup(key, buf, cap)) {
        case QueryValue::NotFound:
            return false;
        case QueryValue::Truncated:
            bad = true;
            return false;
        case QueryValue::Found:
            break;
    }
    len = http::urlDecode(buf, strlen(buf), true);
    buf[len] = '\0';
    return true;
}

// A boolean query parameter: true/false/1/0. Leaves `out` alone when absent.
void boolParam(const QueryLookup& lookup, const char* key, bool& out, bool& bad) {
    char buf[8];
    size_t len = 0;
    if (!queryParam(lookup, key, buf, sizeof(buf), len, bad)) return;
    std::string_view v(buf, len);
    if (v == "true" || v == "1") {
        out = true;
    } else if (v == "false" || v == "0") {
        out = false;
    } else {
        bad = true;
    }
}

// A positive integer query parameter (?at=N). Leaves `out` alone when absent.
void uint64Param(const QueryLookup& lookup, const char* key, uint64_t& out, bool& bad) {
    char buf[24];
    size_t len = 0;
    if (!queryParam(lookup, key, buf, sizeof(buf), len, bad)) return;
    uint64_t v = 0;
    if (len == 0 || len > 19) {
        bad = true;
        return;
    }
    for (size_t i = 0; i < len; i++) {
        if (buf[i] < '0' || buf[i] > '9') {
            bad = true;
            return;
        }
        v = v * 10 + static_cast<uint64_t>(buf[i] - '0');
    }
    if (!v) bad = true;
    out = v;
}

// A flag that may come bare (?sub) or with a boolean value (?sub=1).
bool flagParam(const QueryLookup& lookup, const char* key, bool& bad) {
    char buf[8];
    size_t len = 0;
    if (!queryParam(lookup, key, buf, sizeof(buf), len, bad)) return false;
    if (len == 0) return true;  // ?sub or ?sub=
    bool on = false;
    boolParam(lookup, key, on, bad);
    return on;
}

// A text parameter into `out`, decoded (of `room` bytes at most, its end
// included); empty when absent.
bool textParam(const QueryLookup& lookup, const char* key, size_t room, std::string& out,
               bool& bad) {
    size_t len = 0;
    out.resize(room);
    bool found = queryParam(lookup, key, &out[0], room, len, bad);
    out.resize(found ? len : 0);
    return found;
}

}  // namespace

QueryValue queryValue(const char* query, const char* key, char* buf, size_t cap) {
    if (!key || !buf || !cap) return QueryValue::Truncated;
    size_t keyLen = strlen(key);
    for (const char* p = query; p && *p;) {
        const char* amp = strchr(p, '&');
        const char* end = amp ? amp : p + strlen(p);
        const char* eq = static_cast<const char*>(memchr(p, '=', static_cast<size_t>(end - p)));
        const char* keyEnd = eq ? eq : end;
        if (static_cast<size_t>(keyEnd - p) == keyLen && strncasecmp(p, key, keyLen) == 0) {
            const char* v = eq ? eq + 1 : end;
            size_t len = static_cast<size_t>(end - v);
            if (len >= cap) return QueryValue::Truncated;
            memcpy(buf, v, len);
            buf[len] = '\0';
            return QueryValue::Found;
        }
        p = amp ? amp + 1 : nullptr;
    }
    return QueryValue::NotFound;
}

QueryLookup queryLookup(const char* query) {
    return [query](const char* key, char* buf, size_t cap) { return queryValue(query, key, buf, cap); };
}

bool parseQueryOptions(const char* query, const QueryLookup& lookup, Request& request, QueryText& text) {
    if (!query) return true;
    char value[16];
    size_t len = 0;
    bool bad = false;
    // A text parameter's value is a substring of the query, so the query's
    // length always leaves room for it.
    size_t room = strlen(query) + 1;
    if (queryParam(lookup, "depth", value, sizeof(value), len, bad)) {
        char* end = nullptr;
        long d = strtol(value, &end, 10);
        if (len == 0 || *end || d < 0 || d > 255) bad = true;
        request.query.depth = static_cast<int>(d);
    }
    if (textParam(lookup, "keys", room, text.keys, bad)) request.query.keys = text.keys;
    if (textParam(lookup, "exclude", room, text.exclude, bad)) request.query.exclude = text.exclude;
    if (queryParam(lookup, "view", value, sizeof(value), len, bad) &&
        !parseView(std::string_view(value, len), request.query.view)) {
        bad = true;
    }
    // A streamed subscription (?sub, sub=1 or sub=true) and its options.
    text.sub = flagParam(lookup, "sub", bad);
    if (queryParam(lookup, "interval", value, sizeof(value), len, bad)) {
        char* end = nullptr;
        unsigned long ms = strtoul(value, &end, 10);
        if (len == 0 || *end || value[0] == '-') bad = true;
        request.query.interval = static_cast<uint32_t>(ms);
    }
    boolParam(lookup, "changes", request.query.changes, bad);
    // events=false, or events=<a ui hint>: only the events that have it.
    if (textParam(lookup, "events", room, text.eventHint, bad)) {
        if (text.eventHint == "true" || text.eventHint == "1") {
            text.eventHint.clear();
        } else if (text.eventHint == "false" || text.eventHint == "0") {
            request.query.events = false;
            text.eventHint.clear();
        } else if (text.eventHint.empty()) {
            bad = true;
        } else {
            request.query.eventHint = text.eventHint;
        }
    }
    boolParam(lookup, "snapshot", request.query.snapshot, bad);
    boolParam(lookup, "remotes", request.query.remotes, bad);
    boolParam(lookup, "persist", request.query.persist, bad);
    uint64Param(lookup, "at", request.query.at, bad);
    // Browsers can't send a GET body, so a shape may also come as ?shape=<json>.
    textParam(lookup, "shape", room, text.shape, bad);
    // The file name the client gave, for a transfer (FileRequest::filename).
    textParam(lookup, "filename", room, text.filename, bad);
    return !bad;
}

}  // namespace tesser
