/*
 * @Author: DI JUNKUN
 * @Date: 2025-09-25
 * Copyright (c) 2023 by DI JUNKUN, All Rights Reserved.
 */

#ifndef _RS_SMALL_H_
#define _RS_SMALL_H_

#include "fec_encoder.h"

namespace minirtc {
// Bounded fast path alias backed by the lock-free SIMD GF(2^8) RS engine using
// the OpenFEC-compatible systematic Vandermonde matrix (100% byte-identical to
// v1.7.14 rs-v1). Supports up to k <= 128, r <= 64 with zero global locking.
constexpr size_t kRsSmallMaxSources = 128;
constexpr size_t kRsSmallMaxRepairs = 64;
bool SupportsSmallRs(size_t k, size_t r);
// Internal entry points: sizes/IDs/ownership have been validated by the owning
// FecEncoder/FecDecoder wrapper. No caller memory is retained in the cache.
bool EncodeSmallRs(const FecSymbols& sources, size_t r, FecSymbols* repairs);
bool DecodeSmallRs(size_t k, size_t r, size_t size,
                   const std::vector<bool>& seen, FecSymbols* symbols);
}  // namespace minirtc
#endif
