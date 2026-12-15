// Testes das correções do núcleo do cliente e da rede (versões, protocolo, config, cache).
// Rodam junto com a suíte toda ou sozinhos com --nucleo-only. Nenhum deles fala com a internet.

#include "common/app_version.hpp"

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

} // namespace

// Chamado pelo main dos testes; devolve quantas falhas teve
int RunNucleoTests() {
    std::printf("\n=== Núcleo do cliente e rede: versões, protocolo, config e cache ===\n");
    g_nuc_failures = 0;
    TestUpdateVersionString();
    TestCompareVersionsHuge();
    return g_nuc_failures;
}
