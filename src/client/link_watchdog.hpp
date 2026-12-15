#pragma once

#include <algorithm>
#include <cstdint>

namespace velox {

// Espera antes de cada tentativa de reconexão. A primeira é quase imediata (a maioria das quedas é uma oscilação
// curta, e cada segundo é um segundo fora da call); dali em diante 1,5 s dobrando até 30 s.
inline uint32_t ReconnectBaseDelayMs(uint32_t attempt) {
    if (attempt == 0) return 300u;
    const uint32_t step = std::min<uint32_t>(attempt - 1u, 5u);
    return std::min<uint32_t>(1500u << step, 30000u);
}

// Decide se a conexão com o servidor morreu. Silêncio longo só conta quando este PC estava acordado para ouvir:
// se a própria thread ficou parada (jogo tomando a CPU toda, PC suspenso), o servidor não teve o que responder,
// então o prazo recomeça com 10 s para a resposta do próximo keepalive chegar.
class LinkWatchdog {
public:
    static constexpr uint32_t kStallMs = 3000;
    static constexpr uint32_t kGraceMs = 10000;

    // Chamar em toda volta do laço. Devolve true na volta seguinte a uma parada do próprio PC.
    bool Tick(uint32_t now_ms) {
        const bool stalled = started_ && (now_ms - last_tick_ms_) >= kStallMs;
        started_ = true;
        last_tick_ms_ = now_ms;
        if (stalled) {
            grace_until_ms_ = now_ms + kGraceMs;
            in_grace_ = true;
        } else if (in_grace_ && static_cast<int32_t>(now_ms - grace_until_ms_) >= 0) {
            in_grace_ = false;
        }
        return stalled;
    }

    bool Dead(uint32_t now_ms, uint32_t last_rx_ms, uint32_t limit_ms) const {
        return last_rx_ms != 0 && !in_grace_ && static_cast<int32_t>(now_ms - last_rx_ms) > static_cast<int32_t>(limit_ms);
    }

private:
    bool started_ = false;
    bool in_grace_ = false;
    uint32_t last_tick_ms_ = 0;
    uint32_t grace_until_ms_ = 0;
};

} // namespace velox
