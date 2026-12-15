#pragma once

// Versão do GABCORD e comparação de versões (usada pela atualização automática)

#include <cstdlib>
#include <string>

namespace velox {

inline constexpr const char* kGabcordVersion = "1.9.1";

// Único lugar de onde o app aceita baixar atualização (release oficial no GitHub)
inline constexpr const char* kOfficialUpdateUrlPrefix = "https://github.com/Gabrieldcz/GABCORD/releases/download/";

// <0 se a<b, 0 se iguais, >0 se a>b ("1.10.0" > "1.9.3"); versão vazia conta como a mais antiga
inline int CompareVersions(const std::string& a, const std::string& b) {
    size_t ia = 0, ib = 0;
    for (int part = 0; part < 4; ++part) {
        // Trava em 1 bilhão: um número enorme vindo da rede estourava o long (comportamento indefinido)
        long va = 0, vb = 0;
        while (ia < a.size() && a[ia] >= '0' && a[ia] <= '9') {
            if (va < 1000000000L) va = va * 10 + (a[ia] - '0');
            ++ia;
        }
        while (ib < b.size() && b[ib] >= '0' && b[ib] <= '9') {
            if (vb < 1000000000L) vb = vb * 10 + (b[ib] - '0');
            ++ib;
        }
        if (va != vb) return va < vb ? -1 : 1;
        if (ia < a.size() && a[ia] == '.') ++ia;
        if (ib < b.size() && b[ib] == '.') ++ib;
    }
    return 0;
}

// Versão só com dígitos e pontos ("1.9.0"): ela vira parte do nome do arquivo baixado, então não pode
// trazer barra, ".." nem outros caracteres de caminho
inline bool IsPlainVersionString(const std::string& v) {
    if (v.empty() || v.size() > 23 || v[0] < '0' || v[0] > '9' || v.back() == '.') return false;
    for (size_t i = 0; i < v.size(); ++i) {
        const char c = v[i];
        if (c == '.') {
            if (v[i - 1] == '.') return false;
        } else if (c < '0' || c > '9') {
            return false;
        }
    }
    return true;
}

inline bool IsSha256Hex(const std::string& s) {
    if (s.size() != 64) return false;
    for (char c : s) {
        if (!((c >= '0' && c <= '9') || (c >= 'a' && c <= 'f'))) return false;
    }
    return true;
}

} // namespace velox
