#include "audio/voice_note.hpp"
#include "audio/audio_dsp.hpp"
#include "common/types.hpp"

#include <windows.h>

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstring>

namespace velox {

namespace {

uint16_t ReadU16LE(const uint8_t* p) {
    return static_cast<uint16_t>(p[0]) | (static_cast<uint16_t>(p[1]) << 8);
}

uint32_t ReadU32LE(const uint8_t* p) {
    return static_cast<uint32_t>(p[0]) |
           (static_cast<uint32_t>(p[1]) << 8) |
           (static_cast<uint32_t>(p[2]) << 16) |
           (static_cast<uint32_t>(p[3]) << 24);
}

void WriteU16LE(uint8_t* p, uint16_t v) {
    p[0] = static_cast<uint8_t>(v & 0xFFu);
    p[1] = static_cast<uint8_t>((v >> 8) & 0xFFu);
}

void WriteU32LE(uint8_t* p, uint32_t v) {
    p[0] = static_cast<uint8_t>(v & 0xFFu);
    p[1] = static_cast<uint8_t>((v >> 8) & 0xFFu);
    p[2] = static_cast<uint8_t>((v >> 16) & 0xFFu);
    p[3] = static_cast<uint8_t>((v >> 24) & 0xFFu);
}

std::wstring Utf8ToWideLocal(const std::string& s) {
    if (s.empty()) return {};
    int n = MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), nullptr, 0);
    if (n <= 0) return {};
    std::wstring out(static_cast<size_t>(n), L'\0');
    MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), out.data(), n);
    return out;
}

} // namespace

namespace {
std::string LowerExtension(const std::string& filename) {
    const auto dot = filename.rfind('.');
    std::string ext = dot == std::string::npos ? std::string() : filename.substr(dot + 1);
    for (char& c : ext) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return ext;
}
} // namespace

bool IsVoiceAudioFilename(const std::string& filename) { return LowerExtension(filename) == "wav"; }

uint32_t VoiceNoteDurationFromSize(const std::string& filename, uint64_t bytes) {
    if (filename.rfind("audio_", 0) != 0 || !IsVoiceAudioFilename(filename) || bytes <= 44) return 0;
    const uint64_t ms = (bytes - 44) / 48; // 24 mil amostras de 2 bytes por segundo
    return ms <= kVoiceNoteMaxDurationMs + 1000u ? static_cast<uint32_t>(ms) : 0u; // passou de 2 minutos: não é gravação do app
}

bool IsChatMusicFilename(const std::string& filename) {
    const std::string ext = LowerExtension(filename);
    for (const char* e : {"mp3", "m4a", "aac", "ogg", "opus", "flac", "wma"}) if (ext == e) return true;
    return false;
}

bool EncodeVoiceNoteWav24k(const float* pcm_48k_mono, size_t sample_count, std::vector<uint8_t>& out_wav) {
    out_wav.clear();
    if (!pcm_48k_mono || sample_count < 480u) return false;

    const size_t max_in = static_cast<size_t>(kAudioSampleRate) * (kVoiceNoteMaxDurationMs / 1000u);
    const size_t capped = std::min(sample_count, max_in);
    const size_t out_samples = capped / 2u;
    if (out_samples == 0) return false;

    const uint32_t data_bytes = static_cast<uint32_t>(out_samples * 2u);
    const uint32_t riff_size = 36u + data_bytes;

    out_wav.resize(44u + data_bytes);
    uint8_t* h = out_wav.data();
    std::memcpy(h + 0, "RIFF", 4);
    WriteU32LE(h + 4, riff_size);
    std::memcpy(h + 8, "WAVE", 4);
    std::memcpy(h + 12, "fmt ", 4);
    WriteU32LE(h + 16, 16u);
    WriteU16LE(h + 20, 1u); // PCM
    WriteU16LE(h + 22, 1u); // Mono
    WriteU32LE(h + 24, kVoiceNoteSampleRate);
    WriteU32LE(h + 28, kVoiceNoteSampleRate * 2u); // ByteRate
    WriteU16LE(h + 32, 2u); // BlockAlign
    WriteU16LE(h + 34, 16u); // BitsPerSample
    std::memcpy(h + 36, "data", 4);
    WriteU32LE(h + 40, data_bytes);

    uint8_t* dst = out_wav.data() + 44u;
    for (size_t i = 0; i < out_samples; ++i) {
        const size_t idx = i * 2u;
        const float s0 = (idx > 0) ? pcm_48k_mono[idx - 1] : pcm_48k_mono[idx];
        const float s1 = pcm_48k_mono[idx];
        const float s2 = (idx + 1 < capped) ? pcm_48k_mono[idx + 1] : s1;
        // Satura suave acima de 0,92 sem o degrau do tanh antigo (que jogava os picos para 0,70)
        const float filt = SoftClipSample(0.25f * s0 + 0.50f * s1 + 0.25f * s2, 0.92f, 0.999f);
        const int32_t q = std::clamp<int32_t>(static_cast<int32_t>(std::lround(filt * 32767.0f)), -32768, 32767);
        const auto u16 = static_cast<uint16_t>(static_cast<int16_t>(q));
        WriteU16LE(dst + i * 2u, u16);
    }
    return true;
}

bool DecodeVoiceNoteWav(const uint8_t* wav_bytes, size_t len, DecodedVoiceNote& out) {
    out = DecodedVoiceNote{};
    if (!wav_bytes || len < 44u || len > 16u * 1024u * 1024u) return false;
    if (std::memcmp(wav_bytes, "RIFF", 4) != 0 || std::memcmp(wav_bytes + 8, "WAVE", 4) != 0) {
        return false;
    }

    uint16_t audio_fmt = 0;
    uint16_t channels = 0;
    uint32_t sample_rate = 0;
    uint16_t bits_per_sample = 0;
    const uint8_t* data_ptr = nullptr;
    uint32_t data_size = 0;

    size_t pos = 12u;
    while (pos + 8u <= len) {
        const uint8_t* ch = wav_bytes + pos;
        const uint32_t csize = ReadU32LE(ch + 4);
        pos += 8u;
        if (pos > len) break;
        const size_t avail = std::min<size_t>(csize, len - pos);

        if (std::memcmp(ch, "fmt ", 4) == 0 && avail >= 16u) {
            audio_fmt = ReadU16LE(wav_bytes + pos + 0);
            channels = ReadU16LE(wav_bytes + pos + 2);
            sample_rate = ReadU32LE(wav_bytes + pos + 4);
            bits_per_sample = ReadU16LE(wav_bytes + pos + 14);
            if (audio_fmt == 0xFFFEu && avail >= 40u) {
                audio_fmt = ReadU16LE(wav_bytes + pos + 24);
            }
        } else if (std::memcmp(ch, "data", 4) == 0 && avail > 0) {
            data_ptr = wav_bytes + pos;
            data_size = static_cast<uint32_t>(avail);
            break;
        }
        pos += csize + (csize & 1u);
    }

    if (!data_ptr || data_size == 0 || channels == 0 || channels > 2 ||
        sample_rate < 8000u || sample_rate > 96000u) {
        return false;
    }
    if (!((audio_fmt == 1u && (bits_per_sample == 16u || bits_per_sample == 24u)) ||
          (audio_fmt == 3u && bits_per_sample == 32u))) {
        return false;
    }

    const size_t bytes_per_sample = bits_per_sample / 8u;
    const size_t frame_bytes = bytes_per_sample * channels;
    if (frame_bytes == 0) return false;
    const size_t src_frames = data_size / frame_bytes;
    if (src_frames == 0) return false;

    // Limita a duração decodificada a 10 minutos para não gastar memória demais com arquivos WAV quaisquer
    const size_t max_src_frames = static_cast<size_t>(sample_rate) * 600u;
    const size_t used_frames = std::min(src_frames, max_src_frames);

    std::vector<float> src_mono(used_frames, 0.0f);
    for (size_t i = 0; i < used_frames; ++i) {
        float acc = 0.0f;
        for (uint16_t c = 0; c < channels; ++c) {
            const uint8_t* sp = data_ptr + i * frame_bytes + c * bytes_per_sample;
            float v = 0.0f;
            if (audio_fmt == 1u && bits_per_sample == 16u) {
                const int16_t s16 = static_cast<int16_t>(ReadU16LE(sp));
                v = static_cast<float>(s16) / 32768.0f;
            } else if (audio_fmt == 1u && bits_per_sample == 24u) {
                int32_t s24 = static_cast<int32_t>(sp[0]) |
                              (static_cast<int32_t>(sp[1]) << 8) |
                              (static_cast<int32_t>(sp[2]) << 16);
                if (s24 & 0x800000) s24 |= ~0xFFFFFF;
                v = static_cast<float>(s24) / 8388608.0f;
            } else if (audio_fmt == 3u && bits_per_sample == 32u) {
                float f = 0.0f;
                std::memcpy(&f, sp, sizeof(float));
                v = std::isfinite(f) ? std::clamp(f, -1.0f, 1.0f) : 0.0f;
            }
            acc += v;
        }
        src_mono[i] = acc / static_cast<float>(channels);
    }

    // Reamostra o mono para kAudioSampleRate (48 kHz) com interpolação linear suave
    const size_t out_frames = std::max<size_t>(
        1u, static_cast<size_t>((static_cast<uint64_t>(used_frames) * kAudioSampleRate) / sample_rate));
    out.pcm_48k_mono.resize(out_frames);
    if (sample_rate == static_cast<uint32_t>(kAudioSampleRate)) {
        out.pcm_48k_mono = std::move(src_mono);
    } else {
        const double ratio = static_cast<double>(sample_rate) / static_cast<double>(kAudioSampleRate);
        for (size_t i = 0; i < out_frames; ++i) {
            const double src_pos = static_cast<double>(i) * ratio;
            const size_t idx0 = std::min(static_cast<size_t>(src_pos), used_frames - 1);
            const size_t idx1 = std::min(idx0 + 1, used_frames - 1);
            const float frac = static_cast<float>(src_pos - static_cast<double>(idx0));
            out.pcm_48k_mono[i] = src_mono[idx0] * (1.0f - frac) + src_mono[idx1] * frac;
        }
    }

    out.source_sample_rate = sample_rate;
    out.source_channels = channels;
    MeasureVoiceNote(out);
    return true;
}

void MeasureVoiceNote(DecodedVoiceNote& out) {
    out.duration_ms = std::max<uint32_t>(
        100u, static_cast<uint32_t>((static_cast<uint64_t>(out.pcm_48k_mono.size()) * 1000ULL) / kAudioSampleRate));

    // Calcula 32 barras de forma de onda RMS normalizadas para a visualização caprichada estilo Discord
    float max_rms = 0.02f;
    std::array<float, kVoiceNoteWaveformBars> raw_bars{};
    const size_t total = out.pcm_48k_mono.size();
    for (size_t b = 0; b < kVoiceNoteWaveformBars; ++b) {
        const size_t s0 = (b * total) / kVoiceNoteWaveformBars;
        const size_t s1 = std::max(s0 + 1, ((b + 1) * total) / kVoiceNoteWaveformBars);
        const size_t e1 = std::min(s1, total);
        double sq = 0.0;
        for (size_t i = s0; i < e1; ++i) {
            const float v = out.pcm_48k_mono[i];
            sq += static_cast<double>(v) * v;
        }
        const float rms = static_cast<float>(std::sqrt(sq / static_cast<double>(std::max<size_t>(1u, e1 - s0))));
        raw_bars[b] = rms;
        if (rms > max_rms) max_rms = rms;
    }
    for (size_t b = 0; b < kVoiceNoteWaveformBars; ++b) {
        // A curva perceptual (sqrt) deixa as sílabas baixas legíveis ao lado dos picos altos
        const float norm = std::clamp(raw_bars[b] / max_rms, 0.0f, 1.0f);
        out.waveform_bars[b] = std::clamp(0.12f + 0.88f * std::sqrt(norm), 0.12f, 1.0f);
    }
}

bool LoadVoiceNoteWavFile(const std::string& utf8_path, DecodedVoiceNote& out) {
    out = DecodedVoiceNote{};
    std::wstring wp = Utf8ToWideLocal(utf8_path);
    if (wp.empty()) return false;
    HANDLE h = CreateFileW(wp.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE,
                           nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE) return false;
    LARGE_INTEGER fsz{};
    if (!GetFileSizeEx(h, &fsz) || fsz.QuadPart < 44 || fsz.QuadPart > 16LL * 1024 * 1024) {
        CloseHandle(h);
        return false;
    }
    std::vector<uint8_t> bytes(static_cast<size_t>(fsz.QuadPart));
    size_t got_total = 0;
    while (got_total < bytes.size()) {
        DWORD chunk = static_cast<DWORD>(std::min<size_t>(bytes.size() - got_total, 1u << 20));
        DWORD got = 0;
        if (!ReadFile(h, bytes.data() + got_total, chunk, &got, nullptr) || got == 0) {
            CloseHandle(h);
            return false;
        }
        got_total += got;
    }
    CloseHandle(h);
    return DecodeVoiceNoteWav(bytes.data(), bytes.size(), out);
}

} // namespace velox
