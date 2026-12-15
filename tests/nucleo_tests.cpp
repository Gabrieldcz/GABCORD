// Testes das correções do núcleo do cliente e da rede (versões, protocolo, config, cache).
// Rodam junto com a suíte toda ou sozinhos com --nucleo-only. Nenhum deles fala com a internet.

#include "common/app_version.hpp"
#include "common/protocol.hpp"

#include <nlohmann/json.hpp>

#include <cstdio>
#include <string>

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

} // namespace

// Chamado pelo main dos testes; devolve quantas falhas teve
int RunNucleoTests() {
    std::printf("\n=== Núcleo do cliente e rede: versões, protocolo, config e cache ===\n");
    g_nuc_failures = 0;
    TestUpdateVersionString();
    TestCompareVersionsHuge();
    TestPeerInfoUtf8Cut();
    return g_nuc_failures;
}
