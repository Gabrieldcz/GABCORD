#pragma once

// Quanto som fica na fila do aparelho de saída. Fila curta = conversa sem atraso, mas qualquer engasgo do PC
// vira buraco. A fila começa em 60 ms, cresce 20 ms cada vez que seca e devolve 20 ms a cada 20 s sem secar:
// o PC folgado continua com o atraso de sempre e o PC afogado ganha folga sozinho.

#include <algorithm>
#include <cstdint>

namespace velox {

class RenderQueuePolicy {
public:
    static constexpr uint32_t kBaseMs = 60;
    static constexpr uint32_t kMaxMs = 160;
    static constexpr uint32_t kStepMs = 20;
    static constexpr uint32_t kCalmMs = 20000;

    uint32_t TargetMs() const { return target_ms_; }

    // A fila do aparelho chegou a zero com a chamada tocando
    void OnUnderrun(uint32_t now_ms) {
        last_change_ms_ = now_ms;
        // A mesma parada longa pode ser vista mais de uma vez enquanto a fila se recompõe: conta uma só
        if (had_underrun_ && now_ms - last_underrun_ms_ < 100u) return;
        had_underrun_ = true;
        last_underrun_ms_ = now_ms;
        target_ms_ = std::min(kMaxMs, target_ms_ + kStepMs);
    }

    void OnFrame(uint32_t now_ms) {
        if (target_ms_ <= kBaseMs || now_ms - last_change_ms_ < kCalmMs) return;
        target_ms_ -= kStepMs;
        last_change_ms_ = now_ms;
    }

private:
    uint32_t target_ms_ = kBaseMs;
    uint32_t last_change_ms_ = 0;
    uint32_t last_underrun_ms_ = 0;
    bool had_underrun_ = false;
};

} // namespace velox
