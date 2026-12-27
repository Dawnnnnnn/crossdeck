#ifndef _AUDIO_OUTPUT_CHANNEL_POLICY_H_
#define _AUDIO_OUTPUT_CHANNEL_POLICY_H_

#include <map>
#include <string>

namespace minirtc {

// Per-stream audio decoder output channel registry.
// Unregistered streams always default to 1ch (mono) so microphone streams and
// mono-only controllers (iOS/HarmonyOS/MCP) remain isolated from 2ch PCM.
class AudioOutputChannelPolicy {
 public:
  int Set(const std::string& channel_name, int channels) {
    if (channel_name.empty() || (channels != 1 && channels != 2)) {
      return -1;
    }
    channels_[channel_name] = channels;
    return 0;
  }

  int Resolve(const std::string& channel_name) const {
    auto it = channels_.find(channel_name);
    if (it != channels_.end() && (it->second == 1 || it->second == 2)) {
      return it->second;
    }
    return 1;
  }

 private:
  std::map<std::string, int> channels_;
};

}  // namespace minirtc

#endif
