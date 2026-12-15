#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

namespace velox {

inline constexpr uint32_t kVoiceNoteSampleRate = 24000u;
inline constexpr size_t kVoiceNoteWaveformBars = 32u;
inline constexpr uint32_t kVoiceNoteMaxDurationMs = 120000u; // 2 minutos no máximo (~5.7 MB de WAV 24kHz)

struct DecodedVoiceNote {
    uint32_t source_sample_rate = 0;
    uint32_t source_channels = 1;
    uint32_t duration_ms = 0;
    std::vector<float> pcm_48k_mono;
    std::array<float, kVoiceNoteWaveformBars> waveform_bars{};
};

// Retorna true se o nome do arquivo tem uma extensão de áudio de mensagem de voz inline suportada (.wav)
bool IsVoiceAudioFilename(const std::string& filename);
// Música e outros áudios que também tocam dentro do chat (.mp3, .m4a, .ogg...), se não passarem do tamanho
bool IsChatMusicFilename(const std::string& filename);
// Duração de um áudio gravado no app ("audio_*.wav", sempre 24 kHz mono) só pelo tamanho, antes de baixar. 0 = não dá
uint32_t VoiceNoteDurationFromSize(const std::string& filename, uint64_t bytes);
inline constexpr uint64_t kChatMusicMaxBytes = 20ull * 1024 * 1024;
inline constexpr uint32_t kChatMusicMaxMs = 10u * 60u * 1000u;

// Codifica PCM float mono 48 kHz num arquivo RIFF/WAVE mono 16-bit 24 kHz compacto e cristalino
// (decimação 2:1 com passa-baixas anti-aliasing + limitador suave; toca nativamente no Windows e no GABCORD).
bool EncodeVoiceNoteWav24k(const float* pcm_48k_mono, size_t sample_count, std::vector<uint8_t>& out_wav);

// Decodifica um arquivo RIFF/WAVE PCM/Float padrão (8 kHz .. 96 kHz, 16-bit/24-bit/32-bit, mono/estéreo)
// para PCM float mono 48 kHz, para tocar no RenderLoop do WASAPI, + 32 barras normalizadas de amplitude da forma de onda.
bool DecodeVoiceNoteWav(const uint8_t* wav_bytes, size_t len, DecodedVoiceNote& out);

// Duração e as 32 barras a partir do pcm_48k_mono já preenchido
void MeasureVoiceNote(DecodedVoiceNote& note);

// Decodificador prático a partir de arquivo (lê até 16 MB).
bool LoadVoiceNoteWavFile(const std::string& utf8_path, DecodedVoiceNote& out);

} // namespace velox
