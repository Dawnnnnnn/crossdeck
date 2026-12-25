/*
 * @Author: DI JUNKUN
 * @Date: 2026-12-25
 * Copyright (c) 2026 by DI JUNKUN, All Rights Reserved.
 */

#ifndef CROSSDESK_UPDATER_UPDATE_DELTA_H_
#define CROSSDESK_UPDATER_UPDATE_DELTA_H_

#include <algorithm>
#include <array>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <limits>
#include <string>
#include <string_view>
#include <system_error>
#include <unordered_map>
#include <vector>

namespace crossdesk::updater::delta {

namespace fs = std::filesystem;

inline constexpr std::array<uint8_t, 8> kDeltaMagic = {
    'C', 'D', 'D', 'L', 'T', '0', '0', '1'};
inline constexpr uint32_t kDeltaFormatVersion = 1;
inline constexpr size_t kDeltaHeaderBytes = 96;
inline constexpr uint8_t kOpEnd = 0x00;
inline constexpr uint8_t kOpCopy = 0x01;
inline constexpr uint8_t kOpInsert = 0x02;
inline constexpr uint64_t kMaxDeltaTargetSize = 2ULL * 1024 * 1024 * 1024;
inline constexpr uint64_t kMaxDeltaPatchSize = 2ULL * 1024 * 1024 * 1024;
inline constexpr uint32_t kMaxOpChunkSize = 64u * 1024u * 1024u;

enum class DeltaError {
  Ok = 0,
  InvalidArgs,
  IoError,
  InvalidMagic,
  UnsupportedVersion,
  PatchSizeMismatch,
  PatchHashMismatch,
  BaseSizeMismatch,
  BaseHashMismatch,
  CorruptInstruction,
  TargetSizeMismatch,
  TargetHashMismatch,
};

struct DeltaHeader {
  uint32_t version = kDeltaFormatVersion;
  uint32_t flags = 0;
  uint64_t base_size = 0;
  uint64_t target_size = 0;
  std::array<uint8_t, 32> base_sha256{};
  std::array<uint8_t, 32> target_sha256{};
};

struct DeltaSpec {
  std::string base_sha256;
  std::string patch_sha256;
  std::string target_sha256;
  uint64_t patch_size = 0;
  uint64_t target_size = 0;
};

struct DeltaResult {
  bool ok = false;
  DeltaError error = DeltaError::Ok;
  std::string message;
  uint64_t bytes_copied = 0;
  uint64_t bytes_inserted = 0;
  uint64_t patch_bytes = 0;
};

namespace detail {

// Zero-dependency FIPS 180-4 SHA-256 streaming implementation.
class Sha256 {
 public:
  Sha256() { Reset(); }

  void Reset() noexcept {
    h_[0] = 0x6a09e667u;
    h_[1] = 0xbb67ae85u;
    h_[2] = 0x3c6ef372u;
    h_[3] = 0xa54ff53au;
    h_[4] = 0x510e527fu;
    h_[5] = 0x9b05688cu;
    h_[6] = 0x1f83d9abu;
    h_[7] = 0x5be0cd19u;
    total_bytes_ = 0;
    buf_len_ = 0;
  }

  void Update(const void* data, size_t len) noexcept {
    const auto* p = static_cast<const uint8_t*>(data);
    total_bytes_ += len;
    if (buf_len_ > 0) {
      const size_t take = std::min(len, 64 - buf_len_);
      std::memcpy(buf_ + buf_len_, p, take);
      buf_len_ += take;
      p += take;
      len -= take;
      if (buf_len_ == 64) {
        Transform(buf_);
        buf_len_ = 0;
      }
    }
    while (len >= 64) {
      Transform(p);
      p += 64;
      len -= 64;
    }
    if (len > 0) {
      std::memcpy(buf_, p, len);
      buf_len_ = len;
    }
  }

  std::array<uint8_t, 32> Final() noexcept {
    const uint64_t total_bits = total_bytes_ * 8u;
    buf_[buf_len_++] = 0x80u;
    if (buf_len_ > 56) {
      std::memset(buf_ + buf_len_, 0, 64 - buf_len_);
      Transform(buf_);
      buf_len_ = 0;
    }
    std::memset(buf_ + buf_len_, 0, 56 - buf_len_);
    for (int i = 0; i < 8; ++i) {
      buf_[56 + i] = static_cast<uint8_t>(total_bits >> ((7 - i) * 8));
    }
    Transform(buf_);

    std::array<uint8_t, 32> digest{};
    for (size_t i = 0; i < 8; ++i) {
      digest[i * 4 + 0] = static_cast<uint8_t>(h_[i] >> 24);
      digest[i * 4 + 1] = static_cast<uint8_t>(h_[i] >> 16);
      digest[i * 4 + 2] = static_cast<uint8_t>(h_[i] >> 8);
      digest[i * 4 + 3] = static_cast<uint8_t>(h_[i]);
    }
    return digest;
  }

 private:
  static constexpr uint32_t Rotr(uint32_t x, uint32_t n) noexcept {
    return (x >> n) | (x << (32u - n));
  }

  void Transform(const uint8_t block[64]) noexcept {
    static constexpr uint32_t kK[64] = {
        0x428a2f98u, 0x71374491u, 0xb5c0fbcfu, 0xe9b5dba5u, 0x3956c25bu,
        0x59f111f1u, 0x923f82a4u, 0xab1c5ed5u, 0xd807aa98u, 0x12835b01u,
        0x243185beu, 0x550c7dc3u, 0x72be5d74u, 0x80deb1feu, 0x9bdc06a7u,
        0xc19bf174u, 0xe49b69c1u, 0xefbe4786u, 0x0fc19dc6u, 0x240ca1ccu,
        0x2de92c6fu, 0x4a7484aau, 0x5cb0a9dcu, 0x76f988dau, 0x983e5152u,
        0xa831c66du, 0xb00327c8u, 0xbf597fc7u, 0xc6e00bf3u, 0xd5a79147u,
        0x06ca6351u, 0x14292967u, 0x27b70a85u, 0x2e1b2138u, 0x4d2c6dfcu,
        0x53380d13u, 0x650a7354u, 0x766a0abbu, 0x81c2c92eu, 0x92722c85u,
        0xa2bfe8a1u, 0xa81a664bu, 0xc24b8b70u, 0xc76c51a3u, 0xd192e819u,
        0xd6990624u, 0xf40e3585u, 0x106aa070u, 0x19a4c116u, 0x1e376c08u,
        0x2748774cu, 0x34b0bcb5u, 0x391c0cb3u, 0x4ed8aa4au, 0x5b9cca4fu,
        0x682e6ff3u, 0x748f82eeu, 0x78a5636fu, 0x84c87814u, 0x8cc70208u,
        0x90befffau, 0xa4506cebu, 0xbef9a3f7u, 0xc67178f2u};
    uint32_t w[64];
    for (int i = 0; i < 16; ++i) {
      w[i] = (uint32_t(block[i * 4 + 0]) << 24) |
             (uint32_t(block[i * 4 + 1]) << 16) |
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
  uint64_t total_bytes_ = 0;
  uint8_t buf_[64]{};
  size_t buf_len_ = 0;
};

inline std::string ToHex(const std::array<uint8_t, 32>& digest) {
  static constexpr char kHex[] = "0123456789abcdef";
  std::string out(64, '0');
  for (size_t i = 0; i < 32; ++i) {
    out[i * 2] = kHex[digest[i] >> 4];
    out[i * 2 + 1] = kHex[digest[i] & 0xfu];
  }
  return out;
}

inline bool FromHex(std::string_view hex, std::array<uint8_t, 32>& out) noexcept {
  if (hex.size() != 64) return false;
  auto digit = [](char c) -> int {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    return -1;
  };
  for (size_t i = 0; i < 32; ++i) {
    const int hi = digit(hex[i * 2]);
    const int lo = digit(hex[i * 2 + 1]);
    if (hi < 0 || lo < 0) return false;
    out[i] = static_cast<uint8_t>((hi << 4) | lo);
  }
  return true;
}

inline void WriteLe32(uint8_t* p, uint32_t v) noexcept {
  p[0] = static_cast<uint8_t>(v & 0xffu);
  p[1] = static_cast<uint8_t>((v >> 8) & 0xffu);
  p[2] = static_cast<uint8_t>((v >> 16) & 0xffu);
  p[3] = static_cast<uint8_t>((v >> 24) & 0xffu);
}

inline void WriteLe64(uint8_t* p, uint64_t v) noexcept {
  for (int i = 0; i < 8; ++i) p[i] = static_cast<uint8_t>((v >> (i * 8)) & 0xffu);
}

inline uint32_t ReadLe32(const uint8_t* p) noexcept {
  return uint32_t(p[0]) | (uint32_t(p[1]) << 8) |
         (uint32_t(p[2]) << 16) | (uint32_t(p[3]) << 24);
}

inline uint64_t ReadLe64(const uint8_t* p) noexcept {
  uint64_t v = 0;
  for (int i = 0; i < 8; ++i) v |= (uint64_t(p[i]) << (i * 8));
  return v;
}

inline uint64_t HashBlock(const uint8_t* data, size_t len) noexcept {
  uint64_t h = 14695981039346656037ULL;
  for (size_t i = 0; i < len; ++i) {
    h ^= data[i];
    h *= 1099511628211ULL;
  }
  return h;
}

}  // namespace detail

inline bool Sha256File(const fs::path& path,
                       std::array<uint8_t, 32>& digest_out,
                       uint64_t* size_out = nullptr) {
  std::ifstream input(path, std::ios::binary);
  if (!input) return false;
  detail::Sha256 hasher;
  std::array<char, 65536> buf{};
  uint64_t total = 0;
  while (input.read(buf.data(), static_cast<std::streamsize>(buf.size())) ||
         input.gcount() > 0) {
    const auto n = static_cast<size_t>(input.gcount());
    hasher.Update(buf.data(), n);
    total += n;
  }
  if (!input.eof() && input.fail()) return false;
  digest_out = hasher.Final();
  if (size_out) *size_out = total;
  return true;
}

inline bool Sha256FileHex(const fs::path& path, std::string& hex_out,
                          uint64_t* size_out = nullptr) {
  std::array<uint8_t, 32> digest{};
  if (!Sha256File(path, digest, size_out)) return false;
  hex_out = detail::ToHex(digest);
  return true;
}

inline bool ReadDeltaHeader(const fs::path& patch_path, DeltaHeader& header_out) {
  std::ifstream in(patch_path, std::ios::binary);
  if (!in) return false;
  uint8_t raw[kDeltaHeaderBytes]{};
  if (!in.read(reinterpret_cast<char*>(raw), kDeltaHeaderBytes)) return false;
  if (std::memcmp(raw, kDeltaMagic.data(), kDeltaMagic.size()) != 0) return false;
  header_out.version = detail::ReadLe32(raw + 8);
  header_out.flags = detail::ReadLe32(raw + 12);
  header_out.base_size = detail::ReadLe64(raw + 16);
  header_out.target_size = detail::ReadLe64(raw + 24);
  std::memcpy(header_out.base_sha256.data(), raw + 32, 32);
  std::memcpy(header_out.target_sha256.data(), raw + 64, 32);
  return true;
}

// Creates a compact streaming COPY/INSERT binary patch transforming base_path -> target_path.
inline DeltaResult CreateDeltaPatch(const fs::path& base_path,
                                    const fs::path& target_path,
                                    const fs::path& patch_path,
                                    size_t block_size = 32) {
  DeltaResult res;
  if (base_path.empty() || target_path.empty() || patch_path.empty() ||
      block_size < 8 || block_size > 4096) {
    res.error = DeltaError::InvalidArgs;
    res.message = "Invalid delta creation arguments";
    return res;
  }

  auto read_all = [](const fs::path& p, std::vector<uint8_t>& out) -> bool {
    std::error_code ec;
    const auto sz = fs::file_size(p, ec);
    if (ec || sz > kMaxDeltaTargetSize) return false;
    std::ifstream in(p, std::ios::binary);
    if (!in) return false;
    out.resize(static_cast<size_t>(sz));
    if (sz > 0 && !in.read(reinterpret_cast<char*>(out.data()),
                           static_cast<std::streamsize>(sz))) {
      return false;
    }
    return true;
  };

  std::vector<uint8_t> base, target;
  if (!read_all(base_path, base) || !read_all(target_path, target)) {
    res.error = DeltaError::IoError;
    res.message = "Failed to read base or target file";
    return res;
  }

  detail::Sha256 base_hasher, target_hasher;
  if (!base.empty()) base_hasher.Update(base.data(), base.size());
  if (!target.empty()) target_hasher.Update(target.data(), target.size());
  const auto base_digest = base_hasher.Final();
  const auto target_digest = target_hasher.Final();

  // Build hash index of non-overlapping anchor blocks from base.
  std::unordered_map<uint64_t, uint64_t> index;
  if (base.size() >= block_size) {
    const size_t step = block_size;
    index.reserve(base.size() / step + 1);
    for (size_t off = 0; off + block_size <= base.size(); off += step) {
      const uint64_t h = detail::HashBlock(base.data() + off, block_size);
      index.try_emplace(h, static_cast<uint64_t>(off));
    }
  }

  std::ofstream out(patch_path, std::ios::binary | std::ios::trunc);
  if (!out) {
    res.error = DeltaError::IoError;
    res.message = "Failed to open patch file for writing";
    return res;
  }

  uint8_t header[kDeltaHeaderBytes]{};
  std::memcpy(header, kDeltaMagic.data(), kDeltaMagic.size());
  detail::WriteLe32(header + 8, kDeltaFormatVersion);
  detail::WriteLe32(header + 12, 0u);
  detail::WriteLe64(header + 16, static_cast<uint64_t>(base.size()));
  detail::WriteLe64(header + 24, static_cast<uint64_t>(target.size()));
  std::memcpy(header + 32, base_digest.data(), 32);
  std::memcpy(header + 64, target_digest.data(), 32);
  out.write(reinterpret_cast<const char*>(header), kDeltaHeaderBytes);
  res.patch_bytes += kDeltaHeaderBytes;

  auto flush_insert = [&](size_t start, size_t end) {
    while (start < end) {
      const uint32_t len = static_cast<uint32_t>(
          std::min<size_t>(end - start, kMaxOpChunkSize));
      uint8_t hdr[5];
      hdr[0] = kOpInsert;
      detail::WriteLe32(hdr + 1, len);
      out.write(reinterpret_cast<const char*>(hdr), sizeof(hdr));
      out.write(reinterpret_cast<const char*>(target.data() + start), len);
      res.patch_bytes += sizeof(hdr) + len;
      res.bytes_inserted += len;
      start += len;
    }
  };

  auto emit_copy = [&](uint64_t base_off, size_t len_total) {
    while (len_total > 0) {
      const uint32_t len = static_cast<uint32_t>(
          std::min<size_t>(len_total, kMaxOpChunkSize));
      uint8_t hdr[13];
      hdr[0] = kOpCopy;
      detail::WriteLe64(hdr + 1, base_off);
      detail::WriteLe32(hdr + 9, len);
      out.write(reinterpret_cast<const char*>(hdr), sizeof(hdr));
      res.patch_bytes += sizeof(hdr);
      res.bytes_copied += len;
      base_off += len;
      len_total -= len;
    }
  };

  size_t pos = 0;
  size_t pending_insert_start = 0;
  while (pos < target.size()) {
    bool matched = false;
    if (!index.empty() && pos + block_size <= target.size()) {
      const uint64_t h = detail::HashBlock(target.data() + pos, block_size);
      if (const auto it = index.find(h); it != index.end()) {
        size_t base_pos = static_cast<size_t>(it->second);
        if (std::memcmp(base.data() + base_pos, target.data() + pos, block_size) == 0) {
          // Extend match backward into pending insert bytes if possible.
          size_t back = 0;
          while (pos - back > pending_insert_start && base_pos - back > 0 &&
                 base[base_pos - back - 1] == target[pos - back - 1]) {
            ++back;
          }
          const size_t match_target_start = pos - back;
          const size_t match_base_start = base_pos - back;
          if (match_target_start > pending_insert_start) {
            flush_insert(pending_insert_start, match_target_start);
          }
          // Extend match forward greedily.
          size_t match_len = back + block_size;
          while (match_target_start + match_len < target.size() &&
                 match_base_start + match_len < base.size() &&
                 base[match_base_start + match_len] == target[match_target_start + match_len]) {
            ++match_len;
          }
          emit_copy(static_cast<uint64_t>(match_base_start), match_len);
          pos = match_target_start + match_len;
          pending_insert_start = pos;
          matched = true;
        }
      }
    }
    if (!matched) ++pos;
  }
  if (pending_insert_start < target.size()) {
    flush_insert(pending_insert_start, target.size());
  }

  const uint8_t end_op = kOpEnd;
  out.write(reinterpret_cast<const char*>(&end_op), 1);
  res.patch_bytes += 1;
  out.flush();
  out.close();
  if (!out) {
    std::error_code rm_ec;
    fs::remove(patch_path, rm_ec);
    res.error = DeltaError::IoError;
    res.message = "Failed to flush delta patch";
    return res;
  }
  res.ok = true;
  return res;
}

// Streaming, bounds-checked binary patch application with full SHA-256 verification
// of patch, base, and reconstructed target. Atomic replacement on success; cleans up
// temporary output on any failure.
inline DeltaResult ApplyDeltaPatch(const fs::path& base_path,
                                   const fs::path& patch_path,
                                   const fs::path& output_path,
                                   const DeltaSpec& spec) {
  DeltaResult res;
  if (base_path.empty() || patch_path.empty() || output_path.empty()) {
    res.error = DeltaError::InvalidArgs;
    res.message = "Delta apply paths must be non-empty";
    return res;
  }

  std::array<uint8_t, 32> expected_base_sha{};
  std::array<uint8_t, 32> expected_patch_sha{};
  std::array<uint8_t, 32> expected_target_sha{};
  if (!detail::FromHex(spec.base_sha256, expected_base_sha) ||
      !detail::FromHex(spec.patch_sha256, expected_patch_sha) ||
      !detail::FromHex(spec.target_sha256, expected_target_sha)) {
    res.error = DeltaError::InvalidArgs;
    res.message = "Invalid expected SHA-256 hex digest";
    return res;
  }

  // 1. Verify patch file size and SHA-256.
  std::array<uint8_t, 32> actual_patch_sha{};
  uint64_t actual_patch_size = 0;
  if (!Sha256File(patch_path, actual_patch_sha, &actual_patch_size)) {
    res.error = DeltaError::IoError;
    res.message = "Cannot read delta patch file";
    return res;
  }
  if (actual_patch_size < kDeltaHeaderBytes || actual_patch_size > kMaxDeltaPatchSize ||
      (spec.patch_size != 0 && actual_patch_size != spec.patch_size)) {
    res.error = DeltaError::PatchSizeMismatch;
    res.message = "Delta patch size mismatch";
    return res;
  }
  if (actual_patch_sha != expected_patch_sha) {
    res.error = DeltaError::PatchHashMismatch;
    res.message = "Delta patch SHA-256 mismatch";
    return res;
  }
  res.patch_bytes = actual_patch_size;

  // 2. Verify base file size and SHA-256.
  std::array<uint8_t, 32> actual_base_sha{};
  uint64_t actual_base_size = 0;
  if (!Sha256File(base_path, actual_base_sha, &actual_base_size)) {
    res.error = DeltaError::IoError;
    res.message = "Cannot read base file for delta patching";
    return res;
  }
  if (actual_base_sha != expected_base_sha) {
    res.error = DeltaError::BaseHashMismatch;
    res.message = "Base file SHA-256 mismatch";
    return res;
  }

  // 3. Parse and validate delta header against spec and verified base.
  std::ifstream patch_in(patch_path, std::ios::binary);
  std::ifstream base_in(base_path, std::ios::binary);
  if (!patch_in || !base_in) {
    res.error = DeltaError::IoError;
    res.message = "Cannot open base or patch stream";
    return res;
  }
  uint8_t raw_hdr[kDeltaHeaderBytes]{};
  if (!patch_in.read(reinterpret_cast<char*>(raw_hdr), kDeltaHeaderBytes)) {
    res.error = DeltaError::InvalidMagic;
    res.message = "Truncated delta header";
    return res;
  }
  if (std::memcmp(raw_hdr, kDeltaMagic.data(), kDeltaMagic.size()) != 0) {
    res.error = DeltaError::InvalidMagic;
    res.message = "Invalid delta magic";
    return res;
  }
  const uint32_t version = detail::ReadLe32(raw_hdr + 8);
  const uint32_t flags = detail::ReadLe32(raw_hdr + 12);
  if (version != kDeltaFormatVersion || flags != 0) {
    res.error = DeltaError::UnsupportedVersion;
    res.message = "Unsupported delta format version or flags";
    return res;
  }
  const uint64_t hdr_base_size = detail::ReadLe64(raw_hdr + 16);
  const uint64_t hdr_target_size = detail::ReadLe64(raw_hdr + 24);
  if (hdr_base_size != actual_base_size) {
    res.error = DeltaError::BaseSizeMismatch;
    res.message = "Header base size does not match local base file";
    return res;
  }
  if (hdr_target_size > kMaxDeltaTargetSize ||
      (spec.target_size != 0 && hdr_target_size != spec.target_size)) {
    res.error = DeltaError::TargetSizeMismatch;
    res.message = "Header target size mismatch";
    return res;
  }
  if (std::memcmp(raw_hdr + 32, expected_base_sha.data(), 32) != 0) {
    res.error = DeltaError::BaseHashMismatch;
    res.message = "Header base SHA-256 does not match signed manifest";
    return res;
  }
  if (std::memcmp(raw_hdr + 64, expected_target_sha.data(), 32) != 0) {
    res.error = DeltaError::TargetHashMismatch;
    res.message = "Header target SHA-256 does not match signed manifest";
    return res;
  }

  // 4. Stream-apply COPY/INSERT instructions to temporary file while hashing output.
  fs::path temp_path = output_path;
  temp_path += ".delta.tmp";
  auto cleanup_temp = [&]() {
    std::error_code ec;
    fs::remove(temp_path, ec);
  };

  {
    std::ofstream out(temp_path, std::ios::binary | std::ios::trunc);
    if (!out) {
      res.error = DeltaError::IoError;
      res.message = "Cannot create temporary delta output file";
      return res;
    }

    detail::Sha256 out_hasher;
    std::array<char, 65536> io_buf{};
    uint64_t written = 0;
    uint64_t patch_pos = kDeltaHeaderBytes;
    bool saw_end = false;

    while (patch_pos < actual_patch_size) {
      uint8_t op = 0;
      if (!patch_in.read(reinterpret_cast<char*>(&op), 1)) {
        out.close();
        cleanup_temp();
        res.error = DeltaError::CorruptInstruction;
        res.message = "Unexpected EOF reading delta opcode";
        return res;
      }
      ++patch_pos;

      if (op == kOpEnd) {
        saw_end = true;
        break;
      } else if (op == kOpCopy) {
        if (actual_patch_size - patch_pos < 12) {
          out.close();
          cleanup_temp();
          res.error = DeltaError::CorruptInstruction;
          res.message = "Truncated COPY instruction";
          return res;
        }
        uint8_t args[12]{};
        if (!patch_in.read(reinterpret_cast<char*>(args), 12)) {
          out.close();
          cleanup_temp();
          res.error = DeltaError::CorruptInstruction;
          res.message = "Failed reading COPY arguments";
          return res;
        }
        patch_pos += 12;
        const uint64_t base_offset = detail::ReadLe64(args);
        const uint32_t length = detail::ReadLe32(args + 8);
        if (length == 0 || length > kMaxOpChunkSize ||
            base_offset > hdr_base_size || length > hdr_base_size - base_offset ||
            length > hdr_target_size - written) {
          out.close();
          cleanup_temp();
          res.error = DeltaError::CorruptInstruction;
          res.message = "COPY bounds out of range";
          return res;
        }
        base_in.clear();
        base_in.seekg(static_cast<std::streamoff>(base_offset), std::ios::beg);
        if (!base_in) {
          out.close();
          cleanup_temp();
          res.error = DeltaError::IoError;
          res.message = "Failed seeking base file";
          return res;
        }
        uint32_t remaining = length;
        while (remaining > 0) {
          const size_t step = std::min<size_t>(remaining, io_buf.size());
          if (!base_in.read(io_buf.data(), static_cast<std::streamsize>(step))) {
            out.close();
            cleanup_temp();
            res.error = DeltaError::IoError;
            res.message = "Failed reading base bytes during COPY";
            return res;
          }
          out.write(io_buf.data(), static_cast<std::streamsize>(step));
          if (!out) {
            out.close();
            cleanup_temp();
            res.error = DeltaError::IoError;
            res.message = "Failed writing output bytes during COPY";
            return res;
          }
          out_hasher.Update(io_buf.data(), step);
          remaining -= static_cast<uint32_t>(step);
          written += step;
          res.bytes_copied += step;
        }
      } else if (op == kOpInsert) {
        if (actual_patch_size - patch_pos < 4) {
          out.close();
          cleanup_temp();
          res.error = DeltaError::CorruptInstruction;
          res.message = "Truncated INSERT instruction";
          return res;
        }
        uint8_t len_buf[4]{};
        if (!patch_in.read(reinterpret_cast<char*>(len_buf), 4)) {
          out.close();
          cleanup_temp();
          res.error = DeltaError::CorruptInstruction;
          res.message = "Failed reading INSERT length";
          return res;
        }
        patch_pos += 4;
        const uint32_t length = detail::ReadLe32(len_buf);
        if (length == 0 || length > kMaxOpChunkSize ||
            length > actual_patch_size - patch_pos ||
            length > hdr_target_size - written) {
          out.close();
          cleanup_temp();
          res.error = DeltaError::CorruptInstruction;
          res.message = "INSERT bounds out of range";
          return res;
        }
        uint32_t remaining = length;
        while (remaining > 0) {
          const size_t step = std::min<size_t>(remaining, io_buf.size());
          if (!patch_in.read(io_buf.data(), static_cast<std::streamsize>(step))) {
            out.close();
            cleanup_temp();
            res.error = DeltaError::CorruptInstruction;
            res.message = "Failed reading INSERT literal bytes";
            return res;
          }
          out.write(io_buf.data(), static_cast<std::streamsize>(step));
          if (!out) {
            out.close();
            cleanup_temp();
            res.error = DeltaError::IoError;
            res.message = "Failed writing output bytes during INSERT";
            return res;
          }
          out_hasher.Update(io_buf.data(), step);
          patch_pos += step;
          remaining -= static_cast<uint32_t>(step);
          written += step;
          res.bytes_inserted += step;
        }
      } else {
        out.close();
        cleanup_temp();
        res.error = DeltaError::CorruptInstruction;
        res.message = "Unknown delta opcode";
        return res;
      }
    }

    out.flush();
    out.close();
    if (!out || !saw_end || patch_pos != actual_patch_size) {
      cleanup_temp();
      res.error = DeltaError::CorruptInstruction;
      res.message = "Delta stream missing END marker or has trailing garbage";
      return res;
    }
    if (written != hdr_target_size) {
      cleanup_temp();
      res.error = DeltaError::TargetSizeMismatch;
      res.message = "Reconstructed target size mismatch";
      return res;
    }
    if (out_hasher.Final() != expected_target_sha) {
      cleanup_temp();
      res.error = DeltaError::TargetHashMismatch;
      res.message = "Reconstructed target SHA-256 mismatch";
      return res;
    }
  }

  base_in.close();
  patch_in.close();

  std::error_code rename_ec;
  fs::rename(temp_path, output_path, rename_ec);
  if (rename_ec) {
    // On Windows fs::rename fails if destination exists; replace cleanly.
    std::error_code rm_ec;
    fs::remove(output_path, rm_ec);
    rename_ec.clear();
    fs::rename(temp_path, output_path, rename_ec);
    if (rename_ec) {
      cleanup_temp();
      res.error = DeltaError::IoError;
      res.message = "Failed to finalize reconstructed target file";
      return res;
    }
  }

  res.ok = true;
  return res;
}

}  // namespace crossdesk::updater::delta

#endif  // CROSSDESK_UPDATER_UPDATE_DELTA_H_
