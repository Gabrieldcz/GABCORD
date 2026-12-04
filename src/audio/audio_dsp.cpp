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
    // Broadcast vocal filter bank @ 48 kHz:
    // - 85 Hz 2nd-order Butterworth HPF (kills AC hum, desk bumps, breath rumble)
    // - 260 Hz -1.8 dB gentle mud cut (clears boxy gaming headset mics)
    // - 3.2 kHz +2.0 dB presence boost (cuts cleanly through CS2 gunfire/explosions)
    // - 7.5 kHz -1.2 dB soft high-shelf (tames piercing condenser sibilance)
    hpf_ = MakeHighPass(85.0, 0.70710678);
    eq_mud_ = MakePeakingEq(260.0, 0.9, -1.8);
    eq_presence_ = MakePeakingEq(3200.0, 0.85, 2.0);
    eq_deess_ = MakeHighShelf(7500.0, 0.85, -1.2);
    work_buf_.reserve(kAudioFrameSamples);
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
    gate_gain_ = 0.0f;
    hold_remaining_ms_ = 0.0f;
    gate_open_ = false;
    last_neural_vad_ = 0.0f;
    noise_floor_db_ = -62.0f;
    effective_vad_db_ = -42.0f;
    agc_gain_ = 1.0f;
    comp_env_ = 0.0f;
    limiter_gain_ = 1.0f;
}

void VoiceDsp::ProcessFrame(float* samples, size_t count, const VoiceDspConfig& cfg,
                            bool ptt_pressed, float& out_level_db, bool& out_voice_active) {
    if (!samples || count == 0) {
        out_level_db = -90.0f;
        out_voice_active = false;
        return;
    }

    // 1. Sanitize + Input Gain + 85 Hz Butterworth High-Pass Filter
    const float gain = std::clamp(cfg.input_gain, 0.0f, 3.0f);
    for (size_t i = 0; i < count; ++i) {
        float x = std::isfinite(samples[i]) ? samples[i] : 0.0f;
        x = std::clamp(x * gain, -1.5f, 1.5f);
        if (cfg.high_pass_enabled) {
            x = hpf_.Process(x);
        }
        samples[i] = x;
    }

    // 2. Real Xiph/Mozilla RNNoise GRU Neural Network Denoiser (480-sample 10ms frames @ 16-bit scale)
    const int ns_mode = (!cfg.noise_suppression_enabled || cfg.noise_suppression_mode <= 0)
                            ? 0
                            : std::clamp(cfg.noise_suppression_mode, 1, 2);
    float neural_vad = 1.0f;
    if (ns_mode > 0 && rnnoise_ && (count % kRnnoiseFrameSize) == 0) {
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

            // Compute clean output RMS so 4% high-air blend ONLY engages on actual loud speech in Standard mode
            // (Strong mode keeps 100% pure RNNoise output to crush mechanical keyboards & loud fans!)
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
    }
    last_neural_vad_ = neural_vad;

    // 3. Studio Voice Clarity EQ (cleans muddiness, boosts callout intelligibility, tames harshness)
    if (cfg.voice_clarity_eq_enabled) {
        for (size_t i = 0; i < count; ++i) {
            float y = eq_mud_.Process(samples[i]);
            y = eq_presence_.Process(y);
            y = eq_deess_.Process(y);
            samples[i] = y;
        }
    }

    // 4. Measure clean post-denoise RMS level on the CURRENT (10ms lookahead) frame
    double sum_sq = 0.0;
    for (size_t i = 0; i < count; ++i) {
        double v = static_cast<double>(samples[i]);
        sum_sq += v * v;
    }
    const float rms = static_cast<float>(std::sqrt(sum_sq / static_cast<double>(count) + 1e-12));
    out_level_db = std::clamp(20.0f * std::log10(rms + 1e-9f), -90.0f, 0.0f);

    // Track ambient residual floor smoothly during non-speech frames for Auto VAD sensitivity
    if (!gate_open_ || (ns_mode > 0 && neural_vad < 0.25f)) {
        float clamped_sample = std::clamp(out_level_db, -64.0f, -34.0f);
        float alpha = (clamped_sample < noise_floor_db_) ? 0.06f : 0.012f;
        noise_floor_db_ += alpha * (clamped_sample - noise_floor_db_);
    }

    // 5. Hybrid Neural + Energy Voice Activity Detector with 4.5 dB Hysteresis
    const float frame_ms = 1000.0f * static_cast<float>(count) / static_cast<float>(kAudioSampleRate);
    const float auto_min_db = (ns_mode >= 2) ? -38.0f : -42.0f;
    float open_db = cfg.auto_vad_sensitivity
                        ? std::clamp(noise_floor_db_ + 12.0f, auto_min_db, -22.0f)
                        : std::clamp(cfg.vad_threshold_db, -70.0f, -10.0f);
    effective_vad_db_ = open_db;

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
                // Reject mechanical keyboard/mouse clicks (low neural speech prob) while keeping loud/harmonic override
                trigger = energy_ok && (neural_vad >= open_vad_prob || out_level_db >= loud_override_db);
            } else {
                // Stay smoothly open through quiet trailing consonants & breaths without locking open on low hum
                if (ns_mode >= 2) {
                    trigger = (energy_ok && neural_vad >= keep_vad_prob) ||
                              (out_level_db >= std::max(-26.0f, open_db + 10.0f));
                } else {
                    trigger = (energy_ok && neural_vad >= keep_vad_prob) ||
                              (neural_vad >= 0.80f && out_level_db >= (open_db - 6.0f)) ||
                              (out_level_db >= std::max(-28.0f, open_db + 10.0f));
                }
            }
        } else {
            trigger = energy_ok;
        }
    }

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

    // 6. Apply 10ms Pre-Roll Lookahead Delay so gate opens BEFORE the first syllable arrives!
    if (count >= kPreRollSamples) {
        work_buf_.resize(count);
        std::memcpy(work_buf_.data(), preroll_.data(), kPreRollSamples * sizeof(float));
        std::memcpy(work_buf_.data() + kPreRollSamples, samples, (count - kPreRollSamples) * sizeof(float));
        std::memcpy(preroll_.data(), samples + (count - kPreRollSamples), kPreRollSamples * sizeof(float));
        std::memcpy(samples, work_buf_.data(), count * sizeof(float));
    }

    // 7. Speech-Locked Smart AGC (never boosts background noise between words!)
    if (cfg.agc_enabled) {
        const bool confirmed_speech = gate_open_ &&
                                      (ns_mode == 0 || neural_vad >= 0.48f || out_level_db >= -24.0f) &&
                                      (rms > 0.004f);
        if (confirmed_speech) {
            constexpr float kTargetRms = 0.126f; // -18 dBFS warm broadcast loudness
            float desired = std::clamp(kTargetRms / rms, 0.40f, 2.80f);
            float coeff = (desired < agc_gain_) ? 0.16f : 0.025f;
            agc_gain_ += coeff * (desired - agc_gain_);
        }
    } else {
        agc_gain_ = 1.0f;
    }

    // 8. Smooth Gate Envelope + Soft-Knee 3:1 Vocal Compressor + Transparent Envelope Peak Limiter
    const float target_gate = gate_open_ ? 1.0f : 0.0f;
    // 4ms fast click-free attack (192 samples), 55ms smooth natural release (2640 samples)
    const float gate_step = (target_gate > gate_gain_) ? (1.0f / 192.0f) : (1.0f / 2640.0f);

    // Compressor & limiter per-sample smoothing constants @ 48 kHz
    constexpr float kCompAttack = 1.0f - 0.9958f;   // ~5ms
    constexpr float kCompRelease = 1.0f - 0.99977f; // ~90ms
    constexpr float kCompThresh = 0.20f;            // -14 dBFS
    constexpr float kLimCeiling = 0.891f;           // -1.0 dBFS true peak ceiling
    constexpr float kLimRelease = 1.0f - 0.99968f;  // ~65ms

    for (size_t i = 0; i < count; ++i) {
        if (gate_gain_ < target_gate) {
            gate_gain_ = std::min(target_gate, gate_gain_ + gate_step);
        } else if (gate_gain_ > target_gate) {
            gate_gain_ = std::max(target_gate, gate_gain_ - gate_step);
        }

        float v = samples[i] * agc_gain_;

        // Soft-knee 3:1 vocal compressor (tames sudden CS2 clutch shouts without fuzz)
        float av = std::fabs(v);
        float c_coeff = (av > comp_env_) ? kCompAttack : kCompRelease;
        comp_env_ += c_coeff * (av - comp_env_);
        if (comp_env_ > kCompThresh) {
            // 3:1 compression above threshold
            float ratio_gain = std::pow(kCompThresh / comp_env_, 2.0f / 3.0f);
            v *= ratio_gain;
        }

        v *= gate_gain_;

        // Transparent gain-reduction peak limiter (zero harsh tanh harmonic distortion!)
        float pv = std::fabs(v);
        float desired_lim = (pv > kLimCeiling) ? (kLimCeiling / pv) : 1.0f;
        if (desired_lim < limiter_gain_) {
            limiter_gain_ = desired_lim; // instant peak catch
        } else {
            limiter_gain_ += kLimRelease * (desired_lim - limiter_gain_);
        }
        v *= limiter_gain_;

        samples[i] = std::clamp(std::isfinite(v) ? v : 0.0f, -0.98f, 0.98f);
    }

    out_voice_active = gate_open_ || (gate_gain_ > 0.01f);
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
    // Complexity 5 (voice) / 6 (music) cuts Opus encode CPU ~35-40% while keeping crisp 48kHz fullband fidelity
    opus_encoder_ctl(enc_, OPUS_SET_COMPLEXITY(music_mode ? 6 : 5));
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
