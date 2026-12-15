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

} // namespace

// Chamado pelo main dos testes; devolve quantas falhas teve
int RunNucleoTests() {
    std::printf("\n=== Núcleo do cliente e rede: versões, protocolo, config e cache ===\n");
    g_nuc_failures = 0;
    TestUpdateVersionString();
    return g_nuc_failures;
}
