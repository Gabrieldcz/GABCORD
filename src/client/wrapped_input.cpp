#include "client/wrapped_input.hpp"

#include "common/chat_extras.hpp"

#include <imgui_internal.h>

#include <algorithm>
#include <cmath>
#include <cstring>

namespace velox {

namespace {

// Lê um caractere UTF-8 em text[i]; devolve quantos bytes ele tem (no mínimo 1)
size_t NextChar(const std::string& text, size_t i, unsigned int& cp) {
    cp = 0;
    const int n = ImTextCharFromUtf8(&cp, text.c_str() + i, text.c_str() + text.size());
    return static_cast<size_t>(std::max(1, n));
}

size_t PrevChar(const std::string& text, size_t i) {
    if (i == 0) return 0;
    --i;
    while (i > 0 && (static_cast<unsigned char>(text[i]) & 0xC0) == 0x80) --i;
    return i;
}

// Fim da linha para o cursor: antes do Enter ou do espaço que sobrou na quebra
size_t CaretEnd(const std::string& text, const std::vector<WrapLine>& lines, size_t li) {
    const WrapLine& l = lines[li];
    if (l.end > l.begin && text[l.end - 1] == '\n') return l.end - 1;
    if (li + 1 < lines.size() && l.end > l.begin) return PrevChar(text, l.end);
    return l.end;
}

bool IsWordByte(unsigned char c) {
    return c >= 0x80 || (c >= '0' && c <= '9') || (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || c == '_';
}

CharAdvance FontAdvance() {
    ImFont* f = ImGui::GetFont();
    const float k = f->FontSize > 0.0f ? ImGui::GetFontSize() / f->FontSize : 1.0f;
    return [f, k](unsigned int cp) { return cp == '\r' ? 0.0f : f->GetCharAdvance(static_cast<ImWchar>(cp)) * k; };
}

void Layout(WrappedInputState& st, const char* text, float wrap_w) {
    const float fs = ImGui::GetFontSize();
    if (st.laid_w == wrap_w && st.laid_font == fs && st.laid_text == text) return;
    st.laid_text = text;
    st.laid_w = wrap_w;
    st.laid_font = fs;
    st.lines = WrapText(st.laid_text, wrap_w, FontAdvance());
}

size_t HitTest(const WrappedInputState& st, ImVec2 p) {
    const float lh = ImGui::GetTextLineHeight();
    const int li = std::clamp(static_cast<int>(std::floor((p.y - st.text_pos.y + st.scroll_y) / lh)), 0,
                              static_cast<int>(st.lines.size()) - 1);
    const size_t l = static_cast<size_t>(li);
    return std::min(WrapHit(st.laid_text, st.lines[l], p.x - st.text_pos.x, FontAdvance()), CaretEnd(st.laid_text, st.lines, l));
}

void Select(ImGuiInputTextCallbackData* d, size_t from, size_t to) {
    d->SelectionStart = static_cast<int>(from);
    d->SelectionEnd = d->CursorPos = static_cast<int>(to);
}

// Atalhos de formatação: devolve true se mudou o texto
bool FormatKeys(ImGuiInputTextCallbackData* d) {
    const ImGuiIO& io = ImGui::GetIO();
    if (!io.KeyCtrl || io.KeyAlt) return false;
    const char* mark = nullptr;
    if (!io.KeyShift && ImGui::IsKeyPressed(ImGuiKey_B, false)) mark = "**";
    else if (!io.KeyShift && ImGui::IsKeyPressed(ImGuiKey_I, false)) mark = "*";
    else if (!io.KeyShift && ImGui::IsKeyPressed(ImGuiKey_E, false)) mark = "`";
    else if (io.KeyShift && ImGui::IsKeyPressed(ImGuiKey_X, false)) mark = "~~";
    if (!mark) return false;
    std::string text(d->Buf, static_cast<size_t>(d->BufTextLen));
    size_t a = static_cast<size_t>(std::min(d->SelectionStart, d->SelectionEnd));
    size_t b = static_cast<size_t>(std::max(d->SelectionStart, d->SelectionEnd));
    if (a == b) a = b = static_cast<size_t>(d->CursorPos);
    WrapSelection(text, a, b, mark, mark);
    if (text.size() + 1 > static_cast<size_t>(d->BufSize)) return false;
    d->DeleteChars(0, d->BufTextLen);
    d->InsertChars(0, text.c_str());
    Select(d, a, b);
    return true;
}

// Depois que o ImGui tratou as teclas: troca o que ele fez pela versão com quebra de linha
void FixCursor(ImGuiInputTextCallbackData* d, WrappedInputState& st) {
    const ImGuiIO& io = ImGui::GetIO();
    const bool formatted = st.format_keys && FormatKeys(d);
    const bool text_changed = formatted || st.laid_text.size() != static_cast<size_t>(d->BufTextLen) ||
                              std::memcmp(st.laid_text.data(), d->Buf, st.laid_text.size()) != 0;
    if (text_changed) {
        Layout(st, d->Buf, st.laid_w);
        st.dragging = false;
    }
    const size_t prev = std::min(static_cast<size_t>(std::max(0, st.cursor)), st.laid_text.size());

    if (st.set_cursor >= 0) {
        const size_t at = std::min(static_cast<size_t>(st.set_cursor), st.laid_text.size());
        const size_t from = st.set_sel_from >= 0 ? std::min(static_cast<size_t>(st.set_sel_from), at) : at;
        st.set_cursor = st.set_sel_from = -1;
        st.dragging = false;
        Select(d, from, at);
    } else if (io.MouseClicked[0] && ImGui::IsMouseHoveringRect(st.frame_min, st.frame_max, false)) {
        const size_t at = HitTest(st, io.MousePos);
        st.dragging = false;
        st.hold_selection = io.MouseClickedCount[0] >= 2;
        if (io.MouseClickedCount[0] >= 3) { // três cliques: a linha toda
            const size_t a = at == 0 ? std::string::npos : st.laid_text.rfind('\n', at - 1);
            const size_t b = st.laid_text.find('\n', at);
            Select(d, a == std::string::npos ? 0 : a + 1, b == std::string::npos ? st.laid_text.size() : b);
        } else if (io.MouseClickedCount[0] == 2) { // dois: a palavra
            size_t a = at, b = at;
            while (a > 0 && IsWordByte(static_cast<unsigned char>(st.laid_text[a - 1]))) --a;
            while (b < st.laid_text.size() && IsWordByte(static_cast<unsigned char>(st.laid_text[b]))) ++b;
            Select(d, a, b);
        } else {
            st.drag_anchor = io.KeyShift ? (st.sel_start != st.sel_end ? st.sel_start : static_cast<int>(prev)) : static_cast<int>(at);
            st.dragging = true;
            Select(d, static_cast<size_t>(st.drag_anchor), at);
        }
    } else if (st.hold_selection && io.MouseDown[0]) {
        Select(d, static_cast<size_t>(st.sel_start), static_cast<size_t>(st.sel_end));
    } else if (st.dragging && io.MouseDown[0]) {
        Select(d, static_cast<size_t>(st.drag_anchor), HitTest(st, io.MousePos));
    } else if (!text_changed && !io.KeyCtrl && !io.KeyAlt) {
        const bool up = ImGui::IsKeyPressed(ImGuiKey_UpArrow), down = ImGui::IsKeyPressed(ImGuiKey_DownArrow);
        const bool home = ImGui::IsKeyPressed(ImGuiKey_Home), end = ImGui::IsKeyPressed(ImGuiKey_End);
        if (up || down || home || end) {
            size_t to = prev;
            if (st.list_count > 0 && (up || down)) { // as setas são da lista aberta: o cursor fica onde está
                st.list_sel = (st.list_sel + (down ? 1 : st.list_count - 1)) % st.list_count;
                st.list_moved = true;
                Select(d, prev, prev);
            } else {
                const CharAdvance adv = FontAdvance();
                const size_t li = WrapLineAt(st.laid_text, st.lines, prev);
                if (home) {
                    to = st.lines[li].begin;
                } else if (end) {
                    to = CaretEnd(st.laid_text, st.lines, li);
                } else if ((up && li == 0) || (down && li + 1 == st.lines.size())) {
                    to = up ? 0 : st.laid_text.size();
                } else {
                    const float x = st.keep_x >= 0.0f ? st.keep_x : WrapXAt(st.laid_text, st.lines[li], prev, adv);
                    const size_t nl = up ? li - 1 : li + 1;
                    to = std::min(WrapHit(st.laid_text, st.lines[nl], x, adv), CaretEnd(st.laid_text, st.lines, nl));
                    st.keep_x = x;
                }
                if (home || end) st.keep_x = -1.0f;
                const size_t from = st.sel_start != st.sel_end ? static_cast<size_t>(st.sel_start) : prev;
                Select(d, io.KeyShift ? from : to, to);
            }
        } else if (d->CursorPos != st.cursor) {
            st.keep_x = -1.0f;
        }
    } else {
        st.keep_x = -1.0f;
    }
    if (!io.MouseDown[0]) st.dragging = st.hold_selection = false;
    if (d->CursorPos != st.cursor || text_changed) st.blink = 0.0f;
    st.cursor = d->CursorPos;
    st.sel_start = d->SelectionStart;
    st.sel_end = d->SelectionEnd;
}

int Callback(ImGuiInputTextCallbackData* d) {
    WrappedInputState& st = *static_cast<WrappedInputState*>(d->UserData);
    if (d->EventFlag == ImGuiInputTextFlags_CallbackCompletion) {
        if (st.on_tab) st.on_tab(d);
        if (d->BufDirty) Layout(st, d->Buf, st.laid_w);
        st.cursor = d->CursorPos;
        st.sel_start = d->SelectionStart;
        st.sel_end = d->SelectionEnd;
    } else {
        FixCursor(d, st);
    }
    return 0;
}

} // namespace

std::vector<WrapLine> WrapText(const std::string& text, float width, const CharAdvance& adv) {
    std::vector<WrapLine> out;
    size_t begin = 0, after_space = 0;
    float x = 0.0f, x_after_space = 0.0f;
    for (size_t i = 0; i < text.size();) {
        unsigned int cp = 0;
        const size_t n = NextChar(text, i, cp);
        if (cp == '\n') {
            out.push_back({begin, i + n});
            i += n;
            begin = after_space = i;
            x = x_after_space = 0.0f;
            continue;
        }
        const float a = adv(cp);
        if (cp != ' ' && x + a > width && i > begin) { // o espaço do fim pode passar da borda: ninguém vê
            const size_t cut = after_space > begin ? after_space : i; // palavra maior que a linha: corta nela mesma
            x = after_space > begin ? x - x_after_space : 0.0f;
            out.push_back({begin, cut});
            begin = after_space = cut;
            x_after_space = 0.0f;
        }
        x += a;
        i += n;
        if (cp == ' ') {
            after_space = i;
            x_after_space = x;
        }
    }
    out.push_back({begin, text.size()});
    return out;
}

size_t WrapLineAt(const std::string&, const std::vector<WrapLine>& lines, size_t index) {
    for (size_t i = 0; i + 1 < lines.size(); ++i) {
        if (index < lines[i].end) return i;
    }
    return lines.empty() ? 0 : lines.size() - 1;
}

float WrapXAt(const std::string& text, const WrapLine& line, size_t index, const CharAdvance& adv) {
    float x = 0.0f;
    for (size_t i = line.begin; i < std::min(index, line.end);) {
        unsigned int cp = 0;
        i += NextChar(text, i, cp);
        if (cp != '\n') x += adv(cp);
    }
    return x;
}

size_t WrapHit(const std::string& text, const WrapLine& line, float x, const CharAdvance& adv) {
    float cx = 0.0f;
    for (size_t i = line.begin; i < line.end;) {
        unsigned int cp = 0;
        const size_t n = NextChar(text, i, cp);
        if (cp == '\n') return i;
        const float a = adv(cp);
        if (x < cx + a * 0.5f) return i;
        cx += a;
        i += n;
    }
    return line.end;
}

int WrappedInputLines(WrappedInputState& st, const char* text, float field_width, float pad_x) {
    Layout(st, text, std::max(20.0f, field_width - pad_x * 2.0f));
    return static_cast<int>(st.lines.size());
}

bool InputTextWrapped(const char* id, char* buf, size_t buf_size, float width, int max_lines, ImVec2 pad, WrappedInputState& st) {
    ImGuiIO& io = ImGui::GetIO();
    const int n_lines = WrappedInputLines(st, buf, width, pad.x);
    const float lh = ImGui::GetTextLineHeight();
    const float view_h = lh * static_cast<float>(std::clamp(n_lines, 1, std::max(1, max_lines)));
    const ImVec2 size(width, view_h + pad.y * 2.0f);
    const ImVec2 p0 = ImGui::GetCursorScreenPos();
    const ImVec2 p1(p0.x + size.x, p0.y + size.y);
    st.frame_min = p0;
    st.frame_max = p1;
    st.text_pos = ImVec2(p0.x + pad.x, p0.y + pad.y);

    const ImU32 col_text = ImGui::GetColorU32(ImGuiCol_Text);
    const ImU32 col_sel = ImGui::GetColorU32(ImGuiCol_TextSelectedBg);
    const ImU32 col_bar = ImGui::GetColorU32(ImGuiCol_ScrollbarGrab);
    ImGui::RenderFrame(p0, p1, ImGui::GetColorU32(ImGuiCol_FrameBg), true, ImGui::GetStyle().FrameRounding);

    // Esc no InputText volta o texto para o que era ao ganhar o foco: apagava a mensagem que estava sendo escrita
    st.escaped = st.active && ImGui::IsKeyPressed(ImGuiKey_Escape, false);
    std::string keep;
    const int keep_cursor = st.cursor;
    if (st.escaped) keep = buf;

    // Só no Enter: com o Ctrl "apertado" o ImGui ignora as letras, e Shift+letra (maiúscula, @, ?) não saía
    const bool saved_ctrl = io.KeyCtrl;
    if (io.KeyShift && !io.KeyCtrl && (ImGui::IsKeyDown(ImGuiKey_Enter) || ImGui::IsKeyDown(ImGuiKey_KeypadEnter))) {
        io.KeyCtrl = true;
    }
    const ImVec4 none(0.0f, 0.0f, 0.0f, 0.0f);
    for (ImGuiCol c : {ImGuiCol_FrameBg, ImGuiCol_Text, ImGuiCol_TextSelectedBg, ImGuiCol_Border, ImGuiCol_ScrollbarBg,
                       ImGuiCol_ScrollbarGrab, ImGuiCol_ScrollbarGrabHovered, ImGuiCol_ScrollbarGrabActive}) {
        ImGui::PushStyleColor(c, none);
    }
    ImGui::PushStyleVar(ImGuiStyleVar_FramePadding, pad);
    ImGui::PushStyleVar(ImGuiStyleVar_ScrollbarSize, 1.0f);
    const bool submitted = ImGui::InputTextMultiline(
        id, buf, buf_size, size,
        ImGuiInputTextFlags_EnterReturnsTrue | ImGuiInputTextFlags_CtrlEnterForNewLine | ImGuiInputTextFlags_NoHorizontalScroll |
            ImGuiInputTextFlags_CallbackCompletion | ImGuiInputTextFlags_CallbackAlways,
        Callback, &st);
    ImGui::PopStyleVar(2);
    ImGui::PopStyleColor(8);
    io.KeyCtrl = saved_ctrl;
    if (st.escaped) {
        ImStrncpy(buf, keep.c_str(), buf_size);
        st.cursor = keep_cursor;
        st.sel_start = st.sel_end = keep_cursor;
    }
    st.active = ImGui::IsItemActive();
    const bool hovered = ImGui::IsMouseHoveringRect(p0, p1);

    WrappedInputLines(st, buf, width, pad.x); // o texto pode ter mudado agora
    st.cursor = std::min(st.cursor, static_cast<int>(st.laid_text.size()));
    const CharAdvance adv = FontAdvance();
    const size_t cur_line = WrapLineAt(st.laid_text, st.lines, static_cast<size_t>(st.cursor));
    const float content_h = lh * static_cast<float>(st.lines.size());
    // Linha nova neste quadro: o campo cresce no próximo, sem rolar (senão a primeira linha piscava)
    const float max_scroll = static_cast<int>(st.lines.size()) <= max_lines ? 0.0f : std::max(0.0f, content_h - view_h);
    if (hovered && io.MouseWheel != 0.0f && max_scroll > 0.0f) {
        st.scroll_y -= io.MouseWheel * lh * 2.0f;
    } else if (st.active && st.blink == 0.0f) { // o cursor acabou de se mexer: traz ele para a vista
        const float cy = lh * static_cast<float>(cur_line);
        if (cy < st.scroll_y) st.scroll_y = cy;
        if (cy + lh > st.scroll_y + view_h) st.scroll_y = cy + lh - view_h;
    }
    st.scroll_y = std::clamp(st.scroll_y, 0.0f, max_scroll);

    ImDrawList* dl = ImGui::GetWindowDrawList();
    dl->PushClipRect(ImVec2(p0.x + 1.0f, p0.y + pad.y - 1.0f), ImVec2(p1.x - 1.0f, p1.y - pad.y + 2.0f), true);
    const size_t sa = static_cast<size_t>(std::max(0, std::min(st.sel_start, st.sel_end)));
    const size_t sb = static_cast<size_t>(std::max(0, std::max(st.sel_start, st.sel_end)));
    for (size_t i = 0; i < st.lines.size(); ++i) {
        const WrapLine& l = st.lines[i];
        const float y = st.text_pos.y + lh * static_cast<float>(i) - st.scroll_y;
        if (y + lh < p0.y || y > p1.y) continue;
        if (st.active && sa < sb && sa < l.end && sb > l.begin) {
            const float xa = WrapXAt(st.laid_text, l, std::max(sa, l.begin), adv);
            const float xb = WrapXAt(st.laid_text, l, std::min(sb, l.end), adv);
            dl->AddRectFilled(ImVec2(st.text_pos.x + xa, y), ImVec2(st.text_pos.x + std::max(xb, xa + lh * 0.25f), y + lh), col_sel);
        }
        size_t e = l.end;
        while (e > l.begin && (st.laid_text[e - 1] == '\n' || st.laid_text[e - 1] == '\r')) --e;
        if (e > l.begin) dl->AddText(ImVec2(st.text_pos.x, y), col_text, st.laid_text.c_str() + l.begin, st.laid_text.c_str() + e);
    }
    if (st.active) {
        st.blink += io.DeltaTime;
        const float cx = std::floor(st.text_pos.x + std::min(WrapXAt(st.laid_text, st.lines[cur_line], static_cast<size_t>(st.cursor), adv),
                                                             std::max(0.0f, width - pad.x * 2.0f)));
        const float cy = std::floor(st.text_pos.y + lh * static_cast<float>(cur_line) - st.scroll_y);
        if (!io.ConfigInputTextCursorBlink || std::fmod(st.blink, 1.2f) <= 0.8f) {
            dl->AddLine(ImVec2(cx, cy + 0.5f), ImVec2(cx, cy + lh - 0.5f), col_text);
        }
        ImGui::GetCurrentContext()->PlatformImeData.InputPos = ImVec2(cx - 1.0f, cy);
    }
    dl->PopClipRect();
    if (max_scroll > 0.0f) {
        const float track = size.y - pad.y;
        const float grab = std::max(lh, track * view_h / content_h);
        const float gy = p0.y + pad.y * 0.5f + (track - grab) * (st.scroll_y / max_scroll);
        dl->AddRectFilled(ImVec2(p1.x - 5.0f, gy), ImVec2(p1.x - 2.0f, gy + grab), col_bar, 2.0f);
    }
    return submitted;
}

} // namespace velox
