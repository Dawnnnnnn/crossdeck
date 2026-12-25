#include <app_version.h>
#include <bounded_json.h>

#include <algorithm>
#include <array>
#include <cctype>
#include <cstdint>
#include <cstring>
#include <limits>
#include <sstream>
#include <vector>

#include <nlohmann/json.hpp>

#ifndef CROSSDESK_UPDATE_PUBLIC_KEY
#define CROSSDESK_UPDATE_PUBLIC_KEY ""
#endif

namespace crossdesk {

std::vector<int> SplitVersion(const std::string& ver);

namespace {

constexpr size_t kMaxInlinePatchDigits = 4;
constexpr size_t kMaxManifestJsonBytes = 1024 * 1024;
constexpr size_t kMaxEnvelopeJsonBytes = 65536;
constexpr uint64_t kMaxUpdateArtifactBytes = 2ULL * 1024 * 1024 * 1024;
constexpr std::string_view kOfficialDownloadOrigin =
    "https://github.com/Dawnnnnnn/crossdeck/releases/download/";

// --- Self-contained FIPS 180-4 SHA-512 and RFC 8032 Ed25519 verification ---
// Uses portable 16-limb signed 64-bit arithmetic (no __int128 or OpenSSL).

uint64_t Rotr64(uint64_t x, unsigned n) {
  return (x >> n) | (x << (64u - n));
}

std::array<uint8_t, 64> Sha512Multi(
    std::initializer_list<std::pair<const uint8_t*, size_t>> parts) {
  static constexpr std::array<uint64_t, 80> kK = {
      0x428a2f98d728ae22ULL, 0x7137449123ef65cdULL, 0xb5c0fbcfec4d3b2fULL,
      0xe9b5dba58189dbbcULL, 0x3956c25bf348b538ULL, 0x59f111f1b605d019ULL,
      0x923f82a4af194f9bULL, 0xab1c5ed5da6d8118ULL, 0xd807aa98a3030242ULL,
      0x12835b0145706fbeULL, 0x243185be4ee4b28cULL, 0x550c7dc3d5ffb4e2ULL,
      0x72be5d74f27b896fULL, 0x80deb1fe3b1696b1ULL, 0x9bdc06a725c71235ULL,
      0xc19bf174cf692694ULL, 0xe49b69c19ef14ad2ULL, 0xefbe4786384f25e3ULL,
      0x0fc19dc68b8cd5b5ULL, 0x240ca1cc77ac9c65ULL, 0x2de92c6f592b0275ULL,
      0x4a7484aa6ea6e483ULL, 0x5cb0a9dcbd41fbd4ULL, 0x76f988da831153b5ULL,
      0x983e5152ee66dfabULL, 0xa831c66d2db43210ULL, 0xb00327c898fb213fULL,
      0xbf597fc7beef0ee4ULL, 0xc6e00bf33da88fc2ULL, 0xd5a79147930aa725ULL,
      0x06ca6351e003826fULL, 0x142929670a0e6e70ULL, 0x27b70a8546d22ffcULL,
      0x2e1b21385c26c926ULL, 0x4d2c6dfc5ac42aedULL, 0x53380d139d95b3dfULL,
      0x650a73548baf63deULL, 0x766a0abb3c77b2a8ULL, 0x81c2c92e47edaee6ULL,
      0x92722c851482353bULL, 0xa2bfe8a14cf10364ULL, 0xa81a664bbc423001ULL,
      0xc24b8b70d0f89791ULL, 0xc76c51a30654be30ULL, 0xd192e819d6ef5218ULL,
      0xd69906245565a910ULL, 0xf40e35855771202aULL, 0x106aa07032bbd1b8ULL,
      0x19a4c116b8d2d0c8ULL, 0x1e376c085141ab53ULL, 0x2748774cdf8eeb99ULL,
      0x34b0bcb5e19b48a8ULL, 0x391c0cb3c5c95a63ULL, 0x4ed8aa4ae3418acbULL,
      0x5b9cca4f7763e373ULL, 0x682e6ff3d6b2b8a3ULL, 0x748f82ee5defb2fcULL,
      0x78a5636f43172f60ULL, 0x84c87814a1f0ab72ULL, 0x8cc702081a6439ecULL,
      0x90befffa23631e28ULL, 0xa4506cebde82bde9ULL, 0xbef9a3f7b2c67915ULL,
      0xc67178f2e372532bULL, 0xca273eceea26619cULL, 0xd186b8c721c0c207ULL,
      0xeada7dd6cde0eb1eULL, 0xf57d4f7fee6ed178ULL, 0x06f067aa72176fbaULL,
      0x0a637dc5a2c898a6ULL, 0x113f9804bef90daeULL, 0x1b710b35131c471bULL,
      0x28db77f523047d84ULL, 0x32caab7b40c72493ULL, 0x3c9ebe0a15c9bebcULL,
      0x431d67c49c100d4cULL, 0x4cc5d4becb3e42b6ULL, 0x597f299cfc657e2aULL,
      0x5fcb6fab3ad6faecULL, 0x6c44198c4a475817ULL};

  std::array<uint64_t, 8> h = {
      0x6a09e667f3bcc908ULL, 0xbb67ae8584caa73bULL, 0x3c6ef372fe94f82bULL,
      0xa54ff53a5f1d36f1ULL, 0x510e527fade682d1ULL, 0x9b05688c2b3e6c1fULL,
      0x1f83d9abfb41bd6bULL, 0x5be0cd19137e2179ULL};

  auto compress = [&](const uint8_t block[128]) {
    uint64_t w[80];
    for (int i = 0; i < 16; ++i) {
      w[i] = (static_cast<uint64_t>(block[i * 8 + 0]) << 56) |
             (static_cast<uint64_t>(block[i * 8 + 1]) << 48) |
             (static_cast<uint64_t>(block[i * 8 + 2]) << 40) |
             (static_cast<uint64_t>(block[i * 8 + 3]) << 32) |
             (static_cast<uint64_t>(block[i * 8 + 4]) << 24) |
             (static_cast<uint64_t>(block[i * 8 + 5]) << 16) |
             (static_cast<uint64_t>(block[i * 8 + 6]) << 8) |
             static_cast<uint64_t>(block[i * 8 + 7]);
    }
    for (int i = 16; i < 80; ++i) {
      const uint64_t s0 =
          Rotr64(w[i - 15], 1) ^ Rotr64(w[i - 15], 8) ^ (w[i - 15] >> 7);
      const uint64_t s1 =
          Rotr64(w[i - 2], 19) ^ Rotr64(w[i - 2], 61) ^ (w[i - 2] >> 6);
      w[i] = w[i - 16] + s0 + w[i - 7] + s1;
    }
    uint64_t a = h[0], b = h[1], c = h[2], d = h[3];
    uint64_t e = h[4], f = h[5], g = h[6], hh = h[7];
    for (int i = 0; i < 80; ++i) {
      const uint64_t S1 = Rotr64(e, 14) ^ Rotr64(e, 18) ^ Rotr64(e, 41);
      const uint64_t ch = (e & f) ^ ((~e) & g);
      const uint64_t t1 = hh + S1 + ch + kK[i] + w[i];
      const uint64_t S0 = Rotr64(a, 28) ^ Rotr64(a, 34) ^ Rotr64(a, 39);
      const uint64_t maj = (a & b) ^ (a & c) ^ (b & c);
      const uint64_t t2 = S0 + maj;
      hh = g;
      g = f;
      f = e;
      e = d + t1;
      d = c;
      c = b;
      b = a;
      a = t1 + t2;
    }
    h[0] += a;
    h[1] += b;
    h[2] += c;
    h[3] += d;
    h[4] += e;
    h[5] += f;
    h[6] += g;
    h[7] += hh;
  };

  uint8_t buf[128]{};
  size_t buf_len = 0;
  uint64_t total_bytes = 0;
  for (const auto& [ptr, len] : parts) {
    total_bytes += len;
    size_t off = 0;
    while (off < len) {
      const size_t take = std::min(len - off, sizeof(buf) - buf_len);
      if (take > 0) {
        std::memcpy(buf + buf_len, ptr + off, take);
        buf_len += take;
        off += take;
      }
      if (buf_len == sizeof(buf)) {
        compress(buf);
        buf_len = 0;
      }
    }
  }

  buf[buf_len++] = 0x80;
  if (buf_len > 112) {
    std::memset(buf + buf_len, 0, sizeof(buf) - buf_len);
    compress(buf);
    buf_len = 0;
  }
  std::memset(buf + buf_len, 0, 112 - buf_len);
  const uint64_t bits_hi = total_bytes >> 61;
  const uint64_t bits_lo = total_bytes << 3;
  for (int i = 0; i < 8; ++i) {
    buf[112 + i] = static_cast<uint8_t>(bits_hi >> (56 - i * 8));
    buf[120 + i] = static_cast<uint8_t>(bits_lo >> (56 - i * 8));
  }
  compress(buf);

  std::array<uint8_t, 64> out{};
  for (int i = 0; i < 8; ++i) {
    for (int j = 0; j < 8; ++j) {
      out[i * 8 + j] = static_cast<uint8_t>(h[i] >> (56 - j * 8));
    }
  }
  return out;
}

using Gf = std::array<int64_t, 16>;

constexpr Gf kGf0 = {0};
constexpr Gf kGf1 = {1};
constexpr Gf kD = {0x78a3, 0x1359, 0x4dca, 0x75eb, 0xd8ab, 0x4141, 0x0a4d, 0x0070,
                   0xe898, 0x7779, 0x4079, 0x8cc7, 0xfe73, 0x2b6f, 0x6cee, 0x5203};
constexpr Gf kD2 = {0xf159, 0x26b2, 0x9b94, 0xebd6, 0xb156, 0x8283, 0x149a, 0x00e0,
                    0xd130, 0xeef3, 0x80f2, 0x198e, 0xfce7, 0x56df, 0xd9dc, 0x2406};
constexpr Gf kSqrtM1 = {0xa0b0, 0x4a0e, 0x1b27, 0xc4ee, 0xe478, 0xad2f, 0x1806, 0x2f43,
                        0xd7a7, 0x3dfb, 0x0099, 0x2b4d, 0xdf0b, 0x4fc1, 0x2480, 0x2b83};
constexpr Gf kBx = {0xd51a, 0x8f25, 0x2d60, 0xc956, 0xa7b2, 0x9525, 0xc760, 0x692c,
                    0xdc5c, 0xfdd6, 0xe231, 0xc0a4, 0x53fe, 0xcd6e, 0x36d3, 0x2169};
constexpr Gf kBy = {0x6658, 0x6666, 0x6666, 0x6666, 0x6666, 0x6666, 0x6666, 0x6666,
                    0x6666, 0x6666, 0x6666, 0x6666, 0x6666, 0x6666, 0x6666, 0x6666};

void Car25519(Gf& o) {
  for (int i = 0; i < 16; ++i) {
    o[i] += (1LL << 16);
    const int64_t c = o[i] >> 16;
    o[(i + 1) * (i < 15)] += c - 1 + 37 * (c - 1) * (i == 15);
    o[i] -= c << 16;
  }
}

void Sel25519(Gf& p, Gf& q, int b) {
  const int64_t c = ~(static_cast<int64_t>(b) - 1);
  for (int i = 0; i < 16; ++i) {
    const int64_t t = c & (p[i] ^ q[i]);
    p[i] ^= t;
    q[i] ^= t;
  }
}

void Pack25519(uint8_t o[32], const Gf& n) {
  Gf m{}, t = n;
  Car25519(t);
  Car25519(t);
  Car25519(t);
  for (int j = 0; j < 2; ++j) {
    m[0] = t[0] - 0xffed;
    for (int i = 1; i < 15; ++i) {
      m[i] = t[i] - 0xffff - ((m[i - 1] >> 16) & 1);
      m[i - 1] &= 0xffff;
    }
    m[15] = t[15] - 0x7fff - ((m[14] >> 16) & 1);
    const int b = static_cast<int>((m[15] >> 16) & 1);
    m[14] &= 0xffff;
    Sel25519(t, m, 1 - b);
  }
  for (int i = 0; i < 16; ++i) {
    o[2 * i] = static_cast<uint8_t>(t[i] & 0xff);
    o[2 * i + 1] = static_cast<uint8_t>((t[i] >> 8) & 0xff);
  }
}

bool Neq25519(const Gf& a, const Gf& b) {
  uint8_t c[32], d[32];
  Pack25519(c, a);
  Pack25519(d, b);
  uint8_t diff = 0;
  for (int i = 0; i < 32; ++i) diff |= static_cast<uint8_t>(c[i] ^ d[i]);
  return diff != 0;
}

uint8_t Par25519(const Gf& a) {
  uint8_t d[32];
  Pack25519(d, a);
  return static_cast<uint8_t>(d[0] & 1);
}

void Unpack25519(Gf& o, const uint8_t n[32]) {
  for (int i = 0; i < 16; ++i) {
    o[i] = static_cast<int64_t>(n[2 * i]) + (static_cast<int64_t>(n[2 * i + 1]) << 8);
  }
  o[15] &= 0x7fff;
}

void GfAdd(Gf& o, const Gf& a, const Gf& b) {
  for (int i = 0; i < 16; ++i) o[i] = a[i] + b[i];
}

void GfSub(Gf& o, const Gf& a, const Gf& b) {
  for (int i = 0; i < 16; ++i) o[i] = a[i] - b[i];
}

void GfMul(Gf& o, const Gf& a, const Gf& b) {
  int64_t t[31]{};
  for (int i = 0; i < 16; ++i) {
    for (int j = 0; j < 16; ++j) t[i + j] += a[i] * b[j];
  }
  for (int i = 0; i < 15; ++i) t[i] += 38 * t[i + 16];
  for (int i = 0; i < 16; ++i) o[i] = t[i];
  Car25519(o);
  Car25519(o);
}

void GfSqr(Gf& o, const Gf& a) { GfMul(o, a, a); }

void Inv25519(Gf& o, const Gf& i) {
  Gf c = i;
  for (int a = 253; a >= 0; --a) {
    GfSqr(c, c);
    if (a != 2 && a != 4) GfMul(c, c, i);
  }
  o = c;
}

void Pow2523(Gf& o, const Gf& i) {
  Gf c = i;
  for (int a = 250; a >= 0; --a) {
    GfSqr(c, c);
    if (a != 1) GfMul(c, c, i);
  }
  o = c;
}

void EdAdd(Gf p[4], Gf q[4]) {
  Gf a{}, b{}, c{}, d{}, t{}, e{}, f{}, g{}, h{};
  GfSub(a, p[1], p[0]);
  GfSub(t, q[1], q[0]);
  GfMul(a, a, t);
  GfAdd(b, p[0], p[1]);
  GfAdd(t, q[0], q[1]);
  GfMul(b, b, t);
  GfMul(c, p[3], q[3]);
  GfMul(c, c, kD2);
  GfMul(d, p[2], q[2]);
  GfAdd(d, d, d);
  GfSub(e, b, a);
  GfSub(f, d, c);
  GfAdd(g, d, c);
  GfAdd(h, b, a);
  GfMul(p[0], e, f);
  GfMul(p[1], h, g);
  GfMul(p[2], g, f);
  GfMul(p[3], e, h);
}

void Cswap(Gf p[4], Gf q[4], uint8_t b) {
  for (int i = 0; i < 4; ++i) Sel25519(p[i], q[i], b);
}

void PackPoint(uint8_t r[32], const Gf p[4]) {
  Gf tx{}, ty{}, zi{};
  Inv25519(zi, p[2]);
  GfMul(tx, p[0], zi);
  GfMul(ty, p[1], zi);
  Pack25519(r, ty);
  r[31] ^= static_cast<uint8_t>(Par25519(tx) << 7);
}

void ScalarMult(Gf p[4], const Gf q_in[4], const uint8_t s[32]) {
  Gf q[4] = {q_in[0], q_in[1], q_in[2], q_in[3]};
  p[0] = kGf0;
  p[1] = kGf1;
  p[2] = kGf1;
  p[3] = kGf0;
  for (int i = 255; i >= 0; --i) {
    const uint8_t b = static_cast<uint8_t>((s[i / 8] >> (i & 7)) & 1);
    Cswap(p, q, b);
    EdAdd(q, p);
    EdAdd(p, p);
    Cswap(p, q, b);
  }
}

void ScalarMultBase(Gf p[4], const uint8_t s[32]) {
  Gf q[4];
  q[0] = kBx;
  q[1] = kBy;
  q[2] = kGf1;
  GfMul(q[3], kBx, kBy);
  ScalarMult(p, q, s);
}

constexpr uint8_t kEd25519OrderL[32] = {
    0xed, 0xd3, 0xf5, 0x5c, 0x1a, 0x63, 0x12, 0x58,
    0xd6, 0x9c, 0xf7, 0xa2, 0xde, 0xf9, 0xde, 0x14,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x10};

bool ScalarLessThanL(const uint8_t s[32]) {
  for (int i = 31; i >= 0; --i) {
    if (s[i] < kEd25519OrderL[i]) return true;
    if (s[i] > kEd25519OrderL[i]) return false;
  }
  return false;
}

bool FieldCoordCanonical(const uint8_t y[32]) {
  // Prime p = 2^255 - 19 = [0xed, 0xff, ..., 0xff, 0x7f] in little-endian.
  if ((y[31] & 0x7f) != 0x7f) return true;
  for (int i = 30; i >= 1; --i) {
    if (y[i] != 0xff) return true;
  }
  return y[0] < 0xed;
}

void ModL(uint8_t r[32], int64_t x[64]) {
  for (int i = 63; i >= 32; --i) {
    int64_t carry = 0;
    int j = i - 32;
    for (; j < i - 12; ++j) {
      x[j] += carry - 16 * x[i] * static_cast<int64_t>(kEd25519OrderL[j - (i - 32)]);
      carry = (x[j] + 128) >> 8;
      x[j] -= carry << 8;
    }
    x[j] += carry;
    x[i] = 0;
  }
  int64_t carry = 0;
  for (int j = 0; j < 32; ++j) {
    x[j] += carry - (x[31] >> 4) * static_cast<int64_t>(kEd25519OrderL[j]);
    carry = x[j] >> 8;
    x[j] &= 255;
  }
  for (int j = 0; j < 32; ++j) {
    x[j] -= carry * static_cast<int64_t>(kEd25519OrderL[j]);
  }
  for (int i = 0; i < 32; ++i) {
    x[i + 1] += x[i] >> 8;
    r[i] = static_cast<uint8_t>(x[i] & 255);
  }
}

void Reduce64(uint8_t r[64]) {
  int64_t x[64];
  for (int i = 0; i < 64; ++i) x[i] = static_cast<int64_t>(r[i]);
  ModL(r, x);
}

bool UnpackNegPoint(Gf r[4], const uint8_t p[32]) {
  if (!FieldCoordCanonical(p)) return false;
  Gf t{}, chk{}, num{}, den{}, den2{}, den4{}, den6{};
  r[2] = kGf1;
  Unpack25519(r[1], p);
  GfSqr(num, r[1]);
  GfMul(den, num, kD);
  GfSub(num, num, r[2]);
  GfAdd(den, r[2], den);

  GfSqr(den2, den);
  GfSqr(den4, den2);
  GfMul(den6, den4, den2);
  GfMul(t, den6, num);
  GfMul(t, t, den);

  Pow2523(t, t);
  GfMul(t, t, num);
  GfMul(t, t, den);
  GfMul(t, t, den);
  GfMul(r[0], t, den);

  GfSqr(chk, r[0]);
  GfMul(chk, chk, den);
  if (Neq25519(chk, num)) GfMul(r[0], r[0], kSqrtM1);

  GfSqr(chk, r[0]);
  GfMul(chk, chk, den);
  if (Neq25519(chk, num)) return false;

  const uint8_t sign_bit = static_cast<uint8_t>(p[31] >> 7);
  if (!Neq25519(r[0], kGf0) && sign_bit == 1) return false;

  if (Par25519(r[0]) == sign_bit) GfSub(r[0], kGf0, r[0]);
  GfMul(r[3], r[0], r[1]);
  return true;
}

bool DecodeLowerHex(std::string_view hex, uint8_t* out, size_t out_len) {
  if (hex.size() != out_len * 2) return false;
  auto nibble = [](char c) -> int {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    return -1;
  };
  for (size_t i = 0; i < out_len; ++i) {
    const int hi = nibble(hex[2 * i]);
    const int lo = nibble(hex[2 * i + 1]);
    if (hi < 0 || lo < 0) return false;
    out[i] = static_cast<uint8_t>((hi << 4) | lo);
  }
  return true;
}

bool VerifyEd25519Raw(const uint8_t* message, size_t message_len,
                      const uint8_t sig[64], const uint8_t pk[32]) {
  if (!ScalarLessThanL(sig + 32)) return false;
  Gf p[4], q[4];
  if (!UnpackNegPoint(q, pk)) return false;

  std::array<uint8_t, 64> h = Sha512Multi({
      {sig, 32},
      {pk, 32},
      {message, message_len},
  });
  Reduce64(h.data());

  ScalarMult(p, q, h.data());
  ScalarMultBase(q, sig + 32);
  EdAdd(p, q);

  uint8_t t[32];
  PackPoint(t, p);
  uint8_t diff = 0;
  for (int i = 0; i < 32; ++i) diff |= static_cast<uint8_t>(t[i] ^ sig[i]);
  return diff == 0;
}

std::string StripLeadingV(std::string version) {
  if (!version.empty() && (version.front() == 'v' || version.front() == 'V')) {
    version.erase(0, 1);
  }
  return version;
}

bool ValidExpectedPlatformFilename(std::string_view platform,
                                   const std::string& version,
                                   std::string_view filename) {
  if (version.empty() || version.find_first_not_of("0123456789.-") != std::string::npos) {
    return false;
  }
  if (filename.empty() || filename.find('/') != std::string_view::npos ||
      filename.find('\\') != std::string_view::npos ||
      filename.find("..") != std::string_view::npos) {
    return false;
  }
  if (platform == "android-arm64") {
    return filename == "crossdeck-android-arm64-v" + version + ".apk";
  }
  if (platform == "ios-arm64") {
    return filename == "crossdeck-ios-arm64-v" + version + ".zip" ||
           filename == "crossdeck-ios-arm64-unsigned-v" + version + ".zip";
  }
  if (platform == "harmony-arm64") {
    return filename == "crossdeck-harmony-arm64-v" + version + ".hap" ||
           filename == "crossdeck-harmony-arm64-v" + version + ".app";
  }
  if (platform == "windows-x64") return filename == "crossdeck-win-x64-v" + version + ".exe";
  if (platform == "windows-x86") return filename == "crossdeck-win-x86-v" + version + ".exe";
  if (platform == "windows-x64-portable") {
    return filename == "crossdeck-win-x64-portable-v" + version + ".zip";
  }
  if (platform == "windows-x86-portable") {
    return filename == "crossdeck-win-x86-portable-v" + version + ".zip";
  }
  if (platform == "macos-x64" || platform == "macos-arm64") {
    return filename == "crossdeck-" + std::string(platform) + "-v" + version + ".pkg";
  }
  for (const std::string_view arch : {"amd64", "arm64"}) {
    if (platform == "linux-" + std::string(arch)) {
      return filename == "crossdeck-linux-" + std::string(arch) + "-v" + version + ".deb";
    }
    if (platform == "linux-" + std::string(arch) + "-virtual-desktop-xfce") {
      return filename == "crossdeck-virtual-desktop-xfce-linux-" + std::string(arch) +
                             "-v" + version + ".deb";
    }
  }
  return false;
}

bool ValidOfficialArtifactUrl(std::string_view platform,
                              const std::string& version,
                              std::string_view filename,
                              std::string_view url) {
  if (url.size() <= kOfficialDownloadOrigin.size() + filename.size() + 1) return false;
  if (url.substr(0, kOfficialDownloadOrigin.size()) != kOfficialDownloadOrigin) return false;
  if (url.substr(url.size() - filename.size()) != filename) return false;
  const size_t slash_pos = url.size() - filename.size() - 1;
  if (url[slash_pos] != '/') return false;
  const std::string_view tag =
      url.substr(kOfficialDownloadOrigin.size(), slash_pos - kOfficialDownloadOrigin.size());
  if (tag.empty() || tag.size() > 80 || tag.find("..") != std::string_view::npos) {
    return false;
  }
  for (char c : tag) {
    const bool ok = (c >= '0' && c <= '9') || (c >= 'a' && c <= 'z') || c == '.' || c == '-';
    if (!ok) return false;
  }
  auto valid_prefixed_tag = [&](std::string_view prefix) -> bool {
    if (tag.size() <= prefix.size() || tag.substr(0, prefix.size()) != prefix) return false;
    return IsValidAppVersion(std::string(tag.substr(prefix.size())));
  };
  if (platform == "android-arm64") {
    return tag == "v" + version || tag == "android-v" + version ||
           valid_prefixed_tag("v") || valid_prefixed_tag("android-v");
  }
  if (platform == "ios-arm64") {
    return tag == "v" + version || tag == "ios-v" + version ||
           valid_prefixed_tag("v") || valid_prefixed_tag("ios-v");
  }
  if (platform == "harmony-arm64") {
    return tag == "v" + version || tag == "harmony-v" + version ||
           valid_prefixed_tag("v") || valid_prefixed_tag("harmony-v");
  }
  return tag == "v" + version;
}

std::optional<PlatformUpdateArtifact> VerifyEnvelopeObject(
    const nlohmann::json& wrapper,
    std::string_view public_key_hex,
    std::string_view expected_platform) {
  if (!wrapper.is_object() || expected_platform.empty()) return std::nullopt;
  const auto payload_it = wrapper.find("payload");
  const auto sig_it = wrapper.find("signature");
  if (payload_it == wrapper.end() || !payload_it->is_string() ||
      sig_it == wrapper.end() || !sig_it->is_string()) {
    return std::nullopt;
  }
  const auto& payload = payload_it->get_ref<const std::string&>();
  const auto& signature = sig_it->get_ref<const std::string&>();
  if (payload.empty() || payload.size() > kMaxEnvelopeJsonBytes ||
      !WithinJsonDepth(payload, 32)) {
    return std::nullopt;
  }
  if (!VerifyEd25519SignatureHex(payload, signature, public_key_hex)) {
    return std::nullopt;
  }
  try {
    const auto value = nlohmann::json::parse(payload);
    if (!value.is_object()) return std::nullopt;
    const auto schema_it = value.find("schema");
    if (schema_it == value.end() || !schema_it->is_number_integer() ||
        schema_it->get<int64_t>() != 1) {
      return std::nullopt;
    }
    PlatformUpdateArtifact artifact;
    artifact.platform = value.at("platform").get<std::string>();
    artifact.version = StripLeadingV(value.at("version").get<std::string>());
    artifact.filename = value.at("filename").get<std::string>();
    artifact.url = value.at("url").get<std::string>();
    artifact.sha256 = value.at("sha256").get<std::string>();
    if (!value.at("size").is_number_unsigned()) return std::nullopt;
    artifact.size = value.at("size").get<uint64_t>();
    if (artifact.platform != expected_platform ||
        !IsValidAppVersion(artifact.version) ||
        artifact.size == 0 || artifact.size > kMaxUpdateArtifactBytes) {
      return std::nullopt;
    }
    uint8_t digest_check[32];
    if (!DecodeLowerHex(artifact.sha256, digest_check, sizeof(digest_check))) {
      return std::nullopt;
    }
    if (!ValidExpectedPlatformFilename(expected_platform, artifact.version,
                                       artifact.filename) ||
        !ValidOfficialArtifactUrl(expected_platform, artifact.version,
                                  artifact.filename, artifact.url)) {
      return std::nullopt;
    }
    return artifact;
  } catch (const nlohmann::json::exception&) {
    return std::nullopt;
  }
}

struct ParsedVersion {
  std::vector<int> numbers;
  std::string date;
  bool has_patch = false;
  int patch = 0;
};

bool IsDigit(char c) {
  return std::isdigit(static_cast<unsigned char>(c)) != 0;
}

bool IsAlphaNumeric(char c) {
  return std::isalnum(static_cast<unsigned char>(c)) != 0;
}

bool IsAllDigits(const std::string& value) {
  if (value.empty()) {
    return false;
  }

  for (char c : value) {
    if (!IsDigit(c)) {
      return false;
    }
  }
  return true;
}

bool TryParseNonNegativeInt(const std::string& value, int* result) {
  if (!IsAllDigits(value)) {
    return false;
  }

  try {
    const long long parsed = std::stoll(value);
    if (parsed > std::numeric_limits<int>::max()) {
      return false;
    }
    *result = static_cast<int>(parsed);
    return true;
  } catch (...) {
    return false;
  }
}

bool TryParseInlinePatch(const std::string& value, int* result) {
  if (value.size() > kMaxInlinePatchDigits) {
    return false;
  }

  return TryParseNonNegativeInt(value, result);
}

size_t FindNumericStart(const std::string& version) {
  size_t start = 0;
  while (start < version.size() && !IsDigit(version[start])) {
    start++;
  }
  return start;
}

size_t FindNumericEnd(const std::string& version, size_t start) {
  size_t end = start;
  while (end < version.size() &&
         (IsDigit(version[end]) || version[end] == '.')) {
    end++;
  }
  return end;
}

bool HasDigitBoundary(const std::string& value, size_t pos, size_t len) {
  const bool before_ok = pos == 0 || !IsDigit(value[pos - 1]);
  const size_t end = pos + len;
  const bool after_ok = end >= value.size() || !IsDigit(value[end]);
  return before_ok && after_ok;
}

bool IsCompactDateAt(const std::string& value, size_t pos) {
  if (pos + 8 > value.size() || !HasDigitBoundary(value, pos, 8)) {
    return false;
  }

  for (size_t i = 0; i < 8; ++i) {
    if (!IsDigit(value[pos + i])) {
      return false;
    }
  }
  return true;
}

std::string CompactDateToIso(const std::string& compact_date) {
  return compact_date.substr(0, 4) + "-" + compact_date.substr(4, 2) + "-" +
         compact_date.substr(6, 2);
}

bool ExtractDateFromText(const std::string& value,
                         std::string* date,
                         size_t* date_end) {
  for (size_t i = 0; i < value.size(); ++i) {
    if (IsCompactDateAt(value, i)) {
      *date = CompactDateToIso(value.substr(i, 8));
      *date_end = i + 8;
      return true;
    }
  }

  return false;
}

ParsedVersion ParseVersion(const std::string& version) {
  const size_t numeric_start = FindNumericStart(version);
  const size_t numeric_end = FindNumericEnd(version, numeric_start);

  ParsedVersion parsed;
  parsed.numbers = SplitVersion(version.substr(numeric_start,
                                               numeric_end - numeric_start));

  const std::string suffix = version.substr(numeric_end);
  size_t pos = 0;
  while (pos < suffix.size()) {
    while (pos < suffix.size() && !IsAlphaNumeric(suffix[pos])) {
      pos++;
    }

    const size_t token_start = pos;
    while (pos < suffix.size() && IsAlphaNumeric(suffix[pos])) {
      pos++;
    }

    if (token_start == pos) {
      continue;
    }

    const std::string token = suffix.substr(token_start, pos - token_start);
    if (parsed.date.empty() && IsCompactDateAt(token, 0)) {
      parsed.date = CompactDateToIso(token);
      continue;
    }

    int patch = 0;
    if (!parsed.has_patch && TryParseInlinePatch(token, &patch)) {
      parsed.has_patch = true;
      parsed.patch = patch;
    }
  }

  return parsed;
}

int CompareNumericVersion(const std::vector<int>& current,
                          const std::vector<int>& latest) {
  std::vector<int> current_parts = current;
  std::vector<int> latest_parts = latest;
  const size_t len = std::max(current_parts.size(), latest_parts.size());
  current_parts.resize(len, 0);
  latest_parts.resize(len, 0);

  for (size_t i = 0; i < len; ++i) {
    if (latest_parts[i] > current_parts[i]) {
      return 1;
    }
    if (latest_parts[i] < current_parts[i]) {
      return -1;
    }
  }

  return 0;
}

bool ReadPatchField(const nlohmann::json& json, int* patch) {
  if (!json.contains("patch")) {
    return false;
  }

  const auto& patch_value = json["patch"];
  if (patch_value.is_number_unsigned()) {
    const auto parsed = patch_value.get<unsigned long long>();
    if (parsed > static_cast<unsigned long long>(std::numeric_limits<int>::max())) {
      return false;
    }
    *patch = static_cast<int>(parsed);
    return true;
  }
  if (patch_value.is_number_integer()) {
    const long long parsed = patch_value.get<long long>();
    if (parsed < 0 || parsed > std::numeric_limits<int>::max()) {
      return false;
    }
    *patch = static_cast<int>(parsed);
    return true;
  }

  if (patch_value.is_string()) {
    return TryParseNonNegativeInt(patch_value.get<std::string>(), patch);
  }

  return false;
}

}  // namespace

std::string ExtractNumericPart(const std::string& ver) {
  const size_t start = FindNumericStart(ver);
  const size_t end = FindNumericEnd(ver, start);
  return ver.substr(start, end - start);
}

std::vector<int> SplitVersion(const std::string& ver) {
  std::vector<int> nums;
  std::istringstream ss(ver);
  std::string token;
  while (std::getline(ss, token, '.')) {
    try {
      nums.push_back(std::stoi(token));
    } catch (...) {
      nums.push_back(0);
    }
  }
  return nums;
}

// extract date from version string (format: v1.2.3-20251113-abc
// or 1.2.3-20251113-abc)
std::string ExtractDateFromVersion(const std::string& version) {
  const size_t numeric_start = FindNumericStart(version);
  const size_t numeric_end = FindNumericEnd(version, numeric_start);
  const std::string suffix = version.substr(numeric_end);
  std::string date;
  size_t date_end = 0;
  if (ExtractDateFromText(suffix, &date, &date_end)) {
    return date;
  }
  return "";
}

// compare two dates in YYYY-MM-DD format
bool IsNewerDate(const std::string& date1, const std::string& date2) {
  if (date1.empty() || date2.empty()) return false;
  // simple string comparison works for ISO date format (YYYY-MM-DD)
  return date2 > date1;
}

bool IsNewerVersion(const std::string& current, const std::string& latest) {
  return IsNewerVersionWithMetadata(current, latest, "", -1);
}

bool IsNewerVersionWithMetadata(const std::string& current,
                                const std::string& latest,
                                const std::string& latest_date,
                                int latest_patch) {
  (void)latest_date;

  const ParsedVersion current_version = ParseVersion(current);
  const ParsedVersion latest_version = ParseVersion(latest);

  const int numeric_compare =
      CompareNumericVersion(current_version.numbers, latest_version.numbers);
  if (numeric_compare > 0) {
    return true;
  }
  if (numeric_compare < 0) {
    return false;
  }

  const bool metadata_has_patch = latest_patch >= 0;
  const bool latest_has_patch = metadata_has_patch || latest_version.has_patch;
  if (latest_has_patch || current_version.has_patch) {
    const int resolved_latest_patch =
        metadata_has_patch ? latest_patch
                           : (latest_version.has_patch ? latest_version.patch
                                                       : 0);
    const int resolved_current_patch =
        current_version.has_patch ? current_version.patch : 0;
    return resolved_latest_patch > resolved_current_patch;
  }

  return false;
}

std::optional<VersionInfo> ParseVersionInfo(const nlohmann::json& json) {
  if (!json.is_object()) {
    return std::nullopt;
  }
  const auto read_string = [&](const char* key) -> std::string {
    const auto it = json.find(key);
    return it != json.end() && it->is_string() ? it->get<std::string>()
                                             : std::string{};
  };
  VersionInfo info;
  info.version = read_string("latest_version");
  if (info.version.empty()) {
    info.version = read_string("version");
  }
  if (!info.version.empty() &&
      (info.version.front() == 'v' || info.version.front() == 'V')) {
    info.version.erase(0, 1);
  }
  // Invalid/missing version data is a failed check, never "up to date".
  const auto numeric_end = FindNumericEnd(info.version, 0);
  if (numeric_end == 0 || info.version[numeric_end - 1] == '.' ||
      (numeric_end < info.version.size() &&
       (numeric_end + 1 == info.version.size() ||
        (info.version[numeric_end] != '-' && info.version[numeric_end] != '+')))) {
    return std::nullopt;
  }
  std::istringstream parts(info.version.substr(0, numeric_end));
  std::string part;
  int number = 0;
  while (std::getline(parts, part, '.')) {
    if (!TryParseNonNegativeInt(part, &number)) {
      return std::nullopt;
    }
  }
  info.release_name = read_string("releaseName");
  info.release_notes = read_string("releaseNotes");
  info.release_date = read_string("releaseDate");
  ReadPatchField(json, &info.patch);
  return info;
}

std::string_view UpdateVerificationPublicKey() noexcept {
  return CROSSDESK_UPDATE_PUBLIC_KEY;
}

bool VerifyEd25519SignatureHex(std::string_view message,
                               std::string_view signature_hex,
                               std::string_view public_key_hex) {
  uint8_t sig[64];
  uint8_t pk[32];
  if (!DecodeLowerHex(signature_hex, sig, sizeof(sig)) ||
      !DecodeLowerHex(public_key_hex, pk, sizeof(pk))) {
    return false;
  }
  return VerifyEd25519Raw(reinterpret_cast<const uint8_t*>(message.data()),
                          message.size(), sig, pk);
}

std::optional<PlatformUpdateArtifact> VerifyPlatformUpdateEnvelope(
    std::string_view envelope_json,
    std::string_view public_key_hex,
    std::string_view expected_platform) {
  if (envelope_json.empty() || envelope_json.size() > kMaxEnvelopeJsonBytes ||
      !WithinJsonDepth(envelope_json, 32)) {
    return std::nullopt;
  }
  try {
    return VerifyEnvelopeObject(nlohmann::json::parse(envelope_json),
                                public_key_hex, expected_platform);
  } catch (const nlohmann::json::exception&) {
    return std::nullopt;
  }
}

std::optional<VersionInfo> ParseVersionInfoJSON(std::string_view json) {
  if (json.empty() || json.size() > kMaxManifestJsonBytes ||
      !WithinJsonDepth(json, 32)) {
    return std::nullopt;
  }
  try {
    return ParseVersionInfo(nlohmann::json::parse(json));
  } catch (const nlohmann::json::exception&) {
    return std::nullopt;
  }
}

bool IsValidAppVersion(const std::string& version) {
  return ParseVersionInfo(nlohmann::json{{"version", version}}).has_value();
}

std::optional<std::string> CheckPlatformAppUpdate(const std::string& current,
                                                 std::string_view json,
                                                 const std::string& platform) {
  return CheckPlatformAppUpdate(current, json, platform,
                                UpdateVerificationPublicKey());
}

std::optional<std::string> CheckPlatformAppUpdate(
    const std::string& current,
    std::string_view json,
    const std::string& platform,
    std::string_view public_key_hex) {
  if (!IsValidAppVersion(current) || platform.empty() ||
      json.empty() || json.size() > kMaxManifestJsonBytes ||
      !WithinJsonDepth(json, 32)) {
    return std::nullopt;
  }
  try {
    const auto manifest = nlohmann::json::parse(json);
    if (!manifest.is_object()) return std::nullopt;
    const auto& entry = manifest.at("downloads").at(platform);
    if (!entry.is_object()) return std::nullopt;
    const auto latest = ParseVersionInfo(entry);
    if (!latest) return std::nullopt;

    if (!public_key_hex.empty()) {
      const auto update_it = entry.find("update");
      if (update_it == entry.end() || !update_it->is_object()) {
        return std::nullopt;
      }
      const auto verified =
          VerifyEnvelopeObject(*update_it, public_key_hex, platform);
      if (!verified) return std::nullopt;
      if (verified->version != latest->version) return std::nullopt;
      if (const auto it = entry.find("filename");
          it != entry.end() && (!it->is_string() || *it != verified->filename)) {
        return std::nullopt;
      }
      if (const auto it = entry.find("url");
          it != entry.end() && (!it->is_string() || *it != verified->url)) {
        return std::nullopt;
      }
      if (const auto it = entry.find("sha256");
          it != entry.end() && (!it->is_string() || *it != verified->sha256)) {
        return std::nullopt;
      }
      if (const auto it = entry.find("size");
          it != entry.end() &&
          (!it->is_number_unsigned() || it->get<uint64_t>() != verified->size)) {
        return std::nullopt;
      }
    } else if (const auto update_it = entry.find("update");
               update_it != entry.end()) {
      if (!update_it->is_object()) return std::nullopt;
      const auto payload_it = update_it->find("payload");
      const auto sig_it = update_it->find("signature");
      uint8_t sig_check[64];
      if (payload_it == update_it->end() || !payload_it->is_string() ||
          sig_it == update_it->end() || !sig_it->is_string() ||
          !DecodeLowerHex(sig_it->get_ref<const std::string&>(), sig_check,
                          sizeof(sig_check))) {
        return std::nullopt;
      }
      const auto& payload = payload_it->get_ref<const std::string&>();
      if (payload.empty() || payload.size() > kMaxEnvelopeJsonBytes ||
          !WithinJsonDepth(payload, 32)) {
        return std::nullopt;
      }
    }

    return AvailableAppUpdate(current, *latest).value_or("");
  } catch (const nlohmann::json::exception&) {
    return std::nullopt;
  }
}

std::optional<std::string> AvailableAppUpdate(const std::string& current,
                                             const VersionInfo& latest) {
  if (!IsValidAppVersion(latest.version) ||
      (IsValidAppVersion(current) &&
       !IsNewerVersionWithMetadata(current, latest.version,
                                   latest.release_date, latest.patch))) {
    return std::nullopt;
  }
  // Include the effective patch even when it exists only in release metadata.
  // Build dates and hashes do not participate in release ordering.
  const auto parsed = ParseVersion(latest.version);
  std::string label = ExtractNumericPart(latest.version);
  const int patch = latest.patch >= 0 ? latest.patch : parsed.patch;
  if (patch > 0) label += "-" + std::to_string(patch);
  return label;
}

}  // namespace crossdesk
