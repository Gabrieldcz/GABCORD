#pragma once
// Trava de "abrir coisa fora do app" (navegador, Explorer, arquivo, atualizador, login do Google).
// O gabcord_tests.exe liga a trava no começo do main(): nenhum teste consegue abrir janela ou programa de verdade
// no PC de quem roda (um clique simulado num link do chat de exemplo abria o navegador do dono).
// Com a trava ligada, cada tentativa só conta e guarda o último alvo, para o teste conferir.
#include <atomic>
#include <cstdint>
#include <mutex>
#include <string>

namespace velox {

struct ExternalLaunchGuard {
    std::atomic<bool> blocked{false};
    std::atomic<uint32_t> attempts{0};
    std::mutex mtx;
    std::string last_target;
};

inline ExternalLaunchGuard& ExternalLaunchState() {
    static ExternalLaunchGuard g;
    return g;
}

inline void BlockExternalLaunchesForTests(bool on) { ExternalLaunchState().blocked.store(on); }
inline bool ExternalLaunchesBlocked() { return ExternalLaunchState().blocked.load(); }
inline uint32_t BlockedExternalLaunchCount() { return ExternalLaunchState().attempts.load(); }
inline std::string LastBlockedExternalLaunch() {
    auto& g = ExternalLaunchState();
    std::lock_guard<std::mutex> lk(g.mtx);
    return g.last_target;
}

// Chame logo antes de ShellExecute/CreateProcess. false = modo de teste: não abra nada (a tentativa foi contada)
inline bool AllowExternalLaunch(const std::string& target) {
    auto& g = ExternalLaunchState();
    if (!g.blocked.load()) return true;
    {
        std::lock_guard<std::mutex> lk(g.mtx);
        g.last_target = target.substr(0, 512);
    }
    g.attempts.fetch_add(1);
    return false;
}

} // namespace velox
