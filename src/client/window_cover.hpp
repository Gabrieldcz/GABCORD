#pragma once

#include <windows.h>
#include <dwmapi.h>

#include <vector>

namespace velox {

// Os retângulos de cima tapam a janela inteira? (dois jogos lado a lado também contam)
inline bool RectsCoverAll(const RECT& me, const std::vector<RECT>& above) {
    if (IsRectEmpty(&me)) return false;
    std::vector<RECT> left{me}; // pedaços ainda visíveis
    for (const RECT& c : above) {
        std::vector<RECT> next;
        for (const RECT& r : left) {
            RECT i;
            if (!IntersectRect(&i, &r, &c)) { next.push_back(r); continue; }
            if (r.top < i.top) next.push_back({r.left, r.top, r.right, i.top});
            if (i.bottom < r.bottom) next.push_back({r.left, i.bottom, r.right, r.bottom});
            if (r.left < i.left) next.push_back({r.left, i.top, i.left, i.bottom});
            if (i.right < r.right) next.push_back({i.right, i.top, r.right, i.bottom});
        }
        left.swap(next);
        if (left.empty()) return true;
        if (left.size() > 64) return false; // mosaico de janelinhas: não vale a conta
    }
    return false;
}

// A janela está visível para o Windows, mas outras janelas opacas a tapam por inteiro (jogo em tela cheia,
// navegador maximizado). A swapchain flip só avisa isso em parte dos casos. Na dúvida responde "não".
inline bool IsWindowFullyCovered(HWND hwnd) {
    auto bounds = [](HWND h, RECT& r) {
        return SUCCEEDED(DwmGetWindowAttribute(h, DWMWA_EXTENDED_FRAME_BOUNDS, &r, sizeof(r))) || GetWindowRect(h, &r);
    };
    RECT me{};
    if (!bounds(hwnd, me)) return false;
    std::vector<RECT> above;
    int guard = 0;
    for (HWND h = GetWindow(hwnd, GW_HWNDPREV); h && guard < 1000; h = GetWindow(h, GW_HWNDPREV), ++guard) {
        if (!IsWindowVisible(h) || IsIconic(h)) continue;
        RECT quick{}, hit;
        if (!GetWindowRect(h, &quick) || !IntersectRect(&hit, &quick, &me)) continue;
        // Transparentes, sobreposições e janelas recortadas não tapam de verdade
        const LONG_PTR ex = GetWindowLongPtrW(h, GWL_EXSTYLE);
        if (ex & (WS_EX_TRANSPARENT | WS_EX_NOREDIRECTIONBITMAP)) continue;
        if (ex & WS_EX_LAYERED) {
            BYTE alpha = 0;
            DWORD flags = 0;
            if (!GetLayeredWindowAttributes(h, nullptr, &alpha, &flags) || flags != LWA_ALPHA || alpha != 255) continue;
        }
        DWORD cloaked = 0; // outra área de trabalho, app suspenso
        if (SUCCEEDED(DwmGetWindowAttribute(h, DWMWA_CLOAKED, &cloaked, sizeof(cloaked))) && cloaked != 0) continue;
        RECT rgn{};
        if (GetWindowRgnBox(h, &rgn) != ERROR) continue;
        RECT r{};
        if (bounds(h, r)) above.push_back(r);
    }
    return RectsCoverAll(me, above);
}

} // namespace velox
