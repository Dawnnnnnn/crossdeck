#ifndef CROSSDESK_ANDROID_DIAGNOSTIC_LOG_RING_H_
#define CROSSDESK_ANDROID_DIAGNOSTIC_LOG_RING_H_

#include <minirtc_types.h>

#include <algorithm>
#include <cctype>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <ctime>
#include <deque>
#include <mutex>
#include <string>
#include <string_view>

namespace crossdesk::android_controller {

namespace diagnostic_log_detail {

inline bool IsAsciiAlphaNum(char ch) noexcept {
  const unsigned char u = static_cast<unsigned char>(ch);
  return (u >= 'a' && u <= 'z') || (u >= 'A' && u <= 'Z') ||
         (u >= '0' && u <= '9');
}

inline bool IsKeyChar(char ch) noexcept {
  return IsAsciiAlphaNum(ch) || ch == '_' || ch == '-';
}

inline char ToAsciiLower(char ch) noexcept {
  return (ch >= 'A' && ch <= 'Z') ? static_cast<char>(ch + ('a' - 'A')) : ch;
}

inline bool EqualsIgnoreCase(std::string_view a, std::string_view b) noexcept {
  if (a.size() != b.size()) return false;
  for (size_t i = 0; i < a.size(); ++i) {
    if (ToAsciiLower(a[i]) != ToAsciiLower(b[i])) return false;
  }
  return true;
}

inline bool IsValueDelimiter(char ch) noexcept {
  return ch == ' ' || ch == '\t' || ch == ',' || ch == ';' || ch == '&' ||
         ch == ']' || ch == ')' || ch == '}' || ch == '>' || ch == '"' ||
         ch == '\'';
}

inline bool IsUriBoundary(char ch) noexcept {
  return ch == ' ' || ch == '\t' || ch == ',' || ch == ';' || ch == ']' ||
         ch == ')' || ch == '}' || ch == '>' || ch == '<' || ch == '[' ||
         ch == '(' || ch == '{' || ch == '"' || ch == '\'';
}

inline bool IsSensitiveKey(std::string_view raw_key) noexcept {
  if (raw_key.empty() || raw_key.size() > 64) return false;
  char lower_buf[64];
  for (size_t i = 0; i < raw_key.size(); ++i) {
    lower_buf[i] = ToAsciiLower(raw_key[i]);
  }
  const std::string_view key(lower_buf, raw_key.size());

  // Exclude explicit non-secret protocol/diagnostic status flags.
  if (key == "password_required" || key == "password_supported" ||
      key == "pin_supported" || key == "error_code") {
    return false;
  }

  constexpr std::string_view kExactOrSuffixes[] = {
      "password",      "passwd",       "pwd",         "token",
      "secret",        "secret_key",   "secret-key",  "pin",
      "pin_code",      "pin-code",     "authorization", "credential",
      "credentials",   "passphrase",   "apikey",      "api_key",
      "api-key",       "cookie",       "private_key", "private-key",
      "trust_key",     "trust-key",    "turn_pass",   "turn-pass",
      "turn_password", "turn-password", "ice_pwd",    "ice-pwd",
      "srtp_key",      "srtp-key",     "session_key", "session-key",
      "master_key",    "master-key",   "auth_key",    "auth-key",
  };
  for (const auto candidate : kExactOrSuffixes) {
    if (key == candidate) return true;
    if (key.size() > candidate.size() &&
        key.substr(key.size() - candidate.size()) == candidate) {
      const char sep = key[key.size() - candidate.size() - 1];
      if (sep == '_' || sep == '-') return true;
    }
  }
  return false;
}

inline std::string_view Basename(const char* path) noexcept {
  if (!path || !*path) return {};
  std::string_view sv(path);
  const size_t pos = sv.find_last_of("/\\");
  return pos == std::string_view::npos ? sv : sv.substr(pos + 1);
}

inline const char* LevelTag(MiniRtcLogLevel level) noexcept {
  switch (level) {
    case MiniRtcLogTrace:
      return "TRACE";
    case MiniRtcLogDebug:
      return "DEBUG";
    case MiniRtcLogInfo:
      return "INFO";
    case MiniRtcLogWarn:
      return "WARN";
    case MiniRtcLogError:
      return "ERROR";
    case MiniRtcLogCritical:
      return "CRIT";
    default:
      return "INFO";
  }
}

inline std::string FormatUtcTimestamp(int64_t timestamp_us) {
  if (timestamp_us < 0) timestamp_us = 0;
  const int64_t secs_i64 = timestamp_us / 1000000;
  const int millis = static_cast<int>((timestamp_us % 1000000) / 1000);
  const std::time_t secs = static_cast<std::time_t>(secs_i64);
  std::tm utc{};
#if defined(_WIN32)
  gmtime_s(&utc, &secs);
#else
  gmtime_r(&secs, &utc);
#endif
  char buf[96]{};
  std::snprintf(buf, sizeof(buf), "%04d-%02d-%02dT%02d:%02d:%02d.%03dZ",
                utc.tm_year + 1900, utc.tm_mon + 1, utc.tm_mday, utc.tm_hour,
                utc.tm_min, utc.tm_sec, millis);
  return std::string(buf);
}

// Sanitize arbitrary bytes to valid UTF-8 with control characters flattened to
// spaces so logs are single-line and safe for UTF-8 export.
inline std::string NormalizeSingleLineUtf8(std::string_view input,
                                           size_t max_input_bytes) {
  const size_t limit = std::min(input.size(), max_input_bytes);
  std::string out;
  out.reserve(limit);
  size_t i = 0;
  while (i < limit) {
    const unsigned char b0 = static_cast<unsigned char>(input[i]);
    if (b0 < 0x20 || b0 == 0x7F) {
      if (out.empty() || out.back() != ' ') out.push_back(' ');
      ++i;
      continue;
    }
    if (b0 < 0x80) {
      out.push_back(static_cast<char>(b0));
      ++i;
      continue;
    }
    // Validate 2/3/4-byte UTF-8 sequences; replace malformed bytes with '?'.
    if ((b0 & 0xE0u) == 0xC0u && i + 1 < limit) {
      const unsigned char b1 = static_cast<unsigned char>(input[i + 1]);
      if ((b1 & 0xC0u) == 0x80u && b0 >= 0xC2u) {
        out.push_back(static_cast<char>(b0));
        out.push_back(static_cast<char>(b1));
        i += 2;
        continue;
      }
    } else if ((b0 & 0xF0u) == 0xE0u && i + 2 < limit) {
      const unsigned char b1 = static_cast<unsigned char>(input[i + 1]);
      const unsigned char b2 = static_cast<unsigned char>(input[i + 2]);
      const bool valid_b1 =
          (b1 & 0xC0u) == 0x80u &&
          !(b0 == 0xE0u && b1 < 0xA0u) &&
          !(b0 == 0xEDu && b1 >= 0xA0u);
      if (valid_b1 && (b2 & 0xC0u) == 0x80u) {
        out.push_back(static_cast<char>(b0));
        out.push_back(static_cast<char>(b1));
        out.push_back(static_cast<char>(b2));
        i += 3;
        continue;
      }
    } else if ((b0 & 0xF8u) == 0xF0u && i + 3 < limit) {
      const unsigned char b1 = static_cast<unsigned char>(input[i + 1]);
      const unsigned char b2 = static_cast<unsigned char>(input[i + 2]);
      const unsigned char b3 = static_cast<unsigned char>(input[i + 3]);
      const bool valid_b1 =
          (b1 & 0xC0u) == 0x80u &&
          !(b0 == 0xF0u && b1 < 0x90u) &&
          !(b0 == 0xF4u && b1 >= 0x90u);
      if (b0 <= 0xF4u && valid_b1 && (b2 & 0xC0u) == 0x80u &&
          (b3 & 0xC0u) == 0x80u) {
        out.push_back(static_cast<char>(b0));
        out.push_back(static_cast<char>(b1));
        out.push_back(static_cast<char>(b2));
        out.push_back(static_cast<char>(b3));
        i += 4;
        continue;
      }
    }
    out.push_back('?');
    ++i;
  }
  while (!out.empty() && out.back() == ' ') out.pop_back();
  return out;
}

inline void TruncateUtf8InPlace(std::string& text, size_t max_bytes) {
  if (text.size() <= max_bytes) return;
  constexpr std::string_view kEllipsis = "...";
  if (max_bytes <= kEllipsis.size()) {
    text.resize(max_bytes);
    return;
  }
  size_t cut = max_bytes - kEllipsis.size();
  while (cut > 0 && (static_cast<unsigned char>(text[cut]) & 0xC0u) == 0x80u) {
    --cut;
  }
  text.resize(cut);
  text.append(kEllipsis);
}

inline std::string RedactAtCredentials(std::string_view input) {
  std::string out;
  out.reserve(input.size() + 16);
  size_t i = 0;
  while (i < input.size()) {
    const size_t at = input.find('@', i);
    if (at == std::string_view::npos) {
      out.append(input.substr(i));
      break;
    }
    // Locate the token enclosing '@'.
    size_t tok_start = at;
    while (tok_start > i && !IsUriBoundary(input[tok_start - 1])) {
      --tok_start;
    }
    size_t tok_end = at + 1;
    while (tok_end < input.size() && !IsUriBoundary(input[tok_end])) {
      ++tok_end;
    }
    const std::string_view prefix = input.substr(tok_start, at - tok_start);
    const std::string_view suffix =
        input.substr(at + 1, tok_end - (at + 1));

    // Append everything before this token untouched.
    out.append(input.substr(i, tok_start - i));

    const size_t scheme_pos = prefix.find("://");
    if (scheme_pos != std::string_view::npos) {
      // URI form: scheme://user:pass@host -> scheme://user:[REDACTED]@host
      // or scheme://userinfo@host -> scheme://[REDACTED]@host
      const size_t authority_start = scheme_pos + 3;
      const std::string_view userinfo = prefix.substr(authority_start);
      const size_t colon = userinfo.find(':');
      out.append(prefix.substr(0, authority_start));
      if (colon != std::string_view::npos) {
        out.append(userinfo.substr(0, colon + 1));
        out.append("[REDACTED]");
      } else {
        out.append("[REDACTED]");
      }
      out.push_back('@');
      out.append(suffix);
    } else {
      const size_t colon = prefix.find(':');
      if (colon != std::string_view::npos && colon + 1 < prefix.size()) {
        // user:pass@host -> user:[REDACTED]@host
        out.append(prefix.substr(0, colon + 1));
        out.append("[REDACTED]@");
        out.append(suffix);
      } else if (!prefix.empty() && !suffix.empty()) {
        // MiniRTC identity / join target form: <device_id>@<password>
        out.append(prefix);
        out.append("@[REDACTED]");
      } else {
        out.append(input.substr(tok_start, tok_end - tok_start));
      }
    }
    i = tok_end;
  }
  return out;
}

inline std::string RedactKeyValueSecrets(std::string_view input) {
  std::string out;
  out.reserve(input.size() + 16);
  size_t i = 0;
  while (i < input.size()) {
    if (!IsKeyChar(input[i])) {
      out.push_back(input[i]);
      ++i;
      continue;
    }
    const size_t key_start = i;
    while (i < input.size() && IsKeyChar(input[i])) ++i;
    const std::string_view key = input.substr(key_start, i - key_start);
    out.append(key);

    if (!IsSensitiveKey(key)) continue;

    // Optional closing quote right after JSON key (e.g. "password": "secret").
    size_t scan = i;
    if (scan < input.size() && (input[scan] == '"' || input[scan] == '\'')) {
      ++scan;
    }
    while (scan < input.size() && (input[scan] == ' ' || input[scan] == '\t')) {
      ++scan;
    }
    if (scan >= input.size() || (input[scan] != '=' && input[scan] != ':')) {
      continue;
    }
    ++scan;  // consume '=' or ':'
    while (scan < input.size() && (input[scan] == ' ' || input[scan] == '\t')) {
      ++scan;
    }

    // Preserve separator up to value start.
    out.append(input.substr(i, scan - i));

    // Handle HTTP auth schemes (Authorization: Bearer <token> / Basic <b64>).
    if (EqualsIgnoreCase(key, "authorization") ||
        EqualsIgnoreCase(key, "proxy-authorization") ||
        EqualsIgnoreCase(key, "proxy_authorization")) {
      size_t scheme_end = scan;
      while (scheme_end < input.size() && IsAsciiAlphaNum(input[scheme_end])) {
        ++scheme_end;
      }
      const std::string_view scheme =
          input.substr(scan, scheme_end - scan);
      if (scheme_end < input.size() &&
          (input[scheme_end] == ' ' || input[scheme_end] == '\t') &&
          (EqualsIgnoreCase(scheme, "bearer") ||
           EqualsIgnoreCase(scheme, "basic") ||
           EqualsIgnoreCase(scheme, "digest") ||
           EqualsIgnoreCase(scheme, "token"))) {
        size_t after_space = scheme_end;
        while (after_space < input.size() &&
               (input[after_space] == ' ' || input[after_space] == '\t')) {
          ++after_space;
        }
        out.append(input.substr(scan, after_space - scan));
        scan = after_space;
      }
    }

    if (scan < input.size() && (input[scan] == '"' || input[scan] == '\'')) {
      const char quote = input[scan];
      ++scan;
      while (scan < input.size()) {
        if (input[scan] == '\\' && scan + 1 < input.size()) {
          scan += 2;
          continue;
        }
        if (input[scan] == quote) {
          ++scan;
          break;
        }
        ++scan;
      }
      out.push_back(quote);
      out.append("[REDACTED]");
      out.push_back(quote);
      i = scan;
    } else {
      size_t val_end = scan;
      while (val_end < input.size() && !IsValueDelimiter(input[val_end])) {
        ++val_end;
      }
      if (val_end > scan) {
        out.append("[REDACTED]");
        i = val_end;
      } else {
        i = scan;
      }
    }
  }
  return out;
}

}  // namespace diagnostic_log_detail

inline std::string RedactDiagnosticMessage(std::string_view input) {
  constexpr size_t kMaxRawScanBytes = 4096;
  const std::string normalized =
      diagnostic_log_detail::NormalizeSingleLineUtf8(input, kMaxRawScanBytes);
  const std::string no_kv =
      diagnostic_log_detail::RedactKeyValueSecrets(normalized);
  return diagnostic_log_detail::RedactAtCredentials(no_kv);
}

class DiagnosticLogRing {
 public:
  static constexpr size_t kMaxEntries = 512;
  static constexpr size_t kMaxEntryBytes = 512;
  static constexpr size_t kMaxTotalBytes = 128 * 1024;

  explicit DiagnosticLogRing(size_t max_entries = kMaxEntries,
                             size_t max_total_bytes = kMaxTotalBytes,
                             size_t max_entry_bytes = kMaxEntryBytes)
      : max_entries_(std::max<size_t>(1, max_entries)),
        max_total_bytes_(std::max<size_t>(64, max_total_bytes)),
        max_entry_bytes_(std::max<size_t>(32, max_entry_bytes)) {}

  void Push(const MiniRtcLogRecord& record) noexcept {
    if (!record.message && record.message_size > 0) return;
    PushFormatted(record.level, record.timestamp_us, record.source_file,
                  record.source_line,
                  record.message
                      ? std::string_view(record.message, record.message_size)
                      : std::string_view{});
  }

  void PushFormatted(MiniRtcLogLevel level, int64_t timestamp_us,
                     const char* source_file, int source_line,
                     std::string_view message) noexcept {
    try {
      std::string line;
      line.reserve(std::min<size_t>(max_entry_bytes_, message.size() + 96));
      line.append(diagnostic_log_detail::FormatUtcTimestamp(timestamp_us));
      line.append(" [");
      line.append(diagnostic_log_detail::LevelTag(level));
      line.push_back(']');
      const std::string_view file =
          diagnostic_log_detail::Basename(source_file);
      if (!file.empty()) {
        line.append(" [");
        line.append(file);
        if (source_line > 0) {
          line.push_back(':');
          line.append(std::to_string(source_line));
        }
        line.push_back(']');
      }
      const std::string redacted = RedactDiagnosticMessage(message);
      if (!redacted.empty()) {
        line.push_back(' ');
        line.append(redacted);
      }
      diagnostic_log_detail::TruncateUtf8InPlace(line, max_entry_bytes_ - 1);
      line.push_back('\n');

      std::lock_guard<std::mutex> lock(mutex_);
      if (line.size() > max_total_bytes_) return;
      while (!entries_.empty() &&
             (entries_.size() >= max_entries_ ||
              total_bytes_ + line.size() > max_total_bytes_)) {
        total_bytes_ -= entries_.front().size();
        entries_.pop_front();
        ++dropped_count_;
      }
      total_bytes_ += line.size();
      entries_.push_back(std::move(line));
    } catch (...) {
    }
  }

  std::string Snapshot() const {
    std::lock_guard<std::mutex> lock(mutex_);
    if (entries_.empty()) return {};
    char header[128]{};
    const int header_len = std::snprintf(
        header, sizeof(header),
        "# crossdeck-android-minirtc-logs entries=%zu dropped=%llu bytes=%zu\n",
        entries_.size(), static_cast<unsigned long long>(dropped_count_),
        total_bytes_);
    std::string out;
    out.reserve(total_bytes_ +
                (header_len > 0 ? static_cast<size_t>(header_len) : 0));
    if (header_len > 0) {
      out.append(header, static_cast<size_t>(header_len));
    }
    for (const auto& entry : entries_) {
      out.append(entry);
    }
    return out;
  }

  size_t Size() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return entries_.size();
  }

  size_t TotalBytes() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return total_bytes_;
  }

  uint64_t DroppedCount() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return dropped_count_;
  }

  void Clear() {
    std::lock_guard<std::mutex> lock(mutex_);
    entries_.clear();
    total_bytes_ = 0;
    dropped_count_ = 0;
  }

 private:
  const size_t max_entries_;
  const size_t max_total_bytes_;
  const size_t max_entry_bytes_;
  mutable std::mutex mutex_;
  std::deque<std::string> entries_;
  size_t total_bytes_ = 0;
  uint64_t dropped_count_ = 0;
};

}  // namespace crossdesk::android_controller

#endif  // CROSSDESK_ANDROID_DIAGNOSTIC_LOG_RING_H_
