#include "server/music_bot.hpp"
#include "common/chat_extras.hpp"

#include <algorithm>
#include <atomic>
#include <cctype>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <map>
#include <memory>
#include <mutex>
#include <thread>
#include <vector>

#ifndef _WIN32
#include <cerrno>
#include <chrono>
#include <csignal>
#include <dirent.h>
#include <fcntl.h>
#include <spawn.h>
#include <sys/resource.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <unistd.h>
extern char** environ;
#endif

namespace velox {

namespace {

std::string Trim(const std::string& s) {
    size_t a = 0, b = s.size();
    while (a < b && std::isspace(static_cast<unsigned char>(s[a]))) ++a;
    while (b > a && std::isspace(static_cast<unsigned char>(s[b - 1]))) --b;
    return s.substr(a, b - a);
}

std::string Lower(std::string s) {
    for (char& c : s) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return s;
}

bool StartsWithI(const std::string& s, const char* prefix) {
    const size_t n = std::strlen(prefix);
    if (s.size() < n) return false;
    for (size_t i = 0; i < n; ++i) {
        if (std::tolower(static_cast<unsigned char>(s[i])) != std::tolower(static_cast<unsigned char>(prefix[i]))) return false;
    }
    return true;
}

// Texto de busca: tira caracteres de controle e limita o tamanho (vai como UM argumento, depois do "--")
std::string SanitizeSearchText(const std::string& s, size_t max_len) {
    std::string out;
    out.reserve(std::min(s.size(), max_len));
    for (unsigned char c : s) {
        if (c < 0x20 || c == 0x7F) c = ' ';
        out.push_back(static_cast<char>(c));
        if (out.size() >= max_len) break;
    }
    // O corte é por byte: não deixa um acento ou emoji partido no fim (o yt-dlp recebia UTF-8 inválido)
    if (out.size() >= max_len) {
        size_t lead = out.size();
        while (lead > 0 && (static_cast<unsigned char>(out[lead - 1]) & 0xC0) == 0x80) --lead;
        if (lead > 0) {
            const unsigned char b = static_cast<unsigned char>(out[lead - 1]);
            const size_t need = b >= 0xF0 ? 4 : b >= 0xE0 ? 3 : b >= 0xC0 ? 2 : 1;
            if (out.size() - (lead - 1) < need) out.resize(lead - 1);
        }
    }
    return Trim(out);
}

bool LooksLikeUrl(const std::string& s) {
    if (s.find("://") != std::string::npos) return true;
    if (StartsWithI(s, "www.") || StartsWithI(s, "youtube.com") || StartsWithI(s, "m.youtube.com") ||
        StartsWithI(s, "music.youtube.com") || StartsWithI(s, "youtu.be")) {
        return true;
    }
    // "algo.com/caminho" sem espaço também conta como link (de outro site -> recusado)
    if (s.find(' ') == std::string::npos && s.find('.') != std::string::npos && s.find('/') != std::string::npos) {
        return true;
    }
    return false;
}

} // namespace

ParsedBotCommand ParseBotCommand(const std::string& content) {
    ParsedBotCommand out;
    const std::string t = Trim(content);
    if (t.size() < 2 || t[0] != '/') return out;
    size_t sp = 1;
    while (sp < t.size() && !std::isspace(static_cast<unsigned char>(t[sp]))) ++sp;
    const std::string name = Lower(t.substr(1, sp - 1));
    out.arg = Trim(t.substr(sp));

    if (name == "play" || name == "tocar" || name == "p") out.cmd = BotCmd::Play;
    else if (name == "pause" || name == "pausar") out.cmd = BotCmd::Pause;
    else if (name == "continuar" || name == "resume" || name == "retomar") out.cmd = BotCmd::Resume;
    else if (name == "pular" || name == "skip" || name == "proxima" || name == "próxima") out.cmd = BotCmd::Skip;
    else if (name == "parar" || name == "stop" || name == "sair") out.cmd = BotCmd::Stop;
    else if (name == "volume" || name == "vol") out.cmd = BotCmd::Volume;
    else if (name == "fila" || name == "queue") out.cmd = BotCmd::Queue;
    else if (name == "tocando" || name == "np" || name == "agora") out.cmd = BotCmd::NowPlaying;
    else if (name == "remover" || name == "remove" || name == "tirar") out.cmd = BotCmd::Remove;
    else if (name == "limpar" || name == "clear") out.cmd = BotCmd::Clear;
    else if (name == "repetir" || name == "loop") out.cmd = BotCmd::Repeat;
    else if (name == "furar" || name == "playnext" || name == "pn") out.cmd = BotCmd::PlayNext;
    else if (name == "embaralhar" || name == "misturar" || name == "shuffle") out.cmd = BotCmd::Shuffle;
    else if (name == "ajuda" || name == "help" || name == "comandos") out.cmd = BotCmd::Help;
    else return ParsedBotCommand{}; // "/qualquercoisa" é só uma mensagem normal

    if (out.cmd == BotCmd::Play && out.arg.empty()) {
        out.error = "Use /play <link do YouTube ou nome da música>.";
    }
    if (out.cmd == BotCmd::PlayNext && out.arg.empty()) {
        out.error = "Use /furar <link do YouTube ou nome da música> (entra logo depois da atual).";
    }
    if (out.cmd == BotCmd::Remove) {
        const bool digits = !out.arg.empty() && out.arg.size() <= 3 &&
                            std::all_of(out.arg.begin(), out.arg.end(), [](unsigned char c) { return std::isdigit(c) != 0; });
        out.index = digits ? std::atoi(out.arg.c_str()) : 0;
        if (out.index <= 0) out.error = "Use /remover <número da música na /fila> (ex.: /remover 2).";
    }
    if (out.cmd == BotCmd::Volume && !out.arg.empty()) {
        std::string num = out.arg;
        if (!num.empty() && num.back() == '%') num.pop_back();
        num = Trim(num);
        bool digits = !num.empty() && num.size() <= 4 &&
                      std::all_of(num.begin(), num.end(), [](unsigned char c) { return std::isdigit(c) != 0; });
        if (!digits) {
            out.error = "Use /volume <0 a 200> (ex.: /volume 80).";
        } else {
            const int v = std::atoi(num.c_str());
            if (v < 0 || v > kMusicBotMaxVolume) {
                out.error = "O volume vai de 0 a 200.";
            } else {
                out.volume = v;
            }
        }
    }
    return out;
}

bool IsAllowedYoutubeUrl(const std::string& url) {
    if (url.empty() || url.size() > 400) return false;
    for (unsigned char c : url) {
        if (c <= 0x20 || c == 0x7F || c == '\\' || c == '"' || c == '\'') return false;
    }
    std::string rest;
    if (StartsWithI(url, "https://")) rest = url.substr(8);
    else if (StartsWithI(url, "http://")) rest = url.substr(7);
    else return false;

    const size_t end = rest.find_first_of("/?#");
    const std::string authority = Lower(rest.substr(0, end));
    if (authority.empty() || authority.find('@') != std::string::npos || authority.find(':') != std::string::npos) {
        return false;
    }
    static const char* kHosts[] = {"youtube.com", "www.youtube.com", "m.youtube.com", "music.youtube.com",
                                   "youtu.be", "www.youtu.be"};
    for (const char* h : kHosts) {
        if (authority == h) {
            // youtu.be precisa do ID do vídeo no caminho
            if (authority.find("youtu.be") != std::string::npos) {
                return end != std::string::npos && rest.size() > end + 1 && rest[end] == '/';
            }
            return true;
        }
    }
    return false;
}

bool ResolvePlayTarget(const std::string& arg, std::string& out_target, std::string& out_error) {
    out_target.clear();
    out_error.clear();
    const std::string a = Trim(arg);
    if (a.empty()) {
        out_error = "Use /play <link do YouTube ou nome da música>.";
        return false;
    }
    if (LooksLikeUrl(a)) {
        std::string url = a;
        if (url.find("://") == std::string::npos) url = "https://" + url;
        if (!IsAllowedYoutubeUrl(url)) {
            out_error = "Só aceito links do YouTube (youtube.com, youtu.be ou music.youtube.com) ou o nome da música.";
            return false;
        }
        out_target = url;
        return true;
    }
    const std::string text = SanitizeSearchText(a, 150);
    if (text.empty()) {
        out_error = "Use /play <link do YouTube ou nome da música>.";
        return false;
    }
    out_target = "ytsearch1:" + text;
    return true;
}

std::string FirstYoutubeLinkIn(const std::string& text) {
    if (text.find("you") == std::string::npos) return {}; // youtube.com / youtu.be: nada a procurar
    for (const auto& link : ExtractChatLinks(text, 8)) {
        if (IsAllowedYoutubeUrl(link)) return link;
    }
    return {};
}

std::string FormatBotTime(uint32_t seconds) {
    const uint32_t h = seconds / 3600u, m = (seconds / 60u) % 60u, s = seconds % 60u;
    char buf[24];
    if (h > 0) std::snprintf(buf, sizeof(buf), "%u:%02u:%02u", h, m, s);
    else std::snprintf(buf, sizeof(buf), "%u:%02u", m, s);
    return buf;
}

std::string MusicBotHelpText() {
    return "Comandos do GABBOT (precisa estar num canal de voz):\n"
           "/play <link do YouTube ou nome> - toca ou põe na fila\n"
           "/pause - pausa   /continuar - volta a tocar\n"
           "/pular - próxima música   /parar - para tudo e o bot sai\n"
           "/volume <0-200> - volume do bot para todos   /fila - mostra a fila\n"
           "/tocando - que música é essa e em que ponto está\n"
           "/remover <número> - tira uma música da fila   /limpar - esvazia a fila\n"
           "/repetir - liga ou desliga repetir a música atual\n"
           "/furar <música> - entra logo depois da atual   /embaralhar - mistura a fila";
}

std::string FriendlyYtDlpError(const std::string& err) {
    const std::string e = Lower(err);
    if (e.find("private video") != std::string::npos) return "Esse vídeo é privado.";
    if (e.find("sign in to confirm your age") != std::string::npos || e.find("age-restricted") != std::string::npos ||
        e.find("inappropriate for some users") != std::string::npos) {
        return "Esse vídeo tem restrição de idade, não consigo tocar.";
    }
    if (e.find("not a bot") != std::string::npos || e.find("sign in to confirm") != std::string::npos ||
        e.find("cookies") != std::string::npos || e.find("http error 403") != std::string::npos ||
        e.find("http error 429") != std::string::npos) {
        return "O YouTube bloqueou o servidor (a conta/cookies do YouTube precisa ser renovada).";
    }
    if (e.find("video unavailable") != std::string::npos || e.find("not available") != std::string::npos ||
        e.find("has been removed") != std::string::npos || e.find("does not exist") != std::string::npos) {
        return "Esse vídeo não está disponível.";
    }
    if (e.find("live") != std::string::npos && e.find("premiere") != std::string::npos) {
        return "Esse vídeo ainda não estreou.";
    }
    if (e.find("unable to download") != std::string::npos || e.find("timed out") != std::string::npos ||
        e.find("connection") != std::string::npos) {
        return "Falhou a conexão com o YouTube. Tenta de novo daqui a pouco.";
    }
    return "Não consegui tocar essa música (o YouTube devolveu um erro).";
}

// ----------------------------------------------------------------------------------------------
// Gerador de seno (testes)
// ----------------------------------------------------------------------------------------------
namespace {
class SineBotSource final : public BotAudioSource {
public:
    SineBotSource(double freq, float amp, uint32_t duration_ms, std::string title)
        : freq_(freq), amp_(std::clamp(amp, 0.0f, 1.0f)),
          total_frames_(static_cast<uint64_t>(duration_ms) * 48u), title_(std::move(title)) {}
    int ReadAvailable(int16_t* out, int max_frames) override {
        if (killed_ || pos_ >= total_frames_) return -1;
        const uint64_t left = total_frames_ - pos_;
        const int n = static_cast<int>(std::min<uint64_t>(left, static_cast<uint64_t>(std::max(0, max_frames))));
        constexpr double kTwoPi = 6.28318530717958647692;
        for (int i = 0; i < n; ++i) {
            const double t = static_cast<double>(pos_ + static_cast<uint64_t>(i)) / 48000.0;
            const auto s = static_cast<int16_t>(std::lround(std::sin(kTwoPi * freq_ * t) * amp_ * 32767.0));
            out[i * 2] = s;
            out[i * 2 + 1] = s;
        }
        pos_ += static_cast<uint64_t>(n);
        return n;
    }
    std::string Title() override { return title_; }
    uint32_t DurationS() override { return static_cast<uint32_t>((total_frames_ + 47999u) / 48000u); }
    std::string ErrorText() override { return {}; }
    void Kill() override { killed_ = true; }

private:
    double freq_;
    float amp_;
    uint64_t total_frames_;
    uint64_t pos_ = 0;
    bool killed_ = false;
    std::string title_;
};
} // namespace

std::unique_ptr<BotAudioSource> MakeSineBotSource(double freq_hz, float amplitude, uint32_t duration_ms,
                                                  const std::string& title) {
    return std::make_unique<SineBotSource>(freq_hz, amplitude, duration_ms, title);
}

// ----------------------------------------------------------------------------------------------
// Configuração por variáveis de ambiente
// ----------------------------------------------------------------------------------------------
namespace {
std::string EnvOr(const char* name, const std::string& fallback) {
    const char* v = std::getenv(name);
    return (v && *v) ? std::string(v) : fallback;
}
} // namespace

MusicBotConfig MusicBotConfig::FromEnvironment(const std::string& state_dir) {
    MusicBotConfig c;
    const std::string en = EnvOr("GABCORD_MUSICBOT", "1");
    c.enabled = !(en == "0" || Lower(en) == "false" || Lower(en) == "off");
    c.ytdlp_path = EnvOr("GABCORD_YTDLP", "/opt/ytdlp/bin/yt-dlp");
    c.deno_path = EnvOr("GABCORD_DENO", "/opt/ytdlp/bin/deno");
    c.ffmpeg_path = EnvOr("GABCORD_FFMPEG", "/usr/bin/ffmpeg");
    c.cookies_path = EnvOr("GABCORD_YT_COOKIES", "/var/lib/gabcord/youtube_cookies.txt");
    const std::string base = state_dir.empty() ? std::string(".") : state_dir;
    c.work_dir = EnvOr("GABCORD_MUSICBOT_DIR", base + "/musicbot");
    const std::string maxs = EnvOr("GABCORD_MUSICBOT_MAX_SECONDS", "7200");
    const long v = std::strtol(maxs.c_str(), nullptr, 10);
    if (v >= 30 && v <= 6L * 3600L) c.max_duration_s = static_cast<uint32_t>(v);
    return c;
}

#ifndef _WIN32
// ----------------------------------------------------------------------------------------------
// Fonte yt-dlp + ffmpeg (Linux): yt-dlp -o - | ffmpeg -> PCM s16le 48 kHz estéreo, sem shell
// ----------------------------------------------------------------------------------------------
namespace {

bool CopyFileTo(const std::string& src, const std::string& dst) {
    const int in = ::open(src.c_str(), O_RDONLY | O_CLOEXEC);
    if (in < 0) return false;
    const int out = ::open(dst.c_str(), O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0600);
    if (out < 0) {
        ::close(in);
        return false;
    }
    char buf[16384];
    bool ok = true;
    for (;;) {
        const ssize_t n = ::read(in, buf, sizeof(buf));
        if (n == 0) break;
        if (n < 0) {
            if (errno == EINTR) continue;
            ok = false;
            break;
        }
        ssize_t off = 0;
        while (off < n) {
            const ssize_t w = ::write(out, buf + off, static_cast<size_t>(n - off));
            if (w < 0) {
                if (errno == EINTR) continue;
                ok = false;
                break;
            }
            off += w;
        }
        if (!ok) break;
    }
    ::close(in);
    ::close(out);
    return ok;
}

struct SpawnPrep {
    posix_spawn_file_actions_t fa;
    posix_spawnattr_t attr;
    SpawnPrep(pid_t pgroup) {
        posix_spawn_file_actions_init(&fa);
        posix_spawnattr_init(&attr);
        sigset_t none, defs;
        sigemptyset(&none);
        sigemptyset(&defs);
        sigaddset(&defs, SIGPIPE);
        sigaddset(&defs, SIGINT);
        sigaddset(&defs, SIGTERM);
        sigaddset(&defs, SIGHUP);
        posix_spawnattr_setsigmask(&attr, &none);
        posix_spawnattr_setsigdefault(&attr, &defs);
        posix_spawnattr_setpgroup(&attr, pgroup);
        posix_spawnattr_setflags(&attr, POSIX_SPAWN_SETPGROUP | POSIX_SPAWN_SETSIGMASK | POSIX_SPAWN_SETSIGDEF);
    }
    ~SpawnPrep() {
        posix_spawn_file_actions_destroy(&fa);
        posix_spawnattr_destroy(&attr);
    }
    void CloseOthers() {
#if defined(__GLIBC__) && defined(__GLIBC_PREREQ)
#if __GLIBC_PREREQ(2, 34)
        posix_spawn_file_actions_addclosefrom_np(&fa, 3);
#endif
#endif
    }
};

class YtDlpSource final : public BotAudioSource {
public:
    ~YtDlpSource() override { Kill(); }

    // info_json: link já resolvido antes (prefetch) -> pula o desafio do YouTube e começa em ~2 s.
    // fast_client: pede só pelo cliente de TV (um desafio de JavaScript em vez de dois: ~12 s em vez de ~19 s na VM)
    bool Start(const MusicBotConfig& cfg, const std::string& target, std::string& err,
               const std::string& info_json = std::string(), bool fast_client = true) {
        static std::atomic<uint32_t> s_counter{0};
        const uint32_t n = ++s_counter;
        ::mkdir(cfg.work_dir.c_str(), 0700);
        const std::string tag = cfg.work_dir + "/track_" + std::to_string(static_cast<long>(::getpid())) + "_" + std::to_string(n);
        cookie_copy_ = tag + "_cookies.txt";
        title_file_ = tag + "_title.txt";
        ::unlink(title_file_.c_str());
        dur_file_ = tag + "_dur.txt";
        ::unlink(dur_file_.c_str());
        // O yt-dlp reescreve o arquivo de cookies no fim: ele recebe uma CÓPIA, o original nunca é tocado
        if (!CopyFileTo(cfg.cookies_path, cookie_copy_)) {
            err = "Não consegui ler o arquivo de cookies do YouTube no servidor.";
            return false;
        }

        int a[2] = {-1, -1}, b[2] = {-1, -1}, c[2] = {-1, -1};
        if (::pipe2(a, O_CLOEXEC) != 0 || ::pipe2(b, O_CLOEXEC) != 0 || ::pipe2(c, O_CLOEXEC) != 0) {
            for (int fd : {a[0], a[1], b[0], b[1], c[0], c[1]}) if (fd >= 0) ::close(fd);
            err = "Falha interna ao preparar o áudio (pipe).";
            return false;
        }

        // 1) ffmpeg (líder do grupo de processos): stdin = saída do yt-dlp, stdout = PCM para o servidor
        std::vector<std::string> fargs = {
            cfg.ffmpeg_path, "-hide_banner", "-loglevel", "error", "-threads", "1",
            "-i", "pipe:0", "-vn", "-ac", "2", "-ar", "48000", "-f", "s16le", "pipe:1"};
        {
            SpawnPrep sp(0);
            posix_spawn_file_actions_adddup2(&sp.fa, a[0], 0);
            posix_spawn_file_actions_adddup2(&sp.fa, b[1], 1);
            posix_spawn_file_actions_addopen(&sp.fa, 2, "/dev/null", O_WRONLY, 0);
            sp.CloseOthers();
            std::vector<char*> argv;
            for (auto& s : fargs) argv.push_back(s.data());
            argv.push_back(nullptr);
            if (posix_spawn(&ffmpeg_pid_, cfg.ffmpeg_path.c_str(), &sp.fa, &sp.attr, argv.data(), environ) != 0) {
                ffmpeg_pid_ = -1;
            }
        }
        if (ffmpeg_pid_ <= 0) {
            for (int fd : {a[0], a[1], b[0], b[1], c[0], c[1]}) ::close(fd);
            err = "O ffmpeg não está instalado no servidor.";
            return false;
        }
        pgid_ = ffmpeg_pid_;

        // 2) yt-dlp no mesmo grupo (o deno que ele abre também cai junto no kill do grupo)
        const std::string filter = "duration<=" + std::to_string(cfg.max_duration_s) + " & !is_live";
        std::vector<std::string> yargs = {
            cfg.ytdlp_path,
            "--no-playlist", "--no-part", "--quiet", "--no-warnings", "--no-progress",
            "--no-simulate", "--print-to-file", "%(title)s", title_file_,
            "--print-to-file", "%(duration)s", dur_file_,
            "--match-filters", filter,
            "-f", "bestaudio/best",
            "--socket-timeout", "15",
            "--cookies", cookie_copy_,
            "--cache-dir", cfg.work_dir + "/cache",
            "--js-runtimes", "deno:" + cfg.deno_path,
            "-o", "-"};
        if (!info_json.empty()) {
            yargs.push_back("--load-info-json");
            yargs.push_back(info_json);
        } else {
            if (fast_client) {
                yargs.push_back("--extractor-args");
                yargs.push_back("youtube:player_client=tv_downgraded");
            }
            yargs.push_back("--");
            yargs.push_back(target);
        }
        {
            SpawnPrep sp(pgid_);
            posix_spawn_file_actions_addopen(&sp.fa, 0, "/dev/null", O_RDONLY, 0);
            posix_spawn_file_actions_adddup2(&sp.fa, a[1], 1);
            posix_spawn_file_actions_adddup2(&sp.fa, c[1], 2);
            sp.CloseOthers();
            std::vector<char*> argv;
            for (auto& s : yargs) argv.push_back(s.data());
            argv.push_back(nullptr);
            if (posix_spawn(&ytdlp_pid_, cfg.ytdlp_path.c_str(), &sp.fa, &sp.attr, argv.data(), environ) != 0) {
                ytdlp_pid_ = -1;
            }
        }
        ::close(a[0]);
        ::close(a[1]);
        ::close(b[1]);
        ::close(c[1]);
        pcm_fd_ = b[0];
        err_fd_ = c[0];
        ::fcntl(pcm_fd_, F_SETFL, ::fcntl(pcm_fd_, F_GETFL) | O_NONBLOCK);
        ::fcntl(err_fd_, F_SETFL, ::fcntl(err_fd_, F_GETFL) | O_NONBLOCK);
        if (ytdlp_pid_ <= 0) {
            Kill();
            err = "O yt-dlp não está instalado no servidor.";
            return false;
        }
        // Prioridade baixa: a música nunca rouba CPU do repasse de voz
        ::setpriority(PRIO_PROCESS, static_cast<id_t>(ffmpeg_pid_), 10);
        ::setpriority(PRIO_PROCESS, static_cast<id_t>(ytdlp_pid_), 10);
        return true;
    }

    int ReadAvailable(int16_t* out, int max_frames) override {
        DrainStderr();
        if (pcm_fd_ < 0) return -1;
        const size_t want = static_cast<size_t>(std::max(0, max_frames)) * 4u;
        if (partial_.size() < want) {
            uint8_t buf[16384];
            while (partial_.size() < want) {
                const size_t room = std::min(sizeof(buf), want - partial_.size() + 3u);
                const ssize_t n = ::read(pcm_fd_, buf, room);
                if (n > 0) {
                    partial_.insert(partial_.end(), buf, buf + n);
                    continue;
                }
                if (n == 0) {
                    eof_ = true;
                    break;
                }
                if (errno == EINTR) continue;
                if (errno != EAGAIN && errno != EWOULDBLOCK) eof_ = true;
                break;
            }
        }
        const size_t frames = std::min(partial_.size() / 4u, static_cast<size_t>(std::max(0, max_frames)));
        if (frames > 0) {
            std::memcpy(out, partial_.data(), frames * 4u);
            partial_.erase(partial_.begin(), partial_.begin() + static_cast<std::ptrdiff_t>(frames * 4u));
            return static_cast<int>(frames);
        }
        return eof_ ? -1 : 0;
    }

    std::string Title() override {
        if (title_.empty() && !title_file_.empty()) {
            const int fd = ::open(title_file_.c_str(), O_RDONLY | O_CLOEXEC);
            if (fd >= 0) {
                char buf[512];
                const ssize_t n = ::read(fd, buf, sizeof(buf) - 1);
                ::close(fd);
                if (n > 0) {
                    std::string t(buf, static_cast<size_t>(n));
                    const size_t nl = t.find('\n');
                    if (nl != std::string::npos) {
                        t.resize(nl);
                        title_ = Trim(t);
                    }
                }
            }
        }
        return title_;
    }

    // Escrita pelo yt-dlp junto com o título ("212" ou "NA" quando o vídeo não informa)
    uint32_t DurationS() override {
        if (duration_s_ == 0 && !dur_file_.empty()) {
            const int fd = ::open(dur_file_.c_str(), O_RDONLY | O_CLOEXEC);
            if (fd >= 0) {
                char buf[32] = {};
                const ssize_t n = ::read(fd, buf, sizeof(buf) - 1);
                ::close(fd);
                if (n > 0 && std::memchr(buf, '\n', static_cast<size_t>(n)) != nullptr) {
                    const double d = std::strtod(buf, nullptr);
                    if (d >= 1.0 && d <= 6.0 * 3600.0) duration_s_ = static_cast<uint32_t>(std::lround(d));
                }
            }
        }
        return duration_s_;
    }

    std::string ErrorText() override {
        DrainStderr();
        return stderr_.empty() ? std::string{} : FriendlyYtDlpError(stderr_);
    }

    std::string RawError() const { return stderr_; }

    void Kill() override {
        if (pgid_ > 0) {
            // Os filhos ainda não foram colhidos (waitpid), então o grupo continua reservado: o kill acerta só eles
            ::kill(-pgid_, SIGKILL);
            pgid_ = -1;
        }
        if (ffmpeg_pid_ > 0) {
            while (::waitpid(ffmpeg_pid_, nullptr, 0) < 0 && errno == EINTR) {}
            ffmpeg_pid_ = -1;
        }
        if (ytdlp_pid_ > 0) {
            while (::waitpid(ytdlp_pid_, nullptr, 0) < 0 && errno == EINTR) {}
            ytdlp_pid_ = -1;
        }
        if (pcm_fd_ >= 0) { ::close(pcm_fd_); pcm_fd_ = -1; }
        if (err_fd_ >= 0) { DrainStderr(); ::close(err_fd_); err_fd_ = -1; }
        if (!cookie_copy_.empty()) { ::unlink(cookie_copy_.c_str()); cookie_copy_.clear(); }
        if (!title_file_.empty()) { Title(); ::unlink(title_file_.c_str()); title_file_.clear(); }
        if (!dur_file_.empty()) { DurationS(); ::unlink(dur_file_.c_str()); dur_file_.clear(); }
    }

private:
    void DrainStderr() {
        if (err_fd_ < 0) return;
        char buf[2048];
        for (;;) {
            const ssize_t n = ::read(err_fd_, buf, sizeof(buf));
            if (n > 0) {
                if (stderr_.size() < 8192) stderr_.append(buf, static_cast<size_t>(std::min<ssize_t>(n, 8192)));
                continue;
            }
            if (n < 0 && errno == EINTR) continue;
            break;
        }
    }

    pid_t ffmpeg_pid_ = -1;
    pid_t ytdlp_pid_ = -1;
    pid_t pgid_ = -1;
    int pcm_fd_ = -1;
    int err_fd_ = -1;
    bool eof_ = false;
    std::vector<uint8_t> partial_;
    std::string stderr_;
    std::string title_;
    std::string cookie_copy_;
    std::string title_file_;
    std::string dur_file_;
    uint32_t duration_s_ = 0;
};

// Resolve links no YouTube em segundo plano (um por vez, prioridade baixa) e guarda o resultado (info.json).
// Assim a próxima música da fila já está pronta quando a atual acaba, sem esperar o desafio do YouTube.
class YtResolver : public std::enable_shared_from_this<YtResolver> {
public:
    explicit YtResolver(MusicBotConfig cfg) : cfg_(std::move(cfg)) {}

    enum class State { None, Pending, Ready, Failed };

    void Request(const std::string& target) {
        std::lock_guard<std::mutex> lk(mtx_);
        if (stopping_) return;
        PruneLocked();
        auto& e = entries_[target];
        if (e.state == State::Pending || e.state == State::Ready) return;
        e = Entry{};
        e.state = State::Pending;
        e.created = std::chrono::steady_clock::now();
        pending_.push_back(target);
        if (!worker_running_) {
            worker_running_ = true;
            if (worker_.joinable()) worker_.join();
            worker_ = std::thread([self = shared_from_this()] { self->WorkerLoop(); });
        }
    }

    // Estado atual do alvo; se pronto, devolve o caminho do info.json. Ele continua guardado (por até 3 h): tocar a
    // mesma música de novo começa em ~2 s, sem os ~12 s de CPU do desafio do YouTube
    State Take(const std::string& target, std::string& out_path, std::string& out_error) {
        std::lock_guard<std::mutex> lk(mtx_);
        PruneLocked(); // link resolvido há horas já expirou: não entrega
        auto it = entries_.find(target);
        if (it == entries_.end()) return State::None;
        const State st = it->second.state;
        if (st == State::Ready) {
            out_path = it->second.path;
            it->second.last_used = std::chrono::steady_clock::now();
        } else if (st == State::Failed) {
            out_error = it->second.error;
            entries_.erase(it);
        }
        return st;
    }

    // O link guardado não serve mais (o YouTube recusou): da próxima vez resolve de novo
    void Forget(const std::string& target) {
        std::lock_guard<std::mutex> lk(mtx_);
        auto it = entries_.find(target);
        if (it == entries_.end() || it->second.state == State::Pending) return;
        if (!it->second.path.empty()) ::unlink(it->second.path.c_str());
        entries_.erase(it);
    }

    // Desligamento: para a fila, mata o yt-dlp em andamento (grupo inteiro) e espera a thread
    void Shutdown() {
        std::thread t;
        {
            std::lock_guard<std::mutex> lk(mtx_);
            stopping_ = true;
            pending_.clear();
            if (child_pgid_ > 0) ::kill(-child_pgid_, SIGKILL);
            t = std::move(worker_);
        }
        if (t.joinable()) {
            if (t.get_id() == std::this_thread::get_id()) t.detach();
            else t.join();
        }
        std::lock_guard<std::mutex> lk(mtx_);
        for (auto& [target, e] : entries_) {
            if (!e.path.empty()) ::unlink(e.path.c_str());
        }
        entries_.clear();
    }

    ~YtResolver() {
        // A thread segura uma referência (shared_from_this): se o destrutor roda, ela já acabou ou é ela mesma
        if (worker_.joinable()) {
            if (worker_.get_id() == std::this_thread::get_id()) worker_.detach();
            else worker_.join();
        }
    }

private:
    struct Entry {
        State state = State::None;
        std::string path;
        std::string error;
        std::chrono::steady_clock::time_point created{};
        std::chrono::steady_clock::time_point last_used{};
    };
    static constexpr size_t kMaxResolved = 40; // cada info.json tem ~200 KB

    void PruneLocked() {
        // Link resolvido vale umas horas (as URLs do YouTube expiram); descarta os velhos
        const auto now = std::chrono::steady_clock::now();
        for (auto it = entries_.begin(); it != entries_.end();) {
            if (it->second.state != State::Pending && now - it->second.created > std::chrono::hours(3)) {
                if (!it->second.path.empty()) ::unlink(it->second.path.c_str());
                it = entries_.erase(it);
            } else {
                ++it;
            }
        }
        while (entries_.size() > kMaxResolved) {
            auto oldest = entries_.end();
            for (auto it = entries_.begin(); it != entries_.end(); ++it) {
                if (it->second.state == State::Pending) continue;
                if (oldest == entries_.end() || it->second.last_used < oldest->second.last_used) oldest = it;
            }
            if (oldest == entries_.end()) break;
            if (!oldest->second.path.empty()) ::unlink(oldest->second.path.c_str());
            entries_.erase(oldest);
        }
    }

    void WorkerLoop() {
        for (;;) {
            std::string target;
            {
                std::lock_guard<std::mutex> lk(mtx_);
                if (pending_.empty()) {
                    worker_running_ = false;
                    return;
                }
                target = pending_.front();
                pending_.erase(pending_.begin());
            }
            std::string path, err;
            bool ok = ResolveOnce(target, true, path, err);
            if (!ok) ok = ResolveOnce(target, false, path, err); // cliente de TV falhou: tenta o caminho padrão
            std::lock_guard<std::mutex> lk(mtx_);
            auto it = entries_.find(target);
            if (it == entries_.end()) {
                if (ok) ::unlink(path.c_str());
                continue;
            }
            it->second.state = ok ? State::Ready : State::Failed;
            it->second.path = ok ? path : std::string{};
            it->second.error = err;
            it->second.created = std::chrono::steady_clock::now();
            it->second.last_used = it->second.created;
        }
    }

    bool ResolveOnce(const std::string& target, bool fast_client, std::string& out_path, std::string& out_err) {
        static std::atomic<uint32_t> s_counter{0};
        out_err.clear();
        ::mkdir(cfg_.work_dir.c_str(), 0700);
        const std::string tag = cfg_.work_dir + "/info_" + std::to_string(static_cast<long>(::getpid())) + "_" +
                                std::to_string(++s_counter);
        const std::string cookies = tag + "_cookies.txt";
        const std::string json = tag + ".json";
        const std::string errf = tag + ".err";
        if (!CopyFileTo(cfg_.cookies_path, cookies)) {
            out_err = "Não consegui ler o arquivo de cookies do YouTube no servidor.";
            return false;
        }
        const std::string filter = "duration<=" + std::to_string(cfg_.max_duration_s) + " & !is_live";
        std::vector<std::string> args = {
            cfg_.ytdlp_path, "--dump-json", "--no-playlist", "--quiet", "--no-warnings",
            "--match-filters", filter, "-f", "bestaudio/best", "--socket-timeout", "15",
            "--cookies", cookies, "--cache-dir", cfg_.work_dir + "/cache",
            "--js-runtimes", "deno:" + cfg_.deno_path};
        if (fast_client) {
            args.push_back("--extractor-args");
            args.push_back("youtube:player_client=tv_downgraded");
        }
        args.push_back("--");
        args.push_back(target);

        const int out_fd = ::open(json.c_str(), O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0600);
        const int err_fd = ::open(errf.c_str(), O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0600);
        pid_t pid = -1;
        if (out_fd >= 0 && err_fd >= 0) {
            SpawnPrep sp(0);
            posix_spawn_file_actions_addopen(&sp.fa, 0, "/dev/null", O_RDONLY, 0);
            posix_spawn_file_actions_adddup2(&sp.fa, out_fd, 1);
            posix_spawn_file_actions_adddup2(&sp.fa, err_fd, 2);
            sp.CloseOthers();
            std::vector<char*> argv;
            for (auto& s : args) argv.push_back(s.data());
            argv.push_back(nullptr);
            if (posix_spawn(&pid, cfg_.ytdlp_path.c_str(), &sp.fa, &sp.attr, argv.data(), environ) != 0) pid = -1;
        }
        if (out_fd >= 0) ::close(out_fd);
        if (err_fd >= 0) ::close(err_fd);
        int status = -1;
        if (pid > 0) {
            ::setpriority(PRIO_PROCESS, static_cast<id_t>(pid), 10);
            {
                std::lock_guard<std::mutex> lk(mtx_);
                child_pgid_ = pid; // SpawnPrep(0): o yt-dlp abre um grupo próprio (o deno dele vai junto no kill)
                if (stopping_) ::kill(-pid, SIGKILL);
            }
            // Prazo de 60 s (antes esperava para sempre se o YouTube travasse) e para logo no desligamento
            const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(60);
            bool reaped = false;
            while (!reaped) {
                const pid_t w = ::waitpid(pid, &status, WNOHANG);
                if (w == pid || (w < 0 && errno != EINTR)) { reaped = true; break; }
                bool stop_now = false;
                {
                    std::lock_guard<std::mutex> lk(mtx_);
                    stop_now = stopping_;
                }
                if (stop_now || std::chrono::steady_clock::now() >= deadline) {
                    ::kill(-pid, SIGKILL);
                    while (::waitpid(pid, &status, 0) < 0 && errno == EINTR) {}
                    status = -1;
                    if (!stop_now) out_err = "O YouTube demorou demais para responder.";
                    reaped = true;
                    break;
                }
                std::this_thread::sleep_for(std::chrono::milliseconds(100));
            }
            std::lock_guard<std::mutex> lk(mtx_);
            child_pgid_ = 0;
        }
        ::unlink(cookies.c_str());
        struct stat stj {};
        const bool ok = pid > 0 && WIFEXITED(status) && WEXITSTATUS(status) == 0 &&
                        ::stat(json.c_str(), &stj) == 0 && stj.st_size > 2;
        if (!ok) {
            std::string e;
            const int fd = ::open(errf.c_str(), O_RDONLY | O_CLOEXEC);
            if (fd >= 0) {
                char buf[4096];
                const ssize_t n = ::read(fd, buf, sizeof(buf));
                if (n > 0) e.assign(buf, static_cast<size_t>(n));
                ::close(fd);
            }
            if (out_err.empty()) {
                out_err = e.empty() ? std::string("Não consegui abrir essa música.") : FriendlyYtDlpError(e);
            }
            ::unlink(json.c_str());
        } else {
            out_path = json;
        }
        ::unlink(errf.c_str());
        return ok;
    }

    MusicBotConfig cfg_;
    std::mutex mtx_;
    std::map<std::string, Entry> entries_;
    std::vector<std::string> pending_;
    std::thread worker_;
    bool worker_running_ = false;
    bool stopping_ = false;
    pid_t child_pgid_ = 0; // yt-dlp rodando agora (0 = nenhum)
};

// Apaga sobras de execuções anteriores (track_*/info_* de outro pid: o servidor caiu no meio de uma música)
void CleanupStaleBotFiles(const std::string& work_dir) {
    DIR* d = ::opendir(work_dir.c_str());
    if (!d) return;
    const std::string mine_track = "track_" + std::to_string(static_cast<long>(::getpid())) + "_";
    const std::string mine_info = "info_" + std::to_string(static_cast<long>(::getpid())) + "_";
    while (dirent* e = ::readdir(d)) {
        const std::string n = e->d_name;
        const bool ours = n.rfind("track_", 0) == 0 || n.rfind("info_", 0) == 0;
        if (!ours || n.rfind(mine_track, 0) == 0 || n.rfind(mine_info, 0) == 0) continue;
        ::unlink((work_dir + "/" + n).c_str());
    }
    ::closedir(d);
}

// Fonte que escolhe o caminho mais rápido: usa o link já resolvido (prefetch), espera ele terminar se
// estiver sendo resolvido agora, ou abre direto pelo cliente de TV (e tenta o caminho padrão se falhar).
class SmartYtSource final : public BotAudioSource {
public:
    SmartYtSource(MusicBotConfig cfg, std::shared_ptr<YtResolver> resolver, std::string target)
        : cfg_(std::move(cfg)), resolver_(std::move(resolver)), target_(std::move(target)) {}
    ~SmartYtSource() override { Kill(); }

    bool Begin(std::string& err) {
        std::string path, rerr;
        const auto st = resolver_->Take(target_, path, rerr);
        if (st == YtResolver::State::Pending) { waiting_ = true; return true; }
        if (st == YtResolver::State::Failed) { err = rerr; return false; }
        if (st == YtResolver::State::Ready) return StartWith(path, true, err);
        return StartWith(std::string(), true, err);
    }

    int ReadAvailable(int16_t* out, int max_frames) override {
        if (waiting_) {
            std::string path, rerr;
            const auto st = resolver_->Take(target_, path, rerr);
            if (st == YtResolver::State::Pending) return 0;
            waiting_ = false;
            std::string err;
            if (st == YtResolver::State::Ready) {
                if (!StartWith(path, true, err)) { error_ = err; return -1; }
            } else if (st == YtResolver::State::Failed) {
                error_ = rerr;
                return -1;
            } else if (!StartWith(std::string(), true, err)) {
                error_ = err;
                return -1;
            }
        }
        if (!src_) return -1;
        const int n = src_->ReadAvailable(out, max_frames);
        if (n > 0) got_audio_ = true;
        if (n < 0 && !got_audio_ && !retried_) {
            // O link guardado não tocou (venceu antes da hora): abre do zero pelo cliente de TV. Se nem ele der (vídeo
            // com restrição etc.), tenta uma vez pelo caminho padrão do yt-dlp
            const bool was_saved_link = !info_path_.empty();
            if (was_saved_link) resolver_->Forget(target_);
            else retried_ = true;
            src_->Kill();
            src_.reset();
            std::string err;
            if (!StartWith(std::string(), was_saved_link, err)) { error_ = err; return -1; }
            return 0;
        }
        return n;
    }

    std::string Title() override { return src_ ? src_->Title() : std::string{}; }
    std::string ErrorText() override {
        if (!error_.empty()) return error_;
        return src_ ? src_->ErrorText() : std::string{};
    }
    void Kill() override {
        if (src_) src_->Kill();
    }

private:
    bool StartWith(const std::string& info, bool fast, std::string& err) {
        info_path_ = info; // o arquivo é do YtResolver
        src_ = std::make_unique<YtDlpSource>();
        if (!src_->Start(cfg_, target_, err, info, fast)) {
            src_.reset();
            return false;
        }
        return true;
    }

    MusicBotConfig cfg_;
    std::shared_ptr<YtResolver> resolver_;
    std::string target_;
    std::unique_ptr<YtDlpSource> src_;
    std::string info_path_;
    std::string error_;
    bool waiting_ = false;
    bool got_audio_ = false;
    bool retried_ = false;
};

} // namespace
#endif

MusicBotBackend MakeDefaultMusicBotBackend(const MusicBotConfig& cfg) {
    MusicBotBackend be;
#ifdef _WIN32
    (void)cfg;
    be.check = [] {
        return std::string("O bot de música só funciona no servidor Linux (o yt-dlp não está disponível aqui).");
    };
    be.open = [](const std::string&, std::string& err) -> std::unique_ptr<BotAudioSource> {
        err = "O bot de música só funciona no servidor Linux.";
        return nullptr;
    };
#else
    be.check = [cfg]() -> std::string {
        if (!cfg.enabled) return "O bot de música está desligado neste servidor.";
        if (::access(cfg.ytdlp_path.c_str(), X_OK) != 0) return "O yt-dlp não está instalado no servidor.";
        if (::access(cfg.ffmpeg_path.c_str(), X_OK) != 0) return "O ffmpeg não está instalado no servidor.";
        if (::access(cfg.cookies_path.c_str(), R_OK) != 0) {
            return "Falta configurar a conta do YouTube no servidor (arquivo de cookies). Avise o dono do servidor.";
        }
        return {};
    };
    CleanupStaleBotFiles(cfg.work_dir);
    auto resolver = std::make_shared<YtResolver>(cfg);
    be.open = [cfg, resolver](const std::string& target, std::string& err) -> std::unique_ptr<BotAudioSource> {
        auto src = std::make_unique<SmartYtSource>(cfg, resolver, target);
        if (!src->Begin(err)) return nullptr;
        return src;
    };
    be.prefetch = [resolver](const std::string& target) { resolver->Request(target); };
    be.shutdown = [resolver]() { resolver->Shutdown(); };
#endif
    return be;
}

} // namespace velox
