// Testes da leveza do app: ritmo dos quadros, segundo plano, texturas e cópias de estado.
// Rodam na suíte completa e sozinhos com "gabcord_tests.exe --leveza-only".

#include "client/frame_pacing.hpp"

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

void TestFramePacing() {
    const int idle = FramesPerMinute([](FramePace&, uint32_t) {});
    LCHECK(idle <= 120, "janela parada: %d quadros por minuto", idle);

    const int speaking = FramesPerMinute([](FramePace& p, uint32_t) { p.animating = true; });
    LCHECK(speaking >= 1700 && speaking <= 2000, "alguém falando com a janela em foco: %d quadros por minuto", speaking);

    const int away = FramesPerMinute([](FramePace& p, uint32_t) { p.animating = true; p.focused = false; });
    LCHECK(away <= 1000 && away >= 850, "alguém falando com um jogo em foco: %d quadros por minuto", away);
    const int away_busy = FramesPerMinute([](FramePace& p, uint32_t t) { p.changed = t % 20 == 0; p.focused = false; });
    LCHECK(away_busy <= 1000, "call agitada (50 mudanças por segundo) sem foco: %d quadros por minuto", away_busy);
    const int away_idle = FramesPerMinute([](FramePace& p, uint32_t) { p.focused = false; });
    LCHECK(away_idle <= 60, "parada e sem foco: %d quadros por minuto", away_idle);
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

} // namespace
} // namespace velox

int RunLevezaTests() {
    using namespace velox;
    std::printf("\n=== Leveza do app: quadros, segundo plano e memória ===\n");
    g_lev_failures = 0;
    TestFramePacing();
    return g_lev_failures;
}
