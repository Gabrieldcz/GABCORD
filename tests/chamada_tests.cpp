// --chamada-only: duas pessoas de verdade (ClientCore) num servidor local, com tela compartilhada.
// Confere o que só aparece com o app inteiro ligado: voltar para a janela, trocar de aparelho, abrir e fechar.

#include "client/client_core.hpp"
#include "server/velox_server.hpp"

#include <algorithm>
#include <chrono>
#include <cstdio>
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

} // namespace

int RunChamadaTests() {
    std::printf("\n=== Chamada inteira: duas pessoas num servidor local ===\n");
    g_chamada_failures = 0;
    {
        Chamada c;
        HCHECK(c.ok, "Duas pessoas no mesmo canal de voz");
        if (c.ok) TestVoltarParaAJanela(c);
    }
    return g_chamada_failures;
}
