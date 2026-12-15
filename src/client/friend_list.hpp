#pragma once

// Tela de Amigos: o que mostrar de cada amigo. A lista de amizades só sabe "online ou não" e demora a atualizar; quem
// está no mesmo servidor chega com tudo (ausente, na call, jogando), então o amigo mostra o que o servidor diz.
// Sem ImGui: dá para testar.

#include "client/shared_part.hpp"
#include "common/types.hpp"

#include <string>
#include <vector>

namespace velox {

struct FriendRow {
    const FriendEntry* entry = nullptr;
    const PeerInfo* live = nullptr; // a sessão dele neste servidor, se estiver conectado
    bool online = false;
};

// A sessão da conta neste servidor (a da call; senão a do PC; senão a do celular), ou nullptr
const PeerInfo* FindLivePeer(const std::vector<PeerInfo>& peers, uint64_t account_id);
// O amigo no formato do cartão de perfil. Com sessão no servidor vem com o peer dele: volume, transmissão, aparelho
PeerInfo FriendAsPeer(const FriendRow& row);
// "Em call", "Jogando CS2", "Ausente"... na ordem do que mais interessa
std::string FriendStatusText(const FriendRow& row);

// O que mudou entre duas listas e vale um aviso: quem pediu amizade e quem aceitou o pedido que você mandou
struct FriendNews {
    std::vector<std::string> incoming;
    std::vector<std::string> accepted;
};
FriendNews DiffFriends(const std::vector<FriendEntry>& friends_before, const std::vector<FriendRequestEntry>& requests_before,
                       const std::vector<FriendEntry>& friends, const std::vector<FriendRequestEntry>& requests);

class FriendList {
public:
    // Nomes sem acento e ordem alfabética, refeitos só quando a lista muda
    void Sync(const SharedPart<FriendEntry>& friends);
    // Online primeiro, depois por nome. filter já sem acento e em minúsculas ("" = todos); procura no nome e no @usuário
    std::vector<FriendRow> Rows(const std::vector<PeerInfo>& peers, bool only_online, const std::string& filter) const;

private:
    struct Item {
        const FriendEntry* entry;
        std::string name, handle;
    };
    SharedPart<FriendEntry> friends_;
    std::vector<Item> items_;
};

} // namespace velox
