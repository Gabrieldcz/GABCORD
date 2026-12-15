// Testes da leveza do app: ritmo dos quadros, segundo plano, texturas e cópias de estado.
// Rodam na suíte completa e sozinhos com "gabcord_tests.exe --leveza-only".

#include "client/frame_pacing.hpp"
#include "common/global_keys.hpp"
#include "client/process_power.hpp"
#include "client/window_cover.hpp"

#include <cstdio>
#include <functional>

namespace velox {
namespace {

int g_lev_failures = 0;

#define LCHECK(cond, ...) do { \
    if (cond) { std::printf("  [PASS] "); } \
    else { std::printf("  [FAIL] "); ++g_lev_failures; } \
    std::printf(__VA_ARGS__); std::printf("\n"); \
} while (0)

// Simula um minuto da janela, milissegundo a milissegundo, num monitor de 144 Hz
int FramesPerMinute(const std::function<void(FramePace&, uint32_t)>& situation) {
    int frames = 0;
    uint32_t last_draw = 0, last_input = 0xF0000000u;
    for (uint32_t t = 1; t <= 60000; ++t) {
        FramePace p;
        situation(p, t);
        if (p.input) last_input = t;
        p.since_input_ms = last_input == 0xF0000000u ? 0xFFFFFFu : t - last_input;
        p.since_draw_ms = t - last_draw;
        if (p.since_draw_ms < 7u) continue; // vsync
        if (MsUntilNextFrame(p) > 0) continue;
        ++frames;
        last_draw = t;
    }
    return frames;
}

// O aviso do atalho chega na thread da interface, e só para teclas que são atalho
void TestHotkeyWake() {
    const HWND wnd = CreateWindowExW(0, L"STATIC", L"", 0, 0, 0, 0, 0, HWND_MESSAGE, nullptr, GetModuleHandleW(nullptr), nullptr);
    constexpr UINT kWake = WM_APP + 7;
    MSG m{};
    const auto woke = [&] { return PeekMessageW(&m, wnd, kWake, kWake, PM_REMOVE) != 0; };
    global_keys::SetActiveForTest(true);
    global_keys::SetWakeForTest(wnd, kWake);
    global_keys::ConsumePress(0x78); // F9 passa a ser um atalho
    global_keys::InjectForTest(0x57, true); // W, a tecla de andar do jogo
    global_keys::InjectForTest(0x57, false);
    LCHECK(!woke(), "tecla do jogo não acorda a interface");
    global_keys::InjectForTest(0x78, true);
    LCHECK(woke(), "atalho acorda a interface na hora");
    LCHECK(global_keys::ConsumePress(0x78), "e o toque está lá para ser atendido");
    global_keys::RevalidateStuckKeys();
    LCHECK(global_keys::IsDown(0x78), "tecla recém-apertada não é tomada por presa");
    global_keys::InjectForTest(0x78, false);
    global_keys::SetWakeForTest(nullptr, 0);
    global_keys::SetActiveForTest(false);
    DestroyWindow(wnd);

    // A thread de verdade liga e desliga sozinha, sem travar
    const bool ok = global_keys::Start(nullptr, 0);
    const bool active = global_keys::IsActive();
    global_keys::Stop();
    LCHECK(ok == active && !global_keys::IsActive(), "thread das teclas liga e desliga");
}

void TestFramePacing() {
    const int idle = FramesPerMinute([](FramePace&, uint32_t) {});
    LCHECK(idle <= 120, "janela parada: %d quadros por minuto", idle);

    const int speaking = FramesPerMinute([](FramePace& p, uint32_t) { p.animating = true; });
    LCHECK(speaking >= 1700 && speaking <= 2000, "alguém falando com a janela em foco: %d quadros por minuto", speaking);

    const int away = FramesPerMinute([](FramePace& p, uint32_t) { p.animating = true; p.focused = false; });
    LCHECK(away <= 1000 && away >= 850, "alguém falando com um jogo em foco: %d quadros por minuto", away);
    const int away_busy = FramesPerMinute([](FramePace& p, uint32_t t) { p.changed = t % 20 == 0; p.focused = false; });
    LCHECK(away_busy <= 1000, "call agitada (50 mudanças por segundo) sem foco: %d quadros por minuto", away_busy);
    LCHECK(UiTickMs(true, false) == 45 && UiTickMs(false, true) == 150 && UiTickMs(false, false) == 500,
           "ronda do TickUi: curta em call, longa com tudo parado");
    const int away_idle = FramesPerMinute([](FramePace& p, uint32_t) { p.focused = false; });
    LCHECK(away_idle <= 60, "parada e sem foco: %d quadros por minuto", away_idle);
    const int fluid = FramesPerMinute([](FramePace& p, uint32_t) { p.fluid = true; });
    LCHECK(fluid >= 8500 && fluid <= 8700, "arrastar, rolar e abrir janela seguem os 144 Hz do monitor: %d quadros por minuto", fluid);
    const int fluid_game = FramesPerMinute([](FramePace& p, uint32_t) { p.fluid = true; p.hover = true; p.game_open = true; });
    LCHECK(fluid_game <= 4100 && fluid_game >= 3000, "com jogo aberto o mesmo movimento fica em 60: %d quadros por minuto", fluid_game);
    const int passeio = FramesPerMinute([](FramePace& p, uint32_t) { p.hover = true; });
    LCHECK(passeio <= 4100, "só passear o mouse continua em 60: %d quadros por minuto", passeio);
    FramePace touch;
    touch.input = true;
    touch.focused = false;
    LCHECK(MsUntilNextFrame(touch) == 0, "passar o mouse na janela sem foco desenha na hora");

    FramePace click;
    click.input = true;
    LCHECK(MsUntilNextFrame(click) == 0, "clique e tecla desenham na hora, mesmo logo depois de outro quadro");
    FramePace news;
    news.changed = true;
    LCHECK(MsUntilNextFrame(news) == 0, "mensagem nova aparece na hora");
    FramePace after;
    after.since_input_ms = 60;
    after.since_draw_ms = 16;
    LCHECK(MsUntilNextFrame(after) == 0, "logo depois do clique segue a 60 quadros por segundo");
    FramePace toast;
    toast.since_draw_ms = 100;
    toast.due_in_ms = 200;
    LCHECK(MsUntilNextFrame(toast) == 200, "aviso na tela: dorme até a hora de ele sumir");
    toast.due_in_ms = 0;
    toast.focused = false;
    toast.since_draw_ms = 20;
    LCHECK(MsUntilNextFrame(toast) == 40, "hora marcada não fura o teto da janela sem foco");
    const int hover = FramesPerMinute([](FramePace& p, uint32_t) { p.hover = true; });
    LCHECK(hover <= 4000 && hover >= 3600, "mouse passeando num monitor de 144 Hz: %d quadros por minuto", hover);
    const int drag = FramesPerMinute([](FramePace& p, uint32_t) { p.input = true; });
    LCHECK(drag > 8000, "arrastar e rolar seguem na taxa do monitor: %d quadros por minuto", drag);
}

void TestWindowCover() {
    const RECT me{100, 100, 900, 700};
    LCHECK(RectsCoverAll(me, {{0, 0, 1920, 1080}}), "jogo em tela cheia tapa a janela");
    LCHECK(RectsCoverAll(me, {{0, 0, 500, 1080}, {500, 0, 1920, 1080}}), "duas janelas lado a lado tapam a janela");
    LCHECK(!RectsCoverAll(me, {{0, 0, 899, 1080}}), "uma coluna de 1 pixel aparecendo já conta como visível");
    LCHECK(!RectsCoverAll(me, {{200, 200, 300, 300}}) && !RectsCoverAll(me, {}), "janela pequena por cima não tapa");

    // Com janelas de verdade, escondidas fora da tela
    const wchar_t* cls = L"GabcordTesteTapada";
    WNDCLASSW wc{};
    wc.lpfnWndProc = DefWindowProcW;
    wc.hInstance = GetModuleHandleW(nullptr);
    wc.lpszClassName = cls;
    RegisterClassW(&wc);
    auto janela = [&](int x, int y, int w, int h) {
        HWND wnd = CreateWindowExW(WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE, cls, L"", WS_POPUP, x, y, w, h, nullptr, nullptr, wc.hInstance, nullptr);
        ShowWindow(wnd, SW_SHOWNOACTIVATE);
        return wnd;
    };
    HWND below = janela(-20000, -20000, 400, 300);
    LCHECK(!IsWindowFullyCovered(below), "janela sozinha não está tapada");
    HWND top = janela(-20010, -20010, 500, 400);
    SetWindowPos(top, HWND_TOP, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
    SetWindowPos(below, top, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
    LCHECK(IsWindowFullyCovered(below), "janela maior por cima tapa");
    LCHECK(!IsWindowFullyCovered(top), "a de cima continua visível");
    LARGE_INTEGER f, a, b;
    QueryPerformanceFrequency(&f);
    QueryPerformanceCounter(&a);
    for (int i = 0; i < 200; ++i) IsWindowFullyCovered(below);
    QueryPerformanceCounter(&b);
    std::printf("  conferir se está tapada: %.0f us\n", static_cast<double>(b.QuadPart - a.QuadPart) * 1e6 / static_cast<double>(f.QuadPart) / 200.0);
    ShowWindow(top, SW_HIDE);
    LCHECK(!IsWindowFullyCovered(below), "saiu de cima: volta a ser visível");
    DestroyWindow(top);
    DestroyWindow(below);
}

void TestPowerMode() {
    auto state = [] {
        PROCESS_POWER_THROTTLING_STATE st{};
        st.Version = PROCESS_POWER_THROTTLING_CURRENT_VERSION;
        GetProcessInformation(GetCurrentProcess(), ProcessPowerThrottling, &st, sizeof(st));
        return st;
    };
    LCHECK(ApplyPowerMode(PowerMode::Economy) && (state().StateMask & PROCESS_POWER_THROTTLING_EXECUTION_SPEED),
           "na bandeja sem call o processo entra no modo econômico do Windows");
    LCHECK(ApplyPowerMode(PowerMode::Call) && (state().ControlMask & PROCESS_POWER_THROTTLING_EXECUTION_SPEED) &&
               (state().StateMask & PROCESS_POWER_THROTTLING_EXECUTION_SPEED) == 0,
           "em call o modo econômico fica proibido, mesmo minimizado");
    LCHECK(ApplyPowerMode(PowerMode::Normal) && state().ControlMask == 0, "janela aberta sem call: o Windows decide");
}

} // namespace
} // namespace velox

int RunLevezaTests() {
    using namespace velox;
    std::printf("\n=== Leveza do app: quadros, segundo plano e memória ===\n");
    g_lev_failures = 0;
    TestHotkeyWake();
    TestFramePacing();
    TestWindowCover();
    TestPowerMode();
    return g_lev_failures;
}
