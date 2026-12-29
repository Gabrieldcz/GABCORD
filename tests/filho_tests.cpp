// Testes que precisam de um processo só para eles: fechar o app à força, trocar o próprio exe, trocar a pasta de dados.
// Cada um abre este mesmo executável com uma opção --filho-...; a pasta é sempre uma nova dentro da temporária.

#include "rede_teste.hpp"

#include "client/app_updater.hpp"
#include "client/client_config.hpp"
#include "client/client_extras_config.hpp"
#include "common/app_paths.hpp"
#include "common/external_launch.hpp"

#include <windows.h>

#include <algorithm>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <string>
#include <vector>

using namespace velox;
namespace fs = std::filesystem;

namespace {

int g_filho_failures = 0;

#define FCHECK(cond, msg) do { \
    if (!(cond)) { \
        std::fprintf(stderr, "  [FAIL] %s (line %d)\n", msg, __LINE__); \
        ++g_filho_failures; \
    } else { \
        std::printf("  [PASS] %s\n", msg); \
    } \
} while (0)

std::string U8(const fs::path& p) {
    const auto u = p.u8string();
    return std::string(u.begin(), u.end());
}

fs::path EsteExe() {
    wchar_t exe[MAX_PATH]{};
    GetModuleFileNameW(nullptr, exe, MAX_PATH);
    return exe;
}

// Roda e espera; -1 = não abriu ou não terminou
int RodaFilho(const fs::path& exe, const std::wstring& args, DWORD prazo_ms) {
    std::wstring cmd = L"\"" + exe.wstring() + L"\" " + args;
    STARTUPINFOW si{};
    si.cb = sizeof(si);
    PROCESS_INFORMATION pi{};
    if (!CreateProcessW(exe.c_str(), cmd.data(), nullptr, nullptr, TRUE, 0, nullptr, nullptr, &si, &pi)) return -1;
    DWORD rc = static_cast<DWORD>(-1);
    if (WaitForSingleObject(pi.hProcess, prazo_ms) == WAIT_OBJECT_0) GetExitCodeProcess(pi.hProcess, &rc);
    else TerminateProcess(pi.hProcess, 99);
    CloseHandle(pi.hThread);
    CloseHandle(pi.hProcess);
    return static_cast<int>(rc);
}

struct PastaTemp {
    explicit PastaTemp(const char* nome) : p(fs::temp_directory_path() / (std::string(nome) + "-" + std::to_string(GetCurrentProcessId()))) {
        fs::create_directories(p);
    }
    ~PastaTemp() {
        std::error_code ec;
        for (int i = 0; i < 20 && fs::exists(p, ec); ++i, Sleep(100)) fs::remove_all(p, ec);
    }
    fs::path p;
};

// ---------------------------------------------------------------------------
// Desligar o PC: o Windows avisa e pode matar o processo logo depois
// ---------------------------------------------------------------------------

int FilhoDesliga(const std::string& dados) {
    SetAppDataDirForTests(dados);
    WinsockGuard wsa;
    auto* c = new ClientCore; // nunca destruído: quem grava tem que ser só o aviso de desligamento
    RedeTeste::ConfigCarregada(*c);
    c->SetUiThread();
    std::thread([c] { RedeTeste::Edita(*c, [](ClientConfig& cfg) { cfg.username = "Ana"; }); }).join(); // ainda na fila
    c->UpdateExtras([](ExtrasConfig& e) { e.streamer_mode = true; }, false);
    c->SaveAllNow();
    TerminateProcess(GetCurrentProcess(), 7);
    return 0;
}

void TestShutdownSavesEverything() {
    PastaTemp dir("gabcord-desliga");
    const int rc = RodaFilho(EsteExe(), L"--filho-desliga \"" + dir.p.wstring() + L"\"", 30000);
    ClientConfig cfg;
    ExtrasConfig ex;
    const bool leu = cfg.Load(U8(dir.p / "client.json")) && ex.Load(U8(dir.p / "recursos.json"));
    FCHECK(rc == 7 && leu && cfg.username == "Ana" && ex.streamer_mode,
           "Desligar o PC: o que mudou por último já está no disco quando o Windows mata o app");
}

// ---------------------------------------------------------------------------
// Atualização: o conteúdo chega ao disco antes do nome (queda de energia)
// ---------------------------------------------------------------------------

std::vector<std::wstring> g_passos;
void* g_flush_original = nullptr;
void* g_move_original = nullptr;

std::wstring SoNome(const std::wstring& p) { return fs::path(p).filename().wstring(); }

BOOL WINAPI AnotaFlush(HANDLE h) {
    wchar_t nome[MAX_PATH]{};
    GetFinalPathNameByHandleW(h, nome, MAX_PATH, FILE_NAME_NORMALIZED);
    g_passos.push_back(L"disco " + SoNome(nome));
    return reinterpret_cast<decltype(&FlushFileBuffers)>(g_flush_original)(h);
}
BOOL WINAPI AnotaMove(LPCWSTR de, LPCWSTR para, DWORD flags) {
    g_passos.push_back(SoNome(de) + L" > " + SoNome(para) + ((flags & MOVEFILE_WRITE_THROUGH) ? L" garantido" : L""));
    return reinterpret_cast<decltype(&MoveFileExW)>(g_move_original)(de, para, flags);
}

// Desvia uma função do Windows importada por este exe (só neste processo)
bool Desvia(const char* funcao, void* nova, void*& original) {
    auto* base = reinterpret_cast<uint8_t*>(GetModuleHandleW(nullptr));
    const auto* nt = reinterpret_cast<IMAGE_NT_HEADERS*>(base + reinterpret_cast<IMAGE_DOS_HEADER*>(base)->e_lfanew);
    const DWORD rva = nt->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_IMPORT].VirtualAddress;
    for (auto* d = reinterpret_cast<IMAGE_IMPORT_DESCRIPTOR*>(base + rva); d->Name != 0; ++d) {
        auto* nomes = reinterpret_cast<IMAGE_THUNK_DATA*>(base + d->OriginalFirstThunk);
        auto* end = reinterpret_cast<IMAGE_THUNK_DATA*>(base + d->FirstThunk);
        for (; nomes->u1.AddressOfData != 0; ++nomes, ++end) {
            if (IMAGE_SNAP_BY_ORDINAL(nomes->u1.Ordinal)) continue;
            const auto* n = reinterpret_cast<IMAGE_IMPORT_BY_NAME*>(base + nomes->u1.AddressOfData);
            if (std::string(reinterpret_cast<const char*>(n->Name)) != funcao) continue;
            DWORD antes = 0;
            VirtualProtect(end, sizeof(*end), PAGE_READWRITE, &antes);
            original = reinterpret_cast<void*>(end->u1.Function);
            end->u1.Function = reinterpret_cast<ULONGLONG>(nova);
            VirtualProtect(end, sizeof(*end), antes, &antes);
            return true;
        }
    }
    return false;
}

// Faz o papel do app se atualizando: grava o "download", confere, troca o próprio exe e abre a versão nova
int FilhoAtualiza() {
    // Único teste que abre programa de propósito: a "versão nova" é a cópia deste exe de teste numa pasta temporária
    // (ela liga a trava de novo no main dela). Nada do PC de quem roda é aberto
    BlockExternalLaunchesForTests(false);
    const fs::path dir = EsteExe().parent_path();
    std::string sha, err;
    if (!Desvia("FlushFileBuffers", reinterpret_cast<void*>(&AnotaFlush), g_flush_original) ||
        !Desvia("MoveFileExW", reinterpret_cast<void*>(&AnotaMove), g_move_original) ||
        !Sha256OfFile((dir / "origem.bin").wstring(), sha)) {
        return 1;
    }
    UpdateFile f;
    if (!f.Open(U8(dir / "baixado.exe"), err)) return 2;
    std::ifstream in(dir / "origem.bin", std::ios::binary);
    std::vector<char> b(256 * 1024);
    while (in.read(b.data(), static_cast<std::streamsize>(b.size())), in.gcount() > 0) {
        if (!f.Write(b.data(), static_cast<size_t>(in.gcount()), err)) return 3;
    }
    in.close();
    if (!f.Commit(sha, err)) return 4;
    const bool ok = InstallUpdateAndRelaunch(U8(dir / "baixado.exe"), err);
    std::ofstream passos(dir / "passos.txt", std::ios::binary);
    for (const auto& p : g_passos) passos << U8(fs::path(p)) << '\n';
    return ok ? 0 : 5;
}

void TestUpdateReachesDiskFirst() {
    PastaTemp dir("gabcord-atualiza");
    const fs::path exe = dir.p / "app.exe";
    fs::copy_file(EsteExe(), exe);
    fs::copy_file(EsteExe(), dir.p / "origem.bin");
    { std::ofstream o(dir.p / "origem.bin", std::ios::binary | std::ios::app); o << "versao nova"; }
    std::string sha_nova, sha_exe;
    Sha256OfFile((dir.p / "origem.bin").wstring(), sha_nova);

    const int rc = RodaFilho(exe, L"--filho-atualiza", 60000);
    std::error_code ec;
    for (int i = 0; i < 200 && !fs::exists(dir.p / "abriu.txt", ec); ++i) Sleep(100);
    Sha256OfFile(exe.wstring(), sha_exe);
    FCHECK(rc == 0 && sha_exe == sha_nova && fs::exists(dir.p / "abriu.txt") && !fs::exists(dir.p / "app.exe.old") &&
               !fs::exists(dir.p / "baixado.exe"),
           "Atualizador: troca o exe em uso, abre a versão nova e ela apaga a antiga");

    std::vector<std::string> passos;
    std::ifstream f(dir.p / "passos.txt");
    for (std::string l; std::getline(f, l);) passos.push_back(l);
    const std::vector<std::string> esperado = {"disco baixado.exe.part", "baixado.exe.part > baixado.exe", "app.exe > app.exe.old",
                                               "baixado.exe > app.exe garantido"};
    if (passos != esperado) for (const auto& p : passos) std::printf("  passo: %s\n", p.c_str());
    FCHECK(passos == esperado, "Atualizador: o conteúdo é garantido no disco antes de o arquivo ganhar o nome (queda de energia)");

    UpdateFile ruim;
    std::string err;
    const std::string dest = U8(dir.p / "ruim.exe");
    const bool gravou = ruim.Open(dest, err) && ruim.Write("zeros", 5, err);
    FCHECK(gravou && !ruim.Commit(std::string(64, 'a'), err) && !fs::exists(dir.p / "ruim.exe") && !fs::exists(dir.p / "ruim.exe.part"),
           "Atualizador: download que não confere é descartado sem ganhar o nome");
    {
        UpdateFile largado;
        largado.Open(dest, err);
        largado.Write("meio", 4, err);
    }
    FCHECK(!fs::exists(dir.p / "ruim.exe") && !fs::exists(dir.p / "ruim.exe.part"), "Atualizador: download interrompido não deixa lixo");
}

} // namespace

// -1 = não é comigo
int RunFilhoArgs(int argc, char** argv) {
    const std::string a = argc >= 2 ? argv[1] : "";
    if (a.rfind("--gabcord-updated=", 0) == 0) { // aberto como a versão nova pelo teste do atualizador
        FinishPendingUpdateOnStartup();
        std::ofstream(EsteExe().parent_path() / "abriu.txt") << "ok";
        return 0;
    }
    if (a == "--filho-atualiza") return FilhoAtualiza();
    if (a == "--filho-desliga" && argc >= 3) return FilhoDesliga(U8(fs::path(argv[2])));
    return -1;
}

int RunFilhoTests() {
    std::printf("\n=== Processos à parte: desligar o PC, atualização, interface ===\n");
    std::fflush(stdout);
    g_filho_failures = 0;
    TestShutdownSavesEverything();
    TestUpdateReachesDiskFirst();
    FCHECK(RodaFilho(EsteExe(), L"--ui-testes", 150000) == 0, "Interface: testes da tela (--ui-testes)");
    FCHECK(RodaFilho(EsteExe(), L"--ui-dia 10", 240000) == 0, "Dia de uso: 3 voltas com servidor, dois clientes e a janela (--ui-dia)");
    return g_filho_failures;
}
