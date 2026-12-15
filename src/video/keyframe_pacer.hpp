#pragma once

// Quando pedir quadro-chave enquanto a imagem está esperando um. O pedido vai por UDP e pode se perder: repete a
// cada 600 ms até chegar. Mas se quem não deu conta foi ESTE PC (fila de decodificação cheia), pedir sem parar só
// piora: quadro-chave é grande, atrasa de novo e ainda derruba a qualidade para todo mundo que assiste. Aí espera
// 1,2 s, 2,4 s... até 4,8 s entre as tentativas, e esquece depois de 10 s sem transbordar.

#include <algorithm>
#include <atomic>
#include <cstdint>

namespace velox {

class KeyframePacer {
public:
    // Chamar a cada quadro descartado por falta de referência
    bool ShouldRequest(uint32_t now_ms) {
        if (has_request_ && now_ms - last_request_ms_ < 600u) return false;
        if (hold_ms_ > 0 && now_ms - overflow_ms_ < hold_ms_) return false;
        has_request_ = true;
        last_request_ms_ = now_ms;
        return true;
    }

    void OnOverflow(uint32_t now_ms) {
        const bool repetido = has_overflow_ && now_ms - overflow_ms_ < 10000u;
        hold_ms_ = repetido ? std::min<uint32_t>(4800u, std::max<uint32_t>(1200u, hold_ms_ * 2u)) : 0u;
        has_overflow_ = true;
        overflow_ms_ = now_ms;
    }

private:
    bool has_request_ = false;
    bool has_overflow_ = false;
    uint32_t last_request_ms_ = 0;
    uint32_t overflow_ms_ = 0;
    uint32_t hold_ms_ = 0;
};

// Lado de quem transmite. Cada pedido chega duas vezes (por UDP, rápido, e por TCP, garantido) e várias pessoas
// pedem juntas quando a rede engasga: um quadro-chave atende todo mundo. Thread-safe: UDP e TCP são threads diferentes.
class KeyframeRequestMerger {
public:
    static constexpr uint32_t kWindowMs = 250;

    // true = pedido novo, que precisa de um quadro-chave; false = o mesmo pedido de agora há pouco
    bool OnRequest(uint32_t now_ms) {
        const uint32_t now = now_ms | 1u; // 0 = ainda nenhum
        uint32_t last = last_ms_.load(std::memory_order_relaxed);
        do {
            if (last != 0 && now - last < kWindowMs) return false;
        } while (!last_ms_.compare_exchange_weak(last, now, std::memory_order_relaxed));
        return true;
    }

private:
    std::atomic<uint32_t> last_ms_{0};
};

} // namespace velox
