/*
 * @Author: DI JUNKUN
 * @Date: 2026-11-30
 * Copyright (c) 2026 by DI JUNKUN, All Rights Reserved.
 */

#ifndef _AV1_TEMPORAL_UNIT_H_
#define _AV1_TEMPORAL_UNIT_H_

#include <cstddef>
#include <cstdint>
#include <vector>

namespace minirtc {

// Negotiated AV1 Main profile (8-bit or 10-bit 4:2:0) in low-overhead OBU format.
struct Av1Sequence {
  std::vector<uint8_t> obu;
  std::vector<uint8_t> ConfigurationRecord() const;
  int level_index = 0;
  bool high_tier = false;
  bool high_bitdepth = false;
  uint8_t chroma_position = 0;
  int width = 0;
  int height = 0;
  bool reduced_header = false;
  bool color_range_full = false;
  uint8_t color_primaries = 2;
  uint8_t color_transfer = 2;
  uint8_t color_matrix = 2;
};

struct Av1TemporalUnit {
  bool has_sequence = false;
  bool sequence_changed = false;
  bool has_picture = false;
  bool key_frame = false;
};

// Retain the sequence for subsequent frames. Only commit it after validating
// the complete input, including any trailing OBU sizes.
bool ReadAv1TemporalUnit(const uint8_t* data, size_t size, Av1Sequence& sequence,
                         Av1TemporalUnit& unit);

}  // namespace minirtc

#endif
