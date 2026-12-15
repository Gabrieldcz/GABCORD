// --servidor-externo <porta>: dois apps desta versão num servidor que já está no ar em 127.0.0.1.
// O app se atualiza sozinho antes do servidor, então a versão nova tem que funcionar no servidor da versão anterior:
// compile o servidor da tag antiga (aceitando convidados), suba numa porta local e rode isto.

#include "client/client_core.hpp"
#include "common/app_paths.hpp"
#include "rede_teste.hpp"

#include <windows.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <string>
#include <thread>
#include <vector>

using namespace velox;

namespace {

int g_externo_failures = 0;

void Confere(bool ok, const char* what) {
    std::printf("  [%s] %s\n", ok ? "PASS" : "FAIL", what);
    std::fflush(stdout);
    if (!ok) ++g_externo_failures;
}

template <typename Pred>
bool Espera(Pred pred, int timeout_ms) {
    const auto end = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout_ms);
    while (std::chrono::steady_clock::now() < end) {
        if (pred()) return true;
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    return pred();
}

std::string U8(const std::filesystem::path& p) {
    const auto s = p.u8string();
    return std::string(s.begin(), s.end());
}

std::vector<char> Le(const std::string& u8) {
    std::ifstream f(std::filesystem::path(std::u8string(u8.begin(), u8.end())), std::ios::binary);
    return {std::istreambuf_iterator<char>(f), std::istreambuf_iterator<char>()};
}

} // namespace

int RunServidorExterno(int porta) {
    std::printf("\n=== App desta versão no servidor da porta %d ===\n", porta);
    const auto dir = std::filesystem::temp_directory_path() / ("gabcord-externo-" + std::to_string(GetCurrentProcessId()));
    std::filesystem::create_directories(dir);
    SetAppDataDirForTests(U8(dir / "dados")); // nada vai para a pasta de quem usa o PC
    {
        ClientCore ana, bia;
        std::atomic<int> voz{0};
        RedeTeste::AoReceber(bia, [&](uint32_t, uint32_t, const uint8_t*, size_t) { ++voz; });
        uint64_t gid = 0, txt = 0, vch = 0;
        const auto entra = [&](ClientCore& c, const char* nome) {
            c.Config().username = nome;
            c.Config().audio.master_output_volume = 0.0f;
            c.StartVideoDecodeThread();
            c.ConnectAsync("127.0.0.1", static_cast<uint16_t>(porta), "");
            return Espera([&] {
                const auto s = c.GetSnapshotPtr();
                if (s->conn_state != ConnectionState::Connected || s->guilds.empty()) return false;
                gid = s->guilds[0].id;
                txt = vch = 0;
                for (const auto& ch : s->guilds[0].channels) {
                    if (ch.type == ChannelType::Text && txt == 0) txt = ch.id;
                    if (ch.type == ChannelType::Voice && vch == 0) vch = ch.id;
                }
                return txt != 0 && vch != 0;
            }, 8000);
        };
        const bool online = entra(ana, "AnaExterna") && entra(bia, "BiaExterna");
        Confere(online, "Os dois apps entram");
        if (online) {
            const auto msgs = [&](ClientCore& c) { return c.GetChannelMessagesPtr(txt)->messages; };
            const auto acha = [&](ClientCore& c, const std::string& texto) {
                for (const auto& m : msgs(c)) if (m.content == texto) return m;
                return ChatMessage{};
            };
            bia.RequestHistory(gid, txt);
            ana.SendChatMessage(gid, txt, "Olá, é um teste ção @BiaExterna!");
            Confere(Espera([&] { return acha(bia, "Olá, é um teste ção @BiaExterna!").id != 0; }, 4000), "Mensagem chega");
            const uint64_t id = acha(bia, "Olá, é um teste ção @BiaExterna!").id;
            bia.SendChatMessage(gid, txt, "resposta", id);
            Confere(Espera([&] { return acha(ana, "resposta").reply_to_id == id; }, 4000) && id != 0, "Resposta chega ligada à original");
            bia.ToggleMessageReaction(gid, txt, id, "fire");
            Confere(Espera([&] { return !acha(ana, "Olá, é um teste ção @BiaExterna!").reactions.empty(); }, 4000), "Reação aparece");
            ana.EditChatMessage(gid, txt, id, "editada");
            Confere(Espera([&] { const auto m = acha(bia, "editada"); return m.id == id && m.edited; }, 4000), "Edição aparece");
            const uint64_t id2 = acha(ana, "resposta").id;
            bia.DeleteChatMessage(gid, txt, id2);
            Confere(Espera([&] { return acha(ana, "resposta").id == 0; }, 4000), "Mensagem apagada some");

            // Mais de uma página de histórico: quem entra rola para cima até a primeira
            for (int i = 0; i < 130; ++i) {
                ana.SendChatMessage(gid, txt, "linha " + std::to_string(i));
                std::this_thread::sleep_for(std::chrono::milliseconds(60));
            }
            Confere(Espera([&] { return acha(bia, "linha 129").id != 0; }, 60000), "130 mensagens seguidas chegam");

            std::vector<char> conteudo(3 * 1024 * 1024 + 17);
            for (size_t i = 0; i < conteudo.size(); ++i) conteudo[i] = static_cast<char>((i * 31 + i / 251) & 0xFF);
            std::ofstream(dir / "arquivo.bin", std::ios::binary).write(conteudo.data(), static_cast<std::streamsize>(conteudo.size()));
            ana.UploadChatFile(gid, txt, U8(dir / "arquivo.bin"), "segue o arquivo");
            ChatAttachment anexo;
            const bool subiu = Espera([&] {
                for (const auto& m : msgs(bia)) if (!m.attachments.empty()) { anexo = m.attachments[0]; return true; }
                return false;
            }, 20000);
            Confere(subiu, "Arquivo de 3 MB sobe");
            if (subiu) {
                bia.DownloadChatFile(anexo, U8(dir / "baixado.bin"));
                Confere(Espera([&] { return std::filesystem::exists(dir / "baixado.bin") && Le(U8(dir / "baixado.bin")) == conteudo; }, 20000),
                        "Arquivo baixado é igual ao enviado");
            }

            for (auto* c : {&ana, &bia}) {
                c->SetMuted(c == &bia);
                c->JoinVoiceChannel(gid, vch);
            }
            const uint32_t ana_id = ana.GetSnapshotPtr()->self_peer_id;
            Confere(Espera([&] {
                int n = 0;
                for (const auto& p : bia.GetSnapshotPtr()->peers) n += p.voice_channel_id == vch ? 1 : 0;
                return n == 2;
            }, 5000), "Os dois na mesma call");
            ana.SetMuted(true); // o microfone de verdade não entra no teste
            std::this_thread::sleep_for(std::chrono::milliseconds(1500));
            voz = 0;
            uint8_t quadro[60];
            std::fill(std::begin(quadro), std::end(quadro), uint8_t{0x5A});
            for (uint32_t i = 0; i < 200; ++i) {
                RedeTeste::Voz(ana, quadro, sizeof(quadro), 100000 + i);
                std::this_thread::sleep_for(std::chrono::milliseconds(20));
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(300));
            std::printf("  voz: %d de 200 quadros\n", voz.load());
            Confere(voz.load() >= 196, "A voz chega");

            StreamSettings s;
            s.preset = ResolutionPreset::HD_720p;
            s.fps = 30;
            s.local_preview = false;
            s.capture_system_audio = false;
            bia.SetWindowVisible(true);
            bia.SetStreamVideoVisible(true);
            if (!ana.StartScreenShare(s)) {
                std::printf("  [PULADO] não deu para capturar a tela neste PC\n");
            } else {
                Espera([&] {
                    for (const auto& p : bia.GetSnapshotPtr()->peers) if (p.id == ana_id && p.streaming) return true;
                    return false;
                }, 5000);
                bia.WatchStream(ana_id);
                DecodedNv12Frame f;
                Confere(Espera([&] { return bia.ConsumeLatestVideoFrame(f); }, 8000), "A transmissão aparece para quem assiste");
                bia.WatchStream(0);
                std::this_thread::sleep_for(std::chrono::milliseconds(800));
                while (bia.ConsumeLatestVideoFrame(f)) {}
                bia.WatchStream(ana_id);
                Confere(Espera([&] { return bia.ConsumeLatestVideoFrame(f); }, 5000), "Sair e voltar a assistir mostra a imagem de novo");
                ana.StopScreenShare();
                Confere(Espera([&] {
                    for (const auto& p : bia.GetSnapshotPtr()->peers) if (p.id == ana_id) return !p.streaming;
                    return false;
                }, 5000), "Parar a transmissão aparece para o outro");
            }

            bia.LeaveVoiceChannel();
            Confere(Espera([&] {
                int n = 0;
                for (const auto& p : ana.GetSnapshotPtr()->peers) n += p.voice_channel_id == vch ? 1 : 0;
                return n == 1;
            }, 5000), "Sair da call aparece para o outro");

            // Quem entra depois: histórico até a primeira mensagem
            ClientCore caio;
            Confere(entra(caio, "CaioExterno"), "Um terceiro entra depois");
            caio.RequestHistory(gid, txt);
            Espera([&] { return !msgs(caio).empty(); }, 5000);
            const bool topo = Espera([&] {
                if (acha(caio, "editada").id == id) return true;
                caio.RequestOlderHistory(gid, txt);
                std::this_thread::sleep_for(std::chrono::milliseconds(150));
                return false;
            }, 15000);
            Confere(topo && acha(caio, "linha 0").id != 0 && acha(caio, "linha 129").id != 0, "Ele rola o histórico até a primeira mensagem");
            caio.Shutdown();
            Confere(ana.GetSnapshotPtr()->conn_state == ConnectionState::Connected &&
                    bia.GetSnapshotPtr()->conn_state == ConnectionState::Connected, "Ninguém caiu no caminho");
        }
        ana.Shutdown();
        bia.Shutdown();
    }
    std::error_code ec;
    std::filesystem::remove_all(dir, ec);
    return g_externo_failures;
}

// --servidor-externo-bot <porta> "<música>": o bot de um servidor Linux de verdade (yt-dlp + ffmpeg) toca e obedece ao chat
int RunServidorExternoBot(int porta, const std::string& musica) {
    std::printf("\n=== Bot de música no servidor da porta %d ===\n", porta);
    const auto dir = std::filesystem::temp_directory_path() / ("gabcord-bot-" + std::to_string(GetCurrentProcessId()));
    std::filesystem::create_directories(dir);
    SetAppDataDirForTests(U8(dir));
    {
        ClientCore ana;
        std::atomic<int> voz{0};
        RedeTeste::AoReceber(ana, [&](uint32_t, uint32_t, const uint8_t*, size_t) { ++voz; });
        ana.Config().username = "AnaBot";
        ana.Config().audio.master_output_volume = 0.0f;
        ana.ConnectAsync("127.0.0.1", static_cast<uint16_t>(porta), "");
        uint64_t gid = 0, txt = 0, vch = 0;
        const bool online = Espera([&] {
            const auto s = ana.GetSnapshotPtr();
            if (s->conn_state != ConnectionState::Connected || s->guilds.empty()) return false;
            gid = s->guilds[0].id;
            for (const auto& ch : s->guilds[0].channels) {
                if (ch.type == ChannelType::Text && txt == 0) txt = ch.id;
                if (ch.type == ChannelType::Voice && vch == 0) vch = ch.id;
            }
            return txt != 0 && vch != 0;
        }, 8000);
        Confere(online, "O app entra");
        if (online) {
            ana.RequestHistory(gid, txt);
            ana.SetMuted(true);
            ana.JoinVoiceChannel(gid, vch);
            std::this_thread::sleep_for(std::chrono::milliseconds(1500));
            size_t lidas = 0;
            const auto comando = [&](const std::string& c, int espera_ms) {
                ana.SendChatMessage(gid, txt, c);
                std::this_thread::sleep_for(std::chrono::milliseconds(espera_ms));
                const auto msgs = ana.GetChannelMessagesPtr(txt)->messages;
                for (; lidas < msgs.size(); ++lidas) std::printf("    %s\n", msgs[lidas].content.c_str());
                std::fflush(stdout);
            };
            voz = 0;
            comando("/play " + musica, 1000);
            Confere(Espera([&] { return voz.load() > 100; }, 90000), "A música começa a chegar");
            voz = 0;
            std::this_thread::sleep_for(std::chrono::seconds(10));
            std::printf("  música: %d quadros em 10 s (esperado 500)\n", voz.load());
            Confere(voz.load() >= 475, "A música chega sem buracos");
            for (const char* c : {"/tocando", "/repetir", "/repetir", "/fila", "/limpar"}) comando(c, 1500);
            comando("/pause", 1500);
            voz = 0;
            std::this_thread::sleep_for(std::chrono::seconds(2));
            Confere(voz.load() < 10, "Pausar cala a música");
            comando("/parar", 3000);
            Confere(ana.GetSnapshotPtr()->conn_state == ConnectionState::Connected, "O servidor segue de pé");
        }
        ana.Shutdown();
    }
    std::error_code ec;
    std::filesystem::remove_all(dir, ec);
    return g_externo_failures;
}
