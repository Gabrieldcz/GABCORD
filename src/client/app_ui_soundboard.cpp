// Soundboard na interface: botão redondo na barra da call e painel com os sons padrão + os sons do grupo.

#include "client/app_ui.hpp"
#include "client/app_ui_shared.hpp"
#include "client/ui_icons.hpp"

#include <windows.h>
#include <commdlg.h>
#include <algorithm>
#include <cmath>
#include <cstring>

namespace velox {

namespace {

// Cores do painel tiradas do tema ativo (antes eram fixas no Obsidiana: no Carmesim e na Ardósia
// o painel e o botão ficavam azul-roxo, destoando do resto do app)
struct SbColors {
    ImU32 panel_bg, border, tile, tile_hov, tile_dis, btn_idle, btn_hov, text, text_muted, red;
};
SbColors SbPalette() {
    const ui::Palette p = ui::Pal();
    return SbColors{ui::Alpha(p.main_bg, 252), p.border_elev, p.sec_btn, p.blurple, p.card_bg,
                    p.active_row, p.blurple, p.text_primary, p.text_muted, p.red};
}

std::string WideToUtf8Sb(const wchar_t* ws) {
    if (!ws || !*ws) return {};
    const int n = WideCharToMultiByte(CP_UTF8, 0, ws, -1, nullptr, 0, nullptr, nullptr);
    if (n <= 1) return {};
    std::string out(static_cast<size_t>(n - 1), '\0');
    WideCharToMultiByte(CP_UTF8, 0, ws, -1, out.data(), n, nullptr, nullptr);
    return out;
}

bool OpenSoundFileDialog(HWND owner, std::string& out_utf8) {
    wchar_t buf[MAX_PATH * 4]{};
    OPENFILENAMEW ofn{};
    ofn.lStructSize = sizeof(ofn);
    ofn.hwndOwner = owner;
    ofn.lpstrFilter = L"Sons (*.wav;*.mp3;*.ogg)\0*.wav;*.mp3;*.ogg\0Todos os arquivos (*.*)\0*.*\0\0";
    ofn.lpstrFile = buf;
    ofn.nMaxFile = static_cast<DWORD>(sizeof(buf) / sizeof(wchar_t));
    ofn.lpstrTitle = L"Escolher som (até 5 s e 500 KB)";
    ofn.Flags = OFN_EXPLORER | OFN_FILEMUSTEXIST | OFN_PATHMUSTEXIST | OFN_NOCHANGEDIR | OFN_HIDEREADONLY;
    if (!GetOpenFileNameW(&ofn)) return false;
    out_utf8 = WideToUtf8Sb(buf);
    return !out_utf8.empty();
}

// Ícone do botão: alto-falante com ondinhas
void DrawSpeakerIcon(ImDrawList* d, ImVec2 c, float sz, ImU32 col) {
    const float h = sz * 0.5f;
    const float th = std::max(1.5f, sz * 0.09f);
    const ImVec2 b0(c.x - h * 0.85f, c.y - h * 0.32f), b1(c.x - h * 0.35f, c.y + h * 0.32f);
    d->AddRectFilled(b0, b1, col, 1.5f);
    d->AddTriangleFilled(ImVec2(b1.x - 1.0f, b0.y), ImVec2(c.x + h * 0.15f, c.y - h * 0.75f), ImVec2(b1.x - 1.0f, b1.y), col);
    d->AddTriangleFilled(ImVec2(b1.x - 1.0f, b1.y), ImVec2(c.x + h * 0.15f, c.y - h * 0.75f), ImVec2(c.x + h * 0.15f, c.y + h * 0.75f), col);
    d->PathArcTo(ImVec2(c.x + h * 0.15f, c.y), h * 0.45f, -0.8f, 0.8f, 10);
    d->PathStroke(col, 0, th);
    d->PathArcTo(ImVec2(c.x + h * 0.15f, c.y), h * 0.8f, -0.85f, 0.85f, 14);
    d->PathStroke(col, 0, th);
}

// Corta em no máximo max_bytes sem partir um caractere UTF-8 no meio (acentos ocupam 2 bytes)
std::string Utf8PrefixBytes(const std::string& s, size_t max_bytes) {
    if (s.size() <= max_bytes) return s;
    size_t n = max_bytes;
    while (n > 0 && (static_cast<unsigned char>(s[n]) & 0xC0u) == 0x80u) --n;
    return s.substr(0, n);
}

struct SbTile {
    std::string key;
    std::string label;
    std::string emoji;
    std::string tooltip;
    bool can_delete = false;
};

} // namespace

void AppUI::PollSoundboardNotices() {
    if (!core_) return;
    std::string msg;
    bool is_err = false;
    while (core_->ConsumeSoundboardNotice(msg, is_err)) {
        ShowToast(msg, is_err ? ToastKind::Error : ToastKind::Success);
        sb_add_sending_ = false;
        if (!is_err) {
            sb_add_mode_ = false;
            sb_add_file_.clear();
            sb_add_name_[0] = '\0';
            sb_add_error_.clear();
        } else if (sb_add_mode_) {
            sb_add_error_ = msg;
        }
    }
}

void AppUI::RenderSoundboardButton(ImVec2 screen_pos, float size, const ClientSnapshot& snap) {
    const uint64_t gid = snap.active_voice_guild_id;
    if (gid == 0) return;

    const SbColors sbc = SbPalette();
    const ImU32 kSbPanelBg = sbc.panel_bg, kSbBorder = sbc.border, kSbTile = sbc.tile, kSbTileHov = sbc.tile_hov,
                kSbTileDis = sbc.tile_dis, kSbBtnIdle = sbc.btn_idle, kSbBtnHov = sbc.btn_hov, kSbText = sbc.text,
                kSbTextMuted = sbc.text_muted, kSbRed = sbc.red;
    ImGui::SetCursorScreenPos(screen_pos);
    const bool open = sb_panel_open_;
    if (icons::IconButton("##vc_soundboard", ImVec2(size, size), open ? kSbBtnHov : kSbBtnIdle, kSbBtnHov,
                          [this, kSbText](ImDrawList* d, ImVec2 c, bool) { DrawSpeakerIcon(d, c, S(22.0f), kSbText); },
                          "Soundboard (efeitos sonoros)", size * 0.5f)) {
        // Com o painel aberto, apertar o botão é um clique fora do painel: o ImGui fecha o painel no aperto
        // e o soltar do botão o abria de novo. Clique logo depois do fechamento conta como "fechar".
        const uint32_t now_ms = static_cast<uint32_t>(ImGui::GetTime() * 1000.0);
        const bool just_closed = !sb_panel_open_ && sb_panel_closed_ms_ != 0 && now_ms - sb_panel_closed_ms_ < 400u;
        sb_panel_open_ = just_closed ? false : !sb_panel_open_;
        sb_panel_closed_ms_ = 0;
        sb_add_mode_ = false;
        sb_popup_id_ = 0;
        sb_add_sending_ = false; // se a resposta se perdeu (conexão caiu), o botão de enviar ficava travado para sempre
        if (sb_panel_open_) sb_list_requested_guild_ = 0; // pede a lista de novo a cada abertura (é pequena; o áudio só baixa ao tocar)
    }
    if (!sb_panel_open_) return;

    // Lista do grupo: pede ao servidor quando o painel abre (enquanto aberto, o servidor avisa as mudanças)
    if (sb_list_requested_guild_ != gid) {
        sb_list_requested_guild_ = gid;
        core_->RequestSoundboard(gid);
    }

    const float panel_w = S(392.0f);
    const ImVec2 anchor(screen_pos.x + size * 0.5f, screen_pos.y - S(10.0f));
    const ImGuiViewport* vp = ImGui::GetMainViewport();
    float px = std::clamp(anchor.x - panel_w * 0.5f, vp->WorkPos.x + S(8.0f), vp->WorkPos.x + vp->WorkSize.x - panel_w - S(8.0f));
    ImGui::SetNextWindowPos(ImVec2(px, anchor.y), ImGuiCond_Always, ImVec2(0.0f, 1.0f));
    // Abre para cima do botão: numa janela baixa a lista encurta (e rola) em vez de o topo do painel sumir da tela
    const float room_h = std::max(S(200.0f), anchor.y - vp->WorkPos.y - S(8.0f));
    ImGui::SetNextWindowSizeConstraints(ImVec2(panel_w, 0), ImVec2(panel_w, std::min(S(460.0f), room_h)));
    ImGui::PushStyleColor(ImGuiCol_PopupBg, ImGui::ColorConvertU32ToFloat4(kSbPanelBg));
    ImGui::PushStyleColor(ImGuiCol_Border, ImGui::ColorConvertU32ToFloat4(kSbBorder));
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(S(14.0f), S(12.0f)));
    ImGui::PushStyleVar(ImGuiStyleVar_PopupRounding, S(12.0f));
    // Abre uma vez (ou de novo quando o botão muda de lugar, como ao entrar na tela cheia). Reabrir sempre que o painel
    // estivesse fechado desfazia o Esc e o clique fora: o ImGui fechava e ele voltava no mesmo quadro.
    if (const ImGuiID popup_id = ImGui::GetID("##soundboard_panel"); popup_id != sb_popup_id_) {
        ImGui::OpenPopup(popup_id);
        sb_popup_id_ = popup_id;
    }
    const bool visible = ImGui::BeginPopup("##soundboard_panel", ImGuiWindowFlags_AlwaysAutoResize | ImGuiWindowFlags_NoMove);
    ImGui::PopStyleVar(2);
    ImGui::PopStyleColor(2);
    if (!visible) {
        sb_panel_open_ = false;
        sb_popup_id_ = 0;
        sb_capture_key_.clear(); // fechou (ou Esc) gravando um atalho: não continua gravando na próxima abertura
        sb_add_mode_ = false;
        sb_panel_closed_ms_ = static_cast<uint32_t>(ImGui::GetTime() * 1000.0);
        if (sb_panel_closed_ms_ == 0) sb_panel_closed_ms_ = 1;
        return;
    }

    const GuildInfo* guild = nullptr;
    for (const auto& g : snap.guilds) if (g.id == gid) { guild = &g; break; }
    const uint64_t self_aid = snap.self_account.account_id;
    const bool can_manage = snap.self_account.is_app_owner ||
                            (guild && GuildMemberHasPermission(*guild, self_aid, snap.self_account.is_app_owner, Perm_ManageMessages));
    const bool muted = core_->IsMuted() || core_->IsDeafened();
    const uint32_t cooldown = core_->Audio().SoundboardCooldownRemainingMs();

    if (font_semibold_) ImGui::PushFont(font_semibold_);
    ImGui::TextUnformatted("Soundboard");
    if (font_semibold_) ImGui::PopFont();
    ImGui::SameLine();
    if (font_small_) ImGui::PushFont(font_small_);
    ImGui::SetCursorPosY(ImGui::GetCursorPosY() + S(2.0f));
    if (muted) {
        ImGui::TextColored(ImGui::ColorConvertU32ToFloat4(kSbRed), "  desmute para tocar");
    } else if (cooldown > 0) {
        ImGui::TextColored(ImGui::ColorConvertU32ToFloat4(kSbTextMuted), "  aguarde %.1f s", cooldown / 1000.0f);
    } else {
        ImGui::TextColored(ImGui::ColorConvertU32ToFloat4(kSbTextMuted), "  toca para todos na call");
    }
    if (font_small_) ImGui::PopFont();

    if (sb_add_mode_) {
        // ---- Formulário de novo som ----
        ImGui::Dummy(ImVec2(0, S(4.0f)));
        if (font_small_) ImGui::PushFont(font_small_);
        ImGui::TextColored(ImGui::ColorConvertU32ToFloat4(kSbTextMuted), "ARQUIVO (.wav, .mp3 ou .ogg; até 5 s e 500 KB)");
        if (font_small_) ImGui::PopFont();
        std::string shown = sb_add_file_.empty() ? std::string("Nenhum arquivo escolhido") : sb_add_file_;
        const size_t slash = shown.find_last_of("\\/");
        if (slash != std::string::npos) shown = shown.substr(slash + 1);
        if (ImGui::Button("Escolher...", ImVec2(S(110.0f), 0))) {
            std::string path;
            if (OpenSoundFileDialog(hwnd_, path)) {
                sb_add_file_ = path;
                sb_add_error_.clear();
                if (sb_add_name_[0] == '\0') {
                    std::string base = path.substr(path.find_last_of("\\/") + 1);
                    const size_t dot = base.find_last_of('.');
                    if (dot != std::string::npos) base.resize(dot);
                    // O campo aceita 24 bytes: cortar no byte 24 podia partir um "ç"/"ã" e gravar um nome inválido
                    std::snprintf(sb_add_name_, sizeof(sb_add_name_), "%s", Utf8PrefixBytes(base, 24).c_str());
                }
            }
        }
        ImGui::SameLine();
        ImGui::TextUnformatted(TruncateToWidth(shown, ImGui::GetContentRegionAvail().x).c_str());

        if (font_small_) ImGui::PushFont(font_small_);
        ImGui::TextColored(ImGui::ColorConvertU32ToFloat4(kSbTextMuted), "NOME");
        if (font_small_) ImGui::PopFont();
        ImGui::SetNextItemWidth(-1);
        ImGui::InputText("##sb_name", sb_add_name_, 25);

        if (font_small_) ImGui::PushFont(font_small_);
        ImGui::TextColored(ImGui::ColorConvertU32ToFloat4(kSbTextMuted), "EMOJI");
        if (font_small_) ImGui::PopFont();
        const float esz = std::floor((panel_w - S(28.0f) - S(2.0f) * 11.0f) / 12.0f); // 12 por linha, até a borda do painel
        for (size_t i = 0; i < kSoundboardEmojiCount; ++i) {
            if (i % 12 != 0) ImGui::SameLine(0, S(2.0f));
            ImGui::PushID(static_cast<int>(i));
            const bool sel = static_cast<int>(i) == sb_add_emoji_;
            ImGui::PushStyleColor(ImGuiCol_Button, ImGui::ColorConvertU32ToFloat4(sel ? kSbTileHov : kSbTile));
            if (ImGui::Button(kSoundboardEmojiPalette[i], ImVec2(esz, esz))) sb_add_emoji_ = static_cast<int>(i);
            ImGui::PopStyleColor();
            ImGui::PopID();
        }
        if (sb_add_sending_) {
            ImGui::TextColored(ImGui::ColorConvertU32ToFloat4(kSbTextMuted), "Enviando...");
        } else if (!sb_add_error_.empty()) {
            ImGui::PushTextWrapPos(ImGui::GetCursorPosX() + panel_w - S(28.0f));
            ImGui::TextColored(ImGui::ColorConvertU32ToFloat4(kSbRed), "%s", sb_add_error_.c_str());
            ImGui::PopTextWrapPos();
        }
        ImGui::Dummy(ImVec2(0, S(4.0f)));
        const float bw = (panel_w - S(28.0f) - S(8.0f)) * 0.5f;
        if (ImGui::Button("Voltar", ImVec2(bw, 0))) {
            sb_add_mode_ = false;
            sb_add_sending_ = false;
            sb_add_error_.clear();
        }
        ImGui::SameLine(0, S(8.0f));
        // Travado enquanto o envio anterior não volta: o clique duplo mandava o mesmo som duas vezes
        ImGui::BeginDisabled(sb_add_file_.empty() || sb_add_name_[0] == '\0' || sb_add_sending_);
        ImGui::PushStyleColor(ImGuiCol_Button, ImGui::ColorConvertU32ToFloat4(kSbTileHov));
        if (ImGui::Button("Enviar para o grupo", ImVec2(bw, 0))) {
            std::string err;
            if (core_->AddSoundboardSound(gid, sb_add_file_, sb_add_name_,
                                          kSoundboardEmojiPalette[std::clamp(sb_add_emoji_, 0, static_cast<int>(kSoundboardEmojiCount) - 1)],
                                          err)) {
                sb_add_error_.clear();
                sb_add_sending_ = true;
            } else {
                sb_add_error_ = err;
            }
        }
        ImGui::PopStyleColor();
        ImGui::EndDisabled();
        ImGui::EndPopup();
        return;
    }

    // ---- Grade de sons ----
    std::vector<SbTile> builtin;
    for (const auto& b : BuiltinSounds()) builtin.push_back(SbTile{b.id, b.name, b.emoji, {}, false});
    std::vector<SbTile> custom;
    for (const auto& s : core_->GetSoundboardSounds(gid)) {
        const bool own = (s.owner_account_id != 0 && s.owner_account_id == self_aid) ||
                         (s.owner_account_id == 0 && self_aid == 0 && s.owner_peer_id == snap.self_peer_id);
        char tip[160];
        std::snprintf(tip, sizeof(tip), "Enviado por %s (%.1f s)", s.owner_name.c_str(), s.duration_ms / 1000.0f);
        custom.push_back(SbTile{s.id, s.name, s.emoji, tip, own || can_manage});
    }

    const float tile_w = (panel_w - S(28.0f) - S(8.0f) * 2.0f) / 3.0f;
    const float tile_h = S(38.0f);
    const std::vector<SoundboardHotkey> hotkeys = core_->ExtrasSnapshot().sb_hotkeys;

    // Gravando atalho: a próxima tecla apertada vira o atalho global do som (Esc cancela)
    if (!sb_capture_key_.empty()) {
        ImGui::PushStyleColor(ImGuiCol_Text, ImGui::ColorConvertU32ToFloat4(kSbText));
        ImGui::TextWrapped("Aperte a tecla do atalho para \"%s\" (Esc cancela). Dica: F5 a F12 ou teclas do teclado numérico.",
                           sb_capture_label_.c_str());
        ImGui::PopStyleColor();
        const uint32_t now_ui = static_cast<uint32_t>(ImGui::GetTime() * 1000.0);
        if (now_ui >= sb_capture_ignore_until_) {
            if (GetAsyncKeyState(VK_ESCAPE) & 0x8000) {
                sb_capture_key_.clear();
            } else {
                for (int vk = 0x04; vk <= 0xFE; ++vk) {
                    if (vk == VK_LBUTTON || vk == VK_RBUTTON || vk == VK_ESCAPE || vk == VK_SHIFT || vk == VK_CONTROL ||
                        vk == VK_MENU || vk == VK_LSHIFT || vk == VK_RSHIFT || vk == VK_LCONTROL || vk == VK_RCONTROL ||
                        vk == VK_LMENU || vk == VK_RMENU || vk == VK_LWIN || vk == VK_RWIN) continue;
                    if (GetAsyncKeyState(vk) & 0x8000) {
                        // Tecla que já é atalho de voz (mutar, ensurdecer, sair, apertar para falar) faria as duas coisas
                        const auto& cfg = core_->Config();
                        const char* taken_by = nullptr;
                        if (vk == cfg.hotkey_mute_vk) taken_by = "Silenciar microfone";
                        else if (vk == cfg.hotkey_deafen_vk) taken_by = "Ensurdecer áudio";
                        else if (vk == cfg.hotkey_leave_call_vk) taken_by = "Sair da call";
                        else if (cfg.audio.dsp.use_push_to_talk && vk == cfg.audio.ptt_virtual_key) taken_by = "Apertar para falar";
                        if (taken_by) {
                            ShowToast(VirtualKeyName(vk) + " já é o atalho de \"" + taken_by + "\". Escolha outra tecla.",
                                      ToastKind::Error, 3200);
                            sb_capture_ignore_until_ = now_ui + 400; // espera soltar antes de ler de novo
                            break;
                        }
                        SoundboardHotkey hk;
                        hk.vk = vk;
                        hk.guild_id = sb_capture_gid_;
                        hk.sound_key = sb_capture_key_;
                        hk.label = sb_capture_label_;
                        core_->UpdateExtras([&](ExtrasConfig& e) {
                            // Uma tecla = um som; um som = uma tecla
                            e.sb_hotkeys.erase(std::remove_if(e.sb_hotkeys.begin(), e.sb_hotkeys.end(),
                                                              [&](const SoundboardHotkey& h) {
                                                                  return h.vk == vk || h.sound_key == hk.sound_key;
                                                              }),
                                               e.sb_hotkeys.end());
                            if (e.sb_hotkeys.size() < 32) e.sb_hotkeys.push_back(hk);
                        });
                        ShowToast("Atalho " + VirtualKeyName(vk) + " toca \"" + sb_capture_label_ + "\" (funciona com o app em segundo plano).");
                        sb_capture_key_.clear();
                        break;
                    }
                }
            }
        }
    }
    std::string pending_delete;
    std::string pending_delete_label;
    const std::string join_key = core_->JoinSoundKey();
    auto draw_grid = [&](const std::vector<SbTile>& tiles, const char* idp) {
        for (size_t i = 0; i < tiles.size(); ++i) {
            const SbTile& t = tiles[i];
            if (i % 3 != 0) ImGui::SameLine(0, S(8.0f));
            ImGui::PushID(idp);
            ImGui::PushID(static_cast<int>(i));
            const ImVec2 p = ImGui::GetCursorScreenPos();
            const bool clicked = ImGui::InvisibleButton("##t", ImVec2(tile_w, tile_h));
            const bool hov = ImGui::IsItemHovered();
            ImDrawList* d = ImGui::GetWindowDrawList();
            const bool usable = !muted && cooldown == 0;
            d->AddRectFilled(p, ImVec2(p.x + tile_w, p.y + tile_h), usable ? (hov ? kSbTileHov : kSbTile) : kSbTileDis, S(8.0f));
            std::string text = t.emoji.empty() ? t.label : (t.emoji + " " + t.label);
            text = TruncateToWidth(text, tile_w - S(14.0f));
            const ImVec2 ts = ImGui::CalcTextSize(text.c_str());
            d->AddText(ImVec2(p.x + S(7.0f), p.y + (tile_h - ts.y) * 0.5f), usable ? kSbText : kSbTextMuted, text.c_str());
            int hk_vk = 0;
            for (const auto& h : hotkeys) {
                if (h.sound_key == t.key) { hk_vk = h.vk; break; }
            }
            if (hk_vk > 0) {
                const std::string kl = VirtualKeyName(hk_vk);
                const ImVec2 ks = ImGui::CalcTextSize(kl.c_str());
                if (ks.x < tile_w * 0.45f) {
                    d->AddText(ImVec2(p.x + tile_w - ks.x - S(6.0f), p.y + S(2.0f)), kSbTextMuted, kl.c_str());
                }
            }
            if (hov) {
                ImGui::SetMouseCursor(ImGuiMouseCursor_Hand);
                const std::string sub = (t.tooltip.empty() ? std::string{} : t.tooltip + "\n") +
                                        (join_key == t.key ? "Seu som de entrada na call\n" : "") +
                                        "Clique direito: ouvir só pra você, criar atalho ou usar como som de entrada";
                icons::ShowItemTooltip(t.label.c_str(), sub.c_str(), hk_vk > 0 ? VirtualKeyName(hk_vk).c_str() : nullptr);
            }
            if (clicked) {
                const std::string why = core_->PlaySoundboard(gid, t.key);
                if (!why.empty()) ShowToast(why, ToastKind::Error);
            }
            if (BeginMenuPopup("##ctx", 0)) {
                if (ImGui::MenuItem("Ouvir só pra mim")) {
                    const std::string why = core_->PreviewSoundboard(gid, t.key);
                    if (!why.empty()) ShowToast(why, ToastKind::Info);
                }
                if (ImGui::MenuItem(hk_vk > 0 ? "Trocar atalho de teclado" : "Criar atalho de teclado")) {
                    sb_capture_key_ = t.key;
                    sb_capture_label_ = t.label;
                    sb_capture_gid_ = t.key.rfind("builtin:", 0) == 0 ? 0 : gid;
                    sb_capture_ignore_until_ = static_cast<uint32_t>(ImGui::GetTime() * 1000.0) + 250;
                }
                const bool is_join = join_key == t.key;
                if (ImGui::MenuItem(is_join ? "Tirar do som de entrada" : "Usar como som de entrada")) {
                    const std::string k = t.key, lbl = t.label;
                    const uint64_t g = t.key.rfind("builtin:", 0) == 0 ? 0 : gid;
                    core_->UpdateExtras([&](ExtrasConfig& e) {
                        e.join_sound_key = is_join ? std::string{} : k;
                        e.join_sound_label = is_join ? std::string{} : lbl;
                        e.join_sound_guild = is_join ? 0 : g;
                    });
                    ShowToast(is_join ? "Sem som de entrada." : "\"" + lbl + "\" toca quando você entrar numa call.",
                              ToastKind::Success, 2200);
                }
                if (hk_vk > 0 && ImGui::MenuItem("Tirar atalho")) {
                    const std::string k = t.key;
                    core_->UpdateExtras([&](ExtrasConfig& e) {
                        e.sb_hotkeys.erase(std::remove_if(e.sb_hotkeys.begin(), e.sb_hotkeys.end(),
                                                          [&](const SoundboardHotkey& h) { return h.sound_key == k; }),
                                           e.sb_hotkeys.end());
                    });
                }
                if (t.can_delete) {
                    ImGui::Separator();
                    if (ImGui::MenuItem("Apagar som do grupo")) {
                        pending_delete = t.key;
                        pending_delete_label = t.label;
                    }
                }
                ImGui::EndPopup();
            }
            ImGui::PopID();
            ImGui::PopID();
        }
    };

    ImGui::Dummy(ImVec2(0, S(2.0f)));
    // Sem fundo próprio: a lista herdava o fundo quase preto do palco e virava um retângulo escuro dentro do painel
    ImGui::PushStyleColor(ImGuiCol_ChildBg, ImVec4(0, 0, 0, 0));
    ImGui::BeginChild("##sb_scroll", ImVec2(0, std::clamp(room_h - S(112.0f), S(90.0f), S(330.0f))), false);
    ImGui::PopStyleColor();
    if (font_small_) ImGui::PushFont(font_small_);
    ImGui::TextColored(ImGui::ColorConvertU32ToFloat4(kSbTextMuted), "PADRÃO");
    if (font_small_) ImGui::PopFont();
    draw_grid(builtin, "b");
    ImGui::Dummy(ImVec2(0, S(6.0f)));
    if (font_small_) ImGui::PushFont(font_small_);
    ImGui::TextColored(ImGui::ColorConvertU32ToFloat4(kSbTextMuted), "DO GRUPO (%zu/%zu)", custom.size(), kSoundboardMaxPerGuild);
    if (font_small_) ImGui::PopFont();
    if (!core_->HasSoundboardList(gid)) {
        ImGui::TextColored(ImGui::ColorConvertU32ToFloat4(kSbTextMuted), "Carregando...");
    } else if (custom.empty()) {
        ImGui::TextColored(ImGui::ColorConvertU32ToFloat4(kSbTextMuted), "Nenhum som ainda. Adicione o primeiro!");
    } else {
        draw_grid(custom, "c");
        if (font_small_) ImGui::PushFont(font_small_);
        ImGui::TextColored(ImGui::ColorConvertU32ToFloat4(kSbTextMuted), "Clique direito num som seu para apagar.");
        if (font_small_) ImGui::PopFont();
    }
    ImGui::EndChild();

    if (!pending_delete.empty()) {
        const std::string sid = pending_delete;
        RequestConfirm("Apagar som", "Apagar o som \"" + pending_delete_label + "\" do grupo? Ele some para todo mundo.",
                       "Apagar", [this, gid, sid]() { core_->DeleteSoundboardSound(gid, sid); }, kConfirmSoundboard);
    }

    ImGui::Dummy(ImVec2(0, S(2.0f)));
    ImGui::BeginDisabled(custom.size() >= kSoundboardMaxPerGuild);
    if (ImGui::Button("+ Adicionar som", ImVec2(-1, 0))) {
        sb_add_mode_ = true;
        sb_add_error_.clear();
    }
    ImGui::EndDisabled();
    RenderConfirmModal(kConfirmSoundboard);
    ImGui::EndPopup();
}

} // namespace velox
