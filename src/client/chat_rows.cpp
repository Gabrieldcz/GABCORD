#include "client/chat_rows.hpp"

#include "audio/voice_note.hpp"
#include "common/chat_extras.hpp"

#include <algorithm>
#include <ctime>
#include <unordered_map>
#include <utility>

namespace velox {

namespace {

constexpr uint64_t kFnvOffset = 1469598103934665603ull;
constexpr uint64_t kFnvPrime = 1099511628211ull;

void HashBytes(uint64_t& h, const void* data, size_t len) {
    const unsigned char* p = static_cast<const unsigned char*>(data);
    for (size_t i = 0; i < len; ++i) h = (h ^ p[i]) * kFnvPrime;
}
void HashNum(uint64_t& h, uint64_t v) { HashBytes(h, &v, sizeof(v)); }
void HashStr(uint64_t& h, const std::string& s) {
    HashNum(h, s.size()); // o tamanho evita "ab"+"c" igual a "a"+"bc"
    HashBytes(h, s.data(), s.size());
}

void FillFresh(ChatRow& r, const ChatMessage& m) {
    r.author_key = m.author_account_id != 0 ? m.author_account_id
                                            : (0x8000000000000000ull | static_cast<uint64_t>(m.author_id));
    r.day_key = LocalDayKey(m.timestamp_ms);
    r.is_poll = IsPollMessage(m.content);
    r.has_spoiler = !r.is_poll && HasSpoiler(m.content);
    if (m.content.find("://") != std::string::npos) {
        r.links = ExtractChatLinks(m.content, 3);
        if (r.has_spoiler) r.links_masked = ExtractChatLinks(MaskSpoilers(m.content), 3);
    }
}

bool MentionsSelf(const ChatMessage& m, const std::string& handle, const std::string& username) {
    return !m.is_system && m.content.find('@') != std::string::npos && MessageMentionsSelf(m.content, handle, username);
}

} // namespace

int64_t LocalDayKey(int64_t epoch_ms) {
    const std::time_t tt = static_cast<std::time_t>(epoch_ms / 1000);
    std::tm lt{};
    localtime_s(&lt, &tt);
    return static_cast<int64_t>(lt.tm_year + 1900) * 10000LL + static_cast<int64_t>(lt.tm_mon + 1) * 100LL +
           static_cast<int64_t>(lt.tm_mday);
}

uint64_t ChatMessageSignature(const ChatMessage& m) {
    uint64_t h = kFnvOffset;
    HashNum(h, m.id);
    HashNum(h, m.author_account_id);
    HashNum(h, m.author_id);
    HashStr(h, m.author_name);
    HashStr(h, m.content);
    HashNum(h, static_cast<uint64_t>(m.timestamp_ms));
    HashNum(h, (m.edited ? 1u : 0u) | (m.pinned ? 2u : 0u) | (m.is_system ? 4u : 0u));
    HashNum(h, m.reply_to_id);
    HashStr(h, m.reply_author);
    HashStr(h, m.reply_preview);
    HashNum(h, m.attachments.size());
    for (const auto& a : m.attachments) {
        HashStr(h, a.file_id);
        HashStr(h, a.filename);
        HashStr(h, a.thumb_hash);
    }
    HashNum(h, m.reactions.size());
    for (const auto& r : m.reactions) {
        HashStr(h, r.emoji);
        HashNum(h, r.actor_ids.size());
    }
    return h;
}

bool ChatRows::Sync(const std::vector<ChatMessage>& msgs, uint64_t channel_id, const void* stamp) {
    if (channel_id == channel_id_ && stamp == stamp_ && rows_.size() == msgs.size()) return false;

    std::vector<ChatRow> old_rows;
    std::vector<uint64_t> old_sigs;
    std::unordered_map<uint64_t, size_t> old_at;
    if (channel_id == channel_id_) {
        old_rows = std::move(rows_);
        old_sigs = std::move(sigs_);
        old_at.reserve(old_rows.size());
        for (size_t i = 0; i < old_rows.size(); ++i) old_at[old_rows[i].id] = i;
    }
    rows_.assign(msgs.size(), ChatRow{});
    sigs_.resize(msgs.size());
    for (size_t i = 0; i < msgs.size(); ++i) {
        sigs_[i] = ChatMessageSignature(msgs[i]);
        auto it = old_at.find(msgs[i].id);
        if (it != old_at.end() && old_sigs[it->second] == sigs_[i]) {
            rows_[i] = std::move(old_rows[it->second]);
            old_at.erase(it); // id repetido (não deveria) não pega a linha já movida
        } else {
            if (it != old_at.end()) {
                rows_[i].old_height = old_rows[it->second].height;
                rows_[i].height_grouped = old_rows[it->second].height_grouped;
            }
            FillFresh(rows_[i], msgs[i]);
            rows_[i].mentions_self = MentionsSelf(msgs[i], self_handle_, self_username_);
        }
        rows_[i].id = msgs[i].id;
    }
    channel_id_ = channel_id;
    stamp_ = stamp;
    filter_dirty_ = true;
    return true;
}

bool CanSkipChatRow(const ChatRow& r, bool grouped, float y, float view_top, float view_bottom, float margin) {
    if (r.height < 0.0f || r.height_grouped != grouped) return false; // precisa desenhar para medir
    return y + r.height < view_top - margin || y > view_bottom + margin;
}

void ChatRows::SetLayoutKey(float width, float font_size) {
    if (width == layout_w_ && font_size == layout_font_) return;
    layout_w_ = width;
    layout_font_ = font_size;
    for (auto& r : rows_) r.height = -1.0f;
}

void ChatRows::SetSelfNames(const std::vector<ChatMessage>& msgs, const std::string& handle, const std::string& username) {
    if (handle == self_handle_ && username == self_username_) return;
    self_handle_ = handle;
    self_username_ = username;
    for (size_t i = 0; i < rows_.size() && i < msgs.size(); ++i) {
        rows_[i].mentions_self = MentionsSelf(msgs[i], self_handle_, self_username_);
    }
}

ChatSearch ParseChatSearch(const std::string& folded) {
    ChatSearch s;
    size_t i = 0;
    while (i < folded.size()) {
        if (folded[i] == ' ') { ++i; continue; }
        size_t e = 0;
        std::string w;
        if (folded[i] == '"') {
            e = folded.find('"', i + 1);
            w = folded.substr(i + 1, (e == std::string::npos ? folded.size() : e) - i - 1);
            i = e == std::string::npos ? folded.size() : e + 1;
            if (!w.empty()) s.words.push_back(std::move(w));
            continue;
        }
        e = std::min(folded.find(' ', i), folded.size());
        w = folded.substr(i, e - i);
        i = e;
        if (w.rfind("de:", 0) == 0) {
            s.from = w.substr(w.size() > 3 && w[3] == '@' ? 4 : 3);
            continue; // "de:" ainda sem nome: espera a pessoa terminar de digitar
        }
        if (w.rfind("tem:", 0) == 0) {
            const std::string k = w.substr(4);
            const struct { const char* name; uint8_t bit; } kKinds[] = {
                {"foto", ChatSearch::kPhoto}, {"imagem", ChatSearch::kPhoto}, {"gif", ChatSearch::kPhoto},
                {"arquivo", ChatSearch::kFile}, {"audio", ChatSearch::kAudio}, {"link", ChatSearch::kLink},
                {"enquete", ChatSearch::kPoll}};
            for (const auto& kind : kKinds) {
                if (!k.empty() && std::string(kind.name).compare(0, k.size(), k) == 0) { s.has |= kind.bit; break; }
            }
            continue;
        }
        s.words.push_back(std::move(w));
    }
    return s;
}

namespace {

bool MatchesSearch(const ChatSearch& s, const ChatRow& r, const ChatMessage& m) {
    if (!s.from.empty() && r.search_text.substr(0, r.search_text.find('\n')).find(s.from) == std::string::npos) return false;
    if (s.has != 0) {
        uint8_t got = 0;
        if (!r.links.empty()) got |= ChatSearch::kLink;
        if (r.is_poll) got |= ChatSearch::kPoll;
        for (const auto& a : m.attachments) {
            got |= a.is_image ? ChatSearch::kPhoto : ((IsVoiceAudioFilename(a.filename) || IsChatMusicFilename(a.filename)) ? ChatSearch::kAudio : ChatSearch::kFile);
        }
        if ((got & s.has) != s.has) return false;
    }
    return std::all_of(s.words.begin(), s.words.end(),
                       [&](const std::string& w) { return r.search_text.find(w) != std::string::npos; });
}

} // namespace

void ChatRows::ApplyFilter(const std::vector<ChatMessage>& msgs, const std::string& folded_filter) {
    if (!filter_dirty_ && folded_filter == filter_) return;
    filter_ = folded_filter;
    filter_dirty_ = false;
    matches_ = 0;
    search_ = ParseChatSearch(filter_);
    for (size_t i = 0; i < rows_.size() && i < msgs.size(); ++i) {
        ChatRow& r = rows_[i];
        if (filter_.empty()) {
            r.match = true;
            if (r.search_ready) { // fechou a busca: devolve a memória
                r.search_ready = false;
                std::string().swap(r.search_text);
            }
            continue;
        }
        if (!r.search_ready) {
            r.search_text = FoldSearchText(msgs[i].author_name) + '\n' + FoldSearchText(msgs[i].content);
            for (const auto& a : msgs[i].attachments) r.search_text += '\n' + FoldSearchText(a.filename);
            r.search_ready = true;
        }
        r.match = MatchesSearch(search_, r, msgs[i]);
        if (r.match) ++matches_;
    }
}

} // namespace velox
