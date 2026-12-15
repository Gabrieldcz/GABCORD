#pragma once

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <vector>

struct OpusEncoder;
struct OpusDecoder;
struct DenoiseState;

namespace velox {

constexpr int kAudioSampleRate = 48000;
constexpr int kAudioFrameSamples = 960; // 20 ms a 48 kHz (= 2 quadros RNNoise de 480 amostras)

// Saturação suave sem degrau: passa reto até 'knee' e, acima disso, uma curva tanh que encosta em 'ceiling'.
// A curva começa com a mesma inclinação da reta, então não há salto nem "quina" no joelho
// (o antigo knee * tanh(s / knee) pulava de 0,90 para 0,69 logo acima do limiar e distorcia os picos).
// Soma 'src' (mono ou estéreo intercalado) no 'dst_stereo' com o ganho indo de g0 a g1 ao longo do quadro.
// Mudar o volume de alguém de uma vez criava um degrau na onda (estalo/"zíper" ao arrastar o controle).
inline void AddStereoWithGainRamp(float* dst_stereo, const float* src, size_t frames, int src_channels, float g0,
                                  float g1) {
    if (!dst_stereo || !src || frames == 0) return;
    const float step = (g1 - g0) / static_cast<float>(frames);
    float g = g0;
    for (size_t i = 0; i < frames; ++i) {
        g += step;
        if (src_channels == 2) {
            dst_stereo[i * 2] += src[i * 2] * g;
            dst_stereo[i * 2 + 1] += src[i * 2 + 1] * g;
        } else {
            const float s = src[i] * g;
            dst_stereo[i * 2] += s;
            dst_stereo[i * 2 + 1] += s;
        }
    }
}

inline float SoftClipSample(float s, float knee, float ceiling) {
    if (!std::isfinite(s)) return 0.0f;
    const float a = std::fabs(s);
    if (a <= knee) return s;
    const float room = ceiling - knee;
    if (room <= 0.0f) return std::copysign(knee, s);
    return std::copysign(knee + room * std::tanh((a - knee) / room), s);
}

struct VoiceDspConfig {
    float input_gain = 1.0f;                 // 0.0 .. 3.0
    bool high_pass_enabled = true;           // HPF Butterworth de 2ª ordem em 85 Hz
    bool noise_suppression_enabled = true;   // Supressão de ruído por rede neural GRU (RNNoise) + VAD neural
    int noise_suppression_mode = 1;          // 0=Desligado, 1=Padrão (RNNoise), 2=Forte (Teclado Mecânico)
    bool voice_clarity_eq_enabled = true;    // Tira o embolado estilo estúdio (260Hz), presença vocal (+2dB @ 3.2kHz), de-esser (7.5kHz)
    bool agc_enabled = true;                 // AGC inteligente travado na fala + compressor vocal 3:1 soft-knee + limitador de pico
    bool use_push_to_talk = false;
    bool auto_vad_sensitivity = false;       // Limiar do VAD com acompanhamento automático do piso de ruído
    float vad_threshold_db = -42.0f;         // -70 .. -10 dBFS
    float vad_hold_ms = 340.0f;              // Cauda suave de hold no release
};

class VoiceDsp {
public:
    VoiceDsp();
    ~VoiceDsp();

    VoiceDsp(const VoiceDsp&) = delete;
    VoiceDsp& operator=(const VoiceDsp&) = delete;

    void Reset();
    // Ao sair do mudo: esquece os 10 ms de pre-roll, o gate e o estado dos filtros de antes do mudo (senão o pedaço da fala
    // de quando você mutou sai no primeiro quadro). Mantém o RNNoise, o AGC e o piso de ruído já adaptados.
    void ResumeAfterMute();

    // Processa in-place um quadro mono de 48kHz (960 amostras = 20ms).
    // Devolve o nível RMS pós-denoise em dBFS e se o gate de voz está aberto.
    void ProcessFrame(float* samples, size_t count, const VoiceDspConfig& cfg,
                      bool ptt_pressed, float& out_level_db, bool& out_voice_active);

    // Começo de frase: o gate só tem certeza de que é fala depois que ela começou, e até lá o "f", o "s" ou a vogal
    // fraca do início já passaram. Com isto ligado, ao abrir o gate o DSP devolve em OnsetFrames() até 'max_frames'
    // quadros de 20 ms de ANTES (já limpos, com a mesma entrada suave), para quem transmite mandar na frente do atual.
    // Quem recebe já espera uns 40 ms para começar a tocar, então quase tudo cabe nessa espera. 0 = desligado.
    void AllowOnset(int max_frames) { onset_allowed_ = max_frames; }
    static constexpr int kMaxOnsetFrames = 4;
    const std::vector<float>& OnsetFrames() const { return onset_; } // vazio quando o gate não abriu neste quadro

    float LastNeuralVadProb() const { return last_neural_vad_; }
    float EffectiveVadThresholdDb() const { return effective_vad_db_; }

private:
    static constexpr size_t kRnnoiseFrameSize = 480; // 10ms @ 48 kHz
    static constexpr size_t kPreRollSamples = 480;   // lookahead de 10ms para nunca cortar as sílabas iniciais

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

    // linha de atraso de pre-roll de 10ms (gate de voz com lookahead)
    std::array<float, kPreRollSamples> preroll_{};
    std::vector<float> work_buf_;
    // Ligar/desligar o RNNoise no meio da fala: -1 = começo (vale na hora), 0 = fora, 1..2 = aquecendo, 3 = ligado
    int ns_stage_ = -1;

    // Estado do VAD híbrido (neural + energia) e do gate suave
    float gate_gain_ = 0.0f;
    float hold_remaining_ms_ = 0.0f;
    bool gate_open_ = false;
    float last_neural_vad_ = 0.0f;
    float noise_floor_db_ = -62.0f;
    float effective_vad_db_ = -42.0f;

    // Som que fica 4 s sem variar de nível não é fala (fala tem pausa e consoante fraca o tempo todo): é zumbido de
    // fonte, ventoinha, ar-condicionado. A rede neural confunde zumbido com vogal e o microfone ficava aberto.
    bool IsSteadyHum(float level_db);
    std::array<float, 8> level_min_{}; // menor nível de cada meio segundo
    size_t level_min_head_ = 0;
    int level_min_frames_ = 0;         // quadros no meio segundo atual
    int level_min_blocks_ = 0;

    // AGC + compressor + gate + limitador em sequência (passos 7 e 8)
    void ApplyDynamics(float* samples, size_t count, float target_gate);

    // Últimos quadros com o gate fechado, para devolver o começo da frase
    struct PastFrame {
        std::vector<float> pcm;
        float level_db = -90.0f;
        float vad = 0.0f;
    };
    std::array<PastFrame, kMaxOnsetFrames> past_{};
    size_t past_head_ = 0;  // onde entra o próximo
    int past_count_ = 0;
    int onset_allowed_ = 0;
    std::vector<float> onset_;

    // Estado do AGC travado na fala + compressor vocal soft-knee + limitador por envelope
    float agc_gain_ = 1.0f;
    float agc_applied_ = 1.0f; // ganho na última amostra do quadro anterior: o novo entra em rampa
    float comp_env_ = 0.0f;
    float limiter_gain_ = 1.0f;
};

// Pausa entre palavras e o resto do gate ainda aberto: ~20% dos quadros de voz saem abaixo de -52 dBFS (inaudível) e
// custavam quase o mesmo que fala, porque o Opus gasta o bitrate pedido até em silêncio. Do segundo quadro quieto em
// diante basta o mínimo; o primeiro quadro com som já volta ao bitrate cheio.
class QuietFrameSaver {
public:
    static constexpr int kQuietBps = 24000;
    int Bitrate(const float* pcm, size_t count, int full_bps) {
        double energy = 0.0;
        float peak = 0.0f;
        for (size_t i = 0; i < count; ++i) {
            energy += static_cast<double>(pcm[i]) * pcm[i];
            peak = std::fmax(peak, std::fabs(pcm[i]));
        }
        // -52 dBFS de média e nenhum pico acima de -40 dBFS (estalo curto é som, não pausa)
        const bool quiet = count > 0 && energy < 6.3e-6 * static_cast<double>(count) && peak < 0.01f;
        quiet_frames_ = quiet ? std::min(quiet_frames_ + 1, 1000) : 0;
        return quiet_frames_ >= 2 ? std::min(kQuietBps, full_bps) : full_bps;
    }

private:
    int quiet_frames_ = 0;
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
    void SetComplexity(int complexity); // 0..10: mais baixo = menos CPU
    void SetExpectedPacketLoss(int loss_pct);
    int ExpectedPacketLoss() const { return expected_loss_pct_; }

    int Encode(const float* pcm, int frame_samples, uint8_t* out_data, int max_out_bytes);
    // Passe data==nullptr ou len==0 para a ocultação de perda de pacotes do Opus (PLC)
    int Decode(const uint8_t* data, int len, float* out_pcm, int frame_samples, bool decode_fec = false);

    void Destroy();

private:
    OpusEncoder* enc_ = nullptr;
    OpusDecoder* dec_ = nullptr;
    int channels_ = 1;
    int expected_loss_pct_ = 0;
    int complexity_ = 5;
};

} // namespace velox
