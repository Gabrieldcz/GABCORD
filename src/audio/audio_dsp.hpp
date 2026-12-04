#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <vector>

struct OpusEncoder;
struct OpusDecoder;
struct DenoiseState;

namespace velox {

constexpr int kAudioSampleRate = 48000;
constexpr int kAudioFrameSamples = 960; // 20 ms at 48 kHz (= 2 x 480-sample RNNoise frames)

struct VoiceDspConfig {
    float input_gain = 1.0f;                 // 0.0 .. 3.0
    bool high_pass_enabled = true;           // 85 Hz 2nd-order Butterworth HPF
    bool noise_suppression_enabled = true;   // RNNoise GRU Neural Network Noise Suppression + Neural VAD
    int noise_suppression_mode = 1;          // 0=Desligado, 1=Padrão (RNNoise), 2=Forte (Teclado Mecânico)
    bool voice_clarity_eq_enabled = true;    // Studio de-mud (260Hz), vocal presence (+2dB @ 3.2kHz), de-ess (7.5kHz)
    bool agc_enabled = true;                 // Speech-locked smart AGC + 3:1 soft-knee vocal compressor + peak limiter
    bool use_push_to_talk = false;
    bool auto_vad_sensitivity = false;       // Automatic noise-floor tracking VAD threshold
    float vad_threshold_db = -42.0f;         // -70 .. -10 dBFS
    float vad_hold_ms = 340.0f;              // Smooth release hold tail
};

class VoiceDsp {
public:
    VoiceDsp();
    ~VoiceDsp();

    VoiceDsp(const VoiceDsp&) = delete;
    VoiceDsp& operator=(const VoiceDsp&) = delete;

    void Reset();

    // Processes one mono 48kHz frame (960 samples = 20ms) in-place.
    // Outputs post-denoise RMS level in dBFS and whether voice gate is open.
    void ProcessFrame(float* samples, size_t count, const VoiceDspConfig& cfg,
                      bool ptt_pressed, float& out_level_db, bool& out_voice_active);

    float LastNeuralVadProb() const { return last_neural_vad_; }
    float EffectiveVadThresholdDb() const { return effective_vad_db_; }

private:
    static constexpr size_t kRnnoiseFrameSize = 480; // 10ms @ 48 kHz
    static constexpr size_t kPreRollSamples = 480;   // 10ms lookahead so initial syllables are never chopped

    struct Biquad {
        float b0 = 1.0f, b1 = 0.0f, b2 = 0.0f;
        float a1 = 0.0f, a2 = 0.0f;
        float z1 = 0.0f, z2 = 0.0f;

        void Reset() { z1 = z2 = 0.0f; }
        float Process(float x) {
            float y = b0 * x + z1;
            z1 = b1 * x - a1 * y + z2;
            z2 = b2 * x - a2 * y;
            return y;
        }
    };

    static Biquad MakeHighPass(double fc_hz, double q);
    static Biquad MakePeakingEq(double fc_hz, double q, double gain_db);
    static Biquad MakeHighShelf(double fc_hz, double slope, double gain_db);

    DenoiseState* rnnoise_ = nullptr;

    Biquad hpf_{};
    Biquad eq_mud_{};
    Biquad eq_presence_{};
    Biquad eq_deess_{};

    // 10ms pre-roll delay line (lookahead voice gate)
    std::array<float, kPreRollSamples> preroll_{};
    std::vector<float> work_buf_;

    // Hybrid Neural + Energy VAD & Smooth Gate state
    float gate_gain_ = 0.0f;
    float hold_remaining_ms_ = 0.0f;
    bool gate_open_ = false;
    float last_neural_vad_ = 0.0f;
    float noise_floor_db_ = -62.0f;
    float effective_vad_db_ = -42.0f;

    // Speech-locked AGC + Soft-knee Vocal Compressor + Envelope Limiter state
    float agc_gain_ = 1.0f;
    float comp_env_ = 0.0f;
    float limiter_gain_ = 1.0f;
};

class OpusCodec {
public:
    OpusCodec() = default;
    ~OpusCodec();

    OpusCodec(const OpusCodec&) = delete;
    OpusCodec& operator=(const OpusCodec&) = delete;

    bool InitEncoder(int channels, int bitrate_bps, bool music_mode);
    bool InitDecoder(int channels);
    void SetBitrate(int bitrate_bps);
    void SetExpectedPacketLoss(int loss_pct);
    int ExpectedPacketLoss() const { return expected_loss_pct_; }

    int Encode(const float* pcm, int frame_samples, uint8_t* out_data, int max_out_bytes);
    // Pass data==nullptr or len==0 for Opus Packet Loss Concealment (PLC)
    int Decode(const uint8_t* data, int len, float* out_pcm, int frame_samples, bool decode_fec = false);

    void Destroy();

private:
    OpusEncoder* enc_ = nullptr;
    OpusDecoder* dec_ = nullptr;
    int channels_ = 1;
    int expected_loss_pct_ = 0;
};

} // namespace velox
