#pragma once
#include "ship/audio/AudioPlayer.h"

namespace Ship {
// The console's sound (arm/src/AlsaAudioPlayer.cpp): ALSA, opened by dlopen, retried while the game runs, as the frontend that launched it can hold the
// device a moment longer.
class AlsaAudioPlayer : public AudioPlayer {
  public:
    AlsaAudioPlayer(AudioSettings settings) : AudioPlayer(settings) {}
    int32_t Buffered() override;

  protected:
    bool DoInit() override;
    void DoClose() override {}
    void DoPlay(const uint8_t* buf, size_t len) override;
};
} // namespace Ship
