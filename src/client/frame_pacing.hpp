#pragma once

#include <algorithm>
#include <cstdint>

// Ritmo dos quadros da janela: decide quando redesenhar. Sem Windows nem D3D aqui, para dar para testar
// (tests/leveza_tests.cpp simula um minuto de cada situação e conta os quadros).
namespace velox {

struct FramePace {
    bool changed = false;     // o estado mostrado mudou (mensagem nova, alguém falou, dispositivo sumiu...)
    bool input = false;       // chegou clique, tecla, roda, arrasto ou evento da janela desde o último quadro
    bool hover = false;       // só o mouse andou, sem botão apertado
    bool video = false;       // assistindo transmissão: quadro de vídeo novo acorda a janela por conta própria
    bool animating = false;   // tem algo se mexendo na tela
    bool fluid = false;       // movimento que o olho segue: arrastando, rolando, janela ou aviso abrindo e sumindo
    bool low_power = false;   // modo leve
    bool game_open = false;   // tem um jogo rodando (mesmo com a nossa janela em foco)
    bool focused = true;      // a janela em primeiro plano é a nossa
    uint32_t due_in_ms = 0xFFFFFFFFu; // a tela tem hora marcada para mudar (aviso some, GIF troca de quadro)
    uint32_t since_input_ms = 0xFFFFFFFFu;
    uint32_t since_draw_ms = 0;
};

// De quanto em quanto tempo o TickUi roda. Tecla global e mudança de estado acordam o laço na hora; só precisam
// de ronda curta o aviso de "está falando" da call, atalho em botão do mouse e a reconexão (hora marcada).
inline uint32_t UiTickMs(bool in_call, bool needs_polling) {
    if (in_call) return 45;
    return needs_polling ? 150u : 500u;
}

// Depois de um clique ou da roda, por quanto tempo a tela ainda se assenta (o escurecer atrás de uma janela que abre
// leva uns 170 ms)
inline constexpr uint32_t kFluidAfterActionMs = 250;

// Intervalo entre quadros nesta situação (0 = no ritmo do monitor)
inline uint32_t FrameIntervalMs(const FramePace& p) {
    if (p.input) return 0;
    // Movimento de verdade segue a taxa do monitor (144, 240 Hz) enquanto durar; com jogo aberto a placa é dele
    if (p.fluid && p.focused && !p.low_power && !p.game_open) return 0;
    // Aberta ao lado de um jogo ou em outro monitor: 15 quadros por segundo bastam para ver quem fala e ler o
    // chat. Passou o mouse ou clicou nela, volta ao ritmo normal na hora.
    const bool away = !p.focused && p.since_input_ms >= 450u;
    if (p.changed) return away ? 60u : 0u;
    if (p.video) return p.since_input_ms < 150u ? 16u : 100u; // entre um quadro de vídeo e outro: mouse e contadores
    uint32_t iv = away ? 1000u : 500u; // parado: só o cursor do texto, o relógio da call e os contadores
    if (p.animating) iv = away ? (p.low_power ? 120u : 60u) : (p.low_power ? 40u : 30u);
    // Mouse passeando e assentando depois de um clique: 60 por segundo. O cursor é do Windows e continua liso;
    // num monitor de 144 ou 240 Hz redesenhar a janela inteira a cada passo só gasta CPU e placa.
    if (p.hover || p.since_input_ms < 120u) iv = p.low_power ? 32u : 15u;
    else if (p.since_input_ms < 450u) iv = std::min(iv, 32u); // dicas com atraso, janelas assentando
    return iv;
}

// Quanto falta para o próximo quadro (0 = desenha agora)
inline uint32_t MsUntilNextFrame(const FramePace& p) {
    const uint32_t iv = FrameIntervalMs(p);
    const uint32_t wait = p.since_draw_ms >= iv ? 0u : iv - p.since_draw_ms;
    if (p.due_in_ms >= wait) return wait;
    const uint32_t min_iv = p.focused ? 15u : 60u;
    return std::max(p.due_in_ms, p.since_draw_ms >= min_iv ? 0u : min_iv - p.since_draw_ms);
}

} // namespace velox
