#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <mutex>
#include <vector>

namespace velox {

enum class SoundCue : uint8_t {
    CallJoin      = 0, // Self joined a voice channel (uplifting warm two-tone chime)
    CallLeave     = 1, // Self left / disconnected from voice channel (soft descending chime)
    PeerJoin      = 2, // Another user joined your voice channel (crisp friendly upward pop)
    PeerLeave     = 3, // Another user left your voice channel (gentle muted downward drop)
    Mute          = 4, // Local mic muted
    Unmute        = 5, // Local mic unmuted
    Deafen        = 6, // Local audio deafened
    Undeafen      = 7, // Local audio undeafened
    StreamStart   = 8, // Someone started screen-sharing in your call
    MessageNotify = 9, // Subtle chat notification droplet
    Count         = 10
};

// Zero-dependency 48 kHz stereo float sound synthesizer & real-time polyphonic mixer.
// Mixed directly inside AudioEngine::RenderLoop() with ~0ms latency and zero WAV asset files.
class SoundEffectsMixer {
public:
    SoundEffectsMixer();

    void Play(SoundCue cue, float gain = 1.0f);
    void Clear();

    // Adds active stereo cues into interleaved stereo_out[frames * 2].
    void MixInto(float* stereo_out, size_t frames, float master_sfx_volume);

    bool HasActiveVoices() const;
    size_t CueFrameCount(SoundCue cue) const;

private:
    struct ActiveVoice {
        SoundCue cue = SoundCue::CallJoin;
        size_t pos_frame = 0;
        float gain = 1.0f;
    };

    void SynthesizeAllCues();

    std::array<std::vector<float>, static_cast<size_t>(SoundCue::Count)> cues_{};
    mutable std::mutex mtx_;
    std::vector<ActiveVoice> active_;
};

} // namespace velox
