#include "audio/sound_effects.hpp"
#include "common/realtime_thread.hpp"
#include "audio/audio_dsp.hpp"

#include <algorithm>
#include <cmath>

namespace velox {

namespace {

constexpr double kTwoPi = 6.28318530717958647692;
constexpr double kPiSfx = 3.14159265358979323846;

// Sintetiza uma nota polifônica quente e brilhante (fundamental + harmônico suave + leve abertura estéreo)
// usando ataque suave em cosseno elevado e decaimento exponencial de sino -> nítido, agradável, sem zumbido áspero.
void AddTone(std::vector<float>& stereo,
             double start_sec,
             double dur_sec,
             double freq_start_hz,
             double freq_end_hz,
             float amp,
             double attack_sec = 0.005,
             double decay_tau_sec = 0.085,
             float harmonic2 = 0.18f,
             float harmonic3 = 0.04f,
             float pan = 0.0f) {
    const double sr = static_cast<double>(kAudioSampleRate);
    const size_t start_i = static_cast<size_t>(std::max(0.0, start_sec * sr));
    const size_t count = static_cast<size_t>(std::max(1.0, dur_sec * sr));
    const size_t need = (start_i + count) * 2;
    if (stereo.size() < need) stereo.resize(need, 0.0f);

    const float pan_clamped = std::clamp(pan, -0.5f, 0.5f);
    const float gain_l = amp * std::sqrt(0.5f - pan_clamped);
    const float gain_r = amp * std::sqrt(0.5f + pan_clamped);

    double phase1 = 0.0;
    double phase2 = 0.0;
    double phase3 = 0.0;
    const double release_sec = std::min(0.025, dur_sec * 0.30);

    for (size_t i = 0; i < count; ++i) {
        const double t = static_cast<double>(i) / sr;
        const double u = static_cast<double>(i) / static_cast<double>(count);
        // Glide suave se freq_start != freq_end
        const double f = freq_start_hz + (freq_end_hz - freq_start_hz) * (u * u * (3.0 - 2.0 * u));
        phase1 += kTwoPi * f / sr;
        phase2 += kTwoPi * (f * 2.0) / sr;
        phase3 += kTwoPi * (f * 3.0) / sr;

        double env = std::exp(-t / std::max(0.008, decay_tau_sec));
        if (t < attack_sec) {
            const double a = t / std::max(0.0005, attack_sec);
            env *= 0.5 * (1.0 - std::cos(kPiSfx * a));
        }
        const double rem = dur_sec - t;
        if (rem < release_sec) {
            const double r = std::max(0.0, rem / std::max(0.0005, release_sec));
            env *= 0.5 * (1.0 - std::cos(kPiSfx * r));
        }

        // Atenuação sutil do brilho nos harmônicos superiores ao longo do tempo (sensação natural de marimba/sino de vidro)
        const double h_decay = std::exp(-t / std::max(0.012, decay_tau_sec * 0.55));
        const float wave = static_cast<float>(
            std::sin(phase1) +
            static_cast<double>(harmonic2) * h_decay * std::sin(phase2) +
            static_cast<double>(harmonic3) * h_decay * std::sin(phase3));

        const float s = static_cast<float>(env) * wave;
        const size_t idx = (start_i + i) * 2;
        stereo[idx]     += s * gain_l;
        stereo[idx + 1] += s * gain_r;
    }
}

void NormalizeCue(std::vector<float>& stereo, float target_peak) {
    float peak = 0.0f;
    for (float s : stereo) peak = std::max(peak, std::fabs(s));
    if (peak > 1e-5f) {
        const float scale = target_peak / peak;
        for (float& s : stereo) s *= scale;
    }
}

} // namespace

SoundEffectsMixer::SoundEffectsMixer() {
    SynthesizeAllCues();
}

void SoundEffectsMixer::SynthesizeAllCues() {
    // 0. CallJoin: carrilhão quente e animado em quinta, em dois passos (D5 -> A5 + leve brilho em D6)
    {
        auto& b = cues_[static_cast<size_t>(SoundCue::CallJoin)];
        AddTone(b, 0.000, 0.130, 587.33, 587.33, 0.55f, 0.005, 0.075, 0.20f, 0.04f, -0.10f);
        AddTone(b, 0.072, 0.185, 880.00, 880.00, 0.65f, 0.005, 0.110, 0.22f, 0.05f, +0.10f);
        AddTone(b, 0.072, 0.175, 1174.66, 1174.66, 0.18f, 0.008, 0.090, 0.08f, 0.00f, +0.15f);
        NormalizeCue(b, 0.34f);
    }

    // 1. CallLeave: carrilhão suave e aveludado em quinta descendente (A5 -> D5)
    {
        auto& b = cues_[static_cast<size_t>(SoundCue::CallLeave)];
        AddTone(b, 0.000, 0.125, 880.00, 860.00, 0.55f, 0.005, 0.070, 0.16f, 0.03f, +0.10f);
        AddTone(b, 0.075, 0.190, 587.33, 560.00, 0.65f, 0.006, 0.115, 0.14f, 0.02f, -0.10f);
        NormalizeCue(b, 0.34f);
    }

    // 2. PeerJoin: "pop" de vidro/marimba, brilhante e simpático (E5 -> B5)
    {
        auto& b = cues_[static_cast<size_t>(SoundCue::PeerJoin)];
        AddTone(b, 0.000, 0.095, 659.25, 659.25, 0.55f, 0.004, 0.055, 0.22f, 0.05f, -0.08f);
        AddTone(b, 0.058, 0.140, 987.77, 987.77, 0.65f, 0.004, 0.080, 0.20f, 0.04f, +0.08f);
        NormalizeCue(b, 0.30f);
    }

    // 3. PeerLeave: dois tons descendentes, suaves e discretos (G4 -> D4)
    {
        auto& b = cues_[static_cast<size_t>(SoundCue::PeerLeave)];
        AddTone(b, 0.000, 0.095, 392.00, 385.00, 0.58f, 0.004, 0.055, 0.14f, 0.02f, +0.08f);
        AddTone(b, 0.062, 0.145, 293.66, 285.00, 0.62f, 0.005, 0.085, 0.12f, 0.01f, -0.08f);
        NormalizeCue(b, 0.28f);
    }

    // 4. Mute: tique tátil curto e nítido para baixo (520 -> 370 Hz)
    {
        auto& b = cues_[static_cast<size_t>(SoundCue::Mute)];
        AddTone(b, 0.000, 0.048, 523.25, 500.00, 0.55f, 0.003, 0.030, 0.15f, 0.02f, 0.0f);
        AddTone(b, 0.036, 0.065, 370.00, 355.00, 0.60f, 0.003, 0.040, 0.12f, 0.01f, 0.0f);
        NormalizeCue(b, 0.26f);
    }

    // 5. Unmute: tique tátil curto e nítido para cima (370 -> 587 Hz)
    {
        auto& b = cues_[static_cast<size_t>(SoundCue::Unmute)];
        AddTone(b, 0.000, 0.048, 370.00, 385.00, 0.55f, 0.003, 0.030, 0.15f, 0.02f, 0.0f);
        AddTone(b, 0.036, 0.068, 587.33, 600.00, 0.62f, 0.003, 0.042, 0.18f, 0.03f, 0.0f);
        NormalizeCue(b, 0.26f);
    }

    // 6. Deafen: cadência grave e abafada descendente (440 -> 294 Hz)
    {
        auto& b = cues_[static_cast<size_t>(SoundCue::Deafen)];
        AddTone(b, 0.000, 0.075, 440.00, 420.00, 0.55f, 0.004, 0.045, 0.12f, 0.01f, 0.0f);
        AddTone(b, 0.055, 0.110, 293.66, 275.00, 0.62f, 0.004, 0.068, 0.10f, 0.01f, 0.0f);
        NormalizeCue(b, 0.28f);
    }

    // 7. Undeafen: cadência brilhante de retorno, para cima (311 -> 494 Hz)
    {
        auto& b = cues_[static_cast<size_t>(SoundCue::Undeafen)];
        AddTone(b, 0.000, 0.070, 311.13, 325.00, 0.55f, 0.004, 0.042, 0.15f, 0.02f, 0.0f);
        AddTone(b, 0.052, 0.110, 493.88, 510.00, 0.62f, 0.004, 0.065, 0.18f, 0.03f, 0.0f);
        NormalizeCue(b, 0.28f);
    }

    // 8. StreamStart: tríade maior aérea e cintilante (C5 -> E5 -> G5/C6)
    {
        auto& b = cues_[static_cast<size_t>(SoundCue::StreamStart)];
        AddTone(b, 0.000, 0.110, 523.25, 523.25, 0.48f, 0.004, 0.065, 0.18f, 0.04f, -0.14f);
        AddTone(b, 0.045, 0.125, 659.25, 659.25, 0.52f, 0.004, 0.075, 0.18f, 0.04f,  0.00f);
        AddTone(b, 0.090, 0.170, 783.99, 783.99, 0.58f, 0.005, 0.095, 0.20f, 0.05f, +0.14f);
        AddTone(b, 0.090, 0.165, 1046.50, 1046.50, 0.24f, 0.006, 0.085, 0.10f, 0.00f, +0.16f);
        NormalizeCue(b, 0.28f);
    }

    // 9. MessageNotify: gota de vidro suave e discreta
    {
        auto& b = cues_[static_cast<size_t>(SoundCue::MessageNotify)];
        AddTone(b, 0.000, 0.060, 783.99, 820.00, 0.45f, 0.003, 0.035, 0.14f, 0.02f, -0.05f);
        AddTone(b, 0.042, 0.090, 1046.50, 1046.50, 0.52f, 0.003, 0.050, 0.16f, 0.02f, +0.05f);
        NormalizeCue(b, 0.20f);
    }
}

void SoundEffectsMixer::Play(SoundCue cue, float gain) {
    const size_t idx = static_cast<size_t>(cue);
    if (idx >= cues_.size() || cues_[idx].empty()) return;
    const RealtimeLock lk(mtx_);
    // O mesmo som disparado de novo logo no começo (várias pessoas entrando juntas, rajada de mensagens)
    // somava cópias na mesma fase: 5 avisos de mensagem = volume 5x, estourando no limitador.
    // Se já tem esse som tocando há menos de 60 ms, só reaproveita a voz (com o ganho maior dos dois).
    constexpr size_t kRetriggerFrames = static_cast<size_t>(kAudioSampleRate) * 60 / 1000;
    for (auto& v : active_) {
        if (v.cue == cue && v.pos_frame < kRetriggerFrames) {
            v.gain = std::max(v.gain, std::clamp(gain, 0.0f, 2.0f));
            return;
        }
    }
    if (active_.size() >= 8) {
        active_.erase(active_.begin());
    }
    active_.push_back(ActiveVoice{cue, 0, std::clamp(gain, 0.0f, 2.0f)});
}

void SoundEffectsMixer::Clear() {
    const RealtimeLock lk(mtx_);
    active_.clear();
}

bool SoundEffectsMixer::HasActiveVoices() const {
    const RealtimeLock lk(mtx_);
    return !active_.empty();
}

size_t SoundEffectsMixer::CueFrameCount(SoundCue cue) const {
    const size_t idx = static_cast<size_t>(cue);
    if (idx >= cues_.size()) return 0;
    return cues_[idx].size() / 2;
}

void SoundEffectsMixer::MixInto(float* stereo_out, size_t frames, float master_sfx_volume) {
    if (!stereo_out || frames == 0 || master_sfx_volume <= 0.001f) {
        if (master_sfx_volume <= 0.001f) Clear();
        return;
    }
    const float vol = std::clamp(master_sfx_volume, 0.0f, 1.5f);
    const RealtimeLock lk(mtx_);
    if (active_.empty()) return;

    for (auto it = active_.begin(); it != active_.end(); ) {
        const auto& cue_buf = cues_[static_cast<size_t>(it->cue)];
        const size_t total_frames = cue_buf.size() / 2;
        if (it->pos_frame >= total_frames) {
            it = active_.erase(it);
            continue;
        }
        const size_t to_mix = std::min(frames, total_frames - it->pos_frame);
        const float g = it->gain * vol;
        const float* src = cue_buf.data() + it->pos_frame * 2;
        for (size_t i = 0; i < to_mix * 2; ++i) {
            stereo_out[i] += src[i] * g;
        }
        it->pos_frame += to_mix;
        if (it->pos_frame >= total_frames) {
            it = active_.erase(it);
        } else {
            ++it;
        }
    }
}

} // namespace velox
