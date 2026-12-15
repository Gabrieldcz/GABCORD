#pragma once

#include <imgui.h>
#include <algorithm>
#include <cfloat>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <functional>
#include <string>

namespace velox::icons {

namespace detail {
constexpr float kPi = 3.14159265358979323846f;

inline ImU32& SlashCutoutBg() {
    static ImU32 c = IM_COL32(20, 24, 34, 235);
    return c;
}

inline ImU32& HoverBorderCol() {
    static ImU32 c = IM_COL32(90, 102, 134, 85);
    return c;
}

inline void DrawSlashCutout(ImDrawList* dl, ImVec2 a, ImVec2 b, float t, ImU32 slash_col) {
    // Recorte escuro que segue o tema logo atrás da barra, para os ícones de mutado/ensurdecido aparecerem nítidos em qualquer superfície
    dl->AddLine(a, b, SlashCutoutBg(), t * 2.15f);
    dl->AddLine(a, b, slash_col, t * 1.18f);
}
} // namespace detail

inline void DrawHash(ImDrawList* dl, ImVec2 c, float s, ImU32 col) {
    float r = s * 0.42f;
    float t = std::max(1.7f, s * 0.125f);
    float d = r * 0.43f;
    float skew = r * 0.16f;
    dl->AddLine(ImVec2(c.x - d + skew, c.y - r), ImVec2(c.x - d - skew, c.y + r), col, t);
    dl->AddLine(ImVec2(c.x + d + skew, c.y - r), ImVec2(c.x + d - skew, c.y + r), col, t);
    dl->AddLine(ImVec2(c.x - r, c.y - d), ImVec2(c.x + r, c.y - d), col, t);
    dl->AddLine(ImVec2(c.x - r, c.y + d), ImVec2(c.x + r, c.y + d), col, t);
}

inline void DrawSpeaker(ImDrawList* dl, ImVec2 c, float s, ImU32 col, bool muted = false) {
    float r = s * 0.45f;
    // Corpo traseiro arredondado + cone acústico limpo
    dl->AddRectFilled(ImVec2(c.x - r * 0.92f, c.y - r * 0.34f),
                      ImVec2(c.x - r * 0.36f, c.y + r * 0.34f), col, std::max(1.5f, r * 0.18f));
    ImVec2 cone[4] = {
        {c.x - r * 0.50f, c.y - r * 0.34f},
        {c.x + r * 0.08f, c.y - r * 0.78f},
        {c.x + r * 0.08f, c.y + r * 0.78f},
        {c.x - r * 0.50f, c.y + r * 0.34f}
    };
    dl->AddConvexPolyFilled(cone, 4, col);
    float t = std::max(1.6f, s * 0.115f);
    dl->PathClear();
    dl->PathArcTo(ImVec2(c.x + r * 0.14f, c.y), r * 0.44f, -0.76f, 0.76f, 16);
    dl->PathStroke(col, 0, t);
    dl->PathClear();
    dl->PathArcTo(ImVec2(c.x + r * 0.14f, c.y), r * 0.78f, -0.82f, 0.82f, 18);
    dl->PathStroke(col, 0, t);
    if (muted) {
        detail::DrawSlashCutout(dl,
                                ImVec2(c.x - r * 0.95f, c.y - r * 0.90f),
                                ImVec2(c.x + r * 0.95f, c.y + r * 0.90f),
                                t, IM_COL32(242, 63, 66, 255));
    }
}

inline void DrawMic(ImDrawList* dl, ImVec2 c, float s, ImU32 col, bool muted) {
    // Microfone condensador de estúdio preciso estilo Discord/Lucide
    float r = s * 0.47f;
    float t = std::max(1.75f, s * 0.118f);

    // 1. Cápsula em pílula completa e equilibrada
    float cap_w = r * 0.35f;
    dl->AddRectFilled(ImVec2(c.x - cap_w, c.y - r * 0.90f),
                      ImVec2(c.x + cap_w, c.y + r * 0.14f), col, cap_w);

    // 2. Suporte suave em U com braços laterais verticais emendando sem costura no semicírculo
    float cr = r * 0.61f;
    float arc_cy = c.y + r * 0.02f;
    dl->PathClear();
    dl->PathLineTo(ImVec2(c.x + cr, c.y - r * 0.16f));
    dl->PathArcTo(ImVec2(c.x, arc_cy), cr, 0.0f, detail::kPi, 22);
    dl->PathLineTo(ImVec2(c.x - cr, c.y - r * 0.16f));
    dl->PathStroke(col, 0, t);

    // 3. Haste firme do pedestal + base em pílula bem arredondada
    dl->AddLine(ImVec2(c.x, arc_cy + cr - t * 0.25f), ImVec2(c.x, c.y + r * 0.90f), col, t);
    float base_half_h = t * 0.50f;
    dl->AddRectFilled(ImVec2(c.x - r * 0.42f, c.y + r * 0.90f - base_half_h),
                      ImVec2(c.x + r * 0.42f, c.y + r * 0.90f + base_half_h), col, base_half_h);

    if (muted) {
        detail::DrawSlashCutout(dl,
                                ImVec2(c.x - r * 0.84f, c.y - r * 0.82f),
                                ImVec2(c.x + r * 0.84f, c.y + r * 0.84f),
                                t, IM_COL32(242, 63, 66, 255));
    }
}

inline void DrawHeadphones(ImDrawList* dl, ImVec2 c, float s, ImU32 col, bool deafened) {
    // Headset de estúdio over-ear elegante com junção sem emenda entre o arco e as conchas
    float r = s * 0.47f;
    float t = std::max(1.85f, s * 0.125f);
    float band_r = r * 0.78f;
    float band_cy = c.y + r * 0.08f;

    // 1. Arco contínuo descendo até os suportes externos das conchas
    dl->PathClear();
    dl->PathLineTo(ImVec2(c.x - band_r, c.y + r * 0.42f));
    dl->PathArcTo(ImVec2(c.x, band_cy), band_r, detail::kPi, detail::kPi * 2.0f, 26);
    dl->PathLineTo(ImVec2(c.x + band_r, c.y + r * 0.42f));
    dl->PathStroke(col, 0, t);

    // 2. Almofadas over-ear contornadas (alinhadas com o trilho externo do arco, com espuma interna arredondada e macia)
    float cup_top = c.y + r * 0.08f;
    float cup_bot = c.y + r * 0.84f;
    float cup_round = std::max(2.6f, r * 0.24f);
    dl->AddRectFilled(ImVec2(c.x - r * 0.88f, cup_top),
                      ImVec2(c.x - r * 0.42f, cup_bot), col, cup_round);
    dl->AddRectFilled(ImVec2(c.x + r * 0.42f, cup_top),
                      ImVec2(c.x + r * 0.88f, cup_bot), col, cup_round);

    if (deafened) {
        detail::DrawSlashCutout(dl,
                                ImVec2(c.x - r * 0.86f, c.y - r * 0.80f),
                                ImVec2(c.x + r * 0.86f, c.y + r * 0.84f),
                                t, IM_COL32(242, 63, 66, 255));
    }
}

inline void DrawGear(ImDrawList* dl, ImVec2 c, float s, ImU32 col) {
    // Engrenagem sólida de precisão autêntica de 8 dentes com furo central transparente
    float r = s * 0.47f;
    float mid_r = r * 0.54f;
    float ring_thick = r * 0.34f; // externo = 0.71r, furo interno = 0.37r
    dl->AddCircle(c, mid_r, col, 32, ring_thick);

    const float r_in = r * 0.62f;
    const float r_out = r * 0.96f;
    const float half_base = 0.21f;
    const float half_tip = 0.135f;
    for (int i = 0; i < 8; ++i) {
        float a = static_cast<float>(i) * (detail::kPi * 0.25f);
        ImVec2 tooth[4] = {
            {c.x + std::cos(a - half_base) * r_in,  c.y + std::sin(a - half_base) * r_in},
            {c.x + std::cos(a - half_tip)  * r_out, c.y + std::sin(a - half_tip)  * r_out},
            {c.x + std::cos(a + half_tip)  * r_out, c.y + std::sin(a + half_tip)  * r_out},
            {c.x + std::cos(a + half_base) * r_in,  c.y + std::sin(a + half_base) * r_in}
        };
        dl->AddConvexPolyFilled(tooth, 4, col);
    }
}

inline void DrawScreenShare(ImDrawList* dl, ImVec2 c, float s, ImU32 col) {
    float r = s * 0.47f;
    float t = std::max(1.7f, s * 0.115f);
    // Moldura de tela widescreen elegante
    dl->AddRect(ImVec2(c.x - r * 0.92f, c.y - r * 0.74f),
                ImVec2(c.x + r * 0.92f, c.y + r * 0.42f), col, std::max(2.8f, r * 0.22f), 0, t);
    // Pescoço firme + pé de base arredondado
    dl->AddLine(ImVec2(c.x, c.y + r * 0.42f), ImVec2(c.x, c.y + r * 0.80f), col, t * 1.1f);
    float foot_hh = t * 0.52f;
    dl->AddRectFilled(ImVec2(c.x - r * 0.48f, c.y + r * 0.80f - foot_hh),
                      ImVec2(c.x + r * 0.48f, c.y + r * 0.80f + foot_hh), col, foot_hh);
    // Seta de transmissão em negrito centralizada dentro do monitor
    dl->AddLine(ImVec2(c.x, c.y + r * 0.18f), ImVec2(c.x, c.y - r * 0.40f), col, t * 1.05f);
    ImVec2 chev[3] = {
        {c.x - r * 0.30f, c.y - r * 0.14f},
        {c.x,             c.y - r * 0.44f},
        {c.x + r * 0.30f, c.y - r * 0.14f}
    };
    dl->AddPolyline(chev, 3, col, 0, t * 1.05f);
}

inline void DrawCamera(ImDrawList* dl, ImVec2 c, float s, ImU32 col, bool off = false) {
    // Filmadora: corpo arredondado + lente em trapézio à direita (estilo do botão de vídeo do Discord)
    float r = s * 0.47f;
    float t = std::max(1.7f, s * 0.115f);
    const float bx0 = c.x - r * 0.95f, bx1 = c.x + r * 0.30f;
    const float by0 = c.y - r * 0.55f, by1 = c.y + r * 0.55f;
    dl->AddRectFilled(ImVec2(bx0, by0), ImVec2(bx1, by1), col, std::max(2.5f, r * 0.24f));
    ImVec2 lens[4] = {
        {bx1 + r * 0.10f, c.y - r * 0.16f},
        {c.x + r * 0.95f, c.y - r * 0.50f},
        {c.x + r * 0.95f, c.y + r * 0.50f},
        {bx1 + r * 0.10f, c.y + r * 0.16f}
    };
    dl->AddConvexPolyFilled(lens, 4, col);
    if (off) {
        detail::DrawSlashCutout(dl,
                                ImVec2(c.x - r * 0.88f, c.y - r * 0.86f),
                                ImVec2(c.x + r * 0.88f, c.y + r * 0.86f),
                                t, IM_COL32(242, 63, 66, 255));
    }
}

inline void DrawHangup(ImDrawList* dl, ImVec2 c, float s, ImU32 col) {
    // Fone de telefone clássico curvado para baixo com pontas arredondadas de ouvido/boca
    float r = s * 0.48f;
    float t = std::max(2.6f, s * 0.185f);
    dl->PathClear();
    dl->PathArcTo(ImVec2(c.x, c.y + r * 0.78f), r * 1.06f, 3.82f, 5.60f, 22);
    dl->PathStroke(col, 0, t);
    // Pontas inclinadas e arredondadas nas duas extremidades do fone
    dl->AddRectFilled(ImVec2(c.x - r * 0.94f, c.y - r * 0.04f),
                      ImVec2(c.x - r * 0.46f, c.y + r * 0.36f), col, r * 0.18f);
    dl->AddRectFilled(ImVec2(c.x + r * 0.46f, c.y - r * 0.04f),
                      ImVec2(c.x + r * 0.94f, c.y + r * 0.36f), col, r * 0.18f);
}

inline void DrawUsers(ImDrawList* dl, ImVec2 c, float s, ImU32 col) {
    float r = s * 0.46f;
    // Silhueta principal (cabeça nítida + ombros largos arredondados)
    dl->AddCircleFilled(ImVec2(c.x - r * 0.24f, c.y - r * 0.38f), r * 0.33f, col, 22);
    dl->AddRectFilled(ImVec2(c.x - r * 0.88f, c.y + r * 0.10f),
                      ImVec2(c.x + r * 0.40f, c.y + r * 0.80f),
                      col, r * 0.38f, ImDrawFlags_RoundCornersTop);
    // Silhueta secundária deslocada para a direita
    dl->AddCircleFilled(ImVec2(c.x + r * 0.50f, c.y - r * 0.28f), r * 0.25f, col, 18);
    dl->AddRectFilled(ImVec2(c.x + r * 0.36f, c.y + r * 0.16f),
                      ImVec2(c.x + r * 0.95f, c.y + r * 0.76f),
                      col, r * 0.30f, ImDrawFlags_RoundCornersTopRight);
}

inline void DrawLink(ImDrawList* dl, ImVec2 c, float s, ImU32 col) {
    // Elo de corrente entrelaçado nítido na diagonal de 45 graus
    float r = s * 0.45f;
    float t = std::max(1.7f, s * 0.128f);
    const float kCos = 0.70710678f;
    auto rot = [&](float x, float y) -> ImVec2 {
        return ImVec2(c.x + (x - y) * kCos, c.y + (x + y) * kCos);
    };
    auto draw_capsule = [&](float cx, float half_len, float half_w) {
        ImVec2 a1 = rot(cx - half_len, -half_w);
        ImVec2 a2 = rot(cx + half_len, -half_w);
        ImVec2 b1 = rot(cx - half_len, +half_w);
        ImVec2 b2 = rot(cx + half_len, +half_w);
        dl->AddLine(a1, a2, col, t);
        dl->AddLine(b1, b2, col, t);
        ImVec2 lc = rot(cx - half_len, 0.0f);
        ImVec2 rc = rot(cx + half_len, 0.0f);
        dl->PathClear();
        dl->PathArcTo(lc, half_w, 2.35619f, 5.49779f, 14);
        dl->PathStroke(col, 0, t);
        dl->PathClear();
        dl->PathArcTo(rc, half_w, -0.78540f, 2.35619f, 14);
        dl->PathStroke(col, 0, t);
    };
    draw_capsule(-r * 0.30f, r * 0.24f, r * 0.28f);
    draw_capsule(+r * 0.30f, r * 0.24f, r * 0.28f);
}

inline void DrawSearch(ImDrawList* dl, ImVec2 c, float s, ImU32 col) {
    float r = s * 0.45f;
    float t = std::max(1.7f, s * 0.125f);
    ImVec2 lc(c.x - r * 0.14f, c.y - r * 0.14f);
    float lr = r * 0.56f;
    dl->AddCircle(lc, lr, col, 24, t);
    dl->AddLine(ImVec2(lc.x + lr * 0.72f, lc.y + lr * 0.72f),
                ImVec2(c.x + r * 0.86f, c.y + r * 0.86f), col, t * 1.18f);
}

inline void DrawPin(ImDrawList* dl, ImVec2 c, float s, ImU32 col) {
    // Alfinete de tachinha elegante a 45 graus estilo Discord
    float r = s * 0.46f;
    float t = std::max(1.6f, s * 0.12f);
    const float kCos = 0.70710678f;
    auto rot = [&](float x, float y) -> ImVec2 {
        return ImVec2(c.x + (x - y) * kCos, c.y + (x + y) * kCos);
    };
    // Cabeça do alfinete + corpo + colar largo
    ImVec2 body[4] = {
        rot(-r * 0.34f, -r * 0.82f),
        rot(+r * 0.34f, -r * 0.82f),
        rot(+r * 0.28f, -r * 0.08f),
        rot(-r * 0.28f, -r * 0.08f)
    };
    dl->AddConvexPolyFilled(body, 4, col);
    ImVec2 cap[4] = {
        rot(-r * 0.48f, -r * 0.90f),
        rot(+r * 0.48f, -r * 0.90f),
        rot(+r * 0.48f, -r * 0.64f),
        rot(-r * 0.48f, -r * 0.64f)
    };
    dl->AddConvexPolyFilled(cap, 4, col);
    ImVec2 collar[4] = {
        rot(-r * 0.56f, -r * 0.14f),
        rot(+r * 0.56f, -r * 0.14f),
        rot(+r * 0.56f, +r * 0.14f),
        rot(-r * 0.56f, +r * 0.14f)
    };
    dl->AddConvexPolyFilled(collar, 4, col);
    // Ponta da agulha
    dl->AddLine(rot(0.0f, +r * 0.12f), rot(0.0f, +r * 0.90f), col, t);
}

inline void DrawChevron(ImDrawList* dl, ImVec2 c, float s, ImU32 col, bool expanded) {
    float r = s * 0.34f;
    float t = std::max(1.6f, s * 0.14f);
    if (expanded) {
        ImVec2 pts[3] = {
            {c.x - r, c.y - r * 0.42f},
            {c.x,     c.y + r * 0.58f},
            {c.x + r, c.y - r * 0.42f}
        };
        dl->AddPolyline(pts, 3, col, 0, t);
    } else {
        ImVec2 pts[3] = {
            {c.x - r * 0.42f, c.y - r},
            {c.x + r * 0.58f, c.y},
            {c.x - r * 0.42f, c.y + r}
        };
        dl->AddPolyline(pts, 3, col, 0, t);
    }
}

inline void DrawReply(ImDrawList* dl, ImVec2 c, float s, ImU32 col) {
    // Seta de resposta curvada para trás, nítida
    float r = s * 0.45f;
    float t = std::max(1.6f, s * 0.125f);
    // Ponta da seta apontando para a esquerda
    ImVec2 head[3] = {
        {c.x - r * 0.18f, c.y - r * 0.68f},
        {c.x - r * 0.78f, c.y - r * 0.16f},
        {c.x - r * 0.18f, c.y + r * 0.36f}
    };
    dl->AddPolyline(head, 3, col, 0, t);
    // Haste curvando suavemente para baixo e para a direita
    dl->PathClear();
    dl->PathLineTo(ImVec2(c.x - r * 0.70f, c.y - r * 0.16f));
    dl->PathLineTo(ImVec2(c.x + r * 0.14f, c.y - r * 0.16f));
    dl->PathArcTo(ImVec2(c.x + r * 0.14f, c.y + r * 0.48f), r * 0.64f, -detail::kPi * 0.5f, 0.18f, 12);
    dl->PathStroke(col, 0, t);
}

inline void DrawEdit(ImDrawList* dl, ImVec2 c, float s, ImU32 col) {
    // Ícone de lápis nítido a 45 graus
    float r = s * 0.45f;
    const float kCos = 0.70710678f;
    auto rot = [&](float x, float y) -> ImVec2 {
        return ImVec2(c.x + (x - y) * kCos, c.y + (x + y) * kCos);
    };
    ImVec2 shaft[4] = {
        rot(-r * 0.24f, -r * 0.82f),
        rot(+r * 0.24f, -r * 0.82f),
        rot(+r * 0.24f, +r * 0.46f),
        rot(-r * 0.24f, +r * 0.46f)
    };
    dl->AddConvexPolyFilled(shaft, 4, col);
    dl->AddTriangleFilled(rot(-r * 0.24f, +r * 0.54f),
                          rot(+r * 0.24f, +r * 0.54f),
                          rot(0.0f, +r * 0.96f), col);
}

inline void DrawVoiceWave(ImDrawList* dl, ImVec2 c, float s, ImU32 col, uint32_t now_ms, uint32_t seed = 0) {
    // Equalizador de voz ao vivo suave de 3 barras (só anima enquanto fala!)
    const float bw = std::max(2.0f, s * 0.20f);
    const float gap = std::max(1.5f, s * 0.14f);
    const float total_w = bw * 3.0f + gap * 2.0f;
    const float x0 = c.x - total_w * 0.5f;
    const float t = static_cast<float>(now_ms % 6000u) * 0.011f + static_cast<float>(seed % 17u) * 0.7f;
    const float h_fracs[3] = {
        0.38f + 0.52f * std::fabs(std::sin(t * 1.15f + 0.3f)),
        0.48f + 0.50f * std::fabs(std::sin(t * 1.55f + 1.8f)),
        0.35f + 0.50f * std::fabs(std::sin(t * 1.25f + 3.1f))
    };
    for (int i = 0; i < 3; ++i) {
        float hh = std::max(bw, s * h_fracs[i]) * 0.5f;
        float x = x0 + static_cast<float>(i) * (bw + gap);
        dl->AddRectFilled(ImVec2(x, c.y - hh), ImVec2(x + bw, c.y + hh), col, bw * 0.5f);
    }
}

inline void DrawPlus(ImDrawList* dl, ImVec2 c, float s, ImU32 col) {
    float r = s * 0.40f;
    float t = std::max(1.9f, s * 0.14f);
    float hh = t * 0.5f;
    dl->AddRectFilled(ImVec2(c.x - r, c.y - hh), ImVec2(c.x + r, c.y + hh), col, hh);
    dl->AddRectFilled(ImVec2(c.x - hh, c.y - r), ImVec2(c.x + hh, c.y + r), col, hh);
}

inline void DrawCloseX(ImDrawList* dl, ImVec2 c, float s, ImU32 col) {
    float r = s * 0.36f;
    float t = std::max(1.75f, s * 0.135f);
    dl->AddLine(ImVec2(c.x - r, c.y - r), ImVec2(c.x + r, c.y + r), col, t);
    dl->AddLine(ImVec2(c.x + r, c.y - r), ImVec2(c.x - r, c.y + r), col, t);
}

inline void DrawSignal(ImDrawList* dl, ImVec2 c, float s, uint32_t rtt_ms) {
    ImU32 col = (rtt_ms < 50) ? IM_COL32(35, 165, 90, 255)
              : (rtt_ms < 110) ? IM_COL32(240, 178, 50, 255)
                               : IM_COL32(242, 63, 66, 255);
    ImU32 dim = IM_COL32(66, 74, 92, 255);
    float bw = s * 0.19f;
    float gap = s * 0.11f;
    float base_y = c.y + s * 0.38f;
    float x0 = c.x - bw * 1.5f - gap;
    int active_bars = (rtt_ms < 50) ? 3 : (rtt_ms < 110 ? 2 : 1);
    float heights[3] = { s * 0.30f, s * 0.54f, s * 0.78f };
    for (int i = 0; i < 3; ++i) {
        float x = x0 + static_cast<float>(i) * (bw + gap);
        dl->AddRectFilled(ImVec2(x, base_y - heights[i]), ImVec2(x + bw, base_y),
                          (i < active_bars) ? col : dim, 1.5f);
    }
}

inline void DrawFullscreen(ImDrawList* dl, ImVec2 c, float s, ImU32 col) {
    float r = s * 0.42f;
    float k = r * 0.55f;
    float t = std::max(1.7f, s * 0.125f);
    dl->AddLine(ImVec2(c.x - r, c.y - r), ImVec2(c.x - r + k, c.y - r), col, t);
    dl->AddLine(ImVec2(c.x - r, c.y - r), ImVec2(c.x - r, c.y - r + k), col, t);
    dl->AddLine(ImVec2(c.x + r, c.y - r), ImVec2(c.x + r - k, c.y - r), col, t);
    dl->AddLine(ImVec2(c.x + r, c.y - r), ImVec2(c.x + r, c.y - r + k), col, t);
    dl->AddLine(ImVec2(c.x - r, c.y + r), ImVec2(c.x - r + k, c.y + r), col, t);
    dl->AddLine(ImVec2(c.x - r, c.y + r), ImVec2(c.x - r, c.y + r - k), col, t);
    dl->AddLine(ImVec2(c.x + r, c.y + r), ImVec2(c.x + r - k, c.y + r), col, t);
    dl->AddLine(ImVec2(c.x + r, c.y + r), ImVec2(c.x + r, c.y + r - k), col, t);
}

inline void DrawSend(ImDrawList* dl, ImVec2 c, float s, ImU32 col) {
    float r = s * 0.46f;
    ImVec2 tip(c.x + r * 0.94f, c.y);
    ImVec2 top_l(c.x - r * 0.84f, c.y - r * 0.78f);
    ImVec2 bot_l(c.x - r * 0.84f, c.y + r * 0.78f);
    ImVec2 mid(c.x - r * 0.34f, c.y);
    dl->AddTriangleFilled(top_l, tip, ImVec2(mid.x, mid.y - r * 0.08f), col);
    dl->AddTriangleFilled(bot_l, tip, ImVec2(mid.x, mid.y + r * 0.08f), col);
}

inline void DrawChatBubble(ImDrawList* dl, ImVec2 c, float s, ImU32 col) {
    float r = s * 0.46f;
    dl->AddRectFilled(ImVec2(c.x - r * 0.90f, c.y - r * 0.72f),
                      ImVec2(c.x + r * 0.90f, c.y + r * 0.46f), col, r * 0.36f);
    ImVec2 tri[3] = {
        {c.x - r * 0.48f, c.y + r * 0.40f},
        {c.x - r * 0.72f, c.y + r * 0.86f},
        {c.x - r * 0.06f, c.y + r * 0.40f}
    };
    dl->AddTriangleFilled(tri[0], tri[1], tri[2], col);
}

inline void DrawEye(ImDrawList* dl, ImVec2 c, float s, ImU32 col, bool visible) {
    float r = s * 0.46f;
    float t = std::max(1.6f, s * 0.115f);
    dl->PathClear();
    dl->PathArcTo(ImVec2(c.x, c.y + r * 0.58f), r * 1.05f, 4.02f, 5.40f, 16);
    dl->PathStroke(col, 0, t);
    dl->PathClear();
    dl->PathArcTo(ImVec2(c.x, c.y - r * 0.58f), r * 1.05f, 0.88f, 2.26f, 16);
    dl->PathStroke(col, 0, t);
    dl->AddCircleFilled(c, r * 0.26f, col, 18);
    if (!visible) {
        dl->AddLine(ImVec2(c.x - r * 0.78f, c.y + r * 0.68f),
                    ImVec2(c.x + r * 0.78f, c.y - r * 0.68f), col, t * 1.18f);
    }
}

inline void DrawCopy(ImDrawList* dl, ImVec2 c, float s, ImU32 col) {
    float r = s * 0.44f;
    float t = std::max(1.55f, s * 0.115f);
    dl->AddRect(ImVec2(c.x - r * 0.22f, c.y - r * 0.28f),
                ImVec2(c.x + r * 0.78f, c.y + r * 0.86f), col, 2.2f, 0, t);
    dl->AddLine(ImVec2(c.x - r * 0.76f, c.y - r * 0.84f), ImVec2(c.x + r * 0.24f, c.y - r * 0.84f), col, t);
    dl->AddLine(ImVec2(c.x - r * 0.76f, c.y - r * 0.84f), ImVec2(c.x - r * 0.76f, c.y + r * 0.30f), col, t);
    dl->AddLine(ImVec2(c.x + r * 0.24f, c.y - r * 0.84f), ImVec2(c.x + r * 0.24f, c.y - r * 0.44f), col, t);
    dl->AddLine(ImVec2(c.x - r * 0.76f, c.y + r * 0.30f), ImVec2(c.x - r * 0.40f, c.y + r * 0.30f), col, t);
}

inline void DrawTrash(ImDrawList* dl, ImVec2 c, float s, ImU32 col) {
    float r = s * 0.45f;
    float t = std::max(1.55f, s * 0.115f);
    dl->AddLine(ImVec2(c.x - r * 0.78f, c.y - r * 0.56f), ImVec2(c.x + r * 0.78f, c.y - r * 0.56f), col, t);
    dl->AddLine(ImVec2(c.x - r * 0.28f, c.y - r * 0.84f), ImVec2(c.x + r * 0.28f, c.y - r * 0.84f), col, t);
    dl->AddLine(ImVec2(c.x - r * 0.28f, c.y - r * 0.84f), ImVec2(c.x - r * 0.28f, c.y - r * 0.56f), col, t);
    dl->AddLine(ImVec2(c.x + r * 0.28f, c.y - r * 0.84f), ImVec2(c.x + r * 0.28f, c.y - r * 0.56f), col, t);
    dl->AddRect(ImVec2(c.x - r * 0.58f, c.y - r * 0.54f),
                ImVec2(c.x + r * 0.58f, c.y + r * 0.84f), col, 2.2f, ImDrawFlags_RoundCornersBottom, t);
    dl->AddLine(ImVec2(c.x - r * 0.20f, c.y - r * 0.22f), ImVec2(c.x - r * 0.20f, c.y + r * 0.52f), col, t * 0.9f);
    dl->AddLine(ImVec2(c.x + r * 0.20f, c.y - r * 0.22f), ImVec2(c.x + r * 0.20f, c.y + r * 0.52f), col, t * 0.9f);
}

inline void DrawPaperclip(ImDrawList* dl, ImVec2 c, float s, ImU32 col) {
    float r = s * 0.45f;
    float t = std::max(1.65f, s * 0.12f);
    dl->AddLine(ImVec2(c.x - r * 0.44f, c.y - r * 0.42f), ImVec2(c.x - r * 0.44f, c.y + r * 0.46f), col, t);
    dl->PathClear();
    dl->PathArcTo(ImVec2(c.x, c.y + r * 0.46f), r * 0.44f, 0.0f, detail::kPi, 14);
    dl->PathStroke(col, 0, t);
    dl->AddLine(ImVec2(c.x + r * 0.44f, c.y + r * 0.46f), ImVec2(c.x + r * 0.44f, c.y - r * 0.56f), col, t);
    dl->PathClear();
    dl->PathArcTo(ImVec2(c.x + r * 0.14f, c.y - r * 0.56f), r * 0.30f, detail::kPi, detail::kPi * 2.0f, 14);
    dl->PathStroke(col, 0, t);
    dl->AddLine(ImVec2(c.x - r * 0.16f, c.y - r * 0.56f), ImVec2(c.x - r * 0.16f, c.y + r * 0.30f), col, t);
    dl->PathClear();
    dl->PathArcTo(ImVec2(c.x, c.y + r * 0.30f), r * 0.16f, 0.0f, detail::kPi, 12);
    dl->PathStroke(col, 0, t);
    dl->AddLine(ImVec2(c.x + r * 0.16f, c.y + r * 0.30f), ImVec2(c.x + r * 0.16f, c.y - r * 0.28f), col, t);
}

inline void DrawFile(ImDrawList* dl, ImVec2 c, float s, ImU32 col) {
    float r = s * 0.46f;
    float t = std::max(1.6f, s * 0.11f);
    ImVec2 p0(c.x - r * 0.66f, c.y - r * 0.86f);
    ImVec2 p1(c.x + r * 0.22f, c.y - r * 0.86f);
    ImVec2 p2(c.x + r * 0.66f, c.y - r * 0.42f);
    ImVec2 p3(c.x + r * 0.66f, c.y + r * 0.86f);
    ImVec2 p4(c.x - r * 0.66f, c.y + r * 0.86f);
    ImVec2 poly[5] = { p0, p1, p2, p3, p4 };
    dl->AddPolyline(poly, 5, col, ImDrawFlags_Closed, t);
    dl->AddLine(p1, ImVec2(p1.x, p2.y), col, t);
    dl->AddLine(ImVec2(p1.x, p2.y), p2, col, t);
    dl->AddLine(ImVec2(c.x - r * 0.36f, c.y + r * 0.04f), ImVec2(c.x + r * 0.36f, c.y + r * 0.04f), col, t * 0.85f);
    dl->AddLine(ImVec2(c.x - r * 0.36f, c.y + r * 0.38f), ImVec2(c.x + r * 0.20f, c.y + r * 0.38f), col, t * 0.85f);
}

// Seta em círculo: tentar de novo
inline void DrawRetry(ImDrawList* dl, ImVec2 c, float s, ImU32 col) {
    const float r = s * 0.42f;
    const float t = std::max(1.5f, s * 0.12f);
    dl->PathArcTo(c, r, -0.35f, 4.4f, 16);
    dl->PathStroke(col, 0, t);
    const ImVec2 tip(c.x + r * std::cos(-0.35f), c.y + r * std::sin(-0.35f));
    dl->AddTriangleFilled(ImVec2(tip.x - s * 0.30f, tip.y + s * 0.04f), ImVec2(tip.x + s * 0.20f, tip.y + s * 0.10f),
                          ImVec2(tip.x + s * 0.02f, tip.y - s * 0.30f), col);
}

inline void DrawDownload(ImDrawList* dl, ImVec2 c, float s, ImU32 col) {
    float r = s * 0.45f;
    float t = std::max(1.7f, s * 0.12f);
    dl->AddLine(ImVec2(c.x, c.y - r * 0.80f), ImVec2(c.x, c.y + r * 0.28f), col, t);
    ImVec2 chev[3] = {
        {c.x - r * 0.42f, c.y - r * 0.12f},
        {c.x,             c.y + r * 0.32f},
        {c.x + r * 0.42f, c.y - r * 0.12f}
    };
    dl->AddPolyline(chev, 3, col, 0, t);
    ImVec2 tray[4] = {
        {c.x - r * 0.78f, c.y + r * 0.44f},
        {c.x - r * 0.78f, c.y + r * 0.82f},
        {c.x + r * 0.78f, c.y + r * 0.82f},
        {c.x + r * 0.78f, c.y + r * 0.44f}
    };
    dl->AddPolyline(tray, 4, col, 0, t);
}

inline void DrawFolder(ImDrawList* dl, ImVec2 c, float s, ImU32 col) {
    float r = s * 0.46f;
    float t = std::max(1.6f, s * 0.115f);
    ImVec2 pts[6] = {
        {c.x - r * 0.86f, c.y - r * 0.66f},
        {c.x - r * 0.18f, c.y - r * 0.66f},
        {c.x + r * 0.04f, c.y - r * 0.38f},
        {c.x + r * 0.86f, c.y - r * 0.38f},
        {c.x + r * 0.86f, c.y + r * 0.68f},
        {c.x - r * 0.86f, c.y + r * 0.68f}
    };
    dl->AddPolyline(pts, 6, col, ImDrawFlags_Closed, t);
}

inline void DrawGoogleG(ImDrawList* dl, ImVec2 c, float s) {
    const float r = s * 0.39f;
    const float t = std::max(2.3f, s * 0.20f);
    const ImU32 kRed    = IM_COL32(234, 67, 53, 255);
    const ImU32 kYellow = IM_COL32(251, 188, 5, 255);
    const ImU32 kGreen  = IM_COL32(52, 168, 83, 255);
    const ImU32 kBlue   = IM_COL32(66, 133, 244, 255);

    dl->PathClear();
    dl->PathArcTo(c, r, 3.84f, 5.58f, 14);
    dl->PathStroke(kRed, 0, t);
    dl->PathClear();
    dl->PathArcTo(c, r, 2.44f, 3.88f, 12);
    dl->PathStroke(kYellow, 0, t);
    dl->PathClear();
    dl->PathArcTo(c, r, 0.72f, 2.48f, 14);
    dl->PathStroke(kGreen, 0, t);
    dl->PathClear();
    dl->PathArcTo(c, r, -0.06f, 0.76f, 12);
    dl->PathStroke(kBlue, 0, t);
    dl->AddLine(ImVec2(c.x + r * 0.02f, c.y), ImVec2(c.x + r * 1.04f, c.y), kBlue, t);
}

inline void DrawCrown(ImDrawList* dl, ImVec2 c, float s, ImU32 col) {
    float r = s * 0.45f;
    ImVec2 pts[5] = {
        {c.x - r * 0.86f, c.y + r * 0.56f},
        {c.x - r * 0.92f, c.y - r * 0.36f},
        {c.x - r * 0.32f, c.y + r * 0.06f},
        {c.x,             c.y - r * 0.62f},
        {c.x + r * 0.32f, c.y + r * 0.06f}
    };
    dl->AddTriangleFilled(pts[0], pts[1], pts[2], col);
    dl->AddTriangleFilled(ImVec2(c.x - r * 0.86f, c.y + r * 0.56f), pts[2], ImVec2(c.x + r * 0.86f, c.y + r * 0.56f), col);
    dl->AddTriangleFilled(pts[2], pts[3], pts[4], col);
    dl->AddTriangleFilled(pts[2], pts[4], ImVec2(c.x + r * 0.86f, c.y + r * 0.56f), col);
    dl->AddTriangleFilled(pts[4], ImVec2(c.x + r * 0.92f, c.y - r * 0.36f), ImVec2(c.x + r * 0.86f, c.y + r * 0.56f), col);
}

inline void DrawSmilePlus(ImDrawList* dl, ImVec2 c, float s, ImU32 col) {
    float r = s * 0.42f;
    float t = std::max(1.6f, s * 0.115f);
    // Círculo do rosto (deixa um espaço limpo no canto superior direito para o '+')
    dl->PathClear();
    dl->PathArcTo(c, r, 0.05f, 4.65f, 20);
    dl->PathStroke(col, 0, t);
    // Olhos
    float er = std::max(1.25f, r * 0.15f);
    dl->AddCircleFilled(ImVec2(c.x - r * 0.34f, c.y - r * 0.14f), er, col, 10);
    dl->AddCircleFilled(ImVec2(c.x + r * 0.34f, c.y - r * 0.14f), er, col, 10);
    // Arco do sorriso
    dl->PathClear();
    dl->PathArcTo(ImVec2(c.x, c.y + r * 0.04f), r * 0.48f, 0.35f, detail::kPi - 0.35f, 12);
    dl->PathStroke(col, 0, t * 0.92f);
    // Selo de mais no canto superior direito
    ImVec2 pc(c.x + r * 0.72f, c.y - r * 0.72f);
    float pr = r * 0.36f;
    dl->AddLine(ImVec2(pc.x - pr, pc.y), ImVec2(pc.x + pr, pc.y), col, t);
    dl->AddLine(ImVec2(pc.x, pc.y - pr), ImVec2(pc.x, pc.y + pr), col, t);
}

inline void DrawArrowDown(ImDrawList* dl, ImVec2 c, float s, ImU32 col) {
    float r = s * 0.42f;
    float t = std::max(1.8f, s * 0.13f);
    dl->AddLine(ImVec2(c.x, c.y - r * 0.78f), ImVec2(c.x, c.y + r * 0.65f), col, t);
    ImVec2 chev[3] = {
        {c.x - r * 0.56f, c.y + r * 0.16f},
        {c.x,             c.y + r * 0.76f},
        {c.x + r * 0.56f, c.y + r * 0.16f}
    };
    dl->AddPolyline(chev, 3, col, 0, t);
}

inline void DrawFormatCode(ImDrawList* dl, ImVec2 c, float s, ImU32 col) {
    float r = s * 0.44f;
    float t = std::max(1.6f, s * 0.12f);
    ImVec2 left[3] = {
        {c.x - r * 0.38f, c.y - r * 0.48f},
        {c.x - r * 0.86f, c.y},
        {c.x - r * 0.38f, c.y + r * 0.48f}
    };
    ImVec2 right[3] = {
        {c.x + r * 0.38f, c.y - r * 0.48f},
        {c.x + r * 0.86f, c.y},
        {c.x + r * 0.38f, c.y + r * 0.48f}
    };
    dl->AddPolyline(left, 3, col, 0, t);
    dl->AddPolyline(right, 3, col, 0, t);
    dl->AddLine(ImVec2(c.x + r * 0.14f, c.y - r * 0.58f), ImVec2(c.x - r * 0.14f, c.y + r * 0.58f), col, t * 0.9f);
}

inline const char* ReactionLabel(const char* id) {
    if (!id) return "Reação";
    if (std::strcmp(id, "like") == 0)  return "Curtir";
    if (std::strcmp(id, "fire") == 0)  return "Fogo";
    if (std::strcmp(id, "heart") == 0) return "Amei";
    if (std::strcmp(id, "star") == 0)  return "Estrela";
    if (std::strcmp(id, "check") == 0) return "Confirmado";
    if (std::strcmp(id, "gg") == 0)    return "GG";
    return id;
}

inline void DrawPlay(ImDrawList* dl, ImVec2 c, float s, ImU32 col) {
    float r = s * 0.44f;
    ImVec2 p0(c.x - r * 0.52f, c.y - r * 0.82f);
    ImVec2 p1(c.x - r * 0.52f, c.y + r * 0.82f);
    ImVec2 p2(c.x + r * 0.92f, c.y);
    dl->AddTriangleFilled(p0, p1, p2, col);
}

inline void DrawPause(ImDrawList* dl, ImVec2 c, float s, ImU32 col) {
    float r = s * 0.42f;
    float bw = std::max(2.2f, r * 0.42f);
    float bh = r * 1.56f;
    float gap = std::max(2.0f, r * 0.36f);
    dl->AddRectFilled(ImVec2(c.x - gap * 0.5f - bw, c.y - bh * 0.5f),
                      ImVec2(c.x - gap * 0.5f, c.y + bh * 0.5f), col, bw * 0.35f);
    dl->AddRectFilled(ImVec2(c.x + gap * 0.5f, c.y - bh * 0.5f),
                      ImVec2(c.x + gap * 0.5f + bw, c.y + bh * 0.5f), col, bw * 0.35f);
}

inline void DrawReactionIcon(ImDrawList* dl, ImVec2 c, float s, const char* id) {
    if (!id) return;
    float r = s * 0.46f;
    if (std::strcmp(id, "like") == 0) {
        // Silhueta de joinha nítida em azul-céu
        const ImU32 cuff = IM_COL32(62, 130, 232, 255);
        const ImU32 hand = IM_COL32(96, 174, 255, 255);
        dl->AddRectFilled(ImVec2(c.x - r * 0.88f, c.y - r * 0.14f),
                          ImVec2(c.x - r * 0.42f, c.y + r * 0.72f), cuff, r * 0.18f);
        dl->AddRectFilled(ImVec2(c.x - r * 0.34f, c.y - r * 0.18f),
                          ImVec2(c.x + r * 0.84f, c.y + r * 0.72f), hand, r * 0.28f);
        ImVec2 thumb[4] = {
            {c.x - r * 0.30f, c.y - r * 0.12f},
            {c.x - r * 0.04f, c.y - r * 0.86f},
            {c.x + r * 0.28f, c.y - r * 0.76f},
            {c.x + r * 0.22f, c.y - r * 0.12f}
        };
        dl->AddConvexPolyFilled(thumb, 4, hand);
    } else if (std::strcmp(id, "fire") == 0) {
        // Chama em camadas laranja + dourado quente
        const ImU32 outer = IM_COL32(255, 114, 42, 255);
        const ImU32 inner = IM_COL32(255, 212, 82, 255);
        dl->AddCircleFilled(ImVec2(c.x, c.y + r * 0.24f), r * 0.64f, outer, 18);
        ImVec2 top[3] = {
            {c.x - r * 0.60f, c.y + r * 0.14f},
            {c.x + r * 0.06f, c.y - r * 0.94f},
            {c.x + r * 0.62f, c.y + r * 0.16f}
        };
        dl->AddTriangleFilled(top[0], top[1], top[2], outer);
        dl->AddCircleFilled(ImVec2(c.x, c.y + r * 0.36f), r * 0.34f, inner, 14);
        ImVec2 core[3] = {
            {c.x - r * 0.30f, c.y + r * 0.32f},
            {c.x + r * 0.02f, c.y - r * 0.34f},
            {c.x + r * 0.32f, c.y + r * 0.32f}
        };
        dl->AddTriangleFilled(core[0], core[1], core[2], inner);
    } else if (std::strcmp(id, "heart") == 0) {
        const ImU32 red = IM_COL32(244, 78, 102, 255);
        float lr = r * 0.48f;
        dl->AddCircleFilled(ImVec2(c.x - lr * 0.80f, c.y - r * 0.20f), lr, red, 16);
        dl->AddCircleFilled(ImVec2(c.x + lr * 0.80f, c.y - r * 0.20f), lr, red, 16);
        ImVec2 tri[3] = {
            {c.x - r * 0.84f, c.y - r * 0.04f},
            {c.x + r * 0.84f, c.y - r * 0.04f},
            {c.x,             c.y + r * 0.88f}
        };
        dl->AddTriangleFilled(tri[0], tri[1], tri[2], red);
    } else if (std::strcmp(id, "star") == 0) {
        const ImU32 gold = IM_COL32(250, 204, 62, 255);
        ImVec2 pts[10];
        for (int i = 0; i < 10; ++i) {
            float ang = -detail::kPi * 0.5f + i * (detail::kPi / 5.0f);
            float rad = (i % 2 == 0) ? r * 0.96f : r * 0.42f;
            pts[i] = ImVec2(c.x + std::cos(ang) * rad, c.y + std::sin(ang) * rad);
        }
        // Estrela como 5 triângulos a partir do centro (sempre convexa)
        for (int i = 0; i < 10; ++i) {
            dl->AddTriangleFilled(c, pts[i], pts[(i + 1) % 10], gold);
        }
    } else if (std::strcmp(id, "check") == 0) {
        const ImU32 green = IM_COL32(59, 178, 102, 255);
        dl->AddCircleFilled(c, r * 0.86f, green, 18);
        float t = std::max(1.8f, s * 0.14f);
        ImVec2 chk[3] = {
            {c.x - r * 0.40f, c.y + r * 0.04f},
            {c.x - r * 0.10f, c.y + r * 0.36f},
            {c.x + r * 0.44f, c.y - r * 0.30f}
        };
        dl->AddPolyline(chk, 3, IM_COL32(255, 255, 255, 255), 0, t);
    } else if (std::strcmp(id, "gg") == 0) {
        const ImU32 bg = IM_COL32(124, 96, 255, 255);
        dl->AddRectFilled(ImVec2(c.x - r * 0.98f, c.y - r * 0.66f),
                          ImVec2(c.x + r * 0.98f, c.y + r * 0.66f), bg, r * 0.36f);
        ImFont* f = ImGui::GetFont();
        float fs = std::max(9.5f, s * 0.60f);
        ImVec2 tsz = f->CalcTextSizeA(fs, FLT_MAX, 0.0f, "GG");
        dl->AddText(f, fs, ImVec2(std::round(c.x - tsz.x * 0.5f), std::round(c.y - tsz.y * 0.5f)),
                    IM_COL32(255, 255, 255, 255), "GG");
    } else {
        dl->AddCircleFilled(c, r * 0.72f, IM_COL32(118, 132, 248, 255), 14);
    }
}

// ============================================================================
// Motor global de tooltips sem cortes (v2.2)
// Adiado para o fim do quadro na GetForegroundDrawList() para que os tooltips:
// - NUNCA sejam cortados em nenhuma borda de viewport/janela/barra (limite nas 4 bordas + inversão inteligente)
// - NUNCA sofram o "pulo" de 1 quadro do layout do ImGui nem herdem um WindowPadding grande demais
// - NUNCA empilhem dois tooltips sobrepostos quando itens aninhados estão em hover
// - Suportem título nítido + subtítulo com quebra + bolinha de status opcional + tecla de atalho
// ============================================================================
struct TooltipState {
    bool active = false;
    std::string title;
    std::string subtitle;
    std::string shortcut;
    ImU32 status_dot_col = 0;
    bool has_anchor = false;
    ImVec2 anchor_min{0.0f, 0.0f};
    ImVec2 anchor_max{0.0f, 0.0f};
    bool prefer_right = false;

    float scale = 1.0f;
    ImU32 bg_col = IM_COL32(13, 15, 21, 248);
    ImU32 border_col = IM_COL32(66, 76, 102, 235);
    ImU32 title_col = IM_COL32(242, 244, 248, 255);
    ImU32 sub_col = IM_COL32(168, 176, 192, 255);
    ImU32 key_bg_col = IM_COL32(34, 40, 54, 255);
    ImU32 key_border_col = IM_COL32(84, 96, 124, 225);
};

inline TooltipState& GetTooltipState() {
    static TooltipState s;
    return s;
}

inline void BeginFrameTooltips(float scale,
                               ImU32 bg_col = IM_COL32(13, 15, 21, 248),
                               ImU32 border_col = IM_COL32(66, 76, 102, 235),
                               ImU32 key_bg_col = IM_COL32(34, 40, 54, 255),
                               ImU32 cutout_bg_col = IM_COL32(20, 24, 34, 235)) {
    TooltipState& st = GetTooltipState();
    st.active = false;
    st.scale = std::clamp(scale, 0.75f, 2.2f);
    st.bg_col = bg_col;
    st.border_col = border_col;
    st.key_bg_col = key_bg_col;
    st.key_border_col = border_col;
    detail::SlashCutoutBg() = (cutout_bg_col & 0x00FFFFFFu) | IM_COL32(0, 0, 0, 235);
    detail::HoverBorderCol() = (border_col & 0x00FFFFFFu) | IM_COL32(0, 0, 0, 105);
}

inline void ShowTooltip(const char* title,
                        const char* subtitle = nullptr,
                        const char* shortcut = nullptr,
                        ImU32 status_dot_col = 0,
                        ImVec2 anchor_min = ImVec2(-1.0f, -1.0f),
                        ImVec2 anchor_max = ImVec2(-1.0f, -1.0f),
                        bool prefer_right = false) {
    if (!title || !*title) return;
    TooltipState& st = GetTooltipState();
    st.active = true;
    st.title = title;
    st.subtitle = (subtitle && *subtitle) ? subtitle : "";
    st.shortcut = (shortcut && *shortcut) ? shortcut : "";
    st.status_dot_col = status_dot_col;
    st.has_anchor = (anchor_min.x >= 0.0f && anchor_max.x > anchor_min.x && anchor_max.y > anchor_min.y);
    st.anchor_min = anchor_min;
    st.anchor_max = anchor_max;
    st.prefer_right = prefer_right;
}

inline void ShowItemTooltip(const char* title,
                            const char* subtitle = nullptr,
                            const char* shortcut = nullptr,
                            ImU32 status_dot_col = 0,
                            bool prefer_right = false) {
    ShowTooltip(title, subtitle, shortcut, status_dot_col,
                ImGui::GetItemRectMin(), ImGui::GetItemRectMax(), prefer_right);
}

inline void RenderPendingTooltip() {
    TooltipState& st = GetTooltipState();
    if (!st.active || st.title.empty()) return;
    st.active = false;

    ImGuiViewport* vp = ImGui::GetMainViewport();
    if (!vp || vp->WorkSize.x <= 40.0f || vp->WorkSize.y <= 40.0f) return;

    ImDrawList* dl = ImGui::GetForegroundDrawList();
    ImFont* font = ImGui::GetFont();
    if (!dl || !font) return;

    const float s = st.scale;
    const float base_fs = ImGui::GetFontSize();
    const float title_fs = std::round(base_fs * 0.94f);
    const float sub_fs = std::round(base_fs * 0.84f);
    const float key_fs = std::round(base_fs * 0.78f);

    const float margin = std::round(10.0f * s);
    const float pad_x = std::round(12.0f * s);
    const float pad_y = std::round(8.0f * s);
    const float max_box_w = std::max(150.0f * s, std::min(316.0f * s, vp->WorkSize.x - margin * 2.0f));
    const float max_text_w = std::max(80.0f * s, max_box_w - pad_x * 2.0f);

    const bool has_key = !st.shortcut.empty();
    const bool has_sub = !st.subtitle.empty();
    const bool has_dot = has_sub && ((st.status_dot_col >> 24) > 0);

    float key_w = 0.0f, key_h = 0.0f;
    const float key_gap = std::round(10.0f * s);
    const float key_px = std::round(6.0f * s);
    const float key_py = std::round(2.0f * s);
    ImVec2 key_tsz(0.0f, 0.0f);
    if (has_key) {
        key_tsz = font->CalcTextSizeA(key_fs, FLT_MAX, 0.0f, st.shortcut.c_str());
        key_w = std::ceil(key_tsz.x + key_px * 2.0f);
        key_h = std::ceil(key_tsz.y + key_py * 2.0f);
    }

    const float title_wrap = has_key ? std::max(72.0f * s, max_text_w - key_w - key_gap) : max_text_w;
    ImVec2 title_sz = font->CalcTextSizeA(title_fs, FLT_MAX, title_wrap, st.title.c_str());
    const float top_w = title_sz.x + (has_key ? (key_gap + key_w) : 0.0f);
    const float top_h = std::max(title_sz.y, key_h);

    float dot_space = has_dot ? std::round(13.0f * s) : 0.0f;
    float sub_gap = std::round(4.0f * s);
    ImVec2 sub_sz(0.0f, 0.0f);
    float sub_wrap = std::max(72.0f * s, max_text_w - dot_space);
    if (has_sub) {
        sub_sz = font->CalcTextSizeA(sub_fs, FLT_MAX, sub_wrap, st.subtitle.c_str());
    }
    const float sub_w = has_sub ? (dot_space + sub_sz.x) : 0.0f;

    const float box_w = std::min(max_box_w, std::ceil(std::max(top_w, sub_w) + pad_x * 2.0f));
    const float box_h = std::ceil(top_h + (has_sub ? (sub_gap + sub_sz.y) : 0.0f) + pad_y * 2.0f);

    const ImVec2 vp_min = vp->WorkPos;
    const ImVec2 vp_max(vp->WorkPos.x + vp->WorkSize.x, vp->WorkPos.y + vp->WorkSize.y);
    const float gap = std::round(9.0f * s);

    float x = 0.0f;
    float y = 0.0f;
    if (st.has_anchor) {
        if (st.prefer_right) {
            x = st.anchor_max.x + gap + std::round(3.0f * s);
            y = (st.anchor_min.y + st.anchor_max.y) * 0.5f - box_h * 0.5f;
            if (x + box_w > vp_max.x - margin) {
                x = st.anchor_min.x - gap - box_w;
            }
        } else {
            x = (st.anchor_min.x + st.anchor_max.x) * 0.5f - box_w * 0.5f;
            y = st.anchor_min.y - box_h - gap;
            if (y < vp_min.y + margin) {
                y = st.anchor_max.y + gap;
            }
        }
    } else {
        ImVec2 m = ImGui::GetMousePos();
        x = m.x + std::round(14.0f * s);
        y = m.y - box_h - std::round(12.0f * s);
        if (y < vp_min.y + margin) {
            y = m.y + std::round(18.0f * s);
        }
        if (x + box_w > vp_max.x - margin) {
            x = m.x - box_w - std::round(12.0f * s);
        }
    }

    const float max_x = std::max(vp_min.x + margin, vp_max.x - box_w - margin);
    const float max_y = std::max(vp_min.y + margin, vp_max.y - box_h - margin);
    x = std::round(std::clamp(x, vp_min.x + margin, max_x));
    y = std::round(std::clamp(y, vp_min.y + margin, max_y));

    const ImVec2 p0(x, y);
    const ImVec2 p1(x + box_w, y + box_h);
    const float rnd = std::round(8.0f * s);

    // Sombra elevada suave
    dl->AddRectFilled(ImVec2(p0.x - 1.0f, p0.y + std::round(4.0f * s)),
                      ImVec2(p1.x + 1.0f, p1.y + std::round(5.0f * s)),
                      IM_COL32(0, 0, 0, 72), rnd + 2.0f);
    dl->AddRectFilled(ImVec2(p0.x, p0.y + std::round(2.0f * s)),
                      ImVec2(p1.x, p1.y + std::round(2.0f * s)),
                      IM_COL32(0, 0, 0, 56), rnd + 1.0f);
    // Fundo do card + borda nítida + brilho interno sutil no topo
    dl->AddRectFilled(p0, p1, st.bg_col, rnd);
    dl->AddRect(p0, p1, st.border_col, rnd, 0, 1.0f);
    dl->AddLine(ImVec2(p0.x + rnd, p0.y + 1.0f), ImVec2(p1.x - rnd, p0.y + 1.0f), IM_COL32(255, 255, 255, 18), 1.0f);

    // Texto do título
    const float title_y = std::round(p0.y + pad_y + (top_h - title_sz.y) * 0.5f);
    dl->AddText(font, title_fs, ImVec2(p0.x + pad_x, title_y), st.title_col,
                st.title.c_str(), nullptr, title_wrap);

    // Pílula de tecla de atalho à direita da linha de cima
    if (has_key) {
        const float kx = std::round(p1.x - pad_x - key_w);
        const float ky = std::round(p0.y + pad_y + (top_h - key_h) * 0.5f);
        const float krnd = std::round(4.5f * s);
        dl->AddRectFilled(ImVec2(kx, ky), ImVec2(kx + key_w, ky + key_h), st.key_bg_col, krnd);
        dl->AddRect(ImVec2(kx, ky), ImVec2(kx + key_w, ky + key_h), st.key_border_col, krnd, 0, 1.0f);
        dl->AddText(font, key_fs,
                    ImVec2(std::round(kx + (key_w - key_tsz.x) * 0.5f),
                           std::round(ky + (key_h - key_tsz.y) * 0.5f)),
                    IM_COL32(224, 230, 244, 255), st.shortcut.c_str());
    }

    // Linha de subtítulo opcional + bolinha de status
    if (has_sub) {
        const float sy = std::round(p0.y + pad_y + top_h + sub_gap);
        if (has_dot) {
            const float dr = std::round(3.5f * s);
            const ImVec2 dc(std::round(p0.x + pad_x + dr), std::round(sy + sub_fs * 0.52f));
            dl->AddCircleFilled(dc, dr + 1.5f, (st.status_dot_col & 0x00FFFFFFu) | IM_COL32(0, 0, 0, 70), 12);
            dl->AddCircleFilled(dc, dr, st.status_dot_col, 12);
        }
        dl->AddText(font, sub_fs, ImVec2(p0.x + pad_x + dot_space, sy), st.sub_col,
                    st.subtitle.c_str(), nullptr, sub_wrap);
    }
}

inline bool IconButton(const char* id, ImVec2 size, ImU32 bg_idle, ImU32 bg_hover,
                       const std::function<void(ImDrawList*, ImVec2, bool)>& draw_icon,
                       const char* tooltip = nullptr,
                       float rounding = 8.0f,
                       ImU32 border_col = 0,
                       ImU32 bg_active = 0,
                       const char* shortcut = nullptr) {
    ImVec2 p = ImGui::GetCursorScreenPos();
    bool clicked = ImGui::InvisibleButton(id, size);
    bool hovered = ImGui::IsItemHovered();
    bool active = ImGui::IsItemActive();
    if (hovered) {
        ImGui::SetMouseCursor(ImGuiMouseCursor_Hand);
    }
    ImDrawList* dl = ImGui::GetWindowDrawList();
    ImU32 bg = active ? ((bg_active >> 24) ? bg_active : bg_hover) : (hovered ? bg_hover : bg_idle);
    if ((bg >> 24) > 0) {
        dl->AddRectFilled(p, ImVec2(p.x + size.x, p.y + size.y), bg, rounding);
    }
    if ((border_col >> 24) > 0) {
        dl->AddRect(p, ImVec2(p.x + size.x, p.y + size.y), border_col, rounding, 0, 1.0f);
    } else if (hovered && (bg_idle >> 24) == 0) {
        dl->AddRect(p, ImVec2(p.x + size.x, p.y + size.y), detail::HoverBorderCol(), rounding, 0, 1.0f);
    }
    ImVec2 center(std::round(p.x + size.x * 0.5f), std::round(p.y + size.y * 0.5f));
    draw_icon(dl, center, hovered);
    if (hovered && tooltip && *tooltip) {
        ShowTooltip(tooltip, nullptr, shortcut, 0, p, ImVec2(p.x + size.x, p.y + size.y), false);
    }
    return clicked;
}

} // namespace velox::icons
