#include "common/chat_extras.hpp"

#include <nlohmann/json.hpp>

#include <algorithm>
#include <cctype>
#include <unordered_set>

namespace velox {

namespace {

std::string LowerAscii(std::string s) {
    for (char& c : s) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return s;
}

std::string TrimSpaces(const std::string& s) {
    size_t a = 0, b = s.size();
    while (a < b && std::isspace(static_cast<unsigned char>(s[a]))) ++a;
    while (b > a && std::isspace(static_cast<unsigned char>(s[b - 1]))) --b;
    return s.substr(a, b - a);
}

// Tamanho da sequência UTF-8 válida que começa em s[i] (0 = inválida)
size_t Utf8SeqLen(const std::string& s, size_t i) {
    const unsigned char c = static_cast<unsigned char>(s[i]);
    size_t n = 0;
    if (c < 0x80) return 1;
    if ((c & 0xE0) == 0xC0 && c >= 0xC2) n = 2;
    else if ((c & 0xF0) == 0xE0) n = 3;
    else if ((c & 0xF8) == 0xF0 && c <= 0xF4) n = 4;
    else return 0;
    if (i + n > s.size()) return 0;
    for (size_t k = 1; k < n; ++k) {
        if ((static_cast<unsigned char>(s[i + k]) & 0xC0) != 0x80) return 0;
    }
    return n;
}

// Corta em até max_bytes sem partir um caractere UTF-8 no meio
std::string CutUtf8(const std::string& s, size_t max_bytes) {
    if (s.size() <= max_bytes) return s;
    size_t i = 0;
    while (i < s.size()) {
        const size_t n = std::max<size_t>(1, Utf8SeqLen(s, i));
        if (i + n > max_bytes) break;
        i += n;
    }
    return s.substr(0, i);
}

std::string OneLine(std::string s) {
    for (char& c : s) {
        if (c == '\r' || c == '\n' || c == '\t') c = ' ';
    }
    return s;
}

} // namespace

// ---------------------------------------------------------------------------
// Menções
// ---------------------------------------------------------------------------

bool IsMentionNameByte(unsigned char c) {
    return std::isalnum(c) || c == '_' || c == '-' || c >= 0x80;
}

bool ContainsMentionWord(const std::string& content, const std::string& name) {
    if (name.empty() || content.size() < name.size() + 1) return false;
    const std::string low = LowerAscii(content);
    const std::string needle = "@" + LowerAscii(name);
    size_t pos = 0;
    while ((pos = low.find(needle, pos)) != std::string::npos) {
        const bool start_ok = (pos == 0) || !IsMentionNameByte(static_cast<unsigned char>(low[pos - 1]));
        const size_t end = pos + needle.size();
        bool end_ok = true;
        if (end < low.size()) {
            const unsigned char c = static_cast<unsigned char>(low[end]);
            if (c == '.') {
                // "@gab." no fim da frase é menção; "@gab.silva" é outro nome
                end_ok = (end + 1 >= low.size()) || !IsMentionNameByte(static_cast<unsigned char>(low[end + 1]));
            } else {
                end_ok = !IsMentionNameByte(c);
            }
        }
        if (start_ok && end_ok) return true;
        pos = end;
    }
    return false;
}

bool MessageMentionsSelf(const std::string& content, const std::string& handle, const std::string& username) {
    if (content.find('@') == std::string::npos) return false;
    return ContainsMentionWord(content, "everyone") || ContainsMentionWord(content, "here") ||
           ContainsMentionWord(content, handle) || ContainsMentionWord(content, username);
}

size_t MentionTokenLength(const std::string& text, size_t at) {
    if (at >= text.size() || text[at] != '@') return 0;
    if (at > 0 && IsMentionNameByte(static_cast<unsigned char>(text[at - 1]))) return 0;
    size_t e = at + 1;
    while (e < text.size()) {
        const unsigned char c = static_cast<unsigned char>(text[e]);
        if (IsMentionNameByte(c)) {
            ++e;
        } else if (c == '.' && e + 1 < text.size() && IsMentionNameByte(static_cast<unsigned char>(text[e + 1]))) {
            ++e; // "@gab.silva" continua; "@gab." para antes do ponto
        } else {
            break;
        }
    }
    return e > at + 1 ? e - at : 0;
}

bool FindTrailingMentionQuery(const std::string& text, size_t& out_at) {
    const size_t at = text.rfind('@');
    if (at == std::string::npos) return false;
    if (at > 0 && !std::isspace(static_cast<unsigned char>(text[at - 1]))) return false;
    for (size_t i = at + 1; i < text.size(); ++i) {
        if (std::isspace(static_cast<unsigned char>(text[i]))) return false;
    }
    out_at = at;
    return true;
}

bool FindMentionQueryAt(const std::string& text, size_t cursor, size_t& out_at, size_t& out_end) {
    cursor = std::min(cursor, text.size());
    size_t at = cursor;
    while (at > 0 && text[at - 1] != '@') {
        --at;
        if (std::isspace(static_cast<unsigned char>(text[at]))) return false;
    }
    if (at == 0) return false;
    --at;
    if (at > 0 && IsMentionNameByte(static_cast<unsigned char>(text[at - 1]))) return false; // e-mail
    out_at = at;
    out_end = std::max(cursor, at + MentionTokenLength(text, at));
    return true;
}

std::vector<MentionCandidate> FilterMentions(const std::vector<MentionCandidate>& people, const std::string& query, size_t max) {
    const std::string q = FoldSearchText(query);
    std::vector<std::pair<int, const MentionCandidate*>> found;
    std::vector<std::string> seen;
    for (const auto& p : people) {
        if (p.token.empty()) continue;
        const std::string tok = FoldSearchText(p.token);
        if (std::find(seen.begin(), seen.end(), tok) != seen.end()) continue;
        const std::string name = FoldSearchText(p.name);
        int rank = 0;
        if (!q.empty() && tok.compare(0, q.size(), q) != 0 && name.compare(0, q.size(), q) != 0) {
            if (name.find(" " + q) != std::string::npos) rank = 1; // começo do sobrenome
            else if (tok.find(q) != std::string::npos || name.find(q) != std::string::npos) rank = 2;
            else continue;
        }
        seen.push_back(tok);
        found.push_back({rank * 2 + (p.online ? 0 : 1), &p});
    }
    std::stable_sort(found.begin(), found.end(), [](const auto& a, const auto& b) { return a.first < b.first; });
    std::vector<MentionCandidate> out;
    for (const auto& f : found) {
        if (out.size() >= max) break;
        out.push_back(*f.second);
    }
    return out;
}

// ---------------------------------------------------------------------------
// Enquete
// ---------------------------------------------------------------------------

bool ParsePollCommand(const std::string& content, PollSpec& out, std::string& out_error) {
    out = PollSpec{};
    out_error.clear();
    const std::string t = TrimSpaces(content);
    static const std::string kCmd = "/enquete";
    if (t.size() < kCmd.size() || LowerAscii(t.substr(0, kCmd.size())) != kCmd) return false;
    if (t.size() > kCmd.size() && !std::isspace(static_cast<unsigned char>(t[kCmd.size()]))) return false;
    const std::string rest = OneLine(t.substr(kCmd.size()));

    std::vector<std::string> parts;
    size_t a = 0;
    while (true) {
        const size_t b = rest.find('|', a);
        parts.push_back(TrimSpaces(rest.substr(a, b == std::string::npos ? std::string::npos : b - a)));
        if (b == std::string::npos) break;
        a = b + 1;
    }
    const char* kUso = "Use /enquete Pergunta | opção 1 | opção 2 (até 10 opções).";
    if (parts.empty() || parts[0].empty()) { out_error = kUso; return true; }
    out.question = parts[0];
    for (size_t i = 1; i < parts.size(); ++i) {
        if (!parts[i].empty()) out.options.push_back(parts[i]);
    }
    if (out.question.size() > kPollMaxQuestionBytes) { out_error = "A pergunta pode ter até 200 caracteres."; return true; }
    if (out.options.size() < 2) { out_error = std::string("A enquete precisa de pelo menos 2 opções. ") + kUso; return true; }
    if (out.options.size() > kPollMaxOptions) { out_error = "A enquete pode ter no máximo 10 opções."; return true; }
    for (const auto& o : out.options) {
        if (o.size() > kPollMaxOptionBytes) { out_error = "Cada opção pode ter até 80 caracteres."; return true; }
    }
    return true;
}

bool IsPollMessage(const std::string& content) {
    // Chamada para cada mensagem a cada quadro: sai sem alocar nada quando não começa com "/"
    size_t i = 0;
    while (i < content.size() && std::isspace(static_cast<unsigned char>(content[i]))) ++i;
    if (i >= content.size() || content[i] != '/') return false;
    PollSpec ps;
    std::string err;
    return ParsePollCommand(content, ps, err) && err.empty();
}

std::string PollVoteKey(size_t option_index) {
    return "poll:" + std::to_string(option_index);
}

int PollOptionFromKey(const std::string& key) {
    if (key.size() < 6 || key.size() > 7 || key.compare(0, 5, "poll:") != 0) return -1;
    int v = 0;
    for (size_t i = 5; i < key.size(); ++i) {
        if (!std::isdigit(static_cast<unsigned char>(key[i]))) return -1;
        v = v * 10 + (key[i] - '0');
    }
    return (v >= 0 && static_cast<size_t>(v) < kPollMaxOptions) ? v : -1;
}

// ---------------------------------------------------------------------------
// Spoiler
// ---------------------------------------------------------------------------

std::vector<SpoilerPart> SplitSpoilers(const std::string& line) {
    std::vector<SpoilerPart> out;
    size_t pos = 0;
    std::string plain;
    while (pos < line.size()) {
        const size_t open = line.find("||", pos);
        if (open == std::string::npos) break;
        const size_t close = line.find("||", open + 2);
        if (close == std::string::npos) break;
        if (close == open + 2) { // "||||" não é spoiler
            plain += line.substr(pos, close + 2 - pos);
            pos = close + 2;
            continue;
        }
        plain += line.substr(pos, open - pos);
        if (!plain.empty()) { out.push_back({false, plain}); plain.clear(); }
        out.push_back({true, line.substr(open + 2, close - open - 2)});
        pos = close + 2;
    }
    plain += line.substr(std::min(pos, line.size()));
    if (!plain.empty()) out.push_back({false, plain});
    return out;
}

bool HasSpoiler(const std::string& text) {
    const size_t a = text.find("||");
    if (a == std::string::npos) return false;
    const size_t b = text.find("||", a + 2);
    return b != std::string::npos && b > a + 2;
}

std::string MaskSpoilers(const std::string& text) {
    if (!HasSpoiler(text)) return text;
    std::string out;
    for (const auto& p : SplitSpoilers(text)) out += p.spoiler ? std::string("[spoiler]") : p.text;
    return out;
}

// ---------------------------------------------------------------------------
// Links
// ---------------------------------------------------------------------------

bool FindChatLink(const std::string& text, size_t pos, size_t& out_begin, size_t& out_end) {
    static const char* const kSchemes[] = {"https://", "http://", "gabcord://"};
    while (pos < text.size()) {
        // O link que começa primeiro (antes pegava sempre um https:// mesmo com um http:// antes dele)
        size_t best = std::string::npos;
        for (const char* sc : kSchemes) best = std::min(best, text.find(sc, pos));
        if (best == std::string::npos) return false;
        size_t end = best;
        while (end < text.size()) {
            const unsigned char c = static_cast<unsigned char>(text[end]);
            if (std::isspace(c) || c == '"' || c == '<' || c == '>' || c == '|' || c == '`') break;
            ++end;
        }
        pos = end;
        // Pontuação de fim de frase (ou marcador de formatação) não faz parte do link; ")" só sai se não tiver "("
        // aberto no link
        while (end > best) {
            const char b = text[end - 1];
            const auto from = text.begin() + static_cast<std::ptrdiff_t>(best), to = text.begin() + static_cast<std::ptrdiff_t>(end);
            if (b == '.' || b == ',' || b == ';' || b == ':' || b == '!' || b == '?' || b == '\'' || b == '*') {
                --end;
            } else if (b == ')' && std::count(from, to, '(') < std::count(from, to, ')')) {
                --end;
            } else if (b == '~' && end - best >= 2 && text[end - 2] == '~') {
                end -= 2;
            } else {
                break;
            }
        }
        const size_t sep = text.find("://", best);
        if (end <= sep + 5) continue; // só "https://" ou quase nada depois
        out_begin = best;
        out_end = end;
        return true;
    }
    return false;
}

std::string UpperUtf8(const std::string& utf8) {
    std::string out = utf8;
    for (size_t i = 0; i < out.size(); ++i) {
        const unsigned char c = static_cast<unsigned char>(out[i]);
        if (c >= 'a' && c <= 'z') {
            out[i] = static_cast<char>(c - 32);
        } else if (c == 0xC3 && i + 1 < out.size()) { // à..þ, menos o ÷
            const unsigned char d = static_cast<unsigned char>(out[++i]);
            if (d >= 0xA0 && d <= 0xBE && d != 0xB7) out[i] = static_cast<char>(d - 32);
        }
    }
    return out;
}

bool IsTextFilename(const std::string& filename) {
    const size_t dot = filename.rfind('.');
    if (dot == std::string::npos) return false;
    const std::string ext = FoldSearchText(filename.substr(dot + 1));
    for (const char* e : {"txt", "log", "cfg", "ini", "md", "json", "csv", "xml", "yml", "yaml", "toml", "properties", "srt", "lua", "py", "cpp",
                          "hpp", "c", "h", "java", "css", "sql"}) {
        if (ext == e) return true;
    }
    return false;
}

std::string TextFilePreview(const std::string& bytes, size_t max_lines, size_t max_bytes, bool& cut) {
    cut = false;
    const auto at = [&](size_t i) { return static_cast<unsigned char>(bytes[i]); };
    const auto put = [](std::string& s, uint32_t cp) {
        if (cp < 0x80) s.push_back(static_cast<char>(cp));
        else if (cp < 0x800) { s.push_back(static_cast<char>(0xC0 | (cp >> 6))); s.push_back(static_cast<char>(0x80 | (cp & 63))); }
        else if (cp < 0x10000) {
            s.push_back(static_cast<char>(0xE0 | (cp >> 12))); s.push_back(static_cast<char>(0x80 | ((cp >> 6) & 63))); s.push_back(static_cast<char>(0x80 | (cp & 63)));
        } else {
            s.push_back(static_cast<char>(0xF0 | (cp >> 18))); s.push_back(static_cast<char>(0x80 | ((cp >> 12) & 63)));
            s.push_back(static_cast<char>(0x80 | ((cp >> 6) & 63))); s.push_back(static_cast<char>(0x80 | (cp & 63)));
        }
    };
    // Tamanho do caractere UTF-8 em i, ou 0 se está quebrado
    const auto utf8_len = [&](size_t i) -> size_t {
        const unsigned char c = at(i);
        const size_t n = c < 0x80 ? 1 : (c >= 0xC2 && c < 0xE0) ? 2 : (c >= 0xE0 && c < 0xF0) ? 3 : (c >= 0xF0 && c < 0xF5) ? 4 : 0;
        if (n == 0 || i + n > bytes.size()) return 0;
        for (size_t k = 1; k < n; ++k) if ((at(i + k) & 0xC0) != 0x80) return 0;
        if ((c == 0xE0 && at(i + 1) < 0xA0) || (c == 0xED && at(i + 1) > 0x9F) || (c == 0xF0 && at(i + 1) < 0x90) || (c == 0xF4 && at(i + 1) > 0x8F)) return 0;
        return n;
    };
    const bool le = bytes.size() >= 2 && at(0) == 0xFF && at(1) == 0xFE, be = bytes.size() >= 2 && at(0) == 0xFE && at(1) == 0xFF;
    const bool wide = le || be;
    size_t i = wide ? 2 : (bytes.size() >= 3 && at(0) == 0xEF && at(1) == 0xBB && at(2) == 0xBF) ? 3 : 0;
    bool utf8 = true;
    if (!wide) {
        if (bytes.find('\0') != std::string::npos) return {}; // programa, foto, zip...
        for (size_t k = i; k < bytes.size() && utf8;) {
            const size_t n = utf8_len(k);
            utf8 = n != 0;
            k += n;
        }
    }
    const auto unit = [&](size_t k) { return static_cast<uint32_t>(le ? (at(k) | (at(k + 1) << 8)) : ((at(k) << 8) | at(k + 1))); };
    std::string out;
    size_t lines = 1;
    while (i < bytes.size()) {
        uint32_t cp = 0;
        std::string ch;
        if (wide) {
            if (i + 1 >= bytes.size()) break;
            cp = unit(i);
            i += 2;
            if (cp >= 0xD800 && cp < 0xDC00 && i + 1 < bytes.size() && unit(i) >= 0xDC00 && unit(i) < 0xE000) {
                cp = 0x10000 + ((cp - 0xD800) << 10) + (unit(i) - 0xDC00);
                i += 2;
            } else if (cp >= 0xD800 && cp < 0xE000) cp = '?';
            put(ch, cp);
        } else if (utf8) {
            const size_t n = utf8_len(i);
            cp = n == 1 ? at(i) : 0x100;
            ch = bytes.substr(i, n);
            i += n;
        } else {
            cp = at(i++); // ANSI: os acentos do português têm o mesmo número no Unicode
            put(ch, cp);
        }
        if (cp == '\t') ch = "    ";
        else if (cp != '\n' && (cp < 32 || cp == 127)) continue;
        if (out.size() + ch.size() > max_bytes || (cp == '\n' && lines >= max_lines)) {
            cut = i < bytes.size() || cp != '\n';
            break;
        }
        if (cp == '\n') ++lines;
        out += ch;
    }
    while (!out.empty() && (out.back() == '\n' || out.back() == ' ')) out.pop_back();
    return out;
}

bool PasteFits(const std::string& pasted, size_t used, size_t buf_size) {
    const size_t n = pasted.size() - static_cast<size_t>(std::count(pasted.begin(), pasted.end(), '\r'));
    return used + n + 1 <= buf_size;
}

std::string NameInitials(const std::string& name) {
    std::string out;
    bool take = true;
    int n = 0;
    for (size_t i = 0; i < name.size() && n < 2; ++i) {
        const unsigned char c = static_cast<unsigned char>(name[i]);
        if (c == ' ' || c == '-' || c == '_') {
            take = true;
        } else if (take && (c < 0x80 || (c == 0xC3 && i + 1 < name.size()))) {
            out += UpperUtf8(name.substr(i, c < 0x80 ? 1 : 2));
            if (c >= 0x80) ++i;
            take = false;
            ++n;
        }
    }
    return out.empty() ? "G" : out;
}

std::vector<std::string> ExtractChatLinks(const std::string& text, size_t max_links) {
    std::vector<std::string> out;
    size_t pos = 0, b = 0, e = 0;
    while (out.size() < max_links && FindChatLink(text, pos, b, e)) {
        std::string url = text.substr(b, e - b);
        if (std::find(out.begin(), out.end(), url) == out.end()) out.push_back(std::move(url));
        pos = e;
    }
    return out;
}

// ---------------------------------------------------------------------------
// Formatar a seleção
// ---------------------------------------------------------------------------

void WrapSelection(std::string& text, size_t& a, size_t& b, const std::string& open, const std::string& close) {
    if (a > b) std::swap(a, b);
    b = std::min(b, text.size());
    a = std::min(a, b);
    while (b > a && text[b - 1] == ' ') --b; // "**oi **" não vira negrito no Discord nem fica bonito aqui
    while (a < b && text[a] == ' ') ++a;
    const bool has = a >= open.size() && text.compare(a - open.size(), open.size(), open) == 0 &&
                     text.compare(b, close.size(), close) == 0;
    // "*" dentro de "**negrito**" é do negrito: só conta como itálico se sobrar um (***assim***)
    const auto stars = [&](size_t from, int step) {
        size_t n = 0;
        for (size_t i = from; i < text.size() && text[i] == '*'; i = static_cast<size_t>(static_cast<std::ptrdiff_t>(i) + step)) {
            ++n;
            if (i == 0 && step < 0) break;
        }
        return n;
    };
    const bool mine = open != "*" || (a > 0 && stars(a - 1, -1) % 2 == 1 && stars(b, 1) % 2 == 1);
    if (has && mine) {
        text.erase(b, close.size());
        text.erase(a - open.size(), open.size());
        a -= open.size();
        b -= open.size();
        return;
    }
    text.insert(b, close);
    text.insert(a, open);
    a += open.size();
    b += open.size();
}

// ---------------------------------------------------------------------------
// Prévias curtas
// ---------------------------------------------------------------------------

std::string EllipsizeUtf8(const std::string& s, size_t max_bytes) {
    if (s.size() <= max_bytes) return s;
    if (max_bytes <= 3) return CutUtf8(s, max_bytes);
    return CutUtf8(s, max_bytes - 3) + "...";
}

std::string FormatFullDate(int64_t epoch_ms) {
    static const char* kDays[] = {"domingo", "segunda-feira", "terça-feira", "quarta-feira", "quinta-feira", "sexta-feira", "sábado"};
    static const char* kMonths[] = {"janeiro", "fevereiro", "março", "abril", "maio", "junho",
                                    "julho", "agosto", "setembro", "outubro", "novembro", "dezembro"};
    const std::time_t tt = static_cast<std::time_t>(epoch_ms / 1000);
    std::tm lt{};
    if (epoch_ms <= 0) return {};
#ifdef _WIN32
    if (localtime_s(&lt, &tt) != 0) return {};
#else
    if (!localtime_r(&tt, &lt)) return {};
#endif
    char hm[8];
    std::snprintf(hm, sizeof(hm), "%02d:%02d", lt.tm_hour, lt.tm_min);
    return std::string(kDays[lt.tm_wday]) + ", " + std::to_string(lt.tm_mday) + " de " + kMonths[lt.tm_mon] + " de " +
           std::to_string(lt.tm_year + 1900) + " às " + hm;
}

std::string FoldSearchText(const std::string& utf8) {
    std::string out;
    out.reserve(utf8.size());
    for (size_t i = 0; i < utf8.size(); ++i) {
        unsigned char c = static_cast<unsigned char>(utf8[i]);
        if (c < 0x80) {
            out.push_back((c >= 'A' && c <= 'Z') ? static_cast<char>(c + 32) : static_cast<char>(c));
        } else if (c == 0xC3 && i + 1 < utf8.size()) {
            unsigned char n = static_cast<unsigned char>(utf8[i + 1]);
            char folded = 0;
            if ((n >= 0x80 && n <= 0x85) || (n >= 0xA0 && n <= 0xA5)) folded = 'a';
            else if (n == 0x87 || n == 0xA7) folded = 'c';
            else if ((n >= 0x88 && n <= 0x8B) || (n >= 0xA8 && n <= 0xAB)) folded = 'e';
            else if ((n >= 0x8C && n <= 0x8F) || (n >= 0xAC && n <= 0xAF)) folded = 'i';
            else if (n == 0x91 || n == 0xB1) folded = 'n';
            else if ((n >= 0x92 && n <= 0x96) || (n >= 0xB2 && n <= 0xB6)) folded = 'o';
            else if ((n >= 0x99 && n <= 0x9C) || (n >= 0xB9 && n <= 0xBC)) folded = 'u';
            else if (n == 0x9D || n == 0xBD || n == 0xBF) folded = 'y';
            if (folded != 0) {
                out.push_back(folded);
                ++i;
            } else {
                out.push_back(static_cast<char>(c));
            }
        } else {
            out.push_back(static_cast<char>(c));
        }
    }
    return out;
}

size_t InsertTextAtCursor(std::string& text, size_t cursor, const std::string& ins, size_t max_bytes, bool pad_space) {
    size_t at = std::min(cursor, text.size());
    while (at > 0 && at < text.size() && (static_cast<unsigned char>(text[at]) & 0xC0) == 0x80) --at;
    const bool pad = pad_space && at > 0 && text[at - 1] != ' ' && text[at - 1] != '\n';
    if (ins.empty() || text.size() + ins.size() + (pad ? 1u : 0u) > max_bytes) return at;
    const std::string piece = pad ? " " + ins : ins;
    text.insert(at, piece);
    return at + piece.size();
}

std::string ChatPreviewLine(const std::string& text, size_t max_bytes) {
    std::string t = OneLine(MaskSpoilers(text));
    return EllipsizeUtf8(TrimSpaces(t), max_bytes);
}

MissingMessage ClassifyMissingMessage(uint64_t target_id, uint64_t first_id, bool has_more_older) {
    if (first_id != 0 && target_id > first_id) return MissingMessage::Deleted;
    return has_more_older ? MissingMessage::LoadOlder : MissingMessage::TooOld;
}

// ---------------------------------------------------------------------------
// Emojis
// ---------------------------------------------------------------------------

const std::vector<uint32_t>& ChatEmojiCodepoints() {
    static const std::vector<uint32_t> kList = {
        0x1F600, 0x1F602, 0x1F923, 0x1F605, 0x1F60A, 0x1F60D, 0x1F60E, 0x1F914, 0x1F610, 0x1F644,
        0x1F634, 0x1F62D, 0x1F621, 0x1F92F, 0x1F976, 0x1F973, 0x1F631, 0x1F921, 0x1F480, 0x1F47B,
        0x1F44D, 0x1F44E, 0x1F44F, 0x1F64F, 0x1F4AA, 0x1F440, 0x1F91D, 0x270C,  0x1F525, 0x1F4AF,
        0x2764,  0x1F494, 0x2B50,  0x1F389, 0x1F3C6, 0x1F3AE, 0x1F3A7, 0x1F355, 0x1F37A, 0x26BD,
        0x1F4A3, 0x1F52B, 0x1F680, 0x2705,  0x274C,  0x26A0,
    };
    return kList;
}

const std::vector<ChatEmojiName>& ChatEmojiNames() {
    static const std::vector<ChatEmojiName> kNames = {
        {"sorriso", "grinning"}, {"risada", "joy"}, {"morrendo_de_rir", "rofl"}, {"suando", "sweat_smile"}, {"feliz", "blush"},
        {"apaixonado", "heart_eyes"}, {"oculos", "sunglasses"}, {"pensando", "thinking"}, {"neutro", "neutral_face"},
        {"revirando_os_olhos", "rolling_eyes"}, {"dormindo", "sleeping"}, {"chorando", "sob"}, {"raiva", "rage"},
        {"mente_explodindo", "exploding_head"}, {"frio", "cold_face"}, {"festa", "partying_face"}, {"grito", "scream"},
        {"palhaco", "clown"}, {"caveira", "skull"}, {"fantasma", "ghost"}, {"joinha", "thumbsup"}, {"negativo", "thumbsdown"},
        {"palmas", "clap"}, {"reza", "pray"}, {"forca", "muscle"}, {"olhos", "eyes"}, {"aperto_de_mao", "handshake"},
        {"paz", "victory"}, {"fogo", "fire"}, {"cem", "100"}, {"coracao", "heart"}, {"coracao_partido", "broken_heart"},
        {"estrela", "star"}, {"confete", "tada"}, {"trofeu", "trophy"}, {"jogo", "video_game"}, {"fone", "headphones"},
        {"pizza", "pizza"}, {"cerveja", "beer"}, {"futebol", "soccer"}, {"bomba", "bomb"}, {"arma", "gun"},
        {"foguete", "rocket"}, {"certo", "white_check_mark"}, {"errado", "x"}, {"aviso", "warning"},
    };
    return kNames;
}

bool FindEmojiQueryAt(const std::string& text, size_t cursor, size_t& out_at) {
    cursor = std::min(cursor, text.size());
    size_t at = cursor;
    while (at > 0 && text[at - 1] != ':') {
        --at;
        const unsigned char c = static_cast<unsigned char>(text[at]);
        if (!std::isalnum(c) && c != '_' && c < 0x80) return false;
    }
    if (at == 0 || cursor - at < 2) return false;
    --at;
    if (at > 0 && text[at - 1] != ' ' && text[at - 1] != '\n') return false;
    out_at = at;
    return true;
}

std::vector<size_t> FilterEmojis(const std::string& query, size_t max) {
    const std::string q = FoldSearchText(query);
    std::vector<size_t> out;
    const auto& names = ChatEmojiNames();
    for (int pass = 0; pass < 3; ++pass) {
        for (size_t i = 0; i < names.size() && out.size() < max; ++i) {
            const std::string n = names[i].name, a = names[i].alias;
            const bool hit = pass == 0 ? n.compare(0, q.size(), q) == 0
                             : pass == 1 ? a.compare(0, q.size(), q) == 0 : n.find(q) != std::string::npos;
            if (hit && std::find(out.begin(), out.end(), i) == out.end()) out.push_back(i);
        }
    }
    return out;
}

std::string ReplaceEmojiNames(const std::string& text) {
    if (text.find(':') == std::string::npos) return text;
    const auto& names = ChatEmojiNames();
    std::string out;
    bool code = false;
    for (size_t i = 0; i < text.size(); ++i) {
        if (text[i] == '`') code = !code;
        const size_t e = text[i] == ':' && !code ? text.find(':', i + 1) : std::string::npos;
        if (e != std::string::npos && e - i > 1 && e - i < 32) {
            const std::string key = FoldSearchText(text.substr(i + 1, e - i - 1));
            size_t k = 0;
            while (k < names.size() && key != names[k].name && key != names[k].alias) ++k;
            // "12:100:30" é horário ou placar, não o emoji de 100
            const bool glued = i > 0 && std::isalnum(static_cast<unsigned char>(text[i - 1]));
            if (k < names.size() && !glued) {
                out += Utf8FromCodepoint(ChatEmojiCodepoints()[k]);
                i = e;
                continue;
            }
        }
        out += text[i];
    }
    return out;
}

std::string Utf8FromCodepoint(uint32_t cp) {
    std::string o;
    if (cp < 0x80) {
        o.push_back(static_cast<char>(cp));
    } else if (cp < 0x800) {
        o.push_back(static_cast<char>(0xC0 | (cp >> 6)));
        o.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
    } else if (cp < 0x10000) {
        if (cp >= 0xD800 && cp <= 0xDFFF) return {};
        o.push_back(static_cast<char>(0xE0 | (cp >> 12)));
        o.push_back(static_cast<char>(0x80 | ((cp >> 6) & 0x3F)));
        o.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
    } else if (cp <= 0x10FFFF) {
        o.push_back(static_cast<char>(0xF0 | (cp >> 18)));
        o.push_back(static_cast<char>(0x80 | ((cp >> 12) & 0x3F)));
        o.push_back(static_cast<char>(0x80 | ((cp >> 6) & 0x3F)));
        o.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
    }
    return o;
}

bool MayHaveEmojiModifiers(const std::string& utf8) {
    for (unsigned char c : utf8) {
        if (c >= 0xE2) return true;
    }
    return false;
}

std::string StripEmojiModifiers(const std::string& s) {
    if (!MayHaveEmojiModifiers(s)) return s;
    std::string out;
    out.reserve(s.size());
    for (size_t i = 0; i < s.size();) {
        const unsigned char c0 = static_cast<unsigned char>(s[i]);
        if (c0 == 0xEF && i + 2 < s.size() && static_cast<unsigned char>(s[i + 1]) == 0xB8 &&
            (static_cast<unsigned char>(s[i + 2]) == 0x8F || static_cast<unsigned char>(s[i + 2]) == 0x8E)) {
            i += 3; // U+FE0F / U+FE0E
            continue;
        }
        if (c0 == 0xE2 && i + 2 < s.size() && static_cast<unsigned char>(s[i + 1]) == 0x80 &&
            static_cast<unsigned char>(s[i + 2]) == 0x8D) {
            i += 3; // U+200D (ZWJ)
            continue;
        }
        if (c0 == 0xF0 && i + 3 < s.size() && static_cast<unsigned char>(s[i + 1]) == 0x9F &&
            static_cast<unsigned char>(s[i + 2]) == 0x8F) {
            const unsigned char c3 = static_cast<unsigned char>(s[i + 3]);
            if (c3 >= 0xBB && c3 <= 0xBF) { i += 4; continue; } // U+1F3FB..1F3FF (tom de pele)
        }
        out.push_back(s[i]);
        ++i;
    }
    return out;
}

// ---------------------------------------------------------------------------
// Atividade
// ---------------------------------------------------------------------------

std::string SanitizeActivity(const std::string& in) {
    std::string clean;
    clean.reserve(std::min<size_t>(in.size(), 256));
    for (size_t i = 0; i < in.size() && clean.size() < 256;) {
        const size_t n = Utf8SeqLen(in, i);
        if (n == 0) { ++i; continue; }
        if (n == 1) {
            const unsigned char c = static_cast<unsigned char>(in[i]);
            if (c < 0x20 || c == 0x7F) { clean.push_back(' '); ++i; continue; }
        }
        clean.append(in, i, n);
        i += n;
    }
    return TrimSpaces(CutUtf8(TrimSpaces(clean), kMaxActivityBytes));
}

const std::vector<GameDef>& DefaultGameList() {
    static const std::vector<GameDef> kGames = {
        {"cs2.exe", "CS2"},
        {"valorant-win64-shipping.exe", "VALORANT"},
        {"r5apex.exe", "Apex Legends"},
        {"r5apex_dx12.exe", "Apex Legends"},
        {"fortniteclient-win64-shipping.exe", "Fortnite"},
        {"league of legends.exe", "League of Legends"},
        {"dota2.exe", "Dota 2"},
        {"rocketleague.exe", "Rocket League"},
        {"overwatch.exe", "Overwatch 2"},
        {"rainbowsix.exe", "Rainbow Six Siege"},
        {"tslgame.exe", "PUBG"},
        // FiveM antes do GTA V: o servidor de RP roda por cima do jogo e é isso que a galera quer ver
        {"fivem.exe", "FiveM"},
        {"gta5.exe", "GTA V"},
        {"gta5_enhanced.exe", "GTA V"},
        {"deadlock.exe", "Deadlock"},
        {"marvel-win64-shipping.exe", "Marvel Rivals"},
        {"forzahorizon5.exe", "Forza Horizon 5"},
        {"forzahorizon4.exe", "Forza Horizon 4"},
        {"robloxplayerbeta.exe", "Roblox"},
        {"minecraft.windows.exe", "Minecraft"},
        {"cod.exe", "Call of Duty"},
        {"rustclient.exe", "Rust"},
        {"fc26.exe", "EA SPORTS FC 26"},
        {"fc25.exe", "EA SPORTS FC 25"},
        {"rdr2.exe", "Red Dead Redemption 2"},
        {"eldenring.exe", "Elden Ring"},
        {"destiny2.exe", "Destiny 2"},
        {"deadbydaylight-win64-shipping.exe", "Dead by Daylight"},
        {"helldivers2.exe", "Helldivers 2"},
        {"palworld-win64-shipping.exe", "Palworld"},
        {"warframe.x64.exe", "Warframe"},
        {"eurotrucks2.exe", "Euro Truck Simulator 2"},
        {"lethal company.exe", "Lethal Company"},
        {"repo.exe", "R.E.P.O."},
        {"fallguys_client_game.exe", "Fall Guys"},
        {"among us.exe", "Among Us"},
        {"terraria.exe", "Terraria"},
        {"brawlhalla.exe", "Brawlhalla"},
    };
    return kGames;
}

std::string DetectGameFromProcesses(const std::vector<std::string>& process_names, const std::vector<GameDef>& games) {
    if (process_names.empty() || games.empty()) return {};
    std::unordered_set<std::string> running;
    running.reserve(process_names.size() * 2);
    for (const auto& p : process_names) running.insert(LowerAscii(p));
    for (const auto& g : games) {
        if (g.exe_lower && running.count(g.exe_lower)) return g.name ? g.name : std::string{};
    }
    return {};
}

Cs2GameState ParseCs2GameState(const std::string& body, const std::string& expected_token) {
    Cs2GameState st;
    if (body.empty() || body.size() > 64 * 1024) return st;
    const nlohmann::json j = nlohmann::json::parse(body, nullptr, false);
    if (j.is_discarded() || !j.is_object()) return st;
    st.valid = true;
    std::string tok;
    if (j.contains("auth") && j["auth"].is_object()) tok = j["auth"].value("token", std::string{});
    st.auth_ok = expected_token.empty() || tok == expected_token;
    if (j.contains("map") && j["map"].is_object()) {
        const auto& m = j["map"];
        st.in_match = true;
        st.map_name = m.value("name", std::string{});
        st.mode = m.value("mode", std::string{});
        st.phase = m.value("phase", std::string{});
        if (m.contains("team_ct") && m["team_ct"].is_object()) st.score_ct = m["team_ct"].value("score", 0);
        if (m.contains("team_t") && m["team_t"].is_object()) st.score_t = m["team_t"].value("score", 0);
    }
    // O time só conta se o "player" for o próprio dono do jogo (espectando, o player é outra pessoa)
    if (j.contains("player") && j["player"].is_object()) {
        const auto& p = j["player"];
        std::string prov;
        if (j.contains("provider") && j["provider"].is_object()) prov = j["provider"].value("steamid", std::string{});
        const std::string pid = p.value("steamid", std::string{});
        if (prov.empty() || pid.empty() || prov == pid) st.my_team = p.value("team", std::string{});
    }
    st.score_ct = std::clamp(st.score_ct, 0, 99);
    st.score_t = std::clamp(st.score_t, 0, 99);
    return st;
}

std::string PrettyCs2MapName(const std::string& map) {
    std::string m = map;
    const size_t slash = m.rfind('/');
    if (slash != std::string::npos) m = m.substr(slash + 1); // "workshop/123/de_cache"
    for (const char* pre : {"de_", "cs_", "ar_", "dz_", "gd_"}) {
        const std::string p(pre);
        if (m.size() > p.size() && LowerAscii(m.substr(0, p.size())) == p) { m = m.substr(p.size()); break; }
    }
    for (char& c : m) if (c == '_') c = ' ';
    m = CutUtf8(TrimSpaces(m), 24);
    if (!m.empty()) m[0] = static_cast<char>(std::toupper(static_cast<unsigned char>(m[0])));
    return m;
}

std::string FormatCs2Activity(const Cs2GameState& st) {
    if (!st.valid || !st.in_match || st.map_name.empty()) return "Jogando CS2";
    std::string out = "Jogando CS2 — " + PrettyCs2MapName(st.map_name);
    if (st.phase == "warmup") return out + " (aquecimento)";
    const bool t_side = (st.my_team == "T");
    out += " " + std::to_string(t_side ? st.score_t : st.score_ct) + "x" + std::to_string(t_side ? st.score_ct : st.score_t);
    return SanitizeActivity(out);
}

std::string BuildCs2GsiConfig(uint16_t port, const std::string& token) {
    std::string s;
    s += "\"GABCORD\"\r\n{\r\n";
    s += "    \"uri\" \"http://127.0.0.1:" + std::to_string(port) + "/\"\r\n";
    s += "    \"timeout\" \"2.0\"\r\n";
    s += "    \"buffer\" \"1.0\"\r\n";
    s += "    \"throttle\" \"5.0\"\r\n";
    s += "    \"heartbeat\" \"120.0\"\r\n";
    s += "    \"auth\"\r\n    {\r\n        \"token\" \"" + token + "\"\r\n    }\r\n";
    s += "    \"data\"\r\n    {\r\n        \"provider\" \"1\"\r\n        \"map\" \"1\"\r\n        \"player_id\" \"1\"\r\n    }\r\n";
    s += "}\r\n";
    return s;
}

// ---------------------------------------------------------------------------
// Comandos com "/"
// ---------------------------------------------------------------------------

const std::vector<SlashCommandInfo>& SlashCommands() {
    static const std::vector<SlashCommandInfo> kCmds = {
        {"/play", "/play <música ou link do YouTube>", "GABBOT toca uma música na sua call"},
        {"/pause", "/pause", "Pausa a música do GABBOT"},
        {"/continuar", "/continuar", "Volta a tocar a música pausada"},
        {"/pular", "/pular", "Pula para a próxima da fila"},
        {"/parar", "/parar", "Para a música e tira o GABBOT da call"},
        {"/volume", "/volume <0 a 200>", "Muda o volume do GABBOT para todos"},
        {"/fila", "/fila", "Mostra o que está tocando e a fila"},
        {"/tocando", "/tocando", "Mostra a música atual, o tempo e quem pediu"},
        {"/repetir", "/repetir", "Repete a música atual até desligar"},
        {"/remover", "/remover <posição na fila>", "Tira uma música da fila"},
        {"/limpar", "/limpar", "Esvazia a fila (a atual continua)"},
        {"/furar", "/furar <música ou link>", "Toca logo depois da atual, na frente da fila", kServerFeatureGabbot2},
        {"/embaralhar", "/embaralhar", "Mistura a ordem da fila", kServerFeatureGabbot2},
        {"/ajuda", "/ajuda", "Lista os comandos do GABBOT"},
        {"/enquete", "/enquete Pergunta | opção 1 | opção 2", "Cria uma enquete com votos por clique"},
    };
    return kCmds;
}

std::vector<SlashCommandInfo> FilterSlashCommands(const std::string& typed, const std::vector<std::string>& server_features) {
    std::vector<SlashCommandInfo> out;
    if (typed.empty() || typed[0] != '/' || typed.find(' ') != std::string::npos || typed.size() > 16) return out;
    const std::string low = LowerAscii(typed);
    for (const auto& c : SlashCommands()) {
        if (c.needs && std::find(server_features.begin(), server_features.end(), c.needs) == server_features.end()) continue;
        if (std::string(c.name).compare(0, low.size(), low) == 0) out.push_back(c);
    }
    return out;
}

// ---------------------------------------------------------------------------
// Digitando
// ---------------------------------------------------------------------------

std::string FormatTypingText(const std::vector<std::string>& names) {
    std::vector<std::string> u;
    for (const auto& n : names) {
        if (!n.empty() && std::find(u.begin(), u.end(), n) == u.end()) u.push_back(n);
    }
    if (u.empty()) return {};
    if (u.size() == 1) return u[0] + " está digitando";
    if (u.size() == 2) return u[0] + " e " + u[1] + " estão digitando";
    if (u.size() == 3) return u[0] + ", " + u[1] + " e " + u[2] + " estão digitando";
    return "Várias pessoas estão digitando";
}

// ---------------------------------------------------------------------------
// Notificação de mensagem
// ---------------------------------------------------------------------------

ChatNotifyResult DecideChatNotify(const ChatNotifyInput& in) {
    ChatNotifyResult r;
    if (in.from_self) return r;
    r.mark_unread = !(in.channel_mode == kNotifyNone && !in.mentioned);
    if (in.is_system || in.dnd || in.channel_mode == kNotifyNone) return r;
    if (in.viewing_channel_focused || in.match_mode_active) return r;
    const bool wants = (in.channel_mode == kNotifyAll) || in.mentioned;
    r.play_sound = wants && in.sounds_enabled;
    r.flash = in.mentioned;
    return r;
}

bool SlidingRateLimit::Allow(uint32_t now_ms) {
    times_.erase(std::remove_if(times_.begin(), times_.end(),
                                [&](uint32_t t) { return static_cast<uint32_t>(now_ms - t) >= window_; }),
                 times_.end());
    if (times_.size() >= max_) return false;
    times_.push_back(now_ms);
    return true;
}

} // namespace velox
