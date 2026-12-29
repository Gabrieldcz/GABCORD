// Bot de música do servidor (GABBOT): entra na call de quem deu /play, toca do YouTube via yt-dlp + ffmpeg
// e manda Opus ESTÉREO 96 kbps como VoiceAudio para todo mundo do mesmo canal de voz.
// Uma thread por bot ativo (no máximo um por grupo); sem bot ativo não existe thread nem processo nenhum.

#include "server/velox_server.hpp"
#include "common/app_paths.hpp"

#include <opus.h>

#include <algorithm>
#include <chrono>
#include <deque>
#include <cmath>
#include <cstring>
#include <filesystem>
#include <random>

namespace velox {

struct VeloxServer::MusicBot {
    struct Track {
        std::string target;       // link do YouTube ou "ytsearch1:..."
        std::string label;        // o que a pessoa digitou (até saber o título)
        std::string requested_by;
        bool again = false;       // repetição (/repetir): não anuncia de novo no chat
    };

    uint64_t guild_id = 0;
    uint64_t voice_channel_id = 0;
    uint32_t peer_id = 0;
    MusicBotBackend backend;

    // Tudo abaixo é protegido por mtx
    std::mutex mtx;
    std::condition_variable cv;
    uint64_t text_channel_id = 0;
    std::deque<Track> queue;
    bool has_current = false;
    std::string current_title;
    std::string current_by; // quem pediu a música atual (card "Tocando agora")
    uint32_t position_s = 0; // quanto já tocou da música atual
    uint32_t duration_s = 0; // duração da atual (0 = o yt-dlp ainda não disse)
    bool paused = false;
    bool skip = false;
    bool stop = false;
    bool leaving = false;  // saiu sozinho do laço e está fechando a música: /play novo não entra mais na fila
    bool repeat = false; // /repetir: a música atual volta a tocar quando acaba
    int volume_pct = 100;
    bool speaking = false;

    std::atomic<bool> finished{false};
    std::thread th;
};

static PeerInfo BuildBotPeerInfo(uint32_t peer_id, uint64_t gid, uint64_t vcid, bool speaking, const std::string& title) {
    PeerInfo p{};
    p.id = peer_id;
    p.account_id = 0;
    p.handle = kMusicBotHandle;
    p.username = kMusicBotName;
    p.accent_color = kMusicBotColor;
    p.banner_color = kMusicBotColor;
    p.bio = "Bot de música do GABCORD. Digite /ajuda no chat para ver os comandos.";
    p.custom_status = title.empty() ? std::string("Use /play <música>") : ("Tocando: " + title);
    p.online = true;
    p.voice_guild_id = gid;
    p.voice_channel_id = vcid;
    p.speaking = speaking;
    return p;
}

// Card "Tocando agora" do app: título, quem pediu, pausa, volume e tamanho da fila (chamar com b.mtx travado)
static void FillBotNowPlaying(PeerInfo& p, const VeloxServer::MusicBotView& b) {
    p.np_active = b.has_current;
    if (!b.has_current) return;
    p.np_title = b.title;
    p.np_by = b.by;
    p.np_paused = b.paused;
    p.np_volume = b.volume;
    p.np_queue = static_cast<int>(std::min<size_t>(b.queue, 999));
    p.np_dur_s = b.dur;
    p.np_pos_s = b.dur > 0 ? std::min(b.pos, b.dur) : 0;
}

void VeloxServer::SetMusicBotBackend(MusicBotBackend backend) {
    std::lock_guard<std::mutex> lk(state_mtx_);
    bot_backend_ = std::move(backend);
    bot_backend_ready_ = true;
}

size_t VeloxServer::ActiveMusicBotCount() const {
    std::lock_guard<std::mutex> lk(bots_mtx_);
    return music_bots_.size();
}

void VeloxServer::AppendBotPeersLocked(std::vector<PeerInfo>& out) const {
    std::lock_guard<std::mutex> blk(bots_mtx_);
    for (const auto& [gid, b] : music_bots_) {
        if (!b) continue;
        std::lock_guard<std::mutex> lk(b->mtx);
        if (b->stop) continue;
        out.push_back(BuildBotPeerInfo(b->peer_id, b->guild_id, b->voice_channel_id, b->speaking, b->current_title));
        FillBotNowPlaying(out.back(), {b->has_current, b->paused, b->volume_pct, b->queue.size(), b->current_title, b->current_by, b->position_s, b->duration_s});
    }
}

void VeloxServer::PostBotChatLocked(uint64_t guild_id, uint64_t channel_id, const std::string& text) {
    auto git = guilds_.find(guild_id);
    if (git == guilds_.end() || text.empty()) return;
    bool text_channel = false;
    for (const auto& ch : git->second.info.channels) {
        if (ch.id == channel_id && ch.type == ChannelType::Text) { text_channel = true; break; }
    }
    if (!text_channel) return;

    ChatMessage cm;
    cm.id = next_message_id_++;
    cm.channel_id = channel_id;
    cm.author_id = BotPeerIdForGuild(guild_id);
    cm.author_account_id = 0;
    cm.author_name = kMusicBotName;
    cm.author_color = kMusicBotColor;
    cm.content = TruncateUtf8(text, 2000);
    cm.timestamp_ms = NowEpochMs();
    cm.is_system = false;

    channel_messages_[channel_id].push_back(cm);
    EvictOverflowMessagesLocked(channel_id);
    QueueCloudMessageDirtyLocked(guild_id, channel_id, cm, false);
    MarkStateDirtyLocked();
    BroadcastToGuildMembersLocked(guild_id, nlohmann::json{
        {"type", "chat_message"},
        {"guild_id", guild_id},
        {"message", cm}
    });
}

void VeloxServer::BotPostChat(const std::shared_ptr<MusicBot>& bot, const std::string& text) {
    uint64_t cid = 0;
    {
        std::lock_guard<std::mutex> lk(bot->mtx);
        cid = bot->text_channel_id;
    }
    std::lock_guard<std::mutex> lk(state_mtx_);
    if (!running_.load()) return;
    PostBotChatLocked(bot->guild_id, cid, text);
}

void VeloxServer::BotBroadcastPeer(const std::shared_ptr<MusicBot>& bot) {
    std::lock_guard<std::mutex> lk(state_mtx_);
    if (!running_.load()) return;
    PeerInfo p;
    {
        std::lock_guard<std::mutex> blk(bot->mtx);
        if (bot->stop) return;
        p = BuildBotPeerInfo(bot->peer_id, bot->guild_id, bot->voice_channel_id, bot->speaking, bot->current_title);
        FillBotNowPlaying(p, {bot->has_current, bot->paused, bot->volume_pct, bot->queue.size(), bot->current_title, bot->current_by, bot->position_s, bot->duration_s});
    }
    BroadcastPeerUpdateLocked(p);
}

void VeloxServer::BroadcastBotPeerLocked(uint64_t gid) {
    std::shared_ptr<MusicBot> bot;
    {
        std::lock_guard<std::mutex> blk(bots_mtx_);
        auto it = music_bots_.find(gid);
        if (it != music_bots_.end()) bot = it->second;
    }
    if (!bot) return;
    PeerInfo p;
    {
        std::lock_guard<std::mutex> lk(bot->mtx);
        if (bot->stop) return;
        p = BuildBotPeerInfo(bot->peer_id, bot->guild_id, bot->voice_channel_id, bot->speaking, bot->current_title);
        FillBotNowPlaying(p, {bot->has_current, bot->paused, bot->volume_pct, bot->queue.size(), bot->current_title, bot->current_by, bot->position_s, bot->duration_s});
    }
    BroadcastPeerUpdateLocked(p);
}

uint64_t VeloxServer::MusicBotTextChannelLocked(uint64_t gid) {
    std::lock_guard<std::mutex> blk(bots_mtx_);
    auto it = music_bots_.find(gid);
    if (it == music_bots_.end() || !it->second) return 0;
    std::lock_guard<std::mutex> lk(it->second->mtx);
    return it->second->text_channel_id;
}

void VeloxServer::HandleMusicBotCommandLocked(const std::shared_ptr<ClientSession>& session, uint64_t gid,
                                              uint64_t cid, const ParsedBotCommand& cmd) {
    auto reply = [&](const std::string& t) { PostBotChatLocked(gid, cid, t); };
    if (!cmd.error.empty()) { reply(cmd.error); return; }
    if (cmd.cmd == BotCmd::Help) { reply(MusicBotHelpText()); return; }

    std::shared_ptr<MusicBot> bot;
    {
        std::lock_guard<std::mutex> blk(bots_mtx_);
        auto it = music_bots_.find(gid);
        if (it != music_bots_.end()) bot = it->second;
    }
    const bool in_voice = session->info.voice_guild_id == gid && session->info.voice_channel_id != 0;
    const std::string who = session->info.username;

    if (cmd.cmd == BotCmd::NowPlaying) {
        std::string txt = "Nada tocando agora. Use /play <música>.";
        if (bot) {
            std::lock_guard<std::mutex> lk(bot->mtx);
            if (bot->has_current) {
                txt = (bot->paused ? "Pausado: " : "Tocando: ") +
                      (bot->current_title.empty() ? std::string("(carregando...)") : bot->current_title) + "\nTempo: " +
                      FormatBotTime(bot->position_s) + (bot->duration_s > 0 ? " de " + FormatBotTime(bot->duration_s) : std::string{}) +
                      "   Pedido por " + bot->current_by + "   Volume: " + std::to_string(bot->volume_pct) + "%";
            }
        }
        reply(txt);
        return;
    }

    if (cmd.cmd == BotCmd::Queue) {
        if (!bot) { reply("A fila está vazia. Use /play <música>."); return; }
        std::string txt;
        {
            std::lock_guard<std::mutex> lk(bot->mtx);
            if (bot->has_current) {
                txt = std::string(bot->paused ? "Pausado: " : "Tocando agora: ") +
                      (bot->current_title.empty() ? std::string("(carregando...)") : bot->current_title);
                if (bot->duration_s > bot->position_s) txt += "  (faltam " + FormatBotTime(bot->duration_s - bot->position_s) + ")";
            } else {
                txt = "Nada tocando agora.";
            }
            if (bot->queue.empty()) {
                txt += "\nFila vazia.";
            } else {
                txt += "\nNa fila:";
                int n = 1;
                for (const auto& t : bot->queue) {
                    txt += "\n" + std::to_string(n++) + ". " + t.label + "  (pedido por " + t.requested_by + ")";
                    if (n > 10 && bot->queue.size() > 10) {
                        txt += "\n... e mais " + std::to_string(bot->queue.size() - 10);
                        break;
                    }
                }
            }
            txt += "\nVolume: " + std::to_string(bot->volume_pct) + "%";
        }
        reply(txt);
        return;
    }

    if (cmd.cmd == BotCmd::Play || cmd.cmd == BotCmd::PlayNext) {
        const bool to_front = cmd.cmd == BotCmd::PlayNext;
        if (!in_voice) {
            reply("Entre num canal de voz deste grupo primeiro, pra eu saber onde tocar.");
            return;
        }
        if (!bot_backend_ready_) {
            std::string state_dir = ".";
            const std::filesystem::path sp = PathFromUtf8(state_file_);
            if (sp.has_parent_path()) {
                const auto u8 = sp.parent_path().u8string();
                state_dir.assign(u8.begin(), u8.end());
            }
            bot_backend_ = MakeDefaultMusicBotBackend(MusicBotConfig::FromEnvironment(state_dir));
            bot_backend_ready_ = true;
        }
        if (bot_backend_.check) {
            const std::string err = bot_backend_.check();
            if (!err.empty()) { reply(err); return; }
        }
        std::string target, err;
        if (!ResolvePlayTarget(cmd.arg, target, err)) { reply(err); return; }
        MusicBot::Track tr;
        tr.target = target;
        tr.label = cmd.arg.size() > 120 ? TruncateUtf8(cmd.arg, 117) + "..." : cmd.arg;
        tr.requested_by = who;

        if (bot) {
            std::lock_guard<std::mutex> lk(bot->mtx);
            if (bot->stop || bot->leaving) {
                reply("Estou saindo da call, manda o /play de novo daqui a um segundo.");
                return;
            }
            if (bot->voice_channel_id != session->info.voice_channel_id) {
                reply("Já estou tocando em outro canal de voz deste grupo. Entre lá pra pedir músicas.");
                return;
            }
            if (bot->queue.size() >= kMusicBotMaxQueue) {
                reply("A fila está cheia (" + std::to_string(kMusicBotMaxQueue) + " músicas).");
                return;
            }
            bot->text_channel_id = cid;
            if (to_front) bot->queue.push_front(tr);
            else bot->queue.push_back(tr);
            const size_t pos = to_front ? 1 : bot->queue.size();
            if (bot->has_current) {
                reply(to_front ? "Furou a fila: toca logo depois da atual (#1): " + tr.label
                               : "Adicionado à fila (#" + std::to_string(pos) + "): " + tr.label);
            }
            bot->cv.notify_all();
            return;
        }

        auto nb = std::make_shared<MusicBot>();
        nb->guild_id = gid;
        nb->voice_channel_id = session->info.voice_channel_id;
        nb->peer_id = BotPeerIdForGuild(gid);
        nb->backend = bot_backend_;
        nb->text_channel_id = cid;
        nb->queue.push_back(tr);
        {
            std::lock_guard<std::mutex> blk(bots_mtx_);
            // Junta as threads de bots que já terminaram (só as que já marcaram finished: join instantâneo, sem lock)
            for (auto it = retired_bots_.begin(); it != retired_bots_.end();) {
                if ((*it)->finished.load()) {
                    if ((*it)->th.joinable()) (*it)->th.join();
                    it = retired_bots_.erase(it);
                } else {
                    ++it;
                }
            }
            music_bots_[gid] = nb;
        }
        nb->th = std::thread(&VeloxServer::MusicBotThread, this, nb);
        BroadcastStateSyncLocked(); // o bot aparece na call para todo mundo
        reply("Procurando \"" + tr.label + "\" no YouTube... a primeira música leva uns 10 segundos pra começar.");
        Log("[Bot] GABBOT entrou na call (guild " + std::to_string(gid) + ", canal " +
            std::to_string(nb->voice_channel_id) + ") a pedido de " + who);
        return;
    }

    // Comandos de controle: precisa ter bot e estar no mesmo canal de voz dele
    if (!bot) {
        reply("Não tem nada tocando. Use /play <música>.");
        return;
    }
    if (!in_voice || session->info.voice_channel_id != bot->voice_channel_id) {
        reply("Entre no canal de voz do bot pra controlar a música.");
        return;
    }
    std::string answer;
    {
        std::lock_guard<std::mutex> lk(bot->mtx);
        switch (cmd.cmd) {
        case BotCmd::Pause:
            if (!bot->has_current) answer = "Não tem nada tocando.";
            else if (bot->paused) answer = "Já está pausado. Use /continuar.";
            else { bot->paused = true; answer = "Pausado. Use /continuar pra voltar."; }
            break;
        case BotCmd::Resume:
            if (!bot->paused) answer = bot->has_current ? "Já está tocando." : "Não tem nada tocando.";
            else { bot->paused = false; answer = "Voltando a tocar."; }
            break;
        case BotCmd::Skip:
            if (!bot->has_current && !bot->queue.empty()) {
                // A próxima ainda não começou (logo depois do primeiro /play, ou entre uma música e outra): pula ela
                answer = "Pulando: " + bot->queue.front().label;
                bot->queue.pop_front();
                bot->repeat = false;
            } else if (!bot->has_current) {
                answer = "Não tem nada tocando.";
            } else {
                bot->skip = true;
                bot->paused = false;
                bot->repeat = false;
                answer = "Pulando: " + (bot->current_title.empty() ? std::string("música atual") : bot->current_title);
            }
            break;
        case BotCmd::Repeat:
            // Logo depois do /play a música ainda está na fila: vale para ela
            if (!bot->has_current && bot->queue.empty() && !bot->repeat) answer = "Não tem nada tocando.";
            else {
                bot->repeat = !bot->repeat;
                answer = bot->repeat ? "Vou repetir essa música até alguém usar /repetir ou /pular."
                                     : "Não repito mais: depois dessa, segue a fila.";
            }
            break;
        case BotCmd::Remove:
            if (static_cast<size_t>(cmd.index) > bot->queue.size()) {
                answer = bot->queue.empty() ? std::string("A fila está vazia.")
                                            : "A fila só tem " + std::to_string(bot->queue.size()) + " música(s). Veja com /fila.";
            } else {
                const auto it = bot->queue.begin() + (cmd.index - 1);
                answer = "Tirei da fila: " + it->label;
                bot->queue.erase(it);
            }
            break;
        case BotCmd::Shuffle:
            if (bot->queue.size() < 2) {
                answer = bot->queue.empty() ? std::string("A fila está vazia.") : std::string("Só tem uma música na fila.");
            } else {
                std::shuffle(bot->queue.begin(), bot->queue.end(), std::mt19937(std::random_device{}()));
                answer = "Fila embaralhada (" + std::to_string(bot->queue.size()) + " músicas). A próxima agora é: " +
                         bot->queue.front().label;
            }
            break;
        case BotCmd::Clear:
            answer = bot->queue.empty() ? std::string("A fila já está vazia.")
                                        : "Fila limpa (" + std::to_string(bot->queue.size()) + " música(s)). A atual continua tocando.";
            bot->queue.clear();
            break;
        case BotCmd::Stop:
            bot->stop = true;
            bot->queue.clear();
            answer = "Parei a música e saí da call. Até mais!";
            break;
        case BotCmd::Volume:
            if (cmd.volume < 0) {
                answer = "Volume atual do bot: " + std::to_string(bot->volume_pct) + "%. Use /volume <0 a 200>.";
            } else {
                bot->volume_pct = std::clamp(cmd.volume, 0, kMusicBotMaxVolume);
                answer = "Volume do bot: " + std::to_string(bot->volume_pct) + "% (para todos na call).";
            }
            break;
        default:
            break;
        }
        bot->text_channel_id = cid;
        bot->cv.notify_all();
    }
    if (!answer.empty()) reply(answer);
    if (cmd.cmd == BotCmd::Stop) {
        // Some da lista da call na hora (a thread termina sozinha em seguida)
        BroadcastStateSyncLocked();
        Log("[Bot] /parar por " + who + " (guild " + std::to_string(gid) + ")");
    } else {
        BroadcastBotPeerLocked(gid); // card "Tocando agora" atualiza (pausa, volume...)
    }
}

void VeloxServer::StopAllMusicBots() {
    // Mata o yt-dlp que estiver resolvendo link em segundo plano (antes ficava solto depois do fim)
    if (bot_backend_.shutdown) bot_backend_.shutdown();
    std::vector<std::shared_ptr<MusicBot>> all;
    {
        std::lock_guard<std::mutex> blk(bots_mtx_);
        for (auto& [gid, b] : music_bots_) all.push_back(b);
        for (auto& b : retired_bots_) all.push_back(b);
    }
    for (auto& b : all) {
        {
            std::lock_guard<std::mutex> lk(b->mtx);
            b->stop = true;
        }
        b->cv.notify_all();
    }
    for (auto& b : all) {
        if (b->th.joinable() && b->th.get_id() != std::this_thread::get_id()) b->th.join();
    }
    std::lock_guard<std::mutex> blk(bots_mtx_);
    music_bots_.clear();
    retired_bots_.clear();
}

std::string VeloxServer::MusicBotLoop(const std::shared_ptr<MusicBot>& bot) {
    using Clock = std::chrono::steady_clock;
    using std::chrono::milliseconds;
    constexpr int kFrame = 960;             // 20 ms a 48 kHz
    constexpr size_t kFifoMax = 48000u * 2u * 5u; // 5 s de PCM estéreo à frente (a VM às vezes é freada pela Oracle)

    int oerr = 0;
    OpusEncoder* enc = opus_encoder_create(48000, 2, OPUS_APPLICATION_AUDIO, &oerr);
    // Libera o codificador mesmo se algo lançar exceção no meio da música
    std::unique_ptr<OpusEncoder, void (*)(OpusEncoder*)> enc_guard(enc, [](OpusEncoder* e) { if (e) opus_encoder_destroy(e); });
    if (enc) {
        opus_encoder_ctl(enc, OPUS_SET_BITRATE(96000));
        opus_encoder_ctl(enc, OPUS_SET_SIGNAL(OPUS_SIGNAL_MUSIC));
        opus_encoder_ctl(enc, OPUS_SET_COMPLEXITY(5)); // leve para a VM de 1/8 de OCPU
        opus_encoder_ctl(enc, OPUS_SET_MAX_BANDWIDTH(OPUS_BANDWIDTH_FULLBAND));
        opus_encoder_ctl(enc, OPUS_SET_INBAND_FEC(1));
        opus_encoder_ctl(enc, OPUS_SET_PACKET_LOSS_PERC(5));
    }

    std::deque<int16_t> fifo; // tira do começo sem mover o resto (vector movia ~1 MB a cada 20 ms)
    float lim_gain = 1.0f;     // ganho do limitador (só age quando o volume passaria do teto)
    std::vector<int16_t> rd(static_cast<size_t>(kFrame) * 2u * 8u);
    std::vector<float> pcm(static_cast<size_t>(kFrame) * 2u);
    uint8_t opus_out[1500];
    uint8_t pkt[kMaxUdpDatagramBytes];
    std::vector<std::pair<Endpoint, std::shared_ptr<UdpCipher>>> targets;

    std::unique_ptr<BotAudioSource> src;
    MusicBot::Track cur{};
    bool replay = false; // /repetir: a música que acabou de tocar é a próxima (sem passar pela fila)
    bool announced = false;
    bool eof = false;
    uint64_t frames_sent = 0;
    std::string prefetched; // última música mandada resolver antes da hora
    uint32_t seq = 1;
    bool speaking = false;
    auto now = Clock::now();
    auto track_start = now;
    auto idle_since = now;
    auto paused_since = now;
    bool was_paused = false;
    auto last_sent = now - milliseconds(1000);
    auto last_data = now; // último PCM que chegou da fonte (música travada no meio = sem dados por 20 s)
    auto last_human_check = now - milliseconds(1000);
    auto next_tick = now;
    std::string exit_msg;

    auto set_speaking = [&](bool v) {
        if (speaking == v) return;
        speaking = v;
        {
            std::lock_guard<std::mutex> lk(bot->mtx);
            bot->speaking = v;
        }
        BotBroadcastPeer(bot);
    };
    auto end_track = [&]() {
        if (src) src->Kill();
        src.reset();
        fifo.clear();
        eof = false;
        {
            std::lock_guard<std::mutex> lk(bot->mtx);
            bot->has_current = false;
            bot->current_title.clear();
            bot->current_by.clear();
            bot->paused = false;
            bot->duration_s = 0;
        }
        idle_since = Clock::now();
        set_speaking(false);
    };

    if (!enc) {
        exit_msg = "Falha interna no codificador de áudio do bot.";
        Log("[Bot] opus_encoder_create falhou: " + std::to_string(oerr));
    }

    while (enc && running_.load()) {
        bool stop = false, skip = false, paused = false;
        int vol = 100;
        bool got_next = false;
        MusicBot::Track next{};
        {
            std::lock_guard<std::mutex> lk(bot->mtx);
            stop = bot->stop;
            skip = bot->skip;
            bot->skip = false;
            paused = bot->paused;
            vol = bot->volume_pct;
            if (skip || !bot->repeat) replay = false; // /pular ou /repetir desligado entre uma volta e outra
            if (!stop && !src && !skip && (replay || !bot->queue.empty())) {
                if (replay) {
                    next = cur;
                    next.again = true;
                    replay = false;
                } else {
                    next = std::move(bot->queue.front());
                    bot->queue.pop_front();
                }
                bot->has_current = true;
                bot->current_title.clear();
                bot->current_by = next.requested_by;
                bot->position_s = 0;
                bot->duration_s = 0;
                bot->paused = false;
                paused = false;
                got_next = true;
            }
        }
        if (stop) break;
        if (skip && src) {
            end_track();
            continue;
        }
        if (got_next) {
            std::string err;
            src = bot->backend.open ? bot->backend.open(next.target, err) : nullptr;
            if (!src) {
                {
                    std::lock_guard<std::mutex> lk(bot->mtx);
                    bot->has_current = false;
                }
                BotPostChat(bot, err.empty() ? std::string("Não consegui abrir essa música.") : err);
                idle_since = Clock::now();
                continue;
            }
            cur = std::move(next);
            track_start = Clock::now();
            last_data = track_start;
            frames_sent = 0;
            was_paused = false; // pausa da música anterior não desconta do prazo desta
            announced = false;
            eof = false;
            fifo.clear();
            Log("[Bot] Abrindo: " + cur.target);
        }

        now = Clock::now();
        // A call ficou sem humanos? O bot sai junto
        if (now - last_human_check >= milliseconds(500)) {
            last_human_check = now;
            size_t humans = 0;
            {
                std::lock_guard<std::mutex> slk(sfu_mtx_);
                for (const auto& r : sfu_routes_) {
                    if (r.alive && r.voice_channel_id == bot->voice_channel_id) ++humans;
                }
            }
            if (humans == 0) {
                exit_msg = "Todo mundo saiu da call, então eu saí também.";
                break;
            }
        }

        if (!src) {
            set_speaking(false);
            if (now - idle_since >= milliseconds(bot->backend.idle_timeout_ms)) {
                exit_msg = "A fila acabou, então saí da call. É só usar /play de novo!";
                break;
            }
            std::unique_lock<std::mutex> lk(bot->mtx);
            bot->cv.wait_for(lk, milliseconds(200), [&] { return bot->stop || replay || !bot->queue.empty(); });
            continue;
        }

        if (paused) {
            last_data = now; // pausado não conta como travado
            if (!was_paused) { was_paused = true; paused_since = now; }
            set_speaking(false);
            if (now - paused_since >= milliseconds(bot->backend.paused_timeout_ms)) {
                exit_msg = "Fiquei pausado tempo demais, então saí da call.";
                break;
            }
            std::unique_lock<std::mutex> lk(bot->mtx);
            bot->cv.wait_for(lk, milliseconds(100), [&] { return bot->stop || !bot->paused || bot->skip; });
            next_tick = Clock::now();
            continue;
        }
        // A pausa não conta no prazo do primeiro áudio: pausar enquanto carregava fazia a música ser pulada no /continuar
        if (was_paused) track_start += now - paused_since;
        was_paused = false;

        // Puxa o PCM disponível (não bloqueia) até ter ~1 s guardado
        while (!eof && fifo.size() < kFifoMax) {
            const int room = static_cast<int>(std::min<size_t>((kFifoMax - fifo.size()) / 2u, rd.size() / 2u));
            if (room <= 0) break;
            const int n = src->ReadAvailable(rd.data(), room);
            if (n > 0) {
                fifo.insert(fifo.end(), rd.begin(), rd.begin() + static_cast<std::ptrdiff_t>(n) * 2);
                last_data = Clock::now();
            } else {
                if (n < 0) eof = true;
                break;
            }
        }

        if (!announced) {
            std::string title = src->Title();
            const bool have_audio = fifo.size() >= static_cast<size_t>(kFrame) * 2u;
            if (!title.empty() || (have_audio && Clock::now() - track_start > milliseconds(2500)) ||
                (eof && have_audio)) {
                if (title.empty()) title = cur.label;
                {
                    std::lock_guard<std::mutex> lk(bot->mtx);
                    bot->current_title = title;
                    bot->duration_s = src->DurationS();
                }
                announced = true;
                if (!cur.again) BotPostChat(bot, "Tocando agora: " + title + "  (pedido por " + cur.requested_by + ")");
                BotBroadcastPeer(bot);
            }
        }

        if (fifo.size() >= static_cast<size_t>(kFrame) * 2u) {
            if (frames_sent == 0 || Clock::now() - last_sent > milliseconds(300)) next_tick = Clock::now();
            std::this_thread::sleep_until(next_tick);

            // Volume (0..200%) + limitador de ganho: em vez de amassar cada amostra (distorcia a música, que já
            // vem perto do máximo), baixa o ganho do quadro inteiro só quando passaria do teto e volta devagar
            const float gain = static_cast<float>(std::clamp(vol, 0, kMusicBotMaxVolume)) / 100.0f;
            float peak = 0.0f;
            for (size_t i = 0; i < pcm.size(); ++i) {
                pcm[i] = static_cast<float>(fifo[i]) * (gain / 32768.0f);
                peak = std::max(peak, std::fabs(pcm[i]));
            }
            const float target_gain = peak > 0.98f ? 0.98f / peak : 1.0f;
            const float start_gain = lim_gain;
            if (target_gain < lim_gain) lim_gain = target_gain;                        // ataque imediato
            else lim_gain = std::min(1.0f, lim_gain + (target_gain - lim_gain) * 0.05f); // volta em ~0,4 s
            if (start_gain < 0.9999f || lim_gain < 0.9999f) {
                for (int f = 0; f < kFrame; ++f) {
                    // rampa dentro do quadro para não dar "clique"
                    const float g = std::min(start_gain, lim_gain) +
                                    (lim_gain - std::min(start_gain, lim_gain)) * (static_cast<float>(f) / kFrame);
                    pcm[f * 2] *= g;
                    pcm[f * 2 + 1] *= g;
                }
            }
            fifo.erase(fifo.begin(), fifo.begin() + static_cast<std::ptrdiff_t>(kFrame) * 2);

            // Quem vai ouvir (ensurdecido não recebe nada, igual à voz das pessoas). Ninguém ouvindo agora: nem codifica
            targets.clear();
            {
                const uint32_t now_ms = NowSteadyMs();
                std::lock_guard<std::mutex> slk(sfu_mtx_);
                for (const auto& r : sfu_routes_) {
                    if (r.voice_channel_id != bot->voice_channel_id || r.deafened || !CanReceiveMedia(r, now_ms)) continue;
                    targets.emplace_back(r.udp_ep, r.cipher);
                }
            }
            const int enc_len = targets.empty() ? 0
                : opus_encode_float(enc, pcm.data(), kFrame, opus_out, static_cast<opus_int32>(sizeof(opus_out)));
            if (enc_len > 0) {
                UdpAudioPacketHeader hdr{};
                hdr.type = UdpPacketType::VoiceAudio;
                hdr.flags = kAudioFlagSpeaking | kAudioFlagStereo;
                hdr.payload_len = static_cast<uint16_t>(enc_len);
                hdr.sender_id = bot->peer_id;
                hdr.udp_token = 0;
                hdr.seq = seq++;
                hdr.timestamp_ms = NowSteadyMs();
                const size_t pn = SerializeUdpAudioInto(hdr, opus_out, static_cast<size_t>(enc_len), pkt, sizeof(pkt));
                if (pn > 0) {
                    for (const auto& [ep, c] : targets) SendSfuSealed(pkt, pn, ep, c);
                    stat_voice_pkts_.fetch_add(targets.size(), std::memory_order_relaxed);
                    stat_udp_bytes_.fetch_add(targets.size() * static_cast<uint64_t>(pn), std::memory_order_relaxed);
                }
            }
            ++frames_sent;
            if (frames_sent % 50 == 0) {
                bool dur_found = false;
                {
                    std::lock_guard<std::mutex> lk(bot->mtx);
                    bot->position_s = static_cast<uint32_t>(frames_sent / 50);
                    // A duração às vezes chega depois do título: o card ganha a barra de tempo quando ela aparecer
                    // (um aviso só; depois o app conta o tempo sozinho, sem o servidor mandar nada a cada segundo)
                    if (announced && bot->duration_s == 0 && frames_sent <= 50u * 30u) {
                        bot->duration_s = src->DurationS();
                        dur_found = bot->duration_s > 0;
                    }
                }
                if (dur_found) BotBroadcastPeer(bot);
            }
            // Depois de 5 s tocando, resolve no YouTube SÓ a próxima da fila (quando chegar a vez, começa na hora).
            // Antes cada /play resolvia na hora: ~12 s de CPU por música, disputando com a atual, e tudo jogado fora
            // com um /parar ou /pular
            if (frames_sent >= 250 && frames_sent % 50 == 0 && bot->backend.prefetch) {
                std::string next_target;
                {
                    std::lock_guard<std::mutex> lk(bot->mtx);
                    if (bot->repeat) next_target = cur.target;
                    else if (!bot->queue.empty()) next_target = bot->queue.front().target;
                }
                if (!next_target.empty() && next_target != prefetched) {
                    prefetched = next_target;
                    bot->backend.prefetch(next_target);
                }
            }
            last_sent = Clock::now();
            next_tick += milliseconds(20);
            if (Clock::now() - next_tick > milliseconds(200)) next_tick = Clock::now();
            set_speaking(true);
            continue;
        }

        if (eof) {
            if (frames_sent == 0) {
                std::string e = src->ErrorText();
                if (e.empty()) {
                    e = "Não consegui tocar \"" + cur.label +
                        "\" (pode ser longo demais — o limite é 2 h —, ser uma live ou estar indisponível).";
                }
                BotPostChat(bot, e);
                Log("[Bot] Música sem áudio: " + cur.target);
            }
            // Só repete o que tocou de verdade (pelo menos 0,2 s): música com erro não vira laço
            if (frames_sent >= 10) {
                std::lock_guard<std::mutex> lk(bot->mtx);
                // Não volta para a fila: com a fila cheia ela ia a 26, e um /pular enquanto o processo da música
                // terminava de fechar era perdido (a repetição já estava na fila e tocava de novo)
                if (bot->repeat && !bot->stop) replay = true;
            }
            end_track();
            continue;
        }

        // Já tocou e parou de chegar áudio (yt-dlp/ffmpeg travado, rede caiu): pula em vez de ficar mudo para sempre
        if (frames_sent > 0 && Clock::now() - last_data > milliseconds(bot->backend.stall_timeout_ms)) {
            BotPostChat(bot, "A música \"" + cur.label + "\" travou no meio, pulei para a próxima.");
            Log("[Bot] Música travada (sem dados): " + cur.target);
            end_track();
            continue;
        }

        if (frames_sent == 0 && Clock::now() - track_start > milliseconds(bot->backend.first_audio_timeout_ms)) {
            BotPostChat(bot, "O YouTube demorou demais pra responder, pulei \"" + cur.label + "\".");
            Log("[Bot] Tempo esgotado esperando áudio: " + cur.target);
            end_track();
            continue;
        }

        // Ainda carregando (yt-dlp) ou buffer vazio por um instante
        if (speaking && Clock::now() - last_sent > milliseconds(400)) set_speaking(false);
        // Enquanto o YouTube não responde (~12 s na VM) basta olhar 20 vezes por segundo: cada volta abre o arquivo do
        // título e disputa a CPU com o próprio yt-dlp
        std::this_thread::sleep_for(milliseconds(frames_sent == 0 ? 50 : 10));
    }

    {
        // Fechar o yt-dlp/ffmpeg pode demorar: até o bot sair da lista, quem der /play recebe "manda de novo" em vez
        // de "Adicionado à fila" (a fila é apagada quando ele termina de sair)
        std::lock_guard<std::mutex> lk(bot->mtx);
        bot->leaving = true;
    }
    if (src) src->Kill();
    src.reset();
    return exit_msg;
}

void VeloxServer::MusicBotThread(std::shared_ptr<MusicBot> bot) {
    std::string exit_msg;
    try {
        exit_msg = MusicBotLoop(bot);
    } catch (const std::exception& e) {
        Log(std::string("[Bot] Erro inesperado no bot de música: ") + e.what());
        exit_msg = "Tive um problema interno e precisei sair da call. Use /play de novo.";
    } catch (...) {
        Log("[Bot] Erro desconhecido no bot de música.");
        exit_msg = "Tive um problema interno e precisei sair da call. Use /play de novo.";
    }

    {
        std::lock_guard<std::mutex> lk(state_mtx_);
        bool was_stopped = false;
        uint64_t cid = 0;
        {
            std::lock_guard<std::mutex> blk(bots_mtx_);
            auto it = music_bots_.find(bot->guild_id);
            if (it != music_bots_.end() && it->second == bot) music_bots_.erase(it);
            retired_bots_.push_back(bot);
        }
        {
            std::lock_guard<std::mutex> blk(bot->mtx);
            was_stopped = bot->stop;
            bot->stop = true;
            bot->speaking = false;
            bot->queue.clear();
            cid = bot->text_channel_id;
        }
        if (running_.load()) {
            // Quem deu /parar já recebeu a resposta; nos outros casos avisa por que saiu
            if (!was_stopped && !exit_msg.empty()) PostBotChatLocked(bot->guild_id, cid, exit_msg);
            BroadcastStateSyncLocked();
        }
    }
    Log("[Bot] GABBOT saiu da call (guild " + std::to_string(bot->guild_id) + ")");
    bot->finished.store(true);
}

} // namespace velox
