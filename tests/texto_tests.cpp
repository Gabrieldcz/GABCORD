// Fuzz do texto do chat: formatação, links, menções, spoiler, enquete, emoji e quebra de linha com entradas malucas
// (UTF-8 quebrado, marcas sem par, 2000 caracteres sem espaço, emoji composto). Nada pode cair, devolver posição fora
// do texto, partir um caractere no meio ou gastar tempo demais: isso roda na interface, para texto de qualquer pessoa.
// Roda com a suíte e com --recursos-only. A semente é fixa: falha que aparece uma vez aparece sempre.

#include "client/chat_rows.hpp"
#include "client/chat_text.hpp"
#include "client/wrapped_input.hpp"
#include "common/chat_extras.hpp"

#include <chrono>
#include <cmath>
#include <cstdio>
#include <functional>
#include <map>
#include <random>
#include <string>
#include <vector>

using namespace velox;

namespace {

int g_fuzz_failures = 0;

bool ValidUtf8(const std::string& s) {
    for (size_t i = 0; i < s.size();) {
        const unsigned char c = static_cast<unsigned char>(s[i]);
        const size_t n = c < 0x80 ? 1 : (c >= 0xC2 && c < 0xE0) ? 2 : (c >= 0xE0 && c < 0xF0) ? 3 : (c >= 0xF0 && c < 0xF5) ? 4 : 0;
        if (n == 0 || i + n > s.size()) return false;
        for (size_t k = 1; k < n; ++k) if ((static_cast<unsigned char>(s[i + k]) & 0xC0) != 0x80) return false;
        i += n;
    }
    return true;
}
bool OnBoundary(const std::string& s, size_t i) {
    return i >= s.size() || (static_cast<unsigned char>(s[i]) & 0xC0) != 0x80;
}

std::string Show(const std::string& s) {
    std::string o;
    for (size_t i = 0; i < s.size() && i < 90; ++i) {
        const unsigned char c = static_cast<unsigned char>(s[i]);
        char b[8];
        if (c >= 0x20 && c < 0x7F) o.push_back(static_cast<char>(c));
        else { std::snprintf(b, sizeof(b), "\\x%02X", c); o += b; }
    }
    return o + " (" + std::to_string(s.size()) + " bytes)";
}

struct Fuzz {
    std::map<std::string, std::string> broken; // regra -> primeira entrada que quebrou
    struct Cost { double us = 0.0; std::string text; };
    std::map<std::string, Cost> cost;

    void Check(bool ok, const std::string& rule, const std::string& in) {
        if (!ok && !broken.count(rule)) broken[rule] = Show(in);
    }
    template <typename F> void Time(const char* name, const std::string& in, F&& f) {
        const auto t0 = std::chrono::steady_clock::now();
        f();
        double us = std::chrono::duration<double, std::micro>(std::chrono::steady_clock::now() - t0).count();
        Cost& c = cost[name];
        if (us <= c.us) return;
        // O Windows pode ter trocado de programa bem no meio: confirma antes de acreditar
        for (int i = 0; i < 3; ++i) {
            const auto t1 = std::chrono::steady_clock::now();
            f();
            us = std::min(us, std::chrono::duration<double, std::micro>(std::chrono::steady_clock::now() - t1).count());
        }
        if (us > c.us) c = {us, Show(in)};
    }

    void One(const std::string& in) {
        const bool valid = ValidUtf8(in);

        std::vector<ChatSeg> segs;
        Time("ParseChatText", in, [&] { segs = ParseChatText(in); });
        size_t at = 0;
        for (const auto& s : segs) {
            Check(s.begin <= s.end && s.end <= in.size(), "trecho dentro do texto", in);
            if (s.type == ChatSegType::Text) {
                Check(s.begin >= at, "trechos em ordem, sem repetir", in);
                at = s.end;
                if (valid) Check(OnBoundary(in, s.begin) && OnBoundary(in, s.end), "trecho não parte caractere", in);
            }
        }

        size_t measured = 0;
        const ChatMeasure measure = [&](uint16_t, const char* b, const char* e) {
            measured += static_cast<size_t>(e - b);
            float w = 0.0f;
            for (; b < e; ++b) if ((static_cast<unsigned char>(*b) & 0xC0) != 0x80) w += 8.0f;
            return w;
        };
        ChatTextMetrics m;
        m.width = 300.0f;
        m.font_size = 16.0f;
        m.line_h = 20.0f;
        m.pill_pad = 3.0f;
        m.quote_indent = 12.0f;
        m.block_pad = 8.0f;
        ChatTextLayout l;
        Time("LayoutChatText", in, [&] { measured = 0; l = LayoutChatText(in, m, measure); });
        Check(measured <= in.size() * 60 + 2000, "medir o texto não cresce ao quadrado", in);
        Check(std::isfinite(l.height) && l.height >= 0.0f && l.height < 60000.0f, "altura certa", in);
        for (const auto& r : l.runs) {
            Check(r.begin <= r.end && r.end <= l.text.size(), "desenho dentro do texto", in);
            Check(r.x >= -0.5f && r.y >= -0.5f && r.y < l.height, "desenho dentro da mensagem", in);
            Check(r.x + r.w <= m.width + 12.0f || r.end - r.begin <= 4, "linha não passa da largura", in);
            Check(r.link < static_cast<int>(l.links.size()), "link existe", in);
            if (valid) Check(OnBoundary(l.text, r.begin) && OnBoundary(l.text, r.end), "desenho não parte caractere", in);
        }
        Time("ChatTextHit", in, [&] {
            for (const float x : {-50.0f, 10.0f, 140.0f, 900.0f}) {
                for (const float y : {-30.0f, 5.0f, l.height * 0.5f, l.height + 50.0f}) {
                    const size_t h = ChatTextHit(l, x, y, measure);
                    Check(h <= l.text.size(), "clique cai dentro do texto", in);
                    if (valid) Check(OnBoundary(l.text, h), "clique não parte caractere", in);
                }
            }
        });
        const size_t a = ChatTextHit(l, 60.0f, 5.0f, measure), b = ChatTextHit(l, 200.0f, l.height * 0.7f, measure);
        const std::string sel = ChatTextBetween(l, a, b, false);
        if (valid) Check(ValidUtf8(sel), "seleção não parte caractere", in);
        ChatTextBetween(l, b, a, true);

        const auto text = [&](const char* name, const std::function<std::string()>& f, size_t max) {
            std::string out;
            Time(name, in, [&] { out = f(); });
            if (valid) Check(ValidUtf8(out), std::string(name) + " não parte caractere", in);
            Check(out.size() <= max, std::string(name) + " não passa do tamanho", in);
            return out;
        };
        for (const size_t n : {size_t{1}, size_t{4}, size_t{37}, size_t{120}}) {
            text("EllipsizeUtf8", [&] { return EllipsizeUtf8(in, n); }, std::max<size_t>(n, 3));
            text("ChatPreviewLine", [&] { return ChatPreviewLine(in, n); }, std::max<size_t>(n, 3));
        }
        text("MaskSpoilers", [&] { return MaskSpoilers(in); }, in.size() * 3 + 16);
        text("TextFilePreview", [&] { bool cut = false; return TextFilePreview(in, 20, 4000, cut); }, 4000);
        text("StripEmojiModifiers", [&] { return StripEmojiModifiers(in); }, in.size());
        const std::string folded = text("FoldSearchText", [&] { return FoldSearchText(in); }, in.size() * 2);
        const std::string names = text("ReplaceEmojiNames", [&] { return ReplaceEmojiNames(in); }, in.size());
        text("SanitizeActivity", [&] { return SanitizeActivity(in); }, kMaxActivityBytes);
        Check(FoldSearchText(folded) == folded, "busca: tirar acento duas vezes dá o mesmo", in);
        Check(ReplaceEmojiNames(names) == names, "emoji: trocar o nome duas vezes dá o mesmo", in);

        Time("ExtractChatLinks", in, [&] {
            for (const auto& u : ExtractChatLinks(in, 100)) {
                Check(in.find(u) != std::string::npos && u.find(' ') == std::string::npos && u.find('\n') == std::string::npos,
                      "link é um pedaço do texto, sem espaço", in);
            }
        });
        Time("MessageMentionsSelf", in, [&] { MessageMentionsSelf(in, "gab", "João Pedro"); });
        for (size_t i = 0; i <= in.size(); i += 1 + in.size() / 40) {
            size_t p = 0, e = 0;
            if (FindMentionQueryAt(in, i, p, e)) Check(p < i && i <= e && e <= in.size() && in[p] == '@', "menção em volta do cursor", in);
            if (FindEmojiQueryAt(in, i, p)) Check(p < i && in[p] == ':', "emoji antes do cursor", in);
            Check(i + MentionTokenLength(in, i) <= in.size(), "menção dentro do texto", in);

            std::string t = in;
            const size_t c = InsertTextAtCursor(t, i, "ção", in.size() + 100, true);
            if (valid) Check(ValidUtf8(t) && c <= t.size() && OnBoundary(t, c), "inserir no cursor não parte caractere", in);
            t = in;
            size_t s0 = i, s1 = std::min(in.size(), i + 7);
            WrapSelection(t, s0, s1, "**", "**");
            Check(s0 <= s1 && s1 <= t.size(), "negrito: seleção dentro do texto", in);
        }
        Time("ParsePollCommand", in, [&] {
            PollSpec ps;
            std::string err;
            if (ParsePollCommand(in, ps, err) && err.empty()) {
                Check(ps.options.size() >= 2 && ps.options.size() <= kPollMaxOptions && !ps.question.empty(), "enquete válida tem opções", in);
                if (valid) for (const auto& o : ps.options) Check(ValidUtf8(o) && !o.empty(), "opção de enquete não parte caractere", in);
            }
        });
        Time("ParseChatSearch", in, [&] { ParseChatSearch(in.substr(0, 200)); });

        const CharAdvance adv = [](unsigned int cp) { return cp == '\n' ? 0.0f : (cp < 0x300 ? 8.0f : 16.0f); };
        std::vector<WrapLine> lines;
        Time("WrapText", in, [&] { lines = WrapText(in, 300.0f, adv); });
        Check(!lines.empty() && lines.front().begin == 0 && lines.back().end == in.size(), "campo: as linhas cobrem o texto", in);
        for (size_t i = 1; i < lines.size(); ++i) Check(lines[i].begin == lines[i - 1].end, "campo: linhas coladas", in);
        if (valid) for (const auto& ln : lines) Check(OnBoundary(in, ln.begin), "campo: linha não parte caractere", in);
        for (const float w : {0.0f, 1.0f, -5.0f}) WrapText(in, w, adv); // janela minúscula
    }
};

} // namespace

int RunTextoTests() {
    std::printf("\n=== Texto do chat: entradas malucas ===\n");
    std::mt19937 rng(20261215u);
    const std::vector<std::string> bits = {
        "**", "*", "_", "__", "~~", "~", "`", "``", "```", "```cpp\n", "||", "|", "> ", ">", "@", "@gab", "@everyone", "@joão.", ":", ":fogo:", ":fog",
        "::", "/enquete ", "/enquete", " | ", "http://", "https://", "https://x.com/a_b*c*", "gabcord://join/", "www.", ".", ",", ")", "(", "[", "]",
        " ", "  ", "\n", "\n\n", "\r\n", "\t", "\\", "\\*", "a", "palavra", "ação", "É", "ß", "İ", "日本語", "العربية",
        "\xF0\x9F\x94\xA5",                                                                         // fogo
        "\xF0\x9F\x91\x8D\xF0\x9F\x8F\xBD",                                                         // joinha com tom de pele
        "\xF0\x9F\x91\xA8\xE2\x80\x8D\xF0\x9F\x91\xA9\xE2\x80\x8D\xF0\x9F\x91\xA7",                 // família (união de largura zero)
        "\xF0\x9F\x87\xA7\xF0\x9F\x87\xB7", "\xE2\x9D\xA4\xEF\xB8\x8F", "\xEF\xB8\x8F", "\xE2\x80\x8D", // bandeira, coração, seletor e união soltos
        "e\xCC\x81", "\xCC\x81\xCC\x81\xCC\x81\xCC\x81", "\xE2\x80\xAE", "\xE2\x80\x8B", "\xEF\xBF\xBD", // acento solto, texto ao contrário, espaço invisível
    };
    const std::vector<std::string> raw = {"\x80", "\xC3", "\xE2\x82", "\xF0\x9F\x94", "\xFF", "\xC0\xAF", "\xED\xA0\x80", "\xF5\x80\x80\x80", std::string(1, '\0')};

    Fuzz fz;
    const auto pick = [&](size_t n) { return static_cast<size_t>(rng() % n); };
    // Um pedaço só, repetido até o limite da mensagem: é onde conta ao quadrado aparece
    for (const auto& set : {bits, raw}) {
        for (const auto& b : set) {
            std::string s, t;
            while (s.size() + b.size() <= kChatMessageMaxBytes) s += b;
            fz.One(s);
            fz.One(b);
            fz.One("a" + s.substr(0, s.size() - b.size()));
            while (t.size() + b.size() + 1 <= kChatMessageMaxBytes) t += b + "a";
            fz.One(t);
            t.clear();
            while (t.size() + b.size() + 1 <= kChatMessageMaxBytes) t += b + " ";
            fz.One(t);
        }
    }
    fz.One("");
    fz.One(std::string(kChatMessageMaxBytes, 'W'));
    for (int i = 0; i < 6000; ++i) {
        std::string s;
        if (pick(6) == 0) s = "/enquete ";
        const size_t n = i % 10 == 0 ? 400 : 1 + pick(24);
        const bool broken_utf8 = pick(5) == 0;
        while (s.size() < kChatMessageMaxBytes && n > 0) {
            const std::string& b = (broken_utf8 && pick(4) == 0) ? raw[pick(raw.size())] : bits[pick(bits.size())];
            if (s.size() + b.size() > kChatMessageMaxBytes) break;
            s += b;
            if (pick(n) == 0) break;
        }
        fz.One(s);
    }
    for (int i = 0; i < 1500; ++i) { // bytes soltos
        std::string s(1 + pick(300), '\0');
        for (char& c : s) c = static_cast<char>(rng() & 0xFF);
        fz.One(s);
    }

    for (const auto& [rule, in] : fz.broken) {
        std::fprintf(stderr, "  [FAIL] Texto: %s. Primeira: %s\n", rule.c_str(), in.c_str());
        ++g_fuzz_failures;
    }
    for (const auto& [name, c] : fz.cost) {
        const bool ok = c.us < 3000.0; // folgado: num PC 5 vezes mais lento ainda cabe num quadro
        if (!ok) ++g_fuzz_failures;
        std::fprintf(ok ? stdout : stderr, "  [%s] Texto: %s leva no máximo %.0f us%s%s\n", ok ? "PASS" : "FAIL", name.c_str(), c.us,
                     c.us < 100.0 ? "" : " com ", c.us < 100.0 ? "" : c.text.c_str());
    }
    if (fz.broken.empty()) std::printf("  [PASS] Texto: nenhuma entrada maluca derruba, sai do texto ou parte um caractere\n");
    return g_fuzz_failures;
}
