// Diário do chat: o arquivo de estado tem o histórico inteiro e só é regravado com folga (1,5 a 10 s, conforme o
// tamanho). Uma queda feia (processo morto, VM reiniciada) perdia esse intervalo de conversa. Cada mensagem nova,
// editada, apagada, fixada ou com reação vai agora para o fim de um arquivo pequeno (<estado>.diario) em até ~100 ms,
// e a subida aplica o diário por cima do estado. O estado inteiro continua sendo gravado do mesmo jeito e no mesmo
// formato (a 1.8.1 abre igual); a cada gravação o diário recomeça vazio.
//
// O cabeçalho do diário guarda o hash do estado sobre o qual ele foi escrito: um diário que não combina com o arquivo
// que abriu (cópia de segurança, estado trocado à mão, sobra de outro servidor) é ignorado.

#include "server/velox_server.hpp"
#include "common/app_paths.hpp"

#ifdef _WIN32
#include <windows.h>
#else
#include <fcntl.h>
#include <unistd.h>
#endif

#include <algorithm>
#include <cerrno>
#include <cstdio>
#include <fstream>
#include <sstream>
#include <unordered_set>

namespace velox {

namespace {

constexpr size_t kJournalMaxBytes = 2u * 1024u * 1024u;  // passou disso: grava o estado inteiro já e recomeça
constexpr size_t kJournalPendingMax = 8u * 1024u * 1024u; // disco parado: não cresce sem limite na memória
constexpr char kJournalMagic[] = "gabcord_diario";

uint64_t Fnv1a64(const std::string& s) {
    uint64_t h = 1469598103934665603ull;
    for (const unsigned char c : s) {
        h ^= c;
        h *= 1099511628211ull;
    }
    return h;
}

std::string HashHex(const std::string& payload) {
    char b[17];
    std::snprintf(b, sizeof(b), "%016llx", static_cast<unsigned long long>(Fnv1a64(payload)));
    return b;
}

// Grava no fim (ou do zero) e manda para o disco: depois de voltar, nem queda de energia leva o que foi escrito
bool WriteJournalFile(const std::string& utf8_path, const std::string& data, bool append) {
#ifdef _WIN32
    HANDLE h = CreateFileW(PathFromUtf8(utf8_path).c_str(), append ? FILE_APPEND_DATA : GENERIC_WRITE,
                           FILE_SHARE_READ | FILE_SHARE_DELETE, nullptr, append ? OPEN_ALWAYS : CREATE_ALWAYS,
                           FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE) return false;
    DWORD w = 0;
    bool ok = data.empty() || (WriteFile(h, data.data(), static_cast<DWORD>(data.size()), &w, nullptr) &&
                               w == static_cast<DWORD>(data.size()));
    ok = FlushFileBuffers(h) && ok;
    CloseHandle(h);
    return ok;
#else
    const int fd = ::open(utf8_path.c_str(), O_WRONLY | O_CREAT | O_CLOEXEC | (append ? O_APPEND : O_TRUNC), 0600);
    if (fd < 0) return false;
    size_t off = 0;
    bool ok = true;
    while (ok && off < data.size()) {
        const ssize_t w = ::write(fd, data.data() + off, data.size() - off);
        if (w > 0) off += static_cast<size_t>(w);
        else if (w < 0 && errno == EINTR) continue;
        else ok = false;
    }
    if (ok && ::fdatasync(fd) != 0) ok = false;
    if (::close(fd) != 0) ok = false;
    return ok;
#endif
}

bool ReadWholeFile(const std::string& utf8_path, std::string& out) {
    std::ifstream f(PathFromUtf8(utf8_path), std::ios::binary);
    if (!f.is_open()) return false;
    std::ostringstream ss;
    ss << f.rdbuf();
    out = ss.str();
    return true;
}

} // namespace

std::string VeloxServer::ChatJournalPath() const {
    return state_file_.empty() ? std::string{} : state_file_ + ".diario";
}

void VeloxServer::JournalChatLocked(uint64_t channel_id, const ChatMessage& msg, bool deleted) {
    if (state_file_.empty() || channel_id == 0 || msg.id == 0) return;
    if (chat_journal_pending_.size() > kJournalPendingMax) {
        state_flush_asap_ = true; // o estado inteiro leva o que não coube aqui
        return;
    }
    nlohmann::json line{{"c", channel_id}};
    if (deleted) {
        line["apagar"] = msg.id;
    } else {
        line["m"] = msg;
    }
    chat_journal_pending_ += line.dump(-1, ' ', false, nlohmann::json::error_handler_t::replace);
    chat_journal_pending_ += '\n';
}

void VeloxServer::FlushChatJournal() {
    if (state_file_.empty()) return;
    std::string lines;
    {
        std::lock_guard<std::mutex> lk(state_mtx_);
        if (chat_journal_pending_.empty()) return;
        lines.swap(chat_journal_pending_);
    }
    bool ok = false, full = false;
    {
        std::lock_guard<std::mutex> dlk(disk_io_mtx_);
        ok = chat_journal_ready_ && WriteJournalFile(ChatJournalPath(), lines, true);
        if (ok) chat_journal_bytes_ += lines.size();
        else chat_journal_ready_ = false; // escrita pela metade: o resto não pode ir para depois dela
        full = chat_journal_bytes_ > kJournalMaxBytes;
    }
    if (!ok || full) {
        // Não deu para anotar (ou o diário cresceu demais): o estado inteiro, que tem tudo isso, é gravado já
        std::lock_guard<std::mutex> lk(state_mtx_);
        MarkStateDirtyLocked();
        state_flush_asap_ = true;
    }
}

void VeloxServer::ResetChatJournal(const std::string& snapshot_payload) {
    if (state_file_.empty()) return;
    nlohmann::json head{{kJournalMagic, 1}, {"base", HashHex(snapshot_payload)}, {"tamanho", snapshot_payload.size()}};
    const std::string text = head.dump() + "\n";
    std::lock_guard<std::mutex> dlk(disk_io_mtx_);
    chat_journal_ready_ = WriteJournalFile(ChatJournalPath(), text, false);
    chat_journal_bytes_ = text.size();
}

size_t VeloxServer::ReplayChatJournalLocked() {
    std::string journal, main_text;
    if (state_file_.empty() || !ReadWholeFile(ChatJournalPath(), journal) || journal.empty()) return 0;
    const size_t head_end = journal.find('\n');
    if (head_end == std::string::npos) return 0;
    try {
        const auto head = nlohmann::json::parse(journal.substr(0, head_end));
        if (!head.is_object() || head.value(kJournalMagic, 0) != 1) return 0;
        // Só vale por cima do arquivo exato em que foi escrito
        if (!ReadWholeFile(state_file_, main_text) || head.value("tamanho", size_t{0}) != main_text.size() ||
            head.value("base", std::string{}) != HashHex(main_text)) {
            return 0;
        }
    } catch (const std::exception&) {
        return 0;
    }
    main_text.clear();
    main_text.shrink_to_fit();

    std::unordered_set<uint64_t> text_channels;
    for (const auto& [gid, sg] : guilds_) {
        for (const auto& ch : sg.info.channels) {
            if (ch.type == ChannelType::Text) text_channels.insert(ch.id);
        }
    }
    size_t applied = 0;
    size_t pos = head_end + 1;
    while (pos < journal.size()) {
        const size_t end = journal.find('\n', pos);
        if (end == std::string::npos) break; // última linha cortada pela queda: fica de fora
        nlohmann::json line;
        try {
            line = nlohmann::json::parse(journal.begin() + static_cast<std::ptrdiff_t>(pos),
                                         journal.begin() + static_cast<std::ptrdiff_t>(end));
        } catch (const std::exception&) {
            break; // daqui em diante não dá para confiar na ordem
        }
        pos = end + 1;
        try {
            const uint64_t cid = line.at("c").get<uint64_t>();
            if (text_channels.count(cid) == 0) continue; // canal apagado depois
            auto& dq = channel_messages_[cid];
            if (line.contains("apagar")) {
                const uint64_t mid = line["apagar"].get<uint64_t>();
                for (auto it = dq.begin(); it != dq.end(); ++it) {
                    if (it->id != mid) continue;
                    for (const auto& att : it->attachments) DeleteStoredFileLocked(att.file_id);
                    dq.erase(it);
                    ++applied;
                    break;
                }
                continue;
            }
            ChatMessage m = line.at("m").get<ChatMessage>();
            if (m.id == 0) continue;
            bool replaced = false;
            for (auto it = dq.rbegin(); it != dq.rend(); ++it) {
                if (it->id == m.id) {
                    *it = m;
                    replaced = true;
                    break;
                }
                if (it->id < m.id) break; // as mensagens ficam em ordem de número
            }
            if (!replaced) {
                // Mensagem velha que não está mais aqui (apagada ou já saiu pelo teto): não volta
                if (!dq.empty() && m.id < dq.back().id) continue;
                next_message_id_ = std::max(next_message_id_, m.id + 1);
                dq.push_back(std::move(m));
                EvictOverflowMessagesLocked(cid);
            }
            ++applied;
        } catch (const std::exception&) {
            continue; // uma linha estranha não leva as outras
        }
    }
    return applied;
}

} // namespace velox
