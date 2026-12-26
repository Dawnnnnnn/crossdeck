#include "video_toolbox_decoder.h"
#include <CoreMedia/CoreMedia.h>
#include <TargetConditionals.h>
#include <VideoToolbox/VideoToolbox.h>
#include <arpa/inet.h>
#include <algorithm>
#include <array>
#include <atomic>
#include <climits>
#include <condition_variable>
#include <cstring>
#include <memory>
#include <mutex>
#include <string>
#include <unordered_map>
#include <vector>
#include "av1_temporal_unit.h"
#include "dav1d/dav1d_av1_decoder.h"
#include "h26x_bitstream.h"
#include "minirtc_types.h"
#include "native_video_frame.h"
#include "cv_pixel_buffer_frame.h"

// #define SAVE_DECODED_NV12_STREAM
// #define SAVE_RECEIVED_H264_STREAM

namespace minirtc {
namespace {

struct NaluUnit {
  const uint8_t* data;
  size_t size;
};

enum ParameterKind { kVps, kSps, kPps };

struct ParameterSet {
  uint32_t parent_id;
  std::vector<uint8_t> bytes;
};
using ParameterSetRef = std::shared_ptr<const ParameterSet>;
using PictureParameterSets = std::array<ParameterSetRef, 3>;

bool ReadParameterIds(h26x::BitReader& bits, bool hevc, ParameterKind kind,
                      uint32_t& id, uint32_t& parent) {
  if (kind == kVps) return bits.ReadBits(4, &id);
  if (kind == kPps) {
    return bits.ReadUnsignedGolomb(&id) && id <= (hevc ? 63u : 255u) &&
           bits.ReadUnsignedGolomb(&parent) && parent <= (hevc ? 15u : 31u);
  }
  if (hevc) {
    uint32_t sub_layers;
    if (!bits.ReadBits(4, &parent) || !bits.ReadBits(3, &sub_layers) ||
        !bits.SkipBits(1) || !h26x::SkipHevcProfileTierLevel(bits, sub_layers)) return false;
  } else if (!bits.SkipBits(24)) {
    return false;
  }
  return bits.ReadUnsignedGolomb(&id) && id <= (hevc ? 15u : 31u);
}

bool ReadSlicePpsId(NaluUnit nalu, bool hevc, unsigned type, uint32_t& pps_id) {
  const size_t header = hevc ? 2 : 1;
  // Only the first few header fields precede the PPS ID. Avoid unescaping
  // the whole slice, which can be several megabytes for a desktop keyframe.
  const size_t prefix_size = std::min<size_t>(nalu.size - header, 32);
  const auto rbsp = h26x::ParseRbsp(nalu.data + header, prefix_size);
  h26x::BitReader bits(rbsp.data(), rbsp.size());
  if (hevc) {
    if (!bits.SkipBits(type >= 16 && type <= 23 ? 2 : 1)) return false;
  } else {
    uint32_t first_mb, slice_type;
    if (!bits.ReadUnsignedGolomb(&first_mb) || !bits.ReadUnsignedGolomb(&slice_type)) return false;
  }
  return bits.ReadUnsignedGolomb(&pps_id);
}

enum class Recovery { None, Backlog, DecodeError, FormatChanged };

const char* RecoveryName(Recovery reason) {
  switch (reason) {
    case Recovery::None: return "initial";
    case Recovery::Backlog: return "backlog_recovery";
    case Recovery::DecodeError: return "decode_error";
    case Recovery::FormatChanged: return "format_changed";
  }
}

bool IsDecoderSessionMalfunction(OSStatus status) {
  return status == kVTVideoDecoderMalfunctionErr ||
         status == kVTSessionMalfunctionErr ||
         status == kVTInvalidSessionErr ||
         status == kVTVideoDecoderRemovedErr ||
         status == kVTVideoDecoderNotAvailableNowErr ||
         status == kVTVideoDecoderCallbackMessagingErr;
}

// kVTDecodeInfo_FrameInterrupted (1UL << 4) was added in the macOS 26 / iOS 26
// VideoToolbox SDK (VTErrors.h). Define the matching bitmask when building
// against older SDKs (e.g. macOS 15) while preserving runtime handling on
// macOS 26+.
#if (defined(__MAC_26_0) && defined(__MAC_OS_X_VERSION_MAX_ALLOWED) && \
     __MAC_OS_X_VERSION_MAX_ALLOWED >= __MAC_26_0) || \
    (defined(__IPHONE_26_0) && defined(__IPHONE_OS_VERSION_MAX_ALLOWED) && \
     __IPHONE_OS_VERSION_MAX_ALLOWED >= __IPHONE_26_0)
constexpr VTDecodeInfoFlags kVtDecodeInfoFrameInterrupted =
    kVTDecodeInfo_FrameInterrupted;
#else
constexpr VTDecodeInfoFlags kVtDecodeInfoFrameInterrupted = 1UL << 4;
#endif

bool IsUsingHardwareAcceleratedDecoder(
    [[maybe_unused]] VTDecompressionSessionRef session) {
  if (!session) return false;
#if TARGET_OS_OSX
  CFTypeRef using_hw = nullptr;
  const OSStatus status = VTSessionCopyProperty(
      session,
      kVTDecompressionPropertyKey_UsingHardwareAcceleratedVideoDecoder,
      kCFAllocatorDefault, &using_hw);
  const bool result = (status == noErr && using_hw == kCFBooleanTrue);
  if (using_hw) CFRelease(using_hw);
  return result;
#elif TARGET_OS_IOS && __IPHONE_OS_VERSION_MAX_ALLOWED >= 170000
  if (@available(iOS 17.0, *)) {
    CFTypeRef using_hw = nullptr;
    const OSStatus status = VTSessionCopyProperty(
        session,
        kVTDecompressionPropertyKey_UsingHardwareAcceleratedVideoDecoder,
        kCFAllocatorDefault, &using_hw);
    const bool result = (status == noErr && using_hw == kCFBooleanTrue);
    if (using_hw) CFRelease(using_hw);
    return result;
  }
  return false;
#else
  return false;
#endif
}

std::vector<NaluUnit> ExtractNalUnits(const uint8_t* buffer, size_t size) {
  std::vector<NaluUnit> nalus;

  size_t payload = size;
  for (size_t i = 0; i + 2 < size;) {
    if (buffer[i] || buffer[i + 1]) {
      ++i;
      continue;
    }
    size_t prefix = 0;
    if (buffer[i + 2] == 1) {
      prefix = 3;
    } else if (buffer[i + 2] == 0 && i + 3 < size && buffer[i + 3] == 1) {
      prefix = 4;
    } else {
      ++i;
      continue;
    }
    if (i > payload) nalus.push_back({buffer + payload, i - payload});
    i += prefix;
    payload = i;
  }
  if (payload < size) nalus.push_back({buffer + payload, size - payload});
  return nalus;
}

// Minimal ITU-T H.265 Main 4:4:4 (RExt, 8-bit, 128x128, BT.709 full-range)
// parameter sets for probing real VideoToolbox HEVC 4:4:4 hardware decode.
constexpr uint8_t kProbeHevc444Vps[] = {
    0x40, 0x01, 0x0C, 0x01, 0xFF, 0xFF, 0x04, 0x08, 0x00, 0x00, 0x03,
    0x00, 0xBE, 0x08, 0x00, 0x00, 0x03, 0x00, 0x00, 0x78, 0x2C, 0x09};
constexpr uint8_t kProbeHevc444Sps[] = {
    0x42, 0x01, 0x01, 0x04, 0x08, 0x00, 0x00, 0x03, 0x00, 0xBE, 0x08,
    0x00, 0x00, 0x03, 0x00, 0x00, 0x78, 0x90, 0x02, 0x04, 0x04, 0x0B,
    0x29, 0x72, 0x49, 0x84, 0x4D, 0xC0, 0x40, 0x40, 0x40, 0x20};
constexpr uint8_t kProbeHevc444Pps[] = {0x44, 0x01, 0xC0, 0x71, 0x81, 0x12};

// Minimal ITU-T H.265 Main 10 (10-bit 4:2:0, 128x128, BT.2020 + ST.2084 PQ)
// parameter sets for probing real VideoToolbox HEVC Main10 hardware decode.
constexpr uint8_t kProbeHevc10BitVps[] = {
    0x40, 0x01, 0x0C, 0x01, 0xFF, 0xFF, 0x02, 0x20, 0x00, 0x00, 0x03, 0x00,
    0xB0, 0x00, 0x00, 0x03, 0x00, 0x00, 0x03, 0x00, 0x78, 0x2C, 0x09};
constexpr uint8_t kProbeHevc10BitSps[] = {
    0x42, 0x01, 0x01, 0x02, 0x20, 0x00, 0x00, 0x03, 0x00, 0xB0, 0x00,
    0x00, 0x03, 0x00, 0x00, 0x03, 0x00, 0x78, 0xA0, 0x10, 0x20, 0x20,
    0x4D, 0x94, 0xB9, 0x24, 0xCA, 0x66, 0xA1, 0x22, 0x01, 0x20, 0x10};
constexpr uint8_t kProbeHevc10BitPps[] = {0x44, 0x01, 0xC0, 0x38, 0xC0, 0x08};

inline uint32_t PackVideoColor(const VideoColorInfo& color) {
  return static_cast<uint32_t>(color.matrix) |
         (static_cast<uint32_t>(color.range) << 8) |
         (static_cast<uint32_t>(color.transfer) << 16) |
         (static_cast<uint32_t>(color.bit_depth) << 24);
}

inline VideoColorInfo UnpackVideoColor(uint32_t packed) {
  VideoColorInfo color{};
  color.matrix = static_cast<MiniRtcColorMatrix>(packed & 0xFFu);
  color.range = static_cast<MiniRtcColorRange>((packed >> 8) & 0xFFu);
  color.transfer = static_cast<MiniRtcColorTransfer>((packed >> 16) & 0xFFu);
  const uint8_t depth = static_cast<uint8_t>((packed >> 24) & 0xFFu);
  color.bit_depth = depth == MiniRtcVideoBitDepth10
                        ? static_cast<MiniRtcVideoBitDepth>(MiniRtcVideoBitDepth10)
                        : static_cast<MiniRtcVideoBitDepth>(MiniRtcVideoBitDepth8);
  return color;
}

std::string FourCcString(OSType code) {
  char buf[5] = {
      static_cast<char>((code >> 24) & 0xFFu),
      static_cast<char>((code >> 16) & 0xFFu),
      static_cast<char>((code >> 8) & 0xFFu),
      static_cast<char>(code & 0xFFu),
      '\0',
  };
  return std::string(buf);
}

bool IsFormatFullRange(CMVideoFormatDescriptionRef desc) {
  if (!desc) return false;
  CFPropertyListRef value = CMFormatDescriptionGetExtension(
      desc, kCMFormatDescriptionExtension_FullRangeVideo);
  return value == kCFBooleanTrue;
}

MiniRtcColorMatrix ResolveFormatColorMatrix(CMVideoFormatDescriptionRef desc) {
  if (!desc) return static_cast<MiniRtcColorMatrix>(MiniRtcColorMatrixBt601);
  CFPropertyListRef matrix = CMFormatDescriptionGetExtension(
      desc, kCMFormatDescriptionExtension_YCbCrMatrix);
  if (matrix) {
    if (CFEqual(matrix, CFSTR("ITU_R_2020"))) {
      return static_cast<MiniRtcColorMatrix>(MiniRtcColorMatrixBt2020);
    }
    if (CFEqual(matrix, kCMFormatDescriptionYCbCrMatrix_ITU_R_709_2)) {
      return static_cast<MiniRtcColorMatrix>(MiniRtcColorMatrixBt709);
    }
    if (CFEqual(matrix, kCMFormatDescriptionYCbCrMatrix_ITU_R_601_4)) {
      return static_cast<MiniRtcColorMatrix>(MiniRtcColorMatrixBt601);
    }
  }
  const CMVideoDimensions dims = CMVideoFormatDescriptionGetDimensions(desc);
  if (dims.width >= 1280 || dims.height >= 720) {
    return static_cast<MiniRtcColorMatrix>(MiniRtcColorMatrixBt709);
  }
  return static_cast<MiniRtcColorMatrix>(MiniRtcColorMatrixBt601);
}

OSStatus TryCreateDecompressionSession(CMVideoFormatDescriptionRef format_desc,
                                       OSType pixel_format,
                                       [[maybe_unused]] bool require_hardware,
                                       VTDecompressionSessionRef* out_session) {
  if (!format_desc || !out_session) return paramErr;
  *out_session = nullptr;

  CFMutableDictionaryRef decoder_spec = CFDictionaryCreateMutable(
      kCFAllocatorDefault, 1, &kCFTypeDictionaryKeyCallBacks,
      &kCFTypeDictionaryValueCallBacks);
  // Leave the simulator free to select its available software decoder.
#if TARGET_OS_IOS && !TARGET_OS_SIMULATOR
  if (@available(iOS 17.0, *)) {
    CFDictionarySetValue(
        decoder_spec,
        require_hardware
            ? kVTVideoDecoderSpecification_RequireHardwareAcceleratedVideoDecoder
            : kVTVideoDecoderSpecification_EnableHardwareAcceleratedVideoDecoder,
        kCFBooleanTrue);
  }
#elif !TARGET_OS_IOS
  CFDictionarySetValue(
      decoder_spec,
      require_hardware
          ? kVTVideoDecoderSpecification_RequireHardwareAcceleratedVideoDecoder
          : kVTVideoDecoderSpecification_EnableHardwareAcceleratedVideoDecoder,
      kCFBooleanTrue);
#endif

  CFMutableDictionaryRef output_attributes = CFDictionaryCreateMutable(
      kCFAllocatorDefault, 3, &kCFTypeDictionaryKeyCallBacks,
      &kCFTypeDictionaryValueCallBacks);
  int32_t fmt = static_cast<int32_t>(pixel_format);
  CFNumberRef pixel_format_number =
      CFNumberCreate(kCFAllocatorDefault, kCFNumberSInt32Type, &fmt);
  CFDictionarySetValue(output_attributes, kCVPixelBufferPixelFormatTypeKey,
                       pixel_format_number);
  CFDictionarySetValue(output_attributes, kCVPixelBufferMetalCompatibilityKey,
                       kCFBooleanTrue);
  CFDictionaryRef io_surface_properties = CFDictionaryCreate(
      kCFAllocatorDefault, nullptr, nullptr, 0,
      &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
  CFDictionarySetValue(output_attributes, kCVPixelBufferIOSurfacePropertiesKey,
                       io_surface_properties);

  const OSStatus status = VTDecompressionSessionCreate(
      nullptr, format_desc, decoder_spec, output_attributes, nullptr,
      out_session);
  CFRelease(io_surface_properties);
  CFRelease(pixel_format_number);
  CFRelease(output_attributes);
  CFRelease(decoder_spec);
  return status;
}

void FreeOwnedVectorBlock(void* refcon, void* /*memory_block*/,
                          size_t /*size_in_bytes*/) {
  delete static_cast<std::vector<uint8_t>*>(refcon);
}

void FreeOwnedReceivedFrameBlock(void* refcon, void* /*memory_block*/,
                                 size_t /*size_in_bytes*/) {
  delete static_cast<ReceivedFrame*>(refcon);
}

OSStatus CreateZeroCopyVectorBlockBuffer(
    std::unique_ptr<std::vector<uint8_t>>& payload,
    CMBlockBufferRef* out_buffer) {
  if (!payload || payload->empty() || !out_buffer) return paramErr;
  CMBlockBufferCustomBlockSource block_source{};
  block_source.version = kCMBlockBufferCustomBlockSourceVersion;
  block_source.FreeBlock = &FreeOwnedVectorBlock;
  block_source.refCon = payload.get();
  const OSStatus status = CMBlockBufferCreateWithMemoryBlock(
      kCFAllocatorDefault, payload->data(), payload->size(), kCFAllocatorNull,
      &block_source, 0, payload->size(), 0, out_buffer);
  if (status == kCMBlockBufferNoErr) {
    payload.release();
  }
  return status;
}

OSStatus CreateZeroCopyReceivedFrameBlockBuffer(
    std::unique_ptr<ReceivedFrame>& frame, CMBlockBufferRef* out_buffer) {
  if (!frame || !frame->Buffer() || !frame->Size() || !out_buffer) {
    return paramErr;
  }
  CMBlockBufferCustomBlockSource block_source{};
  block_source.version = kCMBlockBufferCustomBlockSourceVersion;
  block_source.FreeBlock = &FreeOwnedReceivedFrameBlock;
  block_source.refCon = frame.get();
  const OSStatus status = CMBlockBufferCreateWithMemoryBlock(
      kCFAllocatorDefault, const_cast<uint8_t*>(frame->Buffer()), frame->Size(),
      kCFAllocatorNull, &block_source, 0, frame->Size(), 0, out_buffer);
  if (status == kCMBlockBufferNoErr) {
    frame.release();
  }
  return status;
}

OSStatus CreateAv1Description(const Av1Sequence& sequence,
                              CMVideoFormatDescriptionRef* description) {
  const auto record = sequence.ConfigurationRecord();
  CFDataRef data = CFDataCreate(nullptr, record.data(), record.size());
  if (!data) return kVTAllocationFailedErr;
  const void* atom_key = CFSTR("av1C");
  const void* atom_value = data;
  CFDictionaryRef atoms = CFDictionaryCreate(nullptr, &atom_key, &atom_value, 1,
      &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
  CFRelease(data);
  if (!atoms) return kVTAllocationFailedErr;
  const void* key = kCMFormatDescriptionExtension_SampleDescriptionExtensionAtoms;
  const void* value = atoms;
  CFDictionaryRef extensions = CFDictionaryCreate(nullptr, &key, &value, 1,
      &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
  CFRelease(atoms);
  if (!extensions) return kVTAllocationFailedErr;
  OSStatus status = CMVideoFormatDescriptionCreate(nullptr, kCMVideoCodecType_AV1,
      sequence.width, sequence.height, extensions, description);
  CFRelease(extensions);
  return status;
}

}  // namespace

class VideoToolboxDecoder::Impl {
 public:
  Impl(std::shared_ptr<SystemClock> clock, bool native_video_output, VideoCodecType codec);
  ~Impl();

  void RecoverAtKeyFrame() { callback_state_->RequestRecovery(Recovery::Backlog); }
  int Init();
  int Decode(std::unique_ptr<ReceivedFrame> frame,
             std::function<void(const DecodedFrame*)> on_decoded_cb);
  std::string GetDecoderName() const;

 private:
  struct FrameTimestamps {
    int64_t captured_us = 0;
    int64_t received_us = 0;
    uint64_t generation = 0;
    std::function<void(const DecodedFrame*)> on_decoded;
  };

  // Shared ownership with per-frame VideoToolbox output-handler blocks so late
  // async callbacks from invalidated sessions never dereference Impl*.
  struct CallbackState {
    CallbackState(std::shared_ptr<SystemClock> clock_in, bool native_output,
                  bool is_av1)
        : clock(std::move(clock_in)),
          native_video_output(native_output),
          av1(is_av1) {}

    void RequestRecovery(Recovery reason) {
      Recovery expected = Recovery::None;
      recovery.compare_exchange_strong(expected, reason);
    }

    void FinishActiveCallback() {
      std::lock_guard lock(mutex);
      if (active_callbacks > 0) {
        --active_callbacks;
      }
      if (active_callbacks == 0) {
        cv.notify_all();
      }
    }

    std::shared_ptr<SystemClock> clock;
    const bool native_video_output;
    const bool av1;
    std::atomic<bool> decode_failed{false};
    std::atomic<uint64_t> decoded_frame_count{0};
    std::atomic<uint64_t> session_generation{0};
    std::atomic<Recovery> recovery{Recovery::None};
    std::atomic<uint32_t> packed_stream_color{0};
    std::mutex mutex;
    std::condition_variable cv;
    std::unordered_map<uintptr_t, FrameTimestamps> pending_timestamps;
    size_t active_callbacks = 0;
    bool shutting_down = false;
#ifdef SAVE_DECODED_NV12_STREAM
    FILE* file_nv12 = nullptr;
#endif
  };

  void CloseSession(bool wait_for_frames);
  bool CreateSession();
  bool StoreParameterSet(ParameterKind kind, NaluUnit nalu);
  bool UpdateH26xFormat(const PictureParameterSets& sets);
  bool PrepareNalus(const uint8_t* data, size_t size,
                    std::vector<uint8_t>& sample_data, bool& is_keyframe,
                    PictureParameterSets& picture_sets);
  int UseSoftware(std::unique_ptr<ReceivedFrame> frame,
                  std::function<void(const DecodedFrame*)> callback, bool key);
  static void HandleDecodeOutput(const std::shared_ptr<CallbackState>& state,
                                 uintptr_t frame_id, OSStatus status,
                                 VTDecodeInfoFlags info_flags,
                                 CVImageBufferRef image_buffer);

 private:
  std::shared_ptr<SystemClock> clock_;
  const bool native_video_output_;
  const bool hevc_;
  const bool av1_;
  std::shared_ptr<CallbackState> callback_state_;
  Av1Sequence av1_sequence_;
  std::shared_ptr<Dav1dAv1Decoder> fallback_;
  std::atomic<uint64_t> submitted_frame_count_{0};
  uintptr_t next_frame_id_ = 0;

  VTDecompressionSessionRef decompression_session_;
  CMVideoFormatDescriptionRef format_desc_;
  std::atomic<bool> stream_is_444_{false};
  std::atomic<bool> stream_is_10bit_{false};
  bool stream_full_range_ = false;
  std::array<std::unordered_map<uint32_t, ParameterSetRef>, 3> parameter_sets_;
  PictureParameterSets format_sets_{};

  FILE* file_h264_ = nullptr;
  std::string h264_file_name_;
  std::string nv12_file_name_;
};

VideoToolboxDecoder::Impl::Impl(std::shared_ptr<SystemClock> clock,
                               bool native_video_output, VideoCodecType codec)
    : clock_(std::move(clock)),
      native_video_output_(native_video_output),
      hevc_(codec == VideoCodecType::H265),
      av1_(codec == VideoCodecType::AV1),
      callback_state_(std::make_shared<CallbackState>(
          clock_, native_video_output, codec == VideoCodecType::AV1)),
      decompression_session_(nullptr),
      format_desc_(nullptr) {}

VideoToolboxDecoder::Impl::~Impl() {
  std::unordered_map<uintptr_t, FrameTimestamps> abandoned;
  {
    std::lock_guard lock(callback_state_->mutex);
    callback_state_->shutting_down = true;
    callback_state_->session_generation.fetch_add(1);
    abandoned.swap(callback_state_->pending_timestamps);
  }
  abandoned.clear();
  CloseSession(true);
  {
    std::unique_lock lock(callback_state_->mutex);
    callback_state_->cv.wait(
        lock, [this] { return callback_state_->active_callbacks == 0; });
  }
  if (format_desc_) CFRelease(format_desc_);

#ifdef SAVE_DECODED_NV12_STREAM
  if (callback_state_->file_nv12) {
    fflush(callback_state_->file_nv12);
    fclose(callback_state_->file_nv12);
    callback_state_->file_nv12 = nullptr;
  }
#endif

#ifdef SAVE_RECEIVED_H264_STREAM
  if (file_h264_) {
    fflush(file_h264_);
    file_h264_ = nullptr;
  }
#endif
}

int VideoToolboxDecoder::Impl::Init() {
#if defined(SAVE_DECODED_NV12_STREAM) || defined(SAVE_RECEIVED_H264_STREAM)
#if defined(MINIRTC_IOS)
  std::string log_dir = std::string(getenv("TMPDIR")) + "/CrossDesk/";
#else
  std::string log_dir = std::string(getenv("HOME")) + "/Library/Logs/CrossDesk/";
  // Create directory if not exists
  std::string mkdir_cmd = "mkdir -p " + log_dir;
  system(mkdir_cmd.c_str());
#endif
#endif

#ifdef SAVE_DECODED_NV12_STREAM
  nv12_file_name_ =
      log_dir + "decoded_nv12_stream_" + std::to_string(reinterpret_cast<uintptr_t>(this)) + ".yuv";
  callback_state_->file_nv12 = fopen(nv12_file_name_.c_str(), "w+b");
  if (!callback_state_->file_nv12) {
    LOG_WARN("Fail to open {}", nv12_file_name_.c_str());
  }
#endif

#ifdef SAVE_RECEIVED_H264_STREAM
  if (!hevc_ && !av1_) {
    h264_file_name_ =
        log_dir + "received_h264_stream_" + std::to_string(reinterpret_cast<uintptr_t>(this)) + ".h264";
    file_h264_ = fopen(h264_file_name_.c_str(), "w+b");
    if (!file_h264_) {
      LOG_WARN("Fail to open {}", h264_file_name_.c_str());
    }
  }
#endif
  return 0;
}

int VideoToolboxDecoder::Impl::Decode(
    std::unique_ptr<ReceivedFrame> received_frame,
    std::function<void(const DecodedFrame*)> on_receive_decoded_frame) {
  if (!received_frame) {
    LOG_ERROR("Received frame is null");
    return -1;
  }

  const uint8_t* data = received_frame->Buffer();
  size_t size = received_frame->Size();
  const int64_t captured_us = received_frame->CapturedTimestamp();
  const int64_t received_us = received_frame->ReceivedTimestamp();

#ifdef SAVE_RECEIVED_H264_STREAM
  if (file_h264_) {
    fwrite((unsigned char*)data, 1, size, file_h264_);
  }
#endif

  if (!data || !size) return -1;
  bool is_keyframe = false;
  std::unique_ptr<std::vector<uint8_t>> avcc_payload;
  if (av1_) {
    if (auto fallback = std::atomic_load(&fallback_))
      return fallback->Decode(std::move(received_frame), std::move(on_receive_decoded_frame));
    Av1TemporalUnit unit;
    if (!ReadAv1TemporalUnit(data, size, av1_sequence_, unit)) return -1;
    if (unit.sequence_changed) {
      stream_is_10bit_.store(av1_sequence_.high_bitdepth, std::memory_order_relaxed);
      stream_full_range_ = av1_sequence_.color_range_full;
      const VideoColorInfo seq_color = VideoColorInfo::FromH273(
          av1_sequence_.color_range_full, av1_sequence_.color_primaries,
          av1_sequence_.color_transfer, av1_sequence_.color_matrix,
          av1_sequence_.high_bitdepth);
      callback_state_->packed_stream_color.store(PackVideoColor(seq_color),
                                                 std::memory_order_release);
      if (decompression_session_) {
        callback_state_->RequestRecovery(Recovery::FormatChanged);
      }
    }
    if (!unit.has_picture) return 0;
    is_keyframe = unit.key_frame;
    if (callback_state_->decode_failed.load())
      return UseSoftware(std::move(received_frame), std::move(on_receive_decoded_frame), is_keyframe);
  } else {
    PictureParameterSets sets{};
    avcc_payload = std::make_unique<std::vector<uint8_t>>();
    if (!PrepareNalus(data, size, *avcc_payload, is_keyframe, sets)) return -1;
    if (!sets[kPps] || avcc_payload->empty()) return 0;  // Parameter sets can arrive before the picture.
    if (sets != format_sets_ && !UpdateH26xFormat(sets)) return -1;
    size = avcc_payload->size();
  }

  const Recovery reason = callback_state_->recovery.load();
  bool created_session = false;
  if (!decompression_session_ || reason != Recovery::None) {
    // A replacement session cannot use pictures referenced by the old one.
    if (!is_keyframe || (av1_ && av1_sequence_.obu.empty())) return -1;
    LOG_INFO("Creating {} decompression session at keyframe, reason={}",
             GetDecoderName(), RecoveryName(reason));
    if (!CreateSession()) {
      if (av1_) return UseSoftware(std::move(received_frame), std::move(on_receive_decoded_frame), true);
      return -1;
    }
    created_session = true;
  }

  CMBlockBufferRef block_buffer = nullptr;
  OSStatus status = av1_
      ? CreateZeroCopyReceivedFrameBlockBuffer(received_frame, &block_buffer)
      : CreateZeroCopyVectorBlockBuffer(avcc_payload, &block_buffer);
  if (status != kCMBlockBufferNoErr || !block_buffer) {
    LOG_ERROR("Failed to create zero-copy block buffer, status: {}", status);
    return -1;
  }

  CMSampleBufferRef sample_buffer = nullptr;
  CMSampleTimingInfo timing = {};
  timing.duration = kCMTimeInvalid;
  timing.presentationTimeStamp = CMTimeMake(received_us, 1'000'000);
  timing.decodeTimeStamp = kCMTimeInvalid;
  // A compressed video access unit is one sample. Supplying zero sample-size
  // entries creates a formally valid CMSampleBuffer whose sample size can be
  // reported as zero, which VideoToolbox accepts without producing output.
  const size_t sample_size = size;
  status = CMSampleBufferCreateReady(nullptr, block_buffer, format_desc_, 1, 1,
                                     &timing, 1, &sample_size, &sample_buffer);
  CFRelease(block_buffer);
  if (status != noErr) {
    LOG_ERROR("Failed to create sample buffer, status: {}", status);
    return -1;
  }

  CFArrayRef attachments =
      CMSampleBufferGetSampleAttachmentsArray(sample_buffer, true);
  if (attachments && CFArrayGetCount(attachments) > 0) {
    auto attachment = static_cast<CFMutableDictionaryRef>(
        const_cast<void*>(CFArrayGetValueAtIndex(attachments, 0)));
    CFDictionarySetValue(attachment, kCMSampleAttachmentKey_DisplayImmediately,
                         kCFBooleanTrue);
    CFDictionarySetValue(attachment, kCMSampleAttachmentKey_NotSync,
                         is_keyframe ? kCFBooleanFalse : kCFBooleanTrue);
  }

  const bool can_retry_keyframe = !av1_ && is_keyframe && !created_session;
  auto submit_frame = [&](std::function<void(const DecodedFrame*)> cb,
                          VTDecodeInfoFlags& decode_flags) -> OSStatus {
    uintptr_t frame_id = 0;
    const uint64_t generation = callback_state_->session_generation.load();
    {
      std::lock_guard lock(callback_state_->mutex);
      frame_id = ++next_frame_id_;
      callback_state_->pending_timestamps[frame_id] = {
          captured_us,
          received_us,
          generation,
          std::move(cb)};
    }
    std::shared_ptr<CallbackState> state = callback_state_;
    decode_flags = 0;
    const OSStatus decode_status =
        VTDecompressionSessionDecodeFrameWithOutputHandler(
            decompression_session_, sample_buffer,
            kVTDecodeFrame_EnableAsynchronousDecompression, &decode_flags,
            ^(OSStatus cb_status, VTDecodeInfoFlags cb_flags,
              CVImageBufferRef image_buffer, CMTime /*pts*/,
              CMTime /*duration*/) {
              HandleDecodeOutput(state, frame_id, cb_status, cb_flags,
                                 image_buffer);
            });
    if (decode_status != noErr || (decode_flags & kVTDecodeInfo_FrameDropped)) {
      FrameTimestamps dropped{};
      {
        std::lock_guard lock(callback_state_->mutex);
        if (auto it = callback_state_->pending_timestamps.find(frame_id);
            it != callback_state_->pending_timestamps.end()) {
          dropped = std::move(it->second);
          callback_state_->pending_timestamps.erase(it);
        }
      }
    }
    return decode_status;
  };

  VTDecodeInfoFlags decode_flags = 0;
  // Retain the original callback when an in-place keyframe retry is possible
  // so a racy async callback erase can never lose the callback on retry.
  status = submit_frame(can_retry_keyframe ? on_receive_decoded_frame
                                           : std::move(on_receive_decoded_frame),
                        decode_flags);
  if (status != noErr && IsDecoderSessionMalfunction(status) && !av1_) {
    if (can_retry_keyframe) {
      // Recover in-place on the current keyframe (e.g. after sleep/wake or
      // GPU reset) instead of dropping it and waiting for another PLI cycle.
      LOG_WARN(
          "{} hit session malfunction (status={}) on keyframe; recreating "
          "session and retrying immediately",
          GetDecoderName(), status);
      if (CreateSession()) {
        status = submit_frame(std::move(on_receive_decoded_frame), decode_flags);
      }
    } else if (!is_keyframe) {
      // Tear down the malfunctioning session immediately so broken hardware
      // resources are released before the recovery keyframe arrives.
      CloseSession(false);
    }
  }
  CFRelease(sample_buffer);
  if (status != noErr) {
    callback_state_->RequestRecovery(Recovery::DecodeError);
    if (av1_) callback_state_->decode_failed.store(true);
    LOG_ERROR("VTDecompressionSessionDecodeFrameWithOutputHandler failed, status: {}", status);
  } else {
    const uint64_t frame_count = ++submitted_frame_count_;
    if (frame_count == 1 || frame_count % 300 == 0) {
      LOG_DEBUG("VideoToolbox submitted frame {}, sample_size={}, keyframe={}",
               frame_count, sample_size, is_keyframe);
    }
  }
  return (status == noErr) ? 0 : -1;
}

bool VideoToolboxDecoder::Impl::StoreParameterSet(ParameterKind kind, NaluUnit nalu) {
  // Parameter-set RBSP ends in a stop bit. Annex B trailing_zero_8bits
  // belong to the byte stream and are not part of the configuration record.
  const size_t header = hevc_ ? 2 : 1;
  while (nalu.size > header && nalu.data[nalu.size - 1] == 0) --nalu.size;
  if (nalu.size <= header || nalu.size > UINT16_MAX) return false;
  const auto rbsp = h26x::ParseRbsp(nalu.data + header, nalu.size - header);
  h26x::BitReader bits(rbsp.data(), rbsp.size());
  uint32_t id, parent = 0;
  if (!ReadParameterIds(bits, hevc_, kind, id, parent)) return false;
  auto& cached = parameter_sets_[kind][id];
  if (!cached || !std::equal(nalu.data, nalu.data + nalu.size,
                             cached->bytes.begin(), cached->bytes.end())) {
    cached = std::make_shared<ParameterSet>(
        ParameterSet{parent, {nalu.data, nalu.data + nalu.size}});
  }
  return true;
}

bool VideoToolboxDecoder::Impl::PrepareNalus(const uint8_t* data, size_t size,
    std::vector<uint8_t>& sample_data, bool& is_keyframe, PictureParameterSets& picture_sets) {
  bool has_parameters = false;
  sample_data.reserve(size);
  for (const auto& nalu : ExtractNalUnits(data, size)) {
    if (nalu.size > UINT32_MAX ||
        (hevc_ && (nalu.size < 2 || (nalu.data[0] & 0x80) || !(nalu.data[1] & 7)))) {
      return false;
    }
    const unsigned type = hevc_ ? (nalu.data[0] >> 1) & 0x3f : nalu.data[0] & 0x1f;
    if (hevc_ ? (type >= 32 && type <= 34) : (type == 7 || type == 8)) {
      const auto kind = static_cast<ParameterKind>(hevc_ ? type - 32 : type - 7 + kSps);
      if (!StoreParameterSet(kind, nalu)) return false;
      has_parameters = true;
      continue;
    }

    // HEVC random access pictures include BLA, IDR and CRA.
    is_keyframe |= hevc_ ? (type >= 16 && type <= 21) : type == 5;
    // Resolve the first slice's PPS -> SPS -> VPS at its position in the
    // access unit. H.264 data partitions B and C follow partition A.
    const bool slice_header = hevc_ ? type <= 31 : (type == 1 || type == 2 || type == 5);
    if (slice_header && !picture_sets[kPps]) {
      uint32_t id;
      if (!ReadSlicePpsId(nalu, hevc_, type, id)) return false;
      for (int kind = kPps; kind >= (hevc_ ? kVps : kSps); --kind) {
        const auto it = parameter_sets_[kind].find(id);
        if (it == parameter_sets_[kind].end()) return false;
        picture_sets[kind] = it->second;
        id = it->second->parent_id;
      }
    }
    const uint32_t length = htonl(static_cast<uint32_t>(nalu.size));
    const auto* field = reinterpret_cast<const uint8_t*>(&length);
    sample_data.insert(sample_data.end(), field, field + sizeof(length));
    sample_data.insert(sample_data.end(), nalu.data, nalu.data + nalu.size);
  }
  return picture_sets[kPps] || has_parameters;
}

int VideoToolboxDecoder::Impl::UseSoftware(std::unique_ptr<ReceivedFrame> frame,
    std::function<void(const DecodedFrame*)> callback, bool key) {
  CloseSession(false);
  auto decoder = std::make_shared<Dav1dAv1Decoder>(clock_, native_video_output_);
  if (decoder->Init() != 0) return -1;
  std::atomic_store(&fallback_, decoder);
  LOG_WARN("VideoToolbox AV1 decode failed; switching to dav1d");
  return key ? decoder->Decode(std::move(frame), std::move(callback)) : -1;
}

std::string VideoToolboxDecoder::Impl::GetDecoderName() const {
  if (auto decoder = std::atomic_load(&fallback_)) return decoder->GetDecoderName();
  const bool is_10bit = stream_is_10bit_.load(std::memory_order_relaxed);
  if (av1_) return is_10bit ? "VideoToolbox (AV1 10-bit)" : "VideoToolbox (AV1)";
  if (hevc_) {
    if (is_10bit) return "VideoToolbox (H.265 10-bit)";
    return stream_is_444_.load(std::memory_order_relaxed)
               ? "VideoToolbox (H.265 4:4:4)"
               : "VideoToolbox (H.265)";
  }
  return "VideoToolbox (H.264)";
}

void VideoToolboxDecoder::Impl::CloseSession(bool wait_for_frames) {
  std::unordered_map<uintptr_t, FrameTimestamps> abandoned;
  {
    std::lock_guard lock(callback_state_->mutex);
    callback_state_->session_generation.fetch_add(1);
    abandoned.swap(callback_state_->pending_timestamps);
  }
  // Release abandoned frame callbacks (and their decode reservations) outside
  // the lock so the receiver thread can wake immediately.
  abandoned.clear();
  if (decompression_session_) {
    // Skip WaitForAsynchronousFrames during runtime error/backlog recovery so
    // a stalled or malfunctioning hardware decoder never blocks session rebuild.
    // Output-handler blocks retain shared_ptr<CallbackState> and never touch
    // Impl*, so any late callback from this invalidated session stays safe.
    if (wait_for_frames) {
      VTDecompressionSessionWaitForAsynchronousFrames(decompression_session_);
    }
    VTDecompressionSessionInvalidate(decompression_session_);
    CFRelease(decompression_session_);
    decompression_session_ = nullptr;
  }
}

bool VideoToolboxDecoder::Impl::UpdateH26xFormat(const PictureParameterSets& sets) {
  const uint8_t* data[3]{};
  size_t sizes[3]{};
  for (int kind = hevc_ ? kVps : kSps; kind <= kPps; ++kind) {
    data[kind] = sets[kind]->bytes.data();
    sizes[kind] = sets[kind]->bytes.size();
  }
  CMVideoFormatDescriptionRef candidate = nullptr;
  const OSStatus status = hevc_
      ? CMVideoFormatDescriptionCreateFromHEVCParameterSets(
            nullptr, 3, data, sizes, 4, nullptr, &candidate)
      : CMVideoFormatDescriptionCreateFromH264ParameterSets(
            nullptr, 2, data + 1, sizes + 1, 4, &candidate);
  if (status != noErr) {
    LOG_ERROR("Failed to create {} format description: {}", GetDecoderName(), status);
    return false;
  }
  h26x::HevcSpsHeaderInfo sps_info{};
  const bool parsed_hevc_sps =
      hevc_ && sets[kSps] &&
      h26x::ParseHevcSpsNalu(sets[kSps]->bytes.data(), sets[kSps]->bytes.size(),
                             &sps_info);
  const bool next_is_444 = parsed_hevc_sps && sps_info.chroma_format_idc == 3u;
  const bool next_is_10bit = parsed_hevc_sps && sps_info.Is10Bit();
  const bool next_full_range =
      (parsed_hevc_sps && sps_info.video_signal_type_present)
          ? sps_info.video_full_range_flag
          : IsFormatFullRange(candidate);
  VideoColorInfo next_color{};
  if (parsed_hevc_sps) {
    next_color = VideoColorInfo::FromH273(
        next_full_range,
        sps_info.colour_description_present ? sps_info.colour_primaries : 2u,
        sps_info.colour_description_present ? sps_info.transfer_characteristics : 2u,
        sps_info.colour_description_present ? sps_info.matrix_coeffs : 2u,
        next_is_10bit);
    if ((!sps_info.colour_description_present || sps_info.matrix_coeffs == 2u) &&
        !next_color.IsBt2020()) {
      next_color.matrix = ResolveFormatColorMatrix(candidate);
    }
  } else {
    next_color = VideoColorInfo{
        ResolveFormatColorMatrix(candidate),
        static_cast<MiniRtcColorRange>(next_full_range
                                           ? MiniRtcColorRangeFull
                                           : MiniRtcColorRangeLimited),
        static_cast<MiniRtcColorTransfer>(MiniRtcColorTransferSdr),
        static_cast<MiniRtcVideoBitDepth>(MiniRtcVideoBitDepth8),
        {0, 0, 0, 0, false}};
  }
  const bool format_mode_changed =
      next_is_444 != stream_is_444_.load(std::memory_order_relaxed) ||
      next_is_10bit != stream_is_10bit_.load(std::memory_order_relaxed) ||
      next_full_range != stream_full_range_;
  if (decompression_session_ &&
      (format_mode_changed ||
       (!CMFormatDescriptionEqual(format_desc_, candidate) &&
        !VTDecompressionSessionCanAcceptFormatDescription(
            decompression_session_, candidate)))) {
    callback_state_->RequestRecovery(Recovery::FormatChanged);
  }
  if (format_desc_) CFRelease(format_desc_);
  format_desc_ = candidate;
  format_sets_ = sets;
  stream_is_444_.store(next_is_444, std::memory_order_relaxed);
  stream_is_10bit_.store(next_is_10bit, std::memory_order_relaxed);
  stream_full_range_ = next_full_range;
  callback_state_->packed_stream_color.store(PackVideoColor(next_color),
                                             std::memory_order_release);
  return true;
}

bool VideoToolboxDecoder::Impl::CreateSession() {
  CloseSession(false);
  // Stale callbacks from the closed session carry an older generation and
  // are ignored without touching recovery.
  callback_state_->recovery.store(Recovery::None);
  if (av1_) {
    if (format_desc_) CFRelease(format_desc_);
    format_desc_ = nullptr;
    const OSStatus status = CreateAv1Description(av1_sequence_, &format_desc_);
    if (status != noErr) {
      LOG_ERROR("Failed to create {} format description: {}", GetDecoderName(), status);
      return false;
    }
  }

  const bool is_hevc_444 = hevc_ && stream_is_444_.load(std::memory_order_relaxed);
  const bool is_10bit = (hevc_ || av1_) && stream_is_10bit_.load(std::memory_order_relaxed);
  std::vector<OSType> candidate_formats;
  if (is_10bit) {
    if (stream_full_range_) {
      candidate_formats = {
          kPixelFormat420BiPlanar10FullRange,
          kPixelFormat420BiPlanar10VideoRange,
      };
    } else {
      candidate_formats = {
          kPixelFormat420BiPlanar10VideoRange,
          kPixelFormat420BiPlanar10FullRange,
      };
    }
  } else if (is_hevc_444) {
    if (stream_full_range_) {
      candidate_formats = {
          kPixelFormat444BiPlanarFullRange,
          kPixelFormat444BiPlanarVideoRange,
          kCVPixelFormatType_444YpCbCr8,
          kCVPixelFormatType_32BGRA,
      };
    } else {
      candidate_formats = {
          kPixelFormat444BiPlanarVideoRange,
          kPixelFormat444BiPlanarFullRange,
          kCVPixelFormatType_444YpCbCr8,
          kCVPixelFormatType_32BGRA,
      };
    }
  } else if (stream_full_range_) {
    candidate_formats = {
        kCVPixelFormatType_420YpCbCr8BiPlanarFullRange,
        kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange,
    };
  } else {
    candidate_formats = {
        kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange,
    };
  }

  const bool primary_require_hw = hevc_ || av1_;
  OSStatus last_status = paramErr;
  OSType selected_format = 0;

  auto try_pass = [&](bool require_hw) -> bool {
    for (OSType fmt : candidate_formats) {
      VTDecompressionSessionRef session = nullptr;
      const OSStatus st = TryCreateDecompressionSession(
          format_desc_, fmt, require_hw, &session);
      if (st == noErr && session) {
        decompression_session_ = session;
        selected_format = fmt;
        return true;
      }
      last_status = st;
      if (session) {
        VTDecompressionSessionInvalidate(session);
        CFRelease(session);
      }
      if (candidate_formats.size() > 1) {
        LOG_WARN(
            "{} session creation failed for pixel_format='{}' (require_hw={}, "
            "status={}); trying next fallback format",
            GetDecoderName(), FourCcString(fmt), require_hw, st);
      }
    }
    return false;
  };

  bool created = try_pass(primary_require_hw);
  if (!created && (is_hevc_444 || (hevc_ && is_10bit)) && primary_require_hw) {
    // Last-resort software decode fallback if an HEVC 4:4:4 or Main10 stream
    // arrives on a Mac whose hardware block declines it, preventing black screen.
    LOG_WARN(
        "{} hardware HEVC {} session unavailable (last_status={}); retrying "
        "with software fallback allowed",
        GetDecoderName(), is_10bit ? "10-bit" : "4:4:4", last_status);
    created = try_pass(false);
  }

  if (created && decompression_session_) {
    VTSessionSetProperty(decompression_session_,
                         kVTDecompressionPropertyKey_RealTime, kCFBooleanTrue);
    LOG_INFO(
        "{} decompression session ready: hardware={}, pixel_format='{}', "
        "chroma={}, bit_depth={}, full_range={}",
        GetDecoderName(),
        IsUsingHardwareAcceleratedDecoder(decompression_session_),
        FourCcString(selected_format), is_hevc_444 ? "4:4:4" : "4:2:0",
        is_10bit ? 10 : 8, stream_full_range_);
    return true;
  }

  LOG_ERROR("Failed to create VideoToolbox decompression session, status: {}",
            last_status);
  return false;
}

void VideoToolboxDecoder::Impl::HandleDecodeOutput(
    const std::shared_ptr<CallbackState>& state, uintptr_t frame_id,
    OSStatus status, VTDecodeInfoFlags info_flags,
    CVImageBufferRef image_buffer) {
  if (!state) return;

  // Declared before timestamps so timestamps (and its decode reservation) are
  // destroyed before FinishActiveCallback() notifies ~Impl().
  struct ActiveCallbackGuard {
    std::shared_ptr<CallbackState> state;
    bool active = false;
    ~ActiveCallbackGuard() {
      if (active) state->FinishActiveCallback();
    }
  } callback_guard{state, false};

  FrameTimestamps timestamps{};
  {
    std::lock_guard lock(state->mutex);
    if (state->shutting_down) return;
    const auto it = state->pending_timestamps.find(frame_id);
    if (it == state->pending_timestamps.end()) return;
    timestamps = std::move(it->second);
    state->pending_timestamps.erase(it);
    ++state->active_callbacks;
    callback_guard.active = true;
  }

  if (timestamps.generation != state->session_generation.load()) return;

  if (status != noErr) {
    if (timestamps.generation == state->session_generation.load()) {
      if (state->av1) state->decode_failed.store(true);
      state->RequestRecovery(Recovery::DecodeError);
      LOG_ERROR("Decode callback received error status: {}", status);
    }
    return;
  }

  if (state->recovery.load() != Recovery::None) return;

  if (info_flags & kVTDecodeInfo_FrameDropped) return;
  if (info_flags & kVtDecodeInfoFrameInterrupted) {
    if (timestamps.generation == state->session_generation.load()) {
      state->RequestRecovery(Recovery::DecodeError);
      LOG_WARN("Decode callback frame interrupted; requesting keyframe recovery");
    }
    return;
  }

  if (!image_buffer) {
    LOG_ERROR("Decode callback received null image buffer");
    return;
  }

  CVPixelBufferRef pixel_buffer = static_cast<CVPixelBufferRef>(image_buffer);
  const OSType pixel_format = CVPixelBufferGetPixelFormatType(pixel_buffer);
  if (!IsSupportedVideoToolboxPixelBuffer(pixel_buffer)) {
    LOG_ERROR("Unexpected VideoToolbox output pixel format: '{}' (0x{:08x}), planes: {}",
              FourCcString(pixel_format), static_cast<uint32_t>(pixel_format),
              CVPixelBufferGetPlaneCount(pixel_buffer));
    return;
  }

  const uint32_t width = static_cast<uint32_t>(CVPixelBufferGetWidth(pixel_buffer));
  const uint32_t height = static_cast<uint32_t>(CVPixelBufferGetHeight(pixel_buffer));

  size_t frame_size;
  if (!GetNv12FrameSize(width, height, &frame_size)) return;
  DecodedFrame decoded_frame;
  MiniRtcNativeVideoFrame native_frame{};
  if (state->native_video_output) {
    // The IOSurface carries its range and color attachments to the display
    // layer; merge parsed SPS/sequence VUI fallback so BT.2020/PQ/10-bit
    // metadata is always populated even when attachments are omitted.
    const uint32_t packed =
        state->packed_stream_color.load(std::memory_order_acquire);
    const VideoColorInfo stream_color = UnpackVideoColor(packed);
    native_frame = DescribePixelBuffer(pixel_buffer, packed ? &stream_color : nullptr);
    decoded_frame.SetNativeFrame(&native_frame);
    decoded_frame.SetSize(frame_size);
  } else {
    decoded_frame = DecodedFrame(frame_size, width, height);
    if (CopyPixelBufferToNv12(pixel_buffer, decoded_frame.MutableBuffer(), frame_size) != 0) {
      return;
    }
  }
  decoded_frame.SetDecodedWidth(width);
  decoded_frame.SetDecodedHeight(height);
  decoded_frame.SetCapturedTimestamp(timestamps.captured_us);
  decoded_frame.SetReceivedTimestamp(timestamps.received_us);
  decoded_frame.SetDecodedTimestamp(state->clock->CurrentTimeUs());

  const uint64_t frame_count = ++state->decoded_frame_count;
  if (frame_count == 1 || frame_count % 300 == 0) {
    LOG_DEBUG("VideoToolbox decoded frame {}, size={}x{}, pixel_format={}",
             frame_count, width, height, pixel_format);
  }

  if (timestamps.on_decoded) {
#ifdef SAVE_DECODED_NV12_STREAM
    if (state->file_nv12) {
      fwrite((unsigned char*)decoded_frame.Buffer(), 1, decoded_frame.Size(),
             state->file_nv12);
    }
#endif
    timestamps.on_decoded(&decoded_frame);
  }
}

//

VideoToolboxDecoder::VideoToolboxDecoder(std::shared_ptr<SystemClock> clock,
                                         bool native_video_output, VideoCodecType codec)
    : impl_(std::make_shared<Impl>(std::move(clock), native_video_output, codec)) {}

VideoToolboxDecoder::~VideoToolboxDecoder() = default;

void VideoToolboxDecoder::RecoverAtKeyFrame() { impl_->RecoverAtKeyFrame(); }

int VideoToolboxDecoder::Init() { return impl_->Init(); }

int VideoToolboxDecoder::Decode(std::unique_ptr<ReceivedFrame> received_frame,
                                std::function<void(const DecodedFrame*)> on_receive_decoded_frame) {
  return impl_->Decode(std::move(received_frame), std::move(on_receive_decoded_frame));
}

std::string VideoToolboxDecoder::GetDecoderName() const { return impl_->GetDecoderName(); }

bool VideoToolboxDecoder::IsHardwareHevc444DecodeSupported() {
  static const bool supported = []() -> bool {
#if TARGET_OS_OSX && !TARGET_OS_SIMULATOR
    if (!VTIsHardwareDecodeSupported(kCMVideoCodecType_HEVC)) {
      return false;
    }
    const uint8_t* param_ptrs[3] = {kProbeHevc444Vps, kProbeHevc444Sps,
                                    kProbeHevc444Pps};
    const size_t param_sizes[3] = {sizeof(kProbeHevc444Vps),
                                   sizeof(kProbeHevc444Sps),
                                   sizeof(kProbeHevc444Pps)};
    CMVideoFormatDescriptionRef format_desc = nullptr;
    const OSStatus fmt_status = CMVideoFormatDescriptionCreateFromHEVCParameterSets(
        kCFAllocatorDefault, 3, param_ptrs, param_sizes, 4, nullptr,
        &format_desc);
    if (fmt_status != noErr || !format_desc) {
      LOG_WARN_IF_CONFIGURED(
          "VideoToolbox HEVC 4:4:4 probe format description failed (status={})",
          fmt_status);
      if (format_desc) CFRelease(format_desc);
      return false;
    }
    constexpr OSType kCandidateFormats[4] = {
        kPixelFormat444BiPlanarFullRange,
        kPixelFormat444BiPlanarVideoRange,
        kCVPixelFormatType_444YpCbCr8,
        kCVPixelFormatType_32BGRA,
    };
    bool hw_ok = false;
    OSType matched_format = 0;
    for (OSType fmt : kCandidateFormats) {
      VTDecompressionSessionRef session = nullptr;
      const OSStatus st =
          TryCreateDecompressionSession(format_desc, fmt, true, &session);
      if (st == noErr && session) {
        const bool is_hw = IsUsingHardwareAcceleratedDecoder(session);
        VTDecompressionSessionInvalidate(session);
        CFRelease(session);
        if (is_hw) {
          hw_ok = true;
          matched_format = fmt;
          break;
        }
      } else if (session) {
        VTDecompressionSessionInvalidate(session);
        CFRelease(session);
      }
    }
    CFRelease(format_desc);
    if (hw_ok) {
      LOG_INFO_IF_CONFIGURED(
          "VideoToolbox HEVC 4:4:4 hardware decode supported (pixel_format='{}')",
          FourCcString(matched_format));
    } else {
      LOG_INFO_IF_CONFIGURED("VideoToolbox HEVC 4:4:4 hardware decode unavailable");
    }
    return hw_ok;
#else
    return false;
#endif
  }();
  return supported;
}

bool VideoToolboxDecoder::IsHardwareHevc10BitDecodeSupported() {
  static const bool supported = []() -> bool {
#if (TARGET_OS_OSX || TARGET_OS_IOS) && !TARGET_OS_SIMULATOR
    if (!VTIsHardwareDecodeSupported(kCMVideoCodecType_HEVC)) {
      return false;
    }
    const uint8_t* param_ptrs[3] = {kProbeHevc10BitVps, kProbeHevc10BitSps,
                                    kProbeHevc10BitPps};
    const size_t param_sizes[3] = {sizeof(kProbeHevc10BitVps),
                                   sizeof(kProbeHevc10BitSps),
                                   sizeof(kProbeHevc10BitPps)};
    CMVideoFormatDescriptionRef format_desc = nullptr;
    const OSStatus fmt_status = CMVideoFormatDescriptionCreateFromHEVCParameterSets(
        kCFAllocatorDefault, 3, param_ptrs, param_sizes, 4, nullptr,
        &format_desc);
    if (fmt_status != noErr || !format_desc) {
      LOG_WARN_IF_CONFIGURED(
          "VideoToolbox HEVC Main10 probe format description failed (status={})",
          fmt_status);
      if (format_desc) CFRelease(format_desc);
      return false;
    }
    constexpr OSType kCandidateFormats[2] = {
        kPixelFormat420BiPlanar10VideoRange,
        kPixelFormat420BiPlanar10FullRange,
    };
    bool hw_ok = false;
    OSType matched_format = 0;
    for (OSType fmt : kCandidateFormats) {
      VTDecompressionSessionRef session = nullptr;
      const OSStatus st =
          TryCreateDecompressionSession(format_desc, fmt, true, &session);
      if (st == noErr && session) {
        const bool is_hw = IsUsingHardwareAcceleratedDecoder(session);
        VTDecompressionSessionInvalidate(session);
        CFRelease(session);
        if (is_hw) {
          hw_ok = true;
          matched_format = fmt;
          break;
        }
      } else if (session) {
        VTDecompressionSessionInvalidate(session);
        CFRelease(session);
      }
    }
    CFRelease(format_desc);
    if (hw_ok) {
      LOG_INFO_IF_CONFIGURED(
          "VideoToolbox HEVC Main10 10-bit hardware decode supported (pixel_format='{}')",
          FourCcString(matched_format));
    } else {
      LOG_INFO_IF_CONFIGURED("VideoToolbox HEVC Main10 10-bit hardware decode unavailable");
    }
    return hw_ok;
#else
    return false;
#endif
  }();
  return supported;
}

bool VideoToolboxDecoder::IsHardwareAv1_10BitDecodeSupported() {
  static const bool supported = []() -> bool {
#if (TARGET_OS_OSX || TARGET_OS_IOS) && !TARGET_OS_SIMULATOR
    if (__builtin_available(macOS 14.0, iOS 17.0, *)) {
      // Apple Silicon hardware AV1 decode (M3+/A17 Pro+) supports Main Profile
      // 8-bit and 10-bit 4:2:0 natively.
      return VTIsHardwareDecodeSupported(kCMVideoCodecType_AV1);
    }
    return false;
#else
    return false;
#endif
  }();
  return supported;
}

}  // namespace minirtc
