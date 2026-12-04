#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <mutex>
#include <vector>

namespace velox {

enum class SoundCue : uint8_t {
    CallJoin      = 0, // Você entrou num canal de voz (carrilhão quente e animado de dois tons)
    CallLeave     = 1, // Você saiu / desconectou do canal de voz (carrilhão suave descendente)
    PeerJoin      = 2, // Outro usuário entrou no seu canal de voz ("pop" nítido e simpático para cima)
    PeerLeave     = 3, // Outro usuário saiu do seu canal de voz (queda suave e abafada)
    Mute          = 4, // Microfone local mutado
    Unmute        = 5, // Microfone local desmutado
    Deafen        = 6, // Áudio local ensurdecido
    Undeafen      = 7, // Áudio local desensurdecido
    StreamStart   = 8, // Alguém começou a compartilhar a tela na sua call
    MessageNotify = 9, // Gota discreta de notificação do chat
    Count         = 10
};

// Sintetizador de som estéreo float 48 kHz sem dependências e mixer polifônico em tempo real.
// Mixado direto dentro do AudioEngine::RenderLoop() com latência de ~0ms e nenhum arquivo WAV de asset.
class SoundEffectsMixer {
public:
    SoundEffectsMixer();

    void Play(SoundCue cue, float gain = 1.0f);
    void Clear();

    // Soma os sinais estéreo ativos ao stereo_out[frames * 2] intercalado.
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
