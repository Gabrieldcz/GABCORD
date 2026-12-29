#pragma once

// Preferências dos recursos extras, guardadas à parte em %LOCALAPPDATA%\GABCORD\recursos.json
// (fora do client.json para não mexer no formato antigo).

#include <cstdint>
#include <string>
#include <unordered_map>
#include <vector>

namespace velox {

struct SoundboardHotkey {
    int vk = 0;               // tecla virtual do Windows
    uint64_t guild_id = 0;    // grupo do som (sons padrão "builtin:..." servem em qualquer grupo)
    std::string sound_key;    // "builtin:..." ou id do som do grupo
    std::string label;        // nome para mostrar
};

struct ExtrasConfig {
    // Notificações
    std::unordered_map<uint64_t, int> channel_notify; // canal -> ChannelNotifyMode (ausente = tudo)
    bool match_mode = true;        // com jogo aberto: sem som de chat e sem balões

    // Jogo
    bool game_detect = true;       // mostra "Jogando ..." sozinho
    bool cs2_gsi = false;          // recebe o placar do CS2 (arquivo de config instalado com o seu OK)
    std::string cs2_gsi_token;     // senha que o CS2 manda junto (o servidorzinho local confere)
    uint16_t cs2_gsi_port = 0;     // porta local escolhida na instalação

    // Chat
    std::unordered_map<uint64_t, uint64_t> last_read; // canal -> id da última mensagem lida

    // Social
    bool auto_away = true;         // "Ausente" depois de 10 min sem mexer no PC
    uint32_t auto_away_minutes = 10;
    bool start_minimized = true;   // ao iniciar com o Windows, abre escondido na bandeja

    // Voz
    int ptt_release_ms = 200;      // continua transmitindo um pouco depois de soltar a tecla
    bool ptt_beep = false;         // bipe ao apertar/soltar

    // Soundboard
    std::vector<SoundboardHotkey> sb_hotkeys;
    // Som de entrada: toca sozinho (na call, para todos) quando você entra num canal de voz. Vazio = nenhum
    std::string join_sound_key;     // "builtin:..." ou id do som do grupo
    uint64_t join_sound_guild = 0;  // grupo do som (0 nos sons padrão, que servem em qualquer grupo)
    std::string join_sound_label;

    // Modo streamer: esconde link de convite, e-mail e o texto das mensagens nos balões
    bool streamer_mode = false;

    bool Load(const std::string& path = "");
    bool Save(const std::string& path = "") const;
    std::string ToText() const; // o conteúdo que o Save grava
    static std::string DefaultPath();

    int NotifyModeFor(uint64_t channel_id) const;
};

} // namespace velox
