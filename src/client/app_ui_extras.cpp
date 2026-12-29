// Recursos extras da interface: confirmação antes de ações sem volta e outros complementos
// que ficam fora do app_ui.cpp para não misturar com o resto do layout.

#include "client/app_ui.hpp"
#include "client/app_ui_shared.hpp"
#include "client/ui_icons.hpp"
#include "common/app_paths.hpp"

#include <imgui_internal.h>

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>

namespace velox {

// ============================================================================
// Ritmo do desenho
// ============================================================================

// O ImGui resolve algumas coisas só no quadro seguinte: a rolagem pedida agora, o tamanho de uma lista que cresceu,
// uma janelinha que acabou de abrir. Com a janela parada esse quadro demorava de 0,5 a 1 s: a mensagem nova
// entrava embaixo, fora da vista, e só depois a conversa descia.
void AppUI::AskRedrawForPending() {
    for (const ImGuiWindow* w : ImGui::GetCurrentContext()->Windows) {
        if (!w->Active || w->SkipItems) continue;
        const float content_h = std::floor(w->DC.CursorMaxPos.y - w->DC.CursorStartPos.y);
        if (w->ScrollTarget.x < FLT_MAX || w->ScrollTarget.y < FLT_MAX || w->Appearing || w->HiddenFramesCannotSkipItems > 0 ||
            (w->ContentSizeExplicit.y == 0.0f && std::fabs(content_h - w->ContentSize.y) > 1.0f)) {
            AskRedrawIn(0);
            break;
        }
    }
    const uint32_t now = NowSteadyMs();
    if (any_rail_animating_) AskRedrawIn(0); // só entra em wants_active_anim_ no quadro que vem
    if (const int32_t rem = static_cast<int32_t>(flash_msg_until_ms_ - now); flash_msg_id_ != 0 && rem > 0) {
        AskRedrawIn(static_cast<uint32_t>(rem)); // a faixa da mensagem para onde você pulou
    }
}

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
    if (!BeginCleanModal(popup_id.c_str(), ImVec2(440.0f, 0.0f), should_close, true, true)) {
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
    // Enter sozinho não confirma: banir, excluir servidor e sair da conta passam por aqui, e quem estava digitando
    // confirmaria sem ler. Pelo teclado, Tab até o botão e Enter (o ImGui aciona o botão destacado).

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
    if (ImGui::IsItemHovered() && ImGui::CalcTextSize(title.c_str()).x > inner) icons::ShowItemTooltip(title.c_str());
    if (font_small_) ImGui::PushFont(font_small_);
    std::string sub = bot.np_by.empty() ? std::string{} : ("pedido por " + bot.np_by);
    if (bot.np_queue > 0) sub += (sub.empty() ? "" : " · ") + std::to_string(bot.np_queue) + " na fila";
    if (!sub.empty()) ImGui::TextColored(ImGui::ColorConvertU32ToFloat4(pal.text_muted), "%s", TruncateToWidth(sub, inner).c_str());
    // Barra de tempo: o servidor manda onde estava e a duração; daqui em diante o app conta sozinho
    if (bot.np_dur_s > 0) {
        const uint32_t pos = BotCardPosition(bot, NowSteadyMs());
        const auto clock = [](uint32_t s) {
            char b[24];
            if (s >= 3600) std::snprintf(b, sizeof(b), "%u:%02u:%02u", s / 3600, (s / 60) % 60, s % 60);
            else std::snprintf(b, sizeof(b), "%u:%02u", s / 60, s % 60);
            return std::string(b);
        };
        const std::string lt = clock(pos), rt = clock(bot.np_dur_s);
        const float lw = ImGui::CalcTextSize(lt.c_str()).x, rw = ImGui::CalcTextSize(rt.c_str()).x;
        const float row_h = ImGui::GetTextLineHeight();
        const ImVec2 p0 = ImGui::GetCursorScreenPos();
        ImDrawList* dl = ImGui::GetWindowDrawList();
        dl->AddText(p0, pal.text_muted, lt.c_str());
        dl->AddText(ImVec2(p0.x + inner - rw, p0.y), pal.text_muted, rt.c_str());
        const float bx0 = p0.x + lw + S(8.0f), bx1 = p0.x + inner - rw - S(8.0f);
        if (bx1 > bx0 + S(10.0f)) {
            const float by = std::round(p0.y + row_h * 0.5f);
            const float frac = std::clamp(static_cast<float>(pos) / static_cast<float>(bot.np_dur_s), 0.0f, 1.0f);
            dl->AddRectFilled(ImVec2(bx0, by - S(2.0f)), ImVec2(bx1, by + S(2.0f)), pal.border_elev, S(2.0f));
            dl->AddRectFilled(ImVec2(bx0, by - S(2.0f)), ImVec2(bx0 + (bx1 - bx0) * frac, by + S(2.0f)),
                              bot.np_paused ? pal.amber : pal.green, S(2.0f));
        }
        ImGui::Dummy(ImVec2(inner, row_h));
    }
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
    // O valor fica ao lado do trilho: dentro dele a bolinha cobre
    ImGui::SetNextItemWidth(inner - ImGui::CalcTextSize("Som 200%").x - S(8.0f));
    if (ImGui::SliderInt("##npvol", &vol, 0, 200, "")) bot_vol_drag_ = vol;
    if (ImGui::IsItemDeactivatedAfterEdit()) {
        core_->SendBotControl(guild_id, "volume", vol); // manda só ao soltar (não inunda o servidor)
        bot_vol_drag_ = vol;
        bot_vol_hold_ms_ = NowSteadyMs();
    } else if (!ImGui::IsItemActive() && bot_vol_drag_ >= 0 &&
               (bot.np_volume == bot_vol_drag_ || NowSteadyMs() - bot_vol_hold_ms_ > 2000u)) {
        bot_vol_drag_ = -1; // o servidor confirmou (ou não respondeu): volta a seguir o volume dele
    }
    ImGui::SameLine(0.0f, S(8.0f));
    ImGui::AlignTextToFramePadding();
    ImGui::Text("Som %d%%", vol);
    ImGui::EndDisabled();
    if (!can_ctl && ImGui::IsWindowHovered(ImGuiHoveredFlags_ChildWindows)) {
        icons::ShowTooltip("Entre na call do GABBOT para controlar a música");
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
        icons::ShowItemTooltip("Avisa quem está online e fora da call (uma vez a cada 2 minutos)");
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
        const float txt_max = std::min(S(420.0f), vp->WorkSize.x - S(80.0f)); // nome comprido não estica o aviso até sair da janela
        ImGui::TextUnformatted((TruncateToWidth(ci.from_name, txt_max - S(150.0f)) + " está chamando pra call").c_str());
        if (font_small_) ImGui::PushFont(font_small_);
        ImGui::TextColored(ImGui::ColorConvertU32ToFloat4(pal.text_muted), "%s",
                           TruncateToWidth("Canal " + ci.channel_name + (ci.guild_name.empty() ? "" : " · ") + ci.guild_name, txt_max).c_str());
        if (font_small_) ImGui::PopFont();
        ui::PushSuccessBtn();
        if (ImGui::Button("Entrar")) {
            core_->JoinVoiceChannel(ci.guild_id, ci.channel_id);
            core_->DismissCallInvite();
            // Abre o palco da call em que entrou (antes a tela ficava no chat, ou em Amigos, sem sinal de que entrou)
            selected_guild_id_ = ci.guild_id;
            viewing_friends_ = false;
            viewing_voice_stage_ = true;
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
    hint("O GABCORD olha os programas abertos a cada 15 segundos (CS2, VALORANT, FiveM, LoL, Fortnite, Forza, Roblox...). Só o nome do jogo é enviado.");
    {
        const std::string game = core_->CurrentGameName();
        ImGui::TextColored(ImGui::ColorConvertU32ToFloat4(game.empty() ? pal.text_muted : pal.green), "Agora: %s",
                           game.empty() ? "nenhum jogo aberto" : game.c_str());
    }
    changed |= ImGui::Checkbox("Modo partida", &e.match_mode);
    hint("Com um jogo aberto, as mensagens do chat chegam sem som e sem balão do Windows. Quem chamar você pra call continua aparecendo.");

    section("SOM DE ENTRADA NA CALL");
    if (e.join_sound_key.empty()) {
        ImGui::TextColored(ImGui::ColorConvertU32ToFloat4(pal.text_muted), "Nenhum");
    } else {
        ImGui::AlignTextToFramePadding();
        ImGui::TextColored(ImGui::ColorConvertU32ToFloat4(pal.green), "%s", e.join_sound_label.c_str());
        ImGui::SameLine(0.0f, S(12.0f));
        if (ImGui::Button("Tirar##join_snd")) {
            core_->UpdateExtras([](ExtrasConfig& x) {
                x.join_sound_key.clear();
                x.join_sound_label.clear();
                x.join_sound_guild = 0;
            });
        }
    }
    hint("Toca para todos da call quando você entra num canal de voz. Para escolher: abra o soundboard na call, clique "
         "direito num som e \"Usar como som de entrada\". Não toca se você entrar mutado.");

    section("STATUS");
    changed |= ImGui::Checkbox("Ficar \"Ausente\" sozinho quando eu sair do PC", &e.auto_away);
    if (e.auto_away) {
        int mins = static_cast<int>(e.auto_away_minutes);
        ImGui::SetNextItemWidth(S(260.0f));
        if (ImGui::SliderInt("##away_min", &mins, 5, 60, "")) {
            e.auto_away_minutes = static_cast<uint32_t>(mins);
            changed = true;
        }
        ImGui::SameLine(0.0f, S(10.0f));
        ImGui::AlignTextToFramePadding();
        ImGui::Text("depois de %d min sem mexer", mins);
        hint("Volta para Online sozinho quando você mexer no mouse ou no teclado. Com jogo aberto não fica ausente.");
    }

    section("VOZ (APERTAR PARA FALAR)");
    ImGui::SetNextItemWidth(S(260.0f));
    changed |= ImGui::SliderInt("##ptt_rel", &e.ptt_release_ms, 0, 1000, "");
    ImGui::SameLine(0.0f, S(10.0f));
    ImGui::AlignTextToFramePadding();
    ImGui::Text("continua %d ms depois de soltar", e.ptt_release_ms);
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

// ============================================================================
// Enquete no chat
// ============================================================================

void AppUI::RenderPollMessage(const ChatMessage& m, uint64_t guild_id, uint64_t channel_id, const ClientSnapshot& snap,
                              float width) {
    PollSpec ps;
    std::string err;
    if (!ParsePollCommand(m.content, ps, err) || !err.empty()) return;
    const ui::Palette pal = ui::Pal();
    const uint64_t my_id = (snap.self_account.account_id != 0)
        ? snap.self_account.account_id
        : (0x8000000000000000ull | static_cast<uint64_t>(snap.self_peer_id));
    std::vector<size_t> counts(ps.options.size(), 0);
    int mine = -1;
    size_t total = 0;
    for (const auto& r : m.reactions) {
        const int oi = PollOptionFromKey(r.emoji);
        if (oi < 0 || static_cast<size_t>(oi) >= counts.size()) continue;
        counts[static_cast<size_t>(oi)] = r.actor_ids.size();
        total += r.actor_ids.size();
        if (std::find(r.actor_ids.begin(), r.actor_ids.end(), my_id) != r.actor_ids.end()) mine = oi;
    }
    const float w = std::min(width, S(440.0f));
    ImGui::BeginGroup();
    if (font_small_) ImGui::PushFont(font_small_);
    ImGui::TextColored(ImGui::ColorConvertU32ToFloat4(pal.text_muted), "ENQUETE");
    if (font_small_) ImGui::PopFont();
    if (font_semibold_) ImGui::PushFont(font_semibold_);
    ImGui::PushTextWrapPos(ImGui::GetCursorPosX() + w);
    ImGui::TextUnformatted(ps.question.c_str());
    ImGui::PopTextWrapPos();
    if (font_semibold_) ImGui::PopFont();
    ImDrawList* d = ImGui::GetWindowDrawList();
    ImGui::PushStyleVar(ImGuiStyleVar_ItemSpacing, ImVec2(ImGui::GetStyle().ItemSpacing.x, S(5.0f)));
    const float row_h = S(30.0f);
    const float x0 = ImGui::GetCursorPosX();
    for (size_t i = 0; i < ps.options.size(); ++i) {
        ImGui::PushID(static_cast<int>(i) + 9100);
        ImGui::SetCursorPosX(x0);
        const ImVec2 p = ImGui::GetCursorScreenPos();
        if (ImGui::InvisibleButton("##opt", ImVec2(w, row_h))) core_->VotePoll(guild_id, channel_id, m.id, static_cast<int>(i));
        const bool hov = ImGui::IsItemHovered();
        if (hov) ImGui::SetMouseCursor(ImGuiMouseCursor_Hand);
        const float frac = total > 0 ? static_cast<float>(counts[i]) / static_cast<float>(total) : 0.0f;
        d->AddRectFilled(p, ImVec2(p.x + w, p.y + row_h), hov ? pal.hover_row : pal.card_inner_bg, S(7.0f));
        if (frac > 0.0f) {
            d->AddRectFilled(p, ImVec2(p.x + std::max(S(8.0f), w * frac), p.y + row_h), ui::Alpha(pal.blurple, 90), S(7.0f));
        }
        if (static_cast<int>(i) == mine) d->AddRect(p, ImVec2(p.x + w, p.y + row_h), pal.blurple, S(7.0f), 0, 1.5f);
        char right[32];
        std::snprintf(right, sizeof(right), "%zu (%d%%)", counts[i], static_cast<int>(std::lround(frac * 100.0f)));
        const ImVec2 rs = ImGui::CalcTextSize(right);
        const std::string label = TruncateToWidth(ps.options[i], w - rs.x - S(30.0f));
        const float ty = p.y + (row_h - ImGui::GetTextLineHeight()) * 0.5f;
        d->AddText(ImVec2(p.x + S(10.0f), ty), pal.text_primary, label.c_str());
        d->AddText(ImVec2(p.x + w - rs.x - S(10.0f), ty), pal.text_secondary, right);
        ImGui::PopID();
    }
    if (font_small_) ImGui::PushFont(font_small_);
    ImGui::SetCursorPosX(x0);
    ImGui::TextColored(ImGui::ColorConvertU32ToFloat4(pal.text_muted), "%zu %s · %s", total, total == 1 ? "voto" : "votos",
                       mine >= 0 ? "clique de novo no seu para tirar" : "clique para votar");
    if (font_small_) ImGui::PopFont();
    ImGui::PopStyleVar();
    ImGui::EndGroup();
}

// ============================================================================
// Comandos "/" e mensagem que não saiu
// ============================================================================

void AppUI::UpdateComposerSuggestions(const ClientSnapshot& snap, const GuildInfo* guild) {
    composer_sugs_.clear();
    composer_sug_enter_ = false;
    const std::string text = buf_chat_input_;
    size_t at = 0, end = 0;
    std::string query;
    if (guild && text.find('@') != std::string::npos &&
        FindMentionQueryAt(text, static_cast<size_t>(std::max(0, composer_.cursor)), at, end)) {
        query = text.substr(at, static_cast<size_t>(composer_.cursor) - at);
        // Só gente deste servidor: antes apareciam pessoas de outros servidores, que nem veem a mensagem.
        // Convidado (sem conta) não está na lista de membros, mas está na conversa.
        std::unordered_set<uint64_t> members;
        for (const auto& m : guild->members) members.insert(m.account_id);
        std::vector<MentionCandidate> people;
        for (const PeerInfo* p : MergeAccountPeers(snap.peers, snap.self_peer_id)) {
            if (IsBotPeerId(p->id)) continue;
            if (p->account_id != 0 && !members.empty() && members.count(p->account_id) == 0) continue;
            // Invisível aparece como desconectado, igual à lista de membros
            const bool hidden = p->id != snap.self_peer_id && p->presence == PresenceStatus::Invisible && p->voice_channel_id == 0;
            people.push_back({!p->handle.empty() ? p->handle : p->username, p->username, !hidden});
        }
        for (const auto& m : guild->members) {
            people.push_back({!m.handle.empty() ? m.handle : m.username, m.username, false});
        }
        for (auto& c : FilterMentions(people, query.substr(1), 7)) {
            composer_sugs_.push_back({"@" + c.token, c.name.empty() ? c.token : c.name,
                                      c.online ? "@" + c.token : "@" + c.token + " · offline", c.online});
        }
        if (std::string("@everyone").compare(0, query.size(), FoldSearchText(query)) == 0) {
            composer_sugs_.push_back({"@everyone", "everyone", "avisa todo mundo do canal", true});
        }
        composer_sug_enter_ = query.size() > 1;
    } else if (guild && FindEmojiQueryAt(text, static_cast<size_t>(std::max(0, composer_.cursor)), at)) {
        query = text.substr(at, static_cast<size_t>(composer_.cursor) - at);
        for (const size_t i : FilterEmojis(query.substr(1), 7)) {
            const std::string e = Utf8FromCodepoint(ChatEmojiCodepoints()[i]);
            composer_sugs_.push_back({e, e + "  :" + ChatEmojiNames()[i].name + ":", "", true});
        }
        composer_sug_enter_ = true;
    } else {
        for (const auto& c : FilterSlashCommands(text, core_->ServerFeatures()))
            composer_sugs_.push_back({c.name, c.usage, c.desc, true});
        query = text;
        at = 0;
        composer_sug_enter_ = text.size() > 1;
    }
    // Já está escrito por inteiro: Enter envia
    for (const auto& s : composer_sugs_) {
        if (FoldSearchText(s.insert) == FoldSearchText(query)) composer_sug_enter_ = false;
    }
    if (composer_sugs_.empty()) {
        composer_sug_closed_at_ = std::string::npos;
    } else if (composer_sug_closed_at_ == at) {
        composer_sugs_.clear();
    } else {
        composer_sug_closed_at_ = std::string::npos;
    }
    if (query != composer_sug_query_ || at != composer_sug_at_) {
        composer_.list_sel = 0;
        composer_.list_moved = false;
        composer_sug_query_ = query;
        composer_sug_at_ = at;
    }
    composer_.list_count = static_cast<int>(composer_sugs_.size());
    composer_.list_sel = std::clamp(composer_.list_sel, 0, std::max(0, composer_.list_count - 1));
}

int AppUI::CompleteSuggestion(std::string& text, int cursor, int index) const {
    if (index < 0 || index >= static_cast<int>(composer_sugs_.size())) return -1;
    const std::string& ins = composer_sugs_[static_cast<size_t>(index)].insert;
    size_t at = 0, end = text.size();
    const size_t cur = std::min(static_cast<size_t>(std::max(0, cursor)), text.size());
    if (ins[0] == '@') {
        if (!FindMentionQueryAt(text, cur, at, end)) return -1;
    } else if (ins[0] != '/') { // emoji
        if (!FindEmojiQueryAt(text, cur, at)) return -1;
        end = cur;
    }
    const bool has_space = end < text.size() && (text[end] == ' ' || text[end] == '\n');
    text = text.substr(0, at) + ins + (has_space ? "" : " ") + text.substr(end);
    return static_cast<int>(at + ins.size() + 1);
}

void AppUI::AcceptSuggestion(int index) {
    std::string text = buf_chat_input_;
    const int at = CompleteSuggestion(text, composer_.cursor, index);
    if (at >= 0 && text.size() < sizeof(buf_chat_input_)) {
        SetComposerText(text);
        composer_.cursor = composer_.sel_start = composer_.sel_end = composer_.set_cursor = at;
    }
    composer_sugs_.clear();
    composer_.list_count = 0;
    composer_.list_moved = false;
    focus_chat_input_ = true;
}

float AppUI::RenderComposerSuggestions(ImVec2 input_min, float max_w) {
    if (composer_sugs_.empty()) return 0.0f;
    const ui::Palette pal = ui::Pal();
    const bool two_lines = composer_sugs_[0].insert[0] == '/'; // comando: uso em cima, explicação embaixo
    const float row_h = two_lines ? S(40.0f) : S(30.0f);
    const float pop_h = static_cast<float>(composer_sugs_.size()) * row_h + S(12.0f);
    const float sobra = ImGui::GetIO().DisplaySize.x - input_min.x - S(8.0f); // na menor janela a lista passava da borda
    const float pop_w = std::min({S(420.0f), std::max(S(240.0f), max_w), sobra});
    ImGui::SetNextWindowPos(ImVec2(input_min.x, input_min.y - pop_h - S(6.0f)), ImGuiCond_Always);
    ImGui::SetNextWindowSize(ImVec2(pop_w, pop_h), ImGuiCond_Always);
    ImGui::PushStyleColor(ImGuiCol_WindowBg, ImGui::ColorConvertU32ToFloat4(pal.card_bg));
    ImGui::PushStyleColor(ImGuiCol_Border, ImGui::ColorConvertU32ToFloat4(pal.border_elev));
    ImGui::PushStyleVar(ImGuiStyleVar_WindowRounding, S(9.0f));
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(S(6.0f), S(6.0f)));
    int clicked = -1;
    if (ImGui::Begin("##ComposerSug", nullptr,
                     ImGuiWindowFlags_NoTitleBar | ImGuiWindowFlags_NoMove | ImGuiWindowFlags_NoResize |
                         ImGuiWindowFlags_NoFocusOnAppearing | ImGuiWindowFlags_NoSavedSettings | ImGuiWindowFlags_NoScrollbar |
                         ImGuiWindowFlags_NoScrollWithMouse | ImGuiWindowFlags_NoNav)) {
        ImDrawList* d = ImGui::GetWindowDrawList();
        const ImGuiIO& io = ImGui::GetIO();
        const bool mouse_moved = io.MouseDelta.x != 0.0f || io.MouseDelta.y != 0.0f;
        ImGui::PushStyleVar(ImGuiStyleVar_ItemSpacing, ImVec2(0.0f, 0.0f));
        for (size_t i = 0; i < composer_sugs_.size(); ++i) {
            const ComposerSuggestion& s = composer_sugs_[i];
            ImGui::PushID(static_cast<int>(i));
            const ImVec2 p = ImGui::GetCursorScreenPos();
            const float rw = ImGui::GetContentRegionAvail().x;
            if (ImGui::InvisibleButton("##s", ImVec2(rw, row_h))) clicked = static_cast<int>(i);
            if (ImGui::IsItemHovered()) {
                ImGui::SetMouseCursor(ImGuiMouseCursor_Hand);
                if (mouse_moved) composer_.list_sel = static_cast<int>(i); // mouse parado não briga com as setas
            }
            if (composer_.list_sel == static_cast<int>(i)) {
                d->AddRectFilled(p, ImVec2(p.x + rw, p.y + row_h), pal.hover_row, S(6.0f));
            }
            const float x = p.x + S(8.0f);
            const ImU32 col = s.online ? pal.text_primary : pal.text_muted;
            if (two_lines) {
                d->AddText(ImVec2(x, p.y + S(3.0f)), col, TruncateToWidth(s.title, rw - S(16.0f)).c_str());
                if (font_small_) ImGui::PushFont(font_small_);
                d->AddText(ImVec2(x, p.y + S(21.0f)), pal.text_muted, TruncateToWidth(s.detail, rw - S(16.0f)).c_str());
                if (font_small_) ImGui::PopFont();
            } else {
                const std::string t = TruncateToWidth(s.title, rw * 0.6f);
                const float tw = ImGui::CalcTextSize(t.c_str()).x;
                d->AddText(ImVec2(x, p.y + (row_h - ImGui::GetTextLineHeight()) * 0.5f), col, t.c_str());
                if (font_small_) ImGui::PushFont(font_small_);
                const std::string sub = TruncateToWidth(s.detail, rw - tw - S(24.0f));
                d->AddText(ImVec2(x + tw + S(8.0f), p.y + (row_h - ImGui::GetTextLineHeight()) * 0.5f), pal.text_muted, sub.c_str());
                if (font_small_) ImGui::PopFont();
            }
            ImGui::PopID();
        }
        ImGui::PopStyleVar();
    }
    ImGui::End();
    ImGui::PopStyleVar(2);
    ImGui::PopStyleColor(2);
    if (clicked >= 0) AcceptSuggestion(clicked);
    return pop_h + S(6.0f);
}

size_t AppUI::PendingFileCount(uint64_t channel_id) const {
    return static_cast<size_t>(std::count_if(pending_files_.begin(), pending_files_.end(),
                                             [&](const PendingFile& f) { return f.channel_id == channel_id; }));
}

bool AppUI::SendPendingFiles(uint64_t guild_id, uint64_t channel_id, const std::string& caption) {
    std::string text = caption;
    bool any = false;
    for (auto it = pending_files_.begin(); it != pending_files_.end();) {
        // O que não deu para abrir fica na fila de anexos, com o motivo no aviso: é só fechar o programa e tentar de novo
        if (it->channel_id != channel_id || core_->UploadChatFile(guild_id, channel_id, it->path, text).empty()) {
            ++it;
            continue;
        }
        any = true;
        text.clear();
        it = pending_files_.erase(it);
    }
    return any;
}

// Cartões dos arquivos que vão com a próxima mensagem
void AppUI::RenderPendingFiles(uint64_t channel_id, float height) {
    const ui::Palette pal = ui::Pal();
    ImGui::BeginChild("##PendingFiles", ImVec2(0, height), false, ImGuiWindowFlags_HorizontalScrollbar | ImGuiWindowFlags_NoScrollWithMouse);
    if (ImGui::IsWindowHovered() && ImGui::GetIO().MouseWheel != 0.0f) ImGui::SetScrollX(ImGui::GetScrollX() - ImGui::GetIO().MouseWheel * S(60.0f));
    ImDrawList* dl = ImGui::GetWindowDrawList();
    const float card_w = S(206.0f), card_h = S(54.0f);
    float x = S(16.0f);
    size_t remove = pending_files_.size();
    for (size_t i = 0; i < pending_files_.size(); ++i) {
        const PendingFile& f = pending_files_[i];
        if (f.channel_id != channel_id) continue;
        ImGui::PushID(static_cast<int>(i) + 9700);
        ImGui::SetCursorPos(ImVec2(x, S(6.0f)));
        const ImVec2 p = ImGui::GetCursorScreenPos();
        const ImVec2 q(p.x + card_w, p.y + card_h);
        ImGui::Dummy(ImVec2(card_w, card_h));
        if (ImGui::IsItemHovered()) ImGui::SetTooltip("%s", f.name.c_str());
        dl->AddRectFilled(p, q, pal.card_bg, S(8.0f));
        dl->AddRect(p, q, pal.border_elev, S(8.0f));
        const ImVec2 b0(p.x + S(6.0f), p.y + S(6.0f)), b1(b0.x + S(42.0f), b0.y + S(42.0f));
        ID3D11ShaderResourceView* srv = nullptr;
        uint32_t iw = 0, ih = 0;
        if (f.is_image) {
            const std::string key = "file:" + f.path;
            const uint32_t side = static_cast<uint32_t>(S(84.0f)); // folga para cortar no quadrado sem borrar
            srv = media_cache_.GetChatPreviewSrv(key, NowSteadyMs(), &iw, &ih);
            if (!srv) media_cache_.Request(MediaKind::Preview, key, side, side);
        }
        dl->AddRectFilled(b0, b1, pal.input_bg, S(6.0f));
        if (srv && iw > 0 && ih > 0) {
            const float cut = std::min(iw, ih) * 0.5f;
            const float cu = cut / static_cast<float>(iw), cv = cut / static_cast<float>(ih);
            dl->AddImageRounded(reinterpret_cast<ImTextureID>(srv), b0, b1, ImVec2(0.5f - cu, 0.5f - cv), ImVec2(0.5f + cu, 0.5f + cv),
                                IM_COL32_WHITE, S(6.0f));
        } else {
            icons::DrawFile(dl, ImVec2((b0.x + b1.x) * 0.5f, (b0.y + b1.y) * 0.5f), S(18.0f), pal.blurple_hov);
        }
        if (font_small_) ImGui::PushFont(font_small_);
        const float tx = b1.x + S(8.0f), tw = q.x - S(30.0f) - tx, lh = ImGui::GetTextLineHeight();
        const float ty = std::round((p.y + q.y) * 0.5f - lh - S(1.0f));
        dl->AddText(ImVec2(tx, ty), pal.text_primary, TruncateToWidth(f.name, tw).c_str());
        dl->AddText(ImVec2(tx, ty + lh + S(2.0f)), pal.text_muted, FormatHumanBytes(f.size).c_str());
        if (font_small_) ImGui::PopFont();
        ImGui::SetCursorScreenPos(ImVec2(q.x - S(28.0f), p.y + (card_h - S(24.0f)) * 0.5f));
        if (icons::IconButton("##pend_x", ImVec2(S(24.0f), S(24.0f)), 0, pal.hover_row,
                              [&](ImDrawList* d, ImVec2 c, bool h) { icons::DrawCloseX(d, c, S(11.0f), h ? pal.text_primary : pal.text_muted); },
                              "Tirar", S(5.0f))) {
            remove = i;
        }
        ImGui::PopID();
        x += card_w + S(8.0f);
    }
    ImGui::EndChild();
    if (remove < pending_files_.size()) {
        pending_files_.erase(pending_files_.begin() + static_cast<ptrdiff_t>(remove));
        focus_chat_input_ = true;
    }
}

void AppUI::RenderUnsentBanner(ImVec2 input_min, float max_w) {
    ClientCore::FailedSend f;
    if (!core_->PeekFailedSend(f)) return;
    const ui::Palette pal = ui::Pal();
    const float pop_w = std::min({S(460.0f), std::max(S(260.0f), max_w), ImGui::GetIO().DisplaySize.x - input_min.x - S(8.0f)});
    ImGui::SetNextWindowPos(ImVec2(input_min.x, input_min.y - S(8.0f)), ImGuiCond_Always, ImVec2(0.0f, 1.0f));
    ImGui::SetNextWindowSize(ImVec2(pop_w, 0), ImGuiCond_Always);
    ImGui::PushStyleColor(ImGuiCol_WindowBg, ImGui::ColorConvertU32ToFloat4(pal.card_bg));
    ImGui::PushStyleColor(ImGuiCol_Border, ImGui::ColorConvertU32ToFloat4(pal.red));
    ImGui::PushStyleVar(ImGuiStyleVar_WindowRounding, S(9.0f));
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(S(10.0f), S(8.0f)));
    if (ImGui::Begin("##UnsentMsg", nullptr,
                     ImGuiWindowFlags_NoTitleBar | ImGuiWindowFlags_NoMove | ImGuiWindowFlags_NoResize |
                         ImGuiWindowFlags_NoFocusOnAppearing | ImGuiWindowFlags_NoSavedSettings |
                         ImGuiWindowFlags_NoScrollbar | ImGuiWindowFlags_AlwaysAutoResize)) {
        ImGui::TextColored(ImGui::ColorConvertU32ToFloat4(pal.red), f.unsure ? "A conexão caiu: esta mensagem pode não ter ido" : "Mensagem não enviada (sem conexão)");
        if (font_small_) ImGui::PushFont(font_small_);
        std::string prev = f.content;
        for (char& c : prev) if (c == '\n' || c == '\r') c = ' ';
        ImGui::TextColored(ImGui::ColorConvertU32ToFloat4(pal.text_secondary), "%s", TruncateToWidth(prev, pop_w - S(24.0f)).c_str());
        if (font_small_) ImGui::PopFont();
        if (ImGui::SmallButton("Tentar de novo")) core_->RetryFailedSend();
        ImGui::SameLine();
        if (ImGui::SmallButton("Copiar")) ImGui::SetClipboardText(f.content.c_str());
        ImGui::SameLine();
        if (ImGui::SmallButton("Descartar")) core_->DropFailedSend();
    }
    ImGui::End();
    ImGui::PopStyleVar(2);
    ImGui::PopStyleColor(2);
}

// ============================================================================
// Atalhos novos
// ============================================================================

void AppUI::HandleExtraShortcuts(const ClientSnapshot& snap) {
    const ImGuiIO& io = ImGui::GetIO();
    // Zoom 90% a 150%
    if (io.KeyCtrl && !io.KeyAlt) {
        const float sc = core_->Config().ui_scale;
        float ns = sc;
        if (ImGui::IsKeyPressed(ImGuiKey_Equal, false) || ImGui::IsKeyPressed(ImGuiKey_KeypadAdd, false)) {
            ns = std::min(1.50f, std::round(sc * 10.0f + 1.0f) / 10.0f);
        } else if (ImGui::IsKeyPressed(ImGuiKey_Minus, false) || ImGui::IsKeyPressed(ImGuiKey_KeypadSubtract, false)) {
            ns = std::max(0.90f, std::round(sc * 10.0f - 1.0f) / 10.0f);
        } else if (ImGui::IsKeyPressed(ImGuiKey_0, false) || ImGui::IsKeyPressed(ImGuiKey_Keypad0, false)) {
            ns = 1.0f;
        }
        if (std::fabs(ns - sc) > 0.001f) {
            core_->Config().ui_scale = ns;
            core_->SaveConfig();
            ShowToast("Zoom " + std::to_string(static_cast<int>(std::lround(ns * 100.0f))) + "% (Ctrl+0 volta ao normal)", 1600);
        }
    }
    // Alt+seta: canal de texto de cima/de baixo
    if (io.KeyAlt && !io.KeyCtrl && selected_guild_id_ != 0 &&
        (ImGui::IsKeyPressed(ImGuiKey_UpArrow, true) || ImGui::IsKeyPressed(ImGuiKey_DownArrow, true))) {
        const int dir = ImGui::IsKeyPressed(ImGuiKey_UpArrow, true) ? -1 : 1;
        for (const auto& g : snap.guilds) {
            if (g.id != selected_guild_id_) continue;
            std::vector<uint64_t> ids;
            for (const auto& ch : g.channels) if (ch.type == ChannelType::Text) ids.push_back(ch.id);
            if (ids.empty()) break;
            auto it = std::find(ids.begin(), ids.end(), selected_text_channel_id_);
            int idx = it == ids.end() ? 0 : static_cast<int>(it - ids.begin()) + dir;
            idx = std::clamp(idx, 0, static_cast<int>(ids.size()) - 1);
            if (ids[static_cast<size_t>(idx)] != selected_text_channel_id_ || viewing_voice_stage_) {
                selected_text_channel_id_ = ids[static_cast<size_t>(idx)];
                viewing_voice_stage_ = false;
                viewing_friends_ = false;
                core_->ConsumeHasUnread(selected_text_channel_id_);
                core_->RequestHistory(g.id, selected_text_channel_id_);
            }
            break;
        }
    }
    // Esc com a lista de @menção ou /comando aberta: fecha só a lista, o texto fica
    if (!composer_sugs_.empty() && composer_.active && ImGui::IsKeyPressed(ImGuiKey_Escape, false)) {
        composer_sug_closed_at_ = composer_sug_at_;
        return;
    }
    // Esc com a busca aberta: fecha a busca (uma coisa de cada vez: não mexe numa janela por cima, não cancela a
    // edição e não marca o canal como lido). Respondendo com o foco no campo, o primeiro Esc cancela a resposta.
    if (show_chat_search_ && !viewing_voice_stage_ && !viewing_friends_ && ImGui::IsKeyPressed(ImGuiKey_Escape, false) &&
        editing_msg_id_ == 0 && (chat_search_active_ || replying_to_msg_id_ == 0) &&
        !core_->Audio().IsVoiceNoteRecording() &&
        !ImGui::IsPopupOpen("", ImGuiPopupFlags_AnyPopupId | ImGuiPopupFlags_AnyPopupLevel)) {
        show_chat_search_ = false;
        chat_search_active_ = false;
        buf_chat_search_[0] = '\0';
        focus_chat_input_ = true;
        return;
    }
    // Esc respondendo uma mensagem: cancela a resposta primeiro (como no Discord); antes só dava pelo X
    if (ImGui::IsKeyPressed(ImGuiKey_Escape, false) && replying_to_msg_id_ != 0 && editing_msg_id_ == 0 &&
        !ImGui::IsPopupOpen("", ImGuiPopupFlags_AnyPopupId | ImGuiPopupFlags_AnyPopupLevel)) {
        replying_to_msg_id_ = 0;
        return;
    }
    // Esc no canal aberto: marca tudo como lido e desce para o fim
    if (ImGui::IsKeyPressed(ImGuiKey_Escape, false) && selected_text_channel_id_ != 0 && !viewing_voice_stage_ &&
        !viewing_friends_ && editing_msg_id_ == 0 &&
        !ImGui::IsPopupOpen("", ImGuiPopupFlags_AnyPopupId | ImGuiPopupFlags_AnyPopupLevel)) {
        core_->ConsumeHasUnread(selected_text_channel_id_);
        new_msgs_after_id_ = 0;
        force_scroll_bottom_ = true;
    }
}

// ============================================================================
// Emojis do chat
// ============================================================================

void AppUI::MergeChatEmojiFont(const ImFontConfig& base_cfg, float base_sz) {
    const char* emo_path = "C:/Windows/Fonts/seguiemj.ttf";
    if (!font_regular_ || GetFileAttributesA(emo_path) == INVALID_FILE_ATTRIBUTES) return;
    static std::vector<ImWchar> ranges;
    if (ranges.empty()) {
        for (uint32_t cp : ChatEmojiCodepoints()) {
            ranges.push_back(static_cast<ImWchar>(cp));
            ranges.push_back(static_cast<ImWchar>(cp));
        }
        ranges.push_back(0);
    }
    ImFontConfig mcfg = base_cfg;
    mcfg.MergeMode = true;
    mcfg.GlyphMinAdvanceX = base_sz;
    ImGui::GetIO().Fonts->AddFontFromFileTTF(emo_path, base_sz, &mcfg, ranges.data());
}

} // namespace velox
