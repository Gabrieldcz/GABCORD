#include "client/app_ui.hpp"
#include "client/app_updater.hpp"
#include "client/client_core.hpp"
#include "client/frame_pacing.hpp"
#include "client/process_power.hpp"
#include "client/media_cache.hpp"
#include "client/theme_icon_gen.hpp"
#include "client/window_cover.hpp"
#include "common/app_paths.hpp"
#include "common/app_version.hpp"
#include "common/global_keys.hpp"

#include <windows.h>
#include <d3d11.h>
#include <dwmapi.h>
#include <dxgi1_3.h>
#include <dxgi1_5.h>
#include <imgui.h>
#include <imgui_impl_dx11.h>
#include <imgui_impl_win32.h>
#include <shellapi.h>

#include <chrono>
#include <cstdio>
#include <cstring>
#include <functional>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#ifndef DWMWA_USE_IMMERSIVE_DARK_MODE
#define DWMWA_USE_IMMERSIVE_DARK_MODE 20
#endif
#ifndef DWMWA_CAPTION_COLOR
#define DWMWA_CAPTION_COLOR 35
#endif
#ifndef DWMWA_TEXT_COLOR
#define DWMWA_TEXT_COLOR 36
#endif

extern IMGUI_IMPL_API LRESULT ImGui_ImplWin32_WndProcHandler(HWND hWnd, UINT msg, WPARAM wParam, LPARAM lParam);

namespace {

constexpr wchar_t kGabcordWndClass[] = L"GabcordClientWindow";
constexpr ULONG_PTR kCopyDataInviteLink = 0x47414231u; // 'GAB1'
constexpr UINT WM_TRAYICON = WM_APP + 101;
constexpr UINT WM_STATE_WAKE = WM_APP + 102;
constexpr UINT_PTR kModalTimer = 1;
constexpr UINT WM_HOTKEY_WAKE = WM_APP + 103; // atalho global apertado (vem da thread das teclas)
constexpr UINT kTrayIconId = 1;
constexpr UINT kCmdTrayOpen = 4001;
constexpr UINT kCmdTrayMute = 4002;
constexpr UINT kCmdTrayDeafen = 4003;
constexpr UINT kCmdTrayLeaveCall = 4004;
constexpr UINT kCmdTrayExit = 4005;

ID3D11Device* g_d3d_device = nullptr;
ID3D11DeviceContext* g_d3d_ctx = nullptr;
IDXGISwapChain* g_swap_chain = nullptr;
ID3D11RenderTargetView* g_main_rtv = nullptr;
bool g_allow_tearing = false;
UINT g_swapchain_flags = 0;
bool g_swapchain_occluded = false;
UINT g_resize_w = 0;
UINT g_resize_h = 0;
UINT g_pending_dpi = 0;
DWORD g_last_input_tick = 0;
INT g_gpu_priority = 0;
HANDLE g_frame_ready = nullptr; // o monitor já pegou o quadro anterior: dá para desenhar o próximo sem esperar no Present
bool g_hotkey_pressed = false;  // atalho global esperando o TickUi
bool g_state_changed = false;   // o ClientCore avisou de estado novo (WM_STATE_WAKE): o TickUi roda sem esperar a ronda
bool g_in_sizemove = false;
DWORD g_last_action_tick = 0;  // último clique ou giro da roda
std::function<void()> g_modal_frame; // desenha enquanto o Windows segura o laço (arrastando a janela, menu da bandeja)
bool g_mouse_moved = false;     // o mouse andou por cima sem botão apertado (pede quadro, mas sem pressa)
bool g_redraw_requested = true; // clique, tecla, roda, mouse ou evento da janela ainda não desenhado
bool g_force_exit = false;
bool g_tray_installed = false;
bool g_shown_tray_hint = false;
UINT g_wm_taskbar_created = 0;
HICON g_current_tray_icon = nullptr;
NOTIFYICONDATAW g_tray_nid{};
velox::ClientCore* g_core_ptr = nullptr;

std::wstring Utf8ToWideMain(const std::string& s) {
    if (s.empty()) return {};
    int len = MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), nullptr, 0);
    if (len <= 0) return {};
    std::wstring out(static_cast<size_t>(len), L'\0');
    MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), out.data(), len);
    return out;
}

void InstallTrayIcon(HWND hwnd, HICON icon) {
    g_current_tray_icon = icon ? icon : LoadIconW(nullptr, IDI_APPLICATION);
    std::memset(&g_tray_nid, 0, sizeof(g_tray_nid));
    g_tray_nid.cbSize = sizeof(g_tray_nid);
    g_tray_nid.hWnd = hwnd;
    g_tray_nid.uID = kTrayIconId;
    g_tray_nid.uFlags = NIF_MESSAGE | NIF_ICON | NIF_TIP;
    g_tray_nid.uCallbackMessage = WM_TRAYICON;
    g_tray_nid.hIcon = g_current_tray_icon;
    wcsncpy_s(g_tray_nid.szTip, L"GABCORD", _TRUNCATE);
    g_tray_installed = (Shell_NotifyIconW(NIM_ADD, &g_tray_nid) != FALSE);
}

void UpdateTrayIcon(HICON icon) {
    if (!icon) return;
    g_current_tray_icon = icon;
    if (!g_tray_installed) return;
    g_tray_nid.hIcon = icon;
    g_tray_nid.uFlags = NIF_ICON;
    Shell_NotifyIconW(NIM_MODIFY, &g_tray_nid);
}

void UpdateTrayTooltip(const wchar_t* tip) {
    if (!g_tray_installed || !tip) return;
    if (std::wcscmp(g_tray_nid.szTip, tip) == 0) return;
    g_tray_nid.uFlags = NIF_TIP;
    wcsncpy_s(g_tray_nid.szTip, tip, _TRUNCATE);
    Shell_NotifyIconW(NIM_MODIFY, &g_tray_nid);
}

void RemoveTrayIcon() {
    if (g_tray_installed) {
        Shell_NotifyIconW(NIM_DELETE, &g_tray_nid);
        g_tray_installed = false;
    }
}

void ShowTrayBalloon(const std::string& title, const std::string& body) {
    if (!g_tray_installed) return;
    NOTIFYICONDATAW nid = g_tray_nid;
    nid.uFlags = NIF_INFO;
    nid.dwInfoFlags = NIIF_INFO | NIIF_NOSOUND;
    std::wstring wt = Utf8ToWideMain(title);
    std::wstring wb = Utf8ToWideMain(body);
    wcsncpy_s(nid.szInfoTitle, wt.c_str(), _TRUNCATE);
    wcsncpy_s(nid.szInfo, wb.c_str(), _TRUNCATE);
    Shell_NotifyIconW(NIM_MODIFY, &nid);
}

void RestoreMainWindow(HWND hwnd) {
    ShowWindow(hwnd, SW_SHOW);
    if (IsIconic(hwnd)) ShowWindow(hwnd, SW_RESTORE);
    SetForegroundWindow(hwnd);
    g_last_input_tick = GetTickCount();
}

void ShowTrayContextMenu(HWND hwnd) {
    HMENU menu = CreatePopupMenu();
    if (!menu) return;
    const bool muted = g_core_ptr ? g_core_ptr->IsMuted() : false;
    const bool deafened = g_core_ptr ? g_core_ptr->IsDeafened() : false;
    bool in_call = false;
    if (g_core_ptr) {
        auto snap = g_core_ptr->GetSnapshotPtr();
        in_call = (snap && snap->active_voice_channel_id != 0);
    }
    AppendMenuW(menu, MF_STRING, kCmdTrayOpen, L"Abrir GABCORD");
    SetMenuDefaultItem(menu, kCmdTrayOpen, FALSE);
    AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);
    AppendMenuW(menu, MF_STRING | (muted ? MF_CHECKED : MF_UNCHECKED), kCmdTrayMute,
                muted ? L"Desmutar microfone" : L"Mutar microfone");
    AppendMenuW(menu, MF_STRING | (deafened ? MF_CHECKED : MF_UNCHECKED), kCmdTrayDeafen,
                deafened ? L"Reativar áudio" : L"Ensurdecer");
    AppendMenuW(menu, MF_STRING | (in_call ? MF_ENABLED : MF_GRAYED), kCmdTrayLeaveCall, L"Sair da call");
    AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);
    AppendMenuW(menu, MF_STRING, kCmdTrayExit, L"Fechar GABCORD");

    POINT pt{};
    GetCursorPos(&pt);
    SetForegroundWindow(hwnd);
    TrackPopupMenu(menu, TPM_RIGHTBUTTON | TPM_BOTTOMALIGN | TPM_LEFTALIGN, pt.x, pt.y, 0, hwnd, nullptr);
    PostMessageW(hwnd, WM_NULL, 0, 0);
    DestroyMenu(menu);
}

LONG WINAPI GabUnhandledExceptionFilter(EXCEPTION_POINTERS* ep) {
    char buf[256];
    DWORD code = (ep && ep->ExceptionRecord) ? ep->ExceptionRecord->ExceptionCode : 0;
    void* addr = (ep && ep->ExceptionRecord) ? ep->ExceptionRecord->ExceptionAddress : nullptr;
    std::snprintf(buf, sizeof(buf), "[CRASH] Unhandled SEH exception code=0x%08lX addr=%p",
                  static_cast<unsigned long>(code), addr);
    velox::AppendAppLog(buf);
    return EXCEPTION_EXECUTE_HANDLER;
}

std::mutex g_ipc_mtx;
std::string g_pending_external_link;
std::vector<std::string> g_pending_dropped_files;

std::string WideToUtf8Main(const wchar_t* ws) {
    if (!ws || !*ws) return {};
    int len = WideCharToMultiByte(CP_UTF8, 0, ws, -1, nullptr, 0, nullptr, nullptr);
    if (len <= 1) return {};
    std::string out(static_cast<size_t>(len - 1), '\0');
    WideCharToMultiByte(CP_UTF8, 0, ws, -1, out.data(), len, nullptr, nullptr);
    return out;
}

std::string ExtractInviteArgFromCmdLine() {
    int argc = 0;
    LPWSTR* argv = CommandLineToArgvW(GetCommandLineW(), &argc);
    std::string found;
    if (argv) {
        for (int i = 1; i < argc; ++i) {
            std::string arg = WideToUtf8Main(argv[i]);
            if (arg.rfind("gabcord://", 0) == 0) {
                found = arg;
                break;
            }
        }
        LocalFree(argv);
    }
    return found;
}

// Aberto pelo "Iniciar com o Windows": começa escondido na bandeja
bool HasStartInTrayArg() {
    int argc = 0;
    LPWSTR* argv = CommandLineToArgvW(GetCommandLineW(), &argc);
    bool found = false;
    if (argv) {
        for (int i = 1; i < argc; ++i) {
            if (std::wstring(argv[i]) == L"--bandeja") { found = true; break; }
        }
        LocalFree(argv);
    }
    return found;
}

void CreateRenderTarget() {
    ID3D11Texture2D* back_buf = nullptr;
    if (SUCCEEDED(g_swap_chain->GetBuffer(0, __uuidof(ID3D11Texture2D), reinterpret_cast<void**>(&back_buf))) && back_buf) {
        g_d3d_device->CreateRenderTargetView(back_buf, nullptr, &g_main_rtv);
        back_buf->Release();
    }
}

void CleanupRenderTarget() {
    if (g_main_rtv) {
        g_main_rtv->Release();
        g_main_rtv = nullptr;
    }
}

bool CreateDeviceD3D(HWND hwnd) {
    IDXGIFactory5* factory5 = nullptr;
    if (SUCCEEDED(CreateDXGIFactory1(__uuidof(IDXGIFactory5), reinterpret_cast<void**>(&factory5))) && factory5) {
        BOOL tearing = FALSE;
        if (SUCCEEDED(factory5->CheckFeatureSupport(DXGI_FEATURE_PRESENT_ALLOW_TEARING, &tearing, sizeof(tearing)))) {
            g_allow_tearing = (tearing == TRUE);
        }
        factory5->Release();
    }

    DXGI_SWAP_CHAIN_DESC sd{};
    sd.BufferCount = 2;
    sd.BufferDesc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    sd.BufferDesc.RefreshRate.Numerator = 0;
    sd.BufferDesc.RefreshRate.Denominator = 1;
    // Swap chain em janela: usa exatamente as mesmas flags de criação no ResizeBuffers (essencial nas trocas para resolução 4:3 do CS2!)
    g_swapchain_flags = (g_allow_tearing ? DXGI_SWAP_CHAIN_FLAG_ALLOW_TEARING : 0) | DXGI_SWAP_CHAIN_FLAG_FRAME_LATENCY_WAITABLE_OBJECT;
    sd.Flags = g_swapchain_flags;
    sd.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
    sd.OutputWindow = hwnd;
    sd.SampleDesc.Count = 1;
    sd.Windowed = TRUE;
    sd.SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD;

    // Sem as threads do driver: elas rodam em prioridade normal e, com um jogo em prioridade alta, prendiam cada
    // quadro por centenas de ms. São poucos desenhos por quadro, sai até mais barato na própria thread.
    const UINT device_flags = D3D11_CREATE_DEVICE_BGRA_SUPPORT | D3D11_CREATE_DEVICE_PREVENT_INTERNAL_THREADING_OPTIMIZATIONS;
    D3D_FEATURE_LEVEL fl{};
    const D3D_FEATURE_LEVEL levels[] = { D3D_FEATURE_LEVEL_11_1, D3D_FEATURE_LEVEL_11_0 };
    HRESULT hr = D3D11CreateDeviceAndSwapChain(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr,
                                               device_flags,
                                               levels, 2, D3D11_SDK_VERSION,
                                               &sd, &g_swap_chain, &g_d3d_device, &fl, &g_d3d_ctx);
    if (FAILED(hr)) {
        sd.SwapEffect = DXGI_SWAP_EFFECT_DISCARD;
        g_swapchain_flags = 0;
        sd.Flags = 0;
        g_allow_tearing = false;
        hr = D3D11CreateDeviceAndSwapChain(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr,
                                           device_flags,
                                           levels, 2, D3D11_SDK_VERSION,
                                           &sd, &g_swap_chain, &g_d3d_device, &fl, &g_d3d_ctx);
    }
    if (FAILED(hr)) return false;

    // Um quadro na fila, e a espera pelo monitor num objeto do Windows: dentro do Present(1) o driver de
    // vídeo espera girando a CPU, e a janela fica surda a mensagens enquanto um jogo ocupa a placa
    IDXGISwapChain2* sc2 = nullptr;
    if ((g_swapchain_flags & DXGI_SWAP_CHAIN_FLAG_FRAME_LATENCY_WAITABLE_OBJECT) &&
        SUCCEEDED(g_swap_chain->QueryInterface(__uuidof(IDXGISwapChain2), reinterpret_cast<void**>(&sc2))) && sc2) {
        sc2->SetMaximumFrameLatency(1);
        g_frame_ready = sc2->GetFrameLatencyWaitableObject();
        sc2->Release();
    }

    CreateRenderTarget();
    return g_main_rtv != nullptr;
}

// Prioridade das nossas tarefas na placa de vídeo em relação às dos outros programas (-7 a 7)
void SetGpuPriority(INT prio) {
    if (!g_d3d_device || prio == g_gpu_priority) return;
    g_gpu_priority = prio;
    IDXGIDevice* dx = nullptr;
    if (SUCCEEDED(g_d3d_device->QueryInterface(__uuidof(IDXGIDevice), reinterpret_cast<void**>(&dx))) && dx) {
        dx->SetGPUThreadPriority(prio);
        dx->Release();
    }
}

void TrimDxgiDriverMemory(ID3D11Device* dev) {
    if (!dev) return;
    IDXGIDevice3* dxgi3 = nullptr;
    if (SUCCEEDED(dev->QueryInterface(__uuidof(IDXGIDevice3), reinterpret_cast<void**>(&dxgi3))) && dxgi3) {
        dxgi3->Trim();
        dxgi3->Release();
    }
}

// Na bandeja as duas imagens do tamanho da janela não servem para nada: 8 MB da placa no tamanho padrão, 66 MB em
// 4K, justo quando o jogo precisa. Ficam com 8x8 até a janela voltar. Minimizada não: a miniatura do Alt+Tab as usa.
bool g_buffers_parked = false;
void ParkBackBuffers() {
    if (g_buffers_parked || !g_swap_chain) return;
    g_d3d_ctx->OMSetRenderTargets(0, nullptr, nullptr);
    CleanupRenderTarget();
    g_buffers_parked = true;
    g_swap_chain->ResizeBuffers(0, 8, 8, DXGI_FORMAT_UNKNOWN, g_swapchain_flags);
    g_d3d_ctx->Flush(); // a placa só solta a memória depois de atender o que estava na fila
}

void TrimProcessMemory() {
    SetProcessWorkingSetSizeEx(GetCurrentProcess(), static_cast<SIZE_T>(-1), static_cast<SIZE_T>(-1), 0);
}

void CleanupDeviceD3D() {
    CleanupRenderTarget();
    if (g_frame_ready) { CloseHandle(g_frame_ready); g_frame_ready = nullptr; }
    if (g_swap_chain) { g_swap_chain->Release(); g_swap_chain = nullptr; }
    if (g_d3d_ctx) { g_d3d_ctx->Release(); g_d3d_ctx = nullptr; }
    if (g_d3d_device) { g_d3d_device->Release(); g_d3d_device = nullptr; }
    g_buffers_parked = false;
    g_gpu_priority = 0; // o próximo device nasce com a normal
}

LRESULT WINAPI WndProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    if ((msg >= WM_MOUSEFIRST && msg <= WM_MOUSELAST) ||
        (msg >= WM_KEYFIRST && msg <= WM_KEYLAST) ||
        msg == WM_SETFOCUS || msg == WM_ACTIVATE || msg == WM_SIZING || msg == WM_MOVING) {
        g_last_input_tick = GetTickCount();
        if (msg > WM_MOUSEMOVE && msg <= WM_MOUSELAST) g_last_action_tick = g_last_input_tick;
    }
    if (ImGui_ImplWin32_WndProcHandler(hwnd, msg, wp, lp)) return 1;
    if (g_wm_taskbar_created != 0 && msg == g_wm_taskbar_created) {
        InstallTrayIcon(hwnd, g_current_tray_icon);
        return 0;
    }
    switch (msg) {
        case WM_HOTKEY_WAKE:
            g_hotkey_pressed = true;
            return 0;
        case WM_ENTERSIZEMOVE:
            g_in_sizemove = true;
            [[fallthrough]];
        case WM_ENTERMENULOOP:
            SetTimer(hwnd, kModalTimer, USER_TIMER_MINIMUM, nullptr);
            break;
        case WM_EXITSIZEMOVE:
            g_in_sizemove = false;
            [[fallthrough]];
        case WM_EXITMENULOOP:
            KillTimer(hwnd, kModalTimer);
            g_redraw_requested = true;
            break;
        case WM_TIMER:
            if (wp != kModalTimer) break;
            if (g_modal_frame) g_modal_frame();
            return 0;
        case WM_STATE_WAKE: {
            g_state_changed = true; // aqui, e não no laço: vale também enquanto o Windows segura o laço
            if (g_core_ptr) g_core_ptr->ClearUiWakePending();
            return 0;
        }
        case WM_TRAYICON: {
            if (lp == WM_LBUTTONDBLCLK || lp == WM_LBUTTONUP) {
                RestoreMainWindow(hwnd);
            } else if (lp == WM_RBUTTONUP || lp == WM_CONTEXTMENU) {
                ShowTrayContextMenu(hwnd);
            }
            return 0;
        }
        case WM_COMMAND: {
            switch (LOWORD(wp)) {
                case kCmdTrayOpen:
                    RestoreMainWindow(hwnd);
                    return 0;
                case kCmdTrayMute:
                    if (g_core_ptr) g_core_ptr->SetMuted(!g_core_ptr->IsMuted());
                    return 0;
                case kCmdTrayDeafen:
                    if (g_core_ptr) g_core_ptr->SetDeafened(!g_core_ptr->IsDeafened());
                    return 0;
                case kCmdTrayLeaveCall:
                    if (g_core_ptr) g_core_ptr->LeaveVoiceChannel();
                    return 0;
                case kCmdTrayExit:
                    g_force_exit = true;
                    DestroyWindow(hwnd);
                    return 0;
            }
            break;
        }
        case WM_POWERBROADCAST: {
            if (wp == PBT_APMRESUMEAUTOMATIC || wp == PBT_APMRESUMESUSPEND) {
                if (g_core_ptr) g_core_ptr->OnSystemResume();
                g_last_input_tick = GetTickCount();
            }
            return TRUE;
        }
        case WM_QUERYENDSESSION:
            return TRUE;
        case WM_ENDSESSION:
            if (wp == TRUE) {
                g_force_exit = true;
                // Depois deste return o Windows pode matar o processo a qualquer momento, sem passar pelo Shutdown
                if (g_core_ptr) g_core_ptr->SaveAllNow();
                DestroyWindow(hwnd);
            }
            return 0;
        case WM_CLOSE: {
            const bool to_tray = !g_force_exit && (!g_core_ptr || g_core_ptr->Config().minimize_to_tray);
            if (to_tray) {
                if (!g_tray_installed) InstallTrayIcon(hwnd, g_current_tray_icon);
                ShowWindow(hwnd, SW_HIDE);
                if (!g_shown_tray_hint) {
                    g_shown_tray_hint = true;
                    ShowTrayBalloon("GABCORD continua ativo na bandeja",
                                    "Sua call e notificações continuam rodando. Clique com o botão direito no ícone na setinha para fechar.");
                }
                return 0;
            }
            DestroyWindow(hwnd);
            return 0;
        }
        case WM_COPYDATA: {
            const auto* cds = reinterpret_cast<const COPYDATASTRUCT*>(lp);
            if (cds && cds->dwData == kCopyDataInviteLink && cds->lpData && cds->cbData > 0 && cds->cbData < 2048) {
                std::lock_guard<std::mutex> lk(g_ipc_mtx);
                g_pending_external_link.assign(static_cast<const char*>(cds->lpData), cds->cbData);
                RestoreMainWindow(hwnd);
                return TRUE;
            }
            return FALSE;
        }
        case WM_DROPFILES: {
            HDROP drop = reinterpret_cast<HDROP>(wp);
            if (drop) {
                std::vector<std::string> dropped = velox::PathsFromDrop(drop);
                DragFinish(drop);
                if (!dropped.empty()) {
                    std::lock_guard<std::mutex> lk(g_ipc_mtx);
                    for (auto& s : dropped) g_pending_dropped_files.push_back(std::move(s));
                }
            }
            return 0;
        }
        case WM_DPICHANGED: {
            g_pending_dpi = HIWORD(wp);
            const auto* suggested = reinterpret_cast<const RECT*>(lp);
            if (suggested) {
                SetWindowPos(hwnd, nullptr,
                             suggested->left, suggested->top,
                             suggested->right - suggested->left,
                             suggested->bottom - suggested->top,
                             SWP_NOZORDER | SWP_NOACTIVATE);
            }
            return 0;
        }
        case WM_GETMINMAXINFO: {
            auto* mmi = reinterpret_cast<MINMAXINFO*>(lp);
            const SIZE menor = velox::MinWindowSize(hwnd);
            mmi->ptMinTrackSize.x = menor.cx;
            mmi->ptMinTrackSize.y = menor.cy;
            return 0;
        }
        case WM_SIZE:
            if (wp != SIZE_MINIMIZED) {
                g_resize_w = LOWORD(lp);
                g_resize_h = HIWORD(lp);
                if (g_in_sizemove && g_modal_frame) g_modal_frame(); // esticando pela borda: acompanha na hora
            }
            return 0;
        case WM_SYSCOMMAND:
            if ((wp & 0xfff0) == SC_KEYMENU) return 0;
            break;
        case WM_DESTROY:
            PostQuitMessage(0);
            return 0;
    }
    return DefWindowProcW(hwnd, msg, wp, lp);
}

// Versão (do arquivo .exe) do GABCORD que já está aberto; vazio se não der para ler
std::string RunningInstanceVersion(HWND wnd, DWORD& out_pid) {
    out_pid = 0;
    GetWindowThreadProcessId(wnd, &out_pid);
    if (out_pid == 0 || out_pid == GetCurrentProcessId()) return {};
    HANDLE proc = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, out_pid);
    if (!proc) return {};
    wchar_t path[MAX_PATH * 2]{};
    DWORD len = static_cast<DWORD>(sizeof(path) / sizeof(path[0]));
    const BOOL ok = QueryFullProcessImageNameW(proc, 0, path, &len);
    CloseHandle(proc);
    if (!ok) return {};
    DWORD dummy = 0;
    const DWORD sz = GetFileVersionInfoSizeW(path, &dummy);
    if (sz == 0) return {};
    std::vector<uint8_t> buf(sz);
    if (!GetFileVersionInfoW(path, 0, sz, buf.data())) return {};
    VS_FIXEDFILEINFO* fi = nullptr;
    UINT fl = 0;
    if (!VerQueryValueW(buf.data(), L"\\", reinterpret_cast<void**>(&fi), &fl) || !fi) return {};
    char v[48];
    std::snprintf(v, sizeof(v), "%u.%u.%u", HIWORD(fi->dwFileVersionMS), LOWORD(fi->dwFileVersionMS), HIWORD(fi->dwFileVersionLS));
    return v;
}

// Um GABCORD mais antigo aberto (até escondido na bandeja) é fechado para esta versão abrir no lugar dele
bool CloseOlderRunningInstance(HWND existing) {
    DWORD pid = 0;
    const std::string ver = RunningInstanceVersion(existing, pid);
    if (pid == 0 || ver.empty()) return false;
    // A 1.1 e anteriores tinham versão de arquivo 3.x por engano: também contam como antigas
    const bool older = ver.rfind("3.", 0) == 0 || velox::CompareVersions(ver, velox::kGabcordVersion) < 0;
    if (!older) return false;
    HANDLE proc = OpenProcess(SYNCHRONIZE | PROCESS_TERMINATE, FALSE, pid);
    if (!proc) return false;
    PostMessageW(existing, WM_ENDSESSION, TRUE, 0);
    if (WaitForSingleObject(proc, 3000) != WAIT_OBJECT_0) {
        TerminateProcess(proc, 0);
        WaitForSingleObject(proc, 3000);
    }
    CloseHandle(proc);
    return true;
}

} // namespace

int WINAPI WinMain(HINSTANCE hInstance, HINSTANCE, LPSTR, int) {
    SetUnhandledExceptionFilter(GabUnhandledExceptionFilter);
    SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);

    // Se esta abertura veio da atualização automática: espera a versão antiga fechar e apaga o GABCORD.exe.old
    velox::FinishPendingUpdateOnStartup();

    // Comportamento de instância única (igual ao Discord):
    // Se o GABCORD já está rodando (mesmo escondido na bandeja do sistema!), restaura a janela ou repassa o link de convite gabcord://!
    std::string startup_link = ExtractInviteArgFromCmdLine();
    // Mutex nomeado: dois cliques rápidos no atalho (ou link + atalho) abriam duas instâncias, porque
    // nenhuma das duas ainda tinha janela para o FindWindow achar. O mutex fica com esta instância até sair.
    HANDLE single_instance_mtx = CreateMutexW(nullptr, FALSE, L"Local\\GABCORD-InstanciaUnica");
    bool owns_instance = false;
    auto try_own_instance = [&](DWORD wait_ms) {
        if (!single_instance_mtx || owns_instance) return;
        const DWORD w = WaitForSingleObject(single_instance_mtx, wait_ms);
        owns_instance = (w == WAIT_OBJECT_0 || w == WAIT_ABANDONED);
    };
    try_own_instance(0);
    {
        HWND existing = FindWindowW(kGabcordWndClass, nullptr);
        if (!owns_instance && single_instance_mtx) {
            // Outra instância está abrindo: espera a janela dela aparecer (ou ela fechar), até ~8 s
            for (int i = 0; i < 80 && !existing && !owns_instance; ++i) {
                try_own_instance(100);
                if (!owns_instance) existing = FindWindowW(kGabcordWndClass, nullptr);
            }
        }
        if (existing && CloseOlderRunningInstance(existing)) {
            existing = nullptr;
            try_own_instance(5000);
        }
        if (!existing && !owns_instance && single_instance_mtx) {
            // A outra segura o mutex mas não mostrou janela em 8 s: não abre uma segunda por cima
            CloseHandle(single_instance_mtx);
            return 0;
        }
        if (existing) {
            if (single_instance_mtx) {
                if (owns_instance) ReleaseMutex(single_instance_mtx);
                CloseHandle(single_instance_mtx);
            }
            if (!startup_link.empty()) {
                COPYDATASTRUCT cds{};
                cds.dwData = kCopyDataInviteLink;
                cds.cbData = static_cast<DWORD>(startup_link.size());
                cds.lpData = startup_link.data();
                SendMessageW(existing, WM_COPYDATA, 0, reinterpret_cast<LPARAM>(&cds));
            } else {
                PostMessageW(existing, WM_COMMAND, kCmdTrayOpen, 0);
            }
            return 0;
        }
    }

    g_wm_taskbar_created = RegisterWindowMessageW(L"TaskbarCreated");
    CoInitializeEx(nullptr, COINIT_MULTITHREADED);

    HICON app_icon_big = static_cast<HICON>(LoadImageW(hInstance, MAKEINTRESOURCEW(101), IMAGE_ICON, 48, 48, 0));
    HICON app_icon_small = static_cast<HICON>(LoadImageW(hInstance, MAKEINTRESOURCEW(101), IMAGE_ICON, 16, 16, 0));

    WNDCLASSEXW wc{};
    wc.cbSize = sizeof(wc);
    wc.style = CS_CLASSDC;
    wc.lpfnWndProc = WndProc;
    wc.hInstance = hInstance;
    wc.lpszClassName = kGabcordWndClass;
    wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
    wc.hIcon = app_icon_big;
    wc.hIconSm = app_icon_small;
    RegisterClassExW(&wc);

    HWND hwnd = CreateWindowW(kGabcordWndClass, L"GABCORD",
                              WS_OVERLAPPEDWINDOW, CW_USEDEFAULT, CW_USEDEFAULT, 1320, 820,
                              nullptr, nullptr, wc.hInstance, nullptr);
    if (!hwnd) {
        CoUninitialize();
        return 1;
    }

    // Barra de título Obsidian nativa do Windows 11 combinando com a faixa L0 #0E1015!
    BOOL dark_mode = TRUE;
    DwmSetWindowAttribute(hwnd, DWMWA_USE_IMMERSIVE_DARK_MODE, &dark_mode, sizeof(dark_mode));
    COLORREF caption_col = RGB(14, 16, 21);
    COLORREF text_col = RGB(244, 246, 250);
    DwmSetWindowAttribute(hwnd, DWMWA_CAPTION_COLOR, &caption_col, sizeof(caption_col));
    DwmSetWindowAttribute(hwnd, DWMWA_TEXT_COLOR, &text_col, sizeof(text_col));
    DragAcceptFiles(hwnd, TRUE);

    if (!CreateDeviceD3D(hwnd)) {
        CleanupDeviceD3D();
        DestroyWindow(hwnd);
        UnregisterClassW(kGabcordWndClass, wc.hInstance);
        CoUninitialize();
        return 1;
    }

    ShowWindow(hwnd, HasStartInTrayArg() ? SW_HIDE : SW_SHOWDEFAULT);
    UpdateWindow(hwnd);

    IMGUI_CHECKVERSION();
    ImGui::CreateContext();
    ImGuiIO& io = ImGui::GetIO();
    io.ConfigFlags |= ImGuiConfigFlags_NavEnableKeyboard;

    ImGui_ImplWin32_Init(hwnd);
    // O copiar do ImGui desiste na hora se outro programa estiver com a área de transferência aberta
    ImGui::GetPlatformIO().Platform_SetClipboardTextFn = [](ImGuiContext*, const char* text) {
        velox::CopyTextToClipboard(static_cast<HWND>(ImGui::GetMainViewport()->PlatformHandleRaw), text ? text : "");
    };
    ImGui_ImplDX11_Init(g_d3d_device, g_d3d_ctx);

    velox::ClientCore core;
    g_core_ptr = &core;
    core.SetUiWakeWindow(hwnd, WM_STATE_WAKE);
    core.Initialize();
    core.SetUiThread(); // daqui em diante só esta thread escreve no config (as de fundo enfileiram)
    if (!velox::global_keys::Start(hwnd, WM_HOTKEY_WAKE)) {
        velox::AppendAppLog("[Atalhos] Raw Input indisponível: atalhos e push-to-talk usam GetAsyncKeyState.");
    }
    InstallTrayIcon(hwnd, app_icon_small ? app_icon_small : app_icon_big);
    g_last_input_tick = GetTickCount();

    HICON dyn_icon_big = nullptr;
    HICON dyn_icon_small = nullptr;
    auto apply_live_theme_icons = [&](int theme_id, bool sync_shortcuts) {
        std::vector<uint8_t> rgba;
        velox::GenerateThemedLogoRgba(theme_id, rgba);
        HICON new_big = velox::CreateThemedHiconFromRgba128(rgba, 48);
        HICON new_small = velox::CreateThemedHiconFromRgba128(rgba, 16);
        if (new_big) {
            SendMessageW(hwnd, WM_SETICON, ICON_BIG, reinterpret_cast<LPARAM>(new_big));
            if (dyn_icon_big) DestroyIcon(dyn_icon_big);
            dyn_icon_big = new_big;
        }
        if (new_small) {
            SendMessageW(hwnd, WM_SETICON, ICON_SMALL, reinterpret_cast<LPARAM>(new_small));
            UpdateTrayIcon(new_small);
            if (dyn_icon_small) DestroyIcon(dyn_icon_small);
            dyn_icon_small = new_small;
        }
        if (sync_shortcuts) {
            // Atualiza qualquer atalho GABCORD.lnk existente na Área de Trabalho / Menu Iniciar sem travar a interface!
            std::thread([theme_id]() {
                CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
                velox::SyncGabcordShortcutsWithThemeIcon(theme_id, false);
                CoUninitialize();
            }).detach();
        }
    };

    velox::AppUI ui;
    UINT dpi = GetDpiForWindow(hwnd);
    float dpi_scale = (dpi > 0) ? (static_cast<float>(dpi) / 96.0f) : 1.0f;
    ui.Init(hwnd, g_d3d_device, g_d3d_ctx, &core);
    ui.ApplyThemeAndFonts(dpi_scale);
    {
        int init_theme = core.Config().ui_theme;
        int dummy_t = 0;
        ui.ConsumePendingThemeIcon(dummy_t);
        if (init_theme != 0) {
            apply_live_theme_icons(init_theme, true);
        }
    }

    if (!startup_link.empty()) {
        ui.HandleExternalInviteLink(startup_link);
    }

    // Pré-mede os cards AutoResizeY (ex.: ##AuthCard) num quadro de layout silencioso antes do primeiro Present(),
    // eliminando o flash de 1 quadro com card vazio na inicialização e garantindo que PrintWindow/Alt-Tab sempre vejam a interface completa.
    if (IsWindowVisible(hwnd) && !IsIconic(hwnd)) {
        ImGui_ImplDX11_NewFrame();
        ImGui_ImplWin32_NewFrame();
        ImGui::NewFrame();
        ui.Render();
        ImGui::EndFrame();
    }

    bool done = false;
    bool was_background = false;
    bool process_trimmed = false;
    DWORD hidden_since = 0; // 0 = janela à vista
    bool photos_released = false;
    velox::PowerMode power_mode = velox::PowerMode::Unset;
    bool did_startup_dxgi_trim = false;
    const DWORD startup_tick = GetTickCount();
    DWORD last_render_tick = 0;
    DWORD last_ui_tick = 0;
    bool woke_by_video = false;
    DWORD last_cover_tick = 0;
    int covered_checks = 0; // conferências seguidas em que outra janela tapava a nossa inteira
    DWORD d3d_retry_tick = 0; // device perdido e a recriação falhou: tenta de novo a cada ~1 s

    bool in_frame = false; // uma janela do Windows aberta no meio do desenho (escolher arquivo) também gira mensagens
    auto run_tick = [&]() {
        g_hotkey_pressed = g_state_changed = false;
        last_ui_tick = GetTickCount();
        core.TickUi();
    };
    // Quanto falta para o próximo quadro (0 = desenha agora)
    auto frame_wait_ms = [&](DWORD now_tick) -> uint32_t {
        velox::FramePace pace;
        pace.input = g_redraw_requested;
        pace.hover = g_mouse_moved;
        pace.changed = ui.HasUndrawnChange();
        pace.video = ui.WantsHighFps();
        pace.animating = ui.WantsActiveAnimation();
        pace.fluid = ui.WantsFluidMotion() || now_tick - g_last_action_tick < velox::kFluidAfterActionMs;
        pace.game_open = core.GameIsOpen();
        pace.due_in_ms = ui.MsUntilRedrawDue();
        pace.focused = GetForegroundWindow() == hwnd;
        pace.low_power = core.ModoLeveAtivo(pace.focused); // com o GABCORD na frente, o jogo aberto não baixa os quadros
        pace.since_input_ms = now_tick - g_last_input_tick;
        pace.since_draw_ms = now_tick - last_render_tick;
        return velox::MsUntilNextFrame(pace);
    };
    // O tamanho da janela mudou: refaz as imagens dela
    auto apply_resize = [&]() -> HRESULT {
        if (g_resize_w == 0 || g_resize_h == 0) return S_OK;
        CleanupRenderTarget();
        const HRESULT rhr = g_swap_chain ? g_swap_chain->ResizeBuffers(0, g_resize_w, g_resize_h, DXGI_FORMAT_UNKNOWN, g_swapchain_flags) : E_FAIL;
        g_resize_w = g_resize_h = 0;
        g_redraw_requested = true;
        if (rhr != DXGI_ERROR_DEVICE_REMOVED && rhr != DXGI_ERROR_DEVICE_RESET) CreateRenderTarget();
        return rhr;
    };
    auto draw_frame = [&](bool now_without_vsync) -> HRESULT {
        in_frame = true;
        g_redraw_requested = g_mouse_moved = false;
        last_render_tick = last_ui_tick = GetTickCount(); // o Render já chama o TickUi
        ImGui_ImplDX11_NewFrame();
        // O atlas das letras já está na placa de vídeo: a cópia em RGBA (2 a 4 MB) não fica também na RAM. Se a
        // placa reiniciar, ela é refeita a partir da versão de 1 byte por ponto, que continua guardada.
        if (io.Fonts->TexPixelsRGBA32) {
            IM_FREE(io.Fonts->TexPixelsRGBA32);
            io.Fonts->TexPixelsRGBA32 = nullptr;
        }
        ImGui_ImplWin32_NewFrame();
        ImGui::NewFrame();

        ui.Render();

        int new_icon_theme = 0;
        if (ui.ConsumePendingThemeIcon(new_icon_theme)) {
            apply_live_theme_icons(new_icon_theme, true);
        }

        ImGui::Render();
        in_frame = false;
        const ImVec4 cc = ui.GetClearColor();
        const float clear_col[4] = { cc.x, cc.y, cc.z, cc.w };
        g_d3d_ctx->OMSetRenderTargets(1, &g_main_rtv, nullptr);
        g_d3d_ctx->ClearRenderTargetView(g_main_rtv, clear_col);
        ImGui_ImplDX11_RenderDrawData(ImGui::GetDrawData());

        // Com um jogo em foco a nossa janela espera a vez dela na placa; assistindo transmissão, não (o vídeo travaria)
        SetGpuPriority(GetForegroundWindow() == hwnd || ui.WantsHighFps() ? 0 : -5);
        woke_by_video = false;
        return now_without_vsync ? g_swap_chain->Present(0, DXGI_PRESENT_ALLOW_TEARING)
                                 : g_swap_chain->Present(1, 0);
    };

    // Arrastar ou esticar a janela prende este laço dentro do Windows até soltar o botão: sem isto o conteúdo
    // congelava esticado, e atalho e aviso de "está falando" só voltavam depois
    g_modal_frame = [&]() {
        if (in_frame) return; // nunca um quadro dentro do outro
        if (g_hotkey_pressed || g_state_changed || GetTickCount() - last_ui_tick >= 45u) run_tick();
        if (!g_swap_chain || !IsWindowVisible(hwnd) || IsIconic(hwnd) || g_buffers_parked) return;
        if (g_resize_w == 0 && frame_wait_ms(GetTickCount()) > 0) return;
        if (g_frame_ready && WaitForSingleObject(g_frame_ready, g_resize_w != 0 ? 20 : 0) != WAIT_OBJECT_0) return;
        if (FAILED(apply_resize()) || !g_main_rtv) return; // placa reiniciando: o laço normal resolve
        draw_frame(false);
    };

    // Com um jogo em prioridade alta ocupando todos os núcleos, uma thread normal não roda: a janela congelava por
    // segundos, inclusive para voltar da bandeja. A interface gasta 1 a 2% de um núcleo e dorme o resto do tempo,
    // então passar na frente não faz falta ao jogo. As threads de som continuam acima dela.
    // Baixar a prioridade só no trabalho pesado (refazer as letras, abrir as Configurações) foi medido e não compensa:
    // com o núcleo tomado, 20 ms viravam 10 s de janela e atalhos parados, e o jogo ainda perdia uns 15 ms no fim.
    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_TIME_CRITICAL);

    while (!done) {
        MSG msg;
        while (PeekMessageW(&msg, nullptr, 0U, 0U, PM_REMOVE)) {
            // Atalho global e aviso de estado novo só acordam o laço: nenhum dos dois pede redesenho por si
            if ((msg.message == WM_MOUSEMOVE && (msg.wParam & (MK_LBUTTON | MK_RBUTTON | MK_MBUTTON)) == 0) ||
                msg.message == WM_MOUSELEAVE) g_mouse_moved = true;
            else if (msg.message != WM_HOTKEY_WAKE && msg.message != WM_STATE_WAKE && msg.message != WM_TRAYICON) g_redraw_requested = true;
            TranslateMessage(&msg);
            DispatchMessageW(&msg);
            if (msg.message == WM_QUIT) done = true;
        }
        if (done) break;

        {
            std::string ext;
            std::vector<std::string> dropped;
            {
                std::lock_guard<std::mutex> lk(g_ipc_mtx);
                if (!g_pending_external_link.empty()) {
                    ext = std::move(g_pending_external_link);
                    g_pending_external_link.clear();
                }
                if (!g_pending_dropped_files.empty()) {
                    dropped.swap(g_pending_dropped_files);
                }
            }
            if (!ext.empty()) {
                ui.HandleExternalInviteLink(ext);
                g_last_input_tick = GetTickCount();
            }
            if (!dropped.empty()) {
                ui.HandleDroppedFiles(dropped);
                g_last_input_tick = GetTickCount();
            }
        }

        // Trata o piscar da barra de tarefas + balão nativo da bandeja para @menção / pedido de amizade quando sem foco ou minimizado
        {
            std::string ftitle, fbody;
            if (core.ConsumeFlashRequest(ftitle, fbody)) {
                if (!IsWindowVisible(hwnd) || IsIconic(hwnd) || GetForegroundWindow() != hwnd) {
                    if (IsWindowVisible(hwnd)) {
                        FLASHWINFO fw{};
                        fw.cbSize = sizeof(fw);
                        fw.hwnd = hwnd;
                        fw.dwFlags = FLASHW_ALL | FLASHW_TIMERNOFG;
                        fw.uCount = 4;
                        fw.dwTimeout = 0;
                        FlashWindowEx(&fw);
                    }
                    ShowTrayBalloon(ftitle, fbody);
                }
            }
        }

        // Mantém o tooltip de hover da bandeja refletindo a call de voz ativa / estado de mute
        bool in_voice_call = false;
        bool connected = false;
        {
            auto snap_tip = core.GetSnapshotPtr();
            connected = snap_tip && snap_tip->conn_state == velox::ConnectionState::Connected;
            in_voice_call = (snap_tip && snap_tip->active_voice_channel_id != 0);
            if (in_voice_call) {
                if (core.IsDeafened()) UpdateTrayTooltip(L"GABCORD — Em call (Ensurdecido)");
                else if (core.IsMuted()) UpdateTrayTooltip(L"GABCORD — Em call (Mutado)");
                else UpdateTrayTooltip(L"GABCORD — Em call");
            } else {
                UpdateTrayTooltip(L"GABCORD");
            }
        }

        auto is_mouse_vk = [](int vk) { return vk == VK_LBUTTON || vk == VK_RBUTTON || (vk >= VK_MBUTTON && vk <= VK_XBUTTON2); };
        const auto& hk = core.Config();
        const uint32_t tick_ms = velox::UiTickMs(in_voice_call, !connected || !velox::global_keys::IsActive() ||
                                                                    is_mouse_vk(hk.hotkey_mute_vk) || is_mouse_vk(hk.hotkey_deafen_vk) ||
                                                                    is_mouse_vk(hk.hotkey_leave_call_vk));
        if (g_hotkey_pressed) run_tick(); // atalho apertado vale na hora, com a janela em qualquer estado
        auto tick_if_due = [&]() {
            if (!g_state_changed && GetTickCount() - last_ui_tick + 16u < tick_ms) return; // 16 = passo do GetTickCount
            run_tick();
        };
        auto ms_until_tick = [&]() {
            const DWORD since = GetTickCount() - last_ui_tick;
            return since >= tick_ms ? 1u : static_cast<uint32_t>(tick_ms - since);
        };

        // Corte único do DXGI depois da inicialização libera a memória de rascunho do compilador de shaders mesmo com a janela visível!
        if (!did_startup_dxgi_trim && (GetTickCount() - startup_tick) >= 2200u) {
            did_startup_dxgi_trim = true;
            TrimDxgiDriverMemory(g_d3d_device);
        }

        auto set_power = [&](velox::PowerMode idle_mode) {
            const velox::PowerMode want = in_voice_call ? velox::PowerMode::Call : idle_mode;
            if (want == power_mode) return;
            power_mode = want;
            velox::ApplyPowerMode(want);
        };

        // Devolve a memória do processo ao Windows uma vez por ida ao fundo, mas nunca no meio de uma call: isso tira
        // da RAM também o que o áudio está usando, e num PC sem memória sobrando (jogo aberto) a volta vem do disco
        // e a voz engasga. Se a call acabar com o app no fundo, o corte sai nessa hora.
        auto trim_process_once = [&]() {
            if (in_voice_call || process_trimmed) return;
            process_trimmed = true;
            TrimProcessMemory();
        };

        // Escondido na bandeja OU minimizado -> zero renderização na GPU, corte profundo de DXGI+working set uma vez, desperta na hora com entrada!
        if (!IsWindowVisible(hwnd) || IsIconic(hwnd)) {
            if (!was_background) {
                was_background = true;
                ui.OnEnterBackground();
                TrimDxgiDriverMemory(g_d3d_device);
            }
            // Só depois de um minuto: abrir e fechar rápido não mostra as iniciais no lugar das fotos
            if (hidden_since == 0) hidden_since = std::max<DWORD>(GetTickCount(), 1u);
            if (!photos_released && GetTickCount() - hidden_since >= 60000u) {
                photos_released = true;
                ui.OnLongBackground();
                TrimDxgiDriverMemory(g_d3d_device);
            }
            if (!IsWindowVisible(hwnd)) ParkBackBuffers();
            trim_process_once();
            set_power(velox::PowerMode::Economy);
            core.SetWindowVisible(false);
            tick_if_due();
            if (ui.PollReadyUpdate()) continue; // atualização baixada com o app na bandeja: instala e reabre
            MsgWaitForMultipleObjects(0, nullptr, FALSE, ms_until_tick(), QS_ALLINPUT);
            continue;
        }

        // Tapada por outra janela (jogo em tela cheia, navegador maximizado): nada do que desenhar seria visto.
        // Confere a cada 250 ms; só conta depois de duas conferências seguidas, para não piscar no Alt+Tab.
        {
            const DWORD now_cover = GetTickCount();
            if (GetForegroundWindow() == hwnd) {
                covered_checks = 0;
            } else if (now_cover - last_cover_tick >= 250u) {
                last_cover_tick = now_cover;
                covered_checks = velox::IsWindowFullyCovered(hwnd) ? std::min(covered_checks + 1, 1000) : 0;
            }
        }
        if (g_swapchain_occluded || covered_checks >= 2) {
            // Tapada há pouco volta num instante (as texturas ficam); passados 15 s devolve memória como na bandeja
            if (!was_background && (g_swapchain_occluded || covered_checks >= 60)) {
                was_background = true;
                ui.OnEnterBackground();
                TrimDxgiDriverMemory(g_d3d_device);
            }
            if (was_background) trim_process_once();
            set_power(velox::PowerMode::Economy);
            core.SetWindowVisible(false, /*only_covered=*/true); // não decodifica, mas o servidor segue mandando
            tick_if_due();
            if (g_swapchain_occluded && g_swap_chain && g_swap_chain->Present(0, DXGI_PRESENT_TEST) != DXGI_STATUS_OCCLUDED) {
                g_swapchain_occluded = false;
            }
            // Versão nova baixada com um jogo ou janela maximizada por cima: sem isto ela só entrava quando alguém olhasse o app
            if (ui.PollReadyUpdate()) continue;
            if (g_swapchain_occluded || covered_checks >= 2) {
                g_redraw_requested = true; // ao reaparecer, o primeiro quadro sai na hora
                MsgWaitForMultipleObjects(0, nullptr, FALSE, std::min(ms_until_tick(), 250u), QS_ALLINPUT);
                continue;
            }
        }
        if (was_background) g_redraw_requested = true;
        was_background = process_trimmed = false;
        hidden_since = 0;
        photos_released = false;
        set_power(velox::PowerMode::Normal);
        core.SetWindowVisible(true);

        if (g_pending_dpi != 0) {
            float new_scale = static_cast<float>(g_pending_dpi) / 96.0f;
            g_pending_dpi = 0;
            ui.ApplyThemeAndFonts(new_scale);
            ImGui_ImplDX11_InvalidateDeviceObjects();
            ImGui_ImplDX11_CreateDeviceObjects();
        } else if (ui.ConsumePendingFontRebuild()) {
            ImGui_ImplDX11_InvalidateDeviceObjects();
            ImGui_ImplDX11_CreateDeviceObjects();
        }

        auto recover_d3d_device = [&]() {
            g_redraw_requested = true;
            velox::AppendAppLog("[D3D11] Device lost/reset detectado (Alt-Tab/troca de resolução) — recuperando sem fechar a call...");
            ui.OnDeviceLost();
            ImGui_ImplDX11_Shutdown();
            CleanupDeviceD3D();
            std::this_thread::sleep_for(std::chrono::milliseconds(150));
            if (CreateDeviceD3D(hwnd)) {
                ImGui_ImplDX11_Init(g_d3d_device, g_d3d_ctx);
                ui.OnDeviceRestored(g_d3d_device, g_d3d_ctx);
                g_resize_w = g_resize_h = 0;
                g_swapchain_occluded = false;
                d3d_retry_tick = 0;
                velox::AppendAppLog("[D3D11] Device restaurado com sucesso.");
            } else {
                // Driver ainda reiniciando: antes ficava sem device para sempre (janela congelada). Tenta de novo em ~1 s
                CleanupDeviceD3D();
                d3d_retry_tick = GetTickCount() + 1000u;
                velox::AppendAppLog("[D3D11] Recriação do device falhou — nova tentativa em 1 s.");
            }
        };

        if (d3d_retry_tick != 0) {
            if (static_cast<int32_t>(GetTickCount() - d3d_retry_tick) >= 0) {
                if (CreateDeviceD3D(hwnd)) {
                    g_redraw_requested = true;
                    ImGui_ImplDX11_Init(g_d3d_device, g_d3d_ctx);
                    ui.OnDeviceRestored(g_d3d_device, g_d3d_ctx);
                    g_resize_w = g_resize_h = 0;
                    g_swapchain_occluded = false;
                    d3d_retry_tick = 0;
                    velox::AppendAppLog("[D3D11] Device restaurado na nova tentativa.");
                } else {
                    CleanupDeviceD3D();
                    d3d_retry_tick = GetTickCount() + 1000u;
                }
            }
            if (d3d_retry_tick != 0) {
                core.TickUi();
                MsgWaitForMultipleObjects(0, nullptr, FALSE, 100, QS_ALLINPUT);
                continue;
            }
        }

        if (g_buffers_parked) {
            g_buffers_parked = false;
            RECT rc{};
            GetClientRect(hwnd, &rc);
            g_resize_w = static_cast<UINT>(std::max<LONG>(rc.right, 1));
            g_resize_h = static_cast<UINT>(std::max<LONG>(rc.bottom, 1));
        }

        if (const HRESULT rhr = apply_resize(); rhr == DXGI_ERROR_DEVICE_REMOVED || rhr == DXGI_ERROR_DEVICE_RESET) {
            recover_d3d_device();
            continue;
        }

        if (!g_d3d_device || !g_d3d_ctx || !g_swap_chain || !g_main_rtv) {
            if (g_swap_chain && !g_main_rtv) CreateRenderTarget();
            if (!g_main_rtv) {
                core.TickUi();
                MsgWaitForMultipleObjects(0, nullptr, FALSE, 33, QS_ALLINPUT);
                continue;
            }
        }

        // Só desenha quando algo muda (client/frame_pacing.hpp). Enquanto isso o TickUi segue no ritmo dele:
        // atalhos, aviso de "está falando" e reconexão não dependem de a tela ser redesenhada.
        if (ImGui::GetFrameCount() >= 4 && !woke_by_video) { // os 3 primeiros quadros assentam o layout sem dormir
            const DWORD now_tick = GetTickCount();
            const uint32_t wait_ms = frame_wait_ms(now_tick);
            if (wait_ms > 0) {
                const uint32_t since_tick = now_tick - last_ui_tick;
                if (since_tick >= tick_ms) {
                    run_tick();
                    continue; // o tick pode ter mudado alguma coisa: decide de novo
                }
                HANDLE vev = ui.WantsHighFps() ? core.VideoFrameEvent() : nullptr;
                const DWORD wr = MsgWaitForMultipleObjects(vev ? 1u : 0u, vev ? &vev : nullptr, FALSE,
                                                           std::min(wait_ms, tick_ms - since_tick), QS_ALLINPUT);
                woke_by_video = (vev && wr == WAIT_OBJECT_0);
                continue;
            }
        }
        // Assistindo stream: quadro de vídeo novo sai na hora (sem esperar o vsync, menor atraso);
        // o resto (mouse, animação) vai no vsync, que já limita à taxa do monitor
        const bool now_without_vsync = woke_by_video && g_allow_tearing && ui.WantsHighFps();
        // O quadro anterior ainda não saiu (monitor ou placa ocupada com o jogo): espera sem parar de atender
        // mensagens e atalhos. O teto de 250 ms é para o caso de o Windows nunca avisar.
        // O aviso é um contador: sempre consumir um por quadro, senão a fila fica um quadro adiantada e o Present
        // volta a esperar.
        if (g_frame_ready && WaitForSingleObject(g_frame_ready, 0) != WAIT_OBJECT_0 && !now_without_vsync) {
            const DWORD since_present = GetTickCount() - last_render_tick;
            if (since_present < 250u) {
                if (GetTickCount() - last_ui_tick >= tick_ms) {
                    last_ui_tick = GetTickCount();
                    core.TickUi();
                }
                if (MsgWaitForMultipleObjects(1, &g_frame_ready, FALSE, std::min<DWORD>(tick_ms, 250u - since_present),
                                              QS_ALLINPUT) != WAIT_OBJECT_0) continue;
            }
        }
        const HRESULT phr = draw_frame(now_without_vsync);
        if (phr == DXGI_STATUS_OCCLUDED) {
            g_swapchain_occluded = true;
        } else if (phr == DXGI_ERROR_DEVICE_REMOVED || phr == DXGI_ERROR_DEVICE_RESET) {
            recover_d3d_device();
        }
    }

    g_modal_frame = nullptr;
    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_NORMAL); // fechar pode demorar: sem pressa
    core.SetUiWakeWindow(nullptr, 0);
    velox::global_keys::Stop();
    RemoveTrayIcon();
    ui.Shutdown();
    g_core_ptr = nullptr;
    core.Shutdown();

    ImGui_ImplDX11_Shutdown();
    ImGui_ImplWin32_Shutdown();
    ImGui::DestroyContext();

    CleanupDeviceD3D();
    DestroyWindow(hwnd);
    UnregisterClassW(kGabcordWndClass, wc.hInstance);
    if (dyn_icon_big) DestroyIcon(dyn_icon_big);
    if (dyn_icon_small) DestroyIcon(dyn_icon_small);
    if (app_icon_big) DestroyIcon(app_icon_big);
    if (app_icon_small) DestroyIcon(app_icon_small);
    CoUninitialize();
    if (single_instance_mtx) {
        if (owns_instance) ReleaseMutex(single_instance_mtx);
        CloseHandle(single_instance_mtx);
    }
    return 0;
}
