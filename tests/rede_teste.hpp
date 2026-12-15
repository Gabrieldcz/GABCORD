#pragma once

#include "client/client_core.hpp"

#include <functional>
#include <mutex>
#include <string>
#include <utility>

namespace velox {

// Acesso dos testes ao que a interface não usa: voz sem microfone, login sem internet
struct RedeTeste {
    static void Login(ClientCore& c) {
        std::lock_guard<std::mutex> lk(c.state_mtx_);
        c.authenticated_ = true; // sem conta não há reconexão automática
    }
    static void Voz(ClientCore& c, const uint8_t* data, size_t len, uint32_t seq) { c.SendVoiceFrame(data, len, seq, true); }
    static void AoReceber(ClientCore& c, std::function<void(uint32_t, uint32_t, const uint8_t*, size_t)> fn) {
        c.voice_rx_tap_ = std::move(fn); // antes de conectar: a thread de UDP lê sem trava
    }
    static void NuvemEm(ClientCore& c, const std::string& url) {
        std::lock_guard<std::mutex> lk(c.state_mtx_);
        c.auth_config_.supabase_url = url;
        c.auth_config_.supabase_anon_key = "chave-de-teste";
    }
    // Resposta de login como a que a thread da nuvem entrega
    static void Entra(ClientCore& c, const SupabaseAuthResult& r, bool silencioso = false) {
        c.ApplySupabaseAuthResult(r, silencioso);
        c.auto_resume_pending_.store(false); // nenhum teste conecta no servidor de verdade
    }
    static void ConfigCarregada(ClientCore& c) { c.config_loaded_ = true; } // só com a pasta de dados trocada
    static void Edita(ClientCore& c, std::function<void(ClientConfig&)> fn) { c.EditConfig(std::move(fn)); }
    static void AplicaEdicoes(ClientCore& c) { c.ApplyPendingConfigEdits(); }
    // Servidor do tamanho do GABCORD de verdade, com folga: 40 membros, 12 online, 25 amigos
    static void EncheEstado(ClientCore& c) {
        std::lock_guard<std::mutex> lk(c.state_mtx_);
        GuildInfo g;
        g.id = 1;
        g.name = "GABCORD";
        for (uint64_t i = 1; i <= 20; ++i) g.channels.push_back({i, 1, "canal-numero-" + std::to_string(i), ChannelType::Text, "assunto do canal"});
        for (uint64_t i = 1; i <= 6; ++i) g.roles.push_back({i, "Cargo " + std::to_string(i), 0x99AAB5, 1, 0, false, false});
        const std::string hash(16, 'a');
        for (uint64_t i = 1; i <= 40; ++i) {
            GuildMemberRecord m;
            m.account_id = i;
            m.handle = "pessoa_" + std::to_string(i);
            m.username = "Pessoa numero " + std::to_string(i);
            m.custom_status = "jogando alguma coisa com a galera";
            m.bio = std::string(120, 'b');
            m.avatar_hash = m.banner_hash = hash;
            g.members.push_back(m);
            g.member_roles.push_back({i, {1, 2}});
            if (i <= 12) {
                PeerInfo p;
                p.id = static_cast<uint32_t>(i);
                p.account_id = i;
                p.handle = m.handle;
                p.username = m.username;
                p.custom_status = m.custom_status;
                p.bio = m.bio;
                p.avatar_hash = p.banner_hash = hash;
                p.activity = "Jogando Counter-Strike 2";
                c.peers_.push_back(p);
            }
            if (i <= 25) {
                FriendEntry f;
                f.account_id = i;
                f.handle = m.handle;
                f.display_name = m.username;
                f.bio = m.bio;
                f.custom_status = m.custom_status;
                f.avatar_hash = hash;
                c.friends_.push_back(f);
            }
        }
        c.guilds_ = {g};
        c.self_peer_id_ = 1;
        c.conn_state_ = ConnectionState::Connected;
    }
    static void Fala(ClientCore& c, size_t i, bool on) { // o que o servidor manda quando alguém começa ou para de falar
        std::lock_guard<std::mutex> lk(c.state_mtx_);
        c.peers_[i].speaking = on;
        c.BumpStateVersion();
    }
    static void MudaCanal(ClientCore& c, const std::string& nome) {
        std::lock_guard<std::mutex> lk(c.state_mtx_);
        c.guilds_[0].channels[0].name = nome;
        c.BumpStateVersion();
    }
    static std::string Uuid(ClientCore& c) {
        std::lock_guard<std::mutex> lk(c.state_mtx_);
        return c.self_account_.cloud_uuid;
    }
};

} // namespace velox
