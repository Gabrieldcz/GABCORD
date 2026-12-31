#include "server/velox_server.hpp"
#include "common/app_paths.hpp"
#include "common/nat_traversal.hpp"
#include "common/supabase_client.hpp"
#include "common/app_version.hpp"

#ifdef _WIN32
#include <windows.h>
#else
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>
#endif

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <random>
#include <stdexcept>
#include <tuple>

namespace velox {

namespace {
constexpr size_t kMaxMessagesPerChannel = 10000;
constexpr size_t kHistoryChunkSize = 250;
constexpr size_t kMaxHistoryPerRequest = 500; // fetch_history manda no máximo isso por pedido (o resto com before_id)
constexpr size_t kMaxConnections = 128;         // conexões vindas da internet ao mesmo tempo (controle + arquivos)
constexpr size_t kMaxConnectionsPerIp = 24;     // por IP: amigos atrás do mesmo IP (CGNAT da operadora) baixando arquivos
// Conexões que ainda não mostraram quem são (sem login nem token de arquivo): robôs da internet ficam todos aqui.
// Teto separado para não tomarem a vaga de quem já entrou. Antes eram 8 por IP contando todo mundo: 4 amigos no
// mesmo CGNAT, cada um com o app e 1 download, já não entravam
constexpr size_t kMaxPendingConnections = 48;
constexpr size_t kMaxPendingPerIp = 8;
constexpr uint32_t kMaxNewConnectionsPerIp = 40;      // conexões novas por IP a cada 10 s (abre-e-fecha em laço)
constexpr size_t kMaxLoopbackConnections = 256; // 127.0.0.1: relay/ponte RUDP e testes (vários usuários no mesmo IP)
constexpr uint32_t kLoginDeadlineMs = 20000;    // quem conecta e não se identifica (hello/login) em 20 s cai
constexpr uint32_t kUnauthenticatedMaxMs = 10u * 60u * 1000u; // mandou hello mas não entrou na conta: cai em 10 min
constexpr uint32_t kMaxPreLoginFrameBytes = 64u * 1024u;  // antes do login: hello/auth_* têm ~2 KB (token do Supabase)
constexpr int kPreLoginFrameDeadlineMs = 10000;           // antes do login, o quadro inteiro chega em 10 s
constexpr double kRateBucketMax = 400.0;        // balde de fichas por sessão (pico)
constexpr double kRateBucketPerSec = 40.0;      // reposição contínua

// Custo de cada pedido no balde de fichas da sessão (0 = não conta: voz, presença, keepalive etc.)
double ControlMessageCost(const std::string& type) {
    if (type == "send_message" || type == "edit_message" || type == "delete_message" || type == "pin_message" ||
        type == "toggle_reaction" || type == "typing_start" || type == "fetch_history" || type == "get_peer_media") {
        return 1.0;
    }
    if (type == "file_upload_init" || type == "file_download_init" || type == "friend_request" ||
        type == "friend_respond" || type == "friend_remove" || type == "friend_ping") {
        return 2.0;
    }
    if (type == "create_guild" || type == "join_guild" || type == "delete_guild" || type == "create_channel" ||
        type == "update_channel" || type == "delete_channel" || type == "create_role" || type == "move_role" ||
        type == "update_role" || type == "delete_role" || type == "assign_role" || type == "moderate_member") {
        return 3.0;
    }
    if (type == "update_profile" || type == "set_profile_media") return 5.0;
    // Login: senha (PBKDF2 de 100 mil voltas), e-mail de código e state_sync para todos. Um cliente normal
    // manda um ou dois por conexão; em loop travava a VM inteira
    if (type == "hello" || type.rfind("auth_", 0) == 0) return 25.0;
    if (type.rfind("soundboard_", 0) == 0) return 2.0;
    return 0.0;
}

// O PC manda o número do pedido de arquivo como texto; o app do Android, como número. Só o texto era aceito, e o pedido do
// celular sumia sem resposta: não dava para mandar nem baixar arquivo. Volta sempre como texto (o Android entende os dois)
std::string ClientReqId(const nlohmann::json& msg) {
    const auto it = msg.find("client_req_id");
    if (it == msg.end()) return {};
    return it->is_string() ? it->get<std::string>() : it->is_number_integer() ? it->dump() : std::string{};
}

// Cada um destes vira aviso para todo mundo (ou quadro-chave no streamer) e eram de graça: alternar "falando" em loop
// fazia a VM mandar milhares de avisos por segundo. Balde próprio: baixar histórico e imagens nunca atrapalha a call
bool IsCallControlMessage(const std::string& type) {
    return type == "voice_state" || type == "set_presence" || type == "join_voice" || type == "leave_voice" ||
           type == "start_stream" || type == "stop_stream" || type == "watch_stream" || type == "request_keyframe" ||
           type == "stream_codec_fallback" || type == "camera_state" || type == "camera_view" || type == "stream_video";
}
constexpr double kCallBucketMax = 240.0;
constexpr double kCallBucketPerSec = 40.0;

constexpr uint64_t kMaxUploadBytes = 100ULL * 1024ULL * 1024ULL;     // anexo: até 100 MB por arquivo
constexpr uint64_t kUploadDiskReserve = 1024ULL * 1024ULL * 1024ULL; // sempre sobra 1 GB livre no disco
// Cota por conta: 3 GB a cada 24 h (30 vídeos de 100 MB). Sem ela, uma conta enchia o disco da VM até a folga de 1 GB
// e ninguém mais mandava nada
constexpr uint64_t kUploadQuotaBytesPerDay = 3ULL * 1024ULL * 1024ULL * 1024ULL;
constexpr uint32_t kPliMinGapMs = 120; // pedidos de quadro-chave ao mesmo streamer dentro deste tempo viram um só
constexpr size_t kMergeFramesUpTo = 16u * 1024u; // quadros de controle na fila são juntados até este tamanho
constexpr uint32_t kStateSyncMinGapMs = 150; // intervalo mínimo entre dois state_sync para todos
constexpr uint32_t kBackupEveryMs = 10u * 60u * 1000u; // cópia .bak do último estado bom a cada 10 min

// Monta o JSON até onde o arquivo estiver bom: o que veio antes do corte (ou do byte estragado) fica em raiz
struct JsonSalvage : nlohmann::json_sax<nlohmann::json> {
    using json = nlohmann::json;
    json root;
    std::vector<json*> open; // só o recipiente de cima cresce, então os ponteiros de baixo continuam valendo
    std::string next_key;

    json* Put(json v) {
        if (open.empty()) { root = std::move(v); return &root; }
        json& top = *open.back();
        if (top.is_array()) { top.push_back(std::move(v)); return &top.back(); }
        return &(top[next_key] = std::move(v));
    }
    bool null() override { Put(nullptr); return true; }
    bool boolean(bool v) override { Put(v); return true; }
    bool number_integer(number_integer_t v) override { Put(v); return true; }
    bool number_unsigned(number_unsigned_t v) override { Put(v); return true; }
    bool number_float(number_float_t v, const string_t&) override { Put(v); return true; }
    bool string(string_t& v) override { Put(std::move(v)); return true; }
    bool binary(binary_t&) override { return true; }
    bool start_object(std::size_t) override { open.push_back(Put(json::object())); return true; }
    bool key(string_t& v) override { next_key = std::move(v); return true; }
    bool end_object() override { open.pop_back(); return true; }
    bool start_array(std::size_t) override { open.push_back(Put(json::array())); return true; }
    bool end_array() override { open.pop_back(); return true; }
    bool parse_error(std::size_t, const std::string&, const nlohmann::detail::exception&) override { return false; }
};

// A cópia é feita ao lado e trocada no fim: disco cheio no meio não estraga a cópia boa que já existia
void RefreshBackupCopy(const std::string& path) {
    const auto bak = PathFromUtf8(path + ".bak"), tmp = PathFromUtf8(path + ".bak.tmp");
    std::error_code ec;
    if (std::filesystem::copy_file(PathFromUtf8(path), tmp, std::filesystem::copy_options::overwrite_existing, ec)) {
        std::filesystem::rename(tmp, bak, ec);
    }
    if (ec) std::filesystem::remove(tmp, ec);
}

// Contador salvo (próximo id). Os ids carregados corrigem o valor se ele faltar ou vier estragado
uint64_t SavedCounter(const nlohmann::json& root, const char* key, bool salvage) {
    const auto it = root.find(key);
    if (it == root.end() || (salvage && !it->is_number_unsigned())) return 1;
    return std::max<uint64_t>(1, it->get<uint64_t>());
}

enum class JsonLoad {
    None,      // não havia nada que desse para usar
    Intact,    // o arquivo principal abriu inteiro
    Recovered, // veio da cópia de segurança ou foi salvo em parte: pode faltar coisa
};

// Lê um JSON do disco com cuidado. Arquivo inteiro: vira o novo .bak. Estragado: os dois arquivos são guardados como
// .corrupt-<ms> (nunca são sobrescritos) e vale, nesta ordem, o .bak inteiro, o que der para salvar do principal e o que
// der para salvar do .bak. apply(root, true) pula só os itens ruins e devolve false se não sobrou nada
JsonLoad LoadJsonFileWithBackup(const std::string& path, const std::string& what,
                                const std::function<bool(const nlohmann::json&, bool)>& apply,
                                const std::function<void(const std::string&)>& log) {
    const std::string bak = path + ".bak";
    auto exists = [](const std::string& p) {
        std::error_code ec;
        return std::filesystem::exists(PathFromUtf8(p), ec) || ec;
    };
    auto load_whole = [&](const std::string& p) {
        std::ifstream f(PathFromUtf8(p), std::ios::binary);
        // Antivírus ou uma cópia em andamento pode segurar o arquivo por instantes
        for (int i = 0; i < 10 && !f.is_open(); ++i) {
            std::this_thread::sleep_for(std::chrono::milliseconds(100));
            f.clear();
            f.open(PathFromUtf8(p), std::ios::binary);
        }
        if (!f.is_open()) {
            log("[Server] " + what + ": o arquivo existe, mas não abre (dono ou permissão?): " + p);
            return false;
        }
        nlohmann::json root;
        try {
            f >> root;
        } catch (const std::exception& e) {
            log("[Server] " + what + " ilegível (" + p + "): " + e.what());
            return false;
        }
        return apply(root, false);
    };
    auto load_part = [&](const std::string& p) {
        std::ifstream f(PathFromUtf8(p), std::ios::binary);
        if (!f.is_open()) return false;
        JsonSalvage s;
        nlohmann::json::sax_parse(f, &s);
        return apply(s.root, true);
    };

    const bool has_main = exists(path), has_bak = exists(bak);
    if (has_main && load_whole(path)) {
        RefreshBackupCopy(path);
        return JsonLoad::Intact;
    }
    if (!has_main && !has_bak) return JsonLoad::None;

    const std::string stamp = ".corrupt-" + std::to_string(NowEpochMs());
    std::string kept = path;
    std::error_code ec;
    if (has_main) {
        std::filesystem::rename(PathFromUtf8(path), PathFromUtf8(path + stamp), ec);
        if (!ec) kept = path + stamp;
        else std::filesystem::copy_file(PathFromUtf8(path), PathFromUtf8(path + stamp), ec);
        log("[Server] ATENÇÃO: " + what + " corrompido. O arquivo original foi guardado em " + path + stamp);
    }
    if (has_bak) {
        if (load_whole(bak)) {
            log("[Server] " + what + " restaurado da cópia de segurança " + bak);
            return JsonLoad::Recovered;
        }
        std::filesystem::copy_file(PathFromUtf8(bak), PathFromUtf8(bak + stamp), ec); // o .bak será renovado daqui a pouco
    }
    for (const std::string& p : {kept, bak}) {
        if (!load_part(p)) continue;
        log("[Server] ATENÇÃO: " + what + " recuperado só em parte de " + p);
        return JsonLoad::Recovered;
    }
    log("[Server] Sem cópia de segurança válida de " + what + "; começando vazio.");
    return JsonLoad::None;
}

bool SameFileContent(const std::filesystem::path& a, const std::filesystem::path& b) {
    std::ifstream fa(a, std::ios::binary), fb(b, std::ios::binary);
    if (!fa.is_open() || !fb.is_open()) return false;
    std::vector<char> ba(64 * 1024), bb(64 * 1024);
    for (;;) {
        fa.read(ba.data(), static_cast<std::streamsize>(ba.size()));
        fb.read(bb.data(), static_cast<std::streamsize>(bb.size()));
        const std::streamsize n = fa.gcount();
        if (n != fb.gcount() || !std::equal(ba.begin(), ba.begin() + n, bb.begin())) return false;
        if (n == 0) return fa.eof() && fb.eof();
    }
}

// max_len é em bytes; o corte nunca parte um caractere UTF-8 no meio (JSON com UTF-8 inválido derruba o dump)
std::string SanitizeName(const std::string& s, size_t max_len, const std::string& fallback) {
    std::string out;
    out.reserve(std::min(s.size(), max_len + 4));
    for (unsigned char c : s) {
        if (c >= 0x20 && c != 0x7F) {
            out.push_back(static_cast<char>(c));
            if (out.size() >= max_len + 4) break;
        }
    }
    out = TruncateUtf8(out, max_len);
    // Remove espaços no começo/fim
    while (!out.empty() && out.front() == ' ') out.erase(out.begin());
    while (!out.empty() && out.back() == ' ') out.pop_back();
    return out.empty() ? fallback : out;
}

std::string SanitizeMultiline(const std::string& s, size_t max_len) {
    std::string out;
    out.reserve(std::min(s.size(), max_len + 4));
    for (unsigned char c : s) {
        if ((c >= 0x20 && c != 0x7F) || c == '\n') {
            out.push_back(static_cast<char>(c));
            if (out.size() >= max_len + 4) break;
        }
    }
    out = TruncateUtf8(out, max_len);
    while (!out.empty() && (out.back() == ' ' || out.back() == '\n')) out.pop_back();
    return out;
}

// Autor de verdade: com conta, só a conta vale (o peer_id recomeça do 1 a cada reinício do servidor
// e passaria a apontar para outra pessoa); sem conta (convidado nos testes), o peer_id da sessão
template <typename Session>
bool IsMessageAuthor(const ChatMessage& m, const Session& s) {
    if (m.author_account_id != 0) return s.account_id != 0 && m.author_account_id == s.account_id;
    return s.account_id == 0 && m.author_id != 0 && m.author_id == s.peer_id;
}

// allowed_usernames só guarda nomes de quem ainda é membro (antes crescia a cada troca de nome, para sempre)
template <typename Guild>
void PruneAllowedUsernames(Guild& sg) {
    for (auto it = sg.allowed_usernames.begin(); it != sg.allowed_usernames.end();) {
        const bool member = std::any_of(sg.info.members.begin(), sg.info.members.end(),
                                        [&](const GuildMemberRecord& m) { return m.username == *it; });
        if (member) ++it;
        else it = sg.allowed_usernames.erase(it);
    }
}

// Dono do grupo, dono do app ou quem tem Administrador: pode mexer em qualquer permissão e no @everyone
bool IsGuildBoss(const GuildInfo& g, uint64_t account_id, bool is_app_owner) {
    if (is_app_owner) return true;
    if (account_id != 0 && g.owner_account_id != 0 && g.owner_account_id == account_id) return true;
    return (ComputeGuildPermissions(g, account_id, false) & Perm_Administrator) != 0;
}

// Mesmo identificador de imagem que o app calcula (FNV-1a de 64 bits dos bytes, 16 hex): o servidor confere
// o conteúdo em vez de confiar no hash que o cliente informa
std::string MediaHashOfBase64(const std::string& data_b64, size_t max_bytes) {
    std::string raw;
    if (!SoundClipBase64Decode(data_b64, raw, max_bytes) || raw.empty()) return {};
    uint64_t h = 14695981039346656037ULL;
    for (unsigned char c : raw) {
        h ^= static_cast<uint64_t>(c);
        h *= 1099511628211ULL;
    }
    char buf[24];
    std::snprintf(buf, sizeof(buf), "%016llx", static_cast<unsigned long long>(h));
    return buf;
}

// Lê o "exp" (segundos) do payload de um JWT sem validar a assinatura (quem valida é o Supabase). 0 = não deu
uint64_t JwtExpiryEpochMs(const std::string& jwt) {
    const size_t a = jwt.find('.');
    if (a == std::string::npos) return 0;
    const size_t b = jwt.find('.', a + 1);
    if (b == std::string::npos || b - a - 1 > 8192) return 0;
    std::string p = jwt.substr(a + 1, b - a - 1);
    for (char& c : p) {
        if (c == '-') c = '+';
        else if (c == '_') c = '/';
    }
    while (p.size() % 4 != 0) p.push_back('=');
    std::string raw;
    if (!SoundClipBase64Decode(p, raw, 8192)) return 0;
    try {
        const auto j = nlohmann::json::parse(raw);
        const auto it = j.find("exp");
        if (it == j.end() || !it->is_number()) return 0;
        const double exp_s = it->get<double>();
        if (exp_s <= 0) return 0;
        return static_cast<uint64_t>(exp_s) * 1000ull;
    } catch (...) {
        return 0;
    }
}

std::string SanitizeMediaHash(const std::string& s) {
    std::string out;
    out.reserve(std::min<size_t>(s.size(), 32));
    for (unsigned char c : s) {
        if ((c >= '0' && c <= '9') || (c >= 'a' && c <= 'f') || (c >= 'A' && c <= 'F')) {
            out.push_back(static_cast<char>(std::tolower(c)));
            if (out.size() >= 32) break;
        }
    }
    return out;
}

// Plataforma do aparelho ("android", "windows"...): minúsculas, [a-z0-9_-], até 16. "windows" vira vazio (padrão)
std::string SanitizePlatform(const std::string& s) {
    std::string out;
    for (unsigned char c : s) {
        if (c >= 'A' && c <= 'Z') c = static_cast<unsigned char>(c - 'A' + 'a');
        if ((c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '_' || c == '-') {
            out.push_back(static_cast<char>(c));
            if (out.size() >= 16) break;
        }
    }
    return out == "windows" ? std::string{} : out;
}

// Id do aparelho: só ASCII visível, até 64 caracteres
std::string SanitizeDeviceId(const std::string& s) {
    std::string out;
    for (unsigned char c : s) {
        if (c > 0x20 && c < 0x7F) {
            out.push_back(static_cast<char>(c));
            if (out.size() >= 64) break;
        }
    }
    return out;
}
} // namespace

VeloxServer::VeloxServer() = default;

VeloxServer::~VeloxServer() {
    Stop();
}

void VeloxServer::SetLogCallback(std::function<void(const std::string&)> cb) {
    std::lock_guard<std::mutex> lk(log_mtx_);
    log_cb_ = std::move(cb);
}

void VeloxServer::SetAuthConfig(const AuthServerConfig& cfg) {
    std::lock_guard<std::mutex> lk(state_mtx_);
    auth_config_ = cfg;
    auth_config_explicit_ = true;
    // Reavalia na hora o status de dono do app para todas as sessões autenticadas conectadas
    for (auto& [pid, s] : sessions_) {
        if (!s->alive.load() || !s->authenticated || s->account_id == 0) continue;
        bool is_owner = IsAccountAppOwnerLocked(s->account_id);
        s->info.is_app_owner = is_owner;
        if (is_owner) {
            s->info.server_muted = false;
            s->info.server_deafened = false;
        }
    }
    SyncSfuRoutesLocked();
}

AuthServerConfig VeloxServer::GetAuthConfig() const {
    std::lock_guard<std::mutex> lk(state_mtx_);
    return auth_config_;
}

// Tira atribuições de cargo de quem já não é membro e de cargos que não existem mais
static bool PruneMemberRoles(GuildInfo& g) {
    const size_t before_entries = g.member_roles.size();
    size_t removed_ids = 0;
    for (auto& mr : g.member_roles) {
        const size_t n0 = mr.role_ids.size();
        mr.role_ids.erase(std::remove_if(mr.role_ids.begin(), mr.role_ids.end(), [&](uint64_t rid) {
            for (const auto& r : g.roles) if (r.id == rid && !r.is_default) return false;
            return true;
        }), mr.role_ids.end());
        removed_ids += n0 - mr.role_ids.size();
    }
    g.member_roles.erase(std::remove_if(g.member_roles.begin(), g.member_roles.end(), [&](const MemberRoleEntry& mr) {
        if (mr.account_id == 0 || mr.role_ids.empty()) return true;
        for (const auto& m : g.members) if (m.account_id == mr.account_id) return false;
        return true;
    }), g.member_roles.end());
    return removed_ids > 0 || g.member_roles.size() != before_entries;
}

void VeloxServer::EnsureDefaultRolesLocked(GuildInfo& g) {
    bool has_everyone = false;
    bool has_mod = false;
    bool has_admin = false;
    for (auto& r : g.roles) {
        if (r.id >= next_role_id_) next_role_id_ = r.id + 1;
        if (r.is_default || r.name == "@everyone") {
            r.is_default = true;
            has_everyone = true;
        }
        if (r.name == "Moderador") has_mod = true;
        if (r.name == "Admin") has_admin = true;
    }
    if (!has_everyone) {
        RoleInfo r{};
        r.id = next_role_id_++;
        r.name = "@everyone";
        r.color = 0x99AAB5;
        r.position = 0;
        r.permissions = kDefaultEveryonePerms;
        r.hoist = false;
        r.is_default = true;
        g.roles.push_back(r);
    }
    if (!has_mod && g.roles.size() <= 1) {
        RoleInfo m{};
        m.id = next_role_id_++;
        m.name = "Moderador";
        m.color = 0x23A55A;
        m.position = 10;
        m.permissions = kDefaultModPerms;
        m.hoist = true;
        m.is_default = false;
        g.roles.push_back(m);
    }
    if (!has_admin && g.roles.size() <= 2) {
        RoleInfo a{};
        a.id = next_role_id_++;
        a.name = "Admin";
        a.color = 0xE11D48;
        a.position = 20;
        a.permissions = kAllRolePerms;
        a.hoist = true;
        a.is_default = false;
        g.roles.push_back(a);
    }
    std::sort(g.roles.begin(), g.roles.end(), [](const RoleInfo& a, const RoleInfo& b) {
        if (a.position != b.position) return a.position > b.position;
        return a.id < b.id;
    });
}

bool VeloxServer::IsAccountOnlineLocked(uint64_t account_id) const {
    if (account_id == 0) return false;
    for (const auto& [pid, s] : sessions_) {
        if (s->alive.load() && s->authenticated && s->account_id == account_id) {
            return true;
        }
    }
    return false;
}

bool VeloxServer::IsAccountAppOwnerLocked(uint64_t account_id) const {
    if (account_id == 0) return false;
    if (verified_cloud_owner_ids_.count(account_id) > 0) return true;
    auto it = accounts_.find(account_id);
    if (it == accounts_.end() || !it->second.email_verified) return false;
    return auth_config_.IsAppOwnerEmail(it->second.email);
}

bool VeloxServer::IsAccountBannedLocked(const StoredGuild& sg, uint64_t account_id) const {
    if (account_id == 0 || IsAccountAppOwnerLocked(account_id)) return false;
    for (const auto& b : sg.info.bans) {
        if (b.account_id == account_id) return true;
    }
    return false;
}

std::string VeloxServer::MakeUniqueHandleLocked(const std::string& base) const {
    std::string clean = NormalizeHandle(base);
    if (clean.size() < 3) clean = "user";
    auto taken = [&](const std::string& cand) {
        for (const auto& [id, acc] : accounts_) {
            if (acc.handle == cand) return true;
        }
        return false;
    };
    if (!taken(clean)) return clean;
    for (int i = 1; i < 9999; ++i) {
        std::string cand = clean.substr(0, 18) + std::to_string(i);
        if (!taken(cand)) return cand;
    }
    return clean.substr(0, 16) + std::to_string(next_account_id_);
}

void VeloxServer::LoadAccounts() {
    if (accounts_file_.empty()) return;
    LoadJsonFileWithBackup(accounts_file_, "Arquivo de contas",
                           [this](const nlohmann::json& root, bool salvage) { return ApplyAccountsJson(root, salvage); },
                           [this](const std::string& m) { Log(m); });
}

bool VeloxServer::ApplyAccountsJson(const nlohmann::json& root, bool salvage) {
    std::lock_guard<std::mutex> lk(state_mtx_);
    try {
        if (!root.is_object()) throw std::runtime_error("o conteúdo não é um objeto JSON");
        if (!root.contains("accounts") || !root["accounts"].is_array()) throw std::runtime_error("sem a lista de contas");
        next_account_id_ = SavedCounter(root, "next_account_id", salvage);
        accounts_.clear();
        {
            for (const auto& aj : root["accounts"]) try {
                StoredAccount a;
                a.id = aj.value("id", uint64_t{0});
                if (a.id == 0) continue;
                a.email = NormalizeEmail(aj.value("email", std::string{}));
                a.handle = NormalizeHandle(aj.value("handle", std::string{}));
                a.display_name = aj.value("display_name", std::string{"Jogador"});
                a.password_hash = aj.value("password_hash", std::string{});
                a.google_sub = aj.value("google_sub", std::string{});
                a.email_verified = aj.value("email_verified", false);
                a.pending_code_hash = aj.value("pending_code_hash", std::string{});
                a.pending_code_expires_ms = aj.value("pending_code_expires_ms", int64_t{0});
                a.last_code_sent_ms = aj.value("last_code_sent_ms", int64_t{0});
                a.failed_code_attempts = aj.value("failed_code_attempts", 0);
                a.session_token_hash = aj.value("session_token_hash", std::string{});
                a.accent_color = aj.value("accent_color", 0x5865F2u) & 0xFFFFFFu;
                a.banner_color = aj.value("banner_color", a.accent_color) & 0xFFFFFFu;
                a.custom_status = aj.value("custom_status", std::string{});
                a.bio = aj.value("bio", std::string{});
                a.avatar_hash = aj.value("avatar_hash", std::string{});
                a.banner_hash = aj.value("banner_hash", std::string{});
                if (aj.contains("friends") && aj["friends"].is_array()) {
                    for (const auto& x : aj["friends"]) a.friends.insert(x.get<uint64_t>());
                }
                if (aj.contains("incoming_requests") && aj["incoming_requests"].is_array()) {
                    for (const auto& x : aj["incoming_requests"]) a.incoming_requests.insert(x.get<uint64_t>());
                }
                if (aj.contains("outgoing_requests") && aj["outgoing_requests"].is_array()) {
                    for (const auto& x : aj["outgoing_requests"]) a.outgoing_requests.insert(x.get<uint64_t>());
                }
                next_account_id_ = std::max(next_account_id_, a.id + 1);
                accounts_[a.id] = std::move(a);
            } catch (const std::exception&) {
                if (!salvage) throw;
            }
        }
        return !salvage || !accounts_.empty();
    } catch (const std::exception& e) {
        accounts_.clear();
        next_account_id_ = 1;
        Log(std::string("[Server] Arquivo de contas inválido: ") + e.what());
        return false;
    }
}

void VeloxServer::SaveAccountsLocked() {
    // Só marca: a thread de manutenção grava em até ~100 ms, fora da trava. Antes cada login, perfil ou amizade
    // esperava o disco (fsync) com a trava principal na mão, e ninguém mais era atendido nesse tempo
    if (!accounts_file_.empty()) accounts_dirty_ = true;
}

void VeloxServer::FlushAccountsIfNeeded() {
    std::string payload;
    {
        std::lock_guard<std::mutex> lk(state_mtx_);
        if (!accounts_dirty_ || accounts_file_.empty()) return;
        if (NowSteadyMs() - last_accounts_fail_ms_ < 1500u) return; // a última falhou: tenta de novo com calma
        payload = BuildAccountsJsonLocked();
        accounts_dirty_ = false;
    }
    if (!payload.empty() && !WriteAccountsFileToDisk(payload)) {
        std::lock_guard<std::mutex> lk(state_mtx_);
        accounts_dirty_ = true;
        last_accounts_fail_ms_ = NowSteadyMs();
    }
}

std::string VeloxServer::BuildAccountsJsonLocked() {
    try {
        nlohmann::json root;
        root["next_account_id"] = next_account_id_;
        nlohmann::json arr = nlohmann::json::array();
        for (const auto& [aid, a] : accounts_) {
            arr.push_back({
                {"id", a.id},
                {"email", a.email},
                {"handle", a.handle},
                {"display_name", a.display_name},
                {"password_hash", a.password_hash},
                {"google_sub", a.google_sub},
                {"email_verified", a.email_verified},
                {"pending_code_hash", a.pending_code_hash},
                {"pending_code_expires_ms", a.pending_code_expires_ms},
                {"last_code_sent_ms", a.last_code_sent_ms},
                {"failed_code_attempts", a.failed_code_attempts},
                {"session_token_hash", a.session_token_hash},
                {"accent_color", a.accent_color},
                {"banner_color", a.banner_color},
                {"custom_status", a.custom_status},
                {"bio", a.bio},
                {"avatar_hash", a.avatar_hash},
                {"banner_hash", a.banner_hash},
                {"friends", std::vector<uint64_t>(a.friends.begin(), a.friends.end())},
                {"incoming_requests", std::vector<uint64_t>(a.incoming_requests.begin(), a.incoming_requests.end())},
                {"outgoing_requests", std::vector<uint64_t>(a.outgoing_requests.begin(), a.outgoing_requests.end())}
            });
        }
        root["accounts"] = std::move(arr);

        return root.dump(2, ' ', false, nlohmann::json::error_handler_t::replace);
    } catch (const std::exception& e) {
        Log(std::string("[Server] ERRO ao montar o arquivo de contas: ") + e.what());
        return {};
    }
}

bool VeloxServer::AlreadySaved(const SavedFileMark& mark, const std::string& path, const std::string& payload) {
    if (mark.size == 0 || mark.size != payload.size() || mark.hash != std::hash<std::string>{}(payload)) return false;
    std::error_code ec;
    return std::filesystem::file_size(PathFromUtf8(path), ec) == payload.size() && !ec; // apagado por fora: grava
}

bool VeloxServer::WriteAccountsFileToDisk(const std::string& payload) {
    std::lock_guard<std::mutex> dlk(disk_io_mtx_);
    if (AlreadySaved(saved_accounts_, accounts_file_, payload)) return true;
    const uint32_t now_ms = NowSteadyMs();
    if (now_ms - last_accounts_backup_ms_ >= kBackupEveryMs) {
        // O arquivo atual foi gravado por nós (é bom): vira a cópia de segurança antes de ser trocado
        last_accounts_backup_ms_ = now_ms;
        RefreshBackupCopy(accounts_file_);
    }
    if (WriteFileAtomicUtf8(accounts_file_, payload)) {
        saved_accounts_ = {payload.size(), std::hash<std::string>{}(payload)};
        return true;
    }
    saved_accounts_ = {};
    Log("[Server] ERRO: não consegui gravar o arquivo de contas (" + accounts_file_ + ").");
    return false;
}

void VeloxServer::SendFriendsSyncLocked(const std::shared_ptr<ClientSession>& session) {
    if (!session || !session->alive.load() || !session->authenticated || session->account_id == 0) return;
    auto it = accounts_.find(session->account_id);
    if (it == accounts_.end()) return;
    const StoredAccount& self = it->second;

    std::vector<FriendEntry> flist;
    for (uint64_t fid : self.friends) {
        auto fit = accounts_.find(fid);
        if (fit == accounts_.end()) continue;
        const StoredAccount& fa = fit->second;
        FriendEntry fe;
        fe.account_id = fa.id;
        fe.handle = fa.handle;
        fe.display_name = fa.display_name;
        fe.accent_color = fa.accent_color;
        fe.banner_color = fa.banner_color;
        fe.custom_status = fa.custom_status;
        fe.bio = fa.bio;
        fe.avatar_hash = media_blobs_.count(fa.avatar_hash) ? fa.avatar_hash : std::string{};
        fe.banner_hash = media_blobs_.count(fa.banner_hash) ? fa.banner_hash : std::string{};
        fe.online = IsAccountOnlineLocked(fa.id);
        fe.is_app_owner = IsAccountAppOwnerLocked(fa.id);
        flist.push_back(std::move(fe));
    }
    std::sort(flist.begin(), flist.end(), [](const FriendEntry& a, const FriendEntry& b) {
        if (a.online != b.online) return a.online > b.online;
        return a.display_name < b.display_name;
    });

    std::vector<FriendRequestEntry> reqs;
    for (uint64_t rid : self.incoming_requests) {
        auto rit = accounts_.find(rid);
        if (rit == accounts_.end()) continue;
        FriendRequestEntry r{};
        r.account_id = rit->second.id;
        r.handle = rit->second.handle;
        r.display_name = rit->second.display_name;
        r.accent_color = rit->second.accent_color;
        r.avatar_hash = media_blobs_.count(rit->second.avatar_hash) ? rit->second.avatar_hash : std::string{};
        r.incoming = true;
        reqs.push_back(std::move(r));
    }
    for (uint64_t rid : self.outgoing_requests) {
        auto rit = accounts_.find(rid);
        if (rit == accounts_.end()) continue;
        FriendRequestEntry r{};
        r.account_id = rit->second.id;
        r.handle = rit->second.handle;
        r.display_name = rit->second.display_name;
        r.accent_color = rit->second.accent_color;
        r.avatar_hash = media_blobs_.count(rit->second.avatar_hash) ? rit->second.avatar_hash : std::string{};
        r.incoming = false;
        reqs.push_back(std::move(r));
    }

    SendToClient(session, nlohmann::json{
        {"type", "friends_sync"},
        {"friends", flist},
        {"requests", reqs}
    });
}

bool VeloxServer::EvictSameDeviceSessionsLocked(const std::shared_ptr<ClientSession>& session) {
    const uint64_t aid = session->account_id;
    if (aid == 0) return false;
    bool evicted = false;
    for (auto& [pid, existing] : sessions_) {
        if (pid == session->peer_id || !existing || existing->account_id != aid || !existing->alive.load()) continue;
        const bool same_device = (!session->device_id.empty() && !existing->device_id.empty())
                                     ? existing->device_id == session->device_id
                                     : existing->info.platform == session->info.platform;
        if (!same_device) continue; // PC e celular da mesma conta ficam conectados juntos
        existing->alive.store(false);
        existing->tcp.Shutdown(); // a thread dela faz a limpeza (HandleDisconnect)
        evicted = true;
    }
    if (evicted) SyncSfuRoutesLocked();
    return evicted;
}

std::vector<std::shared_ptr<VeloxServer::ClientSession>> VeloxServer::AccountSessionsLocked(uint64_t account_id) const {
    std::vector<std::shared_ptr<ClientSession>> out;
    if (account_id == 0) return out;
    for (const auto& [pid, s] : sessions_) {
        if (s && s->alive.load() && s->account_id == account_id) out.push_back(s);
    }
    return out;
}

void VeloxServer::KickOtherVoiceSessionsLocked(const std::shared_ptr<ClientSession>& session) {
    if (session->account_id == 0) return;
    for (const auto& other : AccountSessionsLocked(session->account_id)) {
        if (other == session || other->info.voice_channel_id == 0) continue;
        // O mute/ensurdecer do servidor acompanha a pessoa de um aparelho para o outro
        session->info.server_muted = session->info.server_muted || other->info.server_muted;
        session->info.server_deafened = session->info.server_deafened || other->info.server_deafened;
        LeaveVoiceLocked(*other);
        SendToClient(other, {{"type", "force_voice_disconnect"},
                             {"message", "Você entrou na call por outro aparelho."}});
        BroadcastPeerUpdateLocked(other->info);
    }
}

void VeloxServer::MirrorProfileToAccountSessionsLocked(const std::shared_ptr<ClientSession>& session) {
    if (session->account_id == 0) return;
    for (const auto& other : AccountSessionsLocked(session->account_id)) {
        if (other == session) continue;
        other->info.username = session->info.username;
        other->info.accent_color = session->info.accent_color;
        other->info.banner_color = session->info.banner_color;
        other->info.custom_status = session->info.custom_status;
        other->info.bio = session->info.bio;
        other->info.avatar_hash = session->info.avatar_hash;
        other->info.banner_hash = session->info.banner_hash;
        BroadcastPeerUpdateLocked(other->info);
    }
}

void VeloxServer::PushFriendsSyncForAccountLocked(uint64_t account_id) {
    if (account_id == 0) return;
    for (const auto& [pid, s] : sessions_) {
        if (s->alive.load() && s->authenticated && s->account_id == account_id) {
            SendFriendsSyncLocked(s);
        }
    }
}

void VeloxServer::CompleteAuthenticatedLoginLocked(const std::shared_ptr<ClientSession>& session,
                                                   StoredAccount& acc,
                                                   const std::string& raw_session_token) {
    session->authenticated = true;
    if (session->conn_authed) session->conn_authed->store(true);
    session->account_id = acc.id;
    session->info.account_id = acc.id;
    // Sessão antiga do mesmo aparelho cai (reconexão); a do outro aparelho (PC + celular) continua
    EvictSameDeviceSessionsLocked(session);
    session->info.handle = acc.handle;
    session->info.username = acc.display_name;
    session->info.accent_color = acc.accent_color;
    session->info.banner_color = acc.banner_color;
    session->info.custom_status = acc.custom_status;
    session->info.bio = acc.bio;
    session->info.avatar_hash = media_blobs_.count(acc.avatar_hash) ? acc.avatar_hash : std::string{};
    session->info.banner_hash = media_blobs_.count(acc.banner_hash) ? acc.banner_hash : std::string{};
    session->info.online = true;

    // Definição oficial, no servidor, de quem é o dono do app (NUNCA confia no cliente!)
    const bool is_owner = auth_config_.IsAppOwnerEmail(acc.email);
    session->info.is_app_owner = is_owner;
    if (is_owner) {
        session->info.server_muted = false;
        session->info.server_deafened = false;
        SyncSfuRoutesLocked();
    }

    // Inscreve nas guilds em que não está banido (o dono do app tem acesso a todas as guilds)
    session->member_guilds.clear();
    bool members_changed = false;
    for (auto& [gid, sg] : guilds_) {
        if (is_owner) {
            session->member_guilds.insert(gid);
            if (UpsertGuildMemberLocked(sg, session->info)) members_changed = true;
        } else if (!IsAccountBannedLocked(sg, acc.id) &&
                   (sg.open_to_all || sg.allowed_accounts.count(acc.id) > 0)) {
            session->member_guilds.insert(gid);
            if (UpsertGuildMemberLocked(sg, session->info)) members_changed = true;
        }
    }
    if (members_changed) SaveStateLocked();

    AccountProfile ap{};
    ap.account_id = acc.id;
    ap.email = acc.email;
    ap.handle = acc.handle;
    ap.display_name = acc.display_name;
    ap.email_verified = acc.email_verified;
    ap.is_app_owner = is_owner;
    ap.has_google = !acc.google_sub.empty();

    SendToClient(session, nlohmann::json{
        {"type", "auth_result"},
        {"ok", true},
        {"needs_verification", false},
        {"session_token", raw_session_token},
        {"account", ap},
        {"message", is_owner ? "Bem-vindo, Dono do GABCORD!" : "Login realizado com sucesso!"}
    });

    SendToClient(session, nlohmann::json{
        {"type", "welcome"},
        {"peer_id", session->peer_id},
        {"udp_token", session->udp_token},
        {"udp_key", session->udp_key_hex},
        {"udp_port", udp_port_},
        {"server_name", server_name_},
        {"account", ap},
        {"guilds", VisibleGuildsForLocked(*session)},
        {"peers", SnapshotPeersLocked()},
        {"stream_video_pause", true},
        {"recursos", nlohmann::json::array({kServerFeatureGabbot2})}
    });
    SendUpdateOfferLocked(session);

    SendFriendsSyncLocked(session);
    for (uint64_t fid : acc.friends) {
        PushFriendsSyncForAccountLocked(fid);
    }
    BroadcastStateSyncLocked(session->peer_id); // o welcome dele já levou tudo isto
}

void VeloxServer::Log(const std::string& msg) {
    std::lock_guard<std::mutex> lk(log_mtx_);
    if (log_cb_) {
        log_cb_(msg);
    }
}

uint32_t VeloxServer::GenerateRandomToken() {
    static thread_local std::mt19937 rng(std::random_device{}());
    uint32_t t = 0;
    while (t == 0) {
        t = rng();
    }
    return t;
}

std::string VeloxServer::GenerateInviteCodeLocked() {
    static const char kAlphabet[] = "ABCDEFGHJKLMNPQRSTUVWXYZ23456789";
    static thread_local std::mt19937 rng(std::random_device{}());
    std::uniform_int_distribution<size_t> dist(0, sizeof(kAlphabet) - 2);
    for (int attempt = 0; attempt < 32; ++attempt) {
        std::string code = "GAB-";
        for (int i = 0; i < 6; ++i) {
            code.push_back(kAlphabet[dist(rng)]);
        }
        bool dup = false;
        for (const auto& [id, g] : guilds_) {
            if (g.info.invite_code == code) {
                dup = true;
                break;
            }
        }
        if (!dup) return code;
    }
    return "GAB-" + std::to_string(next_guild_id_);
}

void VeloxServer::CreateDefaultGuildIfEmptyLocked(uint32_t accent_color, bool ensure_named) {
    std::string target_name = SanitizeName(server_name_, 40, "GABCORD");
    if (!guilds_.empty()) {
        if (!ensure_named) return;
        for (const auto& [gid, sg] : guilds_) {
            if (sg.info.name == target_name) return;
        }
    }

    StoredGuild g;
    g.info.id = next_guild_id_++;
    g.info.name = target_name;
    g.info.invite_code = GenerateInviteCodeLocked();
    g.info.accent_color = accent_color & 0xFFFFFFu;
    g.info.owner_id = 0;
    g.open_to_all = true;

    auto add_ch = [&](const std::string& name, ChannelType type, const std::string& topic) {
        ChannelInfo ch;
        ch.id = next_channel_id_++;
        ch.guild_id = g.info.id;
        ch.name = name;
        ch.type = type;
        ch.topic = topic;
        g.info.channels.push_back(ch);
    };

    add_ch("geral", ChannelType::Text, "");
    add_ch("clips", ChannelType::Text, "");
    add_ch("Call Principal", ChannelType::Voice, "");
    add_ch("Duo", ChannelType::Voice, "");
    EnsureDefaultRolesLocked(g.info);

    guilds_[g.info.id] = std::move(g);
}

bool VeloxServer::LoadState() {
    if (state_file_.empty()) return false;
    return LoadJsonFileWithBackup(state_file_, "Estado do servidor",
                                  [this](const nlohmann::json& root, bool salvage) { return ApplyStateJson(root, salvage); },
                                  [this](const std::string& m) { Log(m); }) == JsonLoad::Intact;
}

bool VeloxServer::HasCorruptCopy(const std::string& state_file) {
    const std::filesystem::path p = PathFromUtf8(state_file);
    const std::string prefix = p.filename().string();
    std::error_code ec;
    for (std::filesystem::directory_iterator it(p.has_parent_path() ? p.parent_path() : std::filesystem::path("."), ec), end;
         !ec && it != end; it.increment(ec)) {
        const std::string name = it->path().filename().string();
        if (name.rfind(prefix + ".corrupt-", 0) == 0 || name.rfind(prefix + ".bak.corrupt-", 0) == 0) return true;
    }
    return static_cast<bool>(ec); // pasta que não abre: na dúvida, é como se houvesse
}

size_t VeloxServer::CleanupOrphanUploads(const std::string& dir_utf8, const std::unordered_set<std::string>* known_ids) {
    size_t removed = 0;
    std::error_code ec;
    const auto now = std::filesystem::file_time_type::clock::now();
    // O estado só diz que um arquivo sobrou se for mais novo que ele. Se quem cuida do servidor voltou uma cópia antiga
    // do estado, tudo que foi enviado depois dela é "desconhecido" e seria apagado de vez na subida
    auto newest_known = std::filesystem::file_time_type::min();
    if (known_ids) {
        for (const auto& id : *known_ids) {
            std::error_code fec;
            const auto t = std::filesystem::last_write_time(PathFromUtf8(dir_utf8) / (id + ".bin"), fec);
            if (!fec) newest_known = std::max(newest_known, t);
        }
    }
    for (std::filesystem::directory_iterator it(PathFromUtf8(dir_utf8), ec), end; !ec && it != end; it.increment(ec)) {
        std::error_code fec;
        if (!it->is_regular_file(fec)) continue;
        const std::string ext = it->path().extension().string();
        const bool part = ext == ".part";
        if (!part && (ext != ".bin" || !known_ids)) continue;
        const std::string id = it->path().stem().string();
        if (id.size() != 32 || id.find_first_not_of("0123456789abcdef") != std::string::npos) continue;
        if (!part && known_ids->count(id) > 0) continue;
        const auto written = it->last_write_time(fec);
        if (fec || now - written < (part ? std::chrono::hours(1) : std::chrono::hours(24 * 7))) continue;
        if (!part && written > newest_known + std::chrono::minutes(1)) continue;
        if (std::filesystem::remove(it->path(), fec)) ++removed;
    }
    return removed;
}

std::unordered_set<std::string> VeloxServer::KnownUploadsLocked(bool state_intact) {
    std::unordered_set<std::string> ids;
    // Estado que veio da cópia ou foi salvo em parte pode não conhecer arquivos que ainda serão recuperados à mão a
    // partir do .corrupt-*: enquanto ele existir, nenhum arquivo é tratado como abandonado
    if (!state_intact || HasCorruptCopy(state_file_)) return ids;
    for (const auto& [fid, rec] : stored_files_) {
        ids.insert(fid);
        ids.insert(PathFromUtf8(rec.disk_path).stem().string());
    }
    for (const auto& [cid, dq] : channel_messages_) {
        for (const auto& m : dq) for (const auto& att : m.attachments) ids.insert(att.file_id);
    }
    return ids;
}

bool VeloxServer::ApplyStateJson(const nlohmann::json& root, bool salvage) {
    std::lock_guard<std::mutex> lk(state_mtx_);
    try {
        if (!root.is_object()) throw std::runtime_error("o conteúdo não é um objeto JSON");
        // Um estado de verdade sempre tem a lista de grupos: sem ela, aceitar o arquivo apagaria tudo na próxima gravação
        if (!root.contains("guilds") || !root["guilds"].is_array()) throw std::runtime_error("sem a lista de grupos");
        next_guild_id_ = SavedCounter(root, "next_guild_id", salvage);
        next_channel_id_ = SavedCounter(root, "next_channel_id", salvage);
        next_role_id_ = SavedCounter(root, "next_role_id", salvage);
        next_message_id_ = SavedCounter(root, "next_message_id", salvage);

        guilds_.clear();
        {
            for (const auto& gj : root["guilds"]) try {
                StoredGuild sg;
                sg.info = gj.at("info").get<GuildInfo>();
                sg.open_to_all = gj.value("open_to_all", true);
                if (gj.contains("allowed_usernames") && gj["allowed_usernames"].is_array()) {
                    for (const auto& u : gj["allowed_usernames"]) {
                        sg.allowed_usernames.insert(u.get<std::string>());
                    }
                }
                if (gj.contains("allowed_accounts") && gj["allowed_accounts"].is_array()) {
                    for (const auto& a : gj["allowed_accounts"]) {
                        sg.allowed_accounts.insert(a.get<uint64_t>());
                    }
                }
                PruneAllowedUsernames(sg);
                if (salvage && sg.info.id == 0) continue; // cortado antes do número do grupo
                next_guild_id_ = std::max(next_guild_id_, sg.info.id + 1);
                for (const auto& ch : sg.info.channels) {
                    next_channel_id_ = std::max(next_channel_id_, ch.id + 1);
                }
                EnsureDefaultRolesLocked(sg.info);
                // Preenche known_members ao migrar de um server_state.json mais antigo
                if (sg.info.members.empty() && !accounts_.empty()) {
                    auto add_acc_member = [&](const StoredAccount& a) {
                        if (a.id == 0 || !a.email_verified) return;
                        if (IsAccountBannedLocked(sg, a.id)) return;
                        for (const auto& existing : sg.info.members) {
                            if (existing.account_id == a.id) return;
                        }
                        GuildMemberRecord rec{};
                        rec.account_id = a.id;
                        rec.handle = a.handle;
                        rec.username = a.display_name;
                        rec.accent_color = a.accent_color;
                        rec.banner_color = a.banner_color;
                        rec.custom_status = a.custom_status;
                        rec.bio = a.bio;
                        rec.avatar_hash = a.avatar_hash;
                        rec.banner_hash = a.banner_hash;
                        rec.is_app_owner = auth_config_.IsAppOwnerEmail(a.email);
                        rec.last_seen_ms = 0;
                        sg.info.members.push_back(std::move(rec));
                    };
                    if (sg.open_to_all) {
                        for (const auto& [aid, a] : accounts_) add_acc_member(a);
                    } else {
                        if (sg.info.owner_account_id != 0) {
                            auto oit = accounts_.find(sg.info.owner_account_id);
                            if (oit != accounts_.end()) add_acc_member(oit->second);
                        }
                        for (uint64_t aid : sg.allowed_accounts) {
                            auto ait = accounts_.find(aid);
                            if (ait != accounts_.end()) add_acc_member(ait->second);
                        }
                    }
                }
                guilds_[sg.info.id] = std::move(sg);
            } catch (const std::exception&) {
                if (!salvage) throw;
            }
        }

        channel_messages_.clear();
        if (root.contains("messages") && root["messages"].is_object()) {
            for (auto it = root["messages"].begin(); it != root["messages"].end(); ++it) try {
                uint64_t cid = std::stoull(it.key());
                auto& dq = channel_messages_[cid];
                for (const auto& mj : it.value()) try {
                    ChatMessage m = mj.get<ChatMessage>();
                    if (salvage && m.id == 0) continue;
                    next_message_id_ = std::max(next_message_id_, m.id + 1);
                    dq.push_back(std::move(m));
                } catch (const std::exception&) {
                    if (!salvage) throw;
                }
            } catch (const std::exception&) {
                if (!salvage) throw;
            }
        }

        stored_files_.clear();
        if (root.contains("stored_files") && root["stored_files"].is_array()) {
            for (const auto& fj : root["stored_files"]) try {
                StoredFileRecord rec{};
                rec.file_id = fj.value("file_id", std::string{});
                rec.guild_id = fj.value("guild_id", uint64_t{0});
                rec.channel_id = fj.value("channel_id", uint64_t{0});
                rec.filename = fj.value("filename", std::string{});
                rec.size_bytes = fj.value("size_bytes", uint64_t{0});
                rec.mime_type = fj.value("mime_type", std::string{});
                rec.sha256 = fj.value("sha256", std::string{});
                rec.is_image = fj.value("is_image", false);
                rec.is_gif = fj.value("is_gif", false);
                rec.thumb_hash = fj.value("thumb_hash", std::string{});
                rec.disk_path = fj.value("disk_path", std::string{});
                if (!rec.file_id.empty() && !rec.disk_path.empty()) {
                    stored_files_[rec.file_id] = std::move(rec);
                }
            } catch (const std::exception&) {
                if (!salvage) throw;
            }
        }

        guild_cloud_revs_.clear();
        if (root.contains("guild_cloud_revs") && root["guild_cloud_revs"].is_object()) {
            for (auto it = root["guild_cloud_revs"].begin(); it != root["guild_cloud_revs"].end(); ++it) {
                if (it.value().is_number_integer()) {
                    guild_cloud_revs_[it.key()] = std::max<int64_t>(1, it.value().get<int64_t>());
                }
            }
        }
        // Teto de mensagens por canal (as mais antigas saem junto com os anexos delas)
        for (auto& [cid, dq] : channel_messages_) {
            if (dq.size() > kMaxMessagesPerChannel) EvictOverflowMessagesLocked(cid);
        }
        return !salvage || !guilds_.empty();
    } catch (const std::exception& e) {
        guilds_.clear();
        channel_messages_.clear();
        stored_files_.clear();
        guild_cloud_revs_.clear();
        Log(std::string("[Server] Estado salvo inválido: ") + e.what());
        return false;
    }
}

// UTF-8 inválido vira U+FFFD em vez de lançar exceção (senão o estado nunca mais seria salvo)
static std::string DumpCompact(const nlohmann::json& j) {
    return j.dump(-1, ' ', false, nlohmann::json::error_handler_t::replace);
}

static void AppendJsonString(std::string& out, const std::string& s) {
    for (const unsigned char c : s) {
        if (c < 0x20 || c > 0x7E || c == '"' || c == '\\') { // acento, emoji, aspas: a biblioteca cuida do escape
            out += DumpCompact(s);
            return;
        }
    }
    out += '"';
    out += s;
    out += '"';
}

void AppendChatMessageJson(std::string& out, const ChatMessage& m) {
    const auto num = [&out](const char* key, auto v) { out += key; out += std::to_string(v); };
    const auto str = [&out](const char* key, const std::string& v) { out += key; AppendJsonString(out, v); };
    const auto flag = [&out](const char* key, bool v) { out += key; out += v ? "true" : "false"; };
    // Campos em ordem alfabética, como a biblioteca grava
    out += "{\"attachments\":";
    out += m.attachments.empty() ? "[]" : DumpCompact(m.attachments);
    num(",\"author_account_id\":", m.author_account_id);
    num(",\"author_color\":", m.author_color);
    num(",\"author_id\":", m.author_id);
    str(",\"author_name\":", m.author_name);
    num(",\"channel_id\":", m.channel_id);
    str(",\"content\":", m.content);
    flag(",\"edited\":", m.edited);
    num(",\"id\":", m.id);
    flag(",\"is_system\":", m.is_system);
    flag(",\"pinned\":", m.pinned);
    out += ",\"reactions\":";
    out += m.reactions.empty() ? "[]" : DumpCompact(m.reactions);
    str(",\"reply_author\":", m.reply_author);
    str(",\"reply_preview\":", m.reply_preview);
    num(",\"reply_to_id\":", m.reply_to_id);
    num(",\"timestamp_ms\":", m.timestamp_ms);
    out += '}';
}

std::string VeloxServer::BuildStateTextLocked() const {
    // As mensagens são quase o arquivo todo e vão direto para o texto: montar a árvore JSON de milhares delas a cada
    // gravação segurava state_mtx_ (chat e controle parados) e ocupava dezenas de MB por alguns instantes
    std::string out = DumpCompact(BuildStateJsonLocked());
    out.pop_back(); // reabre o objeto para a última chave
    out.reserve(last_state_bytes_ + last_state_bytes_ / 16 + 4096);
    out += ",\"messages\":{";
    bool first_channel = true;
    for (const auto& [cid, dq] : channel_messages_) {
        if (!first_channel) out += ',';
        first_channel = false;
        out += '"' + std::to_string(cid) + "\":[";
        for (const auto& m : dq) {
            AppendChatMessageJson(out, m);
            out += ',';
        }
        if (!dq.empty()) out.pop_back();
        out += ']';
    }
    out += "}}";
    last_state_bytes_ = out.size();
    return out;
}

nlohmann::json VeloxServer::BuildStateJsonLocked() const {
    nlohmann::json root;
    root["next_guild_id"] = next_guild_id_;
    root["next_channel_id"] = next_channel_id_;
    root["next_role_id"] = next_role_id_;
    root["next_message_id"] = next_message_id_;

    nlohmann::json garr = nlohmann::json::array();
    for (const auto& [gid, sg] : guilds_) {
        nlohmann::json item;
        item["info"] = sg.info;
        item["open_to_all"] = sg.open_to_all;
        item["allowed_usernames"] = std::vector<std::string>(sg.allowed_usernames.begin(), sg.allowed_usernames.end());
        item["allowed_accounts"] = std::vector<uint64_t>(sg.allowed_accounts.begin(), sg.allowed_accounts.end());
        garr.push_back(std::move(item));
    }
    root["guilds"] = std::move(garr);

    nlohmann::json farr = nlohmann::json::array();
    for (const auto& [fid, rec] : stored_files_) {
        farr.push_back({
            {"file_id", rec.file_id},
            {"guild_id", rec.guild_id},
            {"channel_id", rec.channel_id},
            {"filename", rec.filename},
            {"size_bytes", rec.size_bytes},
            {"mime_type", rec.mime_type},
            {"sha256", rec.sha256},
            {"is_image", rec.is_image},
            {"is_gif", rec.is_gif},
            {"thumb_hash", rec.thumb_hash},
            {"disk_path", rec.disk_path}
        });
    }
    root["stored_files"] = std::move(farr);

    if (!guild_cloud_revs_.empty()) {
        nlohmann::json revs = nlohmann::json::object();
        for (const auto& [code, rev] : guild_cloud_revs_) revs[code] = rev;
        root["guild_cloud_revs"] = std::move(revs);
    }
    return root;
}

void VeloxServer::SaveStateLocked() {
    // Não grava aqui dentro da trava: pede a gravação logo (sem o atraso de 1,5 s); a thread de manutenção
    // serializa rapidinho na trava e grava no disco fora dela (FlushDeferredStateIfNeeded)
    if (state_file_.empty()) return;
    MarkStateDirtyLocked();
    state_flush_asap_ = true;
}

void VeloxServer::SaveStateNowLocked() {
    // Gravação síncrona: só na subida e no desligamento
    if (state_file_.empty()) return;
    try {
        std::string payload = BuildStateTextLocked();
        state_dirty_ = false;
        state_flush_asap_ = false;
        if (!WriteStateFileToDisk(state_file_, payload)) {
            state_dirty_ = true;
            Log("[Server] ERRO: não consegui gravar o estado em disco (" + state_file_ + ").");
        } else {
            ResetChatJournal(payload); // o estado gravado já tem tudo que estava no diário
            chat_journal_pending_.clear();
        }
    } catch (const std::exception& e) {
        Log(std::string("[Server] ERRO ao montar o estado: ") + e.what());
    }
}

bool VeloxServer::WriteStateFileToDisk(const std::string& path, const std::string& payload) {
    std::lock_guard<std::mutex> dlk(disk_io_mtx_);
    if (AlreadySaved(saved_state_, path, payload)) return true;
    const uint32_t now_ms = NowSteadyMs();
    if (now_ms - last_state_backup_ms_ >= kBackupEveryMs) {
        // O arquivo atual foi gravado por nós (é bom): vira a cópia de segurança antes de ser trocado
        last_state_backup_ms_ = now_ms;
        RefreshBackupCopy(path);
    }
    const bool ok = WriteFileAtomicUtf8(path, payload);
    saved_state_ = ok ? SavedFileMark{payload.size(), std::hash<std::string>{}(payload)} : SavedFileMark{};
    return ok;
}

void VeloxServer::MarkStateDirtyLocked() {
    if (state_file_.empty()) return;
    if (!state_dirty_) {
        state_dirty_ = true;
        state_dirty_since_ms_ = NowSteadyMs();
    }
}

void VeloxServer::FlushDeferredStateIfNeeded(bool force) {
    if (state_file_.empty()) return;
    std::string payload, target_file;
    uint32_t t0 = 0;
    size_t journal_cut = 0; // linhas do diário que este estado já leva
    {
        std::lock_guard<std::mutex> lk(state_mtx_);
        if (!state_dirty_) return;
        const uint32_t now_ms = t0 = NowSteadyMs();
        if (!force && !state_flush_asap_ && (now_ms - state_dirty_since_ms_) < state_flush_gap_ms_) return;
        try {
            payload = BuildStateTextLocked();
            target_file = state_file_;
            journal_cut = chat_journal_pending_.size();
            state_dirty_ = false;
            state_flush_asap_ = false;
        } catch (const std::exception& e) {
            state_dirty_since_ms_ = now_ms; // tenta de novo daqui a pouco, sem girar
            if (ShouldNotifyLegacyClient("log:state-build", 60u * 1000u)) {
                Log(std::string("[Server] ERRO ao montar o estado: ") + e.what());
            }
            return;
        }
    }
    // O disco fica totalmente FORA de state_mtx_ para chat e controle nunca travarem!
    if (!WriteStateFileToDisk(target_file, payload)) {
        std::lock_guard<std::mutex> lk(state_mtx_);
        MarkStateDirtyLocked(); // continua sujo: tenta de novo daqui a 1,5 s
        if (ShouldNotifyLegacyClient("log:state-write", 60u * 1000u)) {
            Log("[Server] ERRO: não consegui gravar o estado em disco (" + target_file + "); vou tentar de novo.");
        }
    } else {
        // O diário recomeça sobre o estado novo. O que chegou depois de o estado ser montado continua na fila e
        // vai para o diário novo na próxima volta
        ResetChatJournal(payload);
        std::lock_guard<std::mutex> lk(state_mtx_);
        chat_journal_pending_.erase(0, std::min(journal_cut, chat_journal_pending_.size()));
    }
    // O arquivo tem o histórico inteiro e era regravado a cada 1,5 s de conversa. A espera passa a ser 20x o que a
    // gravação custou (ela nunca ocupa mais que ~5% do tempo) ou o tamanho a 400 KB/s, o que for maior, até 10 s.
    // Uma queda feia perde no máximo essa espera; desligar o servidor grava na hora
    const uint32_t cost_ms = NowSteadyMs() - t0;
    const uint32_t size_ms = static_cast<uint32_t>(std::min<size_t>(payload.size() / 400u, 10000u));
    std::lock_guard<std::mutex> lk(state_mtx_);
    state_flush_gap_ms_ = std::clamp<uint32_t>(std::max(cost_ms * 20u, size_ms), 1500u, 10000u);
}

void VeloxServer::StoreMediaBlobLocked(const std::string& hash, std::string data_b64) {
    if (hash.empty() || data_b64.empty() || data_b64.size() > kMaxMediaBlobsTotalBytes) return;
    auto existing = media_blobs_.find(hash);
    if (existing != media_blobs_.end()) {
        media_blobs_bytes_ -= existing->second.size();
        media_blobs_bytes_ += data_b64.size();
        existing->second = std::move(data_b64);
    } else {
        media_blobs_bytes_ += data_b64.size();
        media_blob_order_.push_back(hash);
        media_blobs_[hash] = std::move(data_b64);
    }
    // Impõe TANTO o orçamento estrito de 24 MiB de RAM QUANTO o teto de 128 entradas (protege VMs na nuvem de 1 GB de RAM contra OOM!)
    while ((media_blobs_bytes_ > kMaxMediaBlobsTotalBytes || media_blob_order_.size() > 128u) &&
           media_blob_order_.size() > 1u) {
        std::string old_h = std::move(media_blob_order_.front());
        media_blob_order_.pop_front();
        if (old_h == hash) {
            media_blob_order_.push_back(std::move(old_h));
            break;
        }
        auto oit = media_blobs_.find(old_h);
        if (oit != media_blobs_.end()) {
            if (media_blobs_bytes_ >= oit->second.size()) media_blobs_bytes_ -= oit->second.size();
            else media_blobs_bytes_ = 0;
            media_blobs_.erase(oit);
        }
    }
}

bool VeloxServer::AccountInGuildLocked(const StoredGuild& sg, uint64_t account_id) const {
    if (account_id == 0) return true; // convidado: não tem como ser expulso por conta (o init já conferiu)
    if (IsAccountAppOwnerLocked(account_id)) return true;
    if (IsAccountBannedLocked(sg, account_id)) return false;
    return sg.open_to_all || sg.allowed_accounts.count(account_id) > 0;
}

bool VeloxServer::CanAccessGuildLocked(const ClientSession& s, uint64_t gid) {
    auto git = guilds_.find(gid);
    if (gid == 0 || git == guilds_.end()) return false;
    if (s.info.is_app_owner) return true;
    if (s.member_guilds.count(gid) == 0) return false;
    return !(s.account_id != 0 && IsAccountBannedLocked(git->second, s.account_id));
}

bool VeloxServer::CanUseChannelLocked(const ClientSession& s, uint64_t gid, uint64_t cid, ChannelType type) {
    if (cid == 0 || !CanAccessGuildLocked(s, gid)) return false;
    const auto git = guilds_.find(gid);
    for (const auto& ch : git->second.info.channels) {
        if (ch.id == cid) return ch.type == type;
    }
    return false;
}

uint64_t VeloxServer::GuildOfChannelLocked(uint64_t cid) const {
    if (cid == 0) return 0;
    for (const auto& [gid, sg] : guilds_) {
        for (const auto& ch : sg.info.channels) {
            if (ch.id == cid) return gid;
        }
    }
    return 0;
}

void VeloxServer::UpdateCameraViewersLocked() {
    for (const auto& [pid, s] : sessions_) {
        if (!s) continue;
        if (s->info.voice_channel_id == 0 || !s->alive.load()) s->info.camera_on = false;
    }
    for (const auto& [pid, s] : sessions_) {
        if (!s || !s->alive.load()) continue;
        if (!s->info.camera_on) {
            s->camera_viewers_sent = 0;
            continue;
        }
        uint32_t count = 0;
        for (const auto& [oid, o] : sessions_) {
            if (oid == pid || !o || !o->alive.load()) continue;
            if (o->camera_view && o->info.voice_channel_id == s->info.voice_channel_id) ++count;
        }
        if (count != s->camera_viewers_sent) {
            s->camera_viewers_sent = count;
            SendToClient(s, nlohmann::json{{"type", "camera_viewers"}, {"count", count}});
        }
    }
}

void VeloxServer::SyncSfuRoutesLocked() {
    UpdateCameraViewersLocked();
    std::lock_guard<std::mutex> slk(sfu_mtx_);
    std::vector<SfuPeerRoute> next;
    next.reserve(sessions_.size());
    for (const auto& [pid, s] : sessions_) {
        if (!s || !s->alive.load()) continue;
        SfuPeerRoute r{};
        r.peer_id = s->peer_id;
        r.udp_token = s->udp_token;
        r.cipher = s->udp_cipher;
        r.voice_channel_id = s->info.voice_channel_id;
        r.watching_streamer_id = s->watching_streamer_id;
        r.alive = true;
        r.streaming = s->info.streaming;
        r.server_muted = s->info.server_muted;
        r.deafened = (s->info.deafened || s->info.server_deafened);
        r.camera_on = s->info.camera_on;
        r.camera_view = s->camera_view;
        r.stream_video_paused = s->stream_video_paused;
        // Preserva o endpoint UDP ativo já aprendido da tabela de roteamento atual
        for (const auto& prev : sfu_routes_) {
            if (prev.peer_id == r.peer_id) {
                r.udp_ep = prev.udp_ep;
                r.last_udp_ms = prev.last_udp_ms;
                r.last_pli_ms[0] = prev.last_pli_ms[0];
                r.last_pli_ms[1] = prev.last_pli_ms[1];
                break;
            }
        }
        next.push_back(r);
    }
    sfu_routes_.swap(next);
}

void VeloxServer::MarkGuildCloudDirtyLocked(uint64_t guild_id) {
    if (single_guild_mode_) return; // idem QueueCloudMessageDirtyLocked: ninguém esvazia esta fila na VM
    auto it = guilds_.find(guild_id);
    if (it == guilds_.end() || it->second.info.invite_code.empty()) return;
    const std::string& code = it->second.info.invite_code;
    guild_cloud_revs_[code] = std::max<int64_t>(1, guild_cloud_revs_[code] + 1);
    dirty_cloud_guilds_.insert(code);
}

void VeloxServer::QueueCloudMessageDirtyLocked(uint64_t guild_id, uint64_t channel_id,
                                               const ChatMessage& msg, bool deleted) {
    JournalChatLocked(channel_id, msg, deleted); // toda mudança de mensagem passa por aqui
    // A fila da nuvem é esvaziada pelo app do PC que hospeda o grupo (PopDirtyCloudWork). O servidor dedicado
    // (modo de grupo único) não tem quem esvazie: cada mensagem ficava na memória para sempre
    if (single_guild_mode_) return;
    auto it = guilds_.find(guild_id);
    if (it == guilds_.end() || it->second.info.invite_code.empty() || channel_id == 0 || msg.id == 0) return;
    const std::string& code = it->second.info.invite_code;
    const std::string key = code + ":" + std::to_string(channel_id) + ":" + std::to_string(msg.id);
    DirtyCloudMessage d{};
    d.invite_code = code;
    d.channel_id = channel_id;
    d.msg = msg;
    d.deleted = deleted;
    dirty_cloud_messages_[key] = std::move(d);
}

bool VeloxServer::ExportGuildCloudSnapshot(const std::string& invite_code,
                                           std::string& out_state_json,
                                           std::string& out_server_name,
                                           uint32_t& out_accent_color,
                                           int64_t& out_rev,
                                           std::vector<ChatMessage>& out_all_messages) const {
    out_state_json.clear();
    out_server_name.clear();
    out_accent_color = 0x5865F2;
    out_rev = 1;
    out_all_messages.clear();

    std::lock_guard<std::mutex> lk(state_mtx_);
    const StoredGuild* found = nullptr;
    for (const auto& [gid, sg] : guilds_) {
        if (sg.info.invite_code == invite_code) { found = &sg; break; }
    }
    if (!found) return false;

    nlohmann::json st;
    st["info"] = found->info;
    st["open_to_all"] = found->open_to_all;
    st["allowed_usernames"] = std::vector<std::string>(found->allowed_usernames.begin(), found->allowed_usernames.end());
    st["allowed_accounts"] = std::vector<uint64_t>(found->allowed_accounts.begin(), found->allowed_accounts.end());
    st["next_channel_id"] = next_channel_id_;
    st["next_role_id"] = next_role_id_;
    st["next_message_id"] = next_message_id_;

    out_state_json = st.dump(-1, ' ', false, nlohmann::json::error_handler_t::replace);
    out_server_name = found->info.name;
    out_accent_color = found->info.accent_color;
    auto rit = guild_cloud_revs_.find(invite_code);
    out_rev = (rit != guild_cloud_revs_.end()) ? std::max<int64_t>(1, rit->second) : 1;

    for (const auto& ch : found->info.channels) {
        if (ch.type != ChannelType::Text) continue;
        auto cit = channel_messages_.find(ch.id);
        if (cit == channel_messages_.end()) continue;
        for (const auto& m : cit->second) {
            out_all_messages.push_back(m);
        }
    }
    return true;
}

bool VeloxServer::ImportGuildCloudSnapshot(const std::string& invite_code,
                                           const std::string& state_json,
                                           int64_t cloud_rev,
                                           const std::vector<std::pair<ChatMessage, bool>>& cloud_messages,
                                           std::vector<ChatMessage>& out_local_only_messages,
                                           bool& out_local_was_newer) {
    out_local_only_messages.clear();
    out_local_was_newer = false;
    if (invite_code.empty() || state_json.empty()) return false;

    nlohmann::json st;
    try {
        st = nlohmann::json::parse(state_json);
    } catch (...) {
        return false;
    }
    if (!st.is_object() || !st.contains("info")) return false;

    StoredGuild incoming;
    try {
        incoming.info = st.at("info").get<GuildInfo>();
        incoming.info.invite_code = invite_code;
        incoming.open_to_all = st.value("open_to_all", true);
        if (st.contains("allowed_usernames") && st["allowed_usernames"].is_array()) {
            for (const auto& u : st["allowed_usernames"]) incoming.allowed_usernames.insert(u.get<std::string>());
        }
        if (st.contains("allowed_accounts") && st["allowed_accounts"].is_array()) {
            for (const auto& a : st["allowed_accounts"]) incoming.allowed_accounts.insert(a.get<uint64_t>());
        }
    } catch (...) {
        return false;
    }

    std::lock_guard<std::mutex> lk(state_mtx_);
    next_channel_id_ = std::max(next_channel_id_, st.value("next_channel_id", uint64_t{1}));
    next_role_id_    = std::max(next_role_id_,    st.value("next_role_id", uint64_t{1}));
    next_message_id_ = std::max(next_message_id_, st.value("next_message_id", uint64_t{1}));
    for (const auto& ch : incoming.info.channels) next_channel_id_ = std::max(next_channel_id_, ch.id + 1);
    for (const auto& rl : incoming.info.roles)    next_role_id_    = std::max(next_role_id_, rl.id + 1);

    // Acha a guild existente pelo invite_code (se o dono está voltando a ficar online) ou insere uma nova (host de failover)
    StoredGuild* target = nullptr;
    for (auto& [gid, sg] : guilds_) {
        if (sg.info.invite_code == invite_code) { target = &sg; break; }
    }

    const int64_t local_rev = guild_cloud_revs_.count(invite_code) ? guild_cloud_revs_[invite_code] : 0;
    if (!target) {
        if (incoming.info.id == 0 || guilds_.count(incoming.info.id) > 0) {
            incoming.info.id = next_guild_id_++;
        } else {
            next_guild_id_ = std::max(next_guild_id_, incoming.info.id + 1);
        }
        for (auto& ch : incoming.info.channels) ch.guild_id = incoming.info.id;
        EnsureDefaultRolesLocked(incoming.info);
        const uint64_t new_gid = incoming.info.id;
        guilds_[new_gid] = std::move(incoming);
        target = &guilds_[new_gid];
        guild_cloud_revs_[invite_code] = std::max<int64_t>(1, cloud_rev);
    } else {
        if (cloud_rev >= local_rev) {
            const uint64_t keep_gid = target->info.id;
            const uint64_t keep_owner = (incoming.info.owner_account_id != 0)
                                            ? incoming.info.owner_account_id
                                            : target->info.owner_account_id;
            target->info.name = incoming.info.name;
            target->info.accent_color = incoming.info.accent_color;
            target->info.owner_account_id = keep_owner;
            target->open_to_all = incoming.open_to_all;
            for (const auto& u : incoming.allowed_usernames) target->allowed_usernames.insert(u);
            for (uint64_t a : incoming.allowed_accounts) target->allowed_accounts.insert(a);

            // Substitui canais/cargos/member_roles/bans pelo estado mais novo da nuvem, mantendo o guild_id intacto
            if (!incoming.info.channels.empty()) {
                target->info.channels = incoming.info.channels;
                for (auto& ch : target->info.channels) ch.guild_id = keep_gid;
            }
            if (!incoming.info.roles.empty()) {
                target->info.roles = incoming.info.roles;
            }
            target->info.member_roles = incoming.info.member_roles;
            target->info.bans = incoming.info.bans;
            EnsureDefaultRolesLocked(target->info);
            guild_cloud_revs_[invite_code] = std::max<int64_t>(1, cloud_rev);
        } else {
            out_local_was_newer = true;
            // Ainda adota qualquer canal criado remotamente em outro host de failover
            for (const auto& rch : incoming.info.channels) {
                bool exists = false;
                for (const auto& lch : target->info.channels) {
                    if (lch.id == rch.id) { exists = true; break; }
                }
                if (!exists) {
                    ChannelInfo cp = rch;
                    cp.guild_id = target->info.id;
                    target->info.channels.push_back(std::move(cp));
                }
            }
        }

        // Une as listas de membros de forma limpa (fica com o last_seen_ms mais novo e as informações de perfil mais completas)
        for (const auto& rm : incoming.info.members) {
            auto mit = std::find_if(target->info.members.begin(), target->info.members.end(),
                                    [&](const GuildMemberRecord& lm) {
                                        if (rm.account_id != 0 && lm.account_id == rm.account_id) return true;
                                        if (!rm.handle.empty() && lm.handle == rm.handle) return true;
                                        return false;
                                    });
            if (mit == target->info.members.end()) {
                target->info.members.push_back(rm);
            } else if (rm.last_seen_ms > mit->last_seen_ms) {
                mit->last_seen_ms = rm.last_seen_ms;
                if (!rm.username.empty()) mit->username = rm.username;
                if (!rm.handle.empty()) mit->handle = rm.handle;
                if (!rm.bio.empty()) mit->bio = rm.bio;
                if (!rm.avatar_hash.empty()) mit->avatar_hash = rm.avatar_hash;
                if (!rm.banner_hash.empty()) mit->banner_hash = rm.banner_hash;
                mit->accent_color = rm.accent_color;
                mit->banner_color = rm.banner_color;
                mit->is_app_owner = mit->is_app_owner || rm.is_app_owner;
            }
        }
    }

    // Mescla TODAS as mensagens da nuvem em channel_messages_ por (channel_id, message_id)
    std::unordered_map<uint64_t, std::unordered_set<uint64_t>> cloud_ids_by_ch;
    for (const auto& [cm, is_del] : cloud_messages) {
        if (cm.channel_id == 0 || cm.id == 0) continue;
        next_message_id_ = std::max(next_message_id_, cm.id + 1);
        cloud_ids_by_ch[cm.channel_id].insert(cm.id);
        auto& dq = channel_messages_[cm.channel_id];
        auto it = std::find_if(dq.begin(), dq.end(), [&](const ChatMessage& m) { return m.id == cm.id; });
        if (is_del) {
            if (it != dq.end()) dq.erase(it);
        } else {
            if (it == dq.end()) dq.push_back(cm);
            else *it = cm;
        }
    }

    // Ordena as mensagens mescladas por canal e detecta mensagens que só existem localmente e ainda não foram enviadas para a nuvem
    for (const auto& ch : target->info.channels) {
        if (ch.type != ChannelType::Text) continue;
        auto cit = channel_messages_.find(ch.id);
        if (cit == channel_messages_.end()) continue;
        auto& dq = cit->second;
        std::sort(dq.begin(), dq.end(), [](const ChatMessage& a, const ChatMessage& b) {
            return a.id < b.id;
        });
        const auto& seen_set = cloud_ids_by_ch[ch.id];
        for (const auto& m : dq) {
            next_message_id_ = std::max(next_message_id_, m.id + 1);
            if (seen_set.count(m.id) == 0) {
                out_local_only_messages.push_back(m);
            }
        }
    }

    SaveStateLocked();
    if (!sessions_.empty()) {
        // Garante que as sessões de loopback conectadas / ativas vejam a guild importada na hora
        for (auto& [pid, s] : sessions_) {
            if (s->info.is_app_owner || target->open_to_all ||
                (s->account_id != 0 && target->allowed_accounts.count(s->account_id) > 0)) {
                s->member_guilds.insert(target->info.id);
            }
        }
        BroadcastStateSyncLocked();
        BroadcastToGuildMembersLocked(target->info.id, nlohmann::json{
            {"type", "cloud_history_synced"},
            {"guild_id", target->info.id}
        });
    }
    return true;
}

bool VeloxServer::PopDirtyCloudWork(std::vector<std::string>& out_dirty_guild_codes,
                                    std::vector<DirtyCloudMessage>& out_dirty_messages) {
    out_dirty_guild_codes.clear();
    out_dirty_messages.clear();
    std::lock_guard<std::mutex> lk(state_mtx_);
    if (dirty_cloud_guilds_.empty() && dirty_cloud_messages_.empty()) return false;
    out_dirty_guild_codes.assign(dirty_cloud_guilds_.begin(), dirty_cloud_guilds_.end());
    dirty_cloud_guilds_.clear();
    out_dirty_messages.reserve(dirty_cloud_messages_.size());
    for (auto& [k, v] : dirty_cloud_messages_) {
        out_dirty_messages.push_back(std::move(v));
    }
    dirty_cloud_messages_.clear();
    return true;
}

void VeloxServer::RequeueDirtyCloudWork(const std::vector<std::string>& guild_codes,
                                        const std::vector<DirtyCloudMessage>& messages) {
    std::lock_guard<std::mutex> lk(state_mtx_);
    for (const auto& c : guild_codes) {
        if (!c.empty()) dirty_cloud_guilds_.insert(c);
    }
    for (const auto& m : messages) {
        if (m.invite_code.empty() || m.channel_id == 0 || m.msg.id == 0) continue;
        const std::string key = m.invite_code + ":" + std::to_string(m.channel_id) + ":" + std::to_string(m.msg.id);
        if (dirty_cloud_messages_.find(key) == dirty_cloud_messages_.end()) {
            dirty_cloud_messages_[key] = m;
        }
    }
}

bool VeloxServer::HasDirtyCloudWork() const {
    std::lock_guard<std::mutex> lk(state_mtx_);
    return !dirty_cloud_guilds_.empty() || !dirty_cloud_messages_.empty();
}

bool VeloxServer::Start(uint16_t port, const std::string& state_file, const std::string& server_name,
                        uint32_t default_accent_color, bool ensure_named_guild, bool start_empty) {
    if (running_.load()) return false;
    if (!wsa_.Ok()) return false;

    is_failover_host_ = start_empty;
    const std::string default_state = GetServerStatePath();
    state_file_ = state_file.empty() ? default_state : state_file;
    if (state_file_ == default_state) {
        accounts_file_ = GetAccountsPath();
    } else {
        accounts_file_ = state_file_ + ".accounts.json";
    }
    server_name_ = server_name;
    {
        std::string tls_err;
        const std::filesystem::path sp = PathFromUtf8(state_file_);
        std::string tls_dir = ".";
        if (sp.has_parent_path()) {
            const auto u8 = sp.parent_path().u8string();
            tls_dir.assign(u8.begin(), u8.end());
        }
        update_manifest_path_ = tls_dir + "/update.json";
        tls_identity_ = LoadOrCreateTlsIdentity(tls_dir, tls_err);
        if (!tls_identity_) {
            Log("[TLS] Falha ao carregar a identidade TLS: " + tls_err);
            return false;
        }
        tls_pin_ = TlsIdentityPin(*tls_identity_);
        Log("[TLS] Canal criptografado ativo. Pin da chave do servidor: " + tls_pin_);
    }
    if (!auth_config_explicit_) {
        auth_config_.Load();
    }
    {
        std::lock_guard<std::mutex> dlk(disk_io_mtx_);
        saved_state_ = {};
        saved_accounts_ = {};
        chat_journal_ready_ = false;
        chat_journal_bytes_ = 0;
    }
    {
        std::lock_guard<std::mutex> lk(state_mtx_);
        media_blobs_.clear();
        media_blob_order_.clear();
        media_blobs_bytes_ = 0;
        state_dirty_ = false;
    }
    {
        std::lock_guard<std::mutex> slk(sfu_mtx_);
        sfu_routes_.clear();
    }
    if (!start_empty) {
        LoadAccounts();
        const bool intact = LoadState();
        std::lock_guard<std::mutex> lk(state_mtx_);
        chat_journal_pending_.clear();
        // O chat dos últimos instantes antes de uma queda feia está no diário (só vale por cima do estado inteiro)
        if (const size_t n = intact ? ReplayChatJournalLocked() : 0; n > 0) {
            Log("[Server] " + std::to_string(n) + " mudança(s) do chat recuperada(s) do diário depois de uma queda.");
        }
        {
            const auto ids = KnownUploadsLocked(intact);
            const size_t n = CleanupOrphanUploads(GetServerFilesDirUtf8(), own_files_dir_ && !ids.empty() ? &ids : nullptr);
            if (n > 0) Log("[Server] " + std::to_string(n) + " arquivo(s) abandonado(s) apagado(s) do disco.");
        }
        CreateDefaultGuildIfEmptyLocked(default_accent_color, ensure_named_guild);
        if (single_guild_mode_ && !guilds_.empty()) {
            uint64_t keep_id = UINT64_MAX;
            for (const auto& [gid, sg] : guilds_) {
                if (gid < keep_id) keep_id = gid;
            }
            // O grupo mais antigo é o oficial, aberto a todos. Os outros ficam, mas sempre privados: só quem
            // está na lista do grupo (allowed_accounts) vê e entra. Antes eram apagados a cada subida.
            official_guild_id_ = keep_id;
            for (auto& [gid, sg] : guilds_) sg.open_to_all = (gid == keep_id);
        }
        SaveStateNowLocked();
    } else {
        std::lock_guard<std::mutex> lk(state_mtx_);
        guilds_.clear();
        channel_messages_.clear();
        stored_files_.clear();
        guild_cloud_revs_.clear();
        dirty_cloud_guilds_.clear();
        dirty_cloud_messages_.clear();
        next_guild_id_ = 1;
        next_channel_id_ = 1;
        next_role_id_ = 1;
        next_message_id_ = 1;
    }

    if (!tcp_listener_.Listen(port)) {
        Log("[Server] Falha ao abrir porta TCP " + std::to_string(port));
        return false;
    }
    tcp_port_ = tcp_listener_.BoundPort();

    uint16_t udp_bind_port = (port == 0) ? 0 : tcp_port_;
    if (!udp_socket_.Bind(udp_bind_port, "", 8 * 1024 * 1024)) {
        Log("[Server] Falha ao abrir porta UDP " + std::to_string(udp_bind_port));
        tcp_listener_.Close();
        return false;
    }
    udp_port_ = udp_socket_.BoundPort();

    running_.store(true);
    accept_thread_ = std::thread(&VeloxServer::AcceptLoop, this);
    udp_thread_ = std::thread(&VeloxServer::UdpLoop, this);
    save_thread_ = std::thread(&VeloxServer::SaveLoop, this);

    Log("[Server] GABCORD Server ativo em TCP:" + std::to_string(tcp_port_) + " / UDP:" + std::to_string(udp_port_) +
        (tcp_listener_.IsDualStack() ? " (Dual-Stack IPv4+IPv6)" : " (IPv4)"));
    SendStunRefreshProbe();
    return true;
}

void VeloxServer::SendStunRefreshProbe() {
    if (!running_.load()) return;
    const std::pair<const char*, uint16_t> stun_servers[] = {
        {"stun.l.google.com", 19302},
        {"stun.cloudflare.com", 3478},
        {"stun.sipgate.net", 3478},
        {"stun.nextcloud.com", 443}
    };
    for (const auto& [host, port] : stun_servers) {
        uint8_t req4[20]{};
        std::array<uint8_t, 12> tx4{};
        BuildStunBindingRequest(req4, tx4.data());
        Endpoint ep4;
        if (ResolveEndpoint(host, port, ep4, AF_INET)) {
            std::lock_guard<std::mutex> lk(udp_send_mtx_);
            udp_socket_.SendTo(req4, sizeof(req4), ep4);
        }
        uint8_t req6[20]{};
        std::array<uint8_t, 12> tx6{};
        BuildStunBindingRequest(req6, tx6.data());
        {
            std::lock_guard<std::mutex> nlk(nat_mtx_);
            stun_tx_ids_.push_back(tx4);
            stun_tx_ids_.push_back(tx6);
            while (stun_tx_ids_.size() > 32) stun_tx_ids_.pop_front();
        }
        Endpoint ep6;
        if (ResolveEndpoint(host, port, ep6, AF_INET6)) {
            std::lock_guard<std::mutex> lk(udp_send_mtx_);
            udp_socket_.SendTo(req6, sizeof(req6), ep6);
        }
    }
}

bool VeloxServer::GetStunPublicEndpoint(std::string& out_ip, uint16_t& out_port) const {
    std::lock_guard<std::mutex> lk(nat_mtx_);
    out_ip = stun_public_ipv4_;
    out_port = stun_public_port_;
    return !out_ip.empty() && out_port != 0;
}

bool VeloxServer::GetStunPublicIPv6(std::string& out_ip, uint16_t& out_port) const {
    std::lock_guard<std::mutex> lk(nat_mtx_);
    out_ip = stun_public_ipv6_;
    out_port = stun_public_v6_port_;
    return !out_ip.empty() && out_port != 0;
}

void VeloxServer::SendUdpRouted(const uint8_t* data, size_t len, const Endpoint& dst) {
    if (!data || len == 0 || !dst.valid) return;
    uint32_t rsid = 0;
    if (IsRelayEndpoint(dst, rsid)) {
        std::shared_ptr<SupabaseRelaySession> relay;
        {
            std::lock_guard<std::mutex> nlk(nat_mtx_);
            auto it = relay_sessions_.find(rsid);
            if (it != relay_sessions_.end()) relay = it->second;
        }
        if (relay) relay->SendPacket(data, len);
        return;
    }
    std::lock_guard<std::mutex> lk(udp_send_mtx_);
    udp_socket_.SendTo(data, len, dst);
}

void VeloxServer::SendUdpFanout(const uint8_t* data, size_t len, const Endpoint* eps, size_t count) {
    if (!data || len == 0 || !eps || count == 0) return;
    if (count == 1) {
        SendUdpRouted(data, len, eps[0]);
        return;
    }

    // Caminho rápido para squad dedicado / UDP direto: nenhum endpoint de Relay -> um único lote sendmmsg() + um único lock!
    bool any_relay = false;
    uint32_t rsid_tmp = 0;
    for (size_t i = 0; i < count; ++i) {
        if (IsRelayEndpoint(eps[i], rsid_tmp)) {
            any_relay = true;
            break;
        }
    }
    if (!any_relay) {
        std::lock_guard<std::mutex> lk(udp_send_mtx_);
        udp_socket_.SendToMany(data, len, eps, count);
        return;
    }

    // Caminho misto (peers de UDP direto + Cloud Relay): junta todos os peers diretos num sendmmsg() e roteia os relays um a um
    constexpr size_t kStackDirect = 64;
    Endpoint direct_stack[kStackDirect];
    size_t direct_n = 0;
    std::vector<Endpoint> direct_overflow;
    for (size_t i = 0; i < count; ++i) {
        if (IsRelayEndpoint(eps[i], rsid_tmp)) {
            SendUdpRouted(data, len, eps[i]);
        } else if (direct_n < kStackDirect) {
            direct_stack[direct_n++] = eps[i];
        } else {
            direct_overflow.push_back(eps[i]);
        }
    }
    if (direct_n > 0 || !direct_overflow.empty()) {
        std::lock_guard<std::mutex> lk(udp_send_mtx_);
        if (direct_n > 0) udp_socket_.SendToMany(data, len, direct_stack, direct_n);
        if (!direct_overflow.empty()) udp_socket_.SendToMany(data, len, direct_overflow.data(), direct_overflow.size());
    }
}

bool VeloxServer::StartCloudRelayHostSession(const AuthServerConfig& cfg,
                                             const std::string& access_token,
                                             const std::string& session_nonce_hex) {
    if (!running_.load()) return false;
    uint64_t lo = 0, hi = 0;
    uint32_t sid = 0;
    if (!ParseHexNonce128(session_nonce_hex, lo, hi, sid) || sid == 0) return false;

    {
        std::lock_guard<std::mutex> lk(nat_mtx_);
        auto it = relay_sessions_.find(sid);
        if (it != relay_sessions_.end() && it->second && it->second->IsConnected()) {
            return true;
        }
    }

    const Endpoint virt_ep = MakeRelayEndpoint(sid);
    auto bridge = std::make_shared<RudpPeer>();
    bool bridge_ok = bridge->StartHostBridge(
        sid, virt_ep, tcp_port_,
        [this](const uint8_t* data, size_t len, const Endpoint& dst) {
            SendUdpRouted(data, len, dst);
        },
        [this](uint16_t local_src_port) {
            std::lock_guard<std::mutex> nlk(nat_mtx_);
            bridged_loopback_ports_[local_src_port] = NowSteadyMs();
        },
        [this](uint16_t failed_src_port) {
            std::lock_guard<std::mutex> nlk(nat_mtx_);
            bridged_loopback_ports_.erase(failed_src_port);
        });
    if (!bridge_ok) return false;

    auto relay = std::make_shared<SupabaseRelaySession>();
    bool ok = relay->Start(
        cfg, access_token, session_nonce_hex, sid,
        [this, virt_ep](const uint8_t* data, size_t len) {
            if (!running_.load() || !data || len == 0 || len > kMaxUdpDatagramBytes + 64) return;
            uint8_t pkt[kMaxUdpDatagramBytes + 64];
            std::memcpy(pkt, data, len);
            HandleIncomingUdpDatagram(pkt, len, virt_ep);
        },
        5000);

    if (!ok) {
        relay->Stop();
        bridge->Stop();
        Log("[Server] Falha ao iniciar Relay na Nuvem: " + relay->LastError());
        return false;
    }

    // Publica nos mapas SÓ depois que relay->Start() deu certo (joined_ == true), para a manutenção do UdpLoop nunca recolher a sessão no meio do handshake!
    {
        std::lock_guard<std::mutex> nlk(nat_mtx_);
        rudp_peers_[sid] = bridge;
        relay_sessions_[sid] = relay;
    }

    Log("[Server] Sessão Relay na Nuvem ativa (TLS 443, sid=" + std::to_string(sid) + ").");
    return true;
}

std::vector<GuildInfo> VeloxServer::GetHostedGuildSummaries() const {
    std::lock_guard<std::mutex> lk(state_mtx_);
    std::vector<GuildInfo> out;
    out.reserve(guilds_.size());
    for (const auto& [gid, sg] : guilds_) {
        out.push_back(sg.info);
    }
    // Em ordem de id: o primeiro é o grupo mais antigo (o oficial), o que a subida mostra como convite
    std::sort(out.begin(), out.end(), [](const GuildInfo& x, const GuildInfo& y) { return x.id < y.id; });
    return out;
}

void VeloxServer::InitiateNatPunch(const std::string& session_nonce_hex,
                                   const std::vector<std::pair<std::string, uint16_t>>& peer_endpoints) {
    if (!running_.load()) return;
    uint64_t lo = 0, hi = 0;
    uint32_t sid = 0;
    if (!ParseHexNonce128(session_nonce_hex, lo, hi, sid)) return;

    std::vector<Endpoint> targets;
    targets.reserve(peer_endpoints.size() + 10);
    auto add_ep = [&](const std::string& ip, uint16_t port) {
        if (ip.empty() || port == 0) return;
        Endpoint ep;
        if (!ResolveEndpoint(ip, port, ep, AF_UNSPEC)) return;
        for (const auto& ex : targets) {
            if (ex.Equals(ep)) return;
        }
        targets.push_back(ep);
    };

    for (const auto& [ip, port] : peer_endpoints) {
        add_ep(ip, port);
        // Para alvos IPv4 públicos, também espalha um pequeno leque simétrico de portas de NAT em volta da porta mapeada
        if (ip.find(':') == std::string::npos && !IsPrivateOrCgnatIPv4Addr(ip) && port > 4 && port < 65525) {
            for (int delta : {-2, -1, 1, 2, 3, 4, 5, 6}) {
                add_ep(ip, static_cast<uint16_t>(static_cast<int>(port) + delta));
            }
        }
    }

    const uint32_t now_ms = NowSteadyMs();
    PendingNatPunch p{};
    p.session_id = sid;
    p.nonce_lo = lo;
    p.nonce_hi = hi;
    p.targets = targets;
    p.expires_ms = now_ms + 15000u;
    p.last_burst_ms = now_ms;
    p.punched = false;

    {
        std::lock_guard<std::mutex> lk(nat_mtx_);
        pending_punches_[sid] = std::move(p);
    }

    UdpNatPunchPacket pkt{};
    pkt.type = UdpPacketType::NatPunch;
    pkt.role = 2; // host -> cliente
    pkt.session_id = sid;
    pkt.nonce_lo = lo;
    pkt.nonce_hi = hi;
    uint8_t wire[kUdpNatPunchPacketSize]{};
    SerializeUdpNatPunch(pkt, wire);
    {
        std::lock_guard<std::mutex> lk(udp_send_mtx_);
        for (const auto& ep : targets) {
            udp_socket_.SendTo(wire, sizeof(wire), ep);
        }
    }
}

void VeloxServer::Stop() {
    if (!running_.exchange(false)) return;

    // Bots de música primeiro (matam yt-dlp/ffmpeg e terminam as threads sem segurar nenhum lock)
    StopAllMusicBots();

    // Para primeiro todas as sessões do Cloud Relay e pontes RUDP, para os callbacks e os sockets de loopback fecharem de forma limpa
    std::vector<std::shared_ptr<SupabaseRelaySession>> relays;
    std::vector<std::shared_ptr<RudpPeer>> bridges;
    {
        std::lock_guard<std::mutex> lk(nat_mtx_);
        for (auto& [sid, rel] : relay_sessions_) relays.push_back(rel);
        relay_sessions_.clear();
        for (auto& [sid, peer] : rudp_peers_) bridges.push_back(peer);
        rudp_peers_.clear();
        pending_punches_.clear();
        bridged_loopback_ports_.clear();
        stun_public_ipv4_.clear();
        stun_public_port_ = 0;
        stun_public_ipv6_.clear();
        stun_public_v6_port_ = 0;
    }
    for (auto& r : relays) if (r) r->Stop();
    for (auto& b : bridges) if (b) b->Stop();

    tcp_listener_.Close();
    udp_socket_.Close();

    if (accept_thread_.joinable()) accept_thread_.join();
    if (pulse_thread_.joinable()) pulse_thread_.join();
    if (udp_thread_.joinable()) udp_thread_.join();
    if (save_thread_.joinable()) save_thread_.join();

    std::vector<std::shared_ptr<ClientSession>> to_join;
    std::vector<std::shared_ptr<ConnectionWorker>> workers_to_join;
    {
        std::lock_guard<std::mutex> lk(state_mtx_);
        for (auto& [id, s] : sessions_) {
            s->alive.store(false);
            s->tcp.Close();
            to_join.push_back(s);
        }
        sessions_.clear();
        {
            std::lock_guard<std::mutex> slk(sfu_mtx_);
            sfu_routes_.clear();
        }
        for (auto& s : retired_sessions_) {
            to_join.push_back(s);
        }
        retired_sessions_.clear();
        for (auto& cw : conn_workers_) {
            cw->tcp.Close();
            workers_to_join.push_back(cw);
        }
        conn_workers_.clear();
        pending_transfers_.clear();
        if (!guilds_.empty() || state_dirty_) SaveStateNowLocked();
        if (!accounts_.empty() || accounts_dirty_) {
            const std::string payload = BuildAccountsJsonLocked();
            if (!payload.empty() && !accounts_file_.empty()) WriteAccountsFileToDisk(payload);
            accounts_dirty_ = false;
        }
    }

    for (auto& s : to_join) {
        if (s->reader_thread.joinable()) {
            s->reader_thread.join();
        }
    }
    for (auto& cw : workers_to_join) {
        if (cw->worker_thread.joinable()) {
            cw->worker_thread.join();
        }
    }
    {
        // A primeira gravação garante o principal mesmo se o sistema matar o processo enquanto espera as threads; esta
        // leva o que elas ainda fizeram ao sair (o "visto por último" de quem estava conectado, um pedido no meio)
        std::lock_guard<std::mutex> lk(state_mtx_);
        if (state_dirty_) SaveStateNowLocked();
        if (accounts_dirty_ && !accounts_file_.empty()) {
            const std::string payload = BuildAccountsJsonLocked();
            if (!payload.empty()) WriteAccountsFileToDisk(payload);
            accounts_dirty_ = false;
        }
    }
    Log("[Server] Velox Server encerrado.");
}

ServerStats VeloxServer::GetStats() const {
    ServerStats st{};
    {
        std::lock_guard<std::mutex> lk(state_mtx_);
        st.connected_peers = static_cast<uint32_t>(sessions_.size());
        st.guild_count = static_cast<uint32_t>(guilds_.size());
    }
    st.udp_voice_packets_relayed = stat_voice_pkts_.load();
    st.udp_video_packets_relayed = stat_video_pkts_.load();
    st.udp_bytes_relayed = stat_udp_bytes_.load();
    return st;
}

size_t VeloxServer::MediaBlobsBytes() const {
    std::lock_guard<std::mutex> lk(state_mtx_);
    return media_blobs_bytes_;
}

std::shared_ptr<const std::string> VeloxServer::MakeWireFrame(const nlohmann::json& j) {
    // UTF-8 inválido vira U+FFFD: um texto ruim nunca derruba a thread que está mandando
    // Serializa direto no quadro, depois do cabeçalho: sem a cópia extra (um state_sync ou histórico tem centenas de KB)
    auto wire = std::make_shared<std::string>(sizeof(uint32_t) * 2, '\0');
    nlohmann::detail::serializer<nlohmann::json> out(
        nlohmann::detail::output_adapter<char, std::string>(*wire), ' ', nlohmann::json::error_handler_t::replace);
    out.dump(j, false, false, 0);
    const size_t payload = wire->size() - sizeof(uint32_t) * 2;
    if (payload > kMaxTcpFrameBytes) return nullptr;
    const uint32_t hdr[2] = {kTcpFrameMagic, static_cast<uint32_t>(payload)};
    std::memcpy(wire->data(), hdr, sizeof(hdr));
    return wire;
}

// Resposta do get_peer_media montada direto: a imagem (até 3 MB) era copiada três vezes e escapada caractere a
// caractere com a trava do servidor na mão. hash já vem só com hexadecimal; nullptr = não é base64 puro (vai pelo JSON)
static std::shared_ptr<const std::string> MakePeerMediaWire(const std::string& hash, const std::string& b64) {
    const bool plain = std::all_of(b64.begin(), b64.end(), [](char c) {
        return (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '+' || c == '/' || c == '=';
    });
    if (!plain) return nullptr;
    const std::string head = "{\"type\":\"peer_media\",\"hash\":\"" + hash + "\",\"data_b64\":\"";
    const uint32_t payload = static_cast<uint32_t>(head.size() + b64.size() + 2);
    const uint32_t hdr[2] = {kTcpFrameMagic, payload};
    auto wire = std::make_shared<std::string>();
    wire->reserve(sizeof(hdr) + payload);
    wire->append(reinterpret_cast<const char*>(hdr), sizeof(hdr));
    wire->append(head);
    wire->append(b64);
    wire->append("\"}");
    return wire;
}

bool VeloxServer::SendToClient(const std::shared_ptr<ClientSession>& session, const nlohmann::json& j) {
    if (!session || !session->alive.load()) return false;
    return SendWireToClient(session, MakeWireFrame(j));
}

bool VeloxServer::SendWireToClient(const std::shared_ptr<ClientSession>& session,
                                   const std::shared_ptr<const std::string>& wire, bool is_state_sync) {
    if (!session || !wire || !session->alive.load()) return false;
    {
        std::lock_guard<std::mutex> lk(session->out_mtx);
        if (session->out_stop) return false;
        if (is_state_sync) {
            // O novo traz o estado inteiro: o que ainda estava na fila de um cliente lento não serve mais
            for (auto it = session->out_q.begin(); it != session->out_q.end();) {
                if (!it->state_sync) { ++it; continue; }
                session->out_bytes -= it->wire->size();
                it = session->out_q.erase(it);
            }
        }
        if (session->out_bytes + wire->size() > kMaxSessionOutBytes) {
            // Cliente parado há muito tempo: derruba só ele (o app reconecta sozinho). Só shutdown aqui:
            // a thread de leitura vê o erro e faz a limpeza (HandleDisconnect) sem travar quem chamou
            session->out_stop = true;
            session->alive.store(false);
            session->out_cv.notify_all();
            session->tcp.Shutdown();
            return false;
        }
        session->out_bytes += wire->size();
        session->out_q.push_back({wire, is_state_sync});
    }
    session->out_cv.notify_one();
    return true;
}

// Manda em pedaços de 16 KB (um registro TLS). O SendAll tem prazo total de 5 s por chamada: um quadro de 3 MB ou um
// pedaço de 256 KB de arquivo derrubava quem tem internet lenta, mesmo recebendo sem parar
static bool SendInPieces(TcpSocket& sock, const void* data, size_t len) {
    constexpr size_t kPiece = 16u * 1024u;
    const auto* p = static_cast<const uint8_t*>(data);
    for (size_t off = 0; off < len; off += kPiece) {
        if (!sock.SendAll(p + off, std::min(kPiece, len - off))) return false;
    }
    return true;
}

void VeloxServer::SessionWriterLoop(std::shared_ptr<ClientSession> session) {
    for (;;) {
        std::shared_ptr<const std::string> frame;
        std::string merged; // quadros pequenos seguidos saem juntos: um registro TLS e um send em vez de um por quadro
        {
            std::unique_lock<std::mutex> lk(session->out_mtx);
            session->out_cv.wait(lk, [&] { return session->out_stop || !session->out_q.empty(); });
            if (session->out_q.empty()) return; // parado e sem nada pendente
            frame = std::move(session->out_q.front().wire);
            session->out_q.pop_front();
            session->out_bytes -= frame->size();
            while (!session->out_q.empty() &&
                   (merged.empty() ? frame->size() : merged.size()) + session->out_q.front().wire->size() <= kMergeFramesUpTo) {
                if (merged.empty()) merged = *frame;
                merged += *session->out_q.front().wire;
                session->out_bytes -= session->out_q.front().wire->size();
                session->out_q.pop_front();
            }
            session->out_busy = true;
        }
        bool ok;
        {
            std::lock_guard<std::mutex> slk(session->send_mtx);
            const std::string& out = merged.empty() ? *frame : merged;
            ok = SendInPieces(session->tcp, out.data(), out.size());
        }
        {
            std::lock_guard<std::mutex> lk(session->out_mtx);
            session->out_busy = false;
        }
        if (!ok) {
            std::lock_guard<std::mutex> lk(session->out_mtx);
            session->out_stop = true;
            session->out_q.clear();
            session->out_bytes = 0;
            session->alive.store(false);
            session->tcp.Shutdown();
            return;
        }
    }
}

void VeloxServer::StopSessionWriter(ClientSession& s) {
    {
        std::lock_guard<std::mutex> lk(s.out_mtx);
        s.out_stop = true;
    }
    s.out_cv.notify_all();
    if (s.writer_thread.joinable() && s.writer_thread.get_id() != std::this_thread::get_id()) s.writer_thread.join();
}

std::vector<GuildInfo> VeloxServer::VisibleGuildsForLocked(const ClientSession& session) const {
    std::vector<GuildInfo> out;
    out.reserve(guilds_.size());
    for (const auto& [gid, sg] : guilds_) {
        if (session.info.is_app_owner) {
            out.push_back(sg.info);
            continue;
        }
        if (session.account_id != 0 && IsAccountBannedLocked(sg, session.account_id)) {
            continue;
        }
        if (sg.open_to_all || session.member_guilds.count(gid) > 0 ||
            (session.account_id != 0 && sg.allowed_accounts.count(session.account_id) > 0)) {
            out.push_back(sg.info);
        }
    }
    std::sort(out.begin(), out.end(), [](const GuildInfo& a, const GuildInfo& b) { return a.id < b.id; });
    return out;
}

std::vector<PeerInfo> VeloxServer::SnapshotPeersLocked() const {
    std::vector<PeerInfo> out;
    out.reserve(sessions_.size());
    for (const auto& [id, s] : sessions_) {
        // Quem ainda não fez login não aparece como "JogadorN" na lista de todo mundo
        if (ReceivesBroadcastsLocked(*s)) {
            out.push_back(s->info);
        }
    }
    AppendBotPeersLocked(out); // GABBOT aparece na call como membro
    std::sort(out.begin(), out.end(), [](const PeerInfo& a, const PeerInfo& b) { return a.id < b.id; });
    return out;
}

void VeloxServer::BroadcastStateSyncLocked(uint32_t except_peer_id) {
    // O primeiro sai na hora; os seguintes em menos de 150 ms viram um só. Quando a VM reinicia, todos reconectam
    // juntos: eram N logins x N pessoas x estado inteiro, tudo com a trava do servidor na mão
    const uint32_t now_ms = NowSteadyMs();
    if (state_sync_pending_.load() || now_ms - last_state_sync_ms_ < kStateSyncMinGapMs) {
        state_sync_pending_.store(true);
        // O estado é montado na hora do envio: só quem recebeu o welcome da última mudança já está em dia
        state_sync_pending_except_ = except_peer_id;
        return;
    }
    SendStateSyncNowLocked(except_peer_id);
}

void VeloxServer::FlushPendingStateSync() {
    if (!state_sync_pending_.load()) return;
    std::lock_guard<std::mutex> lk(state_mtx_);
    if (!state_sync_pending_.load() || NowSteadyMs() - last_state_sync_ms_ < kStateSyncMinGapMs) return;
    SendStateSyncNowLocked(state_sync_pending_except_);
}

void VeloxServer::SendStateSyncNowLocked(uint32_t except_peer_id) {
    last_state_sync_ms_ = NowSteadyMs();
    state_sync_pending_.store(false);
    state_sync_pending_except_ = 0;
    // Quem enxerga o mesmo conjunto de servidores recebe exatamente o mesmo quadro: serializa uma vez por grupo
    const nlohmann::json peers = SnapshotPeersLocked();
    std::unordered_map<std::string, std::shared_ptr<const std::string>> by_view;
    for (const auto& [id, s] : sessions_) {
        // Conexão sem login não recebe a lista de grupos (nome, canais, membros, convite) nem a de pessoas
        if (!ReceivesBroadcastsLocked(*s) || (except_peer_id != 0 && id == except_peer_id)) continue;
        std::vector<GuildInfo> vis = VisibleGuildsForLocked(*s);
        std::string key;
        key.reserve(vis.size() * 8);
        for (const auto& g : vis) { key += std::to_string(g.id); key.push_back(','); }
        auto& wire = by_view[key];
        if (!wire) {
            wire = MakeWireFrame(nlohmann::json{{"type", "state_sync"}, {"guilds", std::move(vis)}, {"peers", peers}});
        }
        SendWireToClient(s, wire, true);
    }
}

void VeloxServer::BroadcastPeerUpdateLocked(const PeerInfo& peer) {
    const auto wire = MakeWireFrame(nlohmann::json{{"type", "peer_update"}, {"peer", peer}});
    for (const auto& [id, s] : sessions_) {
        if (ReceivesBroadcastsLocked(*s)) SendWireToClient(s, wire);
    }
}

void VeloxServer::BroadcastToGuildMembersLocked(uint64_t guild_id, const nlohmann::json& j, uint32_t exclude_peer_id) {
    auto git = guilds_.find(guild_id);
    if (git == guilds_.end()) return;
    const auto& sg = git->second;
    std::shared_ptr<const std::string> wire; // serializado só se alguém for receber
    for (const auto& [id, s] : sessions_) {
        // Sem login não recebe nada do grupo (antes um grupo aberto mandava o chat para qualquer conexão TLS)
        if (!ReceivesBroadcastsLocked(*s) || (exclude_peer_id != 0 && id == exclude_peer_id)) continue;
        bool to_this = s->info.is_app_owner;
        if (!to_this) {
            if (s->account_id != 0 && IsAccountBannedLocked(sg, s->account_id)) continue;
            to_this = sg.open_to_all || s->member_guilds.count(guild_id) > 0 ||
                      (s->account_id != 0 && sg.allowed_accounts.count(s->account_id) > 0);
        }
        if (!to_this) continue;
        if (!wire) wire = MakeWireFrame(j);
        SendWireToClient(s, wire);
    }
}

bool VeloxServer::UpsertGuildMemberLocked(StoredGuild& sg, const PeerInfo& info) {
    if (info.account_id == 0 || info.username.empty()) return false;
    const int64_t now_ms = NowEpochMs();
    for (auto& m : sg.info.members) {
        if (m.account_id == info.account_id) {
            bool changed = (m.handle != info.handle || m.username != info.username ||
                            m.accent_color != info.accent_color || m.banner_color != info.banner_color ||
                            m.custom_status != info.custom_status || m.bio != info.bio ||
                            m.avatar_hash != info.avatar_hash || m.banner_hash != info.banner_hash ||
                            m.is_app_owner != info.is_app_owner);
            m.handle = info.handle;
            m.username = info.username;
            m.accent_color = info.accent_color;
            m.banner_color = info.banner_color;
            m.custom_status = info.custom_status;
            m.bio = info.bio;
            m.avatar_hash = info.avatar_hash;
            m.banner_hash = info.banner_hash;
            m.is_app_owner = info.is_app_owner;
            m.last_seen_ms = now_ms;
            if (changed) MarkGuildCloudDirtyLocked(sg.info.id);
            return changed;
        }
    }
    GuildMemberRecord rec{};
    rec.account_id = info.account_id;
    rec.handle = info.handle;
    rec.username = info.username;
    rec.accent_color = info.accent_color;
    rec.banner_color = info.banner_color;
    rec.custom_status = info.custom_status;
    rec.bio = info.bio;
    rec.avatar_hash = info.avatar_hash;
    rec.banner_hash = info.banner_hash;
    rec.is_app_owner = info.is_app_owner;
    rec.last_seen_ms = now_ms;
    sg.info.members.push_back(std::move(rec));
    std::sort(sg.info.members.begin(), sg.info.members.end(),
              [](const GuildMemberRecord& a, const GuildMemberRecord& b) {
                  if (a.is_app_owner != b.is_app_owner) return a.is_app_owner > b.is_app_owner;
                  return a.username < b.username;
              });
    MarkGuildCloudDirtyLocked(sg.info.id);
    return true;
}

bool VeloxServer::SyncMemberProfileAcrossGuildsLocked(const ClientSession& session) {
    if (session.account_id == 0) return false;
    bool changed = false;
    for (uint64_t gid : session.member_guilds) {
        auto git = guilds_.find(gid);
        if (git != guilds_.end() && UpsertGuildMemberLocked(git->second, session.info)) {
            changed = true;
        }
    }
    return changed;
}

void VeloxServer::DeleteStoredFileLocked(const std::string& file_id) {
    if (file_id.empty()) return;
    auto fit = stored_files_.find(file_id);
    if (fit != stored_files_.end()) {
        DeleteFileUtf8(fit->second.disk_path);
        stored_files_.erase(fit);
    }
}

void VeloxServer::DeleteStoredFilesForChannelLocked(uint64_t channel_id) {
    for (auto it = stored_files_.begin(); it != stored_files_.end(); ) {
        if (it->second.channel_id == channel_id) {
            DeleteFileUtf8(it->second.disk_path);
            it = stored_files_.erase(it);
        } else {
            ++it;
        }
    }
}

void VeloxServer::DeleteStoredFilesForGuildLocked(uint64_t guild_id) {
    for (auto it = stored_files_.begin(); it != stored_files_.end(); ) {
        if (it->second.guild_id == guild_id) {
            DeleteFileUtf8(it->second.disk_path);
            it = stored_files_.erase(it);
        } else {
            ++it;
        }
    }
}

void VeloxServer::EvictOverflowMessagesLocked(uint64_t channel_id) {
    auto cit = channel_messages_.find(channel_id);
    if (cit == channel_messages_.end()) return;
    auto& dq = cit->second;
    while (dq.size() > kMaxMessagesPerChannel) {
        const auto& oldest = dq.front();
        for (const auto& att : oldest.attachments) {
            DeleteStoredFileLocked(att.file_id);
        }
        dq.pop_front();
    }
}

size_t VeloxServer::CountPendingTransfersLocked(uint32_t peer_id, bool uploads) {
    // Tira os vencidos (5 min sem começar) e conta os desta sessão na direção pedida
    const int64_t now_ms = NowEpochMs();
    size_t n = 0;
    for (auto it = pending_transfers_.begin(); it != pending_transfers_.end();) {
        if (now_ms > it->second.expires_ms) {
            it = pending_transfers_.erase(it);
            continue;
        }
        if (it->second.peer_id == peer_id && it->second.is_upload == uploads) ++n;
        ++it;
    }
    return n;
}

void VeloxServer::ReapRetiredWorkersLocked() {
    for (auto it = conn_workers_.begin(); it != conn_workers_.end(); ) {
        if ((*it)->done.load()) {
            if ((*it)->worker_thread.joinable()) (*it)->worker_thread.join();
            it = conn_workers_.erase(it);
        } else {
            ++it;
        }
    }
    for (auto it = retired_sessions_.begin(); it != retired_sessions_.end(); ) {
        if (!(*it)->alive.load()) {
            if ((*it)->reader_thread.joinable()) (*it)->reader_thread.join();
            it = retired_sessions_.erase(it);
        } else {
            ++it;
        }
    }
}

void VeloxServer::SaveLoop() {
    // Thread própria: um fsync demorado no disco da VM segurava a AcceptLoop, e com ela quem estava conectando e os
    // avisos de estado para todos. Pedidos "já" saem em até ~100 ms; o resto com 1,5 s de atraso
    while (running_.load()) {
        std::this_thread::sleep_for(std::chrono::milliseconds(100));
        FlushChatJournal();
        FlushDeferredStateIfNeeded(false);
        FlushAccountsIfNeeded();
    }
}

void VeloxServer::AcceptLoop() {
    uint32_t last_reap_ms = NowSteadyMs();
    uint32_t last_sb_log_ms = last_reap_ms;
    // Pulso no Supabase logo ao subir e depois a cada 12 h (mantém o projeto grátis acordado mesmo sem ninguém entrar)
    uint32_t last_keepalive_ms = NowSteadyMs() - 12u * 3600u * 1000u + 60u * 1000u;
    while (running_.load()) {
        TcpSocket client_sock;
        Endpoint ep;
        const bool accepted = tcp_listener_.Accept(client_sock, &ep, 100);
        // Manutenção roda a cada volta, com ou sem conexão nova (antes só quando o Accept dava tempo esgotado:
        // com conexões chegando sem parar, o estado nunca era gravado e as threads encerradas não eram recolhidas)
        {
            const uint32_t now_ms = NowSteadyMs();
            // Pulso que falhou (rede da VM ainda subindo, Supabase fora) tenta de novo em 30 min, não em 12 h
            const uint32_t pulse_every_ms = pulse_failed_.load() ? 30u * 60u * 1000u : 12u * 3600u * 1000u;
            if (const uint32_t used = sb_last_profile_ms_.load(); used != 0 && now_ms - used < now_ms - last_keepalive_ms) {
                last_keepalive_ms = used; // alguém entrou e o banco já foi usado: o pulso seria uma chamada à toa
            }
            if (now_ms - last_keepalive_ms >= pulse_every_ms) {
                last_keepalive_ms = now_ms;
                AuthServerConfig cfg_copy;
                {
                    std::lock_guard<std::mutex> lk(state_mtx_);
                    cfg_copy = auth_config_;
                }
                if (cfg_copy.HasSupabaseConfigured() && !allow_guests_for_testing_) {
                    // Uma thread só por vez e o Stop espera por ela (antes ficava solta e podia logar depois do fim)
                    if (pulse_thread_.joinable()) pulse_thread_.join();
                    pulse_thread_ = std::thread([this, cfg_copy]() {
                        int st = 0;
                        const bool ok = SupabaseKeepalivePing(cfg_copy, &st);
                        pulse_failed_.store(!ok);
                        Log(std::string("[Supabase] Pulso de atividade: ") + (ok ? "ok" : "falhou") + " (HTTP " + std::to_string(st) + ")");
                    });
                }
            }
            if (now_ms - last_sb_log_ms >= 24u * 3600u * 1000u) {
                last_sb_log_ms = now_ms;
                const uint32_t calls = sb_calls_.exchange(0), saved = sb_saved_.exchange(0);
                Log("[Supabase] Últimas 24 h: " + std::to_string(calls) + " login(s) consultado(s), " +
                    std::to_string(saved) + " respondido(s) sem consultar.");
            }
            if (now_ms - last_reap_ms >= 1500u) {
                last_reap_ms = now_ms;
                std::lock_guard<std::mutex> lk(state_mtx_);
                ReapRetiredWorkersLocked();
                if (soundboard_index_dirty_) SaveSoundboardIndexLocked();
            }
            FlushPendingStateSync();
        }
        if (!accepted) continue;
        if (!running_.load()) break;

        auto cw = std::make_shared<ConnectionWorker>();
        cw->tcp = std::move(client_sock);
        const std::string peer_ip = ep.IpString();
        cw->peer_ip = peer_ip;
        bool raw_loopback = (peer_ip == "127.0.0.1" || peer_ip == "::1" || peer_ip == "::ffff:127.0.0.1");
        if (raw_loopback) {
            std::lock_guard<std::mutex> nlk(nat_mtx_);
            auto bit = bridged_loopback_ports_.find(ep.Port());
            if (bit != bridged_loopback_ports_.end()) {
                bridged_loopback_ports_.erase(bit);
                raw_loopback = false; // Peer remoto em ponte via RUDP NUNCA pode reivindicar ser o dono do host local!
            }
        }
        cw->is_loopback = raw_loopback;
        {
            std::lock_guard<std::mutex> lk(state_mtx_);
            ReapRetiredWorkersLocked();
            // Teto de conexões: no total e por IP (127.0.0.1 tem teto próprio: relay e ponte chegam todos por ele)
            const bool local_ip = (peer_ip == "127.0.0.1" || peer_ip == "::1" || peer_ip == "::ffff:127.0.0.1");
            size_t total = 0, same_ip = 0, pending = 0, pending_ip = 0;
            for (const auto& w : conn_workers_) {
                if (w->done.load()) continue;
                const bool w_local = (w->peer_ip == "127.0.0.1" || w->peer_ip == "::1" || w->peer_ip == "::ffff:127.0.0.1");
                const bool w_pending = !w->authed->load();
                if (w_local == local_ip) {
                    ++total;
                    if (w_pending) ++pending;
                }
                if (w->peer_ip == peer_ip) {
                    ++same_ip;
                    if (w_pending) ++pending_ip;
                }
            }
            bool flood = false;
            if (!local_ip) {
                if (accept_rate_.size() > 4096) accept_rate_.clear();
                flood = !accept_rate_.try_emplace(peer_ip, kMaxNewConnectionsPerIp, 10000u).first->second.Allow(NowSteadyMs());
            }
            bool over = local_ip ? (total >= kMaxLoopbackConnections)
                                 : (flood || total >= kMaxConnections || same_ip >= kMaxConnectionsPerIp ||
                                    pending >= kMaxPendingConnections || pending_ip >= kMaxPendingPerIp);
            // Vagas do IP tomadas: a sessão que não manda nada há mais tempo (o PC que voltou da suspensão ou trocou de
            // rede e deixou a conexão velha para trás) cede a vaga, em vez de quem está chegando ser recusado. Rajada de
            // conexões e teto geral continuam valendo. Quem chega ainda não fez login: se o que falta é vaga "sem login"
            // (8 por IP, 48 no total), só uma sessão parada também sem login pode ceder; a de quem já entrou não libera
            // essa vaga. Se o que falta é só a vaga do IP (24), qualquer sessão parada daquele IP serve
            if (over && !local_ip && !flood && total < kMaxConnections) {
                const bool need_pending_slot = pending_ip >= kMaxPendingPerIp || pending >= kMaxPendingConnections;
                const uint32_t now_ms = NowSteadyMs();
                std::shared_ptr<ClientSession> stale;
                uint32_t stale_quiet = 0;
                for (const auto& w : conn_workers_) {
                    if (w->done.load() || w->peer_ip != peer_ip) continue;
                    if (need_pending_slot && w->authed->load()) continue;
                    auto s = w->session.lock();
                    if (!s || !s->alive.load()) continue;
                    const uint32_t quiet = now_ms - s->last_rx_ms.load();
                    if (quiet >= silence_evict_ms_ && quiet > stale_quiet) {
                        stale = std::move(s);
                        stale_quiet = quiet;
                    }
                }
                if (stale) {
                    stale->alive.store(false);
                    stale->tcp.Shutdown(); // a thread dela faz a limpeza (HandleDisconnect)
                    over = false;
                    if (ShouldNotifyLegacyClient("log:conn-stale:" + peer_ip, 60u * 1000u)) {
                        Log("[Server] " + peer_ip + " no limite de conexões: a mais parada (" + std::to_string(stale_quiet / 1000u) +
                            " s sem resposta) foi encerrada para a nova entrar.");
                    }
                }
            }
            if (over) {
                if (ShouldNotifyLegacyClient("log:conn-limit:" + peer_ip, 60u * 1000u)) {
                    Log("[Server] Conexão recusada de " + peer_ip + ": " +
                        (flood ? std::string("conexões novas demais em 10 s")
                               : "limite de conexões (" + std::to_string(total) + " no total, " + std::to_string(same_ip) +
                                     " deste IP, " + std::to_string(pending_ip) + " sem login deste IP)") + ".");
                }
                cw->tcp.Close();
                continue;
            }
            conn_workers_.push_back(cw);
        }

        cw->worker_thread = std::thread(&VeloxServer::ConnectionDispatchLoop, this, cw);
    }
}

void VeloxServer::ConnectionDispatchLoop(std::shared_ptr<ConnectionWorker> cw) {
    // Todo cliente atual abre a conexão com TLS (primeiro byte 0x16 = handshake).
    // Versões antigas em texto puro recebem um aviso para atualizar e são desconectadas.
    {
        uint8_t first = 0;
        int pr = 0;
        const uint32_t first_deadline_ms = NowSteadyMs() + 15000u;
        while (running_.load()) {
            pr = cw->tcp.PeekRawByte(first, 150);
            if (pr != 0) break;
            if (static_cast<int32_t>(NowSteadyMs() - first_deadline_ms) >= 0) { pr = -1; break; }
        }
        if (pr != 1 || !running_.load()) {
            cw->tcp.Close();
            cw->done.store(true);
            return;
        }
        if (first != 0x16) {
            if (first == 'V') {
                const std::string old_msg =
                    "Seu GABCORD está desatualizado e não conecta mais. Baixe a versão nova em "
                    "github.com/Gabrieldcz/GABCORD/releases (as próximas atualizações serão automáticas).";
                cw->tcp.SendJsonFrame({
                    {"type", "auth_result"},
                    {"ok", false},
                    {"needs_verification", false},
                    {"message", old_msg}
                });
                // O app antigo só mostra "error" como aviso na tela (ele ignora o auth_result enquanto reconecta).
                // A cada 20 s, para a pessoa ver o motivo em vez de só "conexão oscilou"
                if (ShouldNotifyLegacyClient(cw->peer_ip, 20u * 1000u)) {
                    cw->tcp.SendJsonFrame({{"type", "error"}, {"message", old_msg}});
                }
                if (ShouldNotifyLegacyClient("log:" + cw->peer_ip)) {
                    Log("[Server] App sem criptografia (1.1 ou anterior) recusado de " + cw->peer_ip + ": precisa baixar a versão nova");
                }
                std::this_thread::sleep_for(std::chrono::milliseconds(300));
            }
            cw->tcp.Close();
            cw->done.store(true);
            return;
        }
        std::string tls_err;
        if (!cw->tcp.StartTlsServer(tls_identity_, 8000, &tls_err)) {
            cw->tcp.Close();
            cw->done.store(true);
            return;
        }
    }

    uint32_t magic = 0;
    const uint32_t magic_deadline_ms = NowSteadyMs() + kLoginDeadlineMs;
    while (running_.load()) {
        int r = cw->tcp.PeekMagic(magic, 150);
        if (r == 0 && static_cast<int32_t>(NowSteadyMs() - magic_deadline_ms) >= 0) r = -1; // abriu e ficou calado
        if (r == 0) continue;
        if (r < 0) {
            cw->tcp.Close();
            cw->done.store(true);
            return;
        }
        break;
    }
    if (!running_.load()) {
        cw->tcp.Close();
        cw->done.store(true);
        return;
    }

    if (magic == kTcpFileMagic) {
        try {
            HandleFileStreamConnection(cw->tcp, cw->authed.get());
        } catch (const std::exception& e) {
            Log(std::string("[Server] Exceção na transferência de arquivo: ") + e.what());
        } catch (...) {
            Log("[Server] Exceção desconhecida na transferência de arquivo.");
        }
        cw->tcp.Close();
        cw->done.store(true);
        return;
    }

    // Sessão padrão do canal de controle 'VLX1'
    auto session = std::make_shared<ClientSession>();
    session->tcp = std::move(cw->tcp);
    session->is_loopback = cw->is_loopback;
    session->conn_authed = cw->authed;
    session->connected_ms = NowSteadyMs();
    session->udp_token = GenerateRandomToken();
    session->udp_key_hex = SecureRandomHex(32);
    session->udp_cipher = UdpCipher::FromHex(session->udp_key_hex);
    if (!session->udp_cipher) {
        session->tcp.Close();
        cw->done.store(true);
        return;
    }
    {
        std::lock_guard<std::mutex> lk(state_mtx_);
        session->peer_id = next_peer_id_++;
        session->info.id = session->peer_id;
        session->info.username = "Jogador" + std::to_string(session->peer_id);
        session->info.online = true;
        session->last_rx_ms.store(NowSteadyMs());
        sessions_[session->peer_id] = session;
        cw->session = session;
        SyncSfuRoutesLocked();
    }
    session->writer_thread = std::thread(&VeloxServer::SessionWriterLoop, this, session);
    ClientLoop(session);
    StopSessionWriter(*session); // manda o que faltou (ex.: aviso de expulsão) e encerra a thread de envio
    cw->done.store(true);
}

void VeloxServer::PaceDownload(size_t bytes) {
    bool in_call = false;
    {
        const uint32_t now_ms = NowSteadyMs();
        std::lock_guard<std::mutex> slk(sfu_mtx_);
        for (const auto& r : sfu_routes_) {
            if (r.voice_channel_id != 0 && CanReceiveMedia(r, now_ms)) { in_call = true; break; }
        }
    }
    if (!in_call) return;
    constexpr double kBytesPerSec = 4.0 * 1024.0 * 1024.0;
    std::chrono::steady_clock::time_point until;
    {
        std::lock_guard<std::mutex> lk(pace_mtx_);
        const auto now = std::chrono::steady_clock::now();
        if (pace_next_ < now) pace_next_ = now;
        pace_next_ += std::chrono::microseconds(static_cast<int64_t>(static_cast<double>(bytes) * 1e6 / kBytesPerSec));
        until = pace_next_;
    }
    std::this_thread::sleep_until(until);
}

void VeloxServer::HandleFileStreamConnection(TcpSocket& sock, std::atomic<bool>* authed) {
    uint8_t hdr[72]{};
    {
        // 10 s para o cabeçalho INTEIRO: antes o prazo era por leitura, e 1 byte a cada 9 s segurava a conexão 11 min
        const uint32_t hdr_deadline_ms = NowSteadyMs() + 10000u;
        size_t got = 0;
        while (got < sizeof(hdr)) {
            const int32_t left = static_cast<int32_t>(hdr_deadline_ms - NowSteadyMs());
            if (left <= 0) return;
            const int n = sock.RecvSome(hdr + got, sizeof(hdr) - got, std::min<int32_t>(left, 1000));
            if (n < 0) return;
            got += static_cast<size_t>(n);
        }
    }
    uint32_t magic = 0;
    std::memcpy(&magic, hdr, 4);
    if (magic != kTcpFileMagic) return;
    const uint8_t dir = hdr[4];
    std::string token(reinterpret_cast<const char*>(hdr + 8), 64);

    PendingFileTransfer xfer{};
    bool found = false;
    {
        std::lock_guard<std::mutex> lk(state_mtx_);
        auto it = pending_transfers_.find(token);
        if (it != pending_transfers_.end()) {
            if (NowEpochMs() <= it->second.expires_ms &&
                ((dir == 1 && it->second.is_upload) || (dir == 2 && !it->second.is_upload))) {
                xfer = std::move(it->second);
                found = true;
            }
            pending_transfers_.erase(it);
        }
    }
    if (!found) {
        uint8_t fail = 0;
        sock.SendAll(&fail, 1);
        return;
    }
    if (authed) authed->store(true); // token de quem já fez login: não conta mais como conexão sem login

    std::vector<uint8_t> buf(kFileStreamChunkBytes);

    if (dir == 1) {
        // Upload por streaming: cliente -> disco do servidor (RAM O(1), tamanho de arquivo ilimitado de 64 bits)
        std::filesystem::path dir_p = PathFromUtf8(GetServerFilesDirUtf8());
        std::filesystem::path part_p = dir_p / (PathFromUtf8(xfer.file_id + ".part"));
        std::filesystem::path final_p = dir_p / (PathFromUtf8(xfer.file_id + ".bin"));

#ifdef _WIN32
        HANDLE hf = CreateFileW(part_p.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS,
                                FILE_ATTRIBUTE_NORMAL | FILE_FLAG_SEQUENTIAL_SCAN, nullptr);
        if (hf == INVALID_HANDLE_VALUE) {
            uint8_t fail = 0;
            sock.SendAll(&fail, 1);
            return;
        }
#else
        // O_CLOEXEC: sem ele o yt-dlp do bot herdava o arquivo aberto e o disco não era liberado ao apagar
        int fd = ::open(part_p.c_str(), O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0644);
        if (fd < 0) {
            uint8_t fail = 0;
            sock.SendAll(&fail, 1);
            return;
        }
#endif

        StreamingSha256 hasher;
        if (!hasher.Init()) {
#ifdef _WIN32
            CloseHandle(hf);
            DeleteFileW(part_p.c_str());
#else
            ::close(fd);
            ::unlink(part_p.c_str());
#endif
            uint8_t fail = 0;
            sock.SendAll(&fail, 1);
            return;
        }

        // Conta este envio como "chegando" (entra na conta de espaço livre dos próximos pedidos)
        struct InProgressGuard {
            VeloxServer* srv;
            uint64_t bytes;
            InProgressGuard(VeloxServer* s, uint64_t b) : srv(s), bytes(b) {
                std::lock_guard<std::mutex> lk(srv->state_mtx_);
                srv->uploads_in_progress_bytes_ += bytes;
            }
            ~InProgressGuard() {
                std::lock_guard<std::mutex> lk(srv->state_mtx_);
                srv->uploads_in_progress_bytes_ -= std::min(bytes, srv->uploads_in_progress_bytes_);
            }
        } in_progress(this, xfer.size_bytes);

        uint64_t remaining = xfer.size_bytes;
        bool ok = true;
        while (remaining > 0 && running_.load()) {
            size_t want = static_cast<size_t>(std::min<uint64_t>(remaining, buf.size()));
            int got = sock.RecvSome(buf.data(), want, 15000);
            if (got <= 0) {
                ok = false;
                break;
            }
#ifdef _WIN32
            DWORD written = 0;
            if (!WriteFile(hf, buf.data(), static_cast<DWORD>(got), &written, nullptr) ||
                written != static_cast<DWORD>(got)) {
                ok = false;
                break;
            }
#else
            size_t off = 0;
            while (off < static_cast<size_t>(got)) {
                ssize_t w = ::write(fd, buf.data() + off, static_cast<size_t>(got) - off);
                if (w <= 0) {
                    ok = false;
                    break;
                }
                off += static_cast<size_t>(w);
            }
            if (!ok) break;
#endif
            if (!hasher.Update(buf.data(), static_cast<size_t>(got))) {
                ok = false;
                break;
            }
            remaining -= static_cast<uint64_t>(got);
        }
#ifdef _WIN32
        CloseHandle(hf);
#else
        ::close(fd);
#endif

        std::string sha_hex;
        if (!ok || remaining != 0 || !hasher.FinalHex(sha_hex) || sha_hex.size() != 64) {
#ifdef _WIN32
            DeleteFileW(part_p.c_str());
#else
            ::unlink(part_p.c_str());
#endif
            uint8_t fail = 0;
            sock.SendAll(&fail, 1);
            return;
        }

        // O mesmo arquivo de novo (meme repostado, vídeo mandado em dois canais): aponta para a cópia que já está no
        // disco em vez de guardar outra. Cada mensagem tem o próprio nome, então apagar uma não afeta a outra
        bool linked = false;
        if (xfer.size_bytes > 0) {
            std::string twin;
            {
                std::lock_guard<std::mutex> lk(state_mtx_);
                for (const auto& [fid, rec] : stored_files_) {
                    if (rec.size_bytes == xfer.size_bytes && rec.sha256 == sha_hex) { twin = rec.disk_path; break; }
                }
            }
            std::error_code ec;
            // Confere o conteúdo: a cópia guardada pode ter estragado (queda de energia, disco com defeito), e aí mandar
            // o arquivo de novo é justamente o conserto
            if (!twin.empty() && SameFileContent(PathFromUtf8(twin), part_p)) {
                std::filesystem::create_hard_link(PathFromUtf8(twin), final_p, ec);
                linked = !ec;
                if (linked) {
                    std::filesystem::remove(part_p, ec);
                    // A data é do primeiro envio; a limpeza da subida usa ela para saber o que é recente
                    std::filesystem::last_write_time(final_p, std::filesystem::file_time_type::clock::now(), ec);
                }
            }
        }

#ifdef _WIN32
        if (!linked && !MoveFileExW(part_p.c_str(), final_p.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) {
            DeleteFileW(part_p.c_str());
            uint8_t fail = 0;
            sock.SendAll(&fail, 1);
            return;
        }
        std::string disk_utf8 = GetServerFilesDirUtf8() + "\\" + xfer.file_id + ".bin";
#else
        if (!linked && std::rename(part_p.c_str(), final_p.c_str()) != 0) {
            ::unlink(part_p.c_str());
            uint8_t fail = 0;
            sock.SendAll(&fail, 1);
            return;
        }
        std::string disk_utf8 = GetServerFilesDirUtf8() + "/" + xfer.file_id + ".bin";
#endif
        bool kept = false;
        {
            std::lock_guard<std::mutex> lk(state_mtx_);
            // O grupo ou o canal sumiram (ou a pessoa foi banida) durante o envio: o arquivo não fica órfão no disco
            bool channel_ok = false;
            auto cgit = guilds_.find(xfer.guild_id);
            // Expulso do grupo ou sem permissão de mandar mensagem durante o envio também não posta: o token foi
            // dado antes e o arquivo era postado e mandado para o grupo mesmo assim
            if (cgit != guilds_.end() && AccountInGuildLocked(cgit->second, xfer.account_id) &&
                (xfer.account_id == 0 ||
                 GuildMemberHasPermission(cgit->second.info, xfer.account_id, IsAccountAppOwnerLocked(xfer.account_id),
                                          Perm_SendMessages))) {
                for (const auto& ch : cgit->second.info.channels) {
                    if (ch.id == xfer.channel_id && ch.type == ChannelType::Text) { channel_ok = true; break; }
                }
            }
            if (!channel_ok) DeleteFileUtf8(disk_utf8);
            kept = channel_ok;

            auto git = channel_ok ? cgit : guilds_.end();
            if (git != guilds_.end()) {
                StoredFileRecord rec{};
                rec.file_id = xfer.file_id;
                rec.guild_id = xfer.guild_id;
                rec.channel_id = xfer.channel_id;
                rec.filename = xfer.filename;
                rec.size_bytes = xfer.size_bytes;
                rec.mime_type = xfer.mime_type;
                rec.sha256 = sha_hex;
                rec.is_image = xfer.is_image;
                rec.is_gif = xfer.is_gif;
                rec.thumb_hash = xfer.thumb_hash;
                rec.disk_path = disk_utf8;
                stored_files_[rec.file_id] = rec;

                std::string author_name = "Jogador";
                uint32_t author_color = 0x5865F2u;
                // Quem pediu o envio pode ter reconectado (celular trocando de rede) ou fechado o app no meio:
                // a sessão do pedido, senão outra sessão da mesma conta, senão o cadastro de membro do grupo
                std::shared_ptr<ClientSession> author_sess;
                auto sit = sessions_.find(xfer.peer_id);
                if (sit != sessions_.end() && sit->second->account_id == xfer.account_id) author_sess = sit->second;
                if (!author_sess && xfer.account_id != 0) {
                    const auto others = AccountSessionsLocked(xfer.account_id);
                    if (!others.empty()) author_sess = others.front();
                }
                if (author_sess) {
                    author_name = author_sess->info.username;
                    author_color = ResolveMemberDisplayColor(git->second.info, author_sess->info);
                } else if (xfer.account_id != 0) {
                    for (const auto& m : git->second.info.members) {
                        if (m.account_id != xfer.account_id) continue;
                        if (!m.username.empty()) author_name = m.username;
                        author_color = ResolveMemberDisplayColor(git->second.info, m.account_id, m.is_app_owner, m.accent_color);
                        break;
                    }
                }

                ChatAttachment att{};
                att.file_id = rec.file_id;
                att.filename = rec.filename;
                att.size_bytes = rec.size_bytes;
                att.mime_type = rec.mime_type;
                att.sha256 = rec.sha256;
                att.is_image = rec.is_image;
                att.is_gif = rec.is_gif;
                att.thumb_hash = rec.thumb_hash;

                ChatMessage cm{};
                cm.id = next_message_id_++;
                cm.channel_id = xfer.channel_id;
                cm.author_id = xfer.peer_id;
                cm.author_account_id = xfer.account_id;
                cm.author_name = author_name;
                cm.author_color = author_color;
                cm.content = xfer.caption;
                cm.timestamp_ms = NowEpochMs();
                cm.is_system = false;
                cm.attachments.push_back(std::move(att));

                auto& dq = channel_messages_[xfer.channel_id];
                dq.push_back(cm);
                EvictOverflowMessagesLocked(xfer.channel_id);
                QueueCloudMessageDirtyLocked(xfer.guild_id, xfer.channel_id, cm, false);
                SaveStateLocked();

                BroadcastToGuildMembersLocked(xfer.guild_id, nlohmann::json{
                    {"type", "chat_message"},
                    {"guild_id", xfer.guild_id},
                    {"message", cm}
                });
            }
        }
        if (!kept) {
            uint8_t fail = 0;
            sock.SendAll(&fail, 1);
            return;
        }

        uint8_t ack[65]{};
        ack[0] = 1;
        std::memcpy(ack + 1, sha_hex.data(), 64);
        sock.SendAll(ack, sizeof(ack));
        return;
    }

    if (dir == 2) {
        // Download por streaming: disco do servidor -> cliente (RAM O(1), tamanho de arquivo ilimitado de 64 bits)
        std::string disk_path;
        {
            std::lock_guard<std::mutex> lk(state_mtx_);
            auto fit = stored_files_.find(xfer.file_id);
            // Quem foi expulso ou banido depois de pedir o download não baixa mais (o token vale 5 min)
            auto dgit = fit != stored_files_.end() ? guilds_.find(fit->second.guild_id) : guilds_.end();
            if (dgit != guilds_.end() && AccountInGuildLocked(dgit->second, xfer.account_id)) {
                disk_path = fit->second.disk_path;
            }
        }
        if (disk_path.empty()) {
            uint8_t fail = 0;
            sock.SendAll(&fail, 1);
            return;
        }

#ifdef _WIN32
        HANDLE hf = CreateFileW(PathFromUtf8(disk_path).c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr,
                                OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL | FILE_FLAG_SEQUENTIAL_SCAN, nullptr);
        if (hf == INVALID_HANDLE_VALUE) {
            uint8_t fail = 0;
            sock.SendAll(&fail, 1);
            return;
        }
        LARGE_INTEGER li{};
        if (!GetFileSizeEx(hf, &li) || li.QuadPart < 0) {
            CloseHandle(hf);
            uint8_t fail = 0;
            sock.SendAll(&fail, 1);
            return;
        }
        uint64_t total_sz = static_cast<uint64_t>(li.QuadPart);
#else
        int fd = ::open(PathFromUtf8(disk_path).c_str(), O_RDONLY | O_CLOEXEC);
        if (fd < 0) {
            uint8_t fail = 0;
            sock.SendAll(&fail, 1);
            return;
        }
        struct stat st{};
        if (::fstat(fd, &st) != 0 || st.st_size < 0) {
            ::close(fd);
            uint8_t fail = 0;
            sock.SendAll(&fail, 1);
            return;
        }
        uint64_t total_sz = static_cast<uint64_t>(st.st_size);
#endif
        uint8_t resp_hdr[9]{};
        resp_hdr[0] = 1;
        std::memcpy(resp_hdr + 1, &total_sz, sizeof(total_sz));
        if (!sock.SendAll(resp_hdr, sizeof(resp_hdr))) {
#ifdef _WIN32
            CloseHandle(hf);
#else
            ::close(fd);
#endif
            return;
        }

        uint64_t remaining = total_sz;
        buf.resize(64u * 1024u); // pedaços pequenos: com o limite da call, o envio sai espaçado em vez de em rajadas
        while (remaining > 0 && running_.load()) {
            PaceDownload(static_cast<size_t>(std::min<uint64_t>(remaining, buf.size())));
#ifdef _WIN32
            DWORD want = static_cast<DWORD>(std::min<uint64_t>(remaining, buf.size()));
            DWORD got = 0;
            if (!ReadFile(hf, buf.data(), want, &got, nullptr) || got == 0) break;
            if (!SendInPieces(sock, buf.data(), static_cast<size_t>(got))) break;
            remaining -= static_cast<uint64_t>(got);
#else
            size_t want = static_cast<size_t>(std::min<uint64_t>(remaining, buf.size()));
            ssize_t got = ::read(fd, buf.data(), want);
            if (got <= 0) break;
            if (!SendInPieces(sock, buf.data(), static_cast<size_t>(got))) break;
            remaining -= static_cast<uint64_t>(got);
#endif
        }
#ifdef _WIN32
        CloseHandle(hf);
#else
        ::close(fd);
#endif
    }
}

void VeloxServer::ClientLoop(std::shared_ptr<ClientSession> session) {
    const uint32_t login_deadline_ms = NowSteadyMs() + kLoginDeadlineMs;
    session->rate_last_ms = NowSteadyMs();
    session->last_rx_ms.store(session->rate_last_ms);
    while (running_.load() && session->alive.load()) {
        nlohmann::json msg;
        // Não aumentar: com a máquina sem CPU, quem dorme muito entra no fim da fila quando a mensagem chega. Medido com
        // o núcleo tomado por 2 a 6 s: 1 resposta atrasada (> 3 s) em 130 rodadas com 150 ms, 7 em 70 com 500 ms e 23 em
        // 126 com 2 s. Os ~7 despertares por segundo por pessoa custam bem menos que isso
        // Antes do login: quadro pequeno e com prazo para chegar inteiro (robô que manda o cabeçalho e para no meio cai)
        const bool pre_login = !session->authenticated && !allow_guests_for_testing_;
        // Cada pedaço que chega já conta como sinal de vida (last_rx_ms): um quadro grande num upload lento não deixa
        // a sessão parecer parada no meio dele
        int r = session->tcp.RecvJsonFrame(msg, 150, pre_login ? kMaxPreLoginFrameBytes : kMaxTcpFrameBytes,
                                           pre_login ? kPreLoginFrameDeadlineMs : 0, &session->last_rx_ms);
        if (pre_login && static_cast<int32_t>(NowSteadyMs() - session->connected_ms - kUnauthenticatedMaxMs) >= 0) break;
        if (r == 0) {
            // Conectou e não mandou hello/login em 20 s: cai (não segura vaga de conexão)
            if (!session->greeted && static_cast<int32_t>(NowSteadyMs() - login_deadline_ms) >= 0) break;
            // O PC e o celular mandam keepalive a cada 8 s. Nada em 45 s: o outro lado sumiu sem fechar (PC suspenso,
            // troca de Wi-Fi, celular sem sinal). O TCP do servidor só percebia isso depois de até 15 min, e enquanto
            // isso a conexão morta ocupava uma das 8 vagas do IP ("limite de conexões")
            if (NowSteadyMs() - session->last_rx_ms.load() >= silence_drop_ms_) {
                if (ShouldNotifyLegacyClient("log:silent", 60u * 1000u)) {
                    Log("[Server] Conexão de " + session->info.username + " sem resposta há " +
                        std::to_string(silence_drop_ms_ / 1000u) + " s: encerrada.");
                }
                break;
            }
            continue;
        }
        if (r < 0) break;
        session->last_rx_ms.store(NowSteadyMs());
        if (!msg.is_object()) continue;
        try {
            HandleControlMessage(session, msg);
        } catch (const std::exception& e) {
            Log(std::string("[Server] Exceção ao processar mensagem de cliente: ") + e.what());
        } catch (...) {
            Log("[Server] Exceção desconhecida ao processar mensagem de cliente.");
        }
        if (session->update_blocked.load()) {
            // Espera o aviso de atualização sair pela rede (até 3 s) e encerra a conexão
            for (int i = 0; i < 60; ++i) {
                {
                    std::lock_guard<std::mutex> lk(session->out_mtx);
                    if (session->out_q.empty() && !session->out_busy) break;
                }
                std::this_thread::sleep_for(std::chrono::milliseconds(50));
            }
            break;
        }
    }
    HandleDisconnect(session);
}

void VeloxServer::HandleDisconnect(const std::shared_ptr<ClientSession>& session) {
    // A sessão pode já estar com alive=false (expulsa por login duplicado, fila cheia, falha no envio):
    // a limpeza usa uma marca própria para rodar sempre, uma vez só
    if (session->cleaned.exchange(true)) return;
    session->alive.store(false);
    session->tcp.Close();

    std::lock_guard<std::mutex> lk(state_mtx_);
    // Quem nunca fez login não aparecia para ninguém: a saída dele não precisa de state_sync para todos
    const bool was_visible = session->authenticated || allow_guests_for_testing_;
    uint32_t pid = session->peer_id;
    uint64_t aid = session->account_id;
    uint32_t prev_watching = session->watching_streamer_id;
    session->watching_streamer_id = 0;
    std::string uname = session->info.username;
    auto it = sessions_.find(pid);
    if (it != sessions_.end()) {
        retired_sessions_.push_back(it->second);
        sessions_.erase(it);
    }
    // Limpa quem está assistindo este peer e marca last_seen_ms para a lista de offline
    // (só quando a conta saiu de todos os aparelhos: o celular pode continuar online depois de o PC fechar)
    if (aid != 0 && !IsAccountOnlineLocked(aid)) {
        const int64_t now_ms = NowEpochMs();
        for (uint64_t gid : session->member_guilds) {
            auto git = guilds_.find(gid);
            if (git == guilds_.end()) continue;
            for (auto& m : git->second.info.members) {
                if (m.account_id == aid) {
                    m.last_seen_ms = now_ms;
                    MarkStateDirtyLocked(); // sem isto o "visto por último" voltava no tempo ao reiniciar o servidor
                    break;
                }
            }
        }
    }
    for (auto& [id, s] : sessions_) {
        if (s->watching_streamer_id == pid) {
            s->watching_streamer_id = 0;
        }
    }
    SyncSfuRoutesLocked();
    if (prev_watching != 0) {
        NotifyStreamerViewerCountLocked(prev_watching);
    }
    if (running_.load() && was_visible) {
        if (aid != 0) {
            auto ait = accounts_.find(aid);
            if (ait != accounts_.end()) {
                for (uint64_t fid : ait->second.friends) {
                    PushFriendsSyncForAccountLocked(fid);
                }
            }
        }
        BroadcastStateSyncLocked();
    }
    if (was_visible) Log("[Server] Desconectado: " + uname + " (#" + std::to_string(pid) + ")");
}

void VeloxServer::HandleAuthRegister(const std::shared_ptr<ClientSession>& session, const nlohmann::json& msg) {
    const std::string email = NormalizeEmail(msg.value("email", std::string{}));
    const std::string handle = NormalizeHandle(msg.value("handle", std::string{}));
    const std::string display_name = SanitizeName(msg.value("display_name", std::string{}), 32, "");
    const std::string password = msg.value("password", std::string{});

    auto fail = [&](const std::string& m) {
        SendToClient(session, nlohmann::json{
            {"type", "auth_result"}, {"ok", false}, {"needs_verification", false}, {"message", m}
        });
    };

    if (!IsValidEmailFormat(email)) { fail("Informe um endereço de e-mail válido."); return; }
    if (!IsValidHandleFormat(handle)) { fail("Nome de usuário deve ter 3 a 24 caracteres (letras, números, . _ -)."); return; }
    if (display_name.empty()) { fail("Informe um nome para a sua conta."); return; }
    if (password.size() < 6) { fail("A senha precisa ter pelo menos 6 caracteres."); return; }

    std::string pw_hash;
    if (!HashPasswordPbkdf2(password, pw_hash)) {
        fail("Falha ao proteger a senha (CNG PBKDF2).");
        return;
    }

    AuthServerConfig cfg_copy;
    std::string six_code = GenerateSixDigitCode();
    if (six_code.size() != 6) { fail("Falha ao gerar código de verificação."); return; }

    {
        std::lock_guard<std::mutex> lk(state_mtx_);
        cfg_copy = auth_config_;
        if (!cfg_copy.HasEmailProvider()) {
            fail("Envio de e-mail não configurado no servidor (configure SMTP Gmail ou API Resend).");
            return;
        }
        for (const auto& [id, acc] : accounts_) {
            if (acc.email == email && acc.email_verified) {
                fail("Já existe uma conta cadastrada com este e-mail.");
                return;
            }
            if (acc.handle == handle && acc.email != email) {
                fail("Este nome de usuário (@" + handle + ") já está em uso.");
                return;
            }
        }
    }

    // Envia o email de verificação de verdade FORA de state_mtx_ para voz/chat nunca travarem
    EmailSendResult es = SendVerificationEmail(cfg_copy, email, display_name, six_code);
    if (!es.ok) {
        fail("Não foi possível enviar o código para o e-mail: " + es.error);
        return;
    }

    const int64_t now_ms = NowEpochMs();
    {
        std::lock_guard<std::mutex> lk(state_mtx_);
        uint64_t existing_unverified_id = 0;
        for (const auto& [id, acc] : accounts_) {
            if (acc.email == email) {
                if (acc.email_verified) {
                    fail("Já existe uma conta cadastrada com este e-mail.");
                    return;
                }
                existing_unverified_id = id;
            } else if (acc.handle == handle) {
                fail("Este nome de usuário (@" + handle + ") já está em uso.");
                return;
            }
        }

        StoredAccount& acc = (existing_unverified_id != 0)
                                 ? accounts_[existing_unverified_id]
                                 : accounts_[next_account_id_];
        if (existing_unverified_id == 0) {
            acc.id = next_account_id_++;
        }
        acc.email = email;
        acc.handle = handle;
        acc.display_name = display_name;
        acc.password_hash = pw_hash;
        acc.email_verified = false;
        acc.pending_code_hash = Sha256Hex(six_code);
        acc.pending_code_expires_ms = now_ms + 15LL * 60LL * 1000LL;
        acc.last_code_sent_ms = now_ms;
        acc.failed_code_attempts = 0;
        SaveAccountsLocked();
    }

    SendToClient(session, nlohmann::json{
        {"type", "auth_result"},
        {"ok", true},
        {"needs_verification", true},
        {"email", email},
        {"message", "Enviamos um código de 6 dígitos para " + email + "."}
    });
}

void VeloxServer::HandleAuthResendCode(const std::shared_ptr<ClientSession>& session, const nlohmann::json& msg) {
    const std::string email = NormalizeEmail(msg.value("email", std::string{}));
    auto fail = [&](const std::string& m) {
        SendToClient(session, nlohmann::json{
            {"type", "auth_result"}, {"ok", false}, {"needs_verification", true}, {"email", email}, {"message", m}
        });
    };

    AuthServerConfig cfg_copy;
    std::string disp_name;
    const int64_t now_ms = NowEpochMs();
    {
        std::lock_guard<std::mutex> lk(state_mtx_);
        cfg_copy = auth_config_;
        if (!cfg_copy.HasEmailProvider()) {
            fail("Envio de e-mail não configurado no servidor.");
            return;
        }
        StoredAccount* found = nullptr;
        for (auto& [id, acc] : accounts_) {
            if (acc.email == email) { found = &acc; break; }
        }
        if (!found) { fail("Conta não encontrada para este e-mail."); return; }
        if (found->email_verified) { fail("Este e-mail já foi verificado. Faça login normalmente."); return; }
        if (now_ms - found->last_code_sent_ms < 25000LL) {
            fail("Aguarde alguns segundos antes de reenviar o código.");
            return;
        }
        disp_name = found->display_name;
    }

    std::string six_code = GenerateSixDigitCode();
    EmailSendResult es = SendVerificationEmail(cfg_copy, email, disp_name, six_code);
    if (!es.ok) {
        fail("Falha ao reenviar e-mail: " + es.error);
        return;
    }

    {
        std::lock_guard<std::mutex> lk(state_mtx_);
        for (auto& [id, acc] : accounts_) {
            if (acc.email == email && !acc.email_verified) {
                acc.pending_code_hash = Sha256Hex(six_code);
                acc.pending_code_expires_ms = NowEpochMs() + 15LL * 60LL * 1000LL;
                acc.last_code_sent_ms = NowEpochMs();
                acc.failed_code_attempts = 0;
                SaveAccountsLocked();
                break;
            }
        }
    }

    SendToClient(session, nlohmann::json{
        {"type", "auth_result"},
        {"ok", true},
        {"needs_verification", true},
        {"email", email},
        {"message", "Novo código enviado para " + email + "."}
    });
}

void VeloxServer::HandleAuthLogin(const std::shared_ptr<ClientSession>& session, const nlohmann::json& msg) {
    const std::string email_or_handle = NormalizeEmail(msg.value("email", std::string{}));
    const std::string handle_key = NormalizeHandle(msg.value("email", std::string{}));
    const std::string password = msg.value("password", std::string{});
    auto bad_login = [&]() {
        SendToClient(session, nlohmann::json{
            {"type", "auth_result"}, {"ok", false}, {"needs_verification", false},
            {"message", "E-mail ou senha inválidos."}
        });
    };

    // 1. Acha a conta e copia o hash da senha (rápido, na trava)
    uint64_t aid = 0;
    std::string stored_hash;
    {
        std::lock_guard<std::mutex> lk(state_mtx_);
        for (const auto& [id, acc] : accounts_) {
            if (acc.email == email_or_handle || (!handle_key.empty() && acc.handle == handle_key)) {
                aid = id;
                stored_hash = acc.password_hash;
                break;
            }
        }
    }
    // 2. PBKDF2 de 100 mil voltas FORA de state_mtx_ (na VM de 1/8 de OCPU leva quase 1 s: antes travava chat e voz)
    if (aid == 0 || stored_hash.empty() || !VerifyPasswordPbkdf2(password, stored_hash)) {
        bad_login();
        return;
    }

    // 3. Confirma que a conta não mudou de senha nesse meio-tempo e completa o login
    std::lock_guard<std::mutex> lk(state_mtx_);
    auto it = accounts_.find(aid);
    if (it == accounts_.end() || it->second.password_hash != stored_hash) {
        bad_login();
        return;
    }
    StoredAccount& found = it->second;
    if (!found.email_verified) {
        SendToClient(session, nlohmann::json{
            {"type", "auth_result"}, {"ok", false}, {"needs_verification", true},
            {"email", found.email},
            {"message", "Confirme o código de 6 dígitos enviado para " + found.email + "."}
        });
        return;
    }

    std::string raw_tok = GenerateRandomHexToken(32);
    found.session_token_hash = Sha256Hex(raw_tok);
    SaveAccountsLocked();
    CompleteAuthenticatedLoginLocked(session, found, raw_tok);
}

void VeloxServer::HandleAuthGoogle(const std::shared_ptr<ClientSession>& session, const nlohmann::json& msg) {
    const std::string access_token = msg.value("access_token", std::string{});
    const std::string desired_handle = NormalizeHandle(msg.value("desired_handle", std::string{}));

    auto fail = [&](const std::string& m) {
        SendToClient(session, nlohmann::json{
            {"type", "auth_result"}, {"ok", false}, {"needs_verification", false}, {"message", m}
        });
    };

    // O servidor verifica por conta própria o access_token do Google OAuth no endpoint HTTPS userinfo do Google!
    GoogleOAuthResult g = VerifyGoogleAccessToken(access_token);
    if (!g.ok || !g.email_verified || g.email.empty()) {
        fail(g.error.empty() ? "Falha ao verificar conta Google." : g.error);
        return;
    }

    std::lock_guard<std::mutex> lk(state_mtx_);
    StoredAccount* found = nullptr;
    for (auto& [id, acc] : accounts_) {
        if ((!acc.google_sub.empty() && acc.google_sub == g.google_sub) || acc.email == g.email) {
            found = &acc;
            break;
        }
    }

    if (!found) {
        uint64_t new_id = next_account_id_++;
        StoredAccount acc;
        acc.id = new_id;
        acc.email = g.email;
        acc.google_sub = g.google_sub;
        acc.email_verified = true;
        // Sem @ escolhido: nome neutro (o começo do e-mail nunca vira @ público)
        acc.handle = MakeUniqueHandleLocked(!desired_handle.empty() ? desired_handle : "user_" + std::to_string(new_id));
        acc.display_name = SanitizeName(g.display_name, 32, acc.handle);
        accounts_[new_id] = std::move(acc);
        found = &accounts_[new_id];
    } else {
        found->google_sub = g.google_sub;
        found->email_verified = true;
    }

    std::string raw_tok = GenerateRandomHexToken(32);
    found->session_token_hash = Sha256Hex(raw_tok);
    SaveAccountsLocked();
    CompleteAuthenticatedLoginLocked(session, *found, raw_tok);
}

bool VeloxServer::ShouldNotifyLegacyClient(const std::string& ip, uint32_t interval_ms) {
    std::lock_guard<std::mutex> lk(legacy_notice_mtx_);
    const uint32_t now = NowSteadyMs();
    if (legacy_notice_ms_.size() > 4096) legacy_notice_ms_.clear();
    auto it = legacy_notice_ms_.find(ip);
    if (it != legacy_notice_ms_.end() && now - it->second < interval_ms) return false;
    legacy_notice_ms_[ip] = now;
    return true;
}

nlohmann::json VeloxServer::LoadUpdateManifest() {
    // update.json só é lido de novo quando muda (data de modificação/tamanho): antes era lido a cada login
    if (update_manifest_path_.empty()) return {};
    std::error_code ec;
    const auto p = PathFromUtf8(update_manifest_path_);
    const auto mtime = std::filesystem::last_write_time(p, ec);
    if (ec) return {};
    const auto size = std::filesystem::file_size(p, ec);
    if (ec) return {};
    std::lock_guard<std::mutex> lk(update_manifest_mtx_);
    if (update_manifest_loaded_ && mtime == update_manifest_mtime_ && size == update_manifest_size_) {
        return update_manifest_cache_;
    }
    nlohmann::json m;
    std::ifstream f(p, std::ios::binary);
    if (f.is_open()) {
        try { f >> m; } catch (...) { m = nlohmann::json(); }
    }
    update_manifest_cache_ = m.is_object() ? m : nlohmann::json();
    update_manifest_mtime_ = mtime;
    update_manifest_size_ = size;
    update_manifest_loaded_ = true;
    return update_manifest_cache_;
}

bool VeloxServer::BlockOutdatedClient(const std::shared_ptr<ClientSession>& session, const nlohmann::json& hello) {
    if (update_manifest_path_.empty() || session->update_blocked.load()) return session->update_blocked.load();
    std::string platform;
    {
        std::lock_guard<std::mutex> lk(state_mtx_);
        platform = session->info.platform;
    }
    if (!platform.empty()) {
        // Celular (e outros aparelhos que não são o PC): nunca usa a versão do instalador do Windows.
        // Só bloqueia se o update.json tiver a versão mínima própria ("android_min_version"); sem ela, nunca bloqueia
        if (platform != "android") return false;
        const nlohmann::json am = LoadUpdateManifest();
        if (!am.is_object()) return false;
        const auto mit = am.find("android_min_version");
        const std::string min_ver = (mit != am.end() && mit->is_string()) ? mit->get<std::string>() : std::string{};
        if (min_ver.empty()) return false;
        std::string app_ver;
        {
            std::lock_guard<std::mutex> lk(state_mtx_);
            app_ver = session->app_version;
        }
        if (CompareVersions(app_ver, min_ver) >= 0) return false;
        const auto uit = am.find("android_url");
        const auto nit = am.find("android_notes");
        SendToClient(session, nlohmann::json{
            {"type", "update_required"},
            {"version", min_ver},
            {"url", (uit != am.end() && uit->is_string()) ? uit->get<std::string>() : std::string{}},
            {"notes", (nit != am.end() && nit->is_string()) ? nit->get<std::string>() : std::string{}}});
        session->update_blocked.store(true);
        const std::string who = hello.value("username", std::string{});
        if (ShouldNotifyLegacyClient("blk-android:" + app_ver + ":" + who)) {
            Log("[Server] App Android antigo bloqueado (" + (app_ver.empty() ? std::string("sem versão") : app_ver) +
                "), mínimo " + min_ver + (who.empty() ? std::string{} : ": " + who));
        }
        return true;
    }
    const nlohmann::json m = LoadUpdateManifest();
    if (!m.is_object() || !m.value("required", false)) return false;
    const std::string ver = m.value("version", std::string{});
    const std::string url = m.value("url", std::string{});
    const std::string sha = m.value("sha256", std::string{});
    if (ver.empty() || !IsOfficialUpdateUrl(url) || !IsSha256Hex(sha)) return false;
    std::string app_ver;
    {
        std::lock_guard<std::mutex> lk(state_mtx_);
        app_ver = session->app_version;
    }
    if (CompareVersions(app_ver, ver) >= 0) return false;

    const std::string notes = m.value("notes", std::string{});
    if (!app_ver.empty()) {
        // 1.2 e 1.3 mostram o cartão "Atualizar agora"; a 1.4 em diante baixa e instala sozinha (update_required)
        SendToClient(session, nlohmann::json{{"type", "update_available"}, {"version", ver}, {"url", url},
                                             {"sha256", sha}, {"notes", notes}});
        SendToClient(session, nlohmann::json{{"type", "update_required"}, {"version", ver}, {"url", url},
                                             {"sha256", sha}, {"notes", notes}});
        if (CompareVersions(app_ver, "1.4.0") < 0) {
            SendToClient(session, nlohmann::json{
                {"type", "error"},
                {"message", "Atualização obrigatória: clique em \"Atualizar agora\" para continuar usando o GABCORD " + ver + "."}});
        }
    } else {
        SendToClient(session, nlohmann::json{
            {"type", "error"},
            {"message", "Atualização obrigatória: baixe o GABCORD " + ver +
                        " em github.com/Gabrieldcz/GABCORD/releases para continuar."}});
    }
    session->update_blocked.store(true);
    const std::string who = hello.value("username", std::string{});
    if (ShouldNotifyLegacyClient("blk:" + (app_ver.empty() ? std::string("1.1") : app_ver) + ":" + who)) {
        Log("[Server] Versão antiga bloqueada (" + (app_ver.empty() ? std::string("1.1 ou anterior") : app_ver) +
            "), atualização para " + ver + " enviada" + (who.empty() ? std::string{} : ": " + who));
    }
    return true;
}

void VeloxServer::SendUpdateOfferLocked(const std::shared_ptr<ClientSession>& session) {
    if (update_manifest_path_.empty()) return;
    // O instalador do update.json é o do Windows: o celular nunca recebe essa oferta
    if (!session->info.platform.empty()) return;
    const nlohmann::json m = LoadUpdateManifest();
    if (!m.is_object()) return;
    const std::string ver = m.value("version", std::string{});
    const std::string url = m.value("url", std::string{});
    const std::string sha = m.value("sha256", std::string{});
    if (ver.empty() || !IsOfficialUpdateUrl(url) || !IsSha256Hex(sha)) return;
    if (CompareVersions(session->app_version, ver) >= 0) return;
    if (session->app_version.empty()) {
        // v1.1 e anteriores não têm o atualizador: mostram "error" como aviso na tela (no máximo a cada 10 min)
        if (ShouldNotifyLegacyClient("v:" + session->info.username)) {
            SendToClient(session, nlohmann::json{
                {"type", "error"},
                {"message", "Saiu o GABCORD " + ver + ". Baixe em github.com/Gabrieldcz/GABCORD/releases - "
                            "depois disso as atualizações serão automáticas."}
            });
        }
        return;
    }
    SendToClient(session, nlohmann::json{
        {"type", "update_available"},
        {"version", ver},
        {"url", url},
        {"sha256", sha},
        {"notes", m.value("notes", std::string{})}
    });
}

bool VeloxServer::IsHopelessSupabaseToken(const std::string& token, uint64_t now_ms) {
    if (token.size() < 20 || token.size() > 16384) return true;
    size_t dots = 0;
    for (char c : token) {
        const bool b64url = (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '-' || c == '_';
        if (c == '.') ++dots;
        else if (!b64url && c != '=') return true;
    }
    if (dots != 2) return true;
    const uint64_t exp_ms = JwtExpiryEpochMs(token); // 0 = sem "exp" legível: deixa o Supabase decidir
    return exp_ms != 0 && now_ms > exp_ms + 120000u;
}

SupabaseAuthResult VeloxServer::VerifySupabaseTokenCached(const AuthServerConfig& cfg, const std::string& token) {
    struct Counter { // conta como evitada toda resposta que não chegou a consultar
        std::atomic<uint32_t>* to;
        ~Counter() { to->fetch_add(1, std::memory_order_relaxed); }
    } count{&sb_saved_};
    // Cache por sha256(token): reconexões não consultam o Supabase de novo por até 10 min (ou até o token vencer).
    // Se o Supabase estiver fora do ar, aceita o token que já foi validado e ainda não venceu
    constexpr uint64_t kFreshMs = 10ull * 60ull * 1000ull;
    constexpr uint64_t kFallbackLifeMs = 60ull * 60ull * 1000ull; // sem "exp" legível: vale 1 h desde a validação
    const std::string key = Sha256Hex(token);
    const uint64_t now = NowEpochMs();
    if (IsHopelessSupabaseToken(token, now)) {
        // App com a sessão vencida fica tentando reconectar: cada tentativa gastava uma chamada só para ouvir "não"
        SupabaseAuthResult no{};
        no.http_status = 401;
        no.error = "Token vencido ou inválido.";
        return no;
    }
    SupabaseAuthResult cached{};
    bool have = false;
    uint64_t verified_at = 0, expires_at = 0;
    {
        std::lock_guard<std::mutex> lk(sb_token_cache_mtx_);
        if (auto rit = sb_refused_until_.find(key); rit != sb_refused_until_.end()) {
            if (now < rit->second) {
                SupabaseAuthResult no{};
                no.http_status = 401;
                no.error = "Token recusado há pouco.";
                return no;
            }
            sb_refused_until_.erase(rit);
        }
        auto it = sb_token_cache_.find(key);
        if (it != sb_token_cache_.end()) {
            if (now >= it->second.expires_at_ms) {
                sb_token_cache_.erase(it);
            } else {
                cached = it->second.result;
                verified_at = it->second.verified_at_ms;
                expires_at = it->second.expires_at_ms;
                have = true;
            }
        }
    }
    if (have && now - verified_at < kFreshMs) return cached;

    count.to = &sb_calls_;
    SupabaseAuthResult ver = SupabaseVerifyAccessToken(cfg, token);
    if (ver.ok) {
        uint64_t checked_at = now;
        if (SupabaseFetchOwnProfile(cfg, token, ver)) {
            sb_last_profile_ms_.store(std::max(1u, NowSteadyMs()));
        } else {
            // Token bom, mas o perfil não veio (rede, 5xx): ia para o cache sem o @ e sem a marca de dono, e a pessoa
            // ficava 10 min sem elas. Usa o último perfil conhecido dela e consulta de novo na próxima conexão após 30 s
            checked_at = now - kFreshMs + 30u * 1000u;
            std::lock_guard<std::mutex> lk(sb_token_cache_mtx_);
            const SbTokenCacheEntry* best = nullptr;
            for (const auto& [k, e] : sb_token_cache_) {
                if (e.result.user_uuid == ver.user_uuid && !e.result.handle.empty() &&
                    (!best || e.verified_at_ms > best->verified_at_ms)) {
                    best = &e;
                }
            }
            if (best) {
                ver.handle = best->result.handle;
                ver.display_name = best->result.display_name;
                ver.accent_color = best->result.accent_color;
                ver.banner_color = best->result.banner_color;
                ver.custom_status = best->result.custom_status;
                ver.bio = best->result.bio;
                ver.is_app_owner = best->result.is_app_owner && ver.email_verified;
            }
        }
        uint64_t exp_ms = JwtExpiryEpochMs(token);
        if (exp_ms == 0) exp_ms = now + kFallbackLifeMs;
        std::lock_guard<std::mutex> lk(sb_token_cache_mtx_);
        if (sb_token_cache_.size() >= 2048) {
            for (auto it = sb_token_cache_.begin(); it != sb_token_cache_.end();) {
                if (now >= it->second.expires_at_ms || now - it->second.verified_at_ms >= kFreshMs) it = sb_token_cache_.erase(it);
                else ++it;
            }
            if (sb_token_cache_.size() >= 2048) sb_token_cache_.clear();
        }
        sb_token_cache_[key] = SbTokenCacheEntry{ver, checked_at, exp_ms};
        return ver;
    }
    // 429 (limite de chamadas do plano grátis) não diz nada sobre o token: contava como recusa e derrubava quem já
    // estava validado justo quando havia muita gente reconectando
    const bool outage = ver.http_status == 0 || ver.http_status == 429 || ver.http_status >= 500;
    if (have && outage && now < expires_at) {
        if (ShouldNotifyLegacyClient("log:sb-outage", 60u * 1000u)) {
            Log("[Supabase] Fora do ar (" + ver.error + "): aceitando tokens validados recentemente.");
        }
        return cached;
    }
    if (!outage) {
        // O Supabase respondeu que o token não vale (ex.: sessão revogada): sai do cache, e as tentativas seguintes
        // do app com o mesmo token são recusadas aqui por 1 min, sem outra chamada
        std::lock_guard<std::mutex> lk(sb_token_cache_mtx_);
        sb_token_cache_.erase(key);
        if (sb_refused_until_.size() >= 1024) sb_refused_until_.clear();
        sb_refused_until_[key] = now + 60u * 1000u;
    }
    return ver;
}

void VeloxServer::HandleHello(const std::shared_ptr<ClientSession>& session, const nlohmann::json& msg) {
    // Se o cliente apresenta um JWT da nuvem do Supabase, verifica criptograficamente contra o HTTPS do Supabase FORA de state_mtx_!
    const std::string sb_token = msg.value("supabase_access_token", std::string{});
    SupabaseAuthResult sb_ver{};
    if (!sb_token.empty()) {
        AuthServerConfig cfg_copy;
        {
            std::lock_guard<std::mutex> lk(state_mtx_);
            cfg_copy = auth_config_;
        }
        if (cfg_copy.HasSupabaseConfigured()) {
            sb_ver = VerifySupabaseTokenCached(cfg_copy, sb_token);
        }
    }

    std::lock_guard<std::mutex> lk(state_mtx_);

    // Upgrade opcional do session_token local se o cliente já tem uma sessão válida no servidor local
    std::string raw_tok = msg.value("session_token", std::string{});
    if (!raw_tok.empty() && !sb_ver.ok) {
        std::string tok_hash = Sha256Hex(raw_tok);
        for (auto& [id, acc] : accounts_) {
            if (acc.email_verified && !acc.session_token_hash.empty() &&
                acc.session_token_hash.size() == tok_hash.size() &&
                ConstantTimeEquals(reinterpret_cast<const uint8_t*>(acc.session_token_hash.data()),
                                   reinterpret_cast<const uint8_t*>(tok_hash.data()),
                                   tok_hash.size())) {
                CompleteAuthenticatedLoginLocked(session, acc, raw_tok);
                return;
            }
        }
    }

    if (sb_ver.ok && sb_ver.email_verified) {
        uint64_t aid = UuidToAccountId(sb_ver.user_uuid);
        // Dono do app vem do perfil no Supabase (is_app_owner, calculado no banco), nunca de e-mail no código
        bool is_owner = sb_ver.is_app_owner;
        session->authenticated = true;
        if (session->conn_authed) session->conn_authed->store(true);
        session->account_id = aid;
        session->info.account_id = aid;
        session->info.handle = !sb_ver.handle.empty() ? sb_ver.handle : NormalizeHandle(msg.value("handle", std::string{}));
        session->info.is_app_owner = is_owner;
        if (is_owner) {
            verified_cloud_owner_ids_.insert(aid);
            session->info.server_muted = false;
            session->info.server_deafened = false;
            SyncSfuRoutesLocked();
        }
        // Expulsa a sessão antiga do MESMO aparelho (quem reconecta nunca aparece duplicado). Outro aparelho
        // da mesma conta (PC + celular) continua conectado, como no Discord
        EvictSameDeviceSessionsLocked(session);
        // O dono do host local reivindica automaticamente a posse de qualquer guild local sem dono
        // criada nesta máquina (pulado no modo de host de failover 24/7, para amigos nunca roubarem a posse!)
        if (session->is_loopback && !is_failover_host_ && aid != 0) {
            bool claimed_any = false;
            for (auto& [gid, sg] : guilds_) {
                if (sg.info.owner_account_id == 0) {
                    sg.info.owner_account_id = aid;
                    MarkGuildCloudDirtyLocked(gid);
                    claimed_any = true;
                }
            }
            if (claimed_any) SaveStateLocked();
        }
    } else {
        // Sem login verificado: não entra em nenhum servidor, não vê ninguém e não recebe nada
        session->info.is_app_owner = false;
        session->info.handle = NormalizeHandle(msg.value("handle", std::string{}));
        if (!allow_guests_for_testing_) {
            SendToClient(session, nlohmann::json{
                {"type", "auth_result"},
                {"ok", false},
                {"needs_verification", false},
                {"message", "Sua sessão expirou. Entre na sua conta de novo para conectar."}
            });
            return;
        }
    }

    session->info.username = SanitizeName(msg.value("username", session->info.username), 32, "Jogador");
    session->info.accent_color = msg.value("accent_color", 0x5865F2u) & 0xFFFFFFu;
    session->info.banner_color = msg.value("banner_color", session->info.accent_color) & 0xFFFFFFu;
    session->info.custom_status = SanitizeName(msg.value("custom_status", std::string{}), 64, "");
    session->info.bio = SanitizeMultiline(msg.value("bio", std::string{}), 240);
    std::string req_av = SanitizeMediaHash(msg.value("avatar_hash", std::string{}));
    std::string req_bn = SanitizeMediaHash(msg.value("banner_hash", std::string{}));
    session->info.avatar_hash = media_blobs_.count(req_av) ? req_av : std::string{};
    session->info.banner_hash = media_blobs_.count(req_bn) ? req_bn : std::string{};
    session->info.online = true;
    session->info.presence = static_cast<PresenceStatus>(std::clamp(msg.value("presence", 0), 0, 3));

    // Inscreve sozinho nas guilds abertas em que não está banido (o dono do app tem acesso a todas as guilds;
    // no single_guild_mode_ TODO usuário não banido é obrigatoriamente inscrito na única guild oficial!)
    session->member_guilds.clear();
    bool roster_changed = false;
    for (auto& [gid, sg] : guilds_) {
        if (session->info.is_app_owner) {
            session->member_guilds.insert(gid);
            if (session->account_id != 0) sg.allowed_accounts.insert(session->account_id);
            sg.allowed_usernames.insert(session->info.username);
            if (UpsertGuildMemberLocked(sg, session->info)) roster_changed = true;
            PruneAllowedUsernames(sg);
        } else if (!IsAccountBannedLocked(sg, session->account_id) &&
                   ((single_guild_mode_ && gid == official_guild_id_) || sg.open_to_all ||
                    (session->account_id != 0 && sg.allowed_accounts.count(session->account_id) > 0))) {
            session->member_guilds.insert(gid);
            if (single_guild_mode_ && gid == official_guild_id_) {
                if (session->account_id != 0) sg.allowed_accounts.insert(session->account_id);
                sg.allowed_usernames.insert(session->info.username);
            }
            if (UpsertGuildMemberLocked(sg, session->info)) roster_changed = true;
            PruneAllowedUsernames(sg);
        }
    }
    if (roster_changed) SaveStateLocked();

    nlohmann::json welcome{
        {"type", "welcome"},
        {"peer_id", session->peer_id},
        {"udp_token", session->udp_token},
        {"udp_key", session->udp_key_hex},
        {"udp_port", udp_port_},
        {"server_name", server_name_},
        {"guilds", VisibleGuildsForLocked(*session)},
        {"peers", SnapshotPeersLocked()},
        {"friend_events", true}, // avisa na hora de amizade mudada (friend_ping): o app consulta menos o Supabase
        {"stream_video_pause", true}, // entende stream_video: não manda o vídeo de transmissão a quem a escondeu
        {"recursos", nlohmann::json::array({kServerFeatureGabbot2})}
    };
    SendToClient(session, welcome);
    SendUpdateOfferLocked(session);
    BroadcastStateSyncLocked(session->peer_id); // o welcome dele já levou tudo isto
    Log("[Server] Conectado: " + session->info.username + " (#" + std::to_string(session->peer_id) + ")" +
        (session->info.is_app_owner ? " [DONO DO APP]" : "") +
        " v" + (session->app_version.empty() ? std::string("1.1") : session->app_version));
}

void VeloxServer::HandleControlMessage(const std::shared_ptr<ClientSession>& session, const nlohmann::json& msg) {
    const std::string type = msg.value("type", std::string{});
    if (type == "hello" || type.rfind("auth_", 0) == 0) {
        // Versão do app (para a atualização automática); vem no hello e nos pedidos de login
        const auto vit = msg.find("app_version");
        if (vit != msg.end() && vit->is_string()) {
            std::lock_guard<std::mutex> vlk(state_mtx_);
            session->app_version = TruncateUtf8(vit->get<std::string>(), 24);
        }
        // Aparelho (opcional): "platform" ("android", "windows"...; ausente = windows) e "device_id"
        const auto pit = msg.find("platform");
        const auto dit = msg.find("device_id");
        if ((pit != msg.end() && pit->is_string()) || (dit != msg.end() && dit->is_string())) {
            std::lock_guard<std::mutex> plk(state_mtx_);
            if (pit != msg.end() && pit->is_string()) session->info.platform = SanitizePlatform(pit->get<std::string>());
            if (dit != msg.end() && dit->is_string()) session->device_id = SanitizeDeviceId(dit->get<std::string>());
        }
        // Barra versão antiga antes de qualquer login (nem chega a consultar o Supabase)
        if (BlockOutdatedClient(session, msg)) return;
    }
    if (session->update_blocked.load()) return;
    if (type == "hello" || type.rfind("auth_", 0) == 0) session->greeted = true;

    // Balde de fichas por sessão: chat, reações, perfil, cargos etc. Quem passa do limite tem o pedido ignorado
    if (const double cost = ControlMessageCost(type); cost > 0.0) {
        const uint32_t now_ms = NowSteadyMs();
        session->rate_tokens = std::min(kRateBucketMax, session->rate_tokens + (now_ms - session->rate_last_ms) *
                                                                                 (kRateBucketPerSec / 1000.0));
        session->rate_last_ms = now_ms;
        if (session->rate_tokens < cost) {
            if (now_ms - session->rate_warn_ms >= 2000u) {
                session->rate_warn_ms = now_ms;
                SendToClient(session, nlohmann::json{
                    {"type", "error"}, {"message", "Calma! Você está fazendo isso rápido demais. Espere um pouco."}});
            }
            // Sem resposta, o app fica mostrando "Enviando..." ou "Baixando..." para sempre
            if (type == "file_upload_init" || type == "file_download_init") {
                const auto rid = msg.find("client_req_id"); // texto no PC, número no celular: volta como veio
                SendToClient(session, nlohmann::json{
                    {"type", type == "file_upload_init" ? "file_upload_ready" : "file_download_ready"}, {"ok", false},
                    {"client_req_id", rid != msg.end() && rid->is_primitive() ? *rid : nlohmann::json("")},
                    {"error", "Muitos arquivos de uma vez. Espere um pouco e tente de novo."}});
            }
            // Página antiga sem resposta: o app (PC e celular) espera por ela e não pede mais nenhuma naquele canal até
            // reconectar ("carregar mensagens antigas" parava de vez). Volta uma página vazia que ainda deixa pedir de novo
            if (type == "fetch_history" && msg.value("before_id", uint64_t{0}) != 0) {
                SendToClient(session, nlohmann::json{
                    {"type", "chat_history"}, {"guild_id", msg.value("guild_id", uint64_t{0})},
                    {"channel_id", msg.value("channel_id", uint64_t{0})}, {"append", true}, {"merge", false},
                    {"chunk_index", 0}, {"total_count", 0}, {"done", true}, {"has_more", true},
                    {"messages", nlohmann::json::array()}});
            }
            return;
        }
        session->rate_tokens -= cost;
    }

    if (IsCallControlMessage(type)) {
        const uint32_t now_ms = NowSteadyMs();
        session->call_tokens = std::min(kCallBucketMax, session->call_tokens + (now_ms - session->call_tokens_ms) *
                                                                                   (kCallBucketPerSec / 1000.0));
        session->call_tokens_ms = now_ms;
        if (session->call_tokens < 1.0) return;
        session->call_tokens -= 1.0;
    }

    // Heartbeat leve de aplicação via TCP, sem lock (evita quedas de TCP ocioso por NAT/roteador durante calls longas)
    if (type == "keepalive") {
        SendToClient(session, nlohmann::json{{"type", "keepalive_ack"}});
        return;
    }

    // Handlers de autenticação com I/O de rede de saída rodam sem segurar state_mtx_
    if (type == "hello") { HandleHello(session, msg); return; }
    if (type == "auth_register") { HandleAuthRegister(session, msg); return; }
    if (type == "auth_resend_code") { HandleAuthResendCode(session, msg); return; }
    if (type == "auth_google") { HandleAuthGoogle(session, msg); return; }
    if (type == "auth_login") { HandleAuthLogin(session, msg); return; }

    std::lock_guard<std::mutex> lk(state_mtx_);

    if (type == "auth_verify_code") {
        std::string email = NormalizeEmail(msg.value("email", std::string{}));
        std::string code = SanitizeName(msg.value("code", std::string{}), 12, "");
        auto fail = [&](const std::string& m) {
            SendToClient(session, nlohmann::json{
                {"type", "auth_result"}, {"ok", false}, {"needs_verification", true}, {"email", email}, {"message", m}
            });
        };

        StoredAccount* found = nullptr;
        for (auto& [id, acc] : accounts_) {
            if (acc.email == email) { found = &acc; break; }
        }
        if (!found) { fail("Conta não encontrada."); return; }
        if (found->email_verified) { fail("E-mail já verificado. Faça login com sua senha."); return; }
        if (found->failed_code_attempts >= 5) {
            fail("Muitas tentativas incorretas. Clique em Reenviar código.");
            return;
        }
        if (NowEpochMs() > found->pending_code_expires_ms) {
            fail("Código expirado. Clique em Reenviar código.");
            return;
        }
        std::string got_hash = Sha256Hex(code);
        if (got_hash.size() != found->pending_code_hash.size() ||
            !ConstantTimeEquals(reinterpret_cast<const uint8_t*>(got_hash.data()),
                                reinterpret_cast<const uint8_t*>(found->pending_code_hash.data()),
                                got_hash.size())) {
            found->failed_code_attempts++;
            SaveAccountsLocked();
            fail("Código incorreto. Verifique seu e-mail e tente novamente.");
            return;
        }

        found->email_verified = true;
        found->pending_code_hash.clear();
        found->failed_code_attempts = 0;
        std::string raw_tok = GenerateRandomHexToken(32);
        found->session_token_hash = Sha256Hex(raw_tok);
        SaveAccountsLocked();
        CompleteAuthenticatedLoginLocked(session, *found, raw_tok);
        return;
    }

    if (type == "auth_session") {
        std::string raw_tok = msg.value("session_token", std::string{});
        std::string tok_hash = raw_tok.empty() ? std::string{} : Sha256Hex(raw_tok);
        StoredAccount* found = nullptr;
        if (!tok_hash.empty()) {
            for (auto& [id, acc] : accounts_) {
                if (acc.email_verified && !acc.session_token_hash.empty() &&
                    acc.session_token_hash.size() == tok_hash.size() &&
                    ConstantTimeEquals(reinterpret_cast<const uint8_t*>(acc.session_token_hash.data()),
                                       reinterpret_cast<const uint8_t*>(tok_hash.data()),
                                       tok_hash.size())) {
                    found = &acc;
                    break;
                }
            }
        }
        if (!found) {
            SendToClient(session, nlohmann::json{
                {"type", "auth_result"}, {"ok", false}, {"needs_verification", false},
                {"session_expired", true}, {"message", "Sessão expirada. Faça login novamente."}
            });
            return;
        }
        CompleteAuthenticatedLoginLocked(session, *found, raw_tok);
        return;
    }

    if (type == "auth_logout") {
        if (session->authenticated && session->account_id != 0) {
            auto it = accounts_.find(session->account_id);
            if (it != accounts_.end()) {
                it->second.session_token_hash.clear();
                SaveAccountsLocked();
            }
        }
        session->authenticated = false;
        session->account_id = 0;
        session->info.account_id = 0;
        session->info.is_app_owner = false;
        LeaveVoiceLocked(*session);
        BroadcastStateSyncLocked();
        return;
    }

    // Daqui para baixo, só sessões com login verificado (conta do Supabase ou conta local confirmada)
    if (!allow_guests_for_testing_ && (!session->authenticated || session->account_id == 0)) {
        SendToClient(session, nlohmann::json{
            {"type", "auth_result"},
            {"ok", false},
            {"needs_verification", false},
            {"message", "Entre na sua conta para usar o GABCORD."}
        });
        return;
    }

    // Soundboard do grupo (listar, adicionar, apagar e baixar sons): velox_server_soundboard.cpp
    if (type.rfind("soundboard_", 0) == 0) {
        HandleSoundboardMessageLocked(session, type, msg);
        return;
    }
    // Atividade, ping, chamar a galera, enquete e card do GABBOT: velox_server_extras.cpp
    if (HandleExtrasMessageLocked(session, type, msg)) return;

    if (type == "update_profile") {
        const auto look = [](const PeerInfo& p) {
            return std::make_tuple(p.username, p.accent_color, p.banner_color, p.custom_status, p.bio);
        };
        const auto before = look(session->info);
        session->info.username = SanitizeName(msg.value("username", session->info.username), 32, "Jogador");
        session->info.accent_color = msg.value("accent_color", session->info.accent_color) & 0xFFFFFFu;
        if (msg.contains("banner_color")) {
            session->info.banner_color = msg.value("banner_color", session->info.banner_color) & 0xFFFFFFu;
        }
        if (msg.contains("custom_status")) {
            session->info.custom_status = SanitizeName(msg.value("custom_status", std::string{}), 64, "");
        }
        if (msg.contains("bio")) {
            session->info.bio = SanitizeMultiline(msg.value("bio", std::string{}), 240);
        }
        if (look(session->info) == before) {
            // Perfil igual (o app reenvia ao abrir e ao fechar a tela de perfil): não grava nem avisa todo mundo
            SendToClient(session, nlohmann::json{{"type", "peer_update"}, {"peer", session->info}});
            return;
        }
        if (session->authenticated && session->account_id != 0) {
            auto ait = accounts_.find(session->account_id);
            if (ait != accounts_.end()) {
                ait->second.display_name = session->info.username;
                ait->second.accent_color = session->info.accent_color;
                ait->second.banner_color = session->info.banner_color;
                ait->second.custom_status = session->info.custom_status;
                ait->second.bio = session->info.bio;
                SaveAccountsLocked();
                for (uint64_t fid : ait->second.friends) PushFriendsSyncForAccountLocked(fid);
            }
        }
        if (SyncMemberProfileAcrossGuildsLocked(*session)) {
            SaveStateLocked();
        }
        BroadcastPeerUpdateLocked(session->info);
        MirrorProfileToAccountSessionsLocked(session);
        return;
    }

    if (type == "set_presence") {
        int pr = std::clamp(msg.value("presence", 0), 0, 3);
        // Mesma presença de antes (o app reenvia ao voltar do ausente): nada para avisar
        if (session->info.presence == static_cast<PresenceStatus>(pr)) return;
        session->info.presence = static_cast<PresenceStatus>(pr);
        BroadcastPeerUpdateLocked(session->info);
        return;
    }

    if (type == "set_profile_media") {
        std::string kind = msg.value("kind", std::string{});
        std::string hash = SanitizeMediaHash(msg.value("hash", std::string{}));
        std::string data_b64 = msg.value("data_b64", std::string{});
        if (kind != "avatar" && kind != "banner") return;
        if (data_b64.size() > 4u * 1024u * 1024u) return;

        if (msg.value("hash_only", false)) {
            // Reconexão: o app só avisa o hash; se a imagem não estiver aqui, pede o envio completo
            if (hash.empty()) return;
            if (media_blobs_.find(hash) == media_blobs_.end()) {
                SendToClient(session, nlohmann::json{{"type", "profile_media_needed"}, {"kind", kind}});
                return;
            }
            const std::string& cur = (kind == "avatar") ? session->info.avatar_hash : session->info.banner_hash;
            if (cur == hash) return; // nada mudou: nem grava em disco nem avisa ninguém
            data_b64.clear();
        } else if (!hash.empty() && !data_b64.empty()) {
            if (MediaHashOfBase64(data_b64, 3u * 1024u * 1024u + 3u) != hash) {
                SendToClient(session, {{"type", "error"}, {"message", "Imagem inválida: o conteúdo não confere."}});
                return;
            }
            // Mesmo hash = mesmos bytes: o que já está guardado nunca é trocado
            if (media_blobs_.find(hash) == media_blobs_.end()) StoreMediaBlobLocked(hash, std::move(data_b64));
        } else {
            hash.clear();
        }

        if (kind == "avatar") session->info.avatar_hash = hash;
        else session->info.banner_hash = hash;

        if (session->authenticated && session->account_id != 0) {
            auto ait = accounts_.find(session->account_id);
            if (ait != accounts_.end()) {
                if (kind == "avatar") ait->second.avatar_hash = hash;
                else ait->second.banner_hash = hash;
                SaveAccountsLocked();
                for (uint64_t fid : ait->second.friends) PushFriendsSyncForAccountLocked(fid);
            }
        }
        if (SyncMemberProfileAcrossGuildsLocked(*session)) {
            SaveStateLocked();
        }

        BroadcastPeerUpdateLocked(session->info);
        MirrorProfileToAccountSessionsLocked(session);
        return;
    }

    // Amizade mudou no Supabase (pedido, aceite, remoção): avisa a outra pessoa, se estiver conectada, para ela
    // conferir na hora em vez de esperar a próxima consulta. Não diz a quem pediu se havia alguém para avisar
    if (type == "friend_ping") {
        if (!session->authenticated || session->account_id == 0) return;
        const auto it = msg.find("account_id");
        if (it == msg.end() || !it->is_number_unsigned() || it->get<uint64_t>() == session->account_id) return;
        // Cada aviso faz a outra pessoa consultar o Supabase: sem teto, alguém podia gastar a cota dela de propósito
        const uint32_t now_ms = NowSteadyMs();
        if (session->friend_ping_window_ms == 0 || now_ms - session->friend_ping_window_ms >= 60000u) {
            session->friend_ping_window_ms = std::max(1u, now_ms);
            session->friend_ping_count = 0;
        }
        if (++session->friend_ping_count > 10) return;
        for (const auto& s : AccountSessionsLocked(it->get<uint64_t>())) {
            if (s->authenticated) SendToClient(s, nlohmann::json{{"type", "friends_changed"}});
        }
        return;
    }

    if (type == "friend_request") {
        if (!session->authenticated || session->account_id == 0) {
            SendToClient(session, {{"type", "error"}, {"message", "Faça login para adicionar amigos."}});
            return;
        }
        std::string raw_target = msg.value("target", std::string{});
        std::string norm_email = NormalizeEmail(raw_target);
        std::string norm_handle = NormalizeHandle(raw_target);

        StoredAccount* target = nullptr;
        for (auto& [id, acc] : accounts_) {
            if (!acc.email_verified) continue;
            if ((!norm_email.empty() && acc.email == norm_email) ||
                (!norm_handle.empty() && acc.handle == norm_handle)) {
                target = &acc;
                break;
            }
        }
        if (!target) {
            SendToClient(session, {{"type", "error"}, {"message", "Usuário não encontrado: " + raw_target}});
            return;
        }
        if (target->id == session->account_id) {
            SendToClient(session, {{"type", "error"}, {"message", "Você não pode adicionar a si mesmo."}});
            return;
        }
        // Conta da nuvem (Supabase) não está em accounts_: o operator[] criava um registro vazio (id 0) no arquivo
        auto self_it = accounts_.find(session->account_id);
        if (self_it == accounts_.end()) {
            SendToClient(session, {{"type", "error"}, {"message", "Sua conta não tem lista de amigos neste servidor."}});
            return;
        }
        StoredAccount& self = self_it->second;
        if (self.friends.count(target->id) > 0) {
            SendToClient(session, {{"type", "error"}, {"message", "@" + target->handle + " já é seu amigo."}});
            return;
        }

        if (self.incoming_requests.count(target->id) > 0) {
            // Pedido mútuo -> aceita sozinho!
            self.incoming_requests.erase(target->id);
            target->outgoing_requests.erase(self.id);
            self.friends.insert(target->id);
            target->friends.insert(self.id);
        } else {
            self.outgoing_requests.insert(target->id);
            target->incoming_requests.insert(self.id);
        }
        SaveAccountsLocked();
        SendFriendsSyncLocked(session);
        PushFriendsSyncForAccountLocked(target->id);
        return;
    }

    if (type == "friend_respond") {
        if (!session->authenticated || session->account_id == 0) return;
        uint64_t target_aid = msg.value("account_id", uint64_t{0});
        bool accept = msg.value("accept", false);
        auto tit = accounts_.find(target_aid);
        auto self_it = accounts_.find(session->account_id);
        if (tit == accounts_.end() || self_it == accounts_.end()) return;
        StoredAccount& self = self_it->second;
        StoredAccount& other = tit->second;

        if (accept && self.incoming_requests.count(target_aid) > 0) {
            self.incoming_requests.erase(target_aid);
            other.outgoing_requests.erase(self.id);
            self.friends.insert(target_aid);
            other.friends.insert(self.id);
        } else {
            self.incoming_requests.erase(target_aid);
            self.outgoing_requests.erase(target_aid);
            other.incoming_requests.erase(self.id);
            other.outgoing_requests.erase(self.id);
        }
        SaveAccountsLocked();
        SendFriendsSyncLocked(session);
        PushFriendsSyncForAccountLocked(target_aid);
        return;
    }

    if (type == "friend_remove") {
        if (!session->authenticated || session->account_id == 0) return;
        uint64_t target_aid = msg.value("account_id", uint64_t{0});
        auto tit = accounts_.find(target_aid);
        auto self_it = accounts_.find(session->account_id);
        if (self_it == accounts_.end()) return; // idem: não cria conta vazia
        StoredAccount& self = self_it->second;
        self.friends.erase(target_aid);
        self.incoming_requests.erase(target_aid);
        self.outgoing_requests.erase(target_aid);
        if (tit != accounts_.end()) {
            tit->second.friends.erase(self.id);
            tit->second.incoming_requests.erase(self.id);
            tit->second.outgoing_requests.erase(self.id);
        }
        SaveAccountsLocked();
        SendFriendsSyncLocked(session);
        PushFriendsSyncForAccountLocked(target_aid);
        return;
    }

    if (type == "get_peer_media") {
        std::string hash = SanitizeMediaHash(msg.value("hash", std::string{}));
        if (hash.empty()) return;
        static const std::string kNoBlob;
        auto it = media_blobs_.find(hash);
        const std::string& blob = (it != media_blobs_.end()) ? it->second : kNoBlob;
        if (it != media_blobs_.end()) {
            // Quem foi usada agora vai para o fim da fila de descarte: antes saía a mais antiga, e o avatar de todo
            // mundo era apagado por miniaturas novas e tinha de ser enviado de novo
            auto oit = std::find(media_blob_order_.begin(), media_blob_order_.end(), hash);
            if (oit != media_blob_order_.end() && oit + 1 != media_blob_order_.end()) {
                media_blob_order_.erase(oit);
                media_blob_order_.push_back(hash);
            }
            // Imagem grande custa mais no balde de fichas (1 ficha a cada 256 KB): até 3 MB por pedido em loop
            // ocupavam a CPU e a banda da VM com um cliente só
            session->rate_tokens -= static_cast<double>(blob.size()) / (256.0 * 1024.0);
        }
        if (const auto wire = MakePeerMediaWire(hash, blob)) {
            SendWireToClient(session, wire);
        } else {
            SendToClient(session, nlohmann::json{{"type", "peer_media"}, {"hash", hash}, {"data_b64", blob}});
        }
        return;
    }

    if (type == "create_guild") {
        if (single_guild_mode_) {
            SendToClient(session, {{"type", "error"}, {"message", "Este servidor opera em modo único oficial (GABCORD Squad)."}});
            return;
        }
        std::string gname = SanitizeName(msg.value("name", std::string{}), 40, "Novo Servidor");
        uint32_t color = msg.value("accent_color", 0x5865F2u) & 0xFFFFFFu;
        bool open_all = msg.value("open_to_all", true);

        StoredGuild sg;
        sg.info.id = next_guild_id_++;
        sg.info.name = gname;
        sg.info.invite_code = GenerateInviteCodeLocked();
        sg.info.accent_color = color;
        sg.info.owner_id = session->peer_id;
        sg.info.owner_account_id = session->account_id;
        sg.open_to_all = open_all;
        sg.allowed_usernames.insert(session->info.username);
        if (session->account_id != 0) sg.allowed_accounts.insert(session->account_id);

        ChannelInfo ch_text;
        ch_text.id = next_channel_id_++;
        ch_text.guild_id = sg.info.id;
        ch_text.name = "geral";
        ch_text.type = ChannelType::Text;
        ch_text.topic = "Chat geral de " + gname;
        sg.info.channels.push_back(ch_text);

        ChannelInfo ch_voice;
        ch_voice.id = next_channel_id_++;
        ch_voice.guild_id = sg.info.id;
        ch_voice.name = "Call 1";
        ch_voice.type = ChannelType::Voice;
        ch_voice.topic = "Canal de voz";
        sg.info.channels.push_back(ch_voice);
        EnsureDefaultRolesLocked(sg.info);
        UpsertGuildMemberLocked(sg, session->info);

        guilds_[sg.info.id] = std::move(sg);
        session->member_guilds.insert(ch_text.guild_id);
        if (open_all) {
            auto& stored = guilds_[ch_text.guild_id];
            for (auto& [id, s] : sessions_) {
                s->member_guilds.insert(ch_text.guild_id);
                UpsertGuildMemberLocked(stored, s->info);
            }
        }
        MarkGuildCloudDirtyLocked(ch_text.guild_id);
        SaveStateLocked();
        BroadcastStateSyncLocked();
        return;
    }

    if (type == "join_guild") {
        std::string code = SanitizeName(msg.value("invite_code", std::string{}), 24, "");
        for (char& c : code) c = static_cast<char>(std::toupper(static_cast<unsigned char>(c)));
        for (auto& [gid, sg] : guilds_) {
            if (sg.info.invite_code == code) {
                if (!session->info.is_app_owner && IsAccountBannedLocked(sg, session->account_id)) {
                    SendToClient(session, {{"type", "error"}, {"message", "Você está banido deste servidor."}});
                    return;
                }
                sg.allowed_usernames.insert(session->info.username);
                if (session->account_id != 0) sg.allowed_accounts.insert(session->account_id);
                UpsertGuildMemberLocked(sg, session->info);
                PruneAllowedUsernames(sg);
                session->member_guilds.insert(gid);
                MarkGuildCloudDirtyLocked(gid);
                SaveStateLocked();
                BroadcastStateSyncLocked();
                return;
            }
        }
        SendToClient(session, nlohmann::json{{"type", "error"}, {"message", "Código de convite não encontrado: " + code}});
        return;
    }

    if (type == "delete_guild") {
        if (single_guild_mode_) return;
        uint64_t gid = msg.value("guild_id", uint64_t{0});
        auto it = guilds_.find(gid);
        if (it != guilds_.end() && guilds_.size() > 1 && CanAccessGuildLocked(*session, gid)) {
            bool can_del = session->info.is_app_owner ||
                           (it->second.info.owner_account_id == 0) ||
                           (session->account_id != 0 && it->second.info.owner_account_id == session->account_id);
            if (!can_del) {
                SendToClient(session, {{"type", "error"}, {"message", "Apenas o dono do servidor pode excluí-lo."}});
                return;
            }
            for (const auto& ch : it->second.info.channels) {
                channel_messages_.erase(ch.id);
            }
            DeleteStoredFilesForGuildLocked(gid);
            DeleteSoundboardForGuildLocked(gid);
            for (auto& [id, s] : sessions_) {
                if (s->info.voice_guild_id == gid) LeaveVoiceLocked(*s);
                s->member_guilds.erase(gid);
            }
            SyncSfuRoutesLocked();
            guilds_.erase(it);
            SaveStateLocked();
            BroadcastStateSyncLocked();
        }
        return;
    }

    if (type == "create_channel") {
        uint64_t gid = msg.value("guild_id", uint64_t{0});
        auto it = guilds_.find(gid);
        if (it == guilds_.end() || !CanAccessGuildLocked(*session, gid)) return;
        if (session->authenticated &&
            !GuildMemberHasPermission(it->second.info, session->account_id, session->info.is_app_owner, Perm_ManageChannels)) {
            SendToClient(session, {{"type", "error"}, {"message", "Sem permissão para criar canais."}});
            return;
        }

        // Teto de canais: cada um vai no state_sync de todo mundo e no arquivo; sem teto, um moderador (ou cliente
        // modificado) enchia o grupo até o state_sync ficar grande demais para os celulares
        if (it->second.info.channels.size() >= kMaxChannelsPerGuild) {
            SendToClient(session, {{"type", "error"}, {"message", "Limite de " + std::to_string(kMaxChannelsPerGuild) +
                                                                  " canais por grupo atingido."}});
            return;
        }
        ChannelType ctype = (msg.value("channel_type", 0) == 1) ? ChannelType::Voice : ChannelType::Text;
        std::string cname = SanitizeName(msg.value("name", std::string{}), 36,
                                         ctype == ChannelType::Voice ? "Nova Call" : "novo-chat");
        ChannelInfo ch;
        ch.id = next_channel_id_++;
        ch.guild_id = gid;
        ch.name = cname;
        ch.type = ctype;
        ch.topic = SanitizeName(msg.value("topic", std::string{}), 80, "");
        it->second.info.channels.push_back(ch);
        MarkGuildCloudDirtyLocked(gid);
        SaveStateLocked();
        BroadcastStateSyncLocked();
        return;
    }

    if (type == "update_channel") {
        uint64_t gid = msg.value("guild_id", uint64_t{0});
        uint64_t cid = msg.value("channel_id", uint64_t{0});
        auto it = guilds_.find(gid);
        if (it == guilds_.end() || !CanAccessGuildLocked(*session, gid)) return;
        if (session->authenticated &&
            !GuildMemberHasPermission(it->second.info, session->account_id, session->info.is_app_owner, Perm_ManageChannels)) {
            SendToClient(session, {{"type", "error"}, {"message", "Sem permissão para editar canais."}});
            return;
        }
        auto& chs = it->second.info.channels;
        auto cit = std::find_if(chs.begin(), chs.end(), [&](const ChannelInfo& c) { return c.id == cid; });
        if (cit != chs.end()) {
            if (msg.contains("name") && msg["name"].is_string()) {
                cit->name = SanitizeName(msg["name"].get<std::string>(), 36, cit->name);
            }
            if (msg.contains("topic") && msg["topic"].is_string()) {
                cit->topic = SanitizeName(msg["topic"].get<std::string>(), 120, "");
            }
            MarkGuildCloudDirtyLocked(gid);
            SaveStateLocked();
            BroadcastStateSyncLocked();
        }
        return;
    }

    if (type == "delete_channel") {
        uint64_t gid = msg.value("guild_id", uint64_t{0});
        uint64_t cid = msg.value("channel_id", uint64_t{0});
        auto it = guilds_.find(gid);
        if (it == guilds_.end() || !CanAccessGuildLocked(*session, gid)) return;
        if (session->authenticated &&
            !GuildMemberHasPermission(it->second.info, session->account_id, session->info.is_app_owner, Perm_ManageChannels)) {
            SendToClient(session, {{"type", "error"}, {"message", "Sem permissão para excluir canais."}});
            return;
        }

        auto& chs = it->second.info.channels;
        auto cit = std::find_if(chs.begin(), chs.end(), [&](const ChannelInfo& c) { return c.id == cid; });
        if (cit != chs.end()) {
            chs.erase(cit);
            channel_messages_.erase(cid);
            DeleteStoredFilesForChannelLocked(cid);
            for (auto& [id, s] : sessions_) {
                if (s->info.voice_channel_id == cid) LeaveVoiceLocked(*s);
            }
            SyncSfuRoutesLocked();
            MarkGuildCloudDirtyLocked(gid);
            SaveStateLocked();
            BroadcastStateSyncLocked();
        }
        return;
    }

    if (type == "create_role") {
        uint64_t gid = msg.value("guild_id", uint64_t{0});
        auto it = guilds_.find(gid);
        if (it == guilds_.end() || !CanAccessGuildLocked(*session, gid)) return;
        if (!GuildMemberHasPermission(it->second.info, session->account_id, session->info.is_app_owner, Perm_ManageRoles)) {
            SendToClient(session, {{"type", "error"}, {"message", "Sem permissão para gerenciar cargos."}});
            return;
        }
        RoleInfo r{};
        r.id = next_role_id_++;
        r.name = SanitizeName(msg.value("name", std::string{}), 32, "Novo Cargo");
        r.color = msg.value("color", 0x5865F2u) & 0xFFFFFFu;
        // Ninguém cria cargo com permissão que não tem (senão criava "Administrador" e atribuía a si mesmo)
        const uint32_t actor_perms =
            ComputeGuildPermissions(it->second.info, session->account_id, session->info.is_app_owner);
        r.permissions = msg.value("permissions", kDefaultEveryonePerms) & kAllRolePerms & actor_perms;
        r.hoist = msg.value("hoist", false);
        r.is_default = false;
        // Cargo novo entra no fim da fila (logo acima do @everyone), como no Discord; o gestor sobe depois
        for (auto& er : it->second.info.roles) {
            if (!er.is_default) er.position += 1;
        }
        r.position = 1;
        it->second.info.roles.push_back(r);
        EnsureDefaultRolesLocked(it->second.info);
        MarkGuildCloudDirtyLocked(gid);
        SaveStateLocked();
        BroadcastStateSyncLocked();
        return;
    }

    if (type == "move_role") {
        uint64_t gid = msg.value("guild_id", uint64_t{0});
        uint64_t rid = msg.value("role_id", uint64_t{0});
        const int dir = msg.value("direction", 0) > 0 ? 1 : -1; // +1 sobe, -1 desce
        auto it = guilds_.find(gid);
        if (it == guilds_.end() || !CanAccessGuildLocked(*session, gid)) return;
        GuildInfo& gi = it->second.info;
        if (!GuildMemberHasPermission(gi, session->account_id, session->info.is_app_owner, Perm_ManageRoles)) {
            SendToClient(session, {{"type", "error"}, {"message", "Sem permissão para reordenar cargos."}});
            return;
        }
        std::vector<RoleInfo*> order;
        for (auto& r : gi.roles) if (!r.is_default) order.push_back(&r);
        std::sort(order.begin(), order.end(), [](const RoleInfo* a, const RoleInfo* b) {
            if (a->position != b->position) return a->position < b->position;
            return a->id < b->id;
        });
        size_t idx = order.size();
        for (size_t i = 0; i < order.size(); ++i) if (order[i]->id == rid) { idx = i; break; }
        if (idx == order.size()) return;
        const size_t other = dir > 0 ? idx + 1 : idx - 1;
        if ((dir < 0 && idx == 0) || other >= order.size()) return;
        // Só mexe em cargos abaixo do seu (o de cima também precisa estar abaixo de você)
        const int32_t actor_pos = GetHighestRolePosition(gi, session->account_id, session->info.is_app_owner);
        const RoleInfo* top = order[std::max(idx, other)];
        if (!session->info.is_app_owner && top->position >= actor_pos) {
            SendToClient(session, {{"type", "error"}, {"message", "Você só pode reordenar cargos abaixo do seu."}});
            return;
        }
        std::swap(order[idx], order[other]);
        for (size_t i = 0; i < order.size(); ++i) order[i]->position = static_cast<int32_t>(i + 1);
        MarkGuildCloudDirtyLocked(gid);
        SaveStateLocked();
        BroadcastStateSyncLocked();
        return;
    }

    if (type == "update_role") {
        uint64_t gid = msg.value("guild_id", uint64_t{0});
        uint64_t rid = msg.value("role_id", uint64_t{0});
        auto it = guilds_.find(gid);
        if (it == guilds_.end() || !CanAccessGuildLocked(*session, gid)) return;
        if (!GuildMemberHasPermission(it->second.info, session->account_id, session->info.is_app_owner, Perm_ManageRoles)) {
            SendToClient(session, {{"type", "error"}, {"message", "Sem permissão para editar cargos."}});
            return;
        }
        int32_t actor_pos = GetHighestRolePosition(it->second.info, session->account_id, session->info.is_app_owner);
        for (auto& r : it->second.info.roles) {
            if (r.id != rid) continue;
            if (!session->info.is_app_owner && !r.is_default && r.position >= actor_pos) {
                SendToClient(session, {{"type", "error"}, {"message", "Você não pode editar um cargo igual ou superior ao seu."}});
                return;
            }
            // O @everyone vale para todo mundo: só o dono do grupo (ou um Administrador) mexe nele
            if (r.is_default && !IsGuildBoss(it->second.info, session->account_id, session->info.is_app_owner)) {
                SendToClient(session, {{"type", "error"}, {"message", "Só o dono do servidor ou um administrador pode editar o @everyone."}});
                return;
            }
            if (!r.is_default) {
                r.name = SanitizeName(msg.value("name", r.name), 32, r.name);
                r.color = msg.value("color", r.color) & 0xFFFFFFu;
                r.hoist = msg.value("hoist", r.hoist);
                if (msg.contains("position")) {
                    int32_t req_pos = std::clamp(msg.value("position", r.position), 1, 999);
                    r.position = session->info.is_app_owner ? req_pos : std::min(req_pos, std::max<int32_t>(1, actor_pos - 1));
                }
            }
            // Só liga/desliga permissões que a própria pessoa tem; as outras ficam como estavam
            const uint32_t actor_perms =
                ComputeGuildPermissions(it->second.info, session->account_id, session->info.is_app_owner);
            const uint32_t req_perms = msg.value("permissions", r.permissions) & kAllRolePerms;
            r.permissions = (req_perms & actor_perms) | (r.permissions & ~actor_perms);
            EnsureDefaultRolesLocked(it->second.info);
            MarkGuildCloudDirtyLocked(gid);
            SaveStateLocked();
            BroadcastStateSyncLocked();
            return;
        }
        return;
    }

    if (type == "delete_role") {
        uint64_t gid = msg.value("guild_id", uint64_t{0});
        uint64_t rid = msg.value("role_id", uint64_t{0});
        auto it = guilds_.find(gid);
        if (it == guilds_.end() || !CanAccessGuildLocked(*session, gid)) return;
        if (!GuildMemberHasPermission(it->second.info, session->account_id, session->info.is_app_owner, Perm_ManageRoles)) {
            SendToClient(session, {{"type", "error"}, {"message", "Sem permissão para excluir cargos."}});
            return;
        }
        auto& roles = it->second.info.roles;
        int32_t actor_pos = GetHighestRolePosition(it->second.info, session->account_id, session->info.is_app_owner);
        auto rit = std::find_if(roles.begin(), roles.end(), [&](const RoleInfo& r) { return r.id == rid; });
        if (rit == roles.end() || rit->is_default) return;
        if (!session->info.is_app_owner && rit->position >= actor_pos) {
            SendToClient(session, {{"type", "error"}, {"message", "Você não pode excluir um cargo igual ou superior ao seu."}});
            return;
        }
        roles.erase(rit);
        for (auto& mr : it->second.info.member_roles) {
            mr.role_ids.erase(std::remove(mr.role_ids.begin(), mr.role_ids.end(), rid), mr.role_ids.end());
        }
        MarkGuildCloudDirtyLocked(gid);
        SaveStateLocked();
        BroadcastStateSyncLocked();
        return;
    }

    if (type == "assign_role") {
        uint64_t gid = msg.value("guild_id", uint64_t{0});
        uint64_t target_aid = msg.value("target_account_id", uint64_t{0});
        uint64_t rid = msg.value("role_id", uint64_t{0});
        bool assign = msg.value("assign", true);
        auto it = guilds_.find(gid);
        if (it == guilds_.end() || target_aid == 0 || !CanAccessGuildLocked(*session, gid)) return;

        bool target_is_owner = IsAccountAppOwnerLocked(target_aid);
        if (target_is_owner && !session->info.is_app_owner) {
            SendToClient(session, {{"type", "error"}, {"message", "Ação negada: não é possível alterar cargos do Dono do GABCORD."}});
            return;
        }
        if (!GuildMemberHasPermission(it->second.info, session->account_id, session->info.is_app_owner, Perm_ManageRoles)) {
            SendToClient(session, {{"type", "error"}, {"message", "Sem permissão para atribuir cargos."}});
            return;
        }

        const RoleInfo* role_ptr = nullptr;
        for (const auto& r : it->second.info.roles) {
            if (r.id == rid && !r.is_default) { role_ptr = &r; break; }
        }
        if (!role_ptr) return;

        int32_t actor_pos = GetHighestRolePosition(it->second.info, session->account_id, session->info.is_app_owner);
        if (!session->info.is_app_owner && role_ptr->position >= actor_pos) {
            SendToClient(session, {{"type", "error"}, {"message", "Você não pode atribuir um cargo igual ou superior ao seu."}});
            return;
        }
        // Nem dar um cargo com permissão que você não tem: todo cargo novo entra logo acima do @everyone, então um
        // "Administrador" criado pelo dono ficava abaixo do gerente, que o atribuía a si mesmo
        if (assign && !session->info.is_app_owner &&
            (role_ptr->permissions & ~ComputeGuildPermissions(it->second.info, session->account_id, false)) != 0) {
            SendToClient(session, {{"type", "error"}, {"message", "Você não pode atribuir um cargo com permissões que você não tem."}});
            return;
        }
        // Mexer nos cargos de outra pessoa só se ela estiver abaixo de você na hierarquia
        if (!session->info.is_app_owner && target_aid != session->account_id &&
            GetHighestRolePosition(it->second.info, target_aid, false) >= actor_pos) {
            SendToClient(session, {{"type", "error"}, {"message", "Você não pode alterar os cargos de quem está igual ou acima de você."}});
            return;
        }

        auto& mroles = it->second.info.member_roles;
        auto mit = std::find_if(mroles.begin(), mroles.end(), [&](const MemberRoleEntry& e) { return e.account_id == target_aid; });
        if (assign) {
            // Só membro do grupo recebe cargo: com qualquer número de conta a lista de cargos crescia sem limite
            // (cada entrada vai para o arquivo e para todo state_sync)
            const auto& mems = it->second.info.members;
            if (std::none_of(mems.begin(), mems.end(), [&](const GuildMemberRecord& m) { return m.account_id == target_aid; })) {
                SendToClient(session, {{"type", "error"}, {"message", "Essa pessoa não é membro do grupo."}});
                return;
            }
            if (mit == mroles.end()) {
                mroles.push_back(MemberRoleEntry{target_aid, {rid}});
            } else if (std::find(mit->role_ids.begin(), mit->role_ids.end(), rid) == mit->role_ids.end()) {
                mit->role_ids.push_back(rid);
            }
        } else if (mit != mroles.end()) {
            mit->role_ids.erase(std::remove(mit->role_ids.begin(), mit->role_ids.end(), rid), mit->role_ids.end());
        }
        MarkGuildCloudDirtyLocked(gid);
        SaveStateLocked();
        BroadcastStateSyncLocked();
        return;
    }

    if (type == "moderate_member") {
        uint64_t gid = msg.value("guild_id", uint64_t{0});
        uint32_t target_pid = msg.value("target_peer_id", 0u);
        uint64_t target_aid = msg.value("target_account_id", uint64_t{0});
        std::string action = msg.value("action", std::string{});
        std::string reason = SanitizeName(msg.value("reason", std::string{}), 120, "");

        auto git = guilds_.find(gid);
        if (git == guilds_.end() || !CanAccessGuildLocked(*session, gid)) return;

        std::shared_ptr<ClientSession> target_sess;
        if (target_pid != 0) {
            auto sit = sessions_.find(target_pid);
            if (sit != sessions_.end() && sit->second->alive.load()) target_sess = sit->second;
        }
        // A conta do peer apontado vale mais que a informada (não dá para misturar o peer de um com a conta de outro)
        if (target_sess && target_sess->account_id != 0) target_aid = target_sess->account_id;
        // A ação vale para TODAS as sessões da conta (PC e celular ao mesmo tempo)
        std::vector<std::shared_ptr<ClientSession>> targets = AccountSessionsLocked(target_aid);
        if (targets.empty() && target_sess) targets.push_back(target_sess);
        if (!target_sess && !targets.empty()) target_sess = targets.front();

        bool target_is_owner = IsAccountAppOwnerLocked(target_aid);
        for (const auto& t : targets) target_is_owner = target_is_owner || t->info.is_app_owner;

        // IMUNIDADE ABSOLUTA: ninguém pode JAMAIS mutar, ensurdecer, desconectar, expulsar ou banir o dono do app!
        if (target_is_owner && !session->info.is_app_owner) {
            SendToClient(session, {{"type", "error"},
                {"message", "Ação negada: o Dono do GABCORD é imune a mute, desconexão, expulsão e banimento."}});
            return;
        }

        uint32_t req_perm = Perm_Administrator;
        if (action == "server_mute" || action == "server_unmute") req_perm = Perm_MuteMembers;
        else if (action == "server_deafen" || action == "server_undeafen") req_perm = Perm_DeafenMembers;
        else if (action == "kick_voice") req_perm = Perm_MoveMembers;
        else if (action == "kick_guild") req_perm = Perm_KickMembers;
        else if (action == "ban_guild" || action == "unban_guild") req_perm = Perm_BanMembers;
        else return;

        if (action == "unban_guild") {
            if (!GuildMemberHasPermission(git->second.info, session->account_id, session->info.is_app_owner, Perm_BanMembers)) {
                SendToClient(session, {{"type", "error"}, {"message", "Sem permissão para desbanir membros."}});
                return;
            }
            auto& bans = git->second.info.bans;
            bans.erase(std::remove_if(bans.begin(), bans.end(), [&](const BannedMemberInfo& b) {
                return b.account_id == target_aid;
            }), bans.end());
            MarkGuildCloudDirtyLocked(gid);
            SaveStateLocked();
            BroadcastStateSyncLocked();
            return;
        }

        if (!CanModerateTarget(git->second.info, session->account_id, session->info.is_app_owner,
                               target_aid, target_is_owner, req_perm)) {
            SendToClient(session, {{"type", "error"}, {"message", "Sem permissão ou hierarquia insuficiente para esta ação."}});
            return;
        }

        // Silenciar, ensurdecer e tirar da call só vale para quem está numa call DESTE grupo: o cargo é do grupo, e
        // qualquer um criava um grupo próprio e silenciava ou derrubava da call gente de outro grupo
        if (action == "server_mute" || action == "server_unmute" || action == "server_deafen" ||
            action == "server_undeafen" || action == "kick_voice") {
            targets.erase(std::remove_if(targets.begin(), targets.end(), [&](const std::shared_ptr<ClientSession>& t) {
                return !t || t->info.voice_guild_id != gid;
            }), targets.end());
            if (target_sess && target_sess->info.voice_guild_id != gid) target_sess.reset();
            if (targets.empty() && !target_sess) {
                SendToClient(session, {{"type", "error"}, {"message", "Essa pessoa não está numa call deste grupo."}});
                return;
            }
        }

        if (action == "server_mute" || action == "server_unmute") {
            if (targets.empty()) return;
            const bool on = (action == "server_mute");
            for (const auto& t : targets) {
                t->info.server_muted = on;
                if (on) t->info.speaking = false;
            }
            SyncSfuRoutesLocked();
            for (const auto& t : targets) {
                BroadcastPeerUpdateLocked(t->info);
                SendToClient(t, {{"type", "error"},
                    {"message", on ? "Você foi silenciado pelo servidor." : "Seu microfone foi liberado pelo servidor."}});
            }
            return;
        }

        if (action == "server_deafen" || action == "server_undeafen") {
            if (targets.empty()) return;
            const bool on = (action == "server_deafen");
            for (const auto& t : targets) t->info.server_deafened = on;
            SyncSfuRoutesLocked();
            for (const auto& t : targets) {
                BroadcastPeerUpdateLocked(t->info);
                SendToClient(t, {{"type", "error"},
                    {"message", on ? "Você foi ensurdecido pelo servidor." : "Seu áudio foi liberado pelo servidor."}});
            }
            return;
        }

        if (action == "kick_voice") {
            if (targets.empty()) return;
            for (const auto& t : targets) {
                if (t->info.voice_channel_id == 0 && t != target_sess) continue;
                LeaveVoiceLocked(*t);
                SendToClient(t, {{"type", "force_voice_disconnect"},
                    {"message", "Você foi desconectado da call por um moderador."}});
                BroadcastPeerUpdateLocked(t->info);
            }
            return;
        }

        if (action == "kick_guild" || action == "ban_guild") {
            if (action == "ban_guild" && target_aid != 0 && !IsAccountBannedLocked(git->second, target_aid)) {
                BannedMemberInfo bi{};
                bi.account_id = target_aid;
                bi.reason = reason;
                auto ait = accounts_.find(target_aid);
                if (ait != accounts_.end()) {
                    bi.handle = ait->second.handle;
                    bi.display_name = ait->second.display_name;
                } else if (target_sess) {
                    bi.handle = target_sess->info.handle;
                    bi.display_name = target_sess->info.username;
                } else {
                    for (const auto& m : git->second.info.members) {
                        if (m.account_id == target_aid) {
                            bi.handle = m.handle;
                            bi.display_name = m.username;
                            break;
                        }
                    }
                }
                git->second.info.bans.push_back(std::move(bi));
            }
            if (target_aid != 0) {
                git->second.allowed_accounts.erase(target_aid);
                auto& mems = git->second.info.members;
                mems.erase(std::remove_if(mems.begin(), mems.end(),
                                          [&](const GuildMemberRecord& m) { return m.account_id == target_aid; }),
                           mems.end());
                PruneMemberRoles(git->second.info); // quem sai não leva cargo guardado se voltar
            }
            for (const auto& t : targets) {
                git->second.allowed_usernames.erase(t->info.username);
                t->member_guilds.erase(gid);
                if (t->info.voice_guild_id == gid) {
                    LeaveVoiceLocked(*t);
                    SendToClient(t, {{"type", "force_voice_disconnect"},
                        {"message", action == "ban_guild" ? "Você foi banido do servidor." : "Você foi expulso do servidor."}});
                } else {
                    SendToClient(t, {{"type", "error"},
                        {"message", action == "ban_guild" ? "Você foi banido de " + git->second.info.name + "."
                                                          : "Você foi expulso de " + git->second.info.name + "."}});
                }
            }
            MarkGuildCloudDirtyLocked(gid);
            SaveStateLocked();
            BroadcastStateSyncLocked();
            return;
        }
        return;
    }

    if (type == "delete_message") {
        uint64_t gid = msg.value("guild_id", uint64_t{0});
        uint64_t cid = msg.value("channel_id", uint64_t{0});
        uint64_t mid = msg.value("message_id", uint64_t{0});
        if (!CanUseChannelLocked(*session, gid, cid, ChannelType::Text)) return;
        auto git = guilds_.find(gid);
        auto cit = channel_messages_.find(cid);
        if (git == guilds_.end() || cit == channel_messages_.end()) return;

        auto& dq = cit->second;
        for (auto it = dq.begin(); it != dq.end(); ++it) {
            if (it->id != mid) continue;
            const bool is_author = IsMessageAuthor(*it, *session);
            bool can_del = is_author || session->info.is_app_owner ||
                           GuildMemberHasPermission(git->second.info, session->account_id, session->info.is_app_owner, Perm_ManageMessages);
            if (!can_del) {
                SendToClient(session, {{"type", "error"}, {"message", "Sem permissão para apagar esta mensagem."}});
                return;
            }
            for (const auto& att : it->attachments) {
                DeleteStoredFileLocked(att.file_id);
            }
            ChatMessage tombstone = *it;
            dq.erase(it);
            QueueCloudMessageDirtyLocked(gid, cid, tombstone, true);
            MarkStateDirtyLocked();
            BroadcastToGuildMembersLocked(gid, nlohmann::json{
                {"type", "message_deleted"},
                {"guild_id", gid},
                {"channel_id", cid},
                {"message_id", mid}
            });
            return;
        }
        return;
    }

    if (type == "file_upload_init") {
        std::string req_id = ClientReqId(msg);
        uint64_t gid = msg.value("guild_id", uint64_t{0});
        uint64_t cid = msg.value("channel_id", uint64_t{0});
        uint64_t size_bytes = msg.value("size_bytes", uint64_t{0});
        std::string filename = SanitizeAttachmentFilename(msg.value("filename", std::string{}));
        std::string mime_type = SanitizeName(msg.value("mime_type", std::string{"application/octet-stream"}), 96, "application/octet-stream");
        std::string caption = SanitizeMultiline(msg.value("caption", std::string{}), 2000);
        bool is_image = msg.value("is_image", false);
        bool is_gif = msg.value("is_gif", false);
        std::string thumb_hash = SanitizeMediaHash(msg.value("thumb_hash", std::string{}));
        std::string thumb_b64 = msg.value("thumb_b64", std::string{});

        auto fail = [&](const std::string& err) {
            SendToClient(session, nlohmann::json{
                {"type", "file_upload_ready"}, {"ok", false}, {"client_req_id", req_id}, {"error", err}
            });
        };

        auto git = guilds_.find(gid);
        if (git == guilds_.end()) { fail("Servidor inválido."); return; }
        if (!CanUseChannelLocked(*session, gid, cid, ChannelType::Text)) {
            fail("Sem acesso a este canal.");
            return;
        }
        if (session->authenticated &&
            !GuildMemberHasPermission(git->second.info, session->account_id, session->info.is_app_owner, Perm_SendMessages)) {
            fail("Sem permissão para enviar arquivos neste servidor.");
            return;
        }

        if (size_bytes > kMaxUploadBytes) {
            fail("Arquivo grande demais: máximo 100 MB.");
            return;
        }
        UploadQuota* quota = nullptr;
        if (session->account_id != 0 && !session->info.is_app_owner) {
            const int64_t qnow = NowEpochMs();
            if (upload_quota_.size() > 10000) upload_quota_.clear();
            quota = &upload_quota_[session->account_id];
            if (qnow - quota->window_start_ms >= 24LL * 3600LL * 1000LL || qnow < quota->window_start_ms) *quota = UploadQuota{qnow, 0};
            if (quota->bytes + size_bytes > kUploadQuotaBytesPerDay) {
                fail("Você já mandou 3 GB de arquivos hoje. Espere algumas horas para mandar mais.");
                return;
            }
        }
        // Cada pedido reserva espaço em disco por 5 min: sem teto, um cliente travava os envios de todo mundo
        if (CountPendingTransfersLocked(session->peer_id, true) >= kMaxPendingUploadsPerSession) {
            fail("Muitos envios em andamento. Espere os anteriores terminarem.");
            return;
        }
        // Espaço livre: conta também os envios já autorizados e os que estão chegando agora, e deixa 1 GB de folga
        uint64_t pending_bytes = uploads_in_progress_bytes_;
        for (const auto& [tok, pt] : pending_transfers_) {
            if (pt.is_upload && NowEpochMs() <= pt.expires_ms) pending_bytes += pt.size_bytes;
        }
        std::filesystem::path fdir = PathFromUtf8(GetServerFilesDirUtf8());
        std::error_code sp_ec;
        auto si = std::filesystem::space(fdir, sp_ec);
        if (!sp_ec) {
            const uint64_t needed = size_bytes + pending_bytes + kUploadDiskReserve;
            if (si.available < needed) {
                fail("Espaço em disco insuficiente no servidor para receber este arquivo.");
                return;
            }
        }

        // Guarda em cache a miniatura opcional de imagem/GIF inline (<= 3 MiB em base64) no media_blobs_ limitado a 24 MiB
        if (!thumb_hash.empty() && !thumb_b64.empty() && thumb_b64.size() <= 3u * 1024u * 1024u &&
            MediaHashOfBase64(thumb_b64, 3u * 1024u * 1024u) == thumb_hash) {
            if (media_blobs_.find(thumb_hash) == media_blobs_.end()) StoreMediaBlobLocked(thumb_hash, std::move(thumb_b64));
        } else if (media_blobs_.find(thumb_hash) == media_blobs_.end()) {
            thumb_hash.clear();
        }

        const int64_t now_ms = NowEpochMs();

        std::string token = GenerateRandomHexToken(32); // 64 caracteres hex
        std::string file_id = GenerateRandomHexToken(16); // 32 caracteres hex
        if (token.size() != 64 || file_id.empty()) {
            fail("Falha ao gerar token seguro de transferência.");
            return;
        }

        PendingFileTransfer pt{};
        pt.token = token;
        pt.is_upload = true;
        pt.peer_id = session->peer_id;
        pt.account_id = session->account_id;
        pt.guild_id = gid;
        pt.channel_id = cid;
        pt.file_id = file_id;
        pt.filename = filename;
        pt.size_bytes = size_bytes;
        pt.mime_type = mime_type;
        pt.caption = caption;
        pt.is_image = is_image;
        pt.is_gif = is_gif;
        pt.thumb_hash = thumb_hash;
        pt.expires_ms = now_ms + 300000; // 5 minutos para começar o streaming
        pending_transfers_[token] = std::move(pt);
        if (quota) quota->bytes += size_bytes;

        SendToClient(session, nlohmann::json{
            {"type", "file_upload_ready"},
            {"ok", true},
            {"client_req_id", req_id},
            {"transfer_token", token},
            {"file_id", file_id}
        });
        return;
    }

    if (type == "file_download_init") {
        std::string req_id = ClientReqId(msg);
        std::string file_id = SanitizeMediaHash(msg.value("file_id", std::string{}));

        auto fail = [&](const std::string& err) {
            SendToClient(session, nlohmann::json{
                {"type", "file_download_ready"}, {"ok", false}, {"client_req_id", req_id}, {"error", err}
            });
        };

        auto fit = stored_files_.find(file_id);
        if (fit == stored_files_.end()) {
            fail("Arquivo não encontrado ou já foi removido do servidor.");
            return;
        }
        const StoredFileRecord& rec = fit->second;
        auto git = guilds_.find(rec.guild_id);
        // Só membros (não banidos) do servidor onde o arquivo foi enviado podem baixá-lo
        const bool can_download = session->info.is_app_owner ||
            (git != guilds_.end() && session->member_guilds.count(rec.guild_id) > 0 &&
             !(session->account_id != 0 && IsAccountBannedLocked(git->second, session->account_id)));
        if (!can_download) {
            fail("Sem permissão para baixar este arquivo.");
            return;
        }

        if (CountPendingTransfersLocked(session->peer_id, false) >= kMaxPendingDownloadsPerSession) {
            fail("Muitos downloads em andamento. Espere os anteriores terminarem.");
            return;
        }
        std::string token = GenerateRandomHexToken(32);
        if (token.size() != 64) { fail("Falha ao gerar token de download."); return; }

        PendingFileTransfer pt{};
        pt.token = token;
        pt.is_upload = false;
        pt.peer_id = session->peer_id;
        pt.account_id = session->account_id;
        pt.guild_id = rec.guild_id;
        pt.channel_id = rec.channel_id;
        pt.file_id = rec.file_id;
        pt.filename = rec.filename;
        pt.size_bytes = rec.size_bytes;
        pt.expires_ms = NowEpochMs() + 300000;
        pending_transfers_[token] = std::move(pt);

        SendToClient(session, nlohmann::json{
            {"type", "file_download_ready"},
            {"ok", true},
            {"client_req_id", req_id},
            {"transfer_token", token},
            {"file_id", rec.file_id},
            {"filename", rec.filename},
            {"size_bytes", rec.size_bytes},
            {"sha256", rec.sha256}
        });
        return;
    }

    if (type == "send_message") {
        uint64_t gid = msg.value("guild_id", uint64_t{0});
        uint64_t cid = msg.value("channel_id", uint64_t{0});
        std::string content = msg.value("content", std::string{});
        if (content.empty() || content.size() > 2000) return;
        auto git = guilds_.find(gid);
        if (git == guilds_.end()) return;
        // Banido / fora do grupo / canal de outro grupo ou inventado: não entra nada (nem cria fila de mensagens)
        if (!CanUseChannelLocked(*session, gid, cid, ChannelType::Text)) {
            SendToClient(session, {{"type", "error"}, {"message", "Sem acesso a este canal."}});
            return;
        }
        if (session->authenticated &&
            !GuildMemberHasPermission(git->second.info, session->account_id, session->info.is_app_owner, Perm_SendMessages)) {
            SendToClient(session, {{"type", "error"}, {"message", "Sem permissão para enviar mensagens neste servidor."}});
            return;
        }

        ChatMessage cm;
        cm.id = next_message_id_++;
        cm.channel_id = cid;
        cm.author_id = session->peer_id;
        cm.author_account_id = session->account_id;
        cm.author_name = session->info.username;
        cm.author_color = ResolveMemberDisplayColor(git->second.info, session->info);
        cm.content = content;
        cm.timestamp_ms = NowEpochMs();
        cm.is_system = false;

        auto& dq = channel_messages_[cid];
        uint64_t reply_to_id = msg.value("reply_to_id", uint64_t{0});
        if (reply_to_id != 0) {
            for (const auto& existing : dq) {
                if (existing.id == reply_to_id) {
                    cm.reply_to_id = existing.id;
                    cm.reply_author = existing.author_name;
                    std::string prev = existing.content;
                    if (prev.empty() && !existing.attachments.empty()) {
                        prev = "[Anexo: " + existing.attachments[0].filename + "]";
                    }
                    for (char& ch : prev) {
                        if (ch == '\r' || ch == '\n') ch = ' ';
                    }
                    if (prev.size() > 90) prev = TruncateUtf8(prev, 87) + "...";
                    cm.reply_preview = std::move(prev);
                    break;
                }
            }
        }
        dq.push_back(cm);
        EvictOverflowMessagesLocked(cid);
        QueueCloudMessageDirtyLocked(gid, cid, cm, false);
        MarkStateDirtyLocked();

        BroadcastToGuildMembersLocked(gid, nlohmann::json{
            {"type", "chat_message"},
            {"guild_id", gid},
            {"message", cm}
        });
        // Comandos do bot de música (/play, /pause...): a mensagem fica visível no chat e o GABBOT responde logo abaixo
        if (const size_t lead = content.find_first_not_of(" \t\n"); lead != std::string::npos && content[lead] == '/') {
            const ParsedBotCommand bc = ParseBotCommand(content);
            if (bc.cmd != BotCmd::None) HandleMusicBotCommandLocked(session, gid, cid, bc);
        }
        return;
    }

    if (type == "edit_message") {
        uint64_t gid = msg.value("guild_id", uint64_t{0});
        uint64_t cid = msg.value("channel_id", uint64_t{0});
        uint64_t mid = msg.value("message_id", uint64_t{0});
        std::string content = msg.value("content", std::string{});
        if (content.empty() || content.size() > 2000) return;
        if (!CanUseChannelLocked(*session, gid, cid, ChannelType::Text)) return;
        auto git = guilds_.find(gid);
        auto cit = channel_messages_.find(cid);
        if (git == guilds_.end() || cit == channel_messages_.end()) return;

        for (auto& m : cit->second) {
            if (m.id != mid) continue;
            const bool is_author = IsMessageAuthor(m, *session);
            if (!is_author && !session->info.is_app_owner) {
                SendToClient(session, {{"type", "error"}, {"message", "Você só pode editar suas próprias mensagens."}});
                return;
            }
            // Quem perdeu a permissão de mandar mensagens (silenciado pelo cargo) também não reescreve as antigas
            if (session->authenticated &&
                !GuildMemberHasPermission(git->second.info, session->account_id, session->info.is_app_owner, Perm_SendMessages)) {
                SendToClient(session, {{"type", "error"}, {"message", "Sem permissão para editar mensagens neste servidor."}});
                return;
            }
            if (m.content == content) {
                // Salvou sem mudar nada: só confirma para quem pediu (nem "(editado)", nem disco, nem aviso ao grupo)
                SendToClient(session, nlohmann::json{
                    {"type", "message_updated"}, {"guild_id", gid}, {"channel_id", cid}, {"message", m}});
                return;
            }
            m.content = content;
            m.edited = true;
            QueueCloudMessageDirtyLocked(gid, cid, m, false);
            MarkStateDirtyLocked();
            BroadcastToGuildMembersLocked(gid, nlohmann::json{
                {"type", "message_updated"},
                {"guild_id", gid},
                {"channel_id", cid},
                {"message", m}
            });
            return;
        }
        return;
    }

    if (type == "pin_message") {
        uint64_t gid = msg.value("guild_id", uint64_t{0});
        uint64_t cid = msg.value("channel_id", uint64_t{0});
        uint64_t mid = msg.value("message_id", uint64_t{0});
        if (!CanUseChannelLocked(*session, gid, cid, ChannelType::Text)) return;
        auto git = guilds_.find(gid);
        auto cit = channel_messages_.find(cid);
        if (git == guilds_.end() || cit == channel_messages_.end()) return;

        bool can_pin = session->info.is_app_owner ||
                       !session->authenticated ||
                       GuildMemberHasPermission(git->second.info, session->account_id, session->info.is_app_owner, Perm_ManageMessages);
        if (!can_pin) {
            SendToClient(session, {{"type", "error"}, {"message", "Sem permissão para fixar mensagens neste servidor."}});
            return;
        }
        for (auto& m : cit->second) {
            if (m.id != mid) continue;
            if (msg.contains("pinned") && msg["pinned"].is_boolean() && msg["pinned"].get<bool>() == m.pinned) {
                // Já estava assim (dois cliques, dois moderadores): só confirma para quem pediu
                SendToClient(session, nlohmann::json{
                    {"type", "message_updated"}, {"guild_id", gid}, {"channel_id", cid}, {"message", m}});
                return;
            }
            if (msg.contains("pinned") && msg["pinned"].is_boolean()) {
                m.pinned = msg["pinned"].get<bool>();
            } else {
                m.pinned = !m.pinned;
            }
            QueueCloudMessageDirtyLocked(gid, cid, m, false);
            MarkStateDirtyLocked();
            BroadcastToGuildMembersLocked(gid, nlohmann::json{
                {"type", "message_updated"},
                {"guild_id", gid},
                {"channel_id", cid},
                {"message", m}
            });
            return;
        }
        return;
    }

    if (type == "toggle_reaction") {
        uint64_t gid = msg.value("guild_id", uint64_t{0});
        uint64_t cid = msg.value("channel_id", uint64_t{0});
        uint64_t mid = msg.value("message_id", uint64_t{0});
        if (!CanUseChannelLocked(*session, gid, cid, ChannelType::Text)) return;
        std::string raw_emoji = msg.value("emoji", std::string{});
        std::string emoji;
        for (char ch : raw_emoji) {
            if ((ch >= 'a' && ch <= 'z') || (ch >= 'A' && ch <= 'Z') ||
                (ch >= '0' && ch <= '9') || ch == '_' || ch == '-') {
                emoji.push_back(static_cast<char>(std::tolower(static_cast<unsigned char>(ch))));
                if (emoji.size() >= 16) break;
            }
        }
        if (emoji.empty() || mid == 0) return;

        auto git = guilds_.find(gid);
        auto cit = channel_messages_.find(cid);
        if (git == guilds_.end() || cit == channel_messages_.end()) return;

        const uint64_t actor_id = (session->account_id != 0)
            ? session->account_id
            : (0x8000000000000000ull | static_cast<uint64_t>(session->peer_id));

        for (auto& m : cit->second) {
            if (m.id != mid) continue;
            auto rit = std::find_if(m.reactions.begin(), m.reactions.end(),
                                    [&](const MessageReaction& r) { return r.emoji == emoji; });
            if (rit == m.reactions.end()) {
                if (m.reactions.size() >= 12) return;
                MessageReaction nr;
                nr.emoji = emoji;
                nr.actor_ids.push_back(actor_id);
                m.reactions.push_back(std::move(nr));
            } else {
                auto ait = std::find(rit->actor_ids.begin(), rit->actor_ids.end(), actor_id);
                if (ait != rit->actor_ids.end()) {
                    rit->actor_ids.erase(ait);
                    if (rit->actor_ids.empty()) {
                        m.reactions.erase(rit);
                    }
                } else {
                    rit->actor_ids.push_back(actor_id);
                }
            }
            QueueCloudMessageDirtyLocked(gid, cid, m, false);
            MarkStateDirtyLocked();
            BroadcastToGuildMembersLocked(gid, nlohmann::json{
                {"type", "message_updated"},
                {"guild_id", gid},
                {"channel_id", cid},
                {"message", m}
            });
            return;
        }
        return;
    }

    if (type == "typing_start") {
        uint64_t gid = msg.value("guild_id", uint64_t{0});
        uint64_t cid = msg.value("channel_id", uint64_t{0});
        if (gid == 0 || cid == 0) return;
        if (!CanUseChannelLocked(*session, gid, cid, ChannelType::Text)) return;
        BroadcastToGuildMembersLocked(gid, nlohmann::json{
            {"type", "typing_indicator"},
            {"guild_id", gid},
            {"channel_id", cid},
            {"peer_id", session->peer_id},
            {"username", session->info.username}
        }, session->peer_id);
        return;
    }

    if (type == "fetch_history") {
        uint64_t gid = msg.value("guild_id", uint64_t{0});
        uint64_t cid = msg.value("channel_id", uint64_t{0});
        const bool fetch_all = msg.value("all", false) ||
                               (msg.contains("limit") && msg["limit"].is_number() && msg["limit"].get<size_t>() == 0);
        // "all" manda as kMaxHistoryPerRequest mais recentes; o cliente pede as anteriores com before_id
        const size_t req_limit = fetch_all
                                     ? kMaxHistoryPerRequest
                                     : std::clamp<size_t>(msg.value("limit", kMaxHistoryPerRequest), 1u, kMaxHistoryPerRequest);
        const uint64_t before_id = msg.value("before_id", uint64_t{0});

        // Só membros do servidor dono do canal leem o histórico
        const uint64_t owner_gid = GuildOfChannelLocked(cid);
        const bool can_read = owner_gid != 0 && CanAccessGuildLocked(*session, owner_gid);
        if (can_read) gid = owner_gid;

        auto it = channel_messages_.find(cid);
        if (!can_read || it == channel_messages_.end() || it->second.empty()) {
            SendToClient(session, nlohmann::json{
                {"type", "chat_history"},
                {"guild_id", gid},
                {"channel_id", cid},
                {"append", false},
                {"merge", msg.value("merge", false)},
                {"chunk_index", 0},
                {"total_count", 0},
                {"done", true},
                {"messages", nlohmann::json::array()}
            });
            return;
        }

        const bool merge = msg.value("merge", false) && before_id == 0;
        const auto& dq = it->second;
        // Página: até req_limit mensagens antes de before_id (ou as mais recentes)
        size_t stop = dq.size();
        if (before_id != 0) {
            while (stop > 0 && dq[stop - 1].id >= before_id) --stop;
        }
        const size_t start = stop > req_limit ? stop - req_limit : 0u;
        const size_t total = stop - start;
        if (total == 0) {
            SendToClient(session, nlohmann::json{
                {"type", "chat_history"}, {"guild_id", gid}, {"channel_id", cid}, {"append", before_id != 0},
                {"merge", false}, {"chunk_index", 0}, {"total_count", 0}, {"done", true}, {"has_more", false},
                {"messages", nlohmann::json::array()}
            });
            return;
        }
        // Página grande custa mais no balde de fichas (1 ficha a cada 50 mensagens além da do pedido): 500 mensagens
        // por pedido em loop faziam a VM serializar megabytes por segundo para um cliente só
        session->rate_tokens -= static_cast<double>(total) / 50.0;

        // Quadros de até 250 mensagens (longe do teto de kMaxTcpFrameBytes). Página mais antiga (before_id) só
        // acrescenta; "has_more" diz se ainda há mensagens antes de "oldest_id"
        size_t chunk_idx = 0;
        for (size_t off = start; off < stop; off += kHistoryChunkSize, ++chunk_idx) {
            const size_t end = std::min(stop, off + kHistoryChunkSize);
            std::vector<ChatMessage> batch;
            batch.reserve(end - off);
            batch.assign(dq.begin() + static_cast<ptrdiff_t>(off), dq.begin() + static_cast<ptrdiff_t>(end));
            SendToClient(session, nlohmann::json{
                {"type", "chat_history"},
                {"guild_id", gid},
                {"channel_id", cid},
                {"append", chunk_idx > 0 || before_id != 0},
                {"merge", merge && chunk_idx == 0},
                {"chunk_index", chunk_idx},
                {"total_count", total},
                {"done", end >= stop},
                {"has_more", start > 0},
                {"oldest_id", dq[start].id},
                {"messages", std::move(batch)}
            });
        }
        return;
    }

    if (type == "join_voice") {
        uint64_t gid = msg.value("guild_id", uint64_t{0});
        uint64_t cid = msg.value("channel_id", uint64_t{0});
        auto git = guilds_.find(gid);
        if (git == guilds_.end()) return;
        if (!CanUseChannelLocked(*session, gid, cid, ChannelType::Voice)) {
            SendToClient(session, {{"type", "error"}, {"message", "Sem acesso a este canal de voz."}});
            return;
        }
        if (session->authenticated &&
            !GuildMemberHasPermission(git->second.info, session->account_id, session->info.is_app_owner, Perm_ConnectVoice)) {
            SendToClient(session, {{"type", "error"}, {"message", "Sem permissão para entrar em canais de voz."}});
            return;
        }

        // Um aparelho por vez na voz: o outro (PC ou celular) da mesma conta sai da call, sem eco
        KickOtherVoiceSessionsLocked(session);
        if (session->info.voice_guild_id == gid && session->info.voice_channel_id == cid) return; // já está nela
        session->info.voice_guild_id = gid;
        session->info.voice_channel_id = cid;
        SyncSfuRoutesLocked();
        BroadcastPeerUpdateLocked(session->info);
        return;
    }

    if (type == "leave_voice") {
        // Fora de call (o app manda ao fechar e ao trocar de grupo): não há o que avisar
        const bool was_in = session->info.voice_channel_id != 0 || session->info.streaming;
        LeaveVoiceLocked(*session);
        if (was_in) BroadcastPeerUpdateLocked(session->info);
        return;
    }

    if (type == "voice_state") {
        const bool prev_deaf = session->info.deafened;
        const bool prev_muted = session->info.muted;
        const bool prev_speaking = session->info.speaking;
        session->info.muted = msg.value("muted", session->info.muted);
        session->info.deafened = msg.value("deafened", session->info.deafened);
        session->info.speaking = session->info.server_muted ? false : msg.value("speaking", session->info.speaking);
        if (session->info.deafened != prev_deaf) {
            SyncSfuRoutesLocked();
        }
        // Estado repetido (o app reenvia o mesmo ao reconectar/trocar de tela): não manda peer_update para todos
        if (session->info.deafened == prev_deaf && session->info.muted == prev_muted &&
            session->info.speaking == prev_speaking) {
            return;
        }
        BroadcastPeerUpdateLocked(session->info);
        return;
    }

    if (type == "start_stream") {
        if (session->info.voice_channel_id == 0) return;
        auto git = guilds_.find(session->info.voice_guild_id);
        if (git != guilds_.end() && session->authenticated &&
            !GuildMemberHasPermission(git->second.info, session->account_id, session->info.is_app_owner, Perm_StreamVideo)) {
            SendToClient(session, {{"type", "error"}, {"message", "Sem permissão para compartilhar tela."}});
            return;
        }
        session->info.streaming = true;
        if (msg.contains("stream_info") && msg["stream_info"].is_object()) {
            session->info.stream_info = msg["stream_info"].get<StreamSettings>();
        }
        SyncSfuRoutesLocked();
        BroadcastPeerUpdateLocked(session->info);
        NotifyStreamerViewerCountLocked(session->peer_id);
        return;
    }

    if (type == "camera_state") {
        const bool want_on = msg.value("on", false);
        if (want_on) {
            if (session->info.voice_channel_id == 0) return;
            auto git = guilds_.find(session->info.voice_guild_id);
            if (git != guilds_.end() && session->authenticated &&
                !GuildMemberHasPermission(git->second.info, session->account_id, session->info.is_app_owner, Perm_StreamVideo)) {
                SendToClient(session, {{"type", "error"}, {"message", "Sem permissão para ligar a câmera."}});
                SendToClient(session, {{"type", "camera_denied"}});
                return;
            }
        }
        if (session->info.camera_on == want_on) return;
        session->info.camera_on = want_on;
        SyncSfuRoutesLocked();
        BroadcastPeerUpdateLocked(session->info);
        return;
    }

    if (type == "camera_view") {
        const bool enabled = msg.value("enabled", false);
        if (session->camera_view == enabled) return;
        session->camera_view = enabled;
        SyncSfuRoutesLocked();
        return;
    }

    // Quem assiste escondeu ou voltou a mostrar a transmissão. Na volta o servidor pede o quadro-chave depois de
    // liberar o vídeo, para ele não chegar antes e ser jogado fora
    if (type == "stream_video") {
        const auto it = msg.find("enabled");
        if (it == msg.end() || !it->is_boolean()) return;
        const bool paused = !it->get<bool>();
        if (session->stream_video_paused == paused) return;
        session->stream_video_paused = paused;
        SyncSfuRoutesLocked();
        const uint32_t sid = session->watching_streamer_id;
        if (sid == 0) return;
        NotifyStreamerViewerCountLocked(sid);
        auto sit = sessions_.find(sid);
        if (!paused && sit != sessions_.end() && sit->second->alive.load() && sit->second->info.streaming) {
            SendToClient(sit->second, nlohmann::json{{"type", "keyframe_requested"}, {"requester_id", session->peer_id}});
        }
        return;
    }

    if (type == "stop_stream") {
        if (!session->info.streaming) return;
        session->info.streaming = false;
        uint32_t sid = session->peer_id;
        for (auto& [id, s] : sessions_) {
            if (s->watching_streamer_id == sid) {
                s->watching_streamer_id = 0;
            }
        }
        SyncSfuRoutesLocked();
        BroadcastPeerUpdateLocked(session->info);
        return;
    }

    if (type == "watch_stream") {
        uint32_t prev_target = session->watching_streamer_id;
        uint32_t target_id = msg.value("streamer_id", 0u);
        // Só assiste a quem está transmitindo numa call de um servidor do qual você é membro
        if (target_id != 0) {
            auto tit = sessions_.find(target_id);
            if (tit == sessions_.end() || !tit->second ||
                !CanAccessGuildLocked(*session, tit->second->info.voice_guild_id)) {
                target_id = 0;
            }
        }
        session->watching_streamer_id = target_id;
        SyncSfuRoutesLocked();
        if (prev_target != 0 && prev_target != target_id) {
            NotifyStreamerViewerCountLocked(prev_target);
        }
        if (target_id != 0) {
            auto sit = sessions_.find(target_id);
            if (sit != sessions_.end() && sit->second->alive.load() && sit->second->info.streaming) {
                NotifyStreamerViewerCountLocked(target_id);
                SendToClient(sit->second, nlohmann::json{
                    {"type", "keyframe_requested"},
                    {"requester_id", session->peer_id}
                });
            }
        }
        return;
    }

    if (type == "request_keyframe") {
        uint32_t target_id = msg.value("streamer_id", 0u);
        // Só quem está assistindo a transmissão pede quadro-chave (cada pedido força um quadro grande no streamer;
        // antes qualquer pessoa, até de outro grupo, podia pedir em loop)
        if (target_id == 0 || session->watching_streamer_id != target_id) return;
        auto sit = sessions_.find(target_id);
        if (sit != sessions_.end() && sit->second->alive.load() && sit->second->info.streaming) {
            SendToClient(sit->second, nlohmann::json{
                {"type", "keyframe_requested"},
                {"requester_id", session->peer_id}
            });
        }
        return;
    }

    if (type == "stream_codec_fallback") {
        uint32_t target_id = msg.value("streamer_id", 0u);
        if (target_id == 0 || session->watching_streamer_id != target_id) return; // idem: só quem assiste
        uint8_t codec = static_cast<uint8_t>(msg.value("codec", static_cast<int>(VideoCodec::H264)));
        auto sit = sessions_.find(target_id);
        if (sit != sessions_.end() && sit->second->alive.load() && sit->second->info.streaming) {
            SendToClient(sit->second, nlohmann::json{
                {"type", "stream_codec_fallback"},
                {"requester_id", session->peer_id},
                {"codec", codec}
            });
        }
        return;
    }
}

void VeloxServer::LeaveVoiceLocked(ClientSession& s) {
    const uint32_t prev_watching = s.watching_streamer_id;
    const bool was_streaming = s.info.streaming;
    s.info.voice_guild_id = 0;
    s.info.voice_channel_id = 0;
    s.info.speaking = false;
    s.info.streaming = false;
    s.watching_streamer_id = 0;
    // Quem assistia a transmissão dela deixa de assistir (igual ao stop_stream)
    if (was_streaming) {
        for (auto& [id, o] : sessions_) {
            if (o && o->watching_streamer_id == s.peer_id) o->watching_streamer_id = 0;
        }
    }
    SyncSfuRoutesLocked();
    // O streamer que ela assistia recebe o número novo de espectadores (antes ficava contando quem já tinha saído)
    if (prev_watching != 0) NotifyStreamerViewerCountLocked(prev_watching);
}

void VeloxServer::NotifyStreamerViewerCountLocked(uint32_t streamer_id) {
    if (streamer_id == 0) return;
    auto sit = sessions_.find(streamer_id);
    if (sit == sessions_.end() || !sit->second->alive.load() || !sit->second->info.streaming) return;
    uint32_t count = 0, video_count = 0;
    for (const auto& [pid, peer] : sessions_) {
        if (pid != streamer_id && peer->alive.load() && peer->watching_streamer_id == streamer_id) {
            ++count;
            if (!peer->stream_video_paused) ++video_count;
        }
    }
    // count: todos que assistem (o som vai para todos); video_count: quem está vendo a imagem. O app novo só
    // codifica e divide a banda entre estes; o antigo continua usando count
    SendToClient(sit->second, nlohmann::json{
        {"type", "stream_viewers"},
        {"count", count},
        {"video_count", video_count}
    });
}

void VeloxServer::HandleIncomingUdpDatagram(uint8_t* buf, size_t n, const Endpoint& from) {
    if (!buf || n == 0) return;

    // 0. Intercepta a STUN Binding Response da RFC 5389 (IPv4 e IPv6) para manter o IP:porta mapeado ativo exato!
    if (IsStunBindingResponse(buf, n)) {
        std::string sip;
        uint16_t sport = 0;
        if (ParseStunBindingResponse(buf, n, sip, sport) && !sip.empty() && sport != 0) {
            std::lock_guard<std::mutex> nlk(nat_mtx_);
            if (std::none_of(stun_tx_ids_.begin(), stun_tx_ids_.end(),
                             [&](const std::array<uint8_t, 12>& t) { return StunResponseMatchesTx(buf, n, t.data()); })) {
                return; // resposta de um pedido que não fizemos: forjada
            }
            if (sip.find(':') != std::string::npos) {
                stun_public_ipv6_ = sip;
                stun_public_v6_port_ = sport;
            } else {
                stun_public_ipv4_ = sip;
                stun_public_port_ = sport;
            }
        }
        return;
    }

    const auto ptype = static_cast<UdpPacketType>(buf[0]);

    // 1. Handshake de NAT Hole Punching + criação da ponte RUDP do host
    if (ptype == UdpPacketType::NatPunch || ptype == UdpPacketType::NatPunchAck) {
        UdpNatPunchPacket punch{};
        if (!DeserializeUdpNatPunch(buf, n, punch)) return;

        bool authorized = false;
        bool need_create = false;
        {
            std::lock_guard<std::mutex> nlk(nat_mtx_);
            auto pit = pending_punches_.find(punch.session_id);
            if (pit != pending_punches_.end() &&
                pit->second.nonce_lo == punch.nonce_lo &&
                pit->second.nonce_hi == punch.nonce_hi) {
                authorized = true;
                pit->second.punched = true;
                need_create = (rudp_peers_.find(punch.session_id) == rudp_peers_.end());
            } else if (rudp_peers_.find(punch.session_id) != rudp_peers_.end()) {
                authorized = true;
            }
        }
        if (!authorized) return;

        if (need_create) {
            auto bridge = std::make_shared<RudpPeer>();
            bool ok = bridge->StartHostBridge(
                punch.session_id, from, tcp_port_,
                [this](const uint8_t* data, size_t len, const Endpoint& dst) {
                    SendUdpRouted(data, len, dst);
                },
                [this](uint16_t local_src_port) {
                    std::lock_guard<std::mutex> nlk(nat_mtx_);
                    bridged_loopback_ports_[local_src_port] = NowSteadyMs();
                },
                [this](uint16_t failed_src_port) {
                    std::lock_guard<std::mutex> nlk(nat_mtx_);
                    bridged_loopback_ports_.erase(failed_src_port);
                });
            if (ok) {
                std::lock_guard<std::mutex> nlk(nat_mtx_);
                if (rudp_peers_.find(punch.session_id) == rudp_peers_.end()) {
                    rudp_peers_[punch.session_id] = std::move(bridge);
                } else {
                    bridge->Stop();
                }
            }
        }

        UdpNatPunchPacket ack = punch;
        ack.type = UdpPacketType::NatPunchAck;
        ack.role = 2;
        uint8_t wire[kUdpNatPunchPacketSize]{};
        SerializeUdpNatPunch(ack, wire);
        for (int i = 0; i < 3; ++i) SendUdpRouted(wire, sizeof(wire), from);
        return;
    }

    // 2. Pacote do túnel RUDP confiável, ordenado e com vários streams
    if (ptype == UdpPacketType::RudpPacket) {
        RudpHeader rhdr{};
        if (!DeserializeRudpHeader(buf, n, rhdr)) return;
        std::shared_ptr<RudpPeer> peer;
        {
            std::lock_guard<std::mutex> nlk(nat_mtx_);
            auto rit = rudp_peers_.find(rhdr.session_id);
            if (rit != rudp_peers_.end()) peer = rit->second;
        }
        if (peer) {
            peer->OnUdpPacket(buf, n, from);
        }
        return;
    }

    // 3. Voz / vídeo / controle do SFU: só aceitos dentro do envelope AES-256-GCM da sessão (chave entregue pelo TLS).
    //    Pacotes de SFU em texto puro (clientes antigos ou forjados) são descartados.
    if (UdpCipher::IsEnvelope(buf, n)) {
        uint32_t env_peer = 0;
        if (!UdpCipher::PeekPeerId(buf, n, env_peer) || env_peer == 0) return;
        std::shared_ptr<UdpCipher> cipher;
        {
            std::lock_guard<std::mutex> slk(sfu_mtx_);
            for (const auto& r : sfu_routes_) {
                if (r.peer_id == env_peer) { cipher = r.cipher; break; }
            }
        }
        if (!cipher) return;
        uint8_t plain[kMaxUdpDatagramBytes + 64];
        const size_t pn = cipher->Open(kUdpDirClientToServer, buf, n, plain, sizeof(plain));
        if (pn == 0) return;
        HandleSfuDatagram(plain, pn, from, env_peer);
    }
}

void VeloxServer::SendSfuSealed(const uint8_t* data, size_t len, const Endpoint& dst,
                                const std::shared_ptr<UdpCipher>& cipher) {
    if (!data || len == 0 || !dst.valid || !cipher) return;
    uint8_t wire[kMaxUdpDatagramBytes + 64];
    const size_t wn = cipher->Seal(kUdpDirServerToClient, 0, data, len, wire, sizeof(wire));
    if (wn > 0) SendUdpRouted(wire, wn, dst);
}

void VeloxServer::HandleSfuDatagram(uint8_t* buf, size_t n, const Endpoint& from, uint32_t envelope_peer_id) {
    if (!buf || n == 0) return;
    const auto ptype = static_cast<UdpPacketType>(buf[0]);
    // Quem recebe o pacote atual. Reaproveitada: são milhares de pacotes por segundo com vídeo, e cada um alocava uma
    static thread_local std::vector<std::pair<Endpoint, std::shared_ptr<UdpCipher>>> targets;

    // Controle do SFU em tempo real / Voice / StreamAudio / Video — trava SÓ sfu_mtx_ (NUNCA state_mtx_ nem I/O de disco!)
    if (ptype == UdpPacketType::Hello || ptype == UdpPacketType::Ping || ptype == UdpPacketType::VideoPli) {
        UdpControlPacket ctrl;
        if (!DeserializeUdpControl(buf, n, ctrl)) return;
        if (ctrl.peer_id != envelope_peer_id) return;

        Endpoint pli_target{};
        std::shared_ptr<UdpCipher> reply_cipher, pli_cipher;
        bool should_reply = false;
        UdpControlPacket reply = ctrl;

        {
            std::lock_guard<std::mutex> slk(sfu_mtx_);
            SfuPeerRoute* sender = nullptr;
            for (auto& r : sfu_routes_) {
                if (r.peer_id == ctrl.peer_id) { sender = &r; break; }
            }
            if (!sender || sender->udp_token != ctrl.udp_token) return;
            sender->udp_ep = from;
            sender->last_udp_ms = NowSteadyMs();
            reply_cipher = sender->cipher;

            if (ptype == UdpPacketType::Hello) {
                should_reply = true;
            } else if (ptype == UdpPacketType::Ping) {
                reply.type = UdpPacketType::Pong;
                should_reply = true;
            } else if (ptype == UdpPacketType::VideoPli) {
                const bool cam = (ctrl.flags & kPliFlagCamera) != 0;
                for (auto& r : sfu_routes_) {
                    if (r.peer_id == ctrl.target_id && r.udp_ep.valid) {
                        // Pedido de quadro-chave da câmera: só entre quem está no mesmo canal de voz e com a câmera ligada
                        if (cam && (!r.camera_on || r.voice_channel_id == 0 ||
                                    r.voice_channel_id != sender->voice_channel_id)) break;
                        // Da tela: só quem está assistindo essa transmissão (e vendo: com ela escondida não recebe vídeo)
                        if (!cam && (!r.streaming || sender->watching_streamer_id != r.peer_id ||
                                     sender->stream_video_paused)) break;
                        // Perda na rede faz todos pedirem juntos, e um quadro-chave (enorme) já serve a todos: só o
                        // primeiro pedido passa; quem continuar sem imagem pede de novo
                        if (sender->last_udp_ms - r.last_pli_ms[cam ? 1 : 0] < kPliMinGapMs) break;
                        r.last_pli_ms[cam ? 1 : 0] = sender->last_udp_ms;
                        pli_target = r.udp_ep;
                        pli_cipher = r.cipher;
                        break;
                    }
                }
            }
        }

        if (should_reply) {
            uint8_t out[kUdpControlPacketSize];
            SerializeUdpControl(reply, out);
            SendSfuSealed(out, sizeof(out), from, reply_cipher);
        } else if (pli_target.valid) {
            ctrl.udp_token = 0;
            uint8_t out[kUdpControlPacketSize];
            SerializeUdpControl(ctrl, out);
            SendSfuSealed(out, sizeof(out), pli_target, pli_cipher);
        }
        return;
    }

    if (ptype == UdpPacketType::VoiceAudio || ptype == UdpPacketType::StreamAudio) {
        UdpAudioPacketHeader hdr;
        if (!DeserializeUdpAudioHeader(buf, n, hdr)) return;
        if (hdr.sender_id != envelope_peer_id) return;

        targets.clear();
        {
            std::lock_guard<std::mutex> slk(sfu_mtx_);
            SfuPeerRoute* sender = nullptr;
            for (auto& r : sfu_routes_) {
                if (r.peer_id == hdr.sender_id) { sender = &r; break; }
            }
            if (!sender || sender->udp_token != hdr.udp_token) return;
            sender->udp_ep = from;
            const uint32_t now_ms = NowSteadyMs();
            sender->last_udp_ms = now_ms;

            const uint64_t ch_id = sender->voice_channel_id;
            if (ch_id == 0) return;
            if (ptype == UdpPacketType::VoiceAudio && sender->server_muted) return;

            for (const auto& peer : sfu_routes_) {
                if (peer.peer_id == hdr.sender_id || peer.deafened || !CanReceiveMedia(peer, now_ms)) continue;
                bool match = (ptype == UdpPacketType::VoiceAudio)
                                 ? (peer.voice_channel_id == ch_id)
                                 : (peer.watching_streamer_id == hdr.sender_id);
                if (match) targets.emplace_back(peer.udp_ep, peer.cipher);
            }
        }

        if (!targets.empty()) {
            // Remove o token UDP privado do remetente antes de repassar; cada ouvinte recebe cifrado com a própria chave
            std::memset(buf + 8, 0, 4);
            for (const auto& [ep, c] : targets) SendSfuSealed(buf, n, ep, c);
            stat_voice_pkts_.fetch_add(targets.size(), std::memory_order_relaxed);
            stat_udp_bytes_.fetch_add(targets.size() * static_cast<uint64_t>(n), std::memory_order_relaxed);
        }
        return;
    }

    if (ptype == UdpPacketType::VideoFragment) {
        UdpVideoFragmentHeader hdr;
        if (!DeserializeUdpVideoFragmentHeader(buf, n, hdr)) return;
        if (hdr.sender_id != envelope_peer_id) return;

        targets.clear();
        {
            std::lock_guard<std::mutex> slk(sfu_mtx_);
            SfuPeerRoute* sender = nullptr;
            for (auto& r : sfu_routes_) {
                if (r.peer_id == hdr.sender_id) { sender = &r; break; }
            }
            if (!sender || sender->udp_token != hdr.udp_token) return;
            sender->udp_ep = from;
            const uint32_t now_ms = NowSteadyMs();
            sender->last_udp_ms = now_ms;

            if (hdr.kind == kVideoKindCamera) {
                // Câmera: vai para todos do mesmo canal de voz que estão com a tela da call aberta
                const uint64_t ch_id = sender->voice_channel_id;
                if (!sender->camera_on || ch_id == 0) return;
                for (const auto& peer : sfu_routes_) {
                    if (peer.peer_id == hdr.sender_id || !CanReceiveMedia(peer, now_ms)) continue;
                    if (peer.voice_channel_id == ch_id && peer.camera_view) targets.emplace_back(peer.udp_ep, peer.cipher);
                }
            } else {
                if (!sender->streaming) return;
                for (const auto& peer : sfu_routes_) {
                    if (peer.peer_id == hdr.sender_id || !CanReceiveMedia(peer, now_ms)) continue;
                    // Quem escondeu a transmissão continua com o som dela, mas não recebe o vídeo (o mais caro da VM)
                    if (peer.watching_streamer_id == hdr.sender_id && !peer.stream_video_paused) {
                        targets.emplace_back(peer.udp_ep, peer.cipher);
                    }
                }
            }
        }

        if (!targets.empty()) {
            std::memset(buf + 8, 0, 4);
            for (const auto& [ep, c] : targets) SendSfuSealed(buf, n, ep, c);
            stat_video_pkts_.fetch_add(targets.size(), std::memory_order_relaxed);
            stat_udp_bytes_.fetch_add(targets.size() * static_cast<uint64_t>(n), std::memory_order_relaxed);
        }
        return;
    }
}

void VeloxServer::UdpLoop() {
#ifdef _WIN32
    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_ABOVE_NORMAL);
#endif
    // Um único bloco contínuo para 32 slots de recvmmsg() em lote (zero alocação no heap por pacote!)
    constexpr int kBatch = 32;
    constexpr size_t kSlotCap = kMaxUdpDatagramBytes + 64;
    std::vector<uint8_t> slab(static_cast<size_t>(kBatch) * kSlotCap);
    UdpSocket::BatchRecvSlot slots[kBatch]{};
    for (int i = 0; i < kBatch; ++i) {
        slots[i].data = slab.data() + static_cast<size_t>(i) * kSlotCap;
        slots[i].cap = kSlotCap;
    }
    uint32_t last_maint_ms = NowSteadyMs();
    bool punching = false;
    // Sem CPU (a VM congela por segundos) os pacotes esperam nos 8 MB do socket e eram repassados mesmo velhos: medido
    // com 1/8 de núcleo, a voz chegava com até 40 s de atraso e nunca alcançava o presente. Enquanto a fila não esvazia,
    // o mais velho dela não passa de now - drained_ms: o vídeo atrasado (os pacotes grandes, que custam quase toda a
    // CPU) sai primeiro para a voz continuar, e passando do segundo limite sai tudo. Túnel e handshake nunca saem
    constexpr uint32_t kLateVideoMs = 400, kLateAllMs = 1500;
    constexpr size_t kVideoSizedPacket = 600; // voz e áudio da transmissão ficam abaixo disso
    uint32_t drained_ms = last_maint_ms, dropped = 0, dropped_log_ms = last_maint_ms - 60000u;

    while (running_.load()) {
        if (const uint32_t stall = udp_stall_ms_.exchange(0); stall != 0) {
            std::this_thread::sleep_for(std::chrono::milliseconds(stall));
        }
        // Pacote que chega acorda a thread na hora; o tempo só vale para a manutenção (abrir NAT pede rajadas rápidas).
        // Sem ninguém falando eram 50 voltas por segundo à toa
        int got = udp_socket_.RecvBatch(slots, kBatch, punching ? 20 : 150);

        const uint32_t now_ms = NowSteadyMs();
        if (now_ms - last_maint_ms >= 150u) {
            last_maint_ms = now_ms;
            std::vector<std::pair<UdpNatPunchPacket, std::vector<Endpoint>>> bursts;
            std::vector<std::shared_ptr<RudpPeer>> dead_bridges;
            std::vector<std::shared_ptr<SupabaseRelaySession>> dead_relays;
            {
                std::lock_guard<std::mutex> nlk(nat_mtx_);
                for (auto it = pending_punches_.begin(); it != pending_punches_.end(); ) {
                    if (now_ms >= it->second.expires_ms) {
                        it = pending_punches_.erase(it);
                    } else {
                        if (!it->second.punched && (now_ms - it->second.last_burst_ms) >= 150u) {
                            it->second.last_burst_ms = now_ms;
                            UdpNatPunchPacket pkt{};
                            pkt.type = UdpPacketType::NatPunch;
                            pkt.role = 2;
                            pkt.session_id = it->second.session_id;
                            pkt.nonce_lo = it->second.nonce_lo;
                            pkt.nonce_hi = it->second.nonce_hi;
                            bursts.push_back({pkt, it->second.targets});
                        }
                        ++it;
                    }
                }
                punching = !pending_punches_.empty();
                for (auto it = rudp_peers_.begin(); it != rudp_peers_.end(); ) {
                    if (!it->second->IsAlive(60000u)) {
                        dead_bridges.push_back(it->second);
                        auto rit = relay_sessions_.find(it->first);
                        if (rit != relay_sessions_.end()) {
                            dead_relays.push_back(rit->second);
                            relay_sessions_.erase(rit);
                        }
                        it = rudp_peers_.erase(it);
                    } else {
                        ++it;
                    }
                }
                for (auto it = relay_sessions_.begin(); it != relay_sessions_.end(); ) {
                    if (!it->second || it->second->IsPermanentlyDead() || !it->second->IsAlive(75000u)) {
                        if (it->second) dead_relays.push_back(it->second);
                        auto bit = rudp_peers_.find(it->first);
                        if (bit != rudp_peers_.end()) {
                            dead_bridges.push_back(bit->second);
                            rudp_peers_.erase(bit);
                        }
                        it = relay_sessions_.erase(it);
                    } else {
                        ++it;
                    }
                }
                for (auto it = bridged_loopback_ports_.begin(); it != bridged_loopback_ports_.end(); ) {
                    if ((now_ms - it->second) >= 10000u) it = bridged_loopback_ports_.erase(it);
                    else ++it;
                }
            }
            for (const auto& [pkt, eps] : bursts) {
                uint8_t wire[kUdpNatPunchPacketSize]{};
                SerializeUdpNatPunch(pkt, wire);
                if (!eps.empty()) SendUdpFanout(wire, sizeof(wire), eps.data(), eps.size());
            }
            for (auto& dr : dead_relays) if (dr) dr->Stop();
            for (auto& db : dead_bridges) if (db) db->Stop();
        }

        const uint32_t late_ms = now_ms - drained_ms;
        if (got < kBatch) drained_ms = now_ms;
        if (dropped != 0 && now_ms - dropped_log_ms >= 60000u) {
            dropped_log_ms = now_ms;
            Log("[SFU] Servidor sem CPU: " + std::to_string(dropped) + " pacote(s) atrasado(s) de voz/vídeo descartado(s).");
            dropped = 0;
        }
        if (got <= 0) continue;
        for (int i = 0; i < got; ++i) {
            if (got == kBatch && late_ms >= kLateVideoMs && (late_ms >= kLateAllMs || slots[i].len >= kVideoSizedPacket) &&
                UdpCipher::IsEnvelope(slots[i].data, slots[i].len)) {
                ++dropped;
                continue;
            }
            if (slots[i].len > 0) {
                HandleIncomingUdpDatagram(slots[i].data, slots[i].len, slots[i].from);
            }
        }
    }
}

} // namespace velox
