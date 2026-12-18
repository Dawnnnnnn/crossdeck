/*
 * Copyright (c) 2026 CrossDeck Contributors, All Rights Reserved.
 */

#ifndef _BOUNDED_JSON_H_
#define _BOUNDED_JSON_H_

#include <cstddef>
#include <nlohmann/json.hpp>
#include <string_view>
#include <type_traits>

namespace crossdesk {

inline constexpr int kMaxJsonNestingDepth = 32;

inline bool WithinJsonDepth(std::string_view text,
                            int max_depth = kMaxJsonNestingDepth) {
  if (max_depth < 0) return false;
  int depth = 0;
  bool quoted = false;
  bool escaped = false;
  for (char ch : text) {
    if (quoted) {
      if (escaped) {
        escaped = false;
      } else if (ch == '\\') {
        escaped = true;
      } else if (ch == '"') {
        quoted = false;
      }
    } else if (ch == '"') {
      quoted = true;
    } else if (ch == '{' || ch == '[') {
      if (++depth > max_depth) return false;
    } else if (ch == '}' || ch == ']') {
      if (--depth < 0) return false;
    }
  }
  return !quoted && depth == 0;
}

inline nlohmann::json ParseBoundedJson(std::string_view text,
                                       std::size_t max_bytes,
                                       int max_depth = kMaxJsonNestingDepth) {
  if (text.size() > max_bytes || !WithinJsonDepth(text, max_depth)) {
    return {};
  }
  return nlohmann::json::parse(text.data(), text.data() + text.size(), nullptr,
                               false);
}

template <typename MaxBytes,
          std::enable_if_t<std::is_integral_v<MaxBytes>, int> = 0>
inline nlohmann::json ParseBoundedJson(const char* data, std::size_t size,
                                       MaxBytes max_bytes,
                                       int max_depth = kMaxJsonNestingDepth) {
  if (!data) return {};
  if constexpr (std::is_signed_v<MaxBytes>) {
    if (max_bytes < 0) return {};
  }
  return ParseBoundedJson(std::string_view(data, size),
                          static_cast<std::size_t>(max_bytes), max_depth);
}

}  // namespace crossdesk

#endif
