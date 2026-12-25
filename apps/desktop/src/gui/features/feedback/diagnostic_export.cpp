#include "diagnostic_export.h"

#include <algorithm>
#include <array>
#include <cctype>
#include <cstdint>
#include <fstream>
#include <iomanip>
#include <sstream>
#include <string_view>
#include <system_error>
#include <utility>
#include <vector>

#include "common/private_file.h"
#include "build_identity.h"

namespace crossdesk::feedback {
namespace {
namespace fs = std::filesystem;
constexpr size_t kMiB = 1024 * 1024;
constexpr size_t kLogBudget = 24 * kMiB;

std::string TimeText(std::time_t value, const char* format, bool utc = false) {
  std::tm time{};
#ifdef _WIN32
  if (utc)
    gmtime_s(&time, &value);
  else
    localtime_s(&time, &value);
#else
  if (utc)
    gmtime_r(&value, &time);
  else
    localtime_r(&value, &time);
#endif
  std::ostringstream out;
  out << std::put_time(&time, format);
  return out.str();
}

struct Entry {
  std::string name, text;
  uint32_t crc = 0, offset = 0;
};

void Put(std::string& out, uint32_t value, int bytes) {
  for (int i = 0; i < bytes; ++i) out += static_cast<char>(value >> (i * 8));
}
uint32_t Crc32(std::string_view text) {
  static const auto table = [] {
    std::array<uint32_t, 256> values{};
    for (uint32_t i = 0; i < values.size(); ++i) {
      uint32_t value = i;
      for (int bit = 0; bit < 8; ++bit)
        value = (value >> 1) ^ ((value & 1) ? 0xedb88320u : 0u);
      values[i] = value;
    }
    return values;
  }();
  uint32_t crc = 0xffffffffu;
  for (unsigned char byte : text) crc = table[(crc ^ byte) & 255] ^ (crc >> 8);
  return crc ^ 0xffffffffu;
}

// A bounded, stored ZIP needs neither ZIP64 nor an external archiver. Fixed
// ASCII entry names prevent exported paths from disclosing local directories.
std::string Zip(std::vector<Entry>& entries) {
  std::string out;
  size_t size_hint = 22;  // End record, plus the local and central file headers.
  for (const auto& entry : entries)
    size_hint += 30 + 46 + 2 * entry.name.size() + entry.text.size();
  out.reserve(size_hint);
  for (auto& entry : entries) {
    entry.offset = static_cast<uint32_t>(out.size());
    entry.crc = Crc32(entry.text);
    Put(out, 0x04034b50, 4);
    Put(out, 20, 2);
    Put(out, 0, 2);
    Put(out, 0, 2);
    Put(out, 0, 2);
    Put(out, 33, 2);
    Put(out, entry.crc, 4);
    Put(out, entry.text.size(), 4);
    Put(out, entry.text.size(), 4);
    Put(out, entry.name.size(), 2);
    Put(out, 0, 2);
    out += entry.name;
    out += entry.text;
  }
  const auto start = out.size();
  for (const auto& entry : entries) {
    Put(out, 0x02014b50, 4);
    Put(out, 20, 2);
    Put(out, 20, 2);
    Put(out, 0, 2);
    Put(out, 0, 2);
    Put(out, 0, 2);
    Put(out, 33, 2);
    Put(out, entry.crc, 4);
    Put(out, entry.text.size(), 4);
    Put(out, entry.text.size(), 4);
    Put(out, entry.name.size(), 2);
    Put(out, 0, 2);
    Put(out, 0, 2);
    Put(out, 0, 2);
    Put(out, 0, 2);
    Put(out, 0, 4);
    Put(out, entry.offset, 4);
    out += entry.name;
  }
  const auto size = out.size() - start;
  Put(out, 0x06054b50, 4);
  Put(out, 0, 2);
  Put(out, 0, 2);
  Put(out, entries.size(), 2);
  Put(out, entries.size(), 2);
  Put(out, size, 4);
  Put(out, start, 4);
  Put(out, 0, 2);
  return out;
}

std::string Platform() {
#if defined(_WIN32)
  return "Windows";
#elif defined(__APPLE__)
  return "macOS";
#elif defined(__OHOS__)
  return "HarmonyOS";
#else
  return "Linux";
#endif
}
struct LogFile {
  fs::path path;
  std::string name;
  size_t requested;
  unsigned weight;
};

bool SameDirectory(const fs::path& a, const fs::path& b) {
  std::error_code error;
  return a == b || fs::equivalent(a, b, error);
}

struct LogCollection {
  std::vector<LogFile> files;
  std::string coverage;
  bool read_failed = false;

  void ReadFailure(const std::string& name) {
    read_failed = true;
    coverage += name + ": could not read\n";
  }

  void AddFamily(const fs::path& root, const std::string& stem,
                 const std::string& prefix, size_t current_limit,
                 bool expected = false) {
    if (root.empty()) return;
    std::error_code error;
    auto directory = fs::symlink_status(root, error);
    const auto parent = (root / stem).parent_path();
    if (fs::is_directory(directory) && root != parent)
      directory = fs::symlink_status(parent, error);
    if (!fs::is_directory(directory)) {
      if (directory.type() != fs::file_type::not_found)
        ReadFailure(prefix + stem + ".log");
      else if (expected)
        coverage += prefix + stem + ".log: missing\n";
      return;
    }
    // CrossDesk and MiniRTC rotate name.log to name.1.log through name.3.log.
    for (unsigned rotation = 0; rotation <= 3; ++rotation) {
      const auto suffix = rotation ? "." + std::to_string(rotation) + ".log" : ".log";
      const auto name = prefix + stem + suffix;
      const auto path = root / (stem + suffix);
      const auto status = fs::symlink_status(path, error);
      if (status.type() == fs::file_type::not_found) {
        if (expected && !rotation) coverage += name + ": missing\n";
        continue;
      }
      if (error || !fs::is_regular_file(status)) {
        ReadFailure(name);
        continue;
      }
      const auto size = fs::file_size(path, error);
      if (error) {
        ReadFailure(name);
      } else if (size) {
        const auto limit = rotation ? std::min(current_limit, 5 * kMiB) : current_limit;
        files.push_back({path, name, static_cast<size_t>(std::min<uintmax_t>(size, limit)),
                         rotation == 0 ? 4u : rotation == 1 ? 2u : 1u});
      } else {
        coverage += name + ": empty\n";
      }
    }
  }

  void AddComponents(const fs::path& root, const std::string& prefix, size_t limit) {
    for (const auto stem : {"crossdesk-wgc", "crossdesk-display-guard",
             "crossdesk-autostart-cli", "crossdesk-service-cli",
             "crossdesk-updater", "service/crossdesk",
             "service/crossdesk-updater", "session_helper/crossdesk"}) {
      AddFamily(root, stem, prefix, limit);
    }
  }
};

LogCollection FindLogs(const DiagnosticLogDirectories& dirs) {
  LogCollection logs;
  logs.AddFamily(dirs.application, "crossdesk", "", 8 * kMiB, true);
  logs.AddFamily(dirs.transport, "minirtc", "", 8 * kMiB, true);
  logs.AddComponents(dirs.application, "", 5 * kMiB);
  // A portable helper may fall back to its account profile when the
  // installation directory is read-only.
  if (!dirs.user_profile.empty() && !SameDirectory(dirs.user_profile, dirs.application))
    logs.AddFamily(dirs.user_profile, "session_helper/crossdesk", "profile/", 2 * kMiB);

  if (!dirs.host) return logs;
  if (dirs.host->empty()) {
    logs.coverage += "Persistent host: offline or log directory unavailable.\n";
    return logs;
  }
  if (dirs.using_last_host_directories)
    logs.coverage += "Persistent host: using the last reported log directories.\n";
  logs.AddFamily(*dirs.host, "crossdesk", "host/", 2 * kMiB, true);
  logs.AddFamily(*dirs.host, "minirtc", "host/", 2 * kMiB, true);
  // Older hosts advertise only the unattended directory in their account profile.
  const auto profile = dirs.host->filename() == "unattended" ? dirs.host->parent_path() : fs::path{};
  const auto& components = dirs.host_components.empty() ? profile : dirs.host_components;
  if (!components.empty()) {
    if (SameDirectory(components, dirs.application))
      logs.coverage += "Host components share the application log directory.\n";
    else
      logs.AddComponents(components, "host/", 2 * kMiB);
  }
  if (!profile.empty() && !SameDirectory(profile, components) &&
      !SameDirectory(profile, dirs.application) && !SameDirectory(profile, dirs.user_profile))
    logs.AddFamily(profile, "session_helper/crossdesk", "host/profile/", 2 * kMiB);
  return logs;
}

std::string TimeRange(std::string_view data) {
  std::string_view first, last;
  for (size_t pos = 0; pos < data.size();) {
    // Both loggers prefix records with [YYYY-MM-DD HH:MM:SS.mmm].
    if (data.size() - pos >= 25 && data[pos] == '[' && data[pos + 5] == '-' &&
        data[pos + 11] == ' ' && data[pos + 24] == ']') {
      last = data.substr(pos + 1, 23);
      if (first.empty()) first = last;
    }
    const auto end = data.find('\n', pos);
    if (end == data.npos) break;
    pos = end + 1;
  }
  return first.empty() ? "timestamps unavailable" : std::string(first) + " to " + std::string(last);
}

bool ReadTail(const fs::path& path, size_t limit, std::string& data, bool& tail) {
  std::ifstream input(path, std::ios::binary | std::ios::ate);
  const auto end = input.tellg();
  if (end < 0) return false;
  const auto size = static_cast<uint64_t>(end);
  const auto count = static_cast<size_t>(std::min<uint64_t>(size, limit));
  const auto offset = static_cast<std::streamoff>(size - count);
  tail = offset > 0;
  input.seekg(tail ? offset - 1 : 0);
  const bool partial_line = tail && input.get() != '\n';
  data.resize(count);
  if (!input.read(data.data(), static_cast<std::streamsize>(count))) return false;
  if (partial_line) {
    const auto newline = data.find('\n');
    if (newline != data.npos && newline + 1 < count) data.erase(0, newline + 1);
  }
  return true;
}

bool IsPublicIpv4(uint8_t a, uint8_t b, uint8_t c, uint8_t d) noexcept {
  (void)d;
  if (a == 0 || a == 10 || a == 127 || a >= 224) return false;
  if (a == 100 && b >= 64 && b <= 127) return false;       // CGNAT 100.64.0.0/10
  if (a == 169 && b == 254) return false;                  // Link-local
  if (a == 172 && b >= 16 && b <= 31) return false;        // RFC 1918
  if (a == 192 && b == 0 && (c == 0 || c == 2)) return false;  // IETF / TEST-NET-1
  if (a == 192 && b == 168) return false;                  // RFC 1918
  if (a == 198 && (b == 18 || b == 19)) return false;      // Benchmarking
  if (a == 198 && b == 51 && c == 100) return false;       // TEST-NET-2
  if (a == 203 && b == 0 && c == 113) return false;        // TEST-NET-3
  return true;
}

bool IsAsciiAlpha(unsigned char ch) noexcept {
  return (ch >= 'A' && ch <= 'Z') || (ch >= 'a' && ch <= 'z');
}

bool IsAsciiDigit(unsigned char ch) noexcept { return ch >= '0' && ch <= '9'; }

bool IsAsciiAlnum(unsigned char ch) noexcept {
  return IsAsciiAlpha(ch) || IsAsciiDigit(ch);
}

bool IsHexDigit(unsigned char ch) noexcept {
  return IsAsciiDigit(ch) || (ch >= 'a' && ch <= 'f') ||
         (ch >= 'A' && ch <= 'F');
}

int HexValue(unsigned char ch) noexcept {
  if (ch >= '0' && ch <= '9') return ch - '0';
  if (ch >= 'a' && ch <= 'f') return 10 + (ch - 'a');
  if (ch >= 'A' && ch <= 'F') return 10 + (ch - 'A');
  return -1;
}

bool EqualsIgnoreCase(std::string_view a, std::string_view b) noexcept {
  if (a.size() != b.size()) return false;
  for (size_t i = 0; i < a.size(); ++i) {
    if (std::tolower(static_cast<unsigned char>(a[i])) !=
        std::tolower(static_cast<unsigned char>(b[i]))) {
      return false;
    }
  }
  return true;
}

bool ParseIpv4Exact(std::string_view token,
                    std::array<uint8_t, 4>& out) noexcept {
  size_t pos = 0;
  for (size_t octet = 0; octet < 4; ++octet) {
    if (pos >= token.size() || !IsAsciiDigit(static_cast<unsigned char>(token[pos]))) {
      return false;
    }
    const size_t start = pos;
    unsigned value = 0;
    while (pos < token.size() &&
           IsAsciiDigit(static_cast<unsigned char>(token[pos]))) {
      value = value * 10u + static_cast<unsigned>(token[pos] - '0');
      if (value > 255u) return false;
      ++pos;
    }
    if (pos - start > 1 && token[start] == '0') return false;
    out[octet] = static_cast<uint8_t>(value);
    if (octet < 3) {
      if (pos >= token.size() || token[pos] != '.') return false;
      ++pos;
    }
  }
  return pos == token.size();
}

bool ParseIpv6Exact(std::string_view token,
                    std::array<uint8_t, 16>& out) noexcept {
  out.fill(0);
  if (token.size() < 2 || token.size() > 45) return false;

  std::array<uint16_t, 8> head{};
  std::array<uint16_t, 8> tail{};
  size_t head_count = 0;
  size_t tail_count = 0;
  bool seen_compress = false;

  size_t pos = 0;
  if (token[0] == ':') {
    if (token.size() < 2 || token[1] != ':') return false;
    seen_compress = true;
    pos = 2;
    if (pos == token.size()) return true;  // "::"
  }

  while (pos < token.size()) {
    const size_t group_start = pos;
    while (pos < token.size() && token[pos] != ':') ++pos;
    const std::string_view part = token.substr(group_start, pos - group_start);
    if (part.empty()) return false;

    if (part.find('.') != std::string_view::npos) {
      // Embedded IPv4 must be the final segment.
      if (pos != token.size()) return false;
      std::array<uint8_t, 4> v4{};
      if (!ParseIpv4Exact(part, v4)) return false;
      const uint16_t hi = static_cast<uint16_t>((uint16_t(v4[0]) << 8) | v4[1]);
      const uint16_t lo = static_cast<uint16_t>((uint16_t(v4[2]) << 8) | v4[3]);
      if (seen_compress) {
        if (head_count + tail_count + 2 > 7) return false;
        tail[tail_count++] = hi;
        tail[tail_count++] = lo;
      } else {
        if (head_count + 2 != 8) return false;
        head[head_count++] = hi;
        head[head_count++] = lo;
      }
      break;
    }

    if (part.size() > 4) return false;
    uint16_t value = 0;
    for (char ch : part) {
      const int hv = HexValue(static_cast<unsigned char>(ch));
      if (hv < 0) return false;
      value = static_cast<uint16_t>((value << 4) | hv);
    }
    if (seen_compress) {
      if (head_count + tail_count >= 7) return false;
      tail[tail_count++] = value;
    } else {
      if (head_count >= 8) return false;
      head[head_count++] = value;
    }

    if (pos == token.size()) break;
    // Current character is ':'.
    ++pos;
    if (pos == token.size()) return false;  // Trailing single ':' is invalid.
    if (token[pos] == ':') {
      if (seen_compress) return false;
      seen_compress = true;
      ++pos;
      if (pos == token.size()) break;
    }
  }

  if (!seen_compress && head_count != 8) return false;
  if (seen_compress && head_count + tail_count > 7) return false;

  std::array<uint16_t, 8> groups{};
  for (size_t i = 0; i < head_count; ++i) groups[i] = head[i];
  const size_t tail_start = 8 - tail_count;
  for (size_t i = 0; i < tail_count; ++i) groups[tail_start + i] = tail[i];
  for (size_t i = 0; i < 8; ++i) {
    out[i * 2] = static_cast<uint8_t>(groups[i] >> 8);
    out[i * 2 + 1] = static_cast<uint8_t>(groups[i] & 0xffu);
  }
  return true;
}

bool IsPublicIpv6(const std::array<uint8_t, 16>& b) noexcept {
  bool all_zero_prefix = true;
  for (size_t i = 0; i < 15; ++i) {
    if (b[i] != 0) {
      all_zero_prefix = false;
      break;
    }
  }
  if (all_zero_prefix && (b[15] == 0 || b[15] == 1)) return false;  // :: / ::1
  if (b[0] == 0xfe && (b[1] & 0xc0u) == 0x80u) return false;        // fe80::/10
  if ((b[0] & 0xfeu) == 0xfcu) return false;                        // fc00::/7 ULA
  if (b[0] == 0xff) return false;                                   // Multicast
  if (b[0] == 0x20 && b[1] == 0x01 && b[2] == 0x0d && b[3] == 0xb8) {
    return false;  // 2001:db8::/32 documentation
  }
  // IPv4-mapped ::ffff:a.b.c.d
  bool v4_mapped = true;
  for (size_t i = 0; i < 10; ++i) {
    if (b[i] != 0) {
      v4_mapped = false;
      break;
    }
  }
  if (v4_mapped && b[10] == 0xff && b[11] == 0xff) {
    return IsPublicIpv4(b[12], b[13], b[14], b[15]);
  }
  return true;
}

bool IsPathUserTerminator(unsigned char ch) noexcept {
  return ch <= 0x20 || ch == 0x7f || ch == '/' || ch == '\\' || ch == '"' ||
         ch == '\'' || ch == ',' || ch == ';' || ch == ')' || ch == ']' ||
         ch == '}' || ch == '>' || ch == ':';
}

bool IsPublicWindowsProfileName(std::string_view name) noexcept {
  return EqualsIgnoreCase(name, "Public") ||
         EqualsIgnoreCase(name, "Default") ||
         EqualsIgnoreCase(name, "Default User") ||
         EqualsIgnoreCase(name, "All Users") ||
         EqualsIgnoreCase(name, "Shared") ||
         EqualsIgnoreCase(name, "<user>");
}

bool TryRedactHomePathAt(std::string_view input, size_t pos, std::string& out,
                         size_t& consumed) {
  auto prev_boundary_ok = [&](size_t idx) {
    if (idx == 0) return true;
    const unsigned char prev = static_cast<unsigned char>(input[idx - 1]);
    return !IsAsciiAlnum(prev) && prev != '_' && prev != '-' && prev != '.';
  };

  size_t prefix_len = 0;
  // POSIX: /home/<user> or /Users/<user>
  if (input[pos] == '/' && prev_boundary_ok(pos)) {
    if (pos + 6 < input.size() &&
        EqualsIgnoreCase(input.substr(pos, 6), "/home/")) {
      prefix_len = 6;
    } else if (pos + 7 < input.size() &&
               EqualsIgnoreCase(input.substr(pos, 7), "/Users/")) {
      prefix_len = 7;
    }
  } else if (IsAsciiAlpha(static_cast<unsigned char>(input[pos])) &&
             prev_boundary_ok(pos) && pos + 9 < input.size() &&
             input[pos + 1] == ':') {
    // Windows: C:\Users\<user>, C:/Users/<user>, or JSON-escaped C:\\Users\\<user>
    size_t p = pos + 2;
    if (p < input.size() && (input[p] == '\\' || input[p] == '/')) {
      const char sep = input[p];
      ++p;
      if (sep == '\\' && p < input.size() && input[p] == '\\') ++p;
      if (p + 6 <= input.size() &&
          EqualsIgnoreCase(input.substr(p, 5), "Users")) {
        p += 5;
        if (p < input.size() && (input[p] == '\\' || input[p] == '/')) {
          const char sep2 = input[p];
          ++p;
          if (sep2 == '\\' && p < input.size() && input[p] == '\\') ++p;
          prefix_len = p - pos;
        }
      }
    }
  }

  if (prefix_len == 0) return false;
  size_t user_end = pos + prefix_len;
  while (user_end < input.size() &&
         !IsPathUserTerminator(static_cast<unsigned char>(input[user_end]))) {
    ++user_end;
  }
  const std::string_view username =
      input.substr(pos + prefix_len, user_end - (pos + prefix_len));
  if (username.empty() || IsPublicWindowsProfileName(username)) return false;

  out.append(input.substr(pos, prefix_len));
  out.append("<user>");
  consumed = user_end - pos;
  return true;
}

bool IsEmailLocalChar(unsigned char ch) noexcept {
  return IsAsciiAlnum(ch) || ch == '.' || ch == '_' || ch == '%' ||
         ch == '+' || ch == '-';
}

bool TryRedactEmailAt(std::string_view input, size_t pos, std::string& out,
                      size_t& consumed) {
  if (!IsEmailLocalChar(static_cast<unsigned char>(input[pos]))) return false;
  if (pos > 0 && IsEmailLocalChar(static_cast<unsigned char>(input[pos - 1]))) {
    return false;
  }

  size_t p = pos;
  while (p < input.size() && p - pos < 64 &&
         IsEmailLocalChar(static_cast<unsigned char>(input[p]))) {
    ++p;
  }
  if (p == pos || p >= input.size() || input[p] != '@') return false;
  if (input[pos] == '.' || input[p - 1] == '.') return false;

  const size_t domain_start = p + 1;
  p = domain_start;
  size_t dot_count = 0;
  size_t label_len = 0;
  size_t last_label_start = domain_start;
  bool last_label_alpha_only = true;
  while (p < input.size() && p - domain_start < 253) {
    const unsigned char ch = static_cast<unsigned char>(input[p]);
    if (ch == '.') {
      if (label_len == 0 || input[p - 1] == '-') return false;
      ++dot_count;
      label_len = 0;
      last_label_start = p + 1;
      last_label_alpha_only = true;
    } else if (IsAsciiAlnum(ch) || ch == '-') {
      if (label_len == 0 && ch == '-') return false;
      if (!IsAsciiAlpha(ch)) last_label_alpha_only = false;
      ++label_len;
    } else {
      break;
    }
    ++p;
  }
  if (dot_count == 0 || label_len < 2 || label_len > 24 ||
      !last_label_alpha_only || input[p - 1] == '-') {
    return false;
  }
  if (p < input.size()) {
    const unsigned char next = static_cast<unsigned char>(input[p]);
    if (IsAsciiAlnum(next) || next == '_' || next == '-' || next == '@') {
      return false;
    }
  }
  (void)last_label_start;
  out.append("<redacted-email>");
  consumed = p - pos;
  return true;
}

bool IsIpBoundaryChar(unsigned char ch) noexcept {
  return !IsAsciiAlnum(ch) && ch != '.' && ch != '_' && ch != '-';
}

bool TryRedactPublicIpv4At(std::string_view input, size_t pos, std::string& out,
                           size_t& consumed) {
  if (!IsAsciiDigit(static_cast<unsigned char>(input[pos]))) return false;
  if (pos > 0 && !IsIpBoundaryChar(static_cast<unsigned char>(input[pos - 1]))) {
    return false;
  }
  size_t p = pos;
  while (p < input.size() && p - pos < 16 &&
         (IsAsciiDigit(static_cast<unsigned char>(input[p])) ||
          input[p] == '.')) {
    ++p;
  }
  const size_t len = p - pos;
  if (len < 7 || len > 15) return false;
  if (p < input.size() && !IsIpBoundaryChar(static_cast<unsigned char>(input[p]))) {
    return false;
  }
  std::array<uint8_t, 4> octets{};
  if (!ParseIpv4Exact(input.substr(pos, len), octets)) return false;
  if (!IsPublicIpv4(octets[0], octets[1], octets[2], octets[3])) return false;

  out.append("<redacted-ipv4>");
  consumed = len;
  return true;
}

bool TryRedactPublicIpv6At(std::string_view input, size_t pos, std::string& out,
                           size_t& consumed) {
  const unsigned char first = static_cast<unsigned char>(input[pos]);
  if (!IsHexDigit(first) && first != ':') return false;
  if (pos > 0) {
    const unsigned char prev = static_cast<unsigned char>(input[pos - 1]);
    if (IsAsciiAlnum(prev) || prev == ':' || prev == '_' || prev == '.' ||
        prev == '-') {
      return false;
    }
  }
  size_t p = pos;
  size_t colons = 0;
  while (p < input.size() && p - pos < 46) {
    const unsigned char ch = static_cast<unsigned char>(input[p]);
    if (ch == ':') {
      ++colons;
      ++p;
    } else if (IsHexDigit(ch) || ch == '.') {
      ++p;
    } else {
      break;
    }
  }
  if (colons < 2) return false;
  if (p < input.size()) {
    const unsigned char next = static_cast<unsigned char>(input[p]);
    if (IsAsciiAlnum(next) || next == '_' || next == '-') return false;
  }
  const std::string_view candidate = input.substr(pos, p - pos);
  std::array<uint8_t, 16> bytes{};
  if (!ParseIpv6Exact(candidate, bytes)) return false;
  if (!IsPublicIpv6(bytes)) return false;

  // Include any trailing %zone_id if present on the address token.
  if (p < input.size() && input[p] == '%') {
    ++p;
    while (p < input.size()) {
      const unsigned char z = static_cast<unsigned char>(input[p]);
      if (IsAsciiAlnum(z) || z == '_' || z == '-' || z == '.') {
        ++p;
      } else {
        break;
      }
    }
  }
  out.append("<redacted-ipv6>");
  consumed = p - pos;
  return true;
}

std::string RedactDiagnosticLog(std::string_view input) {
  std::string out;
  out.reserve(input.size());
  size_t i = 0;
  while (i < input.size()) {
    size_t consumed = 0;
    if (TryRedactHomePathAt(input, i, out, consumed) ||
        TryRedactEmailAt(input, i, out, consumed) ||
        TryRedactPublicIpv6At(input, i, out, consumed) ||
        TryRedactPublicIpv4At(input, i, out, consumed)) {
      i += consumed;
      continue;
    }
    out.push_back(input[i]);
    ++i;
  }
  return out;
}

// Satisfy small files first, then share the remaining bytes among large files.
// Current and recently rotated logs get more space while every source gets a tail.
void CollectLogs(LogCollection& logs, std::vector<Entry>& entries) {
  std::stable_sort(logs.files.begin(), logs.files.end(), [](const LogFile& a, const LogFile& b) {
    return a.requested * b.weight < b.requested * a.weight;
  });
  unsigned weight = 0;
  for (const auto& file : logs.files) weight += file.weight;
  size_t remaining = kLogBudget;
  for (const auto& file : logs.files) {
    const size_t limit = std::min(file.requested, remaining * file.weight / weight);
    weight -= file.weight;
    bool tail = false;
    std::string data;
    if (!ReadTail(file.path, limit, data, tail)) {
      logs.ReadFailure(file.name);
    } else if (data.empty()) {
      logs.coverage += file.name + ": empty\n";
    } else {
      remaining -= data.size();
      data = RedactDiagnosticLog(data);
      logs.coverage += file.name + (tail ? " (tail): " : ": ") + TimeRange(data) + "\n";
      entries.push_back({file.name, std::move(data)});
    }
  }
}
}  // namespace

std::string DiagnosticFileName() {
  return "CrossDeck-diagnostics-" +
         TimeText(std::time(nullptr), "%Y%m%d-%H%M%S") + ".zip";
}

ExportResult ExportDiagnostics(const DiagnosticLogDirectories& directories,
                               const fs::path& destination,
                               const std::string& version, std::time_t now) {
  std::vector<Entry> entries;
  LogCollection logs;
  try {
    logs = FindLogs(directories);
    CollectLogs(logs, entries);
  } catch (...) {
    return {ExportError::read_failed};
  }
  if (entries.empty()) return {logs.read_failed ? ExportError::read_failed : ExportError::no_logs};
  const auto& identity = GetBuildIdentity();
  std::string info =
      "CrossDeck diagnostics\nVersion: " + version +
      "\nCrossDeck commit: " + identity.crossdesk_revision +
      "\nCrossDeck source state: " + identity.crossdesk_state +
      "\nMiniRTC commit: " + identity.minirtc_revision +
      "\nMiniRTC source state: " + identity.minirtc_state +
      "\nPlatform: " + Platform() +
      "\nProcess bits: " + std::to_string(sizeof(void*) * 8) +
      "\nExported UTC: " + TimeText(now, "%Y-%m-%d %H:%M:%S", true) +
      "\n" + logs.coverage +
      "Included log contents are redacted by default (public IPv4/IPv6 addresses, email addresses, and home directory usernames).\n"
      "Configuration files and screen previews are not included.\n"
      "Review the logs before sharing. GitHub issue attachments are public.\n";
  entries.insert(entries.begin(), {"environment.txt", std::move(info)});
  try {
    private_file::Write(destination, Zip(entries));
  } catch (...) {
    return {ExportError::write_failed};
  }
  return {};
}
}  // namespace crossdesk::feedback
