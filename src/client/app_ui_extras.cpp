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

} // namespace velox
