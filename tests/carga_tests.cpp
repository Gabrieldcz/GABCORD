// --carga-only: o caminho de voz com o PC sem CPU sobrando. Um processo filho em prioridade Alta (como um jogo
// "em prioridade alta") ocupa todos os núcleos enquanto o motor de áudio de verdade recebe a voz de 3 pessoas por
// UDP local. Mede buracos na saída, quadros inventados/perdidos e atraso. O volume geral fica em 0: não sai som.

#include "audio/audio_dsp.hpp"
#include "common/realtime_thread.hpp"
#include "audio/wasapi_audio.hpp"
#include "common/net_socket.hpp"
#include "common/protocol.hpp"
#include "common/secure_channel.hpp"
#include "video/video_transport.hpp"
#include "video/video_load_guard.hpp"

#include <winsock2.h>
#include <windows.h>
#include <avrt.h>
#include <timeapi.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <memory>
#include <string>
#include <thread>
#include <vector>

using namespace velox;

namespace {

int g_carga_failures = 0;

#define CCHECK(cond, what) do { \
    if (cond) { \
        std::printf("  [PASS] %s\n", what); \
    } else { \
        std::printf("  [FAIL] %s (line %d)\n", what, __LINE__); \
        ++g_carga_failures; \
    } \
} while (0)

// Processo filho que come a CPU; o job mata o filho se o teste cair no meio
class Jogo {
public:
    explicit Jogo(int ms, DWORD prioridade = HIGH_PRIORITY_CLASS) {
        job_ = CreateJobObjectW(nullptr, nullptr);
        JOBOBJECT_EXTENDED_LIMIT_INFORMATION li{};
        li.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE;
        SetInformationJobObject(job_, JobObjectExtendedLimitInformation, &li, sizeof(li));
        wchar_t exe[MAX_PATH]{};
        GetModuleFileNameW(nullptr, exe, MAX_PATH);
        std::wstring cmd = L"\"" + std::wstring(exe) + L"\" --carga-filho " + std::to_wstring(ms);
        STARTUPINFOW si{};
        si.cb = sizeof(si);
        ok_ = CreateProcessW(exe, cmd.data(), nullptr, nullptr, FALSE,
                             prioridade | CREATE_NO_WINDOW | CREATE_SUSPENDED, nullptr, nullptr, &si, &pi_) != 0;
        if (ok_) {
            AssignProcessToJobObject(job_, pi_.hProcess);
            ResumeThread(pi_.hThread);
        }
    }
    ~Jogo() {
        if (ok_) {
            TerminateProcess(pi_.hProcess, 0);
            CloseHandle(pi_.hThread);
            CloseHandle(pi_.hProcess);
        }
        CloseHandle(job_);
    }
    bool Ok() const { return ok_; }

private:
    HANDLE job_ = nullptr;
    PROCESS_INFORMATION pi_{};
    bool ok_ = false;
};

constexpr int kPessoas = 3;

AudioEngine::Health RodaCenario(const char* nome, int ms, bool com_jogo, DWORD prioridade = HIGH_PRIORITY_CLASS) {
    // Voz pronta: 1 s de Opus por pessoa, tocado em círculo
    std::vector<std::vector<uint8_t>> pacotes;
    {
        OpusCodec enc;
        enc.InitEncoder(1, 64000, false);
        std::vector<float> pcm(kAudioFrameSamples);
        std::vector<uint8_t> out(1200);
        for (int f = 0; f < 50; ++f) {
            for (int i = 0; i < kAudioFrameSamples; ++i) {
                const double t = (f * kAudioFrameSamples + i) / 48000.0;
                pcm[static_cast<size_t>(i)] = static_cast<float>(0.2 * std::sin(6.2831853 * 220.0 * t) * (0.6 + 0.4 * std::sin(6.2831853 * 4.0 * t)));
            }
            const int n = enc.Encode(pcm.data(), kAudioFrameSamples, out.data(), static_cast<int>(out.size()));
            pacotes.emplace_back(out.begin(), out.begin() + std::max(1, n));
        }
    }

    AudioEngine eng;
    AudioEngineSettings cfg;
    cfg.master_output_volume = 0.0f;
    cfg.dsp.vad_threshold_db = -70.0f;
    eng.Start(cfg, [](const uint8_t*, size_t, uint32_t, bool) {});
    eng.SetCallActive(true);

    SOCKET rx = socket(AF_INET, SOCK_DGRAM, 0);
    SOCKET tx = socket(AF_INET, SOCK_DGRAM, 0);
    sockaddr_in a{};
    a.sin_family = AF_INET;
    a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    bind(rx, reinterpret_cast<sockaddr*>(&a), sizeof(a));
    int alen = sizeof(a);
    getsockname(rx, reinterpret_cast<sockaddr*>(&a), &alen);
    DWORD tmo = 50;
    setsockopt(rx, SOL_SOCKET, SO_RCVTIMEO, reinterpret_cast<const char*>(&tmo), sizeof(tmo));

    std::atomic<bool> vivo{true};
    // A rede: quem fala do outro lado não sofre com o nosso PC, então esta thread roda acima do "jogo"
    std::thread rede([&] {
        DWORD idx = 0;
        HANDLE mm = AvSetMmThreadCharacteristicsW(L"Pro Audio", &idx);
        timeBeginPeriod(1);
        auto prox = std::chrono::steady_clock::now();
        uint32_t seq = 1;
        while (vivo.load()) {
            for (int p = 0; p < kPessoas; ++p) {
                const auto& pk = pacotes[(seq + static_cast<uint32_t>(p) * 7u) % pacotes.size()];
                uint8_t buf[1300];
                const uint32_t pid = 100u + static_cast<uint32_t>(p);
                std::memcpy(buf, &pid, 4);
                std::memcpy(buf + 4, &seq, 4);
                std::memcpy(buf + 8, pk.data(), pk.size());
                sendto(tx, reinterpret_cast<const char*>(buf), static_cast<int>(pk.size() + 8), 0,
                       reinterpret_cast<const sockaddr*>(&a), sizeof(a));
            }
            ++seq;
            prox += std::chrono::milliseconds(20);
            std::this_thread::sleep_until(prox);
        }
        timeEndPeriod(1);
        if (mm) AvRevertMmThreadCharacteristics(mm);
    });
    // Recepção igual à do app (ClientCore::UdpRecvLoop)
    std::thread recepcao([&] {
        const RealtimeThreadScope realtime(RealtimeThreadScope::Use::Network);
        uint8_t buf[1400];
        while (vivo.load()) {
            const int n = recv(rx, reinterpret_cast<char*>(buf), sizeof(buf), 0);
            if (n <= 8) continue;
            uint32_t pid = 0, seq = 0;
            std::memcpy(&pid, buf, 4);
            std::memcpy(&seq, buf + 4, 4);
            eng.PushRemoteVoicePacket(pid, seq, buf + 8, static_cast<size_t>(n - 8));
        }
    });
    // Interface: pergunta o estado de cada pessoa várias vezes por quadro, em prioridade normal
    std::thread interface_([&] {
        while (vivo.load()) {
            for (int k = 0; k < 10; ++k) {
                for (uint32_t p = 0; p < kPessoas; ++p) {
                    (void)eng.IsPeerSpeaking(100u + p);
                    (void)eng.GetPeerVolume(100u + p);
                }
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(16));
        }
    });

    std::this_thread::sleep_for(std::chrono::milliseconds(1500)); // abre os aparelhos e estabiliza
    AudioEngine::Health h{};
    {
        std::unique_ptr<Jogo> jogo;
        if (com_jogo) {
            jogo = std::make_unique<Jogo>(ms + 5000, prioridade);
            if (!jogo->Ok()) std::printf("  (não consegui abrir o processo de carga)\n");
        }
        // Quem mede também precisa acordar no meio da carga
        const int prio = GetThreadPriority(GetCurrentThread());
        SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_TIME_CRITICAL);
        std::this_thread::sleep_for(std::chrono::milliseconds(300));
        eng.ResetHealth();
        std::this_thread::sleep_for(std::chrono::milliseconds(ms));
        h = eng.GetHealth();
        SetThreadPriority(GetCurrentThread(), prio);
    }
    vivo.store(false);
    rede.join();
    recepcao.join();
    interface_.join();
    closesocket(rx);
    closesocket(tx);
    eng.Stop();

    const uint32_t esperados = static_cast<uint32_t>(kPessoas * ms / 20); // o que as pessoas falaram de fato
    std::printf("  %-22s voz: %u de verdade, %u inventados, %u sem som (tocou %.1f%% do que foi falado) | fila máx %u ms | saída: %u quadros, "
                "%u buracos, maior espera %u ms, fila %u ms | microfone: %u quadros, %u cortes, %.1f ms por quadro, proteção %u\n",
                nome, h.voice_ok, h.voice_concealed, h.voice_missing,
                100.0 * h.voice_ok / std::max(1u, esperados), h.voice_backlog_max * 20u,
                h.render_frames, h.render_underruns, h.render_max_gap_ms, h.render_queue_ms, h.capture_frames, h.capture_glitches,
                h.capture_cost_us / 1000.0, h.capture_guard);
    return h;
}

// Laço de vídeo a 30 fps como o da captura de tela e da câmera (abaixo do normal, ~2 ms de conta por quadro)
int QuadrosDeVideo(int ms, bool protegido) {
    Jogo jogo(ms + 3000);
    std::atomic<int> quadros{0};
    std::atomic<bool> vivo{true};
    std::thread video([&] {
        SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_BELOW_NORMAL);
        VideoLoadGuard guard;
        StarvationBoost boost;
        auto tick = std::chrono::steady_clock::now();
        while (vivo.load()) {
            guard.Evaluate(GetTickCount());
            if (protegido) {
                boost.Update(guard.CpuStarved());
                if (guard.TakeProbe()) boost.Probe();
            }
            const auto pronto = std::max(std::chrono::steady_clock::now(), tick);
            std::this_thread::sleep_until(tick);
            const auto agora = std::chrono::steady_clock::now();
            const float atraso = std::chrono::duration<float, std::milli>(agora - pronto).count();
            tick += std::chrono::milliseconds(33);
            if (tick < agora - std::chrono::milliseconds(50)) tick = agora + std::chrono::milliseconds(33);
            volatile double x = 1.0;
            while (std::chrono::steady_clock::now() - agora < std::chrono::milliseconds(2)) x = x * 1.0000001 + 0.1;
            guard.OnFrame(2.0f, atraso, false, 33.0f);
            ++quadros;
        }
    });
    const int prio = GetThreadPriority(GetCurrentThread());
    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_TIME_CRITICAL);
    std::this_thread::sleep_for(std::chrono::milliseconds(2500)); // o jogo toma a CPU e a proteção percebe
    quadros.store(0);
    std::this_thread::sleep_for(std::chrono::milliseconds(ms));
    const int n = quadros.load();
    SetThreadPriority(GetCurrentThread(), prio);
    vivo.store(false);
    video.join();
    return n;
}

// Recepção do app (lote + AES-GCM + remontagem do vídeo) na prioridade de tempo real: quanto de um núcleo ela gasta
// com 'pps' pacotes de vídeo de 1200 bytes por segundo? Devolve a fatia em %, e quantos pacotes foram tratados.
double NucleoDaRecepcao(int pps, int ms, int& tratados) {
    const auto chave = UdpCipher::FromHex("00112233445566778899aabbccddeeff00112233445566778899aabbccddeeff");
    UdpSocket rx, tx;
    Endpoint to;
    tratados = 0;
    if (!chave || !rx.BindIPv4(0, "127.0.0.1") || !tx.BindIPv4(0, "127.0.0.1") ||
        !ResolveEndpoint("127.0.0.1", rx.BoundPort(), to, AF_INET)) return 0.0;
    std::atomic<bool> vivo{true};
    std::atomic<int> n{0};
    double fatia = 0.0;
    std::thread recepcao([&] {
        const RealtimeThreadScope rt(RealtimeThreadScope::Use::Network);
        constexpr int kLote = 16;
        std::vector<uint8_t> mem(1600 * kLote);
        UdpSocket::BatchRecvSlot s[kLote];
        for (int i = 0; i < kLote; ++i) { s[i].data = mem.data() + i * 1600; s[i].cap = 1600; }
        VideoReassembler re;
        uint8_t claro[1600];
        FILETIME c{}, e{}, k0{}, u0{}, k1{}, u1{};
        GetThreadTimes(GetCurrentThread(), &c, &e, &k0, &u0);
        const auto t0 = std::chrono::steady_clock::now();
        while (vivo.load()) {
            const int got = rx.RecvBatch(s, kLote, 20);
            for (int i = 0; i < got; ++i) {
                const size_t len = chave->Open(kUdpDirServerToClient, s[i].data, s[i].len, claro, sizeof(claro));
                UdpVideoFragmentHeader h{};
                if (len == 0 || !DeserializeUdpVideoFragmentHeader(claro, len, h)) continue;
                AssembledVideoFrame f;
                bool pli = false;
                re.PushFragment(h, claro + kUdpVideoFragmentHeaderSize, len - kUdpVideoFragmentHeaderSize, NowSteadyMs(), f, pli);
                ++n;
            }
        }
        GetThreadTimes(GetCurrentThread(), &c, &e, &k1, &u1);
        const auto v = [](const FILETIME& f) { return (static_cast<uint64_t>(f.dwHighDateTime) << 32) | f.dwLowDateTime; };
        const double cpu_ms = static_cast<double>(v(k1) - v(k0) + v(u1) - v(u0)) / 10000.0;
        const double total_ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
        fatia = 100.0 * cpu_ms / total_ms;
    });
    // Rajadas como as de um quadro de vídeo: 60 por segundo
    std::vector<uint8_t> quadro(static_cast<size_t>(pps / 60) * 1100, 0x5A);
    std::vector<std::vector<uint8_t>> pk;
    auto tick = std::chrono::steady_clock::now();
    uint8_t fio[1700];
    for (uint32_t f = 1; f <= static_cast<uint32_t>(ms * 60 / 1000); ++f) {
        VideoPacketizer::Packetize(1, 1, f, VideoCodec::H264, f == 1, 1920, 1080, NowSteadyMs(), quadro.data(), quadro.size(), pk);
        for (const auto& p : pk) {
            const size_t w = chave->Seal(kUdpDirServerToClient, 1, p.data(), p.size(), fio, sizeof(fio));
            if (w > 0) tx.SendTo(fio, w, to);
        }
        tick += std::chrono::microseconds(16666);
        std::this_thread::sleep_until(tick);
    }
    vivo.store(false);
    recepcao.join();
    tratados = n.load();
    return fatia;
}

} // namespace

// Processo filho: um laço por núcleo, sem dormir, até o tempo acabar
int RunCargaFilho(int ms) {
    const auto fim = std::chrono::steady_clock::now() + std::chrono::milliseconds(std::clamp(ms, 100, 60000));
    std::vector<std::thread> ts;
    for (unsigned i = 0; i < std::max(1u, std::thread::hardware_concurrency()); ++i) {
        ts.emplace_back([fim] {
            volatile double x = 1.0;
            while (std::chrono::steady_clock::now() < fim) {
                for (int k = 0; k < 20000; ++k) x = x * 1.0000001 + 0.1;
            }
        });
    }
    for (auto& t : ts) t.join();
    return 0;
}

// --medidas: a voz de 3 pessoas tocando com todos os núcleos ocupados por um programa em prioridade acima do normal
struct VozSobCarga {
    bool ok = false;
    double tocou_pct = 0;
    uint32_t inventados = 0, sem_som = 0, fila_max_ms = 0, buracos = 0, maior_espera_ms = 0, fila_saida_ms = 0;
};
VozSobCarga MedeVozSobCarga(int ms) {
    VozSobCarga r;
    if (AudioEngine::EnumerateDevices(false).empty()) return r;
    const auto h = RodaCenario("CPU toda ocupada", ms, true, ABOVE_NORMAL_PRIORITY_CLASS);
    r.ok = true;
    r.tocou_pct = 100.0 * h.voice_ok / std::max(1, kPessoas * ms / 20);
    r.inventados = h.voice_concealed;
    r.sem_som = h.voice_missing;
    r.fila_max_ms = h.voice_backlog_max * 20u;
    r.buracos = h.render_underruns;
    r.maior_espera_ms = h.render_max_gap_ms;
    r.fila_saida_ms = h.render_queue_ms;
    return r;
}

int RunCargaTests(int ms) {
    std::printf("\n=== Voz com o PC sem CPU sobrando (%u núcleos ocupados em prioridade alta) ===\n",
                std::thread::hardware_concurrency());
    g_carga_failures = 0;
    WSADATA wsa{};
    WSAStartup(MAKEWORD(2, 2), &wsa);
    int n20 = 0, n200 = 0;
    const double f20 = NucleoDaRecepcao(2000, 3000, n20);    // 1080p60 a ~18 Mbps
    const double f200 = NucleoDaRecepcao(20000, 3000, n200); // dez vezes isso
    std::printf("  recepção em tempo real: %.1f%% de um núcleo a 18 Mbps (%d pacotes), %.1f%% a 180 Mbps (%d pacotes)\n",
                f20, n20, f200, n200);
    CCHECK(n20 > 0 && f20 < 15.0 && f200 < 60.0, "Rajada de vídeo: a thread da rede não toma um núcleo para ela");
    if (AudioEngine::EnumerateDevices(false).empty()) {
        std::printf("  [AVISO] sem aparelho de saída neste PC: teste pulado\n");
        WSACleanup();
        return 0;
    }
    const auto folga = RodaCenario("PC folgado", ms / 2, false);
    const auto carga = RodaCenario("jogo comendo tudo", ms, true);
    (void)folga;
    CCHECK(carga.voice_ok * 100u >= static_cast<uint32_t>(kPessoas * ms / 20) * 98u,
           "Com a CPU tomada, pelo menos 98% do que foi falado toca do pacote de verdade");
    CCHECK(carga.voice_backlog_max <= 6, "Com a CPU tomada, a voz não acumula mais que 120 ms de fila");
    CCHECK(carga.render_underruns <= 1, "Com a CPU tomada, a saída não seca");
    const int sem = QuadrosDeVideo(ms / 2, false);
    const int com = QuadrosDeVideo(ms / 2, true);
    const int alvo = ms / 2 / 33;
    std::printf("  vídeo a 30 fps com o jogo comendo tudo: %d de %d quadros sem proteção, %d com proteção\n", sem, alvo, com);
    CCHECK(com * 10 >= alvo * 9, "Com a CPU tomada, a captura de vídeo continua a 30 fps em vez de congelar");
    WSACleanup();
    return g_carga_failures;
}
