#pragma once

// Vigia da tela compartilhada e da câmera: quando capturar + converter + codificar não cabe no tempo de um
// quadro, baixa primeiro o fps e depois a resolução, em degraus, e volta quando sobra folga. Sem isso o PC afogado
// insistia em 60 fps que não conseguia entregar: engasgava o vídeo de quem assiste e o próprio jogo.

#include <algorithm>
#include <cstdint>
#include <utility>

namespace velox {

class VideoLoadGuard {
public:
    static constexpr int kMaxLevel = 4;

    // allow_scale = false: só mexe no fps (câmera: a resolução vem do aparelho)
    explicit VideoLoadGuard(bool allow_scale = true) : max_level_(allow_scale ? kMaxLevel : 2) {}

    int level() const { return level_; }

    uint32_t FpsCap(uint32_t wanted_fps) const {
        static constexpr uint32_t pct[kMaxLevel + 1] = {100, 66, 50, 50, 34};
        return std::max(std::min(wanted_fps, 15u), wanted_fps * pct[level_] / 100u);
    }
    uint32_t ScalePct() const {
        static constexpr uint32_t pct[kMaxLevel + 1] = {100, 100, 100, 75, 50};
        return pct[level_];
    }

    // Um quadro tentado: tempo de trabalho, atraso para acordar e se o encoder ainda estava ocupado com o anterior
    void OnFrame(float work_ms, float late_ms, bool encoder_busy, float interval_ms) {
        ++n_;
        work_sum_ += work_ms;
        interval_sum_ += std::max(1.0f, interval_ms);
        if (encoder_busy) ++busy_;
        if (late_ms > 5.0f) late_sum_ += late_ms; // até 5 ms é a folga normal do timer
    }

    // Chamar sempre que quiser; avalia uma janela por segundo. true = o degrau mudou
    bool Evaluate(uint32_t now_ms) {
        if (!started_) {
            started_ = true;
            window_ms_ = now_ms;
            return false;
        }
        if (now_ms - window_ms_ < 1000u || n_ == 0) return false;
        const float n = static_cast<float>(n_);
        const float load = work_sum_ / interval_sum_;
        const float busy = static_cast<float>(busy_) / n;
        // Fatia do tempo em que a thread queria rodar e não conseguiu (contar quadros atrasados engana: num PC
        // afogado ela roda vários seguidos quando enfim ganha a CPU)
        const float late = late_sum_ / static_cast<float>(now_ms - window_ms_);
        cpu_starved_ = late > 0.25f;
        const bool few = interval_sum_ < 0.7f * static_cast<float>(now_ms - window_ms_);
        const bool over = load > 0.75f || busy > 0.15f || cpu_starved_;
        const bool calm = load < 0.45f && busy_ == 0 && late < 0.05f;
        // Menos quadros do que cabiam na janela também levanta a suspeita (a thread pode perder a vez fora da conta
        // medida). Tela parada cai aqui à toa, mas a conferência custa 5 ms por segundo.
        probe_ = !cpu_starved_ && (over || few);
        window_ms_ = now_ms;
        n_ = busy_ = 0;
        work_sum_ = interval_sum_ = late_sum_ = 0.0f;

        if (over) {
            calm_since_ms_ = 0;
            if (++bad_windows_ < 2 || level_ >= max_level_) return false;
            bad_windows_ = 0;
            ++level_;
            // Piorou logo depois de devolver qualidade: espera o dobro na próxima vez
            if (last_up_ms_ != 0 && now_ms - last_up_ms_ < 30000u) wait_ms_ = std::min<uint32_t>(wait_ms_ * 2u, 160000u);
            return true;
        }
        bad_windows_ = 0;
        if (level_ == 0 || !calm) {
            calm_since_ms_ = 0;
            return false;
        }
        if (calm_since_ms_ == 0) {
            calm_since_ms_ = now_ms | 1u;
            return false;
        }
        if (now_ms - calm_since_ms_ < wait_ms_) return false;
        --level_;
        calm_since_ms_ = 0;
        last_up_ms_ = now_ms | 1u;
        return true;
    }

    // Parou de processar quadros (ninguém assistindo): sem isto o último veredito valia para sempre, e a thread ociosa
    // voltava para a prioridade alta a cada volta, no meio do jogo
    void Pause() {
        started_ = cpu_starved_ = false;
        n_ = busy_ = 0;
        work_sum_ = interval_sum_ = late_sum_ = 0.0f;
        bad_windows_ = 0;
        calm_since_ms_ = 0;
    }

    // A thread não está conseguindo a CPU na hora marcada (jogo em prioridade alta)
    bool CpuStarved() const { return cpu_starved_; }
    // Uma vez por janela sobrecarregada: vale conferir se a culpa é da CPU que não vem (StarvationBoost::Probe)
    bool TakeProbe() { return std::exchange(probe_, false); }

private:
    int max_level_ = kMaxLevel;
    int level_ = 0;
    bool started_ = false;
    bool cpu_starved_ = false;
    bool probe_ = false;
    uint32_t window_ms_ = 0;
    uint32_t n_ = 0, busy_ = 0;
    float work_sum_ = 0.0f, interval_sum_ = 0.0f, late_sum_ = 0.0f;
    int bad_windows_ = 0;
    uint32_t calm_since_ms_ = 0;
    uint32_t last_up_ms_ = 0;
    uint32_t wait_ms_ = 10000;
};

// Atraso de um quadro de câmera: quanto tempo depois de capturado ele chegou na thread, comparado com o melhor caso.
// Olhar só o intervalo entre quadros enganaria: no escuro a webcam sozinha cai para 15 fps e o PC está folgado.
// Até um quadro de atraso não conta: webcam que carimba a hora em passos de 16 ms parecia atrasada quase sempre, e a
// câmera caía para 15 fps num PC folgado. Quem perde a CPU para o jogo atrasa bem mais que isso.
class CaptureLag {
public:
    float OnFrame(int64_t capture_ts_us, int64_t now_us) {
        if (has_ && capture_ts_us <= last_ts_us_) return 0.0f; // aparelho que não carimba a hora: não dá para saber
        const int64_t normal = has_ ? std::clamp<int64_t>(capture_ts_us - last_ts_us_, 33333, 70000) : 33333;
        last_ts_us_ = capture_ts_us;
        const int64_t lag = now_us - capture_ts_us;
        // O melhor caso sobe devagar (0,1 ms por quadro) para acompanhar a deriva entre os relógios
        best_ = (!has_ || lag < best_) ? lag : best_ + 100;
        has_ = true;
        return static_cast<float>(std::max<int64_t>(0, lag - best_ - normal)) / 1000.0f;
    }

private:
    int64_t best_ = 0;
    int64_t last_ts_us_ = 0;
    bool has_ = false;
};

} // namespace velox
