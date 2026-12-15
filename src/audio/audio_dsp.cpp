#include "audio/audio_dsp.hpp"

#include <opus.h>
#include <rnnoise.h>

#include <algorithm>
#include <cmath>
#include <cstring>

namespace velox {

namespace {
constexpr double kPiD = 3.14159265358979323846;
constexpr float kPcm16Scale = 32768.0f;
constexpr float kInvPcm16Scale = 1.0f / 32768.0f;
} // namespace

VoiceDsp::Biquad VoiceDsp::MakeHighPass(double fc_hz, double q) {
    Biquad b{};
    const double w0 = 2.0 * kPiD * fc_hz / static_cast<double>(kAudioSampleRate);
    const double cs = std::cos(w0);
    const double sn = std::sin(w0);
    const double alpha = sn / (2.0 * q);
    const double a0 = 1.0 + alpha;
    b.b0 = static_cast<float>(((1.0 + cs) * 0.5) / a0);
    b.b1 = static_cast<float>((-(1.0 + cs)) / a0);
    b.b2 = static_cast<float>(((1.0 + cs) * 0.5) / a0);
    b.a1 = static_cast<float>((-2.0 * cs) / a0);
    b.a2 = static_cast<float>((1.0 - alpha) / a0);
    return b;
}

VoiceDsp::Biquad VoiceDsp::MakePeakingEq(double fc_hz, double q, double gain_db) {
    Biquad b{};
    const double A = std::pow(10.0, gain_db / 40.0);
    const double w0 = 2.0 * kPiD * fc_hz / static_cast<double>(kAudioSampleRate);
    const double cs = std::cos(w0);
    const double sn = std::sin(w0);
    const double alpha = sn / (2.0 * q);
    const double a0 = 1.0 + alpha / A;
    b.b0 = static_cast<float>((1.0 + alpha * A) / a0);
    b.b1 = static_cast<float>((-2.0 * cs) / a0);
    b.b2 = static_cast<float>((1.0 - alpha * A) / a0);
    b.a1 = static_cast<float>((-2.0 * cs) / a0);
    b.a2 = static_cast<float>((1.0 - alpha / A) / a0);
    return b;
}

VoiceDsp::Biquad VoiceDsp::MakeHighShelf(double fc_hz, double slope, double gain_db) {
    Biquad b{};
    const double A = std::pow(10.0, gain_db / 40.0);
    const double w0 = 2.0 * kPiD * fc_hz / static_cast<double>(kAudioSampleRate);
    const double cs = std::cos(w0);
    const double sn = std::sin(w0);
    const double alpha = (sn * 0.5) * std::sqrt((A + 1.0 / A) * (1.0 / slope - 1.0) + 2.0);
    const double two_sqrtA_alpha = 2.0 * std::sqrt(A) * alpha;
    const double a0 = (A + 1.0) - (A - 1.0) * cs + two_sqrtA_alpha;
    b.b0 = static_cast<float>((A * ((A + 1.0) + (A - 1.0) * cs + two_sqrtA_alpha)) / a0);
    b.b1 = static_cast<float>((-2.0 * A * ((A - 1.0) + (A + 1.0) * cs)) / a0);
    b.b2 = static_cast<float>((A * ((A + 1.0) + (A - 1.0) * cs - two_sqrtA_alpha)) / a0);
    b.a1 = static_cast<float>((2.0 * ((A - 1.0) - (A + 1.0) * cs)) / a0);
    b.a2 = static_cast<float>(((A + 1.0) - (A - 1.0) * cs - two_sqrtA_alpha) / a0);
    return b;
}

VoiceDsp::VoiceDsp() {
    // Banco de filtros de voz estilo broadcast @ 48 kHz:
    // - HPF Butterworth de 2ª ordem em 85 Hz (elimina zumbido da rede, batidas na mesa, ronco da respiração)
    // - corte suave de -1.8 dB em 260 Hz contra o "embolado" (limpa microfones de headset gamer que soam abafados)
    // - reforço de presença de +2.0 dB em 3.2 kHz (a voz atravessa limpa os tiros/explosões do CS2)
    // - high-shelf suave de -1.2 dB em 7.5 kHz (doma a sibilância estridente de microfones condensadores)
    hpf_ = MakeHighPass(85.0, 0.70710678);
    eq_mud_ = MakePeakingEq(260.0, 0.9, -1.8);
    eq_presence_ = MakePeakingEq(3200.0, 0.85, 2.0);
    eq_deess_ = MakeHighShelf(7500.0, 0.85, -1.2);
    work_buf_.reserve(kAudioFrameSamples);
    onset_.reserve(static_cast<size_t>(kAudioFrameSamples) * kMaxOnsetFrames);
    for (auto& p : past_) p.pcm.reserve(kAudioFrameSamples);
    rnnoise_ = rnnoise_create(nullptr);
    Reset();
}

VoiceDsp::~VoiceDsp() {
    if (rnnoise_) {
        rnnoise_destroy(rnnoise_);
        rnnoise_ = nullptr;
    }
}

void VoiceDsp::Reset() {
    if (rnnoise_) {
        rnnoise_destroy(rnnoise_);
        rnnoise_ = rnnoise_create(nullptr);
    }
    hpf_.Reset();
    eq_mud_.Reset();
    eq_presence_.Reset();
    eq_deess_.Reset();
    preroll_.fill(0.0f);
    ns_stage_ = -1;
    gate_gain_ = 0.0f;
    hold_remaining_ms_ = 0.0f;
    gate_open_ = false;
    last_neural_vad_ = 0.0f;
    noise_floor_db_ = -62.0f;
    effective_vad_db_ = -42.0f;
    agc_gain_ = 1.0f;
    agc_applied_ = 1.0f;
    comp_env_ = 0.0f;
    limiter_gain_ = 1.0f;
    past_count_ = 0;
    onset_.clear();
    level_min_blocks_ = 0;
    level_min_frames_ = 0;
    level_min_head_ = 0;
}

bool VoiceDsp::IsSteadyHum(float level_db) {
    if (level_min_frames_ == 0) level_min_[level_min_head_] = level_db;
    level_min_[level_min_head_] = std::min(level_min_[level_min_head_], level_db);
    if (++level_min_frames_ >= 25) {
        level_min_frames_ = 0;
        level_min_head_ = (level_min_head_ + 1) % level_min_.size();
        level_min_blocks_ = std::min<int>(level_min_blocks_ + 1, static_cast<int>(level_min_.size()));
    }
    if (level_min_blocks_ < static_cast<int>(level_min_.size())) return false;
    const float floor_db = *std::min_element(level_min_.begin(), level_min_.end());
    // Som alto fica de fora: um grito comprido também é constante e tem que sair
    return level_db < -30.0f && level_db < floor_db + 6.0f;
}

void VoiceDsp::ResumeAfterMute() {
    past_count_ = 0; // o que foi dito no mudo nunca pode sair como "começo de frase"
    onset_.clear();
    // O estado dos filtros também é de antes do mudo: sem zerar, ele "toca" o rabo da fala antiga
    hpf_.Reset();
    eq_mud_.Reset();
    eq_presence_.Reset();
    eq_deess_.Reset();
    preroll_.fill(0.0f);
    gate_gain_ = 0.0f;
    hold_remaining_ms_ = 0.0f;
    gate_open_ = false;
    comp_env_ = 0.0f;
    limiter_gain_ = 1.0f;
}

void VoiceDsp::ProcessFrame(float* samples, size_t count, const VoiceDspConfig& cfg,
                            bool ptt_pressed, float& out_level_db, bool& out_voice_active) {
    onset_.clear();
    if (!samples || count == 0) {
        out_level_db = -90.0f;
        out_voice_active = false;
        return;
    }

    // 1. Sanitização + ganho de entrada + filtro passa-altas Butterworth de 85 Hz
    const float gain = std::clamp(cfg.input_gain, 0.0f, 3.0f);
    for (size_t i = 0; i < count; ++i) {
        float x = std::isfinite(samples[i]) ? samples[i] : 0.0f;
        x = std::clamp(x * gain, -1.5f, 1.5f);
        if (cfg.high_pass_enabled) {
            x = hpf_.Process(x);
        }
        samples[i] = x;
    }

    // 2. Denoiser de rede neural GRU RNNoise de verdade (Xiph/Mozilla), quadros de 480 amostras / 10ms em escala 16-bit
    const int ns_mode = (!cfg.noise_suppression_enabled || cfg.noise_suppression_mode <= 0)
                            ? 0
                            : std::clamp(cfg.noise_suppression_mode, 1, 2);
    float neural_vad = 1.0f;
    // Ligar ou desligar a supressão trocava o som de uma amostra para a outra (a saída do RNNoise sai 10 ms
    // atrasada): dava um estalo. Agora passa de um para o outro em rampa de um quadro. Ao ligar, o RNNoise antes
    // ouve 2 quadros sem ninguém escutar, para esquecer o som de quando foi desligado.
    const bool ns_want = ns_mode > 0 && rnnoise_ != nullptr && (count % kRnnoiseFrameSize) == 0;
    enum class NsOut { Raw, Clean, FadeIn, FadeOut } ns_out = NsOut::Raw;
    if (ns_want) {
        if (ns_stage_ < 0 || ns_stage_ >= 3) {
            ns_stage_ = 3;
            ns_out = NsOut::Clean;
        } else if (++ns_stage_ == 3) {
            ns_out = NsOut::FadeIn;
        }
    } else {
        if (ns_stage_ >= 3 && rnnoise_ != nullptr && (count % kRnnoiseFrameSize) == 0) ns_out = NsOut::FadeOut;
        ns_stage_ = 0;
    }
    if (ns_out != NsOut::Clean && (ns_want || ns_out == NsOut::FadeOut)) work_buf_.assign(samples, samples + count);
    if (ns_want || ns_out == NsOut::FadeOut) {
        neural_vad = 0.0f;
        std::array<float, kRnnoiseFrameSize> rnn_in{};
        std::array<float, kRnnoiseFrameSize> rnn_out{};
        for (size_t off = 0; off < count; off += kRnnoiseFrameSize) {
            for (size_t i = 0; i < kRnnoiseFrameSize; ++i) {
                rnn_in[i] = std::clamp(samples[off + i] * kPcm16Scale, -32767.0f, 32767.0f);
            }
            float vprob = rnnoise_process_frame(rnnoise_, rnn_out.data(), rnn_in.data());
            if (!std::isfinite(vprob)) vprob = 0.0f;
            neural_vad = std::max(neural_vad, std::clamp(vprob, 0.0f, 1.0f));

            // Calcula o RMS da saída limpa para que a mistura de 4% de "ar" nos agudos SÓ entre em fala alta de verdade no modo Padrão
            // (o modo Forte mantém 100% da saída pura do RNNoise para esmagar teclado mecânico e ventoinha barulhenta!)
            float dry_air = 0.0f;
            if (ns_mode == 1 && vprob > 0.85f) {
                double clean_sq = 0.0;
                for (size_t i = 0; i < kRnnoiseFrameSize; ++i) {
                    float c = std::isfinite(rnn_out[i]) ? (rnn_out[i] * kInvPcm16Scale) : 0.0f;
                    clean_sq += static_cast<double>(c) * c;
                }
                const float clean_rms = static_cast<float>(std::sqrt(clean_sq / static_cast<double>(kRnnoiseFrameSize)));
                if (clean_rms > 0.015f) dry_air = 0.04f;
            }
            const float wet = 1.0f - dry_air;
            for (size_t i = 0; i < kRnnoiseFrameSize; ++i) {
                float clean = rnn_out[i] * kInvPcm16Scale;
                if (!std::isfinite(clean)) clean = 0.0f;
                samples[off + i] = wet * clean + dry_air * samples[off + i];
            }
        }
        if (ns_out != NsOut::Clean) {
            for (size_t i = 0; i < count; ++i) {
                const float t = static_cast<float>(i + 1) / static_cast<float>(count);
                const float w = (ns_out == NsOut::FadeIn) ? t : (ns_out == NsOut::FadeOut ? 1.0f - t : 0.0f);
                samples[i] = work_buf_[i] + (samples[i] - work_buf_[i]) * w;
            }
            if (!ns_want) neural_vad = 1.0f;
        }
    }
    last_neural_vad_ = neural_vad;

    // 3. EQ de clareza de voz de estúdio (tira o embolado, reforça a inteligibilidade das calls, doma a aspereza)
    if (cfg.voice_clarity_eq_enabled) {
        for (size_t i = 0; i < count; ++i) {
            float y = eq_mud_.Process(samples[i]);
            y = eq_presence_.Process(y);
            y = eq_deess_.Process(y);
            samples[i] = y;
        }
    }

    // 4. Mede o nível RMS limpo pós-denoise no quadro ATUAL (lookahead de 10ms)
    double sum_sq = 0.0;
    for (size_t i = 0; i < count; ++i) {
        double v = static_cast<double>(samples[i]);
        sum_sq += v * v;
    }
    const float rms = static_cast<float>(std::sqrt(sum_sq / static_cast<double>(count) + 1e-12));
    out_level_db = std::clamp(20.0f * std::log10(rms + 1e-9f), -90.0f, 0.0f);

    // Acompanha suavemente o piso de ruído residual do ambiente nos quadros sem fala, para a sensibilidade do VAD automático
    if (!gate_open_ || (ns_mode > 0 && neural_vad < 0.25f)) {
        float clamped_sample = std::clamp(out_level_db, -64.0f, -34.0f);
        float alpha = (clamped_sample < noise_floor_db_) ? 0.06f : 0.012f;
        noise_floor_db_ += alpha * (clamped_sample - noise_floor_db_);
    }

    // 5. Detector de atividade de voz híbrido (neural + energia) com histerese de 4.5 dB
    const float frame_ms = 1000.0f * static_cast<float>(count) / static_cast<float>(kAudioSampleRate);
    const float auto_min_db = (ns_mode >= 2) ? -38.0f : -42.0f;
    float open_db = cfg.auto_vad_sensitivity
                        ? std::clamp(noise_floor_db_ + 12.0f, auto_min_db, -22.0f)
                        : std::clamp(cfg.vad_threshold_db, -70.0f, -10.0f);
    effective_vad_db_ = open_db;

    const bool steady_hum = ns_mode > 0 && IsSteadyHum(out_level_db);
    bool trigger = false;
    if (cfg.use_push_to_talk) {
        trigger = ptt_pressed;
    } else {
        const float close_db = open_db - 4.5f;
        const bool energy_ok = out_level_db >= (gate_open_ ? close_db : open_db);

        if (ns_mode > 0 && rnnoise_) {
            const float open_vad_prob = (ns_mode >= 2) ? 0.58f : 0.42f;
            const float keep_vad_prob = (ns_mode >= 2) ? 0.30f : 0.20f;
            const float loud_override_db = (ns_mode >= 2) ? std::max(-26.0f, open_db + 18.0f)
                                                          : std::max(-28.0f, open_db + 14.0f);
            if (!gate_open_) {
                // Rejeita cliques de teclado mecânico/mouse (baixa probabilidade de fala na rede neural), mas mantém a exceção para som alto/harmônico
                trigger = energy_ok && (neural_vad >= open_vad_prob || out_level_db >= loud_override_db);
            } else {
                // Continua aberto suavemente nas consoantes finais baixas e nas respirações, sem travar aberto com zumbido grave
                if (ns_mode >= 2) {
                    trigger = (energy_ok && neural_vad >= keep_vad_prob) ||
                              (out_level_db >= std::max(-26.0f, open_db + 10.0f));
                } else {
                    trigger = (energy_ok && neural_vad >= keep_vad_prob) ||
                              (neural_vad >= 0.80f && out_level_db >= (open_db - 6.0f)) ||
                              (out_level_db >= std::max(-28.0f, open_db + 10.0f));
                }
            }
            if (steady_hum) trigger = false;
        } else {
            trigger = energy_ok;
        }
    }

    const bool was_closed = !gate_open_ && gate_gain_ <= 0.0f;
    if (trigger) {
        gate_open_ = true;
        float hold_ms = std::clamp(cfg.vad_hold_ms, 80.0f, 1500.0f);
        if (ns_mode >= 2) hold_ms = std::min(hold_ms, 260.0f);
        hold_remaining_ms_ = cfg.use_push_to_talk ? 100.0f : hold_ms;
    } else if (hold_remaining_ms_ > 0.0f) {
        hold_remaining_ms_ -= frame_ms;
        if (hold_remaining_ms_ <= 0.0f) {
            hold_remaining_ms_ = 0.0f;
            gate_open_ = false;
        }
    } else {
        gate_open_ = false;
    }

    // 6. Aplica o atraso de pre-roll de 10ms (lookahead) para o gate abrir ANTES de a primeira sílaba chegar!
    if (count >= kPreRollSamples) {
        work_buf_.resize(count);
        std::memcpy(work_buf_.data(), preroll_.data(), kPreRollSamples * sizeof(float));
        std::memcpy(work_buf_.data() + kPreRollSamples, samples, (count - kPreRollSamples) * sizeof(float));
        std::memcpy(preroll_.data(), samples + (count - kPreRollSamples), kPreRollSamples * sizeof(float));
        std::memcpy(samples, work_buf_.data(), count * sizeof(float));
    }

    // 7. AGC inteligente travado na fala (nunca aumenta o ruído de fundo entre as palavras!)
    if (cfg.agc_enabled) {
        const bool confirmed_speech = gate_open_ &&
                                      (ns_mode == 0 || neural_vad >= 0.48f || out_level_db >= -24.0f) &&
                                      (rms > 0.004f);
        if (confirmed_speech) {
            constexpr float kTargetRms = 0.126f; // loudness de broadcast encorpado em -18 dBFS
            // Com a supressão ligada o ruído já saiu e a rede neural confirma que é fala: dá para subir até 15 dB e
            // microfone baixo deixa de soar longe. Sem ela, subir tanto traria o chiado junto.
            const float max_gain = (ns_mode > 0) ? 5.60f : 2.80f;
            float desired = std::clamp(kTargetRms / rms, 0.40f, max_gain);
            float coeff = (desired < agc_gain_) ? 0.16f : 0.025f;
            agc_gain_ += coeff * (desired - agc_gain_);
        }
    } else {
        agc_gain_ = 1.0f;
    }

    // Frase começando: devolve os quadros guardados em que a fala já vinha surgindo. Com push-to-talk não: o que
    // foi dito antes de apertar a tecla não é para sair.
    if (was_closed && !cfg.use_push_to_talk && count == static_cast<size_t>(kAudioFrameSamples)) {
        if (gate_open_) {
            const int limit = std::min({onset_allowed_, past_count_, kMaxOnsetFrames});
            int take = 0;
            for (int back = 1; back <= limit; ++back) {
                const PastFrame& p = past_[(past_head_ + past_.size() - static_cast<size_t>(back)) % past_.size()];
                if (p.level_db > noise_floor_db_ + 5.0f || p.vad > 0.10f) take = back;
            }
            for (int back = take; back >= 1; --back) {
                const PastFrame& p = past_[(past_head_ + past_.size() - static_cast<size_t>(back)) % past_.size()];
                onset_.insert(onset_.end(), p.pcm.begin(), p.pcm.end());
            }
            if (!onset_.empty()) ApplyDynamics(onset_.data(), onset_.size(), 1.0f);
            past_count_ = 0;
        } else {
            PastFrame& p = past_[past_head_];
            p.pcm.assign(samples, samples + count);
            p.level_db = out_level_db;
            p.vad = ns_mode > 0 ? neural_vad : 0.0f;
            past_head_ = (past_head_ + 1) % past_.size();
            past_count_ = std::min(past_count_ + 1, kMaxOnsetFrames);
        }
    } else {
        past_count_ = 0;
    }

    ApplyDynamics(samples, count, gate_open_ ? 1.0f : 0.0f);
    out_voice_active = gate_open_ || (gate_gain_ > 0.01f);
}

void VoiceDsp::ApplyDynamics(float* samples, size_t count, float target_gate) {
    // 8. Envelope suave do gate + compressor vocal 3:1 com soft-knee + limitador de pico transparente por envelope
    // ataque rápido de 4ms sem clique (192 amostras), release suave e natural de 55ms (2640 amostras)
    const float gate_step = (target_gate > gate_gain_) ? (1.0f / 192.0f) : (1.0f / 2640.0f);

    // Constantes de suavização por amostra do compressor e do limitador @ 48 kHz
    constexpr float kCompAttack = 1.0f - 0.9958f;   // ~5ms
    constexpr float kCompRelease = 1.0f - 0.99977f; // ~90ms
    constexpr float kCompThresh = 0.20f;            // -14 dBFS
    constexpr float kLimCeiling = 0.891f;           // teto de pico real em -1.0 dBFS
    constexpr float kLimRelease = 1.0f - 0.99968f;  // ~65ms

    // Ganho novo em rampa ao longo do quadro: de uma vez, cada ajuste era um degrau na onda a cada 20 ms de fala
    const float agc_step = (agc_gain_ - agc_applied_) / static_cast<float>(count);
    for (size_t i = 0; i < count; ++i) {
        if (gate_gain_ < target_gate) {
            gate_gain_ = std::min(target_gate, gate_gain_ + gate_step);
        } else if (gate_gain_ > target_gate) {
            gate_gain_ = std::max(target_gate, gate_gain_ - gate_step);
        }

        agc_applied_ += agc_step;
        float v = samples[i] * agc_applied_;

        // Compressor vocal 3:1 com soft-knee (segura os gritos repentinos de clutch no CS2 sem chiado)
        float av = std::fabs(v);
        float c_coeff = (av > comp_env_) ? kCompAttack : kCompRelease;
        comp_env_ += c_coeff * (av - comp_env_);
        if (comp_env_ > kCompThresh) {
            // compressão 3:1 acima do limiar
            float ratio_gain = std::pow(kCompThresh / comp_env_, 2.0f / 3.0f);
            v *= ratio_gain;
        }

        v *= gate_gain_;

        // Limitador de pico transparente por redução de ganho (sem a distorção harmônica áspera do tanh!)
        float pv = std::fabs(v);
        float desired_lim = (pv > kLimCeiling) ? (kLimCeiling / pv) : 1.0f;
        if (desired_lim < limiter_gain_) {
            limiter_gain_ = desired_lim; // captura instantânea do pico
        } else {
            limiter_gain_ += kLimRelease * (desired_lim - limiter_gain_);
        }
        v *= limiter_gain_;

        samples[i] = std::clamp(std::isfinite(v) ? v : 0.0f, -0.98f, 0.98f);
    }
}

OpusCodec::~OpusCodec() {
    Destroy();
}

bool OpusCodec::InitEncoder(int channels, int bitrate_bps, bool music_mode) {
    Destroy();
    channels_ = (channels == 2) ? 2 : 1;
    int err = 0;
    enc_ = opus_encoder_create(kAudioSampleRate, channels_,
                               music_mode ? OPUS_APPLICATION_AUDIO : OPUS_APPLICATION_VOIP, &err);
    if (err != OPUS_OK || !enc_) {
        enc_ = nullptr;
        return false;
    }
    opus_encoder_ctl(enc_, OPUS_SET_BITRATE(std::clamp(bitrate_bps, 24000, 256000)));
    opus_encoder_ctl(enc_, OPUS_SET_MAX_BANDWIDTH(OPUS_BANDWIDTH_FULLBAND));
    // Complexidade 5 (voz) / 6 (música) reduz ~35-40% da CPU do encode Opus mantendo a fidelidade fullband nítida de 48kHz
    complexity_ = music_mode ? 6 : 5;
    opus_encoder_ctl(enc_, OPUS_SET_COMPLEXITY(complexity_));
    opus_encoder_ctl(enc_, OPUS_SET_INBAND_FEC(1));
    expected_loss_pct_ = music_mode ? 5 : 6;
    opus_encoder_ctl(enc_, OPUS_SET_PACKET_LOSS_PERC(expected_loss_pct_));
    opus_encoder_ctl(enc_, OPUS_SET_SIGNAL(music_mode ? OPUS_SIGNAL_MUSIC : OPUS_SIGNAL_VOICE));
    return true;
}

bool OpusCodec::InitDecoder(int channels) {
    Destroy();
    channels_ = (channels == 2) ? 2 : 1;
    int err = 0;
    dec_ = opus_decoder_create(kAudioSampleRate, channels_, &err);
    if (err != OPUS_OK || !dec_) {
        dec_ = nullptr;
        return false;
    }
    return true;
}

void OpusCodec::SetBitrate(int bitrate_bps) {
    if (enc_) {
        opus_encoder_ctl(enc_, OPUS_SET_BITRATE(std::clamp(bitrate_bps, 24000, 256000)));
    }
}

void OpusCodec::SetComplexity(int complexity) {
    const int c = std::clamp(complexity, 0, 10);
    if (enc_ && c != complexity_) {
        complexity_ = c;
        opus_encoder_ctl(enc_, OPUS_SET_COMPLEXITY(c));
    }
}

void OpusCodec::SetExpectedPacketLoss(int loss_pct) {
    const int clamped = std::clamp(loss_pct, 0, 40);
    if (enc_ && clamped != expected_loss_pct_) {
        expected_loss_pct_ = clamped;
        opus_encoder_ctl(enc_, OPUS_SET_PACKET_LOSS_PERC(clamped));
    }
}

int OpusCodec::Encode(const float* pcm, int frame_samples, uint8_t* out_data, int max_out_bytes) {
    if (!enc_ || !pcm || !out_data || max_out_bytes <= 0) return -1;
    return opus_encode_float(enc_, pcm, frame_samples, out_data, max_out_bytes);
}

int OpusCodec::Decode(const uint8_t* data, int len, float* out_pcm, int frame_samples, bool decode_fec) {
    if (!dec_ || !out_pcm) return -1;
    return opus_decode_float(dec_, data, len, out_pcm, frame_samples, decode_fec ? 1 : 0);
}

void OpusCodec::Destroy() {
    if (enc_) {
        opus_encoder_destroy(enc_);
        enc_ = nullptr;
    }
    if (dec_) {
        opus_decoder_destroy(dec_);
        dec_ = nullptr;
    }
}

} // namespace velox
