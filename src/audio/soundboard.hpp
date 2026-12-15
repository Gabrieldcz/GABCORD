#pragma once

// Soundboard estilo Discord: sons curtos que tocam NA CALL saindo do seu microfone (e você também ouve).
// Sons padrão sintetizados na hora (sem arquivo de asset) + sons personalizados do grupo (Opus guardado no servidor).
// Nada é sintetizado/decodificado até abrir o painel ou tocar; sem thread própria (mixado nas threads de áudio).

#include "common/soundboard_format.hpp"

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

namespace velox {

using SoundPcm = std::shared_ptr<const std::vector<float>>; // mono 48 kHz

struct BuiltinSoundDef {
    const char* id;    // "builtin:buzina"
    const char* name;  // nome mostrado no botão
    const char* emoji; // símbolo (UTF-8) da paleta abaixo
};

// Sons padrão (8+) com nome; o PCM é sintetizado só no primeiro uso e fica em cache
const std::vector<BuiltinSoundDef>& BuiltinSounds();
SoundPcm BuiltinSoundPcm(size_t index);

// Paleta de símbolos que o app consegue desenhar (fonte Segoe UI Symbol mesclada na interface)
constexpr size_t kSoundboardEmojiCount = 24;
extern const char* const kSoundboardEmojiPalette[kSoundboardEmojiCount];
extern const uint16_t kSoundboardEmojiCodepoints[kSoundboardEmojiCount];

// Contêiner GSB1 (veja common/soundboard_format.hpp): corta em 5 s e comprime em Opus mono ~64 kbps
std::vector<uint8_t> EncodeSoundClip(const std::vector<float>& mono48k);
bool DecodeSoundClip(const uint8_t* data, size_t len, std::vector<float>& out_mono48k);

// Decodifica .wav/.mp3/.ogg/... com o Media Foundation para mono 48 kHz, tira o silêncio do começo e corta em max_ms
// Arquivo maior que max_bytes é recusado
bool DecodeAudioFileToMono48k(const std::string& utf8_path, uint32_t max_ms, std::vector<float>& out, std::string& err,
                              uint64_t max_bytes = kSoundFileMaxBytes);

// Reamostra para 48 kHz com filtro: sem ele, o agudo de um arquivo de 96 kHz dobrava para dentro da voz como chiado.
// Devolve no máximo max_out amostras
std::vector<float> ResampleTo48k(const float* in, size_t n, uint32_t rate, size_t max_out);

// Mixer de sons de disparo único (até 4 ao mesmo tempo). Thread-safe; HasActive() é só um atomic.
class PcmOneShotMixer {
public:
    void Play(SoundPcm pcm, float gain);
    bool MixMono(float* out, size_t frames);           // soma no buffer mono; true se tocou algo
    bool MixStereo(float* out_lr, size_t frames);      // soma no buffer estéreo intercalado
    bool HasActive() const { return active_.load(std::memory_order_acquire); }
    void Clear();

private:
    struct Voice {
        SoundPcm pcm;
        size_t pos = 0;
        float gain = 1.0f;
        size_t end = 0;                     // onde a voz para (fim do som, ou fim da rampa se foi substituída)
        size_t fade_from = static_cast<size_t>(-1); // início da rampa de saída (voz substituída por uma nova)
    };
    static float GainAt(const Voice& v, size_t p);
    mutable std::mutex mtx_;
    std::vector<Voice> voices_;
    std::atomic<bool> active_{false};
};

// Mistura o efeito no quadro de voz que vai ser ENVIADO (depois do supressor de ruído/gate, para não ser cortado).
// Mutado: descarta o efeito e não mistura nada. Devolve true se o quadro tem som do soundboard.
bool MixSoundboardIntoVoiceFrame(PcmOneShotMixer& mixer, float* mono_frame, size_t frames, bool muted);

// Anti-spam: um som a cada kSoundboardCooldownMs
class SoundboardCooldown {
public:
    explicit SoundboardCooldown(uint32_t cooldown_ms = kSoundboardCooldownMs) : cooldown_ms_(cooldown_ms) {}
    bool TryAcquire(uint32_t now_ms);
    uint32_t RemainingMs(uint32_t now_ms) const;
    void Reset();

private:
    mutable std::mutex mtx_;
    uint32_t cooldown_ms_;
    uint32_t last_ms_ = 0;
    bool used_ = false;
};

} // namespace velox
