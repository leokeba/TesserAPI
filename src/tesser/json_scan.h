#pragma once

#include <stddef.h>

#include <functional>
#include <string_view>

namespace tesser {

// Scanning a JSON object's text without parsing it: the member text and
// the keys, for callers that need one value or a name list out of an
// already-valid document (an envelope, a file's raw text). Platform-
// independent and host-tested (test/memory_cases.h).

// The text of member `key` of a JSON object (`json` must be valid JSON):
// false if it has none.
bool jsonMember(std::string_view json, std::string_view key, std::string_view& out);
// Calls `each` with every top-level member's key of a JSON object, until it
// returns false; false if the text isn't an object.
bool jsonKeys(std::string_view json, const std::function<bool(std::string_view key)>& each);

}  // namespace tesser
