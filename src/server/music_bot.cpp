#include "server/music_bot.hpp"

#include <algorithm>
#include <atomic>
#include <cctype>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <vector>

#ifndef _WIN32
#include <cerrno>
#include <csignal>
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
    else if (name == "ajuda" || name == "help" || name == "comandos") out.cmd = BotCmd::Help;
    else return ParsedBotCommand{}; // "/qualquercoisa" é só uma mensagem normal

    if (out.cmd == BotCmd::Play && out.arg.empty()) {
        out.error = "Use /play <link do YouTube ou nome da música>.";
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

std::string MusicBotHelpText() {
    return "Comandos do GABBOT (precisa estar num canal de voz):\n"
           "/play <link do YouTube ou nome> - toca ou põe na fila\n"
           "/pause - pausa   /continuar - volta a tocar\n"
           "/pular - próxima música   /parar - para tudo e o bot sai\n"
           "/volume <0-200> - volume do bot para todos   /fila - mostra a fila";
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

    bool Start(const MusicBotConfig& cfg, const std::string& target, std::string& err) {
        static std::atomic<uint32_t> s_counter{0};
        const uint32_t n = ++s_counter;
        ::mkdir(cfg.work_dir.c_str(), 0700);
        const std::string tag = cfg.work_dir + "/track_" + std::to_string(static_cast<long>(::getpid())) + "_" + std::to_string(n);
        cookie_copy_ = tag + "_cookies.txt";
        title_file_ = tag + "_title.txt";
        ::unlink(title_file_.c_str());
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
            "--match-filters", filter,
            "-f", "bestaudio/best",
            "--socket-timeout", "15",
            "--cookies", cookie_copy_,
            "--cache-dir", cfg.work_dir + "/cache",
            "--js-runtimes", "deno:" + cfg.deno_path,
            "-o", "-",
            "--", target};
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
    be.open = [cfg](const std::string& target, std::string& err) -> std::unique_ptr<BotAudioSource> {
        auto src = std::make_unique<YtDlpSource>();
        if (!src->Start(cfg, target, err)) return nullptr;
        return src;
    };
#endif
    return be;
}

} // namespace velox
