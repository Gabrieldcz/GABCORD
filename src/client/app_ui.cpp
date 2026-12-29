#include "client/app_ui.hpp"
#include "client/app_ui_shared.hpp"
#include "client/app_updater.hpp"
#include "common/app_version.hpp"
#include "server/music_bot.hpp"
#include "client/gabcord_logo_data.hpp"
#include "client/theme_icon_gen.hpp"
#include "client/ui_icons.hpp"
#include "common/app_paths.hpp"
#include "common/external_launch.hpp"

#include <windows.h>
#include <dwmapi.h>
#include <shellapi.h>
#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <ctime>

#ifndef DWMWA_CAPTION_COLOR
#define DWMWA_CAPTION_COLOR 35
#endif

namespace velox {

namespace {
// Dimensões base do layout em 100% de DPI (escaladas de forma limpa via AppUI::S())
constexpr float kBaseRailW = 76.0f;
constexpr float kBaseSidebarW = 278.0f;
constexpr float kBaseMemberListW = 264.0f;
constexpr float kBaseHeaderH = 56.0f;
constexpr uint32_t kToastFadeMs = 300; // o aviso some desbotando neste tempo

// ============================================================================
// Sistema dinâmico de profundidade que segue o tema (4 temas selecionados, L0..L4 + texto WCAG AA/AAA)
// ============================================================================
ImU32 kColRailBg        = IM_COL32(14, 16, 21, 255);    // L0 Deep: #0E1015
ImU32 kColStageBg       = IM_COL32(14, 16, 21, 255);    // L0 Deep: #0E1015
ImU32 kColSidebarBg     = IM_COL32(21, 24, 33, 255);    // L1 Nav:  #151821
ImU32 kColMainBg        = IM_COL32(29, 33, 44, 255);    // L2 Main: #1D212C
ImU32 kColCardBg        = IM_COL32(35, 40, 54, 255);    // L3 Card: #232836
ImU32 kColCardInnerBg   = IM_COL32(23, 27, 38, 255);    // Inner:   #171B26
ImU32 kColDockBg        = IM_COL32(35, 40, 54, 255);    // L3 Dock: #232836
ImU32 kColInputBg       = IM_COL32(17, 20, 28, 255);    // L4 Input:#11141C

ImU32 kColHairline      = IM_COL32(38, 44, 61, 255);    // #262C3D divisor interno
ImU32 kColBorderPane    = IM_COL32(46, 53, 72, 255);    // #2E3548 divisor nítido de painel/cabeçalho
ImU32 kColDockBorder    = IM_COL32(56, 64, 87, 255);    // #384057 borda elevada de dock/card
ImU32 kColBorderElev    = IM_COL32(60, 69, 94, 255);    // #3C455E borda de modais/popouts
ImU32 kColInputBorder   = IM_COL32(52, 60, 82, 255);    // #343C52 borda ociosa do input rebaixado

ImU32 kColHoverRow      = IM_COL32(39, 45, 61, 255);    // #272D3D
ImU32 kColActiveRow     = IM_COL32(49, 56, 77, 255);    // #31384D
ImU32 kColPressedRow    = IM_COL32(59, 68, 94, 255);    // #3B445E

ImU32 kColBlurple       = IM_COL32(88, 101, 242, 255);  // #5865F2
ImU32 kColBlurpleHov    = IM_COL32(108, 120, 247, 255); // #6C78F7
ImU32 kColBlurpleAct    = IM_COL32(71, 82, 196, 255);   // #4752C4
ImU32 kColSecBtn        = IM_COL32(43, 49, 67, 255);    // Botão secundário ocioso
ImU32 kColSecBtnHov     = IM_COL32(53, 61, 83, 255);    // Botão secundário em hover
ImU32 kColSecBtnAct     = IM_COL32(36, 41, 56, 255);    // Botão secundário pressionado
constexpr ImU32 kColGreen         = IM_COL32(35, 165, 90, 255);   // #23A55A
constexpr ImU32 kColGreenHov      = IM_COL32(43, 190, 105, 255);  // #2BBE69
constexpr ImU32 kColRed           = IM_COL32(239, 71, 76, 255);   // #EF474C
constexpr ImU32 kColLiveRed       = IM_COL32(218, 55, 60, 255);   // #DA373C
constexpr ImU32 kColAmber         = IM_COL32(240, 178, 50, 255);  // #F0B232 Aviso / medidor do microfone
constexpr ImU32 kColGold          = IM_COL32(246, 196, 78, 255);  // #F6C44E Dourado do dono do app

constexpr ImU32 kColTextPrimary   = IM_COL32(244, 246, 250, 255); // #F4F6FA
constexpr ImU32 kColTextSecondary = IM_COL32(197, 204, 218, 255); // #C5CCDA
constexpr ImU32 kColTextMuted     = IM_COL32(145, 156, 176, 255); // #919CB0 (WCAG AA+)
constexpr ImU32 kColTextSubtle    = IM_COL32(138, 149, 170, 255); // #8A95AA

struct ThemePreviewInfo {
    const char* name;
    const char* desc;
    ImU32 bg_swatch;
    ImU32 surface_swatch;
    ImU32 accent_swatch;
};

constexpr ThemePreviewInfo kThemeCatalog[4] = {
    { "Obsidiana",       "Azul-grafite equilibrado (padrão)", IM_COL32(14, 16, 21, 255), IM_COL32(29, 33, 44, 255), IM_COL32(88, 101, 242, 255) },
    { "Meia-noite AMOLED", "Preto profundo OLED de alto contraste", IM_COL32(5, 6, 8, 255), IM_COL32(17, 20, 27, 255), IM_COL32(99, 112, 247, 255) },
    { "Ardósia nórdica", "Ardósia ártica fria com azul ciano", IM_COL32(17, 22, 31, 255), IM_COL32(32, 41, 58, 255), IM_COL32(56, 152, 236, 255) },
    { "Carmesim escuro", "Carbono escuro com destaque carmesim", IM_COL32(15, 12, 16, 255), IM_COL32(32, 26, 35, 255), IM_COL32(224, 69, 90, 255) }
};

void LoadThemePalette(int theme_id) {
    switch (std::clamp(theme_id, 0, 3)) {
        case 1: // Midnight AMOLED
            kColRailBg      = IM_COL32(5, 6, 8, 255);
            kColStageBg     = IM_COL32(5, 6, 8, 255);
            kColSidebarBg   = IM_COL32(11, 13, 18, 255);
            kColMainBg      = IM_COL32(17, 20, 27, 255);
            kColCardBg      = IM_COL32(24, 28, 38, 255);
            kColCardInnerBg = IM_COL32(14, 17, 24, 255);
            kColDockBg      = IM_COL32(24, 28, 38, 255);
            kColInputBg     = IM_COL32(9, 11, 16, 255);
            kColHairline    = IM_COL32(29, 34, 48, 255);
            kColBorderPane  = IM_COL32(37, 44, 61, 255);
            kColDockBorder  = IM_COL32(47, 55, 76, 255);
            kColBorderElev  = IM_COL32(54, 64, 88, 255);
            kColInputBorder = IM_COL32(43, 51, 71, 255);
            kColHoverRow    = IM_COL32(28, 33, 46, 255);
            kColActiveRow   = IM_COL32(37, 44, 62, 255);
            kColPressedRow  = IM_COL32(46, 55, 77, 255);
            kColBlurple     = IM_COL32(99, 112, 247, 255);
            kColBlurpleHov  = IM_COL32(119, 131, 252, 255);
            kColBlurpleAct  = IM_COL32(78, 90, 206, 255);
            kColSecBtn      = IM_COL32(31, 36, 50, 255);
            kColSecBtnHov   = IM_COL32(42, 49, 68, 255);
            kColSecBtnAct   = IM_COL32(24, 28, 40, 255);
            break;
        case 2: // Nordic Slate
            kColRailBg      = IM_COL32(17, 22, 31, 255);
            kColStageBg     = IM_COL32(17, 22, 31, 255);
            kColSidebarBg   = IM_COL32(24, 31, 44, 255);
            kColMainBg      = IM_COL32(32, 41, 58, 255);
            kColCardBg      = IM_COL32(40, 51, 71, 255);
            kColCardInnerBg = IM_COL32(27, 35, 50, 255);
            kColDockBg      = IM_COL32(40, 51, 71, 255);
            kColInputBg     = IM_COL32(20, 26, 37, 255);
            kColHairline    = IM_COL32(45, 57, 79, 255);
            kColBorderPane  = IM_COL32(55, 69, 94, 255);
            kColDockBorder  = IM_COL32(66, 82, 112, 255);
            kColBorderElev  = IM_COL32(73, 90, 122, 255);
            kColInputBorder = IM_COL32(60, 75, 102, 255);
            kColHoverRow    = IM_COL32(44, 56, 78, 255);
            kColActiveRow   = IM_COL32(54, 68, 94, 255);
            kColPressedRow  = IM_COL32(66, 82, 112, 255);
            kColBlurple     = IM_COL32(56, 152, 236, 255);
            kColBlurpleHov  = IM_COL32(78, 168, 245, 255);
            kColBlurpleAct  = IM_COL32(41, 124, 198, 255);
            kColSecBtn      = IM_COL32(48, 60, 84, 255);
            kColSecBtnHov   = IM_COL32(59, 74, 102, 255);
            kColSecBtnAct   = IM_COL32(39, 49, 69, 255);
            break;
        case 3: // Crimson Dark
            kColRailBg      = IM_COL32(15, 12, 16, 255);
            kColStageBg     = IM_COL32(15, 12, 16, 255);
            kColSidebarBg   = IM_COL32(23, 19, 25, 255);
            kColMainBg      = IM_COL32(32, 26, 35, 255);
            kColCardBg      = IM_COL32(42, 34, 46, 255);
            kColCardInnerBg = IM_COL32(27, 22, 30, 255);
            kColDockBg      = IM_COL32(42, 34, 46, 255);
            kColInputBg     = IM_COL32(19, 15, 21, 255);
            kColHairline    = IM_COL32(50, 41, 55, 255);
            kColBorderPane  = IM_COL32(61, 50, 67, 255);
            kColDockBorder  = IM_COL32(74, 60, 82, 255);
            kColBorderElev  = IM_COL32(82, 66, 90, 255);
            kColInputBorder = IM_COL32(66, 54, 73, 255);
            kColHoverRow    = IM_COL32(48, 39, 53, 255);
            kColActiveRow   = IM_COL32(61, 49, 68, 255);
            kColPressedRow  = IM_COL32(74, 59, 82, 255);
            kColBlurple     = IM_COL32(224, 69, 90, 255);
            kColBlurpleHov  = IM_COL32(238, 88, 108, 255);
            kColBlurpleAct  = IM_COL32(186, 50, 69, 255);
            kColSecBtn      = IM_COL32(52, 42, 57, 255);
            kColSecBtnHov   = IM_COL32(65, 52, 72, 255);
            kColSecBtnAct   = IM_COL32(43, 35, 48, 255);
            break;
        case 0:
        default: // Obsidian
            kColRailBg      = IM_COL32(14, 16, 21, 255);
            kColStageBg     = IM_COL32(14, 16, 21, 255);
            kColSidebarBg   = IM_COL32(21, 24, 33, 255);
            kColMainBg      = IM_COL32(29, 33, 44, 255);
            kColCardBg      = IM_COL32(35, 40, 54, 255);
            kColCardInnerBg = IM_COL32(23, 27, 38, 255);
            kColDockBg      = IM_COL32(35, 40, 54, 255);
            kColInputBg     = IM_COL32(17, 20, 28, 255);
            kColHairline    = IM_COL32(38, 44, 61, 255);
            kColBorderPane  = IM_COL32(46, 53, 72, 255);
            kColDockBorder  = IM_COL32(56, 64, 87, 255);
            kColBorderElev  = IM_COL32(60, 69, 94, 255);
            kColInputBorder = IM_COL32(52, 60, 82, 255);
            kColHoverRow    = IM_COL32(39, 45, 61, 255);
            kColActiveRow   = IM_COL32(49, 56, 77, 255);
            kColPressedRow  = IM_COL32(59, 68, 94, 255);
            kColBlurple     = IM_COL32(88, 101, 242, 255);
            kColBlurpleHov  = IM_COL32(108, 120, 247, 255);
            kColBlurpleAct  = IM_COL32(71, 82, 196, 255);
            kColSecBtn      = IM_COL32(43, 49, 67, 255);
            kColSecBtnHov   = IM_COL32(53, 61, 83, 255);
            kColSecBtnAct   = IM_COL32(36, 41, 56, 255);
            break;
    }
}

inline ImU32 WithAlpha(ImU32 col, uint8_t alpha) {
    return (col & 0x00FFFFFFu) | (static_cast<ImU32>(alpha) << 24);
}

inline uint32_t ImU32ToRgb24(ImU32 col) {
    const uint32_t r = (col >> IM_COL32_R_SHIFT) & 0xFFu;
    const uint32_t g = (col >> IM_COL32_G_SHIFT) & 0xFFu;
    const uint32_t b = (col >> IM_COL32_B_SHIFT) & 0xFFu;
    return (r << 16) | (g << 8) | b;
}

const uint32_t kAccentSwatches[8] = {
    0x5865F2, 0x23A55A, 0x0EA5E9, 0x9333EA, 0xE11D48, 0xEA580C, 0xCA8A04, 0x0D9488
};

// Modo leve: sem as sombras (três retângulos grandes com transparência por janela, cartão e barra)
bool g_sem_sombras = false;

void DrawSoftShadow(ImDrawList* dl, ImVec2 p0, ImVec2 p1, float rounding, float scale = 1.0f) {
    if (!dl || g_sem_sombras) return;
    const float offsets[3] = { 3.0f * scale, 7.0f * scale, 13.0f * scale };
    const int alphas[3]    = { 58, 34, 16 };
    const auto paint = [&] {
        for (int i = 2; i >= 0; --i) {
            float pad = offsets[i];
            dl->AddRectFilled(ImVec2(p0.x - pad, p0.y - pad * 0.6f),
                              ImVec2(p1.x + pad, p1.y + pad * 1.15f),
                              IM_COL32(0, 0, 0, alphas[i]), rounding + pad * 0.45f);
        }
    };
    const ImVec2 in0(p0.x + rounding, p0.y + rounding), in1(p1.x - rounding, p1.y - rounding);
    if (in1.x - in0.x < 200.0f || in1.y - in0.y < 200.0f) {
        paint();
        return;
    }
    // Janela grande: o miolo fica todo debaixo dela. Pinta só a moldura em volta, em quatro faixas; antes as três
    // camadas cobriam a janela inteira e custavam à placa mais do que a própria janela.
    const float far_px = 100000.0f;
    const ImVec2 bands[4][2] = {{ImVec2(-far_px, -far_px), ImVec2(far_px, in0.y)},
                                {ImVec2(-far_px, in1.y), ImVec2(far_px, far_px)},
                                {ImVec2(-far_px, in0.y), ImVec2(in0.x, in1.y)},
                                {ImVec2(in1.x, in0.y), ImVec2(far_px, in1.y)}};
    for (const auto& b : bands) {
        dl->PushClipRect(b[0], b[1], true);
        paint();
        dl->PopClipRect();
    }
}

void DrawItemFocusBorder(float rounding = 8.0f) {
    if (!ImGui::IsItemActive()) return;
    ImDrawList* dl = ImGui::GetWindowDrawList();
    ImVec2 rmin = ImGui::GetItemRectMin();
    ImVec2 rmax = ImGui::GetItemRectMax();
    dl->AddRect(ImVec2(rmin.x - 1.5f, rmin.y - 1.5f), ImVec2(rmax.x + 1.5f, rmax.y + 1.5f),
                WithAlpha(kColBlurple, 78), rounding + 1.5f, 0, 2.5f);
    dl->AddRect(rmin, rmax, kColBlurple, rounding, 0, 1.5f);
}

void PushPrimaryBtnStyle() {
    ImGui::PushStyleColor(ImGuiCol_Button, ImGui::ColorConvertU32ToFloat4(kColBlurple));
    ImGui::PushStyleColor(ImGuiCol_ButtonHovered, ImGui::ColorConvertU32ToFloat4(kColBlurpleHov));
    ImGui::PushStyleColor(ImGuiCol_ButtonActive, ImGui::ColorConvertU32ToFloat4(kColBlurpleAct));
    ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(1.0f, 1.0f, 1.0f, 1.0f));
    ImGui::PushStyleVar(ImGuiStyleVar_FrameBorderSize, 0.0f);
}
void PopPrimaryBtnStyle() {
    ImGui::PopStyleVar(1);
    ImGui::PopStyleColor(4);
}

void PushSuccessBtnStyle() {
    ImGui::PushStyleColor(ImGuiCol_Button, ImGui::ColorConvertU32ToFloat4(kColGreen));
    ImGui::PushStyleColor(ImGuiCol_ButtonHovered, ImGui::ColorConvertU32ToFloat4(kColGreenHov));
    ImGui::PushStyleColor(ImGuiCol_ButtonActive, ImVec4(0.114f, 0.541f, 0.294f, 1.0f));
    ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(1.0f, 1.0f, 1.0f, 1.0f));
    ImGui::PushStyleVar(ImGuiStyleVar_FrameBorderSize, 0.0f);
}
void PopSuccessBtnStyle() {
    ImGui::PopStyleVar(1);
    ImGui::PopStyleColor(4);
}

void PushDangerBtnStyle() {
    ImGui::PushStyleColor(ImGuiCol_Button, ImGui::ColorConvertU32ToFloat4(kColLiveRed));
    ImGui::PushStyleColor(ImGuiCol_ButtonHovered, ImGui::ColorConvertU32ToFloat4(kColRed));
    ImGui::PushStyleColor(ImGuiCol_ButtonActive, ImVec4(0.725f, 0.165f, 0.184f, 1.0f));
    ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(1.0f, 1.0f, 1.0f, 1.0f));
    ImGui::PushStyleVar(ImGuiStyleVar_FrameBorderSize, 0.0f);
}
void PopDangerBtnStyle() {
    ImGui::PopStyleVar(1);
    ImGui::PopStyleColor(4);
}

void OpenFileWithShell(const std::string& utf8_path, bool reveal_in_folder) {
    if (utf8_path.empty()) return;
    if (!AllowExternalLaunch(utf8_path)) return; // testes: nunca abre o Explorer nem o arquivo de verdade
    std::filesystem::path p = PathFromUtf8(utf8_path);
    if (reveal_in_folder) {
        std::wstring args = L"/select,\"" + p.wstring() + L"\"";
        ShellExecuteW(nullptr, L"open", L"explorer.exe", args.c_str(), nullptr, SW_SHOWNORMAL);
    } else {
        ShellExecuteW(nullptr, L"open", p.c_str(), nullptr, nullptr, SW_SHOWNORMAL);
    }
}

std::string FileExtensionUpper(const std::string& filename) {
    size_t dot = filename.rfind('.');
    if (dot == std::string::npos || dot + 1 >= filename.size()) return "ARQUIVO";
    std::string ext = filename.substr(dot + 1);
    if (ext.size() > 5) ext.resize(5);
    for (char& ch : ext) ch = static_cast<char>(std::toupper(static_cast<unsigned char>(ch)));
    return ext;
}

// Nome amigável da rota de conexão (o termo técnico fica só na dica)
std::string FriendlyTransportLabel(const std::string& mode) {
    if (mode == "Relay TLS 443") return "Pela nuvem (relay)";
    if (mode == "P2P") return "Direto entre PCs (P2P)";
    return mode;
}

bool DrawAccentSwatchRow(const char* id_prefix, uint32_t& selected_rgb, float scale) {
    bool changed = false;
    ImDrawList* dl = ImGui::GetWindowDrawList();
    const float sz = std::round(26.0f * scale);
    const float gap = std::round(10.0f * scale);
    const float r_outer = sz * 0.5f;
    const float r_inner = sz * 0.36f;

    const float right_x = ImGui::GetCursorScreenPos().x + ImGui::GetContentRegionAvail().x;
    for (int i = 0; i < 8; ++i) {
        // Janela estreita com zoom: as últimas cores descem para outra linha em vez de ficar cortadas na borda
        if (i > 0 && ImGui::GetItemRectMax().x + gap + sz <= right_x) ImGui::SameLine(0, gap);
        ImGui::PushID(id_prefix);
        ImGui::PushID(i);
        ImVec2 p = ImGui::GetCursorScreenPos();
        if (ImGui::InvisibleButton("##sw", ImVec2(sz, sz))) {
            selected_rgb = kAccentSwatches[i];
            changed = true;
        }
        bool sel = (selected_rgb == kAccentSwatches[i]);
        bool hov = ImGui::IsItemHovered();
        if (hov) ImGui::SetMouseCursor(ImGuiMouseCursor_Hand);
        ImVec2 c(p.x + r_outer, p.y + r_outer);
        if (sel) {
            dl->AddCircle(c, r_outer, IM_COL32(255, 255, 255, 245), 24, 2.0f * scale);
        } else if (hov) {
            dl->AddCircle(c, r_outer - 0.5f, IM_COL32(255, 255, 255, 140), 24, 1.5f * scale);
        }
        uint32_t rgb = kAccentSwatches[i];
        dl->AddCircleFilled(c, r_inner, IM_COL32((rgb >> 16) & 0xFF, (rgb >> 8) & 0xFF, rgb & 0xFF, 255), 24);
        ImGui::PopID();
        ImGui::PopID();
    }
    return changed;
}

// Celular desenhado na hora (a fonte de emoji é monocromática e não tem 📱): corpo arredondado com a tela
// recortada na cor do fundo e o botão embaixo. c = centro, h = altura total.
void DrawPhoneGlyph(ImDrawList* dl, ImVec2 c, float h, ImU32 col, ImU32 bg) {
    const float w = std::round(h * 0.62f);
    const ImVec2 a(std::round(c.x - w * 0.5f), std::round(c.y - h * 0.5f));
    const ImVec2 b(a.x + w, a.y + std::round(h));
    dl->AddRectFilled(a, b, col, std::max(1.0f, w * 0.24f));
    const float m = std::max(1.0f, std::round(w * 0.17f));
    const float bottom = std::max(2.0f, std::round(h * 0.2f));
    dl->AddRectFilled(ImVec2(a.x + m, a.y + m * 1.3f), ImVec2(b.x - m, b.y - bottom), bg, 0.0f);
    dl->AddCircleFilled(ImVec2(c.x, b.y - bottom * 0.5f), std::max(0.8f, bottom * 0.24f), bg, 8);
}

// Id do ImGui a partir de um número de 64 bits. Converter para int cortava ids grandes e somar um deslocamento
// podia estourar o int; dois itens com o mesmo id trocam cliques entre si
void PushId64(uint64_t v) {
    char b[sizeof(v)];
    std::memcpy(b, &v, sizeof(v));
    ImGui::PushID(b, b + sizeof(v));
}

} // namespace

namespace ui {
Palette Pal() {
    return Palette{kColRailBg, kColSidebarBg, kColMainBg, kColCardBg, kColCardInnerBg, kColInputBg,
                   kColHairline, kColBorderPane, kColBorderElev, kColInputBorder,
                   kColHoverRow, kColActiveRow,
                   kColBlurple, kColBlurpleHov, kColBlurpleAct,
                   kColSecBtn, kColSecBtnHov,
                   kColGreen, kColRed, kColAmber, kColGold,
                   kColTextPrimary, kColTextSecondary, kColTextMuted};
}
void SliderHeader(const char* title, const char* value, float width, ImFont* small_font) {
    if (small_font) ImGui::PushFont(small_font);
    const float x0 = ImGui::GetCursorPosX();
    ImGui::TextColored(ImGui::ColorConvertU32ToFloat4(kColTextMuted), "%s", title);
    ImGui::SameLine();
    ImGui::SetCursorPosX(x0 + width - ImGui::CalcTextSize(value).x); // SameLine(x) somaria o recuo do cartão
    ImGui::TextColored(ImGui::ColorConvertU32ToFloat4(kColTextPrimary), "%s", value);
    if (small_font) ImGui::PopFont();
}
void PushPrimaryBtn() { PushPrimaryBtnStyle(); }
void PopPrimaryBtn() { PopPrimaryBtnStyle(); }
void PushDangerBtn() { PushDangerBtnStyle(); }
void PopDangerBtn() { PopDangerBtnStyle(); }
void PushSuccessBtn() { PushSuccessBtnStyle(); }
void PopSuccessBtn() { PopSuccessBtnStyle(); }
} // namespace ui

AppUI::~AppUI() {
    Shutdown();
}

float AppUI::S(float px) const {
    return std::round(px * dpi_scale_);
}

bool AppUI::BeginCleanModal(const char* name, ImVec2 unscaled_size, bool& out_should_close,
                            bool allow_esc, bool no_scrollbar) {
    out_should_close = false;
    const ImGuiViewport* vp = ImGui::GetMainViewport();
    const float max_w = std::max(S(320.0f), vp->WorkSize.x - S(40.0f));
    const float max_h = std::max(S(260.0f), vp->WorkSize.y - S(40.0f));
    ImVec2 clamped_sz(std::min(S(unscaled_size.x), max_w),
                      std::min(S(unscaled_size.y), max_h));

    ImGui::SetNextWindowPos(vp->GetCenter(), ImGuiCond_Always, ImVec2(0.5f, 0.5f));
    // Sempre: trocar o zoom dentro das Configurações ou diminuir a janela com o modal aberto deixava o tamanho antigo
    ImGui::SetNextWindowSize(clamped_sz, ImGuiCond_Always);

    bool open = true;
    ImGuiWindowFlags flags = ImGuiWindowFlags_NoMove | ImGuiWindowFlags_NoResize |
                             ImGuiWindowFlags_NoCollapse | ImGuiWindowFlags_NoSavedSettings;
    if (no_scrollbar) {
        flags |= ImGuiWindowFlags_NoScrollbar | ImGuiWindowFlags_NoScrollWithMouse;
    }
    if (!ImGui::BeginPopupModal(name, &open, flags)) {
        return false;
    }

    // Desenha a sombra externa nítida + o separador inferior da barra de título para o modal se destacar do fundo
    ImVec2 wp = ImGui::GetWindowPos();
    ImVec2 ws = ImGui::GetWindowSize();
    DrawSoftShadow(ImGui::GetBackgroundDrawList(), wp, ImVec2(wp.x + ws.x, wp.y + ws.y), S(12.0f), dpi_scale_);
    float tb_h = ImGui::GetFrameHeight();
    ImGui::GetWindowDrawList()->AddLine(ImVec2(wp.x, wp.y + tb_h), ImVec2(wp.x + ws.x, wp.y + tb_h),
                                        kColBorderPane, 1.0f);

    // Fecha pelo X da barra de título, pela tecla ESC ou clicando no fundo escurecido fora do modal (nunca no quadro em que abriu!)
    if (ImGui::IsWindowAppearing()) {
        const uint32_t guard_until = NowSteadyMs() + 180u;
        if (modal_ignore_outside_until_ms_ < guard_until) {
            modal_ignore_outside_until_ms_ = guard_until;
        }
    }
    bool clicked_outside = false;
    if (!ImGui::IsWindowAppearing() && NowSteadyMs() >= modal_ignore_outside_until_ms_ &&
        ImGui::IsMouseClicked(ImGuiMouseButton_Left) &&
        !ImGui::IsWindowHovered(ImGuiHoveredFlags_AnyWindow | ImGuiHoveredFlags_AllowWhenBlockedByPopup)) {
        ImVec2 mp = ImGui::GetIO().MousePos;
        if (mp.x < wp.x || mp.x > wp.x + ws.x || mp.y < wp.y || mp.y > wp.y + ws.y) {
            clicked_outside = true;
        }
    }

    // Com uma lista, menu ou confirmação aberta por cima, Esc e clique fora fecham só o que está por cima. O quadro
    // anterior também conta: o ImGui já fechou a lista quando chegamos aqui.
    // Guardado por janela: com um valor só, a pergunta "Excluir cargo?" achava que o "filho" era dela mesma e não fechava.
    const int frame = ImGui::GetFrameCount();
    int* child_frame = ImGui::GetStateStorage()->GetIntRef(ImGui::GetID("##filho_aberto"), 0);
    if (ImGui::IsPopupOpen("", ImGuiPopupFlags_AnyPopupId)) *child_frame = frame;
    const bool child_on_top = *child_frame > 0 && frame - *child_frame <= 1;
    if (!open || (!child_on_top && (clicked_outside || (allow_esc && ImGui::IsKeyPressed(ImGuiKey_Escape, false))))) {
        out_should_close = true;
        ImGui::CloseCurrentPopup();
    }
    return true;
}

bool AppUI::CreateLogoTexture(ID3D11Device* device, int theme_id) {
    if (!device) return false;
    if (logo_srv_) { logo_srv_->Release(); logo_srv_ = nullptr; }
    if (logo_tex_) { logo_tex_->Release(); logo_tex_ = nullptr; }

    std::vector<uint8_t> themed_rgba;
    GenerateThemedLogoRgba(theme_id, themed_rgba);

    D3D11_TEXTURE2D_DESC td{};
    td.Width = kGabcordLogoWidth;
    td.Height = kGabcordLogoHeight;
    td.MipLevels = 1;
    td.ArraySize = 1;
    td.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    td.SampleDesc.Count = 1;
    td.Usage = D3D11_USAGE_IMMUTABLE;
    td.BindFlags = D3D11_BIND_SHADER_RESOURCE;

    D3D11_SUBRESOURCE_DATA init{};
    init.pSysMem = themed_rgba.data();
    init.SysMemPitch = kGabcordLogoWidth * 4;

    if (FAILED(device->CreateTexture2D(&td, &init, &logo_tex_)) || !logo_tex_) return false;
    if (FAILED(device->CreateShaderResourceView(logo_tex_, nullptr, &logo_srv_)) || !logo_srv_) {
        logo_tex_->Release();
        logo_tex_ = nullptr;
        return false;
    }
    logo_tex_theme_ = std::clamp(theme_id, 0, 3);
    return true;
}

uint32_t AppUI::ResolveServerColorRgb(uint32_t guild_accent_rgb) const {
    if (!core_ || core_->Config().sync_server_theme_colors) {
        return ImU32ToRgb24(kColBlurple);
    }
    return guild_accent_rgb & 0xFFFFFFu;
}

bool AppUI::Init(HWND hwnd, ID3D11Device* device, ID3D11DeviceContext* ctx, ClientCore* core) {
    hwnd_ = hwnd;
    device_ = device;
    ctx_ = ctx;
    core_ = core;
    if (!nv12_renderer_.Init(device, ctx)) return false;
    if (core_) core_->SetGpuFrameSharing(nv12_renderer_.CanSampleNv12());
    CreateLogoTexture(device, core_ ? core_->Config().ui_theme : 0);
    media_cache_.Init(device);
    media_cache_.SetLoader([core](const std::string& hash, std::vector<uint8_t>& out) { // roda na thread que abre as imagens
        if (hash.rfind("file:", 0) == 0) return ReadFileBytes(hash.substr(5), 64u * 1024u * 1024u, out); // anexo ainda não enviado
        if (!core->TryGetMediaBytes(hash, out)) return false;
        core->ReleaseMediaBytes(hash);
        return true;
    });

    const auto& cfg = core_->Config();
    CarregaCamposDoPerfil();
    std::snprintf(buf_auth_email_, sizeof(buf_auth_email_), "%s", cfg.saved_email.c_str());
    buf_new_server_name_[0] = '\0';
    input_host_port_ = cfg.host_port;
    draft_stream_ = cfg.stream;
    return true;
}

void AppUI::OnDeviceLost() {
    ReleaseMediaCropResources();
    media_cache_.Shutdown();
    if (logo_srv_) { logo_srv_->Release(); logo_srv_ = nullptr; }
    if (logo_tex_) { logo_tex_->Release(); logo_tex_ = nullptr; }
    logo_tex_theme_ = -1;
    device_ = nullptr;
    nv12_renderer_.Shutdown();
    ReleaseCameraTextures();
    ctx_ = nullptr;
}

bool AppUI::OnDeviceRestored(ID3D11Device* device, ID3D11DeviceContext* ctx) {
    OnDeviceLost();
    if (!device || !ctx) return false;
    device_ = device;
    ctx_ = ctx;
    if (!nv12_renderer_.Init(device, ctx)) return false;
    if (core_) core_->SetGpuFrameSharing(nv12_renderer_.CanSampleNv12());
    CreateLogoTexture(device, core_ ? core_->Config().ui_theme : 0);
    media_cache_.Init(device);
    return true;
}

void AppUI::Shutdown() {
    OnDeviceLost();
    core_ = nullptr;
    hwnd_ = nullptr;
}

void AppUI::OnEnterBackground() {
    // Escondida com as configurações abertas, a janela para de desenhar mas o teste de microfone seguia tocando a
    // própria voz e o teste de câmera seguia com a câmera ligada
    if (core_) {
        core_->Audio().SetMicTestEnabled(false);
        if (camera_test_open_) {
            core_->StopCameraTest();
            camera_test_open_ = false;
        }
    }
    nv12_renderer_.Clear();
    last_rendered_stream_key_ = 0;
    ReleaseCameraTextures();
    media_cache_.TrimChatPreviews();
}

ID3D11ShaderResourceView* AppUI::ResolveMediaSrv(const std::string& hash, bool is_banner, uint32_t now_ms) {
    if (!core_ || hash.empty()) return nullptr;
    if (!media_cache_.HasEntry(hash, is_banner) && core_->CanLoadMedia(hash)) {
        media_cache_.Request(is_banner ? MediaKind::Banner : MediaKind::Avatar, hash);
    }
    return media_cache_.GetSrv(hash, is_banner, now_ms);
}

ID3D11ShaderResourceView* AppUI::ResolveChatPreviewSrv(const std::string& hash, uint32_t now_ms,
                                                       uint32_t* out_w, uint32_t* out_h, bool large) {
    if (out_w) *out_w = 0;
    if (out_h) *out_h = 0;
    if (!core_ || hash.empty()) return nullptr;
    // Na conversa a foto ocupa no máximo 360x260; a versão grande só é aberta para a tela inteira
    if (ID3D11ShaderResourceView* srv = media_cache_.GetChatPreviewSrv(hash, now_ms, out_w, out_h, large)) return srv;
    if (core_->CanLoadMedia(hash)) {
        if (large) media_cache_.Request(MediaKind::PreviewLarge, hash);
        else media_cache_.Request(MediaKind::Preview, hash, static_cast<uint32_t>(S(360.0f)), static_cast<uint32_t>(S(260.0f)));
    }
    return large ? media_cache_.GetChatPreviewSrv(hash, now_ms, out_w, out_h) : nullptr; // a pequena enquanto a grande abre
}

void AppUI::DrawUserAvatar(ImDrawList* dl, ImVec2 center, float radius, uint32_t accent_rgb,
                           const std::string& username, const std::string& avatar_hash,
                           ImFont* initials_font, uint32_t now_ms) {
    // Rolou para fora da área visível: nem vértices nem GIF tocando escondido
    const ImVec2 clip0 = dl->GetClipRectMin(), clip1 = dl->GetClipRectMax();
    if (center.x + radius < clip0.x || center.x - radius > clip1.x ||
        center.y + radius < clip0.y || center.y - radius > clip1.y) return;
    ID3D11ShaderResourceView* srv = ResolveMediaSrv(avatar_hash, false, now_ms);
    if (srv) {
        dl->AddImage(reinterpret_cast<ImTextureID>(srv),
                     ImVec2(center.x - radius, center.y - radius),
                     ImVec2(center.x + radius, center.y + radius));
        // Um brilho interno translúcido sutil de 1px separa avatares escuros de painéis escuros
        dl->AddCircle(center, radius - 0.5f, IM_COL32(255, 255, 255, 26), 32, 1.0f);
        return;
    }

    dl->AddCircleFilled(center, radius, RgbToImU32(accent_rgb), 32);
    dl->AddCircle(center, radius - 0.5f, IM_COL32(255, 255, 255, 32), 32, 1.0f);
    std::string ini = InitialsOf(username);
    if (initials_font) ImGui::PushFont(initials_font);
    ImVec2 isz = ImGui::CalcTextSize(ini.c_str());
    dl->AddText(ImVec2(std::round(center.x - isz.x * 0.5f), std::round(center.y - isz.y * 0.5f)),
                IM_COL32(255, 255, 255, 255), ini.c_str());
    if (initials_font) ImGui::PopFont();
}

void AppUI::DrawProfileBanner(ImDrawList* dl, ImVec2 p0, ImVec2 p1, float top_rounding,
                              uint32_t banner_rgb, const std::string& banner_hash, uint32_t now_ms) {
    ID3D11ShaderResourceView* srv = ResolveMediaSrv(banner_hash, true, now_ms);
    if (srv) {
        dl->AddImageRounded(reinterpret_cast<ImTextureID>(srv), p0, p1,
                            ImVec2(0.0f, 0.0f), ImVec2(1.0f, 1.0f),
                            IM_COL32(255, 255, 255, 255), top_rounding, ImDrawFlags_RoundCornersTop);
        return;
    }

    dl->AddRectFilled(p0, p1, RgbToImU32(banner_rgb), top_rounding, ImDrawFlags_RoundCornersTop);
    // Gradiente escuro sutil embaixo, para a profundidade rica estilo Discord
    float mid_y = p0.y + (p1.y - p0.y) * 0.45f;
    dl->AddRectFilledMultiColor(ImVec2(p0.x, mid_y), p1,
                                IM_COL32(0, 0, 0, 0), IM_COL32(0, 0, 0, 0),
                                IM_COL32(0, 0, 0, 72), IM_COL32(0, 0, 0, 72));
}

PeerInfo AppUI::BuildSelfPeerInfo(const ClientSnapshot& snap) const {
    PeerInfo p{};
    for (const auto& existing : snap.peers) {
        if (existing.id == snap.self_peer_id && snap.self_peer_id != 0) {
            p = existing;
            break;
        }
    }
    const auto& cfg = core_->Config();
    p.id = snap.self_peer_id;
    p.account_id = snap.self_account.account_id;
    p.handle = snap.self_account.handle;
    p.is_app_owner = snap.self_account.is_app_owner;
    p.username = cfg.username;
    p.accent_color = cfg.accent_color;
    p.banner_color = cfg.banner_color;
    p.custom_status = cfg.custom_status;
    p.bio = cfg.bio;
    p.avatar_hash = core_->GetSelfAvatarHash();
    p.banner_hash = core_->GetSelfBannerHash();
    p.online = true;
    p.muted = core_->IsMuted();
    p.deafened = core_->IsDeafened();
    p.voice_guild_id = snap.active_voice_guild_id;
    p.voice_channel_id = snap.active_voice_channel_id;
    p.streaming = snap.local_streaming;
    p.camera_on = snap.local_camera_on;
    return p;
}

void AppUI::OpenProfilePopout(const PeerInfo& peer, bool is_self, ImVec2 anchor, bool prefer_left) {
    profile_popout_is_self_ = is_self;
    profile_popout_peer_id_ = peer.id;
    profile_popout_fallback_ = peer;
    profile_popout_anchor_ = anchor;
    profile_popout_prefer_left_ = prefer_left;
    profile_popout_just_opened_ = true;
}

void AppUI::DrawProfileCardContent(const PeerInfo& peer, const GuildInfo* active_guild,
                                   const ClientSnapshot& snap, bool is_self, bool is_preview,
                                   float card_w, uint32_t now_ms, bool& out_close_popout) {
    out_close_popout = false;
    ImDrawList* dl = ImGui::GetWindowDrawList();
    ImVec2 p0 = ImGui::GetCursorScreenPos();

    const float pad_x = S(14.0f);
    const float banner_h = is_preview ? S(86.0f) : S(110.0f);
    const float av_r = is_preview ? S(33.0f) : S(40.0f);
    const float ring_w = S(5.5f);
    const float card_r = S(12.0f);
    const ImU32 card_bg = kColCardBg; // Card Obsidian L3 elevado (#232836)

    // 1. Banner do topo (GIF estático/animado ou banner_color sólido)
    DrawProfileBanner(dl, p0, ImVec2(p0.x + card_w, p0.y + banner_h), card_r,
                      peer.banner_color, peer.banner_hash, now_ms);

    // 2. Avatar circular sobreposto com o anel recortado estilo Discord + bolinha de online
    ImVec2 av_c(p0.x + pad_x + av_r + S(2.0f), p0.y + banner_h);
    dl->AddCircleFilled(av_c, av_r + ring_w, card_bg, 40);
    DrawUserAvatar(dl, av_c, av_r, peer.accent_color, peer.username, peer.avatar_hash, font_title_, now_ms);

    ImVec2 dot_c(av_c.x + av_r * 0.72f, av_c.y + av_r * 0.72f);
    dl->AddCircleFilled(dot_c, S(8.5f), card_bg, 24);
    if (peer.online && PeerOnMobile(peer) && peer.presence != PresenceStatus::Invisible) {
        // No celular: o status aparece como um celular (como no Discord)
        ImU32 pcol = kColGreen;
        if (peer.presence == PresenceStatus::Idle) pcol = kColAmber;
        else if (peer.presence == PresenceStatus::Dnd) pcol = kColRed;
        DrawPhoneGlyph(dl, dot_c, S(12.0f), pcol, card_bg);
    } else if (!peer.online || peer.presence == PresenceStatus::Invisible) {
        dl->AddCircleFilled(dot_c, S(5.6f), kColTextSubtle, 24);
        dl->AddCircleFilled(dot_c, S(2.8f), card_bg, 16);
    } else {
        ImU32 pcol = kColGreen;
        if (peer.streaming) pcol = kColLiveRed;
        else if (peer.presence == PresenceStatus::Idle) pcol = kColAmber;
        else if (peer.presence == PresenceStatus::Dnd) pcol = kColRed;
        dl->AddCircleFilled(dot_c, S(5.6f), pcol, 24);
    }

    // 3. Botão Editar opcional e discreto no canto superior direito do banner, para o próprio usuário
    if (!is_preview && is_self) {
        const float edit_w = S(64.0f);
        const float edit_h = S(26.0f);
        ImGui::SetCursorScreenPos(ImVec2(p0.x + card_w - edit_w - S(10.0f), p0.y + S(10.0f)));
        ImGui::PushStyleColor(ImGuiCol_Button, ImVec4(0.06f, 0.065f, 0.08f, 0.78f));
        ImGui::PushStyleColor(ImGuiCol_ButtonHovered, ImVec4(0.11f, 0.12f, 0.15f, 0.92f));
        ImGui::PushStyleVar(ImGuiStyleVar_FrameRounding, S(13.0f));
        ImGui::PushStyleVar(ImGuiStyleVar_FramePadding, ImVec2(S(8.0f), S(4.0f)));
        if (font_small_) ImGui::PushFont(font_small_);
        if (ImGui::Button("Editar##bn_ed", ImVec2(edit_w, edit_h))) {
            settings_section_ = 1;
            OpenSettings();
            out_close_popout = true;
        }
        if (ImGui::IsItemHovered()) ImGui::SetMouseCursor(ImGuiMouseCursor_Hand);
        if (font_small_) ImGui::PopFont();
        ImGui::PopStyleVar(2);
        ImGui::PopStyleColor(2);
    }

    // 4. Nome de exibição + @handle + selo dourado do dono do app + selo AO VIVO
    ImGui::SetCursorScreenPos(ImVec2(p0.x + pad_x, p0.y + banner_h + av_r + S(10.0f)));
    std::string disp_name = peer.username.empty() ? "Jogador" : peer.username;
    if (font_title_) ImGui::PushFont(font_title_);
    float max_nw = card_w - pad_x * 2.0f - (peer.streaming ? S(68.0f) : 0.0f);
    std::string trunc_name = TruncateToWidth(disp_name, max_nw);
    ImGui::TextColored(peer.is_app_owner ? ImVec4(0.96f, 0.72f, 0.23f, 1.0f)
                                         : ImGui::ColorConvertU32ToFloat4(kColTextPrimary),
                       "%s", trunc_name.c_str());
    if (font_title_) ImGui::PopFont();

    if (peer.streaming) {
        ImGui::SameLine(0, S(8.0f));
        ImVec2 bp = ImGui::GetCursorScreenPos();
        if (font_small_) ImGui::PushFont(font_small_);
        const char* live_lbl = "AO VIVO";
        ImVec2 ls = ImGui::CalcTextSize(live_lbl);
        float bh = ls.y + S(4.0f);
        float bw = ls.x + S(10.0f);
        dl->AddRectFilled(ImVec2(bp.x, bp.y + S(3.0f)), ImVec2(bp.x + bw, bp.y + S(3.0f) + bh),
                          kColLiveRed, bh * 0.5f);
        dl->AddText(ImVec2(bp.x + S(5.0f), bp.y + S(5.0f)), IM_COL32(255, 255, 255, 255), live_lbl);
        if (font_small_) ImGui::PopFont();
        ImGui::Dummy(ImVec2(bw, bh));
    }

    if (!peer.handle.empty() || peer.is_app_owner) {
        ImGui::SetCursorScreenPos(ImVec2(p0.x + pad_x, ImGui::GetCursorScreenPos().y - S(3.0f)));
        if (font_small_) ImGui::PushFont(font_small_);
        const float inner_max_w = std::max(S(80.0f), card_w - pad_x * 2.0f);
        float h_used_w = 0.0f;
        if (!peer.handle.empty()) {
            std::string htxt = TruncateToWidth("@" + peer.handle, inner_max_w);
            h_used_w = ImGui::CalcTextSize(htxt.c_str()).x;
            ImGui::TextColored(ImGui::ColorConvertU32ToFloat4(kColTextSubtle), "%s", htxt.c_str());
        }
        if (peer.is_app_owner) {
            const char* olbl = "DONO DO GABCORD";
            ImVec2 os = ImGui::CalcTextSize(olbl);
            float icon_sp = S(15.0f);
            float obw = os.x + icon_sp + S(12.0f);
            float obh = os.y + S(4.0f);
            if (!peer.handle.empty() && h_used_w + S(8.0f) + obw <= inner_max_w) {
                ImGui::SameLine(0, S(8.0f));
            } else if (!peer.handle.empty()) {
                ImGui::SetCursorScreenPos(ImVec2(p0.x + pad_x, ImGui::GetCursorScreenPos().y + S(2.0f)));
            }
            ImVec2 bp = ImGui::GetCursorScreenPos();
            dl->AddRectFilled(ImVec2(bp.x, bp.y - S(1.0f)), ImVec2(bp.x + obw, bp.y - S(1.0f) + obh),
                              IM_COL32(246, 196, 78, 38), S(5.0f));
            dl->AddRect(ImVec2(bp.x, bp.y - S(1.0f)), ImVec2(bp.x + obw, bp.y - S(1.0f) + obh),
                        IM_COL32(246, 196, 78, 185), S(5.0f), 0, 1.0f);
            icons::DrawCrown(dl, ImVec2(bp.x + S(9.0f), bp.y - S(1.0f) + obh * 0.5f), S(10.0f), kColGold);
            dl->AddText(ImVec2(bp.x + icon_sp + S(5.0f), bp.y + S(1.0f)), kColGold, olbl);
            ImGui::Dummy(ImVec2(obw, obh));
        }
        if (font_small_) ImGui::PopFont();
    }

    std::string sub_line = peer.custom_status;
    if (!peer.activity.empty()) sub_line = sub_line.empty() ? peer.activity : (peer.activity + "\n" + sub_line);
    if (sub_line.empty()) {
        if (peer.streaming) sub_line = "Transmitindo a tela";
        else if (peer.voice_channel_id != 0) sub_line = "Em canal de voz";
        else if (!peer.online) sub_line = "Offline";
        else if (peer.presence == PresenceStatus::Idle) sub_line = "Ausente";
        else if (peer.presence == PresenceStatus::Dnd) sub_line = "Não Perturbe";
        else if (peer.presence == PresenceStatus::Invisible) sub_line = "Invisível";
        else sub_line = "Online";
    }
    ImGui::SetCursorScreenPos(ImVec2(p0.x + pad_x, ImGui::GetCursorScreenPos().y));
    if (font_small_) ImGui::PushFont(font_small_);
    // A quebra de linha é contada dentro da janela, não na tela: com a posição da tela o texto seguia reto e era cortado
    const float win_x = ImGui::GetWindowPos().x;
    ImGui::PushTextWrapPos(p0.x - win_x + card_w - pad_x);
    ImGui::TextColored(ImGui::ColorConvertU32ToFloat4(kColTextMuted), "%s", sub_line.c_str());
    ImGui::PopTextWrapPos();
    if (font_small_) ImGui::PopFont();

    // Aparelho: a mesma conta pode estar no PC e no celular ao mesmo tempo
    if (!is_preview && peer.online) {
        const bool on_mobile = PeerOnMobile(peer);
        const bool also_mobile = !on_mobile && AccountHasMobileSession(snap.peers, peer.account_id, peer.id);
        if (on_mobile || also_mobile) {
            const char* dev_lbl = on_mobile ? "No celular" : "Também conectado no celular";
            if (font_small_) ImGui::PushFont(font_small_);
            const float lh = ImGui::GetTextLineHeight();
            ImVec2 dp(p0.x + pad_x, ImGui::GetCursorScreenPos().y + S(2.0f));
            DrawPhoneGlyph(dl, ImVec2(dp.x + S(5.0f), dp.y + lh * 0.5f), S(11.0f), kColTextMuted, card_bg);
            dl->AddText(ImVec2(dp.x + S(15.0f), dp.y), kColTextMuted, dev_lbl);
            ImGui::SetCursorScreenPos(dp);
            ImGui::Dummy(ImVec2(S(15.0f) + ImGui::CalcTextSize(dev_lbl).x, lh));
            if (font_small_) ImGui::PopFont();
        }
    }

    ImGui::Dummy(ImVec2(0, S(8.0f)));

    // 5. Painel escuro interno (#1A1B20) — Sobre mim, Cargos, Amigos e Moderação
    const bool has_bio = !peer.bio.empty();
    const bool show_bio_section = has_bio || is_preview;
    const bool show_actions = !is_preview;

    if (show_bio_section || show_actions) {
        ImVec2 box_min(p0.x + pad_x, ImGui::GetCursorScreenPos().y);
        const float box_w = card_w - pad_x * 2.0f;
        const float inner_pad = S(11.0f);
        const float inner_w = box_w - inner_pad * 2.0f;

        dl->ChannelsSplit(2);
        dl->ChannelsSetCurrent(1);

        ImGui::SetCursorScreenPos(ImVec2(box_min.x + inner_pad, box_min.y + inner_pad));
        ImGui::BeginGroup();
        bool need_sep = false;

        if (show_bio_section) {
            if (font_small_) ImGui::PushFont(font_small_);
            ImGui::TextColored(ImGui::ColorConvertU32ToFloat4(kColTextMuted), "SOBRE MIM");
            if (font_small_) ImGui::PopFont();

            ImGui::PushTextWrapPos(box_min.x - win_x + box_w - inner_pad);
            if (has_bio) {
                ImGui::TextColored(ImVec4(0.88f, 0.89f, 0.92f, 1.0f), "%s", peer.bio.c_str());
            } else {
                ImGui::TextColored(ImGui::ColorConvertU32ToFloat4(kColTextSubtle), "Sem descrição ainda.");
            }
            ImGui::PopTextWrapPos();
            need_sep = true;
        }

        // Seção de cargos do servidor (pílulas + botão rápido '+' de atribuir para gestores/dono do app)
        if (!is_preview && active_guild && peer.account_id != 0) {
            auto roles = GetMemberRolesSorted(*active_guild, peer.account_id);
            const bool can_assign_roles =
                GuildMemberHasPermission(*active_guild, snap.self_account.account_id, snap.self_account.is_app_owner, Perm_ManageRoles) &&
                (!peer.is_app_owner || snap.self_account.is_app_owner);

            if (!roles.empty() || can_assign_roles) {
                if (need_sep) {
                    ImGui::Dummy(ImVec2(0, S(5.0f)));
                    ImVec2 sp = ImGui::GetCursorScreenPos();
                    dl->AddLine(ImVec2(box_min.x + inner_pad, sp.y), ImVec2(box_min.x + box_w - inner_pad, sp.y), kColHairline, 1.0f);
                    ImGui::Dummy(ImVec2(0, S(5.0f)));
                }
                if (font_small_) ImGui::PushFont(font_small_);
                ImGui::TextColored(ImGui::ColorConvertU32ToFloat4(kColTextMuted), "CARGOS");

                float line_x = 0.0f;
                for (const RoleInfo* r : roles) {
                    const std::string rname = TruncateToWidth(r->name, inner_w - S(22.0f)); // cargo comprido não sai do cartão
                    ImVec2 ts = ImGui::CalcTextSize(rname.c_str());
                    float pw = ts.x + S(22.0f);
                    float ph = ts.y + S(6.0f);
                    if (line_x > 0.0f && line_x + pw > inner_w) {
                        line_x = 0.0f;
                    } else if (line_x > 0.0f) {
                        ImGui::SameLine(0, S(5.0f));
                    }
                    ImVec2 rp = ImGui::GetCursorScreenPos();
                    dl->AddRectFilled(rp, ImVec2(rp.x + pw, rp.y + ph), kColCardBg, S(5.0f));
                    dl->AddRect(rp, ImVec2(rp.x + pw, rp.y + ph), kColDockBorder, S(5.0f), 0, 1.0f);
                    dl->AddCircleFilled(ImVec2(rp.x + S(9.0f), rp.y + ph * 0.5f), S(4.2f), RgbToImU32(r->color));
                    dl->AddText(ImVec2(rp.x + S(17.0f), rp.y + S(3.0f)), kColTextPrimary, rname.c_str());
                    ImGui::Dummy(ImVec2(pw, ph));
                    if (rname.size() != r->name.size() && ImGui::IsItemHovered()) icons::ShowItemTooltip(r->name.c_str());
                    line_x += pw + S(5.0f);
                }

                if (can_assign_roles) {
                    if (line_x > 0.0f && line_x + S(26.0f) <= inner_w) ImGui::SameLine(0, S(5.0f));
                    if (icons::IconButton("##add_role_pop", ImVec2(S(24.0f), S(22.0f)),
                                          kColCardBg, kColHoverRow,
                                          [this](ImDrawList* d, ImVec2 c, bool h) {
                                              icons::DrawPlus(d, c, S(11.0f), h ? kColTextPrimary : kColTextSecondary);
                                          }, "Atribuir cargo", S(5.0f), kColDockBorder)) {
                        ImGui::OpenPopup("##assign_role_popup");
                    }
                }
                if (font_small_) ImGui::PopFont();
                if (can_assign_roles && BeginMenuPopup("##assign_role_popup", 2, 260.0f)) {
                    RenderAssignRoleMenu(*active_guild, snap, peer);
                    ImGui::EndPopup();
                }
                need_sep = true;
            }
        }

        if (show_actions) {
            if (need_sep) {
                ImGui::Dummy(ImVec2(0, S(6.0f)));
                ImVec2 sp = ImGui::GetCursorScreenPos();
                dl->AddLine(ImVec2(box_min.x + inner_pad, sp.y),
                            ImVec2(box_min.x + box_w - inner_pad, sp.y), kColHairline, 1.0f);
                ImGui::Dummy(ImVec2(0, S(6.0f)));
            }

            if (is_self) {
                PushPrimaryBtnStyle();
                if (ImGui::Button("Editar perfil", ImVec2(inner_w, S(34.0f)))) {
                    settings_section_ = 1;
                    OpenSettings();
                    out_close_popout = true;
                }
                if (ImGui::IsItemHovered()) ImGui::SetMouseCursor(ImGuiMouseCursor_Hand);
                PopPrimaryBtnStyle();
            } else {
                // Botão de adicionar amigo / status da amizade
                if (peer.account_id != 0 && snap.authenticated) {
                    bool is_friend = false;
                    const FriendRequestEntry* pending = nullptr;
                    for (const auto& f : snap.friends) if (f.account_id == peer.account_id) { is_friend = true; break; }
                    for (const auto& r : snap.friend_requests) if (r.account_id == peer.account_id) { pending = &r; break; }

                    if (!is_friend && !pending && !peer.handle.empty()) {
                        PushSuccessBtnStyle();
                        if (ImGui::Button("Adicionar amigo", ImVec2(inner_w, S(32.0f)))) {
                            core_->SendFriendRequest(peer.handle);
                            ShowToast("Enviando pedido de amizade...", ToastKind::Info, 1600); // o resultado chega depois
                        }
                        if (ImGui::IsItemHovered()) ImGui::SetMouseCursor(ImGuiMouseCursor_Hand);
                        PopSuccessBtnStyle();
                        ImGui::Dummy(ImVec2(0, S(4.0f)));
                    } else if (!is_friend && pending && pending->incoming) {
                        if (font_small_) ImGui::PushFont(font_small_);
                        ImGui::TextColored(ImGui::ColorConvertU32ToFloat4(kColTextMuted), "QUER SER SEU AMIGO");
                        if (font_small_) ImGui::PopFont();
                        const float half = (inner_w - S(6.0f)) * 0.5f;
                        PushSuccessBtnStyle();
                        if (ImGui::Button("Aceitar", ImVec2(half, S(32.0f)))) core_->RespondFriendRequest(peer.account_id, true);
                        if (ImGui::IsItemHovered()) ImGui::SetMouseCursor(ImGuiMouseCursor_Hand);
                        PopSuccessBtnStyle();
                        ImGui::SameLine(0, S(6.0f));
                        if (ImGui::Button("Recusar", ImVec2(half, S(32.0f)))) core_->RespondFriendRequest(peer.account_id, false);
                        if (ImGui::IsItemHovered()) ImGui::SetMouseCursor(ImGuiMouseCursor_Hand);
                        ImGui::Dummy(ImVec2(0, S(4.0f)));
                    } else if (!is_friend && pending) {
                        if (ImGui::Button("Cancelar pedido de amizade", ImVec2(inner_w, S(32.0f)))) core_->RespondFriendRequest(peer.account_id, false);
                        if (ImGui::IsItemHovered()) ImGui::SetMouseCursor(ImGuiMouseCursor_Hand);
                        ImGui::Dummy(ImVec2(0, S(4.0f)));
                    }
                }

                // Volume de voz / mute local (o dono do app não pode ser mutado!)
                if (peer.id != 0) {
                    float vol = core_->Audio().GetPeerVolume(peer.id) * 100.0f;
                    char vol_txt[16];
                    std::snprintf(vol_txt, sizeof(vol_txt), "%.0f%%", vol);
                    ui::SliderHeader("VOLUME DO USUÁRIO", vol_txt, inner_w, font_small_);
                    ImGui::SetNextItemWidth(inner_w);
                    float min_vol = peer.is_app_owner ? 25.0f : 0.0f;
                    // Mesmo caminho do clique direito: guarda por conta, então vale depois de reconectar ou reabrir o app
                    if (ImGui::SliderFloat("##pop_vol", &vol, min_vol, 200.0f, "")) {
                        core_->SetPeerVolumePersistent(peer.id, peer.account_id, vol / 100.0f);
                    }

                    if (!peer.is_app_owner) {
                        bool lmuted = core_->Audio().GetPeerLocalMute(peer.id);
                        if (ImGui::Checkbox("Silenciar para mim", &lmuted)) {
                            core_->SetPeerMutePersistent(peer.id, peer.account_id, lmuted);
                        }
                    }
                }

                if (peer.streaming) {
                    ImGui::Dummy(ImVec2(0, S(4.0f)));
                    PushPrimaryBtnStyle();
                    if (ImGui::Button("Assistir transmissão", ImVec2(inner_w, S(34.0f)))) {
                        core_->WatchStream(peer.id);
                        viewing_voice_stage_ = true;
                        out_close_popout = true;
                    }
                    if (ImGui::IsItemHovered()) ImGui::SetMouseCursor(ImGuiMouseCursor_Hand);
                    PopPrimaryBtnStyle();
                }

                // Controles de moderação do servidor (aplicados no servidor; escondidos/bloqueados para o dono do app!)
                if (active_guild) {
                    const uint64_t my_aid = snap.self_account.account_id;
                    const bool my_owner = snap.self_account.is_app_owner;
                    bool can_mute = CanModerateTarget(*active_guild, my_aid, my_owner, peer.account_id, peer.is_app_owner, Perm_MuteMembers);
                    bool can_deaf = CanModerateTarget(*active_guild, my_aid, my_owner, peer.account_id, peer.is_app_owner, Perm_DeafenMembers);
                    bool can_move = CanModerateTarget(*active_guild, my_aid, my_owner, peer.account_id, peer.is_app_owner, Perm_MoveMembers);
                    bool can_kick = CanModerateTarget(*active_guild, my_aid, my_owner, peer.account_id, peer.is_app_owner, Perm_KickMembers);
                    bool can_ban  = CanModerateTarget(*active_guild, my_aid, my_owner, peer.account_id, peer.is_app_owner, Perm_BanMembers);

                    if (can_mute || can_deaf || can_move || can_kick || can_ban) {
                        ImGui::Dummy(ImVec2(0, S(5.0f)));
                        ImVec2 sp = ImGui::GetCursorScreenPos();
                        dl->AddLine(ImVec2(box_min.x + inner_pad, sp.y), ImVec2(box_min.x + box_w - inner_pad, sp.y), kColHairline, 1.0f);
                        ImGui::Dummy(ImVec2(0, S(5.0f)));

                        if (font_small_) ImGui::PushFont(font_small_);
                        ImGui::TextColored(ImGui::ColorConvertU32ToFloat4(kColTextMuted), "MODERAÇÃO");
                        if (font_small_) ImGui::PopFont();

                        const float half_w = (inner_w - S(6.0f)) * 0.5f;
                        if (can_mute && peer.id != 0) {
                            if (ImGui::Button(peer.server_muted ? "Dessilenciar" : "Mutar call", ImVec2(half_w, S(30.0f)))) {
                                core_->ModerateMember(active_guild->id, peer.id, peer.account_id,
                                                      peer.server_muted ? "server_unmute" : "server_mute");
                            }
                            if (ImGui::IsItemHovered()) ImGui::SetMouseCursor(ImGuiMouseCursor_Hand);
                            if (can_deaf) ImGui::SameLine(0, S(6.0f));
                        }
                        if (can_deaf && peer.id != 0) {
                            if (ImGui::Button(peer.server_deafened ? "Liberar som" : "Ensurdecer", ImVec2(half_w, S(30.0f)))) {
                                core_->ModerateMember(active_guild->id, peer.id, peer.account_id,
                                                      peer.server_deafened ? "server_undeafen" : "server_deafen");
                            }
                            if (ImGui::IsItemHovered()) ImGui::SetMouseCursor(ImGuiMouseCursor_Hand);
                        }
                        if (can_move && peer.voice_channel_id != 0 && peer.id != 0) {
                            if (ImGui::Button("Desconectar da call", ImVec2(inner_w, S(30.0f)))) {
                                core_->ModerateMember(active_guild->id, peer.id, peer.account_id, "kick_voice");
                            }
                            if (ImGui::IsItemHovered()) ImGui::SetMouseCursor(ImGuiMouseCursor_Hand);
                        }
                        if (can_kick || can_ban) {
                            PushDangerBtnStyle();
                            if (can_kick) {
                                if (ImGui::Button("Expulsar", ImVec2(can_ban ? half_w : inner_w, S(30.0f)))) {
                                    const uint64_t gid = active_guild->id;
                                    const uint32_t pid = peer.id;
                                    const uint64_t aid = peer.account_id;
                                    RequestConfirm("Expulsar do servidor", "Expulsar " + peer.username + " do servidor? A pessoa pode voltar com um convite.",
                                                   "Expulsar", [this, gid, pid, aid]() { core_->ModerateMember(gid, pid, aid, "kick_guild"); });
                                    out_close_popout = true;
                                }
                                if (ImGui::IsItemHovered()) ImGui::SetMouseCursor(ImGuiMouseCursor_Hand);
                                if (can_ban) ImGui::SameLine(0, S(6.0f));
                            }
                            if (can_ban) {
                                if (ImGui::Button("Banir", ImVec2(can_kick ? half_w : inner_w, S(30.0f)))) {
                                    const uint64_t gid = active_guild->id;
                                    const uint32_t pid = peer.id;
                                    const uint64_t aid = peer.account_id;
                                    RequestConfirm("Banir do servidor", "Banir " + peer.username + "? A pessoa sai e não consegue voltar até alguém tirar o banimento.",
                                                   "Banir", [this, gid, pid, aid]() { core_->ModerateMember(gid, pid, aid, "ban_guild"); });
                                    out_close_popout = true;
                                }
                                if (ImGui::IsItemHovered()) ImGui::SetMouseCursor(ImGuiMouseCursor_Hand);
                            }
                            PopDangerBtnStyle();
                        }
                    }
                }
            }
        }

        ImGui::EndGroup();
        ImVec2 box_max(box_min.x + box_w, ImGui::GetItemRectMax().y + inner_pad);

        dl->ChannelsSetCurrent(0);
        dl->AddRectFilled(box_min, box_max, kColCardInnerBg, S(9.0f));
        dl->AddRect(box_min, box_max, kColBorderPane, S(9.0f), 0, 1.0f);
        dl->ChannelsMerge();

        ImGui::SetCursorScreenPos(ImVec2(p0.x, box_max.y));
    }

    ImGui::Dummy(ImVec2(card_w, S(14.0f)));
}

void AppUI::RenderUserProfilePopout(const ClientSnapshot& snap, const GuildInfo* active_guild) {
    if (profile_popout_just_opened_) {
        ImGui::OpenPopup("##UserProfilePopout");
        profile_popout_just_opened_ = false;
    }

    const ImGuiViewport* vp = ImGui::GetMainViewport();
    const float card_w = S(326.0f);
    const float margin = S(12.0f);

    ImVec2 pos = profile_popout_anchor_;
    if (profile_popout_prefer_left_) {
        pos.x -= card_w;
    }
    pos.x = std::clamp(pos.x, vp->WorkPos.x + margin, vp->WorkPos.x + vp->WorkSize.x - card_w - margin);
    pos.y = std::clamp(pos.y, vp->WorkPos.y + margin,
                       std::max(vp->WorkPos.y + margin, vp->WorkPos.y + vp->WorkSize.y - profile_popout_last_h_ - margin));

    ImGui::SetNextWindowPos(pos, ImGuiCond_Always);
    ImGui::SetNextWindowSize(ImVec2(card_w, 0.0f), ImGuiCond_Always);
    // Bio longa em janela baixa: o cartão para na borda de baixo e ganha barra de rolagem (volume e ações ficam no fim)
    ImGui::SetNextWindowSizeConstraints(ImVec2(card_w, 0.0f), ImVec2(card_w, std::max(S(200.0f), vp->WorkSize.y - margin * 2.0f)));

    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(0.0f, 0.0f));
    ImGui::PushStyleVar(ImGuiStyleVar_PopupRounding, S(12.0f));
    ImGui::PushStyleVar(ImGuiStyleVar_PopupBorderSize, 1.0f);
    ImGui::PushStyleColor(ImGuiCol_PopupBg, ImGui::ColorConvertU32ToFloat4(kColCardBg));
    ImGui::PushStyleColor(ImGuiCol_Border, ImGui::ColorConvertU32ToFloat4(kColBorderElev));

    ImGuiWindowFlags flags = ImGuiWindowFlags_NoMove | ImGuiWindowFlags_NoResize | ImGuiWindowFlags_NoSavedSettings;
    if (ImGui::BeginPopup("##UserProfilePopout", flags)) {
        ImVec2 pwp = ImGui::GetWindowPos();
        ImVec2 pws = ImGui::GetWindowSize();
        DrawSoftShadow(ImGui::GetBackgroundDrawList(), pwp, ImVec2(pwp.x + pws.x, pwp.y + pws.y), S(12.0f), dpi_scale_);

        PeerInfo live_peer = profile_popout_fallback_;
        bool is_self = profile_popout_is_self_;
        if (is_self) {
            live_peer = BuildSelfPeerInfo(snap);
        } else {
            const PeerInfo* now = nullptr;
            for (const auto& p : snap.peers) if (profile_popout_peer_id_ != 0 && p.id == profile_popout_peer_id_) now = &p;
            // Trocou de sessão (reconectou, saiu do PC para o celular) ou entrou com o cartão aberto
            if (!now) now = FindLivePeer(snap.peers, live_peer.account_id);
            if (now) {
                live_peer = *now;
                profile_popout_fallback_ = *now;
                profile_popout_peer_id_ = now->id;
            } else if (profile_popout_peer_id_ != 0) {
                // Saiu: o cartão continuava dizendo "Em canal de voz" e mexendo no volume de ninguém
                live_peer.online = live_peer.streaming = live_peer.camera_on = live_peer.speaking = false;
                live_peer.id = 0;
                live_peer.voice_channel_id = 0;
                live_peer.activity.clear();
                live_peer.custom_status.clear();
            }
        }

        bool close_now = false;
        DrawProfileCardContent(live_peer, active_guild, snap, is_self, false, card_w, NowSteadyMs(), close_now);
        float measured_h = ImGui::GetWindowHeight();
        if (measured_h > S(140.0f)) profile_popout_last_h_ = measured_h;

        if (close_now || ImGui::IsKeyPressed(ImGuiKey_Escape)) {
            ImGui::CloseCurrentPopup();
        }
        ImGui::EndPopup();
    }

    ImGui::PopStyleColor(2);
    ImGui::PopStyleVar(3);
}

void AppUI::RenderAuthScreen(const ClientSnapshot& snap) {
    const ImGuiViewport* vp = ImGui::GetMainViewport();
    const float card_w = std::min(S(432.0f), vp->WorkSize.x - S(32.0f));

    // Fundo L0 Deep Obsidian com uma atmosfera Blurple ambiente sutil no topo
    ImDrawList* bgdl = ImGui::GetWindowDrawList();
    ImVec2 vp0 = vp->WorkPos;
    ImVec2 vp1(vp0.x + vp->WorkSize.x, vp0.y + vp->WorkSize.y);
    bgdl->AddRectFilled(vp0, vp1, kColRailBg);
    bgdl->AddRectFilledMultiColor(vp0, ImVec2(vp1.x, vp0.y + vp->WorkSize.y * 0.48f),
                                  WithAlpha(kColBlurple, 32), WithAlpha(kColBlurpleHov, 18),
                                  WithAlpha(kColRailBg, 0), WithAlpha(kColRailBg, 0));

    // Altura medida no quadro anterior (a estimativa fixa errava com mensagem de erro, aviso de senha ou espera do Google:
    // o cartão saía do centro e a sombra sobrava ou faltava). Passando da janela, o cartão rola.
    const float est_h = auth_card_h_ > 0.0f ? auth_card_h_
                      : snap.auth_needs_verification ? S(430.0f) : (auth_mode_ == 1 ? S(590.0f) : S(495.0f));
    const float max_card_h = std::max(S(200.0f), vp->WorkSize.y - S(36.0f));
    ImVec2 card_pos(std::round(vp0.x + (vp->WorkSize.x - card_w) * 0.5f),
                    std::round(std::max(vp0.y + S(18.0f), vp0.y + (vp->WorkSize.y - est_h) * 0.5f)));
    DrawSoftShadow(bgdl, card_pos, ImVec2(card_pos.x + card_w, card_pos.y + std::min(est_h, max_card_h)),
                   S(14.0f), dpi_scale_);

    ImGui::SetCursorScreenPos(card_pos);
    ImGui::PushStyleColor(ImGuiCol_ChildBg, ImGui::ColorConvertU32ToFloat4(kColCardBg));
    ImGui::PushStyleColor(ImGuiCol_Border, ImGui::ColorConvertU32ToFloat4(kColBorderElev));
    ImGui::PushStyleVar(ImGuiStyleVar_ChildRounding, S(14.0f));
    ImGui::PushStyleVar(ImGuiStyleVar_ChildBorderSize, 1.0f);
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(S(28.0f), S(24.0f)));
    ImGui::SetNextWindowSizeConstraints(ImVec2(card_w, 0.0f), ImVec2(card_w, max_card_h));
    ImGui::BeginChild("##AuthCard", ImVec2(card_w, 0.0f), ImGuiChildFlags_Borders | ImGuiChildFlags_AutoResizeY);

    const float logo_sz = S(48.0f);
    const float inner_w = ImGui::GetContentRegionAvail().x;
    ImGui::SetCursorPosX(ImGui::GetCursorPosX() + (inner_w - logo_sz) * 0.5f);
    ImVec2 lp = ImGui::GetCursorScreenPos();
    ImGui::Dummy(ImVec2(logo_sz, logo_sz));
    if (logo_srv_) {
        ImGui::GetWindowDrawList()->AddImage(reinterpret_cast<ImTextureID>(logo_srv_), lp,
                                             ImVec2(lp.x + logo_sz, lp.y + logo_sz));
    }
    ImGui::Dummy(ImVec2(0, S(6.0f)));

    const char* title = snap.auth_needs_verification
                            ? "Verificar e-mail"
                            : (auth_mode_ == 1 ? "Criar conta no GABCORD" : "Entrar no GABCORD");
    if (font_title_) ImGui::PushFont(font_title_);
    ImVec2 ts = ImGui::CalcTextSize(title);
    ImGui::SetCursorPosX(ImGui::GetCursorPosX() + std::max(0.0f, (inner_w - ts.x) * 0.5f));
    ImGui::TextColored(ImGui::ColorConvertU32ToFloat4(kColTextPrimary), "%s", title);
    if (font_title_) ImGui::PopFont();
    ImGui::Dummy(ImVec2(0, S(8.0f)));

    // Seletor segmentado limpo (Entrar | Criar conta)
    if (!snap.auth_needs_verification && !snap.auth_google_waiting) {
        ImVec2 sp = ImGui::GetCursorScreenPos();
        float seg_h = S(36.0f);
        ImDrawList* cdl = ImGui::GetWindowDrawList();
        cdl->AddRectFilled(sp, ImVec2(sp.x + inner_w, sp.y + seg_h), kColInputBg, S(9.0f));
        cdl->AddRect(sp, ImVec2(sp.x + inner_w, sp.y + seg_h), kColInputBorder, S(9.0f), 0, 1.0f);

        const float pad = S(3.0f);
        const float half_w = (inner_w - pad * 2.0f) * 0.5f;
        const char* seg_lbls[2] = { "Entrar", "Criar conta" };
        for (int s = 0; s < 2; ++s) {
            ImVec2 bp(sp.x + pad + s * half_w, sp.y + pad);
            ImGui::SetCursorScreenPos(bp);
            ImGui::PushID(s + 910);
            if (ImGui::InvisibleButton("##auth_seg", ImVec2(half_w, seg_h - pad * 2.0f))) {
                auth_mode_ = s;
                core_->ClearAuthFeedback();
            }
            bool sel = (auth_mode_ == s);
            bool hov = ImGui::IsItemHovered();
            if (hov) ImGui::SetMouseCursor(ImGuiMouseCursor_Hand);
            if (sel) {
                cdl->AddRectFilled(bp, ImVec2(bp.x + half_w, bp.y + seg_h - pad * 2.0f), kColActiveRow, S(7.0f));
                cdl->AddRect(bp, ImVec2(bp.x + half_w, bp.y + seg_h - pad * 2.0f), kColBorderElev, S(7.0f), 0, 1.0f);
            } else if (hov) {
                cdl->AddRectFilled(bp, ImVec2(bp.x + half_w, bp.y + seg_h - pad * 2.0f), kColHoverRow, S(7.0f));
            }
            if (font_semibold_) ImGui::PushFont(font_semibold_);
            ImVec2 lsz = ImGui::CalcTextSize(seg_lbls[s]);
            cdl->AddText(ImVec2(std::round(bp.x + (half_w - lsz.x) * 0.5f),
                                std::round(bp.y + (seg_h - pad * 2.0f - lsz.y) * 0.5f)),
                         sel ? kColTextPrimary : kColTextMuted, seg_lbls[s]);
            if (font_semibold_) ImGui::PopFont();
            ImGui::PopID();
        }
        ImGui::SetCursorScreenPos(ImVec2(sp.x, sp.y + seg_h + S(10.0f)));
    }

    if (!snap.auth_feedback_msg.empty()) {
        ImVec2 fb_p = ImGui::GetCursorScreenPos();
        ImDrawList* cdl = ImGui::GetWindowDrawList();
        ImU32 bg = snap.auth_feedback_is_error ? IM_COL32(218, 55, 60, 32) : IM_COL32(35, 165, 90, 32);
        ImU32 br = snap.auth_feedback_is_error ? IM_COL32(239, 71, 76, 150) : IM_COL32(43, 190, 105, 150);
        ImVec4 tc = snap.auth_feedback_is_error ? ImVec4(1.0f, 0.55f, 0.57f, 1.0f) : ImVec4(0.45f, 0.90f, 0.62f, 1.0f);
        cdl->ChannelsSplit(2);
        cdl->ChannelsSetCurrent(1);
        ImGui::SetCursorScreenPos(ImVec2(fb_p.x + S(10.0f), fb_p.y + S(8.0f)));
        ImGui::PushTextWrapPos(ImGui::GetCursorPosX() + inner_w - S(20.0f)); // posição dentro do cartão, não na tela
        ImGui::TextColored(tc, "%s", snap.auth_feedback_msg.c_str());
        ImGui::PopTextWrapPos();
        float fb_end_y = ImGui::GetItemRectMax().y + S(8.0f);
        cdl->ChannelsSetCurrent(0);
        cdl->AddRectFilled(fb_p, ImVec2(fb_p.x + inner_w, fb_end_y), bg, S(8.0f));
        cdl->AddRect(fb_p, ImVec2(fb_p.x + inner_w, fb_end_y), br, S(8.0f), 0, 1.0f);
        cdl->ChannelsMerge();
        ImGui::SetCursorScreenPos(ImVec2(fb_p.x, fb_end_y + S(8.0f)));
    }

    auto draw_password_field = [&](const char* id, const char* hint, char* buf, size_t buf_sz,
                                   bool& show_pw, bool enter_returns) -> bool {
        const float eye_w = S(36.0f);
        ImGui::SetNextItemWidth(inner_w - eye_w - S(6.0f));
        ImGuiInputTextFlags fl = show_pw ? 0 : ImGuiInputTextFlags_Password;
        if (enter_returns) fl |= ImGuiInputTextFlags_EnterReturnsTrue;
        bool ret = ImGui::InputTextWithHint(id, hint, buf, buf_sz, fl);
        DrawItemFocusBorder(S(8.0f));
        float h = ImGui::GetItemRectSize().y;
        ImGui::SameLine(0, S(6.0f));
        std::string eid = std::string(id) + "_eye";
        if (icons::IconButton(eid.c_str(), ImVec2(eye_w, h), kColInputBg, kColHoverRow,
                              [this, show_pw](ImDrawList* d, ImVec2 c, bool hov) {
                                  icons::DrawEye(d, c, S(16.0f), hov ? kColTextPrimary : kColTextMuted, show_pw);
                              }, show_pw ? "Ocultar senha" : "Mostrar senha", S(8.0f), kColInputBorder, kColActiveRow)) {
            show_pw = !show_pw;
        }
        return ret;
    };

    if (snap.auth_google_waiting) {
        ImGui::PushTextWrapPos(ImGui::GetCursorPosX() + inner_w);
        ImGui::TextColored(ImGui::ColorConvertU32ToFloat4(kColTextSecondary),
                           "Conclua o login com Google na aba aberta no seu navegador padrão...");
        ImGui::PopTextWrapPos();
        ImGui::Dummy(ImVec2(0, S(12.0f)));
        if (ImGui::Button("Cancelar login Google", ImVec2(-1, S(36.0f)))) {
            core_->AuthCancelGoogleLogin();
        }
        if (ImGui::IsItemHovered()) ImGui::SetMouseCursor(ImGuiMouseCursor_Hand);
    } else if (snap.auth_needs_verification) {
        ImGui::PushTextWrapPos(ImGui::GetCursorPosX() + inner_w);
        ImGui::TextColored(ImGui::ColorConvertU32ToFloat4(kColTextSecondary),
                           "Digite o código de 6 dígitos enviado para %s ou clique no link no e-mail.",
                           snap.auth_pending_email.c_str());
        ImGui::PopTextWrapPos();
        ImGui::Dummy(ImVec2(0, S(10.0f)));

        if (font_small_) ImGui::PushFont(font_small_);
        ImGui::TextColored(ImGui::ColorConvertU32ToFloat4(kColTextMuted), "CÓDIGO DE VERIFICAÇÃO (6 DÍGITOS)");
        if (font_small_) ImGui::PopFont();
        if (font_title_) ImGui::PushFont(font_title_);
        ImGui::SetNextItemWidth(-1);
        const size_t code_len_before = std::strlen(buf_auth_code_);
        if (auth_focus_view_ != 2) {
            ImGui::SetKeyboardFocusHere();
            auth_focus_view_ = 2;
        }
        bool enter_code = ImGui::InputTextWithHint("##vcode", "000000", buf_auth_code_, 7,
                                                   ImGuiInputTextFlags_CharsDecimal | ImGuiInputTextFlags_CharsNoBlank |
                                                   ImGuiInputTextFlags_EnterReturnsTrue);
        // Sexto dígito (digitado ou colado): verifica sozinho
        if (code_len_before < 6 && std::strlen(buf_auth_code_) == 6) enter_code = true;
        DrawItemFocusBorder(S(8.0f));
        if (font_title_) ImGui::PopFont();

        ImGui::Dummy(ImVec2(0, S(10.0f)));
        ImGui::BeginDisabled(snap.auth_busy);
        PushPrimaryBtnStyle();
        if (ImGui::Button(snap.auth_busy ? "Verificando..." : "Verificar código", ImVec2(-1, S(40.0f))) ||
            (enter_code && !snap.auth_busy)) {
            core_->AuthVerifyCode(snap.auth_pending_email, buf_auth_code_);
        }
        if (ImGui::IsItemHovered()) ImGui::SetMouseCursor(ImGuiMouseCursor_Hand);
        PopPrimaryBtnStyle();

        ImGui::Dummy(ImVec2(0, S(4.0f)));
        if (ImGui::Button("Já confirmei pelo link do e-mail", ImVec2(-1, S(34.0f)))) {
            if (buf_auth_password_[0] != '\0') {
                core_->AuthLogin(snap.auth_pending_email, buf_auth_password_);
            } else {
                auth_mode_ = 0;
                std::snprintf(buf_auth_email_, sizeof(buf_auth_email_), "%s", snap.auth_pending_email.c_str());
                core_->ClearAuthFeedback();
            }
        }
        if (ImGui::IsItemHovered()) ImGui::SetMouseCursor(ImGuiMouseCursor_Hand);

        ImGui::Dummy(ImVec2(0, S(4.0f)));
        const float half = (inner_w - S(8.0f)) * 0.5f;
        if (ImGui::Button("Reenviar e-mail", ImVec2(half, S(32.0f)))) {
            core_->AuthResendCode(snap.auth_pending_email);
        }
        if (ImGui::IsItemHovered()) ImGui::SetMouseCursor(ImGuiMouseCursor_Hand);
        ImGui::SameLine(0, S(8.0f));
        if (ImGui::Button("Voltar", ImVec2(half, S(32.0f)))) {
            core_->ClearAuthFeedback();
        }
        if (ImGui::IsItemHovered()) ImGui::SetMouseCursor(ImGuiMouseCursor_Hand);
        ImGui::EndDisabled();
    } else if (auth_mode_ == 0) {
        // ABA DE LOGIN
        if (font_small_) ImGui::PushFont(font_small_);
        ImGui::TextColored(ImGui::ColorConvertU32ToFloat4(kColTextMuted),
                           snap.has_supabase ? "E-MAIL" : "E-MAIL OU @USUÁRIO");
        if (font_small_) ImGui::PopFont();
        ImGui::SetNextItemWidth(-1);
        if (auth_focus_view_ != 0) {
            ImGui::SetKeyboardFocusHere();
            auth_focus_view_ = 0;
        }
        // Enter no e-mail passa para a senha (antes não fazia nada)
        const bool enter_email = ImGui::InputTextWithHint("##login_email", "seu@email.com", buf_auth_email_, sizeof(buf_auth_email_),
                                                          ImGuiInputTextFlags_EnterReturnsTrue);
        DrawItemFocusBorder(S(8.0f));

        ImGui::Dummy(ImVec2(0, S(4.0f)));
        if (font_small_) ImGui::PushFont(font_small_);
        ImGui::TextColored(ImGui::ColorConvertU32ToFloat4(kColTextMuted), "SENHA");
        if (font_small_) ImGui::PopFont();
        if (enter_email) ImGui::SetKeyboardFocusHere();
        bool enter_pw = draw_password_field("##login_pw", "Digite sua senha", buf_auth_password_,
                                            sizeof(buf_auth_password_), auth_show_pw_, true);

        ImGui::Dummy(ImVec2(0, S(10.0f)));
        ImGui::BeginDisabled(snap.auth_busy);
        PushPrimaryBtnStyle();
        // Enter de novo com um pedido no ar congelava a janela até a resposta: o pedido novo espera o anterior terminar
        if (ImGui::Button(snap.auth_busy ? "Entrando..." : "Entrar", ImVec2(-1, S(40.0f))) || (enter_pw && !snap.auth_busy)) {
            core_->AuthLogin(buf_auth_email_, buf_auth_password_);
        }
        if (ImGui::IsItemHovered()) ImGui::SetMouseCursor(ImGuiMouseCursor_Hand);
        PopPrimaryBtnStyle();

        // Divisor nítido "ou"
        ImGui::Dummy(ImVec2(0, S(8.0f)));
        {
            ImVec2 dp = ImGui::GetCursorScreenPos();
            ImDrawList* cdl = ImGui::GetWindowDrawList();
            if (font_small_) ImGui::PushFont(font_small_);
            const char* ou = "ou continue com";
            ImVec2 osz = ImGui::CalcTextSize(ou);
            float mid_y = std::round(dp.y + osz.y * 0.5f);
            float tx = std::round(dp.x + (inner_w - osz.x) * 0.5f);
            cdl->AddLine(ImVec2(dp.x, mid_y), ImVec2(tx - S(10.0f), mid_y), kColHairline, 1.0f);
            cdl->AddLine(ImVec2(tx + osz.x + S(10.0f), mid_y), ImVec2(dp.x + inner_w, mid_y), kColHairline, 1.0f);
            cdl->AddText(ImVec2(tx, dp.y), kColTextMuted, ou);
            ImGui::Dummy(ImVec2(inner_w, osz.y + S(4.0f)));
            if (font_small_) ImGui::PopFont();
        }

        // Botão de login do Google no estilo oficial, com o emblema G vetorial multicolorido
        {
            ImVec2 gp = ImGui::GetCursorScreenPos();
            const float gh = S(40.0f);
            if (ImGui::InvisibleButton("##google_btn", ImVec2(inner_w, gh))) {
                core_->AuthStartGoogleLogin();
            }
            bool ghov = ImGui::IsItemHovered();
            bool gact = ImGui::IsItemActive();
            if (ghov) ImGui::SetMouseCursor(ImGuiMouseCursor_Hand);
            ImDrawList* cdl = ImGui::GetWindowDrawList();
            ImU32 gbg = gact ? IM_COL32(218, 222, 232, 255)
                      : (ghov ? IM_COL32(236, 240, 248, 255) : IM_COL32(248, 249, 252, 255));
            cdl->AddRectFilled(gp, ImVec2(gp.x + inner_w, gp.y + gh), gbg, S(8.0f));
            if (font_semibold_) ImGui::PushFont(font_semibold_);
            const char* glbl = "Continuar com Google";
            ImVec2 gsz = ImGui::CalcTextSize(glbl);
            float icon_sz = S(18.0f);
            float total_w = icon_sz + S(10.0f) + gsz.x;
            float sx = std::round(gp.x + (inner_w - total_w) * 0.5f);
            icons::DrawGoogleG(cdl, ImVec2(sx + icon_sz * 0.5f, gp.y + gh * 0.5f), icon_sz);
            cdl->AddText(ImVec2(sx + icon_sz + S(10.0f), std::round(gp.y + (gh - gsz.y) * 0.5f)),
                         IM_COL32(24, 27, 36, 255), glbl);
            if (font_semibold_) ImGui::PopFont();
        }
        ImGui::EndDisabled();
    } else {
        // ABA DE CADASTRO
        if (font_small_) ImGui::PushFont(font_small_);
        ImGui::TextColored(ImGui::ColorConvertU32ToFloat4(kColTextMuted), "NOME DA CONTA");
        if (font_small_) ImGui::PopFont();
        ImGui::SetNextItemWidth(-1);
        if (auth_focus_view_ != 1) {
            ImGui::SetKeyboardFocusHere();
            auth_focus_view_ = 1;
        }
        ImGui::InputTextWithHint("##reg_name", "Como seus amigos te veem", buf_auth_name_, sizeof(buf_auth_name_));
        DrawItemFocusBorder(S(8.0f));

        ImGui::Dummy(ImVec2(0, S(3.0f)));
        if (font_small_) ImGui::PushFont(font_small_);
        ImGui::TextColored(ImGui::ColorConvertU32ToFloat4(kColTextMuted), "NOME DE USUÁRIO (@)");
        if (font_small_) ImGui::PopFont();
        ImGui::SetNextItemWidth(-1);
        ImGui::InputTextWithHint("##reg_handle", "ex: gabriel_fps", buf_auth_handle_, sizeof(buf_auth_handle_));
        DrawItemFocusBorder(S(8.0f));

        ImGui::Dummy(ImVec2(0, S(3.0f)));
        if (font_small_) ImGui::PushFont(font_small_);
        ImGui::TextColored(ImGui::ColorConvertU32ToFloat4(kColTextMuted), "E-MAIL");
        if (font_small_) ImGui::PopFont();
        ImGui::SetNextItemWidth(-1);
        ImGui::InputTextWithHint("##reg_email", "seu@email.com", buf_auth_email_, sizeof(buf_auth_email_));
        DrawItemFocusBorder(S(8.0f));

        ImGui::Dummy(ImVec2(0, S(3.0f)));
        if (font_small_) ImGui::PushFont(font_small_);
        ImGui::TextColored(ImGui::ColorConvertU32ToFloat4(kColTextMuted), "SENHA (MÍN. 6 CARACTERES)");
        if (font_small_) ImGui::PopFont();
        draw_password_field("##reg_pw", "Crie uma senha segura", buf_auth_password_,
                            sizeof(buf_auth_password_), auth_show_pw_, false);

        ImGui::Dummy(ImVec2(0, S(3.0f)));
        if (font_small_) ImGui::PushFont(font_small_);
        ImGui::TextColored(ImGui::ColorConvertU32ToFloat4(kColTextMuted), "CONFIRMAR SENHA");
        if (font_small_) ImGui::PopFont();
        bool enter_reg = draw_password_field("##reg_pw2", "Repita a senha", buf_auth_password2_,
                                             sizeof(buf_auth_password2_), auth_show_pw2_, true);

        bool pw_mismatch = (buf_auth_password2_[0] != '\0' && std::strcmp(buf_auth_password_, buf_auth_password2_) != 0);
        if (pw_mismatch) {
            if (font_small_) ImGui::PushFont(font_small_);
            ImGui::TextColored(ImVec4(1.0f, 0.48f, 0.50f, 1.0f), "As senhas não coincidem.");
            if (font_small_) ImGui::PopFont();
        }

        ImGui::Dummy(ImVec2(0, S(8.0f)));
        ImGui::BeginDisabled(snap.auth_busy || pw_mismatch);
        PushPrimaryBtnStyle();
        if (ImGui::Button(snap.auth_busy ? "Enviando código..." : "Criar conta e enviar código", ImVec2(-1, S(40.0f))) ||
            (enter_reg && !pw_mismatch && !snap.auth_busy)) {
            if (std::strcmp(buf_auth_password_, buf_auth_password2_) != 0) {
                ShowToast("As senhas não coincidem.", ToastKind::Error);
            } else {
                buf_auth_code_[0] = '\0';
                core_->AuthRegister(buf_auth_email_, buf_auth_handle_, buf_auth_name_, buf_auth_password_);
            }
        }
        if (ImGui::IsItemHovered()) ImGui::SetMouseCursor(ImGuiMouseCursor_Hand);
        PopPrimaryBtnStyle();
        ImGui::EndDisabled();
    }

    if (!snap.has_supabase) {
        ImGui::Dummy(ImVec2(0, S(6.0f)));
        ImGui::Separator();
        ImGui::Dummy(ImVec2(0, S(4.0f)));
        if (font_small_) ImGui::PushFont(font_small_);
        if (ImGui::Button("Conectar nuvem (Supabase)", ImVec2(-1, S(28.0f)))) {
            AuthServerConfig ac = core_->GetAuthConfig();
            std::snprintf(buf_cfg_sb_url_, sizeof(buf_cfg_sb_url_), "%s", ac.EffectiveSupabaseUrl().c_str());
            std::snprintf(buf_cfg_sb_key_, sizeof(buf_cfg_sb_key_), "%s", ac.EffectiveSupabaseAnonKey().c_str());
            open_auth_cfg_modal_ = true;
        }
        if (ImGui::IsItemHovered()) ImGui::SetMouseCursor(ImGuiMouseCursor_Hand);
        if (font_small_) ImGui::PopFont();
    }

    auth_card_h_ = ImGui::GetWindowHeight();
    ImGui::EndChild();
    ImGui::PopStyleVar(3);
    ImGui::PopStyleColor(2);
}

void AppUI::RenderAuthConfigModal() {
    if (open_auth_cfg_modal_) {
        ImGui::OpenPopup("Conectar nuvem");
        open_auth_cfg_modal_ = false;
    }

    bool should_close = false;
    if (BeginCleanModal("Conectar nuvem", ImVec2(490, 275), should_close)) {
        if (font_semibold_) ImGui::PushFont(font_semibold_);
        ImGui::Text("Projeto Supabase (Nuvem 24/7)");
        if (font_semibold_) ImGui::PopFont();
        ImGui::TextColored(ImGui::ColorConvertU32ToFloat4(kColTextMuted),
                           "Cole a Project URL e a Publishable/Anon Key do seu projeto Supabase.");
        ImGui::Dummy(ImVec2(0, S(6.0f)));

        if (font_small_) ImGui::PushFont(font_small_);
        ImGui::TextColored(ImGui::ColorConvertU32ToFloat4(kColTextMuted), "SUPABASE PROJECT URL");
        if (font_small_) ImGui::PopFont();
        ImGui::SetNextItemWidth(-1);
        ImGui::InputTextWithHint("##sb_url", "https://xxxx.supabase.co", buf_cfg_sb_url_, sizeof(buf_cfg_sb_url_));
        DrawItemFocusBorder(S(8.0f));

        ImGui::Dummy(ImVec2(0, S(4.0f)));
        if (font_small_) ImGui::PushFont(font_small_);
        ImGui::TextColored(ImGui::ColorConvertU32ToFloat4(kColTextMuted), "PUBLISHABLE / ANON KEY");
        if (font_small_) ImGui::PopFont();
        ImGui::SetNextItemWidth(-1);
        ImGui::InputTextWithHint("##sb_key", "sb_publishable_... ou eyJ...", buf_cfg_sb_key_, sizeof(buf_cfg_sb_key_));
        DrawItemFocusBorder(S(8.0f));

        ImGui::Dummy(ImVec2(0, S(12.0f)));
        const float bw = (ImGui::GetContentRegionAvail().x - S(10.0f)) * 0.5f;
        PushPrimaryBtnStyle();
        if (ImGui::Button("Conectar", ImVec2(bw, S(36.0f)))) {
            AuthServerConfig ac = core_->GetAuthConfig();
            ac.supabase_url = buf_cfg_sb_url_;
            ac.supabase_anon_key = buf_cfg_sb_key_;
            core_->UpdateAuthConfig(ac);
            ShowToast("Nuvem conectada! Já pode criar conta ou entrar com Google.", ToastKind::Success);
            ImGui::CloseCurrentPopup();
        }
        if (ImGui::IsItemHovered()) ImGui::SetMouseCursor(ImGuiMouseCursor_Hand);
        PopPrimaryBtnStyle();
        ImGui::SameLine(0, S(10.0f));
        if (ImGui::Button("Cancelar", ImVec2(bw, S(36.0f)))) {
            ImGui::CloseCurrentPopup();
        }
        if (ImGui::IsItemHovered()) ImGui::SetMouseCursor(ImGuiMouseCursor_Hand);
        ImGui::EndPopup();
    }
}

void AppUI::RenderFriendsView(const ClientSnapshot& snap) {
    const float hdr_h = S(kBaseHeaderH);
    const uint32_t now_ms = NowSteadyMs();

    // Cabeçalho de Amigos de 48px no topo (espaçamento fluido — nunca corta nem com a janela em 840px de largura!)
    ImGui::BeginChild("##FriendsHdr", ImVec2(0, hdr_h), false, ImGuiWindowFlags_NoScrollbar);
    ImDrawList* hdl = ImGui::GetWindowDrawList();
    ImVec2 hp = ImGui::GetWindowPos();
    float hdr_w = ImGui::GetWindowWidth();
    hdl->AddLine(ImVec2(hp.x, hp.y + hdr_h - 1.0f), ImVec2(hp.x + hdr_w, hp.y + hdr_h - 1.0f), kColBorderPane, 1.0f);

    icons::DrawUsers(hdl, ImVec2(hp.x + S(22.0f), hp.y + hdr_h * 0.5f), S(17.0f), kColTextPrimary);
    float after_title_x = S(98.0f);
    if (font_semibold_) ImGui::PushFont(font_semibold_);
    const char* flbl = "Amigos";
    ImVec2 fts = ImGui::CalcTextSize(flbl);
    hdl->AddText(ImVec2(hp.x + S(38.0f), std::round(hp.y + (hdr_h - fts.y) * 0.5f)), kColTextPrimary, flbl);
    after_title_x = S(48.0f) + fts.x;
    if (font_semibold_) ImGui::PopFont();

    // Divisor vertical nítido
    hdl->AddLine(ImVec2(hp.x + after_title_x, hp.y + S(12.0f)),
                 ImVec2(hp.x + after_title_x, hp.y + hdr_h - S(12.0f)), kColBorderPane, 1.0f);

    const bool compact = (hdr_w < S(590.0f));
    const float tab_y = std::round((hdr_h - S(34.0f)) * 0.5f);
    ImGui::SetCursorPos(ImVec2(after_title_x + S(12.0f), tab_y));

    auto tab_btn = [&](const char* lbl, int idx, bool is_green = false) {
        bool sel = (friends_tab_ == idx);
        if (is_green) {
            ImGui::PushStyleColor(ImGuiCol_Button, sel ? ImVec4(0.11f, 0.52f, 0.28f, 1.0f)
                                                       : ImGui::ColorConvertU32ToFloat4(kColGreen));
            ImGui::PushStyleColor(ImGuiCol_ButtonHovered, ImGui::ColorConvertU32ToFloat4(kColGreenHov));
            ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(1, 1, 1, 1));
            ImGui::PushStyleVar(ImGuiStyleVar_FrameBorderSize, 0.0f);
        } else {
            ImGui::PushStyleColor(ImGuiCol_Button, sel ? ImGui::ColorConvertU32ToFloat4(kColActiveRow) : ImVec4(0, 0, 0, 0));
            ImGui::PushStyleColor(ImGuiCol_ButtonHovered, ImGui::ColorConvertU32ToFloat4(kColHoverRow));
            ImGui::PushStyleColor(ImGuiCol_Text, ImGui::ColorConvertU32ToFloat4(sel ? kColTextPrimary : kColTextSecondary));
            ImGui::PushStyleVar(ImGuiStyleVar_FrameBorderSize, sel ? 1.0f : 0.0f);
        }
        ImGui::PushStyleVar(ImGuiStyleVar_FramePadding, ImVec2(compact ? S(10.0f) : S(14.0f), S(5.0f)));
        if (ImGui::Button(lbl, ImVec2(0, S(34.0f)))) friends_tab_ = idx;
        if (ImGui::IsItemHovered()) ImGui::SetMouseCursor(ImGuiMouseCursor_Hand);
        ImGui::PopStyleVar(2);
        ImGui::PopStyleColor(3);
    };

    tab_btn("Online", 0);
    ImGui::SameLine(0, S(5.0f));
    tab_btn("Todos", 1);
    ImGui::SameLine(0, S(5.0f));
    char pend_lbl[48];
    if (snap.friend_requests.empty()) std::snprintf(pend_lbl, sizeof(pend_lbl), "Pendentes");
    else std::snprintf(pend_lbl, sizeof(pend_lbl), "Pendentes (%zu)", snap.friend_requests.size());
    tab_btn(pend_lbl, 2);
    ImGui::SameLine(0, S(8.0f));
    tab_btn(compact ? "+ Amigo" : "Adicionar amigo", 3, true);
    ImGui::EndChild();

    // Corpo de Amigos
    ImGui::BeginChild("##FriendsBody", ImVec2(0, 0), false);
    if (ImGui::IsWindowAppearing()) buf_friend_search_[0] = '\0'; // não volta com a busca antiga escondendo gente
    ImDrawList* dl = ImGui::GetWindowDrawList();
    ImGui::SetCursorPos(ImVec2(S(24.0f), S(20.0f)));
    const float content_w = std::max(S(260.0f), ImGui::GetWindowWidth() - S(48.0f));

    if (friends_tab_ == 3) {
        // Card L3 elevado de adicionar amigo
        ImVec2 cp = ImGui::GetCursorScreenPos();
        ImGui::PushStyleColor(ImGuiCol_ChildBg, ImGui::ColorConvertU32ToFloat4(kColCardBg));
        ImGui::PushStyleColor(ImGuiCol_Border, ImGui::ColorConvertU32ToFloat4(kColBorderElev));
        ImGui::PushStyleVar(ImGuiStyleVar_ChildRounding, S(12.0f));
        ImGui::PushStyleVar(ImGuiStyleVar_ChildBorderSize, 1.0f);
        ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(S(20.0f), S(18.0f)));
        ImGui::BeginChild("##AddFrCard", ImVec2(content_w, 0.0f),
                          ImGuiChildFlags_Borders | ImGuiChildFlags_AutoResizeY, ImGuiWindowFlags_NoScrollbar);
        if (font_title_) ImGui::PushFont(font_title_);
        ImGui::TextColored(ImGui::ColorConvertU32ToFloat4(kColTextPrimary), "Adicionar amigo");
        if (font_title_) ImGui::PopFont();
        ImGui::PushTextWrapPos(ImGui::GetContentRegionAvail().x);
        ImGui::TextColored(ImGui::ColorConvertU32ToFloat4(kColTextSecondary),
                           "Envie um pedido usando o @usuário ou o e-mail cadastrado no GABCORD.");
        ImGui::PopTextWrapPos();
        ImGui::Dummy(ImVec2(0, S(8.0f)));

        const float btn_w = S(156.0f);
        const float cw_in = ImGui::GetContentRegionAvail().x;
        ImGui::SetNextItemWidth(std::max(S(140.0f), cw_in - btn_w - S(10.0f)));
        bool enter_add = ImGui::InputTextWithHint("##add_fr_in", "Digite o @usuário ou e-mail...",
                                                  buf_add_friend_, sizeof(buf_add_friend_),
                                                  ImGuiInputTextFlags_EnterReturnsTrue);
        DrawItemFocusBorder(S(8.0f));
        float in_h = ImGui::GetItemRectSize().y;
        ImGui::SameLine(0, S(10.0f));
        PushPrimaryBtnStyle();
        if ((ImGui::Button("Enviar pedido", ImVec2(btn_w, in_h)) || enter_add) && buf_add_friend_[0] != '\0') {
            // Tira espaço das pontas (colar "@nome " dava "Usuário não encontrado")
            std::string target = buf_add_friend_;
            while (!target.empty() && std::isspace(static_cast<unsigned char>(target.back()))) target.pop_back();
            size_t lead = 0;
            while (lead < target.size() && std::isspace(static_cast<unsigned char>(target[lead]))) ++lead;
            target.erase(0, lead);
            if (!target.empty()) {
                core_->SendFriendRequest(target);
                // O resultado (enviado, não encontrado, já são amigos...) chega depois como aviso do servidor
                ShowToast("Enviando pedido de amizade...", ToastKind::Info, 1600);
            }
            buf_add_friend_[0] = '\0';
        }
        if (ImGui::IsItemHovered()) ImGui::SetMouseCursor(ImGuiMouseCursor_Hand);
        PopPrimaryBtnStyle();
        ImGui::EndChild();
        ImGui::PopStyleVar(3);
        ImGui::PopStyleColor(2);
        (void)cp;
    } else if (friends_tab_ == 2) {
        if (snap.friend_requests.empty()) {
            ImGui::PushStyleColor(ImGuiCol_ChildBg, ImGui::ColorConvertU32ToFloat4(kColCardBg));
            ImGui::PushStyleColor(ImGuiCol_Border, ImGui::ColorConvertU32ToFloat4(kColBorderPane));
            ImGui::PushStyleVar(ImGuiStyleVar_ChildRounding, S(10.0f));
            ImGui::PushStyleVar(ImGuiStyleVar_ChildBorderSize, 1.0f);
            ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(S(20.0f), S(18.0f)));
            ImGui::BeginChild("##EmptyPend", ImVec2(content_w, 0.0f),
                              ImGuiChildFlags_Borders | ImGuiChildFlags_AutoResizeY, ImGuiWindowFlags_NoScrollbar);
            ImGui::TextColored(ImGui::ColorConvertU32ToFloat4(kColTextSecondary), "Nenhum pedido de amizade pendente no momento.");
            ImGui::EndChild();
            ImGui::PopStyleVar(3);
            ImGui::PopStyleColor(2);
        } else {
            if (font_small_) ImGui::PushFont(font_small_);
            ImGui::TextColored(ImGui::ColorConvertU32ToFloat4(kColTextMuted), "PENDENTES — %zu", snap.friend_requests.size());
            if (font_small_) ImGui::PopFont();
            ImGui::Dummy(ImVec2(0, S(6.0f)));

            const float row_h = S(58.0f);
            // Recebidos primeiro: são os que esperam uma resposta sua
            std::vector<const FriendRequestEntry*> reqs;
            for (const auto& r : snap.friend_requests) if (r.incoming) reqs.push_back(&r);
            for (const auto& r : snap.friend_requests) if (!r.incoming) reqs.push_back(&r);
            for (const FriendRequestEntry* rq : reqs) {
                const FriendRequestEntry& req = *rq;
                PushId64(req.account_id);
                ImGui::SetCursorPosX(S(24.0f));
                ImVec2 rp = ImGui::GetCursorScreenPos();
                dl->AddRectFilled(rp, ImVec2(rp.x + content_w, rp.y + row_h - S(4.0f)), kColCardBg, S(10.0f));
                dl->AddRect(rp, ImVec2(rp.x + content_w, rp.y + row_h - S(4.0f)), kColBorderPane, S(10.0f), 0, 1.0f);

                ImVec2 av(rp.x + S(28.0f), rp.y + (row_h - S(4.0f)) * 0.5f);
                DrawUserAvatar(dl, av, S(18.0f), req.accent_color, req.display_name, req.avatar_hash, font_semibold_, now_ms);

                const float req_btn_reserve = req.incoming ? S(202.0f) : S(118.0f);
                const float req_txt_max_w = std::max(S(80.0f), content_w - S(68.0f) - req_btn_reserve);
                if (font_semibold_) ImGui::PushFont(font_semibold_);
                std::string rname = TruncateToWidth(req.display_name, req_txt_max_w);
                dl->AddText(ImVec2(rp.x + S(58.0f), rp.y + S(9.0f)), kColTextPrimary, rname.c_str());
                if (font_semibold_) ImGui::PopFont();
                if (font_small_) ImGui::PushFont(font_small_);
                std::string sub = "@" + req.handle + "  •  " + (req.incoming ? "Pedido recebido" : "Pedido enviado");
                sub = TruncateToWidth(sub, req_txt_max_w);
                dl->AddText(ImVec2(rp.x + S(58.0f), rp.y + S(30.0f)), kColTextMuted, sub.c_str());
                if (font_small_) ImGui::PopFont();

                if (req.incoming) {
                    ImGui::SetCursorScreenPos(ImVec2(rp.x + content_w - S(188.0f), rp.y + S(11.0f)));
                    PushSuccessBtnStyle();
                    if (ImGui::Button("Aceitar", ImVec2(S(84.0f), S(32.0f)))) {
                        core_->RespondFriendRequest(req.account_id, true);
                    }
                    if (ImGui::IsItemHovered()) ImGui::SetMouseCursor(ImGuiMouseCursor_Hand);
                    PopSuccessBtnStyle();
                    ImGui::SameLine(0, S(8.0f));
                    if (ImGui::Button("Recusar", ImVec2(S(84.0f), S(32.0f)))) {
                        core_->RespondFriendRequest(req.account_id, false);
                    }
                    if (ImGui::IsItemHovered()) ImGui::SetMouseCursor(ImGuiMouseCursor_Hand);
                } else {
                    ImGui::SetCursorScreenPos(ImVec2(rp.x + content_w - S(104.0f), rp.y + S(11.0f)));
                    if (ImGui::Button("Cancelar", ImVec2(S(92.0f), S(32.0f)))) {
                        core_->RespondFriendRequest(req.account_id, false);
                    }
                    if (ImGui::IsItemHovered()) ImGui::SetMouseCursor(ImGuiMouseCursor_Hand);
                }
                ImGui::SetCursorScreenPos(ImVec2(rp.x, rp.y + row_h));
                ImGui::PopID();
            }
        }
    } else {
        friend_list_.Sync(snap.friends);
        // Com poucos amigos a busca só ocuparia espaço
        const bool can_search = snap.friends.size() > 6;
        if (!can_search) buf_friend_search_[0] = '\0';
        if (can_search) {
            ImGui::SetNextItemWidth(content_w);
            ImGui::InputTextWithHint("##fr_search", "Procurar amigo pelo nome ou @usuário", buf_friend_search_, sizeof(buf_friend_search_));
            DrawItemFocusBorder(S(8.0f));
            ImGui::Dummy(ImVec2(0, S(6.0f)));
            ImGui::SetCursorPosX(S(24.0f));
        }
        std::string filter = FoldSearchText(buf_friend_search_);
        while (!filter.empty() && filter.back() == ' ') filter.pop_back();
        filter.erase(0, filter.find_first_not_of(" @") == std::string::npos ? filter.size() : filter.find_first_not_of(" @"));
        const std::vector<FriendRow> list = friend_list_.Rows(snap.peers, friends_tab_ == 0, filter);
        if (list.empty() && !filter.empty()) {
            ImGui::TextColored(ImGui::ColorConvertU32ToFloat4(kColTextSecondary), friends_tab_ == 0 ? "Nenhum amigo online com esse nome." : "Nenhum amigo com esse nome.");
        } else if (list.empty()) {
            ImGui::PushStyleColor(ImGuiCol_ChildBg, ImGui::ColorConvertU32ToFloat4(kColCardBg));
            ImGui::PushStyleColor(ImGuiCol_Border, ImGui::ColorConvertU32ToFloat4(kColBorderPane));
            ImGui::PushStyleVar(ImGuiStyleVar_ChildRounding, S(10.0f));
            ImGui::PushStyleVar(ImGuiStyleVar_ChildBorderSize, 1.0f);
            ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(S(20.0f), S(18.0f)));
            ImGui::BeginChild("##EmptyFr", ImVec2(content_w, 0.0f),
                              ImGuiChildFlags_Borders | ImGuiChildFlags_AutoResizeY, ImGuiWindowFlags_NoScrollbar);
            ImGui::TextColored(ImGui::ColorConvertU32ToFloat4(kColTextSecondary),
                               friends_tab_ == 0 ? "Nenhum amigo online no momento."
                                                 : "Você ainda não tem amigos adicionados.");
            ImGui::Dummy(ImVec2(0, S(6.0f)));
            PushSuccessBtnStyle();
            if (ImGui::Button("Adicionar amigo agora", ImVec2(S(186.0f), S(34.0f)))) {
                friends_tab_ = 3;
            }
            if (ImGui::IsItemHovered()) ImGui::SetMouseCursor(ImGuiMouseCursor_Hand);
            PopSuccessBtnStyle();
            ImGui::EndChild();
            ImGui::PopStyleVar(3);
            ImGui::PopStyleColor(2);
        } else {
            if (font_small_) ImGui::PushFont(font_small_);
            ImGui::TextColored(ImGui::ColorConvertU32ToFloat4(kColTextMuted),
                               "%s — %zu", friends_tab_ == 0 ? "ONLINE" : "TODOS OS AMIGOS", list.size());
            if (font_small_) ImGui::PopFont();
            ImGui::Dummy(ImVec2(0, S(6.0f)));

            const float row_h = S(60.0f);
            for (const FriendRow& row : list) {
                const FriendEntry* fr = row.entry;
                PushId64(fr->account_id);
                ImGui::SetCursorPosX(S(24.0f));
                ImVec2 rp = ImGui::GetCursorScreenPos();
                const float card_h = row_h - S(4.0f);
                const float click_w = content_w - S(106.0f);
                if (ImGui::InvisibleButton("##fr_row", ImVec2(click_w, card_h))) {
                    OpenProfilePopout(FriendAsPeer(row), false, ImVec2(rp.x + S(260.0f), rp.y), false);
                }
                bool hov = ImGui::IsItemHovered();
                if (BeginMenuPopup("##fr_ctx", 0)) {
                    RenderPeerContextMenu(FriendAsPeer(row), nullptr, snap, false);
                    ImGui::EndPopup();
                }
                if (hov) ImGui::SetMouseCursor(ImGuiMouseCursor_Hand);
                ImU32 rbg = hov ? kColHoverRow : kColCardBg;
                dl->AddRectFilled(rp, ImVec2(rp.x + content_w, rp.y + card_h), rbg, S(10.0f));
                dl->AddRect(rp, ImVec2(rp.x + content_w, rp.y + card_h),
                            hov ? kColBorderElev : kColBorderPane, S(10.0f), 0, 1.0f);

                ImVec2 av(rp.x + S(28.0f), rp.y + card_h * 0.5f);
                DrawUserAvatar(dl, av, S(18.0f), fr->accent_color, fr->display_name, fr->avatar_hash, font_semibold_, now_ms);
                dl->AddCircleFilled(ImVec2(av.x + S(13.0f), av.y + S(13.0f)), S(5.5f), rbg);
                ImU32 pcol = row.online ? kColGreen : kColTextSubtle;
                if (row.online && row.live) {
                    if (row.live->streaming) pcol = kColLiveRed;
                    else if (row.live->presence == PresenceStatus::Idle) pcol = kColAmber;
                    else if (row.live->presence == PresenceStatus::Dnd) pcol = kColRed;
                }
                const ImVec2 dot(av.x + S(13.0f), av.y + S(13.0f));
                if (row.online && row.live && PeerOnMobile(*row.live)) DrawPhoneGlyph(dl, dot, S(10.0f), pcol, rbg);
                else dl->AddCircleFilled(dot, S(3.8f), pcol);

                // Nome e status cortados antes do botão Remover (status longo passava por cima do botão)
                const float fr_txt_max_w = std::max(S(60.0f), content_w - S(58.0f) - S(112.0f));
                if (font_semibold_) ImGui::PushFont(font_semibold_);
                const std::string fr_name = TruncateToWidth(fr->display_name, fr_txt_max_w);
                dl->AddText(ImVec2(rp.x + S(58.0f), rp.y + S(9.0f)),
                            fr->is_app_owner ? kColGold : kColTextPrimary,
                            fr_name.c_str());
                if (font_semibold_) ImGui::PopFont();
                if (font_small_) ImGui::PushFont(font_small_);
                std::string sub = "@" + fr->handle + "  •  " + FriendStatusText(row);
                for (char& c : sub) if (c == '\n' || c == '\r') c = ' ';
                sub = TruncateToWidth(sub, fr_txt_max_w);
                dl->AddText(ImVec2(rp.x + S(58.0f), rp.y + S(31.0f)), kColTextMuted, sub.c_str());
                if (font_small_) ImGui::PopFont();

                ImGui::SetCursorScreenPos(ImVec2(rp.x + content_w - S(96.0f), rp.y + S(12.0f)));
                if (ImGui::Button("Remover", ImVec2(S(86.0f), S(32.0f)))) {
                    const uint64_t fid = fr->account_id;
                    RequestConfirm("Remover amigo", "Remover " + fr->display_name + " (@" + fr->handle + ") da sua lista de amigos?",
                                   "Remover", [this, fid]() { core_->RemoveFriend(fid); });
                }
                if (ImGui::IsItemHovered()) ImGui::SetMouseCursor(ImGuiMouseCursor_Hand);
                ImGui::SetCursorScreenPos(ImVec2(rp.x, rp.y + row_h));
                ImGui::PopID();
            }
        }
    }
    ImGui::EndChild();
}

void AppUI::RenderServerRolesModal(const ClientSnapshot& snap, const GuildInfo* active_guild) {
    if (open_roles_modal_) {
        draft_role_loaded_ = false;
        selected_role_id_ = 0;
        awaiting_new_role_ = focus_role_name_ = false;
        roles_modal_tab_ = 0;
        ImGui::OpenPopup("Cargos e moderação");
        open_roles_modal_ = false;
    }

    bool should_close = false;
    if (BeginCleanModal("Cargos e moderação", ImVec2(760, 584), should_close, true, true)) {
        if (!active_guild) {
            ImGui::TextColored(ImGui::ColorConvertU32ToFloat4(kColTextMuted), "Nenhum servidor selecionado.");
            ImGui::EndPopup();
            return;
        }

        const bool can_manage_roles = GuildMemberHasPermission(
            *active_guild, snap.self_account.account_id, snap.self_account.is_app_owner, Perm_ManageRoles);
        const bool can_ban = GuildMemberHasPermission(
            *active_guild, snap.self_account.account_id, snap.self_account.is_app_owner, Perm_BanMembers);

        // Abas segmentadas distintas (destaca bem a aba ativa!)
        auto role_tab = [&](const char* lbl, int idx, float w) {
            bool sel = (roles_modal_tab_ == idx);
            if (sel) PushPrimaryBtnStyle();
            if (ImGui::Button(lbl, ImVec2(w, S(32.0f)))) roles_modal_tab_ = idx;
            if (ImGui::IsItemHovered()) ImGui::SetMouseCursor(ImGuiMouseCursor_Hand);
            if (sel) PopPrimaryBtnStyle();
        };
        role_tab("Cargos", 0, S(120.0f));
        ImGui::SameLine(0, S(8.0f));
        char ban_lbl[48];
        std::snprintf(ban_lbl, sizeof(ban_lbl), "Banidos (%zu)", active_guild->bans.size());
        role_tab(ban_lbl, 1, S(140.0f));
        ImGui::Dummy(ImVec2(0, S(4.0f)));
        ImGui::Separator();
        ImGui::Dummy(ImVec2(0, S(4.0f)));

        const float footer_h = S(72.0f);
        const float body_h = std::max(S(140.0f), ImGui::GetContentRegionAvail().y - footer_h);

        if (roles_modal_tab_ == 0) {
            const float list_w = S(204.0f);
            ImGui::PushStyleColor(ImGuiCol_ChildBg, ImGui::ColorConvertU32ToFloat4(kColSidebarBg));
            ImGui::PushStyleColor(ImGuiCol_Border, ImGui::ColorConvertU32ToFloat4(kColBorderPane));
            ImGui::PushStyleVar(ImGuiStyleVar_ChildRounding, S(10.0f));
            ImGui::PushStyleVar(ImGuiStyleVar_ChildBorderSize, 1.0f);
            ImGui::BeginChild("##RoleList", ImVec2(list_w, body_h), ImGuiChildFlags_Borders);
            ImGui::Dummy(ImVec2(0, S(6.0f)));

            if (can_manage_roles) {
                ImGui::SetCursorPosX(S(8.0f));
                PushPrimaryBtnStyle();
                if (ImGui::Button("+ Criar cargo", ImVec2(list_w - S(16.0f), S(32.0f)))) {
                    role_ids_before_create_.clear();
                    for (const auto& r : active_guild->roles) role_ids_before_create_.push_back(r.id);
                    awaiting_new_role_ = true;
                    core_->CreateRole(active_guild->id, "Novo Cargo", 0x0EA5E9, kDefaultEveryonePerms, false);
                }
                if (ImGui::IsItemHovered()) ImGui::SetMouseCursor(ImGuiMouseCursor_Hand);
                PopPrimaryBtnStyle();
                ImGui::Dummy(ImVec2(0, S(6.0f)));
            }

            // O cargo recém-criado já abre para editar, com o nome em foco
            if (awaiting_new_role_) {
                for (const auto& r : active_guild->roles) {
                    if (std::find(role_ids_before_create_.begin(), role_ids_before_create_.end(), r.id) != role_ids_before_create_.end()) continue;
                    selected_role_id_ = r.id;
                    draft_role_loaded_ = false;
                    focus_role_name_ = true;
                    awaiting_new_role_ = false;
                    break;
                }
            }
            if (selected_role_id_ == 0 && !active_guild->roles.empty()) {
                selected_role_id_ = active_guild->roles[0].id;
            }

            const RoleInfo* live_sel = nullptr;
            ImDrawList* rdl = ImGui::GetWindowDrawList();
            // Lista na ordem de hierarquia (mais alto no topo, @everyone por último)
            std::vector<const RoleInfo*> ordered;
            for (const auto& r : active_guild->roles) ordered.push_back(&r);
            std::sort(ordered.begin(), ordered.end(), [](const RoleInfo* a, const RoleInfo* b) {
                if (a->is_default != b->is_default) return b->is_default;
                if (a->position != b->position) return a->position > b->position;
                return a->id < b->id;
            });
            const int32_t my_top = GetHighestRolePosition(*active_guild, snap.self_account.account_id, snap.self_account.is_app_owner);
            int non_default = 0;
            for (const RoleInfo* r : ordered) if (!r->is_default) ++non_default;
            int idx_nd = 0;
            for (const RoleInfo* rp_role : ordered) {
                const RoleInfo& r = *rp_role;
                if (r.id == selected_role_id_) live_sel = &r;
                ImGui::PushID(static_cast<int>(r.id));
                ImGui::SetCursorPosX(S(8.0f));
                ImVec2 rp = ImGui::GetCursorScreenPos();
                const float rw = list_w - S(16.0f);
                const float rh = S(32.0f);
                bool sel = (r.id == selected_role_id_);
                const bool movable = can_manage_roles && !r.is_default &&
                                     (snap.self_account.is_app_owner || r.position < my_top);
                const bool can_up = movable && idx_nd > 0 &&
                                    (snap.self_account.is_app_owner || ordered[idx_nd - 1]->position < my_top);
                const bool can_down = movable && idx_nd + 1 < non_default;
                const float arrows_w = (sel && (can_up || can_down)) ? S(48.0f) : 0.0f;
                if (ImGui::InvisibleButton("##r_sel", ImVec2(rw - arrows_w, rh))) {
                    selected_role_id_ = r.id;
                    live_sel = &r;
                    draft_role_loaded_ = false;
                }
                bool rhov = ImGui::IsItemHovered();
                if (rhov) ImGui::SetMouseCursor(ImGuiMouseCursor_Hand);
                if (sel) {
                    rdl->AddRectFilled(rp, ImVec2(rp.x + rw, rp.y + rh), kColActiveRow, S(7.0f));
                    rdl->AddRectFilled(ImVec2(rp.x, rp.y + S(6.0f)), ImVec2(rp.x + S(3.0f), rp.y + rh - S(6.0f)),
                                       kColBlurple, S(2.0f));
                } else if (rhov) {
                    rdl->AddRectFilled(rp, ImVec2(rp.x + rw, rp.y + rh), kColHoverRow, S(7.0f));
                }
                rdl->AddCircleFilled(ImVec2(rp.x + S(14.0f), rp.y + rh * 0.5f), S(5.0f), RgbToImU32(r.color));
                std::string rname = TruncateToWidth(r.name, rw - S(34.0f) - arrows_w);
                rdl->AddText(ImVec2(rp.x + S(26.0f), std::round(rp.y + (rh - ImGui::GetTextLineHeight()) * 0.5f)),
                             sel ? kColTextPrimary : kColTextSecondary, rname.c_str());
                if (arrows_w > 0.0f) {
                    // Setinhas para subir/descer o cargo na hierarquia
                    auto arrow_btn = [&](const char* id, bool up, bool enabled, float x) {
                        ImGui::SetCursorScreenPos(ImVec2(x, rp.y + S(5.0f)));
                        const ImVec2 bsz(S(22.0f), S(22.0f));
                        bool clicked = ImGui::InvisibleButton(id, bsz) && enabled;
                        bool h = ImGui::IsItemHovered() && enabled;
                        ImVec2 b0 = ImGui::GetItemRectMin();
                        if (h) {
                            rdl->AddRectFilled(b0, ImVec2(b0.x + bsz.x, b0.y + bsz.y), kColHoverRow, S(5.0f));
                            ImGui::SetMouseCursor(ImGuiMouseCursor_Hand);
                            icons::ShowItemTooltip(up ? "Subir cargo" : "Descer cargo");
                        }
                        const ImU32 col = enabled ? (h ? kColTextPrimary : kColTextSecondary) : WithAlpha(kColTextMuted, 90);
                        const ImVec2 c(b0.x + bsz.x * 0.5f, b0.y + bsz.y * 0.5f);
                        const float a = S(4.5f);
                        if (up) rdl->AddTriangleFilled(ImVec2(c.x, c.y - a), ImVec2(c.x - a, c.y + a * 0.6f), ImVec2(c.x + a, c.y + a * 0.6f), col);
                        else    rdl->AddTriangleFilled(ImVec2(c.x, c.y + a), ImVec2(c.x + a, c.y - a * 0.6f), ImVec2(c.x - a, c.y - a * 0.6f), col);
                        return clicked;
                    };
                    const float ax = rp.x + rw - arrows_w;
                    if (arrow_btn("##r_up", true, can_up, ax)) core_->MoveRole(active_guild->id, r.id, +1);
                    if (arrow_btn("##r_dn", false, can_down, ax + S(24.0f))) core_->MoveRole(active_guild->id, r.id, -1);
                    ImGui::SetCursorScreenPos(ImVec2(rp.x, rp.y + rh + ImGui::GetStyle().ItemSpacing.y));
                    ImGui::Dummy(ImVec2(0, 0));
                }
                if (!r.is_default) ++idx_nd;
                ImGui::PopID();
            }
            ImGui::EndChild();
            ImGui::PopStyleVar(2);
            ImGui::PopStyleColor(2);

            ImGui::SameLine(0, S(14.0f));

            ImGui::BeginChild("##RoleEdit", ImVec2(0, body_h), false);
            if (live_sel) {
                auto same_role = [](const RoleInfo& a, const RoleInfo& b) {
                    return a.name == b.name && a.color == b.color && a.hoist == b.hoist && a.permissions == b.permissions;
                };
                const uint32_t now_ms = NowSteadyMs();
                if (!draft_role_loaded_ || draft_role_.id != live_sel->id) {
                    draft_role_ = *live_sel;
                    draft_role_sent_ = *live_sel;
                    std::snprintf(buf_role_name_, sizeof(buf_role_name_), "%s", draft_role_.name.c_str());
                    draft_role_loaded_ = true;
                } else if (same_role(draft_role_, draft_role_sent_) &&
                           (same_role(*live_sel, draft_role_sent_) || now_ms - draft_role_sent_ms_ > 3000u) &&
                           !same_role(*live_sel, draft_role_)) {
                    // Sem edição pendente: acompanha o que está no servidor (ex.: outro gestor mudou o cargo)
                    const bool editing_name = ImGui::IsAnyItemActive();
                    draft_role_ = *live_sel;
                    draft_role_sent_ = *live_sel;
                    if (!editing_name) std::snprintf(buf_role_name_, sizeof(buf_role_name_), "%s", draft_role_.name.c_str());
                }

                // Aviso fixo no topo: tudo salva sozinho
                {
                    if (font_small_) ImGui::PushFont(font_small_);
                    const bool flash = now_ms - role_saved_flash_ms_ < 1800u && role_saved_flash_ms_ != 0;
                    ImGui::TextColored(ImGui::ColorConvertU32ToFloat4(flash ? kColGreen : kColTextMuted), "%s",
                                       !can_manage_roles ? "Você não tem permissão para editar cargos."
                                       : flash ? "Alterações salvas"
                                               : "As alterações são salvas automaticamente.");
                    if (font_small_) ImGui::PopFont();
                    ImGui::Dummy(ImVec2(0, S(2.0f)));
                }

                ImGui::BeginDisabled(!can_manage_roles);
                if (!draft_role_.is_default) {
                    if (font_small_) ImGui::PushFont(font_small_);
                    ImGui::TextColored(ImGui::ColorConvertU32ToFloat4(kColTextMuted), "NOME DO CARGO");
                    if (font_small_) ImGui::PopFont();
                    ImGui::SetNextItemWidth(-S(8.0f));
                    if (focus_role_name_) {
                        ImGui::SetKeyboardFocusHere();
                        focus_role_name_ = false;
                    }
                    ImGui::InputText("##rname", buf_role_name_, sizeof(buf_role_name_), ImGuiInputTextFlags_AutoSelectAll);
                    if (ImGui::IsItemDeactivatedAfterEdit() && buf_role_name_[0]) draft_role_.name = buf_role_name_;
                    DrawItemFocusBorder(S(8.0f));

                    ImGui::Dummy(ImVec2(0, S(6.0f)));
                    if (font_small_) ImGui::PushFont(font_small_);
                    ImGui::TextColored(ImGui::ColorConvertU32ToFloat4(kColTextMuted), "COR DO CARGO");
                    if (font_small_) ImGui::PopFont();
                    DrawAccentSwatchRow("role_col", draft_role_.color, dpi_scale_);
                    ImGui::Dummy(ImVec2(0, S(4.0f)));
                    ImGui::Checkbox("Exibir membros com este cargo separadamente na lista", &draft_role_.hoist);
                } else {
                    if (font_semibold_) ImGui::PushFont(font_semibold_);
                    ImGui::TextColored(ImGui::ColorConvertU32ToFloat4(kColTextPrimary),
                                       "@everyone — permissões padrão de todos os membros");
                    if (font_semibold_) ImGui::PopFont();
                }

                auto perm_cb = [&](const char* label, uint32_t bit) {
                    bool has = (draft_role_.permissions & bit) != 0;
                    if (ImGui::Checkbox(label, &has)) {
                        if (has) draft_role_.permissions |= bit;
                        else draft_role_.permissions &= ~bit;
                    }
                };
                auto perm_section = [&](const char* heading) {
                    ImGui::Dummy(ImVec2(0, S(8.0f)));
                    ImGui::Separator();
                    ImGui::Dummy(ImVec2(0, S(4.0f)));
                    if (font_small_) ImGui::PushFont(font_small_);
                    ImGui::TextColored(ImGui::ColorConvertU32ToFloat4(kColTextMuted), "%s", heading);
                    if (font_small_) ImGui::PopFont();
                };

                perm_section("PERMISSÕES GERAIS");
                if (!draft_role_.is_default) {
                    perm_cb("Administrador (acesso total neste servidor)", Perm_Administrator);
                }
                perm_cb("Gerenciar canais (criar e excluir)", Perm_ManageChannels);
                perm_cb("Gerenciar cargos", Perm_ManageRoles);
                perm_cb("Criar convites", Perm_CreateInvite);
                perm_cb("Enviar mensagens e arquivos", Perm_SendMessages);

                perm_section("MODERAÇÃO");
                perm_cb("Apagar mensagens de outros membros", Perm_ManageMessages);
                perm_cb("Expulsar membros", Perm_KickMembers);
                perm_cb("Banir membros", Perm_BanMembers);

                perm_section("VOZ E TRANSMISSÃO");
                perm_cb("Entrar em canais de voz", Perm_ConnectVoice);
                perm_cb("Compartilhar tela", Perm_StreamVideo);
                perm_cb("Silenciar membros na call", Perm_MuteMembers);
                perm_cb("Ensurdecer membros na call", Perm_DeafenMembers);
                perm_cb("Desconectar membros da call", Perm_MoveMembers);

                // Salvamento automático: cada mudança vai para o servidor na hora
                if (can_manage_roles && !same_role(draft_role_, draft_role_sent_)) {
                    core_->UpdateRole(active_guild->id, draft_role_);
                    draft_role_sent_ = draft_role_;
                    draft_role_sent_ms_ = now_ms;
                    role_saved_flash_ms_ = now_ms;
                }

                if (!draft_role_.is_default) {
                    ImGui::Dummy(ImVec2(0, S(12.0f)));
                    PushDangerBtnStyle();
                    if (ImGui::Button("Excluir cargo", ImVec2(S(136.0f), S(34.0f)))) {
                        const uint64_t gid = active_guild->id;
                        const uint64_t rid = draft_role_.id;
                        RequestConfirm("Excluir cargo", "Excluir o cargo \"" + draft_role_.name + "\"? Quem tem esse cargo perde as permissões dele.",
                                       "Excluir", [this, gid, rid]() {
                                           core_->DeleteRole(gid, rid);
                                           if (selected_role_id_ == rid) {
                                               selected_role_id_ = 0;
                                               draft_role_loaded_ = false;
                                           }
                                           ShowToast("Cargo excluído.", ToastKind::Info);
                                       }, kConfirmRoles);
                    }
                    if (ImGui::IsItemHovered()) ImGui::SetMouseCursor(ImGuiMouseCursor_Hand);
                    PopDangerBtnStyle();
                }
                ImGui::EndDisabled();
            }
            ImGui::EndChild();
        } else {
            ImGui::BeginChild("##BanList", ImVec2(0, body_h), false);
            if (ImGui::IsWindowAppearing()) buf_ban_search_[0] = '\0';
            if (active_guild->bans.empty()) {
                ImGui::Dummy(ImVec2(0, S(8.0f)));
                ImGui::TextColored(ImGui::ColorConvertU32ToFloat4(kColTextSecondary),
                                   "Nenhum usuário banido neste servidor.");
            } else {
                const float bw_row = ImGui::GetContentRegionAvail().x;
                ImDrawList* bdl = ImGui::GetWindowDrawList();
                std::string q;
                if (active_guild->bans.size() >= 8 || buf_ban_search_[0]) {
                    ImGui::SetNextItemWidth(-1);
                    ImGui::InputTextWithHint("##ban_busca", "Buscar banido...", buf_ban_search_, sizeof(buf_ban_search_));
                    DrawItemFocusBorder(S(8.0f));
                    ImGui::Dummy(ImVec2(0, S(2.0f)));
                    q = FoldSearchText(buf_ban_search_);
                    if (!q.empty() && q[0] == '@') q.erase(0, 1);
                }
                bool achou = false;
                for (const auto& b : active_guild->bans) {
                    if (!q.empty() && FoldSearchText(b.display_name).find(q) == std::string::npos &&
                        FoldSearchText(b.handle).find(q) == std::string::npos) continue;
                    achou = true;
                    ImGui::PushID(static_cast<int>(b.account_id) + 81000);
                    ImVec2 bp = ImGui::GetCursorScreenPos();
                    const float bh = S(46.0f);
                    bdl->AddRectFilled(bp, ImVec2(bp.x + bw_row, bp.y + bh), kColCardInnerBg, S(8.0f));
                    bdl->AddRect(bp, ImVec2(bp.x + bw_row, bp.y + bh), kColBorderPane, S(8.0f), 0, 1.0f);
                    ImGui::SetCursorScreenPos(ImVec2(bp.x + S(14.0f), bp.y + std::round((bh - ImGui::GetTextLineHeight()) * 0.5f)));
                    std::string ban_label = TruncateToWidth(b.display_name + " (@" + b.handle + ")",
                                                            bw_row - (can_ban ? S(130.0f) : S(28.0f)));
                    ImGui::TextColored(ImGui::ColorConvertU32ToFloat4(kColTextPrimary), "%s", ban_label.c_str());
                    if (can_ban) {
                        ImGui::SetCursorScreenPos(ImVec2(bp.x + bw_row - S(106.0f), bp.y + S(8.0f)));
                        if (ImGui::Button("Desbanir", ImVec2(S(94.0f), S(30.0f)))) {
                            core_->ModerateMember(active_guild->id, 0, b.account_id, "unban_guild");
                            ShowToast("Usuário desbanido.", ToastKind::Success);
                        }
                        if (ImGui::IsItemHovered()) ImGui::SetMouseCursor(ImGuiMouseCursor_Hand);
                    }
                    ImGui::SetCursorScreenPos(ImVec2(bp.x, bp.y + bh + S(6.0f)));
                    ImGui::PopID();
                }
                if (!achou) ImGui::TextColored(ImGui::ColorConvertU32ToFloat4(kColTextSecondary), "Ninguém banido com esse nome.");
            }
            ImGui::EndChild();
        }

        ImGui::Dummy(ImVec2(0, S(4.0f)));
        {
            const float fw = ImGui::GetContentRegionAvail().x;
            ImVec2 sp = ImGui::GetCursorScreenPos();
            ImGui::GetWindowDrawList()->AddLine(sp, ImVec2(sp.x + fw, sp.y), kColBorderPane, 1.0f);
        }
        ImGui::Dummy(ImVec2(0, S(8.0f)));
        if (ImGui::Button("Fechar", ImVec2(-1, S(36.0f)))) ImGui::CloseCurrentPopup();
        if (ImGui::IsItemHovered()) ImGui::SetMouseCursor(ImGuiMouseCursor_Hand);
        RenderConfirmModal(kConfirmRoles);
        ImGui::EndPopup();
    }
}

void AppUI::HandleExternalInviteLink(const std::string& link) {
    if (!core_ || link.empty()) return;
    std::snprintf(buf_join_link_, sizeof(buf_join_link_), "%s", link.c_str());
    if (core_->JoinByInviteLink(link)) {
        viewing_voice_stage_ = false;
        ShowToast("Entrando no servidor...", ToastKind::Info);
    } else {
        ShowToast("Link de convite inválido.", ToastKind::Error);
    }
}

void AppUI::HandleDroppedFiles(const std::vector<std::string>& utf8_paths) {
    if (!core_ || utf8_paths.empty()) return;
    ClientSnapshot snap = core_->GetSnapshot();
    if (!snap.authenticated) {
        ShowToast("Faça login primeiro para enviar arquivos.", ToastKind::Error);
        return;
    }
    // Na tela de Amigos o canal escolhido antes fica escondido: soltar um arquivo ali enviava para ele sem
    // a pessoa ver para onde
    if (snap.conn_state != ConnectionState::Connected || selected_guild_id_ == 0 || selected_text_channel_id_ == 0 ||
        viewing_friends_) {
        ShowToast("Entre em um canal de texto para enviar arquivos.", ToastKind::Error);
        return;
    }
    std::string problem;
    for (const auto& p : utf8_paths) {
        const auto same = [&](const PendingFile& f) { return f.channel_id == selected_text_channel_id_ && f.path == p; };
        if (std::any_of(pending_files_.begin(), pending_files_.end(), same)) continue;
        if (PendingFileCount(selected_text_channel_id_) >= 20) {
            problem = "Dá para anexar até 20 arquivos por mensagem.";
            break;
        }
        PendingFile f;
        f.channel_id = selected_text_channel_id_;
        f.path = p;
        std::string err;
        if (!ClientCore::CheckUploadFile(p, f.size, err)) {
            problem = err;
            continue;
        }
        f.name = SanitizeAttachmentFilename(p);
        f.is_image = IsImageFilename(f.name);
        pending_files_.push_back(std::move(f));
    }
    if (!problem.empty()) ShowToast(problem, ToastKind::Error, 3600);
    focus_chat_input_ = true;
}

void AppUI::ShowToast(const std::string& msg, ToastKind kind, uint32_t duration_ms) {
    toast_text_ = msg;
    toast_kind_ = kind;
    const uint32_t now = NowSteadyMs();
    toast_until_ms_ = now + duration_ms;
    toast_hold_until_ms_ = now + 500; // resposta a um clique: a próxima novidade pode entrar logo
}

void AppUI::ShowToast(const std::string& msg, uint32_t duration_ms) {
    ToastKind k = ToastKind::Info;
    if (msg.find("erro") != std::string::npos || msg.find("Erro") != std::string::npos ||
        msg.find("inválid") != std::string::npos || msg.find("Falha") != std::string::npos ||
        msg.find("Sem permissão") != std::string::npos || msg.find("banido") != std::string::npos) {
        k = ToastKind::Error;
    } else if (msg.find("sucesso") != std::string::npos || msg.find("salvo") != std::string::npos ||
               msg.find("concluído") != std::string::npos || msg.find("Copiado") != std::string::npos ||
               msg.find("atualizado") != std::string::npos || msg.find("Bem-vindo") != std::string::npos) {
        k = ToastKind::Success;
    }
    ShowToast(msg, k, duration_ms);
}

void AppUI::ApplyThemeColors(int theme_id) {
    theme_id = std::clamp(theme_id, 0, 3);
    applied_theme_ = theme_id;
    LoadThemePalette(theme_id);

    ImGuiStyle& st = ImGui::GetStyle();
    ImVec4* c = st.Colors;
    c[ImGuiCol_Text]                 = ImGui::ColorConvertU32ToFloat4(kColTextPrimary);
    c[ImGuiCol_TextDisabled]         = ImGui::ColorConvertU32ToFloat4(kColTextMuted);
    c[ImGuiCol_WindowBg]             = ImGui::ColorConvertU32ToFloat4(kColMainBg);
    c[ImGuiCol_ChildBg]              = ImVec4(0.0f, 0.0f, 0.0f, 0.0f);
    c[ImGuiCol_PopupBg]              = ImGui::ColorConvertU32ToFloat4(kColCardBg);
    c[ImGuiCol_Border]               = ImGui::ColorConvertU32ToFloat4(kColBorderElev);
    c[ImGuiCol_BorderShadow]         = ImVec4(0.0f, 0.0f, 0.0f, 0.0f);
    c[ImGuiCol_FrameBg]              = ImGui::ColorConvertU32ToFloat4(kColInputBg);
    c[ImGuiCol_FrameBgHovered]       = ImGui::ColorConvertU32ToFloat4(kColCardInnerBg);
    c[ImGuiCol_FrameBgActive]        = ImGui::ColorConvertU32ToFloat4(kColHoverRow);
    c[ImGuiCol_TitleBg]              = ImGui::ColorConvertU32ToFloat4(kColSidebarBg);
    c[ImGuiCol_TitleBgActive]        = ImGui::ColorConvertU32ToFloat4(kColSidebarBg);
    c[ImGuiCol_ScrollbarBg]          = ImVec4(0.0f, 0.0f, 0.0f, 0.0f);
    c[ImGuiCol_ScrollbarGrab]        = ImGui::ColorConvertU32ToFloat4(WithAlpha(kColBorderElev, 180));
    c[ImGuiCol_ScrollbarGrabHovered] = ImGui::ColorConvertU32ToFloat4(WithAlpha(kColPressedRow, 240));
    c[ImGuiCol_ScrollbarGrabActive]  = ImGui::ColorConvertU32ToFloat4(kColBlurple);
    c[ImGuiCol_CheckMark]            = ImGui::ColorConvertU32ToFloat4(kColBlurple);
    // Na cor de destaque: branco, o botão do slider escondia o valor escrito em cima dele ("Som 7|%")
    c[ImGuiCol_SliderGrab]           = ImGui::ColorConvertU32ToFloat4(kColBlurple);
    c[ImGuiCol_SliderGrabActive]     = ImGui::ColorConvertU32ToFloat4(kColBlurpleHov);
    c[ImGuiCol_Button]               = ImGui::ColorConvertU32ToFloat4(kColSecBtn);
    c[ImGuiCol_ButtonHovered]        = ImGui::ColorConvertU32ToFloat4(kColSecBtnHov);
    c[ImGuiCol_ButtonActive]         = ImGui::ColorConvertU32ToFloat4(kColSecBtnAct);
    c[ImGuiCol_Header]               = ImGui::ColorConvertU32ToFloat4(kColActiveRow);
    c[ImGuiCol_HeaderHovered]        = ImGui::ColorConvertU32ToFloat4(kColHoverRow);
    c[ImGuiCol_HeaderActive]         = ImGui::ColorConvertU32ToFloat4(kColBlurple);
    c[ImGuiCol_Separator]            = ImGui::ColorConvertU32ToFloat4(kColBorderPane);
    c[ImGuiCol_ModalWindowDimBg]     = ImVec4(0.015f, 0.02f, 0.035f, 0.78f);

    // Sincroniza a cor da barra de título nativa do Windows 11 com a faixa L0 do tema ativo!
    if (hwnd_) {
        COLORREF cap = RGB(kColRailBg & 0xFFu, (kColRailBg >> 8) & 0xFFu, (kColRailBg >> 16) & 0xFFu);
        DwmSetWindowAttribute(hwnd_, DWMWA_CAPTION_COLOR, &cap, sizeof(cap));
    }
    // Recolore ao vivo a textura do logo da marca na GPU e pede a sincronização do HICON Win32 + atalho
    if (device_ && logo_tex_theme_ != theme_id) {
        CreateLogoTexture(device_, theme_id);
    }
    pending_theme_icon_id_ = theme_id;
    pending_theme_icon_sync_ = true;
}

bool AppUI::ConsumePendingThemeIcon(int& out_theme_id) {
    if (!pending_theme_icon_sync_) return false;
    pending_theme_icon_sync_ = false;
    out_theme_id = pending_theme_icon_id_;
    return true;
}

ImVec4 AppUI::GetClearColor() const {
    return ImGui::ColorConvertU32ToFloat4(kColMainBg);
}

bool AppUI::ConsumePendingFontRebuild() {
    if (!pending_font_rebuild_) return false;
    pending_font_rebuild_ = false;
    ApplyThemeAndFonts(os_dpi_scale_);
    return true;
}

static const wchar_t* const kWndPropScale = L"GabcordEscala"; // escala x1000 que a interface está usando

SIZE MinWindowSize(HWND hwnd) {
    int scale = static_cast<int>(reinterpret_cast<INT_PTR>(GetPropW(hwnd, kWndPropScale)));
    if (scale <= 0) scale = MulDiv(static_cast<int>(GetDpiForWindow(hwnd)), 1000, 96);
    if (scale < 1000) scale = 1000;
    SIZE sz{MulDiv(840, scale, 1000), MulDiv(560, scale, 1000)};
    MONITORINFO mi{};
    mi.cbSize = sizeof(mi);
    if (GetMonitorInfoW(MonitorFromWindow(hwnd, MONITOR_DEFAULTTONEAREST), &mi)) {
        sz.cx = std::min<LONG>(sz.cx, mi.rcWork.right - mi.rcWork.left);
        sz.cy = std::min<LONG>(sz.cy, mi.rcWork.bottom - mi.rcWork.top);
    }
    return sz;
}

// Zoom maior numa janela pequena: ela cresce até caber, sem sair do monitor
static void GrowToMinWindow(HWND hwnd) {
    if (!hwnd || IsZoomed(hwnd) || IsIconic(hwnd)) return;
    RECT r{};
    MONITORINFO mi{};
    mi.cbSize = sizeof(mi);
    if (!GetWindowRect(hwnd, &r) || !GetMonitorInfoW(MonitorFromWindow(hwnd, MONITOR_DEFAULTTONEAREST), &mi)) return;
    const SIZE m = MinWindowSize(hwnd);
    const LONG w = std::max(r.right - r.left, m.cx), h = std::max(r.bottom - r.top, m.cy);
    if (w == r.right - r.left && h == r.bottom - r.top) return;
    const LONG x = std::max(mi.rcWork.left, std::min(r.left, mi.rcWork.right - w));
    const LONG y = std::max(mi.rcWork.top, std::min(r.top, mi.rcWork.bottom - h));
    SetWindowPos(hwnd, nullptr, x, y, w, h, SWP_NOZORDER | SWP_NOACTIVATE);
}

void AppUI::ApplyThemeAndFonts(float dpi_scale) {
    media_cache_.TrimChatPreviews(); // as fotos são abertas do tamanho em que aparecem, e ele muda com o zoom
    os_dpi_scale_ = std::clamp(dpi_scale, 1.0f, 2.25f);
    float user_scale = core_ ? std::clamp(core_->Config().ui_scale, 0.90f, 1.50f) : 1.0f;
    applied_ui_scale_ = user_scale;
    dpi_scale_ = std::clamp(os_dpi_scale_ * user_scale, 0.85f, 2.50f);
    if (hwnd_) {
        SetPropW(hwnd_, kWndPropScale, reinterpret_cast<HANDLE>(static_cast<INT_PTR>(dpi_scale_ * 1000.0f)));
        GrowToMinWindow(hwnd_);
    }

    ImGuiIO& io = ImGui::GetIO();
    io.IniFilename = nullptr;
    io.Fonts->Clear();

    static const ImWchar kLatinExtendedRanges[] = {
        0x0020, 0x00FF,
        0x0100, 0x017F,
        0x2000, 0x206F,
        0,
    };

    float base_sz  = std::round(16.5f * dpi_scale_);
    float semi_sz  = std::round(16.5f * dpi_scale_);
    float title_sz = std::round(22.0f * dpi_scale_);
    float small_sz = std::round(14.0f * dpi_scale_);

    ImFontConfig fcfg;
    fcfg.OversampleH = 2;
    fcfg.OversampleV = 1; // Corta pela metade a RAM/VRAM do atlas de fontes com a mesma nitidez vertical no Segoe UI + PixelSnapH
    fcfg.PixelSnapH = true;

    const char* reg_path   = "C:\\Windows\\Fonts\\segoeui.ttf";
    const char* semi_path  = "C:\\Windows\\Fonts\\seguisb.ttf";
    const char* bold_path  = "C:\\Windows\\Fonts\\segoeuib.ttf";
    const char* arial_path = "C:\\Windows\\Fonts\\arial.ttf";

    if (GetFileAttributesA(reg_path) != INVALID_FILE_ATTRIBUTES) {
        font_regular_ = io.Fonts->AddFontFromFileTTF(reg_path, base_sz, &fcfg, kLatinExtendedRanges);
    } else if (GetFileAttributesA(arial_path) != INVALID_FILE_ATTRIBUTES) {
        font_regular_ = io.Fonts->AddFontFromFileTTF(arial_path, base_sz, &fcfg, kLatinExtendedRanges);
    } else {
        font_regular_ = io.Fonts->AddFontDefault();
    }
    // Símbolos do soundboard (★ ♪ ⚡ ...): só os poucos glifos da paleta, mesclados na fonte normal (atlas quase não cresce)
    {
        static ImWchar sb_ranges[kSoundboardEmojiCount * 2 + 1] = {};
        if (sb_ranges[0] == 0) {
            for (size_t i = 0; i < kSoundboardEmojiCount; ++i) {
                sb_ranges[i * 2] = static_cast<ImWchar>(kSoundboardEmojiCodepoints[i]);
                sb_ranges[i * 2 + 1] = static_cast<ImWchar>(kSoundboardEmojiCodepoints[i]);
            }
        }
        const char* sym_path = "C:/Windows/Fonts/seguisym.ttf";
        if (font_regular_ && GetFileAttributesA(sym_path) != INVALID_FILE_ATTRIBUTES) {
            ImFontConfig mcfg = fcfg;
            mcfg.MergeMode = true;
            mcfg.GlyphMinAdvanceX = base_sz;
            io.Fonts->AddFontFromFileTTF(sym_path, base_sz, &mcfg, sb_ranges);
        }
    }
    MergeChatEmojiFont(fcfg, base_sz); // app_ui_extras.cpp

    const char* weight_path = (GetFileAttributesA(semi_path) != INVALID_FILE_ATTRIBUTES)
                                  ? semi_path
                                  : ((GetFileAttributesA(bold_path) != INVALID_FILE_ATTRIBUTES) ? bold_path : nullptr);
    if (weight_path) {
        font_semibold_ = io.Fonts->AddFontFromFileTTF(weight_path, semi_sz, &fcfg, kLatinExtendedRanges);
        font_title_    = io.Fonts->AddFontFromFileTTF(weight_path, title_sz, &fcfg, kLatinExtendedRanges);
        font_small_    = io.Fonts->AddFontFromFileTTF(weight_path, small_sz, &fcfg, kLatinExtendedRanges);
    } else {
        font_semibold_ = font_regular_;
        font_title_    = font_regular_;
        font_small_    = font_regular_;
    }

    // Código nas mensagens: largura fixa, para as colunas alinharem. Um pouco menor que o texto, que é como aparece
    static const ImWchar kMonoRanges[] = {0x0020, 0x00FF, 0};
    const char* mono_path = "C:\\Windows\\Fonts\\consola.ttf";
    font_mono_ = GetFileAttributesA(mono_path) != INVALID_FILE_ATTRIBUTES
                     ? io.Fonts->AddFontFromFileTTF(mono_path, std::round(14.0f * dpi_scale_), &fcfg, kMonoRanges)
                     : nullptr;

    // Depois de desenhar as letras no atlas, os arquivos das fontes não servem para mais nada: só a de emoji tem
    // 12 MB, e todos ficavam na memória até o app fechar. Trocar a escala passa por aqui de novo e os relê.
    io.Fonts->Build();
    io.Fonts->ClearInputData();

    ImGuiStyle& st = ImGui::GetStyle();
    st = ImGuiStyle(); // Reseta antes de escalar para que WM_DPICHANGED / mudanças de ui_scale sejam 100% idempotentes
    st.WindowPadding = ImVec2(16.0f, 14.0f);
    st.FramePadding = ImVec2(11.0f, 7.0f);
    st.ItemSpacing = ImVec2(10.0f, 8.0f);
    st.ItemInnerSpacing = ImVec2(8.0f, 6.0f); // respiro entre a caixinha de marcar e o texto
    st.ScrollbarSize = 9.0f;
    st.WindowRounding = 12.0f;
    st.ChildRounding = 0.0f;
    st.FrameRounding = 8.0f;
    st.PopupRounding = 10.0f;
    st.GrabRounding = 8.0f;
    st.ScrollbarRounding = 6.0f;
    st.WindowBorderSize = 1.0f;
    st.ChildBorderSize = 1.0f;
    st.PopupBorderSize = 1.0f;
    st.FrameBorderSize = 1.0f;
    st.ScaleAllSizes(dpi_scale_);

    int theme_id = core_ ? core_->Config().ui_theme : 0;
    ApplyThemeColors(theme_id);
}

void AppUI::RefreshDevicesAndMonitors() {
    cap_devices_ = AudioEngine::EnumerateDevices(true);
    ren_devices_ = AudioEngine::EnumerateDevices(false);
    monitors_ = ScreenCapture::EnumerateMonitors();
}

void AppUI::OpenSettings() {
    RefreshDevicesAndMonitors(); // só as Configurações mostram os aparelhos: o app não espera por eles para abrir
    open_settings_modal_ = true;
}

void AppUI::OpenShareModal() {
    // Só os monitores: listar os dispositivos de áudio (duas vezes, como era) travava a janela por um instante à toa
    monitors_ = ScreenCapture::EnumerateMonitors();
    draft_stream_ = core_->Config().stream;
    show_share_advanced_ = false;
    modal_ignore_outside_until_ms_ = NowSteadyMs() + 200;
    open_share_modal_ = true;
}

std::string AppUI::TruncateToWidth(const std::string& text, float max_px) {
    if (max_px <= 16.0f || text.empty()) return {};
    if (ImGui::CalcTextSize(text.c_str()).x <= max_px) return text;
    const float ell_w = ImGui::CalcTextSize("...").x;
    // Busca binária nas fronteiras de caractere UTF-8 (acento nunca é partido). Antes tirava um caractere por
    // vez e medido de novo: uma mensagem de 2000 bytes custava milhares de medições por quadro.
    std::vector<size_t> cuts; // posições em bytes onde dá para cortar
    cuts.reserve(text.size());
    for (size_t i = 1; i < text.size(); ++i) {
        if ((static_cast<unsigned char>(text[i]) & 0xC0) != 0x80) cuts.push_back(i);
    }
    const char* base = text.c_str();
    size_t lo = 0, hi = cuts.size(); // cuts[0..lo) cabem; procura o maior que ainda cabe
    while (lo < hi) {
        const size_t mid = (lo + hi) / 2;
        if (ImGui::CalcTextSize(base, base + cuts[mid]).x + ell_w <= max_px) lo = mid + 1;
        else hi = mid;
    }
    if (lo == 0) return "...";
    return text.substr(0, cuts[lo - 1]) + "...";
}

ImU32 AppUI::RgbToImU32(uint32_t rgb, uint8_t alpha) {
    return IM_COL32((rgb >> 16) & 0xFF, (rgb >> 8) & 0xFF, rgb & 0xFF, alpha);
}

ImVec4 AppUI::RgbToImVec4(uint32_t rgb, float alpha) {
    return ImVec4(static_cast<float>((rgb >> 16) & 0xFF) / 255.0f,
                  static_cast<float>((rgb >> 8) & 0xFF) / 255.0f,
                  static_cast<float>(rgb & 0xFF) / 255.0f, alpha);
}

std::string AppUI::InitialsOf(const std::string& name) { return NameInitials(name); }

std::string AppUI::FormatTimeHHMM(int64_t epoch_ms) {
    std::time_t tt = static_cast<std::time_t>(epoch_ms / 1000);
    std::tm local_tm{};
    localtime_s(&local_tm, &tt);
    char buf[16];
    std::snprintf(buf, sizeof(buf), "%02d:%02d", local_tm.tm_hour, local_tm.tm_min);
    return buf;
}

std::string AppUI::FormatDateDayLabel(int64_t epoch_ms, int64_t today_day_key, int64_t yesterday_day_key) {
    int64_t day_key = LocalDayKey(epoch_ms);
    if (day_key == today_day_key) return "Hoje";
    if (day_key == yesterday_day_key) return "Ontem";
    std::time_t tt = static_cast<std::time_t>(epoch_ms / 1000);
    std::tm lt{};
    localtime_s(&lt, &tt);
    char buf[24];
    std::snprintf(buf, sizeof(buf), "%02d/%02d/%04d", lt.tm_mday, lt.tm_mon + 1, lt.tm_year + 1900);
    return buf;
}

void AppUI::RenderToast(const ImGuiViewport* vp) {
    if (toast_text_.empty()) return;
    uint32_t now = NowSteadyMs();
    if (now >= toast_until_ms_) return;

    uint32_t rem = toast_until_ms_ - now;
    float alpha = (rem < kToastFadeMs) ? (static_cast<float>(rem) / static_cast<float>(kToastFadeMs)) : 1.0f;
    uint8_t a255 = static_cast<uint8_t>(std::clamp(alpha, 0.0f, 1.0f) * 255.0f);

    ImU32 stripe = kColBlurple;
    if (toast_kind_ == ToastKind::Success) stripe = kColGreen;
    else if (toast_kind_ == ToastKind::Error) stripe = kColRed;
    stripe = (stripe & 0x00FFFFFFu) | (static_cast<ImU32>(a255) << 24);

    ImDrawList* dl = ImGui::GetForegroundDrawList();
    if (font_semibold_) ImGui::PushFont(font_semibold_);
    float pad_l = S(18.0f);
    float pad_r = S(16.0f);
    float pad_y = S(10.0f);
    // Avisos longos (erros do servidor, nomes de arquivo grandes) quebram em linhas em vez de vazar da janela
    const float max_text_w = std::max(S(160.0f), std::min(S(560.0f), vp->WorkSize.x - S(40.0f)) - pad_l - pad_r);
    ImVec2 ts = ImGui::CalcTextSize(toast_text_.c_str(), nullptr, false, max_text_w);
    float bw = ts.x + pad_l + pad_r;
    float bh = ts.y + pad_y * 2.0f;
    ImVec2 b0(std::round(vp->WorkPos.x + (vp->WorkSize.x - bw) * 0.5f),
              std::round(vp->WorkPos.y + S(16.0f)));
    ImVec2 b1(b0.x + bw, b0.y + bh);

    if (alpha > 0.35f) DrawSoftShadow(dl, b0, b1, S(10.0f), dpi_scale_ * alpha);
    dl->AddRectFilled(b0, b1, WithAlpha(kColCardBg, static_cast<uint8_t>(alpha * 250.0f)), S(10.0f));
    dl->AddRectFilled(ImVec2(b0.x + S(3.0f), b0.y + S(6.0f)), ImVec2(b0.x + S(7.0f), b1.y - S(6.0f)), stripe, S(2.0f));
    dl->AddRect(b0, b1, WithAlpha(kColBorderElev, a255), S(10.0f), 0, 1.0f);
    dl->AddText(ImGui::GetFont(), ImGui::GetFontSize(), ImVec2(b0.x + pad_l, b0.y + pad_y),
                WithAlpha(kColTextPrimary, a255), toast_text_.c_str(), nullptr, max_text_w);
    if (font_semibold_) ImGui::PopFont();
}

void AppUI::RenderImageLightbox() {
    if (open_lightbox_) {
        ImGui::OpenPopup("##ImageLightbox");
        open_lightbox_ = false;
    }

    const ImGuiViewport* vp = ImGui::GetMainViewport();
    const float max_w = std::max(S(360.0f), vp->WorkSize.x * 0.84f);
    const float max_h = std::max(S(280.0f), vp->WorkSize.y * 0.84f);
    ImGui::SetNextWindowPos(vp->GetCenter(), ImGuiCond_Always, ImVec2(0.5f, 0.5f));
    ImGui::SetNextWindowSizeConstraints(ImVec2(S(320.0f), S(240.0f)), ImVec2(max_w, max_h));

    ImGuiWindowFlags fl = ImGuiWindowFlags_NoTitleBar | ImGuiWindowFlags_NoMove |
                          ImGuiWindowFlags_NoResize | ImGuiWindowFlags_AlwaysAutoResize |
                          ImGuiWindowFlags_NoSavedSettings;
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(S(14.0f), S(14.0f)));
    ImGui::PushStyleVar(ImGuiStyleVar_WindowRounding, S(12.0f));
    ImGui::PushStyleColor(ImGuiCol_PopupBg, ImGui::ColorConvertU32ToFloat4(kColCardBg));
    ImGui::PushStyleColor(ImGuiCol_Border, ImGui::ColorConvertU32ToFloat4(kColBorderElev));

    if (ImGui::BeginPopupModal("##ImageLightbox", nullptr, fl)) {
        ImVec2 wp = ImGui::GetWindowPos();
        ImVec2 ws = ImGui::GetWindowSize();
        DrawSoftShadow(ImGui::GetBackgroundDrawList(), wp, ImVec2(wp.x + ws.x, wp.y + ws.y), S(12.0f), dpi_scale_);

        uint32_t iw = 0, ih = 0;
        ID3D11ShaderResourceView* srv = ResolveChatPreviewSrv(lightbox_att_.thumb_hash, NowSteadyMs(), &iw, &ih, true);
        if (srv && iw > 0 && ih > 0) {
            float avail_w = max_w - S(32.0f);
            float avail_h = max_h - S(84.0f);
            float sc = std::min({ avail_w / static_cast<float>(iw), avail_h / static_cast<float>(ih), 2.0f });
            float dw = std::max(S(120.0f), static_cast<float>(iw) * sc);
            float dh = std::max(S(80.0f), static_cast<float>(ih) * sc);
            ImGui::Image(reinterpret_cast<ImTextureID>(srv), ImVec2(dw, dh));
        } else {
            ImGui::TextColored(ImGui::ColorConvertU32ToFloat4(kColTextMuted), "Carregando pré-visualização...");
        }

        ImGui::Dummy(ImVec2(0, S(8.0f)));
        // Nome comprido cortado: a janela tem largura máxima e os botões Baixar/Fechar ficavam fora dela
        const std::string lb_label = TruncateToWidth(
            lightbox_att_.filename + "  (" + FormatHumanBytes(lightbox_att_.size_bytes) + ")",
            max_w - S(28.0f) - S(128.0f) - S(86.0f) - S(24.0f) - S(16.0f));
        ImGui::TextColored(ImGui::ColorConvertU32ToFloat4(kColTextPrimary), "%s", lb_label.c_str());
        if (ImGui::IsItemHovered() && lb_label.size() >= 3 && lb_label.compare(lb_label.size() - 3, 3, "...") == 0) {
            icons::ShowItemTooltip(lightbox_att_.filename.c_str());
        }
        ImGui::SameLine(0, S(16.0f));
        PushPrimaryBtnStyle();
        if (ImGui::Button("Baixar original", ImVec2(S(128.0f), S(30.0f)))) {
            core_->DownloadChatFile(lightbox_att_);
            ShowToast("Baixando " + lightbox_att_.filename + "...", ToastKind::Info);
        }
        if (ImGui::IsItemHovered()) ImGui::SetMouseCursor(ImGuiMouseCursor_Hand);
        PopPrimaryBtnStyle();
        ImGui::SameLine(0, S(8.0f));
        if (ImGui::Button("Fechar", ImVec2(S(86.0f), S(30.0f)))) {
            ImGui::CloseCurrentPopup();
        }
        if (ImGui::IsItemHovered()) ImGui::SetMouseCursor(ImGuiMouseCursor_Hand);

        bool clicked_outside = !ImGui::IsWindowAppearing() &&
                               ImGui::IsMouseClicked(ImGuiMouseButton_Left) &&
                               !ImGui::IsWindowHovered(ImGuiHoveredFlags_AnyWindow | ImGuiHoveredFlags_AllowWhenBlockedByPopup);
        if (clicked_outside || ImGui::IsKeyPressed(ImGuiKey_Escape)) {
            ImGui::CloseCurrentPopup();
        }
        ImGui::EndPopup();
    }
    ImGui::PopStyleColor(2);
    ImGui::PopStyleVar(2);
}

std::string AppUI::VirtualKeyName(int vk) {
    if (vk <= 0) return "Nenhuma";
    if (vk == VK_MBUTTON) return "Mouse Meio";
    if (vk == VK_XBUTTON1) return "Mouse 4";
    if (vk == VK_XBUTTON2) return "Mouse 5";
    if (vk >= VK_F1 && vk <= VK_F24) return "F" + std::to_string(vk - VK_F1 + 1);
    if (vk == VK_SPACE) return "Espaço";
    if (vk == VK_TAB) return "Tab";
    if (vk == VK_BACK) return "Backspace";
    if (vk == VK_DELETE) return "Delete";
    if (vk == VK_INSERT) return "Insert";
    if (vk == VK_HOME) return "Home";
    if (vk == VK_END) return "End";
    if (vk == VK_PRIOR) return "Page Up";
    if (vk == VK_NEXT) return "Page Down";
    if (vk == VK_CAPITAL) return "Caps Lock";
    // A captura de atalho pega primeiro o código genérico (VK_SHIFT etc.), que vale para os dois lados:
    // chamar ele de "Esq" fazia quem escolheu o Shift direito achar que o atalho ficou errado
    if (vk == VK_CONTROL) return "Ctrl";
    if (vk == VK_SHIFT) return "Shift";
    if (vk == VK_MENU) return "Alt";
    if (vk == VK_LCONTROL) return "Ctrl Esq";
    if (vk == VK_RCONTROL) return "Ctrl Dir";
    if (vk == VK_LSHIFT) return "Shift Esq";
    if (vk == VK_RSHIFT) return "Shift Dir";
    if (vk == VK_LMENU) return "Alt Esq";
    if (vk == VK_RMENU) return "Alt Dir";
    if (vk == VK_PAUSE) return "Pause";
    if (vk == VK_SCROLL) return "Scroll Lock";
    if (vk == VK_NUMLOCK) return "Num Lock";

    UINT sc = MapVirtualKeyW(static_cast<UINT>(vk), MAPVK_VK_TO_VSC);
    bool extended = (vk == VK_UP || vk == VK_DOWN || vk == VK_LEFT || vk == VK_RIGHT ||
                     vk == VK_DIVIDE || vk == VK_RCONTROL || vk == VK_RMENU);
    LONG lp = static_cast<LONG>(sc << 16) | (extended ? (1L << 24) : 0L);
    wchar_t wname[64]{};
    int wlen = GetKeyNameTextW(lp, wname, 64);
    if (wlen > 0) {
        int u8len = WideCharToMultiByte(CP_UTF8, 0, wname, wlen, nullptr, 0, nullptr, nullptr);
        if (u8len > 0) {
            std::string out(static_cast<size_t>(u8len), '\0');
            WideCharToMultiByte(CP_UTF8, 0, wname, wlen, out.data(), u8len, nullptr, nullptr);
            return out;
        }
    }
    char hex[16];
    std::snprintf(hex, sizeof(hex), "0x%02X", vk);
    return hex;
}

bool AppUI::AssignHotkeyUnique(int& slot, int vk) {
    auto& cfg = core_->Config();
    int& ptt = cfg.audio.ptt_virtual_key;
    // Com apertar para falar ligado, cada toque na tecla do rádio também alternaria o mudo/ensurdecer/sair da call
    if (&slot != &ptt && cfg.audio.dsp.use_push_to_talk && vk == ptt) {
        ShowToast(VirtualKeyName(vk) + " já é a tecla de apertar para falar. Escolha outra.", ToastKind::Error, 3200);
        return false;
    }
    struct NamedSlot { int* vk; const char* name; };
    NamedSlot others[3] = {
        { &cfg.hotkey_mute_vk, "Silenciar microfone" },
        { &cfg.hotkey_deafen_vk, "Ensurdecer áudio" },
        { &cfg.hotkey_leave_call_vk, "Sair da call" },
    };
    std::string moved_from;
    for (auto& o : others) {
        if (o.vk != &slot && *o.vk == vk) {
            *o.vk = 0;
            moved_from = o.name;
        }
    }
    // Som do soundboard na mesma tecla tocaria junto com o mudo/ensurdecer: o atalho do som sai
    std::string sb_label;
    for (const auto& h : core_->ExtrasSnapshot().sb_hotkeys) {
        if (h.vk == vk) { sb_label = h.label; break; }
    }
    if (!sb_label.empty()) {
        core_->UpdateExtras([vk](ExtrasConfig& e) {
            e.sb_hotkeys.erase(std::remove_if(e.sb_hotkeys.begin(), e.sb_hotkeys.end(),
                                              [vk](const SoundboardHotkey& h) { return h.vk == vk; }),
                               e.sb_hotkeys.end());
        });
        moved_from = "som " + sb_label;
    }
    slot = vk;
    if (!moved_from.empty()) {
        ShowToast(VirtualKeyName(vk) + " saiu do atalho \"" + moved_from + "\": cada tecla faz uma coisa só.",
                  ToastKind::Info, 3200);
    }
    return true;
}

std::string AppUI::FormatCallDuration(uint32_t elapsed_ms) {
    uint32_t total_sec = elapsed_ms / 1000u;
    uint32_t hrs = total_sec / 3600u;
    uint32_t mins = (total_sec % 3600u) / 60u;
    uint32_t secs = total_sec % 60u;
    char buf[24];
    if (hrs > 0) std::snprintf(buf, sizeof(buf), "%02u:%02u:%02u", hrs, mins, secs);
    else std::snprintf(buf, sizeof(buf), "%02u:%02u", mins, secs);
    return buf;
}

bool AppUI::PollReadyUpdate() {
    // Atualização pronta: troca o exe, abre a versão nova e fecha esta (roda até com a janela escondida na bandeja)
    if (!core_) return false;
    std::string ready_exe;
    if (core_->TakeReadyUpdate(ready_exe)) {
        std::string err;
        if (InstallUpdateAndRelaunch(ready_exe, err)) {
            PostMessageW(hwnd_, WM_ENDSESSION, TRUE, 0);
            return true;
        }
        core_->ReportUpdateInstallFailure(err);
    }
    return false;
}

void AppUI::RenderUpdateCard(const ClientSnapshot& snap, const ImGuiViewport* vp) {
    if (PollReadyUpdate()) return;
    if (!snap.update_available) return;

    if (snap.update_required) {
        // Atualização obrigatória: cobre o app inteiro até terminar (o servidor não deixa entrar com a versão antiga)
        ImGui::SetNextWindowPos(vp->WorkPos);
        ImGui::SetNextWindowSize(vp->WorkSize);
        ImGui::PushStyleColor(ImGuiCol_WindowBg, ImGui::ColorConvertU32ToFloat4(WithAlpha(kColCardBg, 250)));
        ImGui::PushStyleVar(ImGuiStyleVar_WindowBorderSize, 0.0f);
        const ImGuiWindowFlags ffl = ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_NoMove | ImGuiWindowFlags_NoSavedSettings;
        if (ImGui::Begin("##GabcordUpdateRequired", nullptr, ffl)) {
            ImGui::SetWindowFocus();
            const float bw = std::min(S(420.0f), vp->WorkSize.x - S(40.0f));
            ImGui::SetCursorPos(ImVec2((vp->WorkSize.x - bw) * 0.5f, vp->WorkSize.y * 0.36f));
            ImGui::BeginGroup();
            if (font_title_) ImGui::PushFont(font_title_);
            ImGui::TextColored(ImGui::ColorConvertU32ToFloat4(kColTextPrimary), "Atualizando o GABCORD");
            if (font_title_) ImGui::PopFont();
            ImGui::PushStyleColor(ImGuiCol_Text, ImGui::ColorConvertU32ToFloat4(kColTextMuted));
            ImGui::PushTextWrapPos(ImGui::GetCursorPosX() + bw);
            ImGui::Text("Versão %s -> %s. O app reabre sozinho quando terminar.", kGabcordVersion, snap.update_version.c_str());
            if (!snap.update_notes.empty()) ImGui::TextUnformatted(snap.update_notes.c_str());
            ImGui::PopTextWrapPos();
            ImGui::PopStyleColor();
            ImGui::Dummy(ImVec2(0, S(8.0f)));
            if (snap.update_state == 3) {
                ImGui::PushStyleColor(ImGuiCol_Text, ImGui::ColorConvertU32ToFloat4(kColRed));
                ImGui::PushTextWrapPos(ImGui::GetCursorPosX() + bw);
                ImGui::TextUnformatted(snap.update_error.empty() ? "Falha ao baixar a atualização." : snap.update_error.c_str());
                ImGui::PopTextWrapPos();
                ImGui::PopStyleColor();
                // Estilo primário completo: só com a cor base, o botão ficava cinza ao passar o mouse
                PushPrimaryBtnStyle();
                if (ImGui::Button("Tentar de novo", ImVec2(S(150.0f), S(32.0f)))) core_->StartAppUpdate();
                PopPrimaryBtnStyle();
                ImGui::SameLine();
                if (ImGui::Button("Baixar pelo site", ImVec2(S(140.0f), S(32.0f)))) {
                    OpenExternalUrl("https://github.com/Gabrieldcz/GABCORD/releases/latest");
                }
            } else {
                char lbl[48];
                std::snprintf(lbl, sizeof(lbl), snap.update_state == 2 ? "Instalando..." : "Baixando... %d%%", snap.update_progress);
                ImGui::PushStyleColor(ImGuiCol_PlotHistogram, ImGui::ColorConvertU32ToFloat4(kColBlurple));
                ImGui::ProgressBar(static_cast<float>(snap.update_progress) / 100.0f, ImVec2(bw, S(24.0f)), lbl);
                ImGui::PopStyleColor();
            }
            ImGui::EndGroup();
        }
        ImGui::End();
        ImGui::PopStyleVar();
        ImGui::PopStyleColor();
        return;
    }

    const float w = S(340.0f);
    // Acima da barra de escrever: no canto de baixo o aviso tapava os botões de áudio e de enviar até ser fechado
    ImGui::SetNextWindowPos(ImVec2(vp->WorkPos.x + vp->WorkSize.x - w - S(18.0f), vp->WorkPos.y + vp->WorkSize.y - S(88.0f)),
                            ImGuiCond_Always, ImVec2(0.0f, 1.0f));
    ImGui::SetNextWindowSize(ImVec2(w, 0.0f));
    ImGui::PushStyleColor(ImGuiCol_WindowBg, ImGui::ColorConvertU32ToFloat4(kColCardBg));
    ImGui::PushStyleColor(ImGuiCol_Border, ImGui::ColorConvertU32ToFloat4(kColBorderElev));
    ImGui::PushStyleVar(ImGuiStyleVar_WindowRounding, S(10.0f));
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(S(16.0f), S(14.0f)));
    ImGui::PushStyleVar(ImGuiStyleVar_WindowBorderSize, 1.0f);
    const ImGuiWindowFlags fl = ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_NoMove | ImGuiWindowFlags_NoSavedSettings |
                                ImGuiWindowFlags_AlwaysAutoResize | ImGuiWindowFlags_NoFocusOnAppearing;
    if (ImGui::Begin("##GabcordUpdateCard", nullptr, fl)) {
        if (font_semibold_) ImGui::PushFont(font_semibold_);
        ImGui::TextColored(ImGui::ColorConvertU32ToFloat4(kColTextPrimary), "Nova versão do GABCORD: %s", snap.update_version.c_str());
        if (font_semibold_) ImGui::PopFont();
        ImGui::PushStyleColor(ImGuiCol_Text, ImGui::ColorConvertU32ToFloat4(kColTextMuted));
        ImGui::PushTextWrapPos(ImGui::GetCursorPosX() + w - S(32.0f));
        if (!snap.update_notes.empty()) ImGui::TextUnformatted(snap.update_notes.c_str());
        ImGui::Text("Você está na %s. O app se atualiza e reabre sozinho.", kGabcordVersion);
        if (snap.update_state == 3 && !snap.update_error.empty()) {
            ImGui::PushStyleColor(ImGuiCol_Text, ImGui::ColorConvertU32ToFloat4(kColRed));
            ImGui::TextUnformatted(snap.update_error.c_str());
            ImGui::PopStyleColor();
        }
        ImGui::PopTextWrapPos();
        ImGui::PopStyleColor();
        ImGui::Dummy(ImVec2(0, S(4.0f)));

        if (snap.update_state == 1 || snap.update_state == 2) {
            char lbl[48];
            std::snprintf(lbl, sizeof(lbl), snap.update_state == 2 ? "Instalando..." : "Baixando... %d%%", snap.update_progress);
            ImGui::PushStyleColor(ImGuiCol_PlotHistogram, ImGui::ColorConvertU32ToFloat4(kColBlurple));
            ImGui::ProgressBar(static_cast<float>(snap.update_progress) / 100.0f, ImVec2(-1.0f, S(22.0f)), lbl);
            ImGui::PopStyleColor();
        } else {
            PushPrimaryBtnStyle();
            ImGui::PushStyleVar(ImGuiStyleVar_FrameRounding, S(6.0f));
            if (ImGui::Button(snap.update_state == 3 ? "Tentar de novo" : "Atualizar agora", ImVec2(S(150.0f), S(32.0f)))) {
                core_->StartAppUpdate();
            }
            ImGui::PopStyleVar();
            PopPrimaryBtnStyle();
            ImGui::SameLine();
            if (snap.update_state == 3) {
                if (ImGui::Button("Baixar pelo site", ImVec2(S(140.0f), S(32.0f)))) {
                    OpenExternalUrl("https://github.com/Gabrieldcz/GABCORD/releases/latest");
                }
            } else if (ImGui::Button("Depois", ImVec2(S(90.0f), S(32.0f)))) {
                core_->DismissAppUpdate();
            }
        }
    }
    ImGui::End();
    ImGui::PopStyleVar(3);
    ImGui::PopStyleColor(2);
}

bool AppUI::BeginMenuPopup(const char* id, int kind, float min_w) {
    // Os painéis usam padding zero; sem isto o menu herdaria o zero e o texto ficaria colado/cortado nas bordas
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(S(10.0f), S(10.0f)));
    ImGui::PushStyleVar(ImGuiStyleVar_PopupRounding, S(10.0f));
    ImGui::PushStyleVar(ImGuiStyleVar_PopupBorderSize, 1.0f);
    ImGui::PushStyleColor(ImGuiCol_PopupBg, ImGui::ColorConvertU32ToFloat4(kColCardBg));
    ImGui::PushStyleColor(ImGuiCol_Border, ImGui::ColorConvertU32ToFloat4(kColBorderElev));
    const ImGuiViewport* vp = ImGui::GetMainViewport();
    ImGui::SetNextWindowSizeConstraints(ImVec2(S(min_w), 0.0f),
                                        ImVec2(std::max(S(min_w), vp->WorkSize.x - S(24.0f)), vp->WorkSize.y - S(24.0f)));
    const ImGuiWindowFlags fl = ImGuiWindowFlags_NoSavedSettings;
    bool open = false;
    if (kind == 0) open = ImGui::BeginPopupContextItem(id);
    else if (kind == 1) open = ImGui::BeginPopupContextWindow(id);
    else open = ImGui::BeginPopup(id, fl);
    ImGui::PopStyleColor(2);
    ImGui::PopStyleVar(3);
    if (open) {
        ImVec2 wp = ImGui::GetWindowPos();
        ImVec2 ws = ImGui::GetWindowSize();
        DrawSoftShadow(ImGui::GetBackgroundDrawList(), wp, ImVec2(wp.x + ws.x, wp.y + ws.y), S(10.0f), dpi_scale_);
    }
    return open;
}

void AppUI::RenderAssignRoleMenu(const GuildInfo& guild, const ClientSnapshot& snap, const PeerInfo& peer) {
    if (font_semibold_) ImGui::PushFont(font_semibold_);
    ImGui::TextColored(ImGui::ColorConvertU32ToFloat4(kColTextPrimary), "Cargos de %s", peer.username.c_str());
    if (font_semibold_) ImGui::PopFont();
    ImGui::Separator();

    auto member_roles = GetMemberRolesSorted(guild, peer.account_id);
    const int32_t my_pos = GetHighestRolePosition(guild, snap.self_account.account_id, snap.self_account.is_app_owner);
    std::vector<const RoleInfo*> list;
    for (const auto& r : guild.roles) if (!r.is_default) list.push_back(&r);
    std::sort(list.begin(), list.end(), [](const RoleInfo* a, const RoleInfo* b) { return a->position > b->position; });

    if (list.empty()) {
        ImGui::TextColored(ImGui::ColorConvertU32ToFloat4(kColTextMuted), "Nenhum cargo criado ainda.");
    }
    ImDrawList* dl = ImGui::GetWindowDrawList();
    const float row_w = ImGui::GetContentRegionAvail().x;
    const float row_h = S(32.0f);
    for (const RoleInfo* r : list) {
        bool has_r = false;
        for (const RoleInfo* mr : member_roles) if (mr->id == r->id) { has_r = true; break; }
        const bool allowed = snap.self_account.is_app_owner || r->position < my_pos;
        ImGui::PushID(static_cast<int>(r->id));
        ImVec2 p = ImGui::GetCursorScreenPos();
        ImGui::BeginDisabled(!allowed);
        const bool clicked = ImGui::InvisibleButton("##role_row", ImVec2(row_w, row_h));
        const bool hov = ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled);
        ImGui::EndDisabled();
        if (hov && allowed) ImGui::SetMouseCursor(ImGuiMouseCursor_Hand);
        if (hov && allowed) dl->AddRectFilled(p, ImVec2(p.x + row_w, p.y + row_h), kColHoverRow, S(6.0f));
        const ImU32 txt = allowed ? kColTextPrimary : kColTextMuted;
        dl->AddCircleFilled(ImVec2(p.x + S(14.0f), p.y + row_h * 0.5f), S(5.5f), RgbToImU32(r->color));
        std::string nm = TruncateToWidth(r->name, row_w - S(70.0f));
        dl->AddText(ImVec2(p.x + S(28.0f), std::round(p.y + (row_h - ImGui::GetTextLineHeight()) * 0.5f)), txt, nm.c_str());
        // Caixinha de marcação à direita
        const float bx = S(18.0f);
        ImVec2 b0(p.x + row_w - bx - S(8.0f), p.y + (row_h - bx) * 0.5f);
        ImVec2 b1(b0.x + bx, b0.y + bx);
        if (has_r) {
            dl->AddRectFilled(b0, b1, kColBlurple, S(4.0f));
            dl->AddLine(ImVec2(b0.x + bx * 0.24f, b0.y + bx * 0.52f), ImVec2(b0.x + bx * 0.43f, b0.y + bx * 0.72f),
                        IM_COL32(255, 255, 255, 255), S(2.0f));
            dl->AddLine(ImVec2(b0.x + bx * 0.43f, b0.y + bx * 0.72f), ImVec2(b0.x + bx * 0.78f, b0.y + bx * 0.30f),
                        IM_COL32(255, 255, 255, 255), S(2.0f));
        } else {
            dl->AddRect(b0, b1, allowed ? kColTextSecondary : kColBorderPane, S(4.0f), 0, 1.5f);
        }
        if (!allowed && hov) icons::ShowItemTooltip("Só quem tem um cargo acima deste pode atribuí-lo.");
        if (clicked && allowed) core_->AssignRole(guild.id, peer.account_id, r->id, !has_r);
        ImGui::PopID();
    }
    ImGui::Separator();
    if (ImGui::Selectable("Gerenciar cargos do servidor...", false, 0, ImVec2(0, S(26.0f)))) {
        open_roles_modal_ = true;
        ImGui::CloseCurrentPopup();
    }
}

void AppUI::OpenExternalUrl(const std::string& url) {
    if (url.empty()) return;
    if (url.rfind("https://", 0) != 0 && url.rfind("http://", 0) != 0) return;
    if (!AllowExternalLaunch(url)) return; // testes: nunca abre o navegador de verdade
    int wn = MultiByteToWideChar(CP_UTF8, 0, url.data(), static_cast<int>(url.size()), nullptr, 0);
    if (wn <= 0) return;
    std::wstring wurl(static_cast<size_t>(wn), L'\0');
    MultiByteToWideChar(CP_UTF8, 0, url.data(), static_cast<int>(url.size()), wurl.data(), wn);
    ShellExecuteW(nullptr, L"open", wurl.c_str(), nullptr, nullptr, SW_SHOWNORMAL);
}

void AppUI::DrawSignalBars(ImDrawList* dl, ImVec2 origin, float height, uint32_t rtt_ms, uint8_t loss_pct) const {
    int bars = 4;
    ImU32 col = kColGreen;
    if (loss_pct >= 8u || rtt_ms >= 220u) { bars = 1; col = kColRed; }
    else if (loss_pct >= 3u || rtt_ms >= 130u) { bars = 2; col = kColAmber; }
    else if (rtt_ms >= 70u) { bars = 3; col = kColGreen; }
    const float bw = S(3.0f);
    const float bgap = S(2.0f);
    for (int i = 0; i < 4; ++i) {
        float bh = height * (0.35f + 0.216f * static_cast<float>(i));
        float x0 = origin.x + static_cast<float>(i) * (bw + bgap);
        float y1 = origin.y + height;
        float y0 = y1 - bh;
        dl->AddRectFilled(ImVec2(x0, y0), ImVec2(x0 + bw, y1),
                          (i < bars) ? col : WithAlpha(kColBorderElev, 165), S(1.2f));
    }
}

void AppUI::EnsureValidSelections(const ClientSnapshot& snap) {
    if (snap.conn_state != ConnectionState::Connected || snap.guilds.empty()) {
        selected_guild_id_ = 0;
        selected_text_channel_id_ = 0;
        viewing_voice_stage_ = false;
        return;
    }

    if (!pending_select_guild_name_.empty()) {
        for (const auto& item : snap.guilds) {
            if (item.name == pending_select_guild_name_) {
                selected_guild_id_ = item.id;
                core_->SetLastSelectedGuild(item.id);
                pending_select_guild_name_.clear();
                break;
            }
        }
    }

    if (auto_open_invite_on_connect_) {
        auto_open_invite_on_connect_ = false;
        open_invite_modal_ = true;
    }

    const GuildInfo* g = nullptr;
    for (const auto& item : snap.guilds) {
        if (item.id == selected_guild_id_) { g = &item; break; }
    }
    if (!g) {
        // Restaura a última guild vista (ou o nome do servidor hospedado pelo usuário) antes de cair para guilds[0]
        const uint64_t saved_gid = core_->Config().last_selected_guild_id;
        if (saved_gid != 0) {
            for (const auto& item : snap.guilds) {
                if (item.id == saved_gid) { g = &item; break; }
            }
        }
        if (!g && snap.connected_is_local && !core_->Config().host_server_name.empty()) {
            for (const auto& item : snap.guilds) {
                if (item.name == core_->Config().host_server_name) { g = &item; break; }
            }
        }
        if (!g) g = &snap.guilds[0];
        selected_guild_id_ = g->id;
    }

    bool text_ok = false;
    for (const auto& ch : g->channels) {
        if (ch.id == selected_text_channel_id_ && ch.type == ChannelType::Text) { text_ok = true; break; }
    }
    if (!text_ok) {
        selected_text_channel_id_ = 0;
        for (const auto& ch : g->channels) {
            if (ch.type == ChannelType::Text) {
                selected_text_channel_id_ = ch.id;
                core_->RequestHistory(g->id, ch.id);
                break;
            }
        }
    }

    if (!viewing_voice_stage_ && selected_text_channel_id_ != 0) {
        core_->ConsumeHasUnread(selected_text_channel_id_);
    }
}

bool AppUI::AnyoneSpeaking(const ClientSnapshot& snap) const {
    if (core_->Audio().IsLocalSpeaking() || snap.speaking_while_muted) return true;
    if (snap.active_voice_channel_id == 0) return false;
    for (const auto& p : snap.peers) {
        if (p.voice_channel_id == snap.active_voice_channel_id &&
            (p.speaking || core_->Audio().IsPeerSpeaking(p.id))) return true;
    }
    return false;
}

void AppUI::AskRedrawIn(uint32_t ms) {
    const uint32_t due = NowSteadyMs() + ms;
    if (!redraw_asked_ || static_cast<int32_t>(due - redraw_due_ms_) < 0) redraw_due_ms_ = due;
    redraw_asked_ = true;
}

uint32_t AppUI::MsUntilRedrawDue() const {
    if (!redraw_asked_) return 0xFFFFFFFFu;
    const int32_t left = static_cast<int32_t>(redraw_due_ms_ - NowSteadyMs());
    return left > 0 ? static_cast<uint32_t>(left) : 0u;
}

bool AppUI::WantsFluidMotion() const {
    // Botão apertado em cima de alguma coisa: slider, barra de rolagem, seleção de texto (que rola sozinha na borda)
    return fluid_anim_ || text_sel_drag_ || (ImGui::GetIO().MouseDown[0] && ImGui::IsAnyItemActive());
}

bool AppUI::HasUndrawnChange() const {
    if (!core_) return false;
    const std::shared_ptr<const ClientSnapshot> snap = core_->GetSnapshotPtr();
    return snap != drawn_snap_ || AnyoneSpeaking(*snap) != drawn_speaking_;
}

void AppUI::Render() {
    if (!core_) return;
    core_->TickUi();

    // Sincroniza o congelamento de GIF em modo econômico e atualiza sozinho as listas de dispositivos de áudio no hot-plug USB/Bluetooth
    // Com o jogo aberto e o GABCORD na frente, tudo volta ao normal: GIF anda, sombras e anel de quem fala aparecem
    const bool em_uso = hwnd_ && GetForegroundWindow() == hwnd_;
    if (hwnd_ && !em_uso) {
        // Saiu do app gravando um atalho: sem isto, a primeira letra digitada na outra janela virava o atalho
        capturing_ptt_key_ = capturing_mute_key_ = capturing_deafen_key_ = capturing_leave_key_ = false;
        sb_capture_key_.clear();
    }
    modo_leve_ui_ = core_->ModoLeveAtivo(em_uso);
    media_cache_.SetFreezeAnimations(modo_leve_ui_);
    g_sem_sombras = modo_leve_ui_;
    media_cache_.BeginFrame();
    if (core_->Config().ui_theme != applied_theme_) {
        ApplyThemeColors(core_->Config().ui_theme);
    }
    if (std::fabs(core_->Config().ui_scale - applied_ui_scale_) > 0.005f) {
        pending_font_rebuild_ = true;
    }
    if (hwnd_ && GetForegroundWindow() != hwnd_) media_cache_.SetFreezeAnimations(true); // GIF para com a pessoa em outra janela
    media_cache_.DropIdleChatPreviews(20000);
    media_cache_.Pump();
    // A foto que não estava no disco é pedida ao servidor e só era tentada de novo 2 s depois, mesmo chegando em 0,1 s
    if (const uint32_t n = core_->MediaArrivals(); n != media_arrivals_seen_) {
        media_arrivals_seen_ = n;
        media_cache_.RetryNow();
    }
    icons::BeginFrameTooltips(dpi_scale_, WithAlpha(kColRailBg, 248), kColBorderElev, kColCardBg, kColSidebarBg);
    const uint32_t topo_ver = core_->Audio().DeviceTopologyVersion();
    if (topo_ver != last_audio_topo_ver_) {
        last_audio_topo_ver_ = topo_ver;
        if (settings_was_open_) {
            cap_devices_ = AudioEngine::EnumerateDevices(true);
            ren_devices_ = AudioEngine::EnumerateDevices(false);
        }
    }

    if (VoiceNoteCache::Playable vn; voice_notes_.TakePlayable(vn)) {
        if (!vn.ok || !core_->Audio().PlayVoiceNote(vn.id, std::move(vn.audio.pcm_48k_mono), vn.audio.duration_ms, vn.start)) {
            ShowToast("Não consegui tocar este áudio.", ToastKind::Error, 2600);
        }
    }

    // Um de cada vez, com tempo de ler: dois avisos juntos (vários arquivos que falharam) e só o último aparecia.
    // Enquanto houver aviso na tela o app desenha sem parar, então a fila anda sozinha
    const uint32_t now_note = NowSteadyMs();
    if (std::string note; now_note >= toast_hold_until_ms_ && core_->PopNotification(note)) {
        ShowToast(note, 3200);
        toast_hold_until_ms_ = now_note + 1500;
    }

    std::shared_ptr<const ClientSnapshot> snap_ptr = core_->GetSnapshotPtr();
    const ClientSnapshot& snap = *snap_ptr;
    if (core_->Audio().IsVoiceNoteRecording()) {
        if (!snap.authenticated) core_->Audio().CancelVoiceNoteRecording(); // saiu da conta: o microfone continuava aberto
        else if (core_->Audio().GetVoiceNoteRecordingMs() >= kVoiceNoteMaxDurationMs - 250u) FinishVoiceNote(); // em qualquer tela
    }

    VideoTelemetry telem = core_->GetVideoTelemetry();
    EnsureValidSelections(snap);
    UpdateViewedChannel();

    // Entrou outra conta neste PC (saiu pelo botão ou a sessão expirou): o que estava meio escrito é da anterior
    if (const std::string& owner = core_->Config().profile_uuid; owner != drafts_owner_) {
        if (!drafts_owner_.empty()) {
            chat_drafts_.clear();
            buf_chat_input_[0] = buf_edit_msg_[0] = '\0';
            replying_to_msg_id_ = editing_msg_id_ = 0;
        }
        drafts_owner_ = owner;
    }

    // A call acabou sem passar pelo botão de desligar (expulso, queda da conexão, entrou pelo celular):
    // sai do palco vazio e da tela cheia em vez de deixar a barra de controles de uma call que não existe
    if (last_active_voice_channel_id_ != 0 && snap.active_voice_channel_id == 0) {
        viewing_voice_stage_ = false;
        stream_theatre_mode_ = false;
        camera_focus_active_ = false;
    }
    last_active_voice_channel_id_ = snap.active_voice_channel_id;

    // Atalhos de teclado globais práticos quando autenticado e sem nenhum campo de texto em foco
    if (snap.authenticated) {
        const ImGuiIO& io = ImGui::GetIO();
        if (io.KeyCtrl && ImGui::IsKeyPressed(ImGuiKey_K, false)) {
            open_quick_switcher_ = true;
            focus_quick_switcher_ = true;
            buf_quick_switch_[0] = '\0';
        }
        if (io.KeyCtrl && ImGui::IsKeyPressed(ImGuiKey_F, false) && !viewing_friends_ && !viewing_voice_stage_) {
            show_chat_search_ = true;
            focus_chat_search_ = true;
        }
        if (!io.WantTextInput && !ImGui::IsPopupOpen("", ImGuiPopupFlags_AnyPopupId) &&
            ImGui::IsKeyPressed(ImGuiKey_F, false) &&
            viewing_voice_stage_ && (snap.watching_streamer_id != 0 || snap.local_preview)) {
            stream_theatre_mode_ = !stream_theatre_mode_;
        } else if (stream_theatre_mode_ && !io.WantTextInput && ImGui::IsKeyPressed(ImGuiKey_Escape, false) &&
                   !ImGui::IsPopupOpen("", ImGuiPopupFlags_AnyPopupId | ImGuiPopupFlags_AnyPopupLevel)) {
            stream_theatre_mode_ = false; // Esc sai da tela cheia, como em todo player de vídeo
        }
        // Na call: os atalhos que a mão já conhece do Discord, sem precisar configurar nada
        if (snap.active_voice_channel_id != 0 && io.KeyCtrl && io.KeyShift && !io.KeyAlt) {
            if (ImGui::IsKeyPressed(ImGuiKey_M, false)) core_->SetMuted(!core_->IsMuted());
            if (ImGui::IsKeyPressed(ImGuiKey_D, false)) core_->SetDeafened(!core_->IsDeafened());
        }
        HandleExtraShortcuts(snap); // app_ui_extras.cpp
    }

    const uint32_t cur_stream_key =
        (snap.watching_streamer_id != 0) ? snap.watching_streamer_id
        : (snap.local_preview ? (snap.self_peer_id ? snap.self_peer_id : 0xFFFFFFFFu) : 0u);
    if (cur_stream_key != last_rendered_stream_key_) {
        nv12_renderer_.Clear();
        if (cur_stream_key == 0) {
            stream_theatre_mode_ = false;
        }
        last_rendered_stream_key_ = cur_stream_key;
    }

    // A transmissão só aparece no palco da call (ou na tela cheia). Lendo o chat ou em Amigos ninguém vê o vídeo
    const bool stream_on_screen = cur_stream_key != 0 &&
                                  (stream_theatre_mode_ || (viewing_voice_stage_ && !viewing_friends_));
    core_->SetStreamVideoVisible(stream_on_screen);
    static DecodedNv12Frame new_frame; // fica entre quadros: os buffers vão e voltam do decodificador por troca
    if (core_->ConsumeLatestVideoFrame(new_frame) && stream_on_screen) {
        if (new_frame.gpu_shared) { // o quadro não saiu da placa de vídeo
            const bool ok = nv12_renderer_.ConvertShared(new_frame.gpu_shared, new_frame.gpu_gen, new_frame.width, new_frame.height);
            // Um quadro de um anel que acabou de ser refeito não abre: só falhas seguidas desligam (antes uma bastava,
            // e depois de reiniciar a placa ou trocar o tamanho da transmissão tudo seguia pela CPU até fechar o app)
            if (shared_frame_failures_.OnResult(ok)) {
                shared_frame_failures_ = {};
                core_->SetGpuFrameSharing(false); // esta placa não lê: os próximos quadros vêm pela CPU
                AppendAppLog("[Video] Quadro direto da placa recusado (" + nv12_renderer_.LastError() + "); seguindo pela CPU.");
            }
        } else {
            nv12_renderer_.UploadAndConvert(new_frame.y_plane.data(), new_frame.y_stride,
                                            new_frame.uv_plane.data(), new_frame.uv_stride,
                                            new_frame.width, new_frame.height);
        }
    }

    wants_high_fps_ = stream_on_screen;

    // Câmeras da call: a grade fica no palco da call (fora da tela cheia do stream). Fora dele nada é recebido nem decodificado.
    core_->SetFriendsViewOpen(viewing_friends_);
    const bool cam_grid_visible = viewing_voice_stage_ && !viewing_friends_ && snap.active_voice_channel_id != 0 &&
                                  !(stream_theatre_mode_ && (snap.watching_streamer_id != 0 || snap.local_preview));
    core_->SetCameraGridVisible(cam_grid_visible);
    UpdateCameraTextures(snap, cam_grid_visible);
    bool any_camera_on_screen = camera_test_open_;
    if (cam_grid_visible) {
        any_camera_on_screen = any_camera_on_screen || snap.local_camera_on;
        for (const auto& p : snap.peers) {
            if (p.camera_on && p.voice_channel_id == snap.active_voice_channel_id) { any_camera_on_screen = true; break; }
        }
    }
    const uint32_t now_anim_ms = NowSteadyMs();
    const bool any_speaking = AnyoneSpeaking(snap);
    drawn_snap_ = snap_ptr;
    drawn_speaking_ = any_speaking;
    bool any_typing = false;
    if (selected_text_channel_id_ != 0) {
        auto tit = snap.typing_users.find(selected_text_channel_id_);
        if (tit != snap.typing_users.end() && !tit->second.empty()) any_typing = true;
    }
    wants_active_anim_ = (any_speaking && !modo_leve_ui_) || // no modo leve o anel de quem fala fica parado
                         any_camera_on_screen ||
                         any_typing ||
                         any_rail_animating_ ||
                         core_->Audio().IsVoiceNoteRecording() ||
                         core_->Audio().GetVoiceNotePlaybackState().playing ||
                         (now_anim_ms < toast_until_ms_ && toast_until_ms_ - now_anim_ms <= kToastFadeMs) ||
                         (snap.conn_state == ConnectionState::Connecting) ||
                         // Só o medidor do microfone e a captura de atalho mudam sozinhos (a câmera já entrou acima);
                         // as outras abas das configurações redesenhavam a janela inteira sem parar
                         (settings_was_open_ && (settings_section_ == 0 || settings_section_ == 4 || capturing_ptt_key_ ||
                                                 capturing_mute_key_ || capturing_deafen_key_ || capturing_leave_key_));
    fluid_anim_ = any_rail_animating_ || (now_anim_ms < toast_until_ms_ && toast_until_ms_ - now_anim_ms <= kToastFadeMs);
    any_rail_animating_ = false;
    // Aviso na tela e "Copiado!" ficam parados até a hora de sumir: um quadro marcado em vez de redesenhar sem parar
    redraw_asked_ = false;
    if (now_anim_ms < toast_until_ms_) {
        const uint32_t rem = toast_until_ms_ - now_anim_ms;
        AskRedrawIn(rem > kToastFadeMs ? rem - kToastFadeMs : rem);
    }
    if (now_anim_ms < copied_btn_until_ms_) AskRedrawIn(copied_btn_until_ms_ - now_anim_ms);
    if (now_anim_ms < copied_code_until_ms_) AskRedrawIn(copied_code_until_ms_ - now_anim_ms);
    if (now_anim_ms < toast_hold_until_ms_) AskRedrawIn(toast_hold_until_ms_ - now_anim_ms); // pode haver outro aviso na fila

    const GuildInfo* active_guild = nullptr;
    if (snap.conn_state == ConnectionState::Connected) {
        for (const auto& g : snap.guilds) {
            if (g.id == selected_guild_id_) { active_guild = &g; break; }
        }
    }

    const ImGuiViewport* vp = ImGui::GetMainViewport();
    ImGui::SetNextWindowPos(vp->WorkPos);
    ImGui::SetNextWindowSize(vp->WorkSize);

    ImGuiWindowFlags root_flags = ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_NoMove |
                                  ImGuiWindowFlags_NoResize | ImGuiWindowFlags_NoSavedSettings |
                                  ImGuiWindowFlags_NoBringToFrontOnFocus |
                                  ImGuiWindowFlags_NoBackground; // o laço já limpou a janela com esta mesma cor

    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(0, 0));
    ImGui::PushStyleVar(ImGuiStyleVar_WindowRounding, 0.0f);
    ImGui::PushStyleVar(ImGuiStyleVar_WindowBorderSize, 0.0f);
    ImGui::Begin("##GabcordRoot", nullptr, root_flags);
    ImGui::PopStyleVar(3);

    // Tela de login em tela cheia estilo Discord quando não está logado
    if (!snap.authenticated) {
        RenderAuthScreen(snap);
        RenderToast(vp);
        RenderUpdateCard(snap, vp);
        RenderAuthConfigModal();
        icons::RenderPendingTooltip();
        AskRedrawForPending();
        ImGui::End();
        return;
    }

    const float rail_w = S(kBaseRailW);
    const float side_w = S(kBaseSidebarW);
    const float mem_base_w = S(kBaseMemberListW);

    if (stream_theatre_mode_ && (snap.watching_streamer_id != 0 || snap.local_preview)) {
        RenderVoiceStage(snap, active_guild, telem);
    } else {
        const float body_h = vp->WorkSize.y;
        const bool has_guild = (!viewing_friends_ && active_guild != nullptr);
        const float member_w = (has_guild && !viewing_voice_stage_ && show_member_list_ && vp->WorkSize.x > S(1040.0f))
                                   ? mem_base_w : 0.0f;
        const float center_w = std::max(S(360.0f), vp->WorkSize.x - rail_w - side_w - member_w);

        // Fundo das colunas pintado uma vez só, lado a lado. A do meio já tem a cor da janela, e as áreas de rolagem
        // ficam transparentes: antes janela, coluna e rolagem pintavam o mesmo lugar três vezes por quadro.
        {
            ImDrawList* bg = ImGui::GetWindowDrawList();
            const ImVec2 o = vp->WorkPos;
            const float members_x = o.x + rail_w + side_w + center_w;
            bg->AddRectFilled(o, ImVec2(o.x + rail_w, o.y + body_h), kColRailBg);
            bg->AddRectFilled(ImVec2(o.x + rail_w, o.y), ImVec2(o.x + rail_w + side_w, o.y + body_h), kColSidebarBg);
            if (member_w > 0.0f) bg->AddRectFilled(ImVec2(members_x, o.y), ImVec2(members_x + member_w, o.y + body_h), kColSidebarBg);
        }

        // 1. Barra de servidores (rolagem vertical pela roda ativada, barra de rolagem escondida para o '+' nunca ficar cortado!)
        ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(0, 0));
        ImGui::PushStyleVar(ImGuiStyleVar_ChildRounding, 0.0f);
        ImGui::PushStyleVar(ImGuiStyleVar_ScrollbarSize, 0.0f);
        ImGui::BeginChild("##Rail", ImVec2(rail_w, body_h), false);
        RenderServerRail(snap);
        ImGui::EndChild();
        ImGui::PopStyleVar(3);

        ImGui::SameLine(0, 0);

        // 2. Barra lateral esquerda
        ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(0, 0));
        ImGui::PushStyleVar(ImGuiStyleVar_ChildRounding, 0.0f);
        ImGui::BeginChild("##Sidebar", ImVec2(side_w, body_h), false, ImGuiWindowFlags_NoScrollbar);
        RenderLeftSidebar(snap, has_guild ? active_guild : nullptr);
        ImGui::EndChild();
        ImGui::PopStyleVar(2);

        ImGui::SameLine(0, 0);

        // 3. Área principal central
        ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(0, 0));
        ImGui::PushStyleVar(ImGuiStyleVar_ChildRounding, 0.0f);
        ImGui::BeginChild("##Center", ImVec2(center_w, body_h), false, ImGuiWindowFlags_NoScrollbar);
        if (viewing_friends_) {
            RenderFriendsView(snap);
        } else if (!has_guild) {
            RenderEmptyCanvas(snap);
        } else {
            RenderCenterArea(snap, active_guild);
        }
        ImGui::EndChild();
        ImGui::PopStyleVar(2);

        // 4. Lista de membros à direita
        if (member_w > 0.0f) {
            ImGui::SameLine(0, 0);
            ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(0, 0));
            ImGui::PushStyleVar(ImGuiStyleVar_ChildRounding, 0.0f);
            ImGui::BeginChild("##Members", ImVec2(member_w, body_h), false);
            RenderMemberList(snap, active_guild);
            ImGui::EndChild();
            ImGui::PopStyleVar(2);
        }

        // Divisores estruturais verticais nítidos de 1px (kColBorderPane bem visível)
        ImDrawList* fdl = ImGui::GetWindowDrawList();
        const ImVec2 p0 = vp->WorkPos;
        fdl->AddLine(ImVec2(p0.x + rail_w, p0.y), ImVec2(p0.x + rail_w, p0.y + body_h), kColBorderPane, 1.0f);
        fdl->AddLine(ImVec2(p0.x + rail_w + side_w, p0.y),
                     ImVec2(p0.x + rail_w + side_w, p0.y + body_h), kColBorderPane, 1.0f);
        if (member_w > 0.0f) {
            float mx = p0.x + rail_w + side_w + center_w;
            fdl->AddLine(ImVec2(mx, p0.y), ImVec2(mx, p0.y + body_h), kColBorderPane, 1.0f);
        }
    }

    PollSoundboardNotices();
    RenderToast(vp);
    RenderUpdateCard(snap, vp);
    RenderImageLightbox();
    RenderUserProfilePopout(snap, viewing_friends_ ? nullptr : active_guild);
    RenderCreateOrJoinModal(snap);
    RenderInviteModal(snap, active_guild);
    if (active_guild) {
        RenderCreateChannelModal(active_guild);
        RenderEditChannelModal(active_guild);
        RenderServerRolesModal(snap, active_guild);
    }
    if (snap.conn_state == ConnectionState::Connected) RenderScreenShareModal(snap);
    RenderSettingsModal(snap);
    if (camera_test_open_ && (!settings_was_open_ || settings_section_ != 4)) {
        core_->StopCameraTest(); // saiu da aba Câmera ou fechou as configurações: solta o dispositivo
        camera_test_open_ = false;
    }
    if (!settings_was_open_) cam_devices_loaded_ = false;
    RenderQuickSwitcherModal(snap);
    RenderAuthConfigModal();
    RenderConfirmModal(kConfirmRoot);
    RenderCallInviteBanner(*core_->GetSnapshotPtr());
    icons::RenderPendingTooltip();
    // GIF na tela: próximo quadro na hora em que ele muda
    if (media_cache_.NextGifChangeMs() != 0xFFFFFFFFu) AskRedrawIn(media_cache_.NextGifChangeMs());
    if (media_cache_.Busy() || voice_notes_.Busy()) AskRedrawIn(33); // foto ou áudio abrindo em segundo plano: aparece assim que ficar pronto
    AskRedrawForPending();

    ImGui::End();
}

void AppUI::RenderServerRail(const ClientSnapshot& snap) {
    ImDrawList* dl = ImGui::GetWindowDrawList();
    const float rail_w = S(kBaseRailW);
    const float sz = S(48.0f);
    const float pad_x = std::round((rail_w - sz) * 0.5f);
    const float dt = std::clamp(ImGui::GetIO().DeltaTime, 0.0f, 0.05f);

    // Ícone da marca no topo — imagem estática pura do logo (sem distorção nem tooltip no hover); o clique abre Amigos!
    ImGui::SetCursorPos(ImVec2(pad_x, S(12.0f)));
    ImVec2 hp = ImGui::GetCursorScreenPos();
    if (ImGui::InvisibleButton("##brand_friends", ImVec2(sz, sz))) {
        viewing_friends_ = true;
        viewing_voice_stage_ = false;
    }
    if (ImGui::IsItemHovered()) {
        ImGui::SetMouseCursor(ImGuiMouseCursor_Hand);
        size_t pedidos = 0;
        for (const auto& r : snap.friend_requests) if (r.incoming) ++pedidos;
        const std::string sub = pedidos == 0 ? std::string() : pedidos == 1 ? "1 pedido de amizade" : std::to_string(pedidos) + " pedidos de amizade";
        icons::ShowItemTooltip("Amigos", sub.c_str(), nullptr, 0, true);
    }
    if (viewing_friends_) {
        float ph = S(34.0f);
        dl->AddRectFilled(ImVec2(hp.x - pad_x, hp.y + (sz - ph) * 0.5f),
                          ImVec2(hp.x - pad_x + S(4.0f), hp.y + (sz + ph) * 0.5f),
                          IM_COL32(255, 255, 255, 245), S(3.0f));
    }
    if (logo_srv_) {
        dl->AddImage(reinterpret_cast<ImTextureID>(logo_srv_), hp, ImVec2(hp.x + sz, hp.y + sz));
    } else {
        dl->AddRectFilled(hp, ImVec2(hp.x + sz, hp.y + sz), kColBlurple, S(14.0f));
    }
    // Selo numérico vermelho de pedidos de amizade recebidos no canto inferior direito do logo
    size_t inc_reqs = 0;
    for (const auto& r : snap.friend_requests) if (r.incoming) inc_reqs++;
    if (inc_reqs > 0) {
        ImVec2 bc(hp.x + sz - S(3.0f), hp.y + sz - S(4.0f));
        dl->AddCircleFilled(bc, S(10.0f), kColRailBg, 20);
        dl->AddCircleFilled(bc, S(7.8f), kColLiveRed, 20);
        char nb[8];
        if (inc_reqs > 9) std::snprintf(nb, sizeof(nb), "9+");
        else std::snprintf(nb, sizeof(nb), "%zu", inc_reqs);
        if (font_small_) ImGui::PushFont(font_small_);
        ImVec2 nsz = ImGui::CalcTextSize(nb);
        dl->AddText(ImVec2(std::round(bc.x - nsz.x * 0.5f), std::round(bc.y - nsz.y * 0.5f)),
                    IM_COL32(255, 255, 255, 255), nb);
        if (font_small_) ImGui::PopFont();
    }

    // Divisor nítido
    float div_y = std::round(hp.y + sz + S(11.0f));
    dl->AddLine(ImVec2(hp.x + S(7.0f), div_y), ImVec2(hp.x + sz - S(7.0f), div_y), kColBorderPane, 2.0f);

    ImGui::SetCursorPosY(S(12.0f) + sz + S(22.0f));

    // Servidores em que entrou (transição suave de hover/ativo + transição da pílula)
    for (const auto& g : snap.guilds) {
        const bool selected = (!viewing_friends_ && g.id == selected_guild_id_);
        const bool in_voice_here = (snap.active_voice_guild_id == g.id && snap.active_voice_channel_id != 0);

        ImGui::SetCursorPosX(pad_x);
        ImVec2 p = ImGui::GetCursorScreenPos();
        ImGui::PushID(static_cast<int>(g.id));
        if (ImGui::InvisibleButton("##guild_icon", ImVec2(sz, sz))) {
            viewing_friends_ = false;
            selected_guild_id_ = g.id;
            core_->SetLastSelectedGuild(g.id);
            EnsureValidSelections(snap);
            if (selected_text_channel_id_ != 0) {
                core_->RequestHistory(g.id, selected_text_channel_id_);
            }
        }
        bool hov = ImGui::IsItemHovered();
        if (hov) ImGui::SetMouseCursor(ImGuiMouseCursor_Hand);

        float target = selected ? 1.0f : (hov ? 0.55f : 0.0f);
        float& anim = rail_anim_[g.id];
        anim += (target - anim) * std::min(1.0f, dt * 16.0f);
        if (std::fabs(target - anim) < 0.01f) anim = target;
        else any_rail_animating_ = true;

        if (anim > 0.02f) {
            float ph = S(8.0f) + anim * S(26.0f);
            dl->AddRectFilled(ImVec2(p.x - pad_x, p.y + (sz - ph) * 0.5f),
                              ImVec2(p.x - pad_x + S(4.0f), p.y + (sz + ph) * 0.5f),
                              IM_COL32(255, 255, 255, static_cast<int>(245.0f * std::min(1.0f, anim * 1.4f))), S(3.0f));
        }

        const uint32_t srv_rgb = ResolveServerColorRgb(g.accent_color);
        float rad = (sz * 0.5f) * (1.0f - anim) + S(13.0f) * anim;
        uint8_t bg_a = static_cast<uint8_t>(225.0f + 30.0f * anim);
        dl->AddRectFilled(p, ImVec2(p.x + sz, p.y + sz), RgbToImU32(srv_rgb, bg_a), rad);
        if (selected) {
            dl->AddRect(p, ImVec2(p.x + sz, p.y + sz), IM_COL32(255, 255, 255, 65), rad, 0, 1.5f);
        }

        std::string ini = InitialsOf(g.name);
        if (font_semibold_) ImGui::PushFont(font_semibold_);
        ImVec2 ts = ImGui::CalcTextSize(ini.c_str());
        dl->AddText(ImVec2(std::round(p.x + (sz - ts.x) * 0.5f), std::round(p.y + (sz - ts.y) * 0.5f)),
                    IM_COL32(255, 255, 255, 255), ini.c_str());
        if (font_semibold_) ImGui::PopFont();

        if (in_voice_here) {
            dl->AddCircleFilled(ImVec2(p.x + sz - S(4.0f), p.y + S(6.0f)), S(8.0f), kColRailBg, 20);
            dl->AddCircleFilled(ImVec2(p.x + sz - S(4.0f), p.y + S(6.0f)), S(5.5f), kColGreen, 20);
        }

        if (hov) {
            const char* sub = in_voice_here ? "Conectado em call neste servidor" : "Servidor ativo · clique direito para opções";
            icons::ShowTooltip(g.name.c_str(), sub, nullptr,
                               in_voice_here ? kColGreen : RgbToImU32(srv_rgb),
                               p, ImVec2(p.x + sz, p.y + sz), true);
        }

        if (BeginMenuPopup("##guild_ctx", 0)) {
            {
                std::vector<uint64_t> text_ids;
                bool any_unread = false;
                for (const auto& ch : g.channels) {
                    if (ch.type != ChannelType::Text) continue;
                    text_ids.push_back(ch.id);
                    any_unread = any_unread || core_->HasUnread(ch.id);
                }
                if (ImGui::MenuItem("Marcar tudo como lido", nullptr, false, any_unread)) {
                    const int n = core_->MarkChannelsRead(text_ids);
                    if (n > 0) ShowToast(n == 1 ? "1 canal marcado como lido" : std::to_string(n) + " canais marcados como lidos",
                                         ToastKind::Success, 1600);
                }
                ImGui::Separator();
            }
            if (ImGui::MenuItem("Cargos e moderação")) {
                viewing_friends_ = false;
                selected_guild_id_ = g.id;
                open_roles_modal_ = true;
            }
            if (ImGui::MenuItem("Convidar amigos")) {
                selected_guild_id_ = g.id;
                open_invite_modal_ = true;
            }
            if (ImGui::MenuItem("Copiar link de convite")) {
                std::string link = core_->BuildShareableInviteLink(g.id);
                if (!link.empty()) {
                    ImGui::SetClipboardText(link.c_str());
                    ShowToast("Link copiado!", ToastKind::Success);
                }
            }
            if (!kSingleOfficialServerMode && snap.guilds.size() > 1) {
                ImGui::Separator();
                ImGui::PushStyleColor(ImGuiCol_Text, ImGui::ColorConvertU32ToFloat4(kColRed));
                if (ImGui::MenuItem("Excluir servidor")) {
                    const uint64_t gid = g.id;
                    RequestConfirm("Excluir servidor", "Excluir o servidor \"" + g.name + "\" com todos os canais e mensagens? Não dá para desfazer.",
                                   "Excluir", [this, gid]() { core_->DeleteGuild(gid); });
                }
                ImGui::PopStyleColor();
            }
            ImGui::EndPopup();
        }

        ImGui::PopID();
        ImGui::Dummy(ImVec2(0, S(6.0f)));
    }

    // Modo de servidor oficial único 24/7: mantém a barra superlimpa com SÓ o servidor oficial
    if (kSingleOfficialServerMode) {
        if (snap.guilds.empty()) {
            ImGui::SetCursorPosX(pad_x);
            ImVec2 bp = ImGui::GetCursorScreenPos();
            if (ImGui::InvisibleButton("##official_srv_reconnect", ImVec2(sz, sz))) {
                viewing_friends_ = false;
                core_->JoinByInviteLink(kCompiledDedicatedInviteLink);
            }
            bool bhov = ImGui::IsItemHovered();
            if (bhov) ImGui::SetMouseCursor(ImGuiMouseCursor_Hand);
            const float rad = bhov ? S(13.0f) : (sz * 0.5f);
            dl->AddRectFilled(bp, ImVec2(bp.x + sz, bp.y + sz), bhov ? kColBlurple : kColCardBg, rad);
            dl->AddRect(bp, ImVec2(bp.x + sz, bp.y + sz), bhov ? IM_COL32(255, 255, 255, 90) : kColBorderElev, rad, 0, 1.3f);
            std::string ini = InitialsOf(kCompiledDedicatedServerName);
            if (font_semibold_) ImGui::PushFont(font_semibold_);
            ImVec2 ts = ImGui::CalcTextSize(ini.c_str());
            dl->AddText(ImVec2(std::round(bp.x + (sz - ts.x) * 0.5f), std::round(bp.y + (sz - ts.y) * 0.5f)),
                        IM_COL32(255, 255, 255, 255), ini.c_str());
            if (font_semibold_) ImGui::PopFont();
            if (bhov) {
                icons::ShowTooltip(kCompiledDedicatedServerName,
                                   snap.conn_state == ConnectionState::Connecting
                                       ? "Conectando ao servidor oficial 24/7..."
                                       : "Clique para reconectar ao servidor oficial 24/7",
                                   nullptr, kColBlurple, bp, ImVec2(bp.x + sz, bp.y + sz), true);
            }
        }
        ImGui::Dummy(ImVec2(0, S(14.0f)));
        return;
    }

    // Servidores salvos em 1 clique (host local próprio salvo + servidores de amigos salvos por link de convite)
    {
        auto& recent = core_->Config().recent_servers;
        std::vector<size_t> visible_bm_indices;
        for (size_t i = 0; i < recent.size(); ++i) {
            if (!snap.active_remote_link.empty() && recent[i].link == snap.active_remote_link) continue;
            bool dup_connected = false;
            InviteLinkData bmd{};
            if (DecodeInviteLink(recent[i].link, bmd) && !bmd.invite_code.empty()) {
                for (const auto& g : snap.guilds) {
                    if (g.invite_code == bmd.invite_code) { dup_connected = true; break; }
                }
            }
            if (!dup_connected) visible_bm_indices.push_back(i);
        }

        const bool show_local_shortcut = snap.has_saved_local_server && !snap.connected_is_local;
        if (show_local_shortcut || !visible_bm_indices.empty()) {
            if (!snap.guilds.empty()) {
                ImVec2 dp = ImGui::GetCursorScreenPos();
                dl->AddLine(ImVec2(dp.x + pad_x + S(9.0f), dp.y),
                            ImVec2(dp.x + pad_x + sz - S(9.0f), dp.y), kColBorderPane, 1.5f);
                ImGui::Dummy(ImVec2(0, S(8.0f)));
            }

            if (show_local_shortcut) {
                std::string lname = core_->Config().host_server_name.empty() ? "Meu Servidor" : core_->Config().host_server_name;
                ImGui::SetCursorPosX(pad_x);
                ImVec2 lp = ImGui::GetCursorScreenPos();
                if (ImGui::InvisibleButton("##saved_local_host_btn", ImVec2(sz, sz))) {
                    viewing_friends_ = false;
                    core_->ResumeSavedLocalHost(true);
                }
                bool lhov = ImGui::IsItemHovered();
                if (lhov) ImGui::SetMouseCursor(ImGuiMouseCursor_Hand);
                float lrad = lhov ? S(13.0f) : (sz * 0.5f);
                dl->AddRectFilled(lp, ImVec2(lp.x + sz, lp.y + sz),
                                  lhov ? kColBlurple : kColCardBg, lrad);
                dl->AddRect(lp, ImVec2(lp.x + sz, lp.y + sz),
                            lhov ? IM_COL32(255, 255, 255, 90) : kColBorderElev, lrad, 0, 1.2f);
                std::string ini = InitialsOf(lname);
                if (font_semibold_) ImGui::PushFont(font_semibold_);
                ImVec2 ts = ImGui::CalcTextSize(ini.c_str());
                dl->AddText(ImVec2(std::round(lp.x + (sz - ts.x) * 0.5f), std::round(lp.y + (sz - ts.y) * 0.5f)),
                            IM_COL32(255, 255, 255, 255), ini.c_str());
                if (font_semibold_) ImGui::PopFont();
                if (snap.host_running) {
                    dl->AddCircleFilled(ImVec2(lp.x + sz - S(4.0f), lp.y + sz - S(4.0f)), S(7.0f), kColRailBg, 18);
                    dl->AddCircleFilled(ImVec2(lp.x + sz - S(4.0f), lp.y + sz - S(4.0f)), S(4.6f), kColGreen, 18);
                }
                if (lhov) {
                    icons::ShowTooltip(lname.c_str(),
                                       snap.host_running ? "Seu servidor local ativo · clique para abrir"
                                                         : "Seu servidor salvo · clique para iniciar",
                                       nullptr, snap.host_running ? kColGreen : kColBlurple,
                                       lp, ImVec2(lp.x + sz, lp.y + sz), true);
                }
                ImGui::Dummy(ImVec2(0, S(6.0f)));
            }

            std::string remove_bm_link;
            std::string toggle_pin_link;
            for (size_t idx : visible_bm_indices) {
                const auto& bm = recent[idx];
                InviteLinkData bmd{};
                bool has_code = DecodeInviteLink(bm.link, bmd) && !bmd.invite_code.empty();
                bool is_srv_online = has_code && (snap.online_saved_codes.count(bmd.invite_code) > 0);

                ImGui::PushID(static_cast<int>(idx) + 88000);
                ImGui::SetCursorPosX(pad_x);
                ImVec2 bp = ImGui::GetCursorScreenPos();
                if (ImGui::InvisibleButton("##saved_rem_srv", ImVec2(sz, sz))) {
                    viewing_friends_ = false;
                    core_->JoinByInviteLink(bm.link);
                }
                bool bhov = ImGui::IsItemHovered();
                if (bhov) ImGui::SetMouseCursor(ImGuiMouseCursor_Hand);
                const uint32_t bm_rgb = ResolveServerColorRgb(bm.accent_color);
                float brad = bhov ? S(13.0f) : (sz * 0.5f);
                dl->AddRectFilled(bp, ImVec2(bp.x + sz, bp.y + sz),
                                  bhov ? RgbToImU32(bm_rgb, 255) : kColCardBg, brad);
                dl->AddRect(bp, ImVec2(bp.x + sz, bp.y + sz),
                            bhov ? IM_COL32(255, 255, 255, 90)
                                 : (is_srv_online ? RgbToImU32(bm_rgb, 210) : kColBorderPane),
                            brad, 0, is_srv_online ? 1.5f : 1.1f);
                std::string ini = InitialsOf(bm.name);
                if (font_semibold_) ImGui::PushFont(font_semibold_);
                ImVec2 ts = ImGui::CalcTextSize(ini.c_str());
                dl->AddText(ImVec2(std::round(bp.x + (sz - ts.x) * 0.5f), std::round(bp.y + (sz - ts.y) * 0.5f)),
                            bhov ? IM_COL32(255, 255, 255, 255) : (is_srv_online ? kColTextPrimary : kColTextMuted),
                            ini.c_str());
                if (font_semibold_) ImGui::PopFont();

                // Selo indicador de online/offline ao vivo no canto inferior direito
                ImVec2 dot_c(bp.x + sz - S(4.0f), bp.y + sz - S(4.0f));
                dl->AddCircleFilled(dot_c, S(6.8f), kColRailBg, 18);
                if (is_srv_online) {
                    dl->AddCircleFilled(dot_c, S(4.5f), kColGreen, 18);
                } else {
                    dl->AddCircleFilled(dot_c, S(4.5f), IM_COL32(95, 104, 124, 220), 18);
                    dl->AddCircleFilled(dot_c, S(2.1f), kColRailBg, 14);
                }
                // Bolinha dourada discreta no canto superior esquerdo para servidores fixados
                if (bm.pinned) {
                    ImVec2 pin_c(bp.x + S(5.0f), bp.y + S(5.0f));
                    dl->AddCircleFilled(pin_c, S(5.0f), kColRailBg, 16);
                    dl->AddCircleFilled(pin_c, S(3.2f), kColGold, 16);
                }

                if (bhov) {
                    icons::ShowTooltip(bm.name.c_str(),
                                       is_srv_online ? "Servidor 24/7 disponível · clique para entrar"
                                                     : "Aguardando sincronização · clique para conectar",
                                       nullptr,
                                       is_srv_online ? kColGreen : IM_COL32(128, 136, 154, 255),
                                       bp, ImVec2(bp.x + sz, bp.y + sz), true);
                }
                if (BeginMenuPopup("##saved_rem_ctx", 0)) {
                    if (ImGui::MenuItem("Conectar agora")) {
                        viewing_friends_ = false;
                        core_->JoinByInviteLink(bm.link);
                    }
                    if (ImGui::MenuItem(bm.pinned ? "Desafixar do topo" : "Fixar no topo")) {
                        toggle_pin_link = bm.link;
                    }
                    if (ImGui::MenuItem("Copiar link de convite")) {
                        ImGui::SetClipboardText(bm.link.c_str());
                        ShowToast("Link copiado!", ToastKind::Success, 1800);
                    }
                    ImGui::Separator();
                    ImGui::PushStyleColor(ImGuiCol_Text, ImGui::ColorConvertU32ToFloat4(kColRed));
                    if (ImGui::MenuItem("Remover dos salvos")) {
                        remove_bm_link = bm.link;
                    }
                    ImGui::PopStyleColor();
                    ImGui::EndPopup();
                }
                ImGui::PopID();
                ImGui::Dummy(ImVec2(0, S(6.0f)));
            }
            if (!toggle_pin_link.empty()) {
                {
                    auto ck = core_->LockConfig(); // a lista de servidores também é lida pelas threads de fundo
                    core_->Config().TogglePinServer(toggle_pin_link);
                }
                core_->SaveConfig();
            }
            if (!remove_bm_link.empty()) {
                {
                    auto ck = core_->LockConfig();
                    core_->Config().RemoveSavedServer(remove_bm_link);
                }
                core_->SaveConfig();
            }
        }
    }

    // Botão '+' verde (sempre alcançável pela rolagem vertical da barra)
    ImGui::SetCursorPosX(pad_x);
    ImVec2 ap = ImGui::GetCursorScreenPos();
    if (ImGui::InvisibleButton("##add_server_btn", ImVec2(sz, sz))) {
        buf_new_server_name_[0] = '\0';
        buf_join_link_[0] = '\0';
        create_join_tab_ = 0;
        open_create_join_modal_ = true;
    }
    bool ahov = ImGui::IsItemHovered();
    if (ahov) ImGui::SetMouseCursor(ImGuiMouseCursor_Hand);
    dl->AddRectFilled(ap, ImVec2(ap.x + sz, ap.y + sz),
                      ahov ? kColGreen : kColCardBg,
                      ahov ? S(13.0f) : (sz * 0.5f));
    dl->AddRect(ap, ImVec2(ap.x + sz, ap.y + sz),
                ahov ? kColGreenHov : kColBorderPane,
                ahov ? S(13.0f) : (sz * 0.5f), 0, 1.0f);
    icons::DrawPlus(dl, ImVec2(ap.x + sz * 0.5f, ap.y + sz * 0.5f), S(20.0f),
                    ahov ? IM_COL32(255, 255, 255, 255) : kColGreen);
    if (ahov) {
        icons::ShowTooltip("Adicionar servidor", "Criar um servidor próprio ou entrar com link de convite",
                           nullptr, kColGreen, ap, ImVec2(ap.x + sz, ap.y + sz), true);
    }
    ImGui::Dummy(ImVec2(0, S(14.0f)));
}

void AppUI::RenderLeftSidebar(const ClientSnapshot& snap, const GuildInfo* active_guild) {
    const float side_w = S(kBaseSidebarW);
    const float hdr_h = active_guild ? S(68.0f) : S(kBaseHeaderH);
    const float sidebar_h = ImGui::GetWindowHeight();
    const bool in_call = (snap.active_voice_channel_id != 0);
    const bool muted_alert = in_call && snap.speaking_while_muted;
    const float dock_h = (in_call ? S(146.0f) : S(68.0f)) + (muted_alert ? S(40.0f) : 0.0f);
    const float list_h = std::max(S(60.0f), sidebar_h - hdr_h - dock_h - S(20.0f));

    // Cabeçalho rico com banner do servidor (com camada de cor de destaque e contagem ao vivo de online/em call)
    ImGui::SetCursorPos(ImVec2(0, 0));
    ImGui::BeginChild("##SideHdr", ImVec2(side_w, hdr_h), false, ImGuiWindowFlags_NoScrollbar);
    ImDrawList* hdl = ImGui::GetWindowDrawList();
    ImVec2 hp = ImGui::GetWindowPos();

    if (active_guild) {
        // Camada sutil de destaque no topo + barra de 3px sincronizada com o tema ativo / cor do servidor (1 quad na GPU, zero custo de CPU)
        const uint32_t hdr_rgb = ResolveServerColorRgb(active_guild->accent_color);
        ImU32 top_wash = RgbToImU32(hdr_rgb, 56);
        ImU32 bot_wash = RgbToImU32(hdr_rgb, 6);
        hdl->AddRectFilledMultiColor(hp, ImVec2(hp.x + side_w, hp.y + hdr_h), top_wash, top_wash, bot_wash, bot_wash);
        hdl->AddRectFilled(hp, ImVec2(hp.x + side_w, hp.y + S(3.0f)), RgbToImU32(hdr_rgb, 235));
        hdl->AddLine(ImVec2(hp.x, hp.y + hdr_h - 1.0f), ImVec2(hp.x + side_w, hp.y + hdr_h - 1.0f), kColBorderPane, 1.0f);

        bool can_roles = GuildMemberHasPermission(*active_guild, snap.self_account.account_id,
                                                  snap.self_account.is_app_owner, Perm_ManageRoles) ||
                         GuildMemberHasPermission(*active_guild, snap.self_account.account_id,
                                                  snap.self_account.is_app_owner, Perm_BanMembers);
        const float hdr_bsz = S(34.0f);
        const float btn_reserve = can_roles ? S(92.0f) : S(54.0f);

        if (font_semibold_) ImGui::PushFont(font_semibold_);
        std::string gname = TruncateToWidth(active_guild->name, side_w - btn_reserve - S(18.0f));
        hdl->AddText(ImVec2(hp.x + S(16.0f), hp.y + S(13.0f)), kColTextPrimary, gname.c_str());
        if (font_semibold_) ImGui::PopFont();

        // Linha de estatísticas ao vivo do servidor (online / total / em voz)
        size_t srv_online = 0; // por pessoa: PC + celular da mesma conta contam uma vez só
        size_t srv_in_voice = 0;
        std::unordered_set<uint64_t> seen_ids;
        for (const auto& p : snap.peers) {
            if (p.voice_channel_id != 0) ++srv_in_voice;
            if (p.account_id == 0 || seen_ids.insert(p.account_id).second) ++srv_online;
        }
        size_t srv_total = srv_online;
        for (const auto& m : active_guild->members) {
            if (m.account_id != 0 && seen_ids.count(m.account_id) == 0) ++srv_total;
        }
        char pulse_buf[80];
        if (srv_in_voice > 0) {
            std::snprintf(pulse_buf, sizeof(pulse_buf), "%zu online · %zu em call", srv_online, srv_in_voice);
        } else {
            std::snprintf(pulse_buf, sizeof(pulse_buf), "%zu online · %zu membros", srv_online, srv_total);
        }
        if (font_small_) ImGui::PushFont(font_small_);
        float sub_y = hp.y + S(38.0f);
        float lh = ImGui::GetTextLineHeight();
        hdl->AddCircleFilled(ImVec2(hp.x + S(20.0f), sub_y + lh * 0.5f), S(3.8f), kColGreen, 14);
        std::string p_trunc = TruncateToWidth(pulse_buf, side_w - btn_reserve - S(32.0f));
        hdl->AddText(ImVec2(hp.x + S(30.0f), sub_y),
                     srv_in_voice > 0 ? kColGreen : kColTextSecondary, p_trunc.c_str());
        if (font_small_) ImGui::PopFont();

        const float hby = std::round((hdr_h - hdr_bsz) * 0.5f);
        if (can_roles) {
            ImGui::SetCursorPos(ImVec2(side_w - S(82.0f), hby));
            if (icons::IconButton("##hdr_roles", ImVec2(hdr_bsz, hdr_bsz), WithAlpha(kColCardInnerBg, 195), kColHoverRow,
                                  [this](ImDrawList* d, ImVec2 c, bool h) {
                                      icons::DrawGear(d, c, S(18.5f), h ? kColTextPrimary : kColTextSecondary);
                                  }, "Cargos e moderação", S(8.0f), kColBorderPane)) {
                open_roles_modal_ = true;
            }
        }

        ImGui::SetCursorPos(ImVec2(side_w - S(42.0f), hby));
        if (icons::IconButton("##hdr_inv", ImVec2(hdr_bsz, hdr_bsz), WithAlpha(kColCardInnerBg, 195), kColHoverRow,
                              [this](ImDrawList* d, ImVec2 c, bool h) {
                                  icons::DrawLink(d, c, S(18.5f), h ? kColTextPrimary : kColTextSecondary);
                              }, "Convidar amigos", S(8.0f), kColBorderPane)) {
            open_invite_modal_ = true;
        }
    } else {
        hdl->AddLine(ImVec2(hp.x, hp.y + hdr_h - 1.0f), ImVec2(hp.x + side_w, hp.y + hdr_h - 1.0f), kColBorderPane, 1.0f);
        if (font_semibold_) ImGui::PushFont(font_semibold_);
        float ty = std::round((hdr_h - ImGui::GetTextLineHeight()) * 0.5f);
        hdl->AddText(ImVec2(hp.x + S(16.0f), hp.y + ty), kColTextPrimary, "GABCORD");
        if (font_semibold_) ImGui::PopFont();
    }
    ImGui::EndChild();

    // Lista principal de canais
    ImGui::SetCursorPos(ImVec2(0, hdr_h));
    ImGui::BeginChild("##SideList", ImVec2(side_w, list_h), false);
    ImDrawList* ldl = ImGui::GetWindowDrawList();
    const float list_avail_w = ImGui::GetContentRegionAvail().x;

    // Pílula de busca interativa do seletor rápido (Ctrl+K) no topo da barra lateral
    {
        ImGui::SetCursorPos(ImVec2(S(10.0f), S(10.0f)));
        ImVec2 qp = ImGui::GetCursorScreenPos();
        ImVec2 qsz(list_avail_w - S(20.0f), S(36.0f));
        if (ImGui::InvisibleButton("##side_quick_k", qsz)) {
            buf_quick_switch_[0] = '\0';
            open_quick_switcher_ = true;
        }
        bool qhov = ImGui::IsItemHovered();
        if (qhov) ImGui::SetMouseCursor(ImGuiMouseCursor_Hand);
        ldl->AddRectFilled(qp, ImVec2(qp.x + qsz.x, qp.y + qsz.y), qhov ? kColHoverRow : kColInputBg, S(8.0f));
        ldl->AddRect(qp, ImVec2(qp.x + qsz.x, qp.y + qsz.y), qhov ? kColBorderElev : kColInputBorder, S(8.0f), 0, 1.0f);
        icons::DrawSearch(ldl, ImVec2(qp.x + S(17.0f), qp.y + qsz.y * 0.5f), S(15.0f),
                          qhov ? kColTextPrimary : kColTextMuted);
        if (font_small_) ImGui::PushFont(font_small_);
        float qty = std::round((qsz.y - ImGui::GetTextLineHeight()) * 0.5f);
        ldl->AddText(ImVec2(qp.x + S(33.0f), qp.y + qty), qhov ? kColTextPrimary : kColTextMuted, "Ir rápido...");
        const char* kcap = "Ctrl+K";
        ImVec2 ks = ImGui::CalcTextSize(kcap);
        float kw = ks.x + S(12.0f);
        float kh = ks.y + S(4.0f);
        ImVec2 kp0(qp.x + qsz.x - kw - S(7.0f), qp.y + std::round((qsz.y - kh) * 0.5f));
        ldl->AddRectFilled(kp0, ImVec2(kp0.x + kw, kp0.y + kh), kColCardBg, S(5.0f));
        ldl->AddRect(kp0, ImVec2(kp0.x + kw, kp0.y + kh), kColBorderPane, S(5.0f), 0, 1.0f);
        ldl->AddText(ImVec2(kp0.x + S(6.0f), kp0.y + S(2.0f)), kColTextMuted, kcap);
        if (font_small_) ImGui::PopFont();
        ImGui::Dummy(ImVec2(0, S(4.0f)));
    }

    if (!active_guild) {
        // Entrada rápida para Amigos
        ImGui::SetCursorPosX(S(10.0f));
        ImVec2 fp = ImGui::GetCursorScreenPos();
        ImVec2 fsz(list_avail_w - S(20.0f), S(42.0f));
        if (ImGui::InvisibleButton("##side_friends_btn", fsz)) {
            viewing_friends_ = true;
        }
        bool fhov = ImGui::IsItemHovered();
        if (fhov) ImGui::SetMouseCursor(ImGuiMouseCursor_Hand);
        if (viewing_friends_) {
            ldl->AddRectFilled(fp, ImVec2(fp.x + fsz.x, fp.y + fsz.y), kColActiveRow, S(8.0f));
            ldl->AddRectFilled(ImVec2(fp.x, fp.y + S(8.0f)), ImVec2(fp.x + S(3.5f), fp.y + fsz.y - S(8.0f)),
                               kColBlurple, S(2.0f));
        } else if (fhov) {
            ldl->AddRectFilled(fp, ImVec2(fp.x + fsz.x, fp.y + fsz.y), kColHoverRow, S(8.0f));
        }
        icons::DrawUsers(ldl, ImVec2(fp.x + S(22.0f), fp.y + fsz.y * 0.5f), S(19.0f),
                         (viewing_friends_ || fhov) ? kColTextPrimary : kColTextSecondary);
        if (font_semibold_) ImGui::PushFont(font_semibold_);
        ldl->AddText(ImVec2(fp.x + S(42.0f), std::round(fp.y + (fsz.y - ImGui::GetTextLineHeight()) * 0.5f)),
                     (viewing_friends_ || fhov) ? kColTextPrimary : kColTextSecondary, "Amigos");
        if (font_semibold_) ImGui::PopFont();

        if (kSingleOfficialServerMode) {
            ImGui::Dummy(ImVec2(0, S(12.0f)));
            ImGui::SetCursorPosX(S(14.0f));
            if (font_small_) ImGui::PushFont(font_small_);
            ImGui::TextColored(ImGui::ColorConvertU32ToFloat4(kColTextMuted), "SERVIDOR OFICIAL");
            if (font_small_) ImGui::PopFont();
            ImGui::Dummy(ImVec2(0, S(4.0f)));

            const float row_h = S(42.0f);
            ImGui::SetCursorPosX(S(10.0f));
            ImVec2 rp = ImGui::GetCursorScreenPos();
            ImVec2 rsz(list_avail_w - S(20.0f), row_h);
            if (ImGui::InvisibleButton("##official_srv_row", rsz)) {
                viewing_friends_ = false;
                if (snap.conn_state != ConnectionState::Connected) {
                    core_->JoinByInviteLink(kCompiledDedicatedInviteLink);
                }
            }
            bool hov = ImGui::IsItemHovered();
            if (hov) ImGui::SetMouseCursor(ImGuiMouseCursor_Hand);
            if (hov) ldl->AddRectFilled(rp, ImVec2(rp.x + rsz.x, rp.y + rsz.y), kColHoverRow, S(8.0f));
            const std::string sname = (!snap.guilds.empty() && !snap.guilds[0].name.empty())
                                          ? snap.guilds[0].name : std::string(kCompiledDedicatedServerName);
            const uint32_t srgb = (!snap.guilds.empty()) ? ResolveServerColorRgb(snap.guilds[0].accent_color) : 0x5865F2u;
            ldl->AddCircleFilled(ImVec2(rp.x + S(20.0f), rp.y + row_h * 0.5f), S(13.0f), RgbToImU32(srgb), 24);
            std::string ini = InitialsOf(sname);
            if (font_small_) ImGui::PushFont(font_small_);
            ImVec2 isz = ImGui::CalcTextSize(ini.c_str());
            ldl->AddText(ImVec2(std::round(rp.x + S(20.0f) - isz.x * 0.5f), std::round(rp.y + row_h * 0.5f - isz.y * 0.5f)),
                         IM_COL32(255, 255, 255, 255), ini.c_str());
            if (font_small_) ImGui::PopFont();
            std::string rn = TruncateToWidth(sname, rsz.x - S(50.0f));
            float ty = std::round((row_h - ImGui::GetTextLineHeight()) * 0.5f);
            ldl->AddText(ImVec2(rp.x + S(40.0f), rp.y + ty), hov ? kColTextPrimary : kColTextSecondary, rn.c_str());
        } else {
        auto& recent = core_->Config().recent_servers;
        if (!recent.empty()) {
            ImGui::Dummy(ImVec2(0, S(12.0f)));
            ImGui::SetCursorPosX(S(14.0f));
            if (font_small_) ImGui::PushFont(font_small_);
            ImGui::TextColored(ImGui::ColorConvertU32ToFloat4(kColTextMuted), "SERVIDORES SALVOS");
            if (font_small_) ImGui::PopFont();
            ImGui::Dummy(ImVec2(0, S(4.0f)));

            const float row_h = S(42.0f);
            int remove_idx = -1;
            for (size_t i = 0; i < recent.size(); ++i) {
                ImGui::PushID(static_cast<int>(i) + 300);
                ImGui::SetCursorPosX(S(10.0f));
                ImVec2 rp = ImGui::GetCursorScreenPos();
                ImVec2 rsz(list_avail_w - S(20.0f), row_h);
                if (ImGui::InvisibleButton("##rec_srv", rsz)) {
                    if (core_->JoinByInviteLink(recent[i].link)) {
                        viewing_friends_ = false;
                        ShowToast("Entrando em " + recent[i].name + "...", ToastKind::Info);
                    }
                }
                bool hov = ImGui::IsItemHovered();
                if (hov) ImGui::SetMouseCursor(ImGuiMouseCursor_Hand);
                if (hov) ldl->AddRectFilled(rp, ImVec2(rp.x + rsz.x, rp.y + rsz.y), kColHoverRow, S(8.0f));
                if (BeginMenuPopup("##rec_ctx", 0)) {
                    if (ImGui::MenuItem("Remover dos salvos")) remove_idx = static_cast<int>(i);
                    ImGui::EndPopup();
                }
                ldl->AddCircleFilled(ImVec2(rp.x + S(20.0f), rp.y + row_h * 0.5f), S(13.0f),
                                     RgbToImU32(ResolveServerColorRgb(recent[i].accent_color)), 24);
                std::string ini = InitialsOf(recent[i].name);
                if (font_small_) ImGui::PushFont(font_small_);
                ImVec2 isz = ImGui::CalcTextSize(ini.c_str());
                ldl->AddText(ImVec2(std::round(rp.x + S(20.0f) - isz.x * 0.5f), std::round(rp.y + row_h * 0.5f - isz.y * 0.5f)),
                             IM_COL32(255, 255, 255, 255), ini.c_str());
                if (font_small_) ImGui::PopFont();
                std::string rn = TruncateToWidth(recent[i].name, rsz.x - S(50.0f));
                float ty = std::round((row_h - ImGui::GetTextLineHeight()) * 0.5f);
                ldl->AddText(ImVec2(rp.x + S(40.0f), rp.y + ty), hov ? kColTextPrimary : kColTextSecondary, rn.c_str());
                ImGui::PopID();
            }
            if (remove_idx >= 0 && static_cast<size_t>(remove_idx) < recent.size()) {
                recent.erase(recent.begin() + remove_idx);
                core_->SaveConfig();
            }
        }
        }
    } else {
        const float ch_h = S(40.0f);
        const float peer_h = S(36.0f);

        // CANAIS DE TEXTO (cabeçalho recolhível com chevron vetorial nítido + botão de adicionar de 28px)
        ImGui::Dummy(ImVec2(0, S(4.0f)));
        float cat_y = ImGui::GetCursorPosY();
        ImGui::SetCursorPosX(S(10.0f));
        ImVec2 thp = ImGui::GetCursorScreenPos();
        if (ImGui::InvisibleButton("##toggle_tch_cat", ImVec2(list_avail_w - S(50.0f), S(28.0f)))) {
            collapse_text_channels_ = !collapse_text_channels_;
        }
        bool thhov = ImGui::IsItemHovered();
        if (thhov) ImGui::SetMouseCursor(ImGuiMouseCursor_Hand);
        ImU32 tcat_col = thhov ? kColTextPrimary : kColTextMuted;
        icons::DrawChevron(ldl, ImVec2(thp.x + S(10.0f), thp.y + S(14.0f)), S(12.0f), tcat_col, !collapse_text_channels_);
        if (font_small_) ImGui::PushFont(font_small_);
        ldl->AddText(ImVec2(thp.x + S(22.0f), thp.y + std::round((S(28.0f) - ImGui::GetTextLineHeight()) * 0.5f)),
                     tcat_col, "CANAIS DE TEXTO");
        if (font_small_) ImGui::PopFont();
        // Só para quem pode criar: os outros preenchiam tudo para o servidor recusar no fim
        const bool can_add_channel = GuildMemberHasPermission(*active_guild, snap.self_account.account_id,
                                                              snap.self_account.is_app_owner, Perm_ManageChannels);
        ImGui::SameLine(list_avail_w - S(36.0f));
        ImGui::SetCursorPosY(cat_y);
        if (!can_add_channel) ImGui::Dummy(ImVec2(S(28.0f), S(28.0f)));
        else if (icons::IconButton("##add_tch", ImVec2(S(28.0f), S(28.0f)), 0, kColHoverRow,
                              [this](ImDrawList* d, ImVec2 c, bool h) {
                                  icons::DrawPlus(d, c, S(15.0f), h ? kColTextPrimary : kColTextMuted);
                              }, "Criar canal de texto", S(6.0f))) {
            new_channel_type_ = 0;
            buf_channel_name_[0] = '\0';
            open_channel_modal_ = true;
        }

        for (const auto& ch : active_guild->channels) {
            if (ch.type != ChannelType::Text) continue;
            bool selected = (!viewing_voice_stage_ && ch.id == selected_text_channel_id_);
            bool unread = (ch.id != selected_text_channel_id_) && core_->HasUnread(ch.id);
            if (collapse_text_channels_ && !selected && !unread) continue;

            ImGui::PushID(static_cast<int>(ch.id));
            ImGui::SetCursorPosX(S(10.0f));
            ImVec2 rp = ImGui::GetCursorScreenPos();
            ImVec2 rsz(list_avail_w - S(20.0f), ch_h);
            if (ImGui::InvisibleButton("##tch", rsz)) {
                selected_text_channel_id_ = ch.id;
                viewing_voice_stage_ = false;
                core_->ConsumeHasUnread(ch.id);
                core_->RequestHistory(active_guild->id, ch.id);
            }
            bool hov = ImGui::IsItemHovered();
            if (hov) ImGui::SetMouseCursor(ImGuiMouseCursor_Hand);
            if (selected) {
                ldl->AddRectFilled(rp, ImVec2(rp.x + rsz.x, rp.y + rsz.y), kColActiveRow, S(8.0f));
                ldl->AddRectFilledMultiColor(rp, ImVec2(rp.x + rsz.x * 0.65f, rp.y + rsz.y),
                                             (kColBlurple & 0x00FFFFFFu) | IM_COL32(0, 0, 0, 38),
                                             (kColBlurple & 0x00FFFFFFu) | IM_COL32(0, 0, 0, 0),
                                             (kColBlurple & 0x00FFFFFFu) | IM_COL32(0, 0, 0, 0),
                                             (kColBlurple & 0x00FFFFFFu) | IM_COL32(0, 0, 0, 38));
                ldl->AddRectFilled(ImVec2(rp.x, rp.y + S(7.0f)), ImVec2(rp.x + S(3.5f), rp.y + rsz.y - S(7.0f)),
                                   kColBlurple, S(2.0f));
            } else if (hov) {
                ldl->AddRectFilled(rp, ImVec2(rp.x + rsz.x, rp.y + rsz.y), kColHoverRow, S(8.0f));
            }

            if (unread) {
                ldl->AddCircleFilled(ImVec2(rp.x - S(5.0f), rp.y + ch_h * 0.5f), S(3.6f), IM_COL32(255, 255, 255, 255));
            }
            // Canal silenciado fica apagado na lista (como no Discord), para lembrar que ele não avisa
            const bool muted_ch = !selected && core_->ChannelNotifyMode(ch.id) == kNotifyNone;
            const ImU32 idle_name_col = muted_ch ? WithAlpha(kColTextMuted, 150) : kColTextSecondary;
            icons::DrawHash(ldl, ImVec2(rp.x + S(19.0f), rp.y + ch_h * 0.5f), S(16.5f),
                            (selected || unread) ? kColBlurpleHov
                                                 : (hov ? kColTextPrimary : (muted_ch ? WithAlpha(kColTextMuted, 150) : kColTextMuted)));
            if (selected || unread) { if (font_semibold_) ImGui::PushFont(font_semibold_); }
            const uint32_t mentions = unread ? core_->MentionCount(ch.id) : 0u;
            std::string cname = TruncateToWidth(ch.name, rsz.x - S(mentions > 0 ? 72.0f : 46.0f));
            float ty = std::round((ch_h - ImGui::GetTextLineHeight()) * 0.5f);
            if (mentions > 0) {
                const std::string mt = mentions > 9 ? std::string("9+") : std::to_string(mentions);
                const ImVec2 mc(rp.x + rsz.x - S(16.0f), rp.y + ch_h * 0.5f);
                const ImVec2 ms = ImGui::CalcTextSize(mt.c_str());
                ldl->AddCircleFilled(mc, S(9.5f), kColLiveRed, 20);
                ldl->AddText(ImVec2(std::round(mc.x - ms.x * 0.5f), std::round(mc.y - ms.y * 0.5f)),
                             IM_COL32(255, 255, 255, 255), mt.c_str());
            }
            ldl->AddText(ImVec2(rp.x + S(36.0f), rp.y + ty),
                         (selected || unread || hov) ? kColTextPrimary : idle_name_col, cname.c_str());
            if (selected || unread) { if (font_semibold_) ImGui::PopFont(); }

            if (BeginMenuPopup("##tch_ctx", 0)) {
                if (unread && ImGui::MenuItem("Marcar como lido")) core_->MarkChannelsRead({ch.id});
                RenderChannelNotifyMenuItems(ch.id);
                bool can_manage_ch = snap.self_account.is_app_owner ||
                                     GuildMemberHasPermission(*active_guild, snap.self_account.account_id,
                                                              snap.self_account.is_app_owner, Perm_ManageChannels);
                if (can_manage_ch && ImGui::MenuItem("Editar canal")) {
                    edit_channel_id_ = ch.id;
                    std::snprintf(buf_edit_ch_name_, sizeof(buf_edit_ch_name_), "%s", ch.name.c_str());
                    std::snprintf(buf_edit_ch_topic_, sizeof(buf_edit_ch_topic_), "%s", ch.topic.c_str());
                    open_edit_channel_modal_ = true;
                }
                if (can_manage_ch) {
                    ImGui::Separator();
                    ImGui::PushStyleColor(ImGuiCol_Text, ImGui::ColorConvertU32ToFloat4(kColRed));
                    if (ImGui::MenuItem("Excluir canal")) {
                        const uint64_t gid = active_guild->id;
                        const uint64_t cid = ch.id;
                        RequestConfirm("Excluir canal", "Excluir o canal \"" + ch.name + "\"? As mensagens dele somem para todo mundo.",
                                       "Excluir", [this, gid, cid]() { core_->DeleteChannel(gid, cid); });
                    }
                    ImGui::PopStyleColor();
                } else {
                    ImGui::TextColored(ImGui::ColorConvertU32ToFloat4(kColTextMuted), "Sem permissão para gerenciar canais");
                }
                ImGui::EndPopup();
            }
            ImGui::PopID();
        }

        // CANAIS DE VOZ (cabeçalho recolhível com chevron vetorial nítido + botão de adicionar de 28px)
        ImGui::Dummy(ImVec2(0, S(12.0f)));
        float vy = ImGui::GetCursorPosY();
        ImGui::SetCursorPosX(S(10.0f));
        ImVec2 vhp = ImGui::GetCursorScreenPos();
        if (ImGui::InvisibleButton("##toggle_vch_cat", ImVec2(list_avail_w - S(50.0f), S(28.0f)))) {
            collapse_voice_channels_ = !collapse_voice_channels_;
        }
        bool vhhov = ImGui::IsItemHovered();
        if (vhhov) ImGui::SetMouseCursor(ImGuiMouseCursor_Hand);
        ImU32 vcat_col = vhhov ? kColTextPrimary : kColTextMuted;
        icons::DrawChevron(ldl, ImVec2(vhp.x + S(10.0f), vhp.y + S(14.0f)), S(12.0f), vcat_col, !collapse_voice_channels_);
        if (font_small_) ImGui::PushFont(font_small_);
        ldl->AddText(ImVec2(vhp.x + S(22.0f), vhp.y + std::round((S(28.0f) - ImGui::GetTextLineHeight()) * 0.5f)),
                     vcat_col, "CANAIS DE VOZ");
        if (font_small_) ImGui::PopFont();
        ImGui::SameLine(list_avail_w - S(36.0f));
        ImGui::SetCursorPosY(vy);
        if (!can_add_channel) ImGui::Dummy(ImVec2(S(28.0f), S(28.0f)));
        else if (icons::IconButton("##add_vch", ImVec2(S(28.0f), S(28.0f)), 0, kColHoverRow,
                              [this](ImDrawList* d, ImVec2 c, bool h) {
                                  icons::DrawPlus(d, c, S(15.0f), h ? kColTextPrimary : kColTextMuted);
                              }, "Criar canal de voz", S(6.0f))) {
            new_channel_type_ = 1;
            buf_channel_name_[0] = '\0';
            open_channel_modal_ = true;
        }

        for (const auto& ch : active_guild->channels) {
            if (ch.type != ChannelType::Voice) continue;
            bool in_call = (snap.active_voice_channel_id == ch.id);
            int ch_peer_count = 0;
            for (const auto& p : snap.peers) {
                if (p.voice_channel_id == ch.id) ++ch_peer_count;
            }
            if (collapse_voice_channels_ && !in_call && ch_peer_count == 0) continue;
            bool active_row = (viewing_voice_stage_ && in_call);

            ImGui::PushID(static_cast<int>(ch.id));
            ImGui::SetCursorPosX(S(10.0f));
            ImVec2 rp = ImGui::GetCursorScreenPos();
            ImVec2 rsz(list_avail_w - S(20.0f), ch_h);
            if (ImGui::InvisibleButton("##vch", rsz)) {
                if (!in_call) core_->JoinVoiceChannel(active_guild->id, ch.id);
                viewing_voice_stage_ = true;
            }
            bool hov = ImGui::IsItemHovered();
            if (hov) ImGui::SetMouseCursor(ImGuiMouseCursor_Hand);
            if (active_row) {
                ldl->AddRectFilled(rp, ImVec2(rp.x + rsz.x, rp.y + rsz.y), IM_COL32(35, 165, 90, 38), S(8.0f));
                ldl->AddRect(rp, ImVec2(rp.x + rsz.x, rp.y + rsz.y), IM_COL32(35, 165, 90, 95), S(8.0f), 0, 1.0f);
                ldl->AddRectFilled(ImVec2(rp.x, rp.y + S(7.0f)), ImVec2(rp.x + S(3.5f), rp.y + rsz.y - S(7.0f)),
                                   kColGreen, S(2.0f));
            } else if (hov) {
                ldl->AddRectFilled(rp, ImVec2(rp.x + rsz.x, rp.y + rsz.y), kColHoverRow, S(8.0f));
            } else if (in_call || ch_peer_count > 0) {
                ldl->AddRectFilled(rp, ImVec2(rp.x + rsz.x, rp.y + rsz.y), IM_COL32(35, 165, 90, 16), S(8.0f));
            }

            icons::DrawSpeaker(ldl, ImVec2(rp.x + S(19.0f), rp.y + ch_h * 0.5f), S(18.0f),
                               (in_call || ch_peer_count > 0) ? kColGreen : (hov ? kColTextPrimary : kColTextMuted));
            float count_reserve = 0.0f;
            if (ch_peer_count > 0) {
                char cnt_buf[16];
                std::snprintf(cnt_buf, sizeof(cnt_buf), "%d", ch_peer_count);
                if (font_small_) ImGui::PushFont(font_small_);
                ImVec2 cs = ImGui::CalcTextSize(cnt_buf);
                float pw = std::max(S(24.0f), cs.x + S(14.0f));
                float ph = cs.y + S(4.0f);
                ImVec2 p0(rp.x + rsz.x - pw - S(8.0f), rp.y + std::round((ch_h - ph) * 0.5f));
                ldl->AddRectFilled(p0, ImVec2(p0.x + pw, p0.y + ph),
                                   in_call ? IM_COL32(35, 165, 90, 54) : kColCardBg, ph * 0.5f);
                ldl->AddText(ImVec2(p0.x + std::round((pw - cs.x) * 0.5f), p0.y + S(2.0f)),
                             in_call ? kColGreen : kColTextSecondary, cnt_buf);
                if (font_small_) ImGui::PopFont();
                count_reserve = pw + S(14.0f);
            }
            if (in_call) { if (font_semibold_) ImGui::PushFont(font_semibold_); }
            std::string cname = TruncateToWidth(ch.name, rsz.x - S(46.0f) - count_reserve);
            float ty = std::round((ch_h - ImGui::GetTextLineHeight()) * 0.5f);
            ldl->AddText(ImVec2(rp.x + S(38.0f), rp.y + ty),
                         (in_call || hov) ? kColTextPrimary : kColTextSecondary, cname.c_str());
            if (in_call) { if (font_semibold_) ImGui::PopFont(); }

            if (BeginMenuPopup("##vch_ctx", 0)) {
                bool can_manage_ch = snap.self_account.is_app_owner ||
                                     GuildMemberHasPermission(*active_guild, snap.self_account.account_id,
                                                              snap.self_account.is_app_owner, Perm_ManageChannels);
                if (can_manage_ch && ImGui::MenuItem("Editar canal")) {
                    edit_channel_id_ = ch.id;
                    std::snprintf(buf_edit_ch_name_, sizeof(buf_edit_ch_name_), "%s", ch.name.c_str());
                    std::snprintf(buf_edit_ch_topic_, sizeof(buf_edit_ch_topic_), "%s", ch.topic.c_str());
                    open_edit_channel_modal_ = true;
                }
                if (can_manage_ch) {
                    ImGui::Separator();
                    ImGui::PushStyleColor(ImGuiCol_Text, ImGui::ColorConvertU32ToFloat4(kColRed));
                    if (ImGui::MenuItem("Excluir canal")) {
                        const uint64_t gid = active_guild->id;
                        const uint64_t cid = ch.id;
                        RequestConfirm("Excluir canal", "Excluir o canal \"" + ch.name + "\"? As mensagens dele somem para todo mundo.",
                                       "Excluir", [this, gid, cid]() { core_->DeleteChannel(gid, cid); });
                    }
                    ImGui::PopStyleColor();
                } else {
                    ImGui::TextColored(ImGui::ColorConvertU32ToFloat4(kColTextMuted), "Sem permissão para gerenciar canais");
                }
                ImGui::EndPopup();
            }

            // Peers conectados aninhados (com equalizador de onda de voz animado ao vivo!)
            const uint32_t now_ms_vc = NowSteadyMs();
            for (const auto& peer : snap.peers) {
                if (peer.voice_channel_id != ch.id) continue;
                bool is_self = (peer.id == snap.self_peer_id);
                bool speaking = is_self ? core_->Audio().IsLocalSpeaking()
                                        : (peer.speaking || core_->Audio().IsPeerSpeaking(peer.id));

                ImGui::PushID(static_cast<int>(peer.id) + 10000);
                ImGui::SetCursorPosX(S(26.0f));
                ImVec2 pp = ImGui::GetCursorScreenPos();
                ImVec2 psz(list_avail_w - S(36.0f), peer_h);

                float rx = pp.x + psz.x - S(6.0f);
                ImVec2 live_min(0, 0), live_max(0, 0);
                if (peer.streaming) {
                    if (font_small_) ImGui::PushFont(font_small_);
                    ImVec2 ls = ImGui::CalcTextSize("AO VIVO");
                    if (font_small_) ImGui::PopFont();
                    float bw = ls.x + S(12.0f);
                    float bh = ls.y + S(4.0f);
                    rx -= bw;
                    live_min = ImVec2(rx, pp.y + (peer_h - bh) * 0.5f);
                    live_max = ImVec2(rx + bw, pp.y + (peer_h + bh) * 0.5f);
                    rx -= S(6.0f);
                }

                if (ImGui::InvisibleButton("##vp", psz)) {
                    ImVec2 mp = ImGui::GetIO().MousePos;
                    bool hit_live = peer.streaming && mp.x >= live_min.x && mp.x <= live_max.x &&
                                    mp.y >= live_min.y && mp.y <= live_max.y;
                    if (hit_live) {
                        core_->WatchStream(peer.id);
                        viewing_voice_stage_ = true;
                    } else {
                        OpenProfilePopout(peer, is_self, ImVec2(pp.x + psz.x + S(14.0f), pp.y - S(8.0f)), false);
                    }
                }
                if (ImGui::IsItemHovered()) {
                    ImGui::SetMouseCursor(ImGuiMouseCursor_Hand);
                    ldl->AddRectFilled(pp, ImVec2(pp.x + psz.x, pp.y + psz.y), kColHoverRow, S(7.0f));
                }
                if (BeginMenuPopup("##vp_ctx", 0)) {
                    RenderPeerContextMenu(peer, active_guild, snap, is_self);
                    ImGui::EndPopup();
                }

                ImVec2 av_c(pp.x + S(16.0f), pp.y + peer_h * 0.5f);
                if (speaking) {
                    const float pulse = modo_leve_ui_ ? 0.4f
                        : 0.5f + 0.5f * std::sin(static_cast<float>(now_ms_vc % 100000u) * 0.0085f + static_cast<float>(peer.id));
                    ldl->AddCircle(av_c, S(14.5f) + pulse * S(2.6f),
                                   IM_COL32(35, 165, 90, static_cast<int>(125 - pulse * 75.0f)), 28, 1.5f);
                    ldl->AddCircleFilled(av_c, S(13.8f), kColGreen, 28);
                }
                std::string av_hash = is_self ? core_->GetSelfAvatarHash() : peer.avatar_hash;
                DrawUserAvatar(ldl, av_c, S(11.5f), peer.accent_color, peer.username, av_hash, font_small_, now_ms_vc);

                if (peer.streaming) {
                    if (font_small_) ImGui::PushFont(font_small_);
                    const char* lt = "AO VIVO";
                    ImVec2 ls = ImGui::CalcTextSize(lt);
                    float bh = live_max.y - live_min.y;
                    ldl->AddRectFilled(live_min, live_max, kColLiveRed, bh * 0.5f);
                    ldl->AddText(ImVec2(live_min.x + S(6.0f), std::round(pp.y + (peer_h - ls.y) * 0.5f)),
                                 IM_COL32(255, 255, 255, 255), lt);
                    if (font_small_) ImGui::PopFont();
                }
                if (is_self ? snap.local_camera_on : peer.camera_on) {
                    rx -= S(8.0f);
                    icons::DrawCamera(ldl, ImVec2(rx, pp.y + peer_h * 0.5f), S(15.0f), kColTextMuted);
                    rx -= S(8.0f) + S(6.0f);
                }
                if (peer.deafened || peer.server_deafened) {
                    rx -= S(8.0f);
                    icons::DrawHeadphones(ldl, ImVec2(rx, pp.y + peer_h * 0.5f), S(15.0f),
                                          peer.server_deafened ? kColRed : kColTextMuted, true);
                    rx -= S(8.0f) + S(4.0f);
                }
                // Mic mutado ou equalizador de voz: espaço fixo (o ping não pula quando a pessoa fala) e
                // folga de 10 px até o ping, que também é feito de barrinhas verdes e parecia "sobrescrito"
                if (peer.muted || peer.server_muted) {
                    rx -= S(9.0f);
                    icons::DrawMic(ldl, ImVec2(rx, pp.y + peer_h * 0.5f), S(15.0f),
                                   peer.server_muted ? kColRed : kColTextMuted, true);
                    rx -= S(9.0f) + S(10.0f);
                } else if (!IsBotPeerId(peer.id)) {
                    rx -= S(8.0f);
                    if (speaking) {
                        icons::DrawVoiceWave(ldl, ImVec2(rx, pp.y + peer_h * 0.5f), S(14.0f), kColGreen, modo_leve_ui_ ? 0u : now_ms_vc, peer.id);
                    }
                    rx -= S(8.0f) + S(10.0f);
                } else if (speaking) {
                    rx -= S(8.0f);
                    icons::DrawVoiceWave(ldl, ImVec2(rx, pp.y + peer_h * 0.5f), S(14.0f), kColGreen, modo_leve_ui_ ? 0u : now_ms_vc, peer.id);
                    rx -= S(8.0f) + S(6.0f);
                }

                if (PeerOnMobile(peer)) {
                    rx -= S(12.0f);
                    DrawPhoneGlyph(ldl, ImVec2(rx, pp.y + peer_h * 0.5f), S(13.0f), kColTextMuted, kColSidebarBg);
                    if (ImGui::IsMouseHoveringRect(ImVec2(rx - S(7.0f), pp.y), ImVec2(rx + S(7.0f), pp.y + peer_h))) {
                        icons::ShowTooltip("Na call pelo celular");
                    }
                    rx -= S(8.0f);
                }
                {
                    // Ping de cada pessoa na call (o servidor repassa só quando muda bastante)
                    const uint32_t pms = is_self ? snap.rtt_ms : peer.ping_ms;
                    if (pms > 0 && !IsBotPeerId(peer.id)) {
                        rx -= S(18.0f);
                        DrawSignalBars(ldl, ImVec2(rx, pp.y + peer_h * 0.5f - S(5.5f)), S(11.0f), pms, 0);
                        if (ImGui::IsMouseHoveringRect(ImVec2(rx - S(2.0f), pp.y), ImVec2(rx + S(20.0f), pp.y + peer_h))) {
                            icons::ShowTooltip(("Ping: " + std::to_string(pms) + " ms").c_str());
                        }
                        rx -= S(6.0f);
                    }
                }

                float max_name_w = std::max(S(36.0f), rx - (pp.x + S(36.0f)));
                std::string pname = TruncateToWidth(peer.username, max_name_w);
                float pty = std::round((peer_h - ImGui::GetTextLineHeight()) * 0.5f);
                ldl->AddText(ImVec2(pp.x + S(34.0f), pp.y + pty),
                             speaking ? kColTextPrimary : kColTextSecondary, pname.c_str());

                ImGui::PopID();
                if (IsBotPeerId(peer.id) && peer.np_active) {
                    RenderBotNowPlayingCard(peer, snap, active_guild->id, list_avail_w);
                }
            }
            if (snap.active_voice_channel_id == ch.id) RenderCallPingButton();

            ImGui::PopID();
        }
    }
    ImGui::EndChild();

    RenderFloatingUserDock(snap, sidebar_h);
}

void AppUI::RenderFloatingUserDock(const ClientSnapshot& snap, float sidebar_h) {
    const float side_w = S(kBaseSidebarW);
    const bool in_call = (snap.active_voice_channel_id != 0);
    const bool muted_alert = in_call && snap.speaking_while_muted;
    const float alert_h = muted_alert ? S(40.0f) : 0.0f;
    const float voice_h = in_call ? S(78.0f) : 0.0f;
    const float row_h = S(68.0f);
    const float dock_h = row_h + voice_h + alert_h;
    const float inner_w = side_w - S(16.0f);

    // Fixado com precisão no fim da barra lateral, com margem inferior exata de 10px e elevação L3 suave!
    ImGui::SetCursorPos(ImVec2(S(8.0f), sidebar_h - dock_h - S(10.0f)));
    ImVec2 dock_scr = ImGui::GetCursorScreenPos();
    DrawSoftShadow(ImGui::GetWindowDrawList(), dock_scr, ImVec2(dock_scr.x + inner_w, dock_scr.y + dock_h), S(12.0f), dpi_scale_ * 0.65f);

    ImGui::PushStyleColor(ImGuiCol_ChildBg, ImGui::ColorConvertU32ToFloat4(kColDockBg));
    ImGui::PushStyleColor(ImGuiCol_Border, ImGui::ColorConvertU32ToFloat4(kColDockBorder));
    ImGui::PushStyleVar(ImGuiStyleVar_ChildRounding, S(12.0f));
    ImGui::PushStyleVar(ImGuiStyleVar_ChildBorderSize, 1.0f);
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(0, 0));
    ImGui::BeginChild("##FloatingDock", ImVec2(inner_w, dock_h), ImGuiChildFlags_Borders, ImGuiWindowFlags_NoScrollbar);

    ImDrawList* dl = ImGui::GetWindowDrawList();
    ImVec2 wp = ImGui::GetWindowPos();
    const uint32_t now_ms_dock = NowSteadyMs();
    float cur_y = 0.0f;

    if (muted_alert) {
        ImVec2 a0(wp.x + S(7.0f), wp.y + S(6.0f));
        ImVec2 a1(wp.x + inner_w - S(7.0f), wp.y + alert_h - S(3.0f));
        dl->AddRectFilled(a0, a1, IM_COL32(240, 178, 50, 38), S(8.0f));
        dl->AddRect(a0, a1, IM_COL32(240, 178, 50, 145), S(8.0f), 0, 1.0f);
        if (font_small_) ImGui::PushFont(font_small_);
        dl->AddText(ImVec2(a0.x + S(10.0f), a0.y + std::round(((a1.y - a0.y) - ImGui::GetTextLineHeight()) * 0.5f)),
                    kColAmber, "Você está mutado");
        ImGui::SetCursorPos(ImVec2(inner_w - S(92.0f), S(8.0f)));
        ImGui::PushStyleColor(ImGuiCol_Button, ImGui::ColorConvertU32ToFloat4(kColAmber));
        ImGui::PushStyleColor(ImGuiCol_ButtonHovered, IM_COL32(250, 195, 72, 255));
        ImGui::PushStyleColor(ImGuiCol_Text, IM_COL32(18, 20, 26, 255));
        ImGui::PushStyleVar(ImGuiStyleVar_FrameRounding, S(6.0f));
        ImGui::PushStyleVar(ImGuiStyleVar_FramePadding, ImVec2(S(8.0f), S(3.0f)));
        ImGui::PushStyleVar(ImGuiStyleVar_FrameBorderSize, 0.0f);
        if (ImGui::Button("Desmutar##unmute_bar", ImVec2(S(80.0f), S(26.0f)))) {
            core_->SetMuted(false);
        }
        if (ImGui::IsItemHovered()) ImGui::SetMouseCursor(ImGuiMouseCursor_Hand);
        ImGui::PopStyleVar(3);
        ImGui::PopStyleColor(3);
        if (font_small_) ImGui::PopFont();
        cur_y += alert_h;
    }

    if (in_call) {
        // Camada verde ambiente sutil na barra de voz conectada (com cantos arredondados iguais aos do card externo!)
        dl->AddRectFilled(ImVec2(wp.x + 1.0f, wp.y + cur_y + 1.0f),
                          ImVec2(wp.x + inner_w - 1.0f, wp.y + cur_y + voice_h - S(2.0f)),
                          IM_COL32(35, 165, 90, 22), cur_y <= 1.0f ? S(11.0f) : 0.0f,
                          cur_y <= 1.0f ? ImDrawFlags_RoundCornersTop : 0);

        std::string vname = "Call";
        for (const auto& g : snap.guilds) {
            for (const auto& ch : g.channels) {
                if (ch.id == snap.active_voice_channel_id) { vname = ch.name; break; }
            }
        }

        const float vbsz = S(36.0f);
        ImGui::SetCursorPos(ImVec2(S(5.0f), cur_y + S(6.0f)));
        const auto net_live = core_->LiveNetStats(); // ping ao vivo (fora do cache do snapshot)
        if (ImGui::InvisibleButton("##open_stage_dock", ImVec2(inner_w - S(134.0f), voice_h - S(14.0f)))) {
            viewing_voice_stage_ = true;
        }
        bool voice_hov = ImGui::IsItemHovered();
        if (voice_hov) {
            ImGui::SetMouseCursor(ImGuiMouseCursor_Hand);
            dl->AddRectFilled(ImVec2(wp.x + S(5.0f), wp.y + cur_y + S(6.0f)),
                              ImVec2(wp.x + inner_w - S(130.0f), wp.y + cur_y + voice_h - S(8.0f)), kColHoverRow, S(8.0f));
            const std::string tmode_s = snap.transport_mode.empty() ? std::string("Conectado") : FriendlyTransportLabel(snap.transport_mode);
            const char* tmode = tmode_s.c_str();
            char tip_title[96], tip_sub[160];
            std::snprintf(tip_title, sizeof(tip_title), "Voz · %s", tmode);
            std::snprintf(tip_sub, sizeof(tip_sub), "Ping %u ms · Variação %u ms · Perda %u%%\nClique para abrir o palco da call",
                          net_live.rtt_ms, net_live.jitter_ms, static_cast<unsigned>(net_live.loss_pct));
            ImU32 scol = (net_live.loss_pct >= 8u || net_live.rtt_ms >= 220u) ? kColRed
                       : ((net_live.loss_pct >= 3u || net_live.rtt_ms >= 130u) ? kColAmber : kColGreen);
            icons::ShowItemTooltip(tip_title, tip_sub, nullptr, scol, false);
        }

        DrawSignalBars(dl, ImVec2(wp.x + S(13.0f), wp.y + cur_y + S(15.0f)), S(16.0f), net_live.rtt_ms, net_live.loss_pct);

        if (font_semibold_) ImGui::PushFont(font_semibold_);
        ImU32 vcol = (net_live.loss_pct >= 8u || net_live.rtt_ms >= 220u) ? kColRed
                   : ((net_live.loss_pct >= 3u || net_live.rtt_ms >= 130u) ? kColAmber : kColGreen);
        dl->AddText(ImVec2(wp.x + S(38.0f), wp.y + cur_y + S(13.0f)), vcol, "Voz conectada");
        if (font_semibold_) ImGui::PopFont();

        std::string dur = (snap.voice_joined_at_ms > 0 && now_ms_dock >= snap.voice_joined_at_ms)
                              ? FormatCallDuration(now_ms_dock - snap.voice_joined_at_ms)
                              : std::string{};
        char sub_v[160];
        if (!dur.empty() && net_live.rtt_ms > 0) {
            std::snprintf(sub_v, sizeof(sub_v), "%s · %s · %u ms", vname.c_str(), dur.c_str(), net_live.rtt_ms);
        } else if (!dur.empty()) {
            std::snprintf(sub_v, sizeof(sub_v), "%s · %s", vname.c_str(), dur.c_str());
        } else {
            std::snprintf(sub_v, sizeof(sub_v), "%s", vname.c_str());
        }
        if (font_small_) ImGui::PushFont(font_small_);
        std::string vn = TruncateToWidth(sub_v, inner_w - S(144.0f));
        dl->AddText(ImVec2(wp.x + S(13.0f), wp.y + cur_y + S(41.0f)), kColTextSecondary, vn.c_str());
        if (font_small_) ImGui::PopFont();

        const float vby = cur_y + std::round((voice_h - S(2.0f) - vbsz) * 0.5f);
        ImGui::SetCursorPos(ImVec2(inner_w - S(124.0f), vby));
        {
            const bool cam_on = snap.local_camera_on;
            if (icons::IconButton("##dock_cam", ImVec2(vbsz, vbsz),
                                  cam_on ? IM_COL32(35, 165, 90, 60) : kColActiveRow, kColHoverRow,
                                  [this, cam_on](ImDrawList* d, ImVec2 c, bool h) {
                                      icons::DrawCamera(d, c, S(20.0f), cam_on ? kColGreen : (h ? kColTextPrimary : kColTextSecondary), !cam_on);
                                  }, cam_on ? "Desligar câmera" : "Ligar câmera", S(8.0f),
                                  cam_on ? IM_COL32(35, 165, 90, 150) : kColBorderPane)) {
                ToggleCamera(snap);
            }
        }
        ImGui::SetCursorPos(ImVec2(inner_w - S(84.0f), vby));
        bool live = snap.local_streaming;
        char live_tip[128];
        const uint32_t live_viewers = core_->RemoteStreamViewers();
        if (live_viewers == 0) std::snprintf(live_tip, sizeof(live_tip), "Parar transmissão · ninguém assistindo\nBotão direito: mudar a qualidade");
        else std::snprintf(live_tip, sizeof(live_tip), "Parar transmissão · %u assistindo\nBotão direito: mudar a qualidade", live_viewers);
        if (icons::IconButton("##dock_share", ImVec2(vbsz, vbsz),
                              live ? IM_COL32(218, 55, 60, 56) : kColActiveRow, kColHoverRow,
                              [this, live](ImDrawList* d, ImVec2 c, bool h) {
                                  icons::DrawScreenShare(d, c, S(20.0f), live ? kColRed : (h ? kColTextPrimary : kColTextSecondary));
                              }, live ? live_tip : "Compartilhar tela", S(8.0f),
                              live ? IM_COL32(239, 71, 76, 150) : kColBorderPane)) {
            if (live) {
                core_->StopScreenShare();
            } else {
                OpenShareModal();
            }
        }
        if (live && ImGui::IsItemClicked(ImGuiMouseButton_Right)) OpenShareModal();

        ImGui::SetCursorPos(ImVec2(inner_w - S(44.0f), vby));
        if (icons::IconButton("##dock_hangup", ImVec2(vbsz, vbsz), IM_COL32(218, 55, 60, 42), IM_COL32(218, 55, 60, 230),
                              [this](ImDrawList* d, ImVec2 c, bool h) {
                                  icons::DrawHangup(d, c, S(20.0f), h ? IM_COL32(255, 255, 255, 255) : kColRed);
                              }, "Desconectar da call", S(8.0f), IM_COL32(239, 71, 76, 110))) {
            core_->LeaveVoiceChannel();
            viewing_voice_stage_ = false;
            stream_theatre_mode_ = false;
        }

        dl->AddLine(ImVec2(wp.x + S(8.0f), wp.y + cur_y + voice_h - S(2.0f)),
                    ImVec2(wp.x + inner_w - S(8.0f), wp.y + cur_y + voice_h - S(2.0f)), kColBorderPane, 1.0f);
        cur_y += voice_h;
    }

    const float row_y = cur_y;
    const float bsz = S(34.0f);
    const float bgap = S(4.0f);
    const float bx = inner_w - (bsz * 3.0f + bgap * 2.0f + S(8.0f));
    bool talking = core_->Audio().IsLocalSpeaking();

    ImGui::SetCursorPos(ImVec2(S(5.0f), row_y + S(5.0f)));
    if (ImGui::InvisibleButton("##dock_self_prof", ImVec2(bx - S(9.0f), row_h - S(10.0f)))) {
        PeerInfo self_p = BuildSelfPeerInfo(snap);
        OpenProfilePopout(self_p, true, ImVec2(wp.x, wp.y + row_y - profile_popout_last_h_ - S(10.0f)), false);
    }
    bool prof_hov = ImGui::IsItemHovered();
    if (prof_hov) {
        ImGui::SetMouseCursor(ImGuiMouseCursor_Hand);
        dl->AddRectFilled(ImVec2(wp.x + S(5.0f), wp.y + row_y + S(5.0f)),
                          ImVec2(wp.x + bx - S(4.0f), wp.y + row_y + row_h - S(5.0f)), kColHoverRow, S(8.0f));
    }
    if (BeginMenuPopup("##self_presence_ctx", 0)) {
        auto apply_quick_status = [&](const std::string& st) {
            const auto& c = core_->Config();
            core_->UpdateProfile(c.username, c.accent_color, c.banner_color, st, c.bio);
            std::snprintf(buf_custom_status_, sizeof(buf_custom_status_), "%s", st.c_str());
            std::snprintf(buf_quick_status_, sizeof(buf_quick_status_), "%s", st.c_str());
        };
        if (ImGui::IsWindowAppearing()) {
            std::snprintf(buf_quick_status_, sizeof(buf_quick_status_), "%s", core_->Config().custom_status.c_str());
        }
        if (font_small_) ImGui::PushFont(font_small_);
        ImGui::TextColored(ImGui::ColorConvertU32ToFloat4(kColTextMuted), "STATUS DE PRESENÇA");
        if (font_small_) ImGui::PopFont();
        ImGui::Separator();
        if (ImGui::MenuItem("Online", nullptr, snap.presence_status == PresenceStatus::Online))
            core_->SetPresenceStatus(PresenceStatus::Online);
        if (ImGui::MenuItem("Ausente", nullptr, snap.presence_status == PresenceStatus::Idle))
            core_->SetPresenceStatus(PresenceStatus::Idle);
        if (ImGui::MenuItem("Não Perturbe (sem sons de chat)", nullptr, snap.presence_status == PresenceStatus::Dnd))
            core_->SetPresenceStatus(PresenceStatus::Dnd);
        if (ImGui::MenuItem("Invisível", nullptr, snap.presence_status == PresenceStatus::Invisible))
            core_->SetPresenceStatus(PresenceStatus::Invisible);

        ImGui::Separator();
        if (font_small_) ImGui::PushFont(font_small_);
        ImGui::TextColored(ImGui::ColorConvertU32ToFloat4(kColTextMuted), "ATIVIDADE RÁPIDA");
        if (font_small_) ImGui::PopFont();
        const char* cur_st = core_->Config().custom_status.c_str();
        if (ImGui::MenuItem("Jogando CS2", nullptr, std::strcmp(cur_st, "Jogando CS2") == 0)) apply_quick_status("Jogando CS2");
        if (ImGui::MenuItem("Jogando Valorant", nullptr, std::strcmp(cur_st, "Jogando Valorant") == 0)) apply_quick_status("Jogando Valorant");
        if (ImGui::MenuItem("Em call com a galera", nullptr, std::strcmp(cur_st, "Em call com a galera") == 0)) apply_quick_status("Em call com a galera");
        if (ImGui::MenuItem("Ocupado no momento", nullptr, std::strcmp(cur_st, "Ocupado no momento") == 0)) apply_quick_status("Ocupado no momento");
        if (!core_->Config().custom_status.empty()) {
            if (ImGui::MenuItem("Limpar status")) apply_quick_status("");
        }

        ImGui::Dummy(ImVec2(0, S(3.0f)));
        ImGui::SetNextItemWidth(S(218.0f));
        if (ImGui::InputTextWithHint("##quick_st_in", "Status personalizado + Enter...",
                                     buf_quick_status_, sizeof(buf_quick_status_),
                                     ImGuiInputTextFlags_EnterReturnsTrue)) {
            apply_quick_status(buf_quick_status_);
            ImGui::CloseCurrentPopup();
        }
        ImGui::EndPopup();
    }

    ImVec2 av_c(wp.x + S(27.0f), wp.y + row_y + row_h * 0.5f);
    if (talking) dl->AddCircleFilled(av_c, S(20.5f), kColGreen, 32);
    DrawUserAvatar(dl, av_c, S(18.0f), core_->Config().accent_color,
                   core_->Config().username, core_->GetSelfAvatarHash(), font_semibold_, now_ms_dock);
    ImU32 pres_col = kColGreen;
    if (snap.local_streaming) pres_col = kColLiveRed;
    else if (snap.presence_status == PresenceStatus::Idle) pres_col = kColAmber;
    else if (snap.presence_status == PresenceStatus::Dnd) pres_col = kColRed;
    else if (snap.presence_status == PresenceStatus::Invisible) pres_col = IM_COL32(128, 136, 154, 255);
    ImVec2 pdc(av_c.x + S(12.5f), av_c.y + S(12.5f));
    dl->AddCircleFilled(pdc, S(5.8f), prof_hov ? kColHoverRow : kColDockBg, 18);
    dl->AddCircleFilled(pdc, S(4.0f), pres_col, 18);
    if (snap.presence_status == PresenceStatus::Invisible && !snap.local_streaming) {
        dl->AddCircleFilled(pdc, S(2.0f), prof_hov ? kColHoverRow : kColDockBg, 14);
    }

    if (font_semibold_) ImGui::PushFont(font_semibold_);
    std::string dname = TruncateToWidth(core_->Config().username, bx - S(56.0f));
    dl->AddText(ImVec2(wp.x + S(52.0f), wp.y + row_y + S(13.0f)),
                snap.self_account.is_app_owner ? kColGold : kColTextPrimary, dname.c_str());
    if (font_semibold_) ImGui::PopFont();

    std::string sub_str;
    if (core_->IsDeafened()) sub_str = "Ensurdecido";
    else if (core_->IsMuted()) sub_str = "Mutado";
    else if (!core_->Config().custom_status.empty()) sub_str = core_->Config().custom_status;
    else if (snap.presence_status == PresenceStatus::Idle) sub_str = "Ausente";
    else if (snap.presence_status == PresenceStatus::Dnd) sub_str = "Não Perturbe";
    else if (snap.presence_status == PresenceStatus::Invisible) sub_str = "Invisível";
    else sub_str = "Online";
    if (font_small_) ImGui::PushFont(font_small_);
    sub_str = TruncateToWidth(sub_str, bx - S(56.0f));
    dl->AddText(ImVec2(wp.x + S(52.0f), wp.y + row_y + S(36.0f)),
                (core_->IsMuted() || core_->IsDeafened()) ? kColRed : kColTextMuted, sub_str.c_str());
    if (font_small_) ImGui::PopFont();

    const float btn_y = std::round(row_y + (row_h - bsz) * 0.5f);
    bool muted = core_->IsMuted();
    bool deaf = core_->IsDeafened();

    const std::string mute_key_lbl = (core_->Config().hotkey_mute_vk > 0) ? VirtualKeyName(core_->Config().hotkey_mute_vk) : "";
    const std::string deaf_key_lbl = (core_->Config().hotkey_deafen_vk > 0) ? VirtualKeyName(core_->Config().hotkey_deafen_vk) : "";

    ImGui::SetCursorPos(ImVec2(bx, btn_y));
    if (icons::IconButton("##dock_mic", ImVec2(bsz, bsz),
                          muted ? IM_COL32(239, 71, 76, 44) : kColCardInnerBg, kColHoverRow,
                          [this, muted](ImDrawList* d, ImVec2 c, bool h) {
                              icons::DrawMic(d, c, S(19.5f), muted ? kColRed : (h ? kColTextPrimary : kColTextSecondary), muted);
                          }, muted ? "Ativar microfone" : "Silenciar microfone", S(8.0f),
                          muted ? IM_COL32(239, 71, 76, 150) : kColBorderPane, 0,
                          mute_key_lbl.empty() ? nullptr : mute_key_lbl.c_str())) {
        core_->SetMuted(!muted);
    }

    ImGui::SetCursorPos(ImVec2(bx + bsz + bgap, btn_y));
    if (icons::IconButton("##dock_deaf", ImVec2(bsz, bsz),
                          deaf ? IM_COL32(239, 71, 76, 44) : kColCardInnerBg, kColHoverRow,
                          [this, deaf](ImDrawList* d, ImVec2 c, bool h) {
                              icons::DrawHeadphones(d, c, S(19.5f), deaf ? kColRed : (h ? kColTextPrimary : kColTextSecondary), deaf);
                          }, deaf ? "Reativar áudio" : "Ensurdecer", S(8.0f),
                          deaf ? IM_COL32(239, 71, 76, 150) : kColBorderPane, 0,
                          deaf_key_lbl.empty() ? nullptr : deaf_key_lbl.c_str())) {
        core_->SetDeafened(!deaf);
    }

    ImGui::SetCursorPos(ImVec2(bx + (bsz + bgap) * 2.0f, btn_y));
    if (icons::IconButton("##dock_cfg", ImVec2(bsz, bsz), kColCardInnerBg, kColHoverRow,
                          [this](ImDrawList* d, ImVec2 c, bool h) {
                              icons::DrawGear(d, c, S(19.5f), h ? kColTextPrimary : kColTextSecondary);
                          }, "Configurações", S(8.0f), kColBorderPane)) {
        OpenSettings();
    }

    ImGui::EndChild();
    ImGui::PopStyleVar(3);
    ImGui::PopStyleColor(2);
}

void AppUI::RenderEmptyCanvas(const ClientSnapshot& snap) {
    ImDrawList* dl = ImGui::GetWindowDrawList();
    ImVec2 wp = ImGui::GetWindowPos();
    ImVec2 ws = ImGui::GetWindowSize();
    const float hdr_h = S(kBaseHeaderH);
    dl->AddLine(ImVec2(wp.x, wp.y + hdr_h - 1.0f), ImVec2(wp.x + ws.x, wp.y + hdr_h - 1.0f), kColBorderPane, 1.0f);

    const float card_w = std::min(S(410.0f), ws.x - S(48.0f));
    static float s_empty_card_h = 0.0f;
    const float est_h = (s_empty_card_h > S(100.0f)) ? s_empty_card_h : S(270.0f);
    ImVec2 cpos(std::round(wp.x + (ws.x - card_w) * 0.5f),
                std::round(std::max(wp.y + hdr_h + S(20.0f), wp.y + (ws.y - est_h) * 0.5f)));
    DrawSoftShadow(dl, cpos, ImVec2(cpos.x + card_w, cpos.y + est_h), S(14.0f), dpi_scale_);

    ImGui::SetCursorScreenPos(cpos);
    ImGui::PushStyleColor(ImGuiCol_ChildBg, ImGui::ColorConvertU32ToFloat4(kColCardBg));
    ImGui::PushStyleColor(ImGuiCol_Border, ImGui::ColorConvertU32ToFloat4(kColBorderElev));
    ImGui::PushStyleVar(ImGuiStyleVar_ChildRounding, S(14.0f));
    ImGui::PushStyleVar(ImGuiStyleVar_ChildBorderSize, 1.0f);
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(S(26.0f), S(24.0f)));
    ImGui::BeginChild("##EmptyWelcome", ImVec2(card_w, 0.0f),
                      ImGuiChildFlags_Borders | ImGuiChildFlags_AutoResizeY, ImGuiWindowFlags_NoScrollbar);

    const float iw = ImGui::GetContentRegionAvail().x;
    if (logo_srv_) {
        const float ls = S(54.0f);
        ImGui::SetCursorPosX(ImGui::GetCursorPosX() + (iw - ls) * 0.5f);
        ImVec2 lp = ImGui::GetCursorScreenPos();
        ImGui::Dummy(ImVec2(ls, ls));
        ImGui::GetWindowDrawList()->AddImage(reinterpret_cast<ImTextureID>(logo_srv_), lp, ImVec2(lp.x + ls, lp.y + ls));
    }
    ImGui::Dummy(ImVec2(0, S(8.0f)));

    const bool connecting = (snap.conn_state == ConnectionState::Connecting);
    const bool waiting_host = (!connecting && snap.reconnect_waiting);
    std::string heading_str;
    if (kSingleOfficialServerMode) {
        heading_str = connecting ? "Conectando ao GABCORD Squad..." : "Reconectando ao GABCORD Squad...";
    } else if (connecting) {
        heading_str = "Conectando ao servidor...";
    } else if (waiting_host) {
        heading_str = "Aguardando " + (snap.reconnect_target_name.empty() ? "servidor" : snap.reconnect_target_name) + "...";
    } else {
        heading_str = "Pronto para conversar";
    }
    if (font_title_) ImGui::PushFont(font_title_);
    heading_str = TruncateToWidth(heading_str, iw);
    ImVec2 hs = ImGui::CalcTextSize(heading_str.c_str());
    ImGui::SetCursorPosX(ImGui::GetCursorPosX() + std::max(0.0f, (iw - hs.x) * 0.5f));
    ImGui::TextColored(ImGui::ColorConvertU32ToFloat4(kColTextPrimary), "%s", heading_str.c_str());
    if (font_title_) ImGui::PopFont();

    ImGui::Dummy(ImVec2(0, S(4.0f)));
    const char* desc = kSingleOfficialServerMode
        ? (connecting
               ? "Entrando automaticamente no servidor dedicado 24/7 GABCORD Squad..."
               : "Tentando reconectar automaticamente ao servidor dedicado 24/7 GABCORD Squad...")
        : (connecting
               ? "Conectando pela rota mais rápida (direto, ponto a ponto ou pela nuvem)..."
               : (waiting_host
                      ? "O anfitrião parece estar offline no momento. O GABCORD conectará automaticamente assim que ele abrir o app."
                      : "Crie seu próprio servidor de voz e chat 4K 120 FPS ou entre usando o link de convite de um amigo."));
    ImGui::PushTextWrapPos(ImGui::GetCursorPosX() + iw);
    ImGui::TextColored(ImGui::ColorConvertU32ToFloat4(kColTextSecondary), "%s", desc);
    ImGui::PopTextWrapPos();
    ImGui::Dummy(ImVec2(0, S(14.0f)));

    if (kSingleOfficialServerMode) {
        if (!connecting) {
            PushPrimaryBtnStyle();
            if (ImGui::Button("Conectar agora", ImVec2(-1, S(38.0f)))) {
                core_->JoinByInviteLink(kCompiledDedicatedInviteLink);
            }
            if (ImGui::IsItemHovered()) ImGui::SetMouseCursor(ImGuiMouseCursor_Hand);
            PopPrimaryBtnStyle();
            ImGui::Dummy(ImVec2(0, S(6.0f)));
        }
        if (ImGui::Button("Abrir Amigos", ImVec2(-1, S(34.0f)))) {
            viewing_friends_ = true;
        }
        if (ImGui::IsItemHovered()) ImGui::SetMouseCursor(ImGuiMouseCursor_Hand);
    } else if (waiting_host) {
        const float half = (iw - S(8.0f)) * 0.5f;
        PushPrimaryBtnStyle();
        if (ImGui::Button("Tentar agora", ImVec2(half, S(36.0f)))) {
            core_->RetryAutoReconnectNow();
        }
        if (ImGui::IsItemHovered()) ImGui::SetMouseCursor(ImGuiMouseCursor_Hand);
        PopPrimaryBtnStyle();
        ImGui::SameLine(0, S(8.0f));
        if (ImGui::Button("Cancelar", ImVec2(half, S(36.0f)))) {
            core_->CancelAutoReconnect();
        }
        if (ImGui::IsItemHovered()) ImGui::SetMouseCursor(ImGuiMouseCursor_Hand);

        ImGui::Dummy(ImVec2(0, S(6.0f)));
        if (ImGui::Button("Abrir Amigos", ImVec2(-1, S(34.0f)))) {
            viewing_friends_ = true;
        }
        if (ImGui::IsItemHovered()) ImGui::SetMouseCursor(ImGuiMouseCursor_Hand);
    } else if (!connecting) {
        if (snap.has_saved_local_server && !snap.host_running) {
            PushSuccessBtnStyle();
            std::string open_lbl = "Abrir meu servidor (" +
                                   (core_->Config().host_server_name.empty() ? "GABCORD" : core_->Config().host_server_name) + ")";
            if (ImGui::Button(open_lbl.c_str(), ImVec2(-1, S(38.0f)))) {
                core_->ResumeSavedLocalHost(true);
            }
            if (ImGui::IsItemHovered()) ImGui::SetMouseCursor(ImGuiMouseCursor_Hand);
            PopSuccessBtnStyle();
            ImGui::Dummy(ImVec2(0, S(6.0f)));
        }

        PushPrimaryBtnStyle();
        if (ImGui::Button("Criar um servidor", ImVec2(-1, S(38.0f)))) {
            buf_new_server_name_[0] = '\0';
            buf_join_link_[0] = '\0';
            create_join_tab_ = 0;
            open_create_join_modal_ = true;
        }
        if (ImGui::IsItemHovered()) ImGui::SetMouseCursor(ImGuiMouseCursor_Hand);
        PopPrimaryBtnStyle();

        ImGui::Dummy(ImVec2(0, S(6.0f)));
        const float half = (iw - S(8.0f)) * 0.5f;
        if (ImGui::Button("Entrar com convite", ImVec2(half, S(34.0f)))) {
            buf_new_server_name_[0] = '\0';
            buf_join_link_[0] = '\0';
            create_join_tab_ = 1;
            open_create_join_modal_ = true;
        }
        if (ImGui::IsItemHovered()) ImGui::SetMouseCursor(ImGuiMouseCursor_Hand);
        ImGui::SameLine(0, S(8.0f));
        if (ImGui::Button("Abrir Amigos", ImVec2(half, S(34.0f)))) {
            viewing_friends_ = true;
        }
        if (ImGui::IsItemHovered()) ImGui::SetMouseCursor(ImGuiMouseCursor_Hand);
    }

    s_empty_card_h = ImGui::GetWindowHeight();
    ImGui::EndChild();
    ImGui::PopStyleVar(3);
    ImGui::PopStyleColor(2);
}

void AppUI::RenderCenterArea(const ClientSnapshot& snap, const GuildInfo* active_guild) {
    const ChannelInfo* active_text_ch = nullptr;
    const ChannelInfo* active_voice_ch = nullptr;
    if (active_guild) {
        for (const auto& ch : active_guild->channels) {
            if (ch.id == selected_text_channel_id_) active_text_ch = &ch;
            if (ch.id == snap.active_voice_channel_id) active_voice_ch = &ch;
        }
    }

    VideoTelemetry telem = core_->GetVideoTelemetry();
    const float hdr_h = S(kBaseHeaderH);

    // Barra de cabeçalho nítida de 56px com o contexto do canal e controles vetoriais de 36px
    ImGui::BeginChild("##CenterHdr", ImVec2(0, hdr_h), false, ImGuiWindowFlags_NoScrollbar);
    ImDrawList* dl = ImGui::GetWindowDrawList();
    ImVec2 hp = ImGui::GetWindowPos();
    float hdr_w = ImGui::GetWindowWidth();
    dl->AddLine(ImVec2(hp.x, hp.y + hdr_h - 1.0f), ImVec2(hp.x + hdr_w, hp.y + hdr_h - 1.0f), kColBorderPane, 1.0f);

    const float bsz = S(36.0f);
    const float by = std::round((hdr_h - bsz) * 0.5f);
    const float right_ctrl_reserve = viewing_voice_stage_ ? S(116.0f) : S(254.0f);

    if (viewing_voice_stage_ && active_voice_ch) {
        icons::DrawSpeaker(dl, ImVec2(hp.x + S(24.0f), hp.y + hdr_h * 0.5f), S(20.0f), kColGreen);
        if (font_semibold_) ImGui::PushFont(font_semibold_);
        std::string title = TruncateToWidth(active_voice_ch->name, std::max(S(80.0f), hdr_w - right_ctrl_reserve - S(48.0f)));
        ImVec2 tsz = ImGui::CalcTextSize(title.c_str());
        dl->AddText(ImVec2(hp.x + S(44.0f), std::round(hp.y + (hdr_h - tsz.y) * 0.5f)), kColTextPrimary, title.c_str());
        if (font_semibold_) ImGui::PopFont();

        // Pílula de participantes de voz ao vivo ao lado do título, quando cabe
        int in_v = 0;
        for (const auto& p : snap.peers) if (p.voice_channel_id == active_voice_ch->id) ++in_v;
        if (in_v > 0 && hdr_w >= S(460.0f)) {
            float tx = hp.x + S(56.0f) + tsz.x;
            dl->AddLine(ImVec2(tx, hp.y + S(16.0f)), ImVec2(tx, hp.y + hdr_h - S(16.0f)), kColBorderPane, 1.0f);
            char vb[48];
            std::snprintf(vb, sizeof(vb), "%d na call", in_v);
            if (font_small_) ImGui::PushFont(font_small_);
            dl->AddText(ImVec2(tx + S(12.0f), std::round(hp.y + (hdr_h - ImGui::GetTextLineHeight()) * 0.5f)),
                        kColGreen, vb);
            if (font_small_) ImGui::PopFont();
        }
    } else if (active_text_ch) {
        icons::DrawHash(dl, ImVec2(hp.x + S(24.0f), hp.y + hdr_h * 0.5f), S(19.0f), kColBlurpleHov);
        if (font_semibold_) ImGui::PushFont(font_semibold_);
        std::string title = TruncateToWidth(active_text_ch->name, std::max(S(80.0f), hdr_w - right_ctrl_reserve - S(48.0f)));
        ImVec2 tsz = ImGui::CalcTextSize(title.c_str());
        dl->AddText(ImVec2(hp.x + S(44.0f), std::round(hp.y + (hdr_h - tsz.y) * 0.5f)), kColTextPrimary, title.c_str());
        if (font_semibold_) ImGui::PopFont();

        // Legenda discreta de tópico / pulso do servidor logo depois do título do canal
        float topic_x = hp.x + S(58.0f) + tsz.x;
        float topic_max_w = (hp.x + hdr_w - right_ctrl_reserve) - topic_x - S(16.0f);
        if (topic_max_w >= S(120.0f)) {
            dl->AddLine(ImVec2(topic_x - S(10.0f), hp.y + S(16.0f)),
                        ImVec2(topic_x - S(10.0f), hp.y + hdr_h - S(16.0f)), kColBorderPane, 1.0f);
            std::string sub = !active_text_ch->topic.empty()
                                  ? active_text_ch->topic
                                  : ("Arquivos de até 100 MB · Chat em tempo real");
            if (font_small_) ImGui::PushFont(font_small_);
            sub = TruncateToWidth(sub, topic_max_w);
            dl->AddText(ImVec2(topic_x, std::round(hp.y + (hdr_h - ImGui::GetTextLineHeight()) * 0.5f)),
                        kColTextMuted, sub.c_str());
            if (font_small_) ImGui::PopFont();
        }
    }

    float rx = hdr_w - S(14.0f);
    if (!viewing_voice_stage_) {
        rx -= bsz;
        ImGui::SetCursorPos(ImVec2(rx, by));
        if (icons::IconButton("##top_mem", ImVec2(bsz, bsz), show_member_list_ ? kColActiveRow : 0, kColHoverRow,
                              [this](ImDrawList* d, ImVec2 c, bool h) {
                                  icons::DrawUsers(d, c, S(19.5f), (show_member_list_ || h) ? kColTextPrimary : kColTextSecondary);
                              }, show_member_list_ ? "Ocultar membros" : "Mostrar membros", S(8.0f),
                              show_member_list_ ? kColBorderElev : 0)) {
            show_member_list_ = !show_member_list_;
        }
        rx -= S(6.0f);

        rx -= bsz;
        ImGui::SetCursorPos(ImVec2(rx, by));
        if (icons::IconButton("##top_inv", ImVec2(bsz, bsz), 0, kColHoverRow,
                              [this](ImDrawList* d, ImVec2 c, bool h) {
                                  icons::DrawLink(d, c, S(19.0f), h ? kColTextPrimary : kColTextSecondary);
                              }, "Convidar amigos", S(8.0f))) {
            modal_ignore_outside_until_ms_ = NowSteadyMs() + 240u;
            open_invite_modal_ = true;
        }
        rx -= S(6.0f);

        if (active_text_ch) {
            auto msg_snap_hdr = core_->GetChannelMessagesPtr(active_text_ch->id);
            const auto& pmsgs_hdr = msg_snap_hdr->messages;
            const int pinned_badge_cnt = msg_snap_hdr->pinned_count;
            const int files_badge_cnt = msg_snap_hdr->files_count;
            const ImGuiViewport* vp_hdr = ImGui::GetMainViewport();

            rx -= bsz;
            ImGui::SetCursorPos(ImVec2(rx, by));
            ImVec2 pin_scr = ImGui::GetCursorScreenPos();
            if (icons::IconButton("##hdr_pin", ImVec2(bsz, bsz),
                                  show_pinned_popup_ ? kColActiveRow : 0, kColHoverRow,
                                  [this, pinned_badge_cnt](ImDrawList* d, ImVec2 c, bool h) {
                                      icons::DrawPin(d, c, S(18.5f),
                                                     (show_pinned_popup_ || h) ? kColTextPrimary
                                                                                : (pinned_badge_cnt > 0 ? kColAmber : kColTextSecondary));
                                  }, "Mensagens fixadas", S(8.0f),
                                  show_pinned_popup_ ? kColBorderElev : 0)) {
                if (!was_pinned_popup_open_ && (NowSteadyMs() - pinned_popup_closed_ms_) > 260u) {
                    show_pinned_popup_ = true;
                    ImGui::OpenPopup("##PinnedMsgsPopup");
                }
            }
            if (pinned_badge_cnt > 0) {
                ImVec2 bc(pin_scr.x + bsz - S(5.0f), pin_scr.y + S(6.0f));
                dl->AddCircleFilled(bc, S(6.5f), kColMainBg, 16);
                dl->AddCircleFilled(bc, S(4.5f), kColAmber, 16);
            }
            rx -= S(6.0f);

            // Botão do popover de mídia e arquivos do canal
            rx -= bsz;
            ImGui::SetCursorPos(ImVec2(rx, by));
            ImVec2 fl_scr = ImGui::GetCursorScreenPos();
            if (icons::IconButton("##hdr_files", ImVec2(bsz, bsz),
                                  show_channel_files_popup_ ? kColActiveRow : 0, kColHoverRow,
                                  [this, files_badge_cnt](ImDrawList* d, ImVec2 c, bool h) {
                                      icons::DrawFolder(d, c, S(18.5f),
                                                        (show_channel_files_popup_ || h) ? kColTextPrimary
                                                                                         : (files_badge_cnt > 0 ? kColBlurpleHov : kColTextSecondary));
                                  }, "Mídia e arquivos do canal", S(8.0f),
                                  show_channel_files_popup_ ? kColBorderElev : 0)) {
                if (!was_files_popup_open_ && (NowSteadyMs() - files_popup_closed_ms_) > 260u) {
                    show_channel_files_popup_ = true;
                    ImGui::OpenPopup("##ChannelFilesPopup");
                }
            }
            if (files_badge_cnt > 0) {
                ImVec2 bc(fl_scr.x + bsz - S(5.0f), fl_scr.y + S(6.0f));
                dl->AddCircleFilled(bc, S(6.5f), kColMainBg, 16);
                dl->AddCircleFilled(bc, S(4.5f), kColBlurpleHov, 16);
            }
            rx -= S(6.0f);

            rx -= bsz;
            ImGui::SetCursorPos(ImVec2(rx, by));
            if (icons::IconButton("##hdr_srch", ImVec2(bsz, bsz),
                                  show_chat_search_ ? kColBlurple : 0,
                                  show_chat_search_ ? kColBlurpleHov : kColHoverRow,
                                  [this](ImDrawList* d, ImVec2 c, bool h) {
                                      icons::DrawSearch(d, c, S(18.5f),
                                                        (show_chat_search_ || h) ? IM_COL32(255, 255, 255, 255) : kColTextSecondary);
                                  }, "Buscar mensagens no canal", S(8.0f), 0, 0, "Ctrl+F")) {
                show_chat_search_ = !show_chat_search_;
                if (show_chat_search_) focus_chat_search_ = true;
                else buf_chat_search_[0] = '\0';
            }

            // Popover de mídia e arquivos do canal (ancorado certinho embaixo do ícone de pasta!)
            {
                const float pop_w = std::min(S(440.0f), vp_hdr->WorkSize.x - S(24.0f));
                const float pop_x = std::clamp(fl_scr.x + bsz - pop_w,
                                               vp_hdr->WorkPos.x + S(12.0f),
                                               std::max(vp_hdr->WorkPos.x + S(12.0f), vp_hdr->WorkPos.x + vp_hdr->WorkSize.x - pop_w - S(12.0f)));
                const float pop_y = std::min(fl_scr.y + bsz + S(6.0f), vp_hdr->WorkPos.y + vp_hdr->WorkSize.y - S(180.0f));
                ImGui::SetNextWindowPos(ImVec2(std::round(pop_x), std::round(pop_y)), ImGuiCond_Appearing);
                ImGui::SetNextWindowSize(ImVec2(pop_w, 0.0f), ImGuiCond_Appearing);
                ImGui::SetNextWindowSizeConstraints(ImVec2(pop_w, S(160.0f)), ImVec2(pop_w, S(470.0f)));
                ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(S(16.0f), S(14.0f)));
                if (ImGui::BeginPopup("##ChannelFilesPopup", ImGuiWindowFlags_NoMove | ImGuiWindowFlags_NoResize)) {
                    was_files_popup_open_ = true;
                    show_channel_files_popup_ = true;
                    const float inner_w = ImGui::GetContentRegionAvail().x;
                    int img_cnt = 0, doc_cnt = 0;
                    for (const auto& pm : pmsgs_hdr) {
                        for (const auto& a : pm.attachments) {
                            if (a.is_image) ++img_cnt;
                            else ++doc_cnt;
                        }
                    }

                    // Linha do cabeçalho: título + atalho "+ Enviar" + X de fechar
                    const float hdr_row_y = ImGui::GetCursorPosY();
                    if (font_semibold_) ImGui::PushFont(font_semibold_);
                    std::string ftitle = "Mídia e arquivos (#" + active_text_ch->name + ")";
                    ftitle = TruncateToWidth(ftitle, std::max(S(120.0f), inner_w - S(126.0f)));
                    ImGui::SetCursorPosY(hdr_row_y + S(4.0f));
                    ImGui::TextColored(ImGui::ColorConvertU32ToFloat4(kColTextPrimary), "%s", ftitle.c_str());
                    if (font_semibold_) ImGui::PopFont();

                    ImGui::SetCursorPos(ImVec2(ImGui::GetWindowContentRegionMax().x - S(118.0f), hdr_row_y));
                    PushPrimaryBtnStyle();
                    if (font_small_) ImGui::PushFont(font_small_);
                    if (ImGui::Button("+ Enviar##cf_up", ImVec2(S(84.0f), S(26.0f)))) {
                        ImGui::CloseCurrentPopup();
                        std::vector<std::string> picked;
                        bool ok = OpenAnyFilesDialog(hwnd_, picked);
                        modal_ignore_outside_until_ms_ = NowSteadyMs() + 300;
                        if (ok && !picked.empty()) HandleDroppedFiles(picked);
                    }
                    if (ImGui::IsItemHovered()) ImGui::SetMouseCursor(ImGuiMouseCursor_Hand);
                    if (font_small_) ImGui::PopFont();
                    PopPrimaryBtnStyle();

                    ImGui::SetCursorPos(ImVec2(ImGui::GetWindowContentRegionMax().x - S(26.0f), hdr_row_y));
                    if (icons::IconButton("##cf_close", ImVec2(S(26.0f), S(26.0f)), 0, kColHoverRow,
                                          [this](ImDrawList* d, ImVec2 c, bool h) {
                                              icons::DrawCloseX(d, c, S(11.0f), h ? kColTextPrimary : kColTextMuted);
                                          }, "Fechar", S(6.0f))) {
                        ImGui::CloseCurrentPopup();
                    }

                    ImGui::Dummy(ImVec2(0, S(6.0f)));
                    char lbl_all[32], lbl_img[32], lbl_doc[32];
                    std::snprintf(lbl_all, sizeof(lbl_all), "Todos (%d)##cf0", files_badge_cnt);
                    std::snprintf(lbl_img, sizeof(lbl_img), "Imagens (%d)##cf1", img_cnt);
                    std::snprintf(lbl_doc, sizeof(lbl_doc), "Arquivos (%d)##cf2", doc_cnt);
                    const float tab_w = std::floor((inner_w - S(12.0f)) / 3.0f);
                    auto ftab = [&](const char* lbl, int idx) {
                        bool sel = (channel_files_filter_ == idx);
                        if (sel) PushPrimaryBtnStyle();
                        if (font_small_) ImGui::PushFont(font_small_);
                        if (ImGui::Button(lbl, ImVec2(tab_w, S(28.0f)))) channel_files_filter_ = idx;
                        if (ImGui::IsItemHovered()) ImGui::SetMouseCursor(ImGuiMouseCursor_Hand);
                        if (font_small_) ImGui::PopFont();
                        if (sel) PopPrimaryBtnStyle();
                    };
                    ftab(lbl_all, 0);
                    ImGui::SameLine(0, S(6.0f));
                    ftab(lbl_img, 1);
                    ImGui::SameLine(0, S(6.0f));
                    ftab(lbl_doc, 2);
                    ImGui::Dummy(ImVec2(0, S(4.0f)));
                    ImGui::Separator();
                    ImGui::Dummy(ImVec2(0, S(4.0f)));

                    int shown_files = 0;
                    const float list_max_h = S(320.0f);
                    ImGui::BeginChild("##FilesListScroll", ImVec2(inner_w, (files_badge_cnt > 0) ? std::min(list_max_h, S(104.0f) * std::min(files_badge_cnt, 4) + S(8.0f)) : S(74.0f)), false);
                    const float list_w = ImGui::GetContentRegionAvail().x;
                    for (auto it = pmsgs_hdr.rbegin(); it != pmsgs_hdr.rend(); ++it) {
                        for (size_t ai = 0; ai < it->attachments.size(); ++ai) {
                            const auto& att = it->attachments[ai];
                            if (channel_files_filter_ == 1 && !att.is_image) continue;
                            if (channel_files_filter_ == 2 && att.is_image) continue;
                            ++shown_files;
                            PushId64(it->id * 64u + ai);
                            std::string local_dl = core_->GetDownloadedFilePath(att.file_id);
                            ImGui::PushStyleColor(ImGuiCol_ChildBg, ImGui::ColorConvertU32ToFloat4(kColSidebarBg));
                            ImGui::PushStyleVar(ImGuiStyleVar_ChildRounding, S(9.0f));
                            ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(S(11.0f), S(9.0f)));
                            ImGui::BeginChild("##cf_row", ImVec2(list_w, 0.0f),
                                              ImGuiChildFlags_Borders | ImGuiChildFlags_AutoResizeY,
                                              ImGuiWindowFlags_NoScrollbar);
                            float row_w = ImGui::GetContentRegionAvail().x;
                            if (font_semibold_) ImGui::PushFont(font_semibold_);
                            std::string fn = TruncateToWidth(att.filename, std::max(S(120.0f), row_w - S(8.0f)));
                            ImGui::TextColored(ImGui::ColorConvertU32ToFloat4(kColTextPrimary), "%s", fn.c_str());
                            if (ImGui::IsItemHovered() && fn != att.filename) {
                                icons::ShowItemTooltip(att.filename.c_str(), FormatHumanBytes(att.size_bytes).c_str());
                            }
                            if (font_semibold_) ImGui::PopFont();

                            if (font_small_) ImGui::PushFont(font_small_);
                            ImGui::TextColored(ImGui::ColorConvertU32ToFloat4(kColTextMuted),
                                               "%s · %s · por %s",
                                               FileExtensionUpper(att.filename).c_str(),
                                               FormatHumanBytes(att.size_bytes).c_str(),
                                               it->author_name.c_str());
                            ImGui::Dummy(ImVec2(0, S(3.0f)));
                            if (att.is_image && !att.thumb_hash.empty()) {
                                PushPrimaryBtnStyle();
                                if (ImGui::Button("Visualizar", ImVec2(S(94.0f), S(26.0f)))) {
                                    lightbox_att_ = att;
                                    open_lightbox_ = true;
                                    ImGui::CloseCurrentPopup();
                                }
                                if (ImGui::IsItemHovered()) ImGui::SetMouseCursor(ImGuiMouseCursor_Hand);
                                PopPrimaryBtnStyle();
                                ImGui::SameLine(0, S(6.0f));
                            }
                            if (!local_dl.empty()) {
                                if (ImGui::Button("Abrir", ImVec2(S(74.0f), S(26.0f)))) {
                                    OpenChatFile(att);
                                    if (confirm_open_req_) ImGui::CloseCurrentPopup(); // a pergunta abre no lugar da lista
                                }
                                if (ImGui::IsItemHovered()) ImGui::SetMouseCursor(ImGuiMouseCursor_Hand);
                                ImGui::SameLine(0, S(6.0f));
                                if (ImGui::Button("Pasta", ImVec2(S(74.0f), S(26.0f)))) {
                                    std::string verified = core_->GetDownloadedFilePath(att.file_id, true);
                                    if (!verified.empty()) OpenFileWithShell(verified, true);
                                    else {
                                        core_->DownloadChatFile(att);
                                        ShowToast("Arquivo movido — baixando novamente...", ToastKind::Info);
                                    }
                                }
                                if (ImGui::IsItemHovered()) ImGui::SetMouseCursor(ImGuiMouseCursor_Hand);
                            } else {
                                if (ImGui::Button("Baixar", ImVec2(S(84.0f), S(26.0f)))) {
                                    core_->DownloadChatFile(att);
                                    ShowToast("Baixando " + att.filename + "...", ToastKind::Info);
                                }
                                if (ImGui::IsItemHovered()) ImGui::SetMouseCursor(ImGuiMouseCursor_Hand);
                            }
                            if (font_small_) ImGui::PopFont();
                            ImGui::EndChild();
                            ImGui::PopStyleVar(2);
                            ImGui::PopStyleColor();
                            ImGui::Dummy(ImVec2(0, S(5.0f)));
                            ImGui::PopID();
                        }
                    }
                    if (shown_files == 0) {
                        ImGui::Dummy(ImVec2(0, S(8.0f)));
                        ImGui::PushTextWrapPos(list_w);
                        ImGui::TextColored(ImGui::ColorConvertU32ToFloat4(kColTextMuted),
                                           files_badge_cnt == 0
                                               ? "Nenhum arquivo enviado neste canal ainda. Clique em \"+ Enviar\" ou arraste arquivos para o chat."
                                               : "Nenhum arquivo encontrado nesta categoria.");
                        ImGui::PopTextWrapPos();
                    }
                    ImGui::EndChild();
                    if (ImGui::IsKeyPressed(ImGuiKey_Escape)) ImGui::CloseCurrentPopup();
                    ImGui::EndPopup();
                } else {
                    if (was_files_popup_open_) files_popup_closed_ms_ = NowSteadyMs();
                    was_files_popup_open_ = false;
                    show_channel_files_popup_ = false;
                }
                ImGui::PopStyleVar();
            }

            // Popover de mensagens fixadas (ancorado certinho embaixo do ícone de alfinete!)
            {
                const float pop_w = std::min(S(410.0f), vp_hdr->WorkSize.x - S(24.0f));
                const float pop_x = std::clamp(pin_scr.x + bsz - pop_w,
                                               vp_hdr->WorkPos.x + S(12.0f),
                                               std::max(vp_hdr->WorkPos.x + S(12.0f), vp_hdr->WorkPos.x + vp_hdr->WorkSize.x - pop_w - S(12.0f)));
                const float pop_y = std::min(pin_scr.y + bsz + S(6.0f), vp_hdr->WorkPos.y + vp_hdr->WorkSize.y - S(160.0f));
                ImGui::SetNextWindowPos(ImVec2(std::round(pop_x), std::round(pop_y)), ImGuiCond_Appearing);
                ImGui::SetNextWindowSize(ImVec2(pop_w, 0.0f), ImGuiCond_Appearing);
                ImGui::SetNextWindowSizeConstraints(ImVec2(pop_w, S(140.0f)), ImVec2(pop_w, S(450.0f)));
                ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(S(16.0f), S(14.0f)));
                if (ImGui::BeginPopup("##PinnedMsgsPopup", ImGuiWindowFlags_NoMove | ImGuiWindowFlags_NoResize)) {
                    was_pinned_popup_open_ = true;
                    show_pinned_popup_ = true;
                    const float inner_w = ImGui::GetContentRegionAvail().x;
                    const float hdr_row_y = ImGui::GetCursorPosY();
                    if (font_semibold_) ImGui::PushFont(font_semibold_);
                    char ptitle[96];
                    std::snprintf(ptitle, sizeof(ptitle), "Mensagens fixadas em #%s (%d)",
                                  active_text_ch->name.c_str(), pinned_badge_cnt);
                    std::string ptitle_t = TruncateToWidth(ptitle, std::max(S(120.0f), inner_w - S(34.0f)));
                    ImGui::SetCursorPosY(hdr_row_y + S(3.0f));
                    ImGui::TextColored(ImGui::ColorConvertU32ToFloat4(kColTextPrimary), "%s", ptitle_t.c_str());
                    if (font_semibold_) ImGui::PopFont();

                    ImGui::SetCursorPos(ImVec2(ImGui::GetWindowContentRegionMax().x - S(26.0f), hdr_row_y));
                    if (icons::IconButton("##pin_close", ImVec2(S(26.0f), S(26.0f)), 0, kColHoverRow,
                                          [this](ImDrawList* d, ImVec2 c, bool h) {
                                              icons::DrawCloseX(d, c, S(11.0f), h ? kColTextPrimary : kColTextMuted);
                                          }, "Fechar", S(6.0f))) {
                        ImGui::CloseCurrentPopup();
                    }

                    ImGui::Dummy(ImVec2(0, S(4.0f)));
                    ImGui::Separator();
                    ImGui::Dummy(ImVec2(0, S(6.0f)));

                    const bool can_unpin = snap.self_account.is_app_owner ||
                                           GuildMemberHasPermission(*active_guild, snap.self_account.account_id,
                                                                    snap.self_account.is_app_owner, Perm_ManageMessages);
                    const float list_h = (pinned_badge_cnt > 0)
                                             ? std::min(S(340.0f), S(104.0f) * std::min(pinned_badge_cnt, 3) + S(6.0f))
                                             : S(72.0f);
                    ImGui::BeginChild("##PinnedListScroll", ImVec2(inner_w, list_h), false);
                    const float list_w = ImGui::GetContentRegionAvail().x;
                    int pinned_cnt = 0;
                    for (auto it = pmsgs_hdr.rbegin(); it != pmsgs_hdr.rend(); ++it) {
                        if (!it->pinned) continue;
                        ++pinned_cnt;
                        PushId64(it->id);
                        ImGui::PushStyleColor(ImGuiCol_ChildBg, ImGui::ColorConvertU32ToFloat4(kColSidebarBg));
                        ImGui::PushStyleVar(ImGuiStyleVar_ChildRounding, S(9.0f));
                        ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(S(12.0f), S(10.0f)));
                        ImGui::BeginChild("##pin_item", ImVec2(list_w, 0.0f),
                                          ImGuiChildFlags_Borders | ImGuiChildFlags_AutoResizeY,
                                          ImGuiWindowFlags_NoScrollbar);
                        if (font_semibold_) ImGui::PushFont(font_semibold_);
                        ImGui::TextColored(RgbToImVec4(it->author_color), "%s", it->author_name.c_str());
                        if (font_semibold_) ImGui::PopFont();
                        ImGui::SameLine(0, S(8.0f));
                        if (font_small_) ImGui::PushFont(font_small_);
                        // Fixada costuma ser antiga: com o dia junto ("Ontem 14:32", "03/12/2026 14:32")
                        const int64_t pin_now = NowEpochMs();
                        const std::string pin_when =
                            FormatDateDayLabel(it->timestamp_ms, LocalDayKey(pin_now), LocalDayKey(pin_now - 86400000LL)) +
                            " " + FormatTimeHHMM(it->timestamp_ms);
                        ImGui::TextColored(ImGui::ColorConvertU32ToFloat4(kColTextMuted), "%s", pin_when.c_str());
                        if (font_small_) ImGui::PopFont();
                        if (!it->content.empty()) {
                            // Sem abrir ||spoiler|| e com teto de tamanho (uma fixada de 2000 caracteres tomava o popover todo)
                            const std::string pin_txt = EllipsizeUtf8(MaskSpoilers(it->content), 400);
                            ImGui::PushTextWrapPos(ImGui::GetContentRegionAvail().x);
                            ImGui::TextColored(ImGui::ColorConvertU32ToFloat4(kColTextPrimary), "%s", pin_txt.c_str());
                            ImGui::PopTextWrapPos();
                        }
                        if (!it->attachments.empty()) {
                            if (font_small_) ImGui::PushFont(font_small_);
                            ImGui::TextColored(ImGui::ColorConvertU32ToFloat4(kColBlurpleHov),
                                               "[Anexo: %s%s]", it->attachments[0].filename.c_str(),
                                               it->attachments.size() > 1 ? " +..." : "");
                            if (font_small_) ImGui::PopFont();
                        }
                        ImGui::Dummy(ImVec2(0, S(4.0f)));
                        if (font_small_) ImGui::PushFont(font_small_);
                        if (ImGui::Button("Ir até", ImVec2(S(70.0f), S(26.0f)))) {
                            jump_to_msg_id_ = it->id;
                            show_pinned_popup_ = false;
                            ImGui::CloseCurrentPopup();
                        }
                        if (ImGui::IsItemHovered()) ImGui::SetMouseCursor(ImGuiMouseCursor_Hand);
                        ImGui::SameLine(0, S(6.0f));
                        if (!it->content.empty()) {
                            if (ImGui::Button("Copiar", ImVec2(S(76.0f), S(26.0f)))) {
                                ImGui::SetClipboardText(it->content.c_str());
                                ShowToast("Mensagem copiada!", ToastKind::Success, 1600);
                            }
                            if (ImGui::IsItemHovered()) ImGui::SetMouseCursor(ImGuiMouseCursor_Hand);
                            if (can_unpin) ImGui::SameLine(0, S(6.0f));
                        }
                        if (can_unpin) {
                            if (ImGui::Button("Desafixar", ImVec2(S(92.0f), S(26.0f)))) {
                                if (core_->PinChatMessage(active_guild->id, active_text_ch->id, it->id))
                                    ShowToast("Mensagem desafixada!", ToastKind::Info, 1800);
                            }
                            if (ImGui::IsItemHovered()) ImGui::SetMouseCursor(ImGuiMouseCursor_Hand);
                        }
                        if (font_small_) ImGui::PopFont();
                        ImGui::EndChild();
                        ImGui::PopStyleVar(2);
                        ImGui::PopStyleColor();
                        ImGui::Dummy(ImVec2(0, S(6.0f)));
                        ImGui::PopID();
                    }
                    if (pinned_cnt == 0) {
                        ImGui::Dummy(ImVec2(0, S(6.0f)));
                        ImGui::PushTextWrapPos(list_w);
                        ImGui::TextColored(ImGui::ColorConvertU32ToFloat4(kColTextMuted),
                                           "Nenhuma mensagem fixada neste canal ainda. Passe o mouse sobre uma mensagem e clique no alfinete (ou botão direito) para fixar.");
                        ImGui::PopTextWrapPos();
                    }
                    ImGui::EndChild();
                    if (ImGui::IsKeyPressed(ImGuiKey_Escape)) ImGui::CloseCurrentPopup();
                    ImGui::EndPopup();
                } else {
                    if (was_pinned_popup_open_) pinned_popup_closed_ms_ = NowSteadyMs();
                    was_pinned_popup_open_ = false;
                    show_pinned_popup_ = false;
                }
                ImGui::PopStyleVar();
            }
        }
    } else {
        rx -= bsz;
        ImGui::SetCursorPos(ImVec2(rx, by));
        if (icons::IconButton("##top_vchat", ImVec2(bsz, bsz), show_voice_side_chat_ ? kColActiveRow : 0, kColHoverRow,
                              [this](ImDrawList* d, ImVec2 c, bool h) {
                                  icons::DrawChatBubble(d, c, S(18.5f), (show_voice_side_chat_ || h) ? kColTextPrimary : kColTextSecondary);
                              }, "Mostrar/ocultar chat lateral", S(8.0f),
                              show_voice_side_chat_ ? kColBorderElev : 0)) {
            show_voice_side_chat_ = !show_voice_side_chat_;
        }
        rx -= S(6.0f);

        rx -= bsz;
        ImGui::SetCursorPos(ImVec2(rx, by));
        if (icons::IconButton("##top_inv", ImVec2(bsz, bsz), 0, kColHoverRow,
                              [this](ImDrawList* d, ImVec2 c, bool h) {
                                  icons::DrawLink(d, c, S(19.0f), h ? kColTextPrimary : kColTextSecondary);
                              }, "Convidar amigos", S(8.0f))) {
            modal_ignore_outside_until_ms_ = NowSteadyMs() + 240u;
            open_invite_modal_ = true;
        }
    }

    ImGui::EndChild();
    // Coloca o corpo do chat/palco colado embaixo do cabeçalho de 56px (sem sobra de ItemSpacing.y!)
    ImGui::SetCursorPosY(hdr_h);

    if (!viewing_voice_stage_) {
        RenderChatView(snap, active_guild, active_text_ch);
    } else if (show_voice_side_chat_ && ImGui::GetContentRegionAvail().x > S(700.0f)) {
        const float avail_w = ImGui::GetContentRegionAvail().x;
        const float chat_w = S(320.0f);
        const float left_w = avail_w - chat_w;
        ImVec2 split_p = ImGui::GetCursorScreenPos();
        float split_h = ImGui::GetContentRegionAvail().y;

        ImGui::BeginChild("##StageSplitL", ImVec2(left_w, 0), false);
        RenderVoiceStage(snap, active_guild, telem);
        ImGui::EndChild();
        ImGui::SameLine(0, 0);
        ImGui::BeginChild("##StageSplitR", ImVec2(chat_w, 0), false);
        RenderChatView(snap, active_guild, active_text_ch);
        ImGui::EndChild();

        ImGui::GetWindowDrawList()->AddLine(ImVec2(split_p.x + left_w, split_p.y),
                                            ImVec2(split_p.x + left_w, split_p.y + split_h),
                                            kColBorderPane, 1.0f);
    } else {
        RenderVoiceStage(snap, active_guild, telem);
    }
}

void AppUI::SetComposerText(const std::string& text) {
    std::snprintf(buf_chat_input_, sizeof(buf_chat_input_), "%s", text.c_str());
    composer_.cursor = composer_.sel_start = composer_.sel_end = composer_.set_cursor = static_cast<int>(std::strlen(buf_chat_input_));
}

void AppUI::FormatComposer(const char* open, const char* close) {
    std::string txt = buf_chat_input_;
    size_t a = static_cast<size_t>(std::max(0, std::min(composer_.sel_start, composer_.sel_end)));
    size_t b = static_cast<size_t>(std::max(0, std::max(composer_.sel_start, composer_.sel_end)));
    if (a == b) a = b = static_cast<size_t>(std::max(0, composer_.cursor));
    WrapSelection(txt, a, b, open, close);
    if (txt.size() < sizeof(buf_chat_input_)) {
        std::snprintf(buf_chat_input_, sizeof(buf_chat_input_), "%s", txt.c_str());
        composer_.set_sel_from = static_cast<int>(a);
        composer_.cursor = composer_.sel_start = composer_.sel_end = composer_.set_cursor = static_cast<int>(b);
    }
    focus_chat_input_ = true;
}

void AppUI::BeginEditMessage(const ChatMessage& m) {
    editing_msg_id_ = m.id;
    std::snprintf(buf_edit_msg_, sizeof(buf_edit_msg_), "%s", m.content.c_str());
    edit_input_.cursor = edit_input_.sel_start = edit_input_.sel_end = edit_input_.set_cursor = static_cast<int>(std::strlen(buf_edit_msg_));
    focus_edit_input_ = true;
}

// Emoji e formatação entram onde o cursor estava (antes iam sempre para o fim do texto)
bool AppUI::PasteTooBig(const WrappedInputState& field, const char* buf, size_t buf_size) {
    if (!field.active || !ImGui::GetIO().KeyCtrl || !ImGui::IsKeyPressed(ImGuiKey_V, false)) return false;
    const char* clip = ImGui::GetClipboardText();
    const size_t sel = static_cast<size_t>(std::abs(field.sel_end - field.sel_start)), used = std::strlen(buf);
    return clip && !PasteFits(clip, used - std::min(used, sel), buf_size);
}

void AppUI::OpenChatFile(const ChatAttachment& att) {
    const std::string path = core_->GetDownloadedFilePath(att.file_id, true);
    if (path.empty()) {
        core_->DownloadChatFile(att);
        ShowToast("Arquivo movido — baixando novamente...", ToastKind::Info);
        return;
    }
    if (!IsProgramFilename(path)) {
        OpenFileWithShell(path, false);
        return;
    }
    RequestConfirm("Abrir este programa?", "\"" + att.filename + "\" pode mexer no seu computador.\n\nSó abra se você conhece quem mandou e estava esperando o arquivo.",
                   "Abrir", [path]() { OpenFileWithShell(path, false); });
}

void AppUI::ToggleTextPreview(const ChatAttachment& att) {
    const bool close = text_preview_id_ == att.file_id;
    text_preview_id_ = close ? std::string() : att.file_id;
    text_preview_path_.clear();
    text_preview_.clear();
    if (!close && core_->GetDownloadedFilePath(att.file_id, true).empty()) core_->DownloadChatFile(att);
}

void AppUI::RenderTextPreview(const ChatAttachment& att, const std::string& local_path, float w) {
    if (!local_path.empty() && text_preview_path_ != local_path) {
        text_preview_path_ = local_path;
        std::ifstream f(PathFromUtf8(local_path), std::ios::binary);
        std::string bytes(kTextPreviewMaxFile, '\0');
        f.read(bytes.data(), static_cast<std::streamsize>(bytes.size()));
        bytes.resize(static_cast<size_t>(std::max<std::streamsize>(0, f.gcount())));
        text_preview_ = TextFilePreview(bytes, 20, 4000, text_preview_cut_);
    }
    std::string text = text_preview_path_.empty() ? "Baixando..." : text_preview_.empty() ? "Arquivo vazio ou que não é de texto." : text_preview_;
    if (!text_preview_path_.empty() && text_preview_cut_) text += "\n[...] Abra o arquivo para ver o resto.";
    const bool mono = font_mono_ && !text_preview_.empty();
    const float pad = S(12.0f), wrap = w - pad * 2.0f;
    if (mono) ImGui::PushFont(font_mono_);
    const ImVec2 sz = ImGui::CalcTextSize(text.data(), text.data() + text.size(), false, wrap);
    const ImVec2 p = ImGui::GetCursorScreenPos();
    const ImVec2 q(p.x + w, p.y + sz.y + pad * 2.0f);
    ImDrawList* dl = ImGui::GetWindowDrawList();
    dl->AddRectFilled(p, q, kColInputBg, S(8.0f));
    dl->AddRect(p, q, kColBorderElev, S(8.0f), 0, 1.0f);
    dl->AddText(ImGui::GetFont(), ImGui::GetFontSize(), ImVec2(p.x + pad, p.y + pad), kColTextPrimary, text.data(), text.data() + text.size(), wrap);
    if (mono) ImGui::PopFont();
    ImGui::PushID(att.file_id.c_str());
    if (!text_preview_.empty()) {
        ImGui::SetCursorScreenPos(ImVec2(q.x - S(34.0f), p.y + S(6.0f)));
        if (icons::IconButton("##txt_copy", ImVec2(S(28.0f), S(28.0f)), kColActiveRow, kColBlurple,
                              [this](ImDrawList* d, ImVec2 c, bool) { icons::DrawCopy(d, c, S(13.0f), kColTextPrimary); },
                              text_preview_cut_ ? "Copiar o que aparece aqui" : "Copiar o texto", S(6.0f))) {
            ImGui::SetClipboardText(text_preview_.c_str());
            ShowToast("Texto copiado!", ToastKind::Success, 1600);
        }
    }
    ImGui::PopID();
    ImGui::SetCursorScreenPos(ImVec2(p.x, q.y + S(4.0f)));
    ImGui::Dummy(ImVec2(0, 0));
}

void AppUI::AttachTextAsFile(const std::string& text) {
    std::time_t now_t = std::time(nullptr);
    std::tm tm_loc{};
    localtime_s(&tm_loc, &now_t);
    char fname[64];
    std::snprintf(fname, sizeof(fname), "texto_%04d%02d%02d_%02d%02d%02d", tm_loc.tm_year + 1900, tm_loc.tm_mon + 1, tm_loc.tm_mday,
                  tm_loc.tm_hour, tm_loc.tm_min, tm_loc.tm_sec);
    const std::string path = NewFileInDirUtf8(GetPastedDirUtf8(), fname, ".txt");
    if (!WriteFileAtomicUtf8(path, text)) {
        ShowToast("O texto não cabe numa mensagem e não consegui criar o arquivo com ele.", ToastKind::Error, 3600);
        return;
    }
    const size_t before = pending_files_.size();
    HandleDroppedFiles({path});
    if (pending_files_.size() > before) ShowToast("O texto não cabe numa mensagem: anexei como arquivo.", ToastKind::Info, 3200);
}

void AppUI::FinishVoiceNote() {
    std::vector<float> pcm_48k;
    uint32_t dur_ms = 0;
    if (!core_->Audio().StopVoiceNoteRecording(pcm_48k, dur_ms)) {
        ShowToast("Áudio muito curto para enviar.", ToastKind::Info, 2200);
        return;
    }
    std::vector<uint8_t> wav_bytes;
    if (!EncodeVoiceNoteWav24k(pcm_48k.data(), pcm_48k.size(), wav_bytes) || wav_bytes.empty()) {
        ShowToast("Falha ao codificar áudio.", ToastKind::Error, 2600);
        return;
    }
    std::time_t now_t = std::time(nullptr);
    std::tm tm_loc{};
    localtime_s(&tm_loc, &now_t);
    char fname[64];
    std::snprintf(fname, sizeof(fname), "audio_%04d%02d%02d_%02d%02d%02d",
                  tm_loc.tm_year + 1900, tm_loc.tm_mon + 1, tm_loc.tm_mday,
                  tm_loc.tm_hour, tm_loc.tm_min, tm_loc.tm_sec);
    std::string out_path = NewFileInDirUtf8(GetPastedDirUtf8(), fname, ".wav");
    if (!WriteFileAtomicUtf8(out_path, wav_bytes.data(), wav_bytes.size())) {
        ShowToast("Não foi possível salvar arquivo de áudio.", ToastKind::Error, 2800);
        return;
    }
    const uint64_t target_gid = voice_rec_guild_id_;
    const uint64_t target_cid = voice_rec_channel_id_;
    std::string tid = core_->UploadChatFile(target_gid, target_cid, out_path, "");
    if (!tid.empty()) {
        ShowToast("Enviando mensagem de áudio...", ToastKind::Success, 2000);
    } else {
        // Sem conexão: a gravação não se perde, espera na bandeja do canal em que foi feita
        pending_files_.push_back({target_cid, out_path, fname, wav_bytes.size(), false});
        ShowToast("Sem conexão agora. O áudio ficou guardado no canal para você mandar depois.", ToastKind::Error, 4000);
    }
}

void AppUI::InsertIntoComposer(const std::string& piece, bool pad_space) {
    std::string txt = buf_chat_input_;
    const size_t at = InsertTextAtCursor(txt, static_cast<size_t>(std::max(0, composer_.cursor)), piece,
                                         sizeof(buf_chat_input_) - 1, pad_space);
    std::snprintf(buf_chat_input_, sizeof(buf_chat_input_), "%s", txt.c_str());
    composer_.cursor = composer_.sel_start = composer_.sel_end = composer_.set_cursor = static_cast<int>(at);
}

std::string AppUI::RenderChatText(ChatRow& row, const ChatMessage& m, float max_w, bool spoilers_open,
                                  const std::string& self_h_low, const std::string& self_u_low) {
    ImFont* f_reg = font_regular_ ? font_regular_ : ImGui::GetFont();
    ImFont* f_bold = font_semibold_ ? font_semibold_ : f_reg;
    const float fs = f_reg->FontSize;
    ImFont* f_code = font_mono_ ? font_mono_ : f_reg;
    const float code_fs = font_mono_ ? f_code->FontSize : std::round(fs * 0.92f);
    const float width = std::max(S(110.0f), max_w);
    const auto measure = [&](uint16_t st, const char* tb, const char* te) {
        const bool code = (st & (kChatCode | kChatCodeBlock)) != 0;
        ImFont* f = code ? f_code : ((st & (kChatBold | kChatMention)) ? f_bold : f_reg);
        return f->CalcTextSizeA(code ? code_fs : fs, FLT_MAX, 0.0f, tb, te).x;
    };
    if (!row.text || row.text->width != width || row.text->font_size != fs) {
        ChatTextMetrics mt;
        mt.width = width;
        mt.font_size = fs;
        mt.line_h = std::ceil(fs * 1.32f);
        mt.pill_pad = S(5.5f);
        mt.quote_indent = S(14.0f);
        mt.block_pad = S(8.0f);
        row.text = std::make_shared<const ChatTextLayout>(
            LayoutChatText(m.content, mt, measure));
    }
    const std::shared_ptr<const ChatTextLayout> keep = row.text; // o clique num convite pode mexer na lista
    const ChatTextLayout& l = *keep;
    ImDrawList* dl = ImGui::GetWindowDrawList();
    const ImVec2 o = ImGui::GetCursorScreenPos();

    // Links: um botão invisível por pedaço (o link que quebra de linha acende inteiro)
    int hot_link = -1;
    bool link_clicked = false;
    if (!l.links.empty()) {
        for (size_t i = 0; i < l.runs.size(); ++i) {
            const ChatRun& r = l.runs[i];
            if (r.link < 0 || ((r.style & kChatSpoiler) && !spoilers_open)) continue;
            ImGui::PushID(static_cast<int>(i) + 5300);
            ImGui::SetCursorScreenPos(ImVec2(o.x + r.x, o.y + r.y));
            ImGui::SetNextItemAllowOverlap();
            if (ImGui::InvisibleButton("##link", ImVec2(std::max(1.0f, r.w), fs + S(2.0f)))) link_clicked = true;
            if (ImGui::IsItemHovered()) hot_link = r.link;
            ImGui::PopID();
        }
        ImGui::SetCursorScreenPos(o);
    }

    for (const ChatBox& b : l.boxes) {
        if (b.code) {
            dl->AddRectFilled(ImVec2(o.x + b.x0, o.y + b.y0), ImVec2(o.x + b.x1, o.y + b.y1), kColInputBg, S(7.0f));
            dl->AddRect(ImVec2(o.x + b.x0, o.y + b.y0), ImVec2(o.x + b.x1, o.y + b.y1), kColBorderElev, S(7.0f), 0, 1.0f);
        } else {
            dl->AddRectFilled(ImVec2(o.x + S(2.0f), o.y + b.y0 + S(1.0f)), ImVec2(o.x + S(5.5f), o.y + b.y1 - S(3.0f)),
                              kColBlurpleHov, S(2.0f));
        }
    }

    // Spoiler fechado: tarja do tamanho do texto; aberto: fundo claro (a mensagem não muda de altura ao abrir).
    // Trechos vizinhos viram uma tarja só, para ela não entregar onde há negrito ou link
    const auto pill_pad = [&](const ChatRun& r) { return (r.style & (kChatMention | kChatCode)) ? S(5.5f) : 0.0f; };
    for (size_t i = 0; i < l.runs.size(); ++i) {
        if (!(l.runs[i].style & kChatSpoiler)) continue;
        size_t j = i;
        while (j + 1 < l.runs.size() && (l.runs[j + 1].style & kChatSpoiler) && l.runs[j + 1].y == l.runs[i].y &&
               l.runs[j + 1].x - pill_pad(l.runs[j + 1]) - (l.runs[j].x + l.runs[j].w + pill_pad(l.runs[j])) < 1.0f) {
            ++j;
        }
        dl->AddRectFilled(ImVec2(o.x + l.runs[i].x - pill_pad(l.runs[i]), o.y + l.runs[i].y - S(1.0f)),
                          ImVec2(o.x + l.runs[j].x + l.runs[j].w + pill_pad(l.runs[j]), o.y + l.runs[i].y + fs + S(2.0f)),
                          spoilers_open ? WithAlpha(kColTextMuted, 46) : kColBorderElev, S(3.0f));
        i = j;
    }

    // Seleção com o mouse: arrasta em cima do texto e Ctrl+C copia o trecho
    const ImVec2 mp = ImGui::GetIO().MousePos;
    const bool on_text = hot_link < 0 && !text_sel_blocked_ && ImGui::IsWindowHovered() && mp.x >= o.x - S(4.0f) && mp.x < o.x + width &&
                         mp.y >= o.y && mp.y < o.y + l.height;
    if (on_text && (spoilers_open || !row.has_spoiler)) {
        for (const ChatRun& r : l.runs) {
            if (mp.x < o.x + r.x || mp.x > o.x + r.x + r.w || mp.y < o.y + r.y || mp.y > o.y + r.y + fs + S(4.0f)) continue;
            ImGui::SetMouseCursor(ImGuiMouseCursor_TextInput);
            break;
        }
        if (ImGui::IsMouseClicked(ImGuiMouseButton_Left)) {
            text_sel_msg_ = m.id;
            text_sel_a_ = text_sel_b_ = ChatTextHit(l, mp.x - o.x, mp.y - o.y, measure);
            text_sel_drag_ = true;
        }
    }
    if (text_sel_msg_ == m.id && m.id != 0) {
        if (text_sel_drag_) {
            text_sel_b_ = ChatTextHit(l, mp.x - o.x, mp.y - o.y, measure);
            text_sel_ = ChatTextBetween(l, text_sel_a_, text_sel_b_, spoilers_open);
        }
        const size_t a = std::min(text_sel_a_, text_sel_b_), b = std::max(text_sel_a_, text_sel_b_);
        const char* t = l.text.data();
        for (const ChatRun& r : l.runs) {
            const size_t s = std::max<size_t>(a, r.begin), e = std::min<size_t>(b, r.end);
            if (s >= e || ((r.style & kChatSpoiler) && !spoilers_open)) continue;
            const float x0 = measure(r.style, t + r.begin, t + s), x1 = measure(r.style, t + r.begin, t + e);
            dl->AddRectFilled(ImVec2(o.x + r.x + x0, o.y + r.y - S(1.0f)), ImVec2(o.x + r.x + x1, o.y + r.y + fs + S(4.0f)),
                              WithAlpha(kColBlurple, 120));
        }
    }

    const ImU32 col_code = IM_COL32(198, 226, 255, 255);
    for (const ChatRun& r : l.runs) {
        if ((r.style & kChatSpoiler) && !spoilers_open) continue;
        const ImVec2 p(o.x + r.x, o.y + r.y);
        const char* tb = l.text.data() + r.begin;
        const char* te = l.text.data() + r.end;
        const bool code = (r.style & (kChatCode | kChatCodeBlock)) != 0;
        ImFont* f = code ? f_code : ((r.style & (kChatBold | kChatMention)) ? f_bold : f_reg);
        ImU32 col = (r.style & kChatQuote) ? kColTextSecondary : kColTextPrimary;
        float y = p.y;
        if (r.style & (kChatMention | kChatCode)) {
            const ImVec2 b0(p.x - S(5.5f), p.y - S(1.0f)), b1(p.x + r.w + S(5.5f), p.y + fs + S(1.0f));
            if (r.style & kChatCode) {
                dl->AddRectFilled(b0, b1, kColInputBg, S(5.0f));
                dl->AddRect(b0, b1, kColBorderElev, S(5.0f), 0, 1.0f);
            } else {
                const auto is = [&](const std::string& name) {
                    if (name.empty() || static_cast<size_t>(te - tb) != name.size() + 1) return false;
                    for (size_t i = 0; i < name.size(); ++i) {
                        if (std::tolower(static_cast<unsigned char>(tb[i + 1])) != static_cast<unsigned char>(name[i])) return false;
                    }
                    return true;
                };
                static const std::string kEveryone = "everyone", kHere = "here";
                const bool self = is(kEveryone) || is(kHere) || is(self_h_low) || is(self_u_low);
                const ImVec4 a = ImGui::ColorConvertU32ToFloat4(kColBlurple);
                dl->AddRectFilled(b0, b1, self ? IM_COL32(240, 178, 50, 52) : WithAlpha(kColBlurple, 56), S(5.0f));
                col = self ? kColAmber
                           : IM_COL32(static_cast<int>((a.x * 0.45f + 0.55f) * 255.0f), static_cast<int>((a.y * 0.45f + 0.55f) * 255.0f),
                                      static_cast<int>((a.z * 0.45f + 0.55f) * 255.0f), 255);
            }
        }
        if (code) {
            col = col_code;
            y += std::round((fs - code_fs) * 0.5f);
        }
        if (r.link >= 0) col = kColBlurpleHov;
        const int v0 = dl->VtxBuffer.Size;
        dl->AddText(f, code ? code_fs : fs, ImVec2(p.x, y), col, tb, te);
        if (r.style & kChatItalic) {
            // Não há fonte itálica no atlas: inclina as letras já desenhadas
            const float base = y + fs * 0.8f;
            for (int i = v0; i < dl->VtxBuffer.Size; ++i) dl->VtxBuffer[i].pos.x += (base - dl->VtxBuffer[i].pos.y) * 0.2f;
        }
        if (r.style & kChatStrike) {
            const float sy = std::round(p.y + fs * 0.56f);
            dl->AddLine(ImVec2(p.x, sy), ImVec2(p.x + r.w, sy), col, std::max(1.0f, S(1.2f)));
        }
        if (r.link >= 0 && r.link == hot_link) {
            const float uy = std::round(p.y + fs * 0.98f);
            dl->AddLine(ImVec2(p.x, uy), ImVec2(p.x + r.w, uy), col, 1.0f);
        }
    }
    float height = l.height;
    if (m.edited) {
        // "(editada)" logo depois do texto, como no Discord; se não couber na última linha, desce para a de baixo
        ImFont* f_tag = font_small_ ? font_small_ : f_reg;
        const char* tag = "(editada)";
        const float tw = f_tag->CalcTextSizeA(f_tag->FontSize, FLT_MAX, 0.0f, tag).x;
        ImVec2 tp(o.x, o.y + height);
        const bool block_last = !l.boxes.empty() && l.boxes.back().code && l.boxes.back().y1 + S(8.0f) > height;
        if (!l.runs.empty() && !block_last) {
            const ChatRun& r = l.runs.back();
            const float x = r.x + r.w + pill_pad(r) + S(6.0f);
            if (x + tw <= width) tp = ImVec2(o.x + x, o.y + r.y + (fs - f_tag->FontSize) * 0.8f);
        }
        if (tp.y >= o.y + height) height += f_tag->FontSize + S(2.0f);
        dl->AddText(f_tag, f_tag->FontSize, tp, kColTextMuted, tag);
    }
    ImGui::Dummy(ImVec2(width, height));

    if (hot_link < 0) return {};
    const std::string url = l.links[static_cast<size_t>(hot_link)];
    ImGui::SetMouseCursor(ImGuiMouseCursor_Hand);
    if (link_clicked) {
        if (url.rfind("gabcord://", 0) == 0) HandleExternalInviteLink(url);
        else OpenExternalUrl(url);
    }
    return url;
}

void AppUI::RenderChatView(const ClientSnapshot& snap, const GuildInfo* active_guild, const ChannelInfo* active_text_ch) {
    if (!active_guild || !active_text_ch) return;

    // Reseta os estados temporários por canal de edição/resposta/busca/hover ao trocar de canal
    if (active_text_ch->id != last_scrolled_channel_id_) {
        editing_msg_id_ = 0;
        replying_to_msg_id_ = 0;
        hovered_msg_id_ = 0;
        ctx_menu_msg_id_ = 0;
        if (jump_load_ms_ != 0) { jump_load_ms_ = 0; jump_to_msg_id_ = 0; }
        if (show_chat_search_) {
            show_chat_search_ = false;
            buf_chat_search_[0] = '\0';
        }
        // Rascunho por canal: o texto meio digitado fica no canal onde foi escrito (antes ia junto para o
        // próximo canal e podia ser enviado no lugar errado)
        if (last_scrolled_channel_id_ != 0) {
            if (buf_chat_input_[0] != '\0') chat_drafts_[last_scrolled_channel_id_] = buf_chat_input_;
            else chat_drafts_.erase(last_scrolled_channel_id_);
        }
        auto dit = chat_drafts_.find(active_text_ch->id);
        std::snprintf(buf_chat_input_, sizeof(buf_chat_input_), "%s", dit != chat_drafts_.end() ? dit->second.c_str() : "");
        if (dit != chat_drafts_.end()) chat_drafts_.erase(dit);
        composer_.cursor = composer_.sel_start = composer_.sel_end = static_cast<int>(std::strlen(buf_chat_input_));
        composer_.set_cursor = -1;
    }

    auto msg_snap = core_->GetChannelMessagesPtr(active_text_ch->id);
    const auto& msgs = msg_snap->messages;
    auto all_transfers = core_->GetFileTransfers();
    // Os bytes andam na thread do envio, sem mudar o estado: sem este pedido a barra dava um pulo a cada 0,5 a 1 s
    for (const auto& tr : all_transfers) {
        if (tr.active && !tr.queued) { AskRedrawIn(modo_leve_ui_ ? 250u : 100u); break; }
    }

    // Filtra os cards de transferência visíveis para a faixa de transferências de baixo (uploads ativos neste canal ou downloads ativos/com falha)
    std::vector<FileTransferProgress> strip_transfers;
    for (const auto& tr : all_transfers) {
        if (tr.is_upload && tr.channel_id != active_text_ch->id) continue;
        if (tr.active || tr.failed) strip_transfers.push_back(tr);
    }

    const bool show_mini_call_bar = (!viewing_voice_stage_ && snap.active_voice_channel_id != 0);
    const float mini_call_h = show_mini_call_bar ? S(44.0f) : 0.0f;
    const float transfer_row_h = S(48.0f);
    const float transfer_strip_h = strip_transfers.empty()
                                       ? 0.0f
                                       : (std::min<size_t>(strip_transfers.size(), 3u) * transfer_row_h + S(8.0f)) +
                                             (strip_transfers.size() > 3 ? S(26.0f) : 0.0f);
    const size_t pending_n = PendingFileCount(active_text_ch->id);
    const float pending_h = pending_n == 0 ? 0.0f : S(72.0f);
    const float search_bar_h = show_chat_search_ ? S(50.0f) : 0.0f;
    const float reply_bar_h = (replying_to_msg_id_ != 0) ? S(38.0f) : 0.0f;

    // Verifica quem está digitando neste canal
    std::string typing_text;
    {
        auto tit = snap.typing_users.find(active_text_ch->id);
        if (tit != snap.typing_users.end() && !tit->second.empty()) typing_text = FormatTypingText(tit->second);
    }
    const float typing_bar_h = typing_text.empty() ? 0.0f : S(26.0f);
    // O campo cresce com o texto (Shift+Enter ou linha que chegou na borda) até 8 linhas; depois rola por dentro
    constexpr int kComposerMaxLines = 8;
    const float composer_field_w = std::max(S(100.0f), ImGui::GetContentRegionAvail().x - S(32.0f) - S(44.0f) * 4.0f - S(28.0f));
    const int composer_extra_lines =
        std::clamp(WrappedInputLines(composer_, buf_chat_input_, composer_field_w, S(14.0f)), 1, kComposerMaxLines) - 1;
    const float composer_h = S(76.0f) + static_cast<float>(composer_extra_lines) * ImGui::GetTextLineHeight();
    float cur_pane_y = ImGui::GetCursorPosY();
    const float feed_h = std::max(S(80.0f), ImGui::GetContentRegionAvail().y - mini_call_h - search_bar_h - composer_h -
                                                transfer_strip_h - pending_h - reply_bar_h - typing_bar_h);

    // Minibanner interativo da call ativa ao navegar pelos textos estando em call de voz (v2.2)
    if (show_mini_call_bar) {
        ImGui::SetCursorPosY(cur_pane_y);
        std::string vc_name = "Call";
        int vc_count = 0;
        for (const auto& g : snap.guilds) {
            for (const auto& ch : g.channels) {
                if (ch.id == snap.active_voice_channel_id) { vc_name = ch.name; break; }
            }
        }
        for (const auto& p : snap.peers) {
            if (p.voice_channel_id == snap.active_voice_channel_id) ++vc_count;
        }
        const uint32_t now_call_ms = NowSteadyMs();
        std::string dur = (snap.voice_joined_at_ms > 0 && now_call_ms >= snap.voice_joined_at_ms)
                              ? FormatCallDuration(now_call_ms - snap.voice_joined_at_ms)
                              : std::string{};

        ImGui::PushStyleColor(ImGuiCol_ChildBg, ImGui::ColorConvertU32ToFloat4(kColSidebarBg));
        ImGui::BeginChild("##MiniCallBar", ImVec2(0, mini_call_h), false, ImGuiWindowFlags_NoScrollbar);
        ImDrawList* mdl = ImGui::GetWindowDrawList();
        ImVec2 mwp = ImGui::GetWindowPos();
        float mw = ImGui::GetWindowWidth();
        mdl->AddRectFilledMultiColor(mwp, ImVec2(mwp.x + mw, mwp.y + mini_call_h),
                                     IM_COL32(35, 165, 90, 38), IM_COL32(35, 165, 90, 12),
                                     IM_COL32(35, 165, 90, 14), IM_COL32(35, 165, 90, 4));
        mdl->AddLine(ImVec2(mwp.x, mwp.y + mini_call_h - 1.0f),
                     ImVec2(mwp.x + mw, mwp.y + mini_call_h - 1.0f), kColBorderPane, 1.0f);

        ImVec2 dot_c(mwp.x + S(20.0f), mwp.y + mini_call_h * 0.5f);
        mdl->AddCircleFilled(dot_c, S(6.5f), IM_COL32(35, 165, 90, 65), 16);
        mdl->AddCircleFilled(dot_c, S(4.2f), kColGreen, 16);

        char cinfo[192];
        if (!dur.empty()) {
            std::snprintf(cinfo, sizeof(cinfo), "Em call: %s · %d %s · %s",
                          vc_name.c_str(), vc_count, (vc_count == 1 ? "pessoa" : "pessoas"), dur.c_str());
        } else {
            std::snprintf(cinfo, sizeof(cinfo), "Em call: %s · %d %s",
                          vc_name.c_str(), vc_count, (vc_count == 1 ? "pessoa" : "pessoas"));
        }
        const float ctrl_r = S(214.0f);
        if (font_semibold_) ImGui::PushFont(font_semibold_);
        std::string ctrunc = TruncateToWidth(cinfo, std::max(S(90.0f), mw - ctrl_r - S(38.0f)));
        mdl->AddText(ImVec2(mwp.x + S(34.0f), std::round(mwp.y + (mini_call_h - ImGui::GetTextLineHeight()) * 0.5f)),
                     kColTextPrimary, ctrunc.c_str());
        if (font_semibold_) ImGui::PopFont();

        const float mb_h = S(30.0f);
        const float mb_y = std::round((mini_call_h - mb_h) * 0.5f);
        ImGui::SetCursorPos(ImVec2(mw - S(206.0f), mb_y));
        PushSuccessBtnStyle();
        if (font_small_) ImGui::PushFont(font_small_);
        if (ImGui::Button("Voltar ao palco##mc_stage", ImVec2(S(118.0f), mb_h))) {
            viewing_voice_stage_ = true;
        }
        if (ImGui::IsItemHovered()) ImGui::SetMouseCursor(ImGuiMouseCursor_Hand);
        if (font_small_) ImGui::PopFont();
        PopSuccessBtnStyle();

        bool muted_now = core_->IsMuted();
        ImGui::SameLine(0, S(6.0f));
        ImGui::SetCursorPosY(mb_y);
        if (icons::IconButton("##mc_mute", ImVec2(mb_h, mb_h),
                              muted_now ? IM_COL32(239, 71, 76, 52) : kColCardBg, kColHoverRow,
                              [this, muted_now](ImDrawList* d, ImVec2 c, bool h) {
                                  icons::DrawMic(d, c, S(16.5f), muted_now ? kColRed : (h ? kColTextPrimary : kColTextSecondary), muted_now);
                              }, muted_now ? "Ativar microfone" : "Silenciar microfone", S(7.0f),
                              muted_now ? IM_COL32(239, 71, 76, 150) : kColBorderPane)) {
            core_->SetMuted(!muted_now);
        }

        ImGui::SameLine(0, S(6.0f));
        ImGui::SetCursorPosY(mb_y);
        if (icons::IconButton("##mc_hang", ImVec2(mb_h, mb_h),
                              IM_COL32(218, 55, 60, 46), IM_COL32(218, 55, 60, 225),
                              [this](ImDrawList* d, ImVec2 c, bool h) {
                                  icons::DrawHangup(d, c, S(16.5f), h ? IM_COL32(255, 255, 255, 255) : kColRed);
                              }, "Sair da call", S(7.0f), IM_COL32(239, 71, 76, 120))) {
            core_->LeaveVoiceChannel();
            viewing_voice_stage_ = false;
            stream_theatre_mode_ = false;
        }
        ImGui::EndChild();
        ImGui::PopStyleColor();
        cur_pane_y += mini_call_h;
    }

    // Barra de busca inline (Ctrl+F) com filtro que ignora acentos e selo com a contagem de resultados ao vivo
    std::string search_filter_low = FoldSearchText(buf_chat_search_);
    if (show_chat_search_) {
        ImGui::SetCursorPosY(cur_pane_y);
        ImGui::PushStyleColor(ImGuiCol_ChildBg, ImGui::ColorConvertU32ToFloat4(kColSidebarBg));
        ImGui::BeginChild("##ChatSearchBar", ImVec2(0, search_bar_h), false, ImGuiWindowFlags_NoScrollbar);
        ImDrawList* sdl = ImGui::GetWindowDrawList();
        ImVec2 swp = ImGui::GetWindowPos();
        float sw = ImGui::GetWindowWidth();
        sdl->AddLine(ImVec2(swp.x, swp.y + search_bar_h - 1.0f),
                     ImVec2(swp.x + sw, swp.y + search_bar_h - 1.0f), kColBorderPane, 1.0f);

        char res_badge[40]{};
        float badge_reserve = 0.0f;
        if (!search_filter_low.empty()) {
            std::snprintf(res_badge, sizeof(res_badge), "%d %s", last_search_match_count_,
                          last_search_match_count_ == 1 ? "resultado" : "resultados");
            if (font_small_) ImGui::PushFont(font_small_);
            badge_reserve = ImGui::CalcTextSize(res_badge).x + S(26.0f);
            if (font_small_) ImGui::PopFont();
        }

        ImGui::SetCursorPos(ImVec2(S(18.0f), std::round((search_bar_h - ImGui::GetFrameHeight()) * 0.5f)));
        ImGui::SetNextItemWidth(std::max(S(120.0f), sw - S(76.0f) - badge_reserve));
        if (focus_chat_search_) {
            ImGui::SetWindowFocus();
            ImGui::SetKeyboardFocusHere();
            focus_chat_search_ = false;
        }
        ImGui::InputTextWithHint("##srch_in", "Buscar no canal: palavras, de:nome, tem:foto, tem:arquivo, tem:link...",
                                 buf_chat_search_, sizeof(buf_chat_search_));
        chat_search_active_ = ImGui::IsItemActive();
        if (badge_reserve > 0.0f) {
            ImGui::SameLine(0, S(8.0f));
            if (font_small_) ImGui::PushFont(font_small_);
            ImVec2 bsz_t = ImGui::CalcTextSize(res_badge);
            float pw = bsz_t.x + S(16.0f);
            float ph = bsz_t.y + S(8.0f);
            ImVec2 bp(ImGui::GetCursorScreenPos().x, std::round(swp.y + (search_bar_h - ph) * 0.5f));
            ImU32 bcol = (last_search_match_count_ > 0) ? WithAlpha(kColBlurple, 52) : IM_COL32(239, 71, 76, 42);
            ImU32 tcol = (last_search_match_count_ > 0) ? kColTextPrimary : kColRed;
            sdl->AddRectFilled(bp, ImVec2(bp.x + pw, bp.y + ph), bcol, ph * 0.5f);
            sdl->AddText(ImVec2(bp.x + S(8.0f), bp.y + S(4.0f)), tcol, res_badge);
            ImGui::Dummy(ImVec2(pw, ph));
            if (font_small_) ImGui::PopFont();
        }
        ImGui::SameLine(0, S(8.0f));
        ImGui::SetCursorPosY(std::round((search_bar_h - S(34.0f)) * 0.5f));
        if (icons::IconButton("##srch_x", ImVec2(S(34.0f), S(34.0f)), 0, kColHoverRow,
                              [this](ImDrawList* d, ImVec2 c, bool h) {
                                  icons::DrawCloseX(d, c, S(14.0f), h ? kColTextPrimary : kColTextMuted);
                              }, "Fechar busca (ESC)", S(7.0f))) {
            show_chat_search_ = false;
            buf_chat_search_[0] = '\0';
        }
        ImGui::EndChild();
        ImGui::PopStyleColor();
        cur_pane_y += search_bar_h;
        search_filter_low = FoldSearchText(buf_chat_search_);
    }

    ImGui::SetCursorPosY(cur_pane_y);
    ImGui::BeginChild("##ChatFeed", ImVec2(0, feed_h), false);
    ImDrawList* dl = ImGui::GetWindowDrawList();
    const float feed_w = ImGui::GetWindowWidth();
    const float feed_avail_w = ImGui::GetContentRegionAvail().x;
    const ImVec2 feed_wp = ImGui::GetWindowPos();
    const ImVec2 mouse_p = ImGui::GetIO().MousePos;
    // AllowWhenBlockedByActiveItem é ESSENCIAL para que clicar num botão da barra de hover nunca esconda a barra no meio do clique!
    const bool feed_hovered = ImGui::IsWindowHovered(
        ImGuiHoveredFlags_ChildWindows | ImGuiHoveredFlags_AllowWhenBlockedByActiveItem);
    const bool popup_blocking_feed = ImGui::IsPopupOpen("##msg_row_ctx") ||
                                     ImGui::IsPopupOpen("##ReactPickerPopup") ||
                                     ImGui::IsPopupOpen("##UserProfilePopout");
    const bool mouse_on_prev_bar = (hovered_msg_id_ != 0) && feed_hovered && !popup_blocking_feed &&
                                   mouse_p.x >= hovered_msg_bar_min_.x - S(4.0f) &&
                                   mouse_p.x <= hovered_msg_bar_max_.x + S(4.0f) &&
                                   mouse_p.y >= hovered_msg_bar_min_.y - S(4.0f) &&
                                   mouse_p.y <= hovered_msg_bar_max_.y + S(4.0f);

    // Card de boas-vindas do canal — aparece SÓ quando o canal ainda não tem nenhuma mensagem!
    if (msgs.empty() && msg_snap->loading && search_filter_low.empty()) {
        // Ainda não dá para saber se o canal está vazio: o cartão piscava antes de as mensagens chegarem
        const char* wait = "Carregando mensagens...";
        const ImVec2 wsz = ImGui::CalcTextSize(wait);
        ImGui::SetCursorPos(ImVec2(std::round((feed_w - wsz.x) * 0.5f), std::round(std::max(S(18.0f), feed_h * 0.5f - wsz.y))));
        ImGui::TextColored(ImGui::ColorConvertU32ToFloat4(kColTextMuted), "%s", wait);
    } else if (msgs.empty() && search_filter_low.empty()) {
        const float hero_w = std::max(S(240.0f), feed_avail_w - S(36.0f));
        ImGui::SetCursorPos(ImVec2(S(18.0f), S(18.0f)));
        ImGui::PushStyleColor(ImGuiCol_ChildBg, ImGui::ColorConvertU32ToFloat4(kColCardBg));
        ImGui::PushStyleColor(ImGuiCol_Border, ImGui::ColorConvertU32ToFloat4(kColBorderPane));
        ImGui::PushStyleVar(ImGuiStyleVar_ChildRounding, S(13.0f));
        ImGui::PushStyleVar(ImGuiStyleVar_ChildBorderSize, 1.0f);
        ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(S(20.0f), S(18.0f)));
        ImGui::BeginChild("##ChanWelcomeHero", ImVec2(hero_w, 0.0f),
                          ImGuiChildFlags_Borders | ImGuiChildFlags_AutoResizeY, ImGuiWindowFlags_NoScrollbar);
        {
            ImDrawList* hdl = ImGui::GetWindowDrawList();
            ImVec2 hwp = ImGui::GetWindowPos();
            ImVec2 hws = ImGui::GetWindowSize();
            const uint32_t hero_rgb = ResolveServerColorRgb(active_guild->accent_color);
            hdl->AddRectFilled(ImVec2(hwp.x + 1.0f, hwp.y + 1.0f),
                               ImVec2(hwp.x + hws.x - 1.0f, hwp.y + std::min(hws.y - 1.0f, S(94.0f))),
                               RgbToImU32(hero_rgb, 32), S(12.0f), ImDrawFlags_RoundCornersTop);

            const float hr = S(30.0f);
            ImVec2 med_c(hwp.x + S(20.0f) + hr, hwp.y + S(18.0f) + hr);
            hdl->AddCircleFilled(med_c, hr, RgbToImU32(hero_rgb, 58), 36);
            hdl->AddCircle(med_c, hr, RgbToImU32(hero_rgb, 175), 36, 1.5f);
            icons::DrawHash(hdl, med_c, S(28.0f), kColTextPrimary);

            ImGui::SetCursorPos(ImVec2(S(20.0f) + hr * 2.0f + S(16.0f), S(20.0f)));
            ImGui::BeginGroup();
            const float txt_w = std::max(S(140.0f), hero_w - hr * 2.0f - S(62.0f));
            ImGui::PushTextWrapPos(ImGui::GetCursorPosX() + txt_w);
            if (font_title_) ImGui::PushFont(font_title_);
            ImGui::TextColored(ImGui::ColorConvertU32ToFloat4(kColTextPrimary),
                               "Bem-vindo a #%s", active_text_ch->name.c_str());
            if (font_title_) ImGui::PopFont();
            ImGui::TextColored(ImGui::ColorConvertU32ToFloat4(kColTextSecondary),
                               "Este é o início do canal #%s em %s. Converse, mencione com @ ou arraste arquivos de até 100 MB.",
                               active_text_ch->name.c_str(), active_guild->name.c_str());
            ImGui::PopTextWrapPos();
            ImGui::EndGroup();

            // Chips de ação rápida interativos dentro do card de boas-vindas
            ImGui::Dummy(ImVec2(0, S(12.0f)));
            uint64_t first_voice_id = 0;
            for (const auto& c : active_guild->channels) {
                if (c.type == ChannelType::Voice) { first_voice_id = c.id; break; }
            }
            const float chip_h = S(36.0f);
            PushPrimaryBtnStyle();
            if (font_semibold_) ImGui::PushFont(font_semibold_);
            if (ImGui::Button("Convidar amigos##hero_inv", ImVec2(S(168.0f), chip_h))) {
                modal_ignore_outside_until_ms_ = NowSteadyMs() + 240u;
                open_invite_modal_ = true;
            }
            if (font_semibold_) ImGui::PopFont();
            if (ImGui::IsItemHovered()) ImGui::SetMouseCursor(ImGuiMouseCursor_Hand);
            PopPrimaryBtnStyle();

            if (first_voice_id != 0 && hero_w >= S(380.0f)) {
                ImGui::SameLine(0.0f, S(10.0f));
                PushSuccessBtnStyle();
                if (font_semibold_) ImGui::PushFont(font_semibold_);
                if (ImGui::Button("Entrar na call##hero_vc", ImVec2(S(152.0f), chip_h))) {
                    core_->JoinVoiceChannel(active_guild->id, first_voice_id);
                    viewing_voice_stage_ = true;
                }
                if (font_semibold_) ImGui::PopFont();
                if (ImGui::IsItemHovered()) ImGui::SetMouseCursor(ImGuiMouseCursor_Hand);
                PopSuccessBtnStyle();
            }
            if (hero_w >= S(540.0f)) {
                ImGui::SameLine(0.0f, S(10.0f));
                if (ImGui::Button("Enviar arquivo##hero_file", ImVec2(S(148.0f), chip_h))) {
                    std::vector<std::string> picked;
                    bool ok = OpenAnyFilesDialog(hwnd_, picked);
                    modal_ignore_outside_until_ms_ = NowSteadyMs() + 300;
                    if (ok && !picked.empty()) HandleDroppedFiles(picked);
                }
                if (ImGui::IsItemHovered()) ImGui::SetMouseCursor(ImGuiMouseCursor_Hand);
            }
        }
        ImGui::EndChild();
        ImGui::PopStyleVar(3);
        ImGui::PopStyleColor(2);
        ImGui::Dummy(ImVec2(0, S(14.0f)));
    } else if (search_filter_low.empty()) {
        // Topo da conversa: diz se ainda vem mais mensagem antiga ou se acabou
        ImGui::Dummy(ImVec2(0, S(10.0f)));
        const float ty = ImGui::GetCursorPosY();
        if (ImGui::GetScrollY() < ty + S(30.0f)) {
            const std::string top = msg_snap->has_more_older ? std::string("Carregando mensagens antigas...")
                : msgs.size() >= kMaxChannelMessagesInRam ? std::string("As mensagens mais antigas continuam guardadas no servidor")
                : "Este é o começo de #" + active_text_ch->name;
            if (font_small_) ImGui::PushFont(font_small_);
            const std::string cut = TruncateToWidth(top, feed_avail_w - S(40.0f));
            const ImVec2 tp = ImGui::GetCursorScreenPos();
            dl->AddText(ImVec2(std::round(tp.x + (feed_avail_w - ImGui::CalcTextSize(cut.c_str()).x) * 0.5f), tp.y), kColTextMuted, cut.c_str());
            if (font_small_) ImGui::PopFont();
        }
        ImGui::Dummy(ImVec2(0, S(20.0f)));
    } else {
        ImGui::Dummy(ImVec2(0, S(10.0f)));
    }

    // Identificadores próprios em minúsculas uma vez por quadro, para destacar @menções rápido
    std::string self_h_low = snap.self_account.handle;
    for (char& c : self_h_low) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    std::string self_u_low = core_->Config().username;
    for (char& c : self_u_low) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));

    uint64_t prev_author = UINT64_MAX;
    int64_t prev_ts = 0;
    int64_t prev_day = -1;
    const int64_t now_epoch_chat = NowEpochMs();
    const int64_t today_day_key = LocalDayKey(now_epoch_chat);
    const int64_t yesterday_day_key = LocalDayKey(now_epoch_chat - 86400000LL);
    const uint32_t now_ms_chat = NowSteadyMs();

    struct HoverMsgTarget {
        bool valid = false;
        const ChatMessage* msg = nullptr;
        float row_top = 0.0f;
        float row_bot = 0.0f;
        bool can_edit = false;
        bool can_pin = false;
        bool can_del = false;
    };
    HoverMsgTarget hover_target{};
    bool right_clicked_row_this_frame = false;
    const bool can_pin_channel = snap.self_account.is_app_owner ||
                                 GuildMemberHasPermission(*active_guild, snap.self_account.account_id,
                                                          snap.self_account.is_app_owner, Perm_ManageMessages);
    const uint64_t my_react_id = (snap.self_account.account_id != 0)
        ? snap.self_account.account_id
        : (0x8000000000000000ull | static_cast<uint64_t>(snap.self_peer_id));

    // Linha "Novas mensagens": lembra onde parou ao abrir o canal; marca como lido enquanto está aberto
    if (divider_tracked_cid_ != active_text_ch->id) {
        divider_tracked_cid_ = active_text_ch->id;
        new_msgs_after_id_ = core_->LastReadId(active_text_ch->id);
        if (!msgs.empty() && new_msgs_after_id_ >= msgs.back().id) new_msgs_after_id_ = 0;
    }
    if (!msgs.empty() && hwnd_ && GetForegroundWindow() == hwnd_) core_->SetLastReadId(active_text_ch->id, msgs.back().id);
    bool new_divider_drawn = false;
    float jump_target_y = -1.0f;
    // Página antiga chegou em cima (rolou até o topo): guarda onde a antiga primeira mensagem foi parar
    const bool same_channel_as_last = (active_text_ch->id == last_scrolled_channel_id_);
    const bool head_grew = same_channel_as_last && !msgs.empty() && last_chat_head_id_ != 0 &&
                           msgs.front().id != 0 && msgs.front().id < last_chat_head_id_;
    float old_head_new_y = -1.0f;
    float head_row_y = -1.0f;

    chat_rows_.Sync(msgs, active_text_ch->id, msg_snap.get());
    chat_rows_snap_ = msg_snap;
    chat_rows_.SetSelfNames(msgs, self_h_low, self_u_low);
    // O texto normalizado de cada mensagem fica guardado: digitar na busca não refaz tudo a cada quadro
    chat_rows_.ApplyFilter(msgs, search_filter_low);
    last_search_match_count_ = chat_rows_.matches();

    // Só desenha o que está na tela (com folga de meia tela para cada lado); do resto usa a altura já medida
    chat_rows_.SetLayoutKey(feed_avail_w, ImGui::GetFontSize());
    const float view_top = ImGui::GetScrollY();
    const float view_bottom = view_top + feed_h;
    const float view_margin = feed_h * 0.5f;

    text_sel_blocked_ = mouse_on_prev_bar || popup_blocking_feed;
    if (text_sel_msg_ != 0) {
        const ImGuiIO& tio = ImGui::GetIO();
        if (!ImGui::IsMouseDown(ImGuiMouseButton_Left)) text_sel_drag_ = false;
        // Com o cursor no campo e nada marcado nele, o Ctrl+C ainda é do trecho marcado na conversa
        const bool field_free = !tio.WantTextInput || (composer_.active && composer_.sel_start == composer_.sel_end);
        if (tio.KeyCtrl && ImGui::IsKeyPressed(ImGuiKey_C, false) && field_free && !text_sel_.empty()) {
            ImGui::SetClipboardText(text_sel_.c_str());
            ShowToast("Trecho copiado!", ToastKind::Success, 1600);
        }
        if (!popup_blocking_feed && ImGui::IsMouseClicked(ImGuiMouseButton_Left)) { // clicou em qualquer lugar: desfaz
            text_sel_msg_ = 0;
            text_sel_.clear();
            text_sel_drag_ = false;
        }
    }

    // Quanto as mensagens acima da parte visível cresceram neste quadro (foto que chegou, edição, reação)
    float grew_above = 0.0f;

    ImGui::PushID("##msg_rows");
    for (size_t mi = 0; mi < msgs.size(); ++mi) {
        const auto& m = msgs[mi];
        ChatRow& row = chat_rows_[mi];
        if (!row.match) continue;
        const int64_t cur_day = row.day_key;
        if (m.timestamp_ms > 0 && cur_day != prev_day) {
            prev_day = cur_day;
            prev_author = UINT64_MAX; // Sempre mostra o cabeçalho completo depois do separador de data
            ImGui::Dummy(ImVec2(0, S(8.0f)));
            ImVec2 dp = ImGui::GetCursorScreenPos();
            std::string dlabel = FormatDateDayLabel(m.timestamp_ms, today_day_key, yesterday_day_key);
            if (font_small_) ImGui::PushFont(font_small_);
            ImVec2 dsz = ImGui::CalcTextSize(dlabel.c_str());
            float pw = dsz.x + S(20.0f);
            float ph = dsz.y + S(6.0f);
            float cx = dp.x + feed_avail_w * 0.5f;
            float my = std::round(dp.y + ph * 0.5f);
            dl->AddLine(ImVec2(dp.x + S(20.0f), my), ImVec2(cx - pw * 0.5f - S(8.0f), my), kColHairline, 1.0f);
            dl->AddLine(ImVec2(cx + pw * 0.5f + S(8.0f), my), ImVec2(dp.x + feed_avail_w - S(20.0f), my), kColHairline, 1.0f);
            dl->AddRectFilled(ImVec2(cx - pw * 0.5f, dp.y), ImVec2(cx + pw * 0.5f, dp.y + ph), kColCardBg, ph * 0.5f);
            dl->AddRect(ImVec2(cx - pw * 0.5f, dp.y), ImVec2(cx + pw * 0.5f, dp.y + ph), kColBorderPane, ph * 0.5f, 0, 1.0f);
            dl->AddText(ImVec2(std::round(cx - dsz.x * 0.5f), std::round(dp.y + S(3.0f))), kColTextMuted, dlabel.c_str());
            ImGui::Dummy(ImVec2(feed_avail_w, ph + S(4.0f)));
            if (font_small_) ImGui::PopFont();
        }

        if (!new_divider_drawn && new_msgs_after_id_ != 0 && m.id > new_msgs_after_id_ && search_filter_low.empty()) {
            new_divider_drawn = true;
            prev_author = UINT64_MAX;
            ImGui::Dummy(ImVec2(0, S(6.0f)));
            ImVec2 np = ImGui::GetCursorScreenPos();
            if (font_small_) ImGui::PushFont(font_small_);
            const char* nl = "NOVAS MENSAGENS";
            ImVec2 nsz = ImGui::CalcTextSize(nl);
            const float ny = std::round(np.y + nsz.y * 0.5f);
            dl->AddLine(ImVec2(np.x + S(20.0f), ny), ImVec2(np.x + feed_avail_w - nsz.x - S(34.0f), ny), kColRed, 1.0f);
            dl->AddText(ImVec2(np.x + feed_avail_w - nsz.x - S(24.0f), np.y), kColRed, nl);
            if (font_small_) ImGui::PopFont();
            ImGui::Dummy(ImVec2(feed_avail_w, nsz.y + S(2.0f)));
        }
        if (jump_to_msg_id_ == m.id) jump_target_y = ImGui::GetCursorPosY();
        if (mi == 0) head_row_y = ImGui::GetCursorPosY();
        if (head_grew && m.id == last_chat_head_id_) old_head_new_y = ImGui::GetCursorPosY();

        // Nunca agrupa respostas, para o cabeçalho da resposta sempre aparecer claramente
        bool grouped = (m.reply_to_id == 0 && row.author_key == prev_author && (m.timestamp_ms - prev_ts) < 180000);
        const float row_y0 = ImGui::GetCursorPosY();
        const bool must_draw = editing_msg_id_ == m.id ||
                               (!pending_autoplay_voice_file_id_.empty() && !m.attachments.empty());
        if (!must_draw && CanSkipChatRow(row, grouped, row_y0, view_top, view_bottom, view_margin)) {
            ImGui::SetCursorPosY(row_y0 + row.height);
            prev_author = row.author_key;
            prev_ts = m.timestamp_ms;
            continue;
        }
        if (!grouped) ImGui::Dummy(ImVec2(0, S(8.0f)));

        PushId64(m.id);
        dl->ChannelsSplit(2);
        dl->ChannelsSetCurrent(1);

        ImVec2 row_start = ImGui::GetCursorScreenPos();
        const float row_top = row_start.y - S(2.0f);
        if (flash_msg_id_ == m.id && static_cast<int32_t>(flash_msg_until_ms_ - now_ms_chat) > 0) {
            dl->AddRectFilled(ImVec2(row_start.x + S(4.0f), row_top), ImVec2(row_start.x + S(7.0f), row_top + S(40.0f)),
                              kColAmber, S(1.5f));
        }

        // Cabeçalho de citação ao responder outra mensagem
        if (m.reply_to_id != 0) {
            ImGui::SetCursorPosX(S(68.0f));
            ImVec2 rp = ImGui::GetCursorScreenPos();
            if (font_small_) ImGui::PushFont(font_small_);
            // Uma linha só e sem abrir spoiler (a prévia vem crua do servidor; com \n a citação ocupava várias linhas)
            std::string rstr = "> " + (m.reply_author.empty() ? std::string("Mensagem") : m.reply_author) +
                               ": " + ChatPreviewLine(m.reply_preview, 200);
            std::string rtrunc = TruncateToWidth(rstr, std::max(S(100.0f), feed_avail_w - S(96.0f)));
            // Cotovelo de ligação discreto entre a resposta e a coluna do avatar
            dl->AddLine(ImVec2(row_start.x + S(38.0f), rp.y + S(14.0f)),
                        ImVec2(row_start.x + S(38.0f), rp.y + S(6.0f)), kColBorderElev, 1.5f);
            dl->AddLine(ImVec2(row_start.x + S(38.0f), rp.y + S(6.0f)),
                        ImVec2(rp.x - S(6.0f), rp.y + S(6.0f)), kColBorderElev, 1.5f);
            ImGui::TextColored(ImGui::ColorConvertU32ToFloat4(kColTextMuted), "%s", rtrunc.c_str());
            if (ImGui::IsItemHovered()) {
                ImGui::SetMouseCursor(ImGuiMouseCursor_Hand);
                icons::ShowItemTooltip("Ir até a mensagem respondida");
            }
            if (ImGui::IsItemClicked()) jump_to_msg_id_ = m.reply_to_id;
            if (font_small_) ImGui::PopFont();
            row_start = ImGui::GetCursorScreenPos();
        }

        if (!grouped) {
            const float avr = S(18.0f);
            ImVec2 av_c(row_start.x + S(38.0f), row_start.y + avr);

            PeerInfo author_peer{};
            bool author_is_self = (m.author_id == snap.self_peer_id && snap.self_peer_id != 0) ||
                                  (snap.self_account.account_id != 0 && m.author_account_id == snap.self_account.account_id);
            bool found_live = false;
            if (author_is_self) {
                author_peer = BuildSelfPeerInfo(snap);
                found_live = true;
            } else {
                for (const auto& p : snap.peers) {
                    if ((m.author_account_id != 0 && p.account_id == m.author_account_id) ||
                        (m.author_id != 0 && p.id == m.author_id)) {
                        author_peer = p;
                        found_live = true;
                        break;
                    }
                }
            }
            if (!found_live && m.author_account_id != 0) {
                for (const auto& gm : active_guild->members) {
                    if (gm.account_id == m.author_account_id) {
                        author_peer.account_id = gm.account_id;
                        author_peer.handle = gm.handle;
                        author_peer.username = gm.username.empty() ? m.author_name : gm.username;
                        author_peer.accent_color = gm.accent_color;
                        author_peer.banner_color = gm.banner_color;
                        author_peer.custom_status = gm.custom_status;
                        author_peer.bio = gm.bio;
                        author_peer.avatar_hash = gm.avatar_hash;
                        author_peer.banner_hash = gm.banner_hash;
                        author_peer.is_app_owner = gm.is_app_owner;
                        author_peer.online = false;
                        found_live = true;
                        break;
                    }
                }
            }
            if (!found_live) {
                author_peer.id = m.author_id;
                author_peer.account_id = m.author_account_id;
                author_peer.username = m.author_name;
                author_peer.accent_color = m.author_color;
                author_peer.banner_color = m.author_color;
            }

            ImGui::SetCursorScreenPos(ImVec2(av_c.x - avr, av_c.y - avr));
            if (ImGui::InvisibleButton("##chat_av", ImVec2(avr * 2.0f, avr * 2.0f))) {
                OpenProfilePopout(author_peer, author_is_self, ImVec2(av_c.x + avr + S(12.0f), row_start.y), false);
            }
            if (ImGui::IsItemHovered()) ImGui::SetMouseCursor(ImGuiMouseCursor_Hand);
            DrawUserAvatar(dl, av_c, avr, author_peer.accent_color, author_peer.username,
                           author_peer.avatar_hash, font_semibold_, now_ms_chat);

            uint32_t name_rgb = found_live ? ResolveMemberDisplayColor(*active_guild, author_peer) : m.author_color;
            ImGui::SetCursorScreenPos(ImVec2(row_start.x + S(68.0f), row_start.y));
            if (font_semibold_) ImGui::PushFont(font_semibold_);
            ImVec2 npos = ImGui::GetCursorScreenPos();
            // No chat estreito ao lado da call o nome comprido encurta para a hora (e o "Fixada") caberem
            const std::string shown_name = TruncateToWidth(author_peer.username, std::max(S(60.0f), feed_avail_w - S(m.pinned ? 184.0f : 120.0f)));
            ImVec2 nsz = ImGui::CalcTextSize(shown_name.c_str());
            ImGui::SetNextItemAllowOverlap(); // nome comprido passa por baixo da barra "Reagir/Responder": o clique é dela
            if (ImGui::InvisibleButton("##chat_name", ImVec2(std::max(nsz.x, S(16.0f)) + S(2.0f), std::max(nsz.y, S(14.0f))))) {
                OpenProfilePopout(author_peer, author_is_self, ImVec2(npos.x + nsz.x + S(12.0f), npos.y), false);
            }
            bool nhov = ImGui::IsItemHovered();
            if (nhov) ImGui::SetMouseCursor(ImGuiMouseCursor_Hand);
            dl->AddText(npos, RgbToImU32(name_rgb), shown_name.c_str());
            if (nhov) {
                dl->AddLine(ImVec2(npos.x, npos.y + nsz.y - 1.0f), ImVec2(npos.x + nsz.x, npos.y + nsz.y - 1.0f),
                            RgbToImU32(name_rgb), 1.0f);
            }
            if (font_semibold_) ImGui::PopFont();

            if (IsBotPeerId(m.author_id)) {
                // Selo "BOT" ao lado do nome do GABBOT (bot de música do servidor)
                ImGui::SameLine(0, S(6.0f));
                if (font_small_) ImGui::PushFont(font_small_);
                const ImVec2 bp = ImGui::GetCursorScreenPos();
                const ImVec2 bts = ImGui::CalcTextSize("BOT");
                const ImVec2 bsz(bts.x + S(10.0f), bts.y + S(2.0f));
                ImGui::Dummy(bsz);
                dl->AddRectFilled(ImVec2(bp.x, bp.y + S(2.0f)), ImVec2(bp.x + bsz.x, bp.y + S(2.0f) + bsz.y),
                                  IM_COL32(88, 101, 242, 255), S(4.0f));
                dl->AddText(ImVec2(bp.x + S(5.0f), bp.y + S(3.0f)), IM_COL32(255, 255, 255, 255), "BOT");
                if (font_small_) ImGui::PopFont();
            }

            ImGui::SameLine(0, S(8.0f));
            if (font_small_) ImGui::PushFont(font_small_);
            ImGui::TextColored(ImGui::ColorConvertU32ToFloat4(kColTextMuted), "%s", FormatTimeHHMM(m.timestamp_ms).c_str());
            if (ImGui::IsItemHovered()) icons::ShowItemTooltip(FormatFullDate(m.timestamp_ms).c_str());
            if (m.pinned) {
                ImGui::SameLine(0, S(8.0f));
                ImGui::TextColored(ImGui::ColorConvertU32ToFloat4(kColAmber), "[Fixada]");
            }
            if (font_small_) ImGui::PopFont();
        }

        const float text_wrap_x = std::max(S(140.0f), feed_avail_w - S(24.0f));
        if (editing_msg_id_ != 0 && editing_msg_id_ == m.id) {
            ImGui::SetCursorPosX(S(68.0f));
            ImGui::SetNextItemWidth(std::max(S(140.0f), feed_avail_w - S(94.0f)));
            if (focus_edit_input_) {
                ImGui::SetWindowFocus();
                ImGui::SetKeyboardFocusHere();
                focus_edit_input_ = false;
            }
            // Multilinha como o campo de mensagem: Enter salva, Shift+Enter quebra a linha, e o texto comprido
            // quebra sozinho na borda em vez de sumir para a direita
            if (PasteTooBig(edit_input_, buf_edit_msg_, sizeof(buf_edit_msg_))) {
                ShowToast("O texto colado não cabe na mensagem.", ToastKind::Error, 2600);
            }
            const bool save_edit = InputTextWrapped("##edit_msg_in", buf_edit_msg_, sizeof(buf_edit_msg_),
                                                    std::max(S(140.0f), feed_avail_w - S(94.0f)), 10,
                                                    ImGui::GetStyle().FramePadding, edit_input_);
            DrawItemFocusBorder(S(7.0f));
            // Só se não há janela por cima (o Esc dela cancelava a edição junto); o foco volta para o campo de mensagem
            if (ImGui::IsKeyPressed(ImGuiKey_Escape) &&
                !ImGui::IsPopupOpen("", ImGuiPopupFlags_AnyPopupId | ImGuiPopupFlags_AnyPopupLevel)) {
                editing_msg_id_ = 0;
                focus_chat_input_ = true;
            }
            ImGui::SetCursorPosX(S(68.0f));
            if (font_small_) ImGui::PushFont(font_small_);
            PushPrimaryBtnStyle();
            if (ImGui::SmallButton("Salvar") || save_edit) {
                // Sem mudança (ou só espaço no fim) não manda nada: senão a mensagem ganhava "(editada)" à toa
                std::string new_txt = buf_edit_msg_;
                while (!new_txt.empty() && (new_txt.back() == '\n' || new_txt.back() == '\r' || new_txt.back() == ' ')) {
                    new_txt.pop_back();
                }
                if (new_txt.size() > kChatMessageMaxBytes) {
                    ShowToast("Mensagem grande demais (" + std::to_string(new_txt.size()) + " de " +
                                  std::to_string(kChatMessageMaxBytes) + "). Corte um pouco para salvar.",
                              ToastKind::Error, 3600);
                    focus_edit_input_ = true; // continua editando (antes a edição sumia sem aviso)
                } else if (new_txt.empty() && m.attachments.empty()) {
                    // Apagou o texto todo: a edição fechava e a mensagem continuava lá, sem explicação
                    const uint64_t gid = active_guild->id, cid = active_text_ch->id, mid = m.id;
                    RequestConfirm("Apagar mensagem", "Você tirou todo o texto. Quer apagar a mensagem?", "Apagar",
                                   [this, gid, cid, mid]() { core_->DeleteChatMessage(gid, cid, mid); });
                    editing_msg_id_ = 0;
                } else {
                    new_txt = ReplaceEmojiNames(new_txt); // :fogo: vira o emoji, como ao enviar
                    const bool changed = !new_txt.empty() && new_txt != m.content;
                    if (changed && !core_->EditChatMessage(active_guild->id, active_text_ch->id, m.id, new_txt)) {
                        focus_edit_input_ = true; // sem conexão: o texto continua no campo
                    } else {
                        if (changed) ShowToast("Mensagem editada!", ToastKind::Success, 1800);
                        editing_msg_id_ = 0;
                    }
                }
            }
            if (ImGui::IsItemHovered()) ImGui::SetMouseCursor(ImGuiMouseCursor_Hand);
            PopPrimaryBtnStyle();
            ImGui::SameLine(0, S(8.0f));
            if (ImGui::SmallButton("Cancelar")) {
                editing_msg_id_ = 0;
            }
            if (ImGui::IsItemHovered()) ImGui::SetMouseCursor(ImGuiMouseCursor_Hand);
            if (font_small_) ImGui::PopFont();
        } else if (!m.content.empty()) {
            ImGui::SetCursorPosX(S(68.0f));
            if (row.is_poll) {
                RenderPollMessage(m, active_guild->id, active_text_ch->id, snap, std::max(S(140.0f), text_wrap_x - S(68.0f)));
            } else {
                // Spoiler ||assim||: tarja até clicar
                const bool revealed = !row.has_spoiler || revealed_spoilers_.count(m.id) > 0;
                ImGui::BeginGroup();
                const std::string link = RenderChatText(row, m, std::max(S(140.0f), text_wrap_x - S(68.0f)), revealed,
                                                        self_h_low, self_u_low);
                ImGui::EndGroup();
                if (!link.empty() && ImGui::IsMouseReleased(ImGuiMouseButton_Right)) ctx_menu_link_ = link;
                if (!revealed && link.empty() && ImGui::IsItemHovered()) {
                    ImGui::SetMouseCursor(ImGuiMouseCursor_Hand);
                    icons::ShowItemTooltip("Clique para ver o spoiler");
                    if (ImGui::IsMouseClicked(ImGuiMouseButton_Left)) {
                        if (revealed_spoilers_.size() > 500) revealed_spoilers_.clear();
                        revealed_spoilers_.insert(m.id);
                    }
                }
            }
            if (m.edited && row.is_poll) {
                ImGui::SetCursorPosX(S(68.0f));
                if (font_small_) ImGui::PushFont(font_small_);
                ImGui::TextColored(ImGui::ColorConvertU32ToFloat4(kColTextMuted), "(editada)");
                if (font_small_) ImGui::PopFont();
            }

            // Convite gabcord:// ganha botão (os links abrem clicando neles no texto); dentro de spoiler fechado não aparece
            const bool spoiler_closed = row.has_spoiler && revealed_spoilers_.count(m.id) == 0;
            const std::vector<std::string>& links = spoiler_closed ? row.links_masked : row.links;
            for (size_t li = 0; li < links.size(); ++li) {
                const std::string& found_url = links[li];
                if (found_url.rfind("gabcord://", 0) != 0) continue;
                ImGui::PushID(static_cast<int>(li) + 5200);
                ImGui::SetCursorPosX(S(68.0f));
                if (font_small_) ImGui::PushFont(font_small_);
                std::string ulbl = "Entrar no convite: " +
                                   TruncateToWidth(found_url, std::max(S(100.0f), feed_avail_w - S(170.0f)));
                ImGui::PushStyleColor(ImGuiCol_Button, ImGui::ColorConvertU32ToFloat4(kColSidebarBg));
                ImGui::PushStyleColor(ImGuiCol_ButtonHovered, ImGui::ColorConvertU32ToFloat4(kColHoverRow));
                ImGui::PushStyleColor(ImGuiCol_Text, ImGui::ColorConvertU32ToFloat4(kColBlurpleHov));
                ImGui::PushStyleVar(ImGuiStyleVar_FrameRounding, S(6.0f));
                ImGui::PushStyleVar(ImGuiStyleVar_FramePadding, ImVec2(S(8.0f), S(3.0f)));
                if (ImGui::Button((ulbl + "##open_url").c_str())) {
                    HandleExternalInviteLink(found_url);
                }
                if (ImGui::IsItemHovered()) ImGui::SetMouseCursor(ImGuiMouseCursor_Hand);
                ImGui::PopStyleVar(2);
                ImGui::PopStyleColor(3);
                if (font_small_) ImGui::PopFont();
                ImGui::PopID();
            }
        }

        // Renderiza anexos de arquivo e imagem (cards de arquivo sem limite de tamanho + prévias inline de imagem/GIF!)
        for (size_t ai = 0; ai < m.attachments.size(); ++ai) {
            const auto& att = m.attachments[ai];
            ImGui::PushID(static_cast<int>(ai) + 600);
            ImGui::SetCursorPosX(S(68.0f));

            const float max_card_w = std::min(S(390.0f), std::max(S(210.0f), feed_w - S(96.0f)));
            std::string local_dl = core_->GetDownloadedFilePath(att.file_id);
            const FileTransferProgress* active_dl = nullptr;
            for (const auto& tr : all_transfers) {
                if (!tr.is_upload && tr.file_id == att.file_id && tr.active) {
                    active_dl = &tr;
                    break;
                }
            }

            // Menu do clique direito do anexo (o mesmo na foto e no cartão)
            const auto attachment_menu = [&]() {
                if (!BeginMenuPopup("##att_ctx", 0)) return;
                if (att.is_image && !att.thumb_hash.empty() && ImGui::MenuItem("Copiar foto")) {
                    // Sem baixar, só existe a prévia neste PC; baixada, vai no tamanho original
                    const std::string full = core_->GetDownloadedFilePath(att.file_id, true);
                    std::vector<uint8_t> prev;
                    core_->TryGetMediaBytes(att.thumb_hash, prev);
                    if (!CopyImageToClipboard(hwnd_, full, prev)) {
                        ShowToast("Não deu para copiar esta foto.", ToastKind::Error, 2600);
                    } else if (full.empty()) {
                        ShowToast("Prévia copiada. Baixe a foto para copiar no tamanho original.", ToastKind::Success, 3200);
                    } else {
                        ShowToast("Foto copiada!", ToastKind::Success, 1600);
                    }
                }
                if (ImGui::MenuItem("Baixar (pasta GABCORD)")) {
                    core_->DownloadChatFile(att);
                    ShowToast("Iniciando download: " + att.filename, ToastKind::Info);
                }
                if (ImGui::MenuItem("Salvar como...")) {
                    std::string dst;
                    if (SaveFileAsDialog(hwnd_, att.filename, dst)) {
                        core_->DownloadChatFile(att, dst);
                        ShowToast("Salvando: " + att.filename, ToastKind::Info);
                    }
                }
                if (!local_dl.empty()) {
                    ImGui::Separator();
                    if (ImGui::MenuItem("Abrir arquivo")) OpenChatFile(att);
                    if (ImGui::MenuItem("Mostrar na pasta")) {
                        std::string ver = core_->GetDownloadedFilePath(att.file_id, true);
                        if (!ver.empty()) OpenFileWithShell(ver, true);
                        else { core_->DownloadChatFile(att); ShowToast("Arquivo movido — baixando novamente...", ToastKind::Info); }
                    }
                }
                ImGui::EndPopup();
            };

            if (att.is_image && !att.thumb_hash.empty()) {
                uint32_t iw = 0, ih = 0;
                const uint32_t gif_before = media_cache_.NextGifChangeMs();
                ID3D11ShaderResourceView* psrv = ResolveChatPreviewSrv(att.thumb_hash, now_ms_chat, &iw, &ih);
                bool known = psrv || media_cache_.ChatPreviewSize(att.thumb_hash, iw, ih);
                if (!known && media_cache_.IsLoading(MediaKind::Preview, att.thumb_hash)) {
                    iw = 640; ih = 360; // abrindo pela primeira vez: guarda o lugar de um print de tela (16:9)
                    known = true;
                }
                if (known) {
                    const float sc = std::min({std::min(S(360.0f), max_card_w) / static_cast<float>(iw), S(260.0f) / static_cast<float>(ih), 1.0f});
                    const float dw = std::max(S(64.0f), std::round(static_cast<float>(iw) * sc));
                    const float dh = std::max(S(48.0f), std::round(static_cast<float>(ih) * sc));
                    const ImVec2 ip = ImGui::GetCursorScreenPos();
                    // As linhas logo acima e abaixo da tela também são montadas: GIF que ninguém vê não pede quadro
                    if (!ImGui::IsRectVisible(ip, ImVec2(ip.x + dw, ip.y + dh))) media_cache_.SetNextGifChangeMs(gif_before);
                    const ImVec2 ip1(ip.x + dw, ip.y + dh);
                    ImGui::SetNextItemAllowOverlap();
                    if (ImGui::InvisibleButton("##img_prev", ImVec2(dw, dh))) {
                        lightbox_att_ = att;
                        open_lightbox_ = true;
                    }
                    const bool ihov = ImGui::IsItemHovered();
                    if (ihov) ImGui::SetMouseCursor(ImGuiMouseCursor_Hand);
                    attachment_menu();
                    if (psrv) {
                        dl->AddImageRounded(reinterpret_cast<ImTextureID>(psrv), ip, ip1, ImVec2(0, 0), ImVec2(1, 1),
                                            IM_COL32(255, 255, 255, 255), S(10.0f));
                    } else {
                        dl->AddRectFilled(ip, ip1, kColCardBg, S(10.0f)); // recarregando: guarda o lugar
                    }
                    dl->AddRect(ip, ip1, ihov ? kColBlurple : kColBorderElev, S(10.0f), 0, 1.0f);
                    if (att.is_gif) {
                        ImVec2 gp(ip.x + S(8.0f), ip.y + S(8.0f));
                        dl->AddRectFilled(gp, ImVec2(gp.x + S(32.0f), gp.y + S(18.0f)), WithAlpha(kColRailBg, 220), S(4.0f));
                        if (font_small_) ImGui::PushFont(font_small_);
                        dl->AddText(ImVec2(gp.x + S(6.0f), gp.y + S(2.0f)), kColTextPrimary, "GIF");
                        if (font_small_) ImGui::PopFont();
                    }
                    if (!active_dl) {
                        // A foto já diz o que é: sem o cartão de arquivo repetido embaixo. Com o mouse em cima, o nome e
                        // o botão de baixar; o resto está no clique direito e em abrir a foto
                        const bool over = ImGui::IsWindowHovered() && ImGui::IsMouseHoveringRect(ip, ip1);
                        if (over && dw >= S(120.0f)) {
                            const float bh = S(34.0f);
                            dl->AddRectFilled(ImVec2(ip.x + 1.0f, ip1.y - bh), ImVec2(ip1.x - 1.0f, ip1.y - 1.0f), WithAlpha(kColRailBg, 225),
                                              S(10.0f), ImDrawFlags_RoundCornersBottom);
                            if (font_small_) ImGui::PushFont(font_small_);
                            const std::string sz = FormatHumanBytes(att.size_bytes);
                            const float szw = ImGui::CalcTextSize(sz.c_str()).x;
                            const float ty = ip1.y - bh + (bh - ImGui::GetTextLineHeight()) * 0.5f;
                            const std::string nm = TruncateToWidth(att.filename, dw - szw - S(64.0f));
                            dl->AddText(ImVec2(ip.x + S(10.0f), ty), kColTextPrimary, nm.c_str());
                            dl->AddText(ImVec2(ip1.x - S(40.0f) - szw, ty), kColTextMuted, sz.c_str());
                            if (font_small_) ImGui::PopFont();
                            ImGui::SetCursorScreenPos(ImVec2(ip1.x - S(32.0f), ip1.y - bh + S(4.0f)));
                            if (icons::IconButton("##img_dl", ImVec2(S(26.0f), S(26.0f)), 0, kColBlurple,
                                                  [this, has = !local_dl.empty()](ImDrawList* d, ImVec2 c, bool) {
                                                      if (has) icons::DrawFolder(d, c, S(14.0f), kColTextPrimary);
                                                      else icons::DrawDownload(d, c, S(14.0f), kColTextPrimary);
                                                  }, local_dl.empty() ? "Baixar foto" : "Mostrar na pasta", S(6.0f))) {
                                const std::string ver = local_dl.empty() ? std::string() : core_->GetDownloadedFilePath(att.file_id, true);
                                if (!ver.empty()) {
                                    OpenFileWithShell(ver, true);
                                } else {
                                    core_->DownloadChatFile(att);
                                    ShowToast("Baixando " + att.filename + "...", ToastKind::Info);
                                }
                            }
                        }
                        ImGui::SetCursorScreenPos(ImVec2(ip.x, ip1.y + S(6.0f)));
                        ImGui::PopID();
                        continue;
                    }
                    ImGui::SetCursorScreenPos(ImVec2(ip.x, ip1.y + S(6.0f)));
                }
            }

            const bool is_music = IsChatMusicFilename(att.filename) && att.size_bytes <= kChatMusicMaxBytes;
            if (IsVoiceAudioFilename(att.filename) || is_music) {
                // Card caprichado de mensagem de voz inline estilo Discord/WhatsApp (download automático em 1 clique + forma de onda interativa de 32 barras!)
                auto format_mmss = [](uint32_t ms) -> std::string {
                    uint32_t sec = (ms + 499u) / 1000u;
                    char b[24];
                    std::snprintf(b, sizeof(b), "%u:%02u", sec / 60u, sec % 60u);
                    return b;
                };

                VoiceNoteCache::Info vinfo;
                if (!local_dl.empty()) vinfo = voice_notes_.Get(att.file_id, local_dl);
                const bool vready = !local_dl.empty() && vinfo.state == VoiceNoteCache::State::Ready;
                const bool vfailed = !local_dl.empty() && vinfo.state == VoiceNoteCache::State::Failed;
                // Ouvir a partir de frac: baixa antes se precisar. WAV que o app não sabe abrir vai para o tocador do Windows
                const auto listen = [&](float frac) {
                    if (local_dl.empty()) {
                        pending_autoplay_voice_file_id_ = att.file_id;
                        core_->DownloadChatFile(att);
                    } else if (vfailed) {
                        OpenFileWithShell(local_dl, false);
                    } else if (!voice_notes_.WaitingPlay(att.file_id)) {
                        voice_notes_.RequestPlay(att.file_id, local_dl, frac);
                    }
                };
                if (pending_autoplay_voice_file_id_ == att.file_id && !local_dl.empty()) {
                    pending_autoplay_voice_file_id_.clear();
                    if (!vfailed) listen(0.0f);
                }

                const auto vp_state = core_->Audio().GetVoiceNotePlaybackState();
                const bool is_this_active = (vp_state.active_id == att.file_id);
                const bool is_this_playing = is_this_active && vp_state.playing;
                const float play_prog = is_this_active ? vp_state.progress : 0.0f;

                const float vcard_w = std::min(S(392.0f), max_card_w);
                const float vcard_h = S(66.0f);
                ImVec2 vp0 = ImGui::GetCursorScreenPos();
                ImVec2 vp1(vp0.x + vcard_w, vp0.y + vcard_h);

                dl->AddRectFilled(vp0, vp1, kColCardBg, S(12.0f));
                dl->AddRect(vp0, vp1, is_this_playing ? kColBlurple : kColBorderElev, S(12.0f), 0, is_this_playing ? 1.5f : 1.0f);

                // Botão circular de Play / Pause de 40px à esquerda
                const float pbtn_sz = S(40.0f);
                ImGui::SetCursorScreenPos(ImVec2(vp0.x + S(12.0f), std::round(vp0.y + (vcard_h - pbtn_sz) * 0.5f)));
                if (icons::IconButton("##vn_play", ImVec2(pbtn_sz, pbtn_sz),
                                      is_this_playing ? kColBlurpleHov : kColBlurple,
                                      kColBlurpleHov,
                                      [this, is_this_playing, active_dl](ImDrawList* d, ImVec2 c, bool) {
                                          if (active_dl) {
                                              icons::DrawCloseX(d, c, S(14.0f), IM_COL32(255, 255, 255, 255));
                                          } else if (is_this_playing) {
                                              icons::DrawPause(d, c, S(17.0f), IM_COL32(255, 255, 255, 255));
                                          } else {
                                              icons::DrawPlay(d, c, S(17.0f), IM_COL32(255, 255, 255, 255));
                                          }
                                      },
                                      active_dl ? "Cancelar download" : (is_this_playing ? "Pausar áudio" : "Ouvir mensagem de áudio"),
                                      pbtn_sz * 0.5f)) {
                    if (active_dl) {
                        core_->CancelFileTransfer(active_dl->transfer_id);
                        if (pending_autoplay_voice_file_id_ == att.file_id) pending_autoplay_voice_file_id_.clear();
                    } else if (is_this_active) {
                        core_->Audio().TogglePauseVoiceNote();
                    } else {
                        listen(0.0f);
                    }
                }

                // Trilha interativa de forma de onda de 32 barras para navegar no áudio
                const float wave_x0 = vp0.x + S(62.0f);
                const float wave_w = std::max(S(96.0f), vcard_w - S(110.0f));
                const float wave_y0 = vp0.y + S(11.0f);
                const float wave_h = S(26.0f);
                ImGui::SetCursorScreenPos(ImVec2(wave_x0, wave_y0));
                ImGui::SetNextItemAllowOverlap();
                ImGui::InvisibleButton("##vn_scrub", ImVec2(wave_w, wave_h));
                const bool whov = ImGui::IsItemHovered();
                const bool wact = ImGui::IsItemActive();
                if (whov || wact) ImGui::SetMouseCursor(ImGuiMouseCursor_Hand);
                if (wact && ImGui::IsMouseDown(ImGuiMouseButton_Left)) {
                    float frac = std::clamp((ImGui::GetIO().MousePos.x - wave_x0) / std::max(1.0f, wave_w), 0.0f, 0.995f);
                    if (is_this_active) {
                        core_->Audio().SeekVoiceNote(frac);
                    } else if (!active_dl && (!vfailed || ImGui::IsItemClicked())) {
                        listen(frac);
                    }
                }
                if (BeginMenuPopup("##vn_ctx", 0)) {
                    if (ImGui::MenuItem("Salvar áudio como...")) {
                        std::string dst;
                        if (SaveFileAsDialog(hwnd_, att.filename, dst)) {
                            core_->DownloadChatFile(att, dst);
                            ShowToast("Salvando áudio...", ToastKind::Info);
                        }
                    }
                    if (!local_dl.empty() && ImGui::MenuItem("Mostrar na pasta")) {
                        OpenFileWithShell(local_dl, true);
                    }
                    ImGui::EndPopup();
                }

                static constexpr float kDefaultWave[32] = {
                    0.22f, 0.45f, 0.72f, 0.58f, 0.34f, 0.85f, 0.96f, 0.64f,
                    0.40f, 0.52f, 0.78f, 0.92f, 0.68f, 0.36f, 0.28f, 0.62f,
                    0.88f, 0.74f, 0.48f, 0.30f, 0.56f, 0.82f, 0.94f, 0.70f,
                    0.44f, 0.60f, 0.76f, 0.50f, 0.32f, 0.46f, 0.38f, 0.24f
                };
                const float dl_prog = (active_dl && active_dl->total_bytes > 0)
                                          ? std::clamp(static_cast<float>(active_dl->bytes_done) / static_cast<float>(active_dl->total_bytes), 0.0f, 1.0f)
                                          : 0.0f;
                const float bar_slot = wave_w / 32.0f;
                const float bar_w = std::max(S(2.4f), bar_slot * 0.58f);
                const float bar_cy = wave_y0 + wave_h * 0.5f;
                for (int bi = 0; bi < 32; ++bi) {
                    const float amp = vready ? vinfo.bars[static_cast<size_t>(bi)] : kDefaultWave[bi];
                    const float bh = std::max(S(4.0f), amp * wave_h);
                    const float bx0 = wave_x0 + static_cast<float>(bi) * bar_slot + (bar_slot - bar_w) * 0.5f;
                    const float bfrac = (static_cast<float>(bi) + 0.5f) / 32.0f;
                    ImU32 bcol = kColBorderElev;
                    if (active_dl) {
                        bcol = (bfrac <= dl_prog) ? kColGreen : kColBorderElev;
                    } else if (is_this_active && bfrac <= play_prog) {
                        bcol = kColBlurpleHov;
                    } else if (whov) {
                        bcol = kColTextMuted;
                    }
                    dl->AddRectFilled(ImVec2(bx0, bar_cy - bh * 0.5f),
                                      ImVec2(bx0 + bar_w, bar_cy + bh * 0.5f),
                                      bcol, bar_w * 0.5f);
                }

                // Linha de metadados embaixo (duração / tempo de reprodução ao vivo)
                if (font_small_) ImGui::PushFont(font_small_);
                std::string vmeta;
                // Áudio gravado no app não precisa do nome do arquivo; música e o resto, sim
                std::string vtitle = "Mensagem de áudio";
                const uint32_t guess_ms = VoiceNoteDurationFromSize(att.filename, att.size_bytes);
                if (is_music || att.filename.rfind("audio_", 0) != 0) vtitle = TruncateToWidth(att.filename, wave_w - S(150.0f));
                if (active_dl) {
                    char pb[48];
                    std::snprintf(pb, sizeof(pb), "Carregando áudio... %.0f%%", dl_prog * 100.0f);
                    vmeta = pb;
                } else if (vready) {
                    if (is_this_active) {
                        vmeta = format_mmss(vp_state.position_ms) + " / " + format_mmss(vinfo.duration_ms);
                    } else {
                        vmeta = vtitle + "  •  " + format_mmss(vinfo.duration_ms);
                    }
                } else if (vfailed) {
                    vmeta = (is_music ? vtitle : std::string("Áudio em outro formato")) + "  •  Clique para abrir no Windows";
                } else {
                    vmeta = vtitle + "  •  " + (local_dl.empty() ? (guess_ms ? format_mmss(guess_ms) : FormatHumanBytes(att.size_bytes)) + "  •  Clique para ouvir" : std::string("Abrindo..."));
                }
                std::string vm_trunc = TruncateToWidth(vmeta, wave_w);
                dl->AddText(ImVec2(wave_x0, vp0.y + S(42.0f)), is_this_playing ? kColTextPrimary : kColTextMuted, vm_trunc.c_str());
                if (font_small_) ImGui::PopFont();

                // Botão compacto de Download / Pasta à direita
                ImGui::SetCursorScreenPos(ImVec2(vp1.x - S(38.0f), std::round(vp0.y + (vcard_h - S(28.0f)) * 0.5f)));
                if (icons::IconButton("##vn_dl", ImVec2(S(28.0f), S(28.0f)), kColActiveRow, kColHoverRow,
                                      [this, has_local = !local_dl.empty()](ImDrawList* d, ImVec2 c, bool h) {
                                          if (has_local) icons::DrawFolder(d, c, S(14.0f), h ? kColTextPrimary : kColTextSecondary);
                                          else icons::DrawDownload(d, c, S(14.5f), h ? kColTextPrimary : kColTextSecondary);
                                      },
                                      local_dl.empty() ? "Baixar áudio" : "Mostrar áudio na pasta", S(6.0f))) {
                    if (!local_dl.empty()) {
                        std::string ver = core_->GetDownloadedFilePath(att.file_id, true);
                        if (!ver.empty()) OpenFileWithShell(ver, true);
                        else core_->DownloadChatFile(att);
                    } else {
                        core_->DownloadChatFile(att);
                        ShowToast("Baixando áudio...", ToastKind::Info);
                    }
                }

                ImGui::SetCursorScreenPos(ImVec2(vp0.x, vp0.y + vcard_h + S(4.0f)));
                ImGui::PopID();
                continue;
            }

            // Card de arquivo L3 elevado e caprichado estilo Discord
            ImVec2 fp = ImGui::GetCursorScreenPos();
            const float fch = active_dl ? S(72.0f) : S(58.0f);
            dl->AddRectFilled(fp, ImVec2(fp.x + max_card_w, fp.y + fch), kColCardBg, S(10.0f));
            dl->AddRect(fp, ImVec2(fp.x + max_card_w, fp.y + fch), kColBorderElev, S(10.0f), 0, 1.0f);

            // Selo com ícone de arquivo + extensão à esquerda
            ImVec2 ib0(fp.x + S(10.0f), fp.y + S(10.0f));
            ImVec2 ib1(ib0.x + S(38.0f), ib0.y + S(38.0f));
            dl->AddRectFilled(ib0, ib1, WithAlpha(kColBlurple, 44), S(8.0f));
            dl->AddRect(ib0, ib1, WithAlpha(kColBlurple, 125), S(8.0f), 0, 1.0f);
            icons::DrawFile(dl, ImVec2((ib0.x + ib1.x) * 0.5f, (ib0.y + ib1.y) * 0.5f), S(20.0f), kColBlurpleHov);

            float text_x = fp.x + S(58.0f);
            float right_btns_w = !local_dl.empty() ? S(74.0f) : S(42.0f);
            float max_fn_w = std::max(S(80.0f), max_card_w - S(68.0f) - right_btns_w);
            if (font_semibold_) ImGui::PushFont(font_semibold_);
            std::string fn_trunc = TruncateToWidth(att.filename, max_fn_w);
            dl->AddText(ImVec2(text_x, fp.y + S(11.0f)), kColTextPrimary, fn_trunc.c_str());
            if (font_semibold_) ImGui::PopFont();

            if (font_small_) ImGui::PushFont(font_small_);
            std::string meta = FileExtensionUpper(att.filename) + "  •  " + FormatHumanBytes(att.size_bytes);
            if (!local_dl.empty()) meta += "  •  Baixado";
            const bool readable = IsTextFilename(att.filename) && att.size_bytes <= kTextPreviewMaxFile;
            const bool reading = readable && text_preview_id_ == att.file_id;
            if (readable) meta += reading ? "  •  Clique para fechar" : "  •  Clique para ler";
            dl->AddText(ImVec2(text_x, fp.y + S(31.0f)), !local_dl.empty() ? kColGreen : kColTextMuted, meta.c_str());
            if (font_small_) ImGui::PopFont();

            // Retângulo invisível de hover sobre o nome do arquivo, para o tooltip com o nome completo + menu de contexto Salvar como
            ImGui::SetCursorScreenPos(ImVec2(text_x, fp.y + S(8.0f)));
            ImGui::SetNextItemAllowOverlap();
            if (ImGui::InvisibleButton("##att_info", ImVec2(max_fn_w, S(40.0f))) && readable) ToggleTextPreview(att);
            if (readable && ImGui::IsItemHovered()) ImGui::SetMouseCursor(ImGuiMouseCursor_Hand);
            if (ImGui::IsItemHovered() && fn_trunc != att.filename) {
                std::string sz_sub = FormatHumanBytes(att.size_bytes) + " · clique direito para mais opções";
                icons::ShowItemTooltip(att.filename.c_str(), sz_sub.c_str());
            }
            attachment_menu();

            // Botões de ação à direita
            if (active_dl) {
                ImGui::SetCursorScreenPos(ImVec2(fp.x + max_card_w - S(38.0f), fp.y + S(13.0f)));
                if (icons::IconButton("##att_cancel", ImVec2(S(28.0f), S(28.0f)), 0, IM_COL32(218, 55, 60, 190),
                                      [this](ImDrawList* d, ImVec2 c, bool h) {
                                          icons::DrawCloseX(d, c, S(13.0f), h ? IM_COL32(255, 255, 255, 255) : kColRed);
                                      }, "Cancelar download", S(6.0f))) {
                    core_->CancelFileTransfer(active_dl->transfer_id);
                }
                float pct = (active_dl->total_bytes > 0)
                                ? std::clamp(static_cast<float>(active_dl->bytes_done) / static_cast<float>(active_dl->total_bytes), 0.0f, 1.0f)
                                : 0.0f;
                ImVec2 pb0(fp.x + S(12.0f), fp.y + fch - S(12.0f));
                ImVec2 pb1(fp.x + max_card_w - S(12.0f), fp.y + fch - S(6.0f));
                dl->AddRectFilled(pb0, pb1, kColInputBg, S(3.0f));
                dl->AddRectFilled(pb0, ImVec2(pb0.x + (pb1.x - pb0.x) * pct, pb1.y), kColBlurple, S(3.0f));
            } else if (!local_dl.empty()) {
                ImGui::SetCursorScreenPos(ImVec2(fp.x + max_card_w - S(72.0f), fp.y + S(14.0f)));
                if (icons::IconButton("##att_open", ImVec2(S(28.0f), S(28.0f)), kColActiveRow, kColBlurple,
                                      [this](ImDrawList* d, ImVec2 c, bool) {
                                          icons::DrawFullscreen(d, c, S(13.0f), kColTextPrimary);
                                      }, "Abrir arquivo", S(6.0f))) {
                    OpenChatFile(att);
                }
                ImGui::SetCursorScreenPos(ImVec2(fp.x + max_card_w - S(38.0f), fp.y + S(14.0f)));
                if (icons::IconButton("##att_dir", ImVec2(S(28.0f), S(28.0f)), kColActiveRow, kColHoverRow,
                                      [this](ImDrawList* d, ImVec2 c, bool h) {
                                          icons::DrawFolder(d, c, S(14.0f), h ? kColTextPrimary : kColTextSecondary);
                                      }, "Mostrar na pasta", S(6.0f))) {
                    std::string ver = core_->GetDownloadedFilePath(att.file_id, true);
                    if (!ver.empty()) OpenFileWithShell(ver, true);
                    else { core_->DownloadChatFile(att); ShowToast("Arquivo movido — baixando novamente...", ToastKind::Info); }
                }
            } else {
                ImGui::SetCursorScreenPos(ImVec2(fp.x + max_card_w - S(40.0f), fp.y + S(14.0f)));
                if (icons::IconButton("##att_dl", ImVec2(S(30.0f), S(30.0f)), kColActiveRow, kColBlurple,
                                      [this](ImDrawList* d, ImVec2 c, bool) {
                                          icons::DrawDownload(d, c, S(15.0f), kColTextPrimary);
                                      }, "Baixar arquivo (clique direito: Salvar como)", S(7.0f))) {
                    core_->DownloadChatFile(att);
                    ShowToast("Baixando " + att.filename + "...", ToastKind::Info);
                }
            }

            ImGui::SetCursorScreenPos(ImVec2(fp.x, fp.y + fch + S(4.0f)));
            if (reading) RenderTextPreview(att, local_dl, max_card_w);
            ImGui::PopID();
        }

        // Pílulas de reação (voto de enquete não conta: aparece no cartão dela, e deixava um vão embaixo)
        const bool has_pills = std::any_of(m.reactions.begin(), m.reactions.end(), [](const MessageReaction& r) {
            return !r.actor_ids.empty() && PollOptionFromKey(r.emoji) < 0;
        });
        if (has_pills) {
            const uint64_t my_react_id = (snap.self_account.account_id != 0)
                ? snap.self_account.account_id
                : (0x8000000000000000ull | static_cast<uint64_t>(snap.self_peer_id));
            auto resolve_actor_name = [&](uint64_t aid) -> std::string {
                if (aid == my_react_id) return core_->Config().username;
                if ((aid & 0x8000000000000000ull) != 0) {
                    uint32_t pid = static_cast<uint32_t>(aid & 0x7FFFFFFFull);
                    for (const auto& p : snap.peers) if (p.id == pid) return p.username;
                } else {
                    for (const auto& p : snap.peers) if (p.account_id == aid) return p.username;
                    for (const auto& gm : active_guild->members) if (gm.account_id == aid) return gm.username;
                }
                return "Membro";
            };

            ImGui::SetCursorPosX(S(68.0f));
            float rx_off = 0.0f;
            const float max_rx_w = std::max(S(140.0f), feed_avail_w - S(92.0f));
            const float ph = S(26.0f);
            if (font_small_) ImGui::PushFont(font_small_);
            for (size_t ri = 0; ri < m.reactions.size(); ++ri) {
                const auto& r = m.reactions[ri];
                if (r.actor_ids.empty() || PollOptionFromKey(r.emoji) >= 0) continue; // votos de enquete aparecem no card
                bool i_reacted = std::find(r.actor_ids.begin(), r.actor_ids.end(), my_react_id) != r.actor_ids.end();
                char cnt_buf[16];
                std::snprintf(cnt_buf, sizeof(cnt_buf), "%zu", r.actor_ids.size());
                ImVec2 csz = ImGui::CalcTextSize(cnt_buf);
                float pw = S(16.0f) + S(14.0f) + csz.x + S(10.0f);
                if (rx_off > 0.0f && rx_off + pw > max_rx_w) {
                    ImGui::SetCursorPosX(S(68.0f));
                    rx_off = 0.0f;
                } else if (rx_off > 0.0f) {
                    ImGui::SameLine(0, S(6.0f));
                }
                ImGui::PushID(static_cast<int>(ri) + 7200);
                ImVec2 rp = ImGui::GetCursorScreenPos();
                if (ImGui::InvisibleButton("##react_pill", ImVec2(pw, ph))) {
                    core_->ToggleMessageReaction(active_guild->id, active_text_ch->id, m.id, r.emoji);
                }
                bool rhov = ImGui::IsItemHovered();
                if (rhov) {
                    ImGui::SetMouseCursor(ImGuiMouseCursor_Hand);
                    std::string who;
                    const size_t lim = std::min<size_t>(r.actor_ids.size(), 6u);
                    for (size_t wi = 0; wi < lim; ++wi) {
                        if (wi > 0) who += ", ";
                        who += resolve_actor_name(r.actor_ids[wi]);
                    }
                    if (r.actor_ids.size() > lim) {
                        who += " +" + std::to_string(r.actor_ids.size() - lim);
                    }
                    who += i_reacted ? " · clique para remover" : " · clique para reagir";
                    icons::ShowItemTooltip(icons::ReactionLabel(r.emoji.c_str()), who.c_str());
                }
                ImU32 rbg = i_reacted ? ((kColBlurple & 0x00FFFFFFu) | IM_COL32(0, 0, 0, rhov ? 76 : 54))
                                      : (rhov ? kColHoverRow : kColCardBg);
                ImU32 rbd = i_reacted ? kColBlurpleHov : (rhov ? kColBorderElev : kColBorderPane);
                dl->AddRectFilled(rp, ImVec2(rp.x + pw, rp.y + ph), rbg, ph * 0.5f);
                dl->AddRect(rp, ImVec2(rp.x + pw, rp.y + ph), rbd, ph * 0.5f, 0, 1.0f);
                icons::DrawReactionIcon(dl, ImVec2(rp.x + S(14.0f), rp.y + ph * 0.5f), S(14.5f), r.emoji.c_str());
                dl->AddText(ImVec2(rp.x + S(26.0f), std::round(rp.y + (ph - csz.y) * 0.5f)),
                            i_reacted ? kColTextPrimary : kColTextSecondary, cnt_buf);
                rx_off += pw + S(6.0f);
                ImGui::PopID();
            }
            if (font_small_) ImGui::PopFont();
            ImGui::Dummy(ImVec2(0, S(2.0f)));
        }

        const float row_bot = ImGui::GetCursorScreenPos().y + S(1.0f);
        const bool in_row_rect = feed_hovered && !popup_blocking_feed &&
                                 mouse_p.x >= feed_wp.x && mouse_p.x <= feed_wp.x + feed_avail_w &&
                                 mouse_p.y >= row_top && mouse_p.y < row_bot;
        const bool sticky_this = (hovered_msg_id_ == m.id) &&
                                 (mouse_on_prev_bar || (feed_hovered && !popup_blocking_feed && ImGui::IsMouseDown(ImGuiMouseButton_Left)));
        const bool popup_this = (ctx_menu_msg_id_ == m.id && ImGui::IsPopupOpen("##msg_row_ctx")) ||
                                (reaction_picker_msg_id_ == m.id && ImGui::IsPopupOpen("##ReactPickerPopup"));
        const bool row_hov = sticky_this || (!mouse_on_prev_bar && in_row_rect) || popup_this;

        bool is_msg_author = (snap.self_peer_id != 0 && m.author_id == snap.self_peer_id) ||
                             (snap.self_account.account_id != 0 && m.author_account_id == snap.self_account.account_id);
        bool can_edit_msg = !m.content.empty() && (is_msg_author || snap.self_account.is_app_owner);
        bool can_pin_msg = can_pin_channel;
        bool can_del_msg = is_msg_author || can_pin_msg;

        // Menção a quem usa o app ou a @everyone (palavra inteira: "@gab" não acende para "@gabriel")
        const bool is_mentioned_row = row.mentions_self;

        // Destaque da linha (tom de @menção OU tom de hover) + horário na margem para mensagens agrupadas
        dl->ChannelsSetCurrent(0);
        if (is_mentioned_row) {
            dl->AddRectFilled(ImVec2(feed_wp.x + S(8.0f), row_top),
                              ImVec2(feed_wp.x + feed_avail_w - S(12.0f), row_bot),
                              IM_COL32(240, 178, 50, row_hov ? 32 : 20), S(6.0f));
            dl->AddRectFilled(ImVec2(feed_wp.x + S(8.0f), row_top),
                              ImVec2(feed_wp.x + S(11.0f), row_bot),
                              kColAmber, S(2.0f));
        } else if (row_hov) {
            dl->AddRectFilled(ImVec2(feed_wp.x + S(8.0f), row_top),
                              ImVec2(feed_wp.x + feed_avail_w - S(12.0f), row_bot),
                              IM_COL32(255, 255, 255, 13), S(6.0f));
        }
        if (row_hov && grouped) {
            if (font_small_) ImGui::PushFont(font_small_);
            std::string hhmm = FormatTimeHHMM(m.timestamp_ms);
            dl->AddText(ImVec2(feed_wp.x + S(20.0f), row_start.y + S(2.0f)), kColTextMuted, hhmm.c_str());
            if (font_small_) ImGui::PopFont();
        }
        dl->ChannelsMerge();

        if ((sticky_this || (!mouse_on_prev_bar && in_row_rect)) && editing_msg_id_ != m.id) {
            if (!hover_target.valid || sticky_this) {
                hover_target.valid = true;
                hover_target.msg = &m;
                hover_target.row_top = row_top;
                hover_target.row_bot = row_bot;
                hover_target.can_edit = can_edit_msg;
                hover_target.can_pin = can_pin_msg;
                hover_target.can_del = can_del_msg;
            }
        }

        if (in_row_rect && ImGui::IsMouseReleased(ImGuiMouseButton_Right) &&
            !ImGui::IsPopupOpen("", ImGuiPopupFlags_AnyPopupId)) {
            ctx_menu_msg_id_ = m.id;
            right_clicked_row_this_frame = true;
        }

        ImGui::PopID();

        const float new_row_h = ImGui::GetCursorPosY() - row_y0;
        const float known_h = row.height >= 0.0f ? row.height : row.old_height;
        if (known_h >= 0.0f && row.height_grouped == grouped && row_y0 + known_h <= view_top) grew_above += new_row_h - known_h;
        row.old_height = -1.0f;
        row.height = new_row_h;
        row.height_grouped = grouped;
        prev_author = row.author_key;
        prev_ts = m.timestamp_ms;
    }
    // Marca o fim do feed: o ImGui só conta a altura do que foi desenhado, e a rolagem até o fim mira o último item
    // (o cartão de arquivo termina fora de um item, e a borda de baixo dele ficava cortada)
    if (!msgs.empty()) ImGui::Dummy(ImVec2(0.0f, S(4.0f)));
    ImGui::PopID(); // "##msg_rows"

    if (!search_filter_low.empty() && chat_rows_.matches() == 0) {
        ImGui::SetCursorPos(ImVec2(S(20.0f), S(20.0f)));
        ImGui::TextColored(ImGui::ColorConvertU32ToFloat4(kColTextMuted),
                           "Nenhuma mensagem encontrada para \"%s\".", buf_chat_search_);
    }

    const float feed_content_h = ImGui::GetCursorPosY();

    // Rolagem inteligente e controle de não lidas abaixo (roda enquanto o cursor está naturalmente no fim do feed!)
    if (active_text_ch->id != last_scrolled_channel_id_) {
        if (search_filter_low.empty()) ImGui::SetScrollHereY(1.0f);
        last_scrolled_channel_id_ = active_text_ch->id;
        last_chat_msg_count_ = msgs.size();
        chat_at_bottom_ = true;
        chat_unread_below_ = 0;
        force_scroll_bottom_ = false;
    } else if (force_scroll_bottom_) {
        ImGui::SetScrollHereY(1.0f);
        force_scroll_bottom_ = false;
        chat_at_bottom_ = true;
        chat_unread_below_ = 0;
        last_chat_msg_count_ = msgs.size();
    } else if (msgs.size() != last_chat_msg_count_ || (!msgs.empty() && msgs.back().id != last_chat_tail_id_)) {
        // Conta só as que chegaram embaixo: a página antiga que entra em cima não é "nova mensagem"
        int new_below = 0;
        for (auto it = msgs.rbegin(); it != msgs.rend() && it->id > last_chat_tail_id_; ++it) ++new_below;
        if (chat_at_bottom_) {
            if (search_filter_low.empty()) ImGui::SetScrollHereY(1.0f);
            chat_unread_below_ = 0;
        } else {
            chat_unread_below_ += new_below;
            // Mantém na tela a mensagem que estava sendo lida (antes pulava para o topo da página nova)
            if (head_grew && old_head_new_y >= 0.0f && last_chat_head_y_ >= 0.0f && search_filter_low.empty()) {
                ImGui::SetScrollY(std::max(0.0f, ImGui::GetScrollY() + (old_head_new_y - last_chat_head_y_)));
            }
        }
        last_chat_msg_count_ = msgs.size();
    } else if (chat_at_bottom_ && search_filter_low.empty() &&
               (std::fabs(feed_content_h - last_feed_content_h_) > 0.5f || std::fabs(feed_h - last_feed_h_) > 0.5f) &&
               ImGui::GetScrollY() >= last_feed_scroll_max_ - S(70.0f)) {
        // A foto da última mensagem chegou, alguém reagiu ou apareceu o "digitando": continua no fim da conversa
        ImGui::SetScrollHereY(1.0f);
    } else if (!chat_at_bottom_ && std::fabs(grew_above) > 0.5f) {
        // Uma foto carregou (ou alguém editou) acima do que está na tela: o texto que você lê não sai do lugar
        ImGui::SetScrollY(std::max(0.0f, ImGui::GetScrollY() + grew_above));
    }
    last_feed_content_h_ = feed_content_h;
    last_feed_h_ = feed_h;
    last_feed_scroll_max_ = ImGui::GetScrollMaxY();
    last_chat_tail_id_ = msgs.empty() ? 0 : msgs.back().id;
    last_chat_head_id_ = msgs.empty() ? 0 : msgs.front().id;
    last_chat_head_y_ = search_filter_low.empty() ? head_row_y : -1.0f;

    // Pular até a mensagem (resposta, fixada): rola para ela e marca com uma faixa por um instante
    if (jump_to_msg_id_ != 0 && !search_filter_low.empty()) {
        // Com a busca aberta as posições são as da lista filtrada (a conversa rolava para o lugar errado): fecha a busca
        // e rola no próximo quadro, já com todas as mensagens
        buf_chat_search_[0] = '\0';
        show_chat_search_ = false;
    } else if (jump_to_msg_id_ != 0) {
        if (jump_target_y >= 0.0f) {
            ImGui::SetScrollY(std::max(0.0f, jump_target_y - ImGui::GetWindowHeight() * 0.3f));
            chat_at_bottom_ = false;
            flash_msg_id_ = jump_to_msg_id_;
            flash_msg_until_ms_ = now_ms_chat + 1800;
            jump_to_msg_id_ = 0;
            jump_load_ms_ = 0;
        } else {
            // Não está na memória: busca as páginas antigas até chegar nela (antes só avisava que não dava)
            const uint64_t first_id = msgs.empty() ? 0 : msgs.front().id;
            const MissingMessage miss = ClassifyMissingMessage(jump_to_msg_id_, first_id, msg_snap->has_more_older);
            bool give_up = false;
            if (miss == MissingMessage::Deleted) {
                ShowToast("Essa mensagem foi apagada.", ToastKind::Info);
                give_up = true;
            } else if (miss == MissingMessage::TooOld) {
                ShowToast("Essa mensagem é antiga demais para abrir aqui.", ToastKind::Info);
                give_up = true;
            } else {
                if (jump_load_ms_ == 0) ShowToast("Buscando a mensagem no histórico...", ToastKind::Info);
                if (jump_load_ms_ == 0 || first_id != jump_load_head_id_) {
                    jump_load_ms_ = std::max(1u, now_ms_chat); // chegou página nova: zera a espera
                    jump_load_head_id_ = first_id;
                }
                core_->RequestOlderHistory(active_text_ch->guild_id, active_text_ch->id); // uma página por vez
                if (now_ms_chat - jump_load_ms_ > 10000u) {
                    ShowToast("Não deu para carregar o histórico agora. Tente de novo.", ToastKind::Error);
                    give_up = true;
                }
            }
            if (give_up) { jump_to_msg_id_ = 0; jump_load_ms_ = 0; }
        }
    }

    auto begin_reply_to = [&](const ChatMessage& tm) {
        replying_to_msg_id_ = tm.id;
        replying_to_author_ = tm.author_name;
        // Uma linha só, sem revelar spoiler e sem partir acento ao cortar
        replying_to_preview_ = ChatPreviewLine(tm.content, 80);
        if (replying_to_preview_.empty() && !tm.attachments.empty()) {
            replying_to_preview_ = ChatPreviewLine("[Anexo: " + tm.attachments[0].filename + "]", 80);
        }
        focus_chat_input_ = true;
    };

    // Apaga na hora com Shift (igual ao Discord); sem Shift pergunta antes
    auto delete_msg_now = [&](const ChatMessage& dm) {
        const uint64_t gid = active_guild->id;
        const uint64_t cid = active_text_ch->id;
        const uint64_t mid = dm.id;
        auto do_delete = [this, gid, cid, mid]() {
            if (!core_->DeleteChatMessage(gid, cid, mid)) return;
            if (editing_msg_id_ == mid) editing_msg_id_ = 0;
            if (replying_to_msg_id_ == mid) replying_to_msg_id_ = 0;
            if (hovered_msg_id_ == mid) hovered_msg_id_ = 0;
            if (ctx_menu_msg_id_ == mid) ctx_menu_msg_id_ = 0;
            ShowToast("Mensagem apagada!", ToastKind::Info, 1800);
        };
        if (ImGui::GetIO().KeyShift) {
            do_delete();
            return;
        }
        std::string prev = ChatPreviewLine(dm.content, 120);
        if (prev.empty() && !dm.attachments.empty()) prev = ChatPreviewLine("[Anexo: " + dm.attachments[0].filename + "]", 120);
        RequestConfirm("Apagar mensagem", "Apagar esta mensagem de " + dm.author_name + "?\n\n\"" + prev +
                       "\"\n\nDica: segure Shift ao clicar para apagar sem esta pergunta.",
                       "Apagar", std::move(do_delete));
    };

    // Abre o único menu de contexto do feed quando uma linha recebeu clique direito
    if (right_clicked_row_this_frame && ctx_menu_msg_id_ != 0 && !ImGui::IsPopupOpen("##msg_row_ctx") &&
        !ImGui::IsPopupOpen("", ImGuiPopupFlags_AnyPopupId)) {
        ImGui::OpenPopup("##msg_row_ctx");
    }

    // Barra de ações flutuante do hover — desenhada UMA VEZ, DEPOIS de todas as linhas, para ficar bem por cima e NUNCA perder cliques!
    if (hover_target.valid && hover_target.msg && !popup_blocking_feed) {
        const ChatMessage& hm = *hover_target.msg;
        const float ib_sz = S(30.0f);
        const float ib_gap = S(2.0f);
        const bool searching = !search_filter_low.empty();
        int n_btns = searching ? 3 : 2; // Reagir + Responder (+ Ver na conversa, nos resultados da busca)
        if (hover_target.can_edit) ++n_btns;
        if (hover_target.can_pin) ++n_btns;
        if (!hm.content.empty()) ++n_btns;
        if (hover_target.can_del) ++n_btns;

        const float bar_h = S(36.0f);
        const float bar_w = static_cast<float>(n_btns) * ib_sz + static_cast<float>(n_btns - 1) * ib_gap + S(8.0f);
        const float min_by = feed_wp.y + S(4.0f);
        const float max_by = std::max(min_by, feed_wp.y + feed_h - bar_h - S(4.0f));
        const float ideal_by = (hover_target.row_bot - hover_target.row_top < bar_h)
                                   ? (hover_target.row_top + (hover_target.row_bot - hover_target.row_top - bar_h) * 0.5f)
                                   : (hover_target.row_top - S(4.0f));

        ImVec2 bp(std::round(std::max(feed_wp.x + S(70.0f), feed_wp.x + feed_avail_w - bar_w - S(16.0f))),
                  std::round(std::clamp(ideal_by, min_by, max_by)));

        hovered_msg_id_ = hm.id;
        hovered_msg_bar_min_ = bp;
        hovered_msg_bar_max_ = ImVec2(bp.x + bar_w, bp.y + bar_h);

        DrawSoftShadow(dl, bp, hovered_msg_bar_max_, S(8.0f), dpi_scale_ * 0.45f);
        dl->AddRectFilled(bp, hovered_msg_bar_max_, kColCardBg, S(8.0f));
        dl->AddRect(bp, hovered_msg_bar_max_, kColBorderElev, S(8.0f), 0, 1.0f);

        ImGui::PushID("##msg_hover_bar");
        PushId64(hm.id);
        float bx = bp.x + S(4.0f);
        float by = bp.y + S(3.0f);

        if (searching) {
            ImGui::SetCursorScreenPos(ImVec2(bx, by));
            if (icons::IconButton("##q_goto", ImVec2(ib_sz, ib_sz), 0, kColHoverRow,
                                  [this](ImDrawList* d, ImVec2 c, bool h) {
                                      icons::DrawChatBubble(d, c, S(16.0f), h ? kColTextPrimary : kColTextSecondary);
                                  }, "Ver na conversa", S(6.0f))) {
                jump_to_msg_id_ = hm.id;
            }
            bx += ib_sz + ib_gap;
        }

        ImGui::SetCursorScreenPos(ImVec2(bx, by));
        if (icons::IconButton("##q_react", ImVec2(ib_sz, ib_sz), 0, kColHoverRow,
                              [this](ImDrawList* d, ImVec2 c, bool h) {
                                  icons::DrawSmilePlus(d, c, S(16.5f), h ? kColTextPrimary : kColTextSecondary);
                              }, "Adicionar reação", S(6.0f))) {
            reaction_picker_msg_id_ = hm.id;
            reaction_picker_anchor_ = ImVec2(bp.x + bar_w, bp.y + bar_h + S(4.0f));
            open_reaction_picker_ = true;
        }
        bx += ib_sz + ib_gap;

        ImGui::SetCursorScreenPos(ImVec2(bx, by));
        if (icons::IconButton("##q_rep", ImVec2(ib_sz, ib_sz), 0, kColHoverRow,
                              [this](ImDrawList* d, ImVec2 c, bool h) {
                                  icons::DrawReply(d, c, S(16.5f), h ? kColTextPrimary : kColTextSecondary);
                              }, "Responder mensagem", S(6.0f))) {
            begin_reply_to(hm);
        }
        bx += ib_sz + ib_gap;

        if (hover_target.can_edit) {
            ImGui::SetCursorScreenPos(ImVec2(bx, by));
            if (icons::IconButton("##q_ed", ImVec2(ib_sz, ib_sz), 0, kColHoverRow,
                                  [this](ImDrawList* d, ImVec2 c, bool h) {
                                      icons::DrawEdit(d, c, S(16.0f), h ? kColTextPrimary : kColTextSecondary);
                                  }, "Editar mensagem", S(6.0f))) {
                BeginEditMessage(hm);
            }
            bx += ib_sz + ib_gap;
        }
        if (hover_target.can_pin) {
            ImGui::SetCursorScreenPos(ImVec2(bx, by));
            if (icons::IconButton("##q_pn", ImVec2(ib_sz, ib_sz), 0, kColHoverRow,
                                  [this, pinned = hm.pinned](ImDrawList* d, ImVec2 c, bool h) {
                                      icons::DrawPin(d, c, S(16.5f), pinned ? kColAmber : (h ? kColTextPrimary : kColTextSecondary));
                                  }, hm.pinned ? "Desafixar mensagem" : "Fixar mensagem", S(6.0f))) {
                if (core_->PinChatMessage(active_guild->id, active_text_ch->id, hm.id))
                    ShowToast(hm.pinned ? "Mensagem desafixada!" : "Mensagem fixada!", ToastKind::Success, 1800);
            }
            bx += ib_sz + ib_gap;
        }
        if (!hm.content.empty()) {
            ImGui::SetCursorScreenPos(ImVec2(bx, by));
            if (icons::IconButton("##q_cp", ImVec2(ib_sz, ib_sz), 0, kColHoverRow,
                                  [this](ImDrawList* d, ImVec2 c, bool h) {
                                      icons::DrawCopy(d, c, S(16.0f), h ? kColTextPrimary : kColTextSecondary);
                                  }, "Copiar texto", S(6.0f))) {
                ImGui::SetClipboardText(hm.content.c_str());
                ShowToast("Mensagem copiada!", ToastKind::Success, 1600);
            }
            bx += ib_sz + ib_gap;
        }
        if (hover_target.can_del) {
            ImGui::SetCursorScreenPos(ImVec2(bx, by));
            if (icons::IconButton("##q_del", ImVec2(ib_sz, ib_sz), 0, IM_COL32(218, 55, 60, 210),
                                  [this](ImDrawList* d, ImVec2 c, bool h) {
                                      icons::DrawTrash(d, c, S(16.0f), h ? IM_COL32(255, 255, 255, 255) : kColRed);
                                  }, "Apagar mensagem (Shift: sem perguntar)", S(6.0f))) {
                delete_msg_now(hm);
            }
        }
        ImGui::PopID();
        ImGui::PopID();
    } else if (!ImGui::IsMouseDown(ImGuiMouseButton_Left) && !popup_blocking_feed) {
        hovered_msg_id_ = 0;
    }

    // Menu de contexto único do feed para clique direito em mensagem
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(S(10.0f), S(10.0f)));
    if (ImGui::BeginPopup("##msg_row_ctx")) {
        const ChatMessage* cm = nullptr;
        for (const auto& item : msgs) {
            if (item.id == ctx_menu_msg_id_) { cm = &item; break; }
        }
        if (!cm) {
            ImGui::CloseCurrentPopup();
        } else {
            const bool is_author = (snap.self_peer_id != 0 && cm->author_id == snap.self_peer_id) ||
                                   (snap.self_account.account_id != 0 && cm->author_account_id == snap.self_account.account_id);
            const bool can_edit = !cm->content.empty() && (is_author || snap.self_account.is_app_owner);
            const bool can_pin = can_pin_channel;
            const bool can_del = is_author || can_pin;

            static constexpr const char* kCtxReacts[6] = { "like", "fire", "heart", "star", "check", "gg" };
            for (int ri = 0; ri < 6; ++ri) {
                if (ri > 0) ImGui::SameLine(0, S(4.0f));
                bool active_r = false;
                for (const auto& rx : cm->reactions) {
                    if (rx.emoji == kCtxReacts[ri] &&
                        std::find(rx.actor_ids.begin(), rx.actor_ids.end(), my_react_id) != rx.actor_ids.end()) {
                        active_r = true;
                        break;
                    }
                }
                ImGui::PushID(ri + 500);
                if (icons::IconButton("##ctx_r", ImVec2(S(30.0f), S(30.0f)),
                                      active_r ? WithAlpha(kColBlurple, 68) : kColCardInnerBg, kColHoverRow,
                                      [this, eid = kCtxReacts[ri]](ImDrawList* d, ImVec2 c, bool) {
                                          icons::DrawReactionIcon(d, c, S(16.0f), eid);
                                      }, icons::ReactionLabel(kCtxReacts[ri]), S(7.0f),
                                      active_r ? kColBlurpleHov : kColBorderPane)) {
                    core_->ToggleMessageReaction(active_guild->id, active_text_ch->id, cm->id, kCtxReacts[ri]);
                    ImGui::CloseCurrentPopup();
                }
                ImGui::PopID();
            }
            ImGui::Separator();
            if (ImGui::MenuItem("Responder")) {
                begin_reply_to(*cm);
            }
            if (can_edit && ImGui::MenuItem("Editar mensagem")) {
                BeginEditMessage(*cm);
            }
            if (can_pin && ImGui::MenuItem(cm->pinned ? "Desafixar mensagem" : "Fixar mensagem")) {
                if (core_->PinChatMessage(active_guild->id, active_text_ch->id, cm->id))
                    ShowToast(cm->pinned ? "Mensagem desafixada!" : "Mensagem fixada!", ToastKind::Success, 1800);
            }
            // Link do YouTube: manda o mesmo /play que a pessoa digitaria (o servidor confere se ela está na call)
            if (const std::string yt = FirstYoutubeLinkIn(cm->content); !yt.empty()) {
                const auto bot_cmd = [&](const char* cmd) {
                    if (snap.active_voice_channel_id == 0 || snap.active_voice_guild_id != active_guild->id) {
                        ShowToast("Entre numa call deste servidor para o GABBOT tocar.", ToastKind::Error);
                        return;
                    }
                    core_->SendChatMessage(active_guild->id, active_text_ch->id, std::string(cmd) + yt);
                };
                if (ImGui::MenuItem("Tocar no GABBOT")) bot_cmd("/play ");
                if (core_->ServerHasFeature(kServerFeatureGabbot2) && ImGui::MenuItem("Tocar logo depois da atual")) {
                    bot_cmd("/furar ");
                }
            }
            if (!ctx_menu_link_.empty() && ImGui::MenuItem("Copiar link")) {
                ImGui::SetClipboardText(ctx_menu_link_.c_str());
                ShowToast("Link copiado!", ToastKind::Success, 1600);
            }
            if (text_sel_msg_ == cm->id && !text_sel_.empty() && ImGui::MenuItem("Copiar seleção", "Ctrl+C")) {
                ImGui::SetClipboardText(text_sel_.c_str());
                ShowToast("Trecho copiado!", ToastKind::Success, 1600);
            }
            if (!cm->content.empty() && ImGui::MenuItem("Copiar texto")) {
                ImGui::SetClipboardText(cm->content.c_str());
                ShowToast("Mensagem copiada!", ToastKind::Success, 1600);
            }
            if (can_del) {
                ImGui::Separator();
                ImGui::PushStyleColor(ImGuiCol_Text, ImGui::ColorConvertU32ToFloat4(kColRed));
                if (ImGui::MenuItem("Apagar mensagem")) {
                    delete_msg_now(*cm);
                }
                ImGui::PopStyleColor();
            }
        }
        if (ImGui::IsKeyPressed(ImGuiKey_Escape)) ImGui::CloseCurrentPopup();
        ImGui::EndPopup();
    } else if (!ImGui::IsMouseDown(ImGuiMouseButton_Right)) {
        ctx_menu_msg_id_ = 0;
        ctx_menu_link_.clear();
    }
    ImGui::PopStyleVar();

    // Popover de reação rápida (ancorado certinho embaixo do botão Reagir da barra!)
    if (open_reaction_picker_) {
        ImGui::OpenPopup("##ReactPickerPopup");
        open_reaction_picker_ = false;
    }
    {
        const ImGuiViewport* vp_rp = ImGui::GetMainViewport();
        const float rp_w = S(260.0f);
        const float rp_h = S(54.0f);
        float rx_pos = std::clamp(reaction_picker_anchor_.x - rp_w,
                                  vp_rp->WorkPos.x + S(10.0f),
                                  std::max(vp_rp->WorkPos.x + S(10.0f), vp_rp->WorkPos.x + vp_rp->WorkSize.x - rp_w - S(10.0f)));
        float ry_pos = reaction_picker_anchor_.y;
        if (ry_pos + rp_h > vp_rp->WorkPos.y + vp_rp->WorkSize.y - S(10.0f)) {
            ry_pos = std::max(vp_rp->WorkPos.y + S(10.0f), reaction_picker_anchor_.y - rp_h - S(46.0f));
        }
        ImGui::SetNextWindowPos(ImVec2(std::round(rx_pos), std::round(ry_pos)), ImGuiCond_Appearing);
    }
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(S(10.0f), S(8.0f)));
    if (ImGui::BeginPopup("##ReactPickerPopup", ImGuiWindowFlags_NoMove)) {
        const ChatMessage* rm = nullptr;
        for (const auto& item : msgs) {
            if (item.id == reaction_picker_msg_id_) { rm = &item; break; }
        }
        // A mensagem foi apagada (ou saiu da memória) com o seletor aberto: fecha em vez de reagir no vazio
        if (!rm) ImGui::CloseCurrentPopup();
        static constexpr const char* kQuickReacts[6] = { "like", "fire", "heart", "star", "check", "gg" };
        for (int ri = 0; rm && ri < 6; ++ri) {
            if (ri > 0) ImGui::SameLine(0, S(6.0f));
            bool already = false;
            if (rm) {
                for (const auto& rx : rm->reactions) {
                    if (rx.emoji == kQuickReacts[ri] &&
                        std::find(rx.actor_ids.begin(), rx.actor_ids.end(), my_react_id) != rx.actor_ids.end()) {
                        already = true;
                        break;
                    }
                }
            }
            ImGui::PushID(ri + 900);
            if (icons::IconButton("##rp_btn", ImVec2(S(34.0f), S(34.0f)),
                                  already ? WithAlpha(kColBlurple, 68) : kColCardInnerBg, kColHoverRow,
                                  [this, eid = kQuickReacts[ri]](ImDrawList* d, ImVec2 c, bool) {
                                      icons::DrawReactionIcon(d, c, S(18.0f), eid);
                                  }, icons::ReactionLabel(kQuickReacts[ri]), S(8.0f),
                                  already ? kColBlurpleHov : kColBorderPane)) {
                if (reaction_picker_msg_id_ != 0) {
                    core_->ToggleMessageReaction(active_guild->id, active_text_ch->id, reaction_picker_msg_id_, kQuickReacts[ri]);
                }
                ImGui::CloseCurrentPopup();
            }
            ImGui::PopID();
        }
        if (ImGui::IsKeyPressed(ImGuiKey_Escape)) ImGui::CloseCurrentPopup();
        ImGui::EndPopup();
    }
    ImGui::PopStyleVar();

    const float scroll_y = ImGui::GetScrollY();
    const float scroll_max_y = ImGui::GetScrollMaxY();
    // Chegou ao topo rolando e o servidor tem mais antigas: pede a página anterior (uma por vez, só na chegada ao topo)
    static float s_prev_chat_scroll_y = 0.0f;
    if (scroll_max_y > 0.0f && scroll_y <= S(4.0f) && s_prev_chat_scroll_y > S(4.0f) &&
        msg_snap->has_more_older && search_filter_low.empty()) {
        core_->RequestOlderHistory(active_text_ch->guild_id, active_text_ch->id);
    }
    s_prev_chat_scroll_y = scroll_y;
    chat_at_bottom_ = (scroll_max_y <= S(16.0f)) || (scroll_y >= scroll_max_y - S(70.0f));
    if (chat_at_bottom_) chat_unread_below_ = 0;
    ImGui::EndChild();
    cur_pane_y += feed_h;

    // Pílula flutuante "Voltar para recentes" ancorada no centro inferior do feed quando rolado para cima (v2.2)
    if (!chat_at_bottom_ && search_filter_low.empty() && feed_h > S(140.0f)) {
        ImVec2 saved_after_feed = ImGui::GetCursorScreenPos();
        char jlbl[64];
        if (chat_unread_below_ > 0) {
            std::snprintf(jlbl, sizeof(jlbl), "%d %s", chat_unread_below_,
                          chat_unread_below_ == 1 ? "nova mensagem" : "novas mensagens");
        } else {
            std::snprintf(jlbl, sizeof(jlbl), "Voltar para recentes");
        }
        if (font_small_) ImGui::PushFont(font_small_);
        ImVec2 jsz = ImGui::CalcTextSize(jlbl);
        const float pill_h = S(32.0f);
        const float pill_w = jsz.x + S(44.0f);
        ImVec2 p0(std::round(feed_wp.x + (feed_w - pill_w) * 0.5f),
                  std::round(feed_wp.y + feed_h - pill_h - S(12.0f)));
        ImGui::SetCursorScreenPos(p0);
        if (ImGui::InvisibleButton("##jump_bottom_pill", ImVec2(pill_w, pill_h))) {
            force_scroll_bottom_ = true;
        }
        bool jhov = ImGui::IsItemHovered();
        if (jhov) ImGui::SetMouseCursor(ImGuiMouseCursor_Hand);
        ImDrawList* pdl = ImGui::GetWindowDrawList();
        DrawSoftShadow(pdl, p0, ImVec2(p0.x + pill_w, p0.y + pill_h), pill_h * 0.5f, dpi_scale_ * 0.65f);
        pdl->AddRectFilled(p0, ImVec2(p0.x + pill_w, p0.y + pill_h),
                           jhov ? kColBlurpleHov : kColBlurple, pill_h * 0.5f);
        icons::DrawArrowDown(pdl, ImVec2(p0.x + S(18.0f), p0.y + pill_h * 0.5f), S(14.0f), IM_COL32(255, 255, 255, 255));
        pdl->AddText(ImVec2(p0.x + S(31.0f), std::round(p0.y + (pill_h - jsz.y) * 0.5f)),
                     IM_COL32(255, 255, 255, 255), jlbl);
        if (font_small_) ImGui::PopFont();
        ImGui::SetCursorScreenPos(saved_after_feed);
    }

    // Linha do indicador de digitação com 3 pontinhos em onda animada (0% de CPU quando ninguém está digitando)
    if (!typing_text.empty()) {
        ImGui::SetCursorPosY(cur_pane_y);
        ImGui::BeginChild("##TypingRow", ImVec2(0, typing_bar_h), false, ImGuiWindowFlags_NoScrollbar);
        ImDrawList* tdl = ImGui::GetWindowDrawList();
        ImVec2 twp = ImGui::GetWindowPos();
        const float phase_t = static_cast<float>(NowSteadyMs() % 100000u) * 0.0075f;
        const float base_y = twp.y + typing_bar_h * 0.55f;
        for (int di = 0; di < 3; ++di) {
            float wave = std::sin(phase_t - static_cast<float>(di) * 0.85f);
            float dy = -std::max(0.0f, wave) * S(3.5f);
            uint8_t da = static_cast<uint8_t>(140 + static_cast<int>(std::max(0.0f, wave) * 115.0f));
            tdl->AddCircleFilled(ImVec2(twp.x + S(22.0f) + static_cast<float>(di) * S(8.5f), base_y + dy),
                                 S(2.9f), (kColBlurpleHov & 0x00FFFFFFu) | (static_cast<ImU32>(da) << 24), 12);
        }
        if (font_small_) ImGui::PushFont(font_small_);
        ImGui::SetCursorPos(ImVec2(S(50.0f), std::round((typing_bar_h - ImGui::GetTextLineHeight()) * 0.5f)));
        ImGui::TextColored(ImGui::ColorConvertU32ToFloat4(kColTextSecondary), "%s...", typing_text.c_str());
        if (font_small_) ImGui::PopFont();
        ImGui::EndChild();
        cur_pane_y += typing_bar_h;
    }

    // Banner de prévia da resposta ativa logo acima do campo de mensagem (só renderiza quando reply_bar_h já foi reservado neste quadro!)
    if (reply_bar_h > 0.0f && replying_to_msg_id_ != 0) {
        ImGui::SetCursorPosY(cur_pane_y);
        ImGui::PushStyleColor(ImGuiCol_ChildBg, ImGui::ColorConvertU32ToFloat4(kColSidebarBg));
        ImGui::BeginChild("##ReplyBar", ImVec2(0, reply_bar_h), false, ImGuiWindowFlags_NoScrollbar);
        ImDrawList* rdl = ImGui::GetWindowDrawList();
        ImVec2 rwp = ImGui::GetWindowPos();
        float rw = ImGui::GetWindowWidth();
        rdl->AddLine(rwp, ImVec2(rwp.x + rw, rwp.y), kColBorderPane, 1.0f);
        if (font_small_) ImGui::PushFont(font_small_);
        std::string rlbl = "Respondendo a " + replying_to_author_ + ": " + replying_to_preview_;
        rlbl = TruncateToWidth(rlbl, std::max(S(100.0f), rw - S(64.0f)));
        ImGui::SetCursorPos(ImVec2(S(18.0f), std::round((reply_bar_h - ImGui::GetTextLineHeight()) * 0.5f)));
        ImGui::TextColored(ImGui::ColorConvertU32ToFloat4(kColTextSecondary), "%s", rlbl.c_str());
        if (font_small_) ImGui::PopFont();
        ImGui::SetCursorPos(ImVec2(rw - S(34.0f), std::round((reply_bar_h - S(22.0f)) * 0.5f)));
        if (icons::IconButton("##rep_cancel", ImVec2(S(22.0f), S(22.0f)), 0, kColHoverRow,
                              [this](ImDrawList* d, ImVec2 c, bool h) {
                                  icons::DrawCloseX(d, c, S(10.0f), h ? kColTextPrimary : kColTextMuted);
                              }, "Cancelar resposta", S(5.0f))) {
            replying_to_msg_id_ = 0;
        }
        ImGui::EndChild();
        ImGui::PopStyleColor();
        cur_pane_y += reply_bar_h;
    }

    // Faixa de transferências ativas de upload / download (logo acima do campo de mensagem)
    if (!strip_transfers.empty()) {
        ImGui::SetCursorPosY(cur_pane_y);
        ImGui::BeginChild("##TransferStrip", ImVec2(0, transfer_strip_h), false, ImGuiWindowFlags_NoScrollbar);
        ImDrawList* tdl = ImGui::GetWindowDrawList();
        const float sw = ImGui::GetWindowWidth();
        const size_t show_n = std::min<size_t>(strip_transfers.size(), 3u);
        for (size_t i = 0; i < show_n; ++i) {
            const auto& tr = strip_transfers[i];
            ImGui::PushID(static_cast<int>(i) + 9300);
            ImGui::SetCursorPos(ImVec2(S(16.0f), S(4.0f) + static_cast<float>(i) * transfer_row_h));
            ImVec2 tp = ImGui::GetCursorScreenPos();
            float cw = sw - S(32.0f);
            float ch = transfer_row_h - S(5.0f);

            tdl->AddRectFilled(tp, ImVec2(tp.x + cw, tp.y + ch), kColCardBg, S(8.0f));
            tdl->AddRect(tp, ImVec2(tp.x + cw, tp.y + ch), tr.failed ? kColRed : kColBorderElev, S(8.0f), 0, 1.0f);

            float pct = (tr.total_bytes > 0)
                            ? std::clamp(static_cast<float>(tr.bytes_done) / static_cast<float>(tr.total_bytes), 0.0f, 1.0f)
                            : 0.0f;
            char stxt[192];
            if (tr.failed) {
                // O motivo quase sempre já começa com o nome do arquivo
                if (tr.error.rfind(tr.filename, 0) == 0) std::snprintf(stxt, sizeof(stxt), "%s", tr.error.c_str());
                else std::snprintf(stxt, sizeof(stxt), "%s — %s", tr.filename.c_str(),
                                   tr.error.empty() ? "Falha na transferência" : tr.error.c_str());
            } else if (tr.queued) {
                std::snprintf(stxt, sizeof(stxt), "%s %s  •  %s",
                              snap.conn_state == ConnectionState::Connected ? "Na fila:" : "Esperando a conexão:", tr.filename.c_str(),
                              FormatHumanBytes(tr.total_bytes).c_str());
            } else {
                std::snprintf(stxt, sizeof(stxt), "%s %s  •  %s / %s  •  %.1f MB/s (%.0f%%)",
                              tr.is_upload ? "Enviando:" : "Baixando:",
                              tr.filename.c_str(),
                              FormatHumanBytes(tr.bytes_done).c_str(),
                              FormatHumanBytes(tr.total_bytes).c_str(),
                              tr.speed_mbps, pct * 100.0f);
            }
            if (font_small_) ImGui::PushFont(font_small_);
            std::string strunc = TruncateToWidth(stxt, cw - S(tr.failed ? 76.0f : 46.0f));
            tdl->AddText(ImVec2(tp.x + S(12.0f), tp.y + S(6.0f)), tr.failed ? kColRed : kColTextPrimary, strunc.c_str());
            if (font_small_) ImGui::PopFont();

            ImVec2 pb0(tp.x + S(12.0f), tp.y + ch - S(9.0f));
            ImVec2 pb1(tp.x + cw - S(40.0f), tp.y + ch - S(4.0f));
            tdl->AddRectFilled(pb0, pb1, kColInputBg, S(2.5f));
            if (pct > 0.0f) tdl->AddRectFilled(pb0, ImVec2(pb0.x + (pb1.x - pb0.x) * pct, pb1.y),
                               tr.failed ? kColRed : (tr.is_upload ? kColBlurple : kColGreen), S(2.5f));

            if (tr.failed) {
                ImGui::SetCursorScreenPos(ImVec2(tp.x + cw - S(62.0f), tp.y + (ch - S(24.0f)) * 0.5f));
                if (icons::IconButton("##tr_retry", ImVec2(S(24.0f), S(24.0f)), 0, kColHoverRow,
                                      [this](ImDrawList* d, ImVec2 c, bool h) {
                                          icons::DrawRetry(d, c, S(13.0f), h ? kColTextPrimary : kColTextSecondary);
                                      }, "Tentar de novo", S(5.0f))) {
                    core_->RetryFileTransfer(tr.transfer_id);
                }
            }
            ImGui::SetCursorScreenPos(ImVec2(tp.x + cw - S(32.0f), tp.y + (ch - S(24.0f)) * 0.5f));
            if (icons::IconButton("##tr_x", ImVec2(S(24.0f), S(24.0f)), 0, kColHoverRow,
                                  [this](ImDrawList* d, ImVec2 c, bool h) {
                                      icons::DrawCloseX(d, c, S(11.0f), h ? kColTextPrimary : kColTextMuted);
                                  }, tr.active ? "Cancelar" : "Fechar", S(5.0f))) {
                if (tr.active) core_->CancelFileTransfer(tr.transfer_id);
                else core_->DismissFileTransfer(tr.transfer_id);
            }
            ImGui::PopID();
        }
        if (strip_transfers.size() > show_n) {
            const size_t more = strip_transfers.size() - show_n;
            if (font_small_) ImGui::PushFont(font_small_);
            ImGui::SetCursorPos(ImVec2(S(28.0f), S(5.0f) + static_cast<float>(show_n) * transfer_row_h));
            ImGui::AlignTextToFramePadding();
            ImGui::TextColored(ImGui::ColorConvertU32ToFloat4(kColTextMuted), more == 1 ? "e mais 1 arquivo" : "e mais %zu arquivos", more);
            ImGui::SameLine(0.0f, S(10.0f));
            if (ImGui::Button("Cancelar todos", ImVec2(0.0f, S(22.0f)))) {
                for (const auto& tr : strip_transfers) {
                    if (tr.active) core_->CancelFileTransfer(tr.transfer_id);
                    else core_->DismissFileTransfer(tr.transfer_id);
                }
            }
            if (font_small_) ImGui::PopFont();
        }
        ImGui::EndChild();
        cur_pane_y += transfer_strip_h;
    }
    if (pending_n != 0) {
        ImGui::SetCursorPosY(cur_pane_y);
        RenderPendingFiles(active_text_ch->id, pending_h);
        cur_pane_y += pending_h;
    }

    // Campo de mensagem flutuante arredondado com botões de 44px de anexar, formatar, digitar, gravar mensagem de voz e enviar!
    ImGui::SetCursorPosY(cur_pane_y);
    const bool composer_visible = ImGui::BeginChild("##Composer", ImVec2(0, composer_h), false, ImGuiWindowFlags_NoScrollbar);
    const float w = ImGui::GetWindowWidth();
    const float btn_sz = S(44.0f);
    const float cy = std::round((composer_h - btn_sz) * 0.5f);

    const bool is_recording_voice = core_->Audio().IsVoiceNoteRecording();
    if (is_recording_voice) {

        const uint32_t rec_ms = core_->Audio().GetVoiceNoteRecordingMs();
        // Com janela ou menu aberto, Enter e Esc são dele: Esc fechava a busca rápida e jogava fora a gravação
        const bool keys_free = !ImGui::IsPopupOpen("", ImGuiPopupFlags_AnyPopupId | ImGuiPopupFlags_AnyPopupLevel);
        // Esquerda: botão de cancelar gravação
        ImGui::SetCursorPos(ImVec2(S(16.0f), cy));
        if (icons::IconButton("##rec_cancel", ImVec2(btn_sz, btn_sz),
                              IM_COL32(218, 55, 60, 46), kColLiveRed,
                              [this](ImDrawList* d, ImVec2 c, bool h) {
                                  icons::DrawTrash(d, c, S(19.0f), h ? IM_COL32(255, 255, 255, 255) : kColRed);
                              }, "Cancelar gravação (ESC)", S(11.0f), IM_COL32(239, 71, 76, 130)) ||
            (keys_free && ImGui::IsKeyPressed(ImGuiKey_Escape, false))) {
            core_->Audio().CancelVoiceNoteRecording();
            ShowToast("Gravação cancelada.", ToastKind::Info, 1600);
        }

        // Centro: pílula com forma de onda animada ao vivo e cronômetro
        const float send_btn_w = S(128.0f);
        const float pill_w = std::max(S(140.0f), w - S(32.0f) - btn_sz - send_btn_w - S(18.0f));
        ImGui::SameLine(0.0f, S(9.0f));
        ImGui::SetCursorPosY(cy);
        ImVec2 rp0 = ImGui::GetCursorScreenPos();
        ImVec2 rp1(rp0.x + pill_w, rp0.y + btn_sz);
        ImDrawList* rdl = ImGui::GetWindowDrawList();
        const float pulse = 0.5f + 0.5f * std::sin(static_cast<float>(NowSteadyMs() % 100000u) * 0.008f);
        rdl->AddRectFilled(rp0, rp1, kColCardBg, S(11.0f));
        rdl->AddRect(rp0, rp1, IM_COL32(239, 71, 76, static_cast<int>(125 + pulse * 105)), S(11.0f), 0, 1.4f);

        // Bolinha vermelha pulsante de REC
        const float rcy = rp0.y + btn_sz * 0.5f;
        rdl->AddCircleFilled(ImVec2(rp0.x + S(18.0f), rcy), S(5.5f),
                             IM_COL32(239, 71, 76, static_cast<int>(140 + pulse * 115)), 16);

        // Cronômetro ao vivo MM:SS
        uint32_t rec_sec = rec_ms / 1000u;
        char tbuf[32];
        std::snprintf(tbuf, sizeof(tbuf), "%u:%02u", rec_sec / 60u, rec_sec % 60u);
        if (font_semibold_) ImGui::PushFont(font_semibold_);
        ImVec2 tsz = ImGui::CalcTextSize(tbuf);
        rdl->AddText(ImVec2(rp0.x + S(32.0f), std::round(rcy - tsz.y * 0.5f)), kColTextPrimary, tbuf);
        if (font_semibold_) ImGui::PopFont();

        // 24 barras de nível de áudio ao vivo em tempo real
        const auto bars = core_->Audio().GetVoiceNoteLiveBars();
        const float bx_start = rp0.x + S(82.0f);
        const float right_label_reserve = (pill_w >= S(360.0f)) ? S(116.0f) : S(14.0f);
        const float bars_w = std::max(S(64.0f), pill_w - S(82.0f) - right_label_reserve);
        const float slot_w = bars_w / static_cast<float>(bars.size());
        const float bw = std::max(S(2.4f), slot_w * 0.56f);
        const float max_bh = btn_sz - S(16.0f);
        for (size_t bi = 0; bi < bars.size(); ++bi) {
            const float bh = std::max(S(4.0f), bars[bi] * max_bh);
            const float bx = bx_start + static_cast<float>(bi) * slot_w + (slot_w - bw) * 0.5f;
            rdl->AddRectFilled(ImVec2(bx, rcy - bh * 0.5f), ImVec2(bx + bw, rcy + bh * 0.5f),
                               kColBlurpleHov, bw * 0.5f);
        }
        if (pill_w >= S(360.0f)) {
            if (font_small_) ImGui::PushFont(font_small_);
            // Trocou de canal gravando: o áudio vai para onde começou, e isso precisa estar escrito
            std::string hint_rec = "Gravando...";
            if (voice_rec_channel_id_ != active_text_ch->id) {
                hint_rec = "Para outro canal";
                for (const auto& g : snap.guilds) {
                    if (g.id != voice_rec_guild_id_) continue;
                    for (const auto& ch : g.channels) if (ch.id == voice_rec_channel_id_) hint_rec = "Para #" + ch.name;
                }
                hint_rec = TruncateToWidth(hint_rec, right_label_reserve - S(16.0f));
            }
            ImVec2 hsz = ImGui::CalcTextSize(hint_rec.c_str());
            rdl->AddText(ImVec2(rp1.x - hsz.x - S(14.0f), std::round(rcy - hsz.y * 0.5f)), kColTextMuted, hint_rec.c_str());
            if (font_small_) ImGui::PopFont();
        }
        ImGui::Dummy(ImVec2(pill_w, btn_sz));

        // Direita: botão de enviar mensagem de voz
        ImGui::SameLine(0.0f, S(9.0f));
        ImGui::SetCursorPosY(cy);
        PushSuccessBtnStyle();
        if (font_semibold_) ImGui::PushFont(font_semibold_);
        if (ImGui::Button("Enviar áudio##rec_send", ImVec2(send_btn_w, btn_sz)) ||
            (keys_free && ImGui::IsKeyPressed(ImGuiKey_Enter, false))) {
            FinishVoiceNote();
        }
        if (font_semibold_) ImGui::PopFont();
        if (ImGui::IsItemHovered()) ImGui::SetMouseCursor(ImGuiMouseCursor_Hand);
        PopSuccessBtnStyle();
        ImGui::EndChild();
        return;
    }

    // Trata o Ctrl+V colando prints (CF_DIB) ou arquivos (CF_HDROP) no chat
    if (ImGui::GetIO().KeyCtrl && ImGui::IsKeyPressed(ImGuiKey_V, false) &&
        !ImGui::IsPopupOpen("", ImGuiPopupFlags_AnyPopupId)) {
        if (ClipboardHasAttachment()) {
            std::vector<std::string> clip_paths;
            if (ExtractClipboardAttachments(hwnd_, clip_paths) && !clip_paths.empty()) {
                HandleDroppedFiles(clip_paths);
            }
        } else if (PasteTooBig(composer_, buf_chat_input_, sizeof(buf_chat_input_))) {
            AttachTextAsFile(ImGui::GetClipboardText());
        }
    }

    ImGui::SetCursorPos(ImVec2(S(16.0f), cy));
    if (icons::IconButton("##attach_file", ImVec2(btn_sz, btn_sz), kColCardBg, kColHoverRow,
                          [this](ImDrawList* d, ImVec2 c, bool h) {
                              icons::DrawPaperclip(d, c, S(20.0f), h ? kColTextPrimary : kColTextSecondary);
                          }, "Enviar arquivo (até 100 MB)", S(11.0f), kColInputBorder, kColActiveRow)) {
        std::vector<std::string> picked;
        bool ok = OpenAnyFilesDialog(hwnd_, picked);
        modal_ignore_outside_until_ms_ = NowSteadyMs() + 300;
        if (ok && !picked.empty()) {
            HandleDroppedFiles(picked);
        }
    }

    ImGui::SameLine(0, S(6.0f));
    ImGui::SetCursorPosY(cy);
    ImVec2 fmt_btn_scr = ImGui::GetCursorScreenPos();
    if (icons::IconButton("##fmt_help", ImVec2(btn_sz, btn_sz), kColCardBg, kColHoverRow,
                          [this](ImDrawList* d, ImVec2 c, bool h) {
                              icons::DrawFormatCode(d, c, S(19.0f), h ? kColTextPrimary : kColTextSecondary);
                          }, "Formatação de texto", S(11.0f), kColInputBorder, kColActiveRow)) {
        ImGui::OpenPopup("##ComposerFmtPopup");
    }
    ImGui::SetNextWindowPos(ImVec2(fmt_btn_scr.x, fmt_btn_scr.y - S(8.0f)), ImGuiCond_Appearing, ImVec2(0.0f, 1.0f));
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(S(12.0f), S(10.0f)));
    if (ImGui::BeginPopup("##ComposerFmtPopup", ImGuiWindowFlags_NoMove)) {
        if (font_small_) ImGui::PushFont(font_small_);
        ImGui::TextColored(ImGui::ColorConvertU32ToFloat4(kColTextMuted), "FORMATAR");
        if (font_small_) ImGui::PopFont();
        ImGui::Separator();
        // Formata o que está selecionado no campo; sem seleção, o cursor fica entre os marcadores
        if (ImGui::MenuItem("Negrito", "Ctrl+B")) FormatComposer("**", "**");
        if (ImGui::MenuItem("Itálico", "Ctrl+I")) FormatComposer("*", "*");
        if (ImGui::MenuItem("Riscado", "Ctrl+Shift+X")) FormatComposer("~~", "~~");
        if (ImGui::MenuItem("Código", "Ctrl+E")) FormatComposer("`", "`");
        if (ImGui::MenuItem("Bloco de código", "```")) FormatComposer("```\n", "\n```");
        if (ImGui::MenuItem("Spoiler", "||texto||")) FormatComposer("||", "||");
        if (ImGui::MenuItem("Citação", "> frase")) {
            // A citação vale para a linha toda: entra no começo dela, não onde o cursor está
            const std::string txt = buf_chat_input_;
            const size_t cur = std::min(static_cast<size_t>(std::max(0, composer_.cursor)), txt.size());
            const size_t nl = cur == 0 ? std::string::npos : txt.rfind('\n', cur - 1);
            composer_.cursor = static_cast<int>(nl == std::string::npos ? 0 : nl + 1);
            InsertIntoComposer("> ", false);
            composer_.cursor = composer_.sel_start = composer_.sel_end = composer_.set_cursor = static_cast<int>(std::min(cur + 2, std::strlen(buf_chat_input_)));
            focus_chat_input_ = true;
        }
        if (ImGui::MenuItem("Mencionar", "@nome")) {
            InsertIntoComposer("@", true);
            focus_chat_input_ = true;
        }
        if (ImGui::MenuItem("Enquete", "/enquete")) {
            SetComposerText("/enquete Pergunta? | opção 1 | opção 2");
            focus_chat_input_ = true;
        }
        ImGui::Dummy(ImVec2(0, S(4.0f)));
        if (font_small_) ImGui::PushFont(font_small_);
        ImGui::TextColored(ImGui::ColorConvertU32ToFloat4(kColTextMuted), "EMOJIS");
        if (font_small_) ImGui::PopFont();
        {
            const auto& emo = ChatEmojiCodepoints();
            // A área de clique do Selectable cresce com o espaçamento do estilo: com o padrão, a beirada esquerda de um
            // emoji pertencia ao vizinho e saía o emoji errado
            ImGui::PushStyleVar(ImGuiStyleVar_ItemSpacing, ImVec2(S(2.0f), ImGui::GetStyle().ItemSpacing.y));
            for (size_t ei = 0; ei < emo.size(); ++ei) {
                if (ei % 10 != 0) ImGui::SameLine(0, S(2.0f));
                const std::string e = Utf8FromCodepoint(emo[ei]);
                ImGui::PushID(static_cast<int>(ei) + 8800);
                if (ImGui::Selectable(e.c_str(), false, ImGuiSelectableFlags_DontClosePopups, ImVec2(S(24.0f), S(24.0f)))) {
                    InsertIntoComposer(e, false);
                    composer_popup_inserted_ = true; // dar o foco já fecharia o popover: só um emoji por vez
                }
                if (ImGui::IsItemHovered()) ImGui::SetTooltip(":%s:", ChatEmojiNames()[ei].name);
                ImGui::PopID();
            }
            ImGui::PopStyleVar();
        }
        if (ImGui::IsKeyPressed(ImGuiKey_Escape)) ImGui::CloseCurrentPopup();
        ImGui::EndPopup();
    } else if (composer_popup_inserted_) {
        composer_popup_inserted_ = false;
        focus_chat_input_ = true;
    }
    ImGui::PopStyleVar();

    ImGui::SameLine(0, S(8.0f));
    ImGui::SetCursorPosY(cy);
    const float pad_v = std::max(S(6.0f), (btn_sz - ImGui::GetTextLineHeight()) * 0.5f);
    ImGui::PushStyleVar(ImGuiStyleVar_FrameRounding, S(10.0f));
    if (focus_chat_input_ && composer_visible) {
        ImGui::SetWindowFocus();
        ImGui::SetKeyboardFocusHere();
        focus_chat_input_ = false;
    }
    std::string hint = (w >= S(500.0f))
                           ? ("Conversar em #" + active_text_ch->name + " · Ctrl+V cola imagem ou arquivo")
                           : ("Conversar em #" + active_text_ch->name);
    if (pending_n != 0) hint = pending_n == 1 ? "Escreva uma legenda, se quiser, e aperte Enter para enviar" : "Escreva algo, se quiser, e aperte Enter para enviar os arquivos";
    // Enter envia; Shift+Enter quebra a linha. Texto comprido quebra sozinho na borda e o campo cresce
    composer_.format_keys = edit_input_.format_keys = true;
    if (!composer_.on_tab) {
        composer_.on_tab = [this](ImGuiInputTextCallbackData* d) { // Tab completa com a opção marcada da lista
            std::string txt(d->Buf, static_cast<size_t>(d->BufTextLen));
            const int at = CompleteSuggestion(txt, d->CursorPos, composer_.list_sel);
            if (at < 0 || txt.size() + 1 > static_cast<size_t>(d->BufSize)) return;
            d->DeleteChars(0, d->BufTextLen);
            d->InsertChars(0, txt.c_str());
            d->CursorPos = d->SelectionStart = d->SelectionEnd = at;
        };
    }
    const float input_h = btn_sz + static_cast<float>(composer_extra_lines) * ImGui::GetTextLineHeight();
    ImGui::SetCursorPosY(std::round((composer_h - input_h) * 0.5f));
    // Um id por canal: se o campo estava ativo na troca de canal, o ImGui não reescreve o rascunho do canal novo
    // com o texto que ele guardava do canal anterior
    PushId64(active_text_ch->id);
    bool submitted = InputTextWrapped("##msg_input", buf_chat_input_, sizeof(buf_chat_input_), composer_field_w,
                                      kComposerMaxLines, ImVec2(S(14.0f), pad_v), composer_);
    const bool input_edited = ImGui::IsItemEdited() && !composer_.escaped;
    const bool input_active = composer_.active;
    const ImVec2 input_min = ImGui::GetItemRectMin();
    const ImVec2 input_max = ImGui::GetItemRectMax();
    ImGui::PopID();
    // Esc tira o foco do campo no ImGui: devolve, com o texto e o cursor no lugar
    if (composer_.escaped && editing_msg_id_ == 0 && !ImGui::IsPopupOpen("", ImGuiPopupFlags_AnyPopupId | ImGuiPopupFlags_AnyPopupLevel)) {
        composer_.set_cursor = composer_.cursor;
        focus_chat_input_ = true;
    }
    if (buf_chat_input_[0] == '\0') {
        ImGui::GetWindowDrawList()->AddText(ImVec2(input_min.x + S(14.0f), input_min.y + pad_v), kColTextMuted,
                                            TruncateToWidth(hint, input_max.x - input_min.x - S(28.0f)).c_str());
    }
    // Seta para cima com o campo vazio: edita a sua última mensagem
    if (input_active && buf_chat_input_[0] == '\0' && ImGui::IsKeyPressed(ImGuiKey_UpArrow, false)) {
        for (auto it = msgs.rbegin(); it != msgs.rend(); ++it) {
            const bool mine = (it->author_id == snap.self_peer_id && snap.self_peer_id != 0) ||
                              (snap.self_account.account_id != 0 && it->author_account_id == snap.self_account.account_id);
            if (mine && !it->content.empty() && !it->is_system) {
                BeginEditMessage(*it);
                jump_to_msg_id_ = it->id;
                break;
            }
        }
    }
    DrawItemFocusBorder(S(10.0f));
    ImGui::PopStyleVar();
    // Lista de @menção ou /comando. Enter com ela aberta completa em vez de enviar, menos quando o que está escrito
    // já é a opção inteira (aí não há o que completar) ou quando é só um @ solto
    UpdateComposerSuggestions(snap, active_guild);
    if (submitted && !composer_sugs_.empty() && (composer_.list_moved || composer_sug_enter_)) {
        AcceptSuggestion(composer_.list_sel);
        submitted = false;
    }
    const float sug_h = RenderComposerSuggestions(input_min, w - S(48.0f));
    RenderUnsentBanner(ImVec2(input_min.x, input_min.y - sug_h), w - S(48.0f));

    // Contador de caracteres ao vivo dentro do campo de mensagem ao se aproximar do limite de 2000
    const size_t char_len = std::strlen(buf_chat_input_);
    if (char_len >= 1200) {
        char ccnt[24];
        std::snprintf(ccnt, sizeof(ccnt), "%zu / %zu", char_len, kChatMessageMaxBytes);
        if (font_small_) ImGui::PushFont(font_small_);
        ImVec2 csz = ImGui::CalcTextSize(ccnt);
        ImU32 ccol = (char_len > kChatMessageMaxBytes || char_len >= 1900) ? kColRed
                                                                           : ((char_len >= 1600) ? kColAmber : kColTextMuted);
        ImGui::GetWindowDrawList()->AddText(
            ImVec2(input_max.x - csz.x - S(10.0f), input_min.y - csz.y - S(1.0f)), ccol, ccnt);
        if (font_small_) ImGui::PopFont();
    }

    if (input_edited && buf_chat_input_[0] != '\0') {
        core_->SendTypingIndicator(active_guild->id, active_text_ch->id);
    }

    ImGui::SameLine(0, S(6.0f));
    ImGui::SetCursorPosY(cy);
    if (icons::IconButton("##rec_voice_btn", ImVec2(btn_sz, btn_sz), kColCardBg, kColHoverRow,
                          [this](ImDrawList* d, ImVec2 c, bool h) {
                              icons::DrawMic(d, c, S(19.5f), h ? kColTextPrimary : kColTextSecondary, false);
                          }, "Gravar mensagem de áudio", S(11.0f), kColInputBorder, kColActiveRow)) {
        if (core_->Audio().StartVoiceNoteRecording()) {
            voice_rec_guild_id_ = active_guild->id;
            voice_rec_channel_id_ = active_text_ch->id;
        } else {
            ShowToast("Microfone indisponível para gravar áudio.", ToastKind::Error, 2600);
        }
    }

    const bool has_text = (buf_chat_input_[0] != '\0') || pending_n != 0;
    ImGui::SameLine(0, S(6.0f));
    ImGui::SetCursorPosY(cy);
    if (icons::IconButton("##send_msg", ImVec2(btn_sz, btn_sz),
                          has_text ? kColBlurple : kColCardBg,
                          has_text ? kColBlurpleHov : kColHoverRow,
                          [this, has_text](ImDrawList* d, ImVec2 c, bool h) {
                              icons::DrawSend(d, c, S(19.0f), (has_text || h) ? IM_COL32(255, 255, 255, 255) : kColTextMuted);
                          }, "Enviar mensagem", S(11.0f), has_text ? 0 : kColInputBorder, kColBlurpleAct) || submitted) {
        std::string out_txt = buf_chat_input_;
        while (!out_txt.empty() && (out_txt.back() == '\n' || out_txt.back() == '\r' || out_txt.back() == ' ')) out_txt.pop_back();
        out_txt = ReplaceEmojiNames(out_txt); // :fogo: vira o emoji
        PollSpec poll_spec;
        std::string poll_err;
        if (!out_txt.empty() && ParsePollCommand(out_txt, poll_spec, poll_err) && !poll_err.empty()) {
            ShowToast(poll_err, ToastKind::Error, 3600); // enquete mal escrita: não manda, deixa no campo para corrigir
            focus_chat_input_ = true;
        } else if (out_txt.size() > kChatMessageMaxBytes) {
            // O servidor jogava fora em silêncio e o texto sumia do campo: agora avisa e deixa para cortar
            ShowToast("Mensagem grande demais (" + std::to_string(out_txt.size()) + " de " +
                          std::to_string(kChatMessageMaxBytes) + "). Corte um pouco ou mande como arquivo.",
                      ToastKind::Error, 3600);
            focus_chat_input_ = true;
        } else if (!out_txt.empty() || pending_n != 0) {
            // Legenda vai no primeiro arquivo. Resposta e enquete são mensagens próprias: vão antes, separadas
            const bool as_caption = pending_n != 0 && replying_to_msg_id_ == 0 && !ParsePollCommand(out_txt, poll_spec, poll_err);
            if (!out_txt.empty() && !as_caption) core_->SendChatMessage(active_guild->id, active_text_ch->id, out_txt, replying_to_msg_id_);
            const bool files_gone = pending_n != 0 && SendPendingFiles(active_guild->id, active_text_ch->id, as_caption ? out_txt : "");
            if (!as_caption || files_gone) buf_chat_input_[0] = '\0'; // nenhum arquivo foi: a legenda fica para tentar de novo
            composer_.cursor = composer_.sel_start = composer_.sel_end = 0;
            replying_to_msg_id_ = 0;
            focus_chat_input_ = true;
            new_msgs_after_id_ = 0;
        } else {
            buf_chat_input_[0] = '\0';
        }
    }
    ImGui::EndChild();
}

void AppUI::RenderVoiceStage(const ClientSnapshot& snap, const GuildInfo* active_guild, const VideoTelemetry& telem) {
    const bool showing_video = (snap.watching_streamer_id != 0 || snap.local_preview);

    ImGui::PushStyleColor(ImGuiCol_ChildBg, ImGui::ColorConvertU32ToFloat4(kColStageBg));
    ImGui::BeginChild("##StageRoot", ImVec2(0, 0), false, ImGuiWindowFlags_NoScrollbar);
    ImGui::PopStyleColor();
    ImGui::PushStyleColor(ImGuiCol_ChildBg, 0u); // vídeo, cards e barra aproveitam o fundo que o palco acabou de pintar

    if (showing_video) {
        const float bar_h = S(66.0f);
        // Conta o respiro entre vídeo, barra e cartões: sem ele os cartões de baixo (e a barra, em tela cheia)
        // passavam da janela e saíam cortados
        const float row_gap = ImGui::GetStyle().ItemSpacing.y;
        const float grid_h = stream_theatre_mode_ ? row_gap : S(132.0f) + row_gap * 2.0f;
        const float video_h = std::max(S(180.0f), ImGui::GetContentRegionAvail().y - bar_h - grid_h);

        std::string streamer_label = snap.local_preview ? "Sua tela" : "Transmissão";
        if (!snap.local_preview && snap.watching_streamer_id != 0) {
            for (const auto& p : snap.peers) {
                if (p.id == snap.watching_streamer_id) {
                    streamer_label = p.username;
                    break;
                }
            }
        }

        ImGui::PushStyleColor(ImGuiCol_ChildBg, 0u);
        ImGui::BeginChild("##VideoCanvas", ImVec2(0, video_h), false, ImGuiWindowFlags_NoScrollbar);
        ImVec2 avail = ImGui::GetContentRegionAvail();
        ID3D11ShaderResourceView* srv = nv12_renderer_.BgraSrv();
        if (srv && nv12_renderer_.Width() > 0 && nv12_renderer_.Height() > 0) {
            float aspect = static_cast<float>(nv12_renderer_.Width()) / static_cast<float>(nv12_renderer_.Height());
            float draw_w = avail.x;
            float draw_h = draw_w / aspect;
            if (draw_h > avail.y) { draw_h = avail.y; draw_w = draw_h * aspect; }
            ImGui::SetCursorPos(ImVec2(std::round((avail.x - draw_w) * 0.5f), std::round((avail.y - draw_h) * 0.5f)));
            ImGui::Image(reinterpret_cast<ImTextureID>(srv), ImVec2(draw_w, draw_h));
            if (ImGui::IsItemHovered() && ImGui::IsMouseDoubleClicked(0)) {
                stream_theatre_mode_ = !stream_theatre_mode_;
            }
            if (BeginMenuPopup("##vid_ctx", 0)) {
                ImGui::Checkbox("Mostrar estatísticas técnicas", &show_stream_stats_);
                if (ImGui::MenuItem(stream_theatre_mode_ ? "Sair da tela cheia" : "Tela cheia")) {
                    stream_theatre_mode_ = !stream_theatre_mode_;
                }
                ImGui::EndPopup();
            }
        } else if (!telem.stream_error.empty()) {
            // Erro comprido (ex.: falha do decodificador com detalhe) quebra linha dentro do quadro em vez de vazar
            const float wrap_w = std::max(S(120.0f), avail.x - S(32.0f));
            ImVec2 ts = ImGui::CalcTextSize(telem.stream_error.c_str(), nullptr, false, wrap_w);
            ImGui::SetCursorPos(ImVec2(std::max(S(16.0f), (avail.x - ts.x) * 0.5f), std::max(0.0f, (avail.y - ts.y) * 0.5f)));
            ImGui::PushTextWrapPos(ImGui::GetCursorPosX() + wrap_w);
            ImGui::TextColored(ImGui::ColorConvertU32ToFloat4(kColRed), "%s", telem.stream_error.c_str());
            ImGui::PopTextWrapPos();
        } else {
            const char* wait_s = snap.local_preview ? "Iniciando captura de tela..." : "Carregando transmissão...";
            const char* sub_s = "Aguardando primeiro quadro de vídeo";
            ImVec2 ts = ImGui::CalcTextSize(wait_s);
            ImGui::SetCursorPos(ImVec2((avail.x - ts.x) * 0.5f, (avail.y - ts.y) * 0.5f - S(10.0f)));
            ImGui::TextColored(ImGui::ColorConvertU32ToFloat4(kColTextPrimary), "%s", wait_s);
            if (font_small_) ImGui::PushFont(font_small_);
            ImVec2 ss = ImGui::CalcTextSize(sub_s);
            ImGui::SetCursorPos(ImVec2((avail.x - ss.x) * 0.5f, (avail.y + ts.y) * 0.5f - S(4.0f)));
            ImGui::TextColored(ImGui::ColorConvertU32ToFloat4(kColTextMuted), "%s", sub_s);
            if (font_small_) ImGui::PopFont();
        }

        // Pílula AO VIVO caprichada no canto superior esquerdo + HUD de telemetria detalhada opcional
        {
            ImDrawList* dl = ImGui::GetWindowDrawList();
            ImVec2 wp = ImGui::GetWindowPos();
            char badge[220];
            const float cur_fps = snap.local_preview ? telem.encode_fps : telem.decode_fps;
            const float cur_mbps = snap.local_preview ? telem.tx_bitrate_mbps : telem.rx_bitrate_mbps;
            if (show_stream_stats_ && telem.width > 0) {
                std::snprintf(badge, sizeof(badge), "AO VIVO  •  %s  •  %ux%u  •  %.0f FPS  •  %.1f Mbps",
                              streamer_label.c_str(), telem.width, telem.height, cur_fps, cur_mbps);
            } else if (telem.width > 0) {
                std::snprintf(badge, sizeof(badge), "AO VIVO  •  %s  •  %ux%u  %.0f FPS",
                              streamer_label.c_str(), telem.width, telem.height, cur_fps);
            } else {
                std::snprintf(badge, sizeof(badge), "AO VIVO  •  %s", streamer_label.c_str());
            }
            if (snap.local_streaming && snap.local_preview) {
                // Quem transmite vê quanta gente está assistindo (o servidor já avisava, só não aparecia em lugar nenhum)
                const uint32_t vw = core_->RemoteStreamViewers();
                const size_t bl = std::strlen(badge);
                if (vw == 0) std::snprintf(badge + bl, sizeof(badge) - bl, "  •  ninguém assistindo");
                else std::snprintf(badge + bl, sizeof(badge) - bl, "  •  %u assistindo", vw);
            }
            if (font_small_) ImGui::PushFont(font_small_);
            const float dot_w = S(14.0f);
            // Nome comprido ou janela estreita: corta com reticências em vez de passar da borda do vídeo
            const std::string badge_txt = TruncateToWidth(badge, std::max(S(60.0f), ImGui::GetWindowWidth() - S(24.0f) - dot_w - S(18.0f)));
            ImVec2 hs = ImGui::CalcTextSize(badge_txt.c_str());
            ImVec2 r0(wp.x + S(12.0f), wp.y + S(12.0f));
            ImVec2 r1(r0.x + dot_w + hs.x + S(18.0f), r0.y + hs.y + S(12.0f));
            dl->AddRectFilled(r0, r1, WithAlpha(kColRailBg, 222), S(8.0f));
            dl->AddRect(r0, r1, kColBorderElev, S(8.0f), 0, 1.0f);
            dl->AddCircleFilled(ImVec2(r0.x + S(11.0f), (r0.y + r1.y) * 0.5f), S(4.0f), kColLiveRed, 16);
            dl->AddText(ImVec2(r0.x + S(20.0f), r0.y + S(6.0f)), kColTextPrimary, badge_txt.c_str());
            if (font_small_) ImGui::PopFont();
        }
        ImGui::EndChild();
        ImGui::PopStyleColor();

        // Barra de controle L1 unificada e nítida de stream + voz
        ImGui::PushStyleColor(ImGuiCol_ChildBg, ImGui::ColorConvertU32ToFloat4(kColSidebarBg));
        ImGui::BeginChild("##StreamControls", ImVec2(0, bar_h), false, ImGuiWindowFlags_NoScrollbar);
        ImDrawList* cdl = ImGui::GetWindowDrawList();
        ImVec2 cwp = ImGui::GetWindowPos();
        const float cw = ImGui::GetWindowWidth();
        cdl->AddLine(cwp, ImVec2(cwp.x + cw, cwp.y), kColBorderPane, 1.0f);
        cdl->AddLine(ImVec2(cwp.x, cwp.y + bar_h - 1.0f), ImVec2(cwp.x + cw, cwp.y + bar_h - 1.0f), kColBorderPane, 1.0f);

        const float bsz = S(40.0f);
        const float by = std::round((bar_h - bsz) * 0.5f);

        // Controles do centro: 5 da call + soundboard. Sem largura para tudo, saem o slider de volume (o mudo fica)
        // e o texto comprido do botão vermelho, em vez de sumirem mudo, câmera e desligar
        const float csz = S(42.0f);
        const float cgap = S(10.0f);
        const float center_w = csz * 6.0f + cgap * 5.0f;
        const bool narrow_bar = cw < (snap.local_preview ? S(180.0f) : S(314.0f)) + center_w + S(162.0f) + S(44.0f);

        // Esquerda: tela cheia + pílula de estatísticas + mute e volume opcionais do stream remoto
        ImGui::SetCursorPos(ImVec2(S(14.0f), by));
        if (icons::IconButton("##fs_btn", ImVec2(bsz, bsz), kColCardBg, kColHoverRow,
                              [this](ImDrawList* d, ImVec2 c, bool) {
                                  icons::DrawFullscreen(d, c, S(18.0f), kColTextPrimary);
                              }, stream_theatre_mode_ ? "Sair da tela cheia" : "Tela cheia ou duplo clique", S(9.0f), kColBorderElev, 0, "F")) {
            stream_theatre_mode_ = !stream_theatre_mode_;
        }
        ImGui::SameLine(0.0f, S(8.0f));
        ImGui::SetCursorPosY(by);
        const bool stats_on = show_stream_stats_; // o clique troca o valor no meio: o estilo fecha com o mesmo que abriu
        if (stats_on) PushPrimaryBtnStyle();
        if (font_small_) ImGui::PushFont(font_small_);
        if (ImGui::Button("Dados##st_stats", ImVec2(S(62.0f), bsz))) {
            show_stream_stats_ = !show_stream_stats_;
        }
        if (font_small_) ImGui::PopFont();
        if (ImGui::IsItemHovered()) {
            ImGui::SetMouseCursor(ImGuiMouseCursor_Hand);
            icons::ShowItemTooltip("Estatísticas da transmissão", "Mostrar ou ocultar FPS, resolução e bitrate em tempo real");
        }
        if (stats_on) PopPrimaryBtnStyle();

        if (snap.local_preview) {
            ImGui::SameLine(0.0f, S(8.0f));
            ImGui::SetCursorPosY(by);
            if (icons::IconButton("##st_qual", ImVec2(bsz, bsz), kColCardBg, kColHoverRow,
                                  [this](ImDrawList* d, ImVec2 c, bool) {
                                      icons::DrawGear(d, c, S(18.0f), kColTextPrimary);
                                  }, "Mudar a qualidade sem parar", S(9.0f), kColBorderElev)) {
                OpenShareModal();
            }
        }

        if (!snap.local_preview) {
            ImGui::SameLine(0.0f, S(8.0f));
            ImGui::SetCursorPosY(by);
            const bool smuted = stream_audio_muted_ || (core_->Config().audio.stream_output_volume <= 0.001f);
            if (icons::IconButton("##svol_mute", ImVec2(bsz, bsz),
                                  smuted ? kColLiveRed : kColCardBg,
                                  smuted ? kColRed : kColHoverRow,
                                  [this, smuted](ImDrawList* d, ImVec2 c, bool) {
                                      // Mesmo risco recortado do mic/fone mutado (o traço fixo de 2,2 px ficava fino com zoom alto
                                      // e, branco sobre o fundo vermelho, mal aparecia)
                                      icons::DrawSpeaker(d, c, S(18.0f), IM_COL32(255, 255, 255, 255), smuted);
                                  }, smuted ? "Ativar som da tela" : "Silenciar som da tela", S(9.0f), kColBorderElev)) {
                if (smuted) {
                    stream_audio_muted_ = false;
                    core_->Config().audio.stream_output_volume = std::max(0.15f, saved_stream_vol_);
                } else {
                    saved_stream_vol_ = std::max(0.15f, core_->Config().audio.stream_output_volume);
                    stream_audio_muted_ = true;
                    core_->Config().audio.stream_output_volume = 0.0f;
                }
                core_->ApplyAudioConfig();
                core_->SaveConfig();
            }
            if (!narrow_bar) {
                ImGui::SameLine(0.0f, S(8.0f));
                ImGui::SetCursorPosY(std::round((bar_h - ImGui::GetFrameHeight()) * 0.5f));
                float stream_pct = core_->Config().audio.stream_output_volume * 100.0f;
                const float pct_w = ImGui::CalcTextSize("150%").x + S(8.0f); // o valor fica ao lado: dentro do trilho a bolinha cobre
                ImGui::SetNextItemWidth(S(126.0f) - pct_w);
                if (ImGui::SliderFloat("##svol", &stream_pct, 0.0f, 150.0f, "")) {
                    core_->Config().audio.stream_output_volume = stream_pct / 100.0f;
                    stream_audio_muted_ = (stream_pct <= 0.5f);
                    if (stream_pct > 1.0f) saved_stream_vol_ = stream_pct / 100.0f;
                    core_->ApplyAudioConfig();
                }
                if (ImGui::IsItemDeactivatedAfterEdit()) core_->SaveConfig(); // grava ao soltar, não a cada pixel arrastado
                ImGui::SameLine(0.0f, S(8.0f));
                ImGui::AlignTextToFramePadding();
                ImGui::Text("%.0f%%", stream_pct);
            }
        }

        // Centro: controles circulares de call estilo Discord (quando a largura permite sem sobreposição)
        const float stop_w = narrow_bar ? S(92.0f) : S(162.0f);
        const float left_reserve = snap.local_preview ? S(180.0f) : (narrow_bar ? S(180.0f) : S(314.0f));
        if (cw >= left_reserve + center_w + stop_w + S(44.0f)) {
            const float cx0 = std::max(left_reserve + S(12.0f), std::round((cw - center_w) * 0.5f));
            const float cy = std::round((bar_h - csz) * 0.5f);
            const bool muted = core_->IsMuted();
            const bool deaf = core_->IsDeafened();
            const bool live = snap.local_streaming;

            ImGui::SetCursorPos(ImVec2(cx0, cy));
            if (icons::IconButton("##st_mic", ImVec2(csz, csz),
                                  muted ? kColLiveRed : kColCardBg,
                                  muted ? kColRed : kColHoverRow,
                                  [this, muted](ImDrawList* d, ImVec2 c, bool) {
                                      icons::DrawMic(d, c, S(19.5f), IM_COL32(255, 255, 255, 255), muted);
                                  }, muted ? "Ativar microfone" : "Silenciar microfone", csz * 0.5f, kColBorderElev)) {
                core_->SetMuted(!muted);
            }
            ImGui::SetCursorPos(ImVec2(cx0 + (csz + cgap) * 1.0f, cy));
            if (icons::IconButton("##st_deaf", ImVec2(csz, csz),
                                  deaf ? kColLiveRed : kColCardBg,
                                  deaf ? kColRed : kColHoverRow,
                                  [this, deaf](ImDrawList* d, ImVec2 c, bool) {
                                      icons::DrawHeadphones(d, c, S(19.5f), IM_COL32(255, 255, 255, 255), deaf);
                                  }, deaf ? "Reativar áudio" : "Ensurdecer", csz * 0.5f, kColBorderElev)) {
                core_->SetDeafened(!deaf);
            }
            ImGui::SetCursorPos(ImVec2(cx0 + (csz + cgap) * 2.0f, cy));
            {
                const bool cam_on = snap.local_camera_on;
                if (icons::IconButton("##st_cam", ImVec2(csz, csz),
                                      cam_on ? kColGreen : kColCardBg,
                                      cam_on ? kColGreenHov : kColHoverRow,
                                      [this, cam_on](ImDrawList* d, ImVec2 c, bool) {
                                          icons::DrawCamera(d, c, S(19.5f), IM_COL32(255, 255, 255, 255), !cam_on);
                                      }, cam_on ? "Desligar câmera" : "Ligar câmera", csz * 0.5f, kColBorderElev)) {
                    ToggleCamera(snap);
                }
            }
            ImGui::SetCursorPos(ImVec2(cx0 + (csz + cgap) * 3.0f, cy));
            if (icons::IconButton("##st_share", ImVec2(csz, csz),
                                  live ? kColGreen : kColCardBg,
                                  live ? kColGreenHov : kColBlurple,
                                  [this](ImDrawList* d, ImVec2 c, bool) {
                                      icons::DrawScreenShare(d, c, S(19.5f), IM_COL32(255, 255, 255, 255));
                                  }, live ? "Parar transmissão" : "Compartilhar tela", csz * 0.5f, kColBorderElev)) {
                if (live) {
                    core_->StopScreenShare();
                } else {
                    OpenShareModal();
                }
            }
            ImGui::SetCursorPos(ImVec2(cx0 + (csz + cgap) * 4.0f, cy));
            if (icons::IconButton("##st_hangup", ImVec2(csz, csz), kColLiveRed, kColRed,
                                  [this](ImDrawList* d, ImVec2 c, bool) {
                                      icons::DrawHangup(d, c, S(19.5f), IM_COL32(255, 255, 255, 255));
                                  }, "Desconectar da call", csz * 0.5f)) {
                core_->LeaveVoiceChannel();
                viewing_voice_stage_ = false;
                stream_theatre_mode_ = false;
            }
            RenderSoundboardButton(ImVec2(cwp.x + cx0 + (csz + cgap) * 5.0f, cwp.y + cy), csz, snap);
        }

        // Direita: botão claro de parar / sair do stream
        ImGui::SetCursorPos(ImVec2(cw - stop_w - S(14.0f), by));
        PushDangerBtnStyle();
        if (font_semibold_) ImGui::PushFont(font_semibold_);
        const char* stop_lbl = snap.local_preview ? (narrow_bar ? "Encerrar" : "Encerrar live")
                                                  : (narrow_bar ? "Sair" : "Parar de assistir");
        if (ImGui::Button(stop_lbl, ImVec2(stop_w, bsz))) {
            if (snap.local_preview) core_->StopScreenShare();
            else core_->WatchStream(0);
            stream_theatre_mode_ = false;
        }
        if (font_semibold_) ImGui::PopFont();
        if (ImGui::IsItemHovered()) ImGui::SetMouseCursor(ImGuiMouseCursor_Hand);
        PopDangerBtnStyle();
        ImGui::EndChild();
        ImGui::PopStyleColor();
    }

    if (stream_theatre_mode_ && showing_video) {
        ImGui::EndChild();
        ImGui::PopStyleColor();
        return;
    }

    // Reserva espaço para a barra flutuante centralizada de controle da call no palco só de voz
    const float muted_banner_h = snap.speaking_while_muted ? S(40.0f) : 0.0f;
    if (snap.speaking_while_muted) {
        ImGui::PushStyleColor(ImGuiCol_ChildBg, ImVec4(0.94f, 0.70f, 0.20f, 0.14f));
        ImGui::BeginChild("##StageMuteWarn", ImVec2(0.0f, muted_banner_h), false, ImGuiWindowFlags_NoScrollbar);
        ImDrawList* wdl = ImGui::GetWindowDrawList();
        ImVec2 wwp = ImGui::GetWindowPos();
        float ww = ImGui::GetWindowWidth();
        wdl->AddLine(ImVec2(wwp.x, wwp.y + muted_banner_h - 1.0f),
                     ImVec2(wwp.x + ww, wwp.y + muted_banner_h - 1.0f),
                     IM_COL32(240, 178, 50, 120), 1.0f);
        const char* warn_txt = "Você está falando com o microfone silenciado!";
        ImVec2 ts = ImGui::CalcTextSize(warn_txt);
        const float btn_w = S(96.0f);
        const float total_w = ts.x + S(14.0f) + btn_w;
        const float sx = std::max(S(14.0f), std::round((ww - total_w) * 0.5f));
        ImGui::SetCursorPos(ImVec2(sx, std::round((muted_banner_h - ts.y) * 0.5f)));
        ImGui::TextColored(ImGui::ColorConvertU32ToFloat4(kColAmber), "%s", warn_txt);
        ImGui::SameLine(0.0f, S(14.0f));
        ImGui::SetCursorPosY(std::round((muted_banner_h - S(26.0f)) * 0.5f));
        PushPrimaryBtnStyle();
        if (font_small_) ImGui::PushFont(font_small_);
        if (ImGui::Button("Desmutar##st_unm", ImVec2(btn_w, S(26.0f)))) {
            core_->SetMuted(false);
        }
        if (font_small_) ImGui::PopFont();
        if (ImGui::IsItemHovered()) ImGui::SetMouseCursor(ImGuiMouseCursor_Hand);
        PopPrimaryBtnStyle();
        ImGui::EndChild();
        ImGui::PopStyleColor();
    }

    const float call_bar_h = showing_video ? 0.0f : S(88.0f);
    const float cards_h = std::max(S(112.0f), ImGui::GetContentRegionAvail().y - call_bar_h);

    // Grade de cards dos participantes (com um brilho obsidian vertical ambiente sutil)
    ImGui::BeginChild("##StageCards", ImVec2(0, cards_h), false);
    {
        ImVec2 swp = ImGui::GetWindowPos();
        ImVec2 sws = ImGui::GetWindowSize();
        ImGui::GetWindowDrawList()->AddRectFilledMultiColor(
            swp, ImVec2(swp.x + sws.x, swp.y + sws.y),
            WithAlpha(kColMainBg, 130), WithAlpha(kColMainBg, 130),
            WithAlpha(kColStageBg, 0), WithAlpha(kColStageBg, 0));
    }

    const float gap = S(18.0f);
    const float avail_w = ImGui::GetContentRegionAvail().x;

    std::vector<const PeerInfo*> vpeers;
    for (const auto& p : snap.peers) {
        if (p.voice_channel_id == snap.active_voice_channel_id && snap.active_voice_channel_id != 0) {
            vpeers.push_back(&p);
        }
    }
    // Câmera ampliada: ocupa o lugar da grade até clicar de novo
    if (camera_focus_active_ && RenderCameraFocus(snap)) vpeers.clear();

    // Os cartões encolhem para a call cheia caber sem rolar (com 7 pessoas a última linha ficava escondida atrás dos
    // controles) e crescem quando alguém está de câmera e sobra espaço
    float tile_k = 1.0f;
    if (!showing_video && !vpeers.empty()) {
        const int n = static_cast<int>(vpeers.size());
        bool any_cam = snap.local_camera_on;
        for (const PeerInfo* p : vpeers) any_cam = any_cam || p->camera_on;
        for (tile_k = any_cam ? 2.0f : 1.0f; tile_k > 0.6f; tile_k -= 0.05f) {
            const float cw = S(276.0f) * tile_k, ch = S(196.0f) * tile_k;
            const int c = std::clamp(static_cast<int>((avail_w - S(36.0f) + gap) / (cw + gap)), 1, n);
            const int rows = (n + c - 1) / c;
            if (cw <= avail_w - S(36.0f) && rows * ch + (rows - 1) * gap + S(32.0f) <= cards_h) break;
        }
    }
    const float card_w = showing_video ? S(210.0f) : std::round(S(276.0f) * tile_k);
    const float card_h = showing_video ? S(112.0f) : std::round(S(196.0f) * tile_k);

    int cols = std::max(1, static_cast<int>((avail_w - S(36.0f) + gap) / (card_w + gap)));
    int used_cols = std::min(cols, static_cast<int>(vpeers.size()));
    float row_w = used_cols > 0 ? (used_cols * card_w + (used_cols - 1) * gap) : 0.0f;
    float start_x = std::max(S(20.0f), std::round((avail_w - row_w) * 0.5f));
    // Centraliza o bloco inteiro de cards (todas as linhas), não só a primeira: com muita gente na call
    // a segunda linha saía cortada embaixo da barra de controles
    const int grid_rows = used_cols > 0 ? (static_cast<int>(vpeers.size()) + used_cols - 1) / used_cols : 0;
    const float grid_h = grid_rows > 0 ? (grid_rows * card_h + (grid_rows - 1) * gap) : card_h;
    float start_y = showing_video ? S(10.0f) : std::max(S(16.0f), std::round((cards_h - grid_h) * 0.42f));

    ImGui::SetCursorPos(ImVec2(start_x, start_y));
    int col = 0;
    int grid_row = 0;
    const uint32_t now_ms_stage = NowSteadyMs();

    for (const PeerInfo* peer : vpeers) {
        bool is_self = (peer->id == snap.self_peer_id);
        bool speaking = is_self ? core_->Audio().IsLocalSpeaking()
                                : (peer->speaking || core_->Audio().IsPeerSpeaking(peer->id));

        if (col > 0) ImGui::SameLine(0, gap);

        ImGui::PushID(static_cast<int>(peer->id) + 50000);
        ImVec2 tile_scr = ImGui::GetCursorScreenPos();
        if (speaking) {
            // Halo verde luminoso externo de quem está falando, na draw list do pai
            ImGui::GetWindowDrawList()->AddRect(
                ImVec2(tile_scr.x - S(2.5f), tile_scr.y - S(2.5f)),
                ImVec2(tile_scr.x + card_w + S(2.5f), tile_scr.y + card_h + S(2.5f)),
                IM_COL32(35, 165, 90, 115), S(15.0f), 0, S(4.0f));
        }

        ImGui::PushStyleColor(ImGuiCol_ChildBg, ImGui::ColorConvertU32ToFloat4(kColCardBg));
        ImGui::PushStyleColor(ImGuiCol_Border,
                              speaking ? ImGui::ColorConvertU32ToFloat4(kColGreen)
                                       : ImGui::ColorConvertU32ToFloat4(kColBorderElev));
        ImGui::PushStyleVar(ImGuiStyleVar_ChildBorderSize, speaking ? S(2.5f) : 1.0f);
        ImGui::PushStyleVar(ImGuiStyleVar_ChildRounding, S(14.0f));
        ImGui::BeginChild("##VTile", ImVec2(card_w, card_h), ImGuiChildFlags_Borders, ImGuiWindowFlags_NoScrollbar);

        ImDrawList* dl = ImGui::GetWindowDrawList();
        ImVec2 wp = ImGui::GetWindowPos();
        // Camada personalizada de cor de destaque no topo de cada bloco de participante (com cantos arredondados iguais aos do card!)
        dl->AddRectFilled(ImVec2(wp.x + 1.0f, wp.y + 1.0f),
                          ImVec2(wp.x + card_w - 1.0f, wp.y + card_h * 0.45f),
                          RgbToImU32(peer->accent_color, 34), S(13.0f), ImDrawFlags_RoundCornersTop);

        // Câmera ligada: o vídeo preenche o card (a própria câmera aparece espelhada, como num espelho)
        const uint32_t cam_key = is_self ? ClientCore::kLocalCameraKey : peer->id;
        const bool cam_on = is_self ? snap.local_camera_on : peer->camera_on;
        float cam_aspect = 0.0f;
        ID3D11ShaderResourceView* cam_srv = cam_on ? CameraSrv(cam_key, cam_aspect) : nullptr;
        if (cam_srv) {
            const float reg_w = card_w - 2.0f, reg_h = card_h - 2.0f;
            const float reg_aspect = reg_w / std::max(1.0f, reg_h);
            ImVec2 uv0(0.0f, 0.0f), uv1(1.0f, 1.0f);
            if (cam_aspect > reg_aspect) {
                const float uw = reg_aspect / cam_aspect;
                uv0.x = (1.0f - uw) * 0.5f;
                uv1.x = uv0.x + uw;
            } else if (cam_aspect > 0.0f) {
                const float vh = cam_aspect / reg_aspect;
                uv0.y = (1.0f - vh) * 0.5f;
                uv1.y = uv0.y + vh;
            }
            if (is_self) std::swap(uv0.x, uv1.x);
            dl->AddImageRounded(reinterpret_cast<ImTextureID>(cam_srv), ImVec2(wp.x + 1.0f, wp.y + 1.0f),
                                ImVec2(wp.x + card_w - 1.0f, wp.y + card_h - 1.0f), uv0, uv1,
                                IM_COL32(255, 255, 255, 255), S(13.0f));
        } else if (cam_on) {
            ImVec2 ic(wp.x + card_w - S(22.0f), wp.y + S(22.0f));
            dl->AddCircleFilled(ic, S(13.0f), WithAlpha(kColRailBg, 230), 24);
            icons::DrawCamera(dl, ic, S(15.0f), kColTextSecondary);
        }
        if (PeerOnMobile(*peer)) {
            // Na call pelo celular: selo no canto de cima (à esquerda da câmera, se ela estiver lá)
            const float off = (cam_on && !cam_srv) ? S(52.0f) : S(22.0f);
            ImVec2 ic(wp.x + card_w - off, wp.y + S(22.0f));
            dl->AddCircleFilled(ic, S(13.0f), WithAlpha(kColRailBg, 230), 24);
            DrawPhoneGlyph(dl, ic, S(15.0f), kColTextSecondary, WithAlpha(kColRailBg, 255));
            if (ImGui::IsMouseHoveringRect(ImVec2(ic.x - S(13.0f), ic.y - S(13.0f)), ImVec2(ic.x + S(13.0f), ic.y + S(13.0f)))) {
                icons::ShowTooltip("Na call pelo celular");
            }
        }

        bool tile_hov = ImGui::IsWindowHovered(ImGuiHoveredFlags_AllowWhenBlockedByActiveItem);
        if (tile_hov && !speaking) {
            dl->AddRect(wp, ImVec2(wp.x + card_w, wp.y + card_h), WithAlpha(kColBlurple, 210), S(14.0f), 0, 1.5f);
        }

        // Clicar em qualquer parte do card abre o popout de perfil estilo Discord (SetNextItemAllowOverlap garante que Assistir/AO VIVO fique 100% clicável!)
        // Com a câmera ligada, o clique amplia a câmera
        ImGui::SetCursorPos(ImVec2(0, 0));
        ImGui::SetNextItemAllowOverlap();
        if (ImGui::InvisibleButton("##vtile_card", ImVec2(card_w, card_h))) {
            if (cam_srv) {
                camera_focus_active_ = true;
                camera_focus_key_ = cam_key;
            } else {
                OpenProfilePopout(*peer, is_self, ImVec2(wp.x + card_w + S(10.0f), wp.y), false);
            }
        }
        if (ImGui::IsItemHovered()) {
            ImGui::SetMouseCursor(ImGuiMouseCursor_Hand);
            if (cam_srv) icons::ShowItemTooltip("Ampliar câmera", "Clique de novo na câmera ampliada para voltar à grade");
        }

        float r = showing_video ? S(24.0f) : S(42.0f) * tile_k;
        ImVec2 center(std::round(wp.x + card_w * 0.5f), std::round(wp.y + (showing_video ? S(39.0f) : S(78.0f) * tile_k)));
        if (speaking && !cam_srv) { // com a câmera ligada o disco tapava o rosto: a borda verde do card já mostra quem fala
            const float pulse = modo_leve_ui_ ? 0.4f
                : 0.5f + 0.5f * std::sin(static_cast<float>(now_ms_stage % 100000u) * 0.0085f + static_cast<float>(peer->id));
            dl->AddCircle(center, r + S(7.0f) + pulse * S(6.5f),
                          IM_COL32(35, 165, 90, static_cast<int>(135 - pulse * 95.0f)), 44, S(2.0f));
            dl->AddCircleFilled(center, r + S(7.0f) + pulse * S(2.0f), IM_COL32(35, 165, 90, 56), 40);
            dl->AddCircleFilled(center, r + S(3.8f), kColGreen, 40);
        }
        if (!cam_srv) {
            std::string av_h = is_self ? core_->GetSelfAvatarHash() : peer->avatar_hash;
            DrawUserAvatar(dl, center, r, peer->accent_color, peer->username, av_h,
                           showing_video ? font_semibold_ : font_title_, now_ms_stage);
        }

        const float wave_w = speaking ? S(22.0f) : 0.0f;
        std::string tname = TruncateToWidth(peer->username, card_w - S(80.0f) - wave_w); // o nome não encosta no ícone de mudo
        if (font_semibold_) ImGui::PushFont(font_semibold_);
        ImVec2 ns = ImGui::CalcTextSize(tname.c_str());
        float pill_h = ns.y + S(10.0f);
        float pill_x0 = wp.x + S(10.0f);
        float pill_y0 = wp.y + card_h - pill_h - S(10.0f);
        float pill_w = S(18.0f) + ns.x + wave_w;
        dl->AddRectFilled(ImVec2(pill_x0, pill_y0),
                          ImVec2(pill_x0 + pill_w, pill_y0 + pill_h), WithAlpha(kColRailBg, 226), S(8.0f));
        dl->AddRect(ImVec2(pill_x0, pill_y0),
                    ImVec2(pill_x0 + pill_w, pill_y0 + pill_h),
                    speaking ? IM_COL32(35, 165, 90, 140) : kColBorderPane, S(8.0f), 0, 1.0f);
        if (speaking) {
            icons::DrawVoiceWave(dl, ImVec2(pill_x0 + S(15.0f), pill_y0 + pill_h * 0.5f),
                                 S(13.0f), kColGreen, modo_leve_ui_ ? 0u : now_ms_stage, peer->id);
        }
        dl->AddText(ImVec2(pill_x0 + S(9.0f) + wave_w, pill_y0 + S(5.0f)),
                    peer->is_app_owner ? kColGold : kColTextPrimary, tname.c_str());
        if (font_semibold_) ImGui::PopFont();

        if (peer->muted || peer->deafened || peer->server_muted || peer->server_deafened) {
            ImVec2 ic(wp.x + card_w - S(24.0f), wp.y + card_h - S(24.0f));
            dl->AddCircleFilled(ic, S(14.5f), WithAlpha(kColRailBg, 235), 24);
            dl->AddCircle(ic, S(14.5f), IM_COL32(239, 71, 76, 130), 24, 1.0f);
            if (peer->deafened || peer->server_deafened) icons::DrawHeadphones(dl, ic, S(16.0f), kColRed, true);
            else icons::DrawMic(dl, ic, S(16.0f), kColRed, true);
        }

        if (peer->streaming) {
            const bool is_on_stage = is_self ? snap.local_preview : (snap.watching_streamer_id == peer->id);
            const char* btn_lbl = is_on_stage ? (is_self ? "NA TELA" : "ASSISTINDO") : (is_self ? "VER TELA" : "ASSISTIR");
            ImGui::SetCursorPos(ImVec2(S(10.0f), S(10.0f)));
            if (is_on_stage) PushPrimaryBtnStyle();
            else PushDangerBtnStyle();
            if (font_small_) ImGui::PushFont(font_small_);
            if (ImGui::Button(btn_lbl, ImVec2(0.0f, S(28.0f)))) {
                core_->WatchStream(peer->id);
                viewing_voice_stage_ = true;
            }
            if (font_small_) ImGui::PopFont();
            if (ImGui::IsItemHovered()) ImGui::SetMouseCursor(ImGuiMouseCursor_Hand);
            if (is_on_stage) PopPrimaryBtnStyle();
            else PopDangerBtnStyle();
        }

        if (BeginMenuPopup("##vtile_ctx", 1)) {
            RenderPeerContextMenu(*peer, active_guild, snap, is_self);
            ImGui::EndPopup();
        }

        ImGui::EndChild();
        ImGui::PopStyleVar(2);
        ImGui::PopStyleColor(2);
        ImGui::PopID();

        if (++col >= cols) {
            // Linha nova com o mesmo respiro da distância entre colunas (antes colava com só 8 px)
            col = 0;
            ++grid_row;
            // Última linha incompleta fica centralizada (5 pessoas em 3 colunas: os 2 de baixo no meio)
            const int left = static_cast<int>(vpeers.size()) - grid_row * used_cols;
            const int in_row = std::clamp(left, 1, used_cols);
            const float this_row_w = in_row * card_w + (in_row - 1) * gap;
            const float row_x = std::max(S(20.0f), std::round((avail_w - this_row_w) * 0.5f));
            ImGui::SetCursorPos(ImVec2(row_x, start_y + grid_row * (card_h + gap)));
        }
    }

    ImGui::EndChild();

    // Dock flutuante centralizado embaixo com os controles da call (botões de voz circulares grandes de 48px estilo estúdio!)
    if (!showing_video) {
        ImGui::BeginChild("##VoiceActionBar", ImVec2(0, call_bar_h), false, ImGuiWindowFlags_NoScrollbar);
        ImDrawList* vdl = ImGui::GetWindowDrawList();
        const float bw = ImGui::GetWindowWidth();
        const float pill_w = S(338.0f);
        const float pill_h = S(64.0f);
        ImVec2 wp = ImGui::GetWindowPos();
        ImVec2 p0(std::round(wp.x + (bw - pill_w) * 0.5f), std::round(wp.y + (call_bar_h - pill_h) * 0.5f));
        ImVec2 p1(p0.x + pill_w, p0.y + pill_h);
        DrawSoftShadow(vdl, p0, p1, pill_h * 0.5f, dpi_scale_);
        vdl->AddRectFilled(p0, p1, kColCardBg, pill_h * 0.5f);
        vdl->AddRect(p0, p1, kColBorderElev, pill_h * 0.5f, 0, 1.0f);

        const float csz = S(48.0f);
        const float cgap = S(14.0f);
        const float sx = p0.x + (pill_w - (csz * 5.0f + cgap * 4.0f)) * 0.5f;
        const float sy = p0.y + (pill_h - csz) * 0.5f;
        const bool muted = core_->IsMuted();
        const bool deaf = core_->IsDeafened();
        const bool live = snap.local_streaming;

        ImGui::SetCursorScreenPos(ImVec2(sx, sy));
        if (icons::IconButton("##vc_mic", ImVec2(csz, csz),
                              muted ? kColLiveRed : kColActiveRow,
                              muted ? kColRed : kColPressedRow,
                              [this, muted](ImDrawList* d, ImVec2 c, bool) {
                                  icons::DrawMic(d, c, S(22.0f), IM_COL32(255, 255, 255, 255), muted);
                              }, muted ? "Ativar microfone" : "Silenciar microfone", csz * 0.5f)) {
            core_->SetMuted(!muted);
        }

        ImGui::SetCursorScreenPos(ImVec2(sx + (csz + cgap) * 1.0f, sy));
        if (icons::IconButton("##vc_deaf", ImVec2(csz, csz),
                              deaf ? kColLiveRed : kColActiveRow,
                              deaf ? kColRed : kColPressedRow,
                              [this, deaf](ImDrawList* d, ImVec2 c, bool) {
                                  icons::DrawHeadphones(d, c, S(22.0f), IM_COL32(255, 255, 255, 255), deaf);
                              }, deaf ? "Reativar áudio" : "Ensurdecer", csz * 0.5f)) {
            core_->SetDeafened(!deaf);
        }

        ImGui::SetCursorScreenPos(ImVec2(sx + (csz + cgap) * 2.0f, sy));
        {
            const bool cam_on = snap.local_camera_on;
            if (icons::IconButton("##vc_cam", ImVec2(csz, csz),
                                  cam_on ? kColGreen : kColActiveRow,
                                  cam_on ? kColGreenHov : kColPressedRow,
                                  [this, cam_on](ImDrawList* d, ImVec2 c, bool) {
                                      icons::DrawCamera(d, c, S(22.0f), IM_COL32(255, 255, 255, 255), !cam_on);
                                  }, cam_on ? "Desligar câmera" : "Ligar câmera", csz * 0.5f)) {
                ToggleCamera(snap);
            }
        }

        ImGui::SetCursorScreenPos(ImVec2(sx + (csz + cgap) * 3.0f, sy));
        if (icons::IconButton("##vc_share", ImVec2(csz, csz),
                              live ? kColGreen : kColActiveRow,
                              live ? kColGreenHov : kColBlurple,
                              [this](ImDrawList* d, ImVec2 c, bool) {
                                  icons::DrawScreenShare(d, c, S(22.0f), IM_COL32(255, 255, 255, 255));
                              }, live ? "Parar transmissão" : "Compartilhar tela", csz * 0.5f)) {
            if (live) {
                core_->StopScreenShare();
            } else {
                OpenShareModal();
            }
        }

        ImGui::SetCursorScreenPos(ImVec2(sx + (csz + cgap) * 4.0f, sy));
        if (icons::IconButton("##vc_hangup", ImVec2(csz, csz), kColLiveRed, kColRed,
                              [this](ImDrawList* d, ImVec2 c, bool) {
                                  icons::DrawHangup(d, c, S(22.0f), IM_COL32(255, 255, 255, 255));
                              }, "Desconectar da call", csz * 0.5f)) {
            core_->LeaveVoiceChannel();
            viewing_voice_stage_ = false;
            stream_theatre_mode_ = false;
        }

        // Soundboard: botão redondo à direita da pílula de controles
        RenderSoundboardButton(ImVec2(p1.x + S(14.0f), sy), csz, snap);
        ImGui::EndChild();
    }

    ImGui::EndChild();
    ImGui::PopStyleColor();
}

void AppUI::BuildMemberList(const ClientSnapshot& snap, const GuildInfo* active_guild) {
    // Separa os peers online (tratando outros peers Invisíveis que não estão em voz como offline) da lista de offline
    std::vector<const PeerInfo*> visible_online;
    std::unordered_set<uint64_t> online_aids;
    member_list_ = {};
    member_list_.snap = drawn_snap_; // segura o estado: as linhas apontam para dentro dele
    member_list_.guild = active_guild;
    std::vector<PeerInfo>& offline_peers = member_list_.offline;

    // PC + celular da mesma conta viram uma linha só (prefere quem está em voz, senão o PC)
    for (const PeerInfo* pp : MergeAccountPeers(snap.peers, snap.self_peer_id)) {
        const PeerInfo& p = *pp;
        bool is_self = (p.id == snap.self_peer_id);
        bool hidden_invis = (!is_self && p.presence == PresenceStatus::Invisible && p.voice_channel_id == 0);
        if (hidden_invis) {
            PeerInfo off = p;
            off.id = 0;
            off.online = false;
            off.speaking = false;
            off.streaming = false;
            offline_peers.push_back(std::move(off));
            if (p.account_id != 0) online_aids.insert(p.account_id); // evita duplicar o que já veio de members[]
        } else {
            visible_online.push_back(&p);
            if (p.account_id != 0) online_aids.insert(p.account_id);
        }
    }

    if (active_guild) {
        for (const auto& m : active_guild->members) {
            if (m.account_id == 0) continue;
            if (online_aids.count(m.account_id) != 0) continue;
            PeerInfo off{};
            off.id = 0;
            off.account_id = m.account_id;
            off.handle = m.handle;
            off.username = m.username.empty() ? "Membro" : m.username;
            off.accent_color = m.accent_color;
            off.banner_color = m.banner_color;
            off.custom_status = m.custom_status;
            off.bio = m.bio;
            off.avatar_hash = m.avatar_hash;
            off.banner_hash = m.banner_hash;
            off.is_app_owner = m.is_app_owner;
            off.online = false;
            off.presence = PresenceStatus::Invisible;
            offline_peers.push_back(std::move(off));
        }
        std::sort(offline_peers.begin(), offline_peers.end(), [](const PeerInfo& a, const PeerInfo& b) {
            if (a.is_app_owner != b.is_app_owner) return a.is_app_owner > b.is_app_owner;
            return a.username < b.username;
        });
    }

    member_list_.online_count = visible_online.size();

    // Agrupamento REAL por RoleInfo::hoist:
    // 1. DONO DO GABCORD -> 2. Cada cargo do servidor em destaque -> 3. EM CALL -> 4. ONLINE -> 5. OFFLINE
    std::vector<MemberSection>& sections = member_list_.sections;
    std::vector<bool> placed(visible_online.size(), false);

    // 1. Seção do dono do app (online)
    MemberSection owner_sec{ "DONO DO GABCORD", kColGold, false, {} };
    for (size_t i = 0; i < visible_online.size(); ++i) {
        if (visible_online[i]->is_app_owner) {
            owner_sec.peers.push_back(visible_online[i]);
            placed[i] = true;
        }
    }
    if (!owner_sec.peers.empty()) sections.push_back(std::move(owner_sec));

    // 2. Cargos do servidor em destaque (respeita a caixinha RoleInfo::hoist do modal de Cargos!)
    if (active_guild) {
        std::vector<const RoleInfo*> hoisted_roles;
        for (const auto& r : active_guild->roles) {
            if (r.hoist && !r.is_default) hoisted_roles.push_back(&r);
        }
        std::sort(hoisted_roles.begin(), hoisted_roles.end(), [](const RoleInfo* a, const RoleInfo* b) {
            if (a->position != b->position) return a->position > b->position;
            return a->id < b->id;
        });

        for (const RoleInfo* hr : hoisted_roles) {
            ImU32 hcol = (hr->color != 0 && hr->color != 0x99AAB5u) ? RgbToImU32(hr->color) : kColTextMuted;
            MemberSection sec{ UpperUtf8(hr->name), hcol, false, {} };
            for (size_t i = 0; i < visible_online.size(); ++i) {
                if (placed[i]) continue;
                auto proles = GetMemberRolesSorted(*active_guild, visible_online[i]->account_id);
                for (const RoleInfo* pr : proles) {
                    if (pr->hoist && !pr->is_default) {
                        if (pr->id == hr->id) {
                            sec.peers.push_back(visible_online[i]);
                            placed[i] = true;
                        }
                        break;
                    }
                }
            }
            if (!sec.peers.empty()) sections.push_back(std::move(sec));
        }
    }

    // 3. Restante: EM CALL e ONLINE
    MemberSection voice_sec{ "EM CALL", kColGreen, false, {} };
    MemberSection online_sec{ "ONLINE", kColTextMuted, false, {} };
    for (size_t i = 0; i < visible_online.size(); ++i) {
        if (placed[i]) continue;
        if (visible_online[i]->voice_channel_id != 0) voice_sec.peers.push_back(visible_online[i]);
        else online_sec.peers.push_back(visible_online[i]);
    }
    if (!voice_sec.peers.empty()) sections.push_back(std::move(voice_sec));
    if (!online_sec.peers.empty()) sections.push_back(std::move(online_sec));

    // 4. Seção fixa de membros OFFLINE
    if (!offline_peers.empty()) {
        MemberSection off_sec{ "OFFLINE", kColTextSubtle, true, {} };
        off_sec.peers.reserve(offline_peers.size());
        for (const auto& op : offline_peers) off_sec.peers.push_back(&op);
        sections.push_back(std::move(off_sec));
    }
}

void AppUI::RenderMemberList(const ClientSnapshot& snap, const GuildInfo* active_guild) {
    ImDrawList* dl = ImGui::GetWindowDrawList();
    ImVec2 wp = ImGui::GetWindowPos();
    const float mem_w = ImGui::GetWindowWidth();
    const float hdr_h = S(kBaseHeaderH);
    dl->AddLine(ImVec2(wp.x, wp.y + hdr_h - 1.0f), ImVec2(wp.x + mem_w, wp.y + hdr_h - 1.0f), kColBorderPane, 1.0f);

    // Só o estado novo (alguém entrou, mudou de cargo...) refaz a lista; nos outros quadros ela vem pronta
    if (member_list_.snap != drawn_snap_ || member_list_.guild != active_guild) BuildMemberList(snap, active_guild);
    const size_t online_count = member_list_.online_count;
    const size_t offline_count = member_list_.offline.size();
    const size_t total_count = online_count + offline_count;

    // Cabeçalho fixo de 56px com pílula de online ao vivo e contagem total
    {
        if (font_semibold_) ImGui::PushFont(font_semibold_);
        float ty = std::round((hdr_h - ImGui::GetTextLineHeight()) * 0.5f);
        dl->AddText(ImVec2(wp.x + S(16.0f), wp.y + ty), kColTextPrimary, "Membros");
        if (font_semibold_) ImGui::PopFont();

        char pill_buf[48];
        if (offline_count == 0) {
            std::snprintf(pill_buf, sizeof(pill_buf), "%zu online", online_count);
        } else {
            std::snprintf(pill_buf, sizeof(pill_buf), "%zu / %zu", online_count, total_count);
        }
        if (font_small_) ImGui::PushFont(font_small_);
        ImVec2 ps = ImGui::CalcTextSize(pill_buf);
        float pw = ps.x + S(26.0f);
        float ph = ps.y + S(8.0f);
        ImVec2 p0(wp.x + mem_w - pw - S(12.0f), wp.y + std::round((hdr_h - ph) * 0.5f));
        dl->AddRectFilled(p0, ImVec2(p0.x + pw, p0.y + ph), kColCardBg, ph * 0.5f);
        dl->AddRect(p0, ImVec2(p0.x + pw, p0.y + ph), kColBorderPane, ph * 0.5f, 0, 1.0f);
        dl->AddCircleFilled(ImVec2(p0.x + S(11.0f), p0.y + ph * 0.5f), S(3.8f), kColGreen, 14);
        dl->AddText(ImVec2(p0.x + S(19.0f), p0.y + S(4.0f)), kColTextSecondary, pill_buf);
        if (font_small_) ImGui::PopFont();

        ImGui::SetCursorPos(ImVec2(0.0f, 0.0f));
        ImGui::InvisibleButton("##mem_hdr_tip", ImVec2(mem_w, hdr_h));
        if (ImGui::IsItemHovered()) {
            char msub[96];
            std::snprintf(msub, sizeof(msub), "%zu online · %zu offline · %zu no total",
                          online_count, offline_count, total_count);
            icons::ShowItemTooltip("Membros do servidor", msub, nullptr, kColGreen);
        }
    }

    // Lista de membros rolável fixada certinho embaixo do cabeçalho de 48px
    ImGui::SetCursorPos(ImVec2(0.0f, hdr_h));
    ImGui::BeginChild("##MemberScroll", ImVec2(0.0f, 0.0f), false);
    ImDrawList* mdl = ImGui::GetWindowDrawList();
    const float avail_w = ImGui::GetContentRegionAvail().x;
    ImGui::Dummy(ImVec2(0.0f, S(6.0f)));

    const float row_h = S(52.0f);
    const uint32_t now_ms_mem = NowSteadyMs();
    int offline_uid = 0;
    // Linha fora da tela só reserva o lugar dela. Sobra uma de folga para cada lado (setas do teclado), e com
    // um menu aberto todas continuam valendo, senão o menu de quem saiu da vista fecharia sozinho.
    const float vis_top = mdl->GetClipRectMin().y - row_h * 2.0f;
    const float vis_bottom = mdl->GetClipRectMax().y + row_h * 2.0f;
    const bool menu_open = ImGui::IsPopupOpen("", ImGuiPopupFlags_AnyPopupId | ImGuiPopupFlags_AnyPopupLevel);
    for (const auto& sec : member_list_.sections) {
        ImGui::Dummy(ImVec2(0, S(8.0f)));
        ImGui::SetCursorPosX(S(14.0f));
        if (font_small_) ImGui::PushFont(font_small_);
        // O nome do cargo encurta; a contagem aparece sempre
        const std::string sec_n = " — " + std::to_string(sec.peers.size());
        const float sec_w = avail_w - S(28.0f) - ImGui::CalcTextSize(sec_n.c_str()).x;
        ImGui::TextColored(ImGui::ColorConvertU32ToFloat4(sec.title_col), "%s%s", TruncateToWidth(sec.title, sec_w).c_str(), sec_n.c_str());
        if (font_small_) ImGui::PopFont();

        for (const PeerInfo* peer : sec.peers) {
            const bool is_offline = sec.is_offline || !peer->online;
            const bool is_self = (!is_offline && peer->id == snap.self_peer_id);
            const int push_id = is_offline ? (190000 + (++offline_uid)) : (90000 + static_cast<int>(peer->id));
            ImGui::SetCursorPosX(S(8.0f));
            ImVec2 p = ImGui::GetCursorScreenPos();
            ImVec2 sz(std::max(S(60.0f), avail_w - S(16.0f)), row_h);
            if (!menu_open && (p.y + row_h < vis_top || p.y > vis_bottom)) {
                ImGui::Dummy(sz);
                continue;
            }
            ImGui::PushID(push_id);
            if (ImGui::InvisibleButton("##mem_btn", sz)) {
                OpenProfilePopout(*peer, is_self, ImVec2(p.x - S(12.0f), p.y - S(8.0f)), true);
            }
            bool hov = ImGui::IsItemHovered();
            if (hov) {
                ImGui::SetMouseCursor(ImGuiMouseCursor_Hand);
                mdl->AddRectFilled(p, ImVec2(p.x + sz.x, p.y + sz.y), kColHoverRow, S(8.0f));
                mdl->AddRect(p, ImVec2(p.x + sz.x, p.y + sz.y), kColBorderPane, S(8.0f), 0, 1.0f);
            }
            if (BeginMenuPopup("##mem_ctx", 0)) {
                RenderPeerContextMenu(*peer, active_guild, snap, is_self);
                ImGui::EndPopup();
            }

            ImVec2 av(p.x + S(24.0f), p.y + row_h * 0.5f);
            std::string av_h = is_self ? core_->GetSelfAvatarHash() : peer->avatar_hash;
            DrawUserAvatar(mdl, av, S(17.5f), peer->accent_color, peer->username, av_h, font_small_, now_ms_mem);
            if (is_offline) {
                mdl->AddCircleFilled(av, S(17.8f), WithAlpha(kColSidebarBg, 136), 28);
            }

            // Bolinha indicadora de status de presença
            ImVec2 dc(av.x + S(12.5f), av.y + S(12.5f));
            mdl->AddCircleFilled(dc, S(5.8f), hov ? kColHoverRow : kColSidebarBg, 18);
            const bool row_mobile = !is_offline && PeerOnMobile(*peer) && peer->presence != PresenceStatus::Invisible;
            if (row_mobile) {
                // Só no celular (ou na call pelo celular): o status aparece como um celular
                ImU32 pcol = kColGreen;
                if (peer->streaming) pcol = kColLiveRed;
                else if (peer->presence == PresenceStatus::Idle) pcol = kColAmber;
                else if (peer->presence == PresenceStatus::Dnd) pcol = kColRed;
                mdl->AddRectFilled(ImVec2(dc.x - S(4.6f), dc.y - S(6.6f)), ImVec2(dc.x + S(4.6f), dc.y + S(6.6f)),
                                   hov ? kColHoverRow : kColSidebarBg, S(2.5f));
                DrawPhoneGlyph(mdl, dc, S(10.5f), pcol, hov ? kColHoverRow : kColSidebarBg);
            } else if (is_offline || peer->presence == PresenceStatus::Invisible) {
                mdl->AddCircleFilled(dc, S(4.0f), kColTextSubtle, 18);
                mdl->AddCircleFilled(dc, S(2.0f), hov ? kColHoverRow : kColSidebarBg, 14);
            } else {
                ImU32 pcol = kColGreen;
                if (peer->streaming) pcol = kColLiveRed;
                else if (peer->presence == PresenceStatus::Idle) pcol = kColAmber;
                else if (peer->presence == PresenceStatus::Dnd) pcol = kColRed;
                mdl->AddCircleFilled(dc, S(4.0f), pcol, 18);
            }

            ImU32 name_col = is_offline ? kColTextMuted : kColTextPrimary;
            const RoleInfo* top_role = nullptr;
            if (active_guild) {
                auto roles = GetMemberRolesSorted(*active_guild, peer->account_id);
                for (const RoleInfo* r : roles) {
                    if (!r->is_default && !top_role) top_role = r;
                    if (!peer->is_app_owner && r->color != 0 && r->color != 0x99AAB5u) {
                        name_col = RgbToImU32(r->color, is_offline ? 145 : 255);
                        break;
                    }
                }
            }
            if (peer->is_app_owner) {
                name_col = is_offline ? IM_COL32(204, 158, 66, 200) : kColGold;
            }

            const bool in_voice_badge = (!is_offline && peer->voice_channel_id != 0);
            const float right_icon_reserve = in_voice_badge ? S(24.0f) : 0.0f;

            if (font_semibold_) ImGui::PushFont(font_semibold_);
            const float crown_reserve = peer->is_app_owner ? S(20.0f) : 0.0f;
            std::string mname = TruncateToWidth(peer->username, sz.x - S(58.0f) - crown_reserve - right_icon_reserve);
            ImVec2 mnsz = ImGui::CalcTextSize(mname.c_str());
            mdl->AddText(ImVec2(p.x + S(49.0f), p.y + S(7.0f)), name_col, mname.c_str());
            if (peer->is_app_owner) {
                icons::DrawCrown(mdl, ImVec2(p.x + S(56.0f) + mnsz.x, p.y + S(7.0f) + mnsz.y * 0.5f),
                                 S(13.0f), is_offline ? IM_COL32(204, 158, 66, 185) : kColGold);
            }
            if (font_semibold_) ImGui::PopFont();

            if (in_voice_badge) {
                ImVec2 sc(p.x + sz.x - S(15.0f), p.y + row_h * 0.5f);
                icons::DrawSpeaker(mdl, sc, S(14.5f), kColGreen);
            }

            std::string sub_str;
            if (is_offline) {
                sub_str = "Offline";
            } else if (peer->streaming) {
                sub_str = "Transmitindo";
            } else if (!peer->activity.empty()) {
                sub_str = peer->activity;
            } else if (!peer->custom_status.empty()) {
                sub_str = peer->custom_status;
            } else if (peer->is_app_owner) {
                sub_str = "Dono do GABCORD";
            } else if (peer->voice_channel_id != 0) {
                sub_str = "Em call";
            } else if (top_role) {
                sub_str = top_role->name;
            } else if (peer->presence == PresenceStatus::Idle) {
                sub_str = "Ausente";
            } else if (peer->presence == PresenceStatus::Dnd) {
                sub_str = "Não Perturbe";
            } else if (peer->presence == PresenceStatus::Invisible) {
                sub_str = "Invisível";
            } else if (PeerOnMobile(*peer)) {
                sub_str = "No celular";
            } else {
                sub_str = "Online";
            }
            if (font_small_) ImGui::PushFont(font_small_);
            sub_str = TruncateToWidth(sub_str, sz.x - S(58.0f) - right_icon_reserve);
            ImU32 sub_col = (!is_offline && peer->streaming) ? kColRed
                          : (is_offline ? kColTextSubtle
                                        : ((!peer->custom_status.empty() || peer->voice_channel_id != 0 || !top_role)
                                               ? kColTextMuted
                                               : RgbToImU32(top_role->color, 215)));
            mdl->AddText(ImVec2(p.x + S(49.0f), p.y + S(29.0f)), sub_col, sub_str.c_str());
            if (font_small_) ImGui::PopFont();

            ImGui::PopID();
        }
    }
    ImGui::Dummy(ImVec2(0.0f, S(10.0f)));
    ImGui::EndChild();
}

void AppUI::RenderPeerContextMenu(const PeerInfo& peer, const GuildInfo* active_guild,
                                  const ClientSnapshot& snap, bool is_self) {
    if (font_semibold_) ImGui::PushFont(font_semibold_);
    ImGui::TextColored(peer.is_app_owner ? ImGui::ColorConvertU32ToFloat4(kColGold)
                                         : ImGui::ColorConvertU32ToFloat4(kColTextPrimary),
                       "%s", peer.username.c_str());
    if (font_semibold_) ImGui::PopFont();
    if (!peer.handle.empty()) {
        if (font_small_) ImGui::PushFont(font_small_);
        ImGui::TextColored(ImGui::ColorConvertU32ToFloat4(kColTextSubtle), "@%s", peer.handle.c_str());
        if (font_small_) ImGui::PopFont();
    }
    ImGui::Separator();
    if (ImGui::MenuItem("Ver perfil")) {
        OpenProfilePopout(peer, is_self, ImGui::GetIO().MousePos, false);
    }
    if (!peer.handle.empty()) {
        if (!is_self && active_guild && !viewing_friends_ && !viewing_voice_stage_ && selected_text_channel_id_ != 0 &&
            editing_msg_id_ == 0 && ImGui::MenuItem("Mencionar no chat")) {
            InsertIntoComposer("@" + peer.handle + " ", true);
            focus_chat_input_ = true;
        }
        if (ImGui::MenuItem("Copiar @usuário")) {
            ImGui::SetClipboardText(("@" + peer.handle).c_str());
            ShowToast("@" + peer.handle + " copiado", ToastKind::Success, 1600);
        }
    }
    if (!is_self && peer.account_id != 0 && snap.authenticated) {
        const auto same = [&](const auto& e) { return e.account_id == peer.account_id; };
        const auto req = std::find_if(snap.friend_requests.begin(), snap.friend_requests.end(), same);
        if (std::any_of(snap.friends.begin(), snap.friends.end(), same)) {
            if (ImGui::MenuItem("Remover amigo")) {
                const uint64_t fid = peer.account_id;
                RequestConfirm("Remover amigo", "Remover " + peer.username + " da sua lista de amigos?", "Remover",
                               [this, fid]() { core_->RemoveFriend(fid); });
            }
        } else if (req != snap.friend_requests.end()) {
            if (req->incoming && ImGui::MenuItem("Aceitar pedido de amizade")) core_->RespondFriendRequest(peer.account_id, true);
            if (ImGui::MenuItem(req->incoming ? "Recusar pedido de amizade" : "Cancelar pedido de amizade")) core_->RespondFriendRequest(peer.account_id, false);
        } else if (!peer.handle.empty() && ImGui::MenuItem("Adicionar amigo")) {
            core_->SendFriendRequest(peer.handle);
            ShowToast("Enviando pedido de amizade...", ToastKind::Info, 1600);
        }
    }
    if (!is_self) {
        if (peer.id != 0) {
            ImGui::Separator();
            float vol = core_->Audio().GetPeerVolume(peer.id) * 100.0f;
            char vol_txt[16];
            std::snprintf(vol_txt, sizeof(vol_txt), "%.0f%%", vol);
            const float vol_w = std::max(S(190.0f), ImGui::GetContentRegionAvail().x); // num menu a largura sai do conteúdo
            ui::SliderHeader("VOLUME DO USUÁRIO", vol_txt, vol_w, font_small_);
            ImGui::SetNextItemWidth(vol_w);
            if (ImGui::SliderFloat("##peer_vol", &vol, peer.is_app_owner ? 25.0f : 0.0f, 200.0f, "")) {
                core_->SetPeerVolumePersistent(peer.id, peer.account_id, vol / 100.0f);
            }
            if (!peer.is_app_owner) {
                bool lmuted = core_->Audio().GetPeerLocalMute(peer.id);
                if (ImGui::Checkbox("Silenciar para mim", &lmuted)) {
                    core_->SetPeerMutePersistent(peer.id, peer.account_id, lmuted);
                }
            }
        }

        if (active_guild) {
            const uint64_t my_aid = snap.self_account.account_id;
            const bool my_owner = snap.self_account.is_app_owner;
            bool can_mute = CanModerateTarget(*active_guild, my_aid, my_owner, peer.account_id, peer.is_app_owner, Perm_MuteMembers);
            bool can_deaf = CanModerateTarget(*active_guild, my_aid, my_owner, peer.account_id, peer.is_app_owner, Perm_DeafenMembers);
            bool can_move = CanModerateTarget(*active_guild, my_aid, my_owner, peer.account_id, peer.is_app_owner, Perm_MoveMembers);
            bool can_kick = CanModerateTarget(*active_guild, my_aid, my_owner, peer.account_id, peer.is_app_owner, Perm_KickMembers);
            bool can_ban  = CanModerateTarget(*active_guild, my_aid, my_owner, peer.account_id, peer.is_app_owner, Perm_BanMembers);

            if (can_mute || can_deaf || can_move || can_kick || can_ban) {
                ImGui::Separator();
                if (can_mute && peer.id != 0) {
                    if (ImGui::MenuItem(peer.server_muted ? "Dessilenciar no servidor" : "Silenciar no servidor")) {
                        core_->ModerateMember(active_guild->id, peer.id, peer.account_id,
                                              peer.server_muted ? "server_unmute" : "server_mute");
                    }
                }
                if (can_deaf && peer.id != 0) {
                    if (ImGui::MenuItem(peer.server_deafened ? "Liberar áudio no servidor" : "Ensurdecer no servidor")) {
                        core_->ModerateMember(active_guild->id, peer.id, peer.account_id,
                                              peer.server_deafened ? "server_undeafen" : "server_deafen");
                    }
                }
                if (can_move && peer.voice_channel_id != 0 && peer.id != 0) {
                    if (ImGui::MenuItem("Desconectar da call")) {
                        core_->ModerateMember(active_guild->id, peer.id, peer.account_id, "kick_voice");
                    }
                }
                if (can_kick) {
                    ImGui::PushStyleColor(ImGuiCol_Text, ImGui::ColorConvertU32ToFloat4(kColRed));
                    if (ImGui::MenuItem("Expulsar do servidor")) {
                        const uint64_t gid = active_guild->id;
                        const uint32_t pid = peer.id;
                        const uint64_t aid = peer.account_id;
                        RequestConfirm("Expulsar do servidor", "Expulsar " + peer.username + " do servidor? A pessoa pode voltar com um convite.",
                                       "Expulsar", [this, gid, pid, aid]() { core_->ModerateMember(gid, pid, aid, "kick_guild"); });
                    }
                    ImGui::PopStyleColor();
                }
                if (can_ban) {
                    ImGui::PushStyleColor(ImGuiCol_Text, ImGui::ColorConvertU32ToFloat4(kColRed));
                    if (ImGui::MenuItem("Banir do servidor")) {
                        const uint64_t gid = active_guild->id;
                        const uint32_t pid = peer.id;
                        const uint64_t aid = peer.account_id;
                        RequestConfirm("Banir do servidor", "Banir " + peer.username + "? A pessoa sai e não consegue voltar até alguém tirar o banimento.",
                                       "Banir", [this, gid, pid, aid]() { core_->ModerateMember(gid, pid, aid, "ban_guild"); });
                    }
                    ImGui::PopStyleColor();
                }
            }
        }
    }
    if (peer.streaming) {
        ImGui::Separator();
        if (ImGui::MenuItem("Assistir transmissão")) {
            core_->WatchStream(peer.id);
            viewing_voice_stage_ = true;
        }
    }
    // Cargos direto no clique direito, para quem pode gerenciar cargos
    if (active_guild && peer.account_id != 0 &&
        GuildMemberHasPermission(*active_guild, snap.self_account.account_id, snap.self_account.is_app_owner, Perm_ManageRoles) &&
        (!peer.is_app_owner || snap.self_account.is_app_owner)) {
        ImGui::Dummy(ImVec2(0, S(4.0f)));
        RenderAssignRoleMenu(*active_guild, snap, peer);
    }
}

void AppUI::RenderCreateOrJoinModal(const ClientSnapshot& snap) {
    if (kSingleOfficialServerMode) {
        open_create_join_modal_ = false;
        return;
    }
    if (open_create_join_modal_) {
        ImGui::OpenPopup("Adicionar servidor");
        open_create_join_modal_ = false;
    }

    bool should_close = false;
    if (BeginCleanModal("Adicionar servidor", ImVec2(486, 388), should_close)) {
        const float avail_w = ImGui::GetContentRegionAvail().x;
        ImDrawList* dl = ImGui::GetWindowDrawList();

        // Controle segmentado de 2 abas: Criar servidor | Entrar com convite
        {
            ImVec2 tp = ImGui::GetCursorScreenPos();
            const float th = S(36.0f);
            dl->AddRectFilled(tp, ImVec2(tp.x + avail_w, tp.y + th), kColSidebarBg, S(9.0f));
            dl->AddRect(tp, ImVec2(tp.x + avail_w, tp.y + th), kColBorderPane, S(9.0f), 0, 1.0f);
            const float pad = S(3.0f);
            const float tw = (avail_w - pad * 3.0f) * 0.5f;
            const char* tlbls[2] = { "Criar servidor", "Entrar com convite" };
            for (int i = 0; i < 2; ++i) {
                bool sel = (create_join_tab_ == i);
                ImGui::SetCursorScreenPos(ImVec2(tp.x + pad + i * (tw + pad), tp.y + pad));
                ImGui::PushStyleColor(ImGuiCol_Button, sel ? ImGui::ColorConvertU32ToFloat4(kColCardBg) : ImVec4(0, 0, 0, 0));
                ImGui::PushStyleColor(ImGuiCol_ButtonHovered, sel ? ImGui::ColorConvertU32ToFloat4(kColCardBg) : ImGui::ColorConvertU32ToFloat4(kColHoverRow));
                ImGui::PushStyleColor(ImGuiCol_ButtonActive, ImGui::ColorConvertU32ToFloat4(kColActiveRow));
                ImGui::PushStyleColor(ImGuiCol_Text, sel ? ImGui::ColorConvertU32ToFloat4(kColTextPrimary) : ImGui::ColorConvertU32ToFloat4(kColTextMuted));
                ImGui::PushStyleVar(ImGuiStyleVar_FrameRounding, S(7.0f));
                ImGui::PushStyleVar(ImGuiStyleVar_FrameBorderSize, sel ? 1.0f : 0.0f);
                if (sel) ImGui::PushStyleColor(ImGuiCol_Border, ImGui::ColorConvertU32ToFloat4(kColBorderElev));
                if (sel && font_semibold_) ImGui::PushFont(font_semibold_);
                if (ImGui::Button(tlbls[i], ImVec2(tw, th - pad * 2.0f))) {
                    create_join_tab_ = i;
                }
                if (ImGui::IsItemHovered()) ImGui::SetMouseCursor(ImGuiMouseCursor_Hand);
                if (sel && font_semibold_) ImGui::PopFont();
                if (sel) ImGui::PopStyleColor();
                ImGui::PopStyleVar(2);
                ImGui::PopStyleColor(4);
            }
            ImGui::SetCursorScreenPos(ImVec2(tp.x, tp.y + th + S(14.0f)));
        }

        if (create_join_tab_ == 0) {
            if (font_small_) ImGui::PushFont(font_small_);
            ImGui::TextColored(ImGui::ColorConvertU32ToFloat4(kColTextMuted), "NOME DO SERVIDOR");
            if (font_small_) ImGui::PopFont();

            ImGui::SetNextItemWidth(-1);
            bool enter_create = ImGui::InputTextWithHint("##srv_name", "Ex: Squad da Madrugada",
                                                         buf_new_server_name_, sizeof(buf_new_server_name_),
                                                         ImGuiInputTextFlags_EnterReturnsTrue);
            DrawItemFocusBorder(S(7.0f));

            ImGui::Dummy(ImVec2(0, S(8.0f)));
            if (font_small_) ImGui::PushFont(font_small_);
            ImGui::TextColored(ImGui::ColorConvertU32ToFloat4(kColTextMuted), "COR DO ÍCONE");
            if (font_small_) ImGui::PopFont();
            uint32_t picked_col = kAccentSwatches[new_server_color_idx_];
            if (DrawAccentSwatchRow("new_srv_c", picked_col, dpi_scale_)) {
                for (int i = 0; i < 8; ++i) if (kAccentSwatches[i] == picked_col) new_server_color_idx_ = i;
            }

            // Linha fina do rodapé + ações
            const float pad_y = ImGui::GetStyle().WindowPadding.y;
            ImGui::SetCursorPosY(ImGui::GetWindowHeight() - pad_y - S(52.0f));
            {
                ImVec2 sp = ImGui::GetCursorScreenPos();
                dl->AddLine(sp, ImVec2(sp.x + avail_w, sp.y), kColBorderPane, 1.0f);
            }
            ImGui::Dummy(ImVec2(0, S(8.0f)));
            const float bw = (avail_w - S(10.0f)) * 0.5f;
            PushPrimaryBtnStyle();
            if (ImGui::Button("Criar servidor", ImVec2(bw, S(36.0f))) || enter_create) {
                std::string sname = (buf_new_server_name_[0] != '\0') ? buf_new_server_name_ : "Meu Servidor";
                uint32_t rgb = kAccentSwatches[new_server_color_idx_];
                pending_select_guild_name_ = sname;
                if (snap.conn_state == ConnectionState::Connected && snap.connected_is_local) {
                    core_->CreateGuild(sname, rgb, true);
                    open_invite_modal_ = true;
                } else {
                    viewing_friends_ = false;
                    auto_open_invite_on_connect_ = true;
                    if (!core_->StartLocalHost(static_cast<uint16_t>(input_host_port_), sname, rgb)) {
                        auto_open_invite_on_connect_ = false;
                        pending_select_guild_name_.clear();
                    }
                }
                ImGui::CloseCurrentPopup();
            }
            if (ImGui::IsItemHovered()) ImGui::SetMouseCursor(ImGuiMouseCursor_Hand);
            PopPrimaryBtnStyle();
            ImGui::SameLine(0, S(10.0f));
            if (ImGui::Button("Cancelar", ImVec2(bw, S(36.0f)))) ImGui::CloseCurrentPopup();
            if (ImGui::IsItemHovered()) ImGui::SetMouseCursor(ImGuiMouseCursor_Hand);
        } else {
            ImGui::PushTextWrapPos(ImGui::GetCursorPosX() + avail_w);
            ImGui::TextColored(ImGui::ColorConvertU32ToFloat4(kColTextSecondary),
                               "Cole abaixo o link de convite recebido de um amigo para conectar diretamente ao servidor.");
            ImGui::PopTextWrapPos();
            ImGui::Dummy(ImVec2(0, S(10.0f)));

            if (font_small_) ImGui::PushFont(font_small_);
            ImGui::TextColored(ImGui::ColorConvertU32ToFloat4(kColTextMuted), "LINK DE CONVITE");
            if (font_small_) ImGui::PopFont();

            ImGui::SetNextItemWidth(-1);
            bool enter_join = ImGui::InputTextWithHint("##join_link", "gabcord://join/...",
                                                       buf_join_link_, sizeof(buf_join_link_),
                                                       ImGuiInputTextFlags_EnterReturnsTrue);
            DrawItemFocusBorder(S(7.0f));

            // Linha fina do rodapé + ações
            const float pad_y = ImGui::GetStyle().WindowPadding.y;
            ImGui::SetCursorPosY(ImGui::GetWindowHeight() - pad_y - S(52.0f));
            {
                ImVec2 sp = ImGui::GetCursorScreenPos();
                dl->AddLine(sp, ImVec2(sp.x + avail_w, sp.y), kColBorderPane, 1.0f);
            }
            ImGui::Dummy(ImVec2(0, S(8.0f)));
            const float bw = (avail_w - S(10.0f)) * 0.5f;
            PushSuccessBtnStyle();
            if ((ImGui::Button("Entrar no servidor", ImVec2(bw, S(36.0f))) || enter_join) && buf_join_link_[0] != '\0') {
                if (core_->JoinByInviteLink(buf_join_link_)) {
                    viewing_voice_stage_ = false;
                    ShowToast("Conectando ao servidor...", ToastKind::Info, 2400);
                    ImGui::CloseCurrentPopup();
                } else {
                    ShowToast("Link de convite inválido.", ToastKind::Error, 2800);
                }
            }
            if (ImGui::IsItemHovered()) ImGui::SetMouseCursor(ImGuiMouseCursor_Hand);
            PopSuccessBtnStyle();
            ImGui::SameLine(0, S(10.0f));
            if (ImGui::Button("Cancelar", ImVec2(bw, S(36.0f)))) ImGui::CloseCurrentPopup();
            if (ImGui::IsItemHovered()) ImGui::SetMouseCursor(ImGuiMouseCursor_Hand);
        }

        ImGui::EndPopup();
    }
}

void AppUI::RenderInviteModal(const ClientSnapshot& snap, const GuildInfo* active_guild) {
    if (open_invite_modal_) {
        modal_ignore_outside_until_ms_ = NowSteadyMs() + 240u;
        ImGui::OpenPopup("Convidar amigos");
        open_invite_modal_ = false;
    }

    const bool is_dedicated_remote = (!snap.connected_is_local && snap.conn_state == ConnectionState::Connected);
    const bool show_cloud_p2p = !is_dedicated_remote && snap.host_running && snap.has_supabase && snap.authenticated;
    const bool show_cgnat = !is_dedicated_remote && !show_cloud_p2p && snap.host_running && !snap.nat_discovering &&
                            !snap.nat.direct_internet_ready && snap.nat.cgnat_detected;
    const std::string short_code = active_guild ? active_guild->invite_code : std::string{};
    const bool has_code_row = !short_code.empty();
    const float base_h = has_code_row ? 336.0f : 268.0f;
    const float badge_extra = (is_dedicated_remote || show_cloud_p2p || show_cgnat || snap.nat_discovering) ? 58.0f : 0.0f;

    bool should_close = false;
    if (BeginCleanModal("Convidar amigos", ImVec2(556.0f, base_h + badge_extra), should_close, true, true)) {
        const float avail_w = ImGui::GetContentRegionAvail().x;
        ImDrawList* dl = ImGui::GetWindowDrawList();
        uint64_t gid = active_guild ? active_guild->id : (snap.guilds.empty() ? 0 : snap.guilds[0].id);
        std::string link = core_->BuildShareableInviteLink(gid);

        ImGui::PushTextWrapPos(ImGui::GetCursorPosX() + avail_w);
        if (active_guild) {
            ImGui::TextColored(ImGui::ColorConvertU32ToFloat4(kColTextSecondary),
                               "Envie este link para seus amigos entrarem em %s:", active_guild->name.c_str());
        } else {
            ImGui::TextColored(ImGui::ColorConvertU32ToFloat4(kColTextSecondary),
                               "Envie este link de acesso direto para seus amigos:");
        }
        ImGui::PopTextWrapPos();
        ImGui::Dummy(ImVec2(0, S(8.0f)));

        if (font_small_) ImGui::PushFont(font_small_);
        ImGui::TextColored(ImGui::ColorConvertU32ToFloat4(kColTextMuted), "LINK DE CONVITE (1 CLIQUE)");
        if (font_small_) ImGui::PopFont();

        char link_buf[512]{};
        if (!link.empty() && core_->IsStreamerMode()) {
            std::snprintf(link_buf, sizeof(link_buf), "Escondido (modo streamer): use o botão Copiar link");
        } else if (!link.empty()) {
            std::snprintf(link_buf, sizeof(link_buf), "%s", link.c_str());
        } else if (snap.nat_discovering) {
            std::snprintf(link_buf, sizeof(link_buf), "Descobrindo rota pública e gerando link...");
        } else {
            std::snprintf(link_buf, sizeof(link_buf), "Conecte a um servidor para gerar o link.");
        }

        const float copy_w = S(116.0f);
        ImGui::SetNextItemWidth(avail_w - copy_w - S(8.0f));
        ImGui::InputText("##inv_ro", link_buf, sizeof(link_buf), ImGuiInputTextFlags_ReadOnly);
        DrawItemFocusBorder(S(7.0f));
        ImGui::SameLine(0, S(8.0f));
        bool copied = (NowSteadyMs() < copied_btn_until_ms_);
        if (copied) PushSuccessBtnStyle();
        else PushPrimaryBtnStyle();
        ImGui::BeginDisabled(link.empty());
        if (ImGui::Button(copied ? "Copiado!" : "Copiar link", ImVec2(copy_w, S(34.0f))) && !link.empty()) {
            ImGui::SetClipboardText(link.c_str());
            copied_btn_until_ms_ = NowSteadyMs() + 2000;
            ShowToast("Link de convite copiado!", ToastKind::Success, 2000);
        }
        if (ImGui::IsItemHovered()) ImGui::SetMouseCursor(ImGuiMouseCursor_Hand);
        ImGui::EndDisabled();
        if (copied) PopSuccessBtnStyle();
        else PopPrimaryBtnStyle();

        if (has_code_row) {
            ImGui::Dummy(ImVec2(0, S(8.0f)));
            if (font_small_) ImGui::PushFont(font_small_);
            ImGui::TextColored(ImGui::ColorConvertU32ToFloat4(kColTextMuted), "CÓDIGO DO SERVIDOR");
            if (font_small_) ImGui::PopFont();

            char code_buf[64]{};
            std::snprintf(code_buf, sizeof(code_buf), "%s", short_code.c_str());
            ImGui::SetNextItemWidth(avail_w - copy_w - S(8.0f));
            ImGui::InputText("##inv_code_ro", code_buf, sizeof(code_buf), ImGuiInputTextFlags_ReadOnly);
            DrawItemFocusBorder(S(7.0f));
            ImGui::SameLine(0, S(8.0f));
            bool copied_code = (NowSteadyMs() < copied_code_until_ms_);
            if (copied_code) PushSuccessBtnStyle();
            if (ImGui::Button(copied_code ? "Copiado!" : "Copiar código", ImVec2(copy_w, S(34.0f)))) {
                ImGui::SetClipboardText(short_code.c_str());
                copied_code_until_ms_ = NowSteadyMs() + 2000;
                ShowToast("Código " + short_code + " copiado!", ToastKind::Success, 2000);
            }
            if (ImGui::IsItemHovered()) ImGui::SetMouseCursor(ImGuiMouseCursor_Hand);
            if (copied_code) PopSuccessBtnStyle();
        }

        if (is_dedicated_remote) {
            ImGui::Dummy(ImVec2(0, S(8.0f)));
            ImGui::PushStyleColor(ImGuiCol_ChildBg, ImVec4(0.137f, 0.647f, 0.353f, 0.12f));
            ImGui::PushStyleColor(ImGuiCol_Border, ImVec4(0.137f, 0.647f, 0.353f, 0.55f));
            ImGui::PushStyleVar(ImGuiStyleVar_ChildRounding, S(8.0f));
            ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(S(10.0f), S(7.0f)));
            ImGui::BeginChild("##DedSrvBadge", ImVec2(avail_w, 0.0f),
                              ImGuiChildFlags_Borders | ImGuiChildFlags_AutoResizeY, ImGuiWindowFlags_NoScrollbar);
            if (font_small_) ImGui::PushFont(font_small_);
            ImGui::PushTextWrapPos(ImGui::GetCursorPosX() + avail_w - S(22.0f));
            ImGui::TextColored(ImGui::ColorConvertU32ToFloat4(kColGreen),
                               "Servidor dedicado 24/7 conectado — seus amigos entram em 1 clique a qualquer hora.");
            ImGui::PopTextWrapPos();
            if (font_small_) ImGui::PopFont();
            ImGui::EndChild();
            ImGui::PopStyleVar(2);
            ImGui::PopStyleColor(2);
        } else if (show_cloud_p2p) {
            ImGui::Dummy(ImVec2(0, S(8.0f)));
            ImGui::PushStyleColor(ImGuiCol_ChildBg, ImVec4(0.137f, 0.647f, 0.353f, 0.12f));
            ImGui::PushStyleColor(ImGuiCol_Border, ImVec4(0.137f, 0.647f, 0.353f, 0.55f));
            ImGui::PushStyleVar(ImGuiStyleVar_ChildRounding, S(8.0f));
            ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(S(10.0f), S(7.0f)));
            ImGui::BeginChild("##CloudP2pBadge", ImVec2(avail_w, 0.0f),
                              ImGuiChildFlags_Borders | ImGuiChildFlags_AutoResizeY, ImGuiWindowFlags_NoScrollbar);
            if (font_small_) ImGui::PushFont(font_small_);
            ImGui::PushTextWrapPos(ImGui::GetCursorPosX() + avail_w - S(22.0f));
            ImGui::TextColored(ImGui::ColorConvertU32ToFloat4(kColGreen),
                               "Rota automática ligada (nuvem + conexão direta entre PCs): amigos entram de qualquer internet.");
            ImGui::PopTextWrapPos();
            if (font_small_) ImGui::PopFont();
            ImGui::EndChild();
            ImGui::PopStyleVar(2);
            ImGui::PopStyleColor(2);
        } else if (snap.nat_discovering) {
            ImGui::Dummy(ImVec2(0, S(8.0f)));
            if (font_small_) ImGui::PushFont(font_small_);
            ImGui::TextColored(ImGui::ColorConvertU32ToFloat4(kColTextMuted),
                               "Refinando rota externa (UPnP / IPv6) em segundo plano...");
            if (font_small_) ImGui::PopFont();
        } else if (show_cgnat) {
            ImGui::Dummy(ImVec2(0, S(8.0f)));
            ImGui::PushStyleColor(ImGuiCol_ChildBg, ImVec4(0.94f, 0.70f, 0.20f, 0.11f));
            ImGui::PushStyleColor(ImGuiCol_Border, ImVec4(0.94f, 0.70f, 0.20f, 0.55f));
            ImGui::PushStyleVar(ImGuiStyleVar_ChildRounding, S(8.0f));
            ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(S(10.0f), S(7.0f)));
            ImGui::BeginChild("##CgnatWarn", ImVec2(avail_w, 0.0f),
                              ImGuiChildFlags_Borders | ImGuiChildFlags_AutoResizeY, ImGuiWindowFlags_NoScrollbar);
            if (font_small_) ImGui::PushFont(font_small_);
            ImGui::PushTextWrapPos(ImGui::GetCursorPosX() + avail_w - S(22.0f));
            ImGui::TextColored(ImGui::ColorConvertU32ToFloat4(kColAmber),
                               "Operadora em CGNAT sem IPv6: conexões externas podem exigir IPv6 ativo no roteador.");
            ImGui::PopTextWrapPos();
            if (font_small_) ImGui::PopFont();
            ImGui::EndChild();
            ImGui::PopStyleVar(2);
            ImGui::PopStyleColor(2);
        }

        const float pad_y = ImGui::GetStyle().WindowPadding.y;
        ImGui::SetCursorPosY(ImGui::GetWindowHeight() - pad_y - S(50.0f));
        {
            ImVec2 sp = ImGui::GetCursorScreenPos();
            dl->AddLine(sp, ImVec2(sp.x + avail_w, sp.y), kColBorderPane, 1.0f);
        }
        ImGui::Dummy(ImVec2(0, S(8.0f)));
        if (ImGui::Button("Fechar", ImVec2(-1, S(36.0f)))) ImGui::CloseCurrentPopup();
        if (ImGui::IsItemHovered()) ImGui::SetMouseCursor(ImGuiMouseCursor_Hand);
        ImGui::EndPopup();
    }
}

void AppUI::RenderCreateChannelModal(const GuildInfo* active_guild) {
    if (open_channel_modal_) {
        ImGui::OpenPopup("Criar canal");
        open_channel_modal_ = false;
    }

    bool should_close = false;
    if (BeginCleanModal("Criar canal", ImVec2(488, 360), should_close, true, true)) {
        if (active_guild) {
            const float avail_w = ImGui::GetContentRegionAvail().x;
            ImDrawList* dl = ImGui::GetWindowDrawList();

            if (font_small_) ImGui::PushFont(font_small_);
            ImGui::TextColored(ImGui::ColorConvertU32ToFloat4(kColTextMuted), "TIPO DE CANAL");
            if (font_small_) ImGui::PopFont();

            const float card_gap = S(10.0f);
            const float card_w = (avail_w - card_gap) * 0.5f;
            const float card_h = S(74.0f);
            const char* titles[2] = { "Texto", "Voz" };
            const char* subs[2]   = { "Mensagens e arquivos", "Chamadas e tela" };

            for (int i = 0; i < 2; ++i) {
                if (i > 0) ImGui::SameLine(0, card_gap);
                bool sel = (new_channel_type_ == i);
                ImGui::PushID(i + 6100);
                ImVec2 cp = ImGui::GetCursorScreenPos();
                if (ImGui::InvisibleButton("##ch_type_card", ImVec2(card_w, card_h))) {
                    new_channel_type_ = i;
                }
                bool hov = ImGui::IsItemHovered();
                if (hov) ImGui::SetMouseCursor(ImGuiMouseCursor_Hand);
                dl->AddRectFilled(cp, ImVec2(cp.x + card_w, cp.y + card_h),
                                  sel ? kColActiveRow : (hov ? kColHoverRow : kColSidebarBg), S(10.0f));
                dl->AddRect(cp, ImVec2(cp.x + card_w, cp.y + card_h),
                            sel ? kColBlurple : kColBorderPane, S(10.0f), 0, sel ? 1.8f : 1.0f);

                ImVec2 ic(cp.x + S(24.0f), cp.y + card_h * 0.5f);
                if (i == 0) icons::DrawHash(dl, ic, S(18.0f), sel ? kColBlurple : kColTextMuted);
                else icons::DrawSpeaker(dl, ic, S(18.0f), sel ? kColGreen : kColTextMuted);

                const float tx_max = std::max(S(60.0f), card_w - S(52.0f));
                if (font_semibold_) ImGui::PushFont(font_semibold_);
                float th1 = ImGui::GetTextLineHeight();
                if (font_semibold_) ImGui::PopFont();
                if (font_small_) ImGui::PushFont(font_small_);
                float th2 = ImGui::GetTextLineHeight();
                std::string sub_t = TruncateToWidth(subs[i], tx_max);
                if (font_small_) ImGui::PopFont();
                float block_y = std::round(cp.y + (card_h - (th1 + th2 + S(3.0f))) * 0.5f);

                if (font_semibold_) ImGui::PushFont(font_semibold_);
                dl->AddText(ImVec2(cp.x + S(44.0f), block_y),
                            sel ? kColTextPrimary : kColTextSecondary, titles[i]);
                if (font_semibold_) ImGui::PopFont();
                if (font_small_) ImGui::PushFont(font_small_);
                dl->AddText(ImVec2(cp.x + S(44.0f), block_y + th1 + S(3.0f)), kColTextMuted, sub_t.c_str());
                if (font_small_) ImGui::PopFont();
                ImGui::PopID();
            }

            ImGui::Dummy(ImVec2(0, S(10.0f)));
            if (font_small_) ImGui::PushFont(font_small_);
            ImGui::TextColored(ImGui::ColorConvertU32ToFloat4(kColTextMuted), "NOME DO CANAL");
            if (font_small_) ImGui::PopFont();

            ImGui::SetNextItemWidth(-1);
            if (ImGui::IsWindowAppearing()) ImGui::SetKeyboardFocusHere();
            bool enter = ImGui::InputTextWithHint("##ch_name", new_channel_type_ == 1 ? "Ex: Call Geral" : "Ex: geral-clips",
                                                  buf_channel_name_, sizeof(buf_channel_name_),
                                                  ImGuiInputTextFlags_EnterReturnsTrue);
            DrawItemFocusBorder(S(7.0f));
            if (enter) ImGui::SetKeyboardFocusHere(-1); // Enter sem nome não cria; o cursor continua no campo

            const float pad_y = ImGui::GetStyle().WindowPadding.y;
            ImGui::SetCursorPosY(ImGui::GetWindowHeight() - pad_y - S(52.0f));
            {
                ImVec2 sp = ImGui::GetCursorScreenPos();
                dl->AddLine(sp, ImVec2(sp.x + avail_w, sp.y), kColBorderPane, 1.0f);
            }
            ImGui::Dummy(ImVec2(0, S(8.0f)));
            const float bw = (avail_w - S(10.0f)) * 0.5f;
            // Sem nome (ou só com espaços) não cria: antes nascia um canal "chat" ou "Call" sem querer
            const bool has_name = std::strspn(buf_channel_name_, " \t") < std::strlen(buf_channel_name_);
            PushPrimaryBtnStyle();
            ImGui::BeginDisabled(!has_name);
            const bool create_clicked = ImGui::Button("Criar canal", ImVec2(bw, S(36.0f)));
            ImGui::EndDisabled();
            if (has_name && (create_clicked || enter)) {
                core_->CreateChannel(active_guild->id, buf_channel_name_,
                                     new_channel_type_ == 1 ? ChannelType::Voice : ChannelType::Text);
                ImGui::CloseCurrentPopup();
            }
            if (ImGui::IsItemHovered()) ImGui::SetMouseCursor(ImGuiMouseCursor_Hand);
            PopPrimaryBtnStyle();
            ImGui::SameLine(0, S(10.0f));
            if (ImGui::Button("Cancelar", ImVec2(bw, S(36.0f)))) ImGui::CloseCurrentPopup();
            if (ImGui::IsItemHovered()) ImGui::SetMouseCursor(ImGuiMouseCursor_Hand);
        }
        ImGui::EndPopup();
    }
}

void AppUI::RenderEditChannelModal(const GuildInfo* active_guild) {
    if (open_edit_channel_modal_) {
        ImGui::OpenPopup("Editar canal");
        open_edit_channel_modal_ = false;
    }

    bool should_close = false;
    if (BeginCleanModal("Editar canal", ImVec2(488, 336), should_close, true, true)) {
        if (active_guild && edit_channel_id_ != 0) {
            const float avail_w = ImGui::GetContentRegionAvail().x;
            ImDrawList* dl = ImGui::GetWindowDrawList();

            const ChannelInfo* target_ch = nullptr;
            for (const auto& c : active_guild->channels) {
                if (c.id == edit_channel_id_) { target_ch = &c; break; }
            }

            if (font_small_) ImGui::PushFont(font_small_);
            ImGui::TextColored(ImGui::ColorConvertU32ToFloat4(kColTextMuted), "NOME DO CANAL");
            if (font_small_) ImGui::PopFont();
            ImGui::SetNextItemWidth(-1.0f);
            if (ImGui::IsWindowAppearing()) ImGui::SetKeyboardFocusHere();
            bool enter_n = ImGui::InputTextWithHint("##ed_ch_name", "Nome do canal",
                                                    buf_edit_ch_name_, sizeof(buf_edit_ch_name_),
                                                    ImGuiInputTextFlags_EnterReturnsTrue);
            DrawItemFocusBorder(S(7.0f));

            ImGui::Dummy(ImVec2(0, S(10.0f)));
            if (font_small_) ImGui::PushFont(font_small_);
            ImGui::TextColored(ImGui::ColorConvertU32ToFloat4(kColTextMuted),
                               (target_ch && target_ch->type == ChannelType::Voice) ? "DESCRIÇÃO DA CALL (OPCIONAL)" : "TÓPICO DO CANAL (EXIBIDO NO TOPO)");
            if (font_small_) ImGui::PopFont();
            ImGui::SetNextItemWidth(-1.0f);
            bool enter_t = ImGui::InputTextWithHint("##ed_ch_topic", "Ex: Regras, link da partida ou aviso do canal...",
                                                    buf_edit_ch_topic_, sizeof(buf_edit_ch_topic_),
                                                    ImGuiInputTextFlags_EnterReturnsTrue);
            DrawItemFocusBorder(S(7.0f));

            const float pad_y = ImGui::GetStyle().WindowPadding.y;
            ImGui::SetCursorPosY(ImGui::GetWindowHeight() - pad_y - S(52.0f));
            {
                ImVec2 sp = ImGui::GetCursorScreenPos();
                dl->AddLine(sp, ImVec2(sp.x + avail_w, sp.y), kColBorderPane, 1.0f);
            }
            ImGui::Dummy(ImVec2(0, S(8.0f)));
            const float bw = (avail_w - S(10.0f)) * 0.5f;
            const bool has_name = std::strspn(buf_edit_ch_name_, " \t") < std::strlen(buf_edit_ch_name_);
            PushPrimaryBtnStyle();
            ImGui::BeginDisabled(!has_name);
            const bool save_clicked = ImGui::Button("Salvar alterações", ImVec2(bw, S(36.0f)));
            ImGui::EndDisabled();
            if ((save_clicked || enter_n || enter_t) && has_name) {
                core_->UpdateChannel(active_guild->id, edit_channel_id_, buf_edit_ch_name_, buf_edit_ch_topic_);
                ShowToast("Canal atualizado!", ToastKind::Success, 2200);
                ImGui::CloseCurrentPopup();
            }
            if (ImGui::IsItemHovered()) ImGui::SetMouseCursor(ImGuiMouseCursor_Hand);
            PopPrimaryBtnStyle();
            ImGui::SameLine(0, S(10.0f));
            if (ImGui::Button("Cancelar", ImVec2(bw, S(36.0f)))) ImGui::CloseCurrentPopup();
            if (ImGui::IsItemHovered()) ImGui::SetMouseCursor(ImGuiMouseCursor_Hand);
        }
        ImGui::EndPopup();
    }
}

void AppUI::RenderScreenShareModal(const ClientSnapshot& snap) {
    if (open_share_modal_) {
        ImGui::OpenPopup("Compartilhar tela");
        open_share_modal_ = false;
    }

    bool should_close = false;
    const float modal_h = show_share_advanced_ ? 714.0f : 540.0f;
    if (BeginCleanModal("Compartilhar tela", ImVec2(560.0f, modal_h), should_close, true, true)) {
        ImDrawList* dl = ImGui::GetWindowDrawList();
        const float footer_h = S(68.0f);
        const float body_h = std::max(S(140.0f), ImGui::GetContentRegionAvail().y - footer_h);

        // 1. Área de conteúdo rolável — alinhada à esquerda/direita com o rodapé, sem padding interno sobrando!
        ImGui::BeginChild("##ShareBody", ImVec2(0.0f, body_h), false, 0);
        const float avail_w = ImGui::GetContentRegionAvail().x;
        const float gap = S(8.0f);
        const float pill_w = std::floor((avail_w - 3.0f * gap) * 0.25f);

        // Seleção de monitor
        if (font_small_) ImGui::PushFont(font_small_);
        ImGui::TextColored(ImGui::ColorConvertU32ToFloat4(kColTextMuted), "TELA / MONITOR");
        if (font_small_) ImGui::PopFont();
        ImGui::Dummy(ImVec2(0, S(2.0f)));
        if (!monitors_.empty()) {
            draft_stream_.monitor_index = std::clamp(draft_stream_.monitor_index, 0, static_cast<int>(monitors_.size()) - 1);
            ImGui::SetNextItemWidth(avail_w);
            if (ImGui::BeginCombo("##mon", monitors_[static_cast<size_t>(draft_stream_.monitor_index)].name.c_str())) {
                for (size_t i = 0; i < monitors_.size(); ++i) {
                    bool is_sel = (static_cast<int>(i) == draft_stream_.monitor_index);
                    if (ImGui::Selectable(monitors_[i].name.c_str(), is_sel)) {
                        draft_stream_.monitor_index = static_cast<int>(i);
                    }
                    if (is_sel) ImGui::SetItemDefaultFocus();
                }
                ImGui::EndCombo();
            }
        } else {
            ImGui::AlignTextToFramePadding();
            ImGui::TextColored(ImGui::ColorConvertU32ToFloat4(kColRed), "O Windows não informou nenhuma tela.");
            ImGui::SameLine(0.0f, S(12.0f));
            if (ImGui::Button("Procurar de novo")) monitors_ = ScreenCapture::EnumerateMonitors();
        }

        // Predefinições de resolução
        ImGui::Dummy(ImVec2(0, S(6.0f)));
        if (font_small_) ImGui::PushFont(font_small_);
        ImGui::TextColored(ImGui::ColorConvertU32ToFloat4(kColTextMuted), "RESOLUÇÃO");
        if (font_small_) ImGui::PopFont();
        ImGui::Dummy(ImVec2(0, S(2.0f)));

        const ResolutionPreset presets[] = {
            ResolutionPreset::HD_720p, ResolutionPreset::FHD_1080p,
            ResolutionPreset::QHD_1440p, ResolutionPreset::UHD_4K
        };
        const char* plabels[] = { "720p", "1080p", "2K", "4K" };
        for (int i = 0; i < 4; ++i) {
            if (i > 0) ImGui::SameLine(0.0f, gap);
            bool sel = (draft_stream_.preset == presets[i]);
            if (sel) {
                PushPrimaryBtnStyle();
            } else {
                ImGui::PushStyleColor(ImGuiCol_Button, ImGui::ColorConvertU32ToFloat4(kColSidebarBg));
                ImGui::PushStyleColor(ImGuiCol_ButtonHovered, ImGui::ColorConvertU32ToFloat4(kColHoverRow));
                ImGui::PushStyleColor(ImGuiCol_Border, ImGui::ColorConvertU32ToFloat4(kColBorderElev));
                ImGui::PushStyleVar(ImGuiStyleVar_FrameBorderSize, 1.0f);
            }
            if (sel && font_semibold_) ImGui::PushFont(font_semibold_);
            if (ImGui::Button(plabels[i], ImVec2(pill_w, S(36.0f)))) {
                draft_stream_.preset = presets[i];
                // Mantém H.264 como padrão para tocar em qualquer Windows (até 4K funciona em H.264; HEVC continua opcional em Avançado + volta sozinho para H.264!)
                if (presets[i] != ResolutionPreset::UHD_4K) {
                    draft_stream_.codec = VideoCodec::H264;
                }
                draft_stream_.bitrate_kbps = RecommendedBitrateKbps(draft_stream_.preset, draft_stream_.fps, draft_stream_.codec);
            }
            if (ImGui::IsItemHovered()) ImGui::SetMouseCursor(ImGuiMouseCursor_Hand);
            if (sel && font_semibold_) ImGui::PopFont();
            if (sel) {
                PopPrimaryBtnStyle();
            } else {
                ImGui::PopStyleVar();
                ImGui::PopStyleColor(3);
            }
        }

        // Predefinições de taxa de quadros
        ImGui::Dummy(ImVec2(0, S(6.0f)));
        if (font_small_) ImGui::PushFont(font_small_);
        ImGui::TextColored(ImGui::ColorConvertU32ToFloat4(kColTextMuted), "TAXA DE QUADROS");
        if (font_small_) ImGui::PopFont();
        ImGui::Dummy(ImVec2(0, S(2.0f)));

        const uint32_t fps_opts[] = { 30, 60, 90, 120 };
        for (int i = 0; i < 4; ++i) {
            if (i > 0) ImGui::SameLine(0.0f, gap);
            bool sel = (draft_stream_.fps == fps_opts[i]);
            if (sel) {
                PushPrimaryBtnStyle();
            } else {
                ImGui::PushStyleColor(ImGuiCol_Button, ImGui::ColorConvertU32ToFloat4(kColSidebarBg));
                ImGui::PushStyleColor(ImGuiCol_ButtonHovered, ImGui::ColorConvertU32ToFloat4(kColHoverRow));
                ImGui::PushStyleColor(ImGuiCol_Border, ImGui::ColorConvertU32ToFloat4(kColBorderElev));
                ImGui::PushStyleVar(ImGuiStyleVar_FrameBorderSize, 1.0f);
            }
            if (sel && font_semibold_) ImGui::PushFont(font_semibold_);
            char fl[16];
            std::snprintf(fl, sizeof(fl), "%u FPS", fps_opts[i]);
            if (ImGui::Button(fl, ImVec2(pill_w, S(34.0f)))) {
                draft_stream_.fps = fps_opts[i];
                draft_stream_.bitrate_kbps = RecommendedBitrateKbps(draft_stream_.preset, draft_stream_.fps, draft_stream_.codec);
            }
            if (ImGui::IsItemHovered()) ImGui::SetMouseCursor(ImGuiMouseCursor_Hand);
            if (sel && font_semibold_) ImGui::PopFont();
            if (sel) {
                PopPrimaryBtnStyle();
            } else {
                ImGui::PopStyleVar();
                ImGui::PopStyleColor(3);
            }
        }

        // Selo de resumo limpo + chave do loopback de áudio
        ImGui::Dummy(ImVec2(0, S(6.0f)));
        {
            const char* res_s = "1080p";
            if (draft_stream_.preset == ResolutionPreset::HD_720p) res_s = "720p";
            else if (draft_stream_.preset == ResolutionPreset::QHD_1440p) res_s = "2K (1440p)";
            else if (draft_stream_.preset == ResolutionPreset::UHD_4K) res_s = "4K (2160p)";
            char sum[128];
            if (core_->IsRelayConnection()) {
                // Mostra o que vai sair de verdade: pelo retransmissor a transmissão é limitada ao iniciar
                std::snprintf(sum, sizeof(sum), "Conexão pela nuvem: sai em %s  •  até %u FPS  •  até %.1f Mbps", res_s,
                              std::min(draft_stream_.fps, 60u),
                              static_cast<float>(std::min(draft_stream_.bitrate_kbps, 3800u)) / 1000.0f);
            } else {
                std::snprintf(sum, sizeof(sum), "Perfil atual: %s  •  %u FPS  •  %s  •  %.0f Mbps",
                              res_s, draft_stream_.fps, VideoCodecLabel(draft_stream_.codec),
                              static_cast<float>(draft_stream_.bitrate_kbps) / 1000.0f);
            }
            ImVec2 bp = ImGui::GetCursorScreenPos();
            float bh = S(28.0f);
            ImDrawList* bdl = ImGui::GetWindowDrawList();
            bdl->AddRectFilled(bp, ImVec2(bp.x + avail_w, bp.y + bh), kColSidebarBg, S(7.0f));
            bdl->AddRect(bp, ImVec2(bp.x + avail_w, bp.y + bh), kColBorderPane, S(7.0f), 0, 1.0f);
            if (font_small_) ImGui::PushFont(font_small_);
            std::string sum_trunc = TruncateToWidth(sum, avail_w - S(20.0f));
            ImVec2 ts = ImGui::CalcTextSize(sum_trunc.c_str());
            bdl->AddText(ImVec2(bp.x + S(10.0f), bp.y + std::round((bh - ts.y) * 0.5f)), kColTextSecondary, sum_trunc.c_str());
            if (font_small_) ImGui::PopFont();
            ImGui::Dummy(ImVec2(avail_w, bh));
        }

        ImGui::Dummy(ImVec2(0, S(8.0f)));
        ImGui::Checkbox("Compartilhar áudio do sistema / jogo (sem eco da call)", &draft_stream_.capture_system_audio);
        if (ImGui::IsItemHovered()) ImGui::SetMouseCursor(ImGuiMouseCursor_Hand);

        ImGui::Dummy(ImVec2(0, S(6.0f)));
        ImGui::PushStyleColor(ImGuiCol_Button, ImGui::ColorConvertU32ToFloat4(kColSidebarBg));
        ImGui::PushStyleColor(ImGuiCol_ButtonHovered, ImGui::ColorConvertU32ToFloat4(kColHoverRow));
        ImGui::PushStyleColor(ImGuiCol_Text, ImGui::ColorConvertU32ToFloat4(kColTextSecondary));
        ImGui::PushStyleColor(ImGuiCol_Border, ImGui::ColorConvertU32ToFloat4(kColBorderPane));
        ImGui::PushStyleVar(ImGuiStyleVar_FrameBorderSize, 1.0f);
        if (ImGui::Button(show_share_advanced_ ? "v  Ocultar opções avançadas" : ">  Opções avançadas (codec, bitrate, prévia)",
                          ImVec2(avail_w, S(30.0f)))) {
            show_share_advanced_ = !show_share_advanced_;
        }
        if (ImGui::IsItemHovered()) ImGui::SetMouseCursor(ImGuiMouseCursor_Hand);
        ImGui::PopStyleVar();
        ImGui::PopStyleColor(4);

        if (show_share_advanced_) {
            ImGui::Dummy(ImVec2(0, S(6.0f)));
            ImGui::PushStyleColor(ImGuiCol_ChildBg, ImGui::ColorConvertU32ToFloat4(kColSidebarBg));
            ImGui::PushStyleColor(ImGuiCol_Border, ImGui::ColorConvertU32ToFloat4(kColBorderPane));
            ImGui::PushStyleVar(ImGuiStyleVar_ChildRounding, S(9.0f));
            ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(S(12.0f), S(10.0f)));
            ImGui::BeginChild("##ShareAdv", ImVec2(avail_w, 0.0f),
                              ImGuiChildFlags_Borders | ImGuiChildFlags_AutoResizeY,
                              ImGuiWindowFlags_NoScrollbar);
            int cidx = (draft_stream_.codec == VideoCodec::HEVC) ? 1 : 0;
            const VideoCodec codec_before = draft_stream_.codec;
            const uint32_t suggested_before = RecommendedBitrateKbps(draft_stream_.preset, draft_stream_.fps, codec_before);
            if (ImGui::RadioButton("H.264 (Compatibilidade máxima)", &cidx, 0)) draft_stream_.codec = VideoCodec::H264;
            ImGui::SameLine(0.0f, S(16.0f));
            if (ImGui::RadioButton("HEVC (H.265 / 4K)", &cidx, 1)) draft_stream_.codec = VideoCodec::HEVC;
            // O HEVC precisa de menos internet para a mesma imagem: troca o valor sugerido junto, mas respeita
            // quem escolheu o próprio bitrate
            if (draft_stream_.codec != codec_before && draft_stream_.bitrate_kbps == suggested_before) {
                draft_stream_.bitrate_kbps = RecommendedBitrateKbps(draft_stream_.preset, draft_stream_.fps, draft_stream_.codec);
            }
            ImGui::Dummy(ImVec2(0, S(6.0f)));
            float mbps = static_cast<float>(draft_stream_.bitrate_kbps) / 1000.0f;
            {
                const float rx0 = ImGui::GetCursorPosX();
                const float raw = ImGui::GetContentRegionAvail().x;
                char bv[24];
                std::snprintf(bv, sizeof(bv), "%.0f Mbps", mbps);
                if (font_small_) ImGui::PushFont(font_small_);
                ImGui::TextColored(ImGui::ColorConvertU32ToFloat4(kColTextMuted), "BITRATE DE VÍDEO");
                ImGui::SameLine(std::max(rx0 + S(120.0f), rx0 + raw - ImGui::CalcTextSize(bv).x));
                ImGui::TextColored(ImGui::ColorConvertU32ToFloat4(kColTextPrimary), "%s", bv);
                if (font_small_) ImGui::PopFont();
            }
            ImGui::SetNextItemWidth(-1.0f);
            if (ImGui::SliderFloat("##br", &mbps, 2.0f, 75.0f, "")) {
                draft_stream_.bitrate_kbps = static_cast<uint32_t>(mbps * 1000.0f);
            }
            ImGui::Dummy(ImVec2(0, S(4.0f)));
            if (!snap.local_streaming) ImGui::Checkbox("Mostrar minha tela no palco da call (prévia local)", &draft_stream_.local_preview);
            ImGui::EndChild();
            ImGui::PopStyleVar(2);
            ImGui::PopStyleColor(2);
        }

        ImGui::EndChild();

        // 2. Barra de rodapé fixa — colocada naturalmente logo abaixo de ##ShareBody, sem o cursor sobrepor nada!
        const float foot_w = ImGui::GetContentRegionAvail().x;
        {
            ImVec2 sp = ImGui::GetCursorScreenPos();
            dl->AddLine(sp, ImVec2(sp.x + foot_w, sp.y), kColBorderPane, 1.0f);
        }
        ImGui::Dummy(ImVec2(0, S(10.0f)));
        const float act_gap = S(10.0f);
        const float cancel_w = S(142.0f);
        const float start_w = std::max(S(200.0f), foot_w - cancel_w - act_gap);

        ImGui::PushStyleColor(ImGuiCol_Button, ImGui::ColorConvertU32ToFloat4(kColSidebarBg));
        ImGui::PushStyleColor(ImGuiCol_ButtonHovered, ImGui::ColorConvertU32ToFloat4(kColHoverRow));
        ImGui::PushStyleColor(ImGuiCol_Border, ImGui::ColorConvertU32ToFloat4(kColBorderElev));
        ImGui::PushStyleVar(ImGuiStyleVar_FrameBorderSize, 1.0f);
        if (ImGui::Button("Cancelar", ImVec2(cancel_w, S(42.0f)))) {
            ImGui::CloseCurrentPopup();
        }
        if (ImGui::IsItemHovered()) ImGui::SetMouseCursor(ImGuiMouseCursor_Hand);
        ImGui::PopStyleVar();
        ImGui::PopStyleColor(3);

        ImGui::SameLine(0.0f, act_gap);
        PushPrimaryBtnStyle();
        if (font_semibold_) ImGui::PushFont(font_semibold_);
        ImGui::BeginDisabled(monitors_.empty() || snap.active_voice_channel_id == 0);
        const bool start_clicked = ImGui::Button(snap.active_voice_channel_id == 0 ? "Entre em uma call para transmitir"
                                                : snap.local_streaming ? "Aplicar na transmissão" : "Iniciar transmissão", ImVec2(start_w, S(42.0f)));
        ImGui::EndDisabled();
        if (start_clicked) {
            std::string why;
            if (snap.local_streaming && core_->ChangeScreenShare(draft_stream_)) {
                ImGui::CloseCurrentPopup();
            } else if (core_->StartScreenShare(draft_stream_, &why)) {
                viewing_voice_stage_ = true;
                ImGui::CloseCurrentPopup();
            } else {
                ShowToast(why.empty() ? "Não consegui iniciar a transmissão." : why, ToastKind::Error, 3600);
            }
        }
        if (font_semibold_) ImGui::PopFont();
        if (ImGui::IsItemHovered()) ImGui::SetMouseCursor(ImGuiMouseCursor_Hand);
        PopPrimaryBtnStyle();

        ImGui::EndPopup();
    }
}

void AppUI::CarregaCamposDoPerfil() {
    const auto& cfg = core_->Config();
    std::snprintf(buf_username_, sizeof(buf_username_), "%s", TruncateUtf8(cfg.username, sizeof(buf_username_) - 1).c_str());
    std::snprintf(buf_custom_status_, sizeof(buf_custom_status_), "%s", TruncateUtf8(cfg.custom_status, sizeof(buf_custom_status_) - 1).c_str());
    std::snprintf(buf_bio_, sizeof(buf_bio_), "%s", TruncateUtf8(cfg.bio, sizeof(buf_bio_) - 1).c_str());
}

bool AppUI::PerfilMudou() const {
    const auto& cfg = core_->Config();
    return TruncateUtf8(cfg.username, sizeof(buf_username_) - 1) != buf_username_ ||
           TruncateUtf8(cfg.custom_status, sizeof(buf_custom_status_) - 1) != buf_custom_status_ ||
           TruncateUtf8(cfg.bio, sizeof(buf_bio_) - 1) != buf_bio_;
}

void AppUI::SalvaPerfil() {
    const auto& cfg = core_->Config();
    // Apelido só com espaços virava um nome invisível na lista e na call; espaços nas pontas também saem
    std::string nick = buf_username_;
    const size_t nb = nick.find_first_not_of(" \t");
    nick = (nb == std::string::npos) ? std::string() : nick.substr(nb, nick.find_last_not_of(" \t") - nb + 1);
    if (nick.empty()) nick = cfg.username;
    std::snprintf(buf_username_, sizeof(buf_username_), "%s", nick.c_str());
    core_->UpdateProfile(buf_username_, cfg.accent_color, cfg.banner_color, buf_custom_status_, buf_bio_);
    perfil_avisado_ = false;
    ShowToast("Perfil salvo!", ToastKind::Success, 2400);
}

void AppUI::RenderSettingsModal(const ClientSnapshot& snap) {
    if (open_settings_modal_) {
        CarregaCamposDoPerfil();
        perfil_avisado_ = false;
        ImGui::OpenPopup("Configurações");
        open_settings_modal_ = false;
    }

    bool capturing_any = capturing_ptt_key_ || capturing_mute_key_ || capturing_deafen_key_ || capturing_leave_key_;
    bool should_close = false;
    bool is_open = BeginCleanModal("Configurações", ImVec2(900, 696), should_close,
                                   !capturing_any && !crop_modal_active_ &&
                                       !ImGui::GetIO().WantTextInput, true); // digitando, Esc só sai do campo

    if (!is_open && settings_was_open_ && !perfil_avisado_ && PerfilMudou()) {
        // Esc, X, clique fora ou Fechar com o perfil editado: volta para o perfil e avisa antes de jogar fora
        perfil_avisado_ = true;
        settings_section_ = 1;
        ImGui::OpenPopup("Configurações");
        ShowToast("Você mudou o perfil e não salvou. Salve, ou feche de novo para descartar.", ToastKind::Error, 5200);
        return;
    }
    if (!is_open) {
        if (settings_was_open_) {
            settings_was_open_ = false;
            capturing_ptt_key_ = capturing_mute_key_ = capturing_deafen_key_ = capturing_leave_key_ = false;
            core_->Audio().SetMicTestEnabled(false);
            core_->SaveConfig();
        }
        return;
    }
    settings_was_open_ = true;

    const float modal_avail_w = ImGui::GetContentRegionAvail().x;
    const float nav_w = S(212.0f);
    const float footer_h = S(74.0f);
    const float body_h = std::max(S(180.0f), ImGui::GetContentRegionAvail().y - footer_h);

    // Navegação de configurações à esquerda, L1 Obsidian distinta (#151821 + borda #2E3548 + barra ativa Blurple)
    ImGui::PushStyleColor(ImGuiCol_ChildBg, ImGui::ColorConvertU32ToFloat4(kColSidebarBg));
    ImGui::PushStyleColor(ImGuiCol_Border, ImGui::ColorConvertU32ToFloat4(kColBorderPane));
    ImGui::PushStyleVar(ImGuiStyleVar_ChildRounding, S(10.0f));
    ImGui::PushStyleVar(ImGuiStyleVar_ChildBorderSize, 1.0f);
    ImGui::BeginChild("##CfgNav", ImVec2(nav_w, body_h), ImGuiChildFlags_Borders,
                      cfg_nav_scrolls_ ? 0 : (ImGuiWindowFlags_NoScrollbar | ImGuiWindowFlags_NoScrollWithMouse));
    {
        ImDrawList* ndl = ImGui::GetWindowDrawList();
        ImGui::Dummy(ImVec2(0, S(10.0f)));
        ImGui::SetCursorPosX(S(16.0f));
        if (font_small_) ImGui::PushFont(font_small_);
        ImGui::TextColored(ImGui::ColorConvertU32ToFloat4(kColTextSubtle), "CONFIGURAÇÕES");
        if (font_small_) ImGui::PopFont();
        ImGui::Dummy(ImVec2(0, S(6.0f)));

        const char* navs[] = { "Voz e Áudio", "Meu Perfil", "Atalhos", "Aparência e PC", "Câmera", "Jogo e Avisos" };
        for (int i = 0; i < 6; ++i) {
            bool sel = (settings_section_ == i);
            ImGui::PushID(i + 7100);
            ImGui::SetCursorPosX(S(10.0f));
            ImVec2 rp = ImGui::GetCursorScreenPos();
            ImVec2 rsz(nav_w - S(20.0f), S(40.0f));
            if (ImGui::InvisibleButton("##cfg_nav_row", rsz)) {
                if (settings_section_ != i) {
                    // Gravação de atalho só roda na própria aba: trocar de aba no meio deixava a gravação presa
                    // (ESC não fechava mais as configurações e a primeira tecla na volta virava o atalho)
                    capturing_ptt_key_ = capturing_mute_key_ = capturing_deafen_key_ = capturing_leave_key_ = false;
                }
                settings_section_ = i;
            }
            bool hov = ImGui::IsItemHovered();
            if (hov) ImGui::SetMouseCursor(ImGuiMouseCursor_Hand);
            if (sel) {
                ndl->AddRectFilled(rp, ImVec2(rp.x + rsz.x, rp.y + rsz.y), kColActiveRow, S(8.0f));
                ndl->AddRectFilled(ImVec2(rp.x, rp.y + S(7.0f)), ImVec2(rp.x + S(3.5f), rp.y + rsz.y - S(7.0f)),
                                   kColBlurple, S(2.0f));
            } else if (hov) {
                ndl->AddRectFilled(rp, ImVec2(rp.x + rsz.x, rp.y + rsz.y), kColHoverRow, S(8.0f));
            }
            if (sel && font_semibold_) ImGui::PushFont(font_semibold_);
            float ty = std::round((rsz.y - ImGui::GetTextLineHeight()) * 0.5f);
            ndl->AddText(ImVec2(rp.x + S(14.0f), rp.y + ty),
                         sel ? kColTextPrimary : (hov ? kColTextPrimary : kColTextSecondary), navs[i]);
            if (sel && font_semibold_) ImGui::PopFont();
            ImGui::PopID();
        }

        // Ações destrutivas embaixo, separadas por uma linha fina
        const bool in_srv = (snap.conn_state == ConnectionState::Connected || snap.host_running);
        const bool show_leave_srv = in_srv && !kSingleOfficialServerMode;
        // Janela baixa ou zoom alto: ficam depois da lista (que rola) em vez de "Sair da conta" cair por cima das abas
        const float danger_h = S(show_leave_srv ? 104.0f : 58.0f);
        const float nav_bottom = std::max(body_h, ImGui::GetCursorPosY() + S(4.0f) + danger_h);
        cfg_nav_scrolls_ = nav_bottom > body_h + 1.0f;
        const float sep_y = nav_bottom - danger_h;
        ImVec2 wp = ImGui::GetWindowPos();
        wp.y -= ImGui::GetScrollY();
        ndl->AddLine(ImVec2(wp.x + S(12.0f), wp.y + sep_y), ImVec2(wp.x + nav_w - S(12.0f), wp.y + sep_y), kColBorderPane, 1.0f);

        auto draw_danger_nav = [&](const char* id, const char* label, float y_pos) -> bool {
            ImGui::SetCursorPos(ImVec2(S(10.0f), y_pos));
            ImVec2 rp = ImGui::GetCursorScreenPos();
            ImVec2 rsz(nav_w - S(20.0f), S(38.0f));
            bool clicked = ImGui::InvisibleButton(id, rsz);
            bool hov = ImGui::IsItemHovered();
            if (hov) {
                ImGui::SetMouseCursor(ImGuiMouseCursor_Hand);
                ndl->AddRectFilled(rp, ImVec2(rp.x + rsz.x, rp.y + rsz.y), IM_COL32(239, 71, 76, 40), S(8.0f));
            }
            float ty = std::round((rsz.y - ImGui::GetTextLineHeight()) * 0.5f);
            ndl->AddText(ImVec2(rp.x + S(14.0f), rp.y + ty), kColRed, label);
            return clicked;
        };

        if (in_srv && !kSingleOfficialServerMode) {
            const bool own_local_host = (snap.host_running && !snap.host_is_failover);
            if (draw_danger_nav("##cfg_leave_srv", own_local_host ? "Encerrar servidor" : "Sair do servidor",
                                nav_bottom - S(94.0f))) {
                const std::string srv_name = snap.server_name.empty() ? std::string("servidor") : snap.server_name;
                if (own_local_host) {
                    RequestConfirm("Encerrar servidor", "Encerrar o servidor \"" + srv_name + "\" que está rodando neste PC? Todo mundo nele cai.",
                                   "Encerrar", [this]() { core_->StopLocalHost(true); });
                } else {
                    RequestConfirm("Sair do servidor", "Sair do servidor \"" + srv_name + "\"? Para voltar você vai precisar do link de convite.",
                                   "Sair", [this]() { core_->LeaveCurrentServer(); });
                }
                should_close = true;
                ImGui::CloseCurrentPopup();
            }
        }
        if (draw_danger_nav("##cfg_logout", "Sair da conta", nav_bottom - S(48.0f))) {
            const std::string who = (snap.self_account.email.empty() || core_->IsStreamerMode())
                                        ? core_->Config().username : snap.self_account.email;
            RequestConfirm("Sair da conta", "Sair da conta " + who + " neste PC? Você vai precisar entrar de novo com e-mail e senha.",
                           "Sair", [this]() {
                               core_->AuthLogout();
                               chat_drafts_.clear(); // o rascunho é de quem saiu
                               buf_chat_input_[0] = '\0';
                               viewing_friends_ = false;
                               viewing_voice_stage_ = false;
                           });
            should_close = true;
            ImGui::CloseCurrentPopup();
        }
    }
    ImGui::EndChild();
    ImGui::PopStyleVar(2);
    ImGui::PopStyleColor(2);

    ImGui::SameLine(0, S(14.0f));

    // Painel de conteúdo à direita (padding simétrico limpo para os cards arredondados nunca cortarem nas barras de rolagem nem nas bordas!)
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(S(6.0f), S(4.0f)));
    ImGui::BeginChild("##CfgBody", ImVec2(0, body_h), ImGuiChildFlags_AlwaysUseWindowPadding);
    const uint32_t now_ms = NowSteadyMs();

    if (settings_section_ == 0) {
        auto& acfg = core_->Config().audio;
        bool changed = false;

        if (font_small_) ImGui::PushFont(font_small_);
        ImGui::TextColored(ImGui::ColorConvertU32ToFloat4(kColTextMuted), "DISPOSITIVO DE ENTRADA");
        if (font_small_) ImGui::PopFont();
        std::string cur_in = "Padrão";
        for (const auto& d : cap_devices_) if (d.id == acfg.capture_device_id) { cur_in = d.name; break; }
        ImGui::SetNextItemWidth(-1);
        if (ImGui::BeginCombo("##in_dev", cur_in.c_str())) {
            if (ImGui::Selectable("Padrão", acfg.capture_device_id.empty())) { acfg.capture_device_id.clear(); changed = true; }
            for (const auto& d : cap_devices_) {
                ImGui::PushID(d.id.c_str()); // dois aparelhos com o mesmo nome: sem isto o segundo não dava para escolher
                if (ImGui::Selectable(d.name.c_str(), d.id == acfg.capture_device_id)) { acfg.capture_device_id = d.id; changed = true; }
                ImGui::PopID();
            }
            ImGui::EndCombo();
        }
        if (core_->Audio().IsCaptureDeviceMissing()) {
            ImGui::TextColored(ImGui::ColorConvertU32ToFloat4(kColTextMuted), "Microfone escolhido desconectado: usando o padrão do Windows.");
        }

        ImGui::Dummy(ImVec2(0, S(4.0f)));
        if (font_small_) ImGui::PushFont(font_small_);
        ImGui::TextColored(ImGui::ColorConvertU32ToFloat4(kColTextMuted), "DISPOSITIVO DE SAÍDA");
        if (font_small_) ImGui::PopFont();
        std::string cur_out = "Padrão";
        for (const auto& d : ren_devices_) if (d.id == acfg.render_device_id) { cur_out = d.name; break; }
        ImGui::SetNextItemWidth(-1);
        if (ImGui::BeginCombo("##out_dev", cur_out.c_str())) {
            if (ImGui::Selectable("Padrão", acfg.render_device_id.empty())) { acfg.render_device_id.clear(); changed = true; }
            for (const auto& d : ren_devices_) {
                ImGui::PushID(d.id.c_str());
                if (ImGui::Selectable(d.name.c_str(), d.id == acfg.render_device_id)) { acfg.render_device_id = d.id; changed = true; }
                ImGui::PopID();
            }
            ImGui::EndCombo();
        }
        if (core_->Audio().IsRenderDeviceMissing()) {
            ImGui::TextColored(ImGui::ColorConvertU32ToFloat4(kColTextMuted), "Saída escolhida desconectada: usando o padrão do Windows.");
        }

        ImGui::Dummy(ImVec2(0, S(8.0f)));
        float db = core_->Audio().GetLocalMicLevelDb();
        float vad_prob = core_->Audio().GetLocalNeuralVadProb();
        float eff_vad_db = acfg.dsp.auto_vad_sensitivity ? core_->Audio().GetEffectiveVadDb()
                                                         : acfg.dsp.vad_threshold_db;
        float norm = std::clamp((db + 75.0f) / 75.0f, 0.0f, 1.0f);
        float tnorm = std::clamp((eff_vad_db + 75.0f) / 75.0f, 0.0f, 1.0f);
        {
            const float row_x0 = ImGui::GetCursorPosX();
            const float row_aw = ImGui::GetContentRegionAvail().x;
            if (font_small_) ImGui::PushFont(font_small_);
            ImGui::TextColored(ImGui::ColorConvertU32ToFloat4(kColTextMuted), "NÍVEL DO MICROFONE");
            char db_str[64];
            if (acfg.dsp.noise_suppression_mode > 0 && acfg.dsp.noise_suppression_enabled) {
                std::snprintf(db_str, sizeof(db_str), "IA Voz: %.0f%%  •  %.0f dB",
                              std::clamp(vad_prob * 100.0f, 0.0f, 100.0f), std::max(-90.0f, db));
            } else {
                std::snprintf(db_str, sizeof(db_str), "%.0f dB", std::max(-90.0f, db));
            }
            // Nunca encosta no rótulo: começa depois dele (com folga) mesmo que a janela esteja estreita
            const float label_end = row_x0 + ImGui::CalcTextSize("NÍVEL DO MICROFONE").x + S(16.0f);
            ImGui::SameLine(std::max(label_end, row_x0 + row_aw - ImGui::CalcTextSize(db_str).x));
            ImGui::TextColored(core_->Audio().IsLocalSpeaking() ? ImGui::ColorConvertU32ToFloat4(kColGreen)
                                                                : ImGui::ColorConvertU32ToFloat4(kColTextSecondary),
                               "%s", db_str);
            if (font_small_) ImGui::PopFont();
        }
        ImVec2 bp = ImGui::GetCursorScreenPos();
        float bw = ImGui::GetContentRegionAvail().x;
        float bh = S(16.0f);
        ImDrawList* dl = ImGui::GetWindowDrawList();
        dl->AddRectFilled(bp, ImVec2(bp.x + bw, bp.y + bh), kColInputBg, S(8.0f));
        dl->AddRect(bp, ImVec2(bp.x + bw, bp.y + bh), kColInputBorder, S(8.0f), 0, 1.0f);
        if (norm > 0.005f) {
            // Medidor de microfone estilo estúdio com gradiente de 3 zonas (Esmeralda -> Âmbar -> Pico Carmesim) recortado certinho no preenchimento ativo
            const float fill_w = std::max(S(8.0f), (bw - 2.0f) * norm);
            const float inner_w = bw - 2.0f;
            const ImVec2 m0(bp.x + 1.0f, bp.y + 1.0f);
            const ImVec2 m1(bp.x + 1.0f + fill_w, bp.y + bh - 1.0f);
            const float z1 = m0.x + inner_w * 0.65f;
            const float z2 = m0.x + inner_w * 0.86f;
            const bool speaking_now = core_->Audio().IsLocalSpeaking();
            const ImU32 c_low = speaking_now ? kColGreen : IM_COL32(60, 165, 118, 190);
            const ImU32 c_mid = kColAmber;
            const ImU32 c_hi  = kColRed;
            dl->PushClipRect(m0, m1, true);
            dl->AddRectFilledMultiColor(m0, ImVec2(z1, m1.y), c_low, c_low, c_low, c_low);
            dl->AddRectFilledMultiColor(ImVec2(z1, m0.y), ImVec2(z2, m1.y), c_low, c_mid, c_mid, c_low);
            dl->AddRectFilledMultiColor(ImVec2(z2, m0.y), ImVec2(m0.x + inner_w, m1.y), c_mid, c_hi, c_hi, c_mid);
            dl->PopClipRect();
            dl->AddRect(bp, ImVec2(bp.x + bw, bp.y + bh), kColInputBorder, S(8.0f), 0, 1.0f);
        }
        if (!acfg.dsp.use_push_to_talk) {
            // Marca do limiar de voz: espessura e sobra acompanham a escala (em 150% sumia de tão fina)
            const float over = S(2.0f);
            dl->AddLine(ImVec2(bp.x + bw * tnorm, bp.y - over), ImVec2(bp.x + bw * tnorm, bp.y + bh + over),
                        IM_COL32(255, 255, 255, 240), std::max(2.0f, S(2.2f)));
        }
        ImGui::Dummy(ImVec2(bw, bh + S(8.0f)));

        bool testing = core_->Audio().IsMicTestEnabled();
        if (testing) PushSuccessBtnStyle();
        if (ImGui::Button(testing ? "Parar teste" : "Testar microfone", ImVec2(S(206.0f), S(40.0f)))) {
            core_->Audio().SetMicTestEnabled(!testing);
        }
        if (ImGui::IsItemHovered()) ImGui::SetMouseCursor(ImGuiMouseCursor_Hand);
        if (testing) PopSuccessBtnStyle();

        ImGui::Dummy(ImVec2(0, S(6.0f)));
        int mode = acfg.dsp.use_push_to_talk ? 1 : 0;
        if (ImGui::RadioButton("Detecção de voz", &mode, 0)) { acfg.dsp.use_push_to_talk = false; changed = true; }
        ImGui::SameLine(0, S(18.0f));
        if (ImGui::RadioButton("Apertar para falar", &mode, 1)) { acfg.dsp.use_push_to_talk = true; changed = true; }

        auto draw_slider_hdr = [&](const char* label, const char* val_str) {
            const float rx0 = ImGui::GetCursorPosX();
            const float raw = ImGui::GetContentRegionAvail().x;
            if (font_small_) ImGui::PushFont(font_small_);
            ImGui::TextColored(ImGui::ColorConvertU32ToFloat4(kColTextMuted), "%s", label);
            ImGui::SameLine(std::max(rx0 + S(120.0f), rx0 + raw - ImGui::CalcTextSize(val_str).x));
            ImGui::TextColored(ImGui::ColorConvertU32ToFloat4(kColTextPrimary), "%s", val_str);
            if (font_small_) ImGui::PopFont();
        };

        if (!acfg.dsp.use_push_to_talk) {
            if (ImGui::Checkbox("Sensibilidade automática (auto-calibrar ruído ambiente)", &acfg.dsp.auto_vad_sensitivity)) {
                changed = true;
            }
            ImGui::Dummy(ImVec2(0, S(3.0f)));
            ImGui::BeginDisabled(acfg.dsp.auto_vad_sensitivity);
            char vad_val[32];
            if (acfg.dsp.auto_vad_sensitivity) {
                std::snprintf(vad_val, sizeof(vad_val), "Auto (%.0f dB)", eff_vad_db);
                draw_slider_hdr("SENSIBILIDADE DE CAPTAÇÃO", vad_val);
                ImGui::SetNextItemWidth(-1);
                float ro_v = eff_vad_db;
                ImGui::SliderFloat("##vad_auto", &ro_v, -68.0f, -15.0f, "");
            } else {
                std::snprintf(vad_val, sizeof(vad_val), "%.0f dB", acfg.dsp.vad_threshold_db);
                draw_slider_hdr("SENSIBILIDADE DE CAPTAÇÃO", vad_val);
                ImGui::SetNextItemWidth(-1);
                if (ImGui::SliderFloat("##vad", &acfg.dsp.vad_threshold_db, -68.0f, -15.0f, "")) {
                    changed = true;
                }
            }
            ImGui::EndDisabled();
        } else {
            const bool ptt_on = capturing_ptt_key_; // o clique troca o valor antes do Pop
            if (ptt_on) PushPrimaryBtnStyle();
            std::string ptt = capturing_ptt_key_ ? "Pressione uma tecla ou botão do mouse (ESC cancela)..."
                                                 : ("Tecla: " + VirtualKeyName(acfg.ptt_virtual_key));
            if (ImGui::Button(ptt.c_str(), ImVec2(-1, S(34.0f)))) {
                capturing_ptt_key_ = true;
                key_capture_ignore_until_ms_ = now_ms + 180;
            }
            if (ImGui::IsItemHovered()) ImGui::SetMouseCursor(ImGuiMouseCursor_Hand);
            if (ptt_on) PopPrimaryBtnStyle();
            if (capturing_ptt_key_ && now_ms >= key_capture_ignore_until_ms_) {
                if (GetAsyncKeyState(VK_ESCAPE) & 0x8000) {
                    capturing_ptt_key_ = false;
                } else {
                    for (int vk = 0x04; vk <= 0xFE; ++vk) {
                        if (vk == VK_LBUTTON || vk == VK_RBUTTON || vk == VK_ESCAPE) continue;
                        if (GetAsyncKeyState(vk) & 0x8000) {
                            AssignHotkeyUnique(acfg.ptt_virtual_key, vk);
                            capturing_ptt_key_ = false; changed = true; break;
                        }
                    }
                }
            }
        }

        ImGui::Dummy(ImVec2(0, S(4.0f)));
        float g_pct = acfg.dsp.input_gain * 100.0f;
        {
            char gv[24];
            std::snprintf(gv, sizeof(gv), "%.0f%%", g_pct);
            draw_slider_hdr("VOLUME DE ENTRADA (MICROFONE)", gv);
        }
        ImGui::SetNextItemWidth(-1);
        if (ImGui::SliderFloat("##gain", &g_pct, 20.0f, 250.0f, "")) { acfg.dsp.input_gain = g_pct / 100.0f; changed = true; }

        ImGui::Dummy(ImVec2(0, S(4.0f)));
        float o_pct = acfg.master_output_volume * 100.0f;
        {
            char ov[24];
            std::snprintf(ov, sizeof(ov), "%.0f%%", o_pct);
            draw_slider_hdr("VOLUME DE SAÍDA (GERAL)", ov);
        }
        ImGui::SetNextItemWidth(-1);
        if (ImGui::SliderFloat("##outv", &o_pct, 0.0f, 150.0f, "")) { acfg.master_output_volume = o_pct / 100.0f; changed = true; }

        ImGui::Dummy(ImVec2(0, S(6.0f)));
        if (font_small_) ImGui::PushFont(font_small_);
        ImGui::TextColored(ImGui::ColorConvertU32ToFloat4(kColTextMuted), "SUPRESSÃO DE RUÍDO NEURAL (RNNOISE)");
        if (font_small_) ImGui::PopFont();
        {
            const float aw = ImGui::GetContentRegionAvail().x;
            const float gap = S(6.0f);
            const float pw = std::floor((aw - gap * 2.0f) / 3.0f);
            const char* ns_labels[3] = { "Desligado", "Padrão (RNNoise)", "Forte (Teclado)" };
            int cur_ns = acfg.dsp.noise_suppression_enabled ? std::clamp(acfg.dsp.noise_suppression_mode, 1, 2) : 0;
            for (int i = 0; i < 3; ++i) {
                if (i > 0) ImGui::SameLine(0.0f, gap);
                const float item_w = (i == 2) ? (aw - (pw + gap) * 2.0f) : pw;
                bool sel = (cur_ns == i);
                if (sel) PushPrimaryBtnStyle();
                if (sel && font_semibold_) ImGui::PushFont(font_semibold_);
                if (ImGui::Button((std::string(ns_labels[i]) + "##nsm").c_str(), ImVec2(item_w, S(38.0f)))) {
                    acfg.dsp.noise_suppression_mode = i;
                    acfg.dsp.noise_suppression_enabled = (i > 0);
                    changed = true;
                }
                if (sel && font_semibold_) ImGui::PopFont();
                if (ImGui::IsItemHovered()) ImGui::SetMouseCursor(ImGuiMouseCursor_Hand);
                if (sel) PopPrimaryBtnStyle();
            }
        }

        ImGui::Dummy(ImVec2(0, S(6.0f)));
        if (ImGui::Checkbox("Equalizador vocal (clareza)", &acfg.dsp.voice_clarity_eq_enabled)) changed = true;
        ImGui::SameLine(0, S(20.0f));
        if (ImGui::Checkbox("Nivelamento automático (AGC)", &acfg.dsp.agc_enabled)) changed = true;
        if (ImGui::Checkbox("Cancelamento de eco (para quem usa caixa de som)", &acfg.echo_cancellation)) changed = true;
        if (ImGui::IsItemHovered()) {
            icons::ShowItemTooltip("Cancelamento de eco do Windows",
                                   "Use só se os outros ouvem o próprio eco saindo da sua caixa de som.\nDepende do driver; com fone deixe desligado (o Windows pode abaixar os outros sons).",
                                   nullptr, kColTextMuted, false);
        }

        ImGui::Dummy(ImVec2(0, S(8.0f)));
        if (font_small_) ImGui::PushFont(font_small_);
        ImGui::TextColored(ImGui::ColorConvertU32ToFloat4(kColTextMuted), "QUALIDADE DA VOZ (OPUS)");
        if (font_small_) ImGui::PopFont();
        {
            const int bitrates[4] = { 48, 64, 96, 128 };
            const float aw = ImGui::GetContentRegionAvail().x;
            const float gap = S(8.0f);
            const float pw = std::floor((aw - gap * 3.0f) * 0.25f);
            for (int i = 0; i < 4; ++i) {
                if (i > 0) ImGui::SameLine(0.0f, gap);
                const float item_w = (i == 3) ? (aw - (pw + gap) * 3.0f) : pw;
                bool sel = (acfg.voice_bitrate_kbps == bitrates[i]);
                if (sel) PushPrimaryBtnStyle();
                char bl[24];
                std::snprintf(bl, sizeof(bl), "%d kbps##obr", bitrates[i]);
                if (sel && font_semibold_) ImGui::PushFont(font_semibold_);
                if (ImGui::Button(bl, ImVec2(item_w, S(36.0f)))) {
                    acfg.voice_bitrate_kbps = bitrates[i];
                    changed = true;
                }
                if (sel && font_semibold_) ImGui::PopFont();
                if (ImGui::IsItemHovered()) ImGui::SetMouseCursor(ImGuiMouseCursor_Hand);
                if (sel) PopPrimaryBtnStyle();
            }
        }

        ImGui::Dummy(ImVec2(0, S(8.0f)));
        if (ImGui::Checkbox("Sons de call (entrada, saída e mudo)", &acfg.call_sounds_enabled)) changed = true;
        if (acfg.call_sounds_enabled) {
            float sfx_pct = acfg.call_sounds_volume * 100.0f;
            float btn_w = S(136.0f);
            float avail_w = ImGui::GetContentRegionAvail().x;
            {
                char sv[24];
                std::snprintf(sv, sizeof(sv), "%.0f%%", sfx_pct);
                draw_slider_hdr("VOLUME DOS SONS DE CALL", sv);
            }
            ImGui::SetNextItemWidth(std::max(S(160.0f), avail_w - btn_w - S(10.0f)));
            if (ImGui::SliderFloat("##sfxv", &sfx_pct, 10.0f, 150.0f, "")) {
                acfg.call_sounds_volume = sfx_pct / 100.0f;
                changed = true;
            }
            ImGui::SameLine(0, S(10.0f));
            if (ImGui::Button("Testar som", ImVec2(btn_w, ImGui::GetFrameHeight()))) {
                core_->Audio().PlaySoundCue(SoundCue::CallJoin);
            }
            if (ImGui::IsItemHovered()) ImGui::SetMouseCursor(ImGuiMouseCursor_Hand);
        }

        ImGui::Dummy(ImVec2(0, S(6.0f)));
        {
            float sb_pct = acfg.soundboard_volume * 100.0f;
            char sv[24];
            std::snprintf(sv, sizeof(sv), "%.0f%%", sb_pct);
            draw_slider_hdr("VOLUME DO SOUNDBOARD", sv);
            ImGui::SetNextItemWidth(ImGui::GetContentRegionAvail().x);
            if (ImGui::SliderFloat("##sbv", &sb_pct, 0.0f, 150.0f, "")) {
                acfg.soundboard_volume = sb_pct / 100.0f;
                changed = true;
            }
        }

        ImGui::Dummy(ImVec2(0, S(6.0f)));
        {
            const float row_x0 = ImGui::GetCursorPosX();
            const float aw = ImGui::GetContentRegionAvail().x;
            const float btn_w = S(136.0f);
            if (ImGui::Checkbox("Sons de notificação no chat", &core_->Config().chat_sounds_enabled)) {
                changed = true;
            }
            if (core_->Config().chat_sounds_enabled) {
                ImGui::SameLine(std::max(ImGui::GetCursorPosX() + S(12.0f), row_x0 + aw - btn_w));
                if (ImGui::Button("Testar chat", ImVec2(btn_w, ImGui::GetFrameHeight()))) {
                    core_->Audio().PlaySoundCue(SoundCue::MessageNotify, 0.85f);
                }
                if (ImGui::IsItemHovered()) ImGui::SetMouseCursor(ImGuiMouseCursor_Hand);
            }
        }

        if (changed) { core_->ApplyAudioConfig(); core_->SaveConfig(); }
    } else if (settings_section_ == 1) {
        const float total_w = ImGui::GetContentRegionAvail().x;
        const float preview_w = std::min(S(284.0f), std::max(S(210.0f), total_w * 0.42f));
        const float form_w = std::max(S(230.0f), total_w - preview_w - S(16.0f));
        auto& cfg = core_->Config();

        // Coluna esquerda: controles de perfil estilo Discord
        ImGui::BeginChild("##ProfForm", ImVec2(form_w, 0), false);

        if (font_small_) ImGui::PushFont(font_small_);
        ImGui::TextColored(ImGui::ColorConvertU32ToFloat4(kColTextMuted), "APELIDO");
        if (font_small_) ImGui::PopFont();
        // O ImGui desfaz o texto do campo no Esc; aqui ele fica (dá para descartar ao fechar)
        auto mantem_no_esc = [](char* buf, size_t cap, const std::string& antes) {
            if (ImGui::IsItemDeactivated() && ImGui::IsKeyPressed(ImGuiKey_Escape, false)) std::snprintf(buf, cap, "%s", antes.c_str());
        };
        const std::string nick_antes = buf_username_, status_antes = buf_custom_status_, bio_antes = buf_bio_;
        ImGui::SetNextItemWidth(-1);
        bool enter_nick = ImGui::InputText("##nick", buf_username_, sizeof(buf_username_), ImGuiInputTextFlags_EnterReturnsTrue);
        mantem_no_esc(buf_username_, sizeof(buf_username_), nick_antes);
        DrawItemFocusBorder(S(7.0f));

        ImGui::Dummy(ImVec2(0, S(4.0f)));
        if (font_small_) ImGui::PushFont(font_small_);
        ImGui::TextColored(ImGui::ColorConvertU32ToFloat4(kColTextMuted), "STATUS PERSONALIZADO");
        if (font_small_) ImGui::PopFont();
        ImGui::SetNextItemWidth(-1);
        bool enter_status = ImGui::InputTextWithHint("##cstatus", "Ex: Jogando rankeada...",
                                                     buf_custom_status_, sizeof(buf_custom_status_),
                                                     ImGuiInputTextFlags_EnterReturnsTrue);
        mantem_no_esc(buf_custom_status_, sizeof(buf_custom_status_), status_antes);
        DrawItemFocusBorder(S(7.0f));

        ImGui::Dummy(ImVec2(0, S(2.0f)));
        if (font_small_) ImGui::PushFont(font_small_);
        ImGui::TextColored(ImGui::ColorConvertU32ToFloat4(kColTextMuted), "SOBRE MIM");
        if (font_small_) ImGui::PopFont();
        ImGui::InputTextMultiline("##bio", buf_bio_, sizeof(buf_bio_), ImVec2(-1, S(52.0f)));
        mantem_no_esc(buf_bio_, sizeof(buf_bio_), bio_antes);
        DrawItemFocusBorder(S(7.0f));

        ImGui::Dummy(ImVec2(0, S(4.0f)));
        if (font_small_) ImGui::PushFont(font_small_);
        ImGui::TextColored(ImGui::ColorConvertU32ToFloat4(kColTextMuted), "AVATAR (PNG, JPG OU GIF)");
        if (font_small_) ImGui::PopFont();
        PushPrimaryBtnStyle();
        if (ImGui::Button("Alterar avatar", ImVec2(S(162.0f), S(34.0f)))) {
            std::string picked_path;
            bool picked = OpenImageFileDialog(hwnd_, picked_path);
            modal_ignore_outside_until_ms_ = NowSteadyMs() + 300;
            if (picked) {
                BeginMediaCrop(picked_path, false);
            }
        }
        if (ImGui::IsItemHovered()) ImGui::SetMouseCursor(ImGuiMouseCursor_Hand);
        PopPrimaryBtnStyle();
        if (!core_->GetSelfAvatarHash().empty()) {
            ImGui::SameLine(0, S(8.0f));
            if (ImGui::Button("Remover##rem_av", ImVec2(S(102.0f), S(34.0f)))) {
                core_->SetLocalAvatar({});
                ShowToast("Avatar removido.", ToastKind::Info, 2200);
            }
            if (ImGui::IsItemHovered()) ImGui::SetMouseCursor(ImGuiMouseCursor_Hand);
        }

        ImGui::Dummy(ImVec2(0, S(4.0f)));
        if (font_small_) ImGui::PushFont(font_small_);
        ImGui::TextColored(ImGui::ColorConvertU32ToFloat4(kColTextMuted), "BANNER DO PERFIL (PNG, JPG OU GIF)");
        if (font_small_) ImGui::PopFont();
        PushPrimaryBtnStyle();
        if (ImGui::Button("Alterar banner", ImVec2(S(162.0f), S(34.0f)))) {
            std::string picked_path;
            bool picked = OpenImageFileDialog(hwnd_, picked_path);
            modal_ignore_outside_until_ms_ = NowSteadyMs() + 300;
            if (picked) {
                BeginMediaCrop(picked_path, true);
            }
        }
        if (ImGui::IsItemHovered()) ImGui::SetMouseCursor(ImGuiMouseCursor_Hand);
        PopPrimaryBtnStyle();
        if (!core_->GetSelfBannerHash().empty()) {
            ImGui::SameLine(0, S(8.0f));
            if (ImGui::Button("Remover##rem_bn", ImVec2(S(102.0f), S(34.0f)))) {
                core_->SetLocalBanner({});
                ShowToast("Banner removido.", ToastKind::Info, 2200);
            }
            if (ImGui::IsItemHovered()) ImGui::SetMouseCursor(ImGuiMouseCursor_Hand);
        }

        ImGui::Dummy(ImVec2(0, S(4.0f)));
        if (font_small_) ImGui::PushFont(font_small_);
        ImGui::TextColored(ImGui::ColorConvertU32ToFloat4(kColTextMuted), "COR DO BANNER");
        if (font_small_) ImGui::PopFont();
        uint32_t bn_col = cfg.banner_color;
        if (DrawAccentSwatchRow("prof_bn_c", bn_col, dpi_scale_)) {
            core_->UpdateProfile(cfg.username, cfg.accent_color, bn_col, cfg.custom_status, cfg.bio); // só a cor; o texto espera o Salvar
        }

        ImGui::Dummy(ImVec2(0, S(4.0f)));
        if (font_small_) ImGui::PushFont(font_small_);
        ImGui::TextColored(ImGui::ColorConvertU32ToFloat4(kColTextMuted), "COR DO NOME / AVATAR");
        if (font_small_) ImGui::PopFont();
        uint32_t av_col = cfg.accent_color;
        if (DrawAccentSwatchRow("prof_av_c", av_col, dpi_scale_)) {
            core_->UpdateProfile(cfg.username, av_col, cfg.banner_color, cfg.custom_status, cfg.bio);
        }

        ImGui::Dummy(ImVec2(0, S(6.0f)));
        PushSuccessBtnStyle();
        if (ImGui::Button("Salvar alterações", ImVec2(-1, S(38.0f))) || enter_nick || enter_status) {
            SalvaPerfil();
        }
        if (ImGui::IsItemHovered()) ImGui::SetMouseCursor(ImGuiMouseCursor_Hand);
        PopSuccessBtnStyle();

        ImGui::EndChild();

        ImGui::SameLine(0, S(16.0f));

        // Coluna direita: card de prévia do perfil estilo Discord animado ao vivo (Obsidian L3 #232836 + borda #3C455E)
        ImGui::BeginChild("##ProfPrevWrap", ImVec2(preview_w, 0), false, ImGuiWindowFlags_NoScrollbar);
        if (font_small_) ImGui::PushFont(font_small_);
        ImGui::TextColored(ImGui::ColorConvertU32ToFloat4(kColTextMuted), "PRÉ-VISUALIZAÇÃO");
        if (font_small_) ImGui::PopFont();
        ImGui::Dummy(ImVec2(0, S(2.0f)));

        PeerInfo draft_peer = BuildSelfPeerInfo(snap);
        draft_peer.username = (buf_username_[0] != '\0') ? buf_username_ : "Jogador";
        draft_peer.custom_status = buf_custom_status_;
        draft_peer.bio = buf_bio_;

        ImGui::PushStyleColor(ImGuiCol_ChildBg, ImGui::ColorConvertU32ToFloat4(kColCardBg));
        ImGui::PushStyleColor(ImGuiCol_Border, ImGui::ColorConvertU32ToFloat4(kColBorderElev));
        ImGui::PushStyleVar(ImGuiStyleVar_ChildRounding, S(12.0f));
        ImGui::PushStyleVar(ImGuiStyleVar_ChildBorderSize, 1.0f);
        ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(0.0f, 0.0f));
        ImGui::BeginChild("##ProfPrevCard", ImVec2(preview_w, 0.0f),
                          ImGuiChildFlags_Borders | ImGuiChildFlags_AutoResizeY,
                          ImGuiWindowFlags_NoScrollbar);
        bool dummy_close = false;
        DrawProfileCardContent(draft_peer, nullptr, snap, true, true, preview_w, now_ms, dummy_close);
        ImGui::EndChild();
        ImGui::PopStyleVar(3);
        ImGui::PopStyleColor(2);

        ImGui::EndChild();
    } else if (settings_section_ == 5) {
        RenderExtrasSettings(); // app_ui_extras.cpp
    } else if (settings_section_ == 4) {
        RenderCameraSettings(snap);
    } else if (settings_section_ == 2) {
        const float body_aw = ImGui::GetContentRegionAvail().x;
        ImDrawList* bdl = ImGui::GetWindowDrawList();
        if (font_small_) ImGui::PushFont(font_small_);
        ImGui::TextColored(ImGui::ColorConvertU32ToFloat4(kColTextMuted), "ATALHOS GLOBAIS");
        if (font_small_) ImGui::PopFont();
        ImGui::Dummy(ImVec2(0, S(4.0f)));
        ImGui::PushTextWrapPos(ImGui::GetCursorPosX() + body_aw);
        ImGui::TextColored(ImGui::ColorConvertU32ToFloat4(kColTextSecondary),
                           "Clique no botão da tecla para gravar um novo atalho (aceita Mouse 4 / Mouse 5). Pressione ESC para cancelar.");
        ImGui::PopTextWrapPos();
        ImGui::Dummy(ImVec2(0, S(12.0f)));

        // Cards personalizados com precisão de pixel desenhados na draw list do pai:
        // - Coluna vertical idêntica e alinhada para TODOS os 3 botões de tecla e espaços do X de limpar
        // - Rótulos das teclas centralizados no pixel exato (sem corte pelo FramePadding do ImGui!)
        // - Borda nítida e arredondada do card de 1px/1.8px
        auto draw_hotkey_card = [&](const char* card_id, const char* title, const char* desc,
                                    bool capturing, int vk, bool& start_capture, bool& cleared) {
            const float cw = ImGui::GetContentRegionAvail().x;
            const float card_h = S(76.0f);
            const float pad_x = S(16.0f);
            const float key_w = S(150.0f);
            const float key_h = S(38.0f);
            const float clr_sz = S(34.0f);
            const float gap_btn = S(8.0f);
            const float right_total_w = key_w + gap_btn + clr_sz;
            const float text_max_w = std::max(S(110.0f), cw - pad_x * 2.0f - right_total_w - S(16.0f));

            const ImVec2 cp = ImGui::GetCursorScreenPos();
            const ImVec2 cp_max(cp.x + cw, cp.y + card_h);
            bdl->AddRectFilled(cp, cp_max, kColSidebarBg, S(10.0f));
            bdl->AddRect(cp, cp_max, capturing ? kColBlurple : kColBorderPane, S(10.0f), 0, capturing ? 1.8f : 1.0f);

            // Título + descrição à esquerda, centralizados na vertical
            if (font_semibold_) ImGui::PushFont(font_semibold_);
            const float th1 = ImGui::GetTextLineHeight();
            std::string t_trunc = TruncateToWidth(title, text_max_w);
            if (font_semibold_) ImGui::PopFont();

            if (font_small_) ImGui::PushFont(font_small_);
            const float th2 = ImGui::GetTextLineHeight();
            std::string d_trunc = TruncateToWidth(desc, text_max_w);
            if (font_small_) ImGui::PopFont();

            const float txt_gap = S(4.0f);
            const float top_y = std::round(cp.y + (card_h - (th1 + txt_gap + th2)) * 0.5f);
            if (font_semibold_) ImGui::PushFont(font_semibold_);
            bdl->AddText(ImVec2(cp.x + pad_x, top_y), kColTextPrimary, t_trunc.c_str());
            if (font_semibold_) ImGui::PopFont();
            if (font_small_) ImGui::PushFont(font_small_);
            bdl->AddText(ImVec2(cp.x + pad_x, top_y + th1 + txt_gap), kColTextMuted, d_trunc.c_str());
            if (font_small_) ImGui::PopFont();

            if (d_trunc != desc) {
                ImGui::SetCursorScreenPos(ImVec2(cp.x + pad_x, cp.y + S(8.0f)));
                ImGui::InvisibleButton((std::string("##hktip_") + card_id).c_str(), ImVec2(text_max_w, card_h - S(16.0f)));
                if (ImGui::IsItemHovered()) icons::ShowItemTooltip(title, desc);
            }

            // Botão de tecla alinhado à direita (mesma coluna X exata nos 3 cards!)
            const float key_x = std::round(cp_max.x - pad_x - right_total_w);
            const float key_y = std::round(cp.y + (card_h - key_h) * 0.5f);
            ImGui::SetCursorScreenPos(ImVec2(key_x, key_y));
            if (ImGui::InvisibleButton((std::string("##hkkey_") + card_id).c_str(), ImVec2(key_w, key_h))) {
                start_capture = true;
            }
            const bool key_hov = ImGui::IsItemHovered();
            const bool key_act = ImGui::IsItemActive();
            if (key_hov) {
                ImGui::SetMouseCursor(ImGuiMouseCursor_Hand);
                icons::ShowItemTooltip(capturing ? "Gravando atalho" : title,
                                       capturing ? "Pressione qualquer tecla ou Mouse 4 / Mouse 5 (ESC cancela)"
                                                 : "Clique para alterar a tecla deste atalho");
            }
            ImU32 kbg = capturing ? kColBlurple
                                  : (key_act ? kColActiveRow : (key_hov ? kColHoverRow : kColCardBg));
            ImU32 kbr = capturing ? kColBlurpleHov : (key_hov ? kColBlurple : kColBorderElev);
            bdl->AddRectFilled(ImVec2(key_x, key_y), ImVec2(key_x + key_w, key_y + key_h), kbg, S(8.0f));
            bdl->AddRect(ImVec2(key_x, key_y), ImVec2(key_x + key_w, key_y + key_h), kbr, S(8.0f), 0, capturing ? 1.5f : 1.0f);

            if (font_semibold_) ImGui::PushFont(font_semibold_);
            std::string raw_lbl = capturing ? "Pressione..." : VirtualKeyName(vk);
            std::string key_lbl = TruncateToWidth(raw_lbl, key_w - S(18.0f));
            ImVec2 ksz = ImGui::CalcTextSize(key_lbl.c_str());
            ImU32 ktc = capturing ? IM_COL32(255, 255, 255, 255)
                                  : (vk == 0 ? kColTextMuted : kColTextPrimary);
            bdl->AddText(ImVec2(std::round(key_x + (key_w - ksz.x) * 0.5f),
                                std::round(key_y + (key_h - ksz.y) * 0.5f)),
                         ktc, key_lbl.c_str());
            if (font_semibold_) ImGui::PopFont();

            // Botão compacto de limpar X na extrema direita (mesmo espaço uniforme nos 3 cards!)
            const float clr_x = std::round(cp_max.x - pad_x - clr_sz);
            const float clr_y = std::round(cp.y + (card_h - clr_sz) * 0.5f);
            const ImVec2 clr_c(clr_x + clr_sz * 0.5f, clr_y + clr_sz * 0.5f);
            if (vk != 0) {
                ImGui::SetCursorScreenPos(ImVec2(clr_x, clr_y));
                if (ImGui::InvisibleButton((std::string("##hkclr_") + card_id).c_str(), ImVec2(clr_sz, clr_sz))) {
                    cleared = true;
                }
                const bool chov = ImGui::IsItemHovered();
                if (chov) {
                    ImGui::SetMouseCursor(ImGuiMouseCursor_Hand);
                    icons::ShowItemTooltip("Limpar atalho", "Desativa a tecla global para esta ação");
                }
                bdl->AddRectFilled(ImVec2(clr_x, clr_y), ImVec2(clr_x + clr_sz, clr_y + clr_sz),
                                   chov ? IM_COL32(218, 55, 60, 200) : kColCardInnerBg, S(8.0f));
                bdl->AddRect(ImVec2(clr_x, clr_y), ImVec2(clr_x + clr_sz, clr_y + clr_sz),
                             chov ? kColRed : kColBorderPane, S(8.0f), 0, 1.0f);
                icons::DrawCloseX(bdl, clr_c, S(12.0f), chov ? IM_COL32(255, 255, 255, 255) : kColTextMuted);
            } else {
                bdl->AddRectFilled(ImVec2(clr_x, clr_y), ImVec2(clr_x + clr_sz, clr_y + clr_sz),
                                   WithAlpha(kColCardInnerBg, 110), S(8.0f));
                bdl->AddRect(ImVec2(clr_x, clr_y), ImVec2(clr_x + clr_sz, clr_y + clr_sz),
                             WithAlpha(kColBorderPane, 110), S(8.0f), 0, 1.0f);
                icons::DrawCloseX(bdl, clr_c, S(11.0f), WithAlpha(kColTextMuted, 95));
            }

            // Avança o cursor certinho para baixo do card
            ImGui::SetCursorScreenPos(ImVec2(cp.x, cp_max.y));
            ImGui::Dummy(ImVec2(cw, 0.0f));
        };

        bool cap_mute_click = false, clr_mute = false;
        draw_hotkey_card("mute", "Silenciar microfone", "Alterna o mudo mesmo com o app em segundo plano",
                         capturing_mute_key_, core_->Config().hotkey_mute_vk, cap_mute_click, clr_mute);
        if (cap_mute_click) {
            capturing_mute_key_ = true;
            capturing_deafen_key_ = capturing_leave_key_ = false;
            key_capture_ignore_until_ms_ = now_ms + 180;
        }
        if (clr_mute) { core_->Config().hotkey_mute_vk = 0; core_->SaveConfig(); }

        ImGui::Dummy(ImVec2(0, S(6.0f)));
        bool cap_deaf_click = false, clr_deaf = false;
        draw_hotkey_card("deaf", "Ensurdecer áudio", "Silencia microfone e saída de voz simultaneamente",
                         capturing_deafen_key_, core_->Config().hotkey_deafen_vk, cap_deaf_click, clr_deaf);
        if (cap_deaf_click) {
            capturing_deafen_key_ = true;
            capturing_mute_key_ = capturing_leave_key_ = false;
            key_capture_ignore_until_ms_ = now_ms + 180;
        }
        if (clr_deaf) { core_->Config().hotkey_deafen_vk = 0; core_->SaveConfig(); }

        ImGui::Dummy(ImVec2(0, S(6.0f)));
        bool cap_leave_click = false, clr_leave = false;
        draw_hotkey_card("leave", "Sair da call", "Desconecta rapidamente do canal de voz atual",
                         capturing_leave_key_, core_->Config().hotkey_leave_call_vk, cap_leave_click, clr_leave);
        if (cap_leave_click) {
            capturing_leave_key_ = true;
            capturing_mute_key_ = capturing_deafen_key_ = false;
            key_capture_ignore_until_ms_ = now_ms + 180;
        }
        if (clr_leave) { core_->Config().hotkey_leave_call_vk = 0; core_->SaveConfig(); }

        if ((capturing_mute_key_ || capturing_deafen_key_ || capturing_leave_key_) && now_ms >= key_capture_ignore_until_ms_) {
            if (GetAsyncKeyState(VK_ESCAPE) & 0x8000) {
                capturing_mute_key_ = capturing_deafen_key_ = capturing_leave_key_ = false;
            } else {
                for (int vk = 0x04; vk <= 0xFE; ++vk) {
                    if (vk == VK_LBUTTON || vk == VK_RBUTTON || vk == VK_ESCAPE) continue;
                    if (GetAsyncKeyState(vk) & 0x8000) {
                        if (capturing_mute_key_) { AssignHotkeyUnique(core_->Config().hotkey_mute_vk, vk); capturing_mute_key_ = false; }
                        if (capturing_deafen_key_) { AssignHotkeyUnique(core_->Config().hotkey_deafen_vk, vk); capturing_deafen_key_ = false; }
                        if (capturing_leave_key_) { AssignHotkeyUnique(core_->Config().hotkey_leave_call_vk, vk); capturing_leave_key_ = false; }
                        core_->SaveConfig();
                        break;
                    }
                }
            }
        }

        ImGui::Dummy(ImVec2(0, S(16.0f)));
        if (font_small_) ImGui::PushFont(font_small_);
        ImGui::TextColored(ImGui::ColorConvertU32ToFloat4(kColTextMuted), "ATALHOS INTERNOS DO APP");
        if (font_small_) ImGui::PopFont();
        ImGui::Dummy(ImVec2(0, S(6.0f)));

        // Card de atalhos internos com precisão de pixel (larguras de tecla uniformes, divisores de linha discretos, alinhamento bem no centro!)
        {
            const std::pair<const char*, const char*> shortcuts[] = {
                { "Ctrl+K", "Busca rápida de canais, servidores e membros" },
                { "Ctrl+F", "Buscar mensagens no canal atual" },
                { "F / Esc", "Entrar e sair da tela cheia ao assistir transmissão" },
                { "Ctrl+Shift+M", "Ligar e desligar o microfone na call" },
                { "Ctrl+Shift+D", "Ensurdecer e voltar a ouvir na call" },
                { "Alt+Setas", "Ir para o canal de texto de cima ou de baixo" },
                { "Ctrl + / -", "Aumentar e diminuir o zoom (Ctrl+0 volta ao normal)" },
                { "Ctrl+V", "Colar captura de tela ou arquivo direto no chat" }
            };
            const int n_shortcuts = static_cast<int>(std::size(shortcuts));
            const float cw = ImGui::GetContentRegionAvail().x;
            const float pad_x = S(16.0f);
            const float pad_y = S(8.0f);
            const float row_h = S(38.0f);
            const float card_h = pad_y * 2.0f + row_h * static_cast<float>(n_shortcuts);
            const float pill_w = S(112.0f);
            const float pill_h = S(26.0f);

            const ImVec2 cp = ImGui::GetCursorScreenPos();
            bdl->AddRectFilled(cp, ImVec2(cp.x + cw, cp.y + card_h), kColSidebarBg, S(10.0f));
            bdl->AddRect(cp, ImVec2(cp.x + cw, cp.y + card_h), kColBorderPane, S(10.0f), 0, 1.0f);

            for (int si = 0; si < n_shortcuts; ++si) {
                const float ry = cp.y + pad_y + static_cast<float>(si) * row_h;
                if (si > 0) {
                    bdl->AddLine(ImVec2(cp.x + pad_x, ry), ImVec2(cp.x + cw - pad_x, ry), kColHairline, 1.0f);
                }
                const float px = cp.x + pad_x;
                const float py = std::round(ry + (row_h - pill_h) * 0.5f);
                bdl->AddRectFilled(ImVec2(px, py), ImVec2(px + pill_w, py + pill_h), kColCardBg, S(6.0f));
                bdl->AddRect(ImVec2(px, py), ImVec2(px + pill_w, py + pill_h), kColBorderElev, S(6.0f), 0, 1.0f);

                if (font_semibold_) ImGui::PushFont(font_semibold_);
                ImVec2 ksz = ImGui::CalcTextSize(shortcuts[si].first);
                bdl->AddText(ImVec2(std::round(px + (pill_w - ksz.x) * 0.5f),
                                    std::round(py + (pill_h - ksz.y) * 0.5f)),
                             kColTextPrimary, shortcuts[si].first);
                if (font_semibold_) ImGui::PopFont();

                const float desc_x = px + pill_w + S(16.0f);
                const float desc_max_w = std::max(S(100.0f), (cp.x + cw - pad_x) - desc_x);
                std::string dtr = TruncateToWidth(shortcuts[si].second, desc_max_w);
                const float dlh = ImGui::GetTextLineHeight();
                bdl->AddText(ImVec2(desc_x, std::round(ry + (row_h - dlh) * 0.5f)),
                             kColTextSecondary, dtr.c_str());
            }
            ImGui::Dummy(ImVec2(cw, card_h));
        }
    } else {
        auto& cfg = core_->Config();
        bool perf_changed = false;

        // 4 temas de cores selecionados (sincronia completa v2.3/v2.4: interface + fades + servidores sem foto + ícone do app ao vivo)
        if (font_small_) ImGui::PushFont(font_small_);
        ImGui::TextColored(ImGui::ColorConvertU32ToFloat4(kColTextMuted), "TEMA VISUAL (APP, FADES E ÍCONES)");
        if (font_small_) ImGui::PopFont();
        ImGui::Dummy(ImVec2(0, S(4.0f)));
        {
            const float aw = ImGui::GetContentRegionAvail().x;
            const float gap = S(8.0f);
            const float cw_left = std::floor((aw - gap) * 0.5f);
            const float ch = S(64.0f);
            ImDrawList* tdl = ImGui::GetWindowDrawList();
            for (int ti = 0; ti < 4; ++ti) {
                if (ti % 2 == 1) ImGui::SameLine(0, gap);
                const float cw = (ti % 2 == 1) ? (aw - cw_left - gap) : cw_left;
                bool sel = (cfg.ui_theme == ti);
                ImGui::PushID(ti + 7700);
                ImVec2 tp = ImGui::GetCursorScreenPos();
                if (ImGui::InvisibleButton("##theme_card", ImVec2(cw, ch))) {
                    cfg.ui_theme = ti;
                    ApplyThemeColors(ti);
                    perf_changed = true;
                }
                bool hov = ImGui::IsItemHovered();
                if (hov) ImGui::SetMouseCursor(ImGuiMouseCursor_Hand);
                tdl->AddRectFilled(tp, ImVec2(tp.x + cw, tp.y + ch),
                                   sel ? kColActiveRow : (hov ? kColHoverRow : kColSidebarBg), S(10.0f));
                tdl->AddRect(tp, ImVec2(tp.x + cw, tp.y + ch),
                             sel ? kColBlurple : kColBorderPane, S(10.0f), 0, sel ? 1.8f : 1.0f);

                // Amostra de prévia em 3 tons à esquerda
                ImVec2 s0(tp.x + S(12.0f), tp.y + std::round((ch - S(38.0f)) * 0.5f));
                ImVec2 s1(s0.x + S(38.0f), s0.y + S(38.0f));
                tdl->AddRectFilled(s0, s1, kThemeCatalog[ti].bg_swatch, S(8.0f));
                tdl->AddRectFilled(ImVec2(s0.x + S(14.0f), s0.y + S(5.0f)),
                                   ImVec2(s1.x - S(4.0f), s1.y - S(5.0f)),
                                   kThemeCatalog[ti].surface_swatch, S(5.0f));
                tdl->AddCircleFilled(ImVec2(s1.x - S(11.0f), s1.y - S(11.0f)), S(5.5f),
                                     kThemeCatalog[ti].accent_swatch, 18);
                tdl->AddRect(s0, s1, kColBorderElev, S(8.0f), 0, 1.0f);

                const float txt_x = tp.x + S(60.0f);
                const float txt_max = std::max(S(60.0f), cw - S(72.0f));
                if (font_semibold_) ImGui::PushFont(font_semibold_);
                float lh1 = ImGui::GetTextLineHeight();
                std::string tname = TruncateToWidth(kThemeCatalog[ti].name, txt_max);
                if (font_semibold_) ImGui::PopFont();
                if (font_small_) ImGui::PushFont(font_small_);
                float lh2 = ImGui::GetTextLineHeight();
                std::string tdesc = TruncateToWidth(kThemeCatalog[ti].desc, txt_max);
                if (font_small_) ImGui::PopFont();
                float ty0 = std::round(tp.y + (ch - (lh1 + S(3.0f) + lh2)) * 0.5f);

                if (font_semibold_) ImGui::PushFont(font_semibold_);
                tdl->AddText(ImVec2(txt_x, ty0), sel ? kColTextPrimary : kColTextSecondary, tname.c_str());
                if (font_semibold_) ImGui::PopFont();
                if (font_small_) ImGui::PushFont(font_small_);
                tdl->AddText(ImVec2(txt_x, ty0 + lh1 + S(3.0f)), kColTextMuted, tdesc.c_str());
                if (font_small_) ImGui::PopFont();
                ImGui::PopID();
            }
        }

        ImGui::Dummy(ImVec2(0, S(6.0f)));
        if (ImGui::Checkbox("Sincronizar cor de servidores sem foto e fades com o tema", &cfg.sync_server_theme_colors)) {
            perf_changed = true;
        }
        ImGui::Dummy(ImVec2(0, S(4.0f)));
        {
            const float aw = ImGui::GetContentRegionAvail().x;
            ImGui::PushStyleColor(ImGuiCol_ChildBg, ImGui::ColorConvertU32ToFloat4(kColSidebarBg));
            ImGui::PushStyleColor(ImGuiCol_Border, ImGui::ColorConvertU32ToFloat4(kColBorderPane));
            ImGui::PushStyleVar(ImGuiStyleVar_ChildRounding, S(10.0f));
            ImGui::PushStyleVar(ImGuiStyleVar_ChildBorderSize, 1.0f);
            ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(S(16.0f), S(12.0f)));
            ImGui::BeginChild("##DesktopIconCard", ImVec2(aw, 0.0f),
                              ImGuiChildFlags_Borders | ImGuiChildFlags_AutoResizeY, ImGuiWindowFlags_NoScrollbar);
            const float iaw = ImGui::GetContentRegionAvail().x;
            if (font_semibold_) ImGui::PushFont(font_semibold_);
            ImGui::TextColored(ImGui::ColorConvertU32ToFloat4(kColTextPrimary), "Ícone na Área de Trabalho e Barra de Tarefas");
            if (font_semibold_) ImGui::PopFont();
            if (font_small_) ImGui::PushFont(font_small_);
            ImGui::PushTextWrapPos(ImGui::GetCursorPosX() + iaw);
            ImGui::TextColored(ImGui::ColorConvertU32ToFloat4(kColTextMuted),
                               "A barra de tarefas, janela e bandeja mudam ao vivo com o tema. Crie um atalho na Área de Trabalho para que o ícone fora do app também troque de cor automaticamente.");
            ImGui::PopTextWrapPos();
            if (font_small_) ImGui::PopFont();
            ImGui::Dummy(ImVec2(0, S(6.0f)));
            PushPrimaryBtnStyle();
            if (ImGui::Button("Criar / atualizar atalho na Área de Trabalho", ImVec2(iaw, S(36.0f)))) {
                bool ok = SyncGabcordShortcutsWithThemeIcon(cfg.ui_theme, true);
                ShowToast(ok ? "Atalho GABCORD atualizado na Área de Trabalho com o tema atual!"
                             : "Não foi possível atualizar o atalho na Área de Trabalho.",
                          ok ? ToastKind::Success : ToastKind::Error, 3000);
            }
            if (ImGui::IsItemHovered()) ImGui::SetMouseCursor(ImGuiMouseCursor_Hand);
            PopPrimaryBtnStyle();
            ImGui::EndChild();
            ImGui::PopStyleVar(3);
            ImGui::PopStyleColor(2);
        }

        // Seletor de zoom da escala da interface (90% a 150%, os mesmos passos do Ctrl+= / Ctrl+-)
        ImGui::Dummy(ImVec2(0, S(12.0f)));
        if (font_small_) ImGui::PushFont(font_small_);
        ImGui::TextColored(ImGui::ColorConvertU32ToFloat4(kColTextMuted), "ESCALA DA INTERFACE (TEXTOS E BOTÕES)");
        if (font_small_) ImGui::PopFont();
        ImGui::Dummy(ImVec2(0, S(4.0f)));
        {
            // O Ctrl+= vai até 150%: com só 4 botões (até 120%) nenhum ficava marcado e não dava para voltar
            // a 130-150% pelas configurações
            constexpr int kScaleCount = 7;
            const float scales[kScaleCount] = { 0.90f, 1.00f, 1.10f, 1.20f, 1.30f, 1.40f, 1.50f };
            const char* slbls[kScaleCount] = { "90%", "100%", "110%", "120%", "130%", "140%", "150%" };
            const char* stips[kScaleCount] = { "Compacto — mais conteúdo na tela", "Padrão equilibrado",
                                               "Grande — leitura confortável", "Extra grande — máxima legibilidade",
                                               "Para telas 4K ou de longe", "Para telas 4K ou de longe",
                                               "Máximo — telas 4K grandes" };
            const float aw = ImGui::GetContentRegionAvail().x;
            const float gap = S(6.0f);
            const float pw = std::floor((aw - gap * (kScaleCount - 1)) / kScaleCount);
            for (int si = 0; si < kScaleCount; ++si) {
                if (si > 0) ImGui::SameLine(0, gap);
                const float item_w = (si == kScaleCount - 1) ? (aw - (pw + gap) * (kScaleCount - 1)) : pw;
                bool sel = (std::fabs(cfg.ui_scale - scales[si]) < 0.03f);
                if (sel) PushPrimaryBtnStyle();
                if (sel && font_semibold_) ImGui::PushFont(font_semibold_);
                if (ImGui::Button((std::string(slbls[si]) + "##usc").c_str(), ImVec2(item_w, S(38.0f)))) {
                    cfg.ui_scale = scales[si];
                    pending_font_rebuild_ = true;
                    perf_changed = true;
                }
                if (sel && font_semibold_) ImGui::PopFont();
                if (ImGui::IsItemHovered()) {
                    ImGui::SetMouseCursor(ImGuiMouseCursor_Hand);
                    icons::ShowItemTooltip(slbls[si], stips[si]);
                }
                if (sel) PopPrimaryBtnStyle();
            }
        }

        ImGui::Dummy(ImVec2(0, S(14.0f)));
        if (font_small_) ImGui::PushFont(font_small_);
        ImGui::TextColored(ImGui::ColorConvertU32ToFloat4(kColTextMuted), "OTIMIZAÇÃO E SEGUNDO PLANO");
        if (font_small_) ImGui::PopFont();
        ImGui::Dummy(ImVec2(0, S(6.0f)));

        const float opt_aw = ImGui::GetContentRegionAvail().x;
        if (ImGui::Checkbox("Modo leve", &cfg.modo_leve)) {
            cfg.low_power_mode = cfg.modo_leve;
            perf_changed = true;
        }
        if (font_small_) ImGui::PushFont(font_small_);
        ImGui::SetCursorPosX(ImGui::GetCursorPosX() + S(26.0f));
        ImGui::PushTextWrapPos(ImGui::GetCursorPosX() + std::max(S(140.0f), opt_aw - S(30.0f)));
        ImGui::TextColored(ImGui::ColorConvertU32ToFloat4(kColTextMuted),
                           "Menos animação, menos quadros por segundo e menos efeitos. A voz e a transmissão continuam iguais.");
        ImGui::PopTextWrapPos();
        if (font_small_) ImGui::PopFont();

        ImGui::Dummy(ImVec2(0, S(8.0f)));
        ImGui::BeginDisabled(cfg.modo_leve); // já está sempre ligado: a chave automática não muda nada
        if (ImGui::Checkbox("Ligar o modo leve sozinho com um jogo aberto", &cfg.modo_leve_com_jogo)) {
            perf_changed = true;
        }
        ImGui::EndDisabled();
        {
            const std::string game = core_->CurrentGameName();
            const bool leve = modo_leve_ui_;
            const bool espera = !leve && core_->ModoLeveAtivo(); // jogo aberto, mas o GABCORD está na frente
            const std::string agora = espera ? "Liga quando você voltar para o " + game
                                      : !leve ? std::string("Agora: desligado")
                                      : (cfg.modo_leve ? std::string("Agora: ligado")
                                                       : "Agora: ligado por causa do " + game);
            if (font_small_) ImGui::PushFont(font_small_);
            ImGui::SetCursorPosX(ImGui::GetCursorPosX() + S(26.0f));
            ImGui::TextColored(ImGui::ColorConvertU32ToFloat4(leve ? kColGreen : kColTextMuted), "%s",
                               TruncateToWidth(agora, std::max(S(140.0f), opt_aw - S(30.0f))).c_str());
            if (font_small_) ImGui::PopFont();
        }

        ImGui::Dummy(ImVec2(0, S(8.0f)));
        if (ImGui::Checkbox("Minimizar para a bandeja do Windows ao clicar no X (padrão Discord)", &cfg.minimize_to_tray)) {
            perf_changed = true;
        }
        if (font_small_) ImGui::PushFont(font_small_);
        ImGui::SetCursorPosX(ImGui::GetCursorPosX() + S(26.0f));
        ImGui::PushTextWrapPos(ImGui::GetCursorPosX() + std::max(S(140.0f), opt_aw - S(30.0f)));
        ImGui::TextColored(ImGui::ColorConvertU32ToFloat4(kColTextMuted),
                           "Mantém a call e as notificações ativas na setinha perto do relógio. Para sair de vez, clique com o botão direito no ícone da bandeja e escolha Fechar GABCORD.");
        ImGui::PopTextWrapPos();
        if (font_small_) ImGui::PopFont();

        if (perf_changed) {
            core_->SaveConfig();
        }

        ImGui::Dummy(ImVec2(0, S(16.0f)));
        if (font_small_) ImGui::PushFont(font_small_);
        ImGui::TextColored(ImGui::ColorConvertU32ToFloat4(kColTextMuted), "DESEMPENHO DO APP AGORA");
        if (font_small_) ImGui::PopFont();
        ImGui::Dummy(ImVec2(0, S(6.0f)));

        // Card de telemetria em 2 colunas com precisão de pixel, desenhado direto na ImDrawList:
        // Rótulos alinhados à esquerda, valores coloridos em seminegrito alinhados à direita, borda nítida de 1px e linhas divisórias finas!
        {
            const float mem_mb = core_->GetProcessMemoryMb();
            const float cpu_pct = core_->GetProcessCpuPercent();
            const std::string tr = snap.transport_mode.empty()
                                       ? (snap.conn_state == ConnectionState::Connected ? "Direto" : "Desconectado")
                                       : FriendlyTransportLabel(snap.transport_mode);
            const auto net_now = core_->LiveNetStats();
            char ram_buf[48], cpu_buf[48], net_buf[96], gpu_buf[64];
            std::snprintf(ram_buf, sizeof(ram_buf), "%.1f MB", mem_mb);
            std::snprintf(cpu_buf, sizeof(cpu_buf), "%.1f%%", cpu_pct);
            std::snprintf(net_buf, sizeof(net_buf), "%u ms · variação %u ms · perda %u%%",
                          net_now.rtt_ms, net_now.jitter_ms, static_cast<unsigned>(net_now.loss_pct));
            std::snprintf(gpu_buf, sizeof(gpu_buf), "%zu imagens (%.1f MB)", media_cache_.EntryCount(),
                          static_cast<double>(media_cache_.GpuBytes()) / (1024.0 * 1024.0));

            struct TelemRow { const char* label; std::string value; ImU32 color; };
            const TelemRow rows[6] = {
                { "Memória RAM em uso", ram_buf, mem_mb < 90.0f ? kColGreen : (mem_mb < 150.0f ? kColAmber : kColRed) },
                { "Uso de CPU (GABCORD)",      cpu_buf, cpu_pct < 3.0f ? kColGreen : (cpu_pct < 8.0f ? kColAmber : kColRed) },
                { "Rota de conexão ativa",     tr,      snap.conn_state == ConnectionState::Connected ? kColGreen : kColTextSecondary },
                { "Latência / Rede",           net_buf, (net_now.rtt_ms < 70 && net_now.loss_pct == 0) ? kColGreen : kColAmber },
                { "Imagens na placa de vídeo",        gpu_buf, kColTextSecondary },
                { "Motor de áudio",            "Windows (WASAPI) + filtro de ruído", kColTextSecondary }
            };

            const float cw = ImGui::GetContentRegionAvail().x;
            const float pad_x = S(16.0f);
            const float pad_y = S(8.0f);
            const float row_h = S(34.0f);
            const float card_h = pad_y * 2.0f + row_h * 6.0f;

            ImDrawList* tdl = ImGui::GetWindowDrawList();
            const ImVec2 cp = ImGui::GetCursorScreenPos();
            tdl->AddRectFilled(cp, ImVec2(cp.x + cw, cp.y + card_h), kColSidebarBg, S(10.0f));
            tdl->AddRect(cp, ImVec2(cp.x + cw, cp.y + card_h), kColBorderPane, S(10.0f), 0, 1.0f);

            const float lh_reg = ImGui::GetTextLineHeight();
            float lh_semi = lh_reg;
            if (font_semibold_) {
                ImGui::PushFont(font_semibold_);
                lh_semi = ImGui::GetTextLineHeight();
                ImGui::PopFont();
            }

            for (int ri = 0; ri < 6; ++ri) {
                const float ry = cp.y + pad_y + static_cast<float>(ri) * row_h;
                if (ri > 0) {
                    tdl->AddLine(ImVec2(cp.x + pad_x, ry), ImVec2(cp.x + cw - pad_x, ry), kColHairline, 1.0f);
                }

                const float label_max_w = std::max(S(110.0f), (cw - pad_x * 2.0f) * 0.48f);
                std::string ltr = TruncateToWidth(rows[ri].label, label_max_w);
                const float lw = ImGui::CalcTextSize(ltr.c_str()).x;
                tdl->AddText(ImVec2(cp.x + pad_x, std::round(ry + (row_h - lh_reg) * 0.5f)),
                             kColTextMuted, ltr.c_str());

                const float val_max_w = std::max(S(90.0f), cw - pad_x * 2.0f - lw - S(16.0f));
                if (font_semibold_) ImGui::PushFont(font_semibold_);
                std::string vtr = TruncateToWidth(rows[ri].value, val_max_w);
                const float vw = ImGui::CalcTextSize(vtr.c_str()).x;
                tdl->AddText(ImVec2(std::round(cp.x + cw - pad_x - vw), std::round(ry + (row_h - lh_semi) * 0.5f)),
                             rows[ri].color, vtr.c_str());
                if (font_semibold_) ImGui::PopFont();
            }
            ImGui::Dummy(ImVec2(cw, card_h));
        }
    }
    ImGui::EndChild();
    ImGui::PopStyleVar();

    ImGui::Dummy(ImVec2(0, S(4.0f)));
    {
        ImVec2 sp = ImGui::GetCursorScreenPos();
        ImGui::GetWindowDrawList()->AddLine(sp, ImVec2(sp.x + modal_avail_w, sp.y), kColBorderPane, 1.0f);
    }
    ImGui::Dummy(ImVec2(0, S(8.0f)));
    const bool perfil_mudou = PerfilMudou();
    const float foot_w = perfil_mudou ? (modal_avail_w - S(10.0f)) * 0.5f : modal_avail_w;
    if (perfil_mudou) { // à vista em qualquer aba: o botão do formulário pode estar fora da tela em janela baixa
        PushSuccessBtnStyle();
        if (ImGui::Button("Salvar perfil", ImVec2(foot_w, S(38.0f)))) SalvaPerfil();
        if (ImGui::IsItemHovered()) ImGui::SetMouseCursor(ImGuiMouseCursor_Hand);
        PopSuccessBtnStyle();
        ImGui::SameLine(0, S(10.0f));
    } else {
        perfil_avisado_ = false;
    }
    if (ImGui::Button(perfil_mudou && perfil_avisado_ ? "Descartar e fechar###cfg_fechar" : "Fechar###cfg_fechar", ImVec2(foot_w, S(38.0f)))) {
        should_close = true;
        ImGui::CloseCurrentPopup();
    }
    if (ImGui::IsItemHovered()) ImGui::SetMouseCursor(ImGuiMouseCursor_Hand);
    if (should_close && (perfil_avisado_ || !perfil_mudou)) {
        capturing_ptt_key_ = capturing_mute_key_ = capturing_deafen_key_ = capturing_leave_key_ = false;
        core_->Audio().SetMicTestEnabled(false);
        core_->SaveConfig();
        settings_was_open_ = false;
    }

    // Modal interativo de recorte de avatar / banner estilo Discord, empilhado certinho por cima das configurações
    RenderMediaCropModal(snap);

    ImGui::EndPopup();
}

void AppUI::ReleaseMediaCropResources() {
    if (crop_srv_) { crop_srv_->Release(); crop_srv_ = nullptr; }
    if (crop_tex_) { crop_tex_->Release(); crop_tex_ = nullptr; }
    crop_src_w_ = crop_src_h_ = 0;
    crop_prev_w_ = crop_prev_h_ = 0;
    crop_source_path_.clear();
    crop_dragging_ = false;
    crop_modal_active_ = false;
}

bool AppUI::BeginMediaCrop(const std::string& utf8_path, bool is_banner) {
    if (!device_ || utf8_path.empty()) return false;
    CropSourceImage img;
    std::string err;
    if (!LoadImageForCropPreview(utf8_path, img, err) ||
        img.preview_width == 0 || img.preview_height == 0 || img.preview_rgba.empty()) {
        ShowToast(err.empty() ? "Falha ao carregar imagem." : err, ToastKind::Error, 3400);
        return false;
    }

    ReleaseMediaCropResources();

    D3D11_TEXTURE2D_DESC td{};
    td.Width = img.preview_width;
    td.Height = img.preview_height;
    td.MipLevels = 1;
    td.ArraySize = 1;
    td.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    td.SampleDesc.Count = 1;
    td.Usage = D3D11_USAGE_IMMUTABLE;
    td.BindFlags = D3D11_BIND_SHADER_RESOURCE;

    D3D11_SUBRESOURCE_DATA init{};
    init.pSysMem = img.preview_rgba.data();
    init.SysMemPitch = img.preview_width * 4u;

    if (FAILED(device_->CreateTexture2D(&td, &init, &crop_tex_)) || !crop_tex_ ||
        FAILED(device_->CreateShaderResourceView(crop_tex_, nullptr, &crop_srv_)) || !crop_srv_) {
        ReleaseMediaCropResources();
        ShowToast("Falha ao criar prévia GPU da imagem.", ToastKind::Error, 3200);
        return false;
    }

    crop_is_banner_ = is_banner;
    crop_is_animated_gif_ = img.is_animated_gif;
    crop_source_path_ = utf8_path;
    crop_src_w_ = img.source_width;
    crop_src_h_ = img.source_height;
    crop_prev_w_ = img.preview_width;
    crop_prev_h_ = img.preview_height;
    crop_zoom_ = 1.0f;
    crop_pan_x_ = 0.0f;
    crop_pan_y_ = 0.0f;
    crop_dragging_ = false;
    open_crop_modal_ = true;
    return true;
}

void AppUI::RenderMediaCropModal(const ClientSnapshot& snap) {
    std::string title = crop_is_banner_
                            ? (crop_is_animated_gif_ ? "Recortar banner GIF###MediaCropModal" : "Recortar banner do perfil###MediaCropModal")
                            : (crop_is_animated_gif_ ? "Recortar avatar GIF###MediaCropModal" : "Recortar foto de perfil###MediaCropModal");
    if (open_crop_modal_) {
        modal_ignore_outside_until_ms_ = NowSteadyMs() + 260u;
        ImGui::OpenPopup(title.c_str());
        open_crop_modal_ = false;
    }

    const ImVec2 modal_sz = crop_is_banner_ ? ImVec2(704.0f, 514.0f) : ImVec2(624.0f, 566.0f);
    bool should_close = false;
    if (!BeginCleanModal(title.c_str(), modal_sz, should_close, true, true)) {
        if (crop_modal_active_) {
            ReleaseMediaCropResources();
        }
        return;
    }
    crop_modal_active_ = true;

    if (!crop_srv_ || crop_prev_w_ == 0 || crop_prev_h_ == 0) {
        should_close = true;
        ImGui::CloseCurrentPopup();
        ImGui::EndPopup();
        ReleaseMediaCropResources();
        return;
    }

    ImDrawList* dl = ImGui::GetWindowDrawList();
    const float avail_w = ImGui::GetContentRegionAvail().x;
    const float side_gap = S(18.0f);
    const float preview_col_w = crop_is_banner_ ? S(214.0f) : S(190.0f);
    const float stage_w = std::max(S(240.0f), avail_w - preview_col_w - side_gap);
    const float stage_h = crop_is_banner_ ? S(248.0f) : S(316.0f);

    // Recorte de destino exato dentro do palco interativo (círculo 1:1 para o avatar, retângulo 560:196 = 2.857:1 para o banner)
    const float cut_w = crop_is_banner_ ? std::min(stage_w - S(32.0f), S(376.0f)) : std::min(stage_w - S(52.0f), S(244.0f));
    const float cut_h = crop_is_banner_ ? std::round(cut_w * (196.0f / 560.0f)) : cut_w;

    const float base_scale = std::max(cut_w / static_cast<float>(crop_prev_w_),
                                      cut_h / static_cast<float>(crop_prev_h_));
    auto clamp_pan = [&](float zoom_val) {
        const float dw = static_cast<float>(crop_prev_w_) * base_scale * zoom_val;
        const float dh = static_cast<float>(crop_prev_h_) * base_scale * zoom_val;
        const float max_px = std::max(0.0f, (dw - cut_w) * 0.5f);
        const float max_py = std::max(0.0f, (dh - cut_h) * 0.5f);
        crop_pan_x_ = std::clamp(crop_pan_x_, -max_px, max_px);
        crop_pan_y_ = std::clamp(crop_pan_y_, -max_py, max_py);
    };

    // Linha de ajuda discreta acima do editor
    if (font_small_) ImGui::PushFont(font_small_);
    ImGui::TextColored(ImGui::ColorConvertU32ToFloat4(kColTextMuted),
                       "Arraste para enquadrar  •  Use a rodinha do mouse ou o controle abaixo para dar zoom");
    if (font_small_) ImGui::PopFont();
    ImGui::Dummy(ImVec2(0, S(6.0f)));

    // --- Esquerda: tela interativa de recorte com arrastar e zoom ---
    ImVec2 stage_p0 = ImGui::GetCursorScreenPos();
    ImVec2 stage_p1(stage_p0.x + stage_w, stage_p0.y + stage_h);
    const float scx = stage_p0.x + stage_w * 0.5f;
    const float scy = stage_p0.y + stage_h * 0.5f;

    ImGui::InvisibleButton("##crop_stage_canvas", ImVec2(stage_w, stage_h));
    const bool stage_hov = ImGui::IsItemHovered();
    const bool stage_act = ImGui::IsItemActive();
    if (stage_act && ImGui::IsMouseDragging(ImGuiMouseButton_Left, 0.0f)) {
        ImVec2 delta = ImGui::GetIO().MouseDelta;
        crop_pan_x_ += delta.x;
        crop_pan_y_ += delta.y;
        crop_dragging_ = true;
    } else if (!ImGui::IsMouseDown(ImGuiMouseButton_Left)) {
        crop_dragging_ = false;
    }
    if (stage_hov) {
        ImGui::SetMouseCursor(crop_dragging_ ? ImGuiMouseCursor_ResizeAll : ImGuiMouseCursor_Hand);
        float wheel = ImGui::GetIO().MouseWheel;
        if (std::fabs(wheel) > 0.001f) {
            const float old_z = crop_zoom_;
            const float new_z = std::clamp(old_z * (1.0f + wheel * 0.14f), 1.0f, 4.0f);
            if (old_z > 0.0f) {
                const float ratio = new_z / old_z;
                crop_pan_x_ *= ratio;
                crop_pan_y_ *= ratio;
            }
            crop_zoom_ = new_z;
        }
    }
    clamp_pan(crop_zoom_);

    const float draw_w = static_cast<float>(crop_prev_w_) * base_scale * crop_zoom_;
    const float draw_h = static_cast<float>(crop_prev_h_) * base_scale * crop_zoom_;
    const ImVec2 img_p0(scx - draw_w * 0.5f + crop_pan_x_, scy - draw_h * 0.5f + crop_pan_y_);
    const ImVec2 img_p1(img_p0.x + draw_w, img_p0.y + draw_h);
    const ImVec2 cut_p0(scx - cut_w * 0.5f, scy - cut_h * 0.5f);
    const ImVec2 cut_p1(scx + cut_w * 0.5f, scy + cut_h * 0.5f);

    // Coordenadas UV normalizadas exatas do recorte escolhido dentro da imagem de origem
    const float u0 = std::clamp((cut_p0.x - img_p0.x) / std::max(1.0f, draw_w), 0.0f, 0.999f);
    const float v0 = std::clamp((cut_p0.y - img_p0.y) / std::max(1.0f, draw_h), 0.0f, 0.999f);
    const float u1 = std::clamp((cut_p1.x - img_p0.x) / std::max(1.0f, draw_w), u0 + 0.001f, 1.0f);
    const float v1 = std::clamp((cut_p1.y - img_p0.y) / std::max(1.0f, draw_h), v0 + 0.001f, 1.0f);

    // Renderiza o fundo do palco + imagem + véu escurecido fora do recorte, cortado certinho nos limites do palco
    dl->AddRectFilled(stage_p0, stage_p1, kColRailBg, S(10.0f));
    dl->PushClipRect(ImVec2(stage_p0.x + 1.0f, stage_p0.y + 1.0f),
                     ImVec2(stage_p1.x - 1.0f, stage_p1.y - 1.0f), true);
    dl->AddImage(reinterpret_cast<ImTextureID>(crop_srv_), img_p0, img_p1);

    const ImU32 scrim = IM_COL32(8, 10, 15, 180);
    if (crop_is_banner_) {
        // Máscara externa de 4 retângulos para o retângulo exato do banner
        dl->AddRectFilled(stage_p0, ImVec2(stage_p1.x, cut_p0.y), scrim);
        dl->AddRectFilled(ImVec2(stage_p0.x, cut_p1.y), stage_p1, scrim);
        dl->AddRectFilled(ImVec2(stage_p0.x, cut_p0.y), ImVec2(cut_p0.x, cut_p1.y), scrim);
        dl->AddRectFilled(ImVec2(cut_p1.x, cut_p0.y), ImVec2(stage_p1.x, cut_p1.y), scrim);

        // Guias da regra dos terços enquanto arrasta
        if (crop_dragging_) {
            const ImU32 guide = IM_COL32(255, 255, 255, 72);
            for (int gi = 1; gi <= 2; ++gi) {
                float gx = cut_p0.x + cut_w * (static_cast<float>(gi) / 3.0f);
                float gy = cut_p0.y + cut_h * (static_cast<float>(gi) / 3.0f);
                dl->AddLine(ImVec2(gx, cut_p0.y), ImVec2(gx, cut_p1.y), guide, 1.0f);
                dl->AddLine(ImVec2(cut_p0.x, gy), ImVec2(cut_p1.x, gy), guide, 1.0f);
            }
        }
        dl->AddRect(cut_p0, cut_p1, IM_COL32(255, 255, 255, 240), S(4.0f), 0, 2.0f);
    } else {
        // Máscara de anel externo contínua de 72 segmentos em volta do recorte circular do avatar (desliga o AA-fill para evitar emendas radiais de subpixel!)
        const float rad = cut_w * 0.5f;
        const float outer_r = stage_w + stage_h;
        constexpr int kSegs = 72;
        constexpr float kTwoPi = 6.28318530718f;
        const ImDrawListFlags prev_dl_flags = dl->Flags;
        dl->Flags &= ~ImDrawListFlags_AntiAliasedFill;
        for (int i = 0; i < kSegs; ++i) {
            const float a0 = (static_cast<float>(i) / static_cast<float>(kSegs)) * kTwoPi;
            const float a1 = (static_cast<float>(i + 1) / static_cast<float>(kSegs)) * kTwoPi;
            const float c0 = std::cos(a0), s0 = std::sin(a0);
            const float c1 = std::cos(a1), s1 = std::sin(a1);
            dl->AddQuadFilled(ImVec2(scx + rad * c0, scy + rad * s0),
                              ImVec2(scx + outer_r * c0, scy + outer_r * s0),
                              ImVec2(scx + outer_r * c1, scy + outer_r * s1),
                              ImVec2(scx + rad * c1, scy + rad * s1), scrim);
        }
        dl->Flags = prev_dl_flags;
        if (crop_dragging_) {
            const ImU32 guide = IM_COL32(255, 255, 255, 68);
            dl->AddLine(ImVec2(scx - rad, scy), ImVec2(scx + rad, scy), guide, 1.0f);
            dl->AddLine(ImVec2(scx, scy - rad), ImVec2(scx, scy + rad), guide, 1.0f);
        }
        dl->AddCircle(ImVec2(scx, scy), rad, IM_COL32(255, 255, 255, 240), 72, 2.0f);
    }
    dl->PopClipRect();
    dl->AddRect(stage_p0, stage_p1, stage_hov ? kColBlurple : kColBorderElev, S(10.0f), 0, 1.2f);

    // --- Direita: prévia final "COMO VAI FICAR" ao vivo com precisão de pixel ---
    ImGui::SameLine(0.0f, side_gap);
    ImGui::PushStyleColor(ImGuiCol_ChildBg, ImGui::ColorConvertU32ToFloat4(kColSidebarBg));
    ImGui::PushStyleColor(ImGuiCol_Border, ImGui::ColorConvertU32ToFloat4(kColBorderPane));
    ImGui::PushStyleVar(ImGuiStyleVar_ChildRounding, S(10.0f));
    ImGui::PushStyleVar(ImGuiStyleVar_ChildBorderSize, 1.0f);
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(S(14.0f), S(14.0f)));
    ImGui::BeginChild("##CropLivePrev", ImVec2(preview_col_w, stage_h), ImGuiChildFlags_Borders, ImGuiWindowFlags_NoScrollbar);
    {
        ImDrawList* pdl = ImGui::GetWindowDrawList();
        const float paw = ImGui::GetContentRegionAvail().x;
        if (font_small_) ImGui::PushFont(font_small_);
        ImVec2 hsz = ImGui::CalcTextSize("COMO VAI FICAR");
        ImGui::SetCursorPosX(std::max(S(8.0f), std::round((ImGui::GetWindowWidth() - hsz.x) * 0.5f)));
        ImGui::TextColored(ImGui::ColorConvertU32ToFloat4(kColTextMuted), "COMO VAI FICAR");
        if (font_small_) ImGui::PopFont();
        ImGui::Dummy(ImVec2(0, S(10.0f)));

        if (!crop_is_banner_) {
            // 1. Prévia grande do círculo do avatar de perfil em 96px
            const float big_sz = S(98.0f);
            ImGui::SetCursorPosX(std::round((ImGui::GetWindowWidth() - big_sz) * 0.5f));
            ImVec2 bp0 = ImGui::GetCursorScreenPos();
            ImVec2 bp1(bp0.x + big_sz, bp0.y + big_sz);
            pdl->AddImageRounded(reinterpret_cast<ImTextureID>(crop_srv_), bp0, bp1,
                                 ImVec2(u0, v0), ImVec2(u1, v1), IM_COL32(255, 255, 255, 255), big_sz * 0.5f);
            pdl->AddCircle(ImVec2(bp0.x + big_sz * 0.5f, bp0.y + big_sz * 0.5f), big_sz * 0.5f, kColBorderElev, 48, 1.5f);
            ImGui::Dummy(ImVec2(big_sz, big_sz));

            if (font_small_) ImGui::PushFont(font_small_);
            ImVec2 p1s = ImGui::CalcTextSize("Perfil");
            ImGui::SetCursorPosX(std::round((ImGui::GetWindowWidth() - p1s.x) * 0.5f));
            ImGui::TextColored(ImGui::ColorConvertU32ToFloat4(kColTextMuted), "Perfil");
            if (font_small_) ImGui::PopFont();

            ImGui::Dummy(ImVec2(0, S(14.0f)));

            // 2. Prévia do avatar no tamanho do chat, 42px, com o nome de usuário
            ImVec2 row_p = ImGui::GetCursorScreenPos();
            const float row_h = S(56.0f);
            pdl->AddRectFilled(row_p, ImVec2(row_p.x + paw, row_p.y + row_h), kColCardBg, S(8.0f));
            pdl->AddRect(row_p, ImVec2(row_p.x + paw, row_p.y + row_h), kColBorderPane, S(8.0f), 0, 1.0f);
            const float sm_sz = S(38.0f);
            ImVec2 sp0(row_p.x + S(10.0f), std::round(row_p.y + (row_h - sm_sz) * 0.5f));
            ImVec2 sp1(sp0.x + sm_sz, sp0.y + sm_sz);
            pdl->AddImageRounded(reinterpret_cast<ImTextureID>(crop_srv_), sp0, sp1,
                                 ImVec2(u0, v0), ImVec2(u1, v1), IM_COL32(255, 255, 255, 255), sm_sz * 0.5f);
            // Bolinha verde de presença online
            ImVec2 dot_c(sp1.x - S(4.5f), sp1.y - S(4.5f));
            pdl->AddCircleFilled(dot_c, S(6.5f), kColCardBg, 18);
            pdl->AddCircleFilled(dot_c, S(4.5f), kColGreen, 18);

            std::string uname = (buf_username_[0] != '\0') ? buf_username_ : core_->Config().username;
            if (font_semibold_) ImGui::PushFont(font_semibold_);
            std::string utr = TruncateToWidth(uname, std::max(S(40.0f), paw - S(62.0f)));
            pdl->AddText(ImVec2(sp1.x + S(9.0f), row_p.y + S(11.0f)), kColTextPrimary, utr.c_str());
            if (font_semibold_) ImGui::PopFont();
            if (font_small_) ImGui::PushFont(font_small_);
            pdl->AddText(ImVec2(sp1.x + S(9.0f), row_p.y + S(31.0f)), kColTextMuted, "No chat");
            if (font_small_) ImGui::PopFont();
            ImGui::Dummy(ImVec2(paw, row_h));
        } else {
            // Card de perfil em miniatura mostrando o recorte exato do banner + o avatar real sobreposto!
            ImVec2 cp0 = ImGui::GetCursorScreenPos();
            const float card_h = S(146.0f);
            const float ban_h = std::round(paw * (196.0f / 560.0f));
            pdl->AddRectFilled(cp0, ImVec2(cp0.x + paw, cp0.y + card_h), kColCardBg, S(10.0f));
            pdl->AddImageRounded(reinterpret_cast<ImTextureID>(crop_srv_), cp0, ImVec2(cp0.x + paw, cp0.y + ban_h),
                                 ImVec2(u0, v0), ImVec2(u1, v1), IM_COL32(255, 255, 255, 255),
                                 S(10.0f), ImDrawFlags_RoundCornersTop);
            // Recorte do avatar do usuário sobreposto
            const float av_r = S(22.0f);
            const ImVec2 av_c(cp0.x + S(32.0f), cp0.y + ban_h + S(4.0f));
            pdl->AddCircleFilled(av_c, av_r + S(4.0f), kColCardBg, 36);
            PeerInfo self_p = BuildSelfPeerInfo(snap);
            DrawUserAvatar(pdl, av_c, av_r, self_p.accent_color, self_p.username,
                           core_->GetSelfAvatarHash(), font_small_, NowSteadyMs());

            std::string uname = (buf_username_[0] != '\0') ? buf_username_ : core_->Config().username;
            if (font_semibold_) ImGui::PushFont(font_semibold_);
            std::string utr = TruncateToWidth(uname, paw - S(24.0f));
            pdl->AddText(ImVec2(cp0.x + S(12.0f), av_c.y + av_r + S(8.0f)), kColTextPrimary, utr.c_str());
            if (font_semibold_) ImGui::PopFont();
            if (font_small_) ImGui::PushFont(font_small_);
            pdl->AddText(ImVec2(cp0.x + S(12.0f), av_c.y + av_r + S(27.0f)), kColTextMuted, "Cartão do perfil");
            if (font_small_) ImGui::PopFont();

            pdl->AddRect(cp0, ImVec2(cp0.x + paw, cp0.y + card_h), kColBorderElev, S(10.0f), 0, 1.0f);
            ImGui::Dummy(ImVec2(paw, card_h));
        }

        if (crop_is_animated_gif_) {
            ImGui::Dummy(ImVec2(0, S(8.0f)));
            if (font_small_) ImGui::PushFont(font_small_);
            ImGui::PushTextWrapPos(ImGui::GetCursorPosX() + paw);
            ImGui::TextColored(ImGui::ColorConvertU32ToFloat4(kColBlurpleHov),
                               "GIF animado: todos os quadros serão recortados.");
            ImGui::PopTextWrapPos();
            if (font_small_) ImGui::PopFont();
        }
    }
    ImGui::EndChild();
    ImGui::PopStyleVar(3);
    ImGui::PopStyleColor(2);

    // --- Linha do slider de zoom + redefinir ---
    ImGui::Dummy(ImVec2(0, S(8.0f)));
    const float reset_w = S(96.0f);
    const float z_gap = S(10.0f);
    const float z_slider_w = std::max(S(160.0f), avail_w - reset_w - z_gap);
    float old_zoom = crop_zoom_;
    float zoom_pct = crop_zoom_ * 100.0f;
    {
        const float rx0 = ImGui::GetCursorPosX();
        char zv[24];
        std::snprintf(zv, sizeof(zv), "%.0f%%", zoom_pct);
        if (font_small_) ImGui::PushFont(font_small_);
        ImGui::TextColored(ImGui::ColorConvertU32ToFloat4(kColTextMuted), "ZOOM DO RECORTE");
        ImGui::SameLine(std::max(rx0 + S(120.0f), rx0 + z_slider_w - ImGui::CalcTextSize(zv).x));
        ImGui::TextColored(ImGui::ColorConvertU32ToFloat4(kColTextPrimary), "%s", zv);
        if (font_small_) ImGui::PopFont();
    }
    ImGui::SetNextItemWidth(z_slider_w);
    if (ImGui::SliderFloat("##crop_zoom", &zoom_pct, 100.0f, 400.0f, "", ImGuiSliderFlags_None)) {
        crop_zoom_ = std::clamp(zoom_pct / 100.0f, 1.0f, 4.0f);
        if (old_zoom > 0.0f) {
            const float ratio = crop_zoom_ / old_zoom;
            crop_pan_x_ *= ratio;
            crop_pan_y_ *= ratio;
        }
        clamp_pan(crop_zoom_);
    }
    ImGui::SameLine(0.0f, z_gap);
    if (ImGui::Button("Resetar##crop_rst", ImVec2(reset_w, ImGui::GetFrameHeight()))) {
        crop_zoom_ = 1.0f;
        crop_pan_x_ = 0.0f;
        crop_pan_y_ = 0.0f;
    }
    if (ImGui::IsItemHovered()) ImGui::SetMouseCursor(ImGuiMouseCursor_Hand);

    // --- Divisor do rodapé e botões de ação ---
    ImGui::Dummy(ImVec2(0, S(10.0f)));
    {
        ImVec2 sp = ImGui::GetCursorScreenPos();
        dl->AddLine(sp, ImVec2(sp.x + avail_w, sp.y), kColBorderPane, 1.0f);
    }
    ImGui::Dummy(ImVec2(0, S(10.0f)));

    const float act_gap = S(10.0f);
    const float cancel_w = S(136.0f);
    const float apply_w = std::max(S(180.0f), avail_w - cancel_w - act_gap);

    ImGui::PushStyleColor(ImGuiCol_Button, ImGui::ColorConvertU32ToFloat4(kColSidebarBg));
    ImGui::PushStyleColor(ImGuiCol_ButtonHovered, ImGui::ColorConvertU32ToFloat4(kColHoverRow));
    ImGui::PushStyleColor(ImGuiCol_Border, ImGui::ColorConvertU32ToFloat4(kColBorderElev));
    ImGui::PushStyleVar(ImGuiStyleVar_FrameBorderSize, 1.0f);
    if (ImGui::Button("Cancelar##crop_cancel", ImVec2(cancel_w, S(40.0f)))) {
        should_close = true;
        ImGui::CloseCurrentPopup();
    }
    if (ImGui::IsItemHovered()) ImGui::SetMouseCursor(ImGuiMouseCursor_Hand);
    ImGui::PopStyleVar();
    ImGui::PopStyleColor(3);

    ImGui::SameLine(0.0f, act_gap);
    PushPrimaryBtnStyle();
    if (font_semibold_) ImGui::PushFont(font_semibold_);
    if (ImGui::Button("Aplicar recorte##crop_apply", ImVec2(apply_w, S(40.0f)))) {
        MediaCropRect rect{ u0, v0, u1, v1 };
        std::vector<uint8_t> prepared;
        std::string err;
        if (PrepareProfileMediaForUploadCropped(crop_source_path_, crop_is_banner_, rect, prepared, err)) {
            if (crop_is_banner_) {
                core_->SetLocalBanner(prepared);
                ShowToast(IsGifBytes(prepared.data(), prepared.size()) ? "Banner GIF atualizado!" : "Banner atualizado!",
                          ToastKind::Success, 2600);
            } else {
                core_->SetLocalAvatar(prepared);
                ShowToast(IsGifBytes(prepared.data(), prepared.size()) ? "Avatar GIF atualizado!" : "Avatar atualizado!",
                          ToastKind::Success, 2600);
            }
            should_close = true;
            ImGui::CloseCurrentPopup();
        } else {
            ShowToast(err.empty() ? "Falha ao recortar imagem." : err, ToastKind::Error, 3400);
        }
    }
    if (font_semibold_) ImGui::PopFont();
    if (ImGui::IsItemHovered()) ImGui::SetMouseCursor(ImGuiMouseCursor_Hand);
    PopPrimaryBtnStyle();

    if (should_close) {
        modal_ignore_outside_until_ms_ = NowSteadyMs() + 260u;
        ReleaseMediaCropResources();
    }
    ImGui::EndPopup();
}

void AppUI::RenderQuickSwitcherModal(const ClientSnapshot& snap) {
    if (open_quick_switcher_) {
        modal_ignore_outside_until_ms_ = NowSteadyMs() + 200u;
        ImGui::OpenPopup("##QuickSwitchModal");
        open_quick_switcher_ = false;
        focus_quick_switcher_ = true;
    }

    const ImGuiViewport* vp = ImGui::GetMainViewport();
    const float modal_w = std::min(S(560.0f), vp->WorkSize.x - S(32.0f));
    const float modal_h = std::min(S(460.0f), vp->WorkSize.y - S(64.0f));
    ImGui::SetNextWindowPos(ImVec2(std::round(vp->WorkPos.x + (vp->WorkSize.x - modal_w) * 0.5f),
                                   std::round(vp->WorkPos.y + std::max(S(56.0f), (vp->WorkSize.y - modal_h) * 0.32f))),
                            ImGuiCond_Always);
    ImGui::SetNextWindowSize(ImVec2(modal_w, modal_h), ImGuiCond_Always);
    ImGui::PushStyleColor(ImGuiCol_PopupBg, ImGui::ColorConvertU32ToFloat4(kColCardBg));
    ImGui::PushStyleColor(ImGuiCol_Border, ImGui::ColorConvertU32ToFloat4(kColBorderElev));
    ImGui::PushStyleVar(ImGuiStyleVar_WindowRounding, S(13.0f));
    ImGui::PushStyleVar(ImGuiStyleVar_WindowBorderSize, 1.0f);
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(S(16.0f), S(14.0f)));

    bool open_pop = ImGui::BeginPopupModal("##QuickSwitchModal", nullptr,
                                           ImGuiWindowFlags_NoTitleBar | ImGuiWindowFlags_NoResize |
                                               ImGuiWindowFlags_NoMove | ImGuiWindowFlags_NoSavedSettings);
    if (!open_pop) {
        ImGui::PopStyleVar(3);
        ImGui::PopStyleColor(2);
        return;
    }

    if (ImGui::IsKeyPressed(ImGuiKey_Escape)) {
        ImGui::CloseCurrentPopup();
    }
    if (!ImGui::IsWindowAppearing() && NowSteadyMs() >= modal_ignore_outside_until_ms_ &&
        ImGui::IsMouseClicked(ImGuiMouseButton_Left) &&
        !ImGui::IsWindowHovered(ImGuiHoveredFlags_RootAndChildWindows | ImGuiHoveredFlags_AllowWhenBlockedByPopup)) {
        ImGui::CloseCurrentPopup();
    }

    if (font_small_) ImGui::PushFont(font_small_);
    ImGui::TextColored(ImGui::ColorConvertU32ToFloat4(kColTextMuted), "BUSCA RÁPIDA (CTRL+K)");
    if (font_small_) ImGui::PopFont();
    ImGui::Dummy(ImVec2(0, S(4.0f)));

    if (focus_quick_switcher_) {
        ImGui::SetKeyboardFocusHere();
        focus_quick_switcher_ = false;
    }
    ImGui::SetNextItemWidth(-1.0f);
    bool pressed_enter = ImGui::InputTextWithHint("##qs_in", "Ir para canal, servidor ou membro...",
                                                  buf_quick_switch_, sizeof(buf_quick_switch_),
                                                  ImGuiInputTextFlags_EnterReturnsTrue);
    DrawItemFocusBorder(S(8.0f));
    ImGui::Dummy(ImVec2(0, S(8.0f)));

    std::string q = buf_quick_switch_;
    for (char& c : q) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    auto matches = [&](const std::string& s) {
        if (q.empty()) return true;
        std::string lo = s;
        for (char& c : lo) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
        return lo.find(q) != std::string::npos;
    };

    struct QuickItem {
        enum Kind { TextCh, VoiceCh, SavedSrv, PeerItem } kind;
        std::string title;
        std::string subtitle;
        uint64_t guild_id = 0;
        uint64_t channel_id = 0;
        std::string link;
        PeerInfo peer{};
        bool is_self = false;
    };
    std::vector<QuickItem> items;

    for (const auto& g : snap.guilds) {
        for (const auto& ch : g.channels) {
            if (matches(ch.name) || matches(g.name)) {
                QuickItem qi{};
                qi.kind = (ch.type == ChannelType::Voice) ? QuickItem::VoiceCh : QuickItem::TextCh;
                qi.title = (ch.type == ChannelType::Voice ? "[Voz] " : "# ") + ch.name;
                qi.subtitle = g.name;
                qi.guild_id = g.id;
                qi.channel_id = ch.id;
                items.push_back(std::move(qi));
            }
        }
    }
    if (!kSingleOfficialServerMode) {
        for (const auto& b : core_->Config().recent_servers) {
            if (matches(b.name) || matches(b.link)) {
                QuickItem qi{};
                qi.kind = QuickItem::SavedSrv;
                qi.title = b.name.empty() ? "Servidor salvo" : b.name;
                qi.subtitle = "Servidor salvo";
                qi.link = b.link;
                items.push_back(std::move(qi));
            }
        }
    }
    std::unordered_set<uint64_t> seen_aids;
    for (const PeerInfo* pp : MergeAccountPeers(snap.peers, snap.self_peer_id)) {
        const PeerInfo& p = *pp;
        if (p.account_id != 0) seen_aids.insert(p.account_id);
        if (matches(p.username) || matches(p.handle)) {
            QuickItem qi{};
            qi.kind = QuickItem::PeerItem;
            qi.title = p.username;
            qi.subtitle = p.handle.empty() ? "Online" : ("@" + p.handle + "  •  Online");
            qi.peer = p;
            qi.is_self = (p.id == snap.self_peer_id);
            items.push_back(std::move(qi));
        }
    }
    for (const auto& g : snap.guilds) {
        if (g.id != selected_guild_id_) continue;
        for (const auto& m : g.members) {
            if (m.account_id != 0 && seen_aids.count(m.account_id) != 0) continue;
            if (matches(m.username) || matches(m.handle)) {
                QuickItem qi{};
                qi.kind = QuickItem::PeerItem;
                qi.title = m.username;
                qi.subtitle = m.handle.empty() ? "Offline" : ("@" + m.handle + "  •  Offline");
                qi.peer.account_id = m.account_id;
                qi.peer.username = m.username;
                qi.peer.handle = m.handle;
                qi.peer.accent_color = m.accent_color;
                qi.peer.banner_color = m.banner_color;
                qi.peer.bio = m.bio;
                qi.peer.avatar_hash = m.avatar_hash;
                qi.peer.banner_hash = m.banner_hash;
                qi.peer.is_app_owner = m.is_app_owner;
                qi.peer.online = false;
                items.push_back(std::move(qi));
            }
        }
    }

    auto execute_item = [&](const QuickItem& it) {
        if (it.kind == QuickItem::TextCh) {
            selected_guild_id_ = it.guild_id;
            selected_text_channel_id_ = it.channel_id;
            viewing_friends_ = false;
            viewing_voice_stage_ = false;
            core_->SetLastSelectedGuild(it.guild_id);
            core_->RequestHistory(it.guild_id, it.channel_id);
        } else if (it.kind == QuickItem::VoiceCh) {
            selected_guild_id_ = it.guild_id;
            viewing_friends_ = false;
            viewing_voice_stage_ = true;
            core_->JoinVoiceChannel(it.guild_id, it.channel_id);
        } else if (it.kind == QuickItem::SavedSrv) {
            viewing_friends_ = false;
            viewing_voice_stage_ = false;
            core_->JoinByInviteLink(it.link);
        } else if (it.kind == QuickItem::PeerItem) {
            OpenProfilePopout(it.peer, it.is_self, ImVec2(vp->WorkPos.x + vp->WorkSize.x * 0.5f,
                                                          vp->WorkPos.y + vp->WorkSize.y * 0.35f), false);
        }
        ImGui::CloseCurrentPopup();
    };

    if (pressed_enter && !items.empty()) {
        execute_item(items[0]);
    }

    ImGui::BeginChild("##QSResults", ImVec2(0.0f, 0.0f), false);
    if (items.empty()) {
        ImGui::TextColored(ImGui::ColorConvertU32ToFloat4(kColTextMuted), "Nenhum resultado encontrado.");
    } else {
        const float aw = ImGui::GetContentRegionAvail().x;
        ImDrawList* rdl = ImGui::GetWindowDrawList();
        for (size_t i = 0; i < items.size() && i < 24; ++i) {
            const auto& it = items[i];
            ImGui::PushID(static_cast<int>(i));
            ImVec2 rp = ImGui::GetCursorScreenPos();
            ImVec2 rsz(aw, S(44.0f));
            if (ImGui::InvisibleButton("##qs_row", rsz)) {
                execute_item(it);
            }
            bool hov = ImGui::IsItemHovered();
            if (hov || i == 0) {
                if (hov) ImGui::SetMouseCursor(ImGuiMouseCursor_Hand);
                rdl->AddRectFilled(rp, ImVec2(rp.x + rsz.x, rp.y + rsz.y), hov ? kColActiveRow : kColHoverRow, S(7.0f));
            }
            if (font_semibold_) ImGui::PushFont(font_semibold_);
            std::string t = TruncateToWidth(it.title, rsz.x * 0.58f);
            rdl->AddText(ImVec2(rp.x + S(10.0f), rp.y + std::round((rsz.y - ImGui::GetTextLineHeight()) * 0.5f)),
                         kColTextPrimary, t.c_str());
            if (font_semibold_) ImGui::PopFont();

            if (font_small_) ImGui::PushFont(font_small_);
            std::string s = TruncateToWidth(it.subtitle, rsz.x * 0.36f);
            ImVec2 ss = ImGui::CalcTextSize(s.c_str());
            rdl->AddText(ImVec2(rp.x + rsz.x - ss.x - S(10.0f), rp.y + std::round((rsz.y - ss.y) * 0.5f)),
                         kColTextMuted, s.c_str());
            if (font_small_) ImGui::PopFont();
            ImGui::PopID();
        }
    }
    ImGui::EndChild();

    ImGui::EndPopup();
    ImGui::PopStyleVar(3);
    ImGui::PopStyleColor(2);
}

// ===================== Câmera na call =====================

void AppUI::ToggleCamera(const ClientSnapshot& snap) {
    if (snap.local_camera_on) {
        core_->StopCamera();
        return;
    }
    if (snap.active_voice_channel_id == 0) {
        ShowToast("Entre em um canal de voz para ligar a câmera.", ToastKind::Info);
        return;
    }
    camera_test_open_ = false; // ligar na call fecha o teste das configurações
    if (core_->StartCamera()) viewing_voice_stage_ = true;
}

void AppUI::ReleaseCameraTextures() {
    cam_renderers_.clear();
    cam_frames_scratch_.clear();
    camera_focus_active_ = false;
}

void AppUI::UpdateCameraTextures(const ClientSnapshot& snap, bool grid_visible) {
    const bool want = grid_visible || camera_test_open_;
    const bool got = core_->ConsumeCameraFrames(cam_frames_scratch_);
    if (!want) {
        // Ninguém olhando: nenhuma textura de câmera fica na placa de vídeo
        if (!cam_renderers_.empty() || !cam_frames_scratch_.empty()) ReleaseCameraTextures();
        return;
    }
    if (got && device_ && ctx_) {
        for (auto& [key, f] : cam_frames_scratch_) {
            if (f.width == 0 || f.height == 0 || f.y_plane.empty() || f.uv_plane.empty()) continue;
            auto& r = cam_renderers_[key];
            if (!r) {
                r = std::make_unique<GpuNv12Renderer>();
                if (!r->Init(device_, ctx_)) {
                    cam_renderers_.erase(key);
                    continue;
                }
            }
            r->UploadAndConvert(f.y_plane.data(), f.y_stride, f.uv_plane.data(), f.uv_stride, f.width, f.height);
        }
    }
    cam_frames_scratch_.clear();

    // Solta a textura de quem desligou a câmera ou saiu do canal
    for (auto it = cam_renderers_.begin(); it != cam_renderers_.end(); ) {
        bool keep = false;
        if (it->first == ClientCore::kLocalCameraKey) {
            keep = snap.local_camera_on || camera_test_open_;
        } else {
            for (const auto& p : snap.peers) {
                if (p.id == it->first) {
                    keep = p.camera_on && p.voice_channel_id == snap.active_voice_channel_id &&
                           snap.active_voice_channel_id != 0;
                    break;
                }
            }
        }
        if (keep) ++it;
        else it = cam_renderers_.erase(it);
    }
    if (camera_focus_active_ && !cam_renderers_.count(camera_focus_key_)) camera_focus_active_ = false;
}

ID3D11ShaderResourceView* AppUI::CameraSrv(uint32_t key, float& out_aspect) const {
    auto it = cam_renderers_.find(key);
    if (it == cam_renderers_.end() || !it->second) return nullptr;
    const GpuNv12Renderer& r = *it->second;
    if (!r.BgraSrv() || r.Width() == 0 || r.Height() == 0) return nullptr;
    out_aspect = static_cast<float>(r.Width()) / static_cast<float>(r.Height());
    return r.BgraSrv();
}

bool AppUI::RenderCameraFocus(const ClientSnapshot& snap) {
    float aspect = 0.0f;
    ID3D11ShaderResourceView* srv = CameraSrv(camera_focus_key_, aspect);
    if (!srv || aspect <= 0.0f) {
        camera_focus_active_ = false;
        return false;
    }
    const bool is_self = (camera_focus_key_ == ClientCore::kLocalCameraKey);
    // Antes começava em "Você" para todo mundo: câmera de alguém sem nome (ou ainda fora da lista) aparecia como sua
    std::string name = is_self ? "Você" : "Participante";
    if (!is_self) {
        for (const auto& p : snap.peers) {
            if (p.id == camera_focus_key_) {
                if (!p.username.empty()) name = p.username;
                break;
            }
        }
    }

    const ImVec2 wp = ImGui::GetWindowPos();
    const ImVec2 ws = ImGui::GetWindowSize();
    const float pad = S(18.0f);
    const float avail_w = ws.x - pad * 2.0f;
    const float avail_h = ws.y - pad * 2.0f;
    if (avail_w < S(60.0f) || avail_h < S(60.0f)) return false;
    float dw = avail_w;
    float dh = dw / aspect;
    if (dh > avail_h) { dh = avail_h; dw = dh * aspect; }
    const ImVec2 p0(std::round(wp.x + (ws.x - dw) * 0.5f), std::round(wp.y + (ws.y - dh) * 0.5f));
    const ImVec2 p1(p0.x + dw, p0.y + dh);

    ImGui::SetCursorScreenPos(p0);
    const bool clicked = ImGui::InvisibleButton("##cam_focus", ImVec2(dw, dh));
    if (ImGui::IsItemHovered()) {
        ImGui::SetMouseCursor(ImGuiMouseCursor_Hand);
        icons::ShowItemTooltip("Voltar para a grade", "Clique ou aperte Esc");
    }
    ImDrawList* dl = ImGui::GetWindowDrawList();
    ImVec2 uv0(0.0f, 0.0f), uv1(1.0f, 1.0f);
    if (is_self) std::swap(uv0.x, uv1.x);
    dl->AddImageRounded(reinterpret_cast<ImTextureID>(srv), p0, p1, uv0, uv1, IM_COL32(255, 255, 255, 255), S(14.0f));
    dl->AddRect(p0, p1, kColBorderElev, S(14.0f), 0, 1.0f);

    if (font_semibold_) ImGui::PushFont(font_semibold_);
    name = TruncateToWidth(name, std::max(S(40.0f), dw - S(48.0f))); // nome comprido não passa da borda do vídeo
    const ImVec2 ns = ImGui::CalcTextSize(name.c_str());
    const ImVec2 n0(p0.x + S(14.0f), p1.y - ns.y - S(24.0f));
    const ImVec2 n1(n0.x + ns.x + S(20.0f), n0.y + ns.y + S(10.0f));
    dl->AddRectFilled(n0, n1, WithAlpha(kColRailBg, 226), S(8.0f));
    dl->AddText(ImVec2(n0.x + S(10.0f), n0.y + S(5.0f)), kColTextPrimary, name.c_str());
    if (font_semibold_) ImGui::PopFont();

    if (clicked || (ImGui::IsKeyPressed(ImGuiKey_Escape, false) && !ImGui::IsPopupOpen("", ImGuiPopupFlags_AnyPopupId))) {
        camera_focus_active_ = false;
    }
    return true;
}

void AppUI::RenderCameraSettings(const ClientSnapshot& snap) {
    auto& cc = core_->Config().camera;
    if (!cam_devices_loaded_) {
        cam_devices_ = ClientCore::EnumerateCameras();
        cam_devices_loaded_ = true;
    }
    bool restart = false;

    if (font_small_) ImGui::PushFont(font_small_);
    ImGui::TextColored(ImGui::ColorConvertU32ToFloat4(kColTextMuted), "CÂMERA");
    if (font_small_) ImGui::PopFont();
    std::string cur = cc.device_id.empty() ? std::string("Padrão (primeira câmera)")
                                            : (cc.device_name.empty() ? std::string("Câmera salva") : cc.device_name);
    for (const auto& d : cam_devices_) {
        if (d.id == cc.device_id) { cur = d.name; break; }
    }
    if (cam_devices_.empty()) cur = "Nenhuma câmera encontrada";
    ImGui::SetNextItemWidth(ImGui::GetContentRegionAvail().x - S(150.0f));
    if (ImGui::BeginCombo("##cam_dev", cur.c_str())) {
        if (ImGui::Selectable("Padrão (primeira câmera)", cc.device_id.empty())) {
            cc.device_id.clear();
            cc.device_name.clear();
            restart = true;
        }
        for (size_t i = 0; i < cam_devices_.size(); ++i) {
            const auto& d = cam_devices_[i];
            ImGui::PushID(static_cast<int>(i));
            if (ImGui::Selectable(d.name.c_str(), d.id == cc.device_id)) {
                cc.device_id = d.id;
                cc.device_name = d.name;
                restart = true;
            }
            ImGui::PopID();
        }
        ImGui::EndCombo();
    }
    ImGui::SameLine(0.0f, S(8.0f));
    if (ImGui::Button("Procurar de novo##cam_rescan", ImVec2(S(142.0f), 0.0f))) {
        cam_devices_loaded_ = false;
    }

    ImGui::Dummy(ImVec2(0, S(4.0f)));
    if (font_small_) ImGui::PushFont(font_small_);
    ImGui::TextColored(ImGui::ColorConvertU32ToFloat4(kColTextMuted), "QUALIDADE");
    if (font_small_) ImGui::PopFont();
    static const char* kPresetLabels[] = { "480p (mais leve)", "720p (padrão)", "1080p (mais nítido)" };
    const int cur_preset = std::clamp(cc.preset, 0, 2);
    ImGui::SetNextItemWidth(S(220.0f));
    if (ImGui::BeginCombo("##cam_preset", kPresetLabels[cur_preset])) {
        for (int i = 0; i < 3; ++i) {
            if (ImGui::Selectable(kPresetLabels[i], i == cur_preset) && i != cur_preset) {
                cc.preset = i;
                restart = true;
            }
        }
        ImGui::EndCombo();
    }
    ImGui::SameLine(0.0f, S(8.0f));
    ImGui::SetNextItemWidth(S(140.0f));
    const bool fps15 = (cc.fps <= 15u);
    if (ImGui::BeginCombo("##cam_fps", fps15 ? "15 fps" : "30 fps")) {
        if (ImGui::Selectable("15 fps", fps15) && !fps15) { cc.fps = 15; restart = true; }
        if (ImGui::Selectable("30 fps", !fps15) && fps15) { cc.fps = 30; restart = true; }
        ImGui::EndCombo();
    }

    // Prévia (espelhada, como num espelho)
    ImGui::Dummy(ImVec2(0, S(8.0f)));
    const float aw = ImGui::GetContentRegionAvail().x;
    const float ph = std::min(aw * 9.0f / 16.0f, S(300.0f));
    const float pw = ph * 16.0f / 9.0f;
    const ImVec2 p0 = ImGui::GetCursorScreenPos();
    const ImVec2 p1(p0.x + pw, p0.y + ph);
    ImDrawList* dl = ImGui::GetWindowDrawList();
    dl->AddRectFilled(p0, p1, kColStageBg, S(10.0f));
    dl->AddRect(p0, p1, kColBorderPane, S(10.0f), 0, 1.0f);
    const CameraStatus st = core_->GetCameraStatus();
    float aspect = 0.0f;
    ID3D11ShaderResourceView* srv = CameraSrv(ClientCore::kLocalCameraKey, aspect);
    if (srv && aspect > 0.0f) {
        float dw = pw, dh = pw / aspect;
        if (dh > ph) { dh = ph; dw = ph * aspect; }
        const ImVec2 i0(std::round(p0.x + (pw - dw) * 0.5f), std::round(p0.y + (ph - dh) * 0.5f));
        dl->AddImageRounded(reinterpret_cast<ImTextureID>(srv), i0, ImVec2(i0.x + dw, i0.y + dh),
                            ImVec2(1.0f, 0.0f), ImVec2(0.0f, 1.0f), IM_COL32(255, 255, 255, 255), S(10.0f));
    } else {
        const char* msg = (camera_test_open_ || st.on) ? "Abrindo a câmera..." : "Prévia desligada";
        if (!st.error.empty() && !st.capturing) msg = "Não deu para abrir a câmera";
        const ImVec2 ts = ImGui::CalcTextSize(msg);
        dl->AddText(ImVec2(p0.x + (pw - ts.x) * 0.5f, p0.y + (ph - ts.y) * 0.5f), kColTextMuted, msg);
    }
    ImGui::Dummy(ImVec2(pw, ph));

    ImGui::Dummy(ImVec2(0, S(6.0f)));
    if (snap.local_camera_on) {
        ImGui::TextColored(ImGui::ColorConvertU32ToFloat4(kColGreen), "A câmera está ligada na call.");
    } else if (camera_test_open_) {
        PushDangerBtnStyle();
        if (ImGui::Button("Parar teste##cam_test", ImVec2(S(160.0f), S(34.0f)))) {
            core_->StopCameraTest();
            camera_test_open_ = false;
        }
        PopDangerBtnStyle();
    } else {
        PushPrimaryBtnStyle();
        if (ImGui::Button("Testar câmera##cam_test", ImVec2(S(160.0f), S(34.0f)))) {
            core_->StartCameraTest();
            camera_test_open_ = true;
        }
        PopPrimaryBtnStyle();
    }
    if (ImGui::IsItemHovered()) ImGui::SetMouseCursor(ImGuiMouseCursor_Hand);

    if (font_small_) ImGui::PushFont(font_small_);
    if (st.capturing) {
        char line[256];
        std::snprintf(line, sizeof(line), "%s  ·  câmera manda %s  ·  sai %ux%u a %u fps",
                      st.device_name.c_str(), st.input_format.c_str(), st.width, st.height, st.fps);
        ImGui::TextColored(ImGui::ColorConvertU32ToFloat4(kColTextSecondary), "%s", line);
        if (st.on) {
            std::snprintf(line, sizeof(line), "%u vendo  ·  %u kbps  ·  %s", st.viewers, st.bitrate_kbps,
                          st.encoder_name.empty() ? "encoder em espera (ninguém vendo)" : st.encoder_name.c_str());
            ImGui::TextColored(ImGui::ColorConvertU32ToFloat4(kColTextMuted), "%s", line);
        }
    } else if (!st.error.empty()) {
        ImGui::PushTextWrapPos(0.0f);
        ImGui::TextColored(ImGui::ColorConvertU32ToFloat4(kColRed), "%s", st.error.c_str());
        ImGui::PopTextWrapPos();
    }
    ImGui::Dummy(ImVec2(0, S(4.0f)));
    ImGui::PushTextWrapPos(0.0f);
    ImGui::TextColored(ImGui::ColorConvertU32ToFloat4(kColTextMuted), "%s",
                       "A câmera liga dentro da call, no botão de câmera ao lado do microfone. Quem está na call vê a "
                       "sua câmera na tela da call; clicar numa câmera amplia. Com a câmera desligada nada fica rodando.");
    ImGui::PopTextWrapPos();
    if (font_small_) ImGui::PopFont();

    if (restart) {
        core_->SaveConfig();
        if (snap.local_camera_on) {
            core_->StopCamera();
            core_->StartCamera();
        } else if (camera_test_open_) {
            core_->StopCameraTest();
            core_->StartCameraTest();
        }
    }
}

} // namespace velox
