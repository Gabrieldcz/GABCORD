#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

namespace velox {

inline constexpr uint32_t kVoiceNoteSampleRate = 24000u;
inline constexpr size_t kVoiceNoteWaveformBars = 32u;
inline constexpr uint32_t kVoiceNoteMaxDurationMs = 120000u; // 2 minutes max (~5.7 MB WAV 24kHz)

struct DecodedVoiceNote {
    uint32_t source_sample_rate = 0;
    uint32_t source_channels = 1;
    uint32_t duration_ms = 0;
    std::vector<float> pcm_48k_mono;
    std::array<float, kVoiceNoteWaveformBars> waveform_bars{};
};

// Returns true if filename has a supported inline voice-note audio extension (.wav)
bool IsVoiceAudioFilename(const std::string& filename);

// Encodes 48 kHz mono float PCM into a compact, crystal-clear 24 kHz 16-bit mono RIFF/WAVE file
// (anti-aliased 2:1 low-pass decimation + soft limiter, plays natively in Windows and GABCORD).
bool EncodeVoiceNoteWav24k(const float* pcm_48k_mono, size_t sample_count, std::vector<uint8_t>& out_wav);

// Decodes a standard PCM/Float RIFF/WAVE file (8 kHz .. 96 kHz, 16-bit/24-bit/32-bit, mono/stereo)
// into 48 kHz mono float PCM for WASAPI RenderLoop playback + 32 normalized waveform amplitude bars.
bool DecodeVoiceNoteWav(const uint8_t* wav_bytes, size_t len, DecodedVoiceNote& out);

// Convenience file-based decoder (reads up to 16 MB).
bool LoadVoiceNoteWavFile(const std::string& utf8_path, DecodedVoiceNote& out);

} // namespace velox
