/*
 * @Author: DI JUNKUN
 * @Date: 2023-11-24
 * Copyright (c) 2023 by DI JUNKUN, All Rights Reserved.
 */

#ifndef _RTP_AUDIO_RECEIVER_H_
#define _RTP_AUDIO_RECEIVER_H_

#include <atomic>
#include <deque>
#include <functional>
#include <mutex>

#include "clock/system_clock.h"
#include "io_statistics.h"
#include "receiver_report.h"
#include "rtp_packet.h"
#include "rtp_timestamp.h"
#include "sender_report.h"

namespace minirtc {

class RtpAudioReceiver {
 public:
  RtpAudioReceiver();
  RtpAudioReceiver(uint32_t remote_ssrc, std::shared_ptr<SystemClock> clock,
                   std::shared_ptr<IOStatistics> io_statistics,
                   bool red_enabled = false);
  ~RtpAudioReceiver();

 public:
  void InsertRtpPacket(RtpPacket& rtp_packet);

  void SetSendDataFunc(std::function<int(const char*, size_t)> data_send_func);

  void SetOnReceiveData(
      std::function<void(const char*, size_t, uint16_t, uint32_t, int)>
          on_receive_data) {
    on_receive_data_ = on_receive_data;
  }
  uint32_t GetSsrc() { return ssrc_; }
  uint32_t GetRemoteSsrc() { return remote_ssrc_; }

  void OnSenderReport(const SenderReport& sender_report);
  void OnClockOffset(int64_t offset_us, int64_t rtt_us);
  void ResetClockOffset();
  // Maps an audio RTP timestamp (48 kHz) into the local SystemClock monotonic
  // microsecond domain using RTCP SR + transport RTT clock offset calibration.
  // Returns 0 when calibration is unavailable or stale.
  int64_t MapTimestampToLocalUs(uint32_t rtp_timestamp, int64_t now_us) const;

 private:
  // Calibrated 48 kHz remote capture time estimator sharing the exact same
  // transport RTT clock-offset domain as video's RemoteCaptureTimeEstimator.
  class AudioCaptureTimeEstimator {
   public:
    void UpdateClockOffset(int64_t offset_us, int64_t rtt_us, int64_t now_us);
    void UpdateSenderReport(uint32_t rtp, int64_t remote_utc_us,
                            int64_t arrival_us);
    int64_t Estimate(uint32_t rtp, int64_t now_us) const;
    void ResetClockOffset();

   private:
    static int64_t RtpDelta(uint32_t a, uint32_t b);
    static constexpr uint32_t kAudioClockRate = 48'000;
    static constexpr int64_t kMaxAgeUs = 5'000'000;
    struct Sample {
      uint32_t rtp;
      int64_t remote_us;
      int64_t arrival_us;
    };
    struct Offset {
      int64_t offset_us;
      int64_t rtt_us;
      int64_t time_us;
    };
    mutable std::mutex mutex_;
    std::deque<Sample> samples_;
    std::deque<Offset> offsets_;
  };

  void UpdateReceiverReport(uint16_t sequence, uint32_t timestamp,
                            int64_t now_us);

 private:
  std::function<void(const char*, size_t, uint16_t, uint32_t, int)>
      on_receive_data_ = nullptr;

 private:
  std::shared_ptr<IOStatistics> io_statistics_ = nullptr;
  std::shared_ptr<SystemClock> clock_ = nullptr;
  RtpTimestampMapper rtp_timestamp_mapper_{48'000};
  AudioCaptureTimeEstimator capture_time_estimator_;
  std::atomic<int64_t> last_mapped_capture_time_us_{0};
  uint32_t last_recv_bytes_ = 0;
  uint32_t total_rtp_payload_recv_ = 0;
  uint32_t total_rtp_packets_recv_ = 0;
  std::function<int(const char*, size_t)> data_send_func_ = nullptr;

  uint32_t ssrc_ = 0;
  uint32_t remote_ssrc_ = 0;

  const bool red_enabled_ = false;
  std::mutex report_mutex_;
  uint64_t received_mask_ = 0;
  uint64_t highest_ = 0, reported_highest_ = 0;
  int64_t lost_ = 0, reported_lost_ = 0;
  int64_t last_arrival_us_ = 0, last_report_us_ = 0;
  uint32_t last_timestamp_ = 0;
  double jitter_ = 0;
  uint32_t last_sr_ = 0;
  uint32_t last_sender_report_arrival_ntp_ = 0;
};
}  // namespace minirtc

#endif
