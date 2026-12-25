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

#include "common/crash_diagnostics.h"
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
  uint32_t compressed_size = 0;
  uint16_t method = 0;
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

// Zero-dependency RFC 1951 raw DEFLATE encoder (LZ77 32 KiB sliding window +
// lazy hash-chain matching + Dynamic Huffman BTYPE=10 blocks with Fixed
// Huffman fallback for tiny blocks). Compresses 24 MiB diagnostic text logs
// down to ~2-3 MiB without linking zlib.
class DeflateBitWriter {
 public:
  explicit DeflateBitWriter(std::string& out) : out_(out) {}

  void WriteLsb(uint32_t bits, int count) {
    acc_ |= (static_cast<uint64_t>(bits) << bit_count_);
    bit_count_ += count;
    while (bit_count_ >= 8) {
      out_.push_back(static_cast<char>(acc_ & 0xffu));
      acc_ >>= 8;
      bit_count_ -= 8;
    }
  }

  void WriteMsb(uint32_t bits, int count) {
    uint32_t rev = 0;
    for (int i = 0; i < count; ++i) {
      rev = (rev << 1) | ((bits >> i) & 1u);
    }
    WriteLsb(rev, count);
  }

  void Flush() {
    if (bit_count_ > 0) {
      out_.push_back(static_cast<char>(acc_ & 0xffu));
      acc_ = 0;
      bit_count_ = 0;
    }
  }

 private:
  std::string& out_;
  uint64_t acc_ = 0;
  int bit_count_ = 0;
};

constexpr uint16_t kDeflateLenBase[29] = {
    3,  4,  5,  6,  7,  8,  9,  10, 11,  13,  15,  17,  19,  23,  27,
    31, 35, 43, 51, 59, 67, 83, 99, 115, 131, 163, 195, 227, 258};
constexpr uint8_t kDeflateLenExtra[29] = {
    0, 0, 0, 0, 0, 0, 0, 0, 1, 1, 1, 1, 2, 2, 2,
    2, 3, 3, 3, 3, 4, 4, 4, 4, 5, 5, 5, 5, 0};

constexpr uint16_t kDeflateDistBase[30] = {
    1,    2,    3,    4,    5,    7,    9,    13,    17,    25,
    33,   49,   65,   97,   129,  193,  257,  385,   513,   769,
    1025, 1537, 2049, 3073, 4097, 6145, 8193, 12289, 16385, 24577};
constexpr uint8_t kDeflateDistExtra[30] = {
    0, 0, 0, 0, 1, 1, 2, 2,  3,  3,  4,  4,  5,  5,  6,
    6, 7, 7, 8, 8, 9, 9, 10, 10, 11, 11, 12, 12, 13, 13};

uint32_t LengthCodeIndex(uint32_t length) noexcept {
  if (length == 258) return 28;
  uint32_t code = 0;
  while (code + 1 < 28 && length >= kDeflateLenBase[code + 1]) ++code;
  return code;
}

uint32_t DistanceCodeIndex(uint32_t dist) noexcept {
  uint32_t code = 0;
  while (code + 1 < 30 && dist >= kDeflateDistBase[code + 1]) ++code;
  return code;
}

uint16_t ReverseBits(uint16_t code, uint8_t len) noexcept {
  uint16_t rev = 0;
  for (uint8_t i = 0; i < len; ++i) {
    rev = static_cast<uint16_t>((rev << 1) | ((code >> i) & 1u));
  }
  return rev;
}

struct CanonicalHuffman {
  std::vector<uint8_t> lens;
  std::vector<uint16_t> rev_codes;
};

// Builds a Kraft-complete length-limited canonical Huffman code (every active
// symbol gets 1 <= len <= max_bits, and sum 2^(max_bits - len) == 2^max_bits).
CanonicalHuffman BuildCanonicalHuffman(const uint32_t* freqs, size_t num_syms,
                                       int max_bits) {
  CanonicalHuffman out;
  out.lens.assign(num_syms, 0);
  out.rev_codes.assign(num_syms, 0);

  std::vector<size_t> active;
  active.reserve(num_syms);
  for (size_t i = 0; i < num_syms; ++i) {
    if (freqs[i] > 0) active.push_back(i);
  }

  // Ensure at least two active symbols so the resulting binary tree is always
  // strictly Kraft-complete across every RFC 1951 decoder implementation.
  if (active.empty()) {
    out.lens[0] = 1;
    if (num_syms > 1) out.lens[1] = 1;
  } else if (active.size() == 1) {
    const size_t only = active[0];
    out.lens[only] = 1;
    out.lens[only == 0 ? 1 : 0] = 1;
  } else {
    struct Node {
      uint64_t freq = 0;
      int left = -1;
      int right = -1;
      int sym = -1;
    };
    std::vector<Node> nodes;
    nodes.reserve(active.size() * 2);
    auto cmp = [&](int a, int b) {
      if (nodes[a].freq != nodes[b].freq) return nodes[a].freq > nodes[b].freq;
      return a > b;
    };
    std::vector<int> heap;
    heap.reserve(active.size());
    for (size_t sym : active) {
      const int idx = static_cast<int>(nodes.size());
      nodes.push_back(Node{freqs[sym], -1, -1, static_cast<int>(sym)});
      heap.push_back(idx);
    }
    std::make_heap(heap.begin(), heap.end(), cmp);
    while (heap.size() > 1) {
      std::pop_heap(heap.begin(), heap.end(), cmp);
      const int a = heap.back();
      heap.pop_back();
      std::pop_heap(heap.begin(), heap.end(), cmp);
      const int b = heap.back();
      heap.pop_back();
      const int parent = static_cast<int>(nodes.size());
      nodes.push_back(Node{nodes[a].freq + nodes[b].freq, a, b, -1});
      heap.push_back(parent);
      std::push_heap(heap.begin(), heap.end(), cmp);
    }

    // Iterative DFS to compute initial unconstrained tree depths.
    std::vector<std::pair<int, int>> stack;
    stack.emplace_back(heap.front(), 0);
    int observed_max = 0;
    while (!stack.empty()) {
      const auto [idx, depth] = stack.back();
      stack.pop_back();
      const Node& node = nodes[idx];
      if (node.sym >= 0) {
        const int clamped = std::max(1, depth);
        out.lens[static_cast<size_t>(node.sym)] =
            static_cast<uint8_t>(std::min(clamped, max_bits));
        observed_max = std::max(observed_max, clamped);
      } else {
        stack.emplace_back(node.left, depth + 1);
        stack.emplace_back(node.right, depth + 1);
      }
    }

    // Rebalance Kraft weight whenever any leaf exceeded max_bits.
    if (observed_max > max_bits) {
      const uint64_t target = uint64_t(1) << max_bits;
      uint64_t kraft = 0;
      for (size_t sym : active) {
        kraft += uint64_t(1) << (max_bits - out.lens[sym]);
      }

      // Phase 1: push longest symbols < max_bits deeper (lowest frequency first)
      // until Kraft weight no longer overflows.
      while (kraft > target) {
        size_t best = active.size();
        for (size_t idx = 0; idx < active.size(); ++idx) {
          const size_t sym = active[idx];
          if (out.lens[sym] >= max_bits) continue;
          if (best == active.size() ||
              out.lens[sym] > out.lens[active[best]] ||
              (out.lens[sym] == out.lens[active[best]] &&
               freqs[sym] < freqs[active[best]])) {
            best = idx;
          }
        }
        const size_t sym = active[best];
        const uint64_t old_w = uint64_t(1) << (max_bits - out.lens[sym]);
        out.lens[sym] = static_cast<uint8_t>(out.lens[sym] + 1);
        kraft -= (old_w >> 1);
      }

      // Phase 2: shorten highest-frequency symbols that fit the remaining
      // Kraft slack until exact equality (guaranteed to terminate at 0).
      while (kraft < target) {
        const uint64_t deficit = target - kraft;
        size_t best = active.size();
        for (size_t idx = 0; idx < active.size(); ++idx) {
          const size_t sym = active[idx];
          if (out.lens[sym] <= 1) continue;
          const uint64_t inc = uint64_t(1) << (max_bits - out.lens[sym]);
          if (inc > deficit) continue;
          if (best == active.size() ||
              out.lens[sym] < out.lens[active[best]] ||
              (out.lens[sym] == out.lens[active[best]] &&
               freqs[sym] > freqs[active[best]])) {
            best = idx;
          }
        }
        const size_t sym = active[best];
        kraft += uint64_t(1) << (max_bits - out.lens[sym]);
        out.lens[sym] = static_cast<uint8_t>(out.lens[sym] - 1);
      }
    }
  }

  std::vector<uint32_t> bl_count(static_cast<size_t>(max_bits) + 1, 0);
  for (uint8_t len : out.lens) {
    if (len > 0) ++bl_count[len];
  }
  std::vector<uint32_t> next_code(static_cast<size_t>(max_bits) + 1, 0);
  uint32_t code = 0;
  for (int bits = 1; bits <= max_bits; ++bits) {
    code = (code + bl_count[static_cast<size_t>(bits - 1)]) << 1;
    next_code[static_cast<size_t>(bits)] = code;
  }
  for (size_t sym = 0; sym < num_syms; ++sym) {
    const uint8_t len = out.lens[sym];
    if (len > 0) {
      out.rev_codes[sym] =
          ReverseBits(static_cast<uint16_t>(next_code[len]++), len);
    }
  }
  return out;
}

void EmitFixedLitLen(DeflateBitWriter& bw, uint32_t sym) {
  if (sym <= 143) {
    bw.WriteMsb(48u + sym, 8);
  } else if (sym <= 255) {
    bw.WriteMsb(400u + (sym - 144u), 9);
  } else if (sym <= 279) {
    bw.WriteMsb(sym - 256u, 7);
  } else {
    bw.WriteMsb(192u + (sym - 280u), 8);
  }
}

struct DeflateToken {
  // dist == 0 => literal byte in lit_or_len; dist > 0 => match (len, dist).
  uint16_t lit_or_len = 0;
  uint16_t dist = 0;
};

void EmitDeflateBlock(DeflateBitWriter& bw,
                      const std::vector<DeflateToken>& tokens, bool is_final) {
  if (tokens.size() < 128) {
    // Fixed Huffman block (BTYPE=01) avoids dynamic header overhead for tiny
    // blocks.
    bw.WriteLsb((is_final ? 1u : 0u) | (1u << 1), 3);
    for (const auto& tok : tokens) {
      if (tok.dist == 0) {
        EmitFixedLitLen(bw, tok.lit_or_len);
      } else {
        const uint32_t lcode = LengthCodeIndex(tok.lit_or_len);
        EmitFixedLitLen(bw, 257u + lcode);
        if (kDeflateLenExtra[lcode] > 0) {
          bw.WriteLsb(tok.lit_or_len - kDeflateLenBase[lcode],
                      kDeflateLenExtra[lcode]);
        }
        const uint32_t dcode = DistanceCodeIndex(tok.dist);
        bw.WriteMsb(dcode, 5);
        if (kDeflateDistExtra[dcode] > 0) {
          bw.WriteLsb(tok.dist - kDeflateDistBase[dcode],
                      kDeflateDistExtra[dcode]);
        }
      }
    }
    EmitFixedLitLen(bw, 256);
    return;
  }

  uint32_t lit_freqs[286] = {};
  uint32_t dist_freqs[30] = {};
  lit_freqs[256] = 1;  // End-of-block symbol.
  for (const auto& tok : tokens) {
    if (tok.dist == 0) {
      ++lit_freqs[tok.lit_or_len];
    } else {
      ++lit_freqs[257u + LengthCodeIndex(tok.lit_or_len)];
      ++dist_freqs[DistanceCodeIndex(tok.dist)];
    }
  }

  const CanonicalHuffman lit_tree = BuildCanonicalHuffman(lit_freqs, 286, 15);
  const CanonicalHuffman dist_tree = BuildCanonicalHuffman(dist_freqs, 30, 15);

  size_t hlit = 286;
  while (hlit > 257 && lit_tree.lens[hlit - 1] == 0) --hlit;
  size_t hdist = 30;
  while (hdist > 1 && dist_tree.lens[hdist - 1] == 0) --hdist;

  // Concatenate literal/length and distance code lengths and RLE-encode them
  // using RFC 1951 code-length symbols 0..18.
  std::vector<uint8_t> combined;
  combined.reserve(hlit + hdist);
  combined.insert(combined.end(), lit_tree.lens.begin(),
                  lit_tree.lens.begin() + static_cast<ptrdiff_t>(hlit));
  combined.insert(combined.end(), dist_tree.lens.begin(),
                  dist_tree.lens.begin() + static_cast<ptrdiff_t>(hdist));

  struct RleItem {
    uint8_t sym = 0;
    uint8_t extra_bits = 0;
    uint8_t extra_val = 0;
  };
  std::vector<RleItem> rle;
  rle.reserve(combined.size());
  uint32_t cl_freqs[19] = {};

  for (size_t i = 0; i < combined.size();) {
    const uint8_t val = combined[i];
    size_t run = 1;
    while (i + run < combined.size() && combined[i + run] == val) ++run;
    if (val == 0) {
      size_t rem = run;
      while (rem >= 11) {
        const size_t chunk = std::min<size_t>(rem, 138);
        rle.push_back(RleItem{18, 7, static_cast<uint8_t>(chunk - 11)});
        ++cl_freqs[18];
        rem -= chunk;
      }
      if (rem >= 3) {
        rle.push_back(RleItem{17, 3, static_cast<uint8_t>(rem - 3)});
        ++cl_freqs[17];
        rem = 0;
      }
      while (rem-- > 0) {
        rle.push_back(RleItem{0, 0, 0});
        ++cl_freqs[0];
      }
    } else {
      rle.push_back(RleItem{val, 0, 0});
      ++cl_freqs[val];
      size_t rem = run - 1;
      while (rem >= 3) {
        const size_t chunk = std::min<size_t>(rem, 6);
        rle.push_back(RleItem{16, 2, static_cast<uint8_t>(chunk - 3)});
        ++cl_freqs[16];
        rem -= chunk;
      }
      while (rem-- > 0) {
        rle.push_back(RleItem{val, 0, 0});
        ++cl_freqs[val];
      }
    }
    i += run;
  }

  const CanonicalHuffman cl_tree = BuildCanonicalHuffman(cl_freqs, 19, 7);
  static constexpr uint8_t kClOrder[19] = {
      16, 17, 18, 0, 8, 7, 9, 6, 10, 5, 11, 4, 12, 3, 13, 2, 14, 1, 15};
  size_t hclen = 19;
  while (hclen > 4 && cl_tree.lens[kClOrder[hclen - 1]] == 0) --hclen;

  // Dynamic Huffman header (BTYPE=10).
  bw.WriteLsb((is_final ? 1u : 0u) | (2u << 1), 3);
  bw.WriteLsb(static_cast<uint32_t>(hlit - 257), 5);
  bw.WriteLsb(static_cast<uint32_t>(hdist - 1), 5);
  bw.WriteLsb(static_cast<uint32_t>(hclen - 4), 4);
  for (size_t i = 0; i < hclen; ++i) {
    bw.WriteLsb(cl_tree.lens[kClOrder[i]], 3);
  }
  for (const auto& item : rle) {
    bw.WriteLsb(cl_tree.rev_codes[item.sym], cl_tree.lens[item.sym]);
    if (item.extra_bits > 0) {
      bw.WriteLsb(item.extra_val, item.extra_bits);
    }
  }

  // Emit encoded LZ77 tokens + end-of-block marker.
  for (const auto& tok : tokens) {
    if (tok.dist == 0) {
      bw.WriteLsb(lit_tree.rev_codes[tok.lit_or_len],
                  lit_tree.lens[tok.lit_or_len]);
    } else {
      const uint32_t lcode = LengthCodeIndex(tok.lit_or_len);
      const uint32_t lsym = 257u + lcode;
      bw.WriteLsb(lit_tree.rev_codes[lsym], lit_tree.lens[lsym]);
      if (kDeflateLenExtra[lcode] > 0) {
        bw.WriteLsb(tok.lit_or_len - kDeflateLenBase[lcode],
                    kDeflateLenExtra[lcode]);
      }
      const uint32_t dcode = DistanceCodeIndex(tok.dist);
      bw.WriteLsb(dist_tree.rev_codes[dcode], dist_tree.lens[dcode]);
      if (kDeflateDistExtra[dcode] > 0) {
        bw.WriteLsb(tok.dist - kDeflateDistBase[dcode],
                    kDeflateDistExtra[dcode]);
      }
    }
  }
  bw.WriteLsb(lit_tree.rev_codes[256], lit_tree.lens[256]);
}

std::string DeflateRaw(std::string_view input) {
  std::string out;
  out.reserve(input.size() / 6 + 64);
  DeflateBitWriter bw(out);

  const size_t n = input.size();
  if (n == 0) {
    EmitDeflateBlock(bw, {}, true);
    bw.Flush();
    return out;
  }

  const auto* data = reinterpret_cast<const uint8_t*>(input.data());
  constexpr size_t kWindowSize = 32768;
  constexpr size_t kWindowMask = kWindowSize - 1;
  constexpr size_t kHashBits = 15;
  constexpr size_t kHashSize = 1u << kHashBits;
  constexpr size_t kHashMask = kHashSize - 1;
  constexpr int kMaxChain = 64;
  constexpr size_t kMinMatch = 3;
  constexpr size_t kMaxMatch = 258;
  constexpr size_t kBlockTokens = 32768;
  constexpr int32_t kNil = -1;

  std::vector<int32_t> head(kHashSize, kNil);
  std::vector<int32_t> prev(kWindowSize, kNil);
  std::vector<DeflateToken> block;
  block.reserve(kBlockTokens + 2);

  auto hash3 = [&](size_t pos) noexcept -> size_t {
    const uint32_t v = (uint32_t(data[pos]) << 16) |
                       (uint32_t(data[pos + 1]) << 8) |
                       uint32_t(data[pos + 2]);
    return ((v * 2654435761u) >> (32 - kHashBits)) & kHashMask;
  };

  auto insert_hash = [&](size_t pos) noexcept {
    if (pos + 2 >= n) return;
    const size_t h = hash3(pos);
    prev[pos & kWindowMask] = head[h];
    head[h] = static_cast<int32_t>(pos);
  };

  auto find_match = [&](size_t pos, size_t& best_dist) noexcept -> size_t {
    if (pos + kMinMatch > n) return 0;
    const size_t h = hash3(pos);
    int32_t cur = head[h];
    const size_t max_len = std::min<size_t>(kMaxMatch, n - pos);
    size_t best_len = 0;
    best_dist = 0;
    int steps = 0;
    while (cur != kNil && steps++ < kMaxChain) {
      const size_t cand = static_cast<size_t>(cur);
      if (pos <= cand || pos - cand > kWindowSize) break;
      if (data[cand + best_len] == data[pos + best_len] &&
          data[cand] == data[pos] && data[cand + 1] == data[pos + 1] &&
          data[cand + 2] == data[pos + 2]) {
        size_t len = 3;
        while (len < max_len && data[cand + len] == data[pos + len]) ++len;
        if (len > best_len) {
          best_len = len;
          best_dist = pos - cand;
          if (best_len >= max_len) break;
        }
      }
      cur = prev[cand & kWindowMask];
    }
    return best_len >= kMinMatch ? best_len : 0;
  };

  size_t pos = 0;
  while (pos < n) {
    size_t best_dist = 0;
    size_t best_len = find_match(pos, best_dist);
    if (best_len >= kMinMatch) {
      insert_hash(pos);
      if (best_len < 128 && pos + 1 + kMinMatch <= n) {
        size_t next_dist = 0;
        const size_t next_len = find_match(pos + 1, next_dist);
        if (next_len > best_len + 1) {
          block.push_back(DeflateToken{data[pos], 0});
          ++pos;
          best_len = next_len;
          best_dist = next_dist;
          insert_hash(pos);
        }
      }
      block.push_back(DeflateToken{static_cast<uint16_t>(best_len),
                                   static_cast<uint16_t>(best_dist)});
      const size_t end = pos + best_len;
      for (size_t i = pos + 1; i < end; ++i) insert_hash(i);
      pos = end;
    } else {
      insert_hash(pos);
      block.push_back(DeflateToken{data[pos], 0});
      ++pos;
    }

    if (block.size() >= kBlockTokens && pos < n) {
      EmitDeflateBlock(bw, block, false);
      block.clear();
    }
  }

  EmitDeflateBlock(bw, block, true);
  bw.Flush();
  return out;
}

// A bounded, compressed (DEFLATE Method 8 with automatic STORED fallback) ZIP
// needs neither ZIP64 nor an external archiver. Fixed ASCII entry names
// prevent exported paths from disclosing local directories.
std::string Zip(std::vector<Entry>& entries) {
  std::vector<std::string> payloads(entries.size());
  size_t size_hint = 22;  // End record, plus the local and central file headers.
  for (size_t i = 0; i < entries.size(); ++i) {
    auto& entry = entries[i];
    entry.crc = Crc32(entry.text);
    if (entry.text.size() >= 64) {
      std::string deflated = DeflateRaw(entry.text);
      if (deflated.size() < entry.text.size()) {
        entry.method = 8;  // DEFLATE
        entry.compressed_size = static_cast<uint32_t>(deflated.size());
        payloads[i] = std::move(deflated);
      } else {
        entry.method = 0;  // STORED
        entry.compressed_size = static_cast<uint32_t>(entry.text.size());
      }
    } else {
      entry.method = 0;
      entry.compressed_size = static_cast<uint32_t>(entry.text.size());
    }
    size_hint += 30 + 46 + 2 * entry.name.size() + entry.compressed_size;
  }

  std::string out;
  out.reserve(size_hint);
  for (size_t i = 0; i < entries.size(); ++i) {
    auto& entry = entries[i];
    const std::string& body = entry.method == 8 ? payloads[i] : entry.text;
    entry.offset = static_cast<uint32_t>(out.size());
    Put(out, 0x04034b50, 4);
    Put(out, 20, 2);
    Put(out, 0, 2);
    Put(out, entry.method, 2);
    Put(out, 0, 2);
    Put(out, 33, 2);
    Put(out, entry.crc, 4);
    Put(out, entry.compressed_size, 4);
    Put(out, static_cast<uint32_t>(entry.text.size()), 4);
    Put(out, static_cast<uint32_t>(entry.name.size()), 2);
    Put(out, 0, 2);
    out += entry.name;
    out += body;
  }
  const auto start = out.size();
  for (const auto& entry : entries) {
    Put(out, 0x02014b50, 4);
    Put(out, 20, 2);
    Put(out, 20, 2);
    Put(out, 0, 2);
    Put(out, entry.method, 2);
    Put(out, 0, 2);
    Put(out, 33, 2);
    Put(out, entry.crc, 4);
    Put(out, entry.compressed_size, 4);
    Put(out, static_cast<uint32_t>(entry.text.size()), 4);
    Put(out, static_cast<uint32_t>(entry.name.size()), 2);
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
  Put(out, static_cast<uint32_t>(entries.size()), 2);
  Put(out, static_cast<uint32_t>(entries.size()), 2);
  Put(out, static_cast<uint32_t>(size), 4);
  Put(out, static_cast<uint32_t>(start), 4);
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
    if (!error && fs::is_directory(directory) && root != parent) {
      error.clear();
      directory = fs::symlink_status(parent, error);
    }
    if (error || !fs::is_directory(directory)) {
      if (!private_file::IsMissingPathStatus(directory, error))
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
      error.clear();
      const auto status = fs::symlink_status(path, error);
      if (private_file::IsMissingPathStatus(status, error)) {
        if (expected && !rotation) coverage += name + ": missing\n";
        continue;
      }
      if (error || !fs::is_regular_file(status)) {
        ReadFailure(name);
        continue;
      }
      error.clear();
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

bool IsWindowsPathUserTerminator(unsigned char ch) noexcept {
  return ch < 0x20 || ch == 0x7f || ch == '/' || ch == '\\' || ch == '"' ||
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
  bool is_windows_path = false;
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
          is_windows_path = true;
        }
      }
    }
  }

  if (prefix_len == 0) return false;
  const size_t user_start = pos + prefix_len;
  size_t user_end = user_start;
  if (is_windows_path) {
    // Allow spaces inside Windows profile folder names until a path separator
    // ('\' or '/') or hard delimiter is encountered.
    constexpr size_t kMaxWinProfileLen = 128;
    while (user_end < input.size() && user_end - user_start < kMaxWinProfileLen &&
           !IsWindowsPathUserTerminator(static_cast<unsigned char>(input[user_end]))) {
      ++user_end;
    }
    while (user_end > user_start && input[user_end - 1] == ' ') --user_end;
  } else {
    while (user_end < input.size() &&
           !IsPathUserTerminator(static_cast<unsigned char>(input[user_end]))) {
      ++user_end;
    }
  }
  const std::string_view username =
      input.substr(user_start, user_end - user_start);
  if (username.empty() || IsPublicWindowsProfileName(username)) return false;

  out.append(input.substr(pos, prefix_len));
  out.append("<user>");
  consumed = user_end - pos;
  return true;
}

bool IsSensitiveKeyName(std::string_view key) noexcept {
  if (key.empty() || key.size() > 48) return false;
  static constexpr std::string_view kExactKeys[] = {
      "password", "passwd", "pwd", "pin", "token", "secret", "bearer",
      "authorization", "turn_password", "passphrase", "api_key", "apikey",
      "credential", "credentials"};
  for (const auto k : kExactKeys) {
    if (EqualsIgnoreCase(key, k)) return true;
  }
  static constexpr std::string_view kSuffixes[] = {
      "_password", "-password", "_passwd", "-passwd", "_pwd", "-pwd",
      "_pin", "-pin", "_token", "-token", "_secret", "-secret",
      "_passphrase", "-passphrase", "_api_key", "-api-key"};
  for (const auto suffix : kSuffixes) {
    if (key.size() > suffix.size() &&
        EqualsIgnoreCase(key.substr(key.size() - suffix.size()), suffix)) {
      return true;
    }
  }
  return false;
}

bool IsBooleanMetaKeyPrefix(std::string_view key) noexcept {
  static constexpr std::string_view kPrefixes[] = {
      "has_", "is_", "use_", "enable_", "allow_", "require_", "need_",
      "has-", "is-", "use-", "enable-", "allow-", "require-", "need-"};
  for (const auto p : kPrefixes) {
    if (key.size() > p.size() && EqualsIgnoreCase(key.substr(0, p.size()), p)) {
      return true;
    }
  }
  return false;
}

bool IsIdentityKeyName(std::string_view key) noexcept {
  static constexpr std::string_view kIdKeys[] = {
      "user_id", "remote_id", "peer_id", "device_id", "client_id"};
  for (const auto k : kIdKeys) {
    if (EqualsIgnoreCase(key, k)) return true;
  }
  return false;
}

bool IsUnquotedSecretTerminator(unsigned char ch) noexcept {
  return ch <= 0x20 || ch == 0x7f || ch == '"' || ch == '\'' || ch == ',' ||
         ch == ';' || ch == '&' || ch == ')' || ch == ']' || ch == '}' ||
         ch == '>';
}

bool IsProxyUserChar(unsigned char ch) noexcept {
  return IsAsciiAlnum(ch) || ch == '.' || ch == '_' || ch == '-' || ch == '%';
}

bool IsUrlAuthorityEnd(unsigned char ch) noexcept {
  return ch <= 0x20 || ch == 0x7f || ch == '/' || ch == '?' || ch == '#' ||
         ch == '"' || ch == '\'' || ch == ',' || ch == ';' || ch == ')' ||
         ch == ']' || ch == '}' || ch == '>';
}

bool LooksLikeHostStart(std::string_view input, size_t host_pos,
                        bool from_url_scheme) noexcept {
  if (host_pos >= input.size()) return false;
  if (input[host_pos] == '[') return true;
  size_t p = host_pos;
  bool has_dot = false;
  while (p < input.size() && p - host_pos < 253) {
    const unsigned char ch = static_cast<unsigned char>(input[p]);
    if (IsAsciiAlnum(ch) || ch == '-') {
      ++p;
    } else if (ch == '.') {
      has_dot = true;
      ++p;
    } else {
      break;
    }
  }
  const size_t host_len = p - host_pos;
  if (host_len == 0) return false;
  if (from_url_scheme) return true;
  const std::string_view host = input.substr(host_pos, host_len);
  const bool has_port = p + 1 < input.size() && input[p] == ':' &&
                        IsAsciiDigit(static_cast<unsigned char>(input[p + 1]));
  return has_dot || has_port || EqualsIgnoreCase(host, "localhost");
}

bool TryRedactUserPassAtHostAt(std::string_view input, size_t pos,
                               std::string& out, size_t& consumed) {
  const bool from_url_scheme =
      pos >= 3 && input.substr(pos - 3, 3) == "://";
  if (!from_url_scheme && pos > 0) {
    const unsigned char prev = static_cast<unsigned char>(input[pos - 1]);
    if (IsAsciiAlnum(prev) || prev == ':' || prev == '@' || prev == '_' ||
        prev == '.' || prev == '-') {
      return false;
    }
  }
  if (!IsProxyUserChar(static_cast<unsigned char>(input[pos]))) return false;
  size_t p = pos;
  while (p < input.size() && p - pos < 64 &&
         IsProxyUserChar(static_cast<unsigned char>(input[p]))) {
    ++p;
  }
  if (p == pos || p >= input.size() || input[p] != ':') return false;
  const size_t pass_start = p + 1;
  size_t scan = pass_start;
  size_t last_at = std::string_view::npos;
  while (scan < input.size() && scan - pass_start < 160 &&
         !IsUrlAuthorityEnd(static_cast<unsigned char>(input[scan]))) {
    if (input[scan] == '@') {
      last_at = scan;
      if (!from_url_scheme) break;
    }
    ++scan;
  }
  if (last_at == std::string_view::npos || last_at == pass_start) return false;
  const std::string_view pass = input.substr(pass_start, last_at - pass_start);
  if (pass == "<redacted>") return false;
  if (!LooksLikeHostStart(input, last_at + 1, from_url_scheme)) return false;

  out.append("<redacted>:<redacted>@");
  consumed = (last_at + 1) - pos;
  return true;
}

bool TryRedactCredentialKvAt(std::string_view input, size_t pos,
                             std::string& out, size_t& consumed) {
  const unsigned char first = static_cast<unsigned char>(input[pos]);
  if (!IsAsciiAlpha(first)) return false;
  if (pos > 0) {
    const unsigned char prev = static_cast<unsigned char>(input[pos - 1]);
    if (IsAsciiAlnum(prev) || prev == '_') return false;
    // Allow "--password=..." while refusing mid-token matches like "my-token".
    if (prev == '-' && pos >= 2 &&
        IsAsciiAlnum(static_cast<unsigned char>(input[pos - 2]))) {
      return false;
    }
  }

  size_t key_end = pos;
  while (key_end < input.size() && key_end - pos < 48) {
    const unsigned char ch = static_cast<unsigned char>(input[key_end]);
    if (IsAsciiAlnum(ch) || ch == '_' || ch == '-') ++key_end;
    else break;
  }
  const std::string_view key = input.substr(pos, key_end - pos);

  // Standalone "Bearer <token>" (e.g. HTTP headers or SDK logs).
  if (EqualsIgnoreCase(key, "bearer")) {
    size_t p = key_end;
    if (p < input.size() && (input[p] == ' ' || input[p] == '\t')) {
      while (p < input.size() && (input[p] == ' ' || input[p] == '\t')) ++p;
      const size_t val_start = p;
      while (p < input.size() &&
             !IsUnquotedSecretTerminator(static_cast<unsigned char>(input[p]))) {
        ++p;
      }
      const std::string_view tok = input.substr(val_start, p - val_start);
      if (!tok.empty() && !tok.starts_with("<redacted")) {
        out.append(input.substr(pos, val_start - pos));
        out.append("<redacted>");
        consumed = p - pos;
        return true;
      }
    }
  }

  const bool is_sensitive = IsSensitiveKeyName(key);
  const bool is_identity = !is_sensitive && IsIdentityKeyName(key);
  if (!is_sensitive && !is_identity) return false;

  size_t p = key_end;
  // Optional closing quote around JSON / escaped-JSON key name.
  if (p + 1 < input.size() && input[p] == '\\' && input[p + 1] == '"') {
    p += 2;
  } else if (p < input.size() && (input[p] == '"' || input[p] == '\'')) {
    ++p;
  }
  while (p < input.size() && (input[p] == ' ' || input[p] == '\t')) ++p;
  if (p >= input.size() || (input[p] != '=' && input[p] != ':')) return false;
  ++p;
  while (p < input.size() && (input[p] == ' ' || input[p] == '\t')) ++p;
  if (p >= input.size()) return false;

  // Handle quoted / JSON-escaped-quoted / unquoted values.
  bool escaped_quote = false;
  char quote_char = '\0';
  size_t val_start = p;
  size_t val_end = p;
  size_t after_val = p;

  if (p + 1 < input.size() && input[p] == '\\' && input[p + 1] == '"') {
    escaped_quote = true;
    val_start = p + 2;
    size_t scan = val_start;
    while (scan < input.size()) {
      if (scan + 1 < input.size() && input[scan] == '\\' &&
          input[scan + 1] == '"') {
        break;
      }
      if (input[scan] == '\r' || input[scan] == '\n') return false;
      ++scan;
    }
    if (scan + 1 >= input.size()) return false;
    val_end = scan;
    after_val = scan + 2;
  } else if (input[p] == '"' || input[p] == '\'') {
    quote_char = input[p];
    val_start = p + 1;
    size_t scan = val_start;
    while (scan < input.size() && input[scan] != quote_char) {
      if (input[scan] == '\\' && scan + 1 < input.size()) {
        scan += 2;
        continue;
      }
      if (input[scan] == '\r' || input[scan] == '\n') return false;
      ++scan;
    }
    if (scan >= input.size()) return false;
    val_end = scan;
    after_val = scan + 1;
  } else {
    // Special case: Authorization: Bearer/Basic/Digest/Token <credential>
    if (EqualsIgnoreCase(key, "authorization")) {
      static constexpr std::string_view kSchemes[] = {
          "Bearer ", "Basic ", "Digest ", "Token "};
      for (const auto scheme : kSchemes) {
        if (p + scheme.size() < input.size() &&
            EqualsIgnoreCase(input.substr(p, scheme.size()), scheme)) {
          size_t tok_start = p + scheme.size();
          while (tok_start < input.size() &&
                 (input[tok_start] == ' ' || input[tok_start] == '\t')) {
            ++tok_start;
          }
          size_t tok_end = tok_start;
          while (tok_end < input.size() &&
                 !IsUnquotedSecretTerminator(
                     static_cast<unsigned char>(input[tok_end]))) {
            ++tok_end;
          }
          if (tok_end > tok_start) {
            out.append(input.substr(pos, tok_start - pos));
            out.append("<redacted>");
            consumed = tok_end - pos;
            return true;
          }
        }
      }
    }
    val_start = p;
    size_t scan = p;
    while (scan < input.size() &&
           !IsUnquotedSecretTerminator(static_cast<unsigned char>(input[scan]))) {
      ++scan;
    }
    val_end = scan;
    after_val = scan;
  }

  const std::string_view val = input.substr(val_start, val_end - val_start);
  if (val.empty() || val.starts_with("<redacted")) return false;

  if (is_identity) {
    const size_t at = val.find('@');
    if (at == std::string_view::npos || at == 0 || at + 1 >= val.size()) {
      return false;
    }
    if (val.substr(at + 1).starts_with("<redacted")) return false;
    out.append(input.substr(pos, val_start - pos));
    out.append(val.substr(0, at + 1));
    out.append("<redacted>");
    if (escaped_quote) out.append("\\\"");
    else if (quote_char != '\0') out.push_back(quote_char);
    consumed = after_val - pos;
    return true;
  }

  if (IsBooleanMetaKeyPrefix(key) &&
      (EqualsIgnoreCase(val, "true") || EqualsIgnoreCase(val, "false") ||
       EqualsIgnoreCase(val, "null") || val == "0" || val == "1")) {
    return false;
  }

  out.append(input.substr(pos, val_start - pos));
  out.append("<redacted>");
  if (escaped_quote) out.append("\\\"");
  else if (quote_char != '\0') out.push_back(quote_char);
  consumed = after_val - pos;
  return true;
}

bool TryRedactIdPasswordAt(std::string_view input, size_t pos, std::string& out,
                           size_t& consumed) {
  if (!IsAsciiDigit(static_cast<unsigned char>(input[pos]))) return false;
  if (pos > 0) {
    const unsigned char prev = static_cast<unsigned char>(input[pos - 1]);
    if (IsAsciiAlnum(prev) || prev == '_' || prev == '-' || prev == '.' ||
        prev == '@' || prev == ':') {
      return false;
    }
  }
  size_t p = pos;
  while (p < input.size() && p - pos < 24 &&
         IsAsciiDigit(static_cast<unsigned char>(input[p]))) {
    ++p;
  }
  const size_t id_len = p - pos;
  if (id_len < 6 || id_len > 20 || p >= input.size() || input[p] != '@') {
    return false;
  }
  const size_t pass_start = p + 1;
  size_t pass_end = pass_start;
  while (pass_end < input.size() && pass_end - pass_start < 128 &&
         !IsUnquotedSecretTerminator(static_cast<unsigned char>(input[pass_end])) &&
         input[pass_end] != '/' && input[pass_end] != '\\') {
    ++pass_end;
  }
  if (pass_end == pass_start) return false;
  const std::string_view pass = input.substr(pass_start, pass_end - pass_start);
  if (pass.starts_with("<redacted")) return false;

  out.append(input.substr(pos, id_len + 1));
  out.append("<redacted>");
  consumed = pass_end - pos;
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
        TryRedactUserPassAtHostAt(input, i, out, consumed) ||
        TryRedactCredentialKvAt(input, i, out, consumed) ||
        TryRedactEmailAt(input, i, out, consumed) ||
        TryRedactIdPasswordAt(input, i, out, consumed) ||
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

void CollectCrashDumps(const DiagnosticLogDirectories& dirs,
                       LogCollection& logs, std::vector<Entry>& entries) {
  constexpr size_t kMaxDumpFileBytes = 4 * kMiB;
  constexpr size_t kMaxTotalCrashBytes = 12 * kMiB;
  size_t crash_budget = kMaxTotalCrashBytes;
  std::vector<std::pair<fs::path, std::string>> roots;
  auto add_root = [&](const fs::path& dir, const std::string& prefix) {
    if (dir.empty()) return;
    for (const auto& [existing, _] : roots) {
      if (SameDirectory(existing, dir)) return;
    }
    roots.emplace_back(dir, prefix);
  };
  if (!dirs.crashes.empty()) add_root(dirs.crashes, "crashes/");
  if (!dirs.application.empty()) {
    add_root(crash_diagnostics::CrashDirectoryForLogs(dirs.application), "crashes/");
    add_root(dirs.application, "crashes/");
  }
  if (dirs.host && !dirs.host->empty()) {
    add_root(crash_diagnostics::CrashDirectoryForLogs(*dirs.host), "host/crashes/");
    add_root(*dirs.host, "host/crashes/");
  }

  std::vector<std::string> seen_names;
  for (const auto& [root, prefix] : roots) {
    const auto dumps = crash_diagnostics::FindRecentCrashDumps(
        root, crash_diagnostics::kDefaultMaxRetainedDumps);
    for (const auto& dump_path : dumps) {
      if (crash_budget == 0) return;
      const auto u8name = dump_path.filename().u8string();
      const std::string base_name(u8name.begin(), u8name.end());
      const std::string entry_name = prefix + base_name;
      if (std::find(seen_names.begin(), seen_names.end(), entry_name) != seen_names.end()) {
        continue;
      }
      std::error_code ec;
      const auto fsize = fs::file_size(dump_path, ec);
      if (ec || fsize == 0) continue;
      const bool is_dmp = base_name.size() > 4 &&
                          base_name.compare(base_name.size() - 4, 4, ".dmp") == 0;
      const uintmax_t max_allowed =
          static_cast<uintmax_t>((std::min)(kMaxDumpFileBytes, crash_budget));
      const size_t limit = static_cast<size_t>((std::min<uintmax_t>)(fsize, max_allowed));
      std::string data;
      if (is_dmp) {
        std::ifstream input(dump_path, std::ios::binary);
        if (!input) {
          logs.ReadFailure(entry_name);
          continue;
        }
        data.resize(limit);
        if (!input.read(data.data(), static_cast<std::streamsize>(limit))) {
          logs.ReadFailure(entry_name);
          continue;
        }
        logs.coverage += entry_name + ": binary minidump (" + std::to_string(data.size()) + " bytes)\n";
      } else {
        bool tail = false;
        if (!ReadTail(dump_path, limit, data, tail) || data.empty()) {
          logs.ReadFailure(entry_name);
          continue;
        }
        data = RedactDiagnosticLog(data);
        logs.coverage += entry_name + (tail ? " (tail): crash log\n" : ": crash log\n");
      }
      crash_budget -= std::min(crash_budget, data.size());
      seen_names.push_back(entry_name);
      entries.push_back({entry_name, std::move(data)});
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
    CollectCrashDumps(directories, logs, entries);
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
      "Included text log contents are redacted by default (public IPv4/IPv6 addresses, email addresses, home directory usernames, and common credentials/tokens).\n"
      "Warning: Attached binary crash dump (.dmp) files contain raw process memory summaries and are NOT PII-redacted; review or remove them before sharing.\n"
      "Configuration files and screen previews are not included.\n"
      "Review all included files before sharing. GitHub issue attachments are public.\n";
  entries.insert(entries.begin(), {"environment.txt", std::move(info)});
  try {
    private_file::Write(destination, Zip(entries));
  } catch (...) {
    return {ExportError::write_failed};
  }
  return {};
}
}  // namespace crossdesk::feedback
