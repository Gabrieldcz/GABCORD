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
    static void Edita(ClientCore& c, std::function<void(ClientConfig&)> fn) { c.EditConfig(std::move(fn)); }
    static void AplicaEdicoes(ClientCore& c) { c.ApplyPendingConfigEdits(); }
    static std::string Uuid(ClientCore& c) {
        std::lock_guard<std::mutex> lk(c.state_mtx_);
        return c.self_account_.cloud_uuid;
    }
};

} // namespace velox
