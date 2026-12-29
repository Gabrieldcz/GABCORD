#include "common/app_paths.hpp"
#include "common/external_launch.hpp"

#ifdef _WIN32
#include <windows.h>
#include <shlobj.h>
#else
#include <cerrno>
#include <cstdlib>
#include <ctime>
#include <fcntl.h>
#include <unistd.h>
#endif

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <cwctype>
#include <fstream>
#include <mutex>

namespace velox {

namespace {

#ifdef _WIN32
std::wstring Utf8ToWidePaths(const std::string& s) {
    if (s.empty()) return {};
    int n = MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), nullptr, 0);
    if (n <= 0) return {};
    std::wstring out(static_cast<size_t>(n), L'\0');
    MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), out.data(), n);
    return out;
}

std::string WideToUtf8Paths(const std::wstring& ws) {
    if (ws.empty()) return {};
    int n = WideCharToMultiByte(CP_UTF8, 0, ws.data(), static_cast<int>(ws.size()), nullptr, 0, nullptr, nullptr);
    if (n <= 0) return {};
    std::string out(static_cast<size_t>(n), '\0');
    WideCharToMultiByte(CP_UTF8, 0, ws.data(), static_cast<int>(ws.size()), out.data(), n, nullptr, nullptr);
    return out;
}

std::wstring ResolveLocalAppDataWide() {
    PWSTR known = nullptr;
    if (SUCCEEDED(SHGetKnownFolderPath(FOLDERID_LocalAppData, KF_FLAG_CREATE, nullptr, &known)) && known) {
        std::wstring res(known);
        CoTaskMemFree(known);
        if (!res.empty()) return res;
    }

    wchar_t env_buf[MAX_PATH * 4]{};
    DWORD n = GetEnvironmentVariableW(L"LOCALAPPDATA", env_buf, static_cast<DWORD>(sizeof(env_buf) / sizeof(wchar_t)));
    if (n > 0 && n < sizeof(env_buf) / sizeof(wchar_t)) {
        return std::wstring(env_buf, n);
    }

    n = GetEnvironmentVariableW(L"APPDATA", env_buf, static_cast<DWORD>(sizeof(env_buf) / sizeof(wchar_t)));
    if (n > 0 && n < sizeof(env_buf) / sizeof(wchar_t)) {
        return std::wstring(env_buf, n);
    }

    // Último recurso: diretório temporário do Windows (NUNCA grava na Área de Trabalho/diretório atual!)
    n = GetTempPathW(static_cast<DWORD>(sizeof(env_buf) / sizeof(wchar_t)), env_buf);
    if (n > 0) return std::wstring(env_buf, n);
    return L"C:\\ProgramData";
}
#else
std::string ResolveLinuxDataDir() {
    if (const char* custom = std::getenv("GABCORD_DATA_DIR"); custom && *custom) {
        return std::string(custom);
    }
    if (const char* xdg = std::getenv("XDG_DATA_HOME"); xdg && *xdg) {
        return std::string(xdg) + "/gabcord";
    }
    if (const char* home = std::getenv("HOME"); home && *home) {
        return std::string(home) + "/.local/share/gabcord";
    }
    return "/var/lib/gabcord";
}
#endif

std::filesystem::path EnsureDir(const std::filesystem::path& p) {
    std::error_code ec;
    std::filesystem::create_directories(p, ec);
    return p;
}

} // namespace

std::filesystem::path PathFromUtf8(const std::string& utf8) {
#ifdef _WIN32
    return std::filesystem::path(Utf8ToWidePaths(utf8));
#else
    return std::filesystem::path(utf8);
#endif
}

static std::mutex g_data_dir_mtx;
static std::string g_data_dir_cached;

std::string RealAppDataDirUtf8NoCreate() {
#ifdef _WIN32
    return WideToUtf8Paths((std::filesystem::path(ResolveLocalAppDataWide()) / L"GABCORD").wstring());
#else
    return ResolveLinuxDataDir();
#endif
}

namespace {
// Mesmo caminho? (sem diferença de maiúsculas no Windows, com / ou \, com ou sem barra no fim)
std::wstring NormalizedForCompare(const std::string& utf8) {
    std::error_code ec;
    std::filesystem::path p = PathFromUtf8(utf8);
    std::filesystem::path abs = std::filesystem::weakly_canonical(p, ec);
    if (ec || abs.empty()) abs = std::filesystem::absolute(p, ec);
    std::wstring s = (ec || abs.empty() ? p : abs).lexically_normal().wstring();
    for (auto& ch : s) {
        if (ch == L'/') ch = L'\\';
#ifdef _WIN32
        ch = static_cast<wchar_t>(towlower(ch));
#endif
    }
    while (!s.empty() && s.back() == L'\\') s.pop_back();
    return s;
}

bool IsInsideRealAppData(const std::string& utf8_path) {
    if (utf8_path.empty()) return false;
    const std::wstring real = NormalizedForCompare(RealAppDataDirUtf8NoCreate());
    const std::wstring p = NormalizedForCompare(utf8_path);
    if (real.empty() || p.size() < real.size() || p.compare(0, real.size(), real) != 0) return false;
    return p.size() == real.size() || p[real.size()] == L'\\';
}

// Pasta só deste processo, para quando um teste não definiu a dele
std::string TestModeFallbackDir() {
    std::error_code ec;
#ifdef _WIN32
    const auto pid = static_cast<unsigned long>(GetCurrentProcessId());
#else
    const auto pid = static_cast<unsigned long>(getpid());
#endif
    std::filesystem::path d = std::filesystem::temp_directory_path(ec) / ("gabcord_teste_dados_" + std::to_string(pid));
    std::filesystem::create_directories(d, ec);
#ifdef _WIN32
    return WideToUtf8Paths(d.wstring());
#else
    return d.string();
#endif
}
} // namespace

bool RefuseRealUserDataInTestMode(const std::string& utf8_path) {
    if (!TestModeActive() || !IsInsideRealAppData(utf8_path)) return false;
    TestModeState().real_data_refused.fetch_add(1);
    return true;
}

void SetAppDataDirForTests(const std::string& utf8_dir) {
    std::lock_guard<std::mutex> lk(g_data_dir_mtx);
    if (TestModeActive() && IsInsideRealAppData(utf8_dir)) { // nem por engano um teste aponta para a pasta de verdade
        TestModeState().real_data_refused.fetch_add(1);
        g_data_dir_cached.clear();
        return;
    }
    EnsureDir(PathFromUtf8(utf8_dir));
    g_data_dir_cached = utf8_dir;
}

std::string GetAppDataDirUtf8() {
    std::string& cached = g_data_dir_cached;
    std::lock_guard<std::mutex> lk(g_data_dir_mtx);
    if (!cached.empty()) return cached;
    if (TestModeActive()) { // modo de teste sem pasta definida: nunca a de quem usa o PC
        TestModeState().real_data_refused.fetch_add(1);
        return TestModeFallbackDir(); // sem guardar: um SetAppDataDirForTests depois ainda vale
    }

#ifdef _WIN32
    std::filesystem::path base(ResolveLocalAppDataWide());
    std::filesystem::path dir = EnsureDir(base / L"GABCORD");
    cached = WideToUtf8Paths(dir.wstring());
#else
    std::filesystem::path dir = EnsureDir(std::filesystem::path(ResolveLinuxDataDir()));
    cached = dir.string();
#endif
    return cached;
}

std::string GetClientConfigPath() {
#ifdef _WIN32
    std::filesystem::path p = PathFromUtf8(GetAppDataDirUtf8()) / L"client.json";
    return WideToUtf8Paths(p.wstring());
#else
    return (PathFromUtf8(GetAppDataDirUtf8()) / "client.json").string();
#endif
}

std::string GetAuthConfigPath() {
#ifdef _WIN32
    std::filesystem::path p = PathFromUtf8(GetAppDataDirUtf8()) / L"auth_config.json";
    return WideToUtf8Paths(p.wstring());
#else
    return (PathFromUtf8(GetAppDataDirUtf8()) / "auth_config.json").string();
#endif
}

std::string GetServerStatePath() {
#ifdef _WIN32
    std::filesystem::path p = PathFromUtf8(GetAppDataDirUtf8()) / L"server_state.json";
    return WideToUtf8Paths(p.wstring());
#else
    return (PathFromUtf8(GetAppDataDirUtf8()) / "server_state.json").string();
#endif
}

std::string GetAccountsPath() {
#ifdef _WIN32
    std::filesystem::path p = PathFromUtf8(GetAppDataDirUtf8()) / L"accounts.json";
    return WideToUtf8Paths(p.wstring());
#else
    return (PathFromUtf8(GetAppDataDirUtf8()) / "accounts.json").string();
#endif
}

std::string GetAvatarCachePath() {
#ifdef _WIN32
    std::filesystem::path dir = EnsureDir(PathFromUtf8(GetAppDataDirUtf8()) / L"media");
    return WideToUtf8Paths((dir / L"avatar.dat").wstring());
#else
    std::filesystem::path dir = EnsureDir(PathFromUtf8(GetAppDataDirUtf8()) / "media");
    return (dir / "avatar.dat").string();
#endif
}

std::string GetBannerCachePath() {
#ifdef _WIN32
    std::filesystem::path dir = EnsureDir(PathFromUtf8(GetAppDataDirUtf8()) / L"media");
    return WideToUtf8Paths((dir / L"banner.dat").wstring());
#else
    std::filesystem::path dir = EnsureDir(PathFromUtf8(GetAppDataDirUtf8()) / "media");
    return (dir / "banner.dat").string();
#endif
}

std::string GetAccountMediaDirUtf8() {
#ifdef _WIN32
    std::filesystem::path dir = EnsureDir(PathFromUtf8(GetAppDataDirUtf8()) / L"media" / L"contas");
    return WideToUtf8Paths(dir.wstring());
#else
    std::filesystem::path dir = EnsureDir(PathFromUtf8(GetAppDataDirUtf8()) / "media" / "contas");
    return dir.string();
#endif
}

std::string GetServerFilesDirUtf8() {
#ifdef _WIN32
    std::filesystem::path dir = EnsureDir(PathFromUtf8(GetAppDataDirUtf8()) / L"server_files");
    return WideToUtf8Paths(dir.wstring());
#else
    std::filesystem::path dir = EnsureDir(PathFromUtf8(GetAppDataDirUtf8()) / "server_files");
    return dir.string();
#endif
}

std::string GetDownloadsDirUtf8() {
#ifdef _WIN32
    std::filesystem::path dir = EnsureDir(PathFromUtf8(GetAppDataDirUtf8()) / L"downloads");
    return WideToUtf8Paths(dir.wstring());
#else
    std::filesystem::path dir = EnsureDir(PathFromUtf8(GetAppDataDirUtf8()) / "downloads");
    return dir.string();
#endif
}

std::string GetPastedDirUtf8() {
    const std::filesystem::path dir = EnsureDir(PathFromUtf8(GetAppDataDirUtf8()) / "colados");
#ifdef _WIN32
    const std::string out = WideToUtf8Paths(dir.wstring());
#else
    const std::string out = dir.string();
#endif
    static std::once_flag once;
    std::call_once(once, [&] { RemoveOldFiles(out, std::chrono::hours(24 * 7)); });
    return out;
}

std::string NewFileInDirUtf8(const std::string& utf8_dir, const std::string& stem, const std::string& ext) {
    const std::filesystem::path dir = PathFromUtf8(utf8_dir);
    std::filesystem::path p;
    for (int n = 1; n <= 1000; ++n) {
        p = dir / PathFromUtf8(stem + (n == 1 ? std::string{} : "_" + std::to_string(n)) + ext);
        std::error_code ec;
        if (!std::filesystem::exists(p, ec) && !ec) break;
    }
#ifdef _WIN32
    return WideToUtf8Paths(p.wstring());
#else
    return p.string();
#endif
}

size_t RemoveOldFiles(const std::string& utf8_dir, std::chrono::hours max_age) {
    std::error_code ec;
    size_t n = 0;
    const auto limit = std::filesystem::file_time_type::clock::now() - max_age;
    std::filesystem::directory_iterator it(PathFromUtf8(utf8_dir), ec), end;
    while (!ec && it != end) {
        const std::filesystem::path p = it->path();
        std::error_code e;
        const bool old = it->is_regular_file(e) && !e && it->last_write_time(e) < limit && !e;
        it.increment(ec);
        if (old && std::filesystem::remove(p, e)) ++n;
    }
    return n;
}

std::string GetAppLogPath() {
#ifdef _WIN32
    std::filesystem::path p = PathFromUtf8(GetAppDataDirUtf8()) / L"gabcord.log";
    return WideToUtf8Paths(p.wstring());
#else
    return (PathFromUtf8(GetAppDataDirUtf8()) / "gabcord.log").string();
#endif
}

void AppendAppLog(const std::string& line) {
    if (line.empty()) return;
    static std::mutex log_mtx;
    std::lock_guard<std::mutex> lk(log_mtx);
    try {
        std::filesystem::path p = PathFromUtf8(GetAppLogPath());
        std::error_code ec;
        auto sz = std::filesystem::file_size(p, ec);
        if (!ec && sz > 256u * 1024u) {
            // Rotaciona uma vez para manter o uso de disco limitado
            std::filesystem::path old_p = p;
            old_p += ".prev";
            std::filesystem::remove(old_p, ec);
            std::filesystem::rename(p, old_p, ec);
        }
        char ts[64];
#ifdef _WIN32
        SYSTEMTIME st{};
        GetLocalTime(&st);
        std::snprintf(ts, sizeof(ts), "[%04u-%02u-%02u %02u:%02u:%02u.%03u] ",
                      st.wYear, st.wMonth, st.wDay, st.wHour, st.wMinute, st.wSecond, st.wMilliseconds);
#else
        auto now = std::chrono::system_clock::now();
        auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(now.time_since_epoch()).count() % 1000;
        std::time_t tt = std::chrono::system_clock::to_time_t(now);
        std::tm lt{};
        localtime_r(&tt, &lt);
        std::snprintf(ts, sizeof(ts), "[%04d-%02d-%02d %02d:%02d:%02d.%03d] ",
                      lt.tm_year + 1900, lt.tm_mon + 1, lt.tm_mday,
                      lt.tm_hour, lt.tm_min, lt.tm_sec, static_cast<int>(ms < 0 ? 0 : ms));
#endif
        std::ofstream out(p, std::ios::binary | std::ios::app);
        if (out.is_open()) {
            out.write(ts, static_cast<std::streamsize>(std::strlen(ts)));
            out.write(line.data(), static_cast<std::streamsize>(line.size()));
            out.put('\n');
        }
    } catch (...) {
    }
}

std::string TruncateUtf8(const std::string& s, size_t max_bytes) {
    size_t cut = std::min(s.size(), max_bytes);
    if (cut < s.size()) {
        // Volta até o começo do caractere que ficaria partido
        while (cut > 0 && (static_cast<unsigned char>(s[cut]) & 0xC0u) == 0x80u) --cut;
    } else if (cut > 0) {
        // Texto inteiro cabe: ainda assim tira um caractere incompleto no fim (vindo de um corte antigo)
        size_t start = cut - 1;
        while (start > 0 && (static_cast<unsigned char>(s[start]) & 0xC0u) == 0x80u && cut - start < 4) --start;
        const unsigned char lead = static_cast<unsigned char>(s[start]);
        const size_t need = lead >= 0xF0u ? 4u : lead >= 0xE0u ? 3u : lead >= 0xC0u ? 2u : 1u;
        if (lead >= 0x80u && cut - start < need) cut = start;
    }
    return s.substr(0, cut);
}

std::string SanitizeAttachmentFilename(const std::string& raw) {
    std::string base = raw;
    size_t slash = base.find_last_of("/\\");
    if (slash != std::string::npos) {
        base = base.substr(slash + 1);
    }
    std::string out;
    out.reserve(base.size());
    for (size_t i = 0; i < base.size(); ++i) {
        const unsigned char c = static_cast<unsigned char>(base[i]);
        // Marcas invisíveis que invertem a escrita (U+200E/F, U+202A-E, U+2066-9): no Explorer "fotogpj.exe" aparecia
        // como "fotoexe.jpg"
        if (c == 0xE2 && i + 2 < base.size()) {
            const unsigned char c1 = static_cast<unsigned char>(base[i + 1]), c2 = static_cast<unsigned char>(base[i + 2]);
            if ((c1 == 0x80 && (c2 == 0x8E || c2 == 0x8F || (c2 >= 0xAA && c2 <= 0xAE))) || (c1 == 0x81 && c2 >= 0xA6 && c2 <= 0xA9)) {
                i += 2;
                continue;
            }
        }
        // U+061C (marca de letra árabe) também vira a ordem do texto
        if (c == 0xD8 && i + 1 < base.size() && static_cast<unsigned char>(base[i + 1]) == 0x9C) {
            ++i;
            continue;
        }
        if (c < 32 || c == '<' || c == '>' || c == ':' || c == '"' ||
            c == '/' || c == '\\' || c == '|' || c == '?' || c == '*') {
            out.push_back('_');
        } else {
            out.push_back(static_cast<char>(c));
        }
    }
    while (!out.empty() && (out.front() == ' ' || out.front() == '.')) out.erase(out.begin());
    while (!out.empty() && (out.back() == ' ' || out.back() == '.')) out.pop_back();
    if (out.size() > 180) {
        size_t dot = out.rfind('.');
        if (dot != std::string::npos && dot > 0 && out.size() - dot <= 16) {
            std::string ext = out.substr(dot);
            out = TruncateUtf8(out.substr(0, out.size() - ext.size()), 180 - ext.size()) + ext;
        } else {
            out = TruncateUtf8(out, 180);
        }
    }
    if (out.empty()) out = "arquivo.bin";
    // Nomes que o Windows reserva para aparelhos ("con.txt", "aux.cfg"): o Windows 10 não deixa criar o arquivo
    std::string stem = out.substr(0, out.find('.'));
    for (char& ch : stem) ch = static_cast<char>(std::tolower(static_cast<unsigned char>(ch)));
    while (!stem.empty() && stem.back() == ' ') stem.pop_back();
    const bool port_prefix = stem.size() >= 4 && (stem.rfind("com", 0) == 0 || stem.rfind("lpt", 0) == 0);
    // COM1-9/LPT1-9 e também COM¹ COM² COM³ (o Windows reserva os números sobrescritos)
    const bool port = port_prefix && ((stem.size() == 4 && stem[3] >= '1' && stem[3] <= '9') ||
                                      stem == stem.substr(0, 3) + "\xC2\xB9" || stem == stem.substr(0, 3) + "\xC2\xB2" ||
                                      stem == stem.substr(0, 3) + "\xC2\xB3");
    if (port || stem == "con" || stem == "prn" || stem == "aux" || stem == "nul" || stem == "conin$" || stem == "conout$") {
        out.insert(out.begin(), '_');
    }
    return out;
}

bool IsProgramFilename(const std::string& filename) {
    std::string name = filename;
    while (!name.empty() && (name.back() == ' ' || name.back() == '.')) name.pop_back(); // o Windows ignora
    const size_t dot = name.rfind('.');
    if (dot == std::string::npos) return false;
    std::string ext = name.substr(dot + 1);
    for (char& ch : ext) ch = static_cast<char>(std::tolower(static_cast<unsigned char>(ch)));
    static const char* const kExts[] = {"exe", "com", "scr", "pif", "bat", "cmd", "msi", "msp", "msix", "appx", "ps1", "vbs", "vbe", "js", "jse",
                                        "wsf", "wsh", "hta", "lnk", "url", "reg", "cpl", "jar", "chm", "msc", "dll", "scf", "inf", "application",
                                        "iso", "img", "vhd", "vhdx",
                                        // Também rodam código ao abrir com dois cliques no Windows
                                        "psm1", "psd1", "ps1xml", "ps2", "psc1", "vb", "ws", "wsc", "sct", "shb", "shs", "gadget",
                                        "msh", "msh1", "msh2", "mshxml", "appref-ms", "settingcontent-ms", "library-ms",
                                        "searchconnector-ms", "diagcab", "appinstaller", "xll", "mst", "jnlp", "website"};
    return std::any_of(std::begin(kExts), std::end(kExts), [&](const char* e) { return ext == e; });
}

void MarkFileFromInternet(const std::string& utf8_path) {
#ifdef _WIN32
    const std::wstring ads = PathFromUtf8(utf8_path).wstring() + L":Zone.Identifier";
    HANDLE h = CreateFileW(ads.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE) return;
    static const char kZone[] = "[ZoneTransfer]\r\nZoneId=3\r\n";
    DWORD wrote = 0;
    WriteFile(h, kZone, static_cast<DWORD>(sizeof(kZone) - 1), &wrote, nullptr);
    CloseHandle(h);
#else
    (void)utf8_path;
#endif
}

std::string FormatHumanBytes(uint64_t bytes) {
    char buf[48];
    const double d = static_cast<double>(bytes);
    if (bytes < 1024ULL) {
        std::snprintf(buf, sizeof(buf), "%llu B", static_cast<unsigned long long>(bytes));
    } else if (bytes < 1024ULL * 1024ULL) {
        std::snprintf(buf, sizeof(buf), "%.1f KB", d / 1024.0);
    } else if (bytes < 1024ULL * 1024ULL * 1024ULL) {
        std::snprintf(buf, sizeof(buf), "%.1f MB", d / (1024.0 * 1024.0));
    } else {
        std::snprintf(buf, sizeof(buf), "%.2f GB", d / (1024.0 * 1024.0 * 1024.0));
    }
    return buf;
}

bool WriteFileAtomicUtf8(const std::string& utf8_path, const void* data, size_t len, [[maybe_unused]] bool durable) {
    if (RefuseRealUserDataInTestMode(utf8_path)) return false;
    if (utf8_path.empty()) return false;
    std::filesystem::path dst = PathFromUtf8(utf8_path);
    if (dst.has_parent_path()) {
        std::error_code ec;
        std::filesystem::create_directories(dst.parent_path(), ec);
    }
    // Nome temporário único (processo + contador): duas gravações ao mesmo tempo nunca usam o mesmo .tmp
    static std::atomic<uint32_t> s_tmp_counter{0};
    std::filesystem::path tmp = dst;
#ifdef _WIN32
    const unsigned long pid = static_cast<unsigned long>(GetCurrentProcessId());
#else
    const unsigned long pid = static_cast<unsigned long>(::getpid());
#endif
    tmp += ".tmp" + std::to_string(pid) + "_" + std::to_string(++s_tmp_counter);
#ifdef _WIN32
    {
        std::ofstream out(tmp, std::ios::binary | std::ios::trunc);
        if (!out.is_open()) return false;
        if (len > 0 && data) {
            out.write(static_cast<const char*>(data), static_cast<std::streamsize>(len));
        }
        out.flush();
        if (!out.good()) {
            out.close();
            std::error_code ec;
            std::filesystem::remove(tmp, ec);
            return false;
        }
    }
    if (durable) {
        // Sem isto a troca de nome pode chegar ao disco antes do conteúdo: queda de energia deixava o arquivo zerado
        HANDLE h = CreateFileW(tmp.c_str(), GENERIC_WRITE, FILE_SHARE_READ, nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
        if (h != INVALID_HANDLE_VALUE) {
            FlushFileBuffers(h);
            CloseHandle(h);
        }
    }
#else
    {
        // Grava, fsync e só então troca: depois de uma queda de energia o arquivo nunca fica vazio/pela metade
        const int fd = ::open(tmp.c_str(), O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0644);
        if (fd < 0) return false;
        const char* p = static_cast<const char*>(data);
        size_t off = 0;
        bool ok = true;
        while (ok && data && off < len) {
            const ssize_t w = ::write(fd, p + off, len - off);
            if (w > 0) off += static_cast<size_t>(w);
            else if (w < 0 && errno == EINTR) continue;
            else ok = false;
        }
        if (ok && ::fsync(fd) != 0) ok = false;
        if (::close(fd) != 0) ok = false;
        if (!ok) {
            ::unlink(tmp.c_str());
            return false;
        }
    }
#endif
#ifdef _WIN32
    // Duas trocas do mesmo arquivo ao mesmo tempo: o Windows recusa uma delas. Dentro do app uma espera a outra
    static std::mutex s_swap_mtx[16];
    std::lock_guard<std::mutex> swap_lk(s_swap_mtx[std::hash<std::wstring>{}(dst.native()) % 16]);
    // Antivírus/indexador (ou outro programa) pode segurar o destino por instantes: tenta de novo antes de desistir
    for (int attempt = 0; attempt < 5; ++attempt) {
        if (MoveFileExW(tmp.c_str(), dst.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) return true;
        const DWORD err = GetLastError();
        if (err != ERROR_ACCESS_DENIED && err != ERROR_SHARING_VIOLATION && err != ERROR_LOCK_VIOLATION) break;
        Sleep(20);
    }
    DeleteFileW(tmp.c_str());
    return false;
#else
    if (std::rename(tmp.c_str(), dst.c_str()) != 0) {
        ::unlink(tmp.c_str());
        return false;
    }
    // fsync da pasta para a troca de nome também sobreviver a uma queda de energia
    const std::filesystem::path dir = dst.has_parent_path() ? dst.parent_path() : std::filesystem::path(".");
    const int dfd = ::open(dir.c_str(), O_RDONLY | O_CLOEXEC);
    if (dfd >= 0) {
        ::fsync(dfd);
        ::close(dfd);
    }
    return true;
#endif
}

bool WriteFileAtomicUtf8(const std::string& utf8_path, const std::string& data) {
    return WriteFileAtomicUtf8(utf8_path, data.data(), data.size());
}

bool DeleteFileUtf8(const std::string& utf8_path) {
    if (utf8_path.empty()) return false;
    std::filesystem::path p = PathFromUtf8(utf8_path);
#ifdef _WIN32
    return DeleteFileW(p.c_str()) != FALSE;
#else
    return ::unlink(p.c_str()) == 0;
#endif
}

} // namespace velox
