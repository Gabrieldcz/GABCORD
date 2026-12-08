// Recursos extras da interface: confirmação antes de ações sem volta e outros complementos
// que ficam fora do app_ui.cpp para não misturar com o resto do layout.

#include "client/app_ui.hpp"
#include "client/app_ui_shared.hpp"
#include "client/ui_icons.hpp"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>

namespace velox {

// ============================================================================
// Confirmação "Tem certeza?"
// ============================================================================

void AppUI::RequestConfirm(const std::string& title, const std::string& body, const std::string& confirm_label,
                           std::function<void()> action, int host) {
    if (!action) return;
    confirm_title_ = title.empty() ? std::string("Tem certeza?") : title;
    confirm_body_ = body;
    confirm_btn_ = confirm_label.empty() ? std::string("Confirmar") : confirm_label;
    confirm_action_ = std::move(action);
    confirm_host_ = host;
    confirm_open_req_ = true;
    modal_ignore_outside_until_ms_ = NowSteadyMs() + 250u;
}

void AppUI::RenderConfirmModal(int host) {
    if (!confirm_action_ || confirm_host_ != host) return;
    // O título visível muda, o id (depois de ###) é sempre o mesmo
    const std::string popup_id = "Tem certeza?###gab_confirm";
    if (confirm_open_req_) {
        ImGui::OpenPopup(popup_id.c_str());
        confirm_open_req_ = false;
    }
    bool should_close = false;
    if (!BeginCleanModal(popup_id.c_str(), ImVec2(440.0f, 0.0f), should_close, true, true, true)) {
        // Fechado por fora (outro popup tomou o lugar): esquece a ação pendente
        if (!ImGui::IsPopupOpen(popup_id.c_str())) confirm_action_ = nullptr;
        return;
    }
    const ui::Palette pal = ui::Pal();
    if (font_title_) ImGui::PushFont(font_title_);
    ImGui::TextColored(ImGui::ColorConvertU32ToFloat4(pal.text_primary), "%s", confirm_title_.c_str());
    if (font_title_) ImGui::PopFont();
    ImGui::Dummy(ImVec2(0, S(4.0f)));
    ImGui::PushTextWrapPos(ImGui::GetCursorPosX() + ImGui::GetContentRegionAvail().x);
    ImGui::TextColored(ImGui::ColorConvertU32ToFloat4(pal.text_secondary), "%s", confirm_body_.c_str());
    ImGui::PopTextWrapPos();
    ImGui::Dummy(ImVec2(0, S(12.0f)));

    const float bw = (ImGui::GetContentRegionAvail().x - S(10.0f)) * 0.5f;
    bool do_it = false;
    if (ImGui::Button("Cancelar##cf_no", ImVec2(bw, S(36.0f)))) should_close = true;
    if (ImGui::IsItemHovered()) ImGui::SetMouseCursor(ImGuiMouseCursor_Hand);
    ImGui::SameLine(0, S(10.0f));
    ui::PushDangerBtn();
    if (ImGui::Button((confirm_btn_ + "##cf_yes").c_str(), ImVec2(bw, S(36.0f)))) do_it = true;
    if (ImGui::IsItemHovered()) ImGui::SetMouseCursor(ImGuiMouseCursor_Hand);
    ui::PopDangerBtn();
    // Enter confirma (o foco começa no modal, então não dispara por engano vindo do chat)
    if (!ImGui::IsWindowAppearing() && ImGui::IsKeyPressed(ImGuiKey_Enter, false)) do_it = true;

    if (do_it) {
        auto act = std::move(confirm_action_);
        confirm_action_ = nullptr;
        ImGui::CloseCurrentPopup();
        ImGui::EndPopup();
        if (act) act();
        return;
    }
    if (should_close) {
        confirm_action_ = nullptr;
        ImGui::CloseCurrentPopup();
    }
    ImGui::EndPopup();
}

// ============================================================================
// Notificações por canal
// ============================================================================

void AppUI::RenderChannelNotifyMenuItems(uint64_t channel_id) {
    if (!core_ || channel_id == 0) return;
    const int mode = core_->ChannelNotifyMode(channel_id);
    const ui::Palette pal = ui::Pal();
    if (font_small_) ImGui::PushFont(font_small_);
    ImGui::TextColored(ImGui::ColorConvertU32ToFloat4(pal.text_muted), "NOTIFICAÇÕES DO CANAL");
    if (font_small_) ImGui::PopFont();
    if (ImGui::MenuItem("Tudo", nullptr, mode == kNotifyAll)) core_->SetChannelNotifyMode(channel_id, kNotifyAll);
    if (ImGui::MenuItem("Só menções", nullptr, mode == kNotifyMentions)) core_->SetChannelNotifyMode(channel_id, kNotifyMentions);
    if (ImGui::MenuItem("Silenciar", nullptr, mode == kNotifyNone)) core_->SetChannelNotifyMode(channel_id, kNotifyNone);
    ImGui::Separator();
}

void AppUI::UpdateViewedChannel() {
    if (!core_) return;
    const bool viewing_text = !viewing_friends_ && !viewing_voice_stage_ && selected_text_channel_id_ != 0;
    core_->SetViewedChannel(viewing_text ? selected_text_channel_id_ : 0);
}

// ============================================================================
// GABBOT: card "Tocando agora"
// ============================================================================

void AppUI::RenderBotNowPlayingCard(const PeerInfo& bot, const ClientSnapshot& snap, uint64_t guild_id, float avail_w) {
    const ui::Palette pal = ui::Pal();
    const bool can_ctl = snap.active_voice_channel_id != 0 && snap.active_voice_channel_id == bot.voice_channel_id;
    ImGui::PushID(static_cast<int>(bot.id ^ 0x5A5Au));
    ImGui::SetCursorPosX(S(26.0f));
    const float w = std::max(S(120.0f), avail_w - S(36.0f));
    ImGui::PushStyleColor(ImGuiCol_ChildBg, ImGui::ColorConvertU32ToFloat4(pal.card_inner_bg));
    ImGui::PushStyleVar(ImGuiStyleVar_ChildRounding, S(8.0f));
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(S(8.0f), S(6.0f)));
    ImGui::BeginChild("##np", ImVec2(w, 0), ImGuiChildFlags_AutoResizeY | ImGuiChildFlags_AlwaysUseWindowPadding,
                      ImGuiWindowFlags_NoScrollbar | ImGuiWindowFlags_NoScrollWithMouse);
    if (font_small_) ImGui::PushFont(font_small_);
    ImGui::TextColored(ImGui::ColorConvertU32ToFloat4(bot.np_paused ? pal.amber : pal.green), "%s",
                       bot.np_paused ? "PAUSADO" : "TOCANDO AGORA");
    if (font_small_) ImGui::PopFont();
    const std::string title = bot.np_title.empty() ? std::string("Carregando...") : bot.np_title;
    const float inner = w - S(16.0f);
    ImGui::TextUnformatted(TruncateToWidth(title, inner).c_str());
    if (ImGui::IsItemHovered() && ImGui::CalcTextSize(title.c_str()).x > inner) ImGui::SetTooltip("%s", title.c_str());
    if (font_small_) ImGui::PushFont(font_small_);
    std::string sub = bot.np_by.empty() ? std::string{} : ("pedido por " + bot.np_by);
    if (bot.np_queue > 0) sub += (sub.empty() ? "" : " · ") + std::to_string(bot.np_queue) + " na fila";
    if (!sub.empty()) ImGui::TextColored(ImGui::ColorConvertU32ToFloat4(pal.text_muted), "%s", TruncateToWidth(sub, inner).c_str());
    if (font_small_) ImGui::PopFont();

    ImGui::BeginDisabled(!can_ctl);
    const float bw = (inner - S(8.0f)) / 3.0f;
    if (ImGui::Button(bot.np_paused ? "Continuar" : "Pausar", ImVec2(bw, 0))) {
        core_->SendBotControl(guild_id, bot.np_paused ? "resume" : "pause");
    }
    ImGui::SameLine(0, S(4.0f));
    if (ImGui::Button("Pular", ImVec2(bw, 0))) core_->SendBotControl(guild_id, "skip");
    ImGui::SameLine(0, S(4.0f));
    ui::PushDangerBtn();
    if (ImGui::Button("Parar", ImVec2(bw, 0))) core_->SendBotControl(guild_id, "stop");
    ui::PopDangerBtn();
    int vol = bot_vol_drag_ >= 0 ? bot_vol_drag_ : bot.np_volume;
    ImGui::SetNextItemWidth(inner);
    if (ImGui::SliderInt("##npvol", &vol, 0, 200, "Volume %d%%")) bot_vol_drag_ = vol;
    if (ImGui::IsItemDeactivatedAfterEdit()) {
        core_->SendBotControl(guild_id, "volume", vol); // manda só ao soltar (não inunda o servidor)
        bot_vol_drag_ = -1;
    } else if (!ImGui::IsItemActive()) {
        bot_vol_drag_ = -1;
    }
    ImGui::EndDisabled();
    if (!can_ctl && ImGui::IsWindowHovered(ImGuiHoveredFlags_AllowWhenDisabled | ImGuiHoveredFlags_ChildWindows)) {
        ImGui::SetTooltip("Entre na call do GABBOT para controlar a música");
    }
    ImGui::EndChild();
    ImGui::PopStyleVar(2);
    ImGui::PopStyleColor();
    ImGui::Dummy(ImVec2(0, S(2.0f)));
    ImGui::PopID();
}

// ============================================================================
// Chamar a galera pra call
// ============================================================================

void AppUI::RenderCallPingButton() {
    const ui::Palette pal = ui::Pal();
    ImGui::SetCursorPosX(S(26.0f));
    if (font_small_) ImGui::PushFont(font_small_);
    ImGui::PushStyleColor(ImGuiCol_Button, ImVec4(0, 0, 0, 0));
    ImGui::PushStyleColor(ImGuiCol_ButtonHovered, ImGui::ColorConvertU32ToFloat4(pal.hover_row));
    ImGui::PushStyleColor(ImGuiCol_Text, ImGui::ColorConvertU32ToFloat4(pal.blurple_hov));
    if (ImGui::SmallButton("+ Chamar a galera pra call")) core_->SendCallPing();
    ImGui::PopStyleColor(3);
    if (ImGui::IsItemHovered()) {
        ImGui::SetMouseCursor(ImGuiMouseCursor_Hand);
        ImGui::SetTooltip("Avisa quem está online e fora da call (uma vez a cada 2 minutos)");
    }
    if (font_small_) ImGui::PopFont();
}

void AppUI::RenderCallInviteBanner(const ClientSnapshot& snap) {
    ClientCore::CallInvite ci;
    if (!core_ || !core_->GetCallInvite(ci)) return;
    if (snap.active_voice_channel_id == ci.channel_id) {
        core_->DismissCallInvite();
        return;
    }
    const ui::Palette pal = ui::Pal();
    const ImGuiViewport* vp = ImGui::GetMainViewport();
    ImGui::SetNextWindowPos(ImVec2(vp->WorkPos.x + vp->WorkSize.x * 0.5f, vp->WorkPos.y + S(12.0f)), ImGuiCond_Always,
                            ImVec2(0.5f, 0.0f));
    ImGui::PushStyleColor(ImGuiCol_WindowBg, ImGui::ColorConvertU32ToFloat4(pal.card_bg));
    ImGui::PushStyleColor(ImGuiCol_Border, ImGui::ColorConvertU32ToFloat4(pal.blurple));
    ImGui::PushStyleVar(ImGuiStyleVar_WindowRounding, S(10.0f));
    ImGui::PushStyleVar(ImGuiStyleVar_WindowBorderSize, 1.5f);
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(S(14.0f), S(10.0f)));
    const ImGuiWindowFlags fl = ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_AlwaysAutoResize |
                                ImGuiWindowFlags_NoSavedSettings | ImGuiWindowFlags_NoFocusOnAppearing |
                                ImGuiWindowFlags_NoNav | ImGuiWindowFlags_NoMove;
    if (ImGui::Begin("##call_invite", nullptr, fl)) {
        ImGui::Text("%s está chamando pra call", ci.from_name.c_str());
        if (font_small_) ImGui::PushFont(font_small_);
        ImGui::TextColored(ImGui::ColorConvertU32ToFloat4(pal.text_muted), "Canal %s%s%s", ci.channel_name.c_str(),
                           ci.guild_name.empty() ? "" : " · ", ci.guild_name.c_str());
        if (font_small_) ImGui::PopFont();
        ui::PushSuccessBtn();
        if (ImGui::Button("Entrar")) {
            core_->JoinVoiceChannel(ci.guild_id, ci.channel_id);
            core_->DismissCallInvite();
        }
        ui::PopSuccessBtn();
        ImGui::SameLine();
        if (ImGui::Button("Agora não")) core_->DismissCallInvite();
    }
    ImGui::End();
    ImGui::PopStyleVar(3);
    ImGui::PopStyleColor(2);
}

// ============================================================================
// Configurações > Jogo e Avisos
// ============================================================================

void AppUI::RenderExtrasSettings() {
    const ui::Palette pal = ui::Pal();
    ExtrasConfig e = core_->ExtrasSnapshot();
    bool changed = false;
    const float wrap_w = ImGui::GetContentRegionAvail().x;
    auto section = [&](const char* t) {
        ImGui::Dummy(ImVec2(0, S(10.0f)));
        if (font_small_) ImGui::PushFont(font_small_);
        ImGui::TextColored(ImGui::ColorConvertU32ToFloat4(pal.text_muted), "%s", t);
        if (font_small_) ImGui::PopFont();
        ImGui::Dummy(ImVec2(0, S(2.0f)));
    };
    auto hint = [&](const char* t) {
        if (font_small_) ImGui::PushFont(font_small_);
        ImGui::PushTextWrapPos(ImGui::GetCursorPosX() + wrap_w - S(8.0f));
        ImGui::TextColored(ImGui::ColorConvertU32ToFloat4(pal.text_secondary), "%s", t);
        ImGui::PopTextWrapPos();
        if (font_small_) ImGui::PopFont();
    };

    section("JOGO");
    changed |= ImGui::Checkbox("Mostrar \"Jogando ...\" para os amigos", &e.game_detect);
    hint("O GABCORD olha os programas abertos a cada 15 segundos (CS2, VALORANT, LoL, Fortnite...). Só o nome do jogo é enviado.");
    {
        const std::string game = core_->CurrentGameName();
        ImGui::TextColored(ImGui::ColorConvertU32ToFloat4(game.empty() ? pal.text_muted : pal.green), "Agora: %s",
                           game.empty() ? "nenhum jogo aberto" : game.c_str());
    }
    changed |= ImGui::Checkbox("Modo partida", &e.match_mode);
    hint("Com um jogo aberto, as mensagens do chat chegam sem som e sem balão do Windows. Quem chamar você pra call continua aparecendo.");

    section("STATUS");
    changed |= ImGui::Checkbox("Ficar \"Ausente\" sozinho quando eu sair do PC", &e.auto_away);
    if (e.auto_away) {
        int mins = static_cast<int>(e.auto_away_minutes);
        ImGui::SetNextItemWidth(S(260.0f));
        if (ImGui::SliderInt("##away_min", &mins, 5, 60, "depois de %d min sem mexer")) {
            e.auto_away_minutes = static_cast<uint32_t>(mins);
            changed = true;
        }
        hint("Volta para Online sozinho quando você mexer no mouse ou no teclado. Com jogo aberto não fica ausente.");
    }

    section("VOZ (APERTAR PARA FALAR)");
    ImGui::SetNextItemWidth(S(260.0f));
    changed |= ImGui::SliderInt("##ptt_rel", &e.ptt_release_ms, 0, 1000, "continua %d ms depois de soltar");
    changed |= ImGui::Checkbox("Bipe ao apertar e soltar a tecla", &e.ptt_beep);
    hint("Segurar um pouquinho depois de soltar evita cortar o fim da frase. Só vale quando \"Apertar para falar\" está ligado em Voz e Áudio.");

    section("WINDOWS");
    if (start_with_windows_state_ < 0) start_with_windows_state_ = ClientCore::IsStartWithWindows() ? 1 : 0;
    bool sw = start_with_windows_state_ == 1;
    if (ImGui::Checkbox("Iniciar com o Windows", &sw)) {
        if (ClientCore::SetStartWithWindows(sw, e.start_minimized)) start_with_windows_state_ = sw ? 1 : 0;
        else ShowToast("Não consegui mudar o início com o Windows.", ToastKind::Error);
    }
    if (sw) {
        if (ImGui::Checkbox("Abrir escondido na bandeja", &e.start_minimized)) {
            changed = true;
            ClientCore::SetStartWithWindows(true, e.start_minimized);
        }
    }

    section("PRIVACIDADE");
    changed |= ImGui::Checkbox("Modo streamer", &e.streamer_mode);
    hint("Esconde o link de convite, o seu e-mail e o texto das mensagens nos balões do Windows (bom para live).");

    section("CANAIS");
    {
        size_t muted = 0, mentions = 0;
        for (const auto& [cid, m] : e.channel_notify) {
            if (m == kNotifyNone) ++muted;
            else if (m == kNotifyMentions) ++mentions;
        }
        char buf[160];
        std::snprintf(buf, sizeof(buf), "%zu canal(is) silenciado(s) e %zu só com menções. Clique direito num canal de texto para mudar.",
                      muted, mentions);
        hint(buf);
        if (!e.channel_notify.empty() && ImGui::Button("Voltar todos para \"Tudo\"")) {
            core_->UpdateExtras([](ExtrasConfig& x) { x.channel_notify.clear(); });
        }
    }

    if (changed) {
        const bool dragging = ImGui::IsAnyItemActive();
        core_->UpdateExtras([&](ExtrasConfig& x) {
            x.game_detect = e.game_detect;
            x.match_mode = e.match_mode;
            x.auto_away = e.auto_away;
            x.auto_away_minutes = e.auto_away_minutes;
            x.ptt_release_ms = e.ptt_release_ms;
            x.ptt_beep = e.ptt_beep;
            x.start_minimized = e.start_minimized;
            x.streamer_mode = e.streamer_mode;
        }, !dragging);
    }
    if (ImGui::IsItemDeactivatedAfterEdit()) core_->FlushExtrasIfDirty();
}

} // namespace velox
