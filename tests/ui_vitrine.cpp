// Vitrine da interface: desenha a AppUI com um estado inventado, num alvo D3D11 fora da tela, sem abrir o app.
// Não conecta a servidor nenhum, não lê nem grava a configuração de quem usa o PC (pasta de dados temporária)
// e não abre janela.
//
//   gabcord_tests.exe --ui-png <pasta> [cena] [escala]   PNG de cada cena em 100%, 125% e 150%
//   gabcord_tests.exe --ui-bench [cena] [quadros]        custo por quadro (CPU, vértices, desenhos, alocações)
//   gabcord_tests.exe --ui-diff <pastaA> <pastaB>        compara PNGs de mesmo nome e diz quanto mudou
//   gabcord_tests.exe --ui-cenas                         lista as cenas
//   gabcord_tests.exe --ui-dia [segundos]                dia de uso com servidor e dois clientes (300 s)
//   gabcord_tests.exe --ui-interacao [rapido]            mouse e teclado de mentira em cada tela (roda na suíte)
//   gabcord_tests.exe --ui-layout [cena]                 botão ou texto cortado ou sobreposto (roda na suíte)
//   gabcord_tests.exe --ui-itens <cena> [escala]         nome e posição de cada botão e campo da cena
//
// [cena] aceita um pedaço do nome ("chat" pega chat, chat-call...). Para criar uma cena nova, acrescente em Cenas().

#include "client/app_ui.hpp"
#include "client/client_core.hpp"
#include "client/frame_pacing.hpp"
#include "client/media_cache.hpp"
#include "client/process_power.hpp"
#include "common/global_keys.hpp"
#include "video/screen_capture.hpp"
#include "common/app_paths.hpp"
#include "common/external_launch.hpp"
#include "common/auth_crypto.hpp"
#include "common/nat_traversal.hpp"
#include "common/net_socket.hpp"
#include "common/protocol.hpp"
#include "server/velox_server.hpp"
#include "video/mf_encoder.hpp"
#include "video/video_transport.hpp"

#include <winsock2.h>
#include <windows.h>
#include <d3d11.h>
#include <dxgi1_3.h>
#include <imgui.h>
#include <imgui_impl_dx11.h>
#include <psapi.h>
#include <tlhelp32.h>
#include <wincodec.h>

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <filesystem>
#include <fstream>
#include <functional>
#include <memory>
#include <new>
#include <set>
#include <string>
#include <thread>
#include <vector>

// ---------------------------------------------------------------------------
// Contador de alocações: só soma na thread que ligou a medida (no resto do binário o custo é um teste de bool)
// ---------------------------------------------------------------------------
namespace {
thread_local bool t_contar = false;
thread_local uint64_t t_allocs = 0;
thread_local uint64_t t_bytes = 0;

void* AlocaContando(size_t n) {
    if (t_contar) { ++t_allocs; t_bytes += n; }
    return std::malloc(n ? n : 1);
}
void* ImGuiAlloc(size_t n, void*) { return AlocaContando(n); }
void ImGuiFree(void* p, void*) { std::free(p); }
} // namespace

// Sem inline: o compilador enxergaria o malloc de um lado e o free do outro e avisaria à toa
#define VITRINE_SEM_INLINE __attribute__((noinline))
VITRINE_SEM_INLINE void* operator new(std::size_t n) {
    if (void* p = AlocaContando(n)) return p;
    throw std::bad_alloc();
}
VITRINE_SEM_INLINE void* operator new[](std::size_t n) {
    if (void* p = AlocaContando(n)) return p;
    throw std::bad_alloc();
}
VITRINE_SEM_INLINE void operator delete(void* p) noexcept { std::free(p); }
VITRINE_SEM_INLINE void operator delete[](void* p) noexcept { std::free(p); }
VITRINE_SEM_INLINE void operator delete(void* p, std::size_t) noexcept { std::free(p); }
VITRINE_SEM_INLINE void operator delete[](void* p, std::size_t) noexcept { std::free(p); }

void MostraPilhasDasThreadsQueMaisAcordam(int segundos); // tests/medidas_tests.cpp
unsigned long TrocasDaThreadAtual();                        // tests/medidas_tests.cpp
void MostraMemoriaPrivada();                                // tests/medidas_tests.cpp

namespace velox {

namespace {

template <typename T> void Solta(T*& p) { if (p) { p->Release(); p = nullptr; } }

// ---------------------------------------------------------------------------
// PNG via WIC
// ---------------------------------------------------------------------------
IWICImagingFactory* Wic() {
    static IWICImagingFactory* f = nullptr;
    if (!f) {
        CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER, IID_IWICImagingFactory,
                         reinterpret_cast<void**>(&f));
    }
    return f;
}

bool EscrevePng(IStream* out, uint32_t w, uint32_t h, const std::vector<uint8_t>& bgr) {
    IWICBitmapEncoder* enc = nullptr;
    IWICBitmapFrameEncode* fr = nullptr;
    bool ok = false;
    WICPixelFormatGUID fmt = GUID_WICPixelFormat24bppBGR;
    if (Wic() && SUCCEEDED(Wic()->CreateEncoder(GUID_ContainerFormatPng, nullptr, &enc)) &&
        SUCCEEDED(enc->Initialize(out, WICBitmapEncoderNoCache)) &&
        SUCCEEDED(enc->CreateNewFrame(&fr, nullptr)) && SUCCEEDED(fr->Initialize(nullptr)) &&
        SUCCEEDED(fr->SetSize(w, h)) && SUCCEEDED(fr->SetPixelFormat(&fmt)) &&
        SUCCEEDED(fr->WritePixels(h, w * 3, static_cast<UINT>(bgr.size()), const_cast<BYTE*>(bgr.data()))) &&
        SUCCEEDED(fr->Commit()) && SUCCEEDED(enc->Commit())) {
        ok = true;
    }
    Solta(fr);
    Solta(enc);
    return ok;
}

bool SalvaPng(const std::filesystem::path& path, uint32_t w, uint32_t h, const std::vector<uint8_t>& bgr) {
    IWICStream* st = nullptr;
    const bool ok = Wic() && SUCCEEDED(Wic()->CreateStream(&st)) &&
                    SUCCEEDED(st->InitializeFromFilename(path.c_str(), GENERIC_WRITE)) && EscrevePng(st, w, h, bgr);
    Solta(st);
    return ok;
}

std::vector<uint8_t> PngEmMemoria(uint32_t w, uint32_t h, const std::vector<uint8_t>& bgr) {
    std::vector<uint8_t> out;
    IStream* st = nullptr;
    if (FAILED(CreateStreamOnHGlobal(nullptr, TRUE, &st))) return out;
    if (EscrevePng(st, w, h, bgr)) {
        HGLOBAL g = nullptr;
        STATSTG stat{};
        if (SUCCEEDED(GetHGlobalFromStream(st, &g)) && SUCCEEDED(st->Stat(&stat, STATFLAG_NONAME))) {
            const auto* p = static_cast<const uint8_t*>(GlobalLock(g));
            if (p) out.assign(p, p + static_cast<size_t>(stat.cbSize.QuadPart));
            GlobalUnlock(g);
        }
    }
    Solta(st);
    return out;
}

bool LePng(const std::filesystem::path& path, uint32_t& w, uint32_t& h, std::vector<uint8_t>& bgr) {
    IWICBitmapDecoder* dec = nullptr;
    IWICBitmapFrameDecode* fr = nullptr;
    IWICFormatConverter* cv = nullptr;
    bool ok = false;
    if (Wic() && SUCCEEDED(Wic()->CreateDecoderFromFilename(path.c_str(), nullptr, GENERIC_READ,
                                                            WICDecodeMetadataCacheOnDemand, &dec)) &&
        SUCCEEDED(dec->GetFrame(0, &fr)) && SUCCEEDED(fr->GetSize(&w, &h)) &&
        SUCCEEDED(Wic()->CreateFormatConverter(&cv)) &&
        SUCCEEDED(cv->Initialize(fr, GUID_WICPixelFormat24bppBGR, WICBitmapDitherTypeNone, nullptr, 0.0,
                                 WICBitmapPaletteTypeCustom))) {
        bgr.resize(static_cast<size_t>(w) * h * 3);
        ok = SUCCEEDED(cv->CopyPixels(nullptr, w * 3, static_cast<UINT>(bgr.size()), bgr.data()));
    }
    Solta(cv);
    Solta(fr);
    Solta(dec);
    return ok;
}

// Imagem inventada (degradê com um disco) para fazer papel de foto de perfil ou foto no chat
std::vector<uint8_t> FotoInventada(uint32_t w, uint32_t h, uint32_t rgb_a, uint32_t rgb_b) {
    std::vector<uint8_t> px(static_cast<size_t>(w) * h * 3);
    for (uint32_t y = 0; y < h; ++y) {
        for (uint32_t x = 0; x < w; ++x) {
            const float t = static_cast<float>(x + y) / static_cast<float>(w + h);
            const float dx = static_cast<float>(x) - static_cast<float>(w) * 0.5f;
            const float dy = static_cast<float>(y) - static_cast<float>(h) * 0.42f;
            const bool disco = dx * dx + dy * dy < static_cast<float>(h * h) * 0.06f;
            for (int c = 0; c < 3; ++c) {
                const float a = static_cast<float>((rgb_a >> (8 * c)) & 0xFFu);
                const float b = static_cast<float>((rgb_b >> (8 * c)) & 0xFFu);
                const float v = disco ? 235.0f : a + (b - a) * t;
                px[(static_cast<size_t>(y) * w + x) * 3 + static_cast<size_t>(c)] = static_cast<uint8_t>(v);
            }
        }
    }
    return PngEmMemoria(w, h, px);
}

// Quadro NV12 inventado para as telas com vídeo
DecodedNv12Frame QuadroInventado(uint32_t w, uint32_t h, uint32_t semente) {
    DecodedNv12Frame f;
    f.width = w;
    f.height = h;
    f.y_stride = w;
    f.uv_stride = w;
    f.y_plane.resize(static_cast<size_t>(w) * h);
    f.uv_plane.resize(static_cast<size_t>(w) * (h / 2));
    for (uint32_t y = 0; y < h; ++y) {
        for (uint32_t x = 0; x < w; ++x) {
            f.y_plane[static_cast<size_t>(y) * w + x] = static_cast<uint8_t>(50 + (x * 110) / w + ((y / 40 + x / 40) % 2) * 14);
        }
    }
    for (uint32_t y = 0; y < h / 2; ++y) {
        for (uint32_t x = 0; x + 1 < w; x += 2) {
            f.uv_plane[static_cast<size_t>(y) * w + x] = static_cast<uint8_t>(108 + (semente * 37) % 60);
            f.uv_plane[static_cast<size_t>(y) * w + x + 1] = static_cast<uint8_t>(120 + (y * 40) / h);
        }
    }
    return f;
}

constexpr uint64_t kGuild = 5001;
constexpr uint64_t kCanalGeral = 7001;
constexpr uint64_t kCanalVoz = 7101;
constexpr uint32_t kEu = 11;

int64_t HojeAs(int hora, int minuto) {
    std::time_t agora = std::time(nullptr);
    std::tm lt{};
    localtime_s(&lt, &agora);
    lt.tm_hour = hora;
    lt.tm_min = minuto;
    lt.tm_sec = 0;
    return static_cast<int64_t>(std::mktime(&lt)) * 1000;
}

} // namespace

// Tem acesso aos campos privados da ClientCore e da AppUI (friend nos dois) para montar o estado sem servidor.
struct UiVitrine {
    ClientCore core;
    AppUI ui;

    // ---- Estado inventado ----
    std::string GuardaFoto(const std::vector<uint8_t>& png) {
        const std::string hash = ComputeMediaHashHex(png.data(), png.size());
        std::lock_guard<std::mutex> lk(core.media_mtx_);
        core.media_bytes_[hash] = png;
        return hash;
    }

    static PeerInfo Pessoa(uint32_t id, const char* nome, uint32_t cor) {
        PeerInfo p;
        p.id = id;
        p.account_id = 9000 + id;
        p.handle = "pessoa" + std::to_string(id);
        p.username = nome;
        p.accent_color = cor;
        p.banner_color = cor;
        return p;
    }

    void MontaLogado() {
        auto& cfg = core.config_;
        cfg.username = "Você da Silva";
        cfg.custom_status = "testando a interface";
        cfg.bio = "Conta inventada para ver as telas.";
        // Não olha os programas abertos de verdade nem o tempo parado do mouse
        core.extras_next_game_check_ms_ = NowSteadyMs() + 0x3FFFFFFFu;
        core.extras_next_idle_check_ms_ = NowSteadyMs() + 0x3FFFFFFFu;
        core.authenticated_ = true;
        core.self_account_.account_id = 9000 + kEu;
        core.self_account_.handle = "voce";
        core.self_account_.display_name = cfg.username;
        core.self_account_.email = "voce@exemplo.com";
        core.self_account_.email_verified = true;
        core.conn_state_ = ConnectionState::Connected;
        core.server_name_ = "GABCORD Squad";
        core.connected_host_ = "exemplo.local";
        core.status_message_ = "Conectado";
        core.self_peer_id_ = kEu;
        core.rtt_ms_.store(24);
        core.jitter_ms_.store(3);

        const std::string foto1 = GuardaFoto(FotoInventada(160, 160, 0x334488, 0xCC7744));
        const std::string foto2 = GuardaFoto(FotoInventada(160, 160, 0x228855, 0x113344));
        const std::string foto3 = GuardaFoto(FotoInventada(160, 160, 0x7733AA, 0xEE5577));
        const std::string foto_chat = GuardaFoto(FotoInventada(640, 360, 0x224466, 0xDD9955));

        GuildInfo g;
        g.id = kGuild;
        g.name = "GABCORD Squad";
        g.invite_code = "GAB-EXEMPL";
        g.owner_id = 12;
        g.owner_account_id = 9012;
        auto canal = [&](uint64_t id, const char* nome, ChannelType t, const char* topico = "") {
            g.channels.push_back(ChannelInfo{id, kGuild, nome, t, topico});
        };
        canal(kCanalGeral, "geral", ChannelType::Text, "Papo do dia, links e prints");
        canal(7002, "clipes-e-jogadas", ChannelType::Text);
        canal(7003, "música", ChannelType::Text, "Peça músicas com /tocar");
        canal(7004, "avisos-importantes-do-grupo-inteiro", ChannelType::Text);
        canal(kCanalVoz, "Sala principal", ChannelType::Voice);
        canal(7102, "Ranqueada", ChannelType::Voice);
        canal(7103, "AFK", ChannelType::Voice);
        g.roles.push_back(RoleInfo{6000, "@everyone", 0x99AAB5, 0, kDefaultEveryonePerms, false, true});
        g.roles.push_back(RoleInfo{6001, "Moderador", 0x2ECC71, 2, kDefaultModPerms | Perm_ManageRoles | Perm_ManageChannels, true, false});
        g.roles.push_back(RoleInfo{6002, "VIP", 0xF1C40F, 1, kDefaultEveryonePerms, true, false});
        g.member_roles = {{9000 + kEu, {6001}}, {9012, {6001, 6002}}, {9014, {6002}}};
        g.bans.push_back({9900, "chato", "Pessoa Chata", "spam"});

        auto& ps = core.peers_;
        PeerInfo eu = Pessoa(kEu, "Você da Silva", 0x5865F2);
        eu.handle = "voce";
        eu.custom_status = cfg.custom_status;
        ps.push_back(eu);
        PeerInfo bia = Pessoa(12, "Bia", 0xE11D48);
        bia.avatar_hash = foto1;
        bia.custom_status = "no treino até as 22h";
        bia.bio = "Gosto de jogo de tiro e de dormir.";
        bia.ping_ms = 31;
        ps.push_back(bia);
        PeerInfo tonho = Pessoa(13, "Tonho do Acordeão Comprido Demais", 0x23A55A);
        tonho.activity = "Jogando CS2 — Mirage 7x5";
        tonho.ping_ms = 88;
        ps.push_back(tonho);
        PeerInfo lu = Pessoa(14, "Luna", 0x9333EA);
        lu.avatar_hash = foto2;
        lu.platform = "android";
        ps.push_back(lu);
        PeerInfo ze = Pessoa(15, "zé_pequeno", 0xEA580C);
        ze.presence = PresenceStatus::Idle;
        ps.push_back(ze);
        PeerInfo nina = Pessoa(16, "Nina", 0x0EA5E9);
        nina.avatar_hash = foto3;
        nina.presence = PresenceStatus::Dnd;
        ps.push_back(nina);
        ps.push_back(Pessoa(17, "Caio", 0xCA8A04));
        ps.push_back(Pessoa(18, "Duda", 0x0D9488));
        for (const auto& p : ps) {
            GuildMemberRecord m;
            m.account_id = p.account_id;
            m.handle = p.handle;
            m.username = p.username;
            m.accent_color = p.accent_color;
            m.avatar_hash = p.avatar_hash;
            g.members.push_back(m);
        }
        const char* fora[] = {"Rafa", "Pedrinho", "Manu", "Iago", "Sofia", "Teo", "Bento", "Lara", "Gui", "Vitória", "Nando", "Cecília"};
        for (size_t i = 0; i < std::size(fora); ++i) {
            GuildMemberRecord m;
            m.account_id = 9100 + i;
            m.handle = "fora" + std::to_string(i);
            m.username = fora[i];
            m.accent_color = 0x5865F2u + static_cast<uint32_t>(i) * 0x091307u;
            m.last_seen_ms = HojeAs(9, 0) - static_cast<int64_t>(i) * 7200000;
            g.members.push_back(m);
        }
        core.guilds_.push_back(std::move(g));

        for (size_t i = 1; i <= 5; ++i) {
            FriendEntry f;
            f.account_id = ps[i].account_id;
            f.handle = ps[i].handle;
            f.display_name = ps[i].username;
            f.accent_color = ps[i].accent_color;
            f.avatar_hash = ps[i].avatar_hash;
            f.online = i <= 3;
            core.friends_.push_back(f);
        }
        FriendRequestEntry fr;
        fr.account_id = 9500;
        fr.handle = "novato";
        fr.display_name = "Novato";
        core.friend_requests_.push_back(fr);
        core.unread_channels_[7002] = true;
        MontaMensagens(foto_chat);
        core.BumpStateVersion();
    }

    void MontaMensagens(const std::string& foto_chat) {
        auto& ms = core.messages_[kCanalGeral];
        ms.reserve(256); // as referências devolvidas por msg() continuam valendo
        uint64_t id = 100000;
        int64_t t = HojeAs(0, 30) - 8ll * 3600 * 1000;
        auto msg = [&](uint32_t autor, const std::string& texto, int minutos) -> ChatMessage& {
            t += static_cast<int64_t>(minutos) * 60000;
            ChatMessage m;
            m.id = ++id;
            m.channel_id = kCanalGeral;
            m.author_id = autor;
            m.author_account_id = 9000 + autor;
            for (const auto& p : core.peers_) {
                if (p.id == autor) { m.author_name = p.username; m.author_color = p.accent_color; }
            }
            m.content = texto;
            m.timestamp_ms = t;
            ms.push_back(std::move(m));
            return ms.back();
        };
        const char* papo[] = {
            "bora mais uma?", "pera, tô terminando de comer", "alguém viu o patch de hoje? mexeram no recuo de novo",
            "vi sim, achei que ficou melhor pra quem joga com a tela esticada, mas o pessoal tá reclamando bastante nos comentários",
            "kkkkkkk", "tô entrando", "quem tá on?", "o áudio da última partida ficou muito bom, dava pra ouvir tudo certinho",
        };
        for (int i = 0; i < 160; ++i) {
            msg(static_cast<uint32_t>(12 + (i / 3) % 6), papo[static_cast<size_t>(i) % std::size(papo)], i % 3 == 0 ? 9 : 0);
        }
        msg(12, "**Resumo do treino:** hoje é às *21h*, sem atraso. Regras em https://exemplo.invalid/regras e o mapa é `mirage`.", 12);
        {
            auto& m = msg(13, "fechado! @voce confirma aí", 1);
            m.reply_to_id = m.id - 1;
            m.reply_author = "Bia";
            m.reply_preview = "Resumo do treino: hoje é às 21h, sem atraso.";
            m.reactions = {{"like", {9012, 9014, 9011}}, {"fire", {9015}}};
        }
        msg(14, "```\nbind \"F5\" \"toggle cl_crosshairsize\"\nsensitivity 1.2\n```", 1);
        {
            auto& m = msg(15, "olha o print", 2);
            ChatAttachment a;
            a.file_id = "foto-1";
            a.filename = "print.png";
            a.size_bytes = 482133;
            a.mime_type = "image/png";
            a.is_image = true;
            a.thumb_hash = foto_chat;
            m.attachments.push_back(a);
        }
        {
            auto& m = msg(16, "", 1);
            ChatAttachment a;
            a.file_id = "arq-1";
            a.filename = "demo-da-partida-de-ontem-completa.zip";
            a.size_bytes = 148ull * 1024 * 1024;
            a.mime_type = "application/zip";
            m.attachments.push_back(a);
        }
        msg(17, "/enquete Que horas hoje? | 20h | 21h | 22h", 3).reactions = {{"poll:0", {9012}}, {"poll:1", {9013, 9014, 9011}}};
        msg(18, "o final do filme é ||todo mundo acorda||  👍 🔥", 1).pinned = true;
        msg(kEu, "tô dentro, entro às 21h em ponto", 1).edited = true;
        msg(12, "fechou então, até já!", 0);
    }

    // Uma mensagem de cada formatação
    void Formatacao() {
        auto& ms = core.messages_[kCanalGeral];
        const char* textos[] = {
            "**negrito**, *itálico*, ***os dois***, ~~riscado~~ e `código`, com **emoji 🔥 no negrito**.",
            "> citação de uma linha\n> e a segunda, com *itálico* e https://exemplo.invalid\nresposta embaixo, fora da citação",
            "```cpp\nint main() {\n    return 0; // **aqui nada muda**\n}\n```",
            "antes ||o **assassino** é o mordomo|| depois",
            "aberto: ||o **assassino** é o mordomo|| depois",
            "@everyone link comprido: https://exemplo.invalid/um/caminho/bem/comprido/que/nao/cabe/em/uma/linha/so/de/jeito/nenhum/mesmo?com=parametros&e=mais 2*3*4 = 24",
        };
        for (const char* s : textos) {
            ChatMessage m = ms.back();
            m.edited = false;
            m.id = ms.back().id + 1;
            m.content = s;
            m.timestamp_ms += 1000;
            ms.push_back(std::move(m));
        }
        ui.revealed_spoilers_.insert(ms.back().id - 1);
        core.BumpStateVersion();
    }

    // Canal no teto da memória: 2000 mensagens, uma foto a cada 25 (16 fotos diferentes), para medir a leveza do feed
    void CanalLongo() {
        std::vector<std::string> fotos;
        for (uint32_t i = 0; i < 16; ++i) {
            fotos.push_back(GuardaFoto(FotoInventada(640, 360 + i * 8, 0x112233u + i * 0x0A0703u, 0xDD9955u - i * 0x050A08u)));
        }
        auto& ms = core.messages_[kCanalGeral];
        const std::vector<ChatMessage> base = ms;
        ms.clear();
        const int64_t inicio = HojeAs(0, 10) - 40ll * 3600 * 1000;
        for (uint64_t i = 0; i < 2000; ++i) {
            ChatMessage m = base[static_cast<size_t>(i) % base.size()];
            m.id = 200000 + i;
            if (m.reply_to_id != 0) m.reply_to_id = m.id - 1;
            m.timestamp_ms = inicio + static_cast<int64_t>(i) * 70000;
            if (i % 25 == 0) {
                ChatAttachment a;
                a.file_id = "longo-" + std::to_string(i);
                a.filename = "print-" + std::to_string(i) + ".png";
                a.size_bytes = 300000 + i;
                a.mime_type = "image/png";
                a.is_image = true;
                a.thumb_hash = fotos[static_cast<size_t>(i / 25) % fotos.size()];
                m.attachments = {a};
            }
            ms.push_back(std::move(m));
        }
        core.InvalidateChannelMsgCacheLocked(kCanalGeral);
        core.BumpStateVersion();
    }

    void EntraNaCall(bool com_bot) {
        core.active_voice_guild_id_ = kGuild;
        core.active_voice_channel_id_ = kCanalVoz;
        for (auto& p : core.peers_) {
            if (p.id <= 16) {
                p.voice_guild_id = kGuild;
                p.voice_channel_id = kCanalVoz;
            }
            if (p.id == 12) p.speaking = true;
            if (p.id == 13) p.muted = true;
            if (p.id == 15) { p.muted = true; p.deafened = true; }
            if (p.id == 16) p.streaming = true;
        }
        if (com_bot) {
            PeerInfo b;
            b.id = kBotPeerIdBase | static_cast<uint32_t>(kGuild & 0xFFFFFu);
            b.username = "GABBOT";
            b.voice_guild_id = kGuild;
            b.voice_channel_id = kCanalVoz;
            b.np_active = true;
            b.np_title = "Uma música com nome bem comprido para cortar";
            b.np_by = "Bia";
            b.np_queue = 3;
            b.np_pos_s = 84;
            b.np_dur_s = 212;
            b.np_rx_ms = NowSteadyMs();
            core.peers_.push_back(b);
        }
        core.BumpStateVersion();
    }

    void NinguemFala() {
        for (auto& p : core.peers_) p.speaking = false;
        core.BumpStateVersion();
    }
    void LigaCameras() {
        for (auto& p : core.peers_) if (p.id == 12 || p.id == 14) p.camera_on = true;
        core.BumpStateVersion();
    }
    void QuadrosDeCamera() {
        std::lock_guard<std::mutex> lk(core.cam_frames_mtx_);
        core.cam_frames_[12] = QuadroInventado(640, 360, 2);
        core.cam_frames_[14] = QuadroInventado(640, 360, 5);
    }
    void AssisteTela() {
        core.watching_streamer_id_.store(16);
        {
            std::lock_guard<std::mutex> lk(core.telem_mtx_);
            core.telem_.active = true;
            core.telem_.width = 1280;
            core.telem_.height = 720;
            core.telem_.decode_fps = 60.0f;
            core.telem_.rx_bitrate_mbps = 7.4f;
            core.telem_.codec_label = "H.264";
        }
        core.BumpStateVersion();
    }
    void QuadroDeTela() {
        std::lock_guard<std::mutex> lk(core.latest_frame_mtx_);
        core.latest_frame_ = QuadroInventado(1280, 720, 9);
        core.has_new_frame_ = true;
    }

    // Troca os aparelhos de verdade do PC por nomes inventados
    void AparelhosInventados() {
        ui.cap_devices_ = {{"mic1", "Microfone (USB de exemplo)", true}, {"mic2", "Entrada de linha", false}};
        ui.ren_devices_ = {{"fone1", "Fones de ouvido (exemplo)", true}, {"cx", "Caixas de som", false}};
        MonitorInfo m;
        m.name = "Monitor 1 (exemplo)";
        m.width = 1920;
        m.height = 1080;
        m.refresh_hz = 144;
        ui.monitors_ = {m};
        ui.cam_devices_ = {{"cam1", "Câmera de exemplo"}};
        ui.start_with_windows_state_ = 1;
        ui.last_audio_topo_ver_ = core.audio_.DeviceTopologyVersion();
    }

    // Antes de cada quadro: o relógio da call fica parado em 12:34 para os PNGs serem comparáveis,
    // e a medida de CPU/RAM do próprio processo também
    bool de_verdade = false; // --medidas: nada inventado, a interface mede e trabalha como no app
    void AntesDoQuadro() {
        if (de_verdade) return;
        const uint32_t agora = NowSteadyMs();
        if (core.active_voice_channel_id_ != 0) core.voice_joined_at_ms_ = agora - 754000u;
        core.last_mem_check_ms_ = agora;
        core.mem_mb_.store(80.0f);
        core.cpu_pct_.store(0.4f);
        ui.cam_devices_loaded_ = true;
    }

    static const std::vector<uint8_t>& FotoTardia() {
        static const std::vector<uint8_t> png = FotoInventada(640, 400, 0x663311, 0x2299DD);
        return png;
    }

    struct Cena {
        const char* nome;
        std::function<void(UiVitrine&)> monta;              // antes do primeiro quadro
        std::function<void(UiVitrine&, int quadro)> quadro; // a cada quadro (abre janela, mexe o mouse)
        float w = 1320.0f;
        float h = 780.0f;
    };
    static std::vector<Cena> Cenas();
    static int Testa();
    struct Alvo;
    static int TestaJanelaParada(Alvo& a);
    static int DiaDeUso(int segundos);
    static int ClienteMedido(uint16_t porta, const std::string& nome, const std::string& modo, int na_call);
    static void MandaVideo(ClientCore& de, bool camera, const std::atomic<bool>& para);

    static float s_escala;
    // Posição em pixels de 100%
    static void Mouse(float x, float y) { ImGui::GetIO().AddMousePosEvent(x * s_escala, y * s_escala); }

    // ---- Execução ----
    struct Alvo {
        ID3D11Device* dev = nullptr;
        ID3D11DeviceContext* ctx = nullptr;
        ID3D11Texture2D* tex = nullptr;
        ID3D11RenderTargetView* rtv = nullptr;
        ID3D11Texture2D* leitura = nullptr;
        UINT w = 0, h = 0;

        Alvo() = default;
        Alvo(const Alvo&) = delete;
        Alvo& operator=(const Alvo&) = delete;
        ~Alvo() {
            SoltaTexturas();
            Solta(ctx);
            Solta(dev);
        }
        void SoltaTexturas() {
            Solta(leitura);
            Solta(rtv);
            Solta(tex);
        }
        // como_app: as mesmas opções do CreateDeviceD3D do client_main (sem as threads do driver)
        bool Cria(bool como_app = false) {
            const D3D_FEATURE_LEVEL lv[] = {D3D_FEATURE_LEVEL_11_1, D3D_FEATURE_LEVEL_11_0};
            const UINT flags = D3D11_CREATE_DEVICE_BGRA_SUPPORT | (como_app ? static_cast<UINT>(D3D11_CREATE_DEVICE_PREVENT_INTERNAL_THREADING_OPTIMIZATIONS) : 0u);
            for (D3D_DRIVER_TYPE t : {D3D_DRIVER_TYPE_HARDWARE, D3D_DRIVER_TYPE_WARP}) {
                if (SUCCEEDED(D3D11CreateDevice(nullptr, t, nullptr, flags, lv, 2,
                                                D3D11_SDK_VERSION, &dev, nullptr, &ctx))) {
                    return true;
                }
            }
            return false;
        }
        bool Tamanho(UINT nw, UINT nh) {
            if (tex && nw == w && nh == h) return true;
            SoltaTexturas();
            w = nw;
            h = nh;
            D3D11_TEXTURE2D_DESC d{};
            d.Width = w;
            d.Height = h;
            d.MipLevels = d.ArraySize = 1;
            d.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
            d.SampleDesc.Count = 1;
            d.BindFlags = D3D11_BIND_RENDER_TARGET;
            if (FAILED(dev->CreateTexture2D(&d, nullptr, &tex))) return false;
            if (FAILED(dev->CreateRenderTargetView(tex, nullptr, &rtv))) return false;
            d.BindFlags = 0;
            d.Usage = D3D11_USAGE_STAGING;
            d.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
            return SUCCEEDED(dev->CreateTexture2D(&d, nullptr, &leitura));
        }
        bool Le(std::vector<uint8_t>& bgr) {
            ctx->CopyResource(leitura, tex);
            D3D11_MAPPED_SUBRESOURCE m{};
            if (FAILED(ctx->Map(leitura, 0, D3D11_MAP_READ, 0, &m))) return false;
            bgr.resize(static_cast<size_t>(w) * h * 3);
            for (UINT y = 0; y < h; ++y) {
                const uint8_t* s = static_cast<const uint8_t*>(m.pData) + static_cast<size_t>(y) * m.RowPitch;
                uint8_t* o = bgr.data() + static_cast<size_t>(y) * w * 3;
                for (UINT x = 0; x < w; ++x) {
                    o[x * 3 + 0] = s[x * 4 + 2];
                    o[x * 3 + 1] = s[x * 4 + 1];
                    o[x * 3 + 2] = s[x * 4 + 0];
                }
            }
            ctx->Unmap(leitura, 0);
            return true;
        }
    };

    struct Medida {
        double ui_us = 0;     // montar a interface (NewFrame + AppUI::Render + ImGui::Render), mediana
        double ui_min_us = 0; // melhor quadro (o menos atrapalhado por outros programas)
        double envio_us = 0;  // passar vértices e comandos para o D3D11, mediana
        double allocs = 0, alloc_kb = 0;
        int vertices = 0, desenhos = 0;
        double camadas = 0; // quantas telas cheias a placa pinta por quadro (o custo dela em vídeo fraco)
        int atlas_w = 0, atlas_h = 0;
        double fontes_ms = 0;
        bool quer_animar = false, quer_video = false;
        bool nao_sossega = false; // parada, pede o próximo quadro na hora: redesenharia sem parar
    };

    // Área dos triângulos, já recortada, dividida pela área da tela
    static double Camadas(const ImDrawData* dd) {
        double area = 0;
        for (const ImDrawList* dl : dd->CmdLists) {
            for (const ImDrawCmd& cmd : dl->CmdBuffer) {
                const float lim[4] = {std::max(cmd.ClipRect.x, 0.0f), std::max(cmd.ClipRect.y, 0.0f),
                                      std::min(cmd.ClipRect.z, dd->DisplaySize.x), std::min(cmd.ClipRect.w, dd->DisplaySize.y)};
                for (unsigned i = 0; i + 2 < cmd.ElemCount; i += 3) {
                    std::vector<ImVec2> p;
                    for (unsigned k = 0; k < 3; ++k) {
                        p.push_back(dl->VtxBuffer[static_cast<int>(cmd.VtxOffset + dl->IdxBuffer[static_cast<int>(cmd.IdxOffset + i + k)])].pos);
                    }
                    for (int b = 0; b < 4 && !p.empty(); ++b) { // corta o polígono em cada borda
                        const auto dist = [&](const ImVec2& v) {
                            const float c = (b % 2 == 0) ? v.x : v.y;
                            return b < 2 ? c - lim[b] : lim[b] - c;
                        };
                        std::vector<ImVec2> q;
                        for (size_t j = 0; j < p.size(); ++j) {
                            const ImVec2 u = p[j], v = p[(j + 1) % p.size()];
                            const float du = dist(u), dv = dist(v);
                            if (du >= 0) q.push_back(u);
                            if ((du >= 0) != (dv >= 0)) q.push_back(ImVec2(u.x + (v.x - u.x) * du / (du - dv), u.y + (v.y - u.y) * du / (du - dv)));
                        }
                        p.swap(q);
                    }
                    double s = 0;
                    for (size_t j = 0; j < p.size(); ++j) {
                        const ImVec2 u = p[j], v = p[(j + 1) % p.size()];
                        s += static_cast<double>(u.x) * v.y - static_cast<double>(v.x) * u.y;
                    }
                    area += std::fabs(s) * 0.5;
                }
            }
        }
        return area / (static_cast<double>(dd->DisplaySize.x) * dd->DisplaySize.y);
    }

    static void Quadro(Alvo& a, UiVitrine& v, const Cena& c, int n, float dt, double* us_ui, double* us_envio) {
        LARGE_INTEGER f, t0, t1, t2;
        QueryPerformanceFrequency(&f);
        const bool contar = t_contar;
        t_contar = false;
        ImGui::GetIO().DeltaTime = dt;
        v.AntesDoQuadro();
        if (c.quadro) c.quadro(v, n);
        ImGui_ImplDX11_NewFrame();
        t_contar = contar;
        QueryPerformanceCounter(&t0);
        ImGui::NewFrame();
        v.ui.Render();
        ImGui::Render();
        QueryPerformanceCounter(&t1);
        t_contar = false;
        const ImVec4 cc = v.ui.GetClearColor();
        const float limpa[4] = {cc.x, cc.y, cc.z, 1.0f};
        a.ctx->OMSetRenderTargets(1, &a.rtv, nullptr);
        a.ctx->ClearRenderTargetView(a.rtv, limpa);
        ImGui_ImplDX11_RenderDrawData(ImGui::GetDrawData());
        QueryPerformanceCounter(&t2);
        a.ctx->Flush();
        t_contar = contar;
        const double k = 1e6 / static_cast<double>(f.QuadPart);
        if (us_ui) *us_ui = static_cast<double>(t1.QuadPart - t0.QuadPart) * k;
        if (us_envio) *us_envio = static_cast<double>(t2.QuadPart - t1.QuadPart) * k;
    }

    // Monta a cena num contexto novo. quadros_medidos > 0 mede; png != nullptr salva a imagem.
    static bool Roda(Alvo& a, const Cena& c, float escala, int quadros_medidos, Medida* med, const std::filesystem::path* png) {
        s_escala = escala;
        if (!a.Tamanho(static_cast<UINT>(std::lround(c.w * escala)), static_cast<UINT>(std::lround(c.h * escala)))) return false;
        ImGuiContext* ig = ImGui::CreateContext();
        ImGuiIO& io = ImGui::GetIO();
        io.ConfigFlags |= ImGuiConfigFlags_NavEnableKeyboard;
        io.DisplaySize = ImVec2(static_cast<float>(a.w), static_cast<float>(a.h));
        io.IniFilename = nullptr;
        ImGui_ImplDX11_Init(a.dev, a.ctx);
        bool ok = true;
        {
            auto v = std::make_unique<UiVitrine>();
            if (c.monta) c.monta(*v);
            LARGE_INTEGER f, t0, t1;
            QueryPerformanceFrequency(&f);
            v->ui.Init(nullptr, a.dev, a.ctx, &v->core);
            v->AparelhosInventados();
            v->ui.media_cache_.SetSynchronous(true); // a imagem sai igual toda vez
            v->ui.voice_notes_.SetSynchronous(true);
            QueryPerformanceCounter(&t0);
            v->ui.ApplyThemeAndFonts(escala);
            ImGui_ImplDX11_CreateDeviceObjects();
            QueryPerformanceCounter(&t1);
            io.AddMousePosEvent(-1000.0f, -1000.0f);
            int n = 0;
            for (; n < 40; ++n) Quadro(a, *v, c, n, 1.0f / 30.0f, nullptr, nullptr);
            if (png) {
                std::vector<uint8_t> bgr;
                ok = a.Le(bgr) && SalvaPng(*png, a.w, a.h, bgr);
            }
            if (med && quadros_medidos > 0) {
                const size_t q = static_cast<size_t>(quadros_medidos);
                std::vector<double> ui_us(q), env_us(q);
                t_allocs = t_bytes = 0;
                t_contar = true;
                for (size_t i = 0; i < q; ++i, ++n) Quadro(a, *v, c, n, 1.0f / 60.0f, &ui_us[i], &env_us[i]);
                t_contar = false;
                std::sort(ui_us.begin(), ui_us.end());
                std::sort(env_us.begin(), env_us.end());
                med->ui_us = ui_us[q / 2];
                med->ui_min_us = ui_us.front();
                med->envio_us = env_us[q / 2];
                med->allocs = static_cast<double>(t_allocs) / quadros_medidos;
                med->alloc_kb = static_cast<double>(t_bytes) / 1024.0 / quadros_medidos;
                const ImDrawData* dd = ImGui::GetDrawData();
                med->vertices = dd->TotalVtxCount;
                med->camadas = Camadas(dd);
                for (const ImDrawList* dl : dd->CmdLists) med->desenhos += dl->CmdBuffer.Size;
                med->atlas_w = io.Fonts->TexWidth;
                med->atlas_h = io.Fonts->TexHeight;
                med->fontes_ms = static_cast<double>(t1.QuadPart - t0.QuadPart) * 1e3 / static_cast<double>(f.QuadPart);
                med->quer_animar = v->ui.WantsActiveAnimation();
                med->quer_video = v->ui.WantsHighFps();
                med->nao_sossega = v->ui.MsUntilRedrawDue() == 0;
            }
            v->ui.Shutdown();
        }
        ImGui_ImplDX11_Shutdown();
        ImGui::DestroyContext(ig);
        return ok;
    }

    // Uma janela montada que fica de pé entre um passo e outro (o Roda desenha, salva e desmonta)
    struct SessaoParada {
        Alvo& a;
        ImGuiContext* ig;
        std::unique_ptr<UiVitrine> v;
        uint32_t ultimo_quadro = 0, ultimo_tick = 0;
        int quadros = 0;

        SessaoParada(Alvo& alvo, const std::function<void(UiVitrine&)>& monta) : a(alvo), ig(ImGui::CreateContext()) {
            s_escala = 1.0f;
            a.Tamanho(1320, 780);
            ImGuiIO& io = ImGui::GetIO();
            io.DisplaySize = ImVec2(1320.0f, 780.0f);
            io.IniFilename = nullptr;
            ImGui_ImplDX11_Init(a.dev, a.ctx);
            v = std::make_unique<UiVitrine>();
            if (monta) monta(*v);
            v->ui.Init(nullptr, a.dev, a.ctx, &v->core);
            v->AparelhosInventados();
            v->ui.ApplyThemeAndFonts(1.0f);
            ImGui_ImplDX11_CreateDeviceObjects();
            io.AddMousePosEvent(-1000.0f, -1000.0f);
        }
        SessaoParada(const SessaoParada&) = delete;
        SessaoParada& operator=(const SessaoParada&) = delete;
        ~SessaoParada() {
            v->ui.Shutdown();
            v.reset();
            ImGui_ImplDX11_Shutdown();
            ImGui::DestroyContext(ig);
        }
        void Desenha() {
            const uint32_t agora = NowSteadyMs();
            const float dt = ultimo_quadro ? std::clamp(static_cast<float>(agora - ultimo_quadro) / 1000.0f, 0.001f, 1.0f) : 0.03f;
            Quadro(a, *v, {"", nullptr, nullptr}, quadros++, dt, nullptr, nullptr);
            ultimo_quadro = ultimo_tick = NowSteadyMs();
            // Como o client_main: com o atlas das letras já na placa, a cópia RGBA sai da RAM
            ImGuiIO& io = ImGui::GetIO();
            if (io.Fonts->TexPixelsRGBA32 && io.Fonts->TexID) {
                IM_FREE(io.Fonts->TexPixelsRGBA32);
                io.Fonts->TexPixelsRGBA32 = nullptr;
            }
        }
        // Faz o que o laço do aplicativo faz com a janela parada (sem mouse nem teclado): só desenha quando alguém
        // pede. Volta quando não há mais nada pedido para os próximos 150 ms, ou no fim do prazo.
        int Laco(uint32_t prazo_ms, bool ate_parar, bool em_foco = true) {
            const uint32_t ini = NowSteadyMs();
            const int antes = quadros;
            while (NowSteadyMs() - ini < prazo_ms) {
                const uint32_t agora = NowSteadyMs();
                FramePace p;
                p.changed = v->ui.HasUndrawnChange();
                p.video = v->ui.WantsHighFps();
                p.animating = v->ui.WantsActiveAnimation();
                p.due_in_ms = v->ui.MsUntilRedrawDue();
                p.focused = em_foco;
                p.since_input_ms = 60000;
                p.since_draw_ms = agora - ultimo_quadro;
                const uint32_t espera = MsUntilNextFrame(p);
                if (espera == 0) {
                    Desenha();
                    continue;
                }
                if (ate_parar && espera > 150 && !p.animating) break;
                if (agora - ultimo_tick >= UiTickMs(v->core.active_voice_channel_id_ != 0, false)) {
                    ultimo_tick = agora;
                    v->core.TickUi();
                    continue;
                }
                if (p.video) { // quadro novo da transmissão acorda a janela
                    if (WaitForSingleObject(v->core.VideoFrameEvent(), 10) == WAIT_OBJECT_0) Desenha();
                    continue;
                }
                Sleep(std::min<DWORD>(espera, 10));
            }
            return quadros - antes;
        }
        void Assenta() {
            for (int i = 0; i < 8; ++i) Desenha();
            Laco(3000, true);
        }
        std::vector<uint8_t> Tela() {
            std::vector<uint8_t> bgr;
            a.Le(bgr);
            return bgr;
        }
        // A tela que ficou é a mesma que apareceria se a janela fosse redesenhada à força?
        bool EmDia() {
            const auto vista = Tela();
            for (int i = 0; i < 4; ++i) Desenha();
            return vista == Tela();
        }
    };
    // ---- Testes com mouse e teclado e verificação de layout (ui_interacao.inl) ----
    struct Sessao;
    static int TestaInteracao(Alvo& a);
    static int VarreCenas(Alvo& a);
    static int ListaItens(Alvo& a, const Cena& c, float escala);
    void Estica();
    static void ConfereLayout(Alvo& a, const Cena& c, float escala, std::vector<std::string>& achados, const std::string& cliques = {});
    static void ConfereQuadro(Sessao& s, Alvo& a, float escala, std::vector<std::string>& achados, std::set<std::string>& ja);
};

float UiVitrine::s_escala = 1.0f;

// Estado que a interface tem que largar na hora certa, quadro a quadro
int UiVitrine::Testa() {
    UiVitrine::Alvo alvo;
    if (!alvo.Cria()) return 1;
    int falhas = 0;
    const auto confere = [&](bool ok, const char* nome) {
        std::printf("  %s %s\n", ok ? "[PASS]" : "[FAIL]", nome);
        if (!ok) ++falhas;
    };

    bool mesma_conta = false, outra_conta = false;
    const auto logado = [](UiVitrine& v, bool sim, const char* conta) {
        v.core.authenticated_ = sim;
        if (sim) v.core.config_.profile_uuid = conta;
        v.core.BumpStateVersion();
    };
    UiVitrine::Roda(alvo, {"rascunho", [&](UiVitrine& v) {
        v.MontaLogado();
        logado(v, true, "ana");
    }, [&](UiVitrine& v, int q) {
        if (q == 5) {
            std::snprintf(v.ui.buf_chat_input_, sizeof(v.ui.buf_chat_input_), "segredo da Ana");
            v.ui.chat_drafts_[7002] = "outro segredo";
            v.ui.replying_to_msg_id_ = v.core.messages_[kCanalGeral].back().id;
        }
        if (q == 8) logado(v, false, ""); // a sessão expirou: ninguém clicou em "Sair"
        if (q == 12) logado(v, true, "ana");
        if (q == 15) mesma_conta = std::string(v.ui.buf_chat_input_) == "segredo da Ana" && v.ui.chat_drafts_.count(7002) == 1;
        if (q == 16) logado(v, false, "");
        if (q == 20) logado(v, true, "beto");
        if (q == 23) outra_conta = v.ui.buf_chat_input_[0] == '\0' && v.ui.chat_drafts_.empty() && v.ui.replying_to_msg_id_ == 0;
    }}, 1.0f, 0, nullptr, nullptr);
    confere(mesma_conta, "Rascunho: a mesma conta volta e encontra o que estava escrevendo");
    confere(outra_conta, "Rascunho: outra conta no mesmo PC não vê o texto da anterior, mesmo com a sessão expirada");

    bool fechou = false, solto = false, botao_fecha = false;
    UiVitrine::Roda(alvo, {"soundboard", [](UiVitrine& v) {
        v.MontaLogado();
        v.EntraNaCall(true);
    }, [&](UiVitrine& v, int q) {
        const auto clica = [q](int quando, float x, float y) { // mexe, aperta e solta
            if (q == quando) UiVitrine::Mouse(x, y);
            if (q == quando + 1 || q == quando + 2) ImGui::GetIO().AddMouseButtonEvent(0, q == quando + 1);
        };
        if (q == 1) v.ui.viewing_voice_stage_ = true;
        if (q == 2) v.ui.sb_panel_open_ = v.ui.sb_add_mode_ = v.ui.sb_add_sending_ = true; // som enviado, resposta não veio
        if (q == 8) fechou = v.ui.sb_panel_open_;
        clica(9, 560.0f, 560.0f);
        if (q == 14) fechou = fechou && !v.ui.sb_panel_open_;
        clica(26, 1044.0f, 744.0f);
        if (q == 31) solto = v.ui.sb_panel_open_ && !v.ui.sb_add_mode_ && !v.ui.sb_add_sending_;
        clica(32, 1044.0f, 744.0f);
        if (q == 38) botao_fecha = solto && !v.ui.sb_panel_open_;
    }}, 1.0f, 0, nullptr, nullptr);
    confere(fechou, "Soundboard: clicar fora fecha o painel");
    confere(solto, "Soundboard: envio sem resposta não trava o botão de enviar na abertura seguinte");
    confere(botao_fecha, "Soundboard: o botão também fecha o painel");

    // Clicar num link do chat não abre o navegador de verdade nos testes: só conta a tentativa
    const uint32_t antes = BlockedExternalLaunchCount();
    UiVitrine::Roda(alvo, {"link-bloqueado", [](UiVitrine& v) {
        v.MontaLogado();
        auto& ms = v.core.messages_[kCanalGeral];
        ChatMessage m = ms.back();
        m.id += 1;
        m.content = "https://exemplo.invalid/clique-de-teste";
        ms.push_back(m);
        v.core.cached_channel_msgs_.clear();
    }, [](UiVitrine&, int q) {
        if (q == 3) UiVitrine::Mouse(470.0f, 679.0f);
        if (q == 4 || q == 5) ImGui::GetIO().AddMouseButtonEvent(0, q == 4);
    }}, 1.0f, 0, nullptr, nullptr);
    confere(ExternalLaunchesBlocked() && BlockedExternalLaunchCount() == antes + 1 &&
                LastBlockedExternalLaunch() == "https://exemplo.invalid/clique-de-teste",
            "Link no chat: o clique chega até abrir o link, mas nos testes nada abre de verdade (só conta)");

    std::string inquietas;
    for (const auto& cena : Cenas()) {
        Medida m;
        UiVitrine::Roda(alvo, cena, 1.0f, 3, &m, nullptr);
        if (m.nao_sossega && !m.quer_animar && !m.quer_video) inquietas += std::string(" ") + cena.nome;
    }
    confere(inquietas.empty(), ("Nenhuma tela parada pede quadro sem parar" + inquietas).c_str());
    return falhas + TestaJanelaParada(alvo);
}

// A janela só redesenha quando alguém pede: tudo que muda sem mouse nem teclado tem de pedir o próprio quadro.
// Cada caso muda uma coisa, deixa só o laço do aplicativo trabalhar e confere a tela que ficou.
int UiVitrine::TestaJanelaParada(Alvo& a) {
    std::printf("\n  Janela parada, sem mexer no mouse:\n");
    int falhas = 0;
    const auto confere = [&](bool ok, const char* nome, const char* fmt = "", auto... v) {
        std::printf("  %s %s", ok ? "[PASS]" : "[FAIL]", nome);
        if constexpr (sizeof...(v) > 0) { std::printf(" ("); std::printf(fmt, v...); std::printf(")"); }
        std::printf("\n");
        if (!ok) ++falhas;
    };
    SessaoParada s(a, [](UiVitrine& v) { v.MontaLogado(); });
    UiVitrine& v = *s.v;
    ClientCore& c = v.core;
    s.Assenta();
    confere(s.EmDia(), "Nada mudou: a tela fica como está");
    s.Laco(3000, true);
    const int ociosos = s.Laco(2000, false);
    confere(ociosos <= 6, "Nada mudou: no máximo 2 quadros por segundo", "%d em 2 s", ociosos);

    // Muda, deixa o laço trabalhar e confere: mudou mesmo, ficou em dia e foi rápido
    const auto caso = [&](const char* nome, const std::function<void()>& muda, uint32_t teto_ms = 400, bool se_mexe = false) {
        s.Laco(3000, true);
        const auto antes = s.Tela();
        const uint32_t t0 = NowSteadyMs();
        muda();
        const int q = s.Laco(teto_ms, true);
        const uint32_t levou = NowSteadyMs() - t0;
        const bool mudou = antes != s.Tela();
        const bool em_dia = se_mexe ? q >= 8 : s.EmDia(); // o que se mexe nunca fica igual: conta os quadros
        confere(mudou && em_dia, nome, "%d quadro(s) em %u ms%s%s", q, static_cast<unsigned>(levou), mudou ? "" : "; a tela não mudou",
                em_dia ? "" : "; ficou desatualizada");
    };
    uint64_t id = 900000;
    const auto mensagem = [&](const std::string& texto) {
        ChatMessage m;
        m.id = ++id;
        m.channel_id = kCanalGeral;
        m.author_id = 12;
        m.author_account_id = 9012;
        m.author_name = "Bia";
        m.author_color = 0xE11D48;
        m.content = texto;
        m.timestamp_ms = HojeAs(12, 0);
        return m;
    };
    const auto chega = [&](const ChatMessage& m) { c.HandleControlMessage({{"type", "chat_message"}, {"message", m}}); };

    caso("Mensagem nova aparece e a conversa desce", [&] { chega(mensagem("cheguei\ne trouxe\nvárias linhas\npara descer")); });
    caso("Mensagem em outro canal acende o canal", [&] {
        ChatMessage m = mensagem("aqui do lado");
        m.channel_id = 7003;
        chega(m);
    });
    caso("Alguém começou a digitar", [&] {
        c.HandleControlMessage({{"type", "typing_indicator"}, {"channel_id", kCanalGeral}, {"peer_id", 14}, {"username", "Luna"}});
    }, 400, true);
    {
        for (auto& [cid, lista] : c.typing_state_) for (auto& e : lista) e.expires_ms = NowSteadyMs() + 300;
        const int q = s.Laco(1500, false);
        confere(c.GetSnapshotPtr()->typing_users.empty() && !v.ui.WantsActiveAnimation() && s.EmDia(),
                "O \"digitando\" some sozinho", "%d quadros", q);
    }
    caso("Reação nova", [&] {
        ChatMessage m = mensagem("cheguei\ne trouxe\nvárias linhas\npara descer");
        m.id = 900001;
        m.reactions = {{"like", {9012, 9014}}};
        c.HandleControlMessage({{"type", "message_updated"}, {"message", m}});
    });

    // Foto: a mensagem chega primeiro, a foto vem depois pela rede e abre em outra thread
    const auto foto = FotoInventada(640, 420, 0x336699, 0xEE8844);
    const std::string foto_hash = ComputeMediaHashHex(foto.data(), foto.size());
    const auto com_foto = [&](const char* nome, const std::string& hash) {
        ChatMessage m = mensagem("");
        ChatAttachment at;
        at.file_id = nome;
        at.filename = nome;
        at.size_bytes = 1000;
        at.mime_type = "image/png";
        at.is_image = true;
        at.thumb_hash = hash;
        m.attachments = {at};
        return m;
    };
    const auto midia = [&](const std::string& hash, const std::vector<uint8_t>& bytes) {
        c.HandleControlMessage({{"type", "peer_media"}, {"hash", hash}, {"data_b64", MediaBase64Encode(bytes.data(), bytes.size())}});
    };
    caso("Mensagem com foto que ainda não chegou", [&] { chega(com_foto("nova.png", foto_hash)); });
    caso("A foto chega, abre em outra thread e aparece", [&] { midia(foto_hash, foto); }, 1500);

    // GIF de dois quadros (80 ms e 120 ms): anda no ritmo dele
    const std::vector<uint8_t> gif = {
        'G','I','F','8','9','a', 0x02,0x00, 0x02,0x00, 0x91, 0x00, 0x00,
        0xFF,0x00,0x00,  0x00,0xFF,0x00,  0x00,0x00,0xFF,  0x00,0x00,0x00,
        0x21,0xFF,0x0B,'N','E','T','S','C','A','P','E','2','.','0',0x03,0x01,0x00,0x00,0x00,
        0x21,0xF9,0x04,0x04,0x08,0x00,0x00,0x00, 0x2C,0x00,0x00,0x00,0x00,0x02,0x00,0x02,0x00,0x00, 0x02,0x02,0x84,0x51,0x00,
        0x21,0xF9,0x04,0x04,0x0C,0x00,0x00,0x00, 0x2C,0x00,0x00,0x00,0x00,0x02,0x00,0x02,0x00,0x00, 0x02,0x02,0x8C,0x53,0x00,
        0x3B};
    const std::string gif_hash = ComputeMediaHashHex(gif.data(), gif.size());
    chega(com_foto("dancinha.gif", gif_hash));
    midia(gif_hash, gif);
    s.Laco(600, false);
    {
        int trocas = 0;
        auto ultima = s.Tela();
        const uint32_t ini = NowSteadyMs();
        while (NowSteadyMs() - ini < 1000) {
            if (s.Laco(20, false) == 0) continue;
            auto t = s.Tela();
            if (t != ultima) ++trocas;
            ultima = std::move(t);
        }
        confere(trocas >= 7, "GIF anda sozinho", "%d trocas de quadro em 1 s", trocas);
    }
    for (int i = 0; i < 12; ++i) chega(mensagem("empurra o GIF para fora da tela\nmais uma linha\ne outra"));
    s.Laco(400, false);
    confere(v.ui.media_cache_.NextGifChangeMs() == 0xFFFFFFFFu, "GIF fora da tela não pede quadro");

    // Aviso que vem de outra thread: aparece, e some na hora certa
    caso("Aviso sem conexão aparece", [&] { std::thread([&] { c.SendAction({{"type", "teste"}}); }).join(); });
    {
        const auto com_aviso = s.Tela();
        const uint32_t ini = NowSteadyMs();
        while (v.ui.toast_until_ms_ > NowSteadyMs() && NowSteadyMs() - ini < 6000) s.Laco(50, false);
        s.Laco(120, false);
        confere(com_aviso != s.Tela() && s.EmDia(), "O aviso some sozinho na hora certa");
    }

    // Barra de envio: os bytes andam na thread do envio
    auto tr = std::make_shared<ClientCore::ActiveTransfer>();
    tr->info.transfer_id = "t1";
    tr->info.filename = "clipe.mp4";
    tr->info.channel_id = kCanalGeral;
    tr->info.active = tr->info.is_upload = true;
    tr->info.total_bytes = 10000000;
    {
        std::lock_guard<std::mutex> lk(c.transfer_mtx_);
        c.file_transfers_.push_back(tr);
        c.has_file_transfers_.store(true);
    }
    c.BumpStateVersion();
    s.Laco(200, false);
    {
        std::thread envio([&] {
            for (int i = 1; i <= 100; ++i) {
                Sleep(10);
                std::lock_guard<std::mutex> lk(c.transfer_mtx_);
                tr->info.bytes_done = static_cast<uint64_t>(i) * 90000;
            }
        });
        const int q = s.Laco(1000, false);
        envio.join();
        s.Laco(200, false);
        confere(q >= 7 && q <= 40 && s.EmDia(), "A barra de envio anda sem tranco", "%d quadros em 1 s", q);
    }
    {
        std::lock_guard<std::mutex> lk(c.transfer_mtx_);
        c.file_transfers_.clear();
        c.has_file_transfers_.store(false);
    }
    c.BumpStateVersion();
    s.Laco(400, false);

    caso("Mudo pelo atalho global", [&] { c.HotkeyToggleMute(); });
    caso("Ensurdecido pelo atalho global", [&] { c.HotkeyToggleDeafen(); });
    caso("Servidor novo na barra da esquerda", [&] {
        std::lock_guard<std::mutex> lk(c.state_mtx_);
        GuildInfo g;
        g.id = 5002;
        g.name = "Outro grupo";
        c.guilds_.push_back(g);
        c.BumpStateVersion();
    });
    caso("Pular até uma mensagem: a faixa aparece", [&] {
        v.ui.jump_to_msg_id_ = c.messages_[kCanalGeral].back().id - 8;
        c.BumpStateVersion();
    });
    {
        const uint32_t ini = NowSteadyMs();
        while (static_cast<int32_t>(v.ui.flash_msg_until_ms_ - NowSteadyMs()) > 0 && NowSteadyMs() - ini < 3000) s.Laco(20, false);
        s.Laco(80, false);
        confere(s.EmDia(), "A faixa da mensagem some na hora certa");
    }

    // Dica: o mouse parou em cima e ninguém mexe mais
    caso("Dica ao parar o mouse em cima", [&] {
        Mouse(38.0f, 112.0f);
        s.Desenha(); // o movimento do mouse pede um quadro
    });
    Mouse(-1000.0f, -1000.0f);
    s.Desenha();

    caso("Chamado para a call", [&] {
        c.HandleControlMessage({{"type", "call_invite"}, {"guild_id", kGuild}, {"channel_id", kCanalVoz}, {"from_name", "Bia"},
                                {"channel_name", "Sala principal"}, {"guild_name", "GABCORD Squad"}});
    });
    caso("Caiu a conexão e está tentando de novo", [&] {
        std::lock_guard<std::mutex> lk(c.state_mtx_);
        c.conn_state_ = ConnectionState::Connecting;
        c.status_message_ = "Reconectando...";
        c.BumpStateVersion();
    }, 400, true);
    {
        const int q = s.Laco(500, false);
        confere(q >= 8, "Reconectando: a animação anda", "%d quadros em 0,5 s", q);
    }
    caso("Reconectou", [&] {
        std::lock_guard<std::mutex> lk(c.state_mtx_);
        c.conn_state_ = ConnectionState::Connected;
        c.status_message_ = "Conectado";
        c.BumpStateVersion();
    });

    // Relógio da call: anda de segundo em segundo com a janela na frente e atrás de um jogo
    v.EntraNaCall(false);
    v.NinguemFala();
    s.Laco(500, false);
    const int na_frente = s.Laco(2100, false), atras = s.Laco(2100, false, false);
    confere(na_frente >= 4 && atras >= 2, "Relógio da call não pula segundo", "%d quadros em 2 s na frente, %d atrás do jogo", na_frente, atras);

    // Janela escondida ou parada: quem acorda o laço é a mensagem do ClientCore
    HWND espera = CreateWindowExW(0, L"STATIC", L"", 0, 0, 0, 0, 0, HWND_MESSAGE, nullptr, nullptr, nullptr);
    constexpr UINT kAcorda = WM_APP + 77;
    c.SetUiWakeWindow(espera, kAcorda);
    const auto acorda = [&](const char* nome, const std::function<void()>& muda) {
        c.ClearUiWakePending();
        MSG m;
        while (PeekMessageW(&m, espera, kAcorda, kAcorda, PM_REMOVE)) {}
        std::thread(muda).join();
        confere(PeekMessageW(&m, espera, kAcorda, kAcorda, PM_REMOVE) != FALSE, nome);
    };
    acorda("Mensagem nova acorda o laço", [&] { chega(mensagem("oi")); });
    acorda("Aviso sem conexão acorda o laço", [&] {
        { std::lock_guard<std::mutex> lk(c.state_mtx_); c.pending_notifications_.clear(); }
        c.SendAction({{"type", "teste"}});
    });
    acorda("Resposta do chamado acorda o laço", [&] {
        c.HandleControlMessage({{"type", "call_ping_result"}, {"message", "Bia já está na call."}});
    });
    acorda("Mudo acorda o laço (dica da bandeja)", [&] { c.HotkeyToggleMute(); });
    acorda("Ensurdecer acorda o laço (dica da bandeja)", [&] { c.HotkeyToggleDeafen(); });
    c.SetUiWakeWindow(nullptr, 0);
    DestroyWindow(espera);
    return falhas;
}

// ---------------------------------------------------------------------------
// Dia de uso: a noite de um grupo de amigos, com servidor e clientes de verdade neste PC e a janela desenhada fora
// da tela. A câmera e a tela são quadros inventados: não liga a webcam nem filma o monitor.
// ---------------------------------------------------------------------------
// Manda quadros até `para`, atendendo os pedidos de quadro-chave de quem assiste (no mínimo 1 s)
void UiVitrine::MandaVideo(ClientCore& de, bool camera, const std::atomic<bool>& para) {
    constexpr uint32_t W = 640, H = 360;
    MfVideoEncoder enc;
    if (!enc.Init(VideoCodec::H264, W, H, 30, 900, nullptr)) return;
    std::vector<uint8_t> nv12(W * H * 3 / 2, 128);
    std::vector<EncodedVideoFrame> saida;
    std::vector<std::vector<uint8_t>> pacotes;
    uint32_t pid = 0, tok = 0, id = 1;
    Endpoint ep;
    {
        std::lock_guard<std::mutex> lk(de.state_mtx_);
        pid = de.self_peer_id_;
        tok = de.udp_token_;
        ep = de.server_udp_ep_;
    }
    for (int i = 0; i < 30 || !para; ++i) {
        for (uint32_t y = 0; y < H; ++y) {
            for (uint32_t x = 0; x < W; ++x) nv12[static_cast<size_t>(y) * W + x] = static_cast<uint8_t>(40 + (x + y + static_cast<uint32_t>(i) * 4) % 160);
        }
        saida.clear();
        enc.EncodeCpuNv12(nv12.data(), W, static_cast<uint64_t>(i) * 333333ull, 333333ull,
                          i == 0 || (camera ? de.camera_force_kf_ : de.force_keyframe_).exchange(false), saida);
        for (const auto& ef : saida) {
            if (ef.data.empty() || !VideoPacketizer::Packetize(pid, tok, id++, VideoCodec::H264, ef.keyframe, W, H, NowSteadyMs(), ef.data.data(),
                                                               ef.data.size(), pacotes, camera ? kVideoKindCamera : kVideoKindScreen)) continue;
            for (const auto& pk : pacotes) de.SendUdpSafe(pk.data(), pk.size(), ep);
        }
        Sleep(33);
    }
}

int UiVitrine::DiaDeUso(int segundos) {
    std::printf("\n=== Dia de uso: %d s com servidor, dois clientes e a janela desenhada ===\n", segundos);
    int falhas = 0;
    const auto confere = [&](bool ok, const char* nome) {
        std::printf("  %s %s\n", ok ? "[PASS]" : "[FAIL]", nome);
        if (!ok) ++falhas;
    };
    struct Gasto {
        double mb = 0;
        DWORD handles = 0;
        int threads = 0;
    };
    const auto mede = [] {
        Gasto g;
        _heapmin();
        PROCESS_MEMORY_COUNTERS_EX pm{};
        pm.cb = sizeof(pm);
        GetProcessMemoryInfo(GetCurrentProcess(), reinterpret_cast<PROCESS_MEMORY_COUNTERS*>(&pm), sizeof(pm));
        g.mb = static_cast<double>(pm.PrivateUsage) / (1024.0 * 1024.0);
        GetProcessHandleCount(GetCurrentProcess(), &g.handles);
        const HANDLE lista = CreateToolhelp32Snapshot(TH32CS_SNAPTHREAD, 0);
        THREADENTRY32 te{};
        te.dwSize = sizeof(te);
        for (BOOL ok = Thread32First(lista, &te); ok; ok = Thread32Next(lista, &te)) g.threads += te.th32OwnerProcessID == GetCurrentProcessId();
        CloseHandle(lista);
        return g;
    };

    WinsockGuard wsa;
    const std::filesystem::path pasta = PathFromUtf8(GetAppDataDirUtf8());
    const auto u8 = [](const std::filesystem::path& p) {
        const auto t = p.u8string();
        return std::string(t.begin(), t.end());
    };
    const auto grava = [&](const char* nome, const std::vector<uint8_t>& b) {
        std::ofstream(pasta / nome, std::ios::binary).write(reinterpret_cast<const char*>(b.data()), static_cast<std::streamsize>(b.size()));
        return u8(pasta / nome);
    };
    std::filesystem::create_directories(pasta);
    VeloxServer casa, outro;
    for (VeloxServer* s : {&casa, &outro}) {
        s->SetAllowGuestsForTesting(true);
        s->SetSingleGuildMode(true);
    }
    if (!casa.Start(0, u8(pasta / "casa.json"), "Casa", 0x5865F2, true) || !outro.Start(0, u8(pasta / "outro.json"), "Outro", 0xE11D48, true)) {
        confere(false, "Servidores de teste no ar");
        return falhas;
    }
    const uint16_t porta = casa.TcpPort();
    const auto convite = [](uint16_t p) {
        InviteLinkData d;
        d.custom_host = "127.0.0.1";
        d.port = p;
        return EncodeInviteLink(d);
    };

    Alvo alvo;
    if (!alvo.Cria()) return 1;
    const auto prepara = [](ClientCore& c, const char* nome) {
        c.config_.username = nome;
        c.config_.audio.master_output_volume = c.config_.audio.call_sounds_volume = 0.0f; // ninguém escuta o teste
        c.audio_.UpdateSettings(c.config_.audio);
        c.extras_next_game_check_ms_ = NowSteadyMs() + 0x3FFFFFFFu;
        c.extras_next_idle_check_ms_ = NowSteadyMs() + 0x3FFFFFFFu;
        c.authenticated_ = true; // sem conta não há reconexão automática
        // O Initialize faria isto, mas ele também lê a conta de quem usa o PC e procura o servidor de verdade
        c.decode_running_.store(true);
        c.decode_thread_ = std::thread(&ClientCore::VideoDecodeLoop, &c);
    };
    SessaoParada s(alvo, [&](UiVitrine& v) { prepara(v.core, "Ana"); });
    UiVitrine& v = *s.v;
    ClientCore& ana = v.core;
    ClientCore bia;
    prepara(bia, "Bia");
    std::atomic<bool> fim{false};
    std::thread vida_da_bia([&] {
        while (!fim) {
            bia.TickUi();
            Sleep(40);
        }
    });

    const auto ate = [&](auto pred, uint32_t ms) { // a janela da Ana continua viva enquanto espera
        const uint32_t ini = NowSteadyMs();
        while (!pred()) {
            if (NowSteadyMs() - ini > ms) return false;
            s.Laco(20, false);
        }
        return true;
    };
    const auto no_ar = [](ClientCore& c, const char* nome) {
        const auto r = c.GetSnapshotPtr();
        return r->conn_state == ConnectionState::Connected && !r->guilds.empty() && r->guilds[0].name == nome;
    };
    const auto tem = [](ClientCore& c, uint64_t canal, const std::string& texto) {
        for (const auto& m : c.GetChannelMessagesPtr(canal)->messages) {
            if (m.content == texto) return true;
            for (const auto& a : m.attachments) if (a.filename == texto) return true;
        }
        return false;
    };

    const std::string foto = grava("print da noite.png", FotoInventada(1280, 720, 0x113355, 0xDD8822));
    const std::vector<uint8_t> gif = {
        'G','I','F','8','9','a', 0x02,0x00, 0x02,0x00, 0x91, 0x00, 0x00,
        0xFF,0x00,0x00,  0x00,0xFF,0x00,  0x00,0x00,0xFF,  0x00,0x00,0x00,
        0x21,0xFF,0x0B,'N','E','T','S','C','A','P','E','2','.','0',0x03,0x01,0x00,0x00,0x00,
        0x21,0xF9,0x04,0x04,0x08,0x00,0x00,0x00, 0x2C,0x00,0x00,0x00,0x00,0x02,0x00,0x02,0x00,0x00, 0x02,0x02,0x84,0x51,0x00,
        0x21,0xF9,0x04,0x04,0x0C,0x00,0x00,0x00, 0x2C,0x00,0x00,0x00,0x00,0x02,0x00,0x02,0x00,0x00, 0x02,0x02,0x8C,0x53,0x00,
        0x3B};
    const std::string arq_gif = grava("dancinha.gif", gif);

    ana.JoinByInviteLink(convite(porta));
    bia.JoinByInviteLink(convite(porta));
    if (!ate([&] { return no_ar(ana, "Casa") && no_ar(bia, "Casa"); }, 10000)) {
        confere(false, "Os dois entram no servidor");
        fim = true;
        vida_da_bia.join();
        return falhas;
    }
    uint64_t gid = 0, texto = 0, voz = 0;
    {
        const auto r = ana.GetSnapshotPtr();
        gid = r->guilds[0].id;
        for (const auto& c : r->guilds[0].channels) {
            if (c.type == ChannelType::Text && texto == 0) texto = c.id;
            if (c.type == ChannelType::Voice && voz == 0) voz = c.id;
        }
    }

    // Cada passo que falhar diz em que volta foi. As esperas são folgadas: fotos e vídeo abrem em threads de prioridade
    // baixa, que com o PC todo ocupado (jogo, compilação) podem levar alguns segundos para ter a vez
    int volta = 0;
    std::vector<std::string> erros;
    const auto passo = [&](bool ok, const char* nome) {
        if (!ok) erros.push_back("volta " + std::to_string(volta) + ": " + nome);
        return ok;
    };
    Gasto antes;
    const uint32_t inicio = NowSteadyMs();
    while (volta < 3 || NowSteadyMs() - inicio < static_cast<uint32_t>(segundos) * 1000u) {
        ++volta;
        const std::string n = " " + std::to_string(volta);
        // Conversa
        bia.SendTypingIndicator(gid, texto);
        passo(ate([&] { return !ana.GetSnapshotPtr()->typing_users.empty(); }, 15000), "Ana vê a Bia digitando");
        bia.SendChatMessage(gid, texto, "bora jogar?" + n);
        passo(ate([&] { return tem(ana, texto, "bora jogar?" + n); }, 15000), "mensagem da Bia chega");
        ana.SendChatMessage(gid, texto, "partiu" + n);
        passo(ate([&] { return tem(bia, texto, "partiu" + n); }, 15000), "mensagem da Ana chega");
        const uint64_t ultima = ana.GetChannelMessagesPtr(texto)->messages.empty() ? 0 : ana.GetChannelMessagesPtr(texto)->messages.back().id;
        bia.ToggleMessageReaction(gid, texto, ultima, "like");
        passo(ate([&] {
            for (const auto& m : ana.GetChannelMessagesPtr(texto)->messages) if (m.id == ultima) return !m.reactions.empty();
            return false;
        }, 15000), "reação chega");
        // Foto e GIF
        const size_t msgs = ana.GetChannelMessagesPtr(texto)->messages.size();
        bia.UploadChatFile(gid, texto, foto);
        bia.UploadChatFile(gid, texto, arq_gif);
        passo(ate([&] { return ana.GetChannelMessagesPtr(texto)->messages.size() >= msgs + 2 && bia.GetFileTransfers().empty(); }, 15000), "foto e GIF chegam");
        passo(ate([&] { return v.ui.media_cache_.NextGifChangeMs() != 0xFFFFFFFFu; }, 15000), "GIF anda na tela");
        // Call, mudo e ensurdecido
        ana.JoinVoiceChannel(gid, voz);
        bia.JoinVoiceChannel(gid, voz);
        const uint32_t id_bia = bia.GetSnapshotPtr()->self_peer_id;
        const auto bia_na_call = [&](auto f) {
            const auto r = ana.GetSnapshotPtr();
            for (const auto& p : r->peers) if (p.id == id_bia && p.voice_channel_id == voz) return static_cast<bool>(f(p));
            return false;
        };
        passo(ate([&] { return bia_na_call([](const PeerInfo&) { return true; }); }, 15000), "os dois na call");
        bia.SetMuted(true);
        ana.SetMuted(true);
        passo(ate([&] { return bia_na_call([](const PeerInfo& p) { return p.muted; }); }, 15000), "Ana vê a Bia muda");
        ana.SetDeafened(true);
        s.Laco(150, false);
        ana.SetDeafened(false);
        ana.SetMuted(false);
        // Câmera
        v.ui.viewing_voice_stage_ = true;
        bia.SendControl({{"type", "camera_state"}, {"on", true}});
        passo(ate([&] { return bia_na_call([](const PeerInfo& p) { return p.camera_on; }); }, 15000), "câmera da Bia ligada");
        s.Laco(300, false); // o servidor fica sabendo que a Ana está vendo a grade
        {
            std::atomic<bool> chega{false};
            std::thread camera([&] { MandaVideo(bia, true, chega); });
            passo(ate([&] { return v.ui.cam_renderers_.count(id_bia) != 0; }, 20000), "a câmera aparece na tela da Ana");
            chega = true;
            camera.join();
        }
        bia.SendControl({{"type", "camera_state"}, {"on", false}});
        passo(ate([&] { return bia_na_call([](const PeerInfo& p) { return !p.camera_on; }); }, 15000), "câmera desligada");
        // Tela
        StreamSettings tela;
        tela.width = 640;
        tela.height = 360;
        tela.fps = 30;
        bia.SendControl({{"type", "start_stream"}, {"stream_info", tela}});
        passo(ate([&] { return bia_na_call([](const PeerInfo& p) { return p.streaming; }); }, 15000), "a Bia transmite");
        ana.WatchStream(id_bia);
        s.Laco(200, false);
        {
            std::atomic<bool> chega{false};
            std::thread transmissao([&] { MandaVideo(bia, false, chega); });
            passo(ate([&] { return v.ui.nv12_renderer_.Width() == 640 && v.ui.nv12_renderer_.BgraSrv() && ana.GetSnapshotPtr()->watching_streamer_id == id_bia && v.ui.WantsHighFps(); }, 20000),
                  "a tela aparece para a Ana");
            chega = true;
            transmissao.join();
        }
        bia.SendControl({{"type", "stop_stream"}});
        passo(ate([&] { return bia_na_call([](const PeerInfo& p) { return !p.streaming; }) && !v.ui.WantsHighFps(); }, 15000), "a transmissão termina e a janela descansa");
        // Bandeja: a janela some, a conversa continua, um minuto depois as fotos saem da placa
        v.ui.viewing_voice_stage_ = false;
        v.ui.OnEnterBackground();
        ana.SetWindowVisible(false);
        bia.SendChatMessage(gid, texto, "cadê você?" + n);
        for (int i = 0; i < 100 && !tem(ana, texto, "cadê você?" + n); ++i) {
            ana.TickUi();
            Sleep(20);
        }
        v.ui.OnLongBackground();
        ana.SetWindowVisible(true);
        for (int i = 0; i < 3; ++i) s.Desenha();
        passo(tem(ana, texto, "cadê você?" + n) && ate([&] { return v.ui.media_cache_.EntryCount() > 0; }, 15000), "volta da bandeja com a conversa e as fotos");
        // Cai e reconecta, com a call aberta
        casa.Stop();
        passo(ate([&] { return ana.GetSnapshotPtr()->conn_state != ConnectionState::Connected; }, 8000), "a queda aparece");
        s.Laco(300, false);
        passo(casa.Start(porta, u8(pasta / "casa.json"), "Casa", 0x5865F2, true), "o servidor volta");
        passo(ate([&] { return no_ar(ana, "Casa") && no_ar(bia, "Casa"); }, 25000), "os dois reconectam sozinhos");
        bia.SendChatMessage(gid, texto, "voltei" + n);
        passo(ate([&] { return tem(ana, texto, "voltei" + n); }, 15000), "a conversa continua depois da queda");
        // Troca de servidor e volta
        ana.LeaveVoiceChannel();
        bia.LeaveVoiceChannel();
        ana.JoinByInviteLink(convite(outro.TcpPort()));
        passo(ate([&] { return no_ar(ana, "Outro"); }, 10000), "Ana vai para o outro servidor");
        s.Laco(300, false);
        ana.JoinByInviteLink(convite(porta));
        passo(ate([&] { return no_ar(ana, "Casa") && !ana.GetChannelMessagesPtr(texto)->messages.empty(); }, 10000), "Ana volta para casa com a conversa");
        s.Laco(300, false);
        const Gasto g = mede();
        std::printf("    volta %d aos %u s: %.1f MB, %lu handles, %d threads, %d quadros\n", volta, static_cast<unsigned>((NowSteadyMs() - inicio) / 1000u), g.mb,
                    static_cast<unsigned long>(g.handles), g.threads, s.quadros);
        if (volta == 2) { // as primeiras enchem os caches do Windows, do vídeo e das letras
            s.Laco(4500, false); // parado 3 s, o decodificador de vídeo se desliga: as duas medidas são com tudo em paz
            antes = mede();
        }
    }
    for (const auto& e : erros) std::printf("    %s\n", e.c_str());
    confere(erros.empty(), "Todos os passos de todas as voltas");
    ana.LeaveVoiceChannel();
    bia.LeaveVoiceChannel();
    s.Laco(5000, true);
    {
        const auto r = ana.GetSnapshotPtr();
        confere(ana.GetFileTransfers().empty() && bia.GetFileTransfers().empty() && r->typing_users.empty() && r->active_voice_channel_id == 0 &&
                    r->watching_streamer_id == 0 && !r->local_streaming && !ana.CameraThreadRunning() && !v.ui.media_cache_.Busy(),
                "No fim nada ficou preso: envio, digitando, call, tela, câmera, foto");
        // As três condições em separado: quando falha, diz qual foi e o que estava pedindo quadro
        const bool alta = v.ui.WantsHighFps(), anima = v.ui.WantsActiveAnimation();
        const uint32_t agora_fim = NowSteadyMs();
        const auto tela1 = s.Tela();
        for (int i = 0; i < 4; ++i) s.Desenha();
        const auto tela2 = s.Tela();
        const bool em_dia = tela1 == tela2;
        if (alta || anima || !em_dia) {
            const auto r2 = ana.GetSnapshotPtr();
            const int aviso_ms = static_cast<int>(v.ui.toast_until_ms_ - agora_fim);
            std::printf("    [detalhe] vídeo=%d animação=%d tela_em_dia=%d | fala=%d aviso='%s' (%d ms) conexão=%d config=%d "
                        "câmera_teste=%d gravando=%d tocando_nota=%d\n",
                        alta, anima, em_dia, v.ui.AnyoneSpeaking(*r2), v.ui.toast_text_.c_str(), aviso_ms,
                        static_cast<int>(r2->conn_state), v.ui.settings_was_open_, v.ui.camera_test_open_,
                        ana.Audio().IsVoiceNoteRecording(), ana.Audio().GetVoiceNotePlaybackState().playing);
            if (!em_dia && tela1.size() == tela2.size() && !tela1.empty()) {
                const int w = 1320, h = 780, bpp = static_cast<int>(tela1.size() / (static_cast<size_t>(w) * h));
                int x0 = w, y0 = h, x1 = -1, y1 = -1;
                for (int y = 0; bpp > 0 && y < h; ++y) {
                    for (int x = 0; x < w; ++x) {
                        const size_t o = (static_cast<size_t>(y) * w + x) * bpp;
                        if (std::memcmp(&tela1[o], &tela2[o], bpp) != 0) {
                            x0 = std::min(x0, x); y0 = std::min(y0, y); x1 = std::max(x1, x); y1 = std::max(y1, y);
                        }
                    }
                }
                std::printf("    [detalhe] a tela mudou sem pedir quadro em x %d..%d, y %d..%d\n", x0, x1, y0, y1);
            }
        }
        confere(!alta && !anima && em_dia, "No fim a janela descansa, com a tela em dia");
    }
    s.Laco(4500, false);
    const Gasto depois = mede();
    std::printf("  %d voltas: memória %.1f -> %.1f MB, handles %lu -> %lu, threads %d -> %d\n", volta, antes.mb, depois.mb,
                static_cast<unsigned long>(antes.handles), static_cast<unsigned long>(depois.handles), antes.threads, depois.threads);
    // Folga para as threads e os buffers que o Media Foundation e o driver guardam por conta própria (vão e voltam)
    confere(depois.mb <= antes.mb + 45.0 + volta * 0.3, "A memória não cresce com as voltas");
    confere(depois.handles <= antes.handles + 130, "Nenhum handle ficou para trás");
    confere(depois.threads <= antes.threads + 12, "Nenhuma thread ficou para trás");
    fim = true;
    vida_da_bia.join();
    ana.Disconnect();
    bia.Disconnect();
    casa.Stop();
    outro.Stop();
    return falhas;
}

// --ui-medidas-cliente <porta> <nome> <modo> <na_call>: um cliente de verdade para o --medidas, num processo só dele.
// A janela é desenhada fora da tela, no ritmo do laço do app. Modos:
//   ocioso       conectado, sem call, janela aberta atrás de outra (sem foco)
//   bandeja      conectado, sem call, janela escondida na bandeja
//   voz          na call, falando o tempo todo (segura o falar-apertando; a captura do microfone roda, mas o som é
//                trocado por uma voz sintética antes do tratamento e do Opus), janela sem foco, como com um jogo na frente
//   tela-envia   na call, mudo, transmitindo uma tela sintética de 1080p a 60 fps
//   tela-assiste na call, mudo, assistindo a transmissão com a janela em foco
// Escreve PRONTO quando chegou no estado pedido e segue até receber "fim" (ou a entrada fechar).
int UiVitrine::ClienteMedido(uint16_t porta, const std::string& nome, const std::string& modo, int na_call) {
    std::setvbuf(stdout, nullptr, _IONBF, 0);
    WinsockGuard wsa;
    const bool fala = modo == "voz", envia = modo == "tela-envia", assiste = modo == "tela-assiste";
    const bool bandeja = modo == "bandeja", em_call = fala || envia || assiste;
    if (envia) ScreenCapture::UseSyntheticSourceForTests(true);
    if (fala) AudioEngine::UseTestVoiceForTests(true); // fala de verdade, sem depender do microfone do PC
    Alvo alvo;
    if (!alvo.Cria(true)) {
        std::printf("ERRO sem placa de vídeo\n");
        return 1;
    }
    SessaoParada s(alvo, [&](UiVitrine& v) {
        v.de_verdade = true;
        ClientCore& c = v.core;
        c.config_.username = nome;
        c.config_.audio.master_output_volume = c.config_.audio.call_sounds_volume = 0.0f; // ninguém escuta o teste
        if (fala) c.config_.audio.dsp.use_push_to_talk = true;
        c.authenticated_ = true; // sem conta não há reconexão automática
        // O que o Initialize faz, menos ler a conta de quem usa o PC, registrar o gabcord:// e procurar o servidor oficial.
        // config_loaded_ fica falso de propósito: com ele o convite seria trocado pelo do servidor oficial.
        c.InitExtras();
        c.audio_.Start(c.config_.audio, [&c](const uint8_t* opus, size_t len, uint32_t seq, bool speaking) {
            c.SendVoiceFrame(opus, len, seq, speaking);
        });
        c.StartVideoDecodeThread();
    });
    UiVitrine& v = *s.v;
    ClientCore& c = v.core;
    if (fala) {
        global_keys::SetActiveForTest(true);
        global_keys::InjectForTest(c.config_.audio.ptt_virtual_key, true);
    }
    std::atomic<bool> fim{false};
    std::atomic<HWND> caixa_fim{nullptr};
    std::thread leitor([&] {
        char l[64];
        while (std::fgets(l, sizeof(l), stdin)) {
            if (std::string(l).rfind("fim", 0) == 0) break;
        }
        fim = true;
        if (HWND h = caixa_fim.load()) PostMessageW(h, WM_NULL, 0, 0); // acorda o laço, que não fica olhando
    });
    leitor.detach();

    // O laço do client_main.cpp, sem a janela de verdade: o ClientCore acorda a interface por uma mensagem, a ronda do
    // TickUi e o ritmo dos quadros são os mesmos, e a espera é a mesma (sem o teto de 10 ms do Laco dos outros testes)
    constexpr UINT kAcorda = WM_APP + 102;
    const HWND caixa = CreateWindowExW(0, L"STATIC", L"", 0, 0, 0, 0, 0, HWND_MESSAGE, nullptr, GetModuleHandleW(nullptr), nullptr);
    c.SetUiWakeWindow(caixa, kAcorda);
    caixa_fim = caixa;
    uint32_t ultimo_tick = NowSteadyMs();
    bool mudou = false;
    int n_acorda = 0, n_outras = 0, n_ticks = 0; // por que o laço acordou (sai na linha FIM)
    const auto passa = [&](uint32_t ms) {
        const uint32_t ini = NowSteadyMs();
        while (NowSteadyMs() - ini < ms && !fim) {
            MSG m;
            while (PeekMessageW(&m, nullptr, 0, 0, PM_REMOVE)) {
                if (m.message != kAcorda) ++n_outras;
                if (m.message == kAcorda) {
                    ++n_acorda;
                    mudou = true;
                    c.ClearUiWakePending();
                }
            }
            const bool conectado = c.GetSnapshotPtr()->conn_state == ConnectionState::Connected;
            const uint32_t tick_ms = UiTickMs(c.active_voice_channel_id_ != 0, !conectado); // atalhos pelo Raw Input
            const uint32_t agora = NowSteadyMs();
            const uint32_t desde = agora - ultimo_tick;
            const uint32_t falta_tick = desde >= tick_ms ? 1u : tick_ms - desde;
            const uint32_t resto = ms - std::min(ms, agora - ini);
            if (bandeja) { // escondida: só a ronda do TickUi, ou na hora quando o estado muda
                if (mudou || desde + 16u >= tick_ms) {
                    mudou = false;
                    ultimo_tick = NowSteadyMs();
                    c.TickUi();
                    ++n_ticks;
                    continue;
                }
                MsgWaitForMultipleObjects(0, nullptr, FALSE, std::min(falta_tick, resto), QS_ALLINPUT);
                continue;
            }
            FramePace p;
            p.changed = v.ui.HasUndrawnChange();
            p.video = v.ui.WantsHighFps();
            p.animating = v.ui.WantsActiveAnimation();
            p.fluid = v.ui.WantsFluidMotion();
            p.game_open = c.GameIsOpen();
            p.due_in_ms = v.ui.MsUntilRedrawDue();
            p.focused = assiste;
            p.low_power = c.ModoLeveAtivo(p.focused);
            p.since_input_ms = 60000;
            p.since_draw_ms = agora - s.ultimo_quadro;
            const uint32_t espera = MsUntilNextFrame(p);
            if (espera == 0) {
                s.Desenha(); // o Render também faz a ronda do TickUi
                ultimo_tick = NowSteadyMs();
                mudou = false;
                continue;
            }
            if (desde >= tick_ms) {
                ultimo_tick = NowSteadyMs();
                mudou = false;
                c.TickUi();
                ++n_ticks;
                continue;
            }
            HANDLE vev = p.video ? c.VideoFrameEvent() : nullptr;
            const DWORD wr = MsgWaitForMultipleObjects(vev ? 1u : 0u, vev ? &vev : nullptr, FALSE,
                                                       std::min({espera, falta_tick, resto}), QS_ALLINPUT);
            if (vev && wr == WAIT_OBJECT_0) {
                s.Desenha(); // quadro novo da transmissão sai na hora
                ultimo_tick = NowSteadyMs();
            }
        }
    };
    const auto ate = [&](auto pred, uint32_t ms) {
        const uint32_t ini = NowSteadyMs();
        while (!pred()) {
            if (NowSteadyMs() - ini > ms || fim) return false;
            passa(20);
        }
        return true;
    };
    InviteLinkData d;
    d.custom_host = "127.0.0.2"; // o repassador do --medidas, que conta os bytes
    d.port = porta;
    d.server_name = "Medidas";
    c.JoinByInviteLink(EncodeInviteLink(d));
    bool ok = ate([&] {
        const auto r = c.GetSnapshotPtr();
        return r->conn_state == ConnectionState::Connected && !r->guilds.empty();
    }, 20000);
    uint64_t gid = 0, voz = 0;
    if (ok && em_call) {
        const auto r = c.GetSnapshotPtr();
        gid = r->guilds[0].id;
        for (const auto& ch : r->guilds[0].channels) {
            if (ch.type == ChannelType::Voice && voz == 0) voz = ch.id;
        }
        c.SetMuted(!fala);
        c.JoinVoiceChannel(gid, voz);
        ok = ate([&] {
            const auto r2 = c.GetSnapshotPtr();
            int n = 0;
            for (const auto& p : r2->peers) n += p.voice_channel_id == voz ? 1 : 0;
            return r2->active_voice_channel_id == voz && n >= na_call;
        }, 30000);
    }
    if (ok && envia) {
        StreamSettings st; // padrão do app: 1080p, 60 fps, 8 Mbps
        st.local_preview = false;
        st.capture_system_audio = false; // o som do PC de quem roda o teste não entra
        std::string why;
        ok = c.StartScreenShare(st, &why);
        if (!ok) std::printf("ERRO transmissão: %s\n", why.c_str());
    }
    if (ok && assiste) {
        uint32_t quem = 0;
        ok = ate([&] {
            for (const auto& p : c.GetSnapshotPtr()->peers) {
                if (p.streaming) quem = p.id;
            }
            return quem != 0;
        }, 30000);
        v.ui.viewing_voice_stage_ = true;
        c.SetStreamVideoVisible(true);
        c.WatchStream(quem);
        ok = ok && ate([&] { return v.ui.nv12_renderer_.Width() > 0 && v.ui.WantsHighFps(); }, 30000);
    }
    if (bandeja) { // o que o client_main faz ao ir para a bandeja
        v.ui.OnEnterBackground();
        IDXGIDevice3* dxgi3 = nullptr;
        if (SUCCEEDED(alvo.dev->QueryInterface(__uuidof(IDXGIDevice3), reinterpret_cast<void**>(&dxgi3))) && dxgi3) {
            dxgi3->Trim();
            dxgi3->Release();
        }
        SetProcessWorkingSetSizeEx(GetCurrentProcess(), static_cast<SIZE_T>(-1), static_cast<SIZE_T>(-1), 0);
        c.SetWindowVisible(false);
    }
    ApplyPowerMode(em_call ? PowerMode::Call : bandeja ? PowerMode::Economy : PowerMode::Normal);
    std::printf("%s\n", ok ? "PRONTO" : "ERRO não chegou no estado pedido");
    if (!ok) std::printf("  estado: %s\n", c.GetSnapshotPtr()->status_message.c_str());

    if (std::getenv("GABCORD_MEDIDAS_MEMORIA")) {
        std::thread([] {
            Sleep(6000);
            MostraMemoriaPrivada();
            const ImGuiIO& io = ImGui::GetIO();
            std::printf("MEMORIA atlas das letras %dx%d (%.1f MB por byte de ponto), RGBA na RAM: %s\n", io.Fonts->TexWidth,
                        io.Fonts->TexHeight, io.Fonts->TexWidth * io.Fonts->TexHeight / 1048576.0,
                        io.Fonts->TexPixelsRGBA32 ? "sim" : "não");
        }).detach();
    }
    if (std::getenv("GABCORD_MEDIDAS_PILHAS")) {
        std::thread([] {
            Sleep(8000);
            MostraPilhasDasThreadsQueMaisAcordam(10);
        }).detach();
        // E quanto custa uma ronda do TickUi e um quadro em trocas de contexto da thread da interface
        const unsigned long t0 = TrocasDaThreadAtual();
        for (int i = 0; i < 200; ++i) c.TickUi();
        const unsigned long t1 = TrocasDaThreadAtual();
        unsigned long t2 = t1;
        if (!bandeja) {
            for (int i = 0; i < 50; ++i) s.Desenha();
            t2 = TrocasDaThreadAtual();
        }
        std::printf("  | TROCAS por TickUi %.2f, por quadro %.2f\n", (t1 - t0) / 200.0, bandeja ? 0.0 : (t2 - t1) / 50.0);
    }
    const uint32_t ini = NowSteadyMs();
    const int q0 = s.quadros;
    bool foto_solta = false;
    while (!fim) {
        // O laço só volta aqui para a tecla do "jogo" (modo voz) e para a hora da bandeja: sem acordar à toa, que
        // isso entraria na conta do app
        passa(fala ? 250u : 5000u);
        if (fala) { // o "jogo" não solta a tecla: renova antes de o app achar que ela ficou presa
            global_keys::InjectForTest(c.config_.audio.ptt_virtual_key, false);
            global_keys::InjectForTest(c.config_.audio.ptt_virtual_key, true);
        }
        if (bandeja && !foto_solta && NowSteadyMs() - ini >= 60000u) {
            foto_solta = true;
            v.ui.OnLongBackground();
        }
    }
    const auto tv = c.GetVideoTelemetry();
    std::printf("FIM quadros=%d segundos=%.1f decode_fps=%.1f encode_fps=%.1f tx=%.2f rx=%.2f avisos=%d outras=%d rondas=%d\n",
                s.quadros - q0, (NowSteadyMs() - ini) / 1000.0, tv.decode_fps, tv.encode_fps, tv.tx_bitrate_mbps,
                tv.rx_bitrate_mbps, n_acorda, n_outras, n_ticks);
    std::fflush(stdout);
    TerminateProcess(GetCurrentProcess(), 0); // sem esperar a despedida: quem mede já terminou
    return 0;
}

std::vector<UiVitrine::Cena> UiVitrine::Cenas() {
    std::vector<Cena> cs;
    const auto logado = [](UiVitrine& v) { v.MontaLogado(); };
    const auto em_call = [](UiVitrine& v) {
        v.MontaLogado();
        v.EntraNaCall(true);
    };
    const auto abre = [](bool AppUI::*campo) {
        return [campo](UiVitrine& v, int q) {
            if (q == 2) v.ui.*campo = true;
        };
    };

    cs.push_back({"login", [](UiVitrine&) {}, nullptr});
    cs.push_back({"login-cadastro", [](UiVitrine& v) { v.ui.auth_mode_ = 1; }, nullptr});
    cs.push_back({"login-cadastro-baixo", [](UiVitrine& v) {
        v.ui.auth_mode_ = 1;
        v.core.auth_feedback_msg_ = "Este e-mail já tem uma conta. Entre com ela ou use outro e-mail.";
        v.core.auth_feedback_is_error_ = true;
    }, nullptr, 840.0f, 460.0f});
    cs.push_back({"login-codigo", [](UiVitrine& v) {
        v.core.auth_needs_verification_ = true;
        v.core.auth_pending_email_ = "voce@exemplo.com";
    }, nullptr});
    cs.push_back({"conectando", [](UiVitrine& v) {
        v.MontaLogado();
        v.core.guilds_.clear();
        v.core.conn_state_ = ConnectionState::Connecting;
        v.core.status_message_ = "Restaurando conexão...";
    }, nullptr});
    cs.push_back({"chat", logado, nullptr});
    const auto longo = [](UiVitrine& v) {
        v.MontaLogado();
        v.CanalLongo();
    };
    cs.push_back({"chat-longo", longo, nullptr});
    cs.push_back({"chat-longo-meio", longo, [](UiVitrine& v, int q) {
        if (q == 4) v.ui.jump_to_msg_id_ = 201003;
    }});
    cs.push_back({"chat-busca", longo, [](UiVitrine& v, int q) {
        if (q != 2) return;
        v.ui.show_chat_search_ = true;
        std::snprintf(v.ui.buf_chat_search_, sizeof(v.ui.buf_chat_search_), "patch");
    }});
    cs.push_back({"chat-topo", longo, [](UiVitrine& v, int q) {
        if (q == 3) v.ui.jump_to_msg_id_ = v.core.messages_[kCanalGeral].front().id;
    }});
    cs.push_back({"chat-data", logado, [](UiVitrine& v, int q) {
        if (q == 3) v.ui.jump_to_msg_id_ = v.core.messages_[kCanalGeral].back().id - 5;
        Mouse(472.0f, 555.0f);
    }});
    cs.push_back({"chat-selecao", logado, [](UiVitrine& v, int q) {
        if (q == 3) v.ui.jump_to_msg_id_ = v.core.messages_[kCanalGeral].back().id - 5; // "olha o print", logo acima da foto
        Mouse(q < 8 ? 440.0f : 500.0f, 300.0f);
        if (q == 7) ImGui::GetIO().AddMouseButtonEvent(0, true);
    }});
    cs.push_back({"chat-foto-menu", logado, [](UiVitrine& v, int q) {
        if (q == 3) v.ui.jump_to_msg_id_ = v.core.messages_[kCanalGeral].back().id - 5;
        Mouse(600.0f, 420.0f);
        if (q == 7 || q == 8) ImGui::GetIO().AddMouseButtonEvent(1, q == 7);
    }});
    cs.push_back({"canal-vazio", [logado](UiVitrine& v) {
        logado(v);
        v.core.messages_[kCanalGeral].clear();
        v.core.cached_channel_msgs_.clear();
    }, nullptr});
    cs.push_back({"canal-carregando", [logado](UiVitrine& v) {
        logado(v);
        v.core.messages_.erase(kCanalGeral);
        v.core.cached_channel_msgs_.clear();
    }, nullptr});
    // Resultado da busca com o mouse em cima, e a conversa depois de "Ver na conversa"
    cs.push_back({"chat-busca-mouse", longo, [](UiVitrine& v, int q) {
        if (q == 2) {
            v.ui.show_chat_search_ = true;
            std::snprintf(v.ui.buf_chat_search_, sizeof(v.ui.buf_chat_search_), "de:luna patch");
        }
        Mouse(600.0f, 390.0f);
    }});
    cs.push_back({"chat-busca-ir", longo, [](UiVitrine& v, int q) {
        if (q == 2) {
            v.ui.show_chat_search_ = true;
            std::snprintf(v.ui.buf_chat_search_, sizeof(v.ui.buf_chat_search_), "patch");
        }
        if (q == 4) v.ui.jump_to_msg_id_ = v.core.messages_[kCanalGeral][40].id;
    }});
    const auto escreve = [](const char* texto) {
        return [texto](UiVitrine& v, int q) {
            if (q != 3) return;
            v.ui.SetComposerText(texto);
            v.ui.focus_chat_input_ = true;
        };
    };
    cs.push_back({"chat-formatacao", [logado](UiVitrine& v) { logado(v); v.Formatacao(); }, nullptr});
    cs.push_back({"chat-texto-comprido", logado, escreve(
        "essa mensagem de uma linha só é bem mais comprida do que o campo, então o pedaço final dela precisa continuar "
        "aparecendo enquanto se digita: FIM")});
    cs.push_back({"chat-emoji-nome", logado, escreve("que jogada :co")});
    cs.push_back({"chat-tres-linhas", logado, escreve("primeira linha\nsegunda linha\nterceira linha")});
    cs.push_back({"chat-mencao", logado, escreve("fala aí @n")});
    cs.push_back({"chat-comandos", logado, escreve("/p")});
    cs.push_back({"chat-formatar", logado, [](UiVitrine&, int q) {
        Mouse(442.0f, 742.0f);
        if (q == 4 || q == 5) ImGui::GetIO().AddMouseButtonEvent(0, q == 4);
    }});
    cs.push_back({"chat-envios", [](UiVitrine& v) {
                      v.MontaLogado();
                      const auto tr = [&v](const char* nome, const char* erro, bool fila, uint64_t feito, uint64_t total) {
                          auto t = std::make_shared<ClientCore::ActiveTransfer>();
                          t->info.transfer_id = nome;
                          t->info.filename = nome;
                          t->info.channel_id = kCanalGeral;
                          t->info.failed = erro[0] != 0;
                          t->info.error = erro;
                          t->info.active = !t->info.failed;
                          t->info.queued = fila;
                          t->info.bytes_done = feito;
                          t->info.total_bytes = total;
                          t->info.speed_mbps = 3.4f;
                          t->done.store(t->info.failed);
                          v.core.file_transfers_.push_back(t);
                      };
                      tr("planilha.xlsx", "planilha.xlsx está aberto em outro programa. Feche e tente de novo.", false, 0, 80000);
                      tr("clipe da final.mp4", "", false, 31000000, 72000000);
                      tr("print (12).png", "", true, 0, 1800000);
                      tr("print (13).png", "", true, 0, 1800000);
                      tr("print (14).png", "", true, 0, 1800000);
                      v.core.has_file_transfers_.store(true);
                  }});
    cs.push_back({"chat-audio", [](UiVitrine& v) { // ouvindo, por baixar e num formato que o app não abre
                      v.MontaLogado();
                      std::vector<float> pcm(48000 * 14);
                      for (size_t i = 0; i < pcm.size(); ++i) {
                          const float t = static_cast<float>(i) / 48000.0f;
                          pcm[i] = 0.4f * std::fabs(std::sin(t * 2.1f) * std::sin(t * 0.7f)) * std::sin(t * 1400.0f);
                      }
                      std::vector<uint8_t> wav;
                      EncodeVoiceNoteWav24k(pcm.data(), pcm.size(), wav);
                      const auto msg = [&v](uint64_t id, const char* arq, const std::vector<uint8_t>* dados) {
                          auto& ms = v.core.messages_[kCanalGeral];
                          ChatMessage m = ms.back();
                          m.id = ms.back().id + 1;
                          m.author_account_id = v.core.peers_[id].account_id;
                          m.author_name = v.core.peers_[id].username;
                          m.content.clear();
                          m.attachments.clear();
                          ChatAttachment a;
                          a.file_id = arq;
                          a.filename = arq;
                          a.size_bytes = 672044;
                          m.attachments = {a};
                          if (dados) {
                              const std::string p = GetAppDataDirUtf8() + "\\" + arq;
                              std::ofstream(PathFromUtf8(p), std::ios::binary).write(reinterpret_cast<const char*>(dados->data()), static_cast<std::streamsize>(dados->size()));
                              v.core.downloaded_files_[arq] = p;
                              v.core.has_downloaded_files_.store(true);
                          }
                          ms.push_back(m);
                      };
                      const std::vector<uint8_t> ruim(200, 7);
                      msg(1, "audio_ok.wav", &wav);
                      msg(3, "audio_nuvem.wav", nullptr);
                      msg(4, "audio_ruim.wav", &ruim);
                      msg(2, "forró da firma (ao vivo no sítio do Zé).mp3", &wav);
                      msg(5, "podcast.mp3", nullptr);
                      v.core.cached_channel_msgs_.clear();
                      v.core.BumpStateVersion();
                  }});
    cs.push_back({"chat-anexos", [](UiVitrine& v) {
                      v.MontaLogado();
                      const std::string foto = GetAppDataDirUtf8() + "\\print do jogo.png";
                      for (const auto& [h, b] : v.core.media_bytes_) {
                          if (b.size() < 20000) continue;
                          std::ofstream(PathFromUtf8(foto), std::ios::binary).write(reinterpret_cast<const char*>(b.data()), static_cast<std::streamsize>(b.size()));
                          break;
                      }
                      v.ui.pending_files_ = {{kCanalGeral, foto, "print do jogo.png", 481000, true},
                                             {kCanalGeral, "C:\\x", "trabalho de redes versão final (2).docx", 2400000, false},
                                             {kCanalGeral, "C:\\y", "clipe.mp4", 91000000, false}};
                  }});
    // "Abrir" num programa baixado pergunta antes (o arquivo é de mentira e ninguém confirma)
    cs.push_back({"chat-programa", [](UiVitrine& v) {
                      v.MontaLogado();
                      const std::string exe = GetAppDataDirUtf8() + "\\instalador.exe";
                      WriteFileAtomicUtf8(exe, "nada");
                      v.core.downloaded_files_["prog"] = exe;
                      v.core.has_downloaded_files_.store(true);
                      ChatMessage m = v.core.messages_[kCanalGeral].back();
                      ++m.id;
                      ChatAttachment a;
                      a.file_id = "prog";
                      a.filename = "instalador do mod de textura.exe";
                      a.size_bytes = 48200000;
                      m.attachments = {a};
                      v.core.messages_[kCanalGeral].push_back(m);
                  }, [](UiVitrine& v, int q) {
                      if (q == 8) v.ui.OpenChatFile(v.core.messages_[kCanalGeral].back().attachments[0]);
                  }});
    cs.push_back({"chat-texto", [](UiVitrine& v) {
                      v.MontaLogado();
                      const std::string cfg = GetAppDataDirUtf8() + "\\autoexec.cfg";
                      std::string txt = "// autoexec do Zé, atualizado para a temporada\nbind \"mouse4\" \"+jumpthrow\"\nsensitivity 1.2\n"
                                        "cl_crosshairgap -3; cl_crosshairsize 2; cl_crosshairthickness 0.5; cl_crosshaircolor 1; cl_crosshairdot 0\n";
                      for (int i = 0; i < 30; ++i) txt += "alias \"passo" + std::to_string(i) + "\" \"say pronto\"\n";
                      WriteFileAtomicUtf8(cfg, txt);
                      v.core.downloaded_files_["cfg"] = cfg;
                      v.core.has_downloaded_files_.store(true);
                      ChatMessage m = v.core.messages_[kCanalGeral].back();
                      ChatAttachment a;
                      a.file_id = "cfg";
                      a.filename = "autoexec.cfg";
                      a.size_bytes = txt.size();
                      ++m.id;
                      m.content = "meu autoexec, pode copiar";
                      m.attachments = {a};
                      v.core.messages_[kCanalGeral].push_back(m);
                  }, [](UiVitrine& v, int q) {
                      if (q == 6) v.ui.ToggleTextPreview(v.core.messages_[kCanalGeral].back().attachments[0]);
                  }});
    cs.push_back({"chat-foto-mouse", logado, [](UiVitrine& v, int q) {
        if (q == 3) v.ui.jump_to_msg_id_ = v.core.messages_[kCanalGeral].back().id - 5; // a da foto
        Mouse(600.0f, 420.0f);
    }});
    // Seta para baixo duas vezes e Enter: o nome escolhido entra no texto e nada é enviado
    cs.push_back({"chat-mencao-teclado", logado, [](UiVitrine& v, int q) {
        if (q == 3) {
            v.ui.SetComposerText("fala aí @n");
            v.ui.focus_chat_input_ = true;
        }
        ImGuiIO& io = ImGui::GetIO();
        if (q == 8 || q == 10) io.AddKeyEvent(ImGuiKey_DownArrow, true);
        if (q == 9 || q == 11) io.AddKeyEvent(ImGuiKey_DownArrow, false);
        if (q == 12) io.AddKeyEvent(ImGuiKey_Enter, true);
        if (q == 13) io.AddKeyEvent(ImGuiKey_Enter, false);
    }});
    // No fim do canal: a foto da última mensagem chega depois e alguém começa a digitar. O fim tem de continuar à vista
    cs.push_back({"chat-fim-cresce", [](UiVitrine& v) {
        v.MontaLogado();
        ChatMessage m = v.core.messages_[kCanalGeral].back();
        ++m.id;
        ChatAttachment a;
        a.file_id = "tarde";
        a.filename = "chegou-depois.png";
        a.size_bytes = 512000;
        a.mime_type = "image/png";
        a.is_image = true;
        a.thumb_hash = ComputeMediaHashHex(FotoTardia().data(), FotoTardia().size());
        m.attachments.push_back(a);
        v.core.messages_[kCanalGeral].push_back(m);
    }, [](UiVitrine& v, int q) {
        if (q == 10) v.GuardaFoto(FotoTardia());
        if (q != 15) return;
        v.core.typing_state_[kCanalGeral].push_back({12, "Bia", NowSteadyMs() + 0x0FFFFFFFu});
        v.core.BumpStateVersion();
    }});
    cs.push_back({"chat-digitando", [](UiVitrine& v) {
        v.MontaLogado();
        v.core.typing_state_[kCanalGeral].push_back({12, "Bia", NowSteadyMs() + 0x0FFFFFFFu});
    }, nullptr});
    cs.push_back({"chat-call", em_call, nullptr});
    cs.push_back({"chat-call-silencio", [](UiVitrine& v) {
        v.MontaLogado();
        v.EntraNaCall(true);
        v.NinguemFala();
    }, nullptr});
    cs.push_back({"chat-janela-pequena", em_call, nullptr, 840.0f, 560.0f});
    cs.push_back({"gabbot-card", em_call, nullptr, 1320.0f, 1180.0f}); // janela alta: o card do GABBOT na lista da call
    cs.push_back({"chat-dica", logado, [](UiVitrine&, int) { Mouse(38.0f, 112.0f); }});
    cs.push_back({"call", em_call, [](UiVitrine& v, int) { v.ui.viewing_voice_stage_ = true; }});
    cs.push_back({"call-cameras", [](UiVitrine& v) {
        v.MontaLogado();
        v.EntraNaCall(false);
        v.LigaCameras();
    }, [](UiVitrine& v, int q) {
        v.ui.viewing_voice_stage_ = true;
        if (q > 0 && q < 3) v.QuadrosDeCamera();
    }});
    cs.push_back({"call-tela", [](UiVitrine& v) {
        v.MontaLogado();
        v.EntraNaCall(false);
        v.AssisteTela();
    }, [](UiVitrine& v, int q) {
        v.ui.viewing_voice_stage_ = true;
        if (q > 0 && q < 3) v.QuadroDeTela();
    }});
    cs.push_back({"transmitindo", [](UiVitrine& v) {
        v.MontaLogado();
        v.EntraNaCall(false);
        v.core.streaming_active_.store(true);
        v.core.local_preview_enabled_.store(true);
    }, [](UiVitrine& v, int q) {
        v.ui.viewing_voice_stage_ = true;
        if (q > 0 && q < 3) v.QuadroDeTela();
    }});
    cs.push_back({"call-tela-cheia", [](UiVitrine& v) {
        v.MontaLogado();
        v.EntraNaCall(false);
        v.AssisteTela();
    }, [](UiVitrine& v, int q) {
        v.ui.viewing_voice_stage_ = true;
        if (q == 2) v.ui.stream_theatre_mode_ = true;
        if (q > 0 && q < 4) v.QuadroDeTela();
    }});
    cs.push_back({"chamado-pra-call", [](UiVitrine& v) {
        v.MontaLogado();
        ClientCore::CallInvite ci;
        ci.guild_id = 1;
        ci.channel_id = 987654;
        ci.from_name = "Tonho do Acordeão Comprido Demais Para Caber Em Qualquer Aviso do Mundo";
        ci.channel_name = "canal-com-um-nome-bem-comprido-para-testar-o-aviso";
        ci.guild_name = "GABCORD Squad";
        ci.until_ms = NowSteadyMs() + 60000;
        v.core.extras_call_invite_ = ci;
    }, nullptr, 840.0f, 560.0f});
    cs.push_back({"config-janela-pequena", [](UiVitrine& v) {
        v.MontaLogado();
        v.ui.settings_section_ = 1;
    }, [](UiVitrine& v, int q) {
        if (q == 0) v.ui.open_settings_modal_ = true;
    }, 840.0f, 420.0f});
    cs.push_back({"call-tela-estreita", [](UiVitrine& v) {
        v.MontaLogado();
        v.EntraNaCall(false);
        v.AssisteTela();
    }, [](UiVitrine& v, int q) {
        v.ui.viewing_voice_stage_ = true;
        if (q == 2) v.ui.sb_panel_open_ = true;
        if (q > 0 && q < 4) v.QuadroDeTela();
    }, 1010.0f, 620.0f});
    cs.push_back({"soundboard", em_call, [](UiVitrine& v, int q) {
        v.ui.viewing_voice_stage_ = true;
        if (q == 2) v.ui.sb_panel_open_ = true;
    }});
    cs.push_back({"soundboard-menu", em_call, [](UiVitrine& v, int q) { // clique direito num som: som de entrada
        v.ui.viewing_voice_stage_ = true;
        if (q == 2) v.ui.sb_panel_open_ = true;
        Mouse(918.0f, 360.0f);
        if (q == 5 || q == 6) ImGui::GetIO().AddMouseButtonEvent(1, q == 5);
    }});
    cs.push_back({"amigos", logado, [](UiVitrine& v, int) { v.ui.viewing_friends_ = true; }});
    cs.push_back({"amigos-muitos", logado, [](UiVitrine& v, int q) {
        v.ui.viewing_friends_ = true;
        v.ui.friends_tab_ = 1;
        if (q > 0) return;
        for (uint64_t i = 0; i < 14; ++i) {
            FriendEntry f;
            f.account_id = 9600 + i;
            f.handle = "amigo" + std::to_string(i);
            f.display_name = (i == 3 ? "Úrsula Antônia" : "Amigo " + std::to_string(i));
            f.accent_color = 0x5865F2;
            v.core.friends_.push_back(f);
            v.core.guilds_.front().bans.push_back({9800 + i, "fora" + std::to_string(i), i == 3 ? "Zé Ruído" : "Banido " + std::to_string(i), ""});
        }
        v.core.BumpStateVersion();
    }});
    cs.push_back({"amigos-menu", logado, [](UiVitrine& v, int q) { // clique direito num amigo
        v.ui.viewing_friends_ = true;
        Mouse(600.0f, 208.0f);
        if (q == 2 || q == 3) ImGui::GetIO().AddMouseButtonEvent(1, q == 2);
    }});
    cs.push_back({"canal-menu", logado, [](UiVitrine&, int q) { // clique direito num canal com mensagem não lida
        Mouse(200.0f, 251.0f);
        if (q == 2 || q == 3) ImGui::GetIO().AddMouseButtonEvent(1, q == 2);
    }});
    // Clique direito numa mensagem com link. Link de site que não existe (.invalid): nenhum clique de teste pode
    // abrir site de verdade. Sem link do YouTube, o menu não oferece o GABBOT
    cs.push_back({"chat-link-menu", [](UiVitrine& v) {
        v.MontaLogado();
        v.EntraNaCall(true);
        auto& ms = v.core.messages_[kCanalGeral];
        ChatMessage m = ms.back();
        m.id += 1;
        m.content = "ouve essa aqui https://exemplo.invalid/musica";
        ms.push_back(m);
        v.core.server_features_ = {kServerFeatureGabbot2};
        v.core.cached_channel_msgs_.clear();
    }, [](UiVitrine&, int q) {
        Mouse(560.0f, 680.0f);
        if (q == 4 || q == 5) ImGui::GetIO().AddMouseButtonEvent(1, q == 4);
    }});
    cs.push_back({"servidor-menu", logado, [](UiVitrine&, int q) { // clique direito no ícone do servidor
        Mouse(38.0f, 106.0f);
        if (q == 2 || q == 3) ImGui::GetIO().AddMouseButtonEvent(1, q == 2);
    }});
    cs.push_back({"amigos-busca", [logado](UiVitrine& v) {
        logado(v);
        for (const char* nome : {"Marília", "Otávio", "Mariana"}) {
            FriendEntry f;
            f.account_id = 9600 + v.core.friends_.size();
            f.handle = "amigo" + std::to_string(v.core.friends_.size());
            f.display_name = nome;
            v.core.friends_.push_back(f);
        }
        v.core.BumpStateVersion();
    }, [](UiVitrine& v, int) {
        v.ui.viewing_friends_ = true;
        v.ui.friends_tab_ = 1;
        std::snprintf(v.ui.buf_friend_search_, sizeof(v.ui.buf_friend_search_), "mari");
    }});
    cs.push_back({"amigos-pendentes", logado, [](UiVitrine& v, int) {
        v.ui.viewing_friends_ = true;
        v.ui.friends_tab_ = 2;
    }});
    cs.push_back({"perfil-pedido", logado, [](UiVitrine& v, int q) { // quem pediu amizade, com o cartão aberto
        if (q != 2) return;
        PeerInfo p{};
        p.account_id = 9500;
        p.handle = "novato";
        p.username = "Novato";
        v.ui.OpenProfilePopout(p, false, ImVec2(500.0f * s_escala, 200.0f * s_escala), false);
    }});
    const char* abas[] = {"config-voz", "config-perfil", "config-atalhos", "config-aparencia", "config-camera", "config-avisos"};
    for (int i = 0; i < 6; ++i) {
        cs.push_back({abas[i], logado, [i](UiVitrine& v, int q) {
            v.ui.settings_section_ = i;
            if (q == 2) v.ui.open_settings_modal_ = true;
        }});
    }
    cs.push_back({"convidar", logado, abre(&AppUI::open_invite_modal_)});
    cs.push_back({"criar-canal", logado, abre(&AppUI::open_channel_modal_)});
    cs.push_back({"editar-canal", logado, [](UiVitrine& v, int q) {
        if (q != 2) return;
        v.ui.edit_channel_id_ = kCanalGeral;
        std::snprintf(v.ui.buf_edit_ch_name_, sizeof(v.ui.buf_edit_ch_name_), "geral");
        v.ui.open_edit_channel_modal_ = true;
    }});
    cs.push_back({"cargos", logado, abre(&AppUI::open_roles_modal_)});
    cs.push_back({"compartilhar-tela", em_call, abre(&AppUI::open_share_modal_)});
    cs.push_back({"busca-rapida", logado, abre(&AppUI::open_quick_switcher_)});
    cs.push_back({"confirmacao", logado, [](UiVitrine& v, int q) {
        if (q == 2) {
            v.ui.RequestConfirm("Excluir canal", "Excluir o canal \"geral\" com todas as mensagens? Não dá para desfazer.",
                                "Excluir", []() {});
        }
    }});
    cs.push_back({"perfil", logado, [](UiVitrine& v, int q) {
        if (q == 2) v.ui.OpenProfilePopout(v.core.peers_[1], false, ImVec2(1000.0f * s_escala, 200.0f * s_escala), true);
    }});
    cs.push_back({"aviso", logado, [](UiVitrine& v, int) { v.ui.ShowToast("Link copiado!", ToastKind::Success, 2600); }});
    cs.push_back({"atualizacao", [](UiVitrine& v) {
        v.MontaLogado();
        v.core.update_version_ = "9.9.9";
        v.core.update_notes_ = "Correções e app mais leve.";
    }, nullptr});
    return cs;
}

namespace {

bool CenaPedida(const char* nome, const std::string& filtro) {
    return filtro.empty() || filtro == "todas" || std::string(nome).find(filtro) != std::string::npos;
}

// `filtro` aceita no fim "+" (nomes no tamanho máximo) e "-" (menor janela do app): "chat+", "chat-", "chat+-"
int SalvaTudo(const std::string& pasta, std::string filtro, const std::string& so_escala) {
    std::string extra;
    while (!filtro.empty() && (filtro.back() == '+' || filtro.back() == '-')) {
        extra.insert(0, 1, filtro.back());
        filtro.pop_back();
    }
    UiVitrine::Alvo alvo;
    if (!alvo.Cria()) {
        std::fprintf(stderr, "Sem D3D11.\n");
        return 1;
    }
    const std::filesystem::path dir = PathFromUtf8(pasta);
    std::error_code ec;
    std::filesystem::create_directories(dir, ec);
    int falhas = 0, feitas = 0;
    for (auto c : UiVitrine::Cenas()) {
        if (!CenaPedida(c.nome, filtro)) continue;
        if (extra.find('-') != std::string::npos) { c.w = 840; c.h = 560; }
        if (extra.find('+') != std::string::npos) c.monta = [m = c.monta](UiVitrine& v) { if (m) m(v); v.Estica(); };
        for (int e : {100, 125, 150}) {
            if (!so_escala.empty() && std::to_string(e) != so_escala) continue;
            const std::filesystem::path arq = dir / (c.nome + extra + "_" + std::to_string(e) + ".png");
            const bool ok = UiVitrine::Roda(alvo, c, static_cast<float>(e) / 100.0f, 0, nullptr, &arq);
            std::printf("  %s %s_%d.png\n", ok ? "[ok]   " : "[FALHA]", c.nome, e);
            ++feitas;
            if (!ok) ++falhas;
        }
    }
    std::printf("%d PNG(s), %d falha(s)\n", feitas, falhas);
    return feitas > 0 && falhas == 0 ? 0 : 1;
}

int Mede(const std::string& filtro, int quadros) {
    UiVitrine::Alvo alvo;
    if (!alvo.Cria()) {
        std::fprintf(stderr, "Sem D3D11.\n");
        return 1;
    }
    const auto cenas = UiVitrine::Cenas();
    UiVitrine::Roda(alvo, cenas.front(), 1.0f, 0, nullptr, nullptr); // aquecimento: shaders compilados fora da medida
    std::printf("%-20s %8s %8s %8s %8s %8s %8s %8s %8s  %s\n", "cena (100%)", "ui us", "min us", "envio us", "alocs", "KB",
                "vertices", "desenhos", "camadas", "redesenha sem parar?");
    UiVitrine::Medida ultima;
    for (const auto& c : cenas) {
        if (!CenaPedida(c.nome, filtro)) continue;
        UiVitrine::Medida m;
        if (!UiVitrine::Roda(alvo, c, 1.0f, quadros, &m, nullptr)) return 1;
        std::printf("%-20s %8.0f %8.0f %8.0f %8.1f %8.1f %8d %8d %8.2f  %s\n", c.nome, m.ui_us, m.ui_min_us, m.envio_us, m.allocs,
                    m.alloc_kb, m.vertices, m.desenhos, m.camadas, m.quer_video ? "vídeo" : (m.quer_animar ? "animação" : (m.nao_sossega ? "NÃO SOSSEGA" : "não")));
        ultima = m;
    }
    std::printf("Atlas de fontes: %dx%d (%.1f MB na placa de vídeo), montado em %.0f ms\n", ultima.atlas_w, ultima.atlas_h,
                ultima.atlas_w * ultima.atlas_h * 4 / 1048576.0, ultima.fontes_ms);
    return 0;
}

int Compara(const std::string& a, const std::string& b) {
    std::error_code ec;
    int comparados = 0, diferentes = 0;
    for (const auto& e : std::filesystem::directory_iterator(PathFromUtf8(a), ec)) {
        if (e.path().extension() != L".png") continue;
        uint32_t w1 = 0, h1 = 0, w2 = 0, h2 = 0;
        std::vector<uint8_t> p1, p2;
        if (!LePng(e.path(), w1, h1, p1) || !LePng(PathFromUtf8(b) / e.path().filename(), w2, h2, p2)) continue;
        ++comparados;
        const std::string nome = e.path().filename().string();
        if (w1 != w2 || h1 != h2) {
            ++diferentes;
            std::printf("  %-30s tamanho diferente\n", nome.c_str());
            continue;
        }
        size_t mudou = 0;
        int maior = 0;
        uint32_t x0 = w1, y0 = h1, x1 = 0, y1 = 0;
        for (size_t i = 0; i < p1.size(); i += 3) {
            int d = 0;
            for (size_t c = 0; c < 3; ++c) d = std::max(d, std::abs(static_cast<int>(p1[i + c]) - static_cast<int>(p2[i + c])));
            if (d <= 2) continue; // arredondamento da placa de vídeo
            maior = std::max(maior, d);
            ++mudou;
            const uint32_t x = static_cast<uint32_t>((i / 3) % w1), y = static_cast<uint32_t>((i / 3) / w1);
            x0 = std::min(x0, x);
            x1 = std::max(x1, x);
            y0 = std::min(y0, y);
            y1 = std::max(y1, y);
        }
        if (mudou > 0) {
            ++diferentes;
            std::printf("  %-30s %zu px mudaram (maior diferença %d de 255) entre (%u,%u) e (%u,%u)\n", nome.c_str(), mudou, maior,
                        x0, y0, x1, y1);
        }
    }
    std::printf("%d PNG(s) comparados, %d com diferença\n", comparados, diferentes);
    return comparados > 0 && diferentes == 0 ? 0 : 1;
}

} // namespace

} // namespace velox

static int ConfereLayoutDasCenas(const std::string& so_esta);
#include "ui_interacao.inl"
#include "ui_layout.inl"

// Todas as cenas em 100, 125 e 150%, no tamanho normal e na menor janela que o app aceita, com os nomes de exemplo e
// com tudo no tamanho máximo
static int ConfereLayoutDasCenas(const std::string& so_esta) {
    using namespace velox;
    UiVitrine::Alvo alvo;
    if (!alvo.Cria()) return 1;
    size_t total = 0;
    auto cenas = UiVitrine::Cenas();
    // Painéis e janelas que só aparecem depois de um ou mais cliques a partir de uma cena ("botão|botão")
    static const struct { const char *nome, *cena, *cliques; } kAbertas[] = {
        {"fixadas", "chat", "##hdr_pin"},
        {"arquivos", "chat", "##hdr_files"},
        {"busca-no-canal", "chat", "##hdr_srch"},
        {"ajuda-de-formatacao", "chat", "##fmt_help"},
        {"menu-do-servidor", "chat", "dir:##guild_icon"},
        {"menu-do-canal", "chat", "dir:##tch"},
        {"menu-da-call", "call", "dir:##vch"},
        {"menu-da-pessoa", "chat", "dir:##mem_btn"},
        {"menu-na-call", "call", "dir:##vp"},
        {"menu-do-status", "chat", "dir:##dock_self_prof"},
        {"menu-do-arquivo", "chat", "dir:##att_info"},
        {"meu-cartao", "chat", "##dock_self_prof"},
        {"criar-cargo", "cargos", "+ Criar cargo"},
        {"editar-cargo", "cargos", "##r_sel"},
        {"banidos", "cargos", "Banidos (1)"},
        {"atribuir-cargo", "perfil", "##add_role_pop"},
        {"adicionar-amigo", "amigos", "Adicionar amigo/+ Amigo"},
        {"amigos-todos", "amigos", "Todos"},
        {"compartilhar-avancado", "compartilhar-tela", ">  Opções avançadas (codec, bitrate, prévia)"},
        {"soundboard-adicionar", "soundboard", "+ Adicionar som"},
        {"dados-da-transmissao", "call-tela", "Dados##st_stats"},
        {"trocar-qualidade", "transmitindo", "##st_qual"},
        {"chat-ao-lado-da-call", "call", "##top_vchat"},
        {"chat-ao-lado-da-tela", "call-tela", "##top_vchat"},
    };
    std::vector<std::string> cliques(cenas.size());
    for (const auto& ab : kAbertas) {
        for (size_t i = 0; i < cliques.size(); ++i) {
            if (std::string(cenas[i].nome) != ab.cena || !cliques[i].empty()) continue;
            auto c = cenas[i];
            c.nome = ab.nome;
            cenas.push_back(c);
            cliques.push_back(ab.cliques);
            break;
        }
    }
    for (size_t i = 0; i < cenas.size(); ++i) {
        const auto& cena = cenas[i];
        if (!so_esta.empty() && so_esta != cena.nome) continue;
        for (const bool comprido : {false, true}) {
            for (const bool pequena : {false, true}) {
                auto c = cena;
                if (pequena) { c.w = 840; c.h = 560; }
                if (comprido) c.monta = [m = cena.monta](UiVitrine& v) { if (m) m(v); v.Estica(); };
                for (const int pct : {100, 125, 150}) {
                    std::vector<std::string> achados;
                    UiVitrine::ConfereLayout(alvo, c, static_cast<float>(pct) / 100.0f, achados, cliques[i]);
                    total += achados.size();
                    for (const auto& x : achados) {
                        std::printf("%s%s %.0fx%.0f %d%%: %s\n", c.nome, comprido ? " (nomes compridos)" : "", static_cast<double>(c.w),
                                    static_cast<double>(c.h), pct, x.c_str());
                    }
                }
            }
        }
    }
    std::printf("%zu problema(s) de layout\n", total);
    return static_cast<int>(total);
}

int RunUiVitrine(int argc, char** argv) {
    using namespace velox;
    SetConsoleOutputCP(CP_UTF8);
    const std::string modo = argv[1];
    const std::string p1 = argc >= 3 ? argv[2] : "";
    const std::string p2 = argc >= 4 ? argv[3] : "";
    const std::string p3 = argc >= 5 ? argv[4] : "";

    if (modo == "--ui-cenas") {
        for (const auto& c : UiVitrine::Cenas()) std::printf("%s\n", c.nome);
        return 0;
    }
    if (modo == "--ui-diff" && !p2.empty()) return Compara(p1, p2);

    // Pasta de dados própria e vazia: nada daqui encosta na configuração de quem usa o PC
    std::error_code ec;
    const std::filesystem::path dados = std::filesystem::temp_directory_path(ec) /
                                        ("gabcord-vitrine-" + std::to_string(GetCurrentProcessId()));
    const auto u8 = dados.u8string();
    SetAppDataDirForTests(std::string(u8.begin(), u8.end()));
    ImGui::SetAllocatorFunctions(ImGuiAlloc, ImGuiFree);

    int rc = 2;
    if (modo == "--ui-testes") {
        rc = UiVitrine::Testa();
    } else if (modo == "--ui-dia") {
        rc = UiVitrine::DiaDeUso(p1.empty() ? 300 : std::max(1, std::atoi(p1.c_str())));
    } else if (modo == "--ui-png" && !p1.empty()) {
        rc = SalvaTudo(p1, p2, p3);
    } else if (modo == "--ui-interacao") {
        rc = RunInterfaceTests(p1 == "rapido") == 0 ? 0 : 1;
    } else if (modo == "--ui-layout") {
        rc = ConfereLayoutDasCenas(p1) == 0 ? 0 : 1;
    } else if (modo == "--ui-itens") {
        rc = ListaItensDaCena(p1, p2);
    } else if (modo == "--ui-medidas-cliente" && argc >= 6) {
        rc = UiVitrine::ClienteMedido(static_cast<uint16_t>(std::atoi(p1.c_str())), p2, p3, std::atoi(argv[5]));
    } else if (modo == "--ui-bench") {
        rc = Mede(p1, p2.empty() ? 400 : std::max(10, std::atoi(p2.c_str())));
    } else {
        std::fprintf(stderr, "Use --ui-png <pasta> [cena] [100|125|150], --ui-bench [cena] [quadros], "
                             "--ui-diff <pastaA> <pastaB> ou --ui-cenas\n");
    }
    std::filesystem::remove_all(dados, ec);
    return rc;
}
