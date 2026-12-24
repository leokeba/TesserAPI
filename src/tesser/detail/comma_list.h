#pragma once

// Comma-separated lists of names (keys/exclude filters): items trimmed of
// surrounding spaces, empty items skipped.

#include <string_view>

namespace tesser {
namespace detail {

// Calls f(item) for each non-empty, space-trimmed item of a comma-separated list.
template <class F>
bool forEachItem(std::string_view list, F f) {
    size_t pos = 0;
    while (pos <= list.size()) {
        size_t comma = list.find(',', pos);
        if (comma == std::string_view::npos) comma = list.size();
        std::string_view item = list.substr(pos, comma - pos);
        while (!item.empty() && item.front() == ' ') item.remove_prefix(1);
        while (!item.empty() && item.back() == ' ') item.remove_suffix(1);
        if (!item.empty() && !f(item)) return false;
        pos = comma + 1;
    }
    return true;
}

inline bool listContains(std::string_view list, std::string_view name) {
    return !forEachItem(list, [&](std::string_view item) { return item != name; });
}

// The keys/exclude rule: in `keys` if `keys` is set, and not in `exclude`.
// An empty list is unset, not "no names".
inline bool passesKeys(std::string_view keys, std::string_view exclude, std::string_view name) {
    if (!keys.empty() && !listContains(keys, name)) return false;
    if (!exclude.empty() && listContains(exclude, name)) return false;
    return true;
}

}  // namespace detail
}  // namespace tesser
