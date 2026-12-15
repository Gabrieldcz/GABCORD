#pragma once

// Último pacote de voz de cada pessoa, sem trava: a interface pergunta "quem está falando?" várias vezes por
// quadro e cada pergunta disputava a mesma trava que a saída de som usa para decodificar.

#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>

namespace velox {

class RecentVoiceTable {
public:
    static constexpr size_t kSlots = 64;

    // Só quem já está protegido pela trava dos peers escreve (um escritor por vez)
    void Touch(uint32_t peer_id, uint32_t now_ms) {
        const uint64_t v = Pack(peer_id, now_ms);
        size_t alvo = kSlots;
        uint32_t mais_velho = 0;
        for (size_t i = 0; i < kSlots; ++i) {
            const size_t k = (peer_id + i) % kSlots;
            const uint64_t cur = slots_[k].load(std::memory_order_relaxed);
            if (cur == 0 || static_cast<uint32_t>(cur >> 32) == peer_id) {
                slots_[k].store(v, std::memory_order_release);
                return;
            }
            const uint32_t idade = now_ms - static_cast<uint32_t>(cur);
            if (alvo == kSlots || idade > mais_velho) {
                alvo = k;
                mais_velho = idade;
            }
        }
        slots_[alvo].store(v, std::memory_order_release); // tabela cheia: sai quem falou há mais tempo
    }

    bool HeardWithin(uint32_t peer_id, uint32_t now_ms, uint32_t window_ms) const {
        for (size_t i = 0; i < kSlots; ++i) {
            const uint64_t cur = slots_[(peer_id + i) % kSlots].load(std::memory_order_acquire);
            if (cur == 0) return false;
            if (static_cast<uint32_t>(cur >> 32) == peer_id) {
                return static_cast<int32_t>(now_ms - static_cast<uint32_t>(cur)) < static_cast<int32_t>(window_ms);
            }
        }
        return false;
    }

    void Clear() {
        for (auto& s : slots_) s.store(0, std::memory_order_release);
    }

private:
    static uint64_t Pack(uint32_t id, uint32_t ms) {
        const uint64_t v = (static_cast<uint64_t>(id) << 32) | ms;
        return v == 0 ? 1u : v;
    }
    std::array<std::atomic<uint64_t>, kSlots> slots_{};
};

} // namespace velox
