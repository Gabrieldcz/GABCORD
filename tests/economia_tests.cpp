// Economia do plano grátis: quantos pedidos o app faz ao Supabase num dia de uso, antes e depois dos cortes.
// Roda sozinho com --economia-only e junto com a suíte toda. Nenhum pedido sai para a internet: um Supabase de
// mentira responde com corpos do tamanho dos de verdade e conta tudo o que chega.
//
// O relógio é de mentira: 10 pessoas usam o app por 4 h, passo de 1 s. As decisões de quando pedir saem das
// mesmas funções que a thread da nuvem usa (client/cloud_poll_policy.hpp) e os pedidos são montados pelas
// funções de verdade (common/supabase_client.cpp). A regra "antes" é a da 1.9.1, escrita aqui à mão.

#include "rede_teste.hpp"

#include "client/cloud_poll_policy.hpp"
#include "client/window_cover.hpp"
#include "server/velox_server.hpp"
#include "common/protocol.hpp"
#include "common/supabase_client.hpp"
#include "common/types.hpp"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <filesystem>
#include <thread>
#include <cstdint>
#include <cstdio>
#include <ctime>
#include <map>
#include <set>
#include <string>
#include <vector>

using namespace velox;

namespace {

int g_eco_failures = 0;

#define ECHECK(cond, msg)                                         \
    do {                                                          \
        if (cond) {                                               \
            std::printf("  [PASS] %s\n", msg);                    \
        } else {                                                  \
            std::printf("  [FAIL] %s (%s:%d)\n", msg, __FILE__, __LINE__); \
            ++g_eco_failures;                                     \
        }                                                         \
    } while (0)

constexpr int kPessoas = 10;
constexpr uint32_t kHorasDeUso = 4;
// Cabeçalho de uma resposta do Supabase (Cloudflare + PostgREST), medido em respostas de verdade em 15/12
constexpr size_t kCabecalhoResposta = 700;

std::string UuidDe(int i) {
    char b[40];
    std::snprintf(b, sizeof(b), "00000000-0000-4000-8000-0000000000%02d", i);
    return b;
}

int PessoaDoUuid(const std::string& texto, size_t pos) {
    if (pos + 36 > texto.size()) return -1;
    return std::atoi(texto.substr(pos + 34, 2).c_str());
}

// Cada pessoa usa o app 4 h seguidas, uma começando 12 min depois da outra (o uso real é das 22h às 4h)
constexpr uint32_t kInicioEscalonadoSeg = 720;
constexpr uint32_t kNoiteSeg = kHorasDeUso * 3600u + (kPessoas - 1) * kInicioEscalonadoSeg;
bool UsandoOApp(int i, uint32_t seg) {
    const uint32_t ini = static_cast<uint32_t>(i) * kInicioEscalonadoSeg;
    return seg >= ini && seg < ini + kHorasDeUso * 3600u;
}
// O servidor reinicia uma vez no meio da noite (atualização) e fica 2 min fora: todos caem juntos
bool ServidorNoAr(uint32_t seg) { return !(seg >= 7200u && seg < 7320u); }

struct Contagem {
    std::map<std::string, uint32_t> pedidos;
    std::map<std::string, uint64_t> bytes;
    void Soma(const std::string& tipo, size_t corpo) {
        ++pedidos[tipo];
        bytes[tipo] += corpo + kCabecalhoResposta;
    }
    uint32_t TotalPedidos() const {
        uint32_t n = 0;
        for (const auto& [k, v] : pedidos) n += v;
        return n;
    }
    uint64_t TotalBytes() const {
        uint64_t n = 0;
        for (const auto& [k, v] : bytes) n += v;
        return n;
    }
};

// O Supabase de mentira. Responde como o de verdade para quem está pedindo agora (g_quem)
struct NuvemDeMentira {
    Contagem* conta = nullptr;
    int quem = 0;
    uint32_t agora_seg = 0;

    std::string LinhaPerfil(int i) const {
        // Quem está usando o app deu sinal agora há pouco; os outros, ontem
        const std::time_t visto = std::time(nullptr) - (UsandoOApp(i, agora_seg) ? 5 : 86400);
        std::tm g{};
        gmtime_s(&g, &visto);
        char quando[40];
        std::strftime(quando, sizeof(quando), "%Y-%m-%dT%H:%M:%S.123456+00:00", &g);
        char b[600];
        std::snprintf(b, sizeof(b),
                      R"({"id":"%s","handle":"jogador%02d","display_name":"Jogador %02d","accent_color":5793266,)"
                      R"("banner_color":5793266,"custom_status":"jogando","bio":"bio de exemplo com umas palavras a mais para ter o tamanho comum",)"
                      R"("avatar_hash":"4f308056a96d5e5df9824f308056a96d5e5df9824f308056a96d5e5df982aaaa","banner_hash":"",)"
                      R"("is_app_owner":false,"last_seen_at":"%s"})",
                      UuidDe(i).c_str(), i, i, quando);
        return b;
    }

    SupabaseMockReply Responde(const std::string& metodo, const std::string& p, const std::string&) {
        SupabaseMockReply r;
        r.status = 200;
        if (p.find("/auth/v1/token") != std::string::npos) {
            // Sessão nova: o JWT, o refresh e o objeto do usuário
            r.body = R"({"access_token":")" + std::string(1000, 'a') + R"(","token_type":"bearer","expires_in":3600,)"
                     R"("expires_at":1767000000,"refresh_token":"abcdefghijkl","user":{"id":")" + UuidDe(quem) +
                     R"(","aud":"authenticated","role":"authenticated","email":"x@y.com","email_confirmed_at":"2026-12-01T00:00:00Z",)" +
                     std::string(650, ' ') + "}}";
            conta->Soma("renovar login", r.body.size());
        } else if (metodo == "PATCH" && p.find("/profiles") != std::string::npos) {
            r.status = 204;
            conta->Soma("sinal de presença", 0);
        } else if (p.find("/friendships") != std::string::npos) {
            r.body = "[";
            for (int j = 0; j < kPessoas; ++j) {
                if (j == quem) continue;
                if (r.body.size() > 1) r.body += ",";
                r.body += R"({"requester_id":")" + UuidDe(std::min(j, quem)) + R"(","addressee_id":")" +
                          UuidDe(std::max(j, quem)) + R"(","status":"accepted"})";
            }
            r.body += "]";
            conta->Soma("amizades", r.body.size());
        } else if (p.find("last_seen_at=gte") != std::string::npos) {
            r.body = "[";
            for (size_t pos = p.find("00000000-0000"); pos != std::string::npos; pos = p.find("00000000-0000", pos + 36)) {
                const int j = PessoaDoUuid(p, pos);
                if (j >= 0 && UsandoOApp(j, agora_seg)) { // quem usa o app manda o sinal (antes) ou está no servidor
                    if (r.body.size() > 1) r.body += ",";
                    r.body += R"({"id":")" + UuidDe(j) + R"("})";
                }
            }
            r.body += "]";
            conta->Soma("quem está online", r.body.size());
        } else if (p.find("/profiles?id=in.") != std::string::npos) {
            r.body = "[";
            for (size_t pos = p.find("00000000-0000"); pos != std::string::npos; pos = p.find("00000000-0000", pos + 36)) {
                const int j = PessoaDoUuid(p, pos);
                if (j < 0) continue;
                if (r.body.size() > 1) r.body += ",";
                r.body += LinhaPerfil(j);
            }
            r.body += "]";
            conta->Soma("perfis dos amigos", r.body.size());
        } else if (p.find("/profiles?id=eq.") != std::string::npos) {
            r.body = "[" + LinhaPerfil(quem) + "]";
            conta->Soma("perfil próprio", r.body.size());
        } else {
            r.body = "[]";
            conta->Soma("outros", r.body.size());
        }
        return r;
    }
};

NuvemDeMentira g_nuvem;

enum class Regra { Antes, Depois };

// Como a pessoa usa o app num ciclo de 30 min: 15 min com a janela aberta lendo o chat ou na call, 3 min na aba
// Amigos e 12 min minimizado na bandeja (jogando). Cada pessoa começa num ponto diferente do ciclo.
struct Momento {
    bool janela = true;
    bool aba_amigos = false;
    bool no_servidor = true;
};

Momento MomentoDe(int pessoa, uint32_t seg) {
    Momento m;
    const uint32_t c = (seg + static_cast<uint32_t>(pessoa) * 170u) % 1800u;
    m.janela = c < 1080u;
    m.aba_amigos = c >= 900u && c < 1080u;
    m.no_servidor = ServidorNoAr(seg);
    return m;
}

struct Pessoa {
    int i = 0;
    std::string tok = "tok", uuid;
    SupabaseFriendsCache cache;
    uint32_t cache_virtual_ms = 0; // quando (no relógio de mentira) os perfis guardados foram baixados
    uint32_t prox_sinal_ms = 0;
    uint32_t ultima_consulta_ms = 0;
    uint32_t ultimo_detalhe_ms = 0;
    bool consultou = false;
    bool detalhou = false;
    uint32_t prox_renovacao_ms = 0;
    bool aberto = false;
};

Contagem SimulaDia(Regra regra) {
    Contagem conta;
    g_nuvem.conta = &conta;
    SetSupabaseMockForTests([](const std::string& m, const std::string& p, const std::string& b) {
        return g_nuvem.Responde(m, p, b);
    });
    AuthServerConfig cfg;
    std::vector<Pessoa> gente(kPessoas);
    for (int i = 0; i < kPessoas; ++i) {
        gente[i].i = i;
        gente[i].uuid = UuidDe(i);
    }
    for (uint32_t seg = 0; seg < kNoiteSeg; ++seg) {
        const uint32_t t = seg * 1000u;
        g_nuvem.agora_seg = seg;
        for (auto& p : gente) {
            g_nuvem.quem = p.i;
            if (!UsandoOApp(p.i, seg)) {
                p.aberto = false;
                continue;
            }
            if (!p.aberto) {
                // Abrir o app: renova a sessão e baixa o próprio perfil (igual nas duas regras)
                p.aberto = true;
                SupabaseRefreshSession(cfg, "r", true);
                p.prox_renovacao_ms = t + 2700u * 1000u;
                p.prox_sinal_ms = t;
                p.consultou = false;
                p.detalhou = false;
            }
            const Momento m = MomentoDe(p.i, seg);
            // Renovação do login a cada 45 min
            if (t >= p.prox_renovacao_ms) {
                SupabaseRefreshSession(cfg, "r", false);
                p.prox_renovacao_ms = t + 2700u * 1000u;
            }
            // Sinal "estou online"
            if (regra == Regra::Depois && !PresenceHeartbeatNeeded(false, m.no_servidor)) {
                p.prox_sinal_ms = t; // visto pelo servidor; ao cair, o primeiro sai na hora
            } else if (t >= p.prox_sinal_ms) {
                SupabaseSendPresenceHeartbeat(cfg, p.tok, p.uuid);
                p.prox_sinal_ms = t + (regra == Regra::Antes ? 70000u : PresenceHeartbeatDelayMs(true));
            }
            // Amigos
            const uint32_t intervalo = regra == Regra::Antes ? (!m.janela ? 180000u : (m.aba_amigos ? 20000u : 60000u))
                                                              : FriendsPollIntervalMs(m.janela, m.aba_amigos, m.no_servidor);
            const bool detalhe = regra == Regra::Depois && FriendsDetailsWanted(m.janela, m.aba_amigos);
            const bool detalhe_velho = detalhe && (!p.detalhou || t - p.ultimo_detalhe_ms >= intervalo);
            if (!p.consultou || t - p.ultima_consulta_ms >= intervalo || detalhe_velho) {
                // Os perfis guardados envelhecem no relógio de mentira
                if (p.cache.valid) p.cache.fetched_ms = NowSteadyMs() - (t - p.cache_virtual_ms);
                const uint32_t perfis_antes = conta.pedidos["perfis dos amigos"];
                if (regra == Regra::Antes) {
                    SupabaseFetchFriends(cfg, p.tok, p.uuid, &p.cache);
                } else {
                    SupabaseFriendsWant want;
                    want.online = detalhe;
                    want.profiles = detalhe;
                    // Conectado ao servidor, vê pela lista de lá quem também está
                    for (int j = 0; j < kPessoas && m.no_servidor; ++j) {
                        if (UsandoOApp(j, seg)) want.live_accounts.insert(UuidToAccountId(UuidDe(j)));
                    }
                    SupabaseFetchFriends(cfg, p.tok, p.uuid, &p.cache, &want);
                }
                if (conta.pedidos["perfis dos amigos"] != perfis_antes) p.cache_virtual_ms = t;
                p.ultima_consulta_ms = t;
                p.consultou = true;
                if (detalhe) {
                    p.ultimo_detalhe_ms = t;
                    p.detalhou = true;
                }
            }
        }
    }
    SetSupabaseMockForTests({});
    g_nuvem.conta = nullptr;
    return conta;
}

std::string Kb(uint64_t b) {
    char s[32];
    if (b >= 1024u * 1024u) std::snprintf(s, sizeof(s), "%.1f MB", b / (1024.0 * 1024.0));
    else std::snprintf(s, sizeof(s), "%.0f KB", b / 1024.0);
    return s;
}

void ImprimeTabela(const Contagem& antes, const Contagem& depois) {
    std::set<std::string> tipos;
    for (const auto& [k, v] : antes.pedidos) tipos.insert(k);
    for (const auto& [k, v] : depois.pedidos) tipos.insert(k);
    std::printf("\n  Dia de uso: %d pessoas, %u h cada, começando uma 12 min depois da outra\n", kPessoas, kHorasDeUso);
    std::printf("  | Tipo | Pedidos antes | Pedidos depois | Saída antes | Saída depois |\n");
    std::printf("  |---|---|---|---|---|\n");
    for (const auto& k : tipos) {
        const auto pa = antes.pedidos.count(k) ? antes.pedidos.at(k) : 0u;
        const auto pd = depois.pedidos.count(k) ? depois.pedidos.at(k) : 0u;
        const auto ba = antes.bytes.count(k) ? antes.bytes.at(k) : 0u;
        const auto bd = depois.bytes.count(k) ? depois.bytes.at(k) : 0u;
        std::printf("  | %s | %u | %u | %s | %s |\n", k.c_str(), pa, pd, Kb(ba).c_str(), Kb(bd).c_str());
    }
    std::printf("  | **Total** | **%u** | **%u** | **%s** | **%s** |\n\n", antes.TotalPedidos(), depois.TotalPedidos(),
                Kb(antes.TotalBytes()).c_str(), Kb(depois.TotalBytes()).c_str());
}

void TestDiaSimulado() {
    const Contagem antes = SimulaDia(Regra::Antes);
    const Contagem depois = SimulaDia(Regra::Depois);
    ImprimeTabela(antes, depois);
    ECHECK(antes.TotalPedidos() > 0 && depois.TotalPedidos() <= antes.TotalPedidos(),
           "Economia: o app novo não faz mais pedidos ao Supabase que o da 1.9.1 num dia de uso");
    ECHECK(depois.TotalBytes() <= antes.TotalBytes(), "Economia: nem baixa mais dados do Supabase");
}

// Aba Amigos fechada: só as amizades; o online e os perfis ficam como estavam até a aba abrir
void TestConsultaSemDetalhe() {
    Contagem conta;
    g_nuvem.conta = &conta;
    g_nuvem.quem = 0;
    g_nuvem.agora_seg = 7000; // todos usando o app
    SetSupabaseMockForTests([](const std::string& m, const std::string& p, const std::string& b) {
        return g_nuvem.Responde(m, p, b);
    });
    AuthServerConfig cfg;
    SupabaseFriendsCache cache;
    SupabaseFriendsResult r = SupabaseFetchFriends(cfg, "tok", UuidDe(0), &cache);
    const size_t online_antes = std::count_if(r.friends.begin(), r.friends.end(), [](const FriendEntry& f) { return f.online; });
    SupabaseFriendsWant fechada;
    fechada.online = false;
    fechada.profiles = false;
    g_nuvem.agora_seg = 99999; // agora ninguém mais está online
    r = SupabaseFetchFriends(cfg, "tok", UuidDe(0), &cache, &fechada);
    const size_t online_fechada = std::count_if(r.friends.begin(), r.friends.end(), [](const FriendEntry& f) { return f.online; });
    ECHECK(r.ok && r.friends.size() == kPessoas - 1 && conta.pedidos["amizades"] == 2 &&
               conta.pedidos["quem está online"] == 0 && conta.pedidos["perfis dos amigos"] == 1 &&
               online_fechada == online_antes && online_antes > 0,
           "Amigos com a aba fechada: um pedido só (as amizades), e o online fica como estava");
    cache.fetched_ms -= SupabaseFriendsCache::kProfilesMaxAgeMs + 1000u;
    r = SupabaseFetchFriends(cfg, "tok", UuidDe(0), &cache, &fechada);
    ECHECK(r.ok && conta.pedidos["perfis dos amigos"] == 1, "Amigos com a aba fechada: perfis de 10 min ainda servem");
    r = SupabaseFetchFriends(cfg, "tok", UuidDe(0), &cache);
    const size_t online_aberta = std::count_if(r.friends.begin(), r.friends.end(), [](const FriendEntry& f) { return f.online; });
    ECHECK(r.ok && conta.pedidos["perfis dos amigos"] == 2 && online_aberta == 0,
           "Amigos ao abrir a aba: perfis vencidos e quem está online vêm na hora");
    cache.fetched_ms -= SupabaseFriendsCache::kProfilesIdleMaxAgeMs + 1000u;
    r = SupabaseFetchFriends(cfg, "tok", UuidDe(0), &cache, &fechada);
    ECHECK(r.ok && conta.pedidos["perfis dos amigos"] == 3, "Amigos com a aba fechada: perfis de mais de 1 h são baixados de novo");
    SetSupabaseMockForTests({});
    g_nuvem.conta = nullptr;
}

// Aba aberta: amigo conectado no servidor conta como online sem perguntar; só os outros vão ao Supabase
void TestOnlineSoDeQuemNaoEstaNoServidor() {
    Contagem conta;
    g_nuvem.conta = &conta;
    g_nuvem.quem = 0;
    g_nuvem.agora_seg = 7000;
    std::string ultimo;
    static std::string* p_ultimo;
    p_ultimo = &ultimo;
    SetSupabaseMockForTests([](const std::string& m, const std::string& p, const std::string& b) {
        *p_ultimo = p;
        return g_nuvem.Responde(m, p, b);
    });
    AuthServerConfig cfg;
    SupabaseFriendsCache cache;
    SupabaseFetchFriends(cfg, "tok", UuidDe(0), &cache);
    SupabaseFriendsWant want;
    for (int j = 1; j <= 4; ++j) want.live_accounts.insert(UuidToAccountId(UuidDe(j)));
    SupabaseFriendsResult r = SupabaseFetchFriends(cfg, "tok", UuidDe(0), &cache, &want);
    const auto online = std::count_if(r.friends.begin(), r.friends.end(), [](const FriendEntry& f) { return f.online; });
    ECHECK(r.ok && online == kPessoas - 1 && conta.pedidos["quem está online"] == 1 &&
               ultimo.find(UuidDe(1)) == std::string::npos && ultimo.find(UuidDe(5)) != std::string::npos,
           "Amigos online: quem está no servidor não entra na pergunta ao Supabase");
    for (int j = 1; j < kPessoas; ++j) want.live_accounts.insert(UuidToAccountId(UuidDe(j)));
    r = SupabaseFetchFriends(cfg, "tok", UuidDe(0), &cache, &want);
    ECHECK(r.ok && conta.pedidos["quem está online"] == 1 && conta.pedidos["amizades"] == 3,
           "Amigos online: todos no servidor, nenhuma pergunta de quem está online");
    SetSupabaseMockForTests({});
    g_nuvem.conta = nullptr;
}

template <typename Pred>
bool EsperaAte(Pred pred, int timeout_ms) {
    const auto fim = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout_ms);
    while (std::chrono::steady_clock::now() < fim) {
        if (pred()) return true;
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    return pred();
}

SupabaseAuthResult ContaDaEconomia() {
    SupabaseAuthResult r;
    r.ok = true;
    r.user_uuid = UuidDe(0);
    r.display_name = r.handle = "economia";
    r.email = "economia@exemplo.com";
    r.access_token = "acesso-economia";
    r.refresh_token = "renova-economia";
    r.email_verified = true;
    return r;
}

// O app de verdade num servidor local: conectado, não manda o sinal "estou online"; caiu, manda na hora.
// Num servidor que não é o oficial (de um amigo), os amigos do oficial não me veem: o sinal continua
void TestSinalParadoNoServidor(bool oficial) {
    ClientCore::TreatServerAsOfficialForTests(oficial);
    std::atomic<int> sinais{0}, amizades{0};
    SetSupabaseMockForTests([&](const std::string& m, const std::string& p, const std::string&) {
        SupabaseMockReply r{200, "[]", 0};
        if (m == "PATCH" && p.find("/profiles") != std::string::npos) {
            ++sinais;
            r.status = 204;
            r.body.clear();
        } else if (p.find("/friendships") != std::string::npos) {
            ++amizades;
        } else if (p.find("/auth/v1/user") != std::string::npos) {
            r.status = 401; // o servidor de teste aceita convidados
        }
        return r;
    });
    const std::string arquivo = (std::filesystem::temp_directory_path() / "gabcord_economia_srv.json").string();
    std::error_code ec;
    std::filesystem::remove(arquivo, ec);
    {
        VeloxServer srv;
        srv.SetAllowGuestsForTesting(true);
        srv.SetSingleGuildMode(true);
        const bool subiu = srv.Start(0, arquivo, "Economia", 0x5865F2, true);
        ClientCore c;
        c.Config().username = "economia";
        if (subiu) c.ConnectAsync("127.0.0.1", srv.TcpPort(), "");
        const bool conectou = subiu && EsperaAte([&] { return c.GetSnapshotPtr()->conn_state == ConnectionState::Connected; }, 5000);
        RedeTeste::Entra(c, ContaDaEconomia());
        const bool rodou = EsperaAte([&] { return amizades.load() >= 1; }, 3000);
        std::this_thread::sleep_for(std::chrono::milliseconds(400));
        if (oficial) {
            ECHECK(conectou && rodou && sinais.load() == 0,
                   "Presença: conectado ao servidor oficial, o app não manda o sinal \"estou online\" ao Supabase");
            c.Disconnect();
            const bool voltou = EsperaAte([&] { return sinais.load() >= 1; }, 3000);
            ECHECK(voltou, "Presença: fora do servidor, o sinal volta na hora");
        } else {
            const bool mandou = EsperaAte([&] { return sinais.load() >= 1; }, 3000);
            ECHECK(conectou && mandou, "Presença: no servidor de um amigo o sinal continua (os amigos do oficial não me veem lá)");
        }
        c.Shutdown();
        srv.Stop();
    }
    SetSupabaseMockForTests({});
    ClientCore::TreatServerAsOfficialForTests(false);
    std::filesystem::remove(arquivo, ec);
    std::filesystem::remove(arquivo + ".accounts.json", ec);
}

// Ana manda um pedido de amizade para a Bia: o servidor avisa a Bia e ela vê o pedido na hora, mesmo com a
// consulta periódica agora a cada 5 min
void TestAvisoDeAmizadePeloServidor() {
    ClientCore::TreatServerAsOfficialForTests(true);
    const std::string A = UuidDe(1), B = UuidDe(2);
    std::atomic<int> verificados{0}, consultas_bia{0};
    std::atomic<bool> pedido{false};
    SetSupabaseMockForTests([&](const std::string& m, const std::string& p, const std::string&) {
        SupabaseMockReply r{200, "[]", 0};
        if (p.find("/auth/v1/user") != std::string::npos) {
            const std::string u = verificados++ == 0 ? A : B;
            r.body = R"({"id":")" + u + R"(","email":"p)" + u.substr(34) + R"(@exemplo.com",)"
                     R"("email_confirmed_at":"2026-12-01T00:00:00Z","user_metadata":{"handle":"p)" + u.substr(34) + R"("}})";
        } else if (p.find("find_profile_by_handle") != std::string::npos) {
            r.body = R"([{"id":")" + B + R"(","handle":"bia"}])";
        } else if (m == "POST" && p.find("/friendships") != std::string::npos) {
            pedido = true;
            r.status = 201;
            r.body.clear();
        } else if (m == "GET" && p.find("/friendships?or=") != std::string::npos) {
            if (p.find(B) != std::string::npos) ++consultas_bia;
            if (pedido) r.body = R"([{"requester_id":")" + A + R"(","addressee_id":")" + B + R"(","status":"pending"}])";
        } else if (p.find("/profiles?id=in.") != std::string::npos) {
            r.body = "[" + g_nuvem.LinhaPerfil(1) + "," + g_nuvem.LinhaPerfil(2) + "]";
        } else if (m == "PATCH") {
            r.status = 204;
            r.body.clear();
        }
        return r;
    });
    const std::string arquivo = (std::filesystem::temp_directory_path() / "gabcord_economia_aviso.json").string();
    std::error_code ec;
    std::filesystem::remove(arquivo, ec);
    {
        VeloxServer srv;
        srv.SetSingleGuildMode(true);
        const bool subiu = srv.Start(0, arquivo, "Economia", 0x5865F2, true);
        ClientCore ana, bia;
        auto entra = [&](ClientCore& c, const std::string& uuid, const char* assinatura) {
            SupabaseAuthResult r = ContaDaEconomia();
            r.user_uuid = uuid;
            r.handle = r.display_name = uuid == A ? "ana" : "bia";
            r.access_token = std::string("eyJhbGciOiJIUzI1NiJ9.eyJzdWIiOiJ4In0.") + assinatura; // JWT sem "exp"
            RedeTeste::Entra(c, r);
            if (subiu) c.ConnectAsync("127.0.0.1", srv.TcpPort(), "");
            return EsperaAte([&] { return c.GetSnapshotPtr()->conn_state == ConnectionState::Connected; }, 5000);
        };
        const bool conectaram = entra(ana, A, "YXNzaW5hdHVyYUFuYQ") && entra(bia, B, "YXNzaW5hdHVyYUJpYQ");
        std::this_thread::sleep_for(std::chrono::milliseconds(800)); // a primeira consulta da Bia já passou
        const bool vazio = bia.GetSnapshotPtr()->friend_requests.empty();
        // Controle: o pedido já está no Supabase, mas sem aviso a Bia só veria na consulta de 5 min
        pedido = true;
        std::this_thread::sleep_for(std::chrono::milliseconds(3000));
        const bool sem_aviso = bia.GetSnapshotPtr()->friend_requests.empty();
        ana.SendFriendRequest("bia");
        const bool chegou = EsperaAte([&] { return bia.GetSnapshotPtr()->friend_requests.size() == 1; }, 5000);
        ECHECK(conectaram && verificados.load() == 2 && vazio && sem_aviso && chegou,
               "Amigos: pedido novo chega na hora pelo aviso do servidor, sem esperar a consulta de 5 min");
        // Ana insiste: 40 pedidos seguidos. Cada um vira aviso, mas a Bia não consulta o Supabase 40 vezes
        std::this_thread::sleep_for(std::chrono::milliseconds(3200));
        const int antes = consultas_bia.load();
        for (int i = 0; i < 40; ++i) ana.SendFriendRequest("bia");
        std::this_thread::sleep_for(std::chrono::milliseconds(16000));
        const int insistencia = consultas_bia.load() - antes;
        std::printf("  40 avisos seguidos: a Bia consultou %d vez(es) em 16 s\n", insistencia);
        ECHECK(insistencia >= 1 && insistencia <= 5,
               "Amigos: aviso repetido de propósito não faz a outra pessoa gastar a cota do Supabase");
        ana.Shutdown();
        bia.Shutdown();
        srv.Stop();
    }
    SetSupabaseMockForTests({});
    ClientCore::TreatServerAsOfficialForTests(false);
    std::filesystem::remove(arquivo, ec);
    std::filesystem::remove(arquivo + ".accounts.json", ec);
}

// A conta do dia com o servidor avisando: a consulta de amizades fica bem mais espaçada
void TestPoliticaComAviso() {
    ECHECK(FriendsPollIntervalMs(true, true, true) == 60000u && FriendsPollIntervalMs(true, false, true) == 300000u &&
               FriendsPollIntervalMs(false, false, true) == 600000u && FriendsPollIntervalMs(true, false) == 60000u,
           "Amigos: com o aviso do servidor, consulta a cada 1, 5 e 10 min; sem ele, como antes");
}

// Vídeo da transmissão: a conta de "janela tapada" só vale com tudo tapado. Jogo no monitor 1 e GABCORD no 2, ou
// uma janela tapando só um pedaço, não contam (e, mesmo tapada de vez, o servidor não corta: ver SyncStreamVideoPause)
void TestJanelaTapada() {
    const RECT gabcord_m2{1920, 0, 3840, 1080};      // GABCORD maximizado no monitor 2
    const RECT jogo_m1{0, 0, 1920, 1080};            // jogo em tela cheia no monitor 1
    const RECT metade{1920, 0, 2880, 1080};          // navegador tapando metade
    const RECT outra_metade{2880, 0, 3840, 1080};
    const RECT tela2_inteira{1900, -10, 3850, 1090}; // jogo ou navegador maximizado no monitor 2
    ECHECK(!RectsCoverAll(gabcord_m2, {jogo_m1}), "Transmissão: jogo no outro monitor não conta como janela tapada");
    ECHECK(!RectsCoverAll(gabcord_m2, {metade}) && !RectsCoverAll(gabcord_m2, {jogo_m1, metade}),
           "Transmissão: janela tapada só em parte continua à vista");
    ECHECK(RectsCoverAll(gabcord_m2, {tela2_inteira}) && RectsCoverAll(gabcord_m2, {metade, outra_metade}),
           "Transmissão: tapada por inteiro (uma janela ou duas lado a lado) conta como tapada");
}

} // namespace

int RunEconomiaTests() {
    std::printf("\n=== Economia do plano grátis: pedidos ao Supabase num dia simulado ===\n");
    g_eco_failures = 0;
    TestConsultaSemDetalhe();
    TestOnlineSoDeQuemNaoEstaNoServidor();
    TestSinalParadoNoServidor(true);
    TestSinalParadoNoServidor(false);
    TestAvisoDeAmizadePeloServidor();
    TestPoliticaComAviso();
    TestJanelaTapada();
    TestDiaSimulado();
    return g_eco_failures;
}
