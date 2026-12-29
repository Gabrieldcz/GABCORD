// --chamada-only: duas pessoas de verdade (ClientCore) num servidor local, com tela compartilhada.
// Confere o que só aparece com o app inteiro ligado: voltar para a janela, trocar de aparelho, abrir e fechar.

#include "client/client_core.hpp"
#include "server/velox_server.hpp"
#include "video/driver_thread_rescue.hpp"
#include "video/mf_decoder.hpp"
#include "video/screen_capture.hpp"

#include <windows.h>
#include <psapi.h>

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <string>
#include <thread>
#include <vector>

using namespace velox;

namespace {

int g_chamada_failures = 0;

#define HCHECK(cond, what) do { \
    if (cond) { \
        std::printf("  [PASS] %s\n", what); \
    } else { \
        std::printf("  [FAIL] %s (line %d)\n", what, __LINE__); \
        ++g_chamada_failures; \
    } \
} while (0)

template <typename Pred>
bool Espera(Pred pred, int timeout_ms) {
    const auto end = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout_ms);
    while (std::chrono::steady_clock::now() < end) {
        if (pred()) return true;
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    return pred();
}

// Servidor + duas pessoas no mesmo canal de voz, mudas e com a saída em zero (o teste não faz barulho)
struct Chamada {
    std::string arquivo;
    VeloxServer srv;
    ClientCore alice, bob;
    uint32_t alice_id = 0;
    bool ok = false;

    Chamada() {
        arquivo = (std::filesystem::temp_directory_path() / "gabcord_chamada_srv.json").string();
        Limpa();
        srv.SetAllowGuestsForTesting(true);
        srv.SetSingleGuildMode(true);
        if (!srv.Start(0, arquivo, "Chamada", 0x5865F2, true)) return;
        for (auto* c : {&alice, &bob}) {
            c->Config().username = (c == &alice) ? "AliceTela" : "BobTela";
            c->Config().audio.master_output_volume = 0.0f;
            c->StartVideoDecodeThread();
            c->ConnectAsync("127.0.0.1", srv.TcpPort(), "");
        }
        uint64_t gid = 0, vch = 0;
        if (!Espera([&] {
                auto a = alice.GetSnapshotPtr();
                auto b = bob.GetSnapshotPtr();
                if (a->conn_state != ConnectionState::Connected || b->conn_state != ConnectionState::Connected) return false;
                if (a->guilds.empty() || b->guilds.empty()) return false;
                gid = a->guilds[0].id;
                for (const auto& ch : a->guilds[0].channels) {
                    if (ch.type == ChannelType::Voice) { vch = ch.id; break; }
                }
                return vch != 0;
            }, 5000)) return;
        alice_id = alice.GetSnapshotPtr()->self_peer_id;
        for (auto* c : {&alice, &bob}) {
            c->SetMuted(true);
            c->JoinVoiceChannel(gid, vch);
        }
        ok = Espera([&] {
            int n = 0;
            for (const auto& p : bob.GetSnapshotPtr()->peers) n += (p.voice_channel_id == vch) ? 1 : 0;
            return n == 2;
        }, 3000);
    }
    ~Chamada() {
        alice.Shutdown();
        bob.Shutdown();
        srv.Stop();
        Limpa();
    }
    void Limpa() {
        std::error_code ec;
        std::filesystem::remove(arquivo, ec);
        std::filesystem::remove(arquivo + ".accounts.json", ec);
    }
};

// Todos os núcleos ocupados por outro programa em prioridade normal (compilação, jogo pesado) na hora de abrir a
// primeira transmissão do processo: quem assiste tem que ver a imagem logo
void TestPrimeiraImagemComCpuCheia(Chamada& c) {
    StreamSettings s;
    s.preset = ResolutionPreset::HD_720p;
    s.fps = 30;
    s.local_preview = false;
    s.capture_system_audio = false;
    wchar_t exe[MAX_PATH]{};
    GetModuleFileNameW(nullptr, exe, MAX_PATH);
    std::wstring cmd = L"\"" + std::wstring(exe) + L"\" --carga-filho 20000";
    STARTUPINFOW si{};
    si.cb = sizeof(si);
    PROCESS_INFORMATION pi{};
    if (!CreateProcessW(nullptr, cmd.data(), nullptr, nullptr, FALSE, CREATE_NO_WINDOW, nullptr, nullptr, &si, &pi)) return;
    std::this_thread::sleep_for(std::chrono::milliseconds(700));
    c.bob.SetWindowVisible(true);
    c.bob.SetStreamVideoVisible(true);
    const auto t0 = std::chrono::steady_clock::now();
    const bool abriu = c.alice.StartScreenShare(s);
    Espera([&] {
        for (const auto& p : c.bob.GetSnapshotPtr()->peers) {
            if (p.id == c.alice_id && p.streaming) return true;
        }
        return false;
    }, 3000);
    c.bob.WatchStream(c.alice_id);
    DecodedNv12Frame f;
    const bool viu = abriu && Espera([&] { return c.bob.ConsumeLatestVideoFrame(f); }, 12000);
    const int ms = static_cast<int>(std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - t0).count());
    TerminateProcess(pi.hProcess, 0);
    WaitForSingleObject(pi.hProcess, 3000);
    CloseHandle(pi.hThread);
    CloseHandle(pi.hProcess);
    if (!abriu) {
        std::printf("  [PULADO] não deu para capturar a tela neste PC\n");
        return;
    }
    std::printf("  primeira transmissão com todos os núcleos ocupados: %s em %d ms (%u thread(s) do driver socorrida(s))\n",
                viu ? "imagem" : "nada", ms, DriverThreadRescue::RescuedCount());
    HCHECK(viu && ms < 4000, "Com a CPU toda ocupada, a transmissão abre e quem assiste vê a imagem logo");
    c.bob.WatchStream(0);
    c.alice.StopScreenShare();
    std::this_thread::sleep_for(std::chrono::milliseconds(300));
}

// A pessoa minimiza e volta várias vezes: a imagem tem que voltar rápido e com um quadro-chave só por volta
void TestVoltarParaAJanela(Chamada& c) {
    StreamSettings s;
    s.preset = ResolutionPreset::HD_720p;
    s.fps = 30;
    s.local_preview = false;
    s.capture_system_audio = false;
    if (!c.alice.StartScreenShare(s)) {
        std::printf("  [PULADO] não deu para capturar a tela neste PC\n");
        return;
    }
    c.bob.SetWindowVisible(true);
    Espera([&] {
        for (const auto& p : c.bob.GetSnapshotPtr()->peers) {
            if (p.id == c.alice_id && p.streaming) return true;
        }
        return false;
    }, 3000);
    c.bob.WatchStream(c.alice_id);
    c.bob.SetStreamVideoVisible(true);
    DecodedNv12Frame f;
    const bool abriu = Espera([&] { return c.bob.ConsumeLatestVideoFrame(f); }, 6000);
    if (!abriu) {
        const auto ta = c.alice.GetVideoTelemetry(), tb = c.bob.GetVideoTelemetry();
        std::printf("  sem imagem na primeira vez: %u assistindo, %u pedidos, envio %.1f fps %.2f Mbps '%s' '%s', chegada %.2f Mbps %.1f fps '%s' '%s'\n",
                    c.alice.RemoteStreamViewers(), c.alice.StreamKeyframeRequests(), ta.encode_fps, ta.tx_bitrate_mbps,
                    ta.encoder_name.c_str(), ta.stream_error.c_str(), tb.rx_bitrate_mbps, tb.decode_fps,
                    tb.decoder_name.c_str(), tb.stream_error.c_str());
    }
    HCHECK(abriu, "Bob assiste a tela da Alice");
    if (!abriu) return;
    std::this_thread::sleep_for(std::chrono::milliseconds(1500));

    const int voltas = 8;
    int voltou = 0, pedidos = 0, pior_ms = 0, escondido = 0;
    for (int i = 0; i < voltas; ++i) {
        c.bob.SetWindowVisible(false);
        std::this_thread::sleep_for(std::chrono::milliseconds(100));
        while (c.bob.ConsumeLatestVideoFrame(f)) {}
        const uint32_t antes = c.alice.StreamKeyframeRequests();
        std::this_thread::sleep_for(std::chrono::milliseconds(1800));
        escondido += static_cast<int>(c.alice.StreamKeyframeRequests() - antes);
        if (c.bob.ConsumeLatestVideoFrame(f)) ++escondido;
        // Ordem do app: a janela volta, e o palco da call só é desenhado no quadro seguinte da interface
        const uint32_t base = c.alice.StreamKeyframeRequests();
        const auto t0 = std::chrono::steady_clock::now();
        c.bob.SetWindowVisible(true);
        std::this_thread::sleep_for(std::chrono::milliseconds((i % 2) ? 120 : 16));
        c.bob.SetStreamVideoVisible(true);
        if (Espera([&] { return c.bob.ConsumeLatestVideoFrame(f); }, 3000)) ++voltou;
        const int ms = static_cast<int>(std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - t0).count());
        pior_ms = std::max(pior_ms, ms);
        std::this_thread::sleep_for(std::chrono::milliseconds(700));
        pedidos += static_cast<int>(c.alice.StreamKeyframeRequests() - base);
    }
    std::printf("  voltar para a janela %d vezes: voltou %d, pior demora %d ms, %d pedidos de quadro-chave (%d com a janela escondida)\n",
                voltas, voltou, pior_ms, pedidos, escondido);
    HCHECK(voltou == voltas && pior_ms < 500, "Voltar para a janela: a imagem aparece em menos de meio segundo, sem tela preta");
    HCHECK(pedidos <= voltas && escondido == 0, "Voltar para a janela: um quadro-chave por volta e nenhum enquanto ninguém vê");
    c.bob.WatchStream(0);
    c.alice.StopScreenShare();
}

// Bob assiste a tela da Alice e esconde a janela: o servidor para de repassar o vídeo e a Alice para de codificar.
// Ao voltar, a imagem reaparece logo
void TestTransmissaoEscondida(Chamada& c) {
    StreamSettings s;
    s.preset = ResolutionPreset::HD_720p;
    s.fps = 30;
    s.local_preview = false;
    s.capture_system_audio = false;
    if (!c.alice.StartScreenShare(s)) {
        std::printf("  [PULADO] não deu para capturar a tela neste PC\n");
        return;
    }
    c.bob.SetWindowVisible(true);
    c.bob.SetStreamVideoVisible(true);
    Espera([&] {
        for (const auto& p : c.bob.GetSnapshotPtr()->peers) {
            if (p.id == c.alice_id && p.streaming) return true;
        }
        return false;
    }, 3000);
    c.bob.WatchStream(c.alice_id);
    DecodedNv12Frame f;
    const bool abriu = Espera([&] { return c.bob.ConsumeLatestVideoFrame(f); }, 6000);
    HCHECK(abriu, "Transmissão escondida: Bob vê a tela da Alice");
    if (!abriu) {
        c.bob.WatchStream(0);
        c.alice.StopScreenShare();
        return;
    }
    auto pacotes_em = [&](int ms) {
        const uint64_t a = c.srv.GetStats().udp_video_packets_relayed;
        std::this_thread::sleep_for(std::chrono::milliseconds(ms));
        return c.srv.GetStats().udp_video_packets_relayed - a;
    };
    const uint64_t vendo = pacotes_em(1500);
    // Tapada por outra janela (ou jogo no outro monitor com DXGI dizendo "occluded"): o app não decodifica, mas o
    // servidor continua mandando. A conta de "tapada" pode errar e a pessoa estar vendo
    c.bob.SetWindowVisible(false, /*only_covered=*/true);
    std::this_thread::sleep_for(std::chrono::milliseconds(800));
    const uint64_t tapada = pacotes_em(1500);
    const float fps_tapada = c.alice.GetVideoTelemetry().encode_fps;
    const uint32_t vendo_tapada = c.alice.RemoteStreamViewers();
    c.bob.SetWindowVisible(true);
    c.bob.SetStreamVideoVisible(true);
    // Janela à vista, mas lendo o chat (transmissão fora do palco): ninguém vê a imagem, o servidor corta
    c.bob.SetStreamVideoVisible(false);
    std::this_thread::sleep_for(std::chrono::milliseconds(800));
    const uint64_t fora_do_palco = pacotes_em(1500);
    c.bob.SetStreamVideoVisible(true);
    std::this_thread::sleep_for(std::chrono::milliseconds(500));
    // Minimizada ou na bandeja: o servidor corta
    c.bob.SetWindowVisible(false);
    std::this_thread::sleep_for(std::chrono::milliseconds(800));
    const uint64_t escondida = pacotes_em(2000);
    const float fps_escondida = c.alice.GetVideoTelemetry().encode_fps;
    const auto t0 = std::chrono::steady_clock::now();
    c.bob.SetWindowVisible(true);
    c.bob.SetStreamVideoVisible(true);
    while (c.bob.ConsumeLatestVideoFrame(f)) {}
    const bool voltou = Espera([&] { return c.bob.ConsumeLatestVideoFrame(f); }, 3000);
    const int ms = static_cast<int>(std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - t0).count());
    std::printf("  transmissão escondida: %llu pacotes de vídeo em 1,5 s vendo, %llu em 2 s escondida (Alice a %.1f fps), "
                "imagem de volta em %d ms\n",
                static_cast<unsigned long long>(vendo), static_cast<unsigned long long>(escondida), fps_escondida, ms);
    std::printf("  tapada por outra janela: %llu pacotes em 1,5 s (Alice a %.1f fps, %u assistindo); fora do palco: %llu\n",
                static_cast<unsigned long long>(tapada), fps_tapada, vendo_tapada,
                static_cast<unsigned long long>(fora_do_palco));
    HCHECK(tapada > 0, "Transmissão escondida: janela só tapada (ou no outro monitor) continua recebendo o vídeo");
    HCHECK(fora_do_palco == 0, "Transmissão escondida: lendo o chat, com a transmissão fora do palco, o vídeo é cortado");
    HCHECK(vendo > 0 && escondida == 0 && fps_escondida < 0.5f,
           "Transmissão escondida: o servidor não repassa o vídeo e quem transmite para de codificar");
    HCHECK(voltou && ms < 800, "Transmissão escondida: ao voltar, a imagem aparece em menos de 0,8 s");
    c.bob.WatchStream(0);
    c.alice.StopScreenShare();
    std::this_thread::sleep_for(std::chrono::milliseconds(300));
}

// Placa de vídeo reiniciada no meio da transmissão (driver atualizado, travou e voltou): antes a captura devolvia
// "falhou" para sempre e a imagem congelava sem aviso; agora reabre sozinha e quem assiste volta a ver
void TestPlacaDeVideoReiniciada(Chamada& c) {
    StreamSettings s;
    s.preset = ResolutionPreset::HD_720p;
    s.fps = 30;
    s.local_preview = false;
    s.capture_system_audio = false;
    if (!c.alice.StartScreenShare(s)) {
        std::printf("  [PULADO] não deu para capturar a tela neste PC\n");
        return;
    }
    Espera([&] {
        for (const auto& p : c.bob.GetSnapshotPtr()->peers) {
            if (p.id == c.alice_id && p.streaming) return true;
        }
        return false;
    }, 3000);
    c.bob.SetStreamVideoVisible(true);
    c.bob.WatchStream(c.alice_id);
    DecodedNv12Frame f;
    const bool antes = Espera([&] { return c.bob.ConsumeLatestVideoFrame(f); }, 6000);
    ScreenCapture::SimulateDeviceLostForTesting();
    std::this_thread::sleep_for(std::chrono::milliseconds(300));
    while (c.bob.ConsumeLatestVideoFrame(f)) {}
    const auto t0 = std::chrono::steady_clock::now();
    const bool depois = Espera([&] { return c.bob.ConsumeLatestVideoFrame(f); }, 8000);
    const int ms = static_cast<int>(std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - t0).count());
    const auto ta = c.alice.GetVideoTelemetry();
    std::printf("  placa de vídeo reiniciada: imagem antes %s, depois %s (%d ms), erro '%s'\n", antes ? "sim" : "não",
                depois ? "sim" : "não", ms, ta.stream_error.c_str());
    HCHECK(antes && depois && ta.stream_error.empty(), "Placa de vídeo reiniciada no meio da transmissão: a imagem volta sozinha");

    // Agora do lado de quem assiste, com os quadros direto da placa (anel de texturas compartilhadas com a interface):
    // a placa do decodificador some; ele é aberto de novo e o anel volta recriado, com geração nova
    c.bob.SetGpuFrameSharing(true);
    std::this_thread::sleep_for(std::chrono::milliseconds(300));
    while (c.bob.ConsumeLatestVideoFrame(f)) {}
    const bool vendo = Espera([&] { return c.bob.ConsumeLatestVideoFrame(f); }, 4000);
    const void* h1 = f.gpu_shared;
    const uint32_t g1 = f.gpu_gen;
    MfVideoDecoder::SimulateDeviceLostForTesting();
    std::this_thread::sleep_for(std::chrono::milliseconds(300));
    while (c.bob.ConsumeLatestVideoFrame(f)) {}
    const auto t1 = std::chrono::steady_clock::now();
    const bool voltou = Espera([&] { return c.bob.ConsumeLatestVideoFrame(f); }, 5000);
    const int ms_dec = static_cast<int>(std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - t1).count());
    std::printf("  placa de quem assiste reiniciada: imagem %s (%d ms), quadro direto da placa %s, geração %u -> %u\n",
                voltou ? "voltou" : "não voltou", ms_dec, h1 ? "sim" : "não (decodificador sem DXVA)", g1, f.gpu_gen);
    HCHECK(vendo && voltou && (!h1 || (f.gpu_shared && f.gpu_gen != g1)),
           "Placa de quem assiste reiniciada: o decodificador abre de novo, com o anel de texturas recriado");
    c.bob.SetGpuFrameSharing(false);
    c.bob.WatchStream(0);
    c.alice.StopScreenShare();
}

// Compartilhar e parar muitas vezes com alguém assistindo: nada pode sobrar nos dois lados
void TestCompartilharMuitasVezes(Chamada& c) {
    const char* pedido = std::getenv("GABCORD_CICLOS"); // rodada longa à mão; na suíte são poucos
    const int ciclos = pedido ? std::clamp(std::atoi(pedido), 4, 2000) : 12;
    StreamSettings s;
    s.preset = ResolutionPreset::HD_720p;
    s.fps = 30;
    s.local_preview = false;
    s.capture_system_audio = true;
    const auto uso = [](long& handles, double& mb) {
        std::this_thread::sleep_for(std::chrono::milliseconds(500));
        DWORD h = 0;
        GetProcessHandleCount(GetCurrentProcess(), &h);
        PROCESS_MEMORY_COUNTERS_EX m{};
        GetProcessMemoryInfo(GetCurrentProcess(), reinterpret_cast<PROCESS_MEMORY_COUNTERS*>(&m), sizeof(m));
        handles = static_cast<long>(h);
        mb = static_cast<double>(m.PrivateUsage) / 1048576.0;
    };
    long h0 = 0, h1 = 0;
    double m0 = 0.0, m1 = 0.0;
    int abriu = 0, pior_ms = 0;
    const int aquece = std::max(3, ciclos / 4);
    for (int i = 0; i < aquece + ciclos; ++i) {
        if (i == aquece) uso(h0, m0);
        if (!c.alice.StartScreenShare(s)) return;
        const auto t0 = std::chrono::steady_clock::now();
        Espera([&] {
            for (const auto& p : c.bob.GetSnapshotPtr()->peers) {
                if (p.id == c.alice_id && p.streaming) return true;
            }
            return false;
        }, 3000);
        c.bob.SetStreamVideoVisible(true);
        c.bob.WatchStream(c.alice_id);
        DecodedNv12Frame f;
        const uint32_t pedidos = c.alice.StreamKeyframeRequests();
        if (Espera([&] { return c.bob.ConsumeLatestVideoFrame(f); }, 5000)) {
            ++abriu;
        } else {
            const auto ta = c.alice.GetVideoTelemetry(), tb = c.bob.GetVideoTelemetry();
            std::printf("  sem imagem na volta %d: %u assistindo, %u pedidos, envio %.1f fps %.2f Mbps '%s', chegada %.2f Mbps %.1f fps '%s'\n", i,
                        c.alice.RemoteStreamViewers(), c.alice.StreamKeyframeRequests() - pedidos, ta.encode_fps,
                        ta.tx_bitrate_mbps, ta.stream_error.c_str(), tb.rx_bitrate_mbps, tb.decode_fps, tb.stream_error.c_str());
        }
        pior_ms = std::max(pior_ms, static_cast<int>(std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - t0).count()));
        c.alice.StopScreenShare();
        Espera([&] {
            for (const auto& p : c.bob.GetSnapshotPtr()->peers) {
                if (p.id == c.alice_id && p.streaming) return false;
            }
            return true;
        }, 3000);
        while (c.bob.ConsumeLatestVideoFrame(f)) {}
    }
    uso(h1, m1);
    std::printf("  compartilhar e parar %d vezes: imagem em %d de %d (pior %d ms), handles %+ld, memória %+.1f MB\n", ciclos, abriu,
                aquece + ciclos, pior_ms, h1 - h0, m1 - m0);
    HCHECK(abriu == aquece + ciclos && h1 - h0 < ciclos / 8 + 12 && m1 - m0 < 40.0 + ciclos * 0.05,
           "Compartilhar e parar a tela várias vezes não deixa nada para trás");
}

} // namespace

int RunChamadaTests() {
    std::printf("\n=== Chamada inteira: duas pessoas num servidor local ===\n");
    g_chamada_failures = 0;
    {
        Chamada c;
        HCHECK(c.ok, "Duas pessoas no mesmo canal de voz");
        if (c.ok) TestPrimeiraImagemComCpuCheia(c);
        if (c.ok) TestVoltarParaAJanela(c);
        if (c.ok) TestPlacaDeVideoReiniciada(c);
        c.alice.StopScreenShare();
        if (c.ok) TestTransmissaoEscondida(c);
        TestCompartilharMuitasVezes(c);
    }
    return g_chamada_failures;
}
