/*
 * @Author: DI JUNKUN
 * @Date: 2026-10-16
 * Copyright (c) 2026 by DI JUNKUN, All Rights Reserved.
 */

#ifndef _FILE_TRANSFER_CORE_H_
#define _FILE_TRANSFER_CORE_H_

#include <file_transfer_format.h>
#include <stream_names.h>
#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cerrno>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <ctime>
#include <filesystem>
#include <fstream>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <random>
#include <string>
#include <string_view>
#include <system_error>
#include <type_traits>
#include <utility>
#include <vector>
#if defined(_WIN32)
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#endif

namespace crossdesk::file_transfer {

// Send callbacks may defer a chunk or an ACK until the next pump.
// Other nonzero results remain terminal.
inline constexpr int kRetryLater = 1;
inline constexpr size_t kLegacyWindow = 1024 * 1024;
inline constexpr size_t kLargeWindow = 16 * 1024 * 1024;
inline constexpr uint32_t kFileResumeAck = 0x08;
inline constexpr size_t kResumeTailVerifyBytes = 64 * 1024;
inline constexpr size_t kMaxResumeCheckpointsPerDir = 32;
inline constexpr int64_t kResumeCheckpointTtlSeconds = 7LL * 24 * 3600;
inline constexpr char kResumeDirName[] = ".crossdesk-resume";
inline constexpr uint64_t kMaxReceiveFileSize = 64ULL * 1024 * 1024 * 1024;
inline constexpr uint64_t kMaxReceiveReorderAhead = 16ULL * 1024 * 1024;
inline constexpr uint64_t kDefaultMinFreeDiskBytes = 1ULL * 1024 * 1024 * 1024;  // 1 GiB
inline constexpr unsigned kDefaultMinFreeDiskPercent = 5;  // 5%
inline constexpr auto kDesktopTimeout = std::chrono::seconds(90);
inline constexpr char kIncomingLimitFailure[] = "incoming_limit";
inline constexpr char kInsufficientDiskSpaceFailure[] = "insufficient_disk_space";

enum class ConflictPolicy {
  KeepBoth = 0,
  Overwrite = 1,
  Skip = 2,
};

struct ResumeCheckpoint {
  std::string file_name;
  uint64_t total_size = 0;
  uint64_t written_bytes = 0;
  std::string tail_sha256;
  int64_t mtime = 0;
  std::filesystem::path partial_path;
  std::filesystem::path meta_path;
};

namespace detail {

class Sha256 {
 public:
  Sha256() { Reset(); }
  void Reset() noexcept {
    h_[0] = 0x6a09e667u; h_[1] = 0xbb67ae85u; h_[2] = 0x3c6ef372u; h_[3] = 0xa54ff53au;
    h_[4] = 0x510e527fu; h_[5] = 0x9b05688cu; h_[6] = 0x1f83d9abu; h_[7] = 0x5be0cd19u;
    total_ = 0;
    buf_len_ = 0;
  }
  void Update(const void* data, size_t len) noexcept {
    const auto* p = static_cast<const uint8_t*>(data);
    total_ += len;
    if (buf_len_ > 0) {
      const size_t take = (std::min)(len, 64 - buf_len_);
      std::memcpy(buf_ + buf_len_, p, take);
      buf_len_ += take;
      p += take;
      len -= take;
      if (buf_len_ == 64) { Transform(buf_); buf_len_ = 0; }
    }
    while (len >= 64) { Transform(p); p += 64; len -= 64; }
    if (len > 0) { std::memcpy(buf_, p, len); buf_len_ = len; }
  }
  std::string FinalHex() noexcept {
    const uint64_t bits = total_ * 8u;
    buf_[buf_len_++] = 0x80u;
    if (buf_len_ > 56) {
      std::memset(buf_ + buf_len_, 0, 64 - buf_len_);
      Transform(buf_);
      buf_len_ = 0;
    }
    std::memset(buf_ + buf_len_, 0, 56 - buf_len_);
    for (int i = 0; i < 8; ++i) buf_[56 + i] = static_cast<uint8_t>(bits >> ((7 - i) * 8));
    Transform(buf_);
    static constexpr char kHex[] = "0123456789abcdef";
    std::string hex(64, '0');
    for (size_t i = 0; i < 8; ++i) {
      for (int shift = 7; shift >= 0; --shift) {
        hex[i * 8 + static_cast<size_t>(7 - shift)] = kHex[(h_[i] >> (shift * 4)) & 0xfu];
      }
    }
    return hex;
  }

 private:
  static constexpr uint32_t Rotr(uint32_t x, uint32_t n) noexcept {
    return (x >> n) | (x << (32u - n));
  }
  void Transform(const uint8_t block[64]) noexcept {
    static constexpr uint32_t kK[64] = {
        0x428a2f98u, 0x71374491u, 0xb5c0fbcfu, 0xe9b5dba5u, 0x3956c25bu, 0x59f111f1u, 0x923f82a4u, 0xab1c5ed5u,
        0xd807aa98u, 0x12835b01u, 0x243185beu, 0x550c7dc3u, 0x72be5d74u, 0x80deb1feu, 0x9bdc06a7u, 0xc19bf174u,
        0xe49b69c1u, 0xefbe4786u, 0x0fc19dc6u, 0x240ca1ccu, 0x2de92c6fu, 0x4a7484aau, 0x5cb0a9dcu, 0x76f988dau,
        0x983e5152u, 0xa831c66du, 0xb00327c8u, 0xbf597fc7u, 0xc6e00bf3u, 0xd5a79147u, 0x06ca6351u, 0x14292967u,
        0x27b70a85u, 0x2e1b2138u, 0x4d2c6dfcu, 0x53380d13u, 0x650a7354u, 0x766a0abbu, 0x81c2c92eu, 0x92722c85u,
        0xa2bfe8a1u, 0xa81a664bu, 0xc24b8b70u, 0xc76c51a3u, 0xd192e819u, 0xd6990624u, 0xf40e3585u, 0x106aa070u,
        0x19a4c116u, 0x1e376c08u, 0x2748774cu, 0x34b0bcb5u, 0x391c0cb3u, 0x4ed8aa4au, 0x5b9cca4fu, 0x682e6ff3u,
        0x748f82eeu, 0x78a5636fu, 0x84c87814u, 0x8cc70208u, 0x90befffau, 0xa4506cebu, 0xbef9a3f7u, 0xc67178f2u};
    uint32_t w[64];
    for (int i = 0; i < 16; ++i) {
      w[i] = (uint32_t(block[i * 4]) << 24) | (uint32_t(block[i * 4 + 1]) << 16) |
             (uint32_t(block[i * 4 + 2]) << 8) | uint32_t(block[i * 4 + 3]);
    }
    for (int i = 16; i < 64; ++i) {
      const uint32_t s0 = Rotr(w[i - 15], 7) ^ Rotr(w[i - 15], 18) ^ (w[i - 15] >> 3);
      const uint32_t s1 = Rotr(w[i - 2], 17) ^ Rotr(w[i - 2], 19) ^ (w[i - 2] >> 10);
      w[i] = w[i - 16] + s0 + w[i - 7] + s1;
    }
    uint32_t a = h_[0], b = h_[1], c = h_[2], d = h_[3];
    uint32_t e = h_[4], f = h_[5], g = h_[6], h = h_[7];
    for (int i = 0; i < 64; ++i) {
      const uint32_t S1 = Rotr(e, 6) ^ Rotr(e, 11) ^ Rotr(e, 25);
      const uint32_t ch = (e & f) ^ ((~e) & g);
      const uint32_t t1 = h + S1 + ch + kK[i] + w[i];
      const uint32_t S0 = Rotr(a, 2) ^ Rotr(a, 13) ^ Rotr(a, 22);
      const uint32_t maj = (a & b) ^ (a & c) ^ (b & c);
      const uint32_t t2 = S0 + maj;
      h = g; g = f; f = e; e = d + t1;
      d = c; c = b; b = a; a = t1 + t2;
    }
    h_[0] += a; h_[1] += b; h_[2] += c; h_[3] += d;
    h_[4] += e; h_[5] += f; h_[6] += g; h_[7] += h;
  }
  uint32_t h_[8]{};
  uint64_t total_ = 0;
  uint8_t buf_[64]{};
  size_t buf_len_ = 0;
};

inline std::string Sha256Hex(std::string_view input) {
  Sha256 h;
  if (!input.empty()) h.Update(input.data(), input.size());
  return h.FinalHex();
}

inline std::string ComputeTailSha256(const std::filesystem::path& path, uint64_t up_to_bytes) {
  if (up_to_bytes == 0) return {};
  std::ifstream in(path, std::ios::binary);
  if (!in) return {};
  const uint64_t window = (std::min<uint64_t>)(up_to_bytes, kResumeTailVerifyBytes);
  const uint64_t start = up_to_bytes - window;
  in.seekg(static_cast<std::streamoff>(start), std::ios::beg);
  if (!in) return {};
  Sha256 hasher;
  std::array<char, 16384> buf{};
  uint64_t remaining = window;
  while (remaining > 0) {
    const size_t step = static_cast<size_t>((std::min<uint64_t>)(remaining, buf.size()));
    if (!in.read(buf.data(), static_cast<std::streamsize>(step))) return {};
    hasher.Update(buf.data(), step);
    remaining -= step;
  }
  return hasher.FinalHex();
}

inline std::string CheckpointStem(const std::string& safe_name, uint64_t total_size) {
  std::string key = safe_name;
  key.push_back('\0');
  key += std::to_string(total_size);
  return Sha256Hex(key).substr(0, 24);
}

inline std::string JsonEscape(std::string_view text) {
  std::string out;
  out.reserve(text.size() + 8);
  for (unsigned char ch : text) {
    switch (ch) {
      case '"':  out += "\\\""; break;
      case '\\': out += "\\\\"; break;
      case '\b': out += "\\b"; break;
      case '\f': out += "\\f"; break;
      case '\n': out += "\\n"; break;
      case '\r': out += "\\r"; break;
      case '\t': out += "\\t"; break;
      default:
        if (ch < 0x20) {
          char esc[8];
          std::snprintf(esc, sizeof(esc), "\\u%04x", ch);
          out += esc;
        } else {
          out.push_back(static_cast<char>(ch));
        }
        break;
    }
  }
  return out;
}

inline bool ExtractJsonStringField(std::string_view json, std::string_view field,
                                   std::string& value_out) {
  const std::string key = "\"" + std::string(field) + "\"";
  size_t pos = json.find(key);
  if (pos == std::string_view::npos) return false;
  pos = json.find(':', pos + key.size());
  if (pos == std::string_view::npos) return false;
  ++pos;
  while (pos < json.size() && (json[pos] == ' ' || json[pos] == '\t' || json[pos] == '\r' || json[pos] == '\n')) ++pos;
  if (pos >= json.size() || json[pos] != '"') return false;
  ++pos;
  std::string result;
  while (pos < json.size()) {
    const char ch = json[pos++];
    if (ch == '"') {
      value_out = std::move(result);
      return true;
    }
    if (ch == '\\') {
      if (pos >= json.size()) return false;
      const char esc = json[pos++];
      switch (esc) {
        case '"':  result.push_back('"'); break;
        case '\\': result.push_back('\\'); break;
        case '/':  result.push_back('/'); break;
        case 'b':  result.push_back('\b'); break;
        case 'f':  result.push_back('\f'); break;
        case 'n':  result.push_back('\n'); break;
        case 'r':  result.push_back('\r'); break;
        case 't':  result.push_back('\t'); break;
        default: return false;
      }
    } else {
      result.push_back(ch);
    }
  }
  return false;
}

inline bool ExtractJsonUint64Field(std::string_view json, std::string_view field,
                                   uint64_t& value_out) {
  const std::string key = "\"" + std::string(field) + "\"";
  size_t pos = json.find(key);
  if (pos == std::string_view::npos) return false;
  pos = json.find(':', pos + key.size());
  if (pos == std::string_view::npos) return false;
  ++pos;
  while (pos < json.size() && (json[pos] == ' ' || json[pos] == '\t' || json[pos] == '\r' || json[pos] == '\n')) ++pos;
  if (pos >= json.size() || json[pos] < '0' || json[pos] > '9') return false;
  uint64_t val = 0;
  while (pos < json.size() && json[pos] >= '0' && json[pos] <= '9') {
    const uint64_t digit = static_cast<uint64_t>(json[pos] - '0');
    if (val > (UINT64_MAX - digit) / 10u) return false;
    val = val * 10u + digit;
    ++pos;
  }
  value_out = val;
  return true;
}

inline std::atomic<int>& DefaultConflictPolicyAtomic() noexcept {
  static std::atomic<int> policy{static_cast<int>(ConflictPolicy::KeepBoth)};
  return policy;
}

inline std::mutex& FileConflictPolicyMutex() noexcept {
  static std::mutex mutex;
  return mutex;
}

inline std::map<std::pair<std::string, uint32_t>, ConflictPolicy>&
FileConflictPolicyMap() noexcept {
  static std::map<std::pair<std::string, uint32_t>, ConflictPolicy> overrides;
  return overrides;
}

// MSVC STL's symlink_status(p, ec) returns file_type::not_found while setting
// ec to ERROR_FILE_NOT_FOUND (2) or ERROR_PATH_NOT_FOUND (3), both of which
// match std::errc::no_such_file_or_directory. POSIX STLs clear ec on not_found.
inline bool IsMissingPathStatus(std::filesystem::file_status st,
                                const std::error_code& ec) noexcept {
  return st.type() == std::filesystem::file_type::not_found &&
         (!ec || ec == std::errc::no_such_file_or_directory);
}

inline bool IsNotFound(const std::filesystem::path& p) noexcept {
  std::error_code ec;
  const auto st = std::filesystem::symlink_status(p, ec);
  return IsMissingPathStatus(st, ec);
}

inline bool IsSafeExistingDir(const std::filesystem::path& dir) noexcept {
  std::error_code ec;
  const auto st = std::filesystem::symlink_status(dir, ec);
  if (ec) return false;
  return !std::filesystem::is_symlink(st) && std::filesystem::is_directory(st);
}

inline bool IsSafeRegularFile(const std::filesystem::path& p) noexcept {
  std::error_code ec;
  const auto st = std::filesystem::symlink_status(p, ec);
  if (ec) return false;
  return !std::filesystem::is_symlink(st) && std::filesystem::is_regular_file(st);
}

inline bool IsNotSymlinkIfPresent(const std::filesystem::path& p) noexcept {
  std::error_code ec;
  const auto st = std::filesystem::symlink_status(p, ec);
  if (IsMissingPathStatus(st, ec)) return true;
  if (ec) return false;
  return !std::filesystem::is_symlink(st);
}

inline std::string RandomHexSuffix(const void* salt_ptr) {
  static std::atomic<uint64_t> counter{1};
  uint64_t r1 = 0, r2 = 0;
  try {
    std::random_device rd;
    r1 = (static_cast<uint64_t>(rd()) << 32) ^ static_cast<uint64_t>(rd());
    r2 = (static_cast<uint64_t>(rd()) << 32) ^ static_cast<uint64_t>(rd());
  } catch (...) {
  }
  const uint64_t seq = counter.fetch_add(1, std::memory_order_relaxed);
  const uint64_t ts = static_cast<uint64_t>(
      std::chrono::steady_clock::now().time_since_epoch().count());
  const uint64_t addr = static_cast<uint64_t>(reinterpret_cast<uintptr_t>(salt_ptr));
  uint64_t buf[5] = {r1, r2, seq, ts, addr};
  Sha256 hasher;
  hasher.Update(buf, sizeof(buf));
  return hasher.FinalHex().substr(0, 16);
}

}  // namespace detail

inline std::string SessionConflictScope(uint64_t session_id) {
  return "session:" + std::to_string(session_id);
}

inline void SetDefaultConflictPolicy(ConflictPolicy policy) noexcept {
  detail::DefaultConflictPolicyAtomic().store(static_cast<int>(policy),
                                              std::memory_order_release);
}

inline ConflictPolicy GetDefaultConflictPolicy() noexcept {
  const int raw = detail::DefaultConflictPolicyAtomic().load(std::memory_order_acquire);
  if (raw == static_cast<int>(ConflictPolicy::Overwrite)) return ConflictPolicy::Overwrite;
  if (raw == static_cast<int>(ConflictPolicy::Skip)) return ConflictPolicy::Skip;
  return ConflictPolicy::KeepBoth;
}

inline void SetFileConflictPolicyOverride(const std::string& scope,
                                          uint32_t file_id,
                                          ConflictPolicy policy) {
  if (scope.empty() || !file_id) return;
  std::lock_guard<std::mutex> lock(detail::FileConflictPolicyMutex());
  auto& map = detail::FileConflictPolicyMap();
  if (map.size() >= 4096) map.erase(map.begin());
  map[{scope, file_id}] = policy;
}

inline std::optional<ConflictPolicy> TakeFileConflictPolicyOverride(
    const std::string& scope, uint32_t file_id) {
  if (scope.empty() || !file_id) return std::nullopt;
  std::lock_guard<std::mutex> lock(detail::FileConflictPolicyMutex());
  auto& map = detail::FileConflictPolicyMap();
  const auto it = map.find({scope, file_id});
  if (it == map.end()) return std::nullopt;
  const auto policy = it->second;
  map.erase(it);
  return policy;
}

inline void ClearFileConflictPolicyOverride(const std::string& scope,
                                            uint32_t file_id) {
  if (scope.empty() || !file_id) return;
  std::lock_guard<std::mutex> lock(detail::FileConflictPolicyMutex());
  detail::FileConflictPolicyMap().erase({scope, file_id});
}

inline void ClearScopeConflictPolicyOverrides(const std::string& scope) {
  if (scope.empty()) return;
  std::lock_guard<std::mutex> lock(detail::FileConflictPolicyMutex());
  auto& map = detail::FileConflictPolicyMap();
  for (auto it = map.begin(); it != map.end();) {
    if (it->first.first == scope) it = map.erase(it);
    else ++it;
  }
}

// UI, RTC peers and platform permissions stay in the adapters. Only mobile
// adapters transfer ownership of disposable picker copies to this engine.
struct Options {
  bool remove_source = false;
  bool receive_subdirectory = false;
  size_t max_incoming = 0;
  // Both endpoints must opt in. Some adapters have small callback queues.
  bool large_window = false;
  // Minimum free disk space to retain after admitting a new incoming file.
  // Effective floor is min(min_free_disk_bytes, capacity * min_free_disk_percent / 100)
  // when both are nonzero (retaining >= 1 GiB on >= 20 GiB volumes and >= 5% on
  // smaller volumes). Set both to 0 to disable.
  uint64_t min_free_disk_bytes = kDefaultMinFreeDiskBytes;
  unsigned min_free_disk_percent = kDefaultMinFreeDiskPercent;
  // Preserve verified .partial + .resume.json checkpoints on unexpected drops.
  bool enable_resume = true;
  // Per-session conflict policy override; falls back to process default (KeepBoth).
  std::optional<ConflictPolicy> conflict_policy = std::nullopt;
};

enum class Status { Idle, Sending, Completed, Failed, Cancelled };
struct SendState {
  uint32_t id = 0;
  uint64_t total = 0, acknowledged = 0;
  Status status = Status::Idle;
  const char* failure = "";
};

enum class ReceiveStatus { Receiving, Completed, Failed, Cancelled };
struct ReceiveState {
  uint32_t id = 0;
  std::string name = {};
  uint64_t total = 0, received = 0;
  ReceiveStatus status = ReceiveStatus::Receiving;
  const char* failure = "";
  bool skipped = false;
  bool resumed = false;
  std::string final_path = {};
  uint64_t session_id = 0;
  bool conflict_detected = false;
  std::string target_directory = {};
  std::string conflict_existing_path = {};
};

class Session {
 public:
  using Clock = std::chrono::steady_clock;
  using Send = std::function<int(const char*, const char*, size_t)>;
  // Progress callbacks must not reenter the session. Transport callbacks run
  // outside its mutex, allowing immediate/reentrant ACKs and concurrent peers.
  using Progress = std::function<void(const std::string&, double, bool,
                                      const std::string&)>;
  using ProgressWithId = std::function<void(uint32_t, const std::string&, double,
                                            bool, const std::string&)>;
  // Exact accepted bytes and terminal state, keyed by this peer's wire ID.
  using ReceiveProgress = std::function<void(const ReceiveState&)>;
  Session(Send send, Progress progress, Options options = {},
          ReceiveProgress receive_progress = {})
      : send_(std::move(send)), receive_progress_(std::move(receive_progress)), options_(options) {
    if (progress) {
      progress_ = [callback = std::move(progress)](uint32_t, const std::string& name,
                                                  double value, bool sending,
                                                  const std::string& path) {
        callback(name, value, sending, path);
      };
    }
  }
  // Keep {} and generic callbacks bound to the original four-argument API.
  template <typename Callback,
            std::enable_if_t<std::is_convertible_v<Callback, ProgressWithId> &&
                             !std::is_convertible_v<Callback, Progress>, int> = 0>
  Session(Send send, Callback progress, Options options = {})
      : send_(std::move(send)), progress_(std::move(progress)), options_(options) {}
  ~Session() {
    std::string scope;
    {
      std::lock_guard<std::mutex> lock(mutex_);
      scope = ConflictScopeLocked();
      Clear();
    }
    ClearScopeConflictPolicyOverrides(scope);
  }

  uint64_t SessionId() const noexcept { return session_id_; }
  void SetConflictScope(std::string scope) {
    std::lock_guard<std::mutex> lock(mutex_);
    conflict_scope_ = std::move(scope);
  }
  std::string ConflictScope() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return ConflictScopeLocked();
  }

  static bool IsSafeName(const std::string& name) { return SafeName(name) == name; }
  static bool IsDosDeviceName(const std::string& name) {
    auto base = name.substr(0, name.find('.'));
    while (!base.empty() && base.back() == ' ') base.pop_back();
    for (char& ch : base) {
      if (ch >= 'a' && ch <= 'z') ch = static_cast<char>(ch - 'a' + 'A');
    }
    if (base == "CON" || base == "PRN" || base == "AUX" || base == "NUL" ||
        base == "CONIN$" || base == "CONOUT$")
      return true;
    if (base.compare(0, 3, "COM") != 0 && base.compare(0, 3, "LPT") != 0)
      return false;
    const auto digit = base.substr(3);
    // Windows also recognizes superscript 1, 2 and 3, encoded here in UTF-8.
    return (digit.size() == 1 && digit[0] >= '1' && digit[0] <= '9') ||
           digit == "\xC2\xB9" || digit == "\xC2\xB2" || digit == "\xC2\xB3";
  }
  using DiskSpaceProvider = std::function<std::optional<std::filesystem::space_info>(
      const std::filesystem::path&)>;
  void SetDiskSpaceProvider(DiskSpaceProvider provider) {
    std::lock_guard<std::mutex> lock(mutex_);
    disk_space_provider_ = std::move(provider);
  }

  static uint32_t NextFileId() {
    static std::atomic<uint32_t> next{1};
    uint32_t id;
    do { id = next.fetch_add(1); } while (id == 0);
    return id;
  }
  void SetDirectory(std::filesystem::path directory) {
    std::lock_guard<std::mutex> lock(mutex_);
    directory_ = std::move(directory);
  }
  // A browser destination belongs to one wire ID, never to the whole peer.
  // Keep reservations until consumed: other queued files may take hours.
  bool ReserveDirectory(uint32_t id, const std::filesystem::path& directory, const std::string& name = {}) {
    std::lock_guard<std::mutex> lock(mutex_);
    if (closed_ || !id || incoming_.count(id) || cancelled_incoming_.count(id) ||
        destinations_.size() >= 8192)
      return false;
    return destinations_.emplace(id, Reservation{directory, name, {}}).second;
  }
  // Controller-initiated downloads use only the configured receive directory.
  // Register the whole prepare batch before acknowledging it to the sender.
  bool ReserveDownloads(const std::string& transfer, const std::map<uint32_t, std::string>& names) {
    std::lock_guard<std::mutex> lock(mutex_);
    if (closed_ || directory_.empty() || transfer.empty() || names.empty() ||
        destinations_.size() + names.size() > 8192) return false;
    for (const auto& [id, name] : names)
      if (!id || name.empty() || incoming_.count(id) || cancelled_incoming_.count(id) ||
          destinations_.count(id)) return false;
    for (const auto& [id, name] : names) {
      destinations_.emplace(id, Reservation{directory_, name, transfer});
      Notify(id, name, 0, false, "");
    }
    return true;
  }
  void FailDownload(const std::string& transfer, uint32_t id) {
    std::lock_guard<std::mutex> lock(mutex_);
    if (transfer.empty()) return;
    auto pending = destinations_.find(id);
    auto active = incoming_.find(id);
    if (pending != destinations_.end() && pending->second.transfer == transfer) {
      Notify(id, pending->second.name, -1, false, "");
      destinations_.erase(pending);
    } else if (active != incoming_.end() && active->second.transfer == transfer) {
      NotifyReceive(id, active->second, ReceiveStatus::Failed, "remote_failed");
      Notify(id, active->second.name, -1, false, "");
      Remove(active->second);
      incoming_.erase(active);
    } else return;
    cancelled_incoming_[id] = Clock::now();
  }
  using ConflictResolver = std::function<ConflictPolicy(
      uint32_t id, const std::string& name, const std::filesystem::path& existing_path)>;
  void SetConflictPolicy(ConflictPolicy policy) {
    std::lock_guard<std::mutex> lock(mutex_);
    options_.conflict_policy = policy;
  }
  ConflictPolicy GetConflictPolicy() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return options_.conflict_policy.value_or(GetDefaultConflictPolicy());
  }
  void SetConflictResolver(ConflictResolver resolver) {
    std::lock_guard<std::mutex> lock(mutex_);
    conflict_resolver_ = std::move(resolver);
  }
  static std::optional<ResumeCheckpoint> FindResumeCheckpoint(
      const std::filesystem::path& directory, const std::string& name,
      uint64_t total_size) {
    if (directory.empty() || total_size == 0) return std::nullopt;
    const std::string safe_name = SafeName(name);
    const auto resume_dir = directory / kResumeDirName;
    if (!detail::IsSafeExistingDir(resume_dir)) return std::nullopt;
    const auto stem = detail::CheckpointStem(safe_name, total_size);
    const auto meta_path = resume_dir / (stem + ".resume.json");
    const auto partial_path = resume_dir / (stem + ".partial");
    if (!detail::IsSafeRegularFile(meta_path) ||
        !detail::IsSafeRegularFile(partial_path)) {
      return std::nullopt;
    }
    auto purge = [&]() -> std::optional<ResumeCheckpoint> {
      if (!detail::IsSafeExistingDir(resume_dir)) return std::nullopt;
      std::error_code rm_ec;
      if (detail::IsSafeRegularFile(meta_path)) {
        std::filesystem::remove(meta_path, rm_ec);
      }
      if (detail::IsSafeRegularFile(partial_path)) {
        std::filesystem::remove(partial_path, rm_ec);
      }
      return std::nullopt;
    };
    std::ifstream in(meta_path, std::ios::binary);
    if (!in) return purge();
    std::string raw(4096, '\0');
    in.read(raw.data(), static_cast<std::streamsize>(raw.size()));
    raw.resize(static_cast<size_t>(in.gcount()));
    if (raw.empty() || raw.size() >= 4096) return purge();

    ResumeCheckpoint cp;
    uint64_t mtime_u64 = 0;
    if (!detail::ExtractJsonStringField(raw, "file_name", cp.file_name) ||
        !detail::ExtractJsonUint64Field(raw, "total_size", cp.total_size) ||
        !detail::ExtractJsonUint64Field(raw, "written_bytes", cp.written_bytes) ||
        !detail::ExtractJsonStringField(raw, "tail_sha256", cp.tail_sha256) ||
        !detail::ExtractJsonUint64Field(raw, "mtime", mtime_u64)) {
      return purge();
    }
    cp.mtime = static_cast<int64_t>(mtime_u64);
    const int64_t now_utc = static_cast<int64_t>(std::time(nullptr));
    if (cp.file_name != safe_name || cp.total_size != total_size ||
        cp.written_bytes == 0 || cp.written_bytes >= total_size ||
        cp.tail_sha256.size() != 64 ||
        (now_utc > cp.mtime && now_utc - cp.mtime > kResumeCheckpointTtlSeconds)) {
      return purge();
    }
    std::error_code ec;
    const auto disk_size = std::filesystem::file_size(partial_path, ec);
    if (ec || disk_size != cp.written_bytes) return purge();
    if (!detail::IsSafeRegularFile(partial_path) ||
        detail::ComputeTailSha256(partial_path, cp.written_bytes) != cp.tail_sha256) {
      return purge();
    }
    cp.partial_path = partial_path;
    cp.meta_path = meta_path;
    return cp;
  }
  static void DeleteResumeCheckpoint(const std::filesystem::path& directory,
                                     const std::string& name,
                                     uint64_t total_size) {
    if (directory.empty() || name.empty() || total_size == 0) return;
    const auto resume_dir = directory / kResumeDirName;
    if (!detail::IsSafeExistingDir(resume_dir)) return;
    const auto stem = detail::CheckpointStem(SafeName(name), total_size);
    const auto meta_path = resume_dir / (stem + ".resume.json");
    const auto partial_path = resume_dir / (stem + ".partial");
    std::error_code ec;
    if (detail::IsSafeRegularFile(meta_path)) std::filesystem::remove(meta_path, ec);
    if (detail::IsSafeRegularFile(partial_path)) std::filesystem::remove(partial_path, ec);
    if (detail::IsSafeExistingDir(resume_dir) && std::filesystem::is_empty(resume_dir, ec) && !ec) {
      std::filesystem::remove(resume_dir, ec);
    }
  }
  bool Start(const std::filesystem::path& path, const std::string& name,
             Clock::time_point now = Clock::now(), uint32_t id = 0,
             uint64_t negotiated_resume_offset = 0,
             const std::string& expected_tail_sha256 = {}) {
    std::lock_guard<std::mutex> lock(mutex_);
    if (closed_ || outgoing_ || !send_ || name.empty() || name.size() > UINT16_MAX) return false;
    std::error_code ec;
    if (!std::filesystem::is_regular_file(path, ec)) return false;
    const auto size = std::filesystem::file_size(path, ec);
    if (ec || size > INT64_MAX) return false;
    Outgoing file;
    file.input.open(path, std::ios::binary);
    if (!file.input) return false;
    file.id = id ? id : NextFileId();
    file.name = name; file.path = path; file.total = size; file.updated = now;
    if (negotiated_resume_offset > 0 && negotiated_resume_offset < size &&
        expected_tail_sha256.size() == 64 &&
        detail::ComputeTailSha256(path, negotiated_resume_offset) == expected_tail_sha256) {
      file.negotiated_resume_offset = negotiated_resume_offset;
      file.expected_tail_sha256 = expected_tail_sha256;
      file.tail_sha256_verified = true;
    }
    if (options_.large_window) {
      file.window = (options_.enable_resume && file.tail_sha256_verified &&
                     file.negotiated_resume_offset > 0 && size > 2 * kFileChunkSize)
                        ? kFileChunkSize
                        : 4 * kFileChunkSize;
    }
    state_ = {file.id, size, 0, Status::Sending};
    outgoing_ = std::move(file);
    Notify(outgoing_->id, name, 0, true, "");
    return true;
  }

  // Bound each poll so mobile and UI callers can service other work.
  bool Pump(Clock::time_point now = Clock::now()) {
    std::vector<FileTransferAck> expired;
    std::map<uint32_t, PendingAck> retry;
    uint32_t id = 0;
    {
      std::lock_guard<std::mutex> lock(mutex_);
      if (closed_) return false;
      retry.swap(pending_acks_);
      for (auto it = cancelled_incoming_.begin(); it != cancelled_incoming_.end();) {
        if (now - it->second >= timeout_) it = cancelled_incoming_.erase(it);
        else ++it;
      }
      for (auto it = incoming_.begin(); it != incoming_.end();) {
        if (now - it->second.updated < timeout_) { ++it; continue; }
        expired.push_back({kFileAckMagic, it->first, it->second.received, it->second.total, 2});
        cancelled_incoming_[it->first] = now;  // Ignore late data still draining from KCP.
        NotifyReceive(it->first, it->second, ReceiveStatus::Failed, "data_timeout");
        Notify(it->first, it->second.name, -1, false, "");
        if (!SaveCheckpointLocked(it->second)) Remove(it->second);
        it = incoming_.erase(it);
      }
      if (outgoing_ && now - outgoing_->updated >= timeout_) {
        state_.failure = "ack_timeout";
        FinishSend(false);
      }
      if (outgoing_) id = outgoing_->id;
    }
    for (const auto& [_, pending] : retry)
      if (now < pending.deadline) SendAck(pending.ack, pending.deadline);
    for (const auto& ack : expired) SendAck(ack, now + timeout_);
    bool sent = false;
    for (int i = 0; id && i < 8; ++i) {
      std::vector<char> chunk;
      {
        std::lock_guard lock(mutex_);
        if (!outgoing_ || outgoing_->id != id) break;
        chunk.swap(outgoing_->deferred);
        if (chunk.empty()) chunk = ReadChunkLocked(*outgoing_);
      }
      if (chunk.empty()) break;
      const int result = send_(kFileStream, chunk.data(), chunk.size());
      if (result != 0) {
        std::lock_guard lock(mutex_);
        if (outgoing_ && outgoing_->id == id) {
          if (result == kRetryLater) outgoing_->deferred = std::move(chunk);
          else {
            state_.failure = "transport";
            FinishSend(false);
          }
        }
        break;
      }
      sent = true;
    }
    return sent;
  }

  void Ack(const char* data, size_t size, Clock::time_point now = Clock::now()) {
    FileTransferAck ack{};
    if (!DecodeFileTransferAck(data, size, &ack)) return;
    std::lock_guard<std::mutex> lock(mutex_);
    if (!outgoing_ || ack.file_id != outgoing_->id) return;
    auto& file = *outgoing_;
    if (ack.total_size != file.total) return;
    if (ack.flags == kFileResumeAck) {
      // Only skip ahead when tail_sha256 at this exact resume offset was verified
      // beforehand (e.g. via resume_query/resume_reply). Otherwise ignore the
      // in-band hint and retransmit from offset 0 so in-place edits past the
      // first 64 KiB can never silently corrupt the destination file.
      if (file.tail_sha256_verified &&
          file.negotiated_resume_offset > 0 &&
          ack.acked_offset == file.negotiated_resume_offset &&
          ack.acked_offset > file.acked &&
          ack.acked_offset < file.total) {
        file.input.clear();
        file.input.seekg(static_cast<std::streamoff>(ack.acked_offset), std::ios::beg);
        if (file.input) {
          file.sent = ack.acked_offset;
          file.acked = ack.acked_offset;
          file.deferred.clear();
          file.last = false;
          if (options_.large_window && file.window < 4 * kFileChunkSize) {
            file.window = 4 * kFileChunkSize;
          }
          file.updated = now;
          state_.acknowledged = file.acked;
          Report(file.id, file.name, file.acked, file.total, true, file.percent);
        }
      }
      return;
    }
    if (ack.acked_offset > file.sent) return;
    if (ack.flags == kFileLargeWindowAck) {
      if (options_.large_window) file.max_window = kLargeWindow;
      return;
    }
    if (ack.flags & ~3u) return;
    if (ack.flags & 2) {
      state_.failure = ack.flags == kFileIncomingLimitAck ? kIncomingLimitFailure : "peer_rejected";
      FinishSend(false);
      return;
    }
    if (ack.flags & 1) {
      if (file.last && ack.acked_offset == file.total) {
        state_.acknowledged = file.total;
        FinishSend(true);
      }
      return;
    }
    if (ack.acked_offset <= file.acked) return;
    if (options_.large_window) {
      // Aim for about two delivery round trips in flight. Adjust one chunk
      // at a time, but drain the window promptly during KCP loss recovery.
      const auto gap = std::chrono::duration_cast<std::chrono::milliseconds>(now - file.updated);
      if (!file.acked) {
        file.horizon = std::clamp(gap * 2, std::chrono::milliseconds(100),
                                  std::chrono::milliseconds(1000));
        if (file.window < 4 * kFileChunkSize) file.window = 4 * kFileChunkSize;
      }
      const auto drain = gap * static_cast<int64_t>(file.window / kFileChunkSize);
      if (gap >= file.horizon * 2) {
        file.window =
            (std::max<uint64_t>)(4 * kFileChunkSize, file.window / 2);
      } else if (drain < file.horizon) {
        file.window = (std::min<uint64_t>)(file.max_window, file.window + kFileChunkSize);
      } else if (drain > file.horizon * 2) {
        file.window = (std::max<uint64_t>)(2 * kFileChunkSize, file.window - kFileChunkSize);
      }
    }
    file.acked = ack.acked_offset; file.updated = now;
    state_.acknowledged = file.acked;
    Report(file.id, file.name, file.acked, file.total, true, file.percent);
  }

  bool Receive(const char* data, size_t size, Clock::time_point now = Clock::now()) {
    FileChunkView chunk;
    if (!DecodeFileChunk(data, size, &chunk)) return false;
    FileTransferAck ack;
    uint64_t resume_offer = 0;
    {
      std::lock_guard<std::mutex> lock(mutex_);
      if (closed_) return false;
      ack = ReceiveLocked(chunk, size, now, &resume_offer);
    }
    // Older senders ignore capability ACKs (flags >= 4) and still receive
    // ordinary progress. Older receivers never advertise, retaining legacy limits.
    if (options_.large_window && (chunk.header.flags & 1) &&
        ack.flags == 0 && ack.total_size > kLegacyWindow) {
      auto capacity = ack;
      capacity.flags = kFileLargeWindowAck;
      SendAck(capacity, now + timeout_);
    }
    if (resume_offer > 0 && ack.flags == 0 && resume_offer < ack.total_size) {
      FileTransferAck resume_ack{kFileAckMagic, ack.file_id, resume_offer, ack.total_size,
                                 kFileResumeAck};
      SendAck(resume_ack, now + timeout_);
    }
    SendAck(ack, now + timeout_);
    return (ack.flags & 2) == 0;
  }
  bool Sending() const { return Snapshot().status == Status::Sending; }
  bool HasPendingAck() const {
    std::lock_guard lock(mutex_);
    return !pending_acks_.empty();
  }
  SendState Snapshot() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return state_;
  }
  // Stop only the outgoing file. Keep the peer usable for subsequent sends.
  // The adapter calls this between pumps; late/reordered chunks are discarded
  // by the receiver's cancellation tombstone.
  bool CancelSend() {
    std::vector<char> packet;
    {
      std::lock_guard<std::mutex> lock(mutex_);
      if (!outgoing_) return false;
      packet = EncodeFileCancel(outgoing_->id, outgoing_->total);
      FinishSend(false, true);
    }
    if (send_) send_(kFileStream, packet.data(), packet.size());
    return true;
  }
  void CancelReceive(uint32_t id, Clock::time_point now = Clock::now()) {
    if (!id) return;
    std::optional<FileTransferAck> ack;
    {
      std::lock_guard<std::mutex> lock(mutex_);
      if (closed_) return;
      const auto it = incoming_.find(id);
      const uint64_t total = it != incoming_.end() ? it->second.total : 0;
      cancelled_incoming_[id] = now;
      const auto pending = destinations_.find(id);
      if (pending != destinations_.end()) {
        if (!pending->second.transfer.empty())
          Notify(id, pending->second.name, -1, false, "");
        if (it == incoming_.end() && receive_progress_) {
          ReceiveState st{id, {}, total, 0, ReceiveStatus::Cancelled};
          st.session_id = session_id_;
          receive_progress_(st);
        }
        destinations_.erase(pending);
      }
      if (it != incoming_.end()) {
        NotifyReceive(id, it->second, ReceiveStatus::Cancelled);
        Notify(it->first, it->second.name, -1, false, "");
        DeleteResumeCheckpoint(it->second.directory, it->second.name, it->second.total);
        Remove(it->second);
        incoming_.erase(it);
      }
      ClearFileConflictPolicyOverride(ConflictScopeLocked(), id);
      ack = FileTransferAck{kFileAckMagic, id, 0, total, 2};
    }
    if (ack) SendAck(*ack, now + timeout_);
  }
  // A cancelled connection cannot be restarted by a late data callback.
  // Unexpected disconnects preserve verified checkpoints for incomplete receives.
  void Cancel() {
    std::string scope;
    {
      std::lock_guard<std::mutex> lock(mutex_);
      closed_ = true;
      scope = ConflictScopeLocked();
      if (outgoing_) {
        state_.failure = "disconnected";
        FinishSend(false);
      }
      for (auto& [id, file] : incoming_) {
        NotifyReceive(id, file, ReceiveStatus::Failed, "disconnected");
        if (!SaveCheckpointLocked(file)) Remove(file);
      }
      incoming_.clear();
      Clear();
    }
    ClearScopeConflictPolicyOverrides(scope);
  }

 private:
  static uint64_t NextSessionId() noexcept {
    static std::atomic<uint64_t> next{1};
    uint64_t id = next.fetch_add(1, std::memory_order_relaxed);
    return id ? id : next.fetch_add(1, std::memory_order_relaxed);
  }
  std::string ConflictScopeLocked() const {
    return conflict_scope_.empty() ? SessionConflictScope(session_id_) : conflict_scope_;
  }
  struct Outgoing {
    uint32_t id = 0;
    std::string name;
    std::filesystem::path path;
    std::ifstream input;
    std::vector<char> deferred;
    uint64_t total = 0, sent = 0, acked = 0;
    uint64_t negotiated_resume_offset = 0;
    std::string expected_tail_sha256;
    bool tail_sha256_verified = false;
    std::chrono::milliseconds horizon{100};
    uint64_t window = kLegacyWindow, max_window = kLegacyWindow;
    bool last = false;
    int percent = -1;
    Clock::time_point updated;
  };
  std::vector<char> ReadChunkLocked(Outgoing& file) {
    const uint64_t in_flight = file.sent - file.acked;
    if (file.last || in_flight >= file.window) return {};
    std::array<char, kFileChunkSize> payload;
    const auto size = static_cast<uint32_t>((std::min<uint64_t>)(
        {payload.size(), file.total - file.sent, file.window - in_flight}));
    if (size && !file.input.read(payload.data(), size)) {
      state_.failure = "read";
      FinishSend(false);
      return {};
    }
    const bool first = file.sent == 0;
    const bool last = file.sent + size == file.total;
    auto chunk = EncodeFileChunk(file.id, file.sent, file.total, payload.data(), size,
                                 first ? &file.name : nullptr, first, last);
    if (chunk.empty()) {
      state_.failure = "encode";
      FinishSend(false);
      return {};
    }
    // Reserve before calling transport: an ACK can arrive before Send returns.
    file.sent += size;
    file.last = last;
    return chunk;
  }
  struct Incoming {
    std::string name, expected_name, transfer;
    std::filesystem::path path, partial, folder, directory;
    std::filesystem::path conflict_existing_path;
    // The stream may retain this storage until it closes, including after a move.
    std::unique_ptr<char[]> buffer;
    std::ofstream output;
    uint64_t write_offset = 0;
    uint64_t total = 0, received = 0;
    uint64_t resumed_candidate = 0;
    bool first = false, last = false;
    bool resumed = false, skipped = false;
    bool conflict_detected = false;
    bool conflict_reported = false;
    std::map<uint64_t, uint64_t> ranges;
    int percent = -1;
    Clock::time_point updated;
  };
  void NotifyReceive(uint32_t id, Incoming& file, ReceiveStatus status, const char* failure = "") {
    if (receive_progress_) {
      ReceiveState st;
      st.id = id;
      st.name = file.name;
      st.total = file.total;
      st.received = file.received;
      st.status = status;
      st.failure = failure;
      st.skipped = file.skipped;
      st.resumed = file.resumed;
      st.session_id = session_id_;
      if (status == ReceiveStatus::Completed && !file.path.empty()) {
        const auto path_u8 = file.path.u8string();
        st.final_path.assign(path_u8.begin(), path_u8.end());
      }
      if (file.conflict_detected && !file.conflict_reported &&
          (status == ReceiveStatus::Receiving || status == ReceiveStatus::Completed)) {
        st.conflict_detected = true;
        const auto dir_u8 = file.directory.u8string();
        st.target_directory.assign(dir_u8.begin(), dir_u8.end());
        const auto exist_u8 = file.conflict_existing_path.u8string();
        st.conflict_existing_path.assign(exist_u8.begin(), exist_u8.end());
        file.conflict_reported = true;
      }
      receive_progress_(st);
    }
  }
  bool SaveCheckpointLocked(Incoming& file) {
    if (!options_.enable_resume || options_.receive_subdirectory || !file.first ||
        file.received == 0 || file.received >= file.total || file.name.empty() ||
        file.directory.empty()) {
      return false;
    }
    if (file.output.is_open()) {
      file.output.flush();
      file.output.close();
    }
    std::error_code ec;
    if (!detail::IsSafeRegularFile(file.partial)) return false;
    std::filesystem::resize_file(file.partial, file.received, ec);
    if (ec) return false;
    const std::string tail_hash = detail::ComputeTailSha256(file.partial, file.received);
    if (tail_hash.size() != 64) return false;

    const auto resume_dir = file.directory / kResumeDirName;
    if (detail::IsNotFound(resume_dir)) {
      std::filesystem::create_directory(resume_dir, ec);
      if (ec) return false;
    }
    if (!detail::IsSafeExistingDir(resume_dir)) return false;

    const std::string stem = detail::CheckpointStem(file.name, file.total);
    const auto cp_partial = resume_dir / (stem + ".partial");
    const auto cp_meta = resume_dir / (stem + ".resume.json");
    if (!detail::IsNotSymlinkIfPresent(cp_partial) ||
        !detail::IsNotSymlinkIfPresent(cp_meta)) {
      return false;
    }
    if (!detail::IsNotFound(cp_partial) && !detail::IsSafeRegularFile(cp_partial)) {
      return false;
    }
    if (!detail::IsNotFound(cp_meta) && !detail::IsSafeRegularFile(cp_meta)) {
      return false;
    }

    const auto cp_meta_tmp =
        resume_dir / (stem + ".resume." + detail::RandomHexSuffix(this) + ".tmp");
    if (!detail::IsNotFound(cp_meta_tmp)) return false;

    if (detail::IsSafeRegularFile(cp_partial)) {
      std::filesystem::remove(cp_partial, ec);
      ec.clear();
    }
    if (!detail::IsSafeExistingDir(resume_dir) ||
        !detail::IsNotSymlinkIfPresent(cp_partial)) {
      return false;
    }
    std::filesystem::rename(file.partial, cp_partial, ec);
    if (ec) {
      // Cross-device rename fallback: copy then delete staging partial.
      ec.clear();
      if (!detail::IsNotSymlinkIfPresent(cp_partial)) return false;
      std::filesystem::copy_file(file.partial, cp_partial,
                                 std::filesystem::copy_options::overwrite_existing, ec);
      if (ec) return false;
      std::filesystem::remove(file.partial, ec);
    }

    const int64_t now_utc = static_cast<int64_t>(std::time(nullptr));
    const std::string meta =
        "{\"version\":1,\"file_name\":\"" + detail::JsonEscape(file.name) +
        "\",\"total_size\":" + std::to_string(file.total) +
        ",\"written_bytes\":" + std::to_string(file.received) +
        ",\"tail_sha256\":\"" + tail_hash +
        "\",\"mtime\":" + std::to_string(now_utc) + "}\n";
    if (!detail::IsSafeExistingDir(resume_dir) || !detail::IsNotFound(cp_meta_tmp)) {
      return false;
    }
    {
#if defined(_WIN32)
      std::FILE* out = _wfopen(cp_meta_tmp.c_str(), L"wbx");
#else
      std::FILE* out = std::fopen(cp_meta_tmp.c_str(), "wbx");
#endif
      if (!out) return false;
      const bool write_ok =
          std::fwrite(meta.data(), 1, meta.size(), out) == meta.size() &&
          std::fflush(out) == 0;
      const bool close_ok = std::fclose(out) == 0;
      if (!write_ok || !close_ok) {
        std::filesystem::remove(cp_meta_tmp, ec);
        return false;
      }
    }
    if (!detail::IsSafeExistingDir(resume_dir) ||
        !detail::IsNotSymlinkIfPresent(cp_meta) ||
        !detail::IsSafeRegularFile(cp_meta_tmp)) {
      std::filesystem::remove(cp_meta_tmp, ec);
      return false;
    }
    if (detail::IsSafeRegularFile(cp_meta)) {
      std::filesystem::remove(cp_meta, ec);
      ec.clear();
    }
    std::filesystem::rename(cp_meta_tmp, cp_meta, ec);
    if (ec) {
      std::filesystem::remove(cp_meta_tmp, ec);
      return false;
    }
    std::filesystem::remove(file.folder, ec);
    PruneCheckpointsLocked(resume_dir);
    return true;
  }
  static void PruneCheckpointsLocked(const std::filesystem::path& resume_dir) {
    if (!detail::IsSafeExistingDir(resume_dir)) return;
    std::error_code ec;
    struct Item {
      std::filesystem::path meta;
      std::filesystem::path partial;
      std::filesystem::file_time_type mtime{};
    };
    std::vector<Item> items;
    for (const auto& entry : std::filesystem::directory_iterator(resume_dir, ec)) {
      if (ec) break;
      std::error_code item_ec;
      const auto st = entry.symlink_status(item_ec);
      if (item_ec || std::filesystem::is_symlink(st) ||
          !std::filesystem::is_regular_file(st)) {
        continue;
      }
      const auto u8name = entry.path().filename().u8string();
      const std::string name(u8name.begin(), u8name.end());
      if (name.size() <= 12 || name.compare(name.size() - 12, 12, ".resume.json") != 0) continue;
      const std::string stem = name.substr(0, name.size() - 12);
      items.push_back({entry.path(), resume_dir / (stem + ".partial"),
                       std::filesystem::last_write_time(entry.path(), item_ec)});
    }
    if (items.size() <= kMaxResumeCheckpointsPerDir) return;
    std::sort(items.begin(), items.end(), [](const Item& a, const Item& b) {
      return a.mtime > b.mtime;
    });
    for (size_t i = kMaxResumeCheckpointsPerDir; i < items.size(); ++i) {
      if (detail::IsSafeRegularFile(items[i].meta)) std::filesystem::remove(items[i].meta, ec);
      if (detail::IsSafeRegularFile(items[i].partial)) std::filesystem::remove(items[i].partial, ec);
    }
  }
  static bool PrefixMatchesFile(const std::filesystem::path& path, const char* payload,
                                size_t len) {
    if (len == 0) return true;
    std::ifstream in(path, std::ios::binary);
    if (!in) return false;
    std::vector<char> existing(len);
    if (!in.read(existing.data(), static_cast<std::streamsize>(len))) return false;
    return std::memcmp(existing.data(), payload, len) == 0;
  }
  FileTransferAck ReceiveLocked(const FileChunkView& chunk, size_t size, Clock::time_point now,
                                uint64_t* resume_offer_out = nullptr) {
    const auto& h = chunk.header;
    auto it = incoming_.find(h.file_id);
    if (h.flags == kFileCancelFlag) {
      const FileTransferAck ack{kFileAckMagic, h.file_id, 0, h.total_size, 2};
      if (size != sizeof(FileChunkHeader) || h.offset || h.name_len ||
          h.chunk_size || h.total_size > INT64_MAX ||
          (it != incoming_.end() && h.total_size != it->second.total))
        return ack;
      cancelled_incoming_[h.file_id] = now;
      const auto pending = destinations_.find(h.file_id);
      if (pending != destinations_.end()) {
        if (!pending->second.transfer.empty()) Notify(h.file_id, pending->second.name, -1, false, "");
        if (it == incoming_.end() && receive_progress_) {
          ReceiveState st{h.file_id, {}, h.total_size, 0, ReceiveStatus::Cancelled};
          st.session_id = session_id_;
          receive_progress_(st);
        }
        destinations_.erase(pending);
      }
      if (it != incoming_.end()) {
        NotifyReceive(h.file_id, it->second, ReceiveStatus::Cancelled);
        Notify(it->first, it->second.name, -1, false, "");
        DeleteResumeCheckpoint(it->second.directory, it->second.name, it->second.total);
        Remove(it->second);
        incoming_.erase(it);
      }
      ClearFileConflictPolicyOverride(ConflictScopeLocked(), h.file_id);
      return ack;
    }
    // KCP receive callbacks can be reordered. Do not recreate a cancelled
    // staging file or a second notification when an in-flight chunk arrives.
    if (cancelled_incoming_.count(h.file_id))
      return {kFileAckMagic, h.file_id, 0, h.total_size, 2};
    auto reject = [&](const char* failure = "invalid_chunk", uint32_t flags = 2) {
      destinations_.erase(h.file_id);
      ClearFileConflictPolicyOverride(ConflictScopeLocked(), h.file_id);
      if (it != incoming_.end()) {
        NotifyReceive(h.file_id, it->second, ReceiveStatus::Failed, failure);
        Notify(it->first, it->second.name, -1, false, ""); Remove(it->second); incoming_.erase(it);
      } else {
        if (receive_progress_) {
          ReceiveState st{h.file_id, SafeName(chunk.file_name), h.total_size,
                          0, ReceiveStatus::Failed, failure};
          st.session_id = session_id_;
          receive_progress_(st);
        }
        Notify(h.file_id, SafeName(chunk.file_name), -1, false, "");
      }
      return FileTransferAck{kFileAckMagic, h.file_id, h.offset, h.total_size, flags};
    };
    const bool first = h.flags & 1, last = h.flags & 2;
    const uint64_t frontier = it != incoming_.end()
        ? (std::max)(it->second.received, it->second.resumed_candidate) : 0;
    if ((h.flags & ~3u) || h.total_size > kMaxReceiveFileSize || (first && h.offset != 0) ||
        chunk.payload_size > kFileChunkSize || size != sizeof(FileChunkHeader) + h.name_len + chunk.payload_size ||
        h.offset > h.total_size || chunk.payload_size > h.total_size - h.offset ||
        h.offset > frontier + kMaxReceiveReorderAhead ||
        h.offset + chunk.payload_size > frontier + kMaxReceiveReorderAhead ||
        (!first && h.name_len) || (!chunk.payload_size && !last) ||
        last != (h.offset + chunk.payload_size == h.total_size))
      return reject();
    if (it == incoming_.end()) {
      if (options_.max_incoming && incoming_.size() >= options_.max_incoming)
        return reject(kIncomingLimitFailure, kFileIncomingLimitAck);
      Incoming file;
      file.name = SafeName(chunk.file_name); file.total = h.total_size;
      file.directory = directory_.empty() ? std::filesystem::path(".") : directory_;
      if (const auto destination = destinations_.find(h.file_id); destination != destinations_.end()) {
        file.expected_name = std::move(destination->second.name);
        file.transfer = std::move(destination->second.transfer);
        if (!first && !file.transfer.empty()) file.name = SafeName(file.expected_name);
        file.directory = std::move(destination->second.directory);
        destinations_.erase(destination);
      }
      std::error_code ec;
      std::filesystem::create_directories(file.directory, ec);
      if (ec || (directory_.empty() && options_.receive_subdirectory)) return reject("destination");

      // Check for a verified local checkpoint before reserving disk space.
      std::optional<ResumeCheckpoint> checkpoint;
      if (first && options_.enable_resume && !options_.receive_subdirectory &&
          file.total > chunk.payload_size) {
        if (auto found = FindResumeCheckpoint(file.directory, file.name, file.total)) {
          if (found->written_bytes > chunk.payload_size &&
              PrefixMatchesFile(found->partial_path, chunk.payload, chunk.payload_size)) {
            checkpoint = std::move(found);
          } else {
            DeleteResumeCheckpoint(file.directory, file.name, file.total);
          }
        }
      }
      const uint64_t additional_bytes =
          checkpoint ? (file.total - checkpoint->written_bytes) : file.total;
      if (!HasSufficientDiskSpaceLocked(file.directory, additional_bytes))
        return reject(kInsufficientDiskSpaceFailure);
      // Reserve a unique staging directory even when two peers use the same ID.
      static std::atomic<uint64_t> serial{0};
      for (int attempt = 0; attempt < 100; ++attempt) {
        const auto token = std::to_string(h.file_id) + "-" +
            std::to_string(Clock::now().time_since_epoch().count()) + "-" + std::to_string(++serial);
        file.folder = file.directory / (options_.receive_subdirectory ? token : ".crossdesk-" + token);
        if (std::filesystem::create_directory(file.folder, ec)) break;
        if (ec || attempt == 99) return reject("staging_directory");
      }
      file.path = file.folder / NamePath(file.name);
      file.partial = file.folder / ".partial";
      constexpr size_t kWriteBuffer = 512 * 1024;
      if (incoming_.empty() && file.total >= kWriteBuffer) {
        file.buffer = std::make_unique<char[]>(kWriteBuffer);
        file.output.rdbuf()->pubsetbuf(file.buffer.get(), kWriteBuffer);
      }
      if (checkpoint &&
          detail::IsSafeExistingDir(file.directory / kResumeDirName) &&
          detail::IsSafeRegularFile(checkpoint->partial_path) &&
          detail::IsSafeRegularFile(checkpoint->meta_path)) {
        std::filesystem::rename(checkpoint->partial_path, file.partial, ec);
        if (ec) {
          ec.clear();
          std::filesystem::copy_file(checkpoint->partial_path, file.partial,
                                     std::filesystem::copy_options::overwrite_existing, ec);
          if (!ec && detail::IsSafeRegularFile(checkpoint->partial_path)) {
            std::filesystem::remove(checkpoint->partial_path, ec);
          }
        }
        if (detail::IsSafeRegularFile(checkpoint->meta_path)) {
          std::filesystem::remove(checkpoint->meta_path, ec);
        }
        const auto resume_dir = file.directory / kResumeDirName;
        if (detail::IsSafeExistingDir(resume_dir) &&
            std::filesystem::is_empty(resume_dir, ec) && !ec) {
          std::filesystem::remove(resume_dir, ec);
        }
        file.output.open(file.partial, std::ios::binary | std::ios::in | std::ios::out);
        if (file.output) {
          file.resumed_candidate = checkpoint->written_bytes;
          file.write_offset = UINT64_MAX;  // Force explicit seek on first write.
        } else {
          file.resumed_candidate = 0;
          file.output.open(file.partial, std::ios::binary | std::ios::trunc);
        }
      } else {
        file.output.open(file.partial, std::ios::binary | std::ios::trunc);
      }
      if (!file.output) { Remove(file); return reject("open"); }
      it = incoming_.emplace(h.file_id, std::move(file)).first;
    }
    auto& file = it->second;
    if (h.total_size != file.total || (first && file.first)) return reject();
    if (!first && file.resumed_candidate > 0) {
      if (h.offset < file.resumed_candidate) {
        // Sender chose full retransmission (e.g. unverified or mismatched tail_sha256).
        // Abandon the resume candidate so out-of-order chunks never promote stale data.
        file.resumed_candidate = 0;
      } else if (h.offset == file.resumed_candidate) {
        const uint64_t current_contiguous =
            !file.ranges.empty() && file.ranges.begin()->first == 0 ? file.ranges.begin()->second : 0;
        if (current_contiguous < file.resumed_candidate) {
          PromoteResumedPrefix(file, file.resumed_candidate);
          file.resumed = true;
        }
        file.resumed_candidate = 0;
      }
    }
    if (!AddRange(file, h.offset, h.offset + chunk.payload_size)) return reject();
    if (first) {
      if (!file.expected_name.empty() && file.expected_name != chunk.file_name) return reject();
      file.first = true; file.name = SafeName(chunk.file_name);
      file.path = file.folder / NamePath(file.name);
      if (!options_.receive_subdirectory && !file.name.empty() && !file.directory.empty() &&
          file.resumed_candidate == 0 && !file.resumed) {
        const auto candidate_existing = file.directory / NamePath(file.name);
        std::error_code exist_ec;
        if (std::filesystem::exists(candidate_existing, exist_ec) && !exist_ec) {
          file.conflict_detected = true;
          file.conflict_existing_path = candidate_existing;
        }
      }
      if (file.resumed_candidate > 0 && resume_offer_out) {
        *resume_offer_out = file.resumed_candidate;
      }
    }
    file.last |= last;
    // KCP's RTP and timer callbacks can race: ACK only contiguous coverage.
    file.received = !file.ranges.empty() && file.ranges.begin()->first == 0 ? file.ranges.begin()->second : 0;
    const bool complete = file.first && file.last && file.received == file.total;
    if (h.offset != file.write_offset) file.output.seekp(static_cast<std::streamoff>(h.offset));
    file.output.write(chunk.payload, chunk.payload_size);
    file.write_offset = h.offset + chunk.payload_size;
    if (complete) { file.output.flush(); file.output.close(); }
    if (file.output.fail()) return reject("write");
    if (complete && !Publish(h.file_id, file)) return reject("publish");
    file.updated = now;
    const FileTransferAck ack{kFileAckMagic, h.file_id, file.received, file.total, complete ? 1u : 0u};
    NotifyReceive(h.file_id, file, complete ? ReceiveStatus::Completed : ReceiveStatus::Receiving);
    if (complete) {
      const auto path = file.path.u8string();
      Notify(h.file_id, file.name, 1, false, std::string(path.begin(), path.end()));
      incoming_.erase(it);
    } else Report(h.file_id, file.name, file.received, file.total, false, file.percent);
    return ack;
  }
  static void PromoteResumedPrefix(Incoming& file, uint64_t prefix_end) {
    if (prefix_end == 0) return;
    // Merge [0, prefix_end) with any existing initial range(s).
    uint64_t merged_end = prefix_end;
    for (auto it = file.ranges.begin(); it != file.ranges.end();) {
      if (it->first <= merged_end) {
        if (it->second > merged_end) merged_end = it->second;
        it = file.ranges.erase(it);
      } else {
        break;
      }
    }
    file.ranges.emplace(0, merged_end);
  }
  ConflictPolicy ResolveConflictPolicyLocked(uint32_t file_id, const std::string& name,
                                             const std::filesystem::path& existing_path) {
    if (const auto per_file = TakeFileConflictPolicyOverride(ConflictScopeLocked(), file_id)) {
      return *per_file;
    }
    if (conflict_resolver_) return conflict_resolver_(file_id, name, existing_path);
    if (options_.conflict_policy) return *options_.conflict_policy;
    return GetDefaultConflictPolicy();
  }
  static bool AtomicOverwriteFile(const std::filesystem::path& source,
                                  const std::filesystem::path& target) {
    std::error_code ec;
#if defined(_WIN32)
    if (MoveFileExW(source.c_str(), target.c_str(),
                    MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH) != 0) {
      return true;
    }
    // Cross-volume fallback: stage into a sibling temp file, then replace.
    const auto sibling_tmp = target.parent_path() /
        (".crossdesk-overwrite-" + detail::RandomHexSuffix(&target) + ".tmp");
    if (!detail::IsNotFound(sibling_tmp)) return false;
    std::filesystem::copy_file(source, sibling_tmp,
                               std::filesystem::copy_options::overwrite_existing, ec);
    if (ec) { std::filesystem::remove(sibling_tmp, ec); return false; }
    const bool moved = MoveFileExW(sibling_tmp.c_str(), target.c_str(),
                                   MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH) != 0;
    if (!moved) std::filesystem::remove(sibling_tmp, ec);
    return moved;
#else
    std::filesystem::rename(source, target, ec);
    if (!ec) return true;
    // Cross-device fallback: copy to sibling temp then atomic rename.
    ec.clear();
    const auto sibling_tmp = target.parent_path() /
        (".crossdesk-overwrite-" + detail::RandomHexSuffix(&target) + ".tmp");
    if (!detail::IsNotFound(sibling_tmp)) return false;
    std::filesystem::copy_file(source, sibling_tmp,
                               std::filesystem::copy_options::overwrite_existing, ec);
    if (ec) { std::filesystem::remove(sibling_tmp, ec); return false; }
    std::filesystem::rename(sibling_tmp, target, ec);
    if (ec) { std::filesystem::remove(sibling_tmp, ec); return false; }
    return true;
#endif
  }
  bool Publish(uint32_t file_id, Incoming& file) {
    std::error_code ec;
    const std::string scope = ConflictScopeLocked();
    if (options_.receive_subdirectory) {
      ClearFileConflictPolicyOverride(scope, file_id);
      std::filesystem::rename(file.partial, file.path, ec);
      return !ec;
    }
    const auto original = NamePath(file.name);
    const auto target = file.directory / original;
    const bool target_exists = std::filesystem::exists(target, ec) && !ec;
    const ConflictPolicy policy = target_exists
        ? ResolveConflictPolicyLocked(file_id, file.name, target)
        : (ClearFileConflictPolicyOverride(scope, file_id), ConflictPolicy::KeepBoth);

    if (target_exists && policy == ConflictPolicy::Skip) {
      file.path = target;
      file.skipped = true;
      Remove(file);
      return true;
    }
    if (target_exists && policy == ConflictPolicy::Overwrite) {
      if (!AtomicOverwriteFile(file.partial, target)) return false;
      file.path = target;
      Remove(file);
      return true;
    }

    // KeepBoth (default): preserve the desktop's flat destination and timestamp suffix on conflict.
    // Hard-link publication is atomic and never overwrites another peer's file.
    const auto stamp = std::to_string(std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::system_clock::now().time_since_epoch()).count());
    for (unsigned attempt = 0; attempt < 1000; ++attempt) {
      auto name = original;
      if (attempt) {
        name = original.stem(); name += "_" + stamp;
        if (attempt > 1) name += "_" + std::to_string(attempt);
        name += original.extension();
      }
      file.path = file.directory / name;
      ec.clear();
      std::filesystem::create_hard_link(file.partial, file.path, ec);
      if (!ec) { Remove(file); return true; }
      if (ec == std::errc::file_exists) continue;
      // Some public folder providers disallow links. Exclusively create the
      // destination so a failed copy can remove only the file we just created.
#if defined(_WIN32)
      std::FILE* output = _wfopen(file.path.c_str(), L"wbx");
#else
      std::FILE* output = std::fopen(file.path.c_str(), "wbx");
#endif
      if (!output) {
        if (errno == EEXIST) continue;
        return false;
      }
      std::ifstream input(file.partial, std::ios::binary);
      bool ok = input.is_open();
      std::array<char, kFileChunkSize> buffer{};
      while (ok && input) {
        input.read(buffer.data(), buffer.size());
        const auto count = static_cast<size_t>(input.gcount());
        if (count && std::fwrite(buffer.data(), 1, count, output) != count) ok = false;
      }
      ok = ok && input.eof() && !input.bad();
      input.close();
      if (std::fclose(output) != 0) ok = false;
      if (!ok) { std::filesystem::remove(file.path, ec); return false; }
      Remove(file); return true;
    }
    return false;
  }
  static bool AddRange(Incoming& file, uint64_t start, uint64_t end) {
    if (start == end) return true;
    auto next = file.ranges.lower_bound(start);
    if (next != file.ranges.end() && next->first < end) return false;
    if (next != file.ranges.begin()) {
      auto previous = std::prev(next);
      if (previous->second > start) return false;
      if (previous->second == start) { start = previous->first; file.ranges.erase(previous); }
    }
    if (next != file.ranges.end() && next->first == end) { end = next->second; file.ranges.erase(next); }
    file.ranges.emplace(start, end);
    return file.ranges.size() <= 1024;
  }
  static std::filesystem::path NamePath(const std::string& name) {
#if defined(__cpp_char8_t)
    return std::filesystem::path(std::u8string(name.begin(), name.end()));
#else
    return std::filesystem::u8path(name);
#endif
  }
  static bool ValidUtf8(const std::string& text) {
    for (std::size_t i = 0; i < text.size();) {
      const auto first = static_cast<unsigned char>(text[i]);
      if (first < 0x80) {
        ++i;
        continue;
      }
      std::size_t extra = 0;
      uint32_t code = 0;
      if (first >= 0xc2 && first <= 0xdf) {
        extra = 1;
        code = first & 0x1f;
      } else if (first >= 0xe0 && first <= 0xef) {
        extra = 2;
        code = first & 0x0f;
      } else if (first >= 0xf0 && first <= 0xf4) {
        extra = 3;
        code = first & 0x07;
      } else {
        return false;
      }
      if (i + extra >= text.size()) return false;
      for (std::size_t j = 1; j <= extra; ++j) {
        const auto next = static_cast<unsigned char>(text[i + j]);
        if ((next & 0xc0) != 0x80) return false;
        code = (code << 6) | (next & 0x3f);
      }
      const uint32_t minimum =
          extra == 1 ? 0x80u : extra == 2 ? 0x800u : 0x10000u;
      if (code < minimum || code > 0x10ffff ||
          (code >= 0xd800 && code <= 0xdfff))
        return false;
      i += extra + 1;
    }
    return true;
  }
  static std::string SafeName(std::string name) {
    const auto slash = name.find_last_of("/\\");
    if (slash != std::string::npos) name.erase(0, slash + 1);
    // Windows turns these names into DOS devices even when they are opened
    // through a directory path. Never hand one to std::filesystem.
    if (IsDosDeviceName(name)) return "received_file";
    for (auto& ch : name)
      if (static_cast<unsigned char>(ch) < 32 || std::string(":*?\"<>|").find(ch) != std::string::npos) ch = '_';
    while (!name.empty() && (name.back() == '.' || name.back() == ' ')) name.pop_back();
    // Peer names are arbitrary bytes, but std::filesystem path conversion
    // rejects invalid UTF-8 on Windows. Use the existing safe placeholder
    // instead of letting the exception escape the data callback.
    if (name.empty() || name == ".partial" || name.size() > 240 ||
        !ValidUtf8(name))
      return "received_file";
    return name;
  }
  bool HasSufficientDiskSpaceLocked(const std::filesystem::path& directory,
                                    uint64_t incoming_size) const {
    if (!options_.min_free_disk_bytes && !options_.min_free_disk_percent) return true;
    std::optional<std::filesystem::space_info> space;
    if (disk_space_provider_) {
      space = disk_space_provider_(directory);
    } else {
      std::error_code ec;
      const auto queried = std::filesystem::space(directory, ec);
      if (!ec && queried.available != static_cast<std::uintmax_t>(-1)) space = queried;
    }
    if (!space) return true;
    uint64_t reserve = options_.min_free_disk_bytes;
    if (options_.min_free_disk_percent > 0 &&
        space->capacity != static_cast<std::uintmax_t>(-1) && space->capacity > 0) {
      const uint64_t pct = (static_cast<uint64_t>(space->capacity) / 100ULL) *
                           static_cast<uint64_t>(options_.min_free_disk_percent);
      reserve = reserve ? (std::min)(reserve, pct) : pct;
    }
    uint64_t inflight_remaining = 0;
    for (const auto& [_, active] : incoming_) {
      if (active.total > active.received) {
        const uint64_t rem = active.total - active.received;
        inflight_remaining = inflight_remaining > UINT64_MAX - rem ? UINT64_MAX : inflight_remaining + rem;
      }
    }
    const uint64_t available = static_cast<uint64_t>(space->available);
    if (available < reserve) return false;
    const uint64_t usable = available - reserve;
    if (incoming_size > usable) return false;
    if (inflight_remaining > usable - incoming_size) return false;
    return true;
  }
  static void Remove(Incoming& file) {
    if (file.output.is_open()) file.output.close();
    std::error_code ec;
    std::filesystem::remove(file.partial, ec);
    std::filesystem::remove(file.folder, ec);
  }
  struct PendingAck {
    FileTransferAck ack;
    Clock::time_point deadline;
  };
  void SendAck(const FileTransferAck& ack, Clock::time_point deadline) {
    if (!send_) return;
    const auto packet = EncodeFileTransferAck(ack);
    const int result = send_(kFileFeedbackStream, packet.data(), packet.size());
    if (ack.flags == kFileLargeWindowAck || ack.flags == kFileResumeAck) return;
    // ACKs are cumulative. A terminal ACK must survive removal of the file
    // and a concurrent retry of an older progress ACK.
    std::lock_guard lock(mutex_);
    if (closed_) return;
    auto it = pending_acks_.find(ack.file_id);
    if (it != pending_acks_.end() &&
        (it->second.ack.flags > ack.flags ||
         (it->second.ack.flags == ack.flags && it->second.ack.acked_offset > ack.acked_offset))) return;
    if (result == kRetryLater) {
      if (it != pending_acks_.end() || pending_acks_.size() < 8192)
        pending_acks_.insert_or_assign(ack.file_id, PendingAck{ack, deadline});
    } else if (it != pending_acks_.end()) pending_acks_.erase(it);
  }
  void Notify(uint32_t id, const std::string& name, double value, bool sending,
              const std::string& path) {
    if (progress_) progress_(id, name, value, sending, path);
  }
  void Report(uint32_t id, const std::string& name, uint64_t offset, uint64_t total,
              bool sending, int& previous) {
    const double progress = total ? static_cast<double>(offset) / total : 0;
    const int percent = static_cast<int>(progress * 100);
    if (percent != previous) { previous = percent; Notify(id, name, (std::min)(progress, .99), sending, ""); }
  }
  void RemoveSource() {
    outgoing_->input.close();
    if (options_.remove_source) {
      std::error_code ec;
      std::filesystem::remove(outgoing_->path, ec);
    }
    outgoing_.reset();
  }
  void FinishSend(bool success, bool cancelled = false) {
    state_.status = success ? Status::Completed
        : cancelled ? Status::Cancelled : Status::Failed;
    Notify(outgoing_->id, outgoing_->name, success ? 1 : -1, true, "");
    RemoveSource();
  }
  void Clear() {
    if (outgoing_) RemoveSource();
    for (auto& entry : incoming_) Remove(entry.second);
    incoming_.clear();
    cancelled_incoming_.clear();
    destinations_.clear();
    pending_acks_.clear();
  }
  mutable std::mutex mutex_;
  Send send_;
  ProgressWithId progress_;
  ReceiveProgress receive_progress_;
  Options options_;
  const std::chrono::seconds timeout_ = options_.large_window ? kDesktopTimeout : std::chrono::seconds(30);
  bool closed_ = false;
  SendState state_;
  std::filesystem::path directory_;
  std::optional<Outgoing> outgoing_;
  std::map<uint32_t, Incoming> incoming_;
  struct Reservation { std::filesystem::path directory; std::string name, transfer; };
  std::map<uint32_t, Reservation> destinations_;
  std::map<uint32_t, PendingAck> pending_acks_;
  std::map<uint32_t, Clock::time_point> cancelled_incoming_;
  const uint64_t session_id_ = NextSessionId();
  std::string conflict_scope_;
  DiskSpaceProvider disk_space_provider_;
  ConflictResolver conflict_resolver_;
};

}  // namespace crossdesk::file_transfer

#endif
