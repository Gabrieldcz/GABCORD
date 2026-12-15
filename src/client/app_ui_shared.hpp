#pragma once

// Cores do tema ativo e estilos de botão, para as partes da interface que moram fora do app_ui.cpp
// (app_ui_extras.cpp). Os valores vêm das mesmas variáveis que o app_ui.cpp usa, então seguem o tema escolhido.

#include <imgui.h>

namespace velox::ui {

struct Palette {
    ImU32 rail_bg, sidebar_bg, main_bg, card_bg, card_inner_bg, input_bg;
    ImU32 hairline, border_pane, border_elev, input_border;
    ImU32 hover_row, active_row;
    ImU32 blurple, blurple_hov, blurple_act;
    ImU32 sec_btn, sec_btn_hov;
    ImU32 green, red, amber, gold;
    ImU32 text_primary, text_secondary, text_muted;
};

Palette Pal();
void PushPrimaryBtn();
void PopPrimaryBtn();
void PushDangerBtn();
void PopDangerBtn();
void PushSuccessBtn();
void PopSuccessBtn();
// Título à esquerda e valor à direita, na linha acima de um slider sem texto: escrito dentro do trilho, o valor some
// atrás da bolinha
void SliderHeader(const char* title, const char* value, float width, ImFont* small_font);
inline ImU32 Alpha(ImU32 col, unsigned a) { return (col & 0x00FFFFFFu) | (static_cast<ImU32>(a & 0xFFu) << 24); }

} // namespace velox::ui
