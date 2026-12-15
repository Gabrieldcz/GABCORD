#pragma once
// Leva o que o aparelho entrega (44,1/96/192 kHz, mono, estéreo, 5.1, 7.1, 16/24/32 bits) para float em 48 kHz.

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include <mmreg.h>

#include "audio/audio_dsp.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <numeric>
#include <vector>

namespace velox {

// Reamostrador contínuo entre pacotes (sinc com janela de Blackman). A interpolação linear que havia aqui não
// filtrava nada: de um aparelho a 96 ou 192 kHz, todo som acima de 24 kHz voltava inteiro como apito dentro da voz, e
// a 44,1 kHz os agudos caíam 5 dB.
class StreamResampler {
public:
    void Setup(uint32_t src_rate, int channels) {
        src_rate = std::clamp<uint32_t>(src_rate, 4000, 768000);
        channels = std::clamp(channels, 1, 2);
        if (src_rate == src_rate_ && channels == channels_) return;
        src_rate_ = src_rate;
        channels_ = channels;
        const uint32_t g = std::gcd(src_rate, static_cast<uint32_t>(kAudioSampleRate));
        den_ = static_cast<uint32_t>(kAudioSampleRate) / g;
        num_ = src_rate / g;
        phases_ = std::min<uint32_t>(den_, 640); // taxa exótica: usa a fase mais próxima
        // Corta um pouco antes da metade da menor das duas taxas; subindo de taxa, a da origem
        const double cut = 0.92 * std::min(1.0, static_cast<double>(kAudioSampleRate) / src_rate);
        taps_ = static_cast<size_t>(std::ceil(48.0 / std::min(1.0, static_cast<double>(kAudioSampleRate) / src_rate)));
        taps_ += taps_ % 2;
        coef_.resize(static_cast<size_t>(phases_) * taps_);
        constexpr double kPi = 3.14159265358979323846;
        for (uint32_t p = 0; p < phases_; ++p) {
            double sum = 0.0;
            float* c = &coef_[static_cast<size_t>(p) * taps_];
            for (size_t t = 0; t < taps_; ++t) {
                const double x = static_cast<double>(t) - static_cast<double>(taps_ / 2 - 1) - static_cast<double>(p) / phases_;
                const double w = x / (static_cast<double>(taps_) / 2.0);
                const double win = std::fabs(w) >= 1.0 ? 0.0 : 0.42 + 0.5 * std::cos(kPi * w) + 0.08 * std::cos(2.0 * kPi * w);
                const double s = std::fabs(x) < 1e-9 ? cut : std::sin(kPi * cut * x) / (kPi * x);
                c[t] = static_cast<float>(s * win);
                sum += s * win;
            }
            for (size_t t = 0; t < taps_; ++t) c[t] = static_cast<float>(c[t] / sum);
        }
        Reset();
    }

    void Reset() {
        hist_.assign((taps_ / 2) * static_cast<size_t>(channels_), 0.0f);
        frac_ = 0;
    }

    // Acrescenta em 'dst' o que 'in' rende em 48 kHz; o resto fica guardado para o próximo pacote
    void Push(const float* in, size_t frames, std::vector<float>& dst) {
        const size_t ch = static_cast<size_t>(channels_);
        if (src_rate_ == static_cast<uint32_t>(kAudioSampleRate)) {
            dst.insert(dst.end(), in, in + frames * ch);
            return;
        }
        hist_.insert(hist_.end(), in, in + frames * ch);
        const size_t have = hist_.size() / ch;
        size_t base = 0;
        while (base + taps_ <= have) {
            const size_t phase = static_cast<size_t>(static_cast<uint64_t>(frac_) * phases_ / den_);
            const float* c = &coef_[phase * taps_];
            const float* x = &hist_[base * ch];
            for (size_t k = 0; k < ch; ++k) {
                float acc = 0.0f;
                for (size_t t = 0; t < taps_; ++t) acc += c[t] * x[t * ch + k];
                dst.push_back(acc);
            }
            frac_ += num_;
            base += frac_ / den_;
            frac_ %= den_;
        }
        base = std::min(base, have);
        hist_.erase(hist_.begin(), hist_.begin() + static_cast<ptrdiff_t>(base * ch));
    }

private:
    uint32_t src_rate_ = 0;
    int channels_ = 1;
    uint32_t num_ = 1, den_ = 1, phases_ = 1;
    uint32_t frac_ = 0; // posição dentro da amostra de origem, em 1/den_
    size_t taps_ = 2;
    std::vector<float> coef_;
    std::vector<float> hist_;
};

class CaptureConverter {
public:
    void Reset() {
        rate_ = 0;
        ch0_rms_ = ch1_rms_ = 0.01f;
        pick_ = -1;
    }

    // src = nullptr: o aparelho marcou o pacote como silêncio. Passa pelo mesmo caminho, para não perder a conta da
    // reamostragem nem deixar o rabo do filtro estalar quando o som volta.
    void Convert(const uint8_t* src, uint32_t num_frames, const WAVEFORMATEX* fmt, int target_channels, std::vector<float>& dst) {
        if (num_frames == 0 || !fmt || fmt->nChannels == 0 || fmt->nSamplesPerSec == 0) return;
        const size_t out_ch = target_channels == 2 ? 2 : 1;
        if (rate_ != fmt->nSamplesPerSec || out_ch != out_ch_) {
            rate_ = fmt->nSamplesPerSec;
            out_ch_ = out_ch;
            resampler_.Setup(rate_, static_cast<int>(out_ch));
            resampler_.Reset();
        }
        tmp_.assign(static_cast<size_t>(num_frames) * out_ch, 0.0f);
        if (src) {
            if (out_ch == 1) ToMono(src, num_frames, *fmt);
            else ToStereo(src, num_frames, *fmt);
        }
        resampler_.Push(tmp_.data(), num_frames, dst);
    }

private:
    static bool IsFloat(const WAVEFORMATEX& f) {
        if (f.wFormatTag == WAVE_FORMAT_IEEE_FLOAT) return true;
        // Os dois primeiros bytes do SubFormat são o wFormatTag de verdade
        return f.wFormatTag == WAVE_FORMAT_EXTENSIBLE && f.cbSize >= 22 &&
               reinterpret_cast<const WAVEFORMATEXTENSIBLE&>(f).SubFormat.Data1 == WAVE_FORMAT_IEEE_FLOAT;
    }

    static float Sample(const uint8_t* src, const WAVEFORMATEX& f, bool is_float, uint32_t i, int c) {
        const size_t at = static_cast<size_t>(i) * f.nChannels + static_cast<size_t>(c);
        switch (f.wBitsPerSample) {
            case 32: {
                if (is_float) {
                    float v = 0.0f;
                    std::memcpy(&v, src + at * 4, 4);
                    return std::isfinite(v) ? v : 0.0f;
                }
                int32_t v = 0;
                std::memcpy(&v, src + at * 4, 4);
                return static_cast<float>(v) / 2147483648.0f;
            }
            case 24: {
                const uint8_t* b = src + at * 3;
                const int32_t v = b[0] | (b[1] << 8) | (static_cast<int8_t>(b[2]) * 65536);
                return static_cast<float>(v) / 8388608.0f;
            }
            case 16: {
                int16_t v = 0;
                std::memcpy(&v, src + at * 2, 2);
                return static_cast<float>(v) / 32768.0f;
            }
            default: return 0.0f;
        }
    }

    void ToMono(const uint8_t* src, uint32_t n, const WAVEFORMATEX& f) {
        const bool fl = IsFloat(f);
        const int ch = f.nChannels;
        // Interface USB que anuncia 2 canais com um mudo (Focusrite, Behringer): a média tiraria 6 dB do microfone
        if (ch == 2) {
            double s0 = 0.0, s1 = 0.0;
            for (uint32_t i = 0; i < n; ++i) {
                const float l = Sample(src, f, fl, i, 0), r = Sample(src, f, fl, i, 1);
                s0 += static_cast<double>(l) * l;
                s1 += static_cast<double>(r) * r;
            }
            ch0_rms_ = 0.92f * ch0_rms_ + 0.08f * static_cast<float>(std::sqrt(s0 / n));
            ch1_rms_ = 0.92f * ch1_rms_ + 0.08f * static_cast<float>(std::sqrt(s1 / n));
            if (ch0_rms_ > 0.002f && ch1_rms_ < ch0_rms_ * 0.05f) pick_ = 0;
            else if (ch1_rms_ > 0.002f && ch0_rms_ < ch1_rms_ * 0.05f) pick_ = 1;
            // Só volta à média se o canal mudo der som de verdade. Nas pausas os dois são ruído; voltar ali fazia o
            // começo de cada frase sair 6 dB mais baixo.
            else if (pick_ >= 0 && (pick_ == 0 ? ch1_rms_ : ch0_rms_) > std::max(0.002f, 0.2f * (pick_ == 0 ? ch0_rms_ : ch1_rms_))) pick_ = -1;
        } else {
            pick_ = -1;
        }
        for (uint32_t i = 0; i < n; ++i) {
            if (pick_ >= 0) {
                tmp_[i] = Sample(src, f, fl, i, pick_);
            } else {
                float sum = 0.0f;
                for (int c = 0; c < ch; ++c) sum += Sample(src, f, fl, i, c);
                tmp_[i] = sum / static_cast<float>(ch);
            }
        }
    }

    void ToStereo(const uint8_t* src, uint32_t n, const WAVEFORMATEX& f) {
        const bool fl = IsFloat(f);
        const int ch = f.nChannels;
        if (ch <= 2) {
            for (uint32_t i = 0; i < n; ++i) {
                tmp_[i * 2] = Sample(src, f, fl, i, 0);
                tmp_[i * 2 + 1] = ch == 2 ? Sample(src, f, fl, i, 1) : tmp_[i * 2];
            }
            return;
        }
        // 5.1 / 7.1 (fone gamer com som virtual): quem assiste ouve em estéreo, e antes só ia o par da frente; a voz
        // dos personagens (centro) e os passos atrás sumiam da transmissão. Grave (LFE) fica de fora, como é o padrão.
        DWORD mask = 0;
        if (f.wFormatTag == WAVE_FORMAT_EXTENSIBLE && f.cbSize >= 22) mask = reinterpret_cast<const WAVEFORMATEXTENSIBLE&>(f).dwChannelMask;
        if (mask == 0) mask = ch == 4 ? 0x33 : ch == 6 ? 0x3F : ch == 8 ? 0x63F : 0x3;
        std::array<std::array<float, 2>, 32> gain{};
        int c = 0;
        for (int bit = 0; bit < 18 && c < ch; ++bit) {
            const DWORD speaker = 1u << bit;
            if (!(mask & speaker)) continue;
            auto& g = gain[static_cast<size_t>(c++)];
            constexpr float k = 0.7071f;
            if (speaker == 0x1) g = {1.0f, 0.0f};                                                 // frente esquerda
            else if (speaker == 0x2) g = {0.0f, 1.0f};                                            // frente direita
            else if (speaker == 0x4 || speaker == 0x100) g = {k, k};                              // centro / atrás no meio
            else if (speaker == 0x10 || speaker == 0x200 || speaker == 0x40) g = {k, 0.0f};       // atrás, lado e meio esquerdos
            else if (speaker == 0x20 || speaker == 0x400 || speaker == 0x80) g = {0.0f, k};       // idem direitos
        }
        const int used = std::min(c, ch);
        for (uint32_t i = 0; i < n; ++i) {
            float l = 0.0f, r = 0.0f;
            for (int j = 0; j < used; ++j) {
                const float s = Sample(src, f, fl, i, j);
                l += s * gain[static_cast<size_t>(j)][0];
                r += s * gain[static_cast<size_t>(j)][1];
            }
            tmp_[i * 2] = SoftClipSample(l, 0.90f, 0.99f);
            tmp_[i * 2 + 1] = SoftClipSample(r, 0.90f, 0.99f);
        }
    }

    uint32_t rate_ = 0;
    size_t out_ch_ = 0;
    float ch0_rms_ = 0.01f, ch1_rms_ = 0.01f;
    int pick_ = -1; // canal usado quando o outro está mudo; -1 = média de todos
    std::vector<float> tmp_;
    StreamResampler resampler_;
};

} // namespace velox
