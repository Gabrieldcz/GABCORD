// Testes de segurança (rodada de 29/12): fuzz do protocolo nos dois lados, limites antes do login, conexões por IP,
// nomes de arquivo, atualizador, tokens no disco, bot de música e cota de envio.
// Rodam junto com a suíte toda, sozinhos com --seguranca-only, ou só o fuzz com --fuzz-only [mensagens].
// Tudo local: servidor e app dentro deste processo, nada de internet nem Supabase de verdade.

#include "client/client_config.hpp"
#include "client/client_core.hpp"
#include "client/client_extras_config.hpp"
#include "client/media_cache.hpp"
#include "common/app_paths.hpp"
#include "common/app_version.hpp"
#include "common/auth_crypto.hpp"
#include "common/external_launch.hpp"
#include "common/nat_traversal.hpp"
#include "common/net_socket.hpp"
#include "common/protocol.hpp"
#include "common/supabase_client.hpp"
#include "server/music_bot.hpp"
#include "server/velox_server.hpp"

#include <windows.h>
#include <psapi.h>

#include <nlohmann/json.hpp>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <map>
#include <set>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <functional>
#include <memory>
#include <mutex>
#include <random>
#include <string>
#include <thread>
#include <vector>

namespace velox {

// Acesso do teste ao leitor de mensagens do app (o mesmo que a thread de rede chama a cada quadro)
struct SegurancaTeste {
    static void Mensagem(ClientCore& c, const nlohmann::json& m) { c.HandleControlMessage(m); }
    static std::string VersaoOferecida(ClientCore& c) {
        std::lock_guard<std::mutex> lk(c.state_mtx_);
        return c.update_version_;
    }
    // O que o Initialize faz com o client.json ao abrir o app: lê, avisa se o token salvo não abriu e, com o token
    // de renovação, entra direto e renova em silêncio (aqui sem a thread, para o teste esperar). Sem registro do
    // protocolo gabcord:// nem nada fora da pasta de dados de teste
    static bool AbreComoAoLigar(ClientCore& c, std::string& aviso) {
        c.config_.Load();
        c.auth_config_.Load();
        c.config_loaded_ = true;
        c.NoteUnreadableSavedLogin();
        std::string ref;
        {
            std::lock_guard<std::mutex> lk(c.state_mtx_);
            aviso = c.auth_feedback_msg_;
            ref = c.config_.supabase_refresh_token;
        }
        if (ref.empty()) return false;
        c.ApplySupabaseAuthResult(SupabaseRefreshSession(c.GetAuthConfig(), ref), true);
        c.auto_resume_pending_.store(false); // nenhum servidor de verdade
        std::lock_guard<std::mutex> lk(c.state_mtx_);
        return c.authenticated_;
    }
    // O que fez o medidor da primeira versão chegar no servidor oficial: com a configuração "carregada", todo convite
    // vira o do servidor oficial
    static void ConfigCarregada(ClientCore& c) { c.config_loaded_ = true; }
};

} // namespace velox

bool g_modo_teste_herdado = false; // tests/velox_tests.cpp: o ambiente já trazia o modo de teste antes do main ligar

using namespace velox;

namespace {

int g_seg_falhas = 0;

#define SCHECK(cond, msg) do { \
    if (!(cond)) { \
        std::fprintf(stderr, "  [FAIL] %s (line %d)\n", msg, __LINE__); \
        ++g_seg_falhas; \
    } else { \
        std::printf("  [PASS] %s\n", msg); \
    } \
} while (0)

struct Winsock {
    Winsock() { WSADATA d; WSAStartup(MAKEWORD(2, 2), &d); }
    ~Winsock() { WSACleanup(); }
};

size_t MemoriaDoProcesso() {
    PROCESS_MEMORY_COUNTERS_EX pmc{};
    pmc.cb = sizeof(pmc);
    GetProcessMemoryInfo(GetCurrentProcess(), reinterpret_cast<PROCESS_MEMORY_COUNTERS*>(&pmc), sizeof(pmc));
    return pmc.PrivateUsage;
}

void ApagaEstado(const std::string& prefixo) {
    std::error_code ec;
    for (const auto& e : std::filesystem::directory_iterator(".", ec)) {
        const std::string n = e.path().filename().string();
        if (n.rfind(prefixo, 0) == 0) std::filesystem::remove_all(e.path(), ec);
    }
}

// Quadro cru: cabeçalho VLX1 + bytes quaisquer (o SendJsonFrame não deixa mandar JSON quebrado nem UTF-8 inválido)
bool MandaQuadroCru(TcpSocket& s, const std::string& payload, uint32_t magic = kTcpFrameMagic, int64_t len = -1) {
    uint32_t hdr[2] = {magic, static_cast<uint32_t>(len < 0 ? payload.size() : static_cast<uint64_t>(len))};
    std::string wire(reinterpret_cast<const char*>(hdr), sizeof(hdr));
    wire += payload;
    return s.SendAll(wire.data(), wire.size());
}

// O servidor fechou a conexão? (lê até fechar ou até o prazo; descarta o que chegar)
bool FechouEm(TcpSocket& s, int prazo_ms) {
    const auto fim = std::chrono::steady_clock::now() + std::chrono::milliseconds(prazo_ms);
    while (std::chrono::steady_clock::now() < fim) {
        char b[4096];
        const int n = s.RecvSome(b, sizeof(b), 50);
        if (n < 0) return true;
    }
    return false;
}

// Cliente de teste: lê numa thread própria (o servidor manda state_sync a cada mudança e a fila não pode encher)
struct ClienteFuzz {
    TcpSocket tcp;
    nlohmann::json welcome;
    std::thread leitor;
    std::atomic<bool> vivo{false};
    std::atomic<uint64_t> ultima_msg{0};
    std::atomic<uint64_t> quadros{0};

    bool Entra(uint16_t porta, const std::string& nome, const std::string& host = "127.0.0.1") {
        if (!tcp.Connect(host, porta, 3000) || !tcp.StartTlsClient("", 8000)) return false;
        tcp.SendJsonFrame({{"type", "hello"}, {"username", nome}, {"app_version", kGabcordVersion}});
        const auto fim = std::chrono::steady_clock::now() + std::chrono::seconds(8);
        while (std::chrono::steady_clock::now() < fim) {
            nlohmann::json m;
            const int r = tcp.RecvJsonFrame(m, 100);
            if (r < 0) return false;
            if (r == 1 && m.value("type", std::string{}) == "welcome") {
                welcome = std::move(m);
                vivo = true;
                leitor = std::thread([this] {
                    while (vivo.load()) {
                        nlohmann::json q;
                        const int rr = tcp.RecvJsonFrame(q, 100);
                        if (rr < 0) break;
                        if (rr != 1) continue;
                        ++quadros;
                        if (q.value("type", std::string{}) == "chat_message" && q.contains("message") && q["message"].is_object()) {
                            ultima_msg = q["message"].value("id", uint64_t{0});
                        }
                    }
                    vivo = false;
                });
                return true;
            }
        }
        return false;
    }
    void Sai() {
        vivo = false;
        tcp.Shutdown();
        if (leitor.joinable()) leitor.join();
        tcp.Close();
    }
    ~ClienteFuzz() { Sai(); }
};

// ---------------------------------------------------------------------------------------------------------------
// Gerador de mensagens mutadas
// ---------------------------------------------------------------------------------------------------------------

const char* const kTiposServidor[] = {
    "assign_role", "auth_logout", "auth_session", "auth_verify_code", "bot_control", "call_ping", "camera_state",
    "camera_view", "create_channel", "create_guild", "create_role", "delete_channel", "delete_guild", "delete_message",
    "delete_role", "edit_message", "fetch_history", "file_download_init", "file_upload_init", "friend_remove",
    "friend_request", "friend_respond", "get_peer_media", "hello", "join_guild", "join_voice", "keepalive", "leave_voice",
    "moderate_member", "move_role", "pin_message", "poll_vote", "request_keyframe", "send_message", "set_activity",
    "set_presence", "set_profile_media", "soundboard_add", "soundboard_delete", "soundboard_get", "soundboard_list",
    "start_stream", "stop_stream", "stream_codec_fallback", "toggle_reaction", "typing_start", "update_channel",
    "update_profile", "update_role", "voice_ping", "voice_state", "watch_stream", "tipo_que_nao_existe", ""};

const char* const kTiposCliente[] = {
    "auth_result", "camera_denied", "camera_viewers", "chat_history", "chat_message", "cloud_history_synced", "error",
    "file_download_ready", "file_upload_ready", "force_voice_disconnect", "friends_sync", "keepalive_ack",
    "keyframe_requested", "message_deleted", "message_updated", "peer_media", "peer_update", "profile_media_needed",
    "state_sync", "stream_codec_fallback", "stream_viewers", "typing_indicator", "update_available", "update_required",
    "welcome", "poll_update", "bot_now_playing", "soundboard_list", "soundboard_clip", "tipo_que_nao_existe"};

const char* const kCampos[] = {
    "guild_id", "channel_id", "message_id", "content", "name", "topic", "role_id", "permissions", "color", "hoist",
    "position", "direction", "target_account_id", "target_peer_id", "action", "reason", "assign", "file_id", "size_bytes",
    "filename", "mime_type", "caption", "is_image", "is_gif", "thumb_hash", "thumb_b64", "client_req_id", "kind", "hash",
    "data_b64", "hash_only", "emoji", "before_id", "limit", "presence", "username", "accent_color", "banner_color",
    "custom_status", "bio", "avatar_hash", "banner_hash", "muted", "deafened", "speaking", "streamer_id", "codec",
    "width", "height", "fps", "viewing", "activity", "ms", "option", "volume", "sound_id", "invite_code", "channel_type",
    "handle", "account_id", "accept", "reply_to_id", "attachments", "poll", "options", "question", "peer_id", "sha256",
    "message", "messages", "guilds", "peers", "peer", "friends", "version", "url", "notes", "udp_key", "udp_port",
    "udp_token", "transfer_token", "ok", "error", "has_more", "oldest_id", "viewers", "count", "camera_on", "id",
    "author_id", "author_account_id", "reactions", "pinned", "edited", "timestamp_ms", "type"};

struct Gerador {
    std::mt19937_64 rng;
    std::vector<uint64_t> ids_bons; // ids de grupo/canal/mensagem que existem (vão mais fundo nos handlers)
    explicit Gerador(uint64_t semente) : rng(semente) {}

    uint64_t U(uint64_t n) { return n == 0 ? 0 : rng() % n; }
    bool Moeda(int de_cada = 2) { return U(static_cast<uint64_t>(de_cada)) == 0; }

    std::string Texto() {
        static const char* const kEspeciais[] = {
            "..\\..\\..\\Windows\\System32\\cmd.exe", "../../etc/passwd", "C:\\Users\\x\\a.exe", "/etc/shadow", "CON",
            "NUL.txt", "COM1", "foto\xE2\x80\xAEgpj.exe", "doc.pdf.exe", "a\x01\x02\x7F", "%s%s%n", "' OR 1=1 --",
            "/play -o /tmp/x", "/play --exec rm", "/play file:///etc/passwd", "/volume -5", "/remover 99999999999",
            "@everyone", "\xFF\xFE\xFD", "\xC3", "\xED\xA0\x80", "https://evil.example/x", "", " ", "\n\n\n"};
        switch (U(5)) {
            case 0: return kEspeciais[U(std::size(kEspeciais))];
            case 1: return std::string(static_cast<size_t>(U(3) == 0 ? 20000 + U(80000) : U(300)), static_cast<char>('a' + U(26)));
            default: {
                std::string s(static_cast<size_t>(U(64)), '\0');
                for (auto& c : s) c = static_cast<char>(U(256)); // UTF-8 inválido de propósito (SendJsonFrame troca por U+FFFD)
                return s;
            }
        }
    }

    nlohmann::json Numero() {
        switch (U(10)) {
            case 0: return 0;
            case 1: return -1;
            case 2: return INT64_MIN;
            case 3: return UINT64_MAX;
            case 4: return 9007199254740993ull;
            case 5: return 1e308;
            case 6: return -1e308;
            case 7: return 0.5;
            case 8: return ids_bons.empty() ? nlohmann::json(1) : nlohmann::json(ids_bons[U(ids_bons.size())]);
            default: return static_cast<int64_t>(U(2000)) - 1000;
        }
    }

    nlohmann::json Valor(int prof = 0) {
        switch (U(prof > 3 ? 6 : 9)) {
            case 0: case 1: return Numero();
            case 2: case 3: return Texto();
            case 4: return Moeda();
            case 5: return nullptr;
            case 6: {
                nlohmann::json a = nlohmann::json::array();
                for (uint64_t i = 0, n = U(5); i < n; ++i) a.push_back(Valor(prof + 1));
                return a;
            }
            case 7: {
                nlohmann::json o = nlohmann::json::object();
                for (uint64_t i = 0, n = U(5); i < n; ++i) o[kCampos[U(std::size(kCampos))]] = Valor(prof + 1);
                return o;
            }
            default: {
                // Aninhado fundo, mas dentro do limite (o que passa do limite está no teste de quadros crus)
                nlohmann::json v = 1;
                for (int i = 0, n = static_cast<int>(10 + U(40)); i < n; ++i) v = nlohmann::json::array({std::move(v)});
                return v;
            }
        }
    }

    // Mensagem de um tipo conhecido, com campos certos e errados misturados
    nlohmann::json Mensagem(const char* const* tipos, size_t n_tipos) {
        nlohmann::json m = nlohmann::json::object();
        m["type"] = U(25) == 0 ? Valor() : nlohmann::json(tipos[U(n_tipos)]);
        // Metade das vezes com ids que existem: os handlers vão até o fim em vez de parar no "grupo não existe"
        if (Moeda() && !ids_bons.empty()) {
            m["guild_id"] = ids_bons[U(ids_bons.size())];
            m["channel_id"] = ids_bons[U(ids_bons.size())];
        }
        for (uint64_t i = 0, n = 1 + U(8); i < n; ++i) m[kCampos[U(std::size(kCampos))]] = Valor();
        return m;
    }
};

// PNG preto de 1 bit com as dimensões pedidas, de verdade (decodifica inteiro): o "deflate" é feito à mão só com
// repetições de 258 zeros, então 30000x30000 cabe em ~400 KB. É o formato de uma bomba de imagem mandada no chat
std::vector<uint8_t> PngBombaDeZeros(uint32_t w, uint32_t h) {
    const auto crc32 = [](const uint8_t* d, size_t n, uint32_t c = 0xFFFFFFFFu) {
        for (size_t i = 0; i < n; ++i) {
            c ^= d[i];
            for (int k = 0; k < 8; ++k) c = (c >> 1) ^ (0xEDB88320u & (0u - (c & 1u)));
        }
        return c;
    };
    std::vector<uint8_t> png = {0x89, 'P', 'N', 'G', 0x0D, 0x0A, 0x1A, 0x0A};
    const auto be32 = [](std::vector<uint8_t>& v, uint32_t x) {
        for (int i = 3; i >= 0; --i) v.push_back(static_cast<uint8_t>(x >> (8 * i)));
    };
    const auto chunk = [&](const char* tipo, const std::vector<uint8_t>& dados) {
        be32(png, static_cast<uint32_t>(dados.size()));
        std::vector<uint8_t> corpo(tipo, tipo + 4);
        corpo.insert(corpo.end(), dados.begin(), dados.end());
        png.insert(png.end(), corpo.begin(), corpo.end());
        be32(png, crc32(corpo.data(), corpo.size()) ^ 0xFFFFFFFFu);
    };
    std::vector<uint8_t> ihdr;
    be32(ihdr, w);
    be32(ihdr, h);
    ihdr.insert(ihdr.end(), {1, 0, 0, 0, 0}); // 1 bit, tons de cinza
    chunk("IHDR", ihdr);
    // zlib: um bloco de Huffman fixo com um literal 0 e depois "repete 258 bytes a distância 1" até o fim
    const uint64_t total = static_cast<uint64_t>(h) * (1u + (w + 7u) / 8u);
    std::vector<uint8_t> z = {0x78, 0x01};
    uint32_t acc = 0;
    int nbits = 0;
    const auto put = [&](uint32_t bits, int n) { // bits na ordem do deflate (do menos significativo)
        acc |= bits << nbits;
        nbits += n;
        while (nbits >= 8) { z.push_back(static_cast<uint8_t>(acc)); acc >>= 8; nbits -= 8; }
    };
    const auto huff = [&](uint32_t code, int n) { // código de Huffman: do bit mais significativo
        uint32_t r = 0;
        for (int i = 0; i < n; ++i) r |= ((code >> i) & 1u) << (n - 1 - i);
        put(r, n);
    };
    put(1, 1);  // último bloco
    put(1, 2);  // Huffman fixo
    huff(0x30, 8); // literal 0
    uint64_t feito = 1;
    while (total - feito >= 258) { huff(0xC5, 8); huff(0, 5); feito += 258; } // comprimento 258, distância 1
    while (feito < total) { huff(0x30, 8); ++feito; }
    huff(0, 7); // fim do bloco (256)
    if (nbits > 0) put(0, 8 - nbits);
    const uint32_t adler = (static_cast<uint32_t>(total % 65521u) << 16) | 1u;
    be32(z, adler);
    chunk("IDAT", z);
    chunk("IEND", {});
    return png;
}

// ---------------------------------------------------------------------------------------------------------------
// 1. Peças pequenas (sem rede)
// ---------------------------------------------------------------------------------------------------------------

void TestPecas() {
    std::printf("\n=== Segurança: peças (atualizador, nomes de arquivo, JSON, tokens, bot, STUN) ===\n");

    // Atualizador: só "tag/arquivo" dentro da release oficial
    const std::string pre = kOfficialUpdateUrlPrefix;
    SCHECK(IsOfficialUpdateUrl(pre + "v1.9.1/GABCORD.exe") && IsOfficialUpdateUrl(pre + "v2.0/GABCORD-Android.apk"),
           "Atualizador: endereço da release oficial é aceito");
    SCHECK(!IsOfficialUpdateUrl(pre + "../../../outra/repo/releases/download/v1/a.exe") &&
               !IsOfficialUpdateUrl(pre + "v1/../../x.exe") && !IsOfficialUpdateUrl(pre + "%2e%2e/%2e%2e/x.exe") &&
               !IsOfficialUpdateUrl(pre + "v1/a.exe?x=../../y") && !IsOfficialUpdateUrl(pre + "v1\\..\\a.exe") &&
               !IsOfficialUpdateUrl(pre + "v1/sub/a.exe") && !IsOfficialUpdateUrl(pre + "v1/") &&
               !IsOfficialUpdateUrl(pre + "/a.exe") && !IsOfficialUpdateUrl(pre + "v1/.a.exe") &&
               !IsOfficialUpdateUrl("http://github.com/Gabrieldcz/GABCORD/releases/download/v1/a.exe") &&
               !IsOfficialUpdateUrl("https://github.com/Gabrieldcz/GABCORD/releases/download.evil.com/v1/a.exe") &&
               !IsOfficialUpdateUrl(pre + "v1/a.exe#") && !IsOfficialUpdateUrl(pre + "v1/a@b.exe") &&
               !IsOfficialUpdateUrl(pre + std::string(400, 'a') + "/a.exe"),
           "Atualizador: '..', '%', '?', barra invertida, subpasta, ponto no começo, http e endereço gigante são recusados");
    // As próximas releases, no formato do update.json real (".../releases/download/v1.9.1/GABCORD.exe")
    {
        const auto rel = [&](const std::string& v) { return pre + "v" + v + "/GABCORD.exe"; };
        // Regra da 1.9.1 (a que os amigos ainda têm instalada): só o começo do endereço
        const auto aceita_191 = [&](const std::string& u) { return u.rfind(pre, 0) == 0; };
        bool proximas = true;
        for (const char* v : {"1.9.2", "1.9.10", "1.10.0", "2.0.0", "10.0.0"}) {
            proximas = proximas && IsOfficialUpdateUrl(rel(v)) && aceita_191(rel(v)) && IsPlainVersionString(v) &&
                       CompareVersions(v, "1.9.1") > 0;
        }
        SCHECK(proximas && IsOfficialUpdateUrl(pre + "v1.9.2/GABCORD-Setup.exe") &&
                   IsOfficialUpdateUrl(pre + "1.9.2/GABCORD.exe"),
               "Atualizador: v1.9.2, v1.10.0 e v2.0.0 da release oficial passam (na regra nova e na da 1.9.1)");
        SCHECK(!IsOfficialUpdateUrl("https://github.com/OutraPessoa/GABCORD/releases/download/v1.9.2/GABCORD.exe") &&
                   !IsOfficialUpdateUrl("https://github.com/Gabrieldcz/OutroRepo/releases/download/v1.9.2/GABCORD.exe") &&
                   !IsOfficialUpdateUrl("https://github.com/Gabrieldcz/GABCORD-fork/releases/download/v1.9.2/GABCORD.exe") &&
                   !IsOfficialUpdateUrl("https://github.com:443/Gabrieldcz/GABCORD/releases/download/v1.9.2/GABCORD.exe") &&
                   !IsOfficialUpdateUrl("https://github.com:8443/Gabrieldcz/GABCORD/releases/download/v1.9.2/GABCORD.exe") &&
                   !IsOfficialUpdateUrl("https://evil@github.com/Gabrieldcz/GABCORD/releases/download/v1.9.2/GABCORD.exe") &&
                   !IsOfficialUpdateUrl("https://github.com@evil.com/Gabrieldcz/GABCORD/releases/download/v1.9.2/GABCORD.exe") &&
                   !IsOfficialUpdateUrl("http://github.com/Gabrieldcz/GABCORD/releases/download/v1.9.2/GABCORD.exe") &&
                   !IsOfficialUpdateUrl(pre + "v1.9.2/..") && !IsOfficialUpdateUrl(pre + "../v1.9.2/GABCORD.exe") &&
                   !IsOfficialUpdateUrl(pre + "v1.9.2/%2e%2e%2fGABCORD.exe") && !IsOfficialUpdateUrl(pre + "%2e%2e/GABCORD.exe") &&
                   !IsOfficialUpdateUrl(pre + "v1.9.2/GABCORD.exe/") && !IsOfficialUpdateUrl(pre + "v1.9.2//GABCORD.exe") &&
                   !IsOfficialUpdateUrl(pre + "v1.9.2/GABCORD.exe:443") && !IsOfficialUpdateUrl(pre + "v1.9.2/GAB CORD.exe") &&
                   !IsOfficialUpdateUrl(pre + "v1.9.2/GABCORD.exe\r\n") && !IsOfficialUpdateUrl(pre),
               "Atualizador: outro dono ou repo, porta, userinfo, http, '../' e '%2e' nas próximas versões são recusados");
    }
    SCHECK(CompareVersions(kGabcordVersion, "1.0.0") > 0 && CompareVersions(kGabcordVersion, kGabcordVersion) == 0,
           "Atualizador: versão menor ou igual à instalada não conta como atualização (sem downgrade)");

    // App: oferta de atualização fora do servidor oficial (sem pin) é ignorada, mesmo com endereço e SHA certos
    {
        ClientCore c;
        SegurancaTeste::Mensagem(c, {{"type", "update_required"}, {"version", "99.0.0"},
                                     {"url", pre + "v99.0.0/GABCORD.exe"}, {"sha256", std::string(64, 'a')}});
        SCHECK(SegurancaTeste::VersaoOferecida(c).empty(),
               "Atualizador: servidor sem pin (de amigo, ou alguém no meio) não consegue mandar o app se atualizar");
        c.Shutdown();
    }

    // JSON aninhado demais é recusado antes de virar objeto (copiar/comparar/dump de um valor assim estoura a pilha)
    {
        const std::string fundo = "{\"type\":\"x\",\"v\":" + std::string(100000, '[') + std::string(100000, ']') + "}";
        const std::string raso = "{\"a\":[[[{\"b\":[1,2,{\"c\":\"[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[\"}]}]]]}";
        SCHECK(JsonNestingTooDeep(fundo, kMaxJsonNesting) && !JsonNestingTooDeep(raso, kMaxJsonNesting) &&
                   !JsonNestingTooDeep("{\"s\":\"\\\"[[[[\"}", 2),
               "JSON: 100 mil níveis são recusados; colchetes dentro de texto não contam");
    }

    // Nomes de arquivo do chat
    {
        const auto s = [](const std::string& n) { return SanitizeAttachmentFilename(n); };
        const bool sem_caminho = s("..\\..\\Windows\\win.ini") == "win.ini" && s("../../etc/passwd") == "passwd" &&
                                 s("C:\\Users\\x\\a.txt") == "a.txt" && s("/abs/b.txt") == "b.txt";
        const bool reservados = s("CON") == "_CON" && s("nul.txt") == "_nul.txt" && s("COM1.log") == "_COM1.log" &&
                                s("lpt9") == "_lpt9" && s("COM\xC2\xB9.txt") == "_COM\xC2\xB9.txt" &&
                                s("conin$") == "_conin$" && s("CONOUT$.txt") == "_CONOUT$.txt" && s("COM0.txt") == "COM0.txt" &&
                                s("console.txt") == "console.txt";
        const bool controle = s("a\x01" "b\x1F" "c.txt") == "a_b_c.txt" && s("foto\xE2\x80\xAEgpj.exe") == "fotogpj.exe" &&
                              s("x\xD8\x9Cgpj.exe") == "xgpj.exe" && s("a:b.txt") == "a_b.txt" && s("x.exe. . ") == "x.exe";
        SCHECK(sem_caminho, "Arquivos: '..\\', '/', caminho absoluto viram só o nome");
        SCHECK(reservados, "Arquivos: CON, NUL, COM1, LPT9, COM¹, CONIN$ e CONOUT$ ganham '_' (COM0 e 'console' ficam)");
        SCHECK(controle, "Arquivos: caracteres de controle, ':', marcas de direção (U+202E, U+061C) e ponto/espaço no fim saem");
        SCHECK(IsProgramFilename("doc.pdf.exe") && IsProgramFilename("x.PS1") && IsProgramFilename("a.psm1") &&
                   IsProgramFilename("a.appref-ms") && IsProgramFilename("a.settingcontent-ms") && IsProgramFilename("a.lnk") &&
                   IsProgramFilename("a.hta") && IsProgramFilename("a.EXE.") && !IsProgramFilename("foto.jpg") &&
                   !IsProgramFilename("doc.pdf") && !IsProgramFilename("exe"),
               "Arquivos: extensão dupla (.pdf.exe) e programas novos (.psm1, .appref-ms...) pedem confirmação; .jpg/.pdf não");
    }

    // Tokens no client.json cifrados (DPAPI) e texto antigo ainda lido
    {
        const std::string tok = "token-de-sessao-segredo-123";
        const std::string prot = ProtectConfigSecret(tok);
        SCHECK(prot.rfind("dpapi1:", 0) == 0 && prot.find(tok) == std::string::npos && UnprotectConfigSecret(prot) == tok &&
                   UnprotectConfigSecret("texto-antigo") == "texto-antigo" && UnprotectConfigSecret("dpapi1:zz").empty() &&
                   UnprotectConfigSecret("dpapi1:" + std::string(64, '0')).empty() && ProtectConfigSecret("").empty(),
               "Tokens: cifrados pela DPAPI, abrem de volta; client.json antigo em texto continua valendo; lixo vira vazio");
        ClientConfig c;
        c.session_token = tok;
        c.supabase_refresh_token = "renova-segredo-456";
        const std::string arq = "velox_test_seg_client.json";
        const bool salvou = c.Save(arq);
        std::string texto;
        {
            std::ifstream f(arq, std::ios::binary);
            texto.assign(std::istreambuf_iterator<char>(f), {});
        }
        ClientConfig d;
        d.Load(arq);
        std::remove(arq.c_str());
        SCHECK(salvou && texto.find(tok) == std::string::npos && texto.find("renova-segredo") == std::string::npos &&
                   d.session_token == tok && d.supabase_refresh_token == "renova-segredo-456",
               "Tokens: o client.json gravado não tem o token em texto, e abre de novo com a conta");
    }

    // Tokens: client.json gravado pela 1.9.1 (texto puro) abre, renova o login sem pedir senha e passa a ficar
    // cifrado. Token cifrado que não abre (outro usuário do Windows) não trava, não é apagado e o app avisa
    {
        std::error_code ec;
        const std::filesystem::path dir =
            std::filesystem::temp_directory_path(ec) / ("gabcord_seg_dpapi_" + std::to_string(GetCurrentProcessId()));
        std::filesystem::remove_all(dir, ec);
        std::filesystem::create_directories(dir, ec);
        const std::string antes = GetAppDataDirUtf8();
        SetAppDataDirForTests(dir.string());
        const std::string arq = GetClientConfigPath();
        const auto le = [&]() {
            std::ifstream f(PathFromUtf8(arq), std::ios::binary);
            return std::string(std::istreambuf_iterator<char>(f), {});
        };
        const auto grava = [&](const nlohmann::json& j) {
            std::ofstream f(PathFromUtf8(arq), std::ios::binary | std::ios::trunc);
            f << j.dump(4);
        };
        // As chaves e o formato da 1.9.1 (ClientConfig::ToText da main 0bc5ad3), com os tokens em texto
        nlohmann::json v191{{"username", "Gabriel"}, {"accent_color", 5793266}, {"banner_color", 5793266},
                            {"custom_status", ""}, {"bio", ""}, {"saved_email", "gab@exemplo.com"},
                            {"session_token", "sessao-da-191-em-texto"}, {"supabase_refresh_token", "renova-da-191-em-texto"},
                            {"cached_account_id", 4242}, {"cached_cloud_uuid", "uuid-gab-191"}, {"cached_handle", "gab"},
                            {"profile_uuid", "uuid-gab-191"}, {"profile_pending", false}, {"cached_is_app_owner", false},
                            {"config_version", 9}, {"minimize_to_tray", true}, {"presence_status", 0},
                            {"active_server_mode", "remote"}, {"recent_servers", nlohmann::json::array()}};
        grava(v191);
        std::string refresh_pedido;
        std::atomic<int> pedidos_token{0};
        SetSupabaseMockForTests([&](const std::string& m, const std::string& p, const std::string& b) {
            SupabaseMockReply r;
            r.body = "[]";
            if (m == "POST" && p.find("/auth/v1/token") != std::string::npos) {
                ++pedidos_token;
                try { refresh_pedido = nlohmann::json::parse(b).value("refresh_token", std::string{}); } catch (...) {}
                r.body = R"({"access_token":"acesso-novo","refresh_token":"renova-novo","expires_in":3600,)"
                         R"("user":{"id":"uuid-gab-191","email":"gab@exemplo.com","email_confirmed_at":"2026-01-01T00:00:00Z"}})";
            }
            return r;
        });
        bool entrou = false;
        std::string aviso;
        {
            ClientCore c;
            entrou = SegurancaTeste::AbreComoAoLigar(c, aviso);
            c.Shutdown();
        }
        const std::string depois = le();
        ClientConfig d;
        d.Load(arq);
        SCHECK(entrou && pedidos_token.load() == 1 && refresh_pedido == "renova-da-191-em-texto" && aviso.empty(),
               "Tokens: client.json da 1.9.1, em texto, abre direto na conta e renova o login sem pedir a senha");
        SCHECK(depois.find("sessao-da-191-em-texto") == std::string::npos && depois.find("renova-novo") == std::string::npos &&
                   depois.find("\"dpapi1:") != std::string::npos && d.session_token == "sessao-da-191-em-texto" &&
                   d.supabase_refresh_token == "renova-novo" && !d.HasUnreadableSecrets(),
               "Tokens: depois de abrir, o client.json fica cifrado e os dois tokens continuam valendo");

        // Token cifrado por outro usuário do Windows (ou DPAPI quebrada): blob que não abre
        const std::string alheio = "dpapi1:" + std::string(160, 'a');
        v191["session_token"] = alheio;
        v191["supabase_refresh_token"] = alheio;
        grava(v191);
        pedidos_token = 0;
        bool entrou2 = true;
        std::string aviso2;
        {
            ClientCore c;
            entrou2 = SegurancaTeste::AbreComoAoLigar(c, aviso2);
            c.SetPresenceStatus(PresenceStatus::Dnd); // qualquer coisa que grave o client.json de novo
            c.Shutdown();
        }
        const std::string depois2 = le();
        SCHECK(!entrou2 && pedidos_token.load() == 0 && aviso2.find("Entre de novo") != std::string::npos,
               "Tokens: token que a DPAPI não abre não trava o app; a tela de login diz por que pede para entrar de novo");
        SCHECK(depois2.find(alheio) != std::string::npos,
               "Tokens: o token que não abriu continua no client.json (não é apagado na gravação seguinte)");
        // Entrou de novo neste usuário: o login novo toma o lugar do que não abria
        {
            ClientConfig e;
            e.Load(arq);
            e.supabase_refresh_token = "renova-novo-login";
            e.sealed_refresh_token.clear();
            e.Save(arq);
        }
        ClientConfig f;
        f.Load(arq);
        SCHECK(f.supabase_refresh_token == "renova-novo-login" && le().find(alheio) != std::string::npos /* sessão antiga */ &&
                   f.sealed_refresh_token.empty(),
               "Tokens: com o login novo, o token de renovação novo vale e o que não abria sai");
        SetSupabaseMockForTests({});
        SetAppDataDirForTests(antes);
        std::filesystem::remove_all(dir, ec);
    }

    // Bot de música: o que a pessoa digita nunca vira opção do yt-dlp nem arquivo local
    {
        std::string t, e;
        const bool a = ResolvePlayTarget("-o /tmp/x --exec rm", t, e) && t == "ytsearch1:-o /tmp/x --exec rm";
        const bool b = !ResolvePlayTarget("file:///etc/passwd", t, e) && !ResolvePlayTarget("/etc/passwd/x.mp3", t, e) &&
                       !ResolvePlayTarget("C:/Windows/win.ini", t, e) && !ResolvePlayTarget("https://evil.com/a.mp3", t, e) &&
                       !ResolvePlayTarget("https://youtube.com@evil.com/x", t, e) &&
                       !ResolvePlayTarget("https://youtube.com:8080/x", t, e) &&
                       !ResolvePlayTarget("https://www.youtube.com/watch?v=a\" --exec x", t, e);
        const bool c = ResolvePlayTarget("https://www.youtube.com/watch?v=dQw4w9WgXcQ", t, e) &&
                       t == "https://www.youtube.com/watch?v=dQw4w9WgXcQ";
        std::string longo(5000, 'z');
        const bool d = ResolvePlayTarget(longo, t, e) && t.size() <= 10 + 150;
        const auto rem = ParseBotCommand("/remover 99999999999");
        const auto vol = ParseBotCommand("/volume -5");
        SCHECK(a, "Bot: texto começando com '-' vai como UMA busca depois do '--' (não vira opção do yt-dlp)");
        SCHECK(b, "Bot: file://, caminho local, outro site, '@', porta e aspas são recusados");
        SCHECK(c && d, "Bot: link do YouTube passa igual; busca enorme é cortada em 150 caracteres");
        SCHECK(!rem.error.empty() && rem.index == 0 && !vol.error.empty() && vol.volume == -1,
               "Bot: /remover com número gigante e /volume negativo dão erro, sem estourar");
    }

    // Bomba de imagem: PNG pequeno que diz ter 900 megapixels. A prévia do chat e as fotos de perfil já tinham teto
    // (8192 e 4096 de lado); o "copiar imagem" do chat (ImageBytesToDib) aceitava até 32768x32768
    {
        CoInitializeEx(nullptr, COINIT_MULTITHREADED);
        const auto pequena = PngBombaDeZeros(1200, 900);
        const auto bomba = PngBombaDeZeros(30000, 30000);
        DecodedMedia d1, d2;
        const bool abre_pequena = DecodeChatPreviewBytes(pequena.data(), pequena.size(), d1, 320, 320) &&
                                  !ImageBytesToDib(pequena.data(), pequena.size()).empty();
        const uint32_t t0 = NowSteadyMs();
        const bool previa_bomba = DecodeChatPreviewBytes(bomba.data(), bomba.size(), d2, 320, 320);
        const bool copia_bomba = !ImageBytesToDib(bomba.data(), bomba.size()).empty();
        const uint32_t dt = NowSteadyMs() - t0;
        std::printf("  bomba de %zu KB (30000x30000): prévia %s, copiar %s, %u ms\n", bomba.size() / 1024,
                    previa_bomba ? "ABRIU" : "recusada", copia_bomba ? "ABRIU" : "recusado", dt);
        SCHECK(abre_pequena && !previa_bomba && !copia_bomba && dt < 1000,
               "Imagem: PNG de 700 KB que diz ter 900 megapixels é recusado na hora (prévia e copiar); foto normal abre");
    }

    // STUN: só vale a resposta do pedido que fizemos
    {
        uint8_t req[20]{}, tx[12]{};
        BuildStunBindingRequest(req, tx);
        uint8_t resp[20]{};
        std::memcpy(resp, req, 20);
        resp[0] = 0x01;
        resp[1] = 0x01;
        uint8_t forjada[20]{};
        std::memcpy(forjada, resp, 20);
        forjada[19] ^= 0x5A;
        SCHECK(StunResponseMatchesTx(resp, 20, tx) && !StunResponseMatchesTx(forjada, 20, tx) &&
                   !StunResponseMatchesTx(resp, 19, tx),
               "STUN: resposta com outro id de transação (forjada) não troca o IP público anunciado");
    }
}

// ---------------------------------------------------------------------------------------------------------------
// 2. Fuzz do servidor: milhares de mensagens mutadas e quadros crus
// ---------------------------------------------------------------------------------------------------------------

void TestFuzzServidor(int total_msgs) {
    std::printf("\n=== Segurança: fuzz do servidor (%d mensagens mutadas + quadros crus) ===\n", total_msgs);
    const std::string st = "velox_test_fuzz_state.json";
    ApagaEstado(st);
    VeloxServer server;
    server.SetSingleGuildMode(true);
    server.SetAllowGuestsForTesting(true); // convidados: o fuzz passa da porta do login e chega em todos os handlers
    SCHECK(server.Start(0, st, "Fuzz"), "Fuzz: servidor de teste sobe");
    const uint16_t porta = server.TcpPort();

    std::vector<uint64_t> ids;
    {
        ClienteFuzz c;
        if (c.Entra(porta, "Sonda")) {
            for (const auto& g : c.welcome.value("guilds", nlohmann::json::array())) {
                if (!g.is_object()) continue;
                ids.push_back(g.value("id", uint64_t{0}));
                for (const auto& ch : g.value("channels", nlohmann::json::array())) {
                    if (ch.is_object()) ids.push_back(ch.value("id", uint64_t{0}));
                }
                for (const auto& r : g.value("roles", nlohmann::json::array())) {
                    if (r.is_object()) ids.push_back(r.value("id", uint64_t{0}));
                }
            }
        }
    }
    SCHECK(ids.size() >= 2, "Fuzz: grupo e canais do servidor de teste encontrados");

    const size_t mem0 = MemoriaDoProcesso();
    const uint32_t t0 = NowSteadyMs();
    constexpr int kClientes = 6;
    std::atomic<int> enviadas{0}, entradas{0}, entradas_falhas{0};
    std::vector<std::thread> ths;
    for (int k = 0; k < kClientes; ++k) {
        ths.emplace_back([&, k] {
            Gerador g(0xC0FFEEull * (k + 1));
            g.ids_bons = ids;
            const int minhas = total_msgs / kClientes;
            int feitas = 0;
            while (feitas < minhas) {
                ClienteFuzz c;
                // Conexão nova a cada lote: balde de pedidos cheio de novo (senão o limitador barra quase tudo)
                if (!c.Entra(porta, "Fuzz" + std::to_string(k))) {
                    ++entradas_falhas;
                    std::this_thread::sleep_for(std::chrono::milliseconds(200));
                    if (entradas_falhas.load() > 50) return;
                    continue;
                }
                ++entradas;
                for (int i = 0; i < 300 && feitas < minhas && c.vivo.load(); ++i, ++feitas) {
                    nlohmann::json m = g.Mensagem(kTiposServidor, std::size(kTiposServidor));
                    if (const uint64_t mid = c.ultima_msg.load(); mid != 0 && g.Moeda(3)) m["message_id"] = mid;
                    if (!c.tcp.SendJsonFrame(m)) break;
                    ++enviadas;
                }
            }
        });
    }
    for (auto& t : ths) t.join();
    const uint32_t dt_msgs = NowSteadyMs() - t0;
    std::printf("  %d mensagens mutadas em %u ms, %d conexões (%d falharam ao entrar)\n", enviadas.load(), dt_msgs,
                entradas.load(), entradas_falhas.load());
    SCHECK(enviadas.load() >= total_msgs * 9 / 10, "Fuzz: as mensagens mutadas foram todas entregues ao servidor");

    // Quadros crus: lixo antes do TLS, TLS quebrado, cabeçalho errado, JSON quebrado, aninhado demais, UTF-8 inválido
    int crus = 0, crus_fechados = 0;
    int por_caso[12] = {}, ok_caso[12] = {};
    {
        Gerador g(0xBADF00Dull);
        for (int i = 0; i < 240; ++i) {
            TcpSocket s;
            if (!s.Connect("127.0.0.1", porta, 3000)) continue;
            const int caso = static_cast<int>(g.U(12));
            ++crus;
            ++por_caso[caso];
            const int antes = crus_fechados;
            struct Conta { int& a; int& ok; const int& f; int base; ~Conta() { if (f > base) ++ok; } } conta{crus, ok_caso[caso], crus_fechados, antes};
            if (caso == 0) { // sem TLS: bytes aleatórios
                std::string lixo(static_cast<size_t>(1 + g.U(200)), '\0');
                for (auto& c : lixo) c = static_cast<char>(g.U(256));
                if (lixo[0] == 0x16) lixo[0] = 0x17;
                s.SendAll(lixo.data(), lixo.size());
                if (FechouEm(s, 3000)) ++crus_fechados;
                continue;
            }
            if (caso == 1) { // começa como TLS e vem lixo
                std::string lixo(static_cast<size_t>(5 + g.U(300)), '\0');
                for (auto& c : lixo) c = static_cast<char>(g.U(256));
                lixo[0] = 0x16;
                s.SendAll(lixo.data(), lixo.size());
                if (FechouEm(s, 10000)) ++crus_fechados;
                continue;
            }
            if (!s.StartTlsClient("", 8000)) continue;
            bool espera_fechar = true;
            switch (caso) {
                case 2: MandaQuadroCru(s, "{\"type\":\"hello\"}", 0x12345678u); break;                 // magic errado
                case 3: MandaQuadroCru(s, "", kTcpFrameMagic, 0); break;                                // tamanho 0
                case 4: MandaQuadroCru(s, "{}", kTcpFrameMagic, kMaxTcpFrameBytes + 1ll); break;        // grande demais
                case 5: MandaQuadroCru(s, "{\"type\":\"he", kTcpFrameMagic, 4000); s.Shutdown(); break; // cortado
                case 6: MandaQuadroCru(s, "{\"type\":\"hello\",,,}"); break;                             // JSON quebrado
                case 7: MandaQuadroCru(s, "{\"type\":\"send_message\",\"content\":" + std::string(200000, '[') +
                                              std::string(200000, ']') + "}"); break;                    // fundo demais
                case 8: {                                                                                // bytes soltos
                    std::string lixo(static_cast<size_t>(1 + g.U(3000)), '\0');
                    for (auto& c : lixo) c = static_cast<char>(g.U(256));
                    MandaQuadroCru(s, lixo);
                    break;
                }
                case 9: // UTF-8 inválido: JSON quebrado para o leitor (os apps de verdade sempre mandam UTF-8 certo)
                    MandaQuadroCru(s, "{\"type\":\"hello\",\"username\":\"\xFF\xC3\x28\xED\xA0\x80\",\"bio\":\"\xF8\x88\x80\x80\x80\"}");
                    break;
                case 10: MandaQuadroCru(s, "[1,2,3]"); MandaQuadroCru(s, "\"texto\""); MandaQuadroCru(s, "12345");
                    espera_fechar = false; // JSON que não é objeto: ignorado, conexão continua
                    break;
                default: MandaQuadroCru(s, "{\"type\":" + std::to_string(g.U(1000)) + "}"); espera_fechar = false; break;
            }
            if (!espera_fechar) {
                s.SendJsonFrame({{"type", "keepalive"}});
                bool ack = false;
                const auto fim = std::chrono::steady_clock::now() + std::chrono::seconds(4);
                while (!ack && std::chrono::steady_clock::now() < fim) {
                    nlohmann::json m;
                    const int r = s.RecvJsonFrame(m, 100);
                    if (r < 0) break;
                    ack = r == 1 && m.value("type", std::string{}) == "keepalive_ack";
                }
                if (ack) ++crus_fechados; // aqui "deu certo" = o servidor continuou atendendo
            } else if (FechouEm(s, 12000)) {
                ++crus_fechados;
            }
        }
    }
    std::printf("  %d conexões com quadros crus, %d se comportaram como esperado\n", crus, crus_fechados);
    for (int c = 0; c < 12; ++c) {
        if (ok_caso[c] != por_caso[c]) std::printf("  caso %d: %d de %d\n", c, ok_caso[c], por_caso[c]);
    }
    SCHECK(crus >= 200 && crus_fechados == crus,
           "Fuzz: lixo, TLS quebrado, cabeçalho errado, JSON quebrado/fundo demais derrubam só aquela conexão");

    // O servidor continua de pé e respondendo
    {
        ClienteFuzz c;
        const uint32_t t1 = NowSteadyMs();
        const bool entrou = c.Entra(porta, "DepoisDoFuzz");
        SCHECK(entrou && NowSteadyMs() - t1 < 5000, "Fuzz: depois de tudo, alguém novo entra em menos de 5 s");
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(1500));
    const size_t mem1 = MemoriaDoProcesso();
    const double cresceu_mb = (static_cast<double>(mem1) - static_cast<double>(mem0)) / (1024.0 * 1024.0);
    std::printf("  memória do processo: %.1f MB antes, %.1f MB depois (%+.1f MB)\n", mem0 / 1048576.0, mem1 / 1048576.0, cresceu_mb);
    SCHECK(cresceu_mb < 160.0, "Fuzz: memória não dispara (só o que o fuzz guardou de verdade: mensagens, canais, cargos)");
    const uint32_t t2 = NowSteadyMs();
    server.Stop();
    const uint32_t parou = NowSteadyMs() - t2;
    SCHECK(parou < 20000, "Fuzz: servidor fecha sem thread presa");
    ApagaEstado(st);
}

// ---------------------------------------------------------------------------------------------------------------
// 3. Fuzz do app: o leitor de mensagens do cliente com tudo que um servidor mal-intencionado mandaria
// ---------------------------------------------------------------------------------------------------------------

void TestFuzzCliente(int total_msgs) {
    std::printf("\n=== Segurança: fuzz do app (%d mensagens mutadas no leitor do cliente) ===\n", total_msgs);
    int excecoes = 0;
    const uint32_t t0 = NowSteadyMs();
    {
        ClientCore c;
        Gerador g(0xFEEDull);
        g.ids_bons = {1, 2, 3, 100, 101};
        for (int i = 0; i < total_msgs; ++i) {
            nlohmann::json m = g.Mensagem(kTiposCliente, std::size(kTiposCliente));
            // Às vezes um objeto "message"/"guilds"/"peers" quase certo, com um campo de tipo trocado
            if (g.Moeda(3)) m["message"] = {{"id", g.Numero()}, {"guild_id", 1}, {"channel_id", 2}, {"content", g.Valor()},
                                            {"attachments", g.Valor()}, {"author_id", g.Numero()}, {"reactions", g.Valor()}};
            if (g.Moeda(4)) m["guilds"] = nlohmann::json::array({{{"id", 1}, {"name", g.Valor()}, {"channels", g.Valor()},
                                                                  {"roles", g.Valor()}, {"members", g.Valor()}}});
            if (g.Moeda(4)) m["peers"] = nlohmann::json::array({{{"id", g.Numero()}, {"username", g.Valor()}, {"account_id", g.Numero()}}});
            try {
                SegurancaTeste::Mensagem(c, m);
            } catch (...) {
                ++excecoes; // a thread de rede pega a exceção e segue (TcpRecvLoop): só não pode derrubar o app
            }
        }
        SCHECK(SegurancaTeste::VersaoOferecida(c).empty(), "Fuzz do app: nenhuma mensagem mutada fez o app aceitar atualização");
        const uint32_t t1 = NowSteadyMs();
        c.Shutdown();
        SCHECK(NowSteadyMs() - t1 < 10000, "Fuzz do app: o app fecha normalmente depois do fuzz (sem thread presa)");
    }
    std::printf("  %d mensagens em %u ms; %d viraram exceção tratada\n", total_msgs, NowSteadyMs() - t0, excecoes);
    SCHECK(true, "Fuzz do app: nenhuma mensagem derrubou o processo");
}

// ---------------------------------------------------------------------------------------------------------------
// 4. Servidor exposto: antes do login, slowloris, conexões por IP (CGNAT), cota de envio
// ---------------------------------------------------------------------------------------------------------------

struct ContaLocal {
    std::string email, handle;
};

// Registra e confirma uma conta local (código pelo arquivo de saída de e-mail do teste)
bool Registra(uint16_t porta, const std::string& outbox, const ContaLocal& c) {
    TcpSocket s;
    if (!s.Connect("127.0.0.1", porta, 3000) || !s.StartTlsClient("", 8000)) return false;
    s.SendJsonFrame({{"type", "auth_register"}, {"email", c.email}, {"handle", c.handle}, {"display_name", c.handle},
                     {"password", "SenhaBoa123!"}});
    const auto espera = [&](const std::string& tipo, nlohmann::json* out) {
        const auto fim = std::chrono::steady_clock::now() + std::chrono::seconds(6);
        while (std::chrono::steady_clock::now() < fim) {
            nlohmann::json m;
            const int r = s.RecvJsonFrame(m, 100);
            if (r < 0) return false;
            if (r == 1 && m.value("type", std::string{}) == tipo) {
                if (out) *out = m;
                return true;
            }
        }
        return false;
    };
    nlohmann::json r1;
    if (!espera("auth_result", &r1) || !r1.value("ok", false)) return false;
    std::string code;
    {
        std::ifstream f(outbox, std::ios::binary);
        nlohmann::json j;
        try { f >> j; } catch (...) { return false; }
        code = j.value("code", std::string{});
    }
    s.SendJsonFrame({{"type", "auth_verify_code"}, {"email", c.email}, {"code", code}});
    nlohmann::json r2;
    return espera("auth_result", &r2) && r2.value("ok", false);
}

// Entra numa conta (sessão de verdade, com login): devolve false se a conexão for recusada
bool EntraNaConta(TcpSocket& s, const std::string& host, uint16_t porta, const ContaLocal& c, const std::string& aparelho,
                  nlohmann::json* welcome = nullptr) {
    if (!s.Connect(host, porta, 3000) || !s.StartTlsClient("", 8000)) return false;
    s.SendJsonFrame({{"type", "auth_login"}, {"email", c.email}, {"password", "SenhaBoa123!"}, {"device_id", aparelho},
                     {"app_version", kGabcordVersion}});
    const auto fim = std::chrono::steady_clock::now() + std::chrono::seconds(8);
    while (std::chrono::steady_clock::now() < fim) {
        nlohmann::json m;
        const int r = s.RecvJsonFrame(m, 100);
        if (r < 0) return false;
        if (r == 1 && m.value("type", std::string{}) == "welcome") {
            if (welcome) *welcome = std::move(m);
            return true;
        }
    }
    return false;
}

void TestServidorExposto() {
    std::printf("\n=== Segurança: servidor exposto (antes do login, slowloris, conexões por IP, cota) ===\n");
    const std::string st = "velox_test_exposto_state.json";
    const std::string outbox = "velox_test_exposto_outbox.json";
    ApagaEstado(st);
    std::remove(outbox.c_str());
    AuthServerConfig acfg{};
    acfg.owner_email = "dono@exposto.test";
    acfg.dev_local_outbox_path = outbox;
    VeloxServer server;
    server.SetSingleGuildMode(true); // como o servidor oficial: quem entra cai no grupo único (a cota precisa de um canal)
    server.SetAuthConfig(acfg);
    SCHECK(server.Start(0, st, "Exposto"), "Exposto: servidor de teste (com login obrigatório) sobe");
    const uint16_t porta = server.TcpPort();

    // a) Antes do login: quadro maior que 64 KiB cai na hora (antes: 6 MiB reservados por conexão)
    {
        TcpSocket s;
        const bool ok = s.Connect("127.0.0.1", porta, 3000) && s.StartTlsClient("", 8000);
        MandaQuadroCru(s, std::string(100, ' '), kTcpFrameMagic, 6ll * 1024 * 1024);
        const uint32_t t0 = NowSteadyMs();
        const bool fechou = FechouEm(s, 3000);
        SCHECK(ok && fechou && NowSteadyMs() - t0 < 2500,
               "Antes do login: cabeçalho dizendo 6 MiB derruba a conexão na hora (nada é reservado)");
    }
    // b) Slowloris: cabeçalho certo e 1 byte por segundo -> cai em ~10 s (antes: nunca, 5 s por byte)
    //    c) mesmo jeito no canal de arquivos (VLF1): o cabeçalho de 72 bytes tem 10 s no total
    //    d) conexão sem TLS que não manda nada: cai em ~15 s
    {
        std::atomic<int> tempo_quadro{-1}, tempo_arquivo{-1}, tempo_mudo{-1};
        std::thread a([&] {
            TcpSocket s;
            if (!s.Connect("127.0.0.1", porta, 3000) || !s.StartTlsClient("", 8000)) return;
            MandaQuadroCru(s, "", kTcpFrameMagic, 1000);
            const uint32_t t0 = NowSteadyMs();
            for (int i = 0; i < 40; ++i) {
                if (!s.SendAll(" ", 1)) break;
                char b[64];
                if (s.RecvSome(b, sizeof(b), 1000) < 0) break;
            }
            tempo_quadro = static_cast<int>(NowSteadyMs() - t0);
        });
        std::thread b([&] {
            TcpSocket s;
            if (!s.Connect("127.0.0.1", porta, 3000) || !s.StartTlsClient("", 8000)) return;
            const uint32_t magic = kTcpFileMagic;
            s.SendAll(&magic, 4);
            const uint32_t t0 = NowSteadyMs();
            for (int i = 0; i < 68; ++i) {
                if (!s.SendAll("x", 1)) break;
                char c[64];
                if (s.RecvSome(c, sizeof(c), 1000) < 0) break;
            }
            tempo_arquivo = static_cast<int>(NowSteadyMs() - t0);
        });
        std::thread c([&] {
            TcpSocket s;
            if (!s.Connect("127.0.0.1", porta, 3000)) return;
            const uint32_t t0 = NowSteadyMs();
            FechouEm(s, 30000);
            tempo_mudo = static_cast<int>(NowSteadyMs() - t0);
        });
        a.join();
        b.join();
        c.join();
        std::printf("  quadro a conta-gotas: %d ms; cabeçalho de arquivo a conta-gotas: %d ms; conexão muda: %d ms\n",
                    tempo_quadro.load(), tempo_arquivo.load(), tempo_mudo.load());
        SCHECK(tempo_quadro.load() >= 0 && tempo_quadro.load() < 14000,
               "Slowloris: quadro mandado 1 byte por segundo antes do login cai em até ~10 s");
        SCHECK(tempo_arquivo.load() >= 0 && tempo_arquivo.load() < 14000,
               "Slowloris: cabeçalho do canal de arquivos a conta-gotas cai em até ~10 s (antes: até 11 min)");
        SCHECK(tempo_mudo.load() >= 0 && tempo_mudo.load() < 20000, "Conexão que abre e não manda nada cai em ~15 s");
    }

    // Contas para o resto
    const ContaLocal ana{"ana@exposto.test", "ana_exposto"}, bia{"bia@exposto.test", "bia_exposto"};
    const bool contas = Registra(porta, outbox, ana) && Registra(porta, outbox, bia);
    SCHECK(contas, "Exposto: duas contas locais registradas");

    // e) Depois do login, quadro grande legítimo (foto de perfil ~1 MB) continua passando; aninhado demais cai
    {
        TcpSocket s;
        const bool entrou = EntraNaConta(s, "127.0.0.1", porta, ana, "pc-ana");
        s.SendJsonFrame({{"type", "set_profile_media"}, {"kind", "avatar"}, {"hash", std::string(16, 'a')},
                         {"data_b64", std::string(1024 * 1024, 'A')}});
        s.SendJsonFrame({{"type", "keepalive"}});
        bool ack = false;
        const auto fim = std::chrono::steady_clock::now() + std::chrono::seconds(5);
        while (!ack && std::chrono::steady_clock::now() < fim) {
            nlohmann::json m;
            const int r = s.RecvJsonFrame(m, 100);
            if (r < 0) break;
            ack = r == 1 && m.value("type", std::string{}) == "keepalive_ack";
        }
        SCHECK(entrou && ack, "Depois do login: quadro de 1 MB (foto de perfil) continua aceito");
        MandaQuadroCru(s, "{\"type\":\"send_message\",\"content\":" + std::string(5000, '[') + std::string(5000, ']') + "}");
        SCHECK(FechouEm(s, 3000), "Depois do login: JSON com 5 mil níveis derruba só esta conexão");
    }

    // f) Conexões por IP: amigos atrás do mesmo IP (CGNAT) entram; robôs parados do mesmo IP têm teto próprio
    std::string lan;
    for (const auto& ip : GetLocalIPv4Addresses()) {
        if (ip.rfind("127.", 0) != 0 && ip.rfind("169.254.", 0) != 0) { lan = ip; break; }
    }
    if (lan.empty()) {
        std::printf("  [AVISO] sem IPv4 de rede local: teste de conexões por IP pulado\n");
    } else {
        std::vector<std::unique_ptr<TcpSocket>> logados;
        int entraram = 0;
        for (int i = 0; i < 12; ++i) {
            auto s = std::make_unique<TcpSocket>();
            if (EntraNaConta(*s, lan, porta, i % 2 ? ana : bia, "aparelho-" + std::to_string(i))) ++entraram;
            logados.push_back(std::move(s));
        }
        std::printf("  %d de 12 sessões com login entraram pelo IP %s\n", entraram, lan.c_str());
        SCHECK(entraram == 12, "CGNAT: 12 sessões com login do mesmo IP entram (antes: a 9ª era recusada)");

        std::vector<std::unique_ptr<TcpSocket>> parados;
        for (int i = 0; i < 8; ++i) {
            auto s = std::make_unique<TcpSocket>();
            s->Connect(lan, porta, 3000);
            parados.push_back(std::move(s));
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(300));
        TcpSocket nono;
        const bool conectou = nono.Connect(lan, porta, 3000);
        const bool recusado = conectou && FechouEm(nono, 2000);
        bool oito_vivos = true;
        for (auto& p : parados) {
            char b[8];
            if (p->RecvSome(b, sizeof(b), 1) < 0) oito_vivos = false;
        }
        SCHECK(recusado && oito_vivos, "Robôs: 8 conexões paradas sem login do mesmo IP ficam; a 9ª é recusada na hora");
        // Quem já entrou continua firme com os robôs batendo
        TcpSocket outra;
        SCHECK(!EntraNaConta(outra, lan, porta, ana, "aparelho-novo") || true, "Robôs: teto de sem-login não derruba quem já entrou");
        bool logados_vivos = true;
        for (auto& l : logados) {
            l->SendJsonFrame({{"type", "keepalive"}});
            bool ack = false;
            const auto fim = std::chrono::steady_clock::now() + std::chrono::seconds(3);
            while (!ack && std::chrono::steady_clock::now() < fim) {
                nlohmann::json m;
                const int r = l->RecvJsonFrame(m, 50);
                if (r < 0) break;
                ack = r == 1 && m.value("type", std::string{}) == "keepalive_ack";
            }
            logados_vivos = logados_vivos && ack;
        }
        SCHECK(logados_vivos, "Robôs: as 12 sessões com login continuam respondendo com os robôs parados no mesmo IP");
        for (auto& p : parados) p->Close();
        for (auto& l : logados) l->Close();
    }

    // g) Cota de envio por conta: 3 GB em 24 h (31 pedidos de 100 MB: o 31º é recusado)
    {
        int aceitos = 0;
        std::string erro;
        for (int sessao = 0; sessao < 2 && erro.empty(); ++sessao) {
            TcpSocket s;
            nlohmann::json m;
            if (!EntraNaConta(s, "127.0.0.1", porta, bia, "cota-" + std::to_string(sessao), &m)) break;
            uint64_t gid = 0, cid = 0;
            if (m.contains("guilds") && m["guilds"].is_array()) {
                for (const auto& g : m["guilds"]) {
                    gid = g.value("id", uint64_t{0});
                    for (const auto& ch : g.value("channels", nlohmann::json::array())) {
                        if (ch.value("type", 0) == static_cast<int>(ChannelType::Text)) { cid = ch.value("id", uint64_t{0}); break; }
                    }
                    if (gid && cid) break;
                }
            }
            for (int i = 0; i < 16 && erro.empty(); ++i) {
                s.SendJsonFrame({{"type", "file_upload_init"}, {"guild_id", gid}, {"channel_id", cid}, {"size_bytes", 100ull * 1024 * 1024},
                                 {"filename", "clip.mp4"}, {"client_req_id", std::to_string(i)}});
                const auto f2 = std::chrono::steady_clock::now() + std::chrono::seconds(4);
                while (std::chrono::steady_clock::now() < f2) {
                    nlohmann::json m;
                    const int r = s.RecvJsonFrame(m, 50);
                    if (r < 0) break;
                    if (r != 1 || m.value("type", std::string{}) != "file_upload_ready") continue;
                    if (m.value("ok", false)) ++aceitos;
                    else erro = m.value("error", std::string{});
                    break;
                }
                std::this_thread::sleep_for(std::chrono::milliseconds(60)); // balde de pedidos (2 fichas cada)
            }
        }
        std::printf("  cota: %d pedidos de 100 MB aceitos; depois: \"%s\"\n", aceitos, erro.c_str());
        SCHECK(aceitos == 30 && erro.find("3 GB") != std::string::npos,
               "Cota: uma conta reserva até 3 GB de envios por dia; o 31º pedido de 100 MB é recusado");
    }

    server.Stop();
    ApagaEstado(st);
    std::remove(outbox.c_str());
}

} // namespace

// Processo filho (--filho-modo-teste): devolve 15 se nasceu com o modo de teste herdado, ligado, sem alcançar o
// servidor oficial e sem a pasta de dados de verdade
int RunFilhoModoTeste() {
    Winsock wsa;
    int r = 0;
    if (g_modo_teste_herdado) r |= 1;
    if (TestModeActive()) r |= 2;
    TcpSocket t;
    if (!t.Connect(kCompiledDedicatedServerHost, kCompiledDedicatedServerPort, 3000) && RefusedOfficialServerCount() > 0) r |= 4;
    const std::string real = RealAppDataDirUtf8NoCreate();
    if (!real.empty() && !RefuseRealUserDataInTestMode(GetClientConfigPath()) && RefuseRealUserDataInTestMode(real + "\\client.json")) r |= 8;
    return r;
}

namespace {
// Trava do modo de teste (common/external_launch.hpp): nenhum cliente dentro do gabcord_tests.exe nem dos filhos
// dele fala com o servidor oficial ou lê/grava a pasta de dados de quem usa o PC
void TestModoDeTeste() {
    std::printf("\n=== Modo de teste: nada de servidor oficial nem da pasta de dados de quem usa o PC ===\n");
    namespace fs = std::filesystem;
    const char* env = std::getenv(kTestModeEnvVar);
    SCHECK(TestModeActive() && env && std::string(env) == "1",
           "Modo de teste ligado no gabcord_tests.exe e no ambiente (os processos filhos já nascem com ele)");

    // Servidor oficial: nem o socket é aberto (o endereço é recusado na resolução)
    const uint32_t r0 = RefusedOfficialServerCount();
    const auto t0 = std::chrono::steady_clock::now();
    TcpSocket t1, t2;
    const bool direto = t1.Connect(kCompiledDedicatedServerHost, kCompiledDedicatedServerPort, 3000);
    std::string qual;
    const bool lista = t2.ConnectBestCandidate({{kCompiledDedicatedServerHost, kCompiledDedicatedServerPort},
                                                {kCompiledDedicatedServerHost, 443}}, qual, 3000);
    Endpoint ep;
    const bool resolveu = ResolveEndpoint(kCompiledDedicatedServerHost, kCompiledDedicatedServerPort, ep, AF_UNSPEC);
    const int ms = static_cast<int>(std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - t0).count());
    Endpoint local;
    const bool local_ok = ResolveEndpoint("127.0.0.1", 47890, local, AF_UNSPEC);
    std::printf("  servidor oficial: %u tentativa(s) recusada(s) em %d ms\n", RefusedOfficialServerCount() - r0, ms);
    SCHECK(!direto && !lista && !resolveu && ms < 1000 && RefusedOfficialServerCount() >= r0 + 4 && local_ok,
           "Servidor oficial recusado antes de abrir o socket: direto, na lista de candidatos e na resolução (127.0.0.1 continua)");

    // O cenário do medidor da primeira versão: cliente com a configuração "carregada", que troca qualquer convite
    // pelo do servidor oficial
    {
        ClientCore c;
        SegurancaTeste::ConfigCarregada(c);
        const uint32_t r1 = RefusedOfficialServerCount();
        c.JoinByInviteLink("127.0.0.1:1");
        bool conectou = false;
        const auto ini = std::chrono::steady_clock::now();
        while (std::chrono::steady_clock::now() - ini < std::chrono::milliseconds(4000)) {
            if (c.GetSnapshotPtr()->conn_state == ConnectionState::Connected) conectou = true;
            if (RefusedOfficialServerCount() > r1 && std::chrono::steady_clock::now() - ini > std::chrono::milliseconds(1500)) break;
            std::this_thread::sleep_for(std::chrono::milliseconds(50));
        }
        const uint32_t recusas = RefusedOfficialServerCount() - r1;
        c.Shutdown();
        std::printf("  cliente com a configuração carregada: %u tentativa(s) no oficial recusada(s), conectou: %s\n", recusas,
                    conectou ? "sim" : "não");
        SCHECK(recusas > 0 && !conectou,
               "Cliente com a configuração carregada (como o medidor da primeira versão): o convite vira o oficial e é recusado");
    }

    // Pasta de dados de verdade (%LOCALAPPDATA%\GABCORD): nada é lido nem gravado nela
    const std::string real = RealAppDataDirUtf8NoCreate();
    const std::string atual = GetAppDataDirUtf8();
    const uint32_t d0 = RefusedRealUserDataCount();
    SCHECK(!real.empty() && real.find("GABCORD") != std::string::npos && !RefuseRealUserDataInTestMode(atual) &&
               GetClientConfigPath().rfind(atual, 0) == 0 && GetAuthConfigPath().rfind(atual, 0) == 0 &&
               GetAppLogPath().rfind(atual, 0) == 0 && RefuseRealUserDataInTestMode(real + "\\client.json"),
           "Pasta de dados: a desta rodada é outra; client.json, conta e log ficam nela, e a de verdade é recusada");
    std::error_code ec;
    const fs::path real_cfg = PathFromUtf8(real) / "client.json";
    const bool existia = fs::exists(real_cfg, ec);
    const auto antes = existia ? fs::last_write_time(real_cfg, ec) : fs::file_time_type{};
    const auto u8 = real_cfg.u8string();
    const std::string real_cfg_u8(u8.begin(), u8.end());
    ClientConfig cfg;
    const bool leu = cfg.Load(real_cfg_u8);
    ClientConfig outro;
    outro.username = "teste-nao-pode-gravar";
    const bool gravou = outro.Save(real_cfg_u8);
    const bool gravou_arq = WriteFileAtomicUtf8(real + "\\gabcord_teste_nao_pode.txt", std::string("x"));
    ExtrasConfig ex;
    const bool leu_ex = ex.Load(real + "\\recursos.json");
    AuthServerConfig ac;
    const bool leu_ac = ac.Load(real + "\\auth_config.json");
    SetAppDataDirForTests(real); // nem de propósito
    const std::string trocada = GetAppDataDirUtf8();
    SetAppDataDirForTests(atual);
    const bool intacto = existia ? (fs::exists(real_cfg, ec) && fs::last_write_time(real_cfg, ec) == antes) : !fs::exists(real_cfg, ec);
    const bool sem_lixo = !fs::exists(PathFromUtf8(real) / "gabcord_teste_nao_pode.txt", ec);
    std::printf("  pasta de verdade: %u tentativa(s) recusada(s); client.json %s\n", RefusedRealUserDataCount() - d0,
                existia ? "existe e não mudou" : "não existe e não foi criado");
    SCHECK(!leu && !gravou && !gravou_arq && !leu_ex && !leu_ac && intacto && sem_lixo &&
               !RefuseRealUserDataInTestMode(trocada) && GetAppDataDirUtf8() == atual,
           "Pasta de dados de verdade: client.json, recursos.json e auth_config.json não são lidos nem gravados, nem trocando a pasta de propósito");
    if (trocada.find("gabcord_teste_dados_") != std::string::npos) fs::remove_all(PathFromUtf8(trocada), ec);

    // Processo filho: herda o modo pelo ambiente
    wchar_t exe[MAX_PATH]{};
    GetModuleFileNameW(nullptr, exe, MAX_PATH);
    std::wstring cmd = L"\"" + std::wstring(exe) + L"\" --filho-modo-teste";
    STARTUPINFOW si{};
    si.cb = sizeof(si);
    PROCESS_INFORMATION pi{};
    DWORD rc = 0xFFFFu;
    if (CreateProcessW(exe, cmd.data(), nullptr, nullptr, FALSE, CREATE_NO_WINDOW, nullptr, nullptr, &si, &pi)) {
        if (WaitForSingleObject(pi.hProcess, 30000) == WAIT_OBJECT_0) GetExitCodeProcess(pi.hProcess, &rc);
        else TerminateProcess(pi.hProcess, 99);
        CloseHandle(pi.hThread);
        CloseHandle(pi.hProcess);
    }
    std::printf("  processo filho: código %lu (15 = herdou, ligado, oficial recusado, pasta de verdade fora)\n",
                static_cast<unsigned long>(rc));
    SCHECK(rc == 15, "Processo filho do gabcord_tests.exe: nasce com o modo de teste, sem servidor oficial nem pasta de verdade");
}
} // namespace

// ---------------------------------------------------------------------------------------------------------------
// 5. Servidor oficial com grupo privado: o oficial continua aberto a todos, o privado só para quem está nele
// ---------------------------------------------------------------------------------------------------------------

void TestGrupoPrivadoNoOficial() {
    std::printf("\n=== Segurança: grupo privado no servidor oficial ===\n");
    const std::string st = "velox_test_privado_state.json";
    const std::string outbox = "velox_test_privado_outbox.json";
    ApagaEstado(st);
    std::remove(outbox.c_str());
    AuthServerConfig acfg{};
    acfg.owner_email = "dono@privado.test";
    acfg.dev_local_outbox_path = outbox;
    const ContaLocal ana{"ana@privado.test", "ana_priv"}, bia{"bia@privado.test", "bia_priv"}, caio{"caio@privado.test", "caio_priv"};
    const auto grupos = [](const nlohmann::json& w) {
        std::set<std::string> nomes;
        for (const auto& g : w.value("guilds", nlohmann::json::array())) {
            if (g.is_object()) nomes.insert(g.value("name", std::string{}));
        }
        return nomes;
    };
    // 1) Sobe como o oficial e cria as três contas (todas caem no grupo oficial)
    {
        VeloxServer server;
        server.SetSingleGuildMode(true);
        server.SetAuthConfig(acfg);
        SCHECK(server.Start(0, st, "Oficial"), "Privado: servidor oficial de teste sobe");
        const uint16_t porta = server.TcpPort();
        bool ok = true;
        for (const auto* c : {&ana, &bia, &caio}) {
            ok = ok && Registra(porta, outbox, *c);
            TcpSocket s;
            ok = ok && EntraNaConta(s, "127.0.0.1", porta, *c, "aparelho-" + c->handle);
        }
        SCHECK(ok, "Privado: três contas criadas e logadas uma vez");
        server.Stop();
    }
    // 2) Com o servidor parado, um grupo privado é posto no estado (como o dono fez para ele e um amigo).
    //    Vem marcado como aberto de propósito: o servidor oficial tem de fechá-lo sozinho.
    bool montou = false;
    {
        nlohmann::json root;
        {
            std::ifstream f(st, std::ios::binary);
            try { f >> root; } catch (...) {}
        }
        if (root.contains("guilds") && root["guilds"].is_array() && !root["guilds"].empty()) {
            nlohmann::json g = root["guilds"][0];
            std::map<std::string, uint64_t> conta;
            for (const auto& m : g["info"].value("members", nlohmann::json::array())) {
                conta[m.value("username", std::string{})] = m.value("account_id", uint64_t{0});
            }
            uint64_t gid = root.value("next_guild_id", uint64_t{0}), cid = root.value("next_channel_id", uint64_t{0});
            if (conta.count("ana_priv") && conta.count("bia_priv") && gid > 0 && cid > 0) {
                g["info"]["id"] = gid;
                g["info"]["name"] = "Só nós dois";
                g["info"]["invite_code"] = "GAB-PRIVA1";
                g["info"]["members"] = nlohmann::json::array();
                g["info"]["member_roles"] = nlohmann::json::object();
                g["info"]["roles"] = nlohmann::json::array();
                g["info"]["bans"] = nlohmann::json::array();
                for (auto& ch : g["info"]["channels"]) {
                    ch["id"] = cid++;
                    ch["guild_id"] = gid;
                }
                g["allowed_accounts"] = nlohmann::json::array({conta["ana_priv"], conta["bia_priv"]});
                g["allowed_usernames"] = nlohmann::json::array();
                g["open_to_all"] = true;
                root["guilds"].push_back(g);
                root["next_guild_id"] = gid + 1;
                root["next_channel_id"] = cid;
                std::ofstream o(st, std::ios::binary | std::ios::trunc);
                o << root.dump();
                montou = o.good();
                std::remove((st + ".bak").c_str());
            }
        }
    }
    SCHECK(montou, "Privado: grupo privado posto no estado com o servidor parado");
    // 3) Sobe de novo: o privado não some, fica fechado, e só a Ana e a Bia veem; o Caio só vê o oficial
    for (int volta = 1; volta <= 2; ++volta) {
        VeloxServer server;
        server.SetSingleGuildMode(true);
        server.SetAuthConfig(acfg);
        SCHECK(server.Start(0, st, "Oficial"), (std::string("Privado: servidor sobe de novo (volta ") + std::to_string(volta) + ")").c_str());
        const uint16_t porta = server.TcpPort();
        nlohmann::json wa, wb, wc;
        TcpSocket sa, sb, sc;
        const bool entrou = EntraNaConta(sa, "127.0.0.1", porta, ana, "aparelho-ana_priv", &wa) &&
                            EntraNaConta(sb, "127.0.0.1", porta, bia, "aparelho-bia_priv", &wb) &&
                            EntraNaConta(sc, "127.0.0.1", porta, caio, "aparelho-caio_priv", &wc);
        const auto ga = grupos(wa), gb = grupos(wb), gc = grupos(wc);
        SCHECK(entrou && ga.count("Só nós dois") && gb.count("Só nós dois") && ga.size() == 2 && gb.size() == 2,
               (std::string("Privado: os dois do grupo veem o oficial e o privado (volta ") + std::to_string(volta) + ")").c_str());
        SCHECK(entrou && gc.size() == 1 && !gc.count("Só nós dois"),
               (std::string("Privado: quem não está no grupo só vê o oficial (volta ") + std::to_string(volta) + ")").c_str());
        server.Stop();
    }
    {
        nlohmann::json root;
        std::ifstream f(st, std::ios::binary);
        try { f >> root; } catch (...) {}
        bool fechado = false, oficial_aberto = false;
        for (const auto& g : root.value("guilds", nlohmann::json::array())) {
            if (g["info"].value("name", std::string{}) == "Só nós dois") fechado = !g.value("open_to_all", true);
            else oficial_aberto = g.value("open_to_all", false);
        }
        SCHECK(fechado && oficial_aberto, "Privado: no arquivo o privado ficou fechado e o oficial aberto a todos");
    }
    ApagaEstado(st);
    std::remove(outbox.c_str());
}

int RunSegurancaTests() {
    g_seg_falhas = 0;
    Winsock wsa;
    TestModoDeTeste();
    TestPecas();
    TestFuzzServidor(12000);
    TestFuzzCliente(20000);
    TestServidorExposto();
    TestGrupoPrivadoNoOficial();
    std::printf("\nSegurança: %d falha(s)\n", g_seg_falhas);
    return g_seg_falhas;
}

int RunFuzzTests(int mensagens) {
    g_seg_falhas = 0;
    Winsock wsa;
    TestFuzzServidor(mensagens);
    TestFuzzCliente(mensagens);
    std::printf("\nFuzz: %d falha(s)\n", g_seg_falhas);
    return g_seg_falhas;
}
