#include "common/supabase_client.hpp"

#include <curl/curl.h>
#include <nlohmann/json.hpp>

#include <cctype>
#include <string>

namespace velox {

namespace {

size_t SbCurlWrite(char* ptr, size_t size, size_t nmemb, void* userdata) {
    auto* out = static_cast<std::string*>(userdata);
    const size_t n = size * nmemb;
    if (out && out->size() + n <= 2u * 1024u * 1024u) {
        out->append(ptr, n);
    }
    return n;
}

std::string UrlEncSb(const std::string& s) {
    static const char kHex[] = "0123456789ABCDEF";
    std::string out;
    out.reserve(s.size() * 3);
    for (unsigned char c : s) {
        if ((c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') ||
            c == '-' || c == '_' || c == '.' || c == '~') {
            out.push_back(static_cast<char>(c));
        } else {
            out.push_back('%');
            out.push_back(kHex[(c >> 4) & 0xF]);
            out.push_back(kHex[c & 0xF]);
        }
    }
    return out;
}

struct SbCurlResp {
    bool ok = false;
    int status = 0;
    std::string body;
    std::string error;
};

SbCurlResp SupabaseGetCurl(const AuthServerConfig& cfg, const std::string& path_and_query,
                           const std::string& bearer_token) {
    SbCurlResp res{};
    const std::string base = cfg.EffectiveSupabaseUrl();
    const std::string key = cfg.EffectiveSupabaseAnonKey();
    if (base.empty() || key.empty()) {
        res.error = "Supabase não configurado.";
        return res;
    }

    CURL* curl = curl_easy_init();
    if (!curl) {
        res.error = "libcurl indisponível.";
        return res;
    }

    const std::string full_url = base + path_and_query;
    curl_slist* hdrs = nullptr;
    hdrs = curl_slist_append(hdrs, ("apikey: " + key).c_str());
    if (!bearer_token.empty()) {
        hdrs = curl_slist_append(hdrs, ("Authorization: Bearer " + bearer_token).c_str());
    }
    hdrs = curl_slist_append(hdrs, "Accept: application/json");

    curl_easy_setopt(curl, CURLOPT_URL, full_url.c_str());
    curl_easy_setopt(curl, CURLOPT_HTTPHEADER, hdrs);
    curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, SbCurlWrite);
    curl_easy_setopt(curl, CURLOPT_WRITEDATA, &res.body);
    curl_easy_setopt(curl, CURLOPT_TIMEOUT, 8L);
    curl_easy_setopt(curl, CURLOPT_CONNECTTIMEOUT, 5L);
    curl_easy_setopt(curl, CURLOPT_NOSIGNAL, 1L);

    CURLcode rc = curl_easy_perform(curl);
    long code = 0;
    curl_easy_getinfo(curl, CURLINFO_RESPONSE_CODE, &code);
    curl_slist_free_all(hdrs);
    curl_easy_cleanup(curl);

    if (rc != CURLE_OK) {
        res.error = std::string("HTTPS Supabase erro: ") + curl_easy_strerror(rc);
        return res;
    }
    res.ok = true;
    res.status = static_cast<int>(code);
    return res;
}

void ParseSupabaseUserObjLinux(const AuthServerConfig& cfg, const nlohmann::json& u, SupabaseAuthResult& out) {
    out.user_uuid = u.value("id", std::string{});
    out.email = NormalizeEmail(u.value("email", std::string{}));
    out.email_verified = (u.contains("email_confirmed_at") && u["email_confirmed_at"].is_string() &&
                          !u["email_confirmed_at"].get<std::string>().empty()) ||
                         (u.contains("confirmed_at") && u["confirmed_at"].is_string() &&
                          !u["confirmed_at"].get<std::string>().empty());

    if (u.contains("app_metadata") && u["app_metadata"].is_object()) {
        if (u["app_metadata"].value("provider", std::string{}) == "google") out.has_google = true;
    }
    if (u.contains("user_metadata") && u["user_metadata"].is_object()) {
        const auto& md = u["user_metadata"];
        if (out.display_name.empty()) {
            out.display_name = md.value("display_name", std::string{});
            if (out.display_name.empty()) out.display_name = md.value("full_name", std::string{});
            if (out.display_name.empty()) out.display_name = md.value("name", std::string{});
        }
        if (out.handle.empty()) {
            out.handle = NormalizeHandle(md.value("handle", std::string{}));
        }
    }
    if (out.handle.size() < 3) {
        // Nunca monta o @ a partir do e-mail (vazaria o endereço): usa um @ neutro baseado no id da conta
        std::string hex;
        for (char c : out.user_uuid) if (c != '-' && hex.size() < 8) hex.push_back(c);
        out.handle = "user_" + (hex.empty() ? std::string("novo") : hex);
    }
    if (out.display_name.empty()) out.display_name = out.handle;
    out.is_app_owner = false; // vem do perfil no banco (SupabaseFetchOwnProfile)
}

} // namespace

uint64_t UuidToAccountId(const std::string& uuid) {
    if (uuid.empty()) return 0;
    uint64_t h = 14695981039346656037ULL;
    for (unsigned char c : uuid) {
        h ^= static_cast<uint64_t>(std::tolower(c));
        h *= 1099511628211ULL;
    }
    return h == 0 ? 1ULL : h;
}

bool ParseHttpsHostAndBasePath(const std::string& url, std::string& out_host,
                               uint16_t& out_port, std::string& out_base_path) {
    out_host.clear();
    out_port = 443;
    out_base_path.clear();

    std::string s = url;
    while (!s.empty() && s.front() == ' ') s.erase(s.begin());
    while (!s.empty() && (s.back() == ' ' || s.back() == '/')) s.pop_back();

    const std::string prefix = "https://";
    if (s.rfind(prefix, 0) != 0) return false;
    s = s.substr(prefix.size());
    if (s.empty()) return false;

    size_t slash = s.find('/');
    std::string hostport = (slash == std::string::npos) ? s : s.substr(0, slash);
    out_base_path = (slash == std::string::npos) ? "" : s.substr(slash);

    size_t colon = hostport.find(':');
    if (colon != std::string::npos) {
        out_host = hostport.substr(0, colon);
        try {
            int p = std::stoi(hostport.substr(colon + 1));
            if (p <= 0 || p > 65535) return false;
            out_port = static_cast<uint16_t>(p);
        } catch (...) {
            return false;
        }
    } else {
        out_host = hostport;
    }
    return !out_host.empty();
}

SupabaseAuthResult SupabaseVerifyAccessToken(const AuthServerConfig& cfg, const std::string& access_token) {
    SupabaseAuthResult out{};
    if (access_token.size() < 20) {
        out.error = "Token inválido.";
        return out;
    }
    SbCurlResp hr = SupabaseGetCurl(cfg, "/auth/v1/user", access_token);
    out.http_status = hr.ok ? static_cast<int>(hr.status) : 0; // 0 = sem resposta (Supabase fora do ar)
    if (!hr.ok || hr.status != 200) {
        out.error = hr.ok ? ("HTTP " + std::to_string(hr.status)) : hr.error;
        return out;
    }
    try {
        auto u = nlohmann::json::parse(hr.body);
        out.access_token = access_token;
        ParseSupabaseUserObjLinux(cfg, u, out);
        out.ok = !out.user_uuid.empty() && !out.email.empty();
        return out;
    } catch (...) {
        out.error = "Resposta inválida do Supabase.";
        return out;
    }
}

bool SupabaseFetchOwnProfile(const AuthServerConfig& cfg,
                             const std::string& access_token,
                             SupabaseAuthResult& inout_auth) {
    if (access_token.empty() || inout_auth.user_uuid.empty()) return false;
    SbCurlResp hr = SupabaseGetCurl(cfg,
                                    // Só as colunas lidas abaixo, como no Windows: select=* trazia o perfil inteiro
                                    "/rest/v1/profiles?id=eq." + UrlEncSb(inout_auth.user_uuid) +
                                        "&select=handle,display_name,accent_color,banner_color,custom_status,bio,is_app_owner",
                                    access_token);
    if (!hr.ok || hr.status != 200) return false;
    try {
        auto arr = nlohmann::json::parse(hr.body);
        if (!arr.is_array() || arr.empty()) return false;
        const auto& p = arr[0];
        inout_auth.handle = p.value("handle", inout_auth.handle);
        inout_auth.display_name = p.value("display_name", inout_auth.display_name);
        inout_auth.accent_color = p.value("accent_color", inout_auth.accent_color) & 0xFFFFFFu;
        inout_auth.banner_color = p.value("banner_color", inout_auth.banner_color) & 0xFFFFFFu;
        inout_auth.custom_status = p.value("custom_status", inout_auth.custom_status);
        inout_auth.bio = p.value("bio", inout_auth.bio);
        inout_auth.is_app_owner = inout_auth.email_verified && p.value("is_app_owner", false);
        inout_auth.profile_loaded = true;
        return true;
    } catch (...) {
        return false;
    }
}


bool SupabaseKeepalivePing(const AuthServerConfig& cfg, int* out_status) {
    SbCurlResp r = SupabaseGetCurl(cfg, "/rest/v1/profiles?select=id&limit=1", "");
    if (out_status) *out_status = r.status;
    return r.ok && r.status >= 200 && r.status < 300;
}

} // namespace velox
