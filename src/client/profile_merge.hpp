#pragma once

#include "client/client_config.hpp"
#include "common/supabase_client.hpp"

#include <cstdint>
#include <string>

namespace velox {

// Perfil que fica valendo neste PC depois de um login: junta o que está no config com o que a nuvem mandou
struct ProfileMerge {
    std::string username;
    uint32_t accent_color = 0;
    uint32_t banner_color = 0;
    std::string custom_status;
    std::string bio;
    bool is_app_owner = false;
    std::string previous_owner;  // conta dona do perfil que estava neste PC ("" = não se sabe)
    bool other_account = false;  // o perfil que estava aqui é de outra pessoa
};

inline ProfileMerge MergeCloudProfile(const ClientConfig& c, const SupabaseAuthResult& r) {
    ProfileMerge m;
    m.previous_owner = c.profile_uuid.empty() ? c.cached_cloud_uuid : c.profile_uuid;
    m.other_account = !m.previous_owner.empty() && m.previous_owner != r.user_uuid;
    m.is_app_owner = r.is_app_owner;
    const std::string cloud_name = r.display_name.empty() ? r.handle : r.display_name;

    if (m.other_account) {
        const ClientConfig novo; // nada da conta anterior: nome, cores, status e bio saem do zero
        m.username = cloud_name.empty() ? novo.username : cloud_name;
        m.accent_color = r.profile_loaded ? r.accent_color & 0xFFFFFFu : novo.accent_color;
        m.banner_color = r.profile_loaded ? r.banner_color & 0xFFFFFFu : novo.banner_color;
        m.custom_status = r.custom_status;
        m.bio = r.bio;
        return m;
    }

    m.username = c.username;
    m.accent_color = c.accent_color;
    m.banner_color = c.banner_color;
    m.custom_status = c.custom_status;
    m.bio = c.bio;
    const bool known = m.previous_owner == r.user_uuid; // o perfil daqui é mesmo desta conta
    if (!r.profile_loaded) {
        // O login valeu mas o perfil não veio (a rede caiu no meio): "r" traz só os valores de fábrica
        if (known) m.is_app_owner = c.cached_is_app_owner;
        else if (!cloud_name.empty()) m.username = cloud_name;
        return m;
    }
    if (c.profile_pending && known) return m; // a edição daqui é mais nova que a nuvem: sobe assim que der
    if (!cloud_name.empty()) m.username = cloud_name;
    m.accent_color = r.accent_color & 0xFFFFFFu;
    m.banner_color = r.banner_color & 0xFFFFFFu;
    // Config de versão antiga não diz de quem é o perfil: vazio na nuvem pode ser só um envio que falhou lá atrás
    const bool trust_empty = !c.profile_uuid.empty();
    if (trust_empty || !r.custom_status.empty()) m.custom_status = r.custom_status;
    if (trust_empty || !r.bio.empty()) m.bio = r.bio;
    return m;
}

} // namespace velox
