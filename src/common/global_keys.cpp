#include "common/global_keys.hpp"

#include <atomic>
#include <cstdint>

namespace velox::global_keys {
namespace {

std::atomic<bool> g_active{false};
std::atomic<uint8_t> g_down[256];
std::atomic<uint32_t> g_presses[256];
std::atomic<int> g_down_count{0};
#ifdef _WIN32
HWND g_hwnd = nullptr;
#endif

bool IsMouseVk(int vk) {
    return vk == 0x01 || vk == 0x02 || (vk >= 0x04 && vk <= 0x06);
}

void SetKey(int vk, bool down) {
    if (vk <= 0 || vk > 255) return;
    const uint8_t was = g_down[vk].exchange(down ? 1 : 0, std::memory_order_acq_rel);
    if (down && !was) {
        g_presses[vk].fetch_add(1, std::memory_order_acq_rel);
        g_down_count.fetch_add(1, std::memory_order_relaxed);
    } else if (!down && was) {
        g_down_count.fetch_sub(1, std::memory_order_relaxed);
    }
}

// Tecla genérica (sem lado) conta toque quando um dos lados desce e o outro estava solto
void SetSidedKey(int generic, int side_vk, int other_vk, bool down) {
    const bool other = g_down[other_vk].load(std::memory_order_acquire) != 0;
    SetKey(side_vk, down);
    SetKey(generic, down || other);
}

} // namespace

#ifdef _WIN32
bool Register(HWND hwnd) {
    RAWINPUTDEVICE rid{};
    rid.usUsagePage = 0x01; // Generic Desktop
    rid.usUsage = 0x06;     // Teclado
    rid.dwFlags = RIDEV_INPUTSINK;
    rid.hwndTarget = hwnd;
    if (!RegisterRawInputDevices(&rid, 1, sizeof(rid))) return false;
    g_hwnd = hwnd;
    g_active.store(true, std::memory_order_release);
    return true;
}

void Unregister() {
    if (!g_active.exchange(false)) return;
    RAWINPUTDEVICE rid{};
    rid.usUsagePage = 0x01;
    rid.usUsage = 0x06;
    rid.dwFlags = RIDEV_REMOVE;
    rid.hwndTarget = nullptr;
    RegisterRawInputDevices(&rid, 1, sizeof(rid));
    g_hwnd = nullptr;
}

void HandleRawInput(LPARAM lp) {
    RAWINPUT ri;
    UINT sz = sizeof(ri);
    if (GetRawInputData(reinterpret_cast<HRAWINPUT>(lp), RID_INPUT, &ri, &sz, sizeof(RAWINPUTHEADER)) == static_cast<UINT>(-1)) {
        return;
    }
    if (ri.header.dwType != RIM_TYPEKEYBOARD) return;
    const RAWKEYBOARD& kb = ri.data.keyboard;
    int vk = kb.VKey;
    if (vk <= 0 || vk >= 255) return; // 255 = tecla falsa de prefixo
    const bool down = (kb.Flags & RI_KEY_BREAK) == 0;
    const bool e0 = (kb.Flags & RI_KEY_E0) != 0;
    switch (vk) {
        case VK_SHIFT: {
            const bool right = (kb.MakeCode == 0x36);
            SetSidedKey(VK_SHIFT, right ? VK_RSHIFT : VK_LSHIFT, right ? VK_LSHIFT : VK_RSHIFT, down);
            return;
        }
        case VK_CONTROL:
            SetSidedKey(VK_CONTROL, e0 ? VK_RCONTROL : VK_LCONTROL, e0 ? VK_LCONTROL : VK_RCONTROL, down);
            return;
        case VK_MENU:
            SetSidedKey(VK_MENU, e0 ? VK_RMENU : VK_LMENU, e0 ? VK_LMENU : VK_RMENU, down);
            return;
        default:
            SetKey(vk, down);
            return;
    }
}
#endif

bool IsActive() {
    return g_active.load(std::memory_order_acquire);
}

bool IsDown(int vk) {
    if (vk <= 0 || vk > 255) return false;
#ifdef _WIN32
    if (!IsActive() || IsMouseVk(vk)) return (GetAsyncKeyState(vk) & 0x8000) != 0;
#endif
    return g_down[vk].load(std::memory_order_acquire) != 0;
}

bool ConsumePress(int vk) {
    if (vk <= 0 || vk > 255) return false;
#ifdef _WIN32
    if (!IsActive() || IsMouseVk(vk)) {
        // Sem Raw Input: borda pelo estado atual (comportamento antigo)
        const bool now = (GetAsyncKeyState(vk) & 0x8000) != 0;
        const uint8_t was = g_down[vk].exchange(now ? 1 : 0, std::memory_order_acq_rel);
        return now && !was;
    }
#endif
    return g_presses[vk].exchange(0, std::memory_order_acq_rel) != 0;
}

bool HasPress(int vk) {
    return vk > 0 && vk <= 255 && g_presses[vk].load(std::memory_order_acquire) != 0;
}

void RevalidateStuckKeys() {
#ifdef _WIN32
    if (!IsActive() || g_down_count.load(std::memory_order_relaxed) <= 0) return;
    for (int vk = 1; vk < 256; ++vk) {
        if (IsMouseVk(vk)) continue;
        if (g_down[vk].load(std::memory_order_relaxed) && (GetAsyncKeyState(vk) & 0x8000) == 0) {
            SetKey(vk, false);
        }
    }
#endif
}

void InjectForTest(int vk, bool down) {
    switch (vk) {
        case 0xA0: SetSidedKey(0x10, 0xA0, 0xA1, down); return; // VK_LSHIFT
        case 0xA1: SetSidedKey(0x10, 0xA1, 0xA0, down); return; // VK_RSHIFT
        default: SetKey(vk, down); return;
    }
}

void SetActiveForTest(bool active) {
    g_active.store(active, std::memory_order_release);
}

} // namespace velox::global_keys
