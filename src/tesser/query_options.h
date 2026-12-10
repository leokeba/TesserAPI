#pragma once

// How a query string is read into a Request (docs/DESIGN.md section 10.2):
// the decisions every query parameter makes -- depth, keys, exclude, view,
// the streamed subscription (?sub, and its interval, changes, events hint
// and snapshot), remotes, persist, at, shape and filename. Platform-
// independent, so they are host-tested and fuzzed; a transport supplies the
// key/value lookup: queryLookup() below, for ESP's readQuery()
// (transports/http_request.cpp), the host tests and the fuzz harness.

#include <stddef.h>

#include <functional>
#include <string>

#include "tesser/request.h"

namespace tesser {

// What a request's query says beyond Query's members, which point into it.
struct QueryText {
    std::string keys, exclude, shape, filename, eventHint;
    bool sub = false;
};

// One key's value from a query string. Found writes the raw value (not
// percent-decoded), NUL-terminated, into buf (cap bytes, its end included);
// NotFound when the key is absent; Truncated when it is present but was not
// returned (longer than buf, or refused).
enum class QueryValue { Found, NotFound, Truncated };
using QueryLookup = std::function<QueryValue(const char* key, char* buf, size_t cap)>;

// `key`'s value in `query` (NUL-terminated; null reads as empty): the query
// is &-separated pairs, each key=value or a bare key (a flag, whose value is
// empty); keys match without case and the first occurrence wins. Unlike
// ESP-IDF's httpd_query_key_value, whose scan for '=' runs past a bare key
// into the next pair, so "?sub&depth=2" lost its depth.
QueryValue queryValue(const char* query, const char* key, char* buf, size_t cap);
// A lookup over `query`, which must outlive it.
QueryLookup queryLookup(const char* query);

// Reads `query` (NUL-terminated, or null when there is none) into `request`
// and `text` through `lookup`: false when a parameter is present but invalid
// (the caller answers bad_request), true otherwise. `text` must outlive
// `request`: its strings back the Query's views.
bool parseQueryOptions(const char* query, const QueryLookup& lookup, Request& request, QueryText& text);

}  // namespace tesser