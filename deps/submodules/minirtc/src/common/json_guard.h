#ifndef _JSON_GUARD_H_
#define _JSON_GUARD_H_

#include <cstddef>
#include <string>

namespace minirtc {

inline constexpr size_t kMaxSignalingJsonBytes = 1024 * 1024;  // 1 MiB
inline constexpr size_t kMaxSignalingJsonDepth = 32;

// Iterative O(N) / O(1)-stack pre-parser check that rejects oversized payloads,
// embedded NUL bytes, unmatched containers, or nesting deeper than `max_depth`
// before handing untrusted input to recursive JSON parsers.
inline bool IsBoundedJsonPayload(
    const char* data, size_t size,
    size_t max_bytes = kMaxSignalingJsonBytes,
    size_t max_depth = kMaxSignalingJsonDepth) {
  if (!data || size == 0 || size > max_bytes) {
    return false;
  }
  size_t depth = 0;
  bool in_string = false;
  bool escaped = false;
  for (size_t i = 0; i < size; ++i) {
    const unsigned char ch = static_cast<unsigned char>(data[i]);
    if (ch == '\0') {
      return false;
    }
    if (in_string) {
      if (escaped) {
        escaped = false;
      } else if (ch == '\\') {
        escaped = true;
      } else if (ch == '"') {
        in_string = false;
      }
      continue;
    }
    if (ch == '"') {
      in_string = true;
    } else if (ch == '{' || ch == '[') {
      if (++depth > max_depth) {
        return false;
      }
    } else if (ch == '}' || ch == ']') {
      if (depth == 0) {
        return false;
      }
      --depth;
    }
  }
  return !in_string && depth == 0;
}

inline bool IsBoundedJsonPayload(
    const std::string& wire, size_t max_bytes = kMaxSignalingJsonBytes,
    size_t max_depth = kMaxSignalingJsonDepth) {
  return IsBoundedJsonPayload(wire.data(), wire.size(), max_bytes, max_depth);
}

}  // namespace minirtc

#endif  // _JSON_GUARD_H_
