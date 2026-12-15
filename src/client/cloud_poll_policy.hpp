#pragma once

#include <cstdint>

namespace velox {

// De quanto em quanto tempo o cliente fala com o Supabase. Fica separado para os testes conferirem sem rede.

// Sinal "estou online". Os amigos (inclusive em versões antigas) mostram offline depois de 100 s sem ele:
// 70 s deixa folga para uma falha, que é repetida 15 s depois.
constexpr uint32_t kFriendOnlineWindowMs = 100000;
inline uint32_t PresenceHeartbeatDelayMs(bool last_ok) {
    return last_ok ? 70000u : 15000u;
}

// Lista de amigos e pedidos. Só a aba Amigos aberta mostra quem está online; com ela fechada basta saber de
// pedido novo, e na bandeja menos ainda. Ao abrir a janela ou a aba, o que estiver vencido é buscado na hora.
inline uint32_t FriendsPollIntervalMs(bool window_visible, bool friends_open) {
    if (!window_visible) return 180000u;
    return friends_open ? 20000u : 60000u;
}

} // namespace velox
