#include "rs_small.h"

#include "rs_simd_lockfree.h"

namespace minirtc {

bool SupportsSmallRs(size_t k, size_t r) {
  return k > 0 && k <= kRsSmallMaxSources && r > 0 && r <= kRsSmallMaxRepairs;
}

bool EncodeSmallRs(const FecSymbols& sources, size_t r, FecSymbols* repairs) {
  if (!SupportsSmallRs(sources.size(), r)) return false;
  return rs_simd::Encode(sources, r, repairs,
                         rs_simd::MatrixType::kOpenFecVandermonde);
}

bool DecodeSmallRs(size_t k, size_t r, size_t size,
                   const std::vector<bool>& seen, FecSymbols* symbols) {
  if (!SupportsSmallRs(k, r)) return false;
  return rs_simd::Decode(k, r, size, seen, symbols,
                         rs_simd::MatrixType::kOpenFecVandermonde);
}

}  // namespace minirtc
