#pragma once
// Trava de "abrir coisa fora do app" (navegador, Explorer, arquivo, atualizador, login do Google).
// O gabcord_tests.exe liga a trava no começo do main(): nenhum teste consegue abrir janela ou programa de verdade
// no PC de quem roda (um clique simulado num link do chat de exemplo abria o navegador do dono).
// Com a trava ligada, cada tentativa só conta e guarda o último alvo, para o teste conferir.
#include <atomic>
#include <cstdint>
#include <cstdlib>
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

// ---------------------------------------------------------------------------------------------------------------
// Modo de teste. O gabcord_tests.exe liga no começo do main(), junto da trava de cima, e põe GABCORD_MODO_TESTE=1
// no ambiente: todo processo que ele cria (os filhos do medidor, dos testes de queda, do servidor de teste) já
// nasce com o modo ligado, sem depender de chamar nada. Com ele ligado, em qualquer cliente desse processo:
//   - o servidor oficial é recusado (o endereço resolvido é comparado, então nome, convite ou lista da nuvem que
//     levem a ele também param), e
//   - a pasta de dados de verdade de quem usa o PC (%LOCALAPPDATA%\GABCORD: client.json, conta salva, log) não é
//     lida nem gravada: sem pasta de teste definida, os dados vão para uma pasta temporária só do processo.
// Não há como desligar: um teste de uma versão inicial do medidor chegou a conectar no servidor oficial.
// ---------------------------------------------------------------------------------------------------------------
struct TestModeGuard {
    std::atomic<int> on{-1}; // -1 = ainda não olhou o ambiente
    std::atomic<uint32_t> official_refused{0};
    std::atomic<uint32_t> real_data_refused{0};
};

inline TestModeGuard& TestModeState() {
    static TestModeGuard g;
    return g;
}

inline constexpr const char* kTestModeEnvVar = "GABCORD_MODO_TESTE";

inline void EnterTestModeForTests() {
#ifdef _WIN32
    _putenv_s(kTestModeEnvVar, "1"); // vale para este processo e é herdado pelos filhos
#else
    setenv(kTestModeEnvVar, "1", 1);
#endif
    TestModeState().on.store(1);
}

inline bool TestModeActive() {
    auto& g = TestModeState();
    int v = g.on.load(std::memory_order_relaxed);
    if (v < 0) {
        const char* e = std::getenv(kTestModeEnvVar);
        v = (e && *e && *e != '0') ? 1 : 0;
        int esperado = -1;
        if (!g.on.compare_exchange_strong(esperado, v)) v = esperado;
    }
    return v == 1;
}

inline uint32_t RefusedOfficialServerCount() { return TestModeState().official_refused.load(); }
inline uint32_t RefusedRealUserDataCount() { return TestModeState().real_data_refused.load(); }

} // namespace velox
