// Testes de áudio e vídeo que rodam sem hardware (DSP, jitter buffer, mixers, soundboard).
// Rodam junto com a suíte toda ou com --audio-only.

#include "audio/audio_dsp.hpp"
#include "audio/sound_effects.hpp"
#include "audio/soundboard.hpp"
#include "audio/voice_note.hpp"
#include "common/realtime_thread.hpp"
#include "audio/recent_voice_table.hpp"
#include "audio/render_queue.hpp"
#include "audio/jitter_buffer.hpp"
#include "audio/dsp_guard.hpp"
#include "d3d11.h"
#include "d3d10.h"
#include "audio/echo_canceller.hpp"
#include "audio/capture_converter.hpp"
#include "audio/device_fallback.hpp"
#include "video/mf_decoder.hpp"
#include "video/camera_capture.hpp"
#include "video/video_processor.hpp"
#include "video/keyframe_pacer.hpp"
#include "video/video_load_guard.hpp"
#include "video/mf_encoder.hpp"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <memory>
#include <thread>
#include <vector>

using namespace velox;

namespace {

int g_midia_failures = 0;

#define MCHECK(cond, msg) do { \
    if (!(cond)) { \
        std::fprintf(stderr, "  [FAIL] %s (line %d)\n", msg, __LINE__); \
        ++g_midia_failures; \
    } else { \
        std::printf("  [PASS] %s\n", msg); \
    } \
} while (0)

void TestSoftClip() {
    // Sem degrau: varrendo a entrada, a saída nunca pula nem desce, e nunca passa do teto
    bool monotonic = true;
    bool bounded = true;
    float max_step = 0.0f;
    float prev = SoftClipSample(0.0f, 0.90f, 0.99f);
    for (int i = 1; i <= 40000; ++i) {
        const float x = static_cast<float>(i) * 0.0001f; // 0 .. 4
        const float y = SoftClipSample(x, 0.90f, 0.99f);
        if (y < prev) monotonic = false;
        if (std::fabs(y) > 0.99f) bounded = false;
        max_step = std::fmax(max_step, y - prev);
        prev = y;
        if (std::fabs(SoftClipSample(-x, 0.90f, 0.99f) + y) > 1e-6f) bounded = false; // simétrica
    }
    MCHECK(monotonic && bounded && max_step <= 0.00011f,
           "SoftClipSample: curva contínua, simétrica e sempre abaixo do teto");
    MCHECK(SoftClipSample(0.5f, 0.90f, 0.99f) == 0.5f && SoftClipSample(0.9f, 0.90f, 0.99f) == 0.9f,
           "SoftClipSample: abaixo do joelho o sinal passa intacto");
    MCHECK(SoftClipSample(0.9001f, 0.90f, 0.99f) > 0.899f,
           "SoftClipSample: logo acima do joelho não cai para 0,69 como o tanh antigo");
    MCHECK(SoftClipSample(NAN, 0.90f, 0.99f) == 0.0f && SoftClipSample(INFINITY, 0.90f, 0.99f) == 0.0f,
           "SoftClipSample: NaN/infinito viram silêncio");
}

void TestVoiceNoteLoudPeaks() {
    // Mensagem de voz com picos de 0,95: o limitador não pode derrubar o pico para ~0,70
    std::vector<float> pcm(static_cast<size_t>(kAudioSampleRate) / 2);
    for (size_t i = 0; i < pcm.size(); ++i) {
        pcm[i] = 0.95f * static_cast<float>(std::sin(2.0 * 3.14159265358979 * 100.0 * static_cast<double>(i) / kAudioSampleRate));
    }
    std::vector<uint8_t> wav;
    DecodedVoiceNote dec;
    const bool ok = EncodeVoiceNoteWav24k(pcm.data(), pcm.size(), wav) && DecodeVoiceNoteWav(wav.data(), wav.size(), dec);
    float peak = 0.0f;
    for (float v : dec.pcm_48k_mono) peak = std::fmax(peak, std::fabs(v));
    MCHECK(ok && peak > 0.93f && peak < 1.0f, "Mensagem de voz: pico de 0,95 sai suave perto de 0,95, sem degrau");
}

void TestSoundboardMixSaturation() {
    // Voz alta + efeito alto: o resultado fica abaixo de 0,98 mas sem virar um platô cortado reto
    auto pcm = std::make_shared<const std::vector<float>>(static_cast<size_t>(kAudioFrameSamples), 0.6f);
    PcmOneShotMixer mixer;
    mixer.Play(pcm, 1.0f);
    std::vector<float> frame(static_cast<size_t>(kAudioFrameSamples));
    for (size_t i = 0; i < frame.size(); ++i) frame[i] = 0.8f * static_cast<float>(i) / static_cast<float>(frame.size());
    const bool mixed = MixSoundboardIntoVoiceFrame(mixer, frame.data(), frame.size(), false);
    bool bounded = true;
    bool rising = true;
    for (size_t i = 0; i < frame.size(); ++i) {
        if (std::fabs(frame[i]) > 0.98f) bounded = false;
        if (i > 0 && frame[i] <= frame[i - 1]) rising = false;
    }
    MCHECK(mixed && bounded && rising, "Soundboard na voz: soma alta satura suave (sem platô) e fica abaixo de 0,98");
    MCHECK(!mixer.HasActive(), "Soundboard na voz: efeito de um quadro termina e libera o mixer");
}

void TestDspResumeAfterMute() {
    // Fala alta abre o gate; depois do mudo, o primeiro quadro (de silêncio) não pode trazer a fala de antes
    VoiceDsp dsp;
    VoiceDspConfig cfg{};
    cfg.noise_suppression_enabled = false;
    cfg.vad_threshold_db = -40.0f;
    std::vector<float> frame(static_cast<size_t>(kAudioFrameSamples));
    float db = 0.0f;
    bool active = false;
    for (int f = 0; f < 10; ++f) {
        for (size_t i = 0; i < frame.size(); ++i) {
            frame[i] = 0.3f * static_cast<float>(std::sin(2.0 * 3.14159265358979 * 300.0 * static_cast<double>(f * kAudioFrameSamples + static_cast<int>(i)) / kAudioSampleRate));
        }
        dsp.ProcessFrame(frame.data(), frame.size(), cfg, false, db, active);
    }
    const bool was_open = active;
    dsp.ResumeAfterMute();
    std::fill(frame.begin(), frame.end(), 0.0f);
    dsp.ProcessFrame(frame.data(), frame.size(), cfg, false, db, active);
    float peak = 0.0f;
    for (float v : frame) peak = std::fmax(peak, std::fabs(v));
    MCHECK(was_open && peak < 1e-4f && !active, "VoiceDsp: ao sair do mudo não vaza o pre-roll de antes do mudo");
}

void TestEncoderReopenCycles(int ciclos) {
    // Abrir e fechar o encoder várias vezes (cada transmissão/câmera abre um) não pode esgotar as sessões
    // de hardware da GPU: o NVENC dos drivers comuns aceita poucas sessões ao mesmo tempo
    if (!MfVideoEncoder::IsHardwareEncoderAvailable(VideoCodec::H264)) {
        std::printf("  (sem encoder H.264 de hardware: ciclo de reabertura pulado)\n");
        return;
    }
    const uint32_t w = 320, h = 240;
    std::vector<uint8_t> nv12(static_cast<size_t>(w) * h * 3 / 2, 128);
    bool all_hw = true;
    bool all_ok = true;
    for (int i = 0; i < ciclos; ++i) {
        MfVideoEncoder enc;
        if (!enc.Init(VideoCodec::H264, w, h, 30, 800, nullptr)) {
            all_ok = false;
            break;
        }
        if (!enc.IsHardware()) all_hw = false;
        // Fecha com 0 a 4 quadros entregues: o encerramento tem que aguentar quadro ainda na GPU
        std::vector<EncodedVideoFrame> out;
        for (int f = 0; f < i % 5; ++f) {
            enc.EncodeCpuNv12(nv12.data(), w, static_cast<uint64_t>(f) * 333333ULL, 333333, f == 0, out);
        }
        enc.Shutdown();
    }
    MCHECK(all_ok && all_hw, "Encoder: aberturas seguidas continuam no hardware (sessões da GPU são devolvidas)");
}

void TestSoftwareEncoderKeyframes() {
    // Encoder de software (sem GPU): 30 quadros, só o primeiro e o 15º pedidos como quadro-chave.
    // Os outros não podem sair marcados como chave (nem ganhar SPS/PPS na frente) e tudo tem que decodificar.
    const uint32_t w = 320, h = 240;
    MfVideoEncoder enc;
    if (!enc.Init(VideoCodec::H264, w, h, 30, 800, nullptr, false)) {
        std::printf("  (sem encoder H.264 de software: teste pulado) %s\n", enc.LastError().c_str());
        return;
    }
    MfVideoDecoder dec;
    const bool dec_ok = dec.Init(VideoCodec::H264, w, h, false);
    std::vector<uint8_t> nv12(static_cast<size_t>(w) * h * 3 / 2, 128);
    int keyframes = 0;
    int frames_out = 0;
    int decoded = 0;
    std::vector<DecodedNv12Frame> pool;
    for (int i = 0; i < 30; ++i) {
        for (uint32_t y = 0; y < h; ++y) {
            for (uint32_t x = 0; x < w; ++x) nv12[y * w + x] = static_cast<uint8_t>((x + y + i * 7) & 0xFF);
        }
        std::vector<EncodedVideoFrame> out;
        enc.EncodeCpuNv12(nv12.data(), w, static_cast<uint64_t>(i) * 333333ULL, 333333ULL, i == 0 || i == 15, out);
        for (auto& f : out) {
            ++frames_out;
            if (f.keyframe) ++keyframes;
            size_t n = 0;
            if (dec_ok && dec.DecodeInto(f.data.data(), f.data.size(), f.pts_100ns, pool, n)) decoded += static_cast<int>(n);
        }
    }
    MCHECK(!enc.IsHardware() && frames_out >= 25 && keyframes >= 1 && keyframes <= 3,
           "Encoder de software: só os quadros pedidos saem como chave (amostra de saída reaproveitada limpa)");
    MCHECK(!dec_ok || decoded >= 20, "Encoder de software: o que sai decodifica");
}

void TestSoundCueBurstDoesNotStack() {
    // 5 avisos de mensagem no mesmo instante soam como um só, não 5x mais alto
    auto peak_of = [](int plays) {
        SoundEffectsMixer mix;
        for (int i = 0; i < plays; ++i) mix.Play(SoundCue::MessageNotify, 1.0f);
        std::vector<float> out(static_cast<size_t>(kAudioFrameSamples) * 2);
        float peak = 0.0f;
        for (int f = 0; f < 10; ++f) {
            std::fill(out.begin(), out.end(), 0.0f);
            mix.MixInto(out.data(), static_cast<size_t>(kAudioFrameSamples), 1.0f);
            for (float v : out) peak = std::fmax(peak, std::fabs(v));
        }
        return peak;
    };
    const float one = peak_of(1);
    const float five = peak_of(5);
    MCHECK(one > 0.05f && five <= one * 1.01f, "Sons da call: rajada do mesmo aviso não empilha volume");

    // Depois dos primeiros 60 ms, tocar de novo é um segundo aviso de verdade
    SoundEffectsMixer mix;
    mix.Play(SoundCue::PeerJoin, 1.0f);
    std::vector<float> out(static_cast<size_t>(kAudioFrameSamples) * 2);
    for (int f = 0; f < 4; ++f) mix.MixInto(out.data(), static_cast<size_t>(kAudioFrameSamples), 1.0f);
    mix.Play(SoundCue::PeerJoin, 1.0f);
    const size_t total = mix.CueFrameCount(SoundCue::PeerJoin);
    size_t frames_left = 0;
    while (mix.HasActiveVoices() && frames_left < 48000) {
        mix.MixInto(out.data(), static_cast<size_t>(kAudioFrameSamples), 1.0f);
        frames_left += static_cast<size_t>(kAudioFrameSamples);
    }
    MCHECK(frames_left + 4u * kAudioFrameSamples > total, "Sons da call: aviso repetido depois de 60 ms toca de novo");
}

void TestGainRamp() {
    // Volume de 0,2 para 1,5 num quadro: sem degrau entre amostras vizinhas, termina no ganho novo
    const size_t n = static_cast<size_t>(kAudioFrameSamples);
    std::vector<float> src(n, 0.5f);
    std::vector<float> dst(n * 2, 0.0f);
    AddStereoWithGainRamp(dst.data(), src.data(), n, 1, 0.2f, 1.5f);
    float max_step = 0.0f;
    for (size_t i = 1; i < n; ++i) max_step = std::fmax(max_step, std::fabs(dst[i * 2] - dst[(i - 1) * 2]));
    MCHECK(max_step < 0.01f && std::fabs(dst[(n - 1) * 2] - 0.75f) < 1e-3f && dst[1] == dst[0],
           "Volume por pessoa: mudança vira rampa dentro do quadro e chega no valor novo");
    // Estéreo mantém os canais separados
    std::vector<float> st(n * 2);
    for (size_t i = 0; i < n; ++i) { st[i * 2] = 0.4f; st[i * 2 + 1] = -0.4f; }
    std::fill(dst.begin(), dst.end(), 0.0f);
    AddStereoWithGainRamp(dst.data(), st.data(), n, 2, 1.0f, 1.0f);
    MCHECK(std::fabs(dst[10] - 0.4f) < 1e-6f && std::fabs(dst[11] + 0.4f) < 1e-6f,
           "Volume por pessoa: rampa em áudio estéreo preserva esquerda e direita");
}

void TestSoundboardVoiceStealFades() {
    // Um som alto e 3 silenciosos tocando; o 5º (silencioso) entra e o alto, mais antigo, tem que sair.
    // Antes ele sumia de uma amostra para a outra (degrau de 0,3 = clique); agora sai em rampa de 10 ms.
    auto loud = std::make_shared<const std::vector<float>>(48000, 0.3f);
    auto quiet = std::make_shared<const std::vector<float>>(48000, 0.0f);
    PcmOneShotMixer mix;
    mix.Play(loud, 1.0f);
    for (int i = 0; i < 3; ++i) mix.Play(quiet, 1.0f);
    std::vector<float> out(static_cast<size_t>(kAudioFrameSamples), 0.0f);
    mix.MixMono(out.data(), out.size());
    std::vector<float> seq(1, out.back());
    mix.Play(quiet, 1.0f);
    for (int f = 0; f < 3; ++f) {
        std::fill(out.begin(), out.end(), 0.0f);
        mix.MixMono(out.data(), out.size());
        seq.insert(seq.end(), out.begin(), out.end());
    }
    float max_step = 0.0f;
    for (size_t i = 1; i < seq.size(); ++i) max_step = std::fmax(max_step, std::fabs(seq[i] - seq[i - 1]));
    MCHECK(std::fabs(seq[0] - 0.3f) < 1e-4f && max_step < 0.01f && std::fabs(seq.back()) < 1e-6f,
           "Soundboard: 5º som substitui o mais antigo em rampa (sem clique)");
}

void TestRealtimeThreadScope() {
    // A thread de som nunca fica em prioridade comum: com MMCSS ou, sem ele, no plano B (TIME_CRITICAL)
    bool ok = false, plano_b = false, voltou = false, marca = false;
    std::thread([&] {
        {
            RealtimeThreadScope rt(RealtimeThreadScope::Use::Audio);
            ok = rt.Level() != RealtimeLevel::None;
        }
        {
            RealtimeThreadScope rt(RealtimeThreadScope::Use::Audio, false);
            plano_b = rt.Level() == RealtimeLevel::TimeCritical &&
                      GetThreadPriority(GetCurrentThread()) == THREAD_PRIORITY_TIME_CRITICAL;
            marca = ThisThreadIsRealtime();
        }
        voltou = GetThreadPriority(GetCurrentThread()) == THREAD_PRIORITY_NORMAL && !ThisThreadIsRealtime();
    }).join();
    MCHECK(ok && plano_b && marca, "Prioridade de som: MMCSS ou plano B quando o serviço não está disponível");
    MCHECK(voltou, "Prioridade de som: a thread volta ao normal quando o som para");
}

void TestRealtimeLock() {
    // Quem divide trava com a thread de som não pode perder a CPU com ela na mão
    std::mutex m;
    int dentro = -99, depois = -99;
    bool livre = false;
    std::thread([&] {
        SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_BELOW_NORMAL);
        {
            const RealtimeLock lk(m);
            dentro = GetThreadPriority(GetCurrentThread());
        }
        depois = GetThreadPriority(GetCurrentThread());
        livre = m.try_lock();
        if (livre) m.unlock();
    }).join();
    MCHECK(dentro == THREAD_PRIORITY_TIME_CRITICAL && depois == THREAD_PRIORITY_BELOW_NORMAL && livre,
           "Trava dividida com o som: prioridade sobe só enquanto a trava está na mão");
}

void TestRecentVoiceTable() {
    RecentVoiceTable t;
    t.Touch(7, 1000);
    t.Touch(7 + RecentVoiceTable::kSlots, 1100); // mesmo slot: os dois continuam separados
    const bool basico = t.HeardWithin(7, 1200, 250) && !t.HeardWithin(7, 1260, 250) &&
                        t.HeardWithin(7 + RecentVoiceTable::kSlots, 1260, 250) && !t.HeardWithin(9, 1000, 250);
    for (uint32_t id = 1000; id < 1200; ++id) t.Touch(id, 2000 + id);
    const bool cheia = t.HeardWithin(1199, 2000 + 1200, 250) && !t.HeardWithin(7, 3200, 250);
    MCHECK(basico && cheia, "Quem está falando: consulta sem trava, com colisão e tabela cheia");
}

void TestRenderQueuePolicy() {
    RenderQueuePolicy q;
    const bool base = q.TargetMs() == 60;
    q.OnUnderrun(1000);
    q.OnUnderrun(1030); // a mesma parada vista de novo
    const bool um = q.TargetMs() == 80;
    for (uint32_t t = 2000; t < 12000; t += 1000) q.OnUnderrun(t);
    const bool teto = q.TargetMs() == 160;
    q.OnFrame(11000 + 19000);
    const bool segura = q.TargetMs() == 160;
    uint32_t t = 11000;
    for (; t < 11000 + 5 * 20000 + 1000; t += 20) q.OnFrame(t);
    MCHECK(base && um && teto && segura && q.TargetMs() == 60,
           "Fila da saída: cresce quando seca, tem teto e volta a 60 ms com o PC calmo");
}

void TestBacklogRecovery() {
    // O PC (ou a rede) travou e 12 quadros chegaram juntos: a fila tem que voltar ao alvo em ~0,5 s, não em 3 s
    JitterDrainPolicy d;
    size_t fila = 12;
    uint32_t t = 5000;
    int tocados = 0;
    while (fila > 3 && tocados < 500) {
        if (d.Check(fila, 2, t, 1000) == JitterDrainPolicy::kDropNow) {
            --fila;
            d.OnDropped(t);
        }
        t += 20; // toca um quadro e chega outro: a fila só cai com descarte
        ++tocados;
    }
    MCHECK(fila == 3 && tocados * 20 <= 600, "Voz atrasada por um engasgo volta ao normal em até 0,6 s");
    MCHECK(d.Check(3, 2, t + 20, 1000) == JitterDrainPolicy::kNone, "Voz atrasada: chegou no alvo, para de acelerar");

    // Emenda: senoide de 200 Hz com um quadro no meio descartado. O maior degrau tem que ser o da própria senoide
    const auto onda = [](int quadro, std::vector<float>& v) {
        for (int i = 0; i < kAudioFrameSamples; ++i) {
            v[static_cast<size_t>(i)] = 0.5f * std::sin(6.2831853f * 203.0f * static_cast<float>(quadro * kAudioFrameSamples + i) / 48000.0f);
        }
    };
    std::vector<float> a(960), b(960), c(960);
    onda(0, a);
    onda(1, b); // descartado
    onda(2, c);
    JitterDrainPolicy::BlendDroppedFrame(b.data(), c.data(), 960, 1);
    const float natural = 0.5f * 6.2831853f * 203.0f / 48000.0f;
    float degrau = std::fabs(c[0] - a[959]);
    for (size_t i = 1; i < c.size(); ++i) degrau = std::fmax(degrau, std::fabs(c[i] - c[i - 1]));
    std::vector<float> d2(960);
    onda(3, d2);
    degrau = std::fmax(degrau, std::fabs(d2[0] - c[959]));
    MCHECK(degrau < natural * 1.3f, "Quadro descartado é emendado sem degrau (sem estalo)");
}

void TestJitterCushion() {
    JitterCushion c;
    const bool solto = !c.OnStarved(1000) && c.Extra() == 0;
    const bool longe = !c.OnStarved(20000) && c.Extra() == 0; // 19 s depois: outro engasgo solto
    const bool cresceu = c.OnStarved(21000) && c.Extra() == 1;
    for (uint32_t t = 22000; t < 62000; t += 1000) c.OnStarved(t);
    const bool teto = c.Extra() == JitterCushion::kMaxExtra;
    uint32_t t = 61000;
    for (; t < 61000 + 80000; t += 20) c.OnPlayed(t);
    MCHECK(solto && longe && cresceu && teto && c.Extra() == 0,
           "Colchão da voz: cresce só com engasgo repetido, tem teto e volta ao normal");
}

void TestDenoiseToggleNoClick() {
    // Ligar/desligar a supressão no meio de um som contínuo não pode criar degrau na onda
    VoiceDsp dsp;
    VoiceDspConfig cfg;
    cfg.agc_enabled = false;
    cfg.voice_clarity_eq_enabled = false;
    cfg.use_push_to_talk = true; // gate sempre aberto: só a troca interessa
    std::vector<float> f(960);
    float prev = 0.0f, normal = 0.0f, troca = 0.0f;
    for (int q = 0; q < 120; ++q) {
        cfg.noise_suppression_enabled = (q / 20) % 2 == 0;
        for (int i = 0; i < 960; ++i) {
            const float t = static_cast<float>(q * 960 + i) / 48000.0f;
            f[static_cast<size_t>(i)] = 0.25f * std::sin(6.2831853f * 180.0f * t) + 0.1f * std::sin(6.2831853f * 360.0f * t);
        }
        float db = 0.0f;
        bool va = false;
        dsp.ProcessFrame(f.data(), f.size(), cfg, true, db, va);
        float deg = std::fabs(f[0] - prev);
        for (size_t i = 1; i < f.size(); ++i) deg = std::fmax(deg, std::fabs(f[i] - f[i - 1]));
        prev = f.back();
        if (q < 10) continue;
        if (q % 20 < 5) troca = std::fmax(troca, deg); else normal = std::fmax(normal, deg);
    }
    std::printf("  (maior degrau: %.4f na troca, %.4f no resto)\n", troca, normal);
    MCHECK(troca <= normal * 1.25f, "Supressão de ruído: ligar e desligar no meio da fala não estala");
}

void TestDspGuard() {
    DspGuard g;
    uint32_t t = 1000;
    const auto roda = [&](float custo, uint32_t fila, int ms) {
        for (int i = 0; i < ms; i += 20, t += 20) g.OnFrame(custo, fila, t);
        return g.level();
    };
    const bool normal = roda(1.0f, 0, 5000) == DspGuard::kFull;
    g.OnFrame(60.0f, 0, t); // um pico solto (a thread perdeu a CPU uma vez)
    const bool pico = roda(1.0f, 0, 1000) == DspGuard::kFull;
    const bool cortou = roda(18.0f, 0, 2000) == DspGuard::kNoDenoise;
    const bool segurou = roda(1.0f, 0, 5000) == DspGuard::kNoDenoise;
    const bool voltou = roda(1.0f, 0, 30000) == DspGuard::kFull;
    // Piora assim que devolve: a próxima volta demora o dobro
    roda(18.0f, 0, 2000);
    const bool dobrou = roda(1.0f, 0, 15000) == DspGuard::kNoDenoise;
    MCHECK(normal && pico && cortou && segurou && voltou && dobrou,
           "Microfone: corta qualidade só com sobrecarga de verdade e devolve sem ficar indo e voltando");
}

void TestVideoLoadGuard() {
    // Simula um PC que leva 'custo' ms por quadro em resolução cheia (o custo cai com a área)
    VideoLoadGuard g;
    uint32_t t = 1000;
    const auto roda = [&](float custo, float atraso, uint32_t seg) {
        const uint32_t fim = t + seg * 1000u;
        while (t < fim) {
            const float iv = 1000.0f / static_cast<float>(g.FpsCap(60));
            const float area = static_cast<float>(g.ScalePct() * g.ScalePct()) / 10000.0f;
            g.OnFrame(custo * area, atraso, false, iv);
            g.Evaluate(t);
            t += static_cast<uint32_t>(iv);
        }
    };
    roda(4.0f, 0.0f, 10);
    const bool folgado = g.level() == 0 && g.FpsCap(60) == 60;
    roda(18.0f, 0.0f, 15);
    const bool medio = g.ScalePct() == 100 && g.FpsCap(60) <= 40 && g.FpsCap(60) >= 30; // só fps: ainda dá conta
    roda(60.0f, 0.0f, 15);
    const bool afogado = g.ScalePct() < 100 && g.FpsCap(60) >= 15;
    roda(3.0f, 0.0f, 90);
    const bool voltou = g.level() == 0;
    VideoLoadGuard c(false);
    uint32_t tc = 1000;
    for (int i = 0; i < 600; ++i, tc += 33) {
        c.OnFrame(80.0f, 0.0f, true, 33.0f);
        c.Evaluate(tc);
    }
    MCHECK(folgado && medio && afogado && voltou, "Tela: PC afogado baixa fps, depois resolução, e volta com folga");
    MCHECK(c.ScalePct() == 100 && c.FpsCap(30) == 15, "Câmera: só o fps baixa, com piso de 15");
    MCHECK(VideoLoadGuard().FpsCap(15) == 15 && VideoLoadGuard().FpsCap(120) == 120, "Tela: sem sobrecarga o fps escolhido não muda");
}

void TestVideoLoadGuardIdle() {
    VideoLoadGuard g;
    uint32_t t = 1000;
    for (int i = 0; i < 60; ++i, t += 33) {
        g.OnFrame(3.0f, 60.0f, false, 33.0f); // jogo em prioridade Alta: a thread acorda 60 ms atrasada
        g.Evaluate(t);
    }
    const bool afogado = g.CpuStarved();
    StarvationBoost boost;
    boost.Update(afogado);
    // Todo mundo parou de assistir: uma volta por segundo, sem quadro, como no laço da captura
    int subidas = 0;
    for (int i = 0; i < 20; ++i, t += 1000) {
        g.Evaluate(t);
        if (g.CpuStarved() && !boost.Active()) {
            boost.Update(true);
            ++subidas;
        }
        boost.Release();
        g.Pause();
    }
    MCHECK(afogado && subidas <= 1 && !g.CpuStarved() && !boost.Active(),
           "Tela: sem ninguém assistindo a captura não volta para a prioridade alta");
}

void TestCaptureLag() {
    CaptureLag l;
    float escuro = 0.0f, preso = 0.0f;
    int64_t ts = 1000000;
    for (int i = 0; i < 300; ++i) {
        ts += (i < 150) ? 33333 : 66666; // ficou escuro: a webcam dobra o tempo de exposição
        escuro = std::fmax(escuro, l.OnFrame(ts, ts + 5000 + (i % 3) * 500));
    }
    for (int i = 0; i < 30; ++i) {
        ts += 33333;
        preso = std::fmax(preso, l.OnFrame(ts, ts + 120000)); // a thread só ganhou a CPU 120 ms depois
    }
    CaptureLag z;
    float sem_hora = 0.0f;
    for (int i = 0; i < 100; ++i) sem_hora = std::fmax(sem_hora, z.OnFrame(0, 1000000 + i * 33333));
    MCHECK(escuro < 3.0f && preso > 70.0f && sem_hora == 0.0f, "Câmera: webcam lenta no escuro não é confundida com PC afogado");

    // Medido numa webcam de verdade com o PC folgado: quadro a cada 32 ms, hora carimbada em passos de 16 ms.
    // Depois, a mesma webcam com o jogo segurando a thread.
    CaptureLag w;
    VideoLoadGuard g(false);
    bool folgado = true, afogado = false;
    ts = 1000000;
    uint32_t agora_ms = 1000;
    for (int i = 0; i < 900; ++i) {
        ts += 32000;
        agora_ms += 32;
        const int64_t carimbo = (i % 11 < 2) ? 0 : 15600;
        const int64_t jogo = i >= 600 ? 60000 : 0;
        g.OnFrame(0.6f, w.OnFrame(ts, ts + 18000 + carimbo + jogo), false, 33.3f);
        g.Evaluate(agora_ms);
        if (i < 600) folgado = folgado && g.level() == 0 && !g.CpuStarved();
        else afogado = afogado || (g.level() > 0 && g.CpuStarved());
    }
    MCHECK(folgado, "Câmera: webcam que carimba a hora em passos não derruba o fps num PC folgado");
    MCHECK(afogado, "Câmera: jogo segurando a CPU ainda é percebido na mesma webcam");
}

void TestKeyframePacer() {
    KeyframePacer k;
    int pedidos = 0;
    k.OnOverflow(1000);
    for (uint32_t t = 1000; t < 4000; t += 33) pedidos += k.ShouldRequest(t) ? 1 : 0;
    const bool repete = pedidos >= 4 && pedidos <= 6; // na hora e a cada ~600 ms: pedido perdido não congela
    k.OnOverflow(4000);
    pedidos = 0;
    for (uint32_t t = 4000; t < 5200; t += 33) pedidos += k.ShouldRequest(t) ? 1 : 0;
    const bool segura = pedidos == 0 && k.ShouldRequest(5210); // transbordou de novo: espera 1,2 s
    k.OnOverflow(6000);
    k.OnOverflow(7000);
    k.OnOverflow(8000);
    const bool teto = !k.ShouldRequest(8000 + 4700) && k.ShouldRequest(8000 + 4810);
    k.OnOverflow(40000);
    MCHECK(repete && segura && teto && k.ShouldRequest(40001),
           "Quadro-chave: pedido perdido é repetido e PC lento não vira tempestade de pedidos");
}

void TestSoundResample() {
    const auto tom = [](uint32_t rate, double hz) {
        std::vector<float> v(rate / 2);
        for (size_t i = 0; i < v.size(); ++i) v[i] = 0.5f * static_cast<float>(std::sin(6.283185307179586 * hz * static_cast<double>(i) / rate));
        return v;
    };
    const auto rms = [](const std::vector<float>& v) {
        double e = 0.0;
        for (size_t i = 1000; i + 1000 < v.size(); ++i) e += static_cast<double>(v[i]) * v[i];
        return v.size() > 2000 ? std::sqrt(e / static_cast<double>(v.size() - 2000)) : -1.0;
    };
    const auto conv = [&](uint32_t rate, double hz) {
        const std::vector<float> in = tom(rate, hz);
        return ResampleTo48k(in.data(), in.size(), rate, 240000);
    };
    const double agudo = rms(conv(96000, 33000.0)); // acima do que 48 kHz representa: tem que sumir
    const double normal = rms(conv(96000, 1000.0));
    const double cd = rms(conv(44100, 15000.0));
    const size_t dur = conv(44100, 1000.0).size();
    std::printf("  importação de som: 33 kHz sobra %.5f, 1 kHz %.3f, 15 kHz de CD %.3f (certo 0.354)\n", agudo, normal, cd);
    MCHECK(agudo >= 0.0 && agudo < 0.001, "Soundboard: arquivo de 96 kHz não vira chiado");
    MCHECK(std::fabs(normal - 0.3535) < 0.004 && std::fabs(cd - 0.3535) < 0.004 && dur >= 23990 && dur <= 24000,
           "Soundboard: volume, agudos de CD e duração continuam iguais");
}

// Caminho de verdade da tela (conversão na GPU + encoder da máquina): folgado não pode baixar de degrau, e a troca
// de resolução no meio da transmissão tem que continuar abrindo em quem assiste
void TestShareGuardReal() {
    ID3D11Device* dev = nullptr;
    ID3D11DeviceContext* ctx = nullptr;
    if (FAILED(D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr,
                                 D3D11_CREATE_DEVICE_BGRA_SUPPORT | D3D11_CREATE_DEVICE_VIDEO_SUPPORT, nullptr, 0,
                                 D3D11_SDK_VERSION, &dev, nullptr, &ctx))) {
        std::printf("  [PULADO] sem GPU para testar a tela\n");
        return;
    }
    ID3D10Multithread* mt = nullptr;
    if (SUCCEEDED(dev->QueryInterface(__uuidof(ID3D10Multithread), reinterpret_cast<void**>(&mt))) && mt) {
        mt->SetMultithreadProtected(TRUE);
        mt->Release();
    }
    const uint32_t W = 1920, H = 1080;
    std::vector<uint32_t> px(static_cast<size_t>(W) * H, 0xFF22CC44u);
    D3D11_TEXTURE2D_DESC td{};
    td.Width = W; td.Height = H; td.MipLevels = 1; td.ArraySize = 1;
    td.Format = DXGI_FORMAT_B8G8R8A8_UNORM; td.SampleDesc.Count = 1;
    td.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_RENDER_TARGET;
    D3D11_SUBRESOURCE_DATA sd{px.data(), W * 4, 0};
    ID3D11Texture2D* src = nullptr;
    dev->CreateTexture2D(&td, &sd, &src);
    int maior = 0;
    int abertos = 0;
    float pior = 0.0f;
    GpuVideoProcessor vp;
    MfVideoEncoder enc;
    const uint32_t tam[2][2] = {{1920, 1080}, {1440, 810}};
    for (const auto& t : tam) {
        enc.Shutdown();
        if (!src || !vp.Init(dev, ctx, W, H, t[0], t[1]) || !enc.Init(VideoCodec::H264, t[0], t[1], 60, 6000, dev)) break;
        VideoLoadGuard g;
        std::vector<EncodedVideoFrame> out;
        std::vector<uint8_t> nv12;
        std::vector<DecodedNv12Frame> got;
        MfVideoDecoder dec;
        dec.Init(VideoCodec::H264, t[0], t[1]);
        auto tick = std::chrono::steady_clock::now();
        for (int i = 0; i < 180; ++i) {
            std::this_thread::sleep_until(tick);
            tick += std::chrono::microseconds(16666);
            const auto t0 = std::chrono::steady_clock::now();
            ID3D11Texture2D* tex = vp.ProcessBgraToNv12(src);
            out.clear();
            bool ok = false;
            const uint64_t pts = static_cast<uint64_t>(i) * 166666ULL;
            if (enc.UsesD3D11Input()) {
                ok = enc.EncodeD3D11Texture(tex, pts, 166666ULL, i == 0, out);
            } else {
                uint32_t st = 0;
                if (vp.ReadbackNv12ToCpu(tex, nv12, st)) ok = enc.EncodeCpuNv12(nv12.data(), st, pts, 166666ULL, i == 0, out);
            }
            const float ms = std::chrono::duration<float, std::milli>(std::chrono::steady_clock::now() - t0).count();
            if (i > 10) pior = std::fmax(pior, ms);
            g.OnFrame(ms, 0.0f, !ok, 16.67f);
            g.Evaluate(GetTickCount());
            maior = std::max(maior, g.level());
            for (const auto& f : out) dec.Decode(f.data.data(), f.data.size(), pts, got);
        }
        if (!got.empty() && got.back().width == t[0] && got.back().height == t[1]) ++abertos;
    }
    enc.Shutdown();
    vp.Shutdown();
    if (src) src->Release();
    ctx->Release();
    dev->Release();
    std::printf("  tela 1080p60 de verdade: pior quadro %.1f ms, degrau máximo %d, tamanhos abertos %d de 2\n", pior, maior, abertos);
    MCHECK(maior == 0, "Tela: PC folgado não perde fps nem resolução por causa da proteção");
    MCHECK(abertos == 2, "Tela: quem assiste abre a imagem depois da troca de resolução");
}

void TestKeyframeRequestMerger() {
    KeyframeRequestMerger m;
    int kfs = 0;
    // 3 pessoas pedindo a cada 1 s, cada pedido por UDP e, 15 ms depois, por TCP
    for (uint32_t s = 0; s < 4; ++s) {
        for (uint32_t p = 0; p < 3; ++p) {
            kfs += m.OnRequest(5000 + s * 1000 + p * 30) ? 1 : 0;
            kfs += m.OnRequest(5000 + s * 1000 + p * 30 + 15) ? 1 : 0;
        }
    }
    MCHECK(kfs == 4, "Quadro-chave: pedido repetido por UDP e TCP vale um só, e várias pessoas juntas também");
}

// Fala de mentira: 120 ms de "fff" fraco subindo e depois vogal (pulso glotal a 130 Hz por três formantes)
std::vector<float> FalaSintetica(size_t silencio, size_t vogal, float nivel, double tom = 130.0) {
    std::vector<float> v(silencio, 0.0f);
    uint32_t r = 12345;
    const auto ruido = [&] { r = r * 1664525u + 1013904223u; return static_cast<float>(static_cast<int32_t>(r)) / 2147483648.0f; };
    for (size_t i = 0; i < 5760; ++i) v.push_back(ruido() * nivel * 0.08f * static_cast<float>(i) / 5760.0f);
    const double f[3] = {700.0, 1220.0, 2600.0}, bw[3] = {90.0, 110.0, 160.0};
    double z1[3]{}, z2[3]{}, fase = 0.0;
    for (size_t i = 0; i < vogal; ++i) {
        fase = std::fmod(fase + tom * (1.0 + 0.15 * std::sin(static_cast<double>(i) / 3000.0)) / 48000.0, 1.0); // com entonação
        const double pulso = fase < 0.08 ? 1.0 : -0.08;
        double y = 0.0;
        for (int k = 0; k < 3; ++k) {
            const double raio = std::exp(-3.14159265 * bw[k] / 48000.0);
            const double o = pulso * (1.0 - raio) + 2.0 * raio * std::cos(6.2831853 * f[k] / 48000.0) * z1[k] - raio * raio * z2[k];
            z2[k] = z1[k];
            z1[k] = o;
            y += o;
        }
        const double entra = std::min(1.0, static_cast<double>(i) / 960.0);
        v.push_back(static_cast<float>(y * entra) * nivel * 0.35f + ruido() * nivel * 0.002f);
    }
    v.resize((v.size() + kAudioFrameSamples - 1) / kAudioFrameSamples * kAudioFrameSamples, 0.0f);
    return v;
}

void TestPhraseOnset() {
    const size_t silencio = 48000;
    const auto roda = [&](VoiceDspConfig cfg, int onset, bool mudo_antes, bool ptt_tarde) {
        std::vector<float> in = FalaSintetica(silencio, 24000, 1.0f);
        VoiceDsp d;
        size_t primeiro = in.size(); // primeira amostra de entrada que foi transmitida
        float maior_salto = 0.0f;
        std::vector<float> saida;
        for (size_t i = 0; i + kAudioFrameSamples <= in.size(); i += kAudioFrameSamples) {
            float db = 0.0f;
            bool ativo = false;
            d.AllowOnset(onset);
            const bool tecla = ptt_tarde && i >= silencio + 7680;
            if (mudo_antes && i == silencio + 1920) d.ResumeAfterMute();
            d.ProcessFrame(&in[i], kAudioFrameSamples, cfg, tecla, db, ativo);
            saida.insert(saida.end(), d.OnsetFrames().begin(), d.OnsetFrames().end());
            if (!ativo) continue;
            if (primeiro == in.size()) primeiro = i - d.OnsetFrames().size();
            saida.insert(saida.end(), &in[i], &in[i] + kAudioFrameSamples);
        }
        if (!saida.empty()) maior_salto = std::fabs(saida[0]);
        return std::pair<double, float>((static_cast<double>(primeiro) - static_cast<double>(silencio)) / 48.0, maior_salto);
    };
    VoiceDspConfig cfg;
    const auto antes = roda(cfg, 0, false, false);
    const auto depois = roda(cfg, VoiceDsp::kMaxOnsetFrames, false, false);
    VoiceDspConfig sem = cfg;
    sem.noise_suppression_enabled = false;
    const auto antes_sem = roda(sem, 0, false, false);
    const auto depois_sem = roda(sem, VoiceDsp::kMaxOnsetFrames, false, false);
    std::printf("  começo da frase perdido: %.0f ms -> %.0f ms (sem supressão: %.0f -> %.0f)\n", antes.first, depois.first,
                antes_sem.first, depois_sem.first);
    MCHECK(antes.first >= 40.0 && antes_sem.first >= 20.0 && depois.first <= 1.0 && depois_sem.first <= 1.0 && depois.second < 0.01f,
           "Voz: o começo fraco da frase é transmitido, entrando suave");
    const auto mudo = roda(cfg, VoiceDsp::kMaxOnsetFrames, true, false);
    VoiceDspConfig ptt = cfg;
    ptt.use_push_to_talk = true;
    const auto tecla = roda(ptt, VoiceDsp::kMaxOnsetFrames, false, true);
    std::printf("  saindo do mudo aos 40 ms: %.0f ms; tecla aos 160 ms: %.0f ms\n", mudo.first, tecla.first);
    MCHECK(mudo.first >= 40.0 && tecla.first >= 160.0, "Voz: o que foi dito no mudo ou antes do push-to-talk nunca sai");
}

void TestAgcRamp() {
    // Seno que muda de nível: o AGC corrige a cada 20 ms e a emenda entre quadros não pode ter quina
    VoiceDsp d;
    VoiceDspConfig cfg;
    cfg.noise_suppression_enabled = false;
    cfg.voice_clarity_eq_enabled = false;
    cfg.high_pass_enabled = false;
    std::vector<float> v;
    const double niveis[4] = {0.5, 0.05, 0.3, 0.03};
    for (const double n : niveis) {
        for (int i = 0; i < 48000; ++i) v.push_back(static_cast<float>(n * std::sin(6.283185307179586 * 200.0 * i / 48000.0)));
    }
    for (size_t i = 0; i < v.size(); i += kAudioFrameSamples) {
        float db = 0.0f;
        bool ativo = false;
        d.ProcessFrame(&v[i], kAudioFrameSamples, cfg, false, db, ativo);
    }
    const auto quina = [&](size_t j) { return std::fabs(v[j + 1] - 2.0f * v[j] + v[j - 1]); };
    float pior = 0.0f;
    for (size_t i = kAudioFrameSamples * 4; i < v.size(); i += kAudioFrameSamples) {
        float dentro = 0.0f;
        for (size_t j = i + 10; j < i + 250; ++j) dentro = std::fmax(dentro, quina(j));
        pior = std::fmax(pior, std::fmax(quina(i), quina(i - 1)) - dentro);
    }
    MCHECK(pior < 0.0001f, "AGC: o ganho muda em rampa, sem degrau entre um quadro e outro");
}

void TestSteadyHum() {
    // Zumbido de rede (120 + 240 Hz) com um chiadinho: a rede neural acha que é vogal. Depois, frases por cima dele.
    const auto roda = [](bool com_fala, int& abertos_fim, int& abertos_fala, int& total_fala) {
        VoiceDsp d;
        VoiceDspConfig cfg;
        std::vector<float> v(48000 * 12, 0.0f);
        uint32_t r = 99;
        for (size_t i = 0; i < v.size(); ++i) {
            r = r * 1664525u + 1013904223u;
            const double t = static_cast<double>(i) / 48000.0;
            v[i] = static_cast<float>(0.020 * std::sin(6.2831853 * 120.0 * t) + 0.010 * std::sin(6.2831853 * 240.0 * t)) +
                   0.001f * static_cast<float>(static_cast<int32_t>(r)) / 2147483648.0f;
        }
        if (com_fala) {
            const std::vector<float> fala = FalaSintetica(0, 24000, 1.0f);
            for (size_t ini = 48000 * 7; ini + fala.size() < v.size(); ini += 48000) {
                for (size_t i = 0; i < fala.size(); ++i) v[ini + i] += fala[i];
            }
        }
        abertos_fim = abertos_fala = total_fala = 0;
        for (size_t i = 0; i < v.size(); i += kAudioFrameSamples) {
            float db = 0.0f;
            bool ativo = false;
            d.ProcessFrame(&v[i], kAudioFrameSamples, cfg, false, db, ativo);
            if (i >= 48000 * 6) abertos_fim += ativo ? 1 : 0;
            // miolo da vogal: de 200 a 560 ms depois do começo de cada frase
            const size_t na_frase = i % 48000;
            if (i >= 48000 * 7 && i < 48000 * 11 && na_frase >= 9600 && na_frase < 26880) {
                ++total_fala;
                abertos_fala += ativo ? 1 : 0;
            }
        }
    };
    int fim = 0, fala = 0, total = 0;
    roda(false, fim, fala, total);
    int fim2 = 0, fala2 = 0, total2 = 0;
    roda(true, fim2, fala2, total2);
    std::printf("  zumbido constante: %d de 300 quadros abertos; fala por cima: %d de %d\n", fim, fala2, total2);
    MCHECK(fim == 0 && total2 > 0 && fala2 == total2, "Voz: zumbido constante não segura o microfone aberto, fala por cima passa");
}

void TestQuietFrames() {
    // Frases com pausas: passa pelo DSP e compara o gasto e o som com e sem a economia nas pausas
    std::vector<float> v;
    for (int f = 0; f < 6; ++f) {
        const std::vector<float> fala = FalaSintetica(9600, 24000, 1.0f);
        v.insert(v.end(), fala.begin(), fala.end());
    }
    VoiceDsp d;
    VoiceDspConfig cfg;
    std::vector<char> vai;
    for (size_t i = 0; i < v.size(); i += kAudioFrameSamples) {
        float db = 0.0f;
        bool ativo = false;
        d.ProcessFrame(&v[i], kAudioFrameSamples, cfg, false, db, ativo);
        vai.push_back(ativo ? 1 : 0);
    }
    const auto roda = [&](bool economiza, std::vector<float>& saida) {
        OpusCodec enc, dec;
        enc.InitEncoder(1, 96000, false);
        dec.InitDecoder(1);
        QuietFrameSaver q;
        size_t bytes = 0;
        std::vector<uint8_t> pac(1500);
        std::vector<float> pcm(kAudioFrameSamples);
        for (size_t k = 0; k < vai.size(); ++k) {
            if (!vai[k]) continue;
            const float* quadro = &v[k * kAudioFrameSamples];
            const int bps = q.Bitrate(quadro, kAudioFrameSamples, 96000);
            enc.SetBitrate(economiza ? bps : 96000);
            const int n = enc.Encode(quadro, kAudioFrameSamples, pac.data(), 1500);
            bytes += static_cast<size_t>(std::max(n, 0));
            dec.Decode(pac.data(), n, pcm.data(), kAudioFrameSamples, false);
            saida.insert(saida.end(), pcm.begin(), pcm.end());
        }
        return bytes;
    };
    std::vector<float> cheio, leve;
    const size_t antes = roda(false, cheio), depois = roda(true, leve);
    double dif = 0.0, sinal = 0.0;
    for (size_t i = 0; i < cheio.size(); ++i) {
        dif += (cheio[i] - leve[i]) * static_cast<double>(cheio[i] - leve[i]);
        sinal += cheio[i] * static_cast<double>(cheio[i]);
    }
    const double snr = 10.0 * std::log10(sinal / (dif + 1e-12));
    std::printf("  voz com pausas: %zu -> %zu bytes (%.0f%% menos), diferença %.0f dB abaixo da voz\n", antes, depois,
                100.0 - 100.0 * static_cast<double>(depois) / static_cast<double>(antes), snr);
    MCHECK(depois < antes * 93 / 100 && snr > 25.0, "Voz: as pausas gastam o mínimo de banda, sem mudar a fala");
}

void TestEchoCanceller() {
    // Sala de mentira: o que sai da caixa volta 45 ms depois com 60 ms de reverberação, a -8 dB, e a caixa distorce
    const size_t total = 48000 * 20;
    std::vector<float> longe;
    while (longe.size() < total) {
        const std::vector<float> f = FalaSintetica(4800, 19200, 0.8f, 100.0 + static_cast<double>(longe.size() / 4800 * 37 % 90));
        longe.insert(longe.end(), f.begin(), f.end());
    }
    longe.resize(total);
    uint32_t r = 7;
    const auto ruido = [&] { r = r * 1664525u + 1013904223u; return static_cast<float>(static_cast<int32_t>(r)) / 2147483648.0f; };
    std::vector<float> sala(2880);
    double energia = 0.0;
    for (size_t i = 0; i < sala.size(); ++i) {
        sala[i] = ruido() * std::exp(-static_cast<float>(i) / 600.0f);
        energia += sala[i] * static_cast<double>(sala[i]);
    }
    for (float& x : sala) x *= static_cast<float>(0.4 / std::sqrt(energia));
    std::vector<float> eco(total, 0.0f), perto(total, 0.0f);
    for (size_t i = 0; i < total; ++i) {
        const float x = std::tanh(2.0f * longe[i]) * 0.5f * (i > total * 3 / 4 ? 0.4f : 1.0f); // no fim abaixam a caixa
        if (std::fabs(x) < 1e-5f) continue;
        for (size_t j = 0; j < sala.size() && i + 2160 + j < total; ++j) eco[i + 2160 + j] += x * sala[j];
    }
    const std::vector<float> fala = FalaSintetica(0, 24000, 1.0f, 215.0);
    for (size_t ini = 48000 * 10; ini + fala.size() < 48000 * 14; ini += 72000) {
        for (size_t i = 0; i < fala.size(); ++i) perto[ini + i] += fala[i];
    }
    auto aec = std::make_unique<EchoCanceller>();
    std::vector<float> saida(total);
    for (size_t i = 0; i < total; ++i) saida[i] = eco[i] + perto[i] + 0.0005f * ruido();
    const std::vector<float> mic = saida;
    for (size_t i = 0; i < total; i += kAudioFrameSamples) aec->Process(&saida[i], &longe[i], true);
    const auto tira = [&](int de, int ate) {
        double a = 1e-12, b = 1e-12;
        for (size_t i = 48000u * static_cast<size_t>(de); i < 48000u * static_cast<size_t>(ate); ++i) {
            a += eco[i] * static_cast<double>(eco[i]);
            b += (saida[i] - perto[i]) * static_cast<double>(saida[i] - perto[i]);
        }
        return 10.0 * std::log10(a / b);
    };
    double voz = 0.0, corr = 0.0;
    for (size_t i = 48000 * 10; i < 48000 * 14; ++i) {
        voz += perto[i] * static_cast<double>(perto[i]);
        corr += perto[i] * static_cast<double>(saida[i]);
    }
    std::printf("  eco tirado: %.0f dB (4 a 10 s), %.0f dB com fala por cima, %.0f dB depois de mexer no volume; voz mantida %.0f%%\n",
                tira(4, 10), tira(10, 14), tira(18, 20), 100.0 * corr / voz);
    MCHECK(tira(4, 10) > 20.0 && tira(18, 20) > 15.0, "Eco: a voz dos outros some do microfone com caixa de som");
    MCHECK(tira(10, 14) > 6.0 && corr / voz > 0.85, "Eco: falar por cima não corta a voz de quem está deste lado");

    // Sem nada na saída o microfone passa intacto, e a referência parada não devolve som velho
    auto quieto = std::make_unique<EchoCanceller>();
    const std::vector<float> zero(kAudioFrameSamples, 0.0f);
    std::vector<float> igual = fala;
    for (size_t i = 0; i < igual.size(); i += kAudioFrameSamples) quieto->Process(&igual[i], zero.data(), true);
    EchoReference ref;
    std::vector<float> st(kAudioFrameSamples * 2, 0.25f), lido(kAudioFrameSamples);
    for (int k = 0; k < 4; ++k) ref.Write(st.data(), kAudioFrameSamples);
    const bool inteiro = ref.Read(lido.data(), kAudioFrameSamples) && lido[0] == 0.25f;
    bool parado = false;
    for (int k = 0; k < 12; ++k) parado = ref.Read(lido.data(), kAudioFrameSamples);
    ref.Write(nullptr, kAudioFrameSamples);
    MCHECK(igual == fala && inteiro && !parado && lido[0] == 0.0f, "Eco: sem som na saída o microfone passa intacto");
}

void TestCaptureConverter() {
    const auto formato = [](int taxa, int canais, DWORD mascara) {
        WAVEFORMATEXTENSIBLE f{};
        f.Format.wFormatTag = WAVE_FORMAT_EXTENSIBLE;
        f.Format.nChannels = static_cast<WORD>(canais);
        f.Format.nSamplesPerSec = static_cast<DWORD>(taxa);
        f.Format.wBitsPerSample = 32;
        f.Format.nBlockAlign = static_cast<WORD>(canais * 4);
        f.Format.nAvgBytesPerSec = static_cast<DWORD>(taxa * canais * 4);
        f.Format.cbSize = 22;
        f.dwChannelMask = mascara;
        f.SubFormat.Data1 = WAVE_FORMAT_IEEE_FLOAT;
        return f;
    };
    const auto nivel = [](const std::vector<float>& v, size_t de, size_t passo) { // RMS * raiz(2) = amplitude do seno
        double e = 0.0;
        size_t n = 0;
        for (size_t i = v.size() / 4 / passo * passo + de; i < v.size() * 3 / 4; i += passo, ++n) e += v[i] * static_cast<double>(v[i]);
        return std::sqrt(2.0 * e / static_cast<double>(std::max<size_t>(1, n)));
    };
    const auto tom = [&](int taxa, double hz) {
        const WAVEFORMATEXTENSIBLE f = formato(taxa, 1, 0x4);
        CaptureConverter c;
        std::vector<float> in(static_cast<size_t>(taxa)), out;
        for (size_t i = 0; i < in.size(); ++i) in[i] = static_cast<float>(0.5 * std::sin(6.283185307179586 * hz * static_cast<double>(i) / taxa));
        const size_t pacote = static_cast<size_t>(taxa / 100);
        for (size_t i = 0; i + pacote <= in.size(); i += pacote) {
            c.Convert(reinterpret_cast<const uint8_t*>(&in[i]), static_cast<uint32_t>(pacote), &f.Format, 1, out);
        }
        return nivel(out, 0, 1) / 0.5;
    };
    bool passa = true, filtra = true;
    for (const int taxa : {44100, 88200, 96000, 192000}) {
        for (const double hz : {300.0, 6000.0, 16000.0}) passa = passa && std::fabs(tom(taxa, hz) - 1.0) < 0.02;
    }
    for (const int taxa : {88200, 96000, 192000}) filtra = filtra && tom(taxa, 30000.0) < 0.001;
    MCHECK(passa && filtra, "Microfone e tela a 44,1/96/192 kHz: agudos inteiros e nenhum apito do que passa de 24 kHz");

    // 5.1 com a voz só no canal do centro e os passos só atrás à esquerda
    const WAVEFORMATEXTENSIBLE f51 = formato(48000, 6, 0x3F);
    std::vector<float> in(48000 * 6, 0.0f), out;
    for (size_t i = 0; i < 48000; ++i) {
        in[i * 6 + 2] = 0.4f * static_cast<float>(std::sin(static_cast<double>(i) * 0.10));
        in[i * 6 + 4] = 0.4f * static_cast<float>(std::sin(static_cast<double>(i) * 0.03));
    }
    CaptureConverter c51;
    c51.Convert(reinterpret_cast<const uint8_t*>(in.data()), 48000, &f51.Format, 2, out);
    const double esq = nivel(out, 0, 2), dir = nivel(out, 1, 2);
    MCHECK(std::fabs(dir - 0.283) < 0.01 && std::fabs(esq - 0.4) < 0.01, "Transmissão de tela com saída 5.1: centro e fundo entram no som");

    // Pacotes marcados como silêncio a 44,1 kHz contam o tempo certo e a volta do som não estala
    const WAVEFORMATEXTENSIBLE f44 = formato(44100, 1, 0x4);
    CaptureConverter c44;
    std::vector<float> seno(441), tudo;
    for (int k = 0; k < 300; ++k) {
        for (size_t i = 0; i < 441; ++i) seno[i] = 0.5f * static_cast<float>(std::sin(6.283185307179586 * 100.0 * static_cast<double>(i) / 44100.0));
        const bool mudo = (k / 10) % 2 == 1;
        c44.Convert(mudo ? nullptr : reinterpret_cast<const uint8_t*>(seno.data()), 441, &f44.Format, 1, tudo);
    }
    float salto = 0.0f;
    for (size_t i = 1; i < tudo.size(); ++i) salto = std::fmax(salto, std::fabs(tudo[i] - tudo[i - 1]));
    MCHECK(tudo.size() > 143900 && tudo.size() <= 144000 && salto < 0.02f, "Silêncio marcado pelo aparelho não atrasa nem estala a 44,1 kHz");
}

void TestOneSidedMic() {
    WAVEFORMATEX f{};
    f.wFormatTag = WAVE_FORMAT_IEEE_FLOAT;
    f.nChannels = 2;
    f.nSamplesPerSec = 48000;
    f.wBitsPerSample = 32;
    f.nBlockAlign = 8;
    f.nAvgBytesPerSec = 48000 * 8;
    const auto roda = [&](bool direito_vivo, int segunda_frase) { // amplitude do miolo e do começo da segunda frase
        CaptureConverter c;
        std::vector<float> in(960), out;
        for (int k = 0; k < 400; ++k) {
            const bool fala = (k % 200) < 100;
            for (size_t i = 0; i < 480; ++i) {
                const float s = static_cast<float>(std::sin(static_cast<double>(i) * 6.283185307179586 / 48.0));
                in[i * 2] = fala ? 0.3f * s : 0.0005f * s;
                in[i * 2 + 1] = direito_vivo ? in[i * 2] : 0.0004f * s;
            }
            c.Convert(reinterpret_cast<const uint8_t*>(in.data()), 480, &f, 1, out);
        }
        float pico = 0.0f;
        const size_t de = static_cast<size_t>(segunda_frase) * 480;
        for (size_t i = de; i < de + 480; ++i) pico = std::fmax(pico, std::fabs(out[i]));
        return pico;
    };
    MCHECK(roda(false, 50) > 0.29f && roda(false, 200) > 0.29f && std::fabs(roda(true, 50) - 0.3f) < 0.01f,
           "Microfone em interface com um canal mudo não perde 6 dB, nem no começo da frase");
}

void TestBusyDevice() {
    BusyDevicePolicy p;
    const std::string fone = "fone";
    uint32_t t = 1000;
    for (int i = 0; i < BusyDevicePolicy::kTries; ++i, t += 400) {
        MCHECK(!p.Avoid(fone), "Aparelho preso: insiste um pouco no escolhido antes de trocar");
        p.OnOpenFailed(fone, false, t);
    }
    MCHECK(p.Avoid(fone) && !p.Avoid("outro") && !p.Avoid(""), "Aparelho preso por outro programa: cai no padrão do Windows");
    p.OnOpened(fone, true);
    MCHECK(p.Avoid(fone) && !p.ProbeDue(t + 1000) && p.ProbeDue(t + 9000) && !p.ProbeDue(t + 9001), "Aparelho preso: confere de tempos em tempos se soltou");
    p.OnOpenFailed(fone, true, t);
    MCHECK(!p.Avoid(fone), "Nem o padrão abriu: volta a tentar o escolhido");
    for (int i = 0; i < BusyDevicePolicy::kTries; ++i) p.OnOpenFailed(fone, false, t);
    p.OnOpened(fone, false);
    MCHECK(!p.Avoid(fone), "O escolhido abriu: esquece as falhas");

    DeviceProbe probe;
    std::atomic<int> chamadas{0};
    for (int i = 0; i < 50 && !probe.TakeFree(); ++i) {
        probe.Start([&chamadas] { return ++chamadas >= 3; });
        std::this_thread::sleep_for(std::chrono::milliseconds(2));
    }
    MCHECK(chamadas.load() >= 3, "A conferência do aparelho roda em outra thread e avisa quando ele solta");
}

void TestReopenKeepsLevel() {
    // Microfone baixo: depois de reabrir o mesmo aparelho a voz tem que voltar no volume em que estava
    const auto volume_da_frase = [](VoiceDsp& d) {
        std::vector<float> v = FalaSintetica(0, 24000, 0.25f);
        double e = 0.0;
        for (size_t i = 0; i < v.size(); i += kAudioFrameSamples) {
            float db = 0.0f;
            bool ativo = false;
            d.ProcessFrame(&v[i], kAudioFrameSamples, VoiceDspConfig{}, false, db, ativo);
        }
        for (size_t i = v.size() / 2; i < v.size(); ++i) e += v[i] * static_cast<double>(v[i]);
        return 10.0 * std::log10(e / static_cast<double>(v.size() / 2) + 1e-12);
    };
    VoiceDsp d;
    for (int i = 0; i < 12; ++i) volume_da_frase(d);
    const double firme = volume_da_frase(d);
    d.ResumeAfterMute();
    const double reaberto = volume_da_frase(d);
    d.Reset();
    const double do_zero = volume_da_frase(d);
    std::printf("  primeira frase depois de reabrir o microfone: %.1f dB (antes %.1f, zerando tudo %.1f)\n", reaberto, firme, do_zero);
    MCHECK(std::fabs(reaberto - firme) < 1.5 && do_zero < firme - 3.0, "Reabrir o mesmo microfone mantém o volume automático");
}

void TestDecoderOpensWithBusyCore() {
    // Só a primeira abertura de cada processo passa pelo passo lento: precisa de um processo novo
    wchar_t exe[MAX_PATH]{};
    GetModuleFileNameW(nullptr, exe, MAX_PATH);
    std::wstring cmd = L"\"" + std::wstring(exe) + L"\" --decoder-frio";
    STARTUPINFOW si{};
    si.cb = sizeof(si);
    PROCESS_INFORMATION pi{};
    if (!CreateProcessW(nullptr, cmd.data(), nullptr, nullptr, FALSE, CREATE_NO_WINDOW, nullptr, nullptr, &si, &pi)) {
        MCHECK(false, "Vídeo: processo do teste do decoder");
        return;
    }
    WaitForSingleObject(pi.hProcess, 30000);
    DWORD ms = 99999;
    GetExitCodeProcess(pi.hProcess, &ms);
    CloseHandle(pi.hThread);
    CloseHandle(pi.hProcess);
    std::printf("  abrir o primeiro decoder com um núcleo tomado: %lu ms\n", static_cast<unsigned long>(ms));
    MCHECK(ms < 1500, "Vídeo: a primeira transmissão abre na hora mesmo com um jogo ocupando um núcleo");
}

void TestCameraGridBitrate() {
    const uint32_t cheio = CameraBitrateKbps(1280, 720, 30);
    MCHECK(CameraKbpsForGrid(cheio, 1, false) == cheio && CameraKbpsForGrid(cheio, 2, false) == cheio, "Câmera: com uma ou duas pessoas vai no bitrate cheio");
    MCHECK(CameraKbpsForGrid(cheio, 3, false) < cheio && CameraKbpsForGrid(cheio, 5, false) <= cheio * 6 / 10 &&
           CameraKbpsForGrid(cheio, 1, true) <= cheio * 6 / 10 && CameraKbpsForGrid(350, 6, true) == 350,
           "Câmera: na grade cheia ou com tela transmitida gasta 40% menos, sem passar do piso");
}

void TestOnsetBurstLatency() {
    // Frase que começa com 4 quadros guardados + o atual de uma vez; pausa curta entre palavras a cada 500 ms
    const auto roda = [](bool tudo_alto, uint32_t& descartes) {
        JitterDrainPolicy p;
        const size_t alvo = 2;
        size_t fila = 5;
        uint32_t t = 1000;
        for (int k = 0; k < 100; ++k, t += 20) {
            const bool quieto = !tudo_alto && (k % 25) >= 21;
            const auto a = p.Check(fila, alvo, t, 4000);
            if (a == JitterDrainPolicy::kDropNow || (a == JitterDrainPolicy::kDropIfQuiet && quieto)) {
                p.OnDropped(t);
                --fila;
            }
            --fila; // toca um
            ++fila; // chega um
        }
        descartes = p.dropped_total;
        return fila;
    };
    uint32_t d1 = 0, d2 = 0;
    const size_t com_pausa = roda(false, d1), sem_pausa = roda(true, d2);
    MCHECK(com_pausa == 3 && d1 == 2 && d2 == 0 && sem_pausa == 5, "Fila de voz: o atraso do começo da frase é devolvido nas pausas, sem cortar fala");
}

void TestEncoderSameCall() {
    // Tela parada: o próximo quadro só vem 280 ms depois, então o quadro-chave tem que sair na própria chamada
    MfVideoEncoder enc;
    if (!enc.Init(VideoCodec::H264, 1280, 720, 60, 4000, nullptr, true)) {
        MCHECK(false, "Vídeo: encoder H.264 abre");
        return;
    }
    std::vector<uint8_t> nv12(1280 * 720 * 3 / 2, 110);
    int na_hora = 0;
    for (int i = 0; i < 10; ++i) {
        std::vector<EncodedVideoFrame> out;
        const uint64_t pts = static_cast<uint64_t>(i) * 2800000ull;
        enc.EncodeCpuNv12(nv12.data(), 1280, pts, 166666, true, out);
        for (const auto& f : out) na_hora += (f.keyframe && f.pts_100ns == pts) ? 1 : 0;
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
    }
    std::printf("  %s: %d de 10 quadros-chave na mesma chamada\n", enc.EncoderName().c_str(), na_hora);
    MCHECK(na_hora >= 9, "Vídeo: o quadro-chave sai do encoder na hora, sem esperar o quadro seguinte");
}

void TestCpuUsageWatch() {
    using W = CpuUsageWatch;
    const uint64_t seg = 10000000ull * 8; // um segundo em 8 núcleos
    MCHECK(W::Judge(seg / 2, seg, 8) == W::State::Spare && W::Judge(seg / 10, seg, 8) == W::State::Spare &&
           W::Judge(seg / 50, seg, 8) == W::State::Full && W::Judge(0, seg, 8) == W::State::Full,
           "Vídeo: só passa na frente do jogo quando não sobra CPU nenhuma");
    MCHECK(W::Judge(0, 0, 8) == W::State::Unknown && W::Judge(0, seg / 100, 8) == W::State::Unknown,
           "Vídeo: medida curta demais da CPU não decide nada");
    int abrindo = 0, depois = 0;
    bool cheia = false;
    std::thread([&] {
        VideoThreadPriority p;
        abrindo = GetThreadPriority(GetCurrentThread());
        std::this_thread::sleep_for(std::chrono::milliseconds(200));
        p.Working(1000);
        depois = GetThreadPriority(GetCurrentThread());
        cheia = p.Boosted();
    }).join();
    MCHECK(abrindo == THREAD_PRIORITY_TIME_CRITICAL && (cheia || depois == THREAD_PRIORITY_BELOW_NORMAL),
           "Vídeo: abre na frente da fila e, com CPU sobrando, fica abaixo do jogo");
}

} // namespace

int RunMidiaTests() {
    std::printf("\n=== Mídia: áudio e vídeo sem hardware ===\n");
    g_midia_failures = 0;
    TestSoftClip();
    TestVoiceNoteLoudPeaks();
    TestSoundboardMixSaturation();
    TestDspResumeAfterMute();
    TestEncoderReopenCycles(14);
    TestSoftwareEncoderKeyframes();
    TestSoundCueBurstDoesNotStack();
    TestGainRamp();
    TestSoundboardVoiceStealFades();
    TestRealtimeThreadScope();
    TestRealtimeLock();
    TestRecentVoiceTable();
    TestRenderQueuePolicy();
    TestBacklogRecovery();
    TestJitterCushion();
    TestDenoiseToggleNoClick();
    TestDspGuard();
    TestVideoLoadGuard();
    TestVideoLoadGuardIdle();
    TestCaptureLag();
    TestKeyframePacer();
    TestSoundResample();
    TestShareGuardReal();
    TestKeyframeRequestMerger();
    TestPhraseOnset();
    TestAgcRamp();
    TestSteadyHum();
    TestQuietFrames();
    TestEchoCanceller();
    TestCaptureConverter();
    TestOneSidedMic();
    TestBusyDevice();
    TestReopenKeepsLevel();
    TestDecoderOpensWithBusyCore();
    TestCameraGridBitrate();
    TestOnsetBurstLatency();
    TestEncoderSameCall();
    TestCpuUsageWatch();
    return g_midia_failures;
}

// --encoder-only <ciclos>: abre e fecha o encoder de hardware sem parar (a queda do NVENC ao fechar era intermitente)
int RunEncoderReopenStress(int ciclos) {
    g_midia_failures = 0;
    TestEncoderReopenCycles(ciclos);
    return g_midia_failures;
}

// Processo filho do TestDecoderOpensWithBusyCore: devolve quantos ms o primeiro decoder levou para abrir
int RunDecoderFrio() {
    CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    std::atomic<bool> vivo{true};
    std::thread jogo([&] { // um núcleo tomado por uma thread de prioridade maior, como um jogo em prioridade Alta
        SetThreadAffinityMask(GetCurrentThread(), DWORD_PTR{1} << (std::max(2u, std::thread::hardware_concurrency()) - 1));
        SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_HIGHEST);
        const auto limite = std::chrono::steady_clock::now() + std::chrono::seconds(20);
        volatile double x = 1.0;
        while (vivo.load(std::memory_order_relaxed) && std::chrono::steady_clock::now() < limite) {
            for (int k = 0; k < 2000; ++k) x = x * 1.0000001 + 0.1;
        }
    });
    std::this_thread::sleep_for(std::chrono::milliseconds(50));
    const int antes = GetThreadPriority(GetCurrentThread());
    MfVideoDecoder d;
    const auto t0 = std::chrono::steady_clock::now();
    const bool ok = d.Init(VideoCodec::H264, 640, 360, false);
    const auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - t0).count();
    const bool voltou = GetThreadPriority(GetCurrentThread()) == antes;
    vivo.store(false);
    jogo.join();
    return ok && voltou ? static_cast<int>(ms) : 50000;
}
