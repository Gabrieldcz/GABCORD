#pragma once

#include <algorithm>
#include <cstdint>

namespace velox {

// De quanto em quanto tempo o cliente fala com o Supabase. Fica separado para os testes conferirem sem rede.

// Sinal "estou online". Os amigos (inclusive em versões antigas) mostram offline depois de 100 s sem ele:
// 70 s deixa folga para uma falha, que é repetida 15 s depois.
constexpr uint32_t kFriendOnlineWindowMs = 100000;
inline uint32_t PresenceHeartbeatDelayMs(bool last_ok) {
    return last_ok ? 70000u : 15000u;
}

// O sinal só serve para quem não me vê pelo servidor do GABCORD. Conectado nele, apareço na lista de quem está lá
// para todo amigo que também está (a 1.9.1 já preferia essa lista à do Supabase). Fora dele (queda, servidor
// reiniciando) o sinal volta na hora. Com o sinal parado a thread acorda de 30 em 30 s para notar a queda.
inline bool PresenceHeartbeatNeeded(bool invisible, bool server_live) { return !invisible && !server_live; }
constexpr uint32_t kServerLiveRecheckMs = 30000;

// Lista de amigos e pedidos. Só a aba Amigos aberta mostra quem está online; com ela fechada basta saber de
// pedido novo, e na bandeja menos ainda. Ao abrir a janela ou a aba, o que estiver vencido é buscado na hora.
// Conectado a um servidor que avisa de amizade mudada (friend_events), pedido e aceite chegam na hora pelo aviso
// e a consulta fica só para o aviso que não veio (de quem ainda está na 1.9.1, por exemplo).
inline uint32_t FriendsPollIntervalMs(bool window_visible, bool friends_open, bool friend_events = false) {
    if (friend_events) {
        if (!window_visible) return 600000u;
        return friends_open ? 60000u : 300000u;
    }
    if (!window_visible) return 180000u;
    return friends_open ? 20000u : 60000u;
}

// Aviso de amizade mudada: confere logo, mas no máximo uma vez a cada 3 s (vários avisos juntos viram uma consulta)
constexpr uint32_t kFriendEventMinGapMs = 3000;

// Quem está online e o perfil completo dos amigos só aparecem na aba Amigos aberta, com a janela à vista. Fora
// dela a consulta só procura pedido novo ou amizade aceita, e o resto é buscado na hora em que a aba abre.
inline bool FriendsDetailsWanted(bool window_visible, bool friends_open) { return window_visible && friends_open; }

// Depois de erros seguidos o intervalo dobra até 10 min, com ±20% de variação para os clientes não voltarem
// todos no mesmo instante quando a nuvem cai. jitter_pct vem de um sorteio entre -20 e 20.
inline uint32_t CloudBackoffMs(uint32_t interval_ms, uint32_t errors, int jitter_pct) {
    if (errors == 0) return interval_ms;
    const uint64_t grown = static_cast<uint64_t>(interval_ms) << std::min<uint32_t>(errors, 8u);
    const uint64_t capped = std::min<uint64_t>(grown, 600000u);
    return static_cast<uint32_t>(capped * static_cast<uint64_t>(100 + std::clamp(jitter_pct, -20, 20)) / 100u);
}

// Renovação do login recusada pela nuvem: quase sempre é definitiva, então tenta em 5, 10, 20, 40 e 60 min
inline uint32_t RefusedRefreshDelayMs(uint32_t refusals) {
    const uint32_t step = std::min<uint32_t>(refusals > 0 ? refusals - 1 : 0, 4u);
    return std::min<uint32_t>(300000u << step, 3600000u);
}

// Espera depois da última edição do perfil antes de gravar na nuvem
constexpr uint32_t kProfilePushDelayMs = 1500;

} // namespace velox
