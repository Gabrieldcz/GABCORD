#include "client/app_updater.hpp"
#include "common/app_version.hpp"
#include "common/auth_crypto.hpp"
#include "common/external_launch.hpp"

#include <windows.h>
#include <shellapi.h>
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

// Antivírus/indexador costumam segurar o exe recém-baixado por instantes: tenta de novo antes de desistir
bool MoveWithRetry(const std::wstring& from, const std::wstring& to, DWORD flags, DWORD* last_err = nullptr) {
    DWORD err = 0;
    for (int attempt = 0; attempt < 5; ++attempt) {
        if (MoveFileExW(from.c_str(), to.c_str(), flags)) return true;
        err = GetLastError();
        if (err != ERROR_ACCESS_DENIED && err != ERROR_SHARING_VIOLATION && err != ERROR_LOCK_VIOLATION) break;
        Sleep(300);
    }
    if (last_err) *last_err = err;
    return false;
}

std::string NetErrorText(DWORD e) {
    switch (e) {
        case ERROR_WINHTTP_NAME_NOT_RESOLVED:
            return "Sem internet (não achei o GitHub). Confira a conexão e tente de novo.";
        case ERROR_WINHTTP_CANNOT_CONNECT:
        case ERROR_WINHTTP_CONNECTION_ERROR:
            return "Não consegui conectar ao GitHub para baixar a atualização (firewall ou rede bloqueando?).";
        case ERROR_WINHTTP_TIMEOUT:
            return "O GitHub demorou demais para responder. Tente de novo.";
        case ERROR_WINHTTP_SECURE_FAILURE:
            return "A conexão segura com o GitHub falhou (antivírus ou proxy interceptando HTTPS?).";
        case ERROR_WINHTTP_OPERATION_CANCELLED:
            return "Atualização cancelada.";
        default:
            return "Falha de rede ao baixar a atualização (erro " + std::to_string(e) + ").";
    }
}

// Troca o exe como administrador por um cmd escondido (UAC). O processo atual espera terminar e
// abre a versão nova normalmente, então o GABCORD não passa a rodar como administrador.
bool ElevatedSwap(const std::wstring& cur, const std::wstring& old, const std::wstring& neu, std::string& err) {
    // cmd /c "move /y "cur" "old" && (move /y "neu" "cur" || move /y "old" "cur")"
    std::wstring params = L"/c \"move /y \"" + cur + L"\" \"" + old + L"\" && (move /y \"" + neu + L"\" \"" + cur +
                          L"\" || move /y \"" + old + L"\" \"" + cur + L"\")\"";
    if (!AllowExternalLaunch("cmd.exe (troca do exe)")) {
        err = "Modo de teste: a troca do exe não roda.";
        return false;
    }
    SHELLEXECUTEINFOW sei{};
    sei.cbSize = sizeof(sei);
    sei.fMask = SEE_MASK_NOCLOSEPROCESS | SEE_MASK_NO_CONSOLE | SEE_MASK_FLAG_NO_UI;
    sei.lpVerb = L"runas";
    sei.lpFile = L"cmd.exe";
    sei.lpParameters = params.c_str();
    sei.nShow = SW_HIDE;
    if (!ShellExecuteExW(&sei) || !sei.hProcess) {
        if (GetLastError() == ERROR_CANCELLED) {
            err = "A pasta do GABCORD precisa de permissão de administrador para atualizar e o pedido foi recusado. "
                  "Clique em Tentar de novo e aceite o aviso do Windows, ou baixe pelo site.";
        } else {
            err = "Sem permissão para trocar o GABCORD.exe nesta pasta. Baixe pelo site ou mova o GABCORD para outra pasta.";
        }
        return false;
    }
    WaitForSingleObject(sei.hProcess, 60000);
    CloseHandle(sei.hProcess);
    // Deu certo se o antigo virou .old e o novo saiu da pasta de download
    if (GetFileAttributesW(old.c_str()) != INVALID_FILE_ATTRIBUTES &&
        GetFileAttributesW(neu.c_str()) == INVALID_FILE_ATTRIBUTES &&
        GetFileAttributesW(cur.c_str()) != INVALID_FILE_ATTRIBUTES) {
        return true;
    }
    err = "A troca do GABCORD.exe como administrador não terminou. Feche o app e baixe pelo site.";
    return false;
}

} // namespace

void UpdateDownloadCancel::Cancel() {
    std::lock_guard<std::mutex> lk(mtx_);
    cancelled_.store(true, std::memory_order_release);
    if (req_) {
        // Fechar a requisição de outra thread é o jeito documentado de abortar uma leitura síncrona do WinHTTP
        WinHttpCloseHandle(static_cast<HINTERNET>(req_));
        req_ = nullptr;
    }
}

bool UpdateDownloadCancel::Attach(void* request_handle) {
    std::lock_guard<std::mutex> lk(mtx_);
    if (cancelled_.load(std::memory_order_acquire)) return false;
    req_ = request_handle;
    return true;
}

bool UpdateDownloadCancel::Detach() {
    std::lock_guard<std::mutex> lk(mtx_);
    const bool still_ours = (req_ != nullptr);
    req_ = nullptr;
    return still_ours;
}

bool Sha256OfFile(const std::wstring& path, std::string& out_hex) {
    HANDLE fh = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING,
                            FILE_ATTRIBUTE_NORMAL | FILE_FLAG_SEQUENTIAL_SCAN, nullptr);
    if (fh == INVALID_HANDLE_VALUE) return false;
    StreamingSha256 sha;
    sha.Init();
    std::vector<uint8_t> buf(256 * 1024);
    bool ok = true;
    uint64_t total = 0;
    for (;;) {
        DWORD rn = 0;
        if (!ReadFile(fh, buf.data(), static_cast<DWORD>(buf.size()), &rn, nullptr)) { ok = false; break; }
        if (rn == 0) break;
        total += rn;
        if (total > kMaxUpdateBytes) { ok = false; break; }
        sha.Update(buf.data(), rn);
    }
    CloseHandle(fh);
    return ok && sha.FinalHex(out_hex);
}

bool UpdateFile::Open(const std::string& dest_utf8, std::string& err) {
    Discard();
    dest_ = Utf8ToWide(dest_utf8);
    part_ = dest_ + L".part";
    sha_.Init();
    HANDLE h = CreateFileW(part_.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h != INVALID_HANDLE_VALUE) {
        file_ = h;
        return true;
    }
    const DWORD e = GetLastError();
    part_.clear();
    err = (e == ERROR_DISK_FULL) ? "Disco cheio: libere espaço para baixar a atualização."
                                 : "Não foi possível salvar a atualização na pasta de dados do GABCORD (erro " +
                                       std::to_string(e) + ").";
    return false;
}

bool UpdateFile::Write(const void* data, size_t len, std::string& err) {
    DWORD wn = 0;
    if (file_ && WriteFile(file_, data, static_cast<DWORD>(len), &wn, nullptr) && wn == len) {
        sha_.Update(static_cast<const uint8_t*>(data), len);
        return true;
    }
    err = (GetLastError() == ERROR_DISK_FULL) ? "Disco cheio: libere espaço para baixar a atualização."
                                              : "Falha ao gravar a atualização no disco.";
    return false;
}

bool UpdateFile::Commit(const std::string& expected_sha256, std::string& err) {
    std::string sha;
    if (!file_ || !sha_.FinalHex(sha)) {
        err = "O download da atualização foi interrompido.";
    } else if (sha != expected_sha256) {
        err = "A atualização baixada não confere (SHA-256 diferente) e foi descartada.";
    } else if (!FlushFileBuffers(file_)) {
        err = "Falha ao gravar a atualização no disco.";
    } else {
        CloseHandle(file_);
        file_ = nullptr;
        if (MoveWithRetry(part_, dest_, MOVEFILE_REPLACE_EXISTING)) {
            part_.clear();
            return true;
        }
        err = "Não foi possível preparar a atualização (o antivírus pode estar segurando o arquivo).";
    }
    Discard();
    return false;
}

void UpdateFile::Discard() {
    if (file_) CloseHandle(file_);
    file_ = nullptr;
    if (!part_.empty()) DeleteFileW(part_.c_str());
    part_.clear();
}

bool DownloadVerifiedUpdate(const std::string& url, const std::string& expected_sha256,
                            const std::string& dest_path_utf8, std::atomic<int>& progress_pct,
                            std::string& err, UpdateDownloadCancel* cancel) {
    progress_pct.store(0);
    if (url.rfind(kOfficialUpdateUrlPrefix, 0) != 0 || !IsSha256Hex(expected_sha256)) {
        err = "Endereço de atualização não oficial.";
        return false;
    }
    {
        // Já baixado e conferido numa tentativa anterior: não baixa de novo
        std::string have;
        if (Sha256OfFile(Utf8ToWide(dest_path_utf8), have) && have == expected_sha256) {
            progress_pct.store(100);
            return true;
        }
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
    if (req && cancel && !cancel->Attach(req)) {
        WinHttpCloseHandle(req);
        req = nullptr;
    }
    auto close_all = [&]() {
        // Se o Cancel já fechou a requisição, não fecha de novo
        if (req && (!cancel || cancel->Detach())) WinHttpCloseHandle(req);
        req = nullptr;
        if (con) WinHttpCloseHandle(con);
        WinHttpCloseHandle(ses);
    };
    auto cancelled = [&]() { return cancel && cancel->Cancelled(); };
    if (!req || !WinHttpSendRequest(req, WINHTTP_NO_ADDITIONAL_HEADERS, 0, WINHTTP_NO_REQUEST_DATA, 0, 0, 0) ||
        !WinHttpReceiveResponse(req, nullptr)) {
        const DWORD e = GetLastError();
        err = cancelled() ? "Atualização cancelada." : (req ? NetErrorText(e) : "Falha ao iniciar o download.");
        close_all();
        return false;
    }
    DWORD status = 0, ssz = sizeof(status);
    WinHttpQueryHeaders(req, WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER, WINHTTP_HEADER_NAME_BY_INDEX,
                        &status, &ssz, WINHTTP_NO_HEADER_INDEX);
    if (status != 200) {
        err = (status == 404) ? "O arquivo da versão nova ainda não está no GitHub. Tente de novo em alguns minutos."
                              : "O GitHub respondeu " + std::to_string(status) + " ao baixar a atualização.";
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

    UpdateFile file;
    bool ok = file.Open(dest_path_utf8, err);
    std::vector<uint8_t> buf(256 * 1024);
    uint64_t got = 0;
    while (ok) {
        if (cancelled()) { ok = false; err = "Atualização cancelada."; break; }
        DWORD rn = 0;
        if (!WinHttpReadData(req, buf.data(), static_cast<DWORD>(buf.size()), &rn)) {
            ok = false;
            err = cancelled() ? "Atualização cancelada."
                              : "A conexão caiu no meio do download da atualização. Tente de novo.";
            break;
        }
        if (rn == 0) break;
        got += rn;
        if (got > kMaxUpdateBytes) { ok = false; err = "Arquivo de atualização grande demais."; break; }
        ok = file.Write(buf.data(), rn, err);
        if (total > 0) progress_pct.store(static_cast<int>(got * 99 / total));
    }
    close_all();
    if (ok && total > 0 && got != total) { ok = false; err = "O download da atualização veio incompleto. Tente de novo."; }
    if (!ok || !file.Commit(expected_sha256, err)) return false;
    progress_pct.store(100);
    return true;
}

bool InstallUpdateAndRelaunch(const std::string& new_exe_utf8, std::string& err) {
    const std::wstring cur = CurrentExePath();
    if (cur.empty()) { err = "Não achei o GABCORD.exe atual."; return false; }
    const std::wstring old = cur + L".old";
    const std::wstring neu = Utf8ToWide(new_exe_utf8);
    if (GetFileAttributesW(neu.c_str()) == INVALID_FILE_ATTRIBUTES) {
        err = "O arquivo da atualização sumiu (antivírus?). Clique em Tentar de novo.";
        return false;
    }
    DeleteFileW(old.c_str());
    // O Windows deixa renomear o exe em uso; o novo entra no mesmo lugar (atalhos continuam funcionando)
    DWORD move_err = 0;
    if (!MoveWithRetry(cur, old, MOVEFILE_REPLACE_EXISTING, &move_err)) {
        if (move_err == ERROR_ACCESS_DENIED || move_err == ERROR_PRIVILEGE_NOT_HELD) {
            // Pasta protegida (ex.: Arquivos de Programas): pede ao Windows para trocar como administrador
            if (!ElevatedSwap(cur, old, neu, err)) return false;
        } else {
            err = "Não foi possível trocar o GABCORD.exe (erro " + std::to_string(move_err) + "). Feche outras cópias do app e tente de novo.";
            return false;
        }
    } else if (!MoveWithRetry(neu, cur, MOVEFILE_REPLACE_EXISTING | MOVEFILE_COPY_ALLOWED | MOVEFILE_WRITE_THROUGH, &move_err)) {
        MoveWithRetry(old, cur, MOVEFILE_REPLACE_EXISTING);
        err = (move_err == ERROR_DISK_FULL) ? "Disco cheio: não coube a versão nova na pasta do GABCORD."
                                            : "Não foi possível colocar a versão nova no lugar (erro " + std::to_string(move_err) + ").";
        return false;
    }
    std::wstring cmd = L"\"" + cur + L"\" --gabcord-updated=" + std::to_wstring(GetCurrentProcessId());
    STARTUPINFOW si{};
    si.cb = sizeof(si);
    PROCESS_INFORMATION pi{};
    if (!AllowExternalLaunch("versão nova do GABCORD") ||
        !CreateProcessW(cur.c_str(), cmd.data(), nullptr, nullptr, FALSE, 0, nullptr, nullptr, &si, &pi)) {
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
