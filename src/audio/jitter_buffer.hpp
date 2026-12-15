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

// Colchão extra por pessoa: cada vez que a voz dela seca no meio da fala (o pacote existia, mas chegou tarde)
// conta um engasgo. Dois em 10 s = este caminho não dá conta do colchão atual: sobe 20 ms, até mais 100 ms.
// Cada 15 s de voz lisa devolve 20 ms. Um engasgo solto não muda nada.
class JitterCushion {
public:
    static constexpr uint32_t kMaxExtra = 5;

    uint32_t Extra() const { return extra_; }

    // true = o colchão cresceu agora (quem chama espera encher de novo antes de voltar a tocar)
    bool OnStarved(uint32_t now_ms) {
        last_event_ms_ = now_ms;
        const bool repetido = armed_ && (now_ms - first_ms_) <= 10000u;
        if (!repetido) {
            armed_ = true;
            first_ms_ = now_ms;
            return false;
        }
        armed_ = false;
        if (extra_ >= kMaxExtra) return false;
        ++extra_;
        return true;
    }

    void OnPlayed(uint32_t now_ms) {
        if (extra_ == 0 || now_ms - last_event_ms_ < 15000u) return;
        --extra_;
        last_event_ms_ = now_ms;
    }

private:
    uint32_t extra_ = 0;
    uint32_t first_ms_ = 0;
    uint32_t last_event_ms_ = 0;
    bool armed_ = false;
};

// Drenagem do jitter buffer: se a fila fica acima do alvo + 2 por ~1 s (rede que atrasou e depois
// entregou tudo de uma vez), descarta um quadro de 20 ms para a latência voltar ao alvo.
// Primeiro só descarta quadro de baixa energia (silêncio entre palavras, ninguém percebe);
// se passar 'force_after_ms' a mais sem achar silêncio, descarta mesmo assim.
// Fila MUITO acima do alvo (6 quadros = 120 ms de atraso a mais, típico de quando o PC ou a rede travou e
// entregou tudo junto): não espera 1 s, recupera na hora com um descarte a cada 60 ms. Com a emenda suave de
// BlendDroppedFrame isso soa como fala um pouco acelerada por meio segundo, não como robô nem como atraso.
struct JitterDrainPolicy {
    enum Action { kNone = 0, kDropIfQuiet = 1, kDropNow = 2 };

    uint32_t over_since_ms = 0;
    uint32_t dropped_total = 0;

    size_t far_above = 6; // música do bot usa mais: lá o atraso não atrapalha e acelerar se ouve
    static constexpr uint32_t kFastEveryMs = 60;

    Action Check(size_t buffered, size_t target, uint32_t now_ms, uint32_t force_after_ms) {
        if (buffered >= target + far_above) recovering_ = true;
        if (buffered <= target + 1) recovering_ = false;
        if (recovering_) {
            if (dropped_total != 0 && now_ms - last_drop_ms_ < kFastEveryMs) return kNone;
            return kDropNow;
        }
        if (buffered <= target + 2) {
            over_since_ms = 0;
            // Dois quadros de sobra parados ali (o começo da frase chega em rajada): 40 ms de atraso à toa até a pessoa
            // parar de falar. Devolve na primeira pausa entre palavras, sem nunca cortar som.
            if (buffered < target + 2 || far_above > 6) {
                spare_since_ms_ = 0;
            } else if (spare_since_ms_ == 0) {
                spare_since_ms_ = now_ms | 1u;
            } else if (now_ms - spare_since_ms_ >= 200u) {
                return kDropIfQuiet;
            }
            return kNone;
        }
        spare_since_ms_ = 0;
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
        last_drop_ms_ = now_ms;
        spare_since_ms_ = 0;
        const uint32_t v = now_ms - 800u;
        over_since_ms = (v == 0) ? 1u : v;
    }

    void Reset() {
        over_since_ms = 0;
        spare_since_ms_ = 0;
        recovering_ = false;
    }

    // Emenda o quadro descartado com o seguinte: começa no som do descartado (que continua o que já tocou) e
    // termina no seguinte. Sem isso cada descarte no meio da fala era um degrau na onda (estalo).
    static void BlendDroppedFrame(const float* dropped, float* next_io, size_t frames, int channels) {
        if (!dropped || !next_io || frames == 0) return;
        for (size_t i = 0; i < frames; ++i) {
            const float t = static_cast<float>(i + 1) / static_cast<float>(frames);
            for (int c = 0; c < channels; ++c) {
                const size_t k = i * static_cast<size_t>(channels) + static_cast<size_t>(c);
                next_io[k] = dropped[k] + (next_io[k] - dropped[k]) * t;
            }
        }
    }

    static bool IsQuiet(const float* pcm, size_t n) {
        if (!pcm || n == 0) return true;
        double sq = 0.0;
        for (size_t i = 0; i < n; ++i) sq += static_cast<double>(pcm[i]) * pcm[i];
        return (sq / static_cast<double>(n)) < (0.01 * 0.01); // abaixo de -40 dBFS
    }

private:
    uint32_t last_drop_ms_ = 0;
    uint32_t spare_since_ms_ = 0;
    bool recovering_ = false;
};

} // namespace velox
