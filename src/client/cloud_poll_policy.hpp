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

} // namespace velox
