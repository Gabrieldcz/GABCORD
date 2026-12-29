#pragma once

#include "audio/audio_dsp.hpp"
#include "audio/echo_canceller.hpp"
#include "audio/dsp_guard.hpp"
#include "audio/jitter_buffer.hpp"
#include "audio/recent_voice_table.hpp"
#include "audio/render_queue.hpp"
#include "audio/sound_effects.hpp"
#include "audio/soundboard.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <unordered_map>
#include <vector>

namespace velox {

struct AudioDeviceInfo {
    std::string id;   // ID do endpoint do Windows em UTF-8 ("" = padrão do sistema)
    std::string name; // Nome amigável em UTF-8
    bool is_default = false;
};

struct AudioEngineSettings {
    std::string capture_device_id;
    std::string render_device_id;
    VoiceDspConfig dsp{};
    int voice_bitrate_kbps = 96; // 32 .. 128
    float master_output_volume = 1.0f; // 0.0 .. 1.5
    float stream_output_volume = 0.85f; // 0.0 .. 1.5
    bool call_sounds_enabled = true;
    float call_sounds_volume = 0.85f; // 0.0 .. 1.5
    float soundboard_volume = 0.8f; // 0.0 .. 1.5 (volume dos efeitos do soundboard: o que você manda e o que ouve)
    int ptt_virtual_key = 0x56; // tecla 'V'
    // Cancelamento de eco do Windows (categoria "Comunicações" no microfone): para quem usa caixa de som.
    // Desligado por padrão: depende do driver, pode mudar o som do microfone e o Windows pode abaixar os outros sons.
    bool echo_cancellation = false;
};

class AudioEngine {
public:
    using PacketCallback = std::function<void(const uint8_t* opus_data, size_t len, uint32_t seq, bool speaking)>;

    AudioEngine();
    ~AudioEngine();

    AudioEngine(const AudioEngine&) = delete;
    AudioEngine& operator=(const AudioEngine&) = delete;

    static std::vector<AudioDeviceInfo> EnumerateDevices(bool capture);
    // Só os testes ligam: no lugar do que o microfone captou entra uma voz sintética (o resto do caminho é o mesmo)
    static void UseTestVoiceForTests(bool on);

    bool Start(const AudioEngineSettings& settings, PacketCallback on_voice_packet);
    void Stop();
    bool IsRunning() const { return running_.load(); }

    void UpdateSettings(const AudioEngineSettings& settings);
    AudioEngineSettings GetSettings() const;

    void SetMuted(bool muted) { muted_.store(muted); }
    void SetDeafened(bool deafened) { deafened_.store(deafened); }
    void SetCallActive(bool active);
    void SetMicTestEnabled(bool enabled);
    bool IsMuted() const { return muted_.load(); }
    bool IsDeafened() const { return deafened_.load(); }
    bool IsCallActive() const { return call_active_.load(); }
    bool IsMicTestEnabled() const { return mic_test_.load(); }
    bool IsCaptureStandby() const { return capture_standby_.load(std::memory_order_acquire); }
    bool IsRenderStandby() const { return render_standby_.load(std::memory_order_acquire); }

    // Captura de loopback do sistema/jogo (para o compartilhamento de tela; exclui as vozes da própria call do GABCORD no Win10 2004+/Win11!)
    bool StartLoopbackCapture(PacketCallback on_stream_audio_packet);
    void StopLoopbackCapture();
    bool IsLoopbackRunning() const { return loopback_running_.load(); }
    bool IsLoopbackProcessExcluded() const { return loopback_process_excluded_.load(std::memory_order_acquire); }

    // Gravação e reprodução inline de mensagens de voz do chat (usa as threads de standby do WASAPI que já existem — 0% de CPU ocioso!)
    struct VoiceNotePlaybackState {
        std::string active_id;
        bool playing = false;
        uint32_t position_ms = 0;
        uint32_t duration_ms = 0;
        float progress = 0.0f;
    };
    bool StartVoiceNoteRecording();
    void CancelVoiceNoteRecording();
    bool StopVoiceNoteRecording(std::vector<float>& out_pcm_48k, uint32_t& out_duration_ms);
    bool IsVoiceNoteRecording() const { return voice_note_recording_.load(std::memory_order_acquire); }
    uint32_t GetVoiceNoteRecordingMs() const;
    std::array<float, 24> GetVoiceNoteLiveBars() const;

    bool PlayVoiceNote(const std::string& id, std::vector<float> pcm_48k_mono,
                       uint32_t duration_ms, float start_progress = 0.0f);
    void TogglePauseVoiceNote();
    void SeekVoiceNote(float progress_01);
    void StopVoiceNote();
    VoiceNotePlaybackState GetVoiceNotePlaybackState() const;

    // Recebe os pacotes de áudio remoto que chegam
    // stereo = true para pacotes com kAudioFlagStereo (bot de música): decoder Opus de 2 canais para esse peer
    void PushRemoteVoicePacket(uint32_t peer_id, uint32_t seq, const uint8_t* opus_data, size_t len, bool stereo = false);
    void PushRemoteStreamAudioPacket(uint32_t seq, const uint8_t* opus_data, size_t len);
    void ClearRemoteStreamAudio();

    // Dica da condição de rede ao vivo (ajusta o FEC in-band do Opus e o jitter buffer adaptativo de voz/stream)
    void SetNetworkHint(uint32_t jitter_ms, uint8_t loss_pct, bool relay_mode);

    // Sons de call/interface sintetizados em estéreo em tempo real (Join, Leave, PeerJoin, PeerLeave, Mute, Deafen, StreamStart)
    void PlaySoundCue(SoundCue cue, float gain = 1.0f);

    // Soundboard: toca o efeito NA CALL (mixado na sua voz depois do supressor/gate) e localmente.
    // Não toca fora da call, mutado/ensurdecido ou antes de passar o tempo do anti-spam.
    enum class SoundboardResult { Ok, NotInCall, Muted, Cooldown, Empty };
    SoundboardResult PlaySoundboard(SoundPcm pcm, uint32_t* out_wait_ms = nullptr);
    uint32_t SoundboardCooldownRemainingMs() const;
    // Prévia do soundboard: toca só para você (não vai para a call e não gasta o anti-spam)
    void PreviewSoundboard(SoundPcm pcm);
    // Apertar para falar: continua transmitindo release_ms depois de soltar a tecla; bipe opcional ao apertar/soltar
    void SetPttExtras(int release_ms, bool beep) {
        ptt_release_ms_.store(release_ms < 0 ? 0 : (release_ms > 2000 ? 2000 : release_ms));
        ptt_beep_.store(beep);
    }

    // Controles de mixagem de reprodução por usuário
    void SetPeerVolume(uint32_t peer_id, float volume); // 0.0 .. 2.0
    float GetPeerVolume(uint32_t peer_id) const;
    void SetPeerLocalMute(uint32_t peer_id, bool muted);
    bool GetPeerLocalMute(uint32_t peer_id) const;

    // Telemetria ao vivo para a interface
    float GetLocalMicLevelDb() const { return local_mic_db_.load(); }
    float GetLocalNeuralVadProb() const { return local_neural_vad_.load(); }
    float GetEffectiveVadDb() const { return local_effective_vad_db_.load(); }
    bool IsLocalSpeaking() const { return local_speaking_.load(); }
    bool IsSpeakingWhileMuted() const { return speaking_while_muted_.load(); }
    uint32_t DeviceTopologyVersion() const { return device_topology_version_.load(); }
    // true = o aparelho escolhido nas configurações não está conectado e o padrão do Windows está sendo usado
    bool IsCaptureDeviceMissing() const { return capture_device_missing_.load(std::memory_order_relaxed); }
    bool IsRenderDeviceMissing() const { return render_device_missing_.load(std::memory_order_relaxed); }
    bool IsPeerSpeaking(uint32_t peer_id) const;

    // Saúde do caminho de voz (contadores desde o Start ou o último ResetHealth): mostra se o PC está dando conta
    struct Health {
        uint32_t render_frames = 0;     // quadros de 20 ms entregues à saída
        uint32_t render_underruns = 0;  // vezes em que a fila da saída secou (buraco audível)
        uint32_t render_queue_ms = 0;   // fila que a saída está mantendo agora (cresce quando o PC engasga)
        uint32_t render_max_gap_ms = 0; // maior espera entre dois quadros entregues
        uint32_t voice_ok = 0;          // quadros de voz tocados do pacote de verdade
        uint32_t voice_concealed = 0;   // quadros inventados (PLC/FEC) por falta do pacote
        uint32_t voice_missing = 0;     // quadros em que a pessoa falava e não saiu nada
        uint32_t voice_backlog_max = 0; // maior fila de pacotes de uma pessoa (atraso = 20 ms cada)
        uint32_t capture_frames = 0;    // quadros do microfone processados
        uint32_t capture_cost_us = 0;   // tempo médio para tratar e codificar um quadro do microfone
        uint32_t capture_guard = 0;     // 0 = qualidade total, 1 = Opus leve, 2 = sem supressão de ruído (PC afogado)
        uint32_t capture_glitches = 0;  // trechos do microfone perdidos porque a captura não acordou a tempo
    };
    Health GetHealth() const;
    void ResetHealth();

    // Hooks de callback de hot-plug chamados pelo IMMNotificationClient COM
    void NotifyDefaultDeviceChanged(bool is_capture, const std::string& new_default_id = std::string());
    void NotifyDeviceStateChanged(const std::string& device_id);
    void NotifyDeviceListChanged();

private:
    struct PeerPlaybackState {
        OpusCodec decoder;
        int channels = 1; // 2 = música estéreo do bot / áudio do stream
        JitterRing jitter_buf; // anel fixo: chegar e tocar pacotes não aloca nada
        JitterDrainPolicy drain;
        JitterCushion cushion;
        bool starved = false; // a saída pediu um quadro no meio da fala e a fila estava vazia
        uint32_t next_seq = 0;
        bool seq_init = false;
        bool prebuffering = true;
        uint32_t prebuf_start_ms = 0;
        int consecutive_missing = 0;
        uint32_t last_rx_ms = 0;
        float volume = 1.0f;
        float applied_volume = 0.0f; // volume usado no último quadro (a mudança vira rampa, sem estalo)
        bool local_mute = false;
        bool last_concealed = false; // o último quadro saiu do PLC/FEC, não do pacote
    };

    void CaptureLoop();
    void RenderLoop();
    void SetOpenedDevice(bool is_capture, const std::string& opened_id, bool fell_back);
    // Decodifica o próximo quadro de 20 ms do jitter buffer (FEC/PLC quando falta pacote) e drena a fila
    // se ela ficou acima do alvo por muito tempo. Retorna as amostras por canal decodificadas (0 = nada).
    static int DecodeJitterFrame(PeerPlaybackState& st, float* out, size_t target, uint32_t force_drop_ms,
                                 uint32_t now_ms);
    void LoopbackLoop();

    std::atomic<bool> running_{false};
    std::atomic<bool> restart_capture_{false};
    std::atomic<bool> restart_render_{false};
    std::atomic<bool> muted_{false};
    std::atomic<bool> deafened_{false};
    std::atomic<bool> call_active_{false};
    std::atomic<bool> mic_test_{false};
    std::atomic<bool> capture_standby_{true};
    std::atomic<bool> render_standby_{true};
    std::mutex wake_mtx_;
    std::condition_variable cap_cv_;
    std::condition_variable ren_cv_;

    std::atomic<float> local_mic_db_{-90.0f};
    std::atomic<float> local_neural_vad_{0.0f};
    std::atomic<float> local_effective_vad_db_{-42.0f};
    std::atomic<bool> local_speaking_{false};
    std::atomic<bool> speaking_while_muted_{false};
    std::atomic<uint32_t> device_topology_version_{1};
    std::atomic<uint32_t> net_jitter_ms_{0};
    EchoReference echo_ref_;              // o que foi para o alto-falante, para o cancelamento de eco
    std::atomic<bool> echo_ref_on_{false};
    std::atomic<uint8_t> net_loss_pct_{0};
    std::atomic<bool> net_relay_mode_{false};

    mutable std::mutex settings_mtx_;
    std::atomic<uint32_t> settings_version_{1}; // a captura só copia as configurações quando isto muda
    AudioEngineSettings settings_{};
    PacketCallback voice_cb_;
    std::string opened_capture_id_; // aparelhos abertos agora (sob settings_mtx_): o hot-plug só reinicia o que importa
    std::string opened_render_id_;
    std::atomic<bool> capture_device_missing_{false};
    std::atomic<bool> render_device_missing_{false};

    struct HealthCounters {
        std::atomic<uint32_t> render_frames{0}, render_underruns{0}, render_max_gap_ms{0}, voice_ok{0}, voice_concealed{0},
            voice_missing{0}, voice_backlog_max{0}, capture_frames{0}, capture_glitches{0};
    };
    std::atomic<uint32_t> capture_cost_us_{0};
    std::atomic<uint32_t> capture_guard_{0};
    HealthCounters health_;
    std::atomic<uint32_t> render_queue_ms_{RenderQueuePolicy::kBaseMs};

    std::thread capture_thread_;
    std::thread render_thread_;

    // Captura de loopback
    std::atomic<bool> loopback_running_{false};
    std::atomic<bool> restart_loopback_{false};
    std::atomic<bool> loopback_process_excluded_{false};
    std::mutex loopback_cb_mtx_;
    PacketCallback loopback_cb_;
    std::thread loopback_thread_;

    // Gravação e reprodução de mensagens de voz do chat
    std::atomic<bool> voice_note_recording_{false};
    mutable std::mutex voice_rec_mtx_;
    std::vector<float> voice_rec_pcm_;
    std::array<float, 24> voice_rec_bars_{};
    size_t voice_rec_bar_cursor_ = 0;

    std::atomic<bool> voice_note_playing_{false};
    mutable std::mutex voice_play_mtx_;
    std::string voice_play_id_;
    std::vector<float> voice_play_pcm_;
    size_t voice_play_pos_ = 0;
    uint32_t voice_play_duration_ms_ = 0;

    // Estado da reprodução de voz e áudio de stream remotos
    mutable std::mutex playback_mtx_;
    std::unordered_map<uint32_t, std::unique_ptr<PeerPlaybackState>> peer_streams_;
    RecentVoiceTable recent_voice_; // quem falou agora há pouco (leitura da interface sem trava)
    std::unique_ptr<PeerPlaybackState> remote_stream_audio_;
    // Retorno do teste de microfone: anel fixo de 6 quadros (alocar e soltar memória a cada 20 ms nas duas
    // threads de som disputava a trava do heap com o resto do app)
    struct MicTestRing {
        std::array<std::array<float, static_cast<size_t>(kAudioFrameSamples)>, 6> slots{};
        size_t head = 0, count = 0;
        bool empty() const { return count == 0; }
        void clear() { count = 0; }
        void Push(const float* frame) {
            if (count >= slots.size()) return;
            std::copy_n(frame, slots[0].size(), slots[(head + count) % slots.size()].begin());
            ++count;
        }
        const float* Front() const { return slots[head].data(); }
        void Pop() {
            head = (head + 1) % slots.size();
            --count;
        }
    };
    MicTestRing mic_test_fifo_;
    SoundEffectsMixer sfx_;

    // Soundboard: efeito que vai junto da sua voz + cópia que você ouve; anti-spam
    PcmOneShotMixer sb_send_;
    std::atomic<int> ptt_release_ms_{200};
    std::atomic<bool> ptt_beep_{false};
    PcmOneShotMixer sb_local_;
    SoundboardCooldown sb_cooldown_;
};

} // namespace velox
