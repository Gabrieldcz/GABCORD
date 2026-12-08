#pragma once

// Jitter buffer de áudio sem alocação por pacote: anel fixo indexado pelo número de sequência.
// A memória é reservada uma vez por peer (32 x 1,2 KB); depois disso chegar e tocar pacotes não aloca nada.
// Quem usa garante que os pacotes guardados ficam dentro de uma janela menor que a capacidade
// (o áudio já descarta saltos de mais de 30 pacotes), então duas sequências nunca disputam o mesmo slot.

#include <array>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <vector>

namespace velox {

class JitterRing {
public:
    static constexpr size_t kMaxPacket = 1200;
    static constexpr uint32_t kDefaultCapacity = 32;

    explicit JitterRing(uint32_t capacity = kDefaultCapacity) { slots_.resize(capacity == 0 ? 1 : capacity); }

    size_t size() const { return count_; }
    bool empty() const { return count_ == 0; }
    uint32_t capacity() const { return static_cast<uint32_t>(slots_.size()); }

    void clear() {
        for (auto& s : slots_) s.used = false;
        count_ = 0;
    }

    bool Put(uint32_t seq, const uint8_t* data, size_t len) {
        if (!data || len == 0 || len > kMaxPacket) return false;
        Slot& s = slots_[seq % slots_.size()];
        if (!s.used) ++count_;
        s.used = true;
        s.seq = seq;
        s.len = static_cast<uint16_t>(len);
        std::memcpy(s.data.data(), data, len);
        return true;
    }

    // Ponteiro para o pacote 'seq' (nullptr se não chegou)
    const uint8_t* Find(uint32_t seq, size_t& len) const {
        const Slot& s = slots_[seq % slots_.size()];
        if (!s.used || s.seq != seq) return nullptr;
        len = s.len;
        return s.data.data();
    }

    bool Contains(uint32_t seq) const {
        const Slot& s = slots_[seq % slots_.size()];
        return s.used && s.seq == seq;
    }

    bool Erase(uint32_t seq) {
        Slot& s = slots_[seq % slots_.size()];
        if (!s.used || s.seq != seq) return false;
        s.used = false;
        --count_;
        return true;
    }

    // Sequência mais antiga guardada, contando a partir de 'ref' (aguenta a volta do contador de 32 bits)
    bool Oldest(uint32_t ref, uint32_t& out) const {
        bool found = false;
        int32_t best = 0;
        for (const auto& s : slots_) {
            if (!s.used) continue;
            const int32_t d = static_cast<int32_t>(s.seq - ref);
            if (!found || d < best) {
                best = d;
                out = s.seq;
                found = true;
            }
        }
        return found;
    }

    bool EraseOldest(uint32_t ref) {
        uint32_t seq = 0;
        return Oldest(ref, seq) && Erase(seq);
    }

private:
    struct Slot {
        uint32_t seq = 0;
        uint16_t len = 0;
        bool used = false;
        std::array<uint8_t, kMaxPacket> data{};
    };
    std::vector<Slot> slots_;
    size_t count_ = 0;
};

// Drenagem do jitter buffer: se a fila fica acima do alvo + 2 por ~1 s (rede que atrasou e depois
// entregou tudo de uma vez), descarta um quadro de 20 ms para a latência voltar ao alvo.
// Primeiro só descarta quadro de baixa energia (silêncio entre palavras, ninguém percebe);
// se passar 'force_after_ms' a mais sem achar silêncio, descarta mesmo assim.
struct JitterDrainPolicy {
    enum Action { kNone = 0, kDropIfQuiet = 1, kDropNow = 2 };

    uint32_t over_since_ms = 0;
    uint32_t dropped_total = 0;

    Action Check(size_t buffered, size_t target, uint32_t now_ms, uint32_t force_after_ms) {
        if (buffered <= target + 2) {
            over_since_ms = 0;
            return kNone;
        }
        if (over_since_ms == 0) {
            over_since_ms = (now_ms == 0) ? 1u : now_ms;
            return kNone;
        }
        const uint32_t el = now_ms - over_since_ms;
        if (el < 1000u) return kNone;
        if (el >= 1000u + force_after_ms) return kDropNow;
        return kDropIfQuiet;
    }

    // Depois de um descarte, o próximo pode vir 200 ms depois se ainda estiver acima do alvo
    void OnDropped(uint32_t now_ms) {
        ++dropped_total;
        const uint32_t v = now_ms - 800u;
        over_since_ms = (v == 0) ? 1u : v;
    }

    void Reset() { over_since_ms = 0; }

    static bool IsQuiet(const float* pcm, size_t n) {
        if (!pcm || n == 0) return true;
        double sq = 0.0;
        for (size_t i = 0; i < n; ++i) sq += static_cast<double>(pcm[i]) * pcm[i];
        return (sq / static_cast<double>(n)) < (0.01 * 0.01); // abaixo de -40 dBFS
    }
};

} // namespace velox
