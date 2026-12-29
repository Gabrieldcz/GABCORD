#pragma once

#include "audio/voice_note.hpp"
#include "client/chat_rows.hpp"
#include "client/friend_list.hpp"
#include "client/voice_note_cache.hpp"
#include "client/client_core.hpp"
#include "client/media_cache.hpp"
#include "client/wrapped_input.hpp"
#include "video/video_processor.hpp"

#include <windows.h>
#include <d3d11.h>
#include <imgui.h>

#include <cstdint>
#include <functional>
#include <unordered_set>
#include <memory>
#include <string>
#include <unordered_map>
#include <vector>

namespace velox {

enum class ToastKind : uint8_t {
    Info    = 0,
    Success = 1,
    Error   = 2
};

// Menor janela em que tudo cabe, em pixels da tela. Cresce com a escala do Windows e o zoom do app, sem passar do monitor
SIZE MinWindowSize(HWND hwnd);

class AppUI {
public:
    AppUI() = default;
    ~AppUI();

    bool Init(HWND hwnd, ID3D11Device* device, ID3D11DeviceContext* ctx, ClientCore* core);
    void Shutdown();
    void OnDeviceLost();
    bool OnDeviceRestored(ID3D11Device* device, ID3D11DeviceContext* ctx);
    void OnEnterBackground();
    void OnLongBackground() { media_cache_.ReleaseAll(); } // um minuto escondida: fotos de perfil e banners saem da placa

    void ApplyThemeAndFonts(float dpi_scale = 1.0f);
    void ApplyThemeColors(int theme_id);
    bool ConsumePendingFontRebuild();
    bool ConsumePendingThemeIcon(int& out_theme_id);
    ImVec4 GetClearColor() const;
    void Render();

    void HandleExternalInviteLink(const std::string& link);
    void HandleDroppedFiles(const std::vector<std::string>& utf8_paths);
    bool WantsHighFps() const { return wants_high_fps_; }
    bool WantsActiveAnimation() const { return wants_active_anim_; }
    bool WantsFluidMotion() const; // arrastando algo ou com uma animação curta no meio: segue a taxa do monitor
    // Mudou algo que a tela mostra desde o último Render (estado, alguém começou ou parou de falar)?
    bool HasUndrawnChange() const;
    // Quanto falta para a próxima mudança com hora marcada (0xFFFFFFFF = nenhuma)
    uint32_t MsUntilRedrawDue() const;

private:
    friend struct UiVitrine; // tests/ui_vitrine.cpp: abre cada tela para o PNG e a medida
    float S(float px) const;
    bool BeginCleanModal(const char* name, ImVec2 unscaled_size, bool& out_should_close,
                         bool allow_esc = true, bool no_scrollbar = false);

    bool CreateLogoTexture(ID3D11Device* device, int theme_id = 0);
    uint32_t ResolveServerColorRgb(uint32_t guild_accent_rgb) const;
    ID3D11ShaderResourceView* ResolveMediaSrv(const std::string& hash, bool is_banner, uint32_t now_ms);
    ID3D11ShaderResourceView* ResolveChatPreviewSrv(const std::string& hash, uint32_t now_ms,
                                                    uint32_t* out_w = nullptr, uint32_t* out_h = nullptr, bool large = false);
    void DrawUserAvatar(ImDrawList* dl, ImVec2 center, float radius, uint32_t accent_rgb,
                        const std::string& username, const std::string& avatar_hash,
                        ImFont* initials_font, uint32_t now_ms);
    void DrawProfileBanner(ImDrawList* dl, ImVec2 p0, ImVec2 p1, float top_rounding,
                           uint32_t banner_rgb, const std::string& banner_hash, uint32_t now_ms);
    void DrawProfileCardContent(const PeerInfo& peer, const GuildInfo* active_guild,
                                const ClientSnapshot& snap, bool is_self, bool is_preview,
                                float card_w, uint32_t now_ms, bool& out_close_popout);
    PeerInfo BuildSelfPeerInfo(const ClientSnapshot& snap) const;
    void OpenProfilePopout(const PeerInfo& peer, bool is_self, ImVec2 anchor, bool prefer_left);
    void RenderUserProfilePopout(const ClientSnapshot& snap, const GuildInfo* active_guild);
    void RenderToast(const ImGuiViewport* vp);
    // Popup de menu com espaçamento próprio (não herda o padding zero dos painéis): 0 = clique direito no item,
    // 1 = clique direito na janela, 2 = popup aberto com OpenPopup
    bool BeginMenuPopup(const char* id, int kind, float min_w = 240.0f);
    void RenderAssignRoleMenu(const GuildInfo& guild, const ClientSnapshot& snap, const PeerInfo& peer);
    void RenderUpdateCard(const ClientSnapshot& snap, const ImGuiViewport* vp);
public:
    // Instala a atualização já baixada e reabre o app (chamado também com a janela escondida)
    bool PollReadyUpdate();
private:
    void RenderImageLightbox();

    // Tela de login e modal de configuração
    void RenderAuthScreen(const ClientSnapshot& snap);
    void RenderAuthConfigModal();

    // Telas principais
    void RenderServerRail(const ClientSnapshot& snap);
    void RenderLeftSidebar(const ClientSnapshot& snap, const GuildInfo* active_guild);
    void RenderFloatingUserDock(const ClientSnapshot& snap, float sidebar_h);
    void RenderEmptyCanvas(const ClientSnapshot& snap);
    void RenderFriendsView(const ClientSnapshot& snap);
    void RenderCenterArea(const ClientSnapshot& snap, const GuildInfo* active_guild);
    void RenderChatView(const ClientSnapshot& snap, const GuildInfo* active_guild, const ChannelInfo* active_text_ch);
    void RenderVoiceStage(const ClientSnapshot& snap, const GuildInfo* active_guild, const VideoTelemetry& telem);
    void RenderMemberList(const ClientSnapshot& snap, const GuildInfo* active_guild);
    // Soundboard (app_ui_soundboard.cpp): botão redondo na barra da call + painel de sons
    void RenderSoundboardButton(ImVec2 screen_pos, float size, const ClientSnapshot& snap);
    void PollSoundboardNotices();
    void RenderPeerContextMenu(const PeerInfo& peer, const GuildInfo* active_guild, const ClientSnapshot& snap, bool is_self);

    // Modais estáticos limpos (todos aceitam fechar pelo X, pelo ESC e clicando no fundo fora)
    void RenderCreateOrJoinModal(const ClientSnapshot& snap);
    void RenderInviteModal(const ClientSnapshot& snap, const GuildInfo* active_guild);
    void RenderCreateChannelModal(const GuildInfo* active_guild);
    void RenderEditChannelModal(const GuildInfo* active_guild);
    void RenderServerRolesModal(const ClientSnapshot& snap, const GuildInfo* active_guild);
    // Desenha o texto da mensagem; devolve o link embaixo do mouse (vazio = nenhum)
    std::string RenderChatText(ChatRow& row, const ChatMessage& m, float max_w, bool spoilers_open,
                               const std::string& self_h_low, const std::string& self_u_low);
    void RenderScreenShareModal(const ClientSnapshot& snap);
    void RenderSettingsModal(const ClientSnapshot& snap);
    void RenderMediaCropModal(const ClientSnapshot& snap);
    bool BeginMediaCrop(const std::string& utf8_path, bool is_banner);
    void ReleaseMediaCropResources();
    void RenderQuickSwitcherModal(const ClientSnapshot& snap);
    void DrawSignalBars(ImDrawList* dl, ImVec2 origin, float height, uint32_t rtt_ms, uint8_t loss_pct) const;
    static std::string FormatCallDuration(uint32_t elapsed_ms);
    static void OpenExternalUrl(const std::string& url);

    // Câmera na call (grade de câmeras, tela ampliada, configurações)
    void ToggleCamera(const ClientSnapshot& snap);
    void UpdateCameraTextures(const ClientSnapshot& snap, bool grid_visible);
    void ReleaseCameraTextures();
    ID3D11ShaderResourceView* CameraSrv(uint32_t key, float& out_aspect) const;
    bool RenderCameraFocus(const ClientSnapshot& snap);
    void RenderCameraSettings(const ClientSnapshot& snap);

    void RefreshDevicesAndMonitors();
    void OpenShareModal();
    void OpenSettings();
    void EnsureValidSelections(const ClientSnapshot& snap);
    void ShowToast(const std::string& msg, ToastKind kind = ToastKind::Info, uint32_t duration_ms = 2600);
    void ShowToast(const std::string& msg, uint32_t duration_ms);

    static std::string TruncateToWidth(const std::string& text, float max_px);
    static ImU32 RgbToImU32(uint32_t rgb, uint8_t alpha = 255);
    static ImVec4 RgbToImVec4(uint32_t rgb, float alpha = 1.0f);
    static std::string InitialsOf(const std::string& name);
    static std::string FormatTimeHHMM(int64_t epoch_ms);
    static std::string FormatDateDayLabel(int64_t epoch_ms, int64_t today_day_key, int64_t yesterday_day_key);
    static std::string VirtualKeyName(int vk);
    // Grava a tecla num atalho global sem deixar duas ações na mesma tecla (devolve false se recusou)
    bool AssignHotkeyUnique(int& slot, int vk);

    HWND hwnd_ = nullptr;
    ID3D11Device* device_ = nullptr;
    ClientCore* core_ = nullptr;
    GpuNv12Renderer nv12_renderer_;
    SharedFrameFailures shared_frame_failures_; // quadros direto da placa que não abriram seguidos
    ID3D11DeviceContext* ctx_ = nullptr;
    std::unordered_map<uint32_t, std::unique_ptr<GpuNv12Renderer>> cam_renderers_; // id do peer -> textura da câmera
    std::vector<std::pair<uint32_t, DecodedNv12Frame>> cam_frames_scratch_;
    bool camera_focus_active_ = false;
    uint32_t camera_focus_key_ = 0;
    std::vector<CameraDeviceInfo> cam_devices_;
    bool cam_devices_loaded_ = false;
    bool camera_test_open_ = false;
    MediaTextureCache media_cache_;

    ID3D11Texture2D* logo_tex_ = nullptr;
    ID3D11ShaderResourceView* logo_srv_ = nullptr;
    int logo_tex_theme_ = -1;
    bool pending_theme_icon_sync_ = false;
    int pending_theme_icon_id_ = 0;

    float os_dpi_scale_ = 1.0f;
    float dpi_scale_ = 1.0f;
    int applied_theme_ = -1;
    float applied_ui_scale_ = 1.0f;
    bool pending_font_rebuild_ = false;
    ImFont* font_regular_ = nullptr;
    ImFont* font_semibold_ = nullptr;
    ImFont* font_title_ = nullptr;
    ImFont* font_small_ = nullptr;
    ImFont* font_mono_ = nullptr; // código nas mensagens (nulo se o Windows não tiver a Consolas)

    // Soundboard
    bool sb_panel_open_ = false;
    unsigned int sb_popup_id_ = 0; // painel que já foi aberto (0 = abrir no próximo quadro)
    uint32_t sb_panel_closed_ms_ = 0; // quando o painel fechou (o clique fora que fecha não pode reabrir pelo botão)
    bool sb_add_mode_ = false;
    // Gravando o atalho global de um som do soundboard
    std::string sb_capture_key_;
    std::string sb_capture_label_;
    uint64_t sb_capture_gid_ = 0;
    uint32_t sb_capture_ignore_until_ = 0;
    uint64_t sb_list_requested_guild_ = 0;
    std::string sb_add_file_;
    char sb_add_name_[64] = {};
    int sb_add_emoji_ = 0;
    std::string sb_add_error_;
    bool sb_add_sending_ = false; // envio do som em andamento (trava o botão contra envio duplicado)

    uint64_t selected_guild_id_ = 0;
    uint64_t selected_text_channel_id_ = 0;
    std::string pending_select_guild_name_;
    bool viewing_friends_ = false;
    int friends_tab_ = 0; // 0 = Online, 1 = Todos, 2 = Pendentes, 3 = Adicionar amigo
    bool viewing_voice_stage_ = false;
    bool show_voice_side_chat_ = false;
    bool show_member_list_ = true;
    bool stream_theatre_mode_ = false;
    bool show_stream_stats_ = false;
    bool wants_high_fps_ = false;
    bool wants_active_anim_ = false;
    std::shared_ptr<const ClientSnapshot> drawn_snap_; // estado mostrado no último quadro
    bool drawn_speaking_ = false;
    // Lista de membros já separada em seções (dono, cargos em destaque, em call, online, offline)
    struct MemberSection {
        std::string title;
        ImU32 title_col = 0;
        bool is_offline = false;
        std::vector<const PeerInfo*> peers; // apontam para snap ou offline
    };
    struct MemberListCache {
        std::shared_ptr<const ClientSnapshot> snap;
        const GuildInfo* guild = nullptr;
        size_t online_count = 0;
        std::vector<PeerInfo> offline;
        std::vector<MemberSection> sections;
    } member_list_;
    void BuildMemberList(const ClientSnapshot& snap, const GuildInfo* active_guild);
    bool AnyoneSpeaking(const ClientSnapshot& snap) const;
    void AskRedrawIn(uint32_t ms); // vale para o próximo quadro; o menor pedido ganha
    void AskRedrawForPending();    // fim do Render: o que este quadro deixou para o seguinte
    bool redraw_asked_ = false;
    uint32_t redraw_due_ms_ = 0;
    uint32_t media_arrivals_seen_ = 0;
    uint32_t last_rendered_stream_key_ = 0;
    uint64_t last_active_voice_channel_id_ = 0; // detecta a saída da call por fora (expulso, queda, outro aparelho)
    uint32_t last_audio_topo_ver_ = 0;

    // Categorias recolhíveis da barra lateral
    bool collapse_text_channels_ = false;
    bool collapse_voice_channels_ = false;

    // Estado do chat v2: resposta, edição, busca (Ctrl+F), popover de fixadas, @menções, seletor rápido (Ctrl+K)
    uint64_t replying_to_msg_id_ = 0;
    std::string replying_to_author_;
    std::string replying_to_preview_;
    uint64_t editing_msg_id_ = 0;
    char buf_edit_msg_[2048]{};
    bool focus_edit_input_ = false;
    bool show_chat_search_ = false;
    bool focus_chat_search_ = false;
    bool chat_search_active_ = false; // o campo da busca estava com o foco no quadro anterior
    char buf_chat_search_[128]{};
    int last_search_match_count_ = 0;
    bool show_pinned_popup_ = false;
    bool show_channel_files_popup_ = false;
    bool was_pinned_popup_open_ = false;
    bool was_files_popup_open_ = false;
    uint32_t pinned_popup_closed_ms_ = 0;
    uint32_t files_popup_closed_ms_ = 0;
    int channel_files_filter_ = 0; // 0=Todos, 1=Imagens, 2=Arquivos
    uint64_t reaction_picker_msg_id_ = 0;
    bool open_reaction_picker_ = false;
    ImVec2 reaction_picker_anchor_{0.0f, 0.0f};
    uint64_t hovered_msg_id_ = 0;
    ImVec2 hovered_msg_bar_min_{0.0f, 0.0f};
    ImVec2 hovered_msg_bar_max_{0.0f, 0.0f};
    uint64_t ctx_menu_msg_id_ = 0;
    // Trecho de uma mensagem selecionado com o mouse (Ctrl+C copia)
    uint64_t text_sel_msg_ = 0;
    size_t text_sel_a_ = 0, text_sel_b_ = 0;
    bool text_sel_drag_ = false;
    bool text_sel_blocked_ = false; // neste quadro o clique no feed é de outra coisa (barra de ações, menu aberto)
    std::string text_sel_;
    std::string ctx_menu_link_; // link clicado com o botão direito ("Copiar link")
    bool any_rail_animating_ = false;
    bool fluid_anim_ = false;
    bool modo_leve_ui_ = false; // ClientCore::ModoLeveAtivo() lido uma vez por quadro
    uint32_t copied_code_until_ms_ = 0;
    bool chat_at_bottom_ = true;
    int chat_unread_below_ = 0;
    bool force_scroll_bottom_ = false;
    bool open_edit_channel_modal_ = false;
    uint64_t edit_channel_id_ = 0;
    char buf_edit_ch_name_[37]{};
    char buf_edit_ch_topic_[121]{};
    char buf_quick_status_[65]{};
    bool open_quick_switcher_ = false;
    bool focus_quick_switcher_ = false;
    char buf_quick_switch_[128]{};
    int auth_focus_view_ = -1; // tela de login que já recebeu o foco: 0 entrar, 1 criar conta, 2 código
    bool cfg_nav_scrolls_ = false; // as abas das configurações não couberam na altura no quadro anterior
    float auth_card_h_ = 0.0f; // altura real do cartão de login no quadro anterior
    bool stream_audio_muted_ = false;
    float saved_stream_vol_ = 0.85f;

    // Interpolação suave por guild do hover/seleção na barra de servidores
    std::unordered_map<uint64_t, float> rail_anim_;

    // Gatilhos e estado dos modais
    bool open_create_join_modal_ = false;
    int create_join_tab_ = 0; // 0 = Criar servidor, 1 = Entrar com convite
    bool open_invite_modal_ = false;
    bool open_channel_modal_ = false;
    bool open_roles_modal_ = false;
    bool open_share_modal_ = false;
    bool open_settings_modal_ = false;
    bool open_auth_cfg_modal_ = false;
    bool auto_open_invite_on_connect_ = false;
    bool settings_was_open_ = false;
    bool perfil_avisado_ = false; // já avisou que o perfil mudou e não foi salvo: fechar de novo descarta
    void CarregaCamposDoPerfil();
    bool PerfilMudou() const;
    void SalvaPerfil();
    uint32_t copied_btn_until_ms_ = 0;
    uint32_t modal_ignore_outside_until_ms_ = 0;

    // Estado do lightbox de imagens do chat
    bool open_lightbox_ = false;
    ChatAttachment lightbox_att_{};

    // Estado do modal interativo de recorte/zoom de avatar e banner estilo Discord
    bool open_crop_modal_ = false;
    bool crop_modal_active_ = false;
    bool crop_is_banner_ = false;
    bool crop_is_animated_gif_ = false;
    std::string crop_source_path_;
    uint32_t crop_src_w_ = 0;
    uint32_t crop_src_h_ = 0;
    uint32_t crop_prev_w_ = 0;
    uint32_t crop_prev_h_ = 0;
    ID3D11Texture2D* crop_tex_ = nullptr;
    ID3D11ShaderResourceView* crop_srv_ = nullptr;
    float crop_zoom_ = 1.0f;
    float crop_pan_x_ = 0.0f; // deslocamento em pixels nas coordenadas do palco sem escala
    float crop_pan_y_ = 0.0f;
    bool crop_dragging_ = false;

    VoiceNoteCache voice_notes_;
    std::string pending_autoplay_voice_file_id_; // toca assim que terminar de baixar
    uint64_t voice_rec_guild_id_ = 0;
    uint64_t voice_rec_channel_id_ = 0;

    // Buffers da tela de login e opções de UX
    int auth_mode_ = 0; // 0 = Login, 1 = Cadastro
    bool auth_show_pw_ = false;
    bool auth_show_pw2_ = false;
    char buf_auth_email_[128]{};
    char buf_auth_password_[128]{};
    char buf_auth_password2_[128]{};
    char buf_auth_name_[33]{};
    char buf_auth_handle_[40]{};
    char buf_auth_code_[16]{};

    // Buffers de configuração do login na nuvem (só aparecem enquanto a URL/Key do Supabase ainda não foram compiladas no binário)
    char buf_cfg_sb_url_[192]{};
    char buf_cfg_sb_key_[256]{};

    // Buffers do editor de amigos e cargos
    char buf_add_friend_[128]{};
    char buf_friend_search_[64]{};
    FriendList friend_list_;
    int roles_modal_tab_ = 0; // 0 = Cargos, 1 = Banidos
    uint64_t selected_role_id_ = 0;
    RoleInfo draft_role_{};
    bool draft_role_loaded_ = false;
    std::vector<uint64_t> role_ids_before_create_; // para reconhecer o cargo novo quando o servidor responder
    bool awaiting_new_role_ = false;
    bool focus_role_name_ = false;
    RoleInfo draft_role_sent_{};          // último estado enviado ao servidor (salvamento automático)
    uint32_t draft_role_sent_ms_ = 0;
    uint32_t role_saved_flash_ms_ = 0;
    char buf_role_name_[33]{};
    char buf_ban_search_[64]{};

    // Estado do card de popout de perfil de usuário estilo Discord
    bool profile_popout_just_opened_ = false;
    bool profile_popout_is_self_ = false;
    uint32_t profile_popout_peer_id_ = 0;
    PeerInfo profile_popout_fallback_{};
    ImVec2 profile_popout_anchor_{0.0f, 0.0f};
    bool profile_popout_prefer_left_ = false;
    float profile_popout_last_h_ = 330.0f;

    // Buffers dos formulários
    // Do tamanho que o servidor aceita (mais o zero do fim): com folga, o que passava era cortado sem aviso
    char buf_username_[33]{};
    char buf_custom_status_[65]{};
    char buf_bio_[241]{};
    char buf_join_link_[512]{};
    char buf_new_server_name_[41]{};
    int new_server_color_idx_ = 0;
    int input_host_port_ = kDefaultPort;

    char buf_channel_name_[37]{};
    int new_channel_type_ = 0;

    char buf_chat_input_[2048]{};
    // Lista aberta por cima do campo: @menção ou /comando
    struct ComposerSuggestion {
        std::string insert; // "@gab" ou "/play"
        std::string title;
        std::string detail;
        bool online = true;
    };
    std::vector<ComposerSuggestion> composer_sugs_;
    std::string composer_sug_query_;      // o que foi digitado (mudou = volta para a primeira opção)
    size_t composer_sug_at_ = 0;          // onde começa o que vai ser trocado
    size_t composer_sug_closed_at_ = std::string::npos; // fechada com Esc: não abre de novo neste mesmo @ ou /
    bool composer_sug_enter_ = false;     // Enter completa em vez de enviar
    void UpdateComposerSuggestions(const ClientSnapshot& snap, const GuildInfo* guild);
    float RenderComposerSuggestions(ImVec2 input_min, float max_w); // devolve a altura ocupada
    int CompleteSuggestion(std::string& text, int cursor, int index) const; // nova posição do cursor (-1 = nada a fazer)
    void AcceptSuggestion(int index);
    WrappedInputState composer_;    // campo de mensagem
    WrappedInputState edit_input_;  // campo de editar mensagem
    bool composer_popup_inserted_ = false; // entrou emoji pelo popover: ao fechar, o foco volta para o campo
    // Ctrl+V neste quadro com um texto que não cabe? Chamar antes de desenhar o campo
    static bool PasteTooBig(const WrappedInputState& field, const char* buf, size_t buf_size);
    void AttachTextAsFile(const std::string& text); // texto colado que não cabe na mensagem vira um .txt pendente
    void OpenChatFile(const ChatAttachment& att); // baixado: abre no Windows (programa: pergunta antes). Sumiu: baixa de novo
    // Prévia do anexo de texto, uma aberta por vez
    void ToggleTextPreview(const ChatAttachment& att);
    void RenderTextPreview(const ChatAttachment& att, const std::string& local_path, float w);
    std::string text_preview_id_;   // file_id do que está aberto; vazio = nenhum
    std::string text_preview_path_; // de onde text_preview_ foi lido; vazio = ainda baixando
    std::string text_preview_;
    bool text_preview_cut_ = false;
    void FinishVoiceNote(); // encerra a gravação e manda para o canal onde ela começou
    void InsertIntoComposer(const std::string& piece, bool pad_space);
    void FormatComposer(const char* open, const char* close); // seleção do campo entre os marcadores
    void SetComposerText(const std::string& text);      // troca o texto todo e deixa o cursor no fim
    void BeginEditMessage(const ChatMessage& m);        // abre a edição com o cursor no fim do texto
    ChatRows chat_rows_; // o que já foi calculado de cada mensagem do canal aberto
    std::shared_ptr<const ChannelMessageSnapshot> chat_rows_snap_; // segura a lista para o endereço não ser reaproveitado
    // Arquivos escolhidos, colados ou soltos que ainda não foram: vão junto com a mensagem, ao apertar Enter
    struct PendingFile { uint64_t channel_id = 0; std::string path, name; uint64_t size = 0; bool is_image = false; };
    std::vector<PendingFile> pending_files_;
    size_t PendingFileCount(uint64_t channel_id) const;
    void RenderPendingFiles(uint64_t channel_id, float height);
    bool SendPendingFiles(uint64_t guild_id, uint64_t channel_id, const std::string& caption); // falso: nenhum foi
    std::unordered_map<uint64_t, std::string> chat_drafts_; // texto meio digitado de cada canal
    std::string drafts_owner_; // conta (profile_uuid) dona dos rascunhos
    bool focus_chat_input_ = false;
    uint64_t last_scrolled_channel_id_ = 0;
    size_t last_chat_msg_count_ = 0;
    uint64_t last_chat_tail_id_ = 0;  // id da última mensagem no quadro anterior (para contar só as novas de baixo)
    uint64_t last_chat_head_id_ = 0;  // id da primeira mensagem no quadro anterior (para notar página antiga carregada)
    float last_feed_content_h_ = 0.0f;   // altura do feed, da parte visível e rolagem máxima no quadro anterior:
    float last_feed_h_ = 0.0f;           // se algo cresceu com a conversa no fim, ela continua no fim
    float last_feed_scroll_max_ = 0.0f;
    float last_chat_head_y_ = -1.0f;  // posição dela no feed, para não pular a leitura quando chegam as antigas
    int settings_section_ = 0;
    bool show_share_advanced_ = false;

    std::vector<AudioDeviceInfo> cap_devices_;
    std::vector<AudioDeviceInfo> ren_devices_;
    std::vector<MonitorInfo> monitors_;
    StreamSettings draft_stream_{};
    bool capturing_ptt_key_ = false;
    bool capturing_mute_key_ = false;
    bool capturing_deafen_key_ = false;
    bool capturing_leave_key_ = false;
    uint32_t key_capture_ignore_until_ms_ = 0;

    std::string toast_text_;
    ToastKind toast_kind_ = ToastKind::Info;
    uint32_t toast_until_ms_ = 0;
    uint32_t toast_hold_until_ms_ = 0; // até aqui um aviso que veio do servidor espera a vez

    // ---- Recursos extras (app_ui_extras.cpp) ----
    // Confirmação "Tem certeza?" antes de ações sem volta. host diz onde o modal é desenhado:
    // 0 = raiz da janela, 1 = dentro do modal de cargos, 2 = dentro do painel do soundboard
    enum ConfirmHost { kConfirmRoot = 0, kConfirmRoles = 1, kConfirmSoundboard = 2 };
    void RequestConfirm(const std::string& title, const std::string& body, const std::string& confirm_label,
                        std::function<void()> action, int host = kConfirmRoot);
    void RenderConfirmModal(int host);
    // Itens "Notificações do canal" no menu de clique direito do canal
    void RenderChannelNotifyMenuItems(uint64_t channel_id);
    // Avisa o núcleo qual canal está aberto (som de mensagem não toca nele com a janela em foco)
    void UpdateViewedChannel();
    // Card "Tocando agora" do GABBOT embaixo dele na lista da call
    void RenderBotNowPlayingCard(const PeerInfo& bot, const ClientSnapshot& snap, uint64_t guild_id, float avail_w);
    uint32_t bot_vol_hold_ms_ = 0; // quando o volume do card foi solto
    int bot_vol_drag_ = -1; // volume sendo arrastado no card (-1 = segue o do servidor)
    // "Chamar a galera pra call" embaixo de quem está na sua call
    void RenderCallPingButton();
    // Faixa no topo quando alguém chama você pra call
    void RenderCallInviteBanner(const ClientSnapshot& snap);
    // Configurações > Jogo e Avisos
    void RenderExtrasSettings();
    int start_with_windows_state_ = -1; // -1 = ainda não leu do registro
    // Chat: pular até a mensagem, spoilers revelados, linha "Novas mensagens"
    uint64_t jump_to_msg_id_ = 0;
    uint32_t jump_load_ms_ = 0;       // "Ir até" buscando páginas antigas: hora da última página (0 = não está buscando)
    uint64_t jump_load_head_id_ = 0;  // primeira mensagem carregada na última página pedida
    uint64_t flash_msg_id_ = 0;
    uint32_t flash_msg_until_ms_ = 0;
    std::unordered_set<uint64_t> revealed_spoilers_;
    uint64_t divider_tracked_cid_ = 0;
    uint64_t new_msgs_after_id_ = 0;
    // Enquete: votos e resultado ao vivo no lugar do texto "/enquete ..."
    void RenderPollMessage(const ChatMessage& m, uint64_t guild_id, uint64_t channel_id, const ClientSnapshot& snap, float width);
    // Lista de comandos "/" acima do campo de mensagem
    // Aviso de mensagem que não saiu, com "Tentar de novo"
    void RenderUnsentBanner(ImVec2 input_min, float max_w);
    // Atalhos novos: Ctrl+= / Ctrl+- / Ctrl+0 (zoom), Alt+setas (canal), Esc (marca como lido)
    void HandleExtraShortcuts(const ClientSnapshot& snap);
    // Junta na fonte normal só os ~46 emojis do seletor (Segoe UI Emoji, monocromático)
    void MergeChatEmojiFont(const ImFontConfig& base_cfg, float base_sz);
    bool confirm_open_req_ = false;
    int confirm_host_ = kConfirmRoot;
    std::string confirm_title_;
    std::string confirm_body_;
    std::string confirm_btn_;
    std::function<void()> confirm_action_;
};

} // namespace velox
