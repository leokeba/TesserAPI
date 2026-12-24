#include "tesser/json_scan.h"

namespace tesser {

namespace {

constexpr size_t kNone = std::string_view::npos;

size_t skipSpace(std::string_view s, size_t i) {
    while (i < s.size() && (s[i] == ' ' || s[i] == '\t' || s[i] == '\n' || s[i] == '\r')) i++;
    return i;
}

// Past the string whose opening quote is at `i`.
size_t skipString(std::string_view s, size_t i) {
    for (i++; i < s.size(); i++) {
        if (s[i] == '\\') {
            i++;
        } else if (s[i] == '"') {
            return i + 1;
        }
    }
    return kNone;
}

// Past the value starting at `i`.
size_t skipValue(std::string_view s, size_t i) {
    if (i >= s.size()) return kNone;
    if (s[i] == '"') return skipString(s, i);
    if (s[i] == '{' || s[i] == '[') {
        int depth = 0;
        while (i < s.size()) {
            char c = s[i];
            if (c == '"') {
                i = skipString(s, i);
                if (i == kNone) return kNone;
                continue;
            }
            if (c == '{' || c == '[') depth++;
            if ((c == '}' || c == ']') && --depth == 0) return i + 1;
            i++;
        }
        return kNone;
    }
    while (i < s.size() && s[i] != ',' && s[i] != '}' && s[i] != ']' && s[i] != ' ' && s[i] != '\n' &&
           s[i] != '\r' && s[i] != '\t') {
        i++;
    }
    return i;
}

}  // namespace

// Each key of the JSON object `json` (valid JSON) to `each`, in order, until
// it returns false; false if `json` isn't an object.
bool jsonKeys(std::string_view json, const std::function<bool(std::string_view key)>& each) {
    size_t i = skipSpace(json, 0);
    if (i >= json.size() || json[i] != '{') return false;
    i = skipSpace(json, i + 1);
    if (i < json.size() && json[i] == '}') return true;
    for (;;) {
        if (i >= json.size() || json[i] != '"') return false;
        size_t end = skipString(json, i);
        if (end == kNone) return false;
        if (!each(json.substr(i + 1, end - i - 2))) return true;
        i = skipSpace(json, end);
        if (i >= json.size() || json[i] != ':') return false;
        size_t valueEnd = skipValue(json, skipSpace(json, i + 1));
        if (valueEnd == kNone) return false;
        i = skipSpace(json, valueEnd);
        if (i < json.size() && json[i] == '}') return true;
        if (i >= json.size() || json[i] != ',') return false;
        i = skipSpace(json, i + 1);
    }
}

// The text of member `key` of the JSON object `json` (valid JSON).
bool jsonMember(std::string_view json, std::string_view key, std::string_view& out) {
    size_t i = skipSpace(json, 0);
    if (i >= json.size() || json[i] != '{') return false;
    i = skipSpace(json, i + 1);
    if (i < json.size() && json[i] == '}') return false;
    for (;;) {
        if (i >= json.size() || json[i] != '"') return false;
        size_t end = skipString(json, i);
        if (end == kNone) return false;
        std::string_view k = json.substr(i + 1, end - i - 2);
        i = skipSpace(json, end);
        if (i >= json.size() || json[i] != ':') return false;
        i = skipSpace(json, i + 1);
        size_t valueEnd = skipValue(json, i);
        if (valueEnd == kNone) return false;
        if (k == key) {
            out = json.substr(i, valueEnd - i);
            return true;
        }
        i = skipSpace(json, valueEnd);
        if (i >= json.size() || json[i] != ',') return false;
        i = skipSpace(json, i + 1);
    }
}

}  // namespace tesser
