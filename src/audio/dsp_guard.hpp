#pragma once

// Vigia do tratamento do microfone: cada quadro de 20 ms precisa ficar pronto bem antes dos 20 ms. Num PC
// afogado o RNNoise + Opus podem passar disso, a fila do microfone cresce e sua voz chega atrasada e picotada.
// Quando isso se repete, o vigia corta qualidade em degraus (Opus mais leve e depois sem RNNoise) e devolve
// quando sobra CPU. Quem decide é só o tempo medido: um pico solto não muda nada.

#include <algorithm>
#include <cstdint>

namespace velox {

class DspGuard {
public:
    enum Level { kFull = 0, kLightCodec = 1, kNoDenoise = 2 };

    static constexpr float kHighMs = 10.0f; // média acima disso = metade do tempo do quadro só em conta
    static constexpr float kLowMs = 4.0f;

    int level() const { return level_; }

    // cost_ms = tempo do quadro (tratamento + Opus); backlog_ms = fila do microfone depois dele
    int OnFrame(float cost_ms, uint32_t backlog_ms, uint32_t now_ms) {
        avg_ms_ += 0.12f * (std::min(cost_ms, 60.0f) - avg_ms_);
        // Fila alta só conta se as contas também estão lentas: logo depois de uma parada a fila existe, mas já escoa
        const bool sobrecarga = avg_ms_ > kHighMs || (backlog_ms >= 100u && avg_ms_ > kLowMs);
        if (sobrecarga) {
            calm_since_ms_ = 0;
            if (++bad_ >= 8 && level_ < kNoDenoise) {
                ++level_;
                bad_ = 0;
                avg_ms_ = 0.5f * (kHighMs + kLowMs); // dá tempo de ver o efeito do degrau novo
                // Voltou a piorar logo depois de devolver qualidade: espera o dobro na próxima (não fica indo e voltando)
                if (last_up_ms_ != 0 && now_ms - last_up_ms_ < 30000u) wait_ms_ = std::min<uint32_t>(wait_ms_ * 2u, 120000u);
            }
            return level_;
        }
        bad_ = 0;
        if (level_ == kFull) return level_;
        if (avg_ms_ > kLowMs) {
            calm_since_ms_ = 0;
        } else if (calm_since_ms_ == 0) {
            calm_since_ms_ = now_ms | 1u;
        } else if (now_ms - calm_since_ms_ >= wait_ms_) {
            --level_;
            last_up_ms_ = now_ms | 1u;
            calm_since_ms_ = 0;
        }
        return level_;
    }

private:
    float avg_ms_ = 0.0f;
    int level_ = kFull;
    int bad_ = 0;
    uint32_t calm_since_ms_ = 0;
    uint32_t last_up_ms_ = 0;
    uint32_t wait_ms_ = 10000;
};

} // namespace velox
