#include "fec_decoder.h"

#include <cstdlib>
#include <cstring>

#include "rs_simd_lockfree.h"

namespace minirtc {
struct FecDecoder::State {
  size_t k = 0;
  size_t size = 0;
  size_t received = 0;
  size_t repairs = 0;
  bool complete = false;
  bool failed = false;
  FecSymbols symbols;
  std::vector<bool> seen;
};

FecDecoder::FecDecoder() = default;
FecDecoder::~FecDecoder() = default;
int FecDecoder::Release() {
  state_.reset();
  return 0;
}

bool FecDecoder::Reset(size_t k, size_t repairs, size_t size) {
  if (!k || k > FecEncoder::kMaxSymbols ||
      repairs > FecEncoder::kMaxSymbols - k || !size ||
      size > FecEncoder::kMaxSymbolSize) {
    Release();
    return false;
  }
  // Reuse owned symbol storage across blocks with zero locks or external state.
  std::unique_ptr<State> state =
      state_ ? std::move(state_) : std::make_unique<State>();
  state->k = k;
  state->size = size;
  state->repairs = repairs;
  state->received = 0;
  state->complete = state->failed = false;
  state->symbols.resize(k + repairs);
  for (auto& symbol : state->symbols) symbol.assign(size, 0);
  state->seen.assign(k + repairs, false);
  state_ = std::move(state);
  return true;
}

FecDecoder::Result FecDecoder::AddSymbol(size_t id, const uint8_t* data,
                                         size_t size) {
  if (!state_ || !data || id >= state_->symbols.size() || size != state_->size)
    return Result::kInvalid;
  auto& s = *state_;
  if (s.failed) return Result::kError;
  if (s.seen[id])
    return std::memcmp(s.symbols[id].data(), data, size) == 0
               ? Result::kDuplicate
               : Result::kInvalid;
  if (s.complete) return Result::kComplete;
  std::memcpy(s.symbols[id].data(), data, size);
  s.seen[id] = true;
  ++s.received;
  if (s.received >= s.k) {
    if (s.repairs == 0) {
      s.complete = (s.received == s.k);
    } else {
      s.complete = rs_simd::Decode(s.k, s.repairs, s.size, s.seen, &s.symbols,
                                   rs_simd::MatrixType::kOpenFecVandermonde);
      if (!s.complete) {
        s.failed = true;
        return Result::kError;
      }
    }
  }
  return s.complete ? Result::kComplete : Result::kAccepted;
}

bool FecDecoder::Complete() const { return state_ && state_->complete; }
const FecSymbols& FecDecoder::Symbols() const {
  static const FecSymbols empty;
  return state_ ? state_->symbols : empty;
}
int FecDecoder::ResetParams(unsigned int k) {
  if (!k || k > FecEncoder::kMaxSymbols) {
    Release();
    return -1;
  }
  return Reset(k, k * 1000 / 667 - k, 1400) ? 0 : -1;
}
uint8_t** FecDecoder::DecodeWithNewSymbol(const char* symbol, unsigned int id) {
  if (AddSymbol(id, reinterpret_cast<const uint8_t*>(symbol), 1400) !=
      Result::kComplete)
    return nullptr;
  auto** packets =
      static_cast<uint8_t**>(std::calloc(state_->k, sizeof(uint8_t*)));
  if (!packets) return nullptr;
  for (size_t i = 0; i < state_->k; ++i) packets[i] = state_->symbols[i].data();
  return packets;
}
int FecDecoder::ReleaseSourcePackets(uint8_t** packets) {
  std::free(packets);
  return 0;
}
}  // namespace minirtc
