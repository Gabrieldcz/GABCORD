// Testes das correções do núcleo do cliente e da rede (versões, protocolo, config, cache).
// Rodam junto com a suíte toda ou sozinhos com --nucleo-only. Nenhum deles fala com a internet.

#include "rede_teste.hpp"

#include "client/friend_list.hpp"
#include "client/background_writer.hpp"
#include "client/client_config.hpp"
#include "client/cloud_poll_policy.hpp"
#include "client/control_sender.hpp"
#include "client/link_watchdog.hpp"
#include "client/media_cache.hpp"
#include "client/profile_merge.hpp"
#include "common/app_paths.hpp"
#include "common/app_version.hpp"
#include "common/nat_traversal.hpp"
#include "common/net_socket.hpp"
#include "common/protocol.hpp"
#include "common/supabase_client.hpp"
#include "video/video_processor.hpp"

#include <nlohmann/json.hpp>

#include <atomic>
#include <cstring>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <ctime>
#include <filesystem>
#include <functional>
#include <fstream>
#include <iterator>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

using namespace velox;

namespace {

int g_nuc_failures = 0;

#define NCHECK(cond, msg) do { \
    if (!(cond)) { \
        std::fprintf(stderr, "  [FAIL] %s (line %d)\n", msg, __LINE__); \
        ++g_nuc_failures; \
    } else { \
        std::printf("  [PASS] %s\n", msg); \
    } \
} while (0)

void TestUpdateVersionString() {
    NCHECK(IsPlainVersionString("1.9.0") && IsPlainVersionString("2") && IsPlainVersionString("10.20.30.40"),
           "Versão: números com pontos são aceitos");
    NCHECK(!IsPlainVersionString("") && !IsPlainVersionString("..\\..\\x") && !IsPlainVersionString("9.9/../a") &&
               !IsPlainVersionString("1..2") && !IsPlainVersionString("1.2.") && !IsPlainVersionString(".1") &&
               !IsPlainVersionString("1.9.0 beta") && !IsPlainVersionString(std::string(40, '9')),
           "Versão: barra, '..', espaço, ponto solto e texto enorme são recusados (vira nome de arquivo)");
}

void TestCompareVersionsHuge() {
    const std::string huge = "1." + std::string(60, '9');
    NCHECK(CompareVersions(huge, "1.9") > 0 && CompareVersions("1.9", huge) < 0 && CompareVersions(huge, huge) == 0,
           "Versão: número gigante não estoura a conta e continua maior");
    NCHECK(CompareVersions("1.10.0", "1.9.3") > 0 && CompareVersions("1.8.1", "1.8.1") == 0,
           "Versão: comparação normal continua igual");
}

bool IsValidUtf8(const std::string& s) {
    size_t i = 0;
    while (i < s.size()) {
        const unsigned char c = static_cast<unsigned char>(s[i]);
        const size_t n = c < 0x80u ? 1u : (c >> 5) == 6u ? 2u : (c >> 4) == 14u ? 3u : (c >> 3) == 30u ? 4u : 0u;
        if (n == 0 || i + n > s.size()) return false;
        for (size_t k = 1; k < n; ++k) {
            if ((static_cast<unsigned char>(s[i + k]) & 0xC0u) != 0x80u) return false;
        }
        i += n;
    }
    return true;
}

void TestPeerInfoUtf8Cut() {
    // 95 letras + "ã" (2 bytes): o corte antigo em 96 bytes partia o "ã" no meio
    std::string act(95, 'a');
    act += "\xC3\xA3 jogando";
    std::string title(199, 't');
    title += "\xE2\x80\x93 m\xC3\xBAsica";
    nlohmann::json j = {{"peer_id", 7}, {"username", "x"}, {"activity", act},
                        {"np", {{"title", title}, {"by", std::string(63, 'b') + "\xC3\xA9"}}}};
    PeerInfo p = j.get<PeerInfo>();
    NCHECK(IsValidUtf8(p.activity) && p.activity.size() <= 96 && p.activity == std::string(95, 'a'),
           "PeerInfo: atividade cortada sem partir acento");
    NCHECK(IsValidUtf8(p.np_title) && p.np_title.size() <= 200 && IsValidUtf8(p.np_by) && p.np_by.size() <= 64,
           "PeerInfo: música tocando cortada sem partir caractere");
    bool dump_ok = true;
    try { (void)nlohmann::json(p.activity + p.np_title + p.np_by).dump(); } catch (...) { dump_ok = false; }
    NCHECK(dump_ok, "PeerInfo: texto cortado ainda vira JSON sem exceção");
}

void TestConfigLoadWithNulls() {
    const std::filesystem::path f = std::filesystem::temp_directory_path() / "gabcord_nucleo_cfg_nulls.json";
    {
        // Volume NaN salvo vira null; um item torto na lista de servidores também não pode derrubar o resto
        std::ofstream o(f, std::ios::binary | std::ios::trunc);
        o << R"({"username":"gab","accent_color":null,"session_token":"tok","ui_scale":null,)"
             R"("recent_servers":[5,{"name":"A","link":"gabcord://x"}],)"
             R"("audio":{"master_output_volume":null,"voice_bitrate_kbps":64},)"
             R"("camera":{"fps":15}})";
    }
    ClientConfig c;
    const bool ok = c.Load(f.string());
    NCHECK(ok && c.username == "gab" && c.session_token == "tok" && c.audio.voice_bitrate_kbps == 64 &&
               c.camera.fps == 15u && c.recent_servers.size() == 1,
           "Config: campo null não aborta o Load (sessão e o resto continuam carregados)");
    NCHECK(std::isfinite(c.ui_scale) && std::isfinite(c.audio.master_output_volume),
           "Config: campo null cai no valor padrão");
    std::error_code ec;
    std::filesystem::remove(f, ec);
}

void TestSendFrameWithBadUtf8() {
    WinsockGuard wsa;
    TcpSocket listener;
    uint16_t port = 0;
    bool sent = false, got = false, threw = false;
    std::string text;
    if (listener.Listen(0, "127.0.0.1") && (port = listener.BoundPort()) != 0) {
        TcpSocket cli;
        if (cli.Connect("127.0.0.1", port, 2000)) {
            TcpSocket srv;
            if (listener.Accept(srv, nullptr, 2000)) {
                try {
                    // "ã" partido no meio: antes o dump() lançava e derrubava quem mandou
                    sent = cli.SendJsonFrame(nlohmann::json{{"type", "chat"}, {"text", std::string("ol\xC3")}});
                } catch (...) {
                    threw = true;
                }
                nlohmann::json in;
                got = srv.RecvJsonFrame(in, 2000) == 1;
                if (got) text = in.value("text", std::string{});
            }
        }
    }
    NCHECK(!threw && sent && got && text.rfind("ol", 0) == 0 && IsValidUtf8(text),
           "Quadro TCP: texto com UTF-8 quebrado é enviado (caractere trocado) em vez de derrubar o app");
}

void TestConfigSaveWithBadUtf8() {
    const std::filesystem::path f = std::filesystem::temp_directory_path() / "gabcord_nucleo_cfg_utf8.json";
    std::error_code ec;
    std::filesystem::remove(f, ec);
    ClientConfig c;
    c.username = "gab";
    c.custom_status = std::string("jogando CS\xE2\x80"); // travessão partido no meio
    c.session_token = "tok";
    const bool saved = c.Save(f.string());
    ClientConfig back;
    const bool loaded = back.Load(f.string());
    NCHECK(saved && loaded && back.username == "gab" && back.session_token == "tok" && IsValidUtf8(back.custom_status),
           "Config: status com UTF-8 quebrado não impede gravar o client.json");
    std::filesystem::remove(f, ec);
}

void TestConfigLoadBrokenKeepsCopy() {
    const std::filesystem::path f = std::filesystem::temp_directory_path() / "gabcord_nucleo_cfg_broken.json";
    std::filesystem::path bad = f;
    bad += ".corrompido";
    std::error_code ec;
    std::filesystem::remove(bad, ec);
    {
        std::ofstream o(f, std::ios::binary | std::ios::trunc);
        o << R"({"username":"gab","session_token":"tok","recent_servers":[)"; // cortado no meio
    }
    ClientConfig c;
    const bool ok = c.Load(f.string());
    NCHECK(!ok && std::filesystem::exists(bad, ec) && std::filesystem::file_size(bad, ec) > 10,
           "Config: client.json quebrado ganha uma cópia .corrompido antes de ser regravado");
    std::filesystem::remove(f, ec);
    std::filesystem::remove(bad, ec);
}

void TestInvitePortRange() {
    InviteLinkData d;
    NCHECK(DecodeInviteLink("meu.server.com:47890", d) && d.custom_host == "meu.server.com" && d.port == 47890 &&
               DecodeInviteLink("[2001:db8::1]:5000", d) && d.public_ipv6 == "2001:db8::1" && d.port == 5000 &&
               DecodeInviteLink("10.0.0.2", d) && d.port == kDefaultPort,
           "Link: host:porta, [IPv6]:porta e host puro continuam valendo");
    NCHECK(!DecodeInviteLink("meu.server.com:70000", d) && !DecodeInviteLink("meu.server.com:-1", d) &&
               !DecodeInviteLink("meu.server.com:0", d) && !DecodeInviteLink("[2001:db8::1]:99999", d) &&
               !DecodeInviteLink("meu.server.com:12ab", d),
           "Link: porta fora de 1..65535 é recusada em vez de virar outra porta");
    InviteLinkData in;
    in.custom_host = "a.b";
    in.port = 47999;
    in.invite_code = "GAB-ABC123";
    InviteLinkData out;
    NCHECK(DecodeInviteLink(EncodeInviteLink(in), out) && out.port == 47999 && out.custom_host == "a.b",
           "Link: gabcord://join/ codificado e lido de volta com a mesma porta");
}

void TestBase64RoundTrip() {
    std::vector<uint8_t> raw(4099);
    for (size_t i = 0; i < raw.size(); ++i) raw[i] = static_cast<uint8_t>((i * 131u + 7u) & 0xFFu);
    std::vector<uint8_t> back;
    const std::string b64 = MediaBase64Encode(raw.data(), raw.size());
    NCHECK(MediaBase64Decode(b64, back) && back == raw, "Base64 das fotos: ida e volta de 4 KB sem diferença");
    InviteLinkData in;
    in.server_name = std::string(300, 'x') + "\xC3\xA7";
    in.public_ipv4 = "200.1.2.3";
    in.port = 1234;
    InviteLinkData out;
    NCHECK(DecodeInviteLink(EncodeInviteLink(in), out) && out.server_name == in.server_name && out.port == 1234,
           "Base64 do link: nome comprido com acento volta igual");
}

// Finge ser o Supabase: guarda os caminhos pedidos e responde a tabela de amigos
struct FakeCloud {
    std::vector<std::string> paths; // "GET /rest/v1/..."
    std::string friendships = R"([{"requester_id":"eu","addressee_id":"ana","status":"accepted"},
                                  {"requester_id":"bia","addressee_id":"eu","status":"pending"}])";
    std::string last_seen;
    std::string online_ids = "[]";
    unsigned status = 200;
    std::time_t server_utc = 0;

    FakeCloud() {
        SetSupabaseMockForTests([this](const std::string& m, const std::string& p, const std::string&) {
            paths.push_back(m + " " + p);
            SupabaseMockReply r;
            r.status = status;
            r.server_utc = server_utc;
            if (p.find("/friendships") != std::string::npos) {
                r.body = friendships;
            } else if (p.find("last_seen_at=gte") != std::string::npos) {
                r.body = online_ids;
            } else {
                r.body = R"([{"id":"ana","handle":"ana","display_name":"Ana","accent_color":1,"banner_color":2,)"
                         R"("custom_status":"oi","bio":"b","avatar_hash":"","banner_hash":"","is_app_owner":false,)"
                         R"("last_seen_at":")" + last_seen + R"("},)"
                         R"({"id":"bia","handle":"bia","display_name":"Bia","last_seen_at":""}])";
            }
            return r;
        });
    }
    ~FakeCloud() { SetSupabaseMockForTests({}); }
    size_t Count(const char* piece) const {
        size_t n = 0;
        for (const auto& p : paths) if (p.find(piece) != std::string::npos) ++n;
        return n;
    }
};

std::string IsoUtcText(std::time_t t) {
    std::tm g{};
    gmtime_s(&g, &t);
    char b[40];
    std::strftime(b, sizeof(b), "%Y-%m-%dT%H:%M:%S+00:00", &g);
    return b;
}

void TestCloudFriendsColumns() {
    FakeCloud cloud;
    cloud.last_seen = IsoUtcText(std::time(nullptr) - 10);
    AuthServerConfig cfg;
    const SupabaseFriendsResult r = SupabaseFetchFriends(cfg, "tok", "eu");
    NCHECK(r.ok && r.friends.size() == 1 && r.friends[0].display_name == "Ana" && r.friends[0].online &&
               r.friends[0].custom_status == "oi" && r.requests.size() == 1 && r.requests[0].incoming &&
               r.requests[0].display_name == "Bia",
           "Nuvem: amigos e pedidos montados com as colunas pedidas");
    NCHECK(cloud.paths.size() == 2 && cloud.Count("select=*") == 0,
           "Nuvem: a lista de amigos não pede a tabela inteira (select=*)");
}

void TestCloudFriendsCache() {
    FakeCloud cloud;
    AuthServerConfig cfg;
    SupabaseFriendsCache cache;
    SupabaseFriendsResult r = SupabaseFetchFriends(cfg, "tok", "eu", &cache);
    NCHECK(r.ok && r.friends.size() == 1 && !r.friends[0].online && cloud.Count("display_name") == 1,
           "Nuvem: primeira consulta baixa os perfis");
    cloud.online_ids = R"([{"id":"ana"}])";
    r = SupabaseFetchFriends(cfg, "tok", "eu", &cache);
    NCHECK(r.ok && r.friends.size() == 1 && r.friends[0].online && r.friends[0].display_name == "Ana" &&
               r.requests.size() == 1 && r.requests[0].display_name == "Bia" && cloud.Count("display_name") == 1 &&
               cloud.Count("last_seen_at=gte") == 1,
           "Nuvem: consulta seguinte pede só quem está online e usa os perfis guardados");
    cloud.friendships = R"([{"requester_id":"eu","addressee_id":"ana","status":"accepted"}])";
    r = SupabaseFetchFriends(cfg, "tok", "eu", &cache);
    NCHECK(r.ok && r.requests.empty() && cloud.Count("display_name") == 2,
           "Nuvem: lista de amizades mudou, os perfis são baixados de novo");
    cache.fetched_ms -= SupabaseFriendsCache::kProfilesMaxAgeMs;
    r = SupabaseFetchFriends(cfg, "tok", "eu", &cache);
    NCHECK(r.ok && cloud.Count("display_name") == 3, "Nuvem: perfis guardados vencem em 10 minutos");
    cloud.status = 500;
    r = SupabaseFetchFriends(cfg, "tok", "eu", &cache);
    NCHECK(!r.ok && cache.valid && cache.profiles.size() == 2, "Nuvem: erro do servidor não apaga os perfis guardados");
}

void TestCloudClockOffset() {
    FakeCloud cloud;
    AuthServerConfig cfg;
    const std::time_t srv = std::time(nullptr) + 3600; // relógio deste PC uma hora atrasado
    cloud.server_utc = srv;
    cloud.last_seen = IsoUtcText(srv - 10);
    SupabaseFriendsCache cache;
    SupabaseFriendsResult r = SupabaseFetchFriends(cfg, "tok", "eu", &cache);
    NCHECK(r.ok && r.friends.size() == 1 && r.friends[0].online,
           "Nuvem: com o relógio do PC errado, amigo com sinal recente aparece online");
    SupabaseFetchFriends(cfg, "tok", "eu", &cache);
    const std::string want = "gte." + IsoUtcText(srv - 100).substr(0, 10);
    NCHECK(cloud.paths.back().find(want) != std::string::npos, "Nuvem: o corte de 'online' usa a hora do servidor");
    std::string body;
    SetSupabaseMockForTests([&](const std::string&, const std::string&, const std::string& b) {
        body = b;
        SupabaseMockReply rep;
        rep.status = 204;
        rep.server_utc = std::time(nullptr); // e já devolve o acerto a zero para os próximos testes
        return rep;
    });
    SupabaseSendPresenceHeartbeat(cfg, "tok", "eu");
    NCHECK(body.find(IsoUtcText(srv).substr(0, 13)) != std::string::npos,
           "Nuvem: o sinal de presença é gravado com a hora do servidor");
}

void TestCloudPollPolicy() {
    // Pior caso: o sinal sai no prazo, demora 12 s (tempo limite), falha, e o próximo ainda chega a tempo
    NCHECK(PresenceHeartbeatDelayMs(true) + PresenceHeartbeatDelayMs(false) + 12000u < kFriendOnlineWindowMs,
           "Nuvem: uma falha do sinal de presença não faz o usuário aparecer offline");
    NCHECK(FriendsPollIntervalMs(true, true) == 20000u && FriendsPollIntervalMs(true, false) == 60000u &&
               FriendsPollIntervalMs(false, true) == 180000u,
           "Nuvem: amigos a cada 20 s com a aba aberta, 1 min com ela fechada e 3 min na bandeja");
    NCHECK(CloudBackoffMs(20000u, 0, 20) == 20000u && CloudBackoffMs(20000u, 1, 0) == 40000u &&
               CloudBackoffMs(20000u, 2, -20) == 64000u && CloudBackoffMs(180000u, 500, 20) == 720000u,
           "Nuvem: erros seguidos espaçam as consultas até 10 min, com variação");
    NCHECK(RefusedRefreshDelayMs(1) == 300000u && RefusedRefreshDelayMs(3) == 1200000u &&
               RefusedRefreshDelayMs(5) == 3600000u && RefusedRefreshDelayMs(90) == 3600000u,
           "Nuvem: renovação recusada é tentada em 5, 10, 20, 40 e no máximo 60 min");
}

void TestCloudFriendsExpiredToken() {
    FakeCloud cloud;
    cloud.status = 401;
    AuthServerConfig cfg;
    const SupabaseFriendsResult r = SupabaseFetchFriends(cfg, "velho", "eu");
    NCHECK(!r.ok && r.http_status == 401 && cloud.paths.size() == 1,
           "Nuvem: token vencido é avisado como 401 e não gera outros pedidos");
}

void TestCloudRefreshWithoutProfile() {
    size_t calls = 0;
    SetSupabaseMockForTests([&](const std::string&, const std::string&, const std::string&) {
        ++calls;
        SupabaseMockReply r;
        r.body = R"({"access_token":"novo","refresh_token":"r2","expires_in":3600,"user":{"id":"eu","email":"a@b.c"}})";
        return r;
    });
    AuthServerConfig cfg;
    const SupabaseAuthResult r = SupabaseRefreshSession(cfg, "r1", false);
    SetSupabaseMockForTests({});
    NCHECK(r.ok && r.access_token == "novo" && r.refresh_token == "r2" && calls == 1,
           "Nuvem: renovar o token no meio do uso faz um pedido só");
}

void TestNewIncomingRequest() {
    auto req = [](uint64_t id, bool in) {
        FriendRequestEntry r;
        r.account_id = id;
        r.incoming = in;
        return r;
    };
    auto novos = [](const std::vector<FriendRequestEntry>& antes, const std::vector<FriendRequestEntry>& agora) {
        return DiffFriends({}, antes, {}, agora).incoming.size();
    };
    NCHECK(novos({}, {req(1, false)}) == 0 && novos({}, {req(1, true)}) == 1 &&
               novos({req(1, true)}, {req(1, true), req(2, false)}) == 0 && novos({req(1, true)}, {req(3, true)}) == 1,
           "Amigos: aviso só para pedido recebido que é novo, mesmo quando outro saiu da lista");
}

void TestLinkWatchdog() {
    LinkWatchdog w;
    uint32_t t = 0xFFFFF000u; // passa pela volta do relógio de 32 bits no meio
    const uint32_t rx = t;
    bool dead = false;
    uint32_t el = 0;
    for (; el < 40000 && !dead; el += 500) {
        w.Tick(t + el);
        dead = w.Dead(t + el, rx, 26000);
    }
    NCHECK(dead && el > 26000 && el < 27500, "Conexão: silêncio de 26 s com o PC acordado derruba como antes");

    LinkWatchdog s;
    s.Tick(1000);
    const bool stalled = s.Tick(41000); // 40 s congelado
    NCHECK(stalled && !s.Dead(41000, 1000, 26000), "Conexão: PC congelado por 40 s não é conexão morta");
    uint32_t now = 41000;
    bool ok = true;
    for (; now < 50500; now += 500) {
        s.Tick(now);
        ok = ok && !s.Dead(now, 1000, 26000);
    }
    s.Tick(51500);
    NCHECK(ok && s.Dead(51500, 1000, 26000) && !s.Dead(51500, 45000, 26000),
           "Conexão: depois da trava o servidor tem 10 s para responder; se respondeu, segue viva");
    NCHECK(ReconnectBaseDelayMs(0) == 300u && ReconnectBaseDelayMs(1) == 1500u && ReconnectBaseDelayMs(3) == 6000u &&
               ReconnectBaseDelayMs(6) == 30000u && ReconnectBaseDelayMs(64) == 30000u,
           "Reconexão: primeira tentativa quase imediata, depois 1,5 s dobrando até 30 s");
}

void TestHalfSentFrameClosesLink() {
    WinsockGuard wsa;
    TcpSocket lis, cli, srv;
    if (!lis.Listen(0, "127.0.0.1") || !cli.Connect("127.0.0.1", lis.BoundPort(), 1000) || !lis.Accept(srv, nullptr, 1000)) {
        NCHECK(false, "Quadro pela metade: conexão local de teste");
        return;
    }
    // Ninguém lê do outro lado: os buffers enchem e o envio estoura o prazo com o quadro no meio
    const nlohmann::json big{{"type", "x"}, {"d", std::string(900 * 1024, 'a')}};
    bool sent = true;
    for (int i = 0; i < 40 && sent; ++i) sent = cli.SendJsonFrame(big);
    nlohmann::json j;
    NCHECK(!sent && cli.RecvJsonFrame(j, 500) < 0, "Quadro pela metade: a conexão é encerrada em vez de seguir estragada");
}

// Quadro grande chegando devagar (upload lento): cada pedaço que chega atualiza o "último sinal de vida" da conexão.
// Antes só o quadro inteiro contava, e o servidor via a sessão como parada no meio do envio (podia ceder a vaga dela)
// Quadro direto da placa que não abre: um só (de um anel que acabou de ser refeito) não desliga o caminho pela placa
void TestSharedFrameFailures() {
    SharedFrameFailures f;
    const bool uma = f.OnResult(false);
    const bool voltou = f.OnResult(true);
    const bool duas = f.OnResult(false) || f.OnResult(false);
    const bool tres = f.OnResult(false);
    NCHECK(!uma && !voltou && !duas && tres,
           "Quadro direto da placa: uma falha (anel refeito) não manda tudo para a CPU; três seguidas, sim");
}

void TestSlowFrameCountsAsAlive() {
    WinsockGuard wsa;
    TcpSocket lis, cli, srv;
    if (!lis.Listen(0, "127.0.0.1") || !cli.Connect("127.0.0.1", lis.BoundPort(), 1000) || !lis.Accept(srv, nullptr, 1000)) {
        NCHECK(false, "Quadro lento: conexão local de teste");
        return;
    }
    const std::string body = nlohmann::json{{"type", "x"}, {"d", std::string(256 * 1024, 'a')}}.dump();
    std::string wire(8, '\0');
    const uint32_t hdr[2] = {kTcpFrameMagic, static_cast<uint32_t>(body.size())};
    std::memcpy(wire.data(), hdr, sizeof(hdr));
    wire += body;
    std::atomic<uint32_t> progress{0};
    std::atomic<int> result{-2};
    std::thread rx([&] {
        nlohmann::json j;
        result.store(srv.RecvJsonFrame(j, 2000, kMaxTcpFrameBytes, 0, &progress));
    });
    // 4 pedaços com 400 ms entre eles (1,2 s para o quadro inteiro)
    const size_t piece = wire.size() / 4 + 1;
    int advanced = 0;
    uint32_t last = 0;
    for (size_t off = 0; off < wire.size(); off += piece) {
        cli.SendAll(wire.data() + off, std::min(piece, wire.size() - off));
        std::this_thread::sleep_for(std::chrono::milliseconds(400));
        const uint32_t p = progress.load();
        if (result.load() == -2 && p != 0 && p != last) ++advanced; // mudou com o quadro ainda pela metade
        last = p;
    }
    rx.join();
    std::printf("  quadro lento: o sinal de vida andou %d vez(es) antes do fim do quadro\n", advanced);
    NCHECK(result.load() == 1 && advanced >= 2,
           "Quadro grande chegando devagar: cada pedaço conta como sinal de vida, não só o quadro inteiro");
}

void TestUdpBatchDrainsQueue() {
    WinsockGuard wsa;
    UdpSocket rx, tx;
    Endpoint to;
    if (!rx.BindIPv4(0, "127.0.0.1") || !tx.BindIPv4(0, "127.0.0.1") ||
        !ResolveEndpoint("127.0.0.1", rx.BoundPort(), to, AF_INET)) {
        NCHECK(false, "UDP em lote: sockets locais de teste");
        return;
    }
    for (uint8_t i = 1; i <= 5; ++i) {
        const uint8_t pkt[3] = {i, i, i};
        tx.SendTo(pkt, i % 3 + 1u, to);
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(30));
    uint8_t mem[4][64]{};
    UdpSocket::BatchRecvSlot s[4];
    for (int i = 0; i < 4; ++i) { s[i].data = mem[i]; s[i].cap = sizeof(mem[i]); }
    const int a = rx.RecvBatch(s, 4, 200);
    const bool order = a == 4 && mem[0][0] == 1 && mem[3][0] == 4 && s[0].len == 2 && s[1].len == 3 && s[2].len == 1;
    const int b = rx.RecvBatch(s, 4, 200);
    NCHECK(order && b == 1 && mem[0][0] == 5 && rx.RecvBatch(s, 4, 10) == 0,
           "UDP em lote: esvazia a fila de uma vez, em ordem, sem esperar por mais");
}

void TestBackgroundWriter() {
    std::error_code ec;
    const auto f = std::filesystem::temp_directory_path(ec) / "gabcord_bgwriter_test.txt";
    std::filesystem::remove(f, ec);
    auto read = [&] {
        std::ifstream in(f, std::ios::binary);
        return std::string((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
    };
    BackgroundFileWriter w;
    for (int i = 0; i <= 200; ++i) w.Post(f.string(), "versao " + std::to_string(i));
    w.Stop();
    const uint32_t first = w.WritesDone();
    NCHECK(read() == "versao 200" && first >= 1 && first <= 201, "Gravação de fundo: fica a versão mais nova, gravada antes de encerrar");
    w.Post(f.string(), "versao 200");
    w.Stop();
    NCHECK(w.WritesDone() == first, "Gravação de fundo: texto igual ao do disco não é regravado");
    w.Post(f.string(), "outra");
    w.Stop();
    NCHECK(read() == "outra" && w.WritesDone() == first + 1, "Gravação de fundo: volta a gravar quando muda");
    std::filesystem::remove(f, ec);

    // Arquivo preso por outro programa (antivírus, backup): a versão não pode se perder
    w.Post(f.string(), "antes");
    w.Stop();
    HANDLE preso = CreateFileW(f.c_str(), GENERIC_READ, 0, nullptr, OPEN_EXISTING, 0, nullptr);
    w.Post(f.string(), "durante");
    Sleep(150);
    CloseHandle(preso);
    for (int i = 0; i < 300 && read() != "durante"; ++i) Sleep(10);
    NCHECK(read() == "durante", "Gravação de fundo: arquivo preso por outro programa é gravado quando solta");
    preso = CreateFileW(f.c_str(), GENERIC_READ, 0, nullptr, OPEN_EXISTING, 0, nullptr);
    w.Post(f.string(), "nunca");
    const uint32_t t0 = NowSteadyMs();
    w.Stop();
    const uint32_t parou = NowSteadyMs() - t0;
    CloseHandle(preso);
    preso = CreateFileW(f.c_str(), GENERIC_READ, 0, nullptr, OPEN_EXISTING, 0, nullptr);
    w.Post(f.string(), "avisa");
    for (int i = 0; i < 1000 && !w.Stuck(); ++i) Sleep(10);
    const bool avisou = w.Stuck();
    CloseHandle(preso);
    for (int i = 0; i < 1000 && w.Stuck(); ++i) Sleep(10);
    NCHECK(avisou && !w.Stuck() && read() == "avisa", "Gravação de fundo: falha que continua é avisada, e o aviso some quando volta a gravar");
    NCHECK(parou < 2500, "Gravação de fundo: arquivo que não solta não prende o fechamento do app");
    std::filesystem::remove(f, ec);

    ClientConfig c;
    c.username = "Gabriel";
    const std::string a = c.ToText();
    c.username = "Outro";
    NCHECK(!a.empty() && a != c.ToText() && a.find("Gabriel") != std::string::npos,
           "Config: o texto gravado em segundo plano é o mesmo do Save");
}

void TestControlSender() {
    std::vector<int> sent, lost;
    std::mutex m;
    int fail_at = -1;
    auto send = [&](const nlohmann::json& j) {
        std::this_thread::sleep_for(std::chrono::milliseconds(5)); // rede lenta
        std::lock_guard<std::mutex> lk(m);
        if (j["n"] == fail_at) return false;
        sent.push_back(j["n"]);
        return true;
    };
    auto on_lost = [&](const nlohmann::json& j) {
        std::lock_guard<std::mutex> lk(m);
        lost.push_back(j["n"]);
    };
    ControlSender s;
    NCHECK(!s.Push({{"n", 0}}), "Envio: sem conexão a mensagem é recusada");
    s.Start(send, on_lost);
    const auto t0 = std::chrono::steady_clock::now();
    for (int i = 0; i < 10; ++i) s.Push({{"n", i}});
    const auto push_ms = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - t0).count();
    s.Drain(5000);
    s.Stop();
    NCHECK(sent == std::vector<int>({0, 1, 2, 3, 4, 5, 6, 7, 8, 9}) && lost.empty() && push_ms < 40,
           "Envio: sai tudo em ordem e quem pediu não espera a rede");
    sent.clear();
    fail_at = 2;
    s.Start(send, on_lost);
    for (int i = 0; i < 5; ++i) s.Push({{"n", i}});
    s.Drain(5000);
    const bool refused = !s.Push({{"n", 9}});
    s.Stop();
    NCHECK(sent == std::vector<int>({0, 1}) && lost == std::vector<int>({2, 3, 4}) && refused,
           "Envio: a conexão cai no meio e tudo que não saiu é avisado");
}

// Internet que aceita a conexão e não responde mais nada: o pior caso de quem espera um pedido
struct NuvemMuda {
    SOCKET s = INVALID_SOCKET;
    std::string url;
    WinsockGuard wsa;
    NuvemMuda() {
        s = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
        sockaddr_in a{};
        a.sin_family = AF_INET;
        a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        int len = sizeof(a);
        bind(s, reinterpret_cast<sockaddr*>(&a), sizeof(a));
        listen(s, 8); // ninguém chama accept: o Windows completa a conexão e o TLS fica esperando para sempre
        getsockname(s, reinterpret_cast<sockaddr*>(&a), &len);
        url = "https://127.0.0.1:" + std::to_string(ntohs(a.sin_port));
    }
    ~NuvemMuda() { closesocket(s); }
};

SupabaseAuthResult ContaDeTeste(const std::string& uuid, const std::string& nome) {
    SupabaseAuthResult r;
    r.ok = true;
    r.user_uuid = uuid;
    r.display_name = nome;
    r.handle = nome;
    r.email = nome + "@exemplo.com";
    r.access_token = "acesso-" + nome;
    r.refresh_token = "renova-" + nome;
    r.email_verified = true;
    return r;
}

void TestLogoutWithDeadNetwork() {
    NuvemMuda muda;
    {
        ClientCore c;
        RedeTeste::NuvemEm(c, muda.url);
        RedeTeste::Entra(c, ContaDeTeste("a1", "ana")); // a thread de amigos começa e trava no primeiro pedido
        Sleep(300);
        uint32_t t0 = NowSteadyMs();
        c.AuthLogout();
        uint32_t dt = NowSteadyMs() - t0;
        std::printf("  sair da conta com a nuvem muda: %u ms\n", dt);
        NCHECK(dt < 2500, "Nuvem: sair da conta com a internet travada não espera o pedido vencer");
        c.AuthLogin("ana@exemplo.com", "senha");
        Sleep(300);
        t0 = NowSteadyMs();
        c.Shutdown();
        dt = NowSteadyMs() - t0;
        std::printf("  fechar com o login preso: %u ms\n", dt);
        NCHECK(dt < 2500, "Nuvem: fechar o app com um login preso na rede é rápido");
    }
}

void TestShutdownDuringLogin() {
    SetSupabaseMockForTests([](const std::string&, const std::string& p, const std::string&) {
        SupabaseMockReply r;
        if (p.find("/auth/v1/token") != std::string::npos) {
            Sleep(250); // a resposta chega com o app já fechando
            r.body = R"({"access_token":"t","refresh_token":"r","expires_in":3600,"user":{"id":"a1","email":"ana@exemplo.com","email_confirmed_at":"2025-01-01"}})";
        } else {
            r.body = "[]";
        }
        return r;
    });
    {
        ClientCore c;
        c.AuthLogin("ana@exemplo.com", "senha");
        Sleep(50);
        c.AuthLogout();
        NCHECK(RedeTeste::Uuid(c).empty() && !c.GetSnapshotPtr()->authenticated,
               "Nuvem: login que termina durante o sair da conta não entra de novo sozinho");
    }
    SetSupabaseMockForTests({});
}

void TestConfigEditOrder() {
    ClientCore c;
    c.SetUiThread();
    std::thread([&] { RedeTeste::Edita(c, [](ClientConfig& k) { k.supabase_refresh_token = "da conta que saiu"; }); }).join();
    c.AuthLogout(); // a interface limpa o token; a edição de fundo ainda estava na fila
    RedeTeste::AplicaEdicoes(c);
    NCHECK(c.ConfigCopy().supabase_refresh_token.empty(),
           "Config: token renovado logo antes de sair da conta não volta depois da limpeza");
}

void TestLogoutForgetsFailedSend() {
    ClientCore c;
    c.SendChatMessage(1, 2, "texto da Ana"); // sem conexão: vai para a fila de reenvio
    ClientCore::FailedSend f;
    const bool had = c.PeekFailedSend(f);
    c.AuthLogout();
    NCHECK(had && !c.PeekFailedSend(f), "Conta: mensagem que falhou não fica para a próxima conta reenviar");
}

void TestShutdownDuringFriendRequest() {
    std::atomic<int> dentro{0};
    SetSupabaseMockForTests([&](const std::string&, const std::string& p, const std::string&) {
        if (p.find("find_profile_by_handle") != std::string::npos) {
            ++dentro;
            Sleep(300);
            --dentro;
        }
        return SupabaseMockReply{200, "[]", 0};
    });
    {
        ClientCore c;
        RedeTeste::Entra(c, ContaDeTeste("b2", "Beto"));
        c.SendFriendRequest("ana");
        for (int i = 0; i < 100 && dentro == 0; ++i) Sleep(5);
        const bool comecou = dentro > 0;
        c.Shutdown();
        NCHECK(comecou && dentro == 0, "Amigos: fechar o app espera o pedido de amizade (a thread usava o núcleo já destruído)");
    }
    SetSupabaseMockForTests({});
}

// Um pedido HTTP como o navegador manda; devolve a resposta inteira (vazio = ninguém atendeu)
std::string PedeLocal(uint16_t porta, const std::string& linha, const std::string& cabecalhos, const std::string& corpo = "",
                      std::string host = "") {
    TcpSocket s;
    if (!s.Connect("127.0.0.1", porta, 500)) return {};
    if (host.empty()) host = "127.0.0.1:" + std::to_string(porta);
    std::string q = linha + " HTTP/1.1\r\nHost: " + host + "\r\n" + cabecalhos;
    if (!corpo.empty()) q += "Content-Length: " + std::to_string(corpo.size()) + "\r\n";
    q += "\r\n";
    s.SendAll(q.data(), q.size());
    Sleep(15); // o corpo em outro pacote, como acontece de verdade
    if (!corpo.empty()) s.SendAll(corpo.data(), corpo.size());
    std::string r;
    char b[4096];
    for (int n; (n = s.RecvSome(b, sizeof(b), 2000)) > 0;) r.append(b, static_cast<size_t>(n));
    s.Close();
    return r;
}

std::string SegredoDaPagina(const std::string& html) {
    const std::string marca = "'X-Gabcord-Segredo':'";
    const size_t a = html.find(marca);
    return a == std::string::npos ? "" : html.substr(a + marca.size(), html.find('\'', a + marca.size()) - a - marca.size());
}

std::string PostaToken(uint16_t porta, const std::string& segredo, const std::string& origem = "", const std::string& host = "") {
    return PedeLocal(porta, "POST /token",
                     "Origin: " + (origem.empty() ? "http://127.0.0.1:" + std::to_string(porta) : origem) + "\r\n" +
                         (segredo.empty() ? "" : "X-Gabcord-Segredo: " + segredo + "\r\n"),
                     "access_token=" + std::string(40, 'a') + "&refresh_token=r", host);
}

// A porta de retorno do login é fixa: outra suíte rodando ao mesmo tempo recebia as visitas desta
struct VezDaPortaDeLogin {
    HANDLE h = CreateMutexW(nullptr, FALSE, L"Local\\gabcord-testes-porta-login");
    VezDaPortaDeLogin() { WaitForSingleObject(h, 120000); }
    ~VezDaPortaDeLogin() {
        ReleaseMutex(h);
        CloseHandle(h);
    }
    VezDaPortaDeLogin(const VezDaPortaDeLogin&) = delete;
    VezDaPortaDeLogin& operator=(const VezDaPortaDeLogin&) = delete;
};

void TestEmailConfirmOnlyForPendingEmail() {
    const VezDaPortaDeLogin vez;
    SetSupabaseMockForTests([](const std::string&, const std::string& p, const std::string&) {
        SupabaseMockReply r{200, "[]", 0};
        // Os dois tokens são válidos: o da Ana (esperado) e o de outra pessoa
        static std::atomic<int> n{0};
        if (p.find("/auth/v1/user") != std::string::npos) {
            const bool ana = n++ > 0;
            r.body = ana ? R"({"id":"a1","email":"Ana@exemplo.com","email_confirmed_at":"2025-01-01"})"
                         : R"({"id":"x9","email":"outro@exemplo.com","email_confirmed_at":"2025-01-01"})";
        }
        return r;
    });
    {
        WinsockGuard wsa;
        ClientCore c;
        SupabaseAuthResult r;
        r.needs_verification = true;
        r.ok = true;
        r.email = "ana@exemplo.com";
        RedeTeste::Entra(c, r);
        auto visita = [] {
            for (int i = 0; i < 100; ++i, Sleep(20)) { // a porta abre logo em seguida, e de novo depois de uma visita recusada
                const std::string pagina = PedeLocal(kSupabaseOAuthPreferredPort, "GET /callback", "");
                if (pagina.empty()) continue;
                return PostaToken(kSupabaseOAuthPreferredPort, SegredoDaPagina(pagina)).rfind("HTTP/1.1 200", 0) == 0;
            }
            return false;
        };
        const bool abriu = visita();
        Sleep(300);
        const bool recusou = RedeTeste::Uuid(c).empty();
        visita();
        for (int i = 0; i < 200 && RedeTeste::Uuid(c).empty(); ++i) Sleep(10);
        NCHECK(abriu && recusou && RedeTeste::Uuid(c) == "a1",
               "Conta: a confirmação de e-mail só vale para o endereço que está sendo cadastrado");
    }
    SetSupabaseMockForTests({});
}

// Login com Google inteiro, sem internet: "navegador" recebe a porta de retorno e faz as visitas
struct LoginGoogle {
    SupabaseAuthResult r;
    bool desafio_ok = false; // a troca do code usou o verificador que combina com o endereço aberto

    LoginGoogle(const std::function<void(uint16_t porta)>& navegador, int espera_s = 20) {
        std::string aberto;
        std::thread visitas;
        SetSupabaseMockForTests([&](const std::string& m, const std::string& p, const std::string& corpo) {
            SupabaseMockReply rep{200, "[]", 0};
            if (m == "ABRIR") {
                aberto = p;
                const std::string marca = "127.0.0.1%3A";
                const int porta = std::atoi(p.c_str() + p.find(marca) + marca.size());
                visitas = std::thread([&navegador, porta] { navegador(static_cast<uint16_t>(porta)); });
            } else if (p == "/auth/v1/settings") {
                rep.body = R"({"external":{"google":true}})";
            } else if (p.find("grant_type=pkce") != std::string::npos) {
                const std::string v = nlohmann::json::parse(corpo).value("code_verifier", std::string{});
                uint8_t h[32]{};
                Sha256Bytes(reinterpret_cast<const uint8_t*>(v.data()), v.size(), h);
                desafio_ok = aberto.find("code_challenge=" + Base64UrlNoPad(h, sizeof(h))) != std::string::npos;
                rep.body = R"({"access_token":"tok-do-code","refresh_token":"r","user":{"id":"a1","email":"ana@exemplo.com"}})";
            } else if (p == "/auth/v1/user") {
                rep.body = R"({"id":"a1","email":"ana@exemplo.com"})";
            }
            return rep;
        });
        WinsockGuard wsa;
        AuthServerConfig cfg;
        std::atomic<bool> cancela{false};
        r = SupabaseSignInWithGoogle(cfg, cancela, espera_s);
        if (visitas.joinable()) visitas.join();
        SetSupabaseMockForTests({});
    }
};

void TestGoogleLoginOnlyFromOurPage() {
    const VezDaPortaDeLogin vez;
    const auto recusa = [](const std::string& resp) { return resp.rfind("HTTP/1.1 403", 0) == 0; };
    bool barrou = false, segredo_muda = false;
    std::string segredo1, pagina;
    LoginGoogle implicito([&](uint16_t porta) {
        const std::string aqui = "127.0.0.1:" + std::to_string(porta);
        const std::string outro = "access_token=" + std::string(40, 'z');
        pagina = PedeLocal(porta, "GET /callback", "Sec-Fetch-Mode: navigate\r\nSec-Fetch-Dest: document\r\n");
        segredo1 = SegredoDaPagina(pagina);
        barrou = recusa(PedeLocal(porta, "GET /token?" + outro, "")) &&                       // a brecha de antes
                 recusa(PedeLocal(porta, "POST /token", "Origin: https://site.exemplo\r\n", outro)) &&
                 recusa(PedeLocal(porta, "POST /token?" + outro, "", outro)) &&
                 recusa(PostaToken(porta, "chute")) &&
                 recusa(PostaToken(porta, segredo1, "https://site.exemplo")) &&
                 recusa(PostaToken(porta, segredo1, "null")) &&
                 recusa(PostaToken(porta, segredo1, "", "site.exemplo:" + std::to_string(porta))) &&
                 recusa(PedeLocal(porta, "GET /callback", "", "", "site.exemplo")) &&          // não entrega o segredo
                 recusa(PedeLocal(porta, "GET /callback?error=x", "Sec-Fetch-Mode: no-cors\r\nSec-Fetch-Dest: image\r\n"));
        PostaToken(porta, segredo1);
    });
    NCHECK(barrou, "Login Google: outra página não entrega token, não lê o segredo e não cancela o login");
    NCHECK(implicito.r.ok && implicito.r.user_uuid == "a1" && implicito.r.access_token == std::string(40, 'a') &&
               implicito.r.refresh_token == "r" && implicito.r.has_google,
           "Login Google: a volta com #access_token entra pela página do próprio app");
    NCHECK(pagina.find("X-Frame-Options: DENY") != std::string::npos && pagina.find("Cache-Control: no-store") != std::string::npos,
           "Login Google: a página de volta não abre dentro de outra nem fica em cache");

    LoginGoogle com_code([&](uint16_t porta) {
        segredo_muda = SegredoDaPagina(PedeLocal(porta, "GET /callback", "")) != segredo1 && !segredo1.empty();
        PedeLocal(porta, "GET /callback?code=abc", "Sec-Fetch-Mode: navigate\r\nSec-Fetch-Dest: document\r\n");
    });
    NCHECK(com_code.r.ok && com_code.r.access_token == "tok-do-code" && com_code.desafio_ok && segredo_muda,
           "Login Google: a volta com ?code (PKCE) continua entrando, e o segredo muda a cada login");
}

void TestSnapshotSharesUnchangedParts() {
    ClientCore c;
    RedeTeste::EncheEstado(c);
    const auto a = c.GetSnapshotPtr();
    RedeTeste::Fala(c, 2, true);
    const auto b = c.GetSnapshotPtr();
    NCHECK(a != b && b->peers[2].speaking && !a->peers[2].speaking && &a->guilds[0] == &b->guilds[0] &&
               &a->friends[0] == &b->friends[0],
           "Retrato do estado: alguém falar não copia de novo servidores, membros e amigos");
    RedeTeste::MudaCanal(c, "renomeado");
    const auto d = c.GetSnapshotPtr();
    NCHECK(d->guilds[0].channels[0].name == "renomeado" && b->guilds[0].channels[0].name != "renomeado" &&
               &d->friends[0] == &b->friends[0] && c.GetSnapshotPtr() == d,
           "Retrato do estado: canal renomeado aparece no novo e não mexe no que a interface ainda segura");
}

void TestProfileMerge() {
    ClientConfig c;
    c.username = "Ana";
    c.accent_color = 0x112233;
    c.bio = "bio da Ana";
    c.profile_uuid = "a1";
    c.cached_cloud_uuid = "a1";
    c.cached_is_app_owner = true;
    SupabaseAuthResult r = ContaDeTeste("a1", "Ana nova");
    ProfileMerge m = MergeCloudProfile(c, r); // perfil não veio
    NCHECK(!m.other_account && m.username == "Ana" && m.accent_color == 0x112233 && m.bio == "bio da Ana" && m.is_app_owner,
           "Perfil: login sem o perfil da nuvem não troca o nome e as cores pelos de fábrica");
    r.profile_loaded = true;
    r.accent_color = 0x445566;
    m = MergeCloudProfile(c, r);
    NCHECK(m.username == "Ana nova" && m.accent_color == 0x445566 && m.bio.empty() && !m.is_app_owner,
           "Perfil: o que a nuvem mandou vale, inclusive a bio apagada em outro aparelho");
    c.profile_pending = true;
    m = MergeCloudProfile(c, r);
    NCHECK(m.username == "Ana" && m.bio == "bio da Ana" && m.is_app_owner == false,
           "Perfil: edição que ainda não subiu não é desfeita pela nuvem");
    c.profile_pending = false;
    c.profile_uuid.clear();
    NCHECK(MergeCloudProfile(c, r).bio == "bio da Ana", "Perfil: config de versão antiga não perde a bio que só estava no PC");
    r = ContaDeTeste("b2", "Beto");
    m = MergeCloudProfile(c, r);
    NCHECK(m.other_account && m.previous_owner == "a1" && m.username == "Beto" && m.bio.empty() &&
               m.accent_color == ClientConfig{}.accent_color,
           "Perfil: outra conta começa sem nada da anterior");
}

void TestPendingProfileIsPushed() {
    std::mutex m;
    std::string enviado;
    std::atomic<bool> fora{true};
    SetSupabaseMockForTests([&](const std::string& metodo, const std::string& p, const std::string& corpo) {
        SupabaseMockReply r{200, "[]", 0};
        if (metodo == "PATCH" && p.find("/profiles") != std::string::npos && corpo.find("bio") != std::string::npos) {
            if (fora) return SupabaseMockReply{0, "", 0};
            std::lock_guard<std::mutex> lk(m);
            enviado = corpo;
        }
        return r;
    });
    {
        ClientCore c;
        RedeTeste::Entra(c, ContaDeTeste("a1", "Ana"));
        c.UpdateProfile("Ana", 1, 2, "", "bio sem internet");
        Sleep(50);
        c.AuthLogout(); // tenta subir na saída e a rede não deixa
        const bool pendente = c.ConfigCopy().profile_pending;
        fora = false;
        SupabaseAuthResult r = ContaDeTeste("a1", "Ana");
        r.profile_loaded = true;
        r.bio = "bio velha da nuvem";
        RedeTeste::Entra(c, r);
        bool subiu = false;
        for (int i = 0; i < 500 && !subiu; ++i) {
            Sleep(10);
            std::lock_guard<std::mutex> lk(m);
            subiu = enviado.find("bio sem internet") != std::string::npos && !c.ConfigCopy().profile_pending;
        }
        NCHECK(pendente && subiu && c.ConfigCopy().bio == "bio sem internet",
               "Perfil: editado sem internet, sobe no próximo login em vez de ser desfeito");
    }
    SetSupabaseMockForTests({});
}

void TestProfileMediaPerAccount() {
    std::error_code ec;
    const auto dir = std::filesystem::temp_directory_path(ec) / ("gabcord_contas_" + std::to_string(GetCurrentProcessId()));
    std::filesystem::create_directories(dir, ec);
    const std::string antes = GetAppDataDirUtf8();
    SetAppDataDirForTests(dir.string());
    SetSupabaseMockForTests([](const std::string&, const std::string&, const std::string&) { return SupabaseMockReply{200, "[]", 0}; });
    {
        ClientCore c;
        RedeTeste::Entra(c, ContaDeTeste("a1", "Ana"));
        c.UpdateProfile("Ana", 0x112233, 0x112233, "jogando", "bio da Ana");
        c.SetLocalAvatar({'G', 'I', 'F', 1, 2, 3});
        const std::string foto_ana = c.GetSelfAvatarHash();
        c.AuthLogout();
        RedeTeste::Entra(c, ContaDeTeste("b2", "Beto"));
        const ClientConfig b = c.ConfigCopy();
        NCHECK(b.username == "Beto" && b.bio.empty() && b.custom_status.empty() && c.GetSelfAvatarHash().empty() &&
                   !std::filesystem::exists(PathFromUtf8(GetAvatarCachePath())),
               "Conta: a segunda conta não herda nome, bio, status nem foto da primeira");
        c.AuthLogout();
        RedeTeste::Entra(c, ContaDeTeste("a1", "Ana"));
        NCHECK(!foto_ana.empty() && c.GetSelfAvatarHash() == foto_ana, "Conta: voltando para a primeira, a foto dela volta");
    }
    SetSupabaseMockForTests({});
    SetAppDataDirForTests(antes);
    std::filesystem::remove_all(dir, ec);
}

} // namespace

// Chamado pelo main dos testes; devolve quantas falhas teve
int RunLoginNoNavegador() {
    // O script da página de volta rodando num navegador de verdade (Edge invisível, perfil descartável)
    const std::filesystem::path edge = L"C:\\Program Files (x86)\\Microsoft\\Edge\\Application\\msedge.exe";
    const std::filesystem::path perfil = std::filesystem::temp_directory_path() / "gabcord_teste_edge";
    LoginGoogle l([&](uint16_t porta) {
        std::wstring cmd = L"\"" + edge.wstring() + L"\" --headless=new --disable-gpu --no-first-run --virtual-time-budget=8000 --dump-dom "
                           L"--user-data-dir=\"" + perfil.wstring() + L"\" \"http://127.0.0.1:" + std::to_wstring(porta) +
                           L"/callback#access_token=" + std::wstring(40, L'a') + L"&refresh_token=r\"";
        STARTUPINFOW si{};
        si.cb = sizeof(si);
        PROCESS_INFORMATION pi{};
        if (!CreateProcessW(nullptr, cmd.data(), nullptr, nullptr, TRUE, 0, nullptr, nullptr, &si, &pi)) return;
        WaitForSingleObject(pi.hProcess, 25000);
        CloseHandle(pi.hThread);
        CloseHandle(pi.hProcess);
    }, 30);
    std::error_code ec;
    std::filesystem::remove_all(perfil, ec);
    NCHECK(l.r.ok && l.r.refresh_token == "r", "Login Google: o navegador de verdade entrega a sessão pela página do app");
    return g_nuc_failures;
}

int RunNucleoTests() {
    std::printf("\n=== Núcleo do cliente e rede: versões, protocolo, config e cache ===\n");
    g_nuc_failures = 0;
    TestUpdateVersionString();
    TestCompareVersionsHuge();
    TestPeerInfoUtf8Cut();
    TestConfigLoadWithNulls();
    TestSendFrameWithBadUtf8();
    TestConfigSaveWithBadUtf8();
    TestConfigLoadBrokenKeepsCopy();
    TestInvitePortRange();
    TestBase64RoundTrip();
    TestCloudFriendsColumns();
    TestCloudFriendsCache();
    TestCloudClockOffset();
    TestCloudPollPolicy();
    TestCloudFriendsExpiredToken();
    TestCloudRefreshWithoutProfile();
    TestNewIncomingRequest();
    TestLinkWatchdog();
    TestHalfSentFrameClosesLink();
    TestSlowFrameCountsAsAlive();
    TestSharedFrameFailures();
    TestUdpBatchDrainsQueue();
    TestBackgroundWriter();
    TestControlSender();
    TestLogoutWithDeadNetwork();
    TestShutdownDuringLogin();
    TestConfigEditOrder();
    TestLogoutForgetsFailedSend();
    TestShutdownDuringFriendRequest();
    TestEmailConfirmOnlyForPendingEmail();
    TestGoogleLoginOnlyFromOurPage();
    TestSnapshotSharesUnchangedParts();
    TestProfileMerge();
    TestProfileMediaPerAccount();
    TestPendingProfileIsPushed();
    return g_nuc_failures;
}
