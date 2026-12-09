#pragma once

// A host copy of ESP-IDF's query splitter -- esp_http_server's
// httpd_query_key_value() (components/esp_http_server/src/httpd_parse.c,
// ESP-IDF v6.1) -- for the host cases and the fuzz harness of
// parseQueryOptions() (src/tesser/query_options.cpp), which ESP's readQuery()
// drives with the real one. The logic is ESP-IDF's, down to its quirks (keys
// match without case; a pair without '=' ends the scan; the value is copied
// raw, not decoded); the esp_err_t results are mapped to tesser::QueryValue.

#include <string.h>

#include "tesser/query_options.h"

namespace tesser {
namespace test {

inline QueryValue httpdQueryKeyValue(const char* qry_str, const char* key, char* val, size_t val_size) {
    // Reject a zero-size output buffer: val_size - 1 below would underflow
    // to SIZE_MAX, defeating the truncation check (ESP-IDF v6.1).
    if (qry_str == nullptr || key == nullptr || val == nullptr || val_size == 0) return QueryValue::Truncated;

    const char* qry_ptr = qry_str;
    while (strlen(qry_ptr)) {
        // Search for the '=' character. Else, it would mean
        // that the parameter is invalid
        const char* val_ptr = strchr(qry_ptr, '=');
        if (!val_ptr) break;
        size_t offset = static_cast<size_t>(val_ptr - qry_ptr);

        // If the key does not match, continue searching. Compare lengths
        // first, as the key from the url is not null terminated (it has the
        // '=' at its end)
        if (offset != strlen(key) || strncasecmp(qry_ptr, key, offset)) {
            // Get the name=val string. Multiple name=value pairs are
            // separated by '&'
            qry_ptr = strchr(val_ptr, '&');
            if (!qry_ptr) break;
            qry_ptr++;
            continue;
        }

        // Locate the start of the next query
        qry_ptr = strchr(++val_ptr, '&');
        // Or this could be the last query, in which case get to the end of
        // the query string
        if (!qry_ptr) qry_ptr = val_ptr + strlen(val_ptr);

        // Query value length does not include the terminating null
        size_t val_len = static_cast<size_t>(qry_ptr - val_ptr);

        // Copy the value to the caller's buffer.
        size_t copy_len = val_len < val_size - 1 ? val_len : val_size - 1;
        // If the buffer length is smaller than needed, return truncation
        if (copy_len < val_len) return QueryValue::Truncated;
        memcpy(val, val_ptr, copy_len);
        val[copy_len] = '\0';

        return QueryValue::Found;
    }
    return QueryValue::NotFound;
}

// The lookup ESP's readQuery() uses over `query`.
inline QueryLookup httpdLookup(const char* query) {
    return [query](const char* key, char* buf, size_t cap) { return httpdQueryKeyValue(query, key, buf, cap); };
}

}  // namespace test
}  // namespace tesser