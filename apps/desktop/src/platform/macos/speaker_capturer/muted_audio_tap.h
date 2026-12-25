/*
 * @Author: DI JUNKUN
 * @Date: 2026-12-03
 * Copyright (c) 2026 by DI JUNKUN, All Rights Reserved.
 */

#ifndef _MUTED_AUDIO_TAP_H_
#define _MUTED_AUDIO_TAP_H_

#include <memory>
#include <thread>
#include <CoreAudio/CoreAudio.h>

#include "speaker_capturer.h"

namespace crossdesk {

class MutedAudioTap {
 public:
  ~MutedAudioTap();
  bool Start(SpeakerCapturer::speaker_data_cb callback);
  void Stop();
  bool IsRunning() const;

 private:
  struct State;
  static void Deliver(const std::shared_ptr<State>& state);

  std::shared_ptr<State> state_;
  std::thread delivery_;
};

}  // namespace crossdesk

#endif
