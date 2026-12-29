#pragma once

#include "audio/wasapi_audio.hpp"
#include "common/types.hpp"

#include <cstdint>
#include <string>
#include <unordered_map>
#include <vector>

namespace velox {

struct SavedServerBookmark {
    std::string name;
    std::string link;
    uint32_t accent_color = 0x5865F2;
    std::string last_transport; // "", "direct", "p2p", "relay"
    bool pinned = false;
};

// Câmera da call (webcam ou qualquer câmera do Windows)
struct CameraSettings {
    std::string device_id;   // link simbólico do dispositivo; vazio = primeira câmera
    std::string device_name; // só para mostrar enquanto a lista não carrega
    int preset = 1;          // 0 = 480p, 1 = 720p, 2 = 1080p
    uint32_t fps = 30;
};

// Retorna true se %LOCALAPPDATA%\GABCORD\server_state.json existe e tem pelo menos 1 guild salva.
bool HasSavedLocalServerFile(const std::string& state_path = "");

// Tokens no client.json: cifrados pela DPAPI do Windows ("dpapi1:<hex>"). Texto puro antigo continua sendo lido.
std::string ProtectConfigSecret(const std::string& plain);
std::string UnprotectConfigSecret(const std::string& stored);

struct ClientConfig {
    std::string username = "Jogador";
    uint32_t accent_color = 0x5865F2;
    uint32_t banner_color = 0x5865F2;
    std::string custom_status;
    std::string bio;
    std::string saved_email;
    std::string session_token;
    std::string supabase_refresh_token;
    // Token cifrado que não abriu (client.json de outro usuário do Windows, DPAPI com problema): fica guardado como
    // veio, para a próxima gravação não apagá-lo, e o app avisa para entrar de novo. Um login novo toma o lugar dele
    std::string sealed_session_token;
    std::string sealed_refresh_token;
    bool HasUnreadableSecrets() const { return !sealed_session_token.empty() || !sealed_refresh_token.empty(); }
    // Identidade da conta autenticada em cache, para abrir direto no app principal em 0ms
    uint64_t cached_account_id = 0;
    std::string cached_cloud_uuid;
    std::string cached_handle;
    bool profile_pending = false; // editado neste PC e ainda não confirmado pela nuvem
    std::string profile_uuid; // conta dona do nome, cores, status, bio e fotos deste PC; continua depois de sair dela
    bool cached_is_app_owner = false;
    std::string last_host = "127.0.0.1";
    uint16_t last_port = kDefaultPort;
    uint16_t host_port = kDefaultPort;
    std::string host_server_name = "GABCORD Squad";
    std::string custom_public_host; // Substituição opcional do host de domínio/relay

    // Persistência de abertura e reconexão automáticas sem emendas, como no Discord
    bool auto_host_local = false;
    std::string active_server_mode; // "", "local" ou "remote"
    std::string last_invite_link;   // Link gabcord://join/... completo do último servidor remoto em que entrou
    uint64_t last_selected_guild_id = 0;

    // Preferências de desempenho, bandeja, presença e aparência (v2.0 / v2.4)
    int config_version = 24;
    bool low_power_mode = false;         // "Modo PC Fraco" das versões antigas: acompanha modo_leve
    bool modo_leve = false;              // Menos animação, menos quadros por segundo e menos efeitos, sempre
    bool modo_leve_com_jogo = true;      // Liga o modo leve sozinho enquanto um jogo estiver aberto
    bool minimize_to_tray = true;
    PresenceStatus presence_status = PresenceStatus::Online;
    int ui_theme = 0;                    // 0=Obsidiana, 1=Meia-noite AMOLED, 2=Ardósia nórdica, 3=Carmesim escuro
    float ui_scale = 1.0f;               // 0.90f .. 1.20f multiplicador de zoom da interface escolhido pelo usuário
    bool chat_sounds_enabled = true;     // Som de notificação próprio para mensagens de chat recebidas
    bool sync_server_theme_colors = true; // Sincroniza os ícones de servidor sem foto e os fades com a cor de destaque do tema ativo

    AudioEngineSettings audio{};
    StreamSettings stream{};
    CameraSettings camera{};

    int hotkey_mute_vk = 0x78;       // F9
    int hotkey_deafen_vk = 0x79;     // F10
    int hotkey_leave_call_vk = 0;    // Sem tecla definida por padrão

    // Preferências de áudio persistentes por conta (account_id -> volume [0..2] / mute local)
    std::unordered_map<uint64_t, float> peer_volumes;
    std::unordered_map<uint64_t, bool> peer_mutes;

    std::vector<SavedServerBookmark> recent_servers;

    void RememberServer(const std::string& name, const std::string& link, uint32_t accent_color = 0x5865F2);
    void SetServerTransport(const std::string& code_or_link, const std::string& transport);
    std::string GetServerTransport(const std::string& code_or_link) const;
    void TogglePinServer(const std::string& link);
    void RemoveSavedServer(const std::string& link);
    bool Load(const std::string& path = "");
    bool Save(const std::string& path = "") const;
    std::string ToText() const; // o conteúdo que o Save grava; vazio se algo deu errado
};

} // namespace velox
