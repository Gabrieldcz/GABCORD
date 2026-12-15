// Testes de áudio e vídeo que rodam sem hardware (DSP, jitter buffer, mixers, soundboard).
// Rodam junto com a suíte toda ou com --audio-only.

#include "audio/audio_dsp.hpp"
#include "audio/voice_note.hpp"

#include <cmath>
#include <cstdio>
#include <vector>

using namespace velox;

namespace {

int g_midia_failures = 0;

#define MCHECK(cond, msg) do { \
    if (!(cond)) { \
        std::fprintf(stderr, "  [FAIL] %s (line %d)\n", msg, __LINE__); \
        ++g_midia_failures; \
    } else { \
        std::printf("  [PASS] %s\n", msg); \
    } \
} while (0)

void TestSoftClip() {
    // Sem degrau: varrendo a entrada, a saída nunca pula nem desce, e nunca passa do teto
    bool monotonic = true;
    bool bounded = true;
    float max_step = 0.0f;
    float prev = SoftClipSample(0.0f, 0.90f, 0.99f);
    for (int i = 1; i <= 40000; ++i) {
        const float x = static_cast<float>(i) * 0.0001f; // 0 .. 4
        const float y = SoftClipSample(x, 0.90f, 0.99f);
        if (y < prev) monotonic = false;
        if (std::fabs(y) > 0.99f) bounded = false;
        max_step = std::fmax(max_step, y - prev);
        prev = y;
        if (std::fabs(SoftClipSample(-x, 0.90f, 0.99f) + y) > 1e-6f) bounded = false; // simétrica
    }
    MCHECK(monotonic && bounded && max_step <= 0.00011f,
           "SoftClipSample: curva contínua, simétrica e sempre abaixo do teto");
    MCHECK(SoftClipSample(0.5f, 0.90f, 0.99f) == 0.5f && SoftClipSample(0.9f, 0.90f, 0.99f) == 0.9f,
           "SoftClipSample: abaixo do joelho o sinal passa intacto");
    MCHECK(SoftClipSample(0.9001f, 0.90f, 0.99f) > 0.899f,
           "SoftClipSample: logo acima do joelho não cai para 0,69 como o tanh antigo");
    MCHECK(SoftClipSample(NAN, 0.90f, 0.99f) == 0.0f && SoftClipSample(INFINITY, 0.90f, 0.99f) == 0.0f,
           "SoftClipSample: NaN/infinito viram silêncio");
}

void TestVoiceNoteLoudPeaks() {
    // Mensagem de voz com picos de 0,95: o limitador não pode derrubar o pico para ~0,70
    std::vector<float> pcm(static_cast<size_t>(kAudioSampleRate) / 2);
    for (size_t i = 0; i < pcm.size(); ++i) {
        pcm[i] = 0.95f * static_cast<float>(std::sin(2.0 * 3.14159265358979 * 100.0 * static_cast<double>(i) / kAudioSampleRate));
    }
    std::vector<uint8_t> wav;
    DecodedVoiceNote dec;
    const bool ok = EncodeVoiceNoteWav24k(pcm.data(), pcm.size(), wav) && DecodeVoiceNoteWav(wav.data(), wav.size(), dec);
    float peak = 0.0f;
    for (float v : dec.pcm_48k_mono) peak = std::fmax(peak, std::fabs(v));
    MCHECK(ok && peak > 0.93f && peak < 1.0f, "Mensagem de voz: pico de 0,95 sai suave perto de 0,95, sem degrau");
}

} // namespace

int RunMidiaTests() {
    std::printf("\n=== Mídia: áudio e vídeo sem hardware ===\n");
    g_midia_failures = 0;
    TestSoftClip();
    TestVoiceNoteLoudPeaks();
    return g_midia_failures;
}
