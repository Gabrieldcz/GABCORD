#include "client/chat_text.hpp"

#include "common/chat_extras.hpp"

#include <algorithm>
#include <cctype>

namespace velox {

namespace {

bool IsSpaceByte(char c) { return c == ' ' || c == '\t' || c == '\n'; }

class Parser {
public:
    explicit Parser(const std::string& t) : t_(t) {
        size_t pos = 0, b = 0, e = 0;
        while (FindChatLink(t_, pos, b, e)) {
            links_.push_back({b, e});
            pos = e;
        }
    }
    std::vector<ChatSeg> Run() {
        Range(0, t_.size(), 0);
        return std::move(out_);
    }

private:
    const std::string& t_;
    std::vector<std::pair<size_t, size_t>> links_;
    size_t next_link_ = 0;
    std::vector<ChatSeg> out_;
    bool line_start_ = true;
    size_t italic_dead_ = 0;

    void Emit(ChatSegType type, uint16_t style, size_t b, size_t e, int link = -1) {
        if (type == ChatSegType::Text && b >= e) return;
        out_.push_back({type, style, static_cast<uint32_t>(b), static_cast<uint32_t>(e), link});
        line_start_ = type == ChatSegType::NewLine || type == ChatSegType::CodeBlock;
    }
    bool At(size_t i, size_t e, const char* s, size_t n) const { return i + n <= e && t_.compare(i, n, s) == 0; }
    // Fecha o marcador na mesma linha; npos se não fecha ou não tem nada dentro
    size_t CloseInLine(size_t from, size_t e, const char* mark) const {
        const size_t c = t_.find(mark, from);
        if (c == std::string::npos || c >= e || c == from) return std::string::npos;
        const size_t nl = t_.find('\n', from);
        return nl < c ? std::string::npos : c;
    }
    // *itálico*: só encostado na palavra por dentro e solto por fora, para "2*3*4" e "a * b" ficarem como estão
    size_t CloseItalic(size_t i, size_t e) {
        if (i < italic_dead_) return std::string::npos;
        if (i + 2 >= e || IsSpaceByte(t_[i + 1]) || t_[i + 1] == '*') return std::string::npos;
        if (i > 0 && IsMentionNameByte(static_cast<unsigned char>(t_[i - 1]))) return std::string::npos;
        size_t c = i + 2;
        bool pairs = false;
        for (; c < e && t_[c] != '\n'; ++c) {
            if (t_[c] != '*') continue;
            if (c + 1 < e && t_[c + 1] == '*') { ++c; pairs = true; continue; } // ** de dentro
            if (IsSpaceByte(t_[c - 1]) || t_[c - 1] == '*') continue;
            if (c + 1 < t_.size() && IsMentionNameByte(static_cast<unsigned char>(t_[c + 1]))) continue;
            return c;
        }
        if (!pairs) italic_dead_ = c; // nada fecha até aqui: 600 asteriscos soltos não procuram o resto da linha 600 vezes
        return std::string::npos;
    }

    void CodeBlock(size_t b, size_t e, uint16_t style) {
        // ```cpp na primeira linha é só o nome da linguagem
        size_t w = b;
        while (w < e && (std::isalnum(static_cast<unsigned char>(t_[w])) || t_[w] == '+' || t_[w] == '#' || t_[w] == '-')) ++w;
        if (w < e && t_[w] == '\n') b = w + 1;
        if (e > b && t_[e - 1] == '\n') --e;
        Emit(ChatSegType::CodeBlock, static_cast<uint16_t>(style | kChatCodeBlock), b, e);
    }

    void Range(size_t b, size_t e, uint16_t style) {
        size_t p = b, i = b;
        const auto flush = [&](size_t to) { Emit(ChatSegType::Text, style, p, to); };
        while (i < e) {
            while (next_link_ < links_.size() && links_[next_link_].first < i) ++next_link_;
            if (next_link_ < links_.size() && links_[next_link_].first == i && links_[next_link_].second <= e) {
                flush(i);
                Emit(ChatSegType::Text, static_cast<uint16_t>(style | kChatLink), i, links_[next_link_].second, static_cast<int>(next_link_));
                i = p = links_[next_link_].second;
                continue;
            }
            const char c = t_[i];
            if (c == '\n') {
                flush(i);
                Emit(ChatSegType::NewLine, style, i, i + 1);
                p = ++i;
                continue;
            }
            if (c == '>' && i == p && line_start_ && i + 1 < e && t_[i + 1] == ' ') {
                Emit(ChatSegType::Quote, style, i, i + 2);
                p = i += 2;
                continue;
            }
            size_t inner = 0, close = std::string::npos, mark = 0;
            uint16_t add = 0;
            if (At(i, e, "```", 3)) {
                const size_t cl = t_.find("```", i + 3);
                if (cl != std::string::npos && cl + 3 <= e && t_.find_first_not_of("\n ", i + 3) < cl) {
                    flush(i);
                    CodeBlock(i + 3, cl, style);
                    i = p = cl + 3;
                    if (i < e && t_[i] == '\n') p = ++i; // o bloco já termina a linha
                    continue;
                }
            }
            if (c == '`') {
                const size_t cl = CloseInLine(i + 1, e, "`");
                if (cl != std::string::npos) {
                    flush(i);
                    Emit(ChatSegType::Text, static_cast<uint16_t>(style | kChatCode), i + 1, cl);
                    i = p = cl + 1;
                    continue;
                }
            } else if (At(i, e, "||", 2) && !(style & kChatSpoiler)) {
                const size_t cl = t_.find("||", i + 2);
                if (cl == i + 2) { i += 4; continue; } // "||||" não é spoiler
                if (cl != std::string::npos && cl < e) { inner = i + 2; close = cl; mark = 2; add = kChatSpoiler; }
            } else if (At(i, e, "**", 2) && !(style & kChatBold)) {
                size_t cl = CloseInLine(i + 2, e, "**");
                if (cl != std::string::npos && cl + 2 < e && t_[cl + 2] == '*') ++cl; // ***os dois***
                if (cl != std::string::npos) { inner = i + 2; close = cl; mark = 2; add = kChatBold; }
            } else if (At(i, e, "~~", 2) && !(style & kChatStrike)) {
                const size_t cl = CloseInLine(i + 2, e, "~~");
                if (cl != std::string::npos) { inner = i + 2; close = cl; mark = 2; add = kChatStrike; }
            } else if (c == '*' && !(style & kChatItalic)) {
                const size_t cl = CloseItalic(i, e);
                if (cl != std::string::npos) { inner = i + 1; close = cl; mark = 1; add = kChatItalic; }
            } else if (c == '@') {
                const size_t n = MentionTokenLength(t_, i);
                if (n > 0 && i + n <= e) {
                    flush(i);
                    Emit(ChatSegType::Text, static_cast<uint16_t>(style | kChatMention), i, i + n);
                    i = p = i + n;
                    continue;
                }
            }
            if (close != std::string::npos) {
                flush(i);
                Range(inner, close, static_cast<uint16_t>(style | add));
                i = p = close + mark;
                continue;
            }
            // Marcador sem par: pula ele inteiro para a segunda metade não abrir outra coisa
            i += (At(i, e, "**", 2) || At(i, e, "~~", 2) || At(i, e, "||", 2)) ? 2 : 1;
        }
        flush(std::min(i, e));
    }
};

size_t CharLen(const std::string& t, size_t i, size_t e) {
    size_t n = i + 1;
    while (n < e && (static_cast<unsigned char>(t[n]) & 0xC0) == 0x80) ++n;
    return n - i;
}

class Layouter {
public:
    Layouter(ChatTextLayout& l, const ChatTextMetrics& m, const ChatMeasure& f) : l_(l), m_(m), f_(f) {}

    void Run(const std::vector<ChatSeg>& segs) {
        for (const auto& s : segs) {
            switch (s.type) {
            case ChatSegType::NewLine: EndLine(); break;
            case ChatSegType::Quote: quote_ = true; x_ = m_.quote_indent; break;
            case ChatSegType::CodeBlock: Block(s); break;
            case ChatSegType::Text: Text(s); break;
            }
        }
        if (!segs.empty() && segs.back().type == ChatSegType::CodeBlock) y_ -= m_.line_h; // não sobra linha vazia
        EndLine();
        l_.height = std::max(m_.line_h, y_);
    }

private:
    struct Piece { size_t b, e; uint16_t style; int link; float w; };
    ChatTextLayout& l_;
    const ChatTextMetrics& m_;
    const ChatMeasure& f_;
    float x_ = 0.0f, y_ = 0.0f;
    bool quote_ = false, used_ = false;
    std::vector<Piece> unit_, space_; // palavra em montagem (pode juntar estilos) e os espaços antes dela
    float unit_w_ = 0.0f, space_w_ = 0.0f;

    float Left() const { return quote_ ? m_.quote_indent : 0.0f; }
    float Right() const { return std::max(m_.width, Left() + m_.font_size * 4.0f); }
    float Pad(uint16_t style) const { return (style & (kChatMention | kChatCode)) ? m_.pill_pad : 0.0f; }
    float Measure(uint16_t st, size_t b, size_t e) const { return f_(st, l_.text.data() + b, l_.text.data() + e); }

    void NewRow() { y_ += m_.line_h; x_ = Left(); }

    void Place(const Piece& p) {
        const float pad = Pad(p.style);
        const uint16_t st = static_cast<uint16_t>(p.style | (quote_ ? kChatQuote : 0));
        used_ = true;
        if (!l_.runs.empty() && pad == 0.0f) {
            ChatRun& r = l_.runs.back();
            if (r.style == st && r.link == p.link && r.end == p.b && r.y == y_) {
                r.end = static_cast<uint32_t>(p.e);
                r.w += p.w;
                x_ += p.w;
                return;
            }
        }
        l_.runs.push_back({static_cast<uint32_t>(p.b), static_cast<uint32_t>(p.e), x_ + pad, y_, p.w, st, p.link});
        x_ += p.w + pad * 2.0f;
    }

    void FlushWord() {
        if (unit_.empty()) return;
        if (x_ > Left() && x_ + space_w_ + unit_w_ > Right()) {
            NewRow(); // os espaços da quebra somem
        } else {
            for (const auto& s : space_) Place(s);
        }
        space_.clear();
        space_w_ = 0.0f;
        if (unit_w_ <= Right() - Left()) {
            for (const auto& p : unit_) Place(p);
        } else {
            // Maior que a linha (link ou código comprido): corta onde couber
            for (const auto& p : unit_) {
                const float pad2 = Pad(p.style) * 2.0f;
                size_t b = p.b;
                float w = 0.0f;
                for (size_t i = p.b; i < p.e;) {
                    const size_t n = CharLen(l_.text, i, p.e);
                    const float cw = Measure(p.style, i, i + n);
                    if (x_ + w + cw + pad2 > Right() && (i > b || x_ > Left())) {
                        if (i > b) Place({b, i, p.style, p.link, w});
                        NewRow();
                        b = i;
                        w = 0.0f;
                    }
                    w += cw;
                    i += n;
                }
                if (p.e > b) Place({b, p.e, p.style, p.link, w});
            }
        }
        unit_.clear();
        unit_w_ = 0.0f;
    }

    void AddUnit(size_t b, size_t e, uint16_t style, int link) {
        const float w = Measure(style, b, e);
        unit_.push_back({b, e, style, link, w});
        unit_w_ += w + Pad(style) * 2.0f;
    }

    void Text(const ChatSeg& s) {
        if (s.style & (kChatMention | kChatCode)) {
            AddUnit(s.begin, s.end, s.style, s.link);
            return;
        }
        size_t i = s.begin;
        while (i < s.end) {
            size_t j = i;
            if (l_.text[i] == ' ') {
                while (j < s.end && l_.text[j] == ' ') ++j;
                FlushWord();
                const float w = Measure(s.style, i, j);
                space_.push_back({i, j, s.style, s.link, w});
                space_w_ += w;
            } else {
                // A fonte em negrito não tem emoji: esses caracteres saem na fonte normal
                const auto symbol = [&](size_t k) { return static_cast<unsigned char>(l_.text[k]) >= 0xE2 && (s.style & kChatBold) &&
                                                           !(static_cast<unsigned char>(l_.text[k]) == 0xE2 &&
                                                             k + 1 < s.end && static_cast<unsigned char>(l_.text[k + 1]) < 0x86); };
                const bool sym = symbol(i);
                while (j < s.end && l_.text[j] != ' ' && symbol(j) == sym) j += CharLen(l_.text, j, s.end);
                AddUnit(i, j, sym ? static_cast<uint16_t>(s.style & ~kChatBold) : s.style, s.link);
            }
            i = j;
        }
    }

    void EndLine() {
        FlushWord();
        space_.clear();
        space_w_ = 0.0f;
        const float y0 = line_y0_;
        y_ += m_.line_h;
        if (quote_) {
            // Linhas de citação seguidas ficam com uma barra só
            if (!l_.boxes.empty() && !l_.boxes.back().code && l_.boxes.back().y1 == y0) l_.boxes.back().y1 = y_;
            else l_.boxes.push_back({0.0f, y0, m_.quote_indent, y_, false});
        }
        quote_ = false;
        used_ = false;
        x_ = 0.0f;
        line_y0_ = y_;
    }

    void Block(const ChatSeg& s) {
        FlushWord();
        if (used_ || quote_) EndLine();
        space_.clear();
        space_w_ = 0.0f;
        const float gap = m_.block_pad * 0.5f;
        const float top = y_ + gap;
        const float inner_x = m_.block_pad, inner_r = std::max(m_.width - m_.block_pad, inner_x + m_.font_size * 4.0f);
        y_ = top + m_.block_pad;
        size_t b = s.begin;
        while (b <= s.end) {
            size_t e = l_.text.find('\n', b);
            if (e == std::string::npos || e > s.end) e = s.end;
            // Dentro do bloco os espaços valem; linha comprida quebra onde couber
            size_t rb = b;
            float w = 0.0f;
            for (size_t i = b; i < e;) {
                const size_t n = CharLen(l_.text, i, e);
                const float cw = Measure(s.style, i, i + n);
                if (inner_x + w + cw > inner_r && i > rb) {
                    l_.runs.push_back({static_cast<uint32_t>(rb), static_cast<uint32_t>(i), inner_x, y_, w, s.style, -1});
                    y_ += m_.line_h;
                    rb = i;
                    w = 0.0f;
                }
                w += cw;
                i += n;
            }
            if (e > rb) l_.runs.push_back({static_cast<uint32_t>(rb), static_cast<uint32_t>(e), inner_x, y_, w, s.style, -1});
            y_ += m_.line_h;
            b = e + 1;
        }
        y_ += m_.block_pad;
        l_.boxes.push_back({0.0f, top, m_.width, y_, true});
        y_ += gap;
        x_ = 0.0f;
        line_y0_ = y_;
    }

    float line_y0_ = 0.0f;
};

} // namespace

std::vector<ChatSeg> ParseChatText(const std::string& text) { return Parser(text).Run(); }

ChatTextLayout LayoutChatText(const std::string& content, const ChatTextMetrics& m, const ChatMeasure& measure) {
    ChatTextLayout l;
    l.text = StripEmojiModifiers(content);
    l.text.erase(std::remove(l.text.begin(), l.text.end(), '\r'), l.text.end());
    l.width = m.width;
    l.font_size = m.font_size;
    const std::vector<ChatSeg> segs = ParseChatText(l.text);
    for (const auto& s : segs) {
        if (s.link < 0) continue;
        if (l.links.size() <= static_cast<size_t>(s.link)) l.links.resize(static_cast<size_t>(s.link) + 1);
        l.links[static_cast<size_t>(s.link)] = l.text.substr(s.begin, s.end - s.begin);
    }
    Layouter(l, m, measure).Run(segs);
    return l;
}

size_t ChatTextHit(const ChatTextLayout& l, float x, float y, const ChatMeasure& measure) {
    if (l.runs.empty()) return 0;
    float line_y = l.runs.front().y;
    for (const auto& r : l.runs) if (r.y <= y) line_y = r.y; // as linhas vêm de cima para baixo
    const ChatRun* hit = nullptr;
    for (const auto& r : l.runs) {
        if (r.y != line_y) continue;
        if (!hit || r.x <= x) hit = &r;
    }
    const char* t = l.text.data();
    uint32_t at = hit->begin;
    float prev = 0.0f;
    while (at < hit->end) {
        uint32_t next = at + 1;
        while (next < hit->end && (static_cast<unsigned char>(t[next]) & 0xC0) == 0x80) ++next;
        const float w = measure(hit->style, t + hit->begin, t + next);
        if (x - hit->x < (prev + w) * 0.5f) break; // antes do meio da letra: fica à esquerda dela
        prev = w;
        at = next;
    }
    return at;
}

std::string ChatTextBetween(const ChatTextLayout& l, size_t a, size_t b, bool spoilers_open) {
    if (a > b) std::swap(a, b);
    std::string out;
    size_t last = std::string::npos;
    for (const auto& r : l.runs) {
        if ((r.style & kChatSpoiler) && !spoilers_open) continue;
        const size_t s = std::max<size_t>(a, r.begin), e = std::min<size_t>(b, r.end);
        if (s >= e) continue;
        if (last != std::string::npos) {
            // Entre um trecho e outro sobram marcadores (somem) e espaços ou quebras de linha (ficam)
            const std::string gap = l.text.substr(last, s - last);
            const size_t lines = static_cast<size_t>(std::count(gap.begin(), gap.end(), '\n'));
            if (lines > 0) out.append(lines, '\n');
            else if (gap.find(' ') != std::string::npos) out += ' ';
        }
        out.append(l.text, s, e - s);
        last = e;
    }
    return out;
}

} // namespace velox
