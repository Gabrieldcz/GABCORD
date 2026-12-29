#pragma once

// Lógica pura (sem interface e sem rede) dos recursos extras do chat e da presença:
// menções por palavra inteira, enquetes, spoiler, atividade "Jogando ...", CS2 Game State Integration,
// lista de comandos com "/" e a decisão de tocar som / mostrar balão de uma mensagem.
// Compartilhada entre o app e o servidor (o servidor usa o parser de enquete para validar votos).

#include <cstdint>
#include <string>
#include <vector>

namespace velox {

// Tamanho máximo de uma mensagem de chat em bytes (o servidor descarta em silêncio o que passar disso)
constexpr size_t kChatMessageMaxBytes = 2000;

// ---------------------------------------------------------------------------
// Menções
// ---------------------------------------------------------------------------
// Caractere que continua um @nome (letra, número, _, -, . seguido de letra, ou byte UTF-8 de acento)
bool IsMentionNameByte(unsigned char c);
// true se o texto menciona "@nome" como palavra inteira (sem diferenciar maiúsculas):
// "@gab" NÃO casa com "@gabriel", mas casa com "@gab," "@gab." e "(@gab)"
bool ContainsMentionWord(const std::string& content, const std::string& name);
// @everyone, @here, @handle ou @nome de exibição
bool MessageMentionsSelf(const std::string& content, const std::string& handle, const std::string& username);
// Tamanho do @menção que começa em text[at] (0 se não for menção), com as mesmas regras de ContainsMentionWord:
// "@gab." -> 4 (o ponto é do fim da frase), "(@gab)" -> 4, "email@gab.com" -> 0
size_t MentionTokenLength(const std::string& text, size_t at);
// Autocompletar: o texto termina em "@algo" (com espaço ou quebra de linha antes do @ e nenhum depois)?
// Devolve a posição do @ em out_at.
bool FindTrailingMentionQuery(const std::string& text, size_t& out_at);
// @nome que está sendo escrito onde o cursor está (também no meio do texto): posição do @ e fim do nome
bool FindMentionQueryAt(const std::string& text, size_t cursor, size_t& out_at, size_t& out_end);

struct MentionCandidate {
    std::string token;  // o que vai depois do @ (identificador, ou o nome de quem está sem conta)
    std::string name;
    bool online = false;
};
// Quem combina com o que foi digitado, sem ligar para acento: primeiro quem começa com aquilo, e conectado antes de
// desconectado. Cada token aparece uma vez (vale a primeira ocorrência).
std::vector<MentionCandidate> FilterMentions(const std::vector<MentionCandidate>& people, const std::string& query, size_t max);

// ---------------------------------------------------------------------------
// Enquete: "/enquete Pergunta | opção 1 | opção 2 ..."
// ---------------------------------------------------------------------------
constexpr size_t kPollMaxOptions = 10;
constexpr size_t kPollMaxQuestionBytes = 200;
constexpr size_t kPollMaxOptionBytes = 80;
struct PollSpec {
    std::string question;
    std::vector<std::string> options;
};
// Devolve true se a mensagem começa com /enquete (mesmo com erro). out_error vem preenchido se o formato estiver errado.
bool ParsePollCommand(const std::string& content, PollSpec& out, std::string& out_error);
// Mensagem já enviada que é uma enquete válida
bool IsPollMessage(const std::string& content);
// Reação usada para guardar o voto: "poll:0", "poll:1"...
std::string PollVoteKey(size_t option_index);
// -1 se não for chave de voto
int PollOptionFromKey(const std::string& key);

// ---------------------------------------------------------------------------
// Spoiler ||texto||
// ---------------------------------------------------------------------------
struct SpoilerPart {
    bool spoiler = false;
    std::string text;
};
std::vector<SpoilerPart> SplitSpoilers(const std::string& line);
bool HasSpoiler(const std::string& text);
// Texto para balões/notificações: troca cada ||segredo|| por "[spoiler]"
std::string MaskSpoilers(const std::string& text);

// ---------------------------------------------------------------------------
// Links clicáveis (https://, http:// e convites gabcord://)
// ---------------------------------------------------------------------------
// Links na ordem em que aparecem, sem repetir, sem a pontuação do fim da frase ("veja https://x.com.")
// e sem o "||" de um spoiler colado. Para no máximo max_links.
std::vector<std::string> ExtractChatLinks(const std::string& text, size_t max_links = 3);
// Próximo link a partir de pos (onde começa e onde termina), com as mesmas regras
bool FindChatLink(const std::string& text, size_t pos, size_t& out_begin, size_t& out_end);

// ---------------------------------------------------------------------------
// Prévias curtas (resposta, notificação, confirmação)
// ---------------------------------------------------------------------------
// Corta em até max_bytes sem partir um caractere UTF-8 no meio; se cortou, termina com "..."
std::string EllipsizeUtf8(const std::string& s, size_t max_bytes);
// Anexo de texto que dá para ler no próprio chat (.txt, .log, .cfg...)
bool IsTextFilename(const std::string& filename);
inline constexpr size_t kTextPreviewMaxFile = 256 * 1024;
// Começo de um arquivo de texto para mostrar no chat, sempre em UTF-8 válido. Entende UTF-8, UTF-16 do Bloco de Notas e
// o ANSI antigo. cut = o arquivo tem mais. Devolve vazio se não é texto
std::string TextFilePreview(const std::string& bytes, size_t max_lines, size_t max_bytes, bool& cut);
// Prévia de uma linha só: esconde ||spoiler||, troca quebras de linha por espaço e corta com EllipsizeUtf8
std::string ChatPreviewLine(const std::string& text, size_t max_bytes);
// Texto para buscar e ordenar: minúsculas e sem acento ("Ação" -> "acao")
std::string FoldSearchText(const std::string& utf8);
// Maiúsculas com acento ("Moderação" -> "MODERAÇÃO"); o toupper do C só conhece letra sem acento
std::string UpperUtf8(const std::string& utf8);
// O texto colado cabe num campo de buf_size bytes que já tem used bytes? Os \r não contam: o campo joga fora.
// Quando não cabe o ImGui ignora a colagem inteira, sem avisar
bool PasteFits(const std::string& pasted, size_t used, size_t buf_size);
// Até duas iniciais para o círculo de quem não tem foto ("Érica Souza" -> "ÉS"); "G" se o nome não tem letra nenhuma
std::string NameInitials(const std::string& name);

// "quinta-feira, 10 de dezembro de 2026 às 14:32", no horário deste PC
std::string FormatFullDate(int64_t epoch_ms);
// Insere um trecho (emoji, **negrito**...) na posição do cursor e devolve a nova posição do cursor (fim do trecho).
// Posição no meio de um caractere UTF-8 recua para o começo dele. Se passar de max_bytes, não muda nada.
// pad_space: põe um espaço antes se o trecho fosse colar na palavra da esquerda.
size_t InsertTextAtCursor(std::string& text, size_t cursor, const std::string& ins, size_t max_bytes, bool pad_space);
// Põe a seleção [a, b) entre os marcadores (negrito, itálico...) e continua selecionando o mesmo texto. Se já estava
// entre eles, tira. Sem seleção, deixa o cursor no meio dos dois.
void WrapSelection(std::string& text, size_t& a, size_t& b, const std::string& open, const std::string& close);

// ---------------------------------------------------------------------------
// "Ir até a mensagem" quando ela não está entre as carregadas
// ---------------------------------------------------------------------------
enum class MissingMessage : int {
    LoadOlder = 0, // é mais antiga que a primeira da memória e o servidor ainda tem páginas
    Deleted = 1,   // cairia no meio das carregadas, mas não está lá: foi apagada
    TooOld = 2     // mais antiga que tudo o que dá para carregar
};
// first_id = id da primeira mensagem carregada (0 = nenhuma)
MissingMessage ClassifyMissingMessage(uint64_t target_id, uint64_t first_id, bool has_more_older);

// ---------------------------------------------------------------------------
// Emojis: tira seletor de variação, união de largura zero e tons de pele (a fonte não junta esses)
// ---------------------------------------------------------------------------
// Emojis do seletor do chat (os glifos destes entram na fonte; o resto do Segoe UI Emoji não é carregado)
const std::vector<uint32_t>& ChatEmojiCodepoints();
// Código Unicode -> UTF-8 ("" se inválido)
std::string Utf8FromCodepoint(uint32_t cp);
// Nome do emoji do seletor, na mesma ordem de ChatEmojiCodepoints: "fogo" (e "fire", para quem vem do Discord)
struct ChatEmojiName { const char* name; const char* alias; };
const std::vector<ChatEmojiName>& ChatEmojiNames();
// ":fog" logo antes do cursor (pelo menos 2 letras; "12:30" e links não contam). out_at é a posição do ':'
bool FindEmojiQueryAt(const std::string& text, size_t cursor, size_t& out_at);
// Índices de ChatEmojiCodepoints, primeiro os que começam com o que foi digitado
std::vector<size_t> FilterEmojis(const std::string& query, size_t max);
// Troca :fogo: pelo emoji (menos dentro de código)
std::string ReplaceEmojiNames(const std::string& text);
std::string StripEmojiModifiers(const std::string& utf8);
bool MayHaveEmojiModifiers(const std::string& utf8);

// ---------------------------------------------------------------------------
// Atividade (Jogando ...)
// ---------------------------------------------------------------------------
constexpr size_t kMaxActivityBytes = 64;
// Corta em até kMaxActivityBytes sem quebrar UTF-8 e tira quebras de linha / controles
std::string SanitizeActivity(const std::string& in);

struct GameDef {
    const char* exe_lower; // nome do executável em minúsculas
    const char* name;      // nome bonito
};
const std::vector<GameDef>& DefaultGameList();
// Recebe os nomes de processos em execução (qualquer caixa) e devolve o nome do primeiro jogo da lista
// (a ordem da lista é a prioridade). "" se nenhum.
std::string DetectGameFromProcesses(const std::vector<std::string>& process_names, const std::vector<GameDef>& games);

// CS2 Game State Integration: corpo JSON que o jogo manda por POST
struct Cs2GameState {
    bool valid = false;
    bool auth_ok = false;
    bool in_match = false;
    std::string map_name;  // "de_mirage"
    std::string mode;      // "competitive"
    std::string phase;     // "live", "warmup", "gameover"
    std::string my_team;   // "CT" / "T" ("" se espectando ou sem dado)
    int score_ct = 0;
    int score_t = 0;
};
Cs2GameState ParseCs2GameState(const std::string& body, const std::string& expected_token);
// "de_mirage" -> "Mirage", "cs_office" -> "Office", "de_dust2" -> "Dust2"
std::string PrettyCs2MapName(const std::string& map);
// "Jogando CS2 — Mirage 7x5" (placar do time do jogador primeiro) ou "Jogando Counter-Strike 2"
std::string FormatCs2Activity(const Cs2GameState& st);
// Conteúdo do arquivo gamestate_integration_gabcord.cfg
std::string BuildCs2GsiConfig(uint16_t port, const std::string& token);

// ---------------------------------------------------------------------------
// Comandos com "/" (autocompletar do chat)
// ---------------------------------------------------------------------------
// Recursos que o servidor anuncia no "welcome" (campo "recursos"). Servidor antigo não manda nada: o app esconde o que
// ele não entende (o app antigo ignora o campo)
inline constexpr const char* kServerFeatureGabbot2 = "gabbot2"; // /furar, /embaralhar e duração das músicas

struct SlashCommandInfo {
    const char* name;  // "/play"
    const char* usage; // "/play <música ou link>"
    const char* desc;  // descrição curta
    const char* needs = nullptr; // recurso do servidor exigido (nullptr = qualquer servidor)
};
const std::vector<SlashCommandInfo>& SlashCommands();
// Comandos que começam com o que foi digitado (o texto inteiro do campo, só enquanto não tem espaço).
// Os que pedem um recurso só aparecem se o servidor anunciou esse recurso
std::vector<SlashCommandInfo> FilterSlashCommands(const std::string& typed,
                                                  const std::vector<std::string>& server_features = {});

// ---------------------------------------------------------------------------
// "Fulano está digitando"
// ---------------------------------------------------------------------------
// "" (ninguém), "A está digitando", "A e B estão digitando", "A, B e C estão digitando" ou
// "Várias pessoas estão digitando". Nomes repetidos (mesma conta no PC e no celular) contam uma vez.
std::string FormatTypingText(const std::vector<std::string>& names);

// ---------------------------------------------------------------------------
// Som e balão de uma mensagem recebida
// ---------------------------------------------------------------------------
enum ChannelNotifyMode : int {
    kNotifyAll = 0,      // tudo (padrão)
    kNotifyMentions = 1, // só menções
    kNotifyNone = 2      // silenciado
};
struct ChatNotifyInput {
    bool from_self = false;
    bool is_system = false;
    bool dnd = false;
    bool sounds_enabled = true;
    int channel_mode = kNotifyAll;
    bool mentioned = false;
    bool viewing_channel_focused = false; // o canal está aberto e a janela em foco
    bool match_mode_active = false;       // jogo aberto + "Modo partida" ligado
};
struct ChatNotifyResult {
    bool mark_unread = false;
    bool play_sound = false;
    bool flash = false; // balão na bandeja + piscar a barra de tarefas
};
ChatNotifyResult DecideChatNotify(const ChatNotifyInput& in);

// Limite simples "no máximo N eventos por janela" (para o servidor e o app)
class SlidingRateLimit {
public:
    SlidingRateLimit(uint32_t max_events = 5, uint32_t window_ms = 10000) : max_(max_events), window_(window_ms) {}
    // true se pode; registra o evento
    bool Allow(uint32_t now_ms);
private:
    uint32_t max_;
    uint32_t window_;
    std::vector<uint32_t> times_;
};

} // namespace velox
