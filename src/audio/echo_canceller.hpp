#pragma once
// Cancelamento de eco para quem usa caixa de som: o microfone capta a voz dos outros saindo do alto-falante e eles se
// ouvem com atraso. Aqui sabemos exatamente o que foi mandado para o alto-falante, então dá para aprender como a sala
// devolve esse som (filtro adaptativo no domínio da frequência) e subtrair. Só roda com a opção ligada.

#include "audio/audio_dsp.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <cmath>
#include <complex>
#include <cstdint>
#include <cstring>
#include <vector>

namespace velox {

// O que a thread de saída mandou para o alto-falante, para a thread do microfone usar como referência.
// Um escritor e um leitor; as posições são contadas em amostras desde sempre, então um atraso de uma das threads
// não desalinha a referência (o filtro teria de reaprender).
class EchoReference {
public:
    static constexpr size_t kCapacity = 65536; // 1,36 s

    void Write(const float* interleaved_stereo, size_t frames) { // nullptr = silêncio
        const uint64_t w = written_.load(std::memory_order_relaxed);
        for (size_t i = 0; i < frames; ++i) {
            ring_[(w + i) % kCapacity].store(
                interleaved_stereo ? 0.5f * (interleaved_stereo[i * 2] + interleaved_stereo[i * 2 + 1]) : 0.0f,
                std::memory_order_relaxed);
        }
        written_.store(w + frames, std::memory_order_release);
    }

    // Devolve false quando a referência do quadro não está inteira (saída parada ou atrasada)
    bool Read(float* out, size_t frames) {
        const uint64_t w = written_.load(std::memory_order_acquire);
        stalled_ = (w == last_written_) ? std::min(stalled_ + 1, 1000) : 0;
        last_written_ = w;
        if (stalled_ > 5) { // saída parada (aparelho reabrindo): o que está no anel já tocou
            synced_ = false;
            std::fill_n(out, frames, 0.0f);
            return false;
        }
        const int64_t behind = static_cast<int64_t>(w) - static_cast<int64_t>(read_);
        if (!synced_ || behind > 14400 || behind < -4800) {
            // O som ainda passa pela fila do aparelho antes de tocar: ler até 15 ms atrás do que foi escrito continua
            // adiantado em relação ao eco, e sobra folga para o vai e vem entre as duas threads
            read_ = static_cast<int64_t>(w) - static_cast<int64_t>(frames) - 720;
            synced_ = true;
            ++resyncs_;
        }
        bool whole = true;
        for (size_t i = 0; i < frames; ++i) {
            const int64_t pos = read_ + static_cast<int64_t>(i);
            const bool have = pos >= 0 && pos < static_cast<int64_t>(w);
            out[i] = have ? ring_[static_cast<size_t>(pos) % kCapacity].load(std::memory_order_relaxed) : 0.0f;
            whole = whole && (have || pos < 0);
        }
        read_ += static_cast<int64_t>(frames);
        return whole;
    }
    void Unsync() { synced_ = false; }
    uint32_t Resyncs() const { return resyncs_; }

private:
    std::vector<std::atomic<float>> ring_ = std::vector<std::atomic<float>>(kCapacity);
    std::atomic<uint64_t> written_{0};
    int64_t read_ = 0; // só a thread do microfone
    uint64_t last_written_ = 0;
    int stalled_ = 0;
    bool synced_ = false;
    uint32_t resyncs_ = 0;
};

class EchoCanceller {
public:
    static constexpr size_t kBlock = static_cast<size_t>(kAudioFrameSamples);
    static constexpr size_t kFft = 2048;
    static constexpr size_t kBins = kFft / 2 + 1;
    static constexpr size_t kParts = 16; // 320 ms: fila da saída + som até o microfone + reverberação da sala

    EchoCanceller() {
        for (size_t i = 0; i < kFft / 2; ++i) {
            const double a = -2.0 * 3.14159265358979323846 * static_cast<double>(i) / static_cast<double>(kFft);
            twiddle_[i] = Cpx(static_cast<float>(std::cos(a)), static_cast<float>(std::sin(a)));
        }
        Reset();
    }

    void Reset() {
        for (auto& s : spectra_) s.fill(Cpx());
        for (auto& s : back_) s.fill(Cpx());
        for (auto& s : front_) s.fill(Cpx());
        ref_.fill(0.0f);
        power_.fill(0.0f);
        head_ = 0;
        next_constraint_ = 0;
        err_back_ = err_front_ = 0.0f;
        leak_ = 1.0f;
        far_hold_ = 0;
        gain_ = 1.0f;
        worse_ = 0;
        better_ = 0;
        learned_ = false;
    }

    // 'mic' entra com eco e sai sem. 'ref' é o que foi para o alto-falante; 'adapt' = false quando ela não é confiável.
    void Process(float* mic, const float* ref, bool adapt) {
        std::memmove(ref_.data(), ref_.data() + kBlock, (kFft - kBlock) * sizeof(float));
        std::memcpy(ref_.data() + kFft - kBlock, ref, kBlock * sizeof(float));
        float ref_energy = 0.0f;
        for (size_t i = 0; i < kBlock; ++i) ref_energy += ref[i] * ref[i];
        // Sem som na saída há mais de 320 ms não existe eco: nem calcula
        far_hold_ = ref_energy > 1e-7f * static_cast<float>(kBlock) ? static_cast<int>(kParts) + 2 : std::max(0, far_hold_ - 1);
        head_ = (head_ + kParts - 1) % kParts;
        if (far_hold_ == 0) {
            spectra_[head_].fill(Cpx());
            gain_ = RampGain(mic, 1.0f);
            return;
        }
        for (size_t i = 0; i < kFft; ++i) work_[i] = Cpx(ref_[i], 0.0f);
        Transform(work_);
        std::copy_n(work_.begin(), kBins, spectra_[head_].begin());

        // Os dois filtros saem da mesma transformada inversa: um na parte real, outro na imaginária
        std::array<Cpx, kBins>& yb = tmp_a_;
        std::array<Cpx, kBins>& yf = tmp_b_;
        yb.fill(Cpx());
        yf.fill(Cpx());
        for (size_t p = 0; p < kParts; ++p) {
            const auto& x = spectra_[(head_ + p) % kParts];
            for (size_t k = 0; k < kBins; ++k) {
                yb[k] += Mul(back_[p][k], x[k]);
                yf[k] += Mul(front_[p][k], x[k]);
            }
        }
        InversePair(yb, yf);
        float eb = 0.0f, ef = 0.0f, yy = 0.0f, dd = 0.0f;
        for (size_t i = 0; i < kBlock; ++i) {
            const Cpx y = work_[kFft - kBlock + i];
            echo_back_[i] = mic[i] - y.real();
            echo_front_[i] = mic[i] - y.imag();
            eb += echo_back_[i] * echo_back_[i];
            ef += echo_front_[i] * echo_front_[i];
            yy += y.imag() * y.imag();
            dd += mic[i] * mic[i];
        }
        if (!std::isfinite(eb) || !std::isfinite(ef)) {
            Reset();
            return;
        }

        if (adapt && ref_energy > 1e-7f * static_cast<float>(kBlock)) {
            // Erro muito maior que o resto de eco esperado é alguém falando deste lado: aprender agora estragaria o
            // filtro. Se o eco é que mudou (volume, posição), leak_ sobe sozinho e o passo volta em 1 ou 2 s.
            const float expected = 4.0f * leak_ * yy;
            Adapt(learned_ ? std::clamp(expected / (eb + 1e-9f), 0.02f, 0.5f) : 0.9f);
        }

        // O de trás aprende o tempo todo e se perde quando as duas pontas falam juntas; o da frente, que é o que se
        // ouve, só copia o de trás quando ele já provou por uns quadros que tira mais eco.
        err_back_ = 0.8f * err_back_ + 0.2f * eb;
        err_front_ = 0.8f * err_front_ + 0.2f * ef;
        better_ = (err_back_ < 0.85f * err_front_ && eb < ef) ? better_ + 1 : 0;
        if (better_ >= (learned_ ? 3 : 1)) {
            front_ = back_;
            err_front_ = err_back_;
            better_ = 0;
            if (eb < 0.1f * dd) learned_ = true;
            worse_ = 0;
        } else if (err_back_ > 2.0f * err_front_) {
            if (++worse_ >= 10) { // meio perdido: recomeça do que funciona
                back_ = front_;
                err_back_ = err_front_;
                worse_ = 0;
            }
        } else {
            worse_ = 0;
        }

        // O filtro da frente estar pior do que não fazer nada (mudaram o volume, o microfone de lugar) não pode ir ao ar
        const bool useful = ef < dd;
        if (useful) std::memcpy(mic, echo_front_.data(), kBlock * sizeof(float));

        // Resto do eco (alto-falante distorce, filtro ainda aprendendo): quando o que sobrou é do tamanho do resto
        // esperado, não tem ninguém falando deste lado e dá para abaixar; com fala por cima o ganho volta a 1 na hora.
        float target = 1.0f;
        if (yy > 1e-8f * static_cast<float>(kBlock)) {
            const float ratio = std::min(ef, dd) / yy;
            leak_ += (ratio < leak_ ? 0.25f : 0.01f) * (std::min(ratio, 4.0f) - leak_);
            const float over_db = 10.0f * std::log10((std::min(ef, dd) + 1e-12f) / (leak_ * yy + 1e-12f));
            target = std::clamp((over_db - 4.0f) / 8.0f, 0.08f, 1.0f);
        }
        gain_ = RampGain(mic, target);
    }

private:
    using Cpx = std::complex<float>;

    static Cpx Mul(Cpx a, Cpx b) { // sem a checagem de infinito do operador padrão, que é cara neste volume
        return {a.real() * b.real() - a.imag() * b.imag(), a.real() * b.imag() + a.imag() * b.real()};
    }

    float RampGain(float* mic, float target) {
        if (gain_ >= 0.999f && target >= 0.999f) return 1.0f;
        // Sobe em um quadro; desce em uns 60 ms para não picotar o fim das palavras
        const float end = target > gain_ ? target : gain_ + 0.4f * (target - gain_);
        const float step = (end - gain_) / static_cast<float>(kBlock);
        float g = gain_;
        for (size_t i = 0; i < kBlock; ++i) mic[i] *= (g += step);
        return end;
    }

    void Adapt(float rate) {
        for (size_t i = 0; i < kFft - kBlock; ++i) work_[i] = Cpx();
        for (size_t i = 0; i < kBlock; ++i) work_[kFft - kBlock + i] = Cpx(echo_back_[i], 0.0f);
        Transform(work_);
        float mean = 0.0f;
        for (size_t k = 0; k < kBins; ++k) {
            float sum = 0.0f;
            for (size_t p = 0; p < kParts; ++p) sum += std::norm(spectra_[p][k]);
            power_[k] = std::max(sum, 0.9f * power_[k]);
            mean += power_[k];
        }
        mean /= static_cast<float>(kBins);
        for (size_t k = 0; k < kBins; ++k) {
            step_[k] = work_[k] * (rate / (power_[k] + 0.002f * mean + 1e-6f));
        }
        for (size_t p = 0; p < kParts; ++p) {
            const auto& x = spectra_[(head_ + p) % kParts];
            auto& w = back_[p];
            for (size_t k = 0; k < kBins; ++k) w[k] += Mul(std::conj(x[k]), step_[k]);
        }
        // Cada parte do filtro só pode ter 20 ms; corrigir duas por quadro basta e custa 1/8
        const size_t a = next_constraint_, b = (next_constraint_ + 1) % kParts;
        InversePair(back_[a], back_[b]);
        for (size_t i = kBlock; i < kFft; ++i) work_[i] = Cpx();
        Transform(work_);
        for (size_t k = 0; k < kBins; ++k) {
            const Cpx z = work_[k], m = std::conj(work_[(kFft - k) % kFft]);
            back_[a][k] = (z + m) * 0.5f;
            back_[b][k] = Mul(z - m, Cpx(0.0f, -0.5f));
        }
        next_constraint_ = (next_constraint_ + 2) % kParts;
    }

    // work_ = inversa de (a + i*b), com a e b espectros de sinais reais
    void InversePair(const std::array<Cpx, kBins>& a, const std::array<Cpx, kBins>& b) {
        for (size_t k = 0; k < kFft; ++k) {
            const bool mirror = k >= kBins;
            const size_t j = mirror ? kFft - k : k;
            const Cpx u = mirror ? std::conj(a[j]) : a[j];
            const Cpx v = mirror ? std::conj(b[j]) : b[j];
            work_[k] = std::conj(Cpx(u.real() - v.imag(), u.imag() + v.real()));
        }
        Transform(work_);
        const float scale = 1.0f / static_cast<float>(kFft);
        for (auto& c : work_) c = std::conj(c) * scale;
    }

    void Transform(std::array<Cpx, kFft>& v) const {
        for (size_t i = 1, j = 0; i < kFft; ++i) {
            size_t bit = kFft >> 1;
            for (; j & bit; bit >>= 1) j ^= bit;
            j ^= bit;
            if (i < j) std::swap(v[i], v[j]);
        }
        for (size_t len = 2; len <= kFft; len <<= 1) {
            const size_t half = len / 2, stride = kFft / len;
            for (size_t i = 0; i < kFft; i += len) {
                for (size_t k = 0; k < half; ++k) {
                    const Cpx t = Mul(v[i + k + half], twiddle_[k * stride]);
                    v[i + k + half] = v[i + k] - t;
                    v[i + k] += t;
                }
            }
        }
    }

    std::array<Cpx, kFft / 2> twiddle_{};
    std::array<std::array<Cpx, kBins>, kParts> spectra_{}; // referência, do quadro mais novo (head_) ao mais velho
    std::array<std::array<Cpx, kBins>, kParts> back_{}, front_{};
    std::array<Cpx, kBins> tmp_a_{}, tmp_b_{}, step_{};
    std::array<Cpx, kFft> work_{};
    std::array<float, kBins> power_{};
    std::array<float, kFft> ref_{};
    std::array<float, kBlock> echo_back_{}, echo_front_{};
    size_t head_ = 0;
    size_t next_constraint_ = 0;
    float err_back_ = 0.0f, err_front_ = 0.0f;
    float leak_ = 1.0f;
    float gain_ = 1.0f;
    int far_hold_ = 0;
    int worse_ = 0;
    int better_ = 0;
    bool learned_ = false; // já chegou a tirar 10 dB de eco
};

} // namespace velox
