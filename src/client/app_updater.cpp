#include "client/app_updater.hpp"
#include "common/app_version.hpp"
#include "common/auth_crypto.hpp"

#include <windows.h>
#include <winhttp.h>

#include <cstdint>
#include <vector>

namespace velox {

namespace {

std::wstring Utf8ToWide(const std::string& s) {
    if (s.empty()) return {};
    int n = MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), nullptr, 0);
    std::wstring w(static_cast<size_t>(n > 0 ? n : 0), L'\0');
    if (n > 0) MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), w.data(), n);
    return w;
}

std::wstring CurrentExePath() {
    std::wstring buf(32768, L'\0');
    DWORD n = GetModuleFileNameW(nullptr, buf.data(), static_cast<DWORD>(buf.size()));
    buf.resize(n);
    return buf;
}

constexpr uint64_t kMaxUpdateBytes = 96ull * 1024ull * 1024ull;

} // namespace

bool DownloadVerifiedUpdate(const std::string& url, const std::string& expected_sha256,
                            const std::string& dest_path_utf8, std::atomic<int>& progress_pct,
                            std::string& err) {
    progress_pct.store(0);
    if (url.rfind(kOfficialUpdateUrlPrefix, 0) != 0 || !IsSha256Hex(expected_sha256)) {
        err = "Endereço de atualização não oficial.";
        return false;
    }
    std::wstring wurl = Utf8ToWide(url);
    URL_COMPONENTS uc{};
    uc.dwStructSize = sizeof(uc);
    wchar_t host[256]{};
    wchar_t path[2048]{};
    uc.lpszHostName = host;
    uc.dwHostNameLength = 255;
    uc.lpszUrlPath = path;
    uc.dwUrlPathLength = 2047;
    if (!WinHttpCrackUrl(wurl.c_str(), 0, 0, &uc) || uc.nScheme != INTERNET_SCHEME_HTTPS) {
        err = "Endereço de atualização inválido.";
        return false;
    }

    HINTERNET ses = WinHttpOpen(L"GABCORD-Updater/1.0", WINHTTP_ACCESS_TYPE_AUTOMATIC_PROXY,
                                WINHTTP_NO_PROXY_NAME, WINHTTP_NO_PROXY_BYPASS, 0);
    if (!ses) { err = "Falha ao iniciar o download."; return false; }
    WinHttpSetTimeouts(ses, 10000, 10000, 20000, 30000);
    // Segue os redirecionamentos do GitHub, mas nunca de HTTPS para HTTP
    DWORD redir = WINHTTP_OPTION_REDIRECT_POLICY_DISALLOW_HTTPS_TO_HTTP;
    WinHttpSetOption(ses, WINHTTP_OPTION_REDIRECT_POLICY, &redir, sizeof(redir));
    HINTERNET con = WinHttpConnect(ses, host, uc.nPort, 0);
    HINTERNET req = con ? WinHttpOpenRequest(con, L"GET", path, nullptr, WINHTTP_NO_REFERER,
                                             WINHTTP_DEFAULT_ACCEPT_TYPES, WINHTTP_FLAG_SECURE) : nullptr;
    auto close_all = [&]() {
        if (req) WinHttpCloseHandle(req);
        if (con) WinHttpCloseHandle(con);
        WinHttpCloseHandle(ses);
    };
    if (!req || !WinHttpSendRequest(req, WINHTTP_NO_ADDITIONAL_HEADERS, 0, WINHTTP_NO_REQUEST_DATA, 0, 0, 0) ||
        !WinHttpReceiveResponse(req, nullptr)) {
        err = "Sem conexão com o GitHub para baixar a atualização.";
        close_all();
        return false;
    }
    DWORD status = 0, ssz = sizeof(status);
    WinHttpQueryHeaders(req, WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER, WINHTTP_HEADER_NAME_BY_INDEX,
                        &status, &ssz, WINHTTP_NO_HEADER_INDEX);
    if (status != 200) {
        err = "O GitHub respondeu " + std::to_string(status) + " ao baixar a atualização.";
        close_all();
        return false;
    }
    wchar_t lenbuf[32]{};
    DWORD lsz = sizeof(lenbuf);
    uint64_t total = 0;
    if (WinHttpQueryHeaders(req, WINHTTP_QUERY_CONTENT_LENGTH, WINHTTP_HEADER_NAME_BY_INDEX, lenbuf, &lsz,
                            WINHTTP_NO_HEADER_INDEX)) {
        total = _wcstoui64(lenbuf, nullptr, 10);
    }
    if (total > kMaxUpdateBytes) { err = "Arquivo de atualização grande demais."; close_all(); return false; }

    const std::wstring wdest = Utf8ToWide(dest_path_utf8);
    const std::wstring wtmp = wdest + L".part";
    HANDLE fh = CreateFileW(wtmp.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (fh == INVALID_HANDLE_VALUE) { err = "Não foi possível salvar a atualização."; close_all(); return false; }

    StreamingSha256 sha;
    sha.Init();
    std::vector<uint8_t> buf(256 * 1024);
    uint64_t got = 0;
    bool ok = true;
    for (;;) {
        DWORD rn = 0;
        if (!WinHttpReadData(req, buf.data(), static_cast<DWORD>(buf.size()), &rn)) { ok = false; break; }
        if (rn == 0) break;
        got += rn;
        if (got > kMaxUpdateBytes) { ok = false; break; }
        sha.Update(buf.data(), rn);
        DWORD wn = 0;
        if (!WriteFile(fh, buf.data(), rn, &wn, nullptr) || wn != rn) { ok = false; break; }
        if (total > 0) progress_pct.store(static_cast<int>(got * 99 / total));
    }
    CloseHandle(fh);
    close_all();
    std::string got_sha;
    if (!ok || !sha.FinalHex(got_sha)) {
        DeleteFileW(wtmp.c_str());
        err = "O download da atualização foi interrompido.";
        return false;
    }
    if (got_sha != expected_sha256) {
        DeleteFileW(wtmp.c_str());
        err = "A atualização baixada não confere (SHA-256 diferente) e foi descartada.";
        return false;
    }
    if (!MoveFileExW(wtmp.c_str(), wdest.c_str(), MOVEFILE_REPLACE_EXISTING)) {
        DeleteFileW(wtmp.c_str());
        err = "Não foi possível preparar a atualização.";
        return false;
    }
    progress_pct.store(100);
    return true;
}

bool InstallUpdateAndRelaunch(const std::string& new_exe_utf8, std::string& err) {
    const std::wstring cur = CurrentExePath();
    if (cur.empty()) { err = "Não achei o GABCORD.exe atual."; return false; }
    const std::wstring old = cur + L".old";
    const std::wstring neu = Utf8ToWide(new_exe_utf8);
    DeleteFileW(old.c_str());
    // O Windows deixa renomear o exe em uso; o novo entra no mesmo lugar (atalhos continuam funcionando)
    if (!MoveFileExW(cur.c_str(), old.c_str(), MOVEFILE_REPLACE_EXISTING)) {
        err = "Sem permissão para trocar o GABCORD.exe nesta pasta.";
        return false;
    }
    if (!MoveFileExW(neu.c_str(), cur.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_COPY_ALLOWED)) {
        MoveFileExW(old.c_str(), cur.c_str(), MOVEFILE_REPLACE_EXISTING);
        err = "Não foi possível colocar a versão nova no lugar.";
        return false;
    }
    std::wstring cmd = L"\"" + cur + L"\" --gabcord-updated=" + std::to_wstring(GetCurrentProcessId());
    STARTUPINFOW si{};
    si.cb = sizeof(si);
    PROCESS_INFORMATION pi{};
    if (!CreateProcessW(cur.c_str(), cmd.data(), nullptr, nullptr, FALSE, 0, nullptr, nullptr, &si, &pi)) {
        MoveFileExW(cur.c_str(), neu.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_COPY_ALLOWED);
        MoveFileExW(old.c_str(), cur.c_str(), MOVEFILE_REPLACE_EXISTING);
        err = "Não foi possível abrir a versão nova.";
        return false;
    }
    CloseHandle(pi.hThread);
    CloseHandle(pi.hProcess);
    return true;
}

void FinishPendingUpdateOnStartup() {
    const wchar_t* cl = GetCommandLineW();
    const wchar_t* tag = cl ? wcsstr(cl, L"--gabcord-updated=") : nullptr;
    if (tag) {
        DWORD pid = static_cast<DWORD>(wcstoul(tag + 18, nullptr, 10));
        if (pid != 0 && pid != GetCurrentProcessId()) {
            HANDLE h = OpenProcess(SYNCHRONIZE, FALSE, pid);
            if (h) {
                WaitForSingleObject(h, 20000);
                CloseHandle(h);
            }
        }
    }
    const std::wstring old = CurrentExePath() + L".old";
    for (int i = 0; i < 10; ++i) {
        if (GetFileAttributesW(old.c_str()) == INVALID_FILE_ATTRIBUTES) break;
        if (DeleteFileW(old.c_str())) break;
        Sleep(200);
    }
}

} // namespace velox
