#include "client/friend_list.hpp"

#include "common/chat_extras.hpp"

#include <algorithm>

namespace velox {

const PeerInfo* FindLivePeer(const std::vector<PeerInfo>& peers, uint64_t account_id) {
    if (account_id == 0) return nullptr;
    const PeerInfo* best = nullptr;
    const auto score = [](const PeerInfo& p) { return (p.voice_channel_id != 0 ? 4 : 0) + (PeerOnMobile(p) ? 0 : 1); };
    for (const auto& p : peers) {
        if (p.account_id == account_id && (!best || score(p) > score(*best))) best = &p;
    }
    return best;
}

PeerInfo FriendAsPeer(const FriendRow& row) {
    if (row.live) {
        PeerInfo p = *row.live;
        p.online = row.online;
        return p;
    }
    const FriendEntry& f = *row.entry;
    PeerInfo p{};
    p.account_id = f.account_id;
    p.handle = f.handle;
    p.username = f.display_name;
    p.accent_color = f.accent_color;
    p.banner_color = f.banner_color;
    p.custom_status = f.custom_status;
    p.bio = f.bio;
    p.avatar_hash = f.avatar_hash;
    p.banner_hash = f.banner_hash;
    p.online = row.online;
    p.is_app_owner = f.is_app_owner;
    return p;
}

std::string FriendStatusText(const FriendRow& row) {
    if (const PeerInfo* p = row.online ? row.live : nullptr) {
        if (p->streaming) return "Transmitindo a tela";
        if (!p->activity.empty()) return p->voice_channel_id != 0 ? "Em call · " + p->activity : p->activity;
        if (p->voice_channel_id != 0) return "Em call";
        if (!p->custom_status.empty()) return p->custom_status;
        if (p->presence == PresenceStatus::Idle) return "Ausente";
        if (p->presence == PresenceStatus::Dnd) return "Não Perturbe";
        if (PeerOnMobile(*p)) return "No celular";
        return "Online";
    }
    if (!row.entry->custom_status.empty()) return row.entry->custom_status;
    return row.online ? "Online" : "Offline";
}

FriendNews DiffFriends(const std::vector<FriendEntry>& friends_before, const std::vector<FriendRequestEntry>& requests_before,
                       const std::vector<FriendEntry>& friends, const std::vector<FriendRequestEntry>& requests) {
    const auto find = [](const auto& v, uint64_t aid) {
        return std::find_if(v.begin(), v.end(), [&](const auto& e) { return e.account_id == aid; });
    };
    const auto name = [](const auto& e) { return e.display_name.empty() ? "@" + e.handle : e.display_name; };
    FriendNews n;
    for (const auto& r : requests) {
        if (!r.incoming) continue;
        const auto old = find(requests_before, r.account_id);
        if (old == requests_before.end() || !old->incoming) n.incoming.push_back(name(r));
    }
    for (const auto& f : friends) {
        const auto asked = find(requests_before, f.account_id);
        if (asked != requests_before.end() && !asked->incoming && find(friends_before, f.account_id) == friends_before.end()) {
            n.accepted.push_back(name(f));
        }
    }
    return n;
}

void FriendList::Sync(const SharedPart<FriendEntry>& friends) {
    if (friends_.Same(friends)) return;
    friends_ = friends; // segura a lista: os ponteiros de items_ continuam valendo
    items_.clear();
    items_.reserve(friends_.size());
    for (const auto& f : friends_) items_.push_back({&f, FoldSearchText(f.display_name), FoldSearchText(f.handle)});
    std::stable_sort(items_.begin(), items_.end(), [](const Item& a, const Item& b) { return a.name < b.name; });
}

std::vector<FriendRow> FriendList::Rows(const std::vector<PeerInfo>& peers, bool only_online, const std::string& filter) const {
    std::vector<FriendRow> out, off;
    for (const auto& it : items_) {
        if (!filter.empty() && it.name.find(filter) == std::string::npos && it.handle.find(filter) == std::string::npos) continue;
        FriendRow r;
        r.entry = it.entry;
        r.live = FindLivePeer(peers, it.entry->account_id);
        // Invisível conectado é offline para os outros, mesmo que a lista de amizades ainda diga que está online
        r.online = r.live ? r.live->presence != PresenceStatus::Invisible : it.entry->online;
        if (r.online) out.push_back(r);
        else if (!only_online) off.push_back(r);
    }
    out.insert(out.end(), off.begin(), off.end());
    return out;
}

} // namespace velox
