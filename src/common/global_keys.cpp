#include "common/global_keys.hpp"

#include <atomic>
#include <cstdint>
#ifdef _WIN32
#include <thread>
#endif

namespace velox::global_keys {
namespace {

std::atomic<bool> g_active{false};
std::atomic<uint8_t> g_down[256];
std::atomic<uint32_t> g_presses[256];
std::atomic<int> g_down_count{0};
#ifdef _WIN32
std::atomic<uint32_t> g_down_tick[256]; // quando desceu
#endif
std::atomic<uint8_t> g_has_consumer[256]; // teclas que alguém lê com ConsumePress: só elas acordam a interface
#ifdef _WIN32
std::thread g_thread;
std::atomic<DWORD> g_thread_id{0};
std::atomic<HWND> g_wake_hwnd{nullptr};
std::atomic<UINT> g_wake_msg{0};
HANDLE g_ui_thread = nullptr; // criado antes da thread das teclas e fechado depois dela
#endif

void WakeConsumer() {
#ifdef _WIN32
    const HWND hwnd = g_wake_hwnd.load(std::memory_order_acquire);
    if (!hwnd) return;
    // Com a CPU tomada pelo jogo, a interface em prioridade normal levaria até segundos para ganhar a vez
    if (g_ui_thread) SetThreadPriority(g_ui_thread, THREAD_PRIORITY_TIME_CRITICAL);
    PostMessageW(hwnd, g_wake_msg.load(std::memory_order_relaxed), 0, 0);
#endif
}

bool IsMouseVk(int vk) {
    return vk == 0x01 || vk == 0x02 || (vk >= 0x04 && vk <= 0x06);
}

void SetKey(int vk, bool down) {
    if (vk <= 0 || vk > 255) return;
#ifdef _WIN32
    if (down && !g_down[vk].load(std::memory_order_relaxed)) g_down_tick[vk].store(GetTickCount(), std::memory_order_relaxed);
#endif
    const uint8_t was = g_down[vk].exchange(down ? 1 : 0, std::memory_order_acq_rel);
    if (down && !was) {
        g_presses[vk].fetch_add(1, std::memory_order_acq_rel);
        g_down_count.fetch_add(1, std::memory_order_relaxed);
        if (g_has_consumer[vk].load(std::memory_order_relaxed)) WakeConsumer();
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
namespace {

bool RegisterKeyboard(HWND target) {
    RAWINPUTDEVICE rid{};
    rid.usUsagePage = 0x01; // Generic Desktop
    rid.usUsage = 0x06;     // Teclado
    rid.dwFlags = target ? RIDEV_INPUTSINK : RIDEV_REMOVE;
    rid.hwndTarget = target;
    return RegisterRawInputDevices(&rid, 1, sizeof(rid)) != FALSE;
}

void HandleRawInput(LPARAM lp);

void KeyThread(HANDLE ready) {
    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_TIME_CRITICAL);
    // Janela só de mensagens: não aparece em lugar nenhum, existe para o Windows ter onde entregar as teclas
    HWND wnd = CreateWindowExW(0, L"STATIC", L"", 0, 0, 0, 0, 0, HWND_MESSAGE, nullptr, GetModuleHandleW(nullptr), nullptr);
    g_thread_id.store(GetCurrentThreadId());
    g_active.store(wnd && RegisterKeyboard(wnd), std::memory_order_release);
    SetEvent(ready);
    if (IsActive()) {
        MSG msg;
        while (GetMessageW(&msg, nullptr, 0, 0) > 0) {
            if (msg.message == WM_INPUT) HandleRawInput(msg.lParam);
            DispatchMessageW(&msg); // o DefWindowProc solta o pacote do WM_INPUT
        }
        RegisterKeyboard(nullptr);
    }
    if (wnd) DestroyWindow(wnd);
}

} // namespace

void SetWakeForTest(HWND wake_hwnd, UINT wake_msg) {
    g_wake_hwnd.store(nullptr, std::memory_order_release);
    if (g_ui_thread) CloseHandle(g_ui_thread);
    g_ui_thread = nullptr;
    if (!wake_hwnd) return;
    DuplicateHandle(GetCurrentProcess(), GetCurrentThread(), GetCurrentProcess(), &g_ui_thread, THREAD_SET_INFORMATION, FALSE, 0);
    g_wake_msg.store(wake_msg, std::memory_order_relaxed);
    g_wake_hwnd.store(wake_hwnd, std::memory_order_release);
}

bool Start(HWND wake_hwnd, UINT wake_msg) {
    if (g_thread.joinable()) return IsActive();
    SetWakeForTest(wake_hwnd, wake_msg);
    const HANDLE ready = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    g_thread = std::thread(KeyThread, ready);
    WaitForSingleObject(ready, INFINITE);
    CloseHandle(ready);
    return IsActive();
}

void Stop() {
    if (g_thread.joinable()) {
        PostThreadMessageW(g_thread_id.load(), WM_QUIT, 0, 0);
        g_thread.join();
    }
    g_active.store(false, std::memory_order_release);
    SetWakeForTest(nullptr, 0);
}

void HotkeyHandled() {
    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_NORMAL);
}

namespace {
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
} // namespace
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
    g_has_consumer[vk].store(1, std::memory_order_relaxed);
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

void RevalidateStuckKeys() {
#ifdef _WIN32
    if (!IsActive() || g_down_count.load(std::memory_order_relaxed) <= 0) return;
    for (int vk = 1; vk < 256; ++vk) {
        if (IsMouseVk(vk)) continue;
        // Recém-apertada não conta como presa: a nossa thread pode ver a tecla antes de o GetAsyncKeyState mudar
        if (g_down[vk].load(std::memory_order_acquire) && GetTickCount() - g_down_tick[vk].load(std::memory_order_relaxed) > 500u &&
            (GetAsyncKeyState(vk) & 0x8000) == 0) {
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
