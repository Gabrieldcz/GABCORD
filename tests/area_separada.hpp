#pragma once

#include <windows.h>

#include <string>

// Uma "estação" do Windows só para o teste, com a própria área de transferência: copiar e colar de verdade, pelas
// mesmas chamadas do app, sem encostar no que a pessoa tiver copiado
struct PrivateClipboard {
    HWINSTA old = GetProcessWindowStation();
    HWINSTA mine = CreateWindowStationW(nullptr, 0, WINSTA_ALL_ACCESS, nullptr);
    bool ok = mine && SetProcessWindowStation(mine) != FALSE;
    ~PrivateClipboard() {
        if (ok) SetProcessWindowStation(old);
        if (mine) CloseWindowStation(mine);
    }
};

// O texto que está na área de transferência em uso ("" = não tem texto)
inline std::string ClipboardText() {
    std::string text;
    if (!OpenClipboard(nullptr)) return text;
    if (HANDLE d = GetClipboardData(CF_UNICODETEXT)) {
        const std::wstring ws = static_cast<const wchar_t*>(GlobalLock(d));
        text.resize(ws.size() * 4);
        text.resize(static_cast<size_t>(WideCharToMultiByte(CP_UTF8, 0, ws.data(), static_cast<int>(ws.size()), text.data(),
                                                            static_cast<int>(text.size()), nullptr, nullptr)));
        GlobalUnlock(d);
    }
    CloseClipboard();
    return text;
}
