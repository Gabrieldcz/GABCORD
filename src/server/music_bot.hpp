#pragma once

// Bot de música do servidor (GABBOT): comandos do chat, validação dos links e fontes de áudio.
// O áudio sai como PCM s16le 48 kHz estéreo; quem codifica em Opus e manda para a call é o VeloxServer.

#include <cstdint>
#include <functional>
#include <memory>
#include <string>

namespace velox {

constexpr const char* kMusicBotName = "GABBOT";
constexpr const char* kMusicBotHandle = "gabbot";
constexpr uint32_t kMusicBotColor = 0x1DB954; // verde "música"
constexpr int kMusicBotMaxVolume = 200;
constexpr size_t kMusicBotMaxQueue = 25;

enum class BotCmd : uint8_t {
    None = 0,   // não é comando do bot (mensagem normal)
    Play,
    Pause,
    Resume,
    Skip,
    Stop,
    Volume,
    Queue,
    Help,
    NowPlaying,
    Remove,
    Clear,
    Repeat,
    PlayNext, // /furar <música>: entra logo depois da atual
    Shuffle   // /embaralhar: mistura a fila
};

struct ParsedBotCommand {
    BotCmd cmd = BotCmd::None;
    std::string arg;     // texto depois do comando (já sem espaços nas pontas)
    int volume = -1;     // /volume N (0..200); -1 = sem número (só mostrar o volume atual)
    int index = 0;       // /remover N (posição na fila, a partir de 1)
    std::string error;   // erro de sintaxe para responder no chat ("" = ok)
};

// Reconhece "/play ...", "/pause", "/continuar", "/pular", "/parar", "/volume N", "/fila", "/ajuda" (e apelidos)
ParsedBotCommand ParseBotCommand(const std::string& content);

// Só aceita http(s) em youtube.com, www.youtube.com, m.youtube.com, music.youtube.com e youtu.be (sem porta nem usuário)
bool IsAllowedYoutubeUrl(const std::string& url);

// Primeiro link do YouTube que o GABBOT aceita dentro de uma mensagem ("" se não tiver): menu "Tocar no GABBOT"
std::string FirstYoutubeLinkIn(const std::string& text);

// Converte o argumento do /play no alvo do yt-dlp: link do YouTube (validado) ou "ytsearch1:<texto>".
// Devolve false com a mensagem amigável em out_error (link de outro site, vazio...).
bool ResolvePlayTarget(const std::string& arg, std::string& out_target, std::string& out_error);

// Texto do /ajuda
std::string MusicBotHelpText();

// Tempo do /tocando: "3:07" ou, a partir de 1 hora, "1:02:03" (antes saía "62:03")
std::string FormatBotTime(uint32_t seconds);

// Fonte de áudio de uma música. Tudo NÃO bloqueante: a thread do bot chama a cada 20 ms.
class BotAudioSource {
public:
    virtual ~BotAudioSource() = default;
    // Lê até max_frames quadros estéreo (s16 intercalado, 2 amostras por quadro) já disponíveis.
    // Devolve quantos quadros leu (0 = nada ainda) ou -1 quando a música acabou / falhou.
    virtual int ReadAvailable(int16_t* out_stereo, int max_frames) = 0;
    virtual std::string Title() = 0;      // "" enquanto ainda não souber
    virtual uint32_t DurationS() { return 0; } // duração em segundos (0 = ainda não sabe)
    virtual std::string ErrorText() = 0;  // motivo amigável se acabou sem tocar nada
    virtual void Kill() = 0;              // mata processos / libera recursos (idempotente)
};

// Como o bot abre as músicas. O padrão no Linux usa yt-dlp + ffmpeg; os testes injetam um gerador de seno.
struct MusicBotBackend {
    // Confere se dá para tocar agora ("" = ok, senão a mensagem para o chat). Chamado a cada /play.
    std::function<std::string()> check;
    // Abre o alvo (link ou "ytsearch1:..."). nullptr + out_error se não deu.
    std::function<std::unique_ptr<BotAudioSource>(const std::string& target, std::string& out_error)> open;
    // Opcional: começa a resolver o link no YouTube em segundo plano (a próxima da fila já fica pronta).
    // Quando o open() for chamado para o mesmo alvo, ele aproveita o que já foi resolvido.
    std::function<void(const std::string& target)> prefetch;
    // Opcional: no desligamento, mata os processos em segundo plano (yt-dlp resolvendo link) e espera a thread
    std::function<void()> shutdown;
    uint32_t idle_timeout_ms = 60000;        // fila vazia por esse tempo -> o bot sai da call
    uint32_t paused_timeout_ms = 10u * 60000u; // pausado por esse tempo -> o bot sai
    uint32_t first_audio_timeout_ms = 60000; // sem nenhum áudio nesse tempo -> desiste da música
    uint32_t stall_timeout_ms = 20000;       // já tocou e ficou sem dados esse tempo -> pula (música travada)
};

// Caminhos do yt-dlp/ffmpeg (variáveis de ambiente com os padrões da VM)
struct MusicBotConfig {
    bool enabled = true;                  // GABCORD_MUSICBOT=0 desliga
    std::string ytdlp_path;               // GABCORD_YTDLP       (/opt/ytdlp/bin/yt-dlp)
    std::string deno_path;                // GABCORD_DENO        (/opt/ytdlp/bin/deno)
    std::string ffmpeg_path;              // GABCORD_FFMPEG      (/usr/bin/ffmpeg)
    std::string cookies_path;             // GABCORD_YT_COOKIES  (/var/lib/gabcord/youtube_cookies.txt)
    std::string work_dir;                 // GABCORD_MUSICBOT_DIR (<pasta do estado>/musicbot)
    uint32_t max_duration_s = 7200;       // GABCORD_MUSICBOT_MAX_SECONDS (2 h)
    static MusicBotConfig FromEnvironment(const std::string& state_dir);
};

// Backend padrão: yt-dlp + ffmpeg no Linux; no Windows responde que só funciona no servidor Linux.
MusicBotBackend MakeDefaultMusicBotBackend(const MusicBotConfig& cfg);

// Gerador de seno (testes e diagnóstico): toca freq_hz por duration_ms e acaba.
std::unique_ptr<BotAudioSource> MakeSineBotSource(double freq_hz, float amplitude, uint32_t duration_ms,
                                                  const std::string& title);

// Traduz a saída de erro do yt-dlp numa frase amigável para o chat
std::string FriendlyYtDlpError(const std::string& stderr_text);

} // namespace velox
