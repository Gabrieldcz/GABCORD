// Testes dos recursos extras (menções, enquete, spoiler, jogo aberto, CS2, notificações, preferências
// e as mensagens novas do servidor). Rodam junto com a suíte toda ou sozinhos com --recursos-only.

#include "audio/audio_dsp.hpp"
#include "audio/soundboard.hpp"
#include "client/chat_rows.hpp"
#include "client/friend_list.hpp"
#include "client/voice_note_cache.hpp"
#include "client/client_core.hpp"
#include "client/client_extras_config.hpp"
#include "client/wrapped_input.hpp"
#include "client/chat_text.hpp"
#include "client/media_cache.hpp"
#include "common/app_paths.hpp"
#include "common/chat_extras.hpp"
#include "common/net_socket.hpp"
#include "common/protocol.hpp"
#include "server/music_bot.hpp"
#include "server/velox_server.hpp"
#include "area_separada.hpp"

#include <imgui.h>

#include <shlobj.h>
#include <wincodec.h>

#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <functional>
#include <string>
#include <thread>
#include <vector>

using namespace velox;

namespace {

int g_rec_failures = 0;

#define RCHECK(cond, msg) do { \
    if (!(cond)) { \
        std::fprintf(stderr, "  [FAIL] %s (line %d)\n", msg, __LINE__); \
        ++g_rec_failures; \
    } else { \
        std::printf("  [PASS] %s\n", msg); \
    } \
} while (0)

void TestMentions() {
    RCHECK(ContainsMentionWord("oi @gab tudo bem", "gab"), "Menção: @gab casa com gab");
    RCHECK(!ContainsMentionWord("oi @gabriel tudo bem", "gab"), "Menção: @gabriel NÃO dispara para @gab");
    RCHECK(ContainsMentionWord("@GAB, bora?", "gab") && ContainsMentionWord("chama o @gab.", "gab") &&
               ContainsMentionWord("(@gab)", "gab") && ContainsMentionWord("@gab", "Gab"),
           "Menção: pontuação depois do nome e maiúsculas contam");
    RCHECK(!ContainsMentionWord("email@gab.com", "gab") && !ContainsMentionWord("@gab.silva", "gab") &&
               !ContainsMentionWord("@gab_2", "gab") && !ContainsMentionWord("@gabé", "gab"),
           "Menção: e-mail, nome mais comprido e acento depois do nome não contam");
    RCHECK(MessageMentionsSelf("@everyone call agora", "x", "y") && MessageMentionsSelf("@here", "x", "y") &&
               MessageMentionsSelf("valeu @Joao!", "joao", "João Pedro") && !MessageMentionsSelf("sem arroba", "joao", "j") &&
               !MessageMentionsSelf("@everyoneelse", "a", "b"),
           "Menção: @everyone, @here, handle; sem arroba nunca");
}

void TestMentionToken() {
    RCHECK(MentionTokenLength("chama o @gab.", 8) == 4, "Pílula de menção: ponto final fica fora (@gab.)");
    RCHECK(MentionTokenLength("(@gab)", 1) == 4, "Pílula de menção: (@gab) vira menção");
    RCHECK(MentionTokenLength("@gab.silva oi", 0) == 10, "Pílula de menção: @gab.silva é um nome só");
    RCHECK(MentionTokenLength("email@gab.com", 5) == 0, "Pílula de menção: e-mail não vira menção");
    RCHECK(MentionTokenLength("@ sozinho", 0) == 0, "Pílula de menção: @ sozinho não vira menção");
    size_t at = 99;
    RCHECK(FindTrailingMentionQuery("oi\n@ga", at) && at == 3, "Autocompletar @: abre depois de quebra de linha");
    RCHECK(FindTrailingMentionQuery("@", at) && at == 0, "Autocompletar @: abre com @ no começo");
    RCHECK(!FindTrailingMentionQuery("@gab oi", at) && !FindTrailingMentionQuery("a@b", at) &&
               !FindTrailingMentionQuery("@gab\n", at),
           "Autocompletar @: fecha depois do espaço e não abre em e-mail");
    size_t end = 0;
    RCHECK(FindMentionQueryAt("fala @ga, beleza", 8, at, end) && at == 5 && end == 8, "Autocompletar @: abre no meio do texto");
    RCHECK(FindMentionQueryAt("@gabriel oi", 3, at, end) && at == 0 && end == 8, "Autocompletar @: cursor no meio troca o nome todo");
    RCHECK(!FindMentionQueryAt("@gab oi", 6, at, end) && !FindMentionQueryAt("a@b", 3, at, end) && !FindMentionQueryAt("oi", 2, at, end),
           "Autocompletar @: cursor fora do nome não abre");
    const std::vector<MentionCandidate> gente = {{"joana", "Joana", true}, {"ana", "Ana", false}, {"bia", "Bia Anastácia", true},
                                                 {"andre", "André", true}, {"ana", "Ana de novo", true}};
    auto r = FilterMentions(gente, "an", 8);
    RCHECK(r.size() == 4 && r[0].token == "andre" && r[1].token == "ana" && r[2].token == "bia" && r[3].token == "joana",
           "Autocompletar @: começo do nome primeiro, conectado antes, sem repetir");
    RCHECK(FilterMentions(gente, "ANDRÉ", 8).size() == 1 && FilterMentions(gente, "", 2).size() == 2 && FilterMentions(gente, "x", 8).empty(),
           "Autocompletar @: sem ligar para acento e com limite");
}

void TestPollParser() {
    PollSpec ps;
    std::string err;
    RCHECK(ParsePollCommand("/enquete Qual mapa? | Mirage | Inferno | Nuke", ps, err) && err.empty() &&
               ps.question == "Qual mapa?" && ps.options.size() == 3 && ps.options[2] == "Nuke",
           "Enquete: pergunta e 3 opções");
    RCHECK(ParsePollCommand("/ENQUETE  Bora?|Sim|  |Não|", ps, err) && err.empty() && ps.options.size() == 2,
           "Enquete: maiúsculas, espaços e opções vazias ignoradas");
    RCHECK(ParsePollCommand("/enquete Só uma | A", ps, err) && !err.empty(), "Enquete: 1 opção dá erro amigável");
    RCHECK(ParsePollCommand("/enquete", ps, err) && !err.empty(), "Enquete: sem pergunta dá erro");
    RCHECK(!ParsePollCommand("/enquetex a | b | c", ps, err) && !ParsePollCommand("enquete a|b|c", ps, err),
           "Enquete: outros textos não são enquete");
    std::string many = "/enquete X";
    for (int i = 0; i < 11; ++i) many += " | op" + std::to_string(i);
    RCHECK(ParsePollCommand(many, ps, err) && !err.empty(), "Enquete: mais de 10 opções é recusado");
    RCHECK(ParsePollCommand("/enquete X | " + std::string(81, 'a') + " | b", ps, err) && !err.empty() &&
               ParsePollCommand("/enquete " + std::string(201, 'q') + " | a | b", ps, err) && !err.empty(),
           "Enquete: opção ou pergunta grande demais é recusada");
    RCHECK(IsPollMessage("/enquete A? | 1 | 2") && !IsPollMessage("/enquete A? | 1"), "Enquete: IsPollMessage");
    RCHECK(PollOptionFromKey(PollVoteKey(3)) == 3 && PollOptionFromKey("poll:10") == -1 && PollOptionFromKey("fire") == -1 &&
               PollOptionFromKey("poll:x") == -1,
           "Enquete: chave do voto ida e volta e chaves inválidas");
}

void TestPollQuickCheck() {
    RCHECK(IsPollMessage("  /enquete Bora? | Sim | Não") && !IsPollMessage("bom dia /enquete a | b | c") &&
               !IsPollMessage("") && !IsPollMessage("   "),
           "Enquete: reconhece só mensagem que começa com /enquete (com espaço antes também)");
}

void TestTypingText() {
    RCHECK(FormatTypingText({}).empty() && FormatTypingText({"Ana"}) == "Ana está digitando",
           "Digitando: ninguém e uma pessoa");
    RCHECK(FormatTypingText({"Ana", "Ana"}) == "Ana está digitando", "Digitando: mesma pessoa em dois aparelhos conta uma vez");
    RCHECK(FormatTypingText({"Ana", "Bia", "Caio"}) == "Ana, Bia e Caio estão digitando",
           "Digitando: três nomes aparecem");
    RCHECK(FormatTypingText({"A", "B", "C", "D"}) == "Várias pessoas estão digitando", "Digitando: quatro ou mais");
}

void TestSpoilers() {
    auto parts = SplitSpoilers("o ||Bruno|| ganhou ||de novo||!");
    RCHECK(parts.size() == 5 && !parts[0].spoiler && parts[1].spoiler && parts[1].text == "Bruno" &&
               parts[3].spoiler && parts[3].text == "de novo" && parts[4].text == "!",
           "Spoiler: separa texto e trechos escondidos");
    auto p2 = SplitSpoilers("sem fechar ||aqui");
    RCHECK(p2.size() == 1 && !p2[0].spoiler && p2[0].text == "sem fechar ||aqui", "Spoiler: || sem par fica como texto");
    auto p3 = SplitSpoilers("a |||| b");
    RCHECK(p3.size() == 1 && !p3[0].spoiler, "Spoiler: |||| vazio não vira spoiler");
    RCHECK(HasSpoiler("x ||y||") && !HasSpoiler("a || b") && MaskSpoilers("o ||Bruno|| ganhou") == "o [spoiler] ganhou",
           "Spoiler: detecção e texto escondido para balões");
}

void TestEllipsize() {
    RCHECK(EllipsizeUtf8("curto", 10) == "curto", "Prévia: texto curto não muda");
    const std::string acento = "aaaaaaé"; // 'é' ocupa os bytes 7 e 8
    const std::string cut = EllipsizeUtf8(acento + "zzzz", 10);
    RCHECK(cut == "aaaaaa...", "Prévia: não parte o 'é' no meio ao cortar");
    RCHECK(EllipsizeUtf8(std::string(300, 'x'), 140).size() <= 140, "Prévia: respeita o limite de bytes");
    RCHECK(ChatPreviewLine("o ||Bruno|| ganhou\nde novo", 80) == "o [spoiler] ganhou de novo",
           "Prévia de resposta: esconde spoiler e vira uma linha só");
}

void TestMissingMessage() {
    RCHECK(ClassifyMissingMessage(5, 100, true) == MissingMessage::LoadOlder, "Ir até: mensagem antiga com mais páginas no servidor manda carregar");
    RCHECK(ClassifyMissingMessage(150, 100, true) == MissingMessage::Deleted, "Ir até: buraco no meio das carregadas é mensagem apagada (não pagina à toa)");
    RCHECK(ClassifyMissingMessage(5, 100, false) == MissingMessage::TooOld, "Ir até: sem mais páginas avisa que é antiga demais");
}

void TestInsertAtCursor() {
    std::string t = "oi mundo";
    size_t c = InsertTextAtCursor(t, 2, "\xF0\x9F\x98\x80", 2000, false);
    RCHECK(t == "oi\xF0\x9F\x98\x80 mundo" && c == 6, "Cursor: emoji entra no meio do texto e o cursor fica depois dele");
    t = "veja";
    c = InsertTextAtCursor(t, 99, "`x`", 2000, true);
    RCHECK(t == "veja `x`" && c == t.size(), "Cursor: trecho no fim ganha espaço antes e cursor fora do texto vai para o fim");
    t = "a\nb";
    c = InsertTextAtCursor(t, 2, "> ", 2000, true);
    RCHECK(t == "a\n> b" && c == 4, "Cursor: no começo da linha não põe espaço (a citação precisa começar a linha)");
    t = "\xC3\xA1";
    c = InsertTextAtCursor(t, 1, "x", 2000, false);
    RCHECK(t == "x\xC3\xA1" && c == 1, "Cursor: nunca parte um acento no meio");
    t = "1234";
    c = InsertTextAtCursor(t, 4, "56", 5, false);
    RCHECK(t == "1234" && c == 4, "Cursor: o que passaria do limite não entra");
}

ChatMessage MakeMsg(uint64_t id, const std::string& author, const std::string& text) {
    ChatMessage m;
    m.id = id;
    m.author_account_id = 1000 + author.size();
    m.author_name = author;
    m.content = text;
    m.timestamp_ms = 1700000000000LL + static_cast<int64_t>(id) * 1000;
    return m;
}

void TestChatRowsSearch() {
    RCHECK(FoldSearchText("AÇÃO Você É") == "acao voce e", "Busca: sem acento e em minúsculas");
    std::vector<ChatMessage> msgs = {MakeMsg(1, "Gab", "Ação e reação"), MakeMsg(2, "João", "nada aqui"), MakeMsg(3, "Gab", "")};
    ChatAttachment a;
    a.filename = "Relatório.PDF";
    msgs[2].attachments.push_back(a);
    ChatRows rows;
    int s1 = 0, s2 = 0;
    rows.Sync(msgs, 7, &s1);
    rows.ApplyFilter(msgs, "");
    RCHECK(rows[0].match && rows[1].match && rows.matches() == 0 && !rows[0].search_ready,
           "Busca: sem filtro mostra tudo e não gasta memória com texto normalizado");
    rows.ApplyFilter(msgs, "acao");
    RCHECK(rows.matches() == 1 && rows[0].match && !rows[1].match, "Busca: acha no texto sem acento");
    rows.ApplyFilter(msgs, "joao");
    RCHECK(rows.matches() == 1 && rows[1].match, "Busca: acha pelo autor");
    rows.ApplyFilter(msgs, "relatorio.pdf");
    RCHECK(rows.matches() == 1 && rows[2].match, "Busca: acha pelo nome do arquivo");
    msgs[1].content = "virou relatorio.pdf";
    RCHECK(rows.Sync(msgs, 7, &s2) && rows[0].search_ready && !rows[1].search_ready,
           "Busca: lista nova refaz só a mensagem editada");
    rows.ApplyFilter(msgs, "relatorio.pdf");
    RCHECK(rows.matches() == 2, "Busca: contagem acompanha a mensagem editada");
    RCHECK(!rows.Sync(msgs, 7, &s2), "Busca: lista igual não refaz nada");
    const auto acha = [&](const char* q) { rows.ApplyFilter(msgs, FoldSearchText(q)); return rows.matches(); };
    msgs[0].content = "Ação de hoje em https://a.com";
    msgs[2].attachments[0].is_image = true;
    int s3 = 0;
    rows.Sync(msgs, 7, &s3);
    RCHECK(acha("hoje ação") == 1 && acha("\"hoje ação\"") == 0 && acha("\"de hoje\"") == 1,
           "Busca: palavras em qualquer ordem, e entre aspas a frase inteira");
    RCHECK(acha("de:João") == 1 && rows[1].match && acha("de:joao hoje") == 0 && acha("de:") == 3, "Busca: de:nome filtra quem mandou");
    RCHECK(acha("tem:link") == 1 && rows[0].match && acha("tem:foto") == 1 && rows[2].match && acha("tem:foto tem:link") == 0,
           "Busca: tem:foto e tem:link filtram o tipo");
    ChatMessage x = msgs[0];
    x.reactions.push_back({"like", {1}});
    RCHECK(ChatMessageSignature(x) != ChatMessageSignature(msgs[0]), "Resumo da mensagem: reação nova muda o resumo");
}

void TestChatRowsFacts() {
    std::vector<ChatMessage> msgs = {MakeMsg(1, "Gab", "oi @fulano veja https://a.com ||https://b.com||"),
                                     MakeMsg(2, "Gab", "/enquete Que horas? | 20h | 21h"), MakeMsg(3, "Gab", "oi")};
    ChatRows rows;
    int s1 = 0, s2 = 0;
    rows.SetSelfNames(msgs, "fulano", "Fulano");
    rows.Sync(msgs, 7, &s1);
    RCHECK(rows[0].mentions_self && rows[0].has_spoiler && !rows[2].mentions_self, "Linhas: menção e spoiler ficam guardados");
    RCHECK(rows[0].links.size() == 2 && rows[0].links_masked.size() == 1 && rows[0].links_masked[0] == "https://a.com",
           "Linhas: link dentro de spoiler fechado fica de fora");
    RCHECK(rows[1].is_poll && rows[0].day_key > 20230000 && rows[0].author_key == rows[2].author_key,
           "Linhas: enquete, dia e autor guardados");
    rows.SetSelfNames(msgs, "outro", "outro");
    RCHECK(!rows[0].mentions_self, "Linhas: trocar de nome refaz o destaque de menção");
    msgs.insert(msgs.begin(), MakeMsg(0, "Bia", "mais antiga"));
    rows.Sync(msgs, 7, &s2);
    RCHECK(rows.size() == 4 && rows[0].id == 0 && rows[2].is_poll, "Linhas: página antiga em cima desloca sem misturar");
    msgs.resize(1);
    rows.Sync(msgs, 8, &s1);
    RCHECK(rows.size() == 1 && rows[0].links.empty(), "Linhas: trocar de canal começa do zero");
}

void TestChatRowsHeights() {
    std::vector<ChatMessage> msgs = {MakeMsg(1, "Gab", "a"), MakeMsg(2, "Gab", "b")};
    ChatRows rows;
    int s1 = 0, s2 = 0;
    rows.Sync(msgs, 7, &s1);
    rows.SetLayoutKey(600.0f, 16.0f);
    RCHECK(!CanSkipChatRow(rows[0], false, 5000.0f, 0.0f, 500.0f, 100.0f), "Leveza: mensagem sem altura medida é desenhada");
    rows[0].height = rows[1].height = 40.0f;
    RCHECK(CanSkipChatRow(rows[0], false, 601.0f, 0.0f, 500.0f, 100.0f), "Leveza: abaixo da folga é pulada");
    RCHECK(!CanSkipChatRow(rows[0], false, 590.0f, 0.0f, 500.0f, 100.0f), "Leveza: dentro da folga é desenhada");
    RCHECK(CanSkipChatRow(rows[0], false, 100.0f, 1000.0f, 1500.0f, 100.0f), "Leveza: acima da tela é pulada");
    RCHECK(!CanSkipChatRow(rows[0], true, 100.0f, 1000.0f, 1500.0f, 100.0f), "Leveza: mudou o agrupamento, mede de novo");
    msgs[1].reactions.push_back({"like", {1}});
    rows.Sync(msgs, 7, &s2);
    RCHECK(rows[1].old_height == 40.0f, "Leveza: mensagem que mudou lembra a altura de antes");
    RCHECK(rows[0].height == 40.0f && rows[1].height < 0.0f, "Leveza: reação nova só invalida a altura dela");
    rows.SetLayoutKey(700.0f, 16.0f);
    RCHECK(rows[0].height < 0.0f, "Leveza: mudar a largura invalida as alturas");
}

// Trechos em uma linha só: cada letra do estilo entre <> e o texto
std::string DumpChatText(const std::string& t) {
    std::string o;
    for (const auto& s : ParseChatText(t)) {
        if (s.type == ChatSegType::NewLine) { o += "/"; continue; }
        if (s.type == ChatSegType::Quote) { o += "<Q>"; continue; }
        o += "<";
        if (s.style & kChatBold) o += "b";
        if (s.style & kChatItalic) o += "i";
        if (s.style & kChatStrike) o += "s";
        if (s.style & kChatCode) o += "c";
        if (s.style & kChatCodeBlock) o += "B";
        if (s.style & kChatMention) o += "m";
        if (s.style & kChatLink) o += "l";
        if (s.style & kChatSpoiler) o += "S";
        o += ">" + t.substr(s.begin, s.end - s.begin);
    }
    return o;
}

// Fotos do chat na placa de vídeo (aqui num dispositivo por software, sem janela)
void TestChatPreviewCache() {
    ID3D11Device* dev = nullptr;
    ID3D11DeviceContext* ctx = nullptr;
    if (FAILED(D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_WARP, nullptr, 0, nullptr, 0, D3D11_SDK_VERSION, &dev, nullptr, &ctx))) return;
    const std::vector<uint8_t> gif = {'G', 'I', 'F', '8', '9', 'a', 2, 0, 2, 0, 0x91, 0, 0, 0xFF, 0, 0, 0, 0xFF, 0, 0, 0, 0xFF, 0, 0, 0,
                                      0x2C, 0, 0, 0, 0, 2, 0, 2, 0, 0, 2, 2, 0x84, 0x51, 0, 0x3B};
    {
        MediaTextureCache c;
        c.Init(dev);
        c.SetMaxEntries(4);
        bool ok = true;
        for (const char* h : {"a", "b", "c", "d", "e", "f"}) {
            ok = ok && c.UploadChatPreview(h, gif);
            ok = ok && c.GetChatPreviewSrv(h, 0) != nullptr;
        }
        RCHECK(ok && c.EntryCount() == 6 && c.HasChatPreview("a"), "Fotos: as que estão na tela não expulsam umas às outras");
        c.UploadChatPreview("ruim", {1, 2, 3});
        RCHECK(c.DropIdleChatPreviews(60000) == 0, "Fotos: a que apareceu há pouco fica");
        RCHECK(c.DropIdleChatPreviews(0) == 6 && !c.HasChatPreview("a"), "Fotos: fora da tela são soltas");
        RCHECK(c.HasChatPreview("ruim"), "Fotos: a que não abre não é tentada de novo a cada quadro");
        uint32_t w = 0, h = 0;
        RCHECK(c.ChatPreviewSize("a", w, h) && w == 2 && h == 2 && !c.ChatPreviewSize("ruim", w, h), "Fotos: o tamanho continua conhecido");
    }
    if (ctx) ctx->Release();
    dev->Release();
}

void TestChatTextSelection() {
    const ChatMeasure um = [](uint16_t, const char* b, const char* e) { return static_cast<float>(e - b); };
    ChatTextMetrics m;
    m.width = 100.0f;
    m.font_size = 10.0f;
    m.line_h = 12.0f;
    const auto l = LayoutChatText("oi **gente**\nlinha dois ||segredo||", m, um);
    const size_t a = ChatTextHit(l, 3.2f, 5.0f, um); // início de "gente"
    const size_t b = ChatTextHit(l, 5.4f, 14.0f, um); // depois de "linha"
    RCHECK(l.text.compare(a, 5, "gente") == 0 && ChatTextBetween(l, a, b, true) == "gente\nlinha", "Seleção: copia sem os marcadores, entre linhas");
    RCHECK(ChatTextBetween(l, b, a, true) == "gente\nlinha", "Seleção: de trás para a frente dá no mesmo");
    const size_t fim = ChatTextHit(l, 999.0f, 999.0f, um);
    RCHECK(ChatTextBetween(l, 0, fim, false) == "oi gente\nlinha dois " || ChatTextBetween(l, 0, fim, false) == "oi gente\nlinha dois",
           "Seleção: spoiler fechado não vai junto");
    RCHECK(ChatTextBetween(l, 0, fim, true) == "oi gente\nlinha dois segredo", "Seleção: spoiler aberto vai");
    const auto u = LayoutChatText("ção", m, um);
    const size_t p = ChatTextHit(u, 1.5f, 0.0f, um);
    RCHECK(p == 2, "Seleção: não para no meio de letra acentuada");
    RCHECK(ChatTextHit(LayoutChatText("", m, um), 5.0f, 5.0f, um) == 0, "Seleção: texto vazio");
}

void TestEmojiNames() {
    RCHECK(ChatEmojiNames().size() == ChatEmojiCodepoints().size(), "Emoji por nome: todo emoji do seletor tem nome");
    const auto nome = [](const char* q) {
        const auto v = FilterEmojis(q, 7);
        return v.empty() ? std::string() : std::string(ChatEmojiNames()[v[0]].name);
    };
    RCHECK(nome("fog") == "fogo" && nome("fire") == "fogo" && nome("olh") == "olhos" && nome("coração") == "coracao" && nome("zzz").empty(),
           "Emoji por nome: acha em português, pelo nome do Discord e com acento");
    size_t at = 99;
    RCHECK(FindEmojiQueryAt("oi :fo", 6, at) && at == 3, "Emoji por nome: no meio do texto");
    RCHECK(!FindEmojiQueryAt("às 12:30", 9, at) && !FindEmojiQueryAt("http://a", 8, at) && !FindEmojiQueryAt(":D", 2, at) &&
               !FindEmojiQueryAt("nota: bom", 9, at), "Emoji por nome: hora, link e carinha não abrem a lista");
    const std::string fogo = Utf8FromCodepoint(0x1F525);
    RCHECK(ReplaceEmojiNames("a :fogo::FIRE: b") == "a " + fogo + fogo + " b", "Emoji por nome: :fogo: vira emoji ao enviar");
    RCHECK(ReplaceEmojiNames("`:fogo:` 12:100:30 a:b:c :nada:") == "`:fogo:` 12:100:30 a:b:c :nada:",
           "Emoji por nome: código, placar e nome que não existe ficam como estão");
}

// Imagem de uma cor só, do tamanho pedido. JPEG: metade de cima branca, a de baixo preta, com o "girar" do celular
std::vector<uint8_t> TestPng(uint32_t w, uint32_t h, uint16_t jpeg_orientation = 0) {
    std::vector<uint8_t> out;
    IWICImagingFactory* f = nullptr;
    IStream* st = nullptr;
    IWICBitmapEncoder* enc = nullptr;
    IWICBitmapFrameEncode* fr = nullptr;
    if (SUCCEEDED(CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&f))) &&
        SUCCEEDED(CreateStreamOnHGlobal(nullptr, TRUE, &st)) && SUCCEEDED(f->CreateEncoder(jpeg_orientation ? GUID_ContainerFormatJpeg : GUID_ContainerFormatPng, nullptr, &enc)) &&
        SUCCEEDED(enc->Initialize(st, WICBitmapEncoderNoCache)) && SUCCEEDED(enc->CreateNewFrame(&fr, nullptr)) &&
        SUCCEEDED(fr->Initialize(nullptr)) && SUCCEEDED(fr->SetSize(w, h))) {
        if (jpeg_orientation) {
            WICPixelFormatGUID fmt = GUID_WICPixelFormat24bppBGR;
            fr->SetPixelFormat(&fmt);
            IWICMetadataQueryWriter* meta = nullptr;
            if (SUCCEEDED(fr->GetMetadataQueryWriter(&meta))) {
                PROPVARIANT pv{};
                pv.vt = VT_UI2;
                pv.uiVal = jpeg_orientation;
                meta->SetMetadataByName(L"/app1/ifd/{ushort=274}", &pv);
                meta->Release();
            }
            std::vector<uint8_t> px(static_cast<size_t>(w) * h * 3, 0);
            std::fill(px.begin(), px.begin() + static_cast<ptrdiff_t>(px.size() / 2), uint8_t{255});
            fr->WritePixels(h, w * 3, static_cast<UINT>(px.size()), px.data());
        } else {
            WICPixelFormatGUID fmt = GUID_WICPixelFormat32bppBGRA;
            fr->SetPixelFormat(&fmt);
            std::vector<uint8_t> px(static_cast<size_t>(w) * h * 4, 200);
            fr->WritePixels(h, w * 4, static_cast<UINT>(px.size()), px.data());
        }
        fr->Commit();
        enc->Commit();
        HGLOBAL mem = nullptr;
        STATSTG stat{};
        if (SUCCEEDED(GetHGlobalFromStream(st, &mem)) && SUCCEEDED(st->Stat(&stat, STATFLAG_NONAME))) {
            const auto* p = static_cast<const uint8_t*>(GlobalLock(mem));
            out.assign(p, p + stat.cbSize.QuadPart);
            GlobalUnlock(mem);
        }
    }
    if (fr) fr->Release();
    if (enc) enc->Release();
    if (st) st->Release();
    if (f) f->Release();
    return out;
}

// Foto de celular: gravada deitada com a anotação de girar
void TestPhotoOrientation() {
    const HRESULT com = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    const std::filesystem::path p = std::filesystem::temp_directory_path() / ("gabcord-foto-" + std::to_string(GetCurrentProcessId()) + ".jpg");
    const auto us = p.u8string();
    const std::string path(us.begin(), us.end());
    struct Case { uint16_t orientation; bool portrait; int white_x, white_y; }; // canto branco depois de girar (0 a 1)
    bool preview_ok = true, crop_ok = true, dib_ok = true;
    for (const Case& c : {Case{1, false, 0, 0}, Case{3, false, 0, 1}, Case{6, true, 1, 0}, Case{8, true, 0, 0}}) {
        const std::vector<uint8_t> jpg = TestPng(1600, 800, c.orientation);
        std::ofstream(p, std::ios::binary).write(reinterpret_cast<const char*>(jpg.data()), static_cast<std::streamsize>(jpg.size()));
        const auto right = [&](const std::vector<uint8_t>& rgba, uint32_t w, uint32_t h) {
            if ((h > w) != c.portrait || rgba.size() < static_cast<size_t>(w) * h * 4) return false;
            const auto px = [&](int cx, int cy) { // perto do canto pedido
                const uint32_t x = cx ? w - 1 - w / 8 : w / 8, y = cy ? h - 1 - h / 8 : h / 8;
                return rgba[(static_cast<size_t>(y) * w + x) * 4];
            };
            const int bx = c.portrait ? 1 - c.white_x : c.white_x, by = c.portrait ? c.white_y : 1 - c.white_y;
            return px(c.white_x, c.white_y) > 240 && px(bx, by) < 15;
        };
        std::vector<uint8_t> up;
        DecodedMedia dec;
        preview_ok = preview_ok && PrepareChatPreviewForUpload(path, up) && DecodeChatPreviewBytes(up.data(), up.size(), dec) &&
                     std::max(dec.width, dec.height) == 640 && right(dec.frames[0].rgba, dec.frames[0].width, dec.frames[0].height);
        CropSourceImage crop;
        std::string err;
        crop_ok = crop_ok && LoadImageForCropPreview(path, crop, err) && right(crop.preview_rgba, crop.preview_width, crop.preview_height);
        const std::vector<uint8_t> dib = ImageBytesToDib(jpg.data(), jpg.size());
        BITMAPINFOHEADER hd{};
        if (dib.size() > sizeof(hd)) std::memcpy(&hd, dib.data(), sizeof(hd));
        dib_ok = dib_ok && (hd.biHeight > hd.biWidth) == c.portrait;
    }
    RCHECK(preview_ok, "Foto de celular: a miniatura do chat sai em pé");
    {
        // Foto de verdade (cheia de detalhe) vai em JPEG; figura com transparência continua em PNG
        const uint32_t w = 800, h = 600;
        std::vector<uint8_t> bmp(54 + w * h * 3);
        const uint32_t size = static_cast<uint32_t>(bmp.size()), off = 54, hs = 40;
        bmp[0] = 'B';
        bmp[1] = 'M';
        std::memcpy(&bmp[2], &size, 4);
        std::memcpy(&bmp[10], &off, 4);
        std::memcpy(&bmp[14], &hs, 4);
        std::memcpy(&bmp[18], &w, 4);
        std::memcpy(&bmp[22], &h, 4);
        bmp[26] = 1;
        bmp[28] = 24;
        uint32_t r = 1;
        for (size_t i = 54; i < bmp.size(); ++i) bmp[i] = static_cast<uint8_t>(100 + (i / 2400) % 80 + ((r = r * 1664525u + 1013904223u) >> 28));
        std::ofstream(p, std::ios::binary).write(reinterpret_cast<const char*>(bmp.data()), static_cast<std::streamsize>(bmp.size()));
        std::vector<uint8_t> photo, art;
        RCHECK(PrepareChatPreviewForUpload(path, photo) && photo.size() > 2 && photo[0] == 0xFF && photo[1] == 0xD8 && photo.size() < 160u * 1024u,
               "Miniatura: foto vai em JPEG, leve");
        const std::vector<uint8_t> png = TestPng(900, 900);
        std::ofstream(p, std::ios::binary).write(reinterpret_cast<const char*>(png.data()), static_cast<std::streamsize>(png.size()));
        DecodedMedia dec;
        RCHECK(PrepareChatPreviewForUpload(path, art) && art[0] == 0x89 && DecodeChatPreviewBytes(art.data(), art.size(), dec) && dec.frames[0].rgba[3] == 200,
               "Miniatura: figura com transparência continua PNG");
    }
    RCHECK(crop_ok, "Foto de celular: a foto de perfil abre em pé");
    RCHECK(dib_ok, "Foto de celular: copiada em pé");
    std::error_code ec;
    std::filesystem::remove(p, ec);
    if (SUCCEEDED(com)) CoUninitialize();
}

void TestPreviewWorker() {
    const HRESULT com = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    const std::vector<uint8_t> big = TestPng(1600, 900);
    DecodedMedia dec;
    RCHECK(DecodeChatPreviewBytes(big.data(), big.size(), dec, 360, 260) && dec.width == 640 && dec.height == 360 &&
               dec.frames[0].width == 360 && dec.frames[0].height == 203 && dec.frames[0].rgba[0] == 200,
           "Fotos: textura do tamanho em que aparece, e o lugar na conversa continua o mesmo");
    const std::vector<uint8_t> huge = TestPng(5000, 5000);
    RCHECK(DecodeChatPreviewBytes(huge.data(), huge.size(), dec, 360, 260) && dec.frames[0].width == 260, "Fotos: imagem enorme abre reduzida");

    ID3D11Device* dev = nullptr;
    ID3D11DeviceContext* ctx = nullptr;
    if (SUCCEEDED(D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_WARP, nullptr, 0, nullptr, 0, D3D11_SDK_VERSION, &dev, nullptr, &ctx))) {
        MediaTextureCache c;
        c.Init(dev);
        std::atomic<int> reads{0};
        std::atomic<bool> other_thread{true};
        const std::thread::id me = std::this_thread::get_id();
        c.SetLoader([&](const std::string& h, std::vector<uint8_t>& out) {
            ++reads;
            if (std::this_thread::get_id() == me) other_thread = false;
            if (h == "sumiu") return false;
            out = h == "ruim" ? std::vector<uint8_t>{1, 2, 3} : big;
            return true;
        });
        // Como na tela: o que está visível é pedido de novo a cada quadro
        const auto visible = [&] { for (const char* h : {"a", "b", "c", "ruim", "sumiu"}) c.Request(MediaKind::Preview, h, 360, 260); };
        visible();
        visible();
        RCHECK(c.Busy() && c.IsLoading(MediaKind::Preview, "a") && !c.HasChatPreview("a"), "Fotos: pedir não espera abrir");
        int frames_with_upload = 0;
        size_t before = 0;
        for (int i = 0; i < 15000 && c.Busy(); ++i) {
            visible();
            c.Pump(1, 0); // o mínimo por quadro: uma foto
            if (c.GpuBytes() > before) ++frames_with_upload;
            RCHECK(c.GpuBytes() - before <= 360u * 203u * 4u, "Fotos: o envio para a placa respeita o limite por quadro");
            before = c.GpuBytes();
            std::this_thread::sleep_for(std::chrono::milliseconds(2));
        }
        RCHECK(!c.Busy() && frames_with_upload == 3 && c.GetChatPreviewSrv("a", 0) && c.GetChatPreviewSrv("c", 0) && other_thread,
               "Fotos: abertas noutra thread, uma por quadro");
        RCHECK(reads == 5 && c.HasChatPreview("ruim") && !c.GetChatPreviewSrv("ruim", 0) && !c.HasChatPreview("sumiu"),
               "Fotos: a estragada não é tentada de novo; a que sumiu pode ser");
        c.Request(MediaKind::Preview, "sumiu", 360, 260);
        RCHECK(!c.Busy(), "Fotos: a que não deu para ler espera antes de tentar de novo");
        c.TrimChatPreviews();
        RCHECK(c.GpuBytes() == 0, "Fotos: conta de memória da placa volta a zero");
        for (int volta = 0; volta < 2; ++volta) { // muito tempo na bandeja solta tudo, e as fotos voltam sozinhas
            c.Request(MediaKind::Avatar, "pessoa");
            c.Request(MediaKind::Preview, "ruim", 360, 260);
            c.Request(MediaKind::Preview, "b", 360, 260);
            for (int i = 0; i < 15000 && c.Busy(); ++i) {
                c.Pump(1u << 20, 2000);
                std::this_thread::sleep_for(std::chrono::milliseconds(2));
            }
            RCHECK(c.GpuBytes() != 0 && c.GetSrv("pessoa", false, 0), "Fotos: aparece (de novo, depois da bandeja)");
            c.Request(MediaKind::Preview, "a", 360, 260);
            c.ReleaseAll();
            RCHECK(c.GpuBytes() == 0 && !c.Busy() && !c.HasEntry("pessoa", false) && c.HasChatPreview("ruim"), "Fotos: bandeja solta tudo, até a que abria");
        }
        for (int i = 0; i < 50; ++i) c.Request(MediaKind::Preview, "x" + std::to_string(i), 360, 260);
        c.Shutdown(); // fechar o app com fotos na fila não trava nem cai
        RCHECK(!c.Busy(), "Fotos: fechar com fotos na fila");
        ctx->Release();
        dev->Release();
    }
    if (SUCCEEDED(com)) CoUninitialize();
}

void PutClipboard(UINT fmt, const void* data, size_t n) {
    HGLOBAL mem = GlobalAlloc(GMEM_MOVEABLE, n);
    std::memcpy(GlobalLock(mem), data, n);
    GlobalUnlock(mem);
    if (!SetClipboardData(fmt, mem)) GlobalFree(mem);
}

void TestClipboard() {
    const HRESULT com = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    const DWORD owner_seq = GetClipboardSequenceNumber();
    {
        PrivateClipboard priv;
        if (!priv.ok) {
            std::printf("  (copiar e colar: o Windows não deixou abrir uma área separada; teste pulado)\n");
        } else {
            // Copiar foto: o que os outros programas leem (bitmap) tem o tamanho e a cor da foto
            const std::vector<uint8_t> png = TestPng(37, 21);
            RCHECK(CopyImageToClipboard(nullptr, "", png), "Copiar foto: foi para a área de transferência");
            uint8_t blue = 0;
            LONG w = 0, h = 0;
            if (OpenClipboard(nullptr)) {
                if (HANDLE d = GetClipboardData(CF_DIB)) {
                    const auto* hd = static_cast<const BITMAPINFOHEADER*>(GlobalLock(d));
                    w = hd->biWidth;
                    h = hd->biHeight;
                    blue = reinterpret_cast<const uint8_t*>(hd)[hd->biSize];
                    GlobalUnlock(d);
                }
                CloseClipboard();
            }
            RCHECK(w == 37 && h == 21 && blue == 212, "Copiar foto: lida de volta igual"); // 200 com alfa 200 sobre branco
            std::vector<std::string> paths;
            RCHECK(ExtractClipboardAttachments(nullptr, paths) && paths.size() == 1, "Colar foto: vira um arquivo para enviar");
            if (!paths.empty()) {
                std::ifstream f(PathFromUtf8(paths[0]), std::ios::binary);
                const std::vector<uint8_t> back((std::istreambuf_iterator<char>(f)), {});
                f.close();
                DecodedMedia dec;
                RCHECK(DecodeChatPreviewBytes(back.data(), back.size(), dec) && dec.width == 37 && dec.height == 21 &&
                           dec.frames[0].rgba[0] == 212 && dec.frames[0].rgba[3] == 255,
                       "Colar foto: o arquivo é a mesma foto");
                std::error_code ec;
                std::filesystem::remove(PathFromUtf8(paths[0]), ec);
            }

            // Outro programa (gerenciador de área de transferência) segurando por um instante não derruba a cópia
            std::thread holder([] {
                if (OpenClipboard(nullptr)) {
                    Sleep(60);
                    CloseClipboard();
                }
            });
            Sleep(20);
            const bool copied = CopyTextToClipboard(nullptr, "ação 🎮 \"ok\"");
            holder.join();
            const std::string text = ClipboardText();
            RCHECK(copied && text == "ação 🎮 \"ok\"", "Copiar texto: espera o outro programa soltar e sai com acento e emoji");

            // Célula do Excel e trecho do Word vêm como texto E como figura: no chat é texto
            const std::vector<uint8_t> dib = ImageBytesToDib(png.data(), png.size());
            if (OpenClipboard(nullptr)) {
                EmptyClipboard();
                PutClipboard(CF_UNICODETEXT, L"42", sizeof(L"42"));
                PutClipboard(CF_DIB, dib.data(), dib.size());
                CloseClipboard();
            }
            RCHECK(!ClipboardHasAttachment(), "Colar: texto copiado do Excel não vira foto");
            CopyImageToClipboard(nullptr, "", png);
            RCHECK(ClipboardHasAttachment(), "Colar: print continua virando foto");

            // Arquivos copiados no Explorer (com uma pasta no meio)
            struct { DROPFILES head; wchar_t list[64]; } files{};
            files.head.pFiles = sizeof(DROPFILES);
            files.head.fWide = TRUE;
            const wchar_t names[] = L"C:\\a\\foto ção.png\0C:\\Windows\0";
            std::memcpy(files.list, names, sizeof(names));
            if (OpenClipboard(nullptr)) {
                EmptyClipboard();
                PutClipboard(CF_HDROP, &files, sizeof(files));
                CloseClipboard();
            }
            RCHECK(ExtractClipboardAttachments(nullptr, paths) && paths.size() == 2 && paths[0] == "C:\\a\\foto ção.png" && paths[1] == "C:\\Windows",
                   "Colar: arquivos do Explorer, com acento");
        }
    }
    RCHECK(GetClipboardSequenceNumber() == owner_seq, "Copiar e colar: a área de transferência da pessoa não foi tocada");
    if (SUCCEEDED(com)) CoUninitialize();
}

// Fio entre o cliente e o servidor que pode engasgar: engole um dos sentidos, ou corta
class BadWire {
public:
    explicit BadWire(uint16_t server_port) : to_(server_port) {
        door_.Listen(0, "127.0.0.1");
        th_ = std::thread([this] { Run(); });
    }
    ~BadWire() {
        stop_ = true;
        th_.join();
    }
    uint16_t Port() const { return door_.BoundPort(); }
    std::atomic<bool> eat_up{false}, eat_down{false}, cut{false};

private:
    void Run() {
        while (!stop_) {
            TcpSocket a, b;
            if (!door_.Accept(a, nullptr, 50)) continue;
            if (!b.Connect("127.0.0.1", to_, 2000)) continue;
            char buf[16384];
            while (!stop_ && !cut) {
                fd_set r;
                FD_ZERO(&r);
                FD_SET(a.Raw(), &r);
                FD_SET(b.Raw(), &r);
                timeval tv{0, 20000};
                if (select(0, &r, nullptr, nullptr, &tv) <= 0) continue;
                const auto pass = [&](TcpSocket& from, TcpSocket& to, bool eat) {
                    if (!FD_ISSET(from.Raw(), &r)) return true;
                    const int n = recv(from.Raw(), buf, sizeof(buf), 0);
                    return n > 0 && (eat || to.SendAll(buf, static_cast<size_t>(n)));
                };
                if (!pass(a, b, eat_up) || !pass(b, a, eat_down)) break;
            }
            cut = false;
        }
    }
    uint16_t to_;
    TcpSocket door_;
    std::atomic<bool> stop_{false};
    std::thread th_;
};

// Conexão que morre em silêncio: nada do que foi escrito some sem aviso
void TestUnconfirmedMessages() {
    const std::filesystem::path dir = std::filesystem::temp_directory_path() / ("gabcord-semeco-" + std::to_string(GetCurrentProcessId()));
    std::filesystem::create_directories(dir);
    const std::string real_data = GetAppDataDirUtf8();
    SetAppDataDirForTests((dir / "dados").string());
    const auto until = [](auto pred, int ms) {
        for (int t = 0; t < ms && !pred(); t += 10) std::this_thread::sleep_for(std::chrono::milliseconds(10));
        return static_cast<bool>(pred());
    };
    {
        VeloxServer srv;
        srv.SetAllowGuestsForTesting(true);
        srv.Start(0, (dir / "estado.json").string(), "Sem eco", 0x5865F2, true);
        BadWire wire(srv.TcpPort());
        ClientCore cli;
        uint64_t gid = 0, cid = 0;
        const auto online = [&] {
            const auto s = cli.GetSnapshotPtr();
            if (s->conn_state != ConnectionState::Connected || s->guilds.empty()) return false;
            gid = s->guilds[0].id;
            for (const auto& ch : s->guilds[0].channels) if (ch.type == ChannelType::Text && cid == 0) cid = ch.id;
            return cid != 0;
        };
        const auto has = [&](const std::string& t) {
            const auto m = cli.GetChannelMessagesPtr(cid)->messages;
            return std::any_of(m.begin(), m.end(), [&](const ChatMessage& x) { return x.content == t; });
        };
        const auto offline = [&] { return cli.GetSnapshotPtr()->conn_state != ConnectionState::Connected; };
        ClientCore::FailedSend f;
        cli.ConnectAsync("127.0.0.1", wire.Port(), "");
        RCHECK(until(online, 5000), "Sem confirmação: cliente conectado pelo fio ruim");
        cli.SendChatMessage(gid, cid, "normal");
        RCHECK(until([&] { return has("normal"); }, 4000) && !cli.PeekFailedSend(f), "Sem confirmação: a que chegou não vira aviso");
        // 1. A mensagem não chega ao servidor
        wire.eat_up = true;
        cli.SendChatMessage(gid, cid, "perdida no caminho");
        std::this_thread::sleep_for(std::chrono::milliseconds(150));
        RCHECK(!cli.PeekFailedSend(f), "Sem confirmação: com a conexão viva ainda espera");
        wire.cut = true;
        RCHECK(until([&] { return offline() && cli.PeekFailedSend(f); }, 4000) && f.content == "perdida no caminho" && f.unsure,
               "Sem confirmação: a conexão caiu, a mensagem aparece para mandar de novo");
        wire.eat_up = false;
        cli.ConnectAsync("127.0.0.1", wire.Port(), "");
        RCHECK(until(online, 6000) && until([&] { return has("normal"); }, 4000), "Sem confirmação: voltou");
        std::this_thread::sleep_for(std::chrono::milliseconds(200));
        RCHECK(cli.PeekFailedSend(f) && !has("perdida no caminho"), "Sem confirmação: quem não chegou continua no aviso");
        cli.RetryFailedSend();
        RCHECK(until([&] { return has("perdida no caminho"); }, 4000) && !cli.PeekFailedSend(f), "Sem confirmação: mandar de novo resolve");
        // 2. Chegou, mas a resposta não voltou
        wire.eat_down = true;
        cli.SendChatMessage(gid, cid, "chegou sem eco");
        std::this_thread::sleep_for(std::chrono::milliseconds(300));
        wire.cut = true;
        RCHECK(until([&] { return offline() && cli.PeekFailedSend(f); }, 4000) && f.unsure, "Sem confirmação: sem resposta, avisa que pode não ter ido");
        wire.eat_down = false;
        cli.ConnectAsync("127.0.0.1", wire.Port(), "");
        RCHECK(until([&] { return online() && has("chegou sem eco") && !cli.PeekFailedSend(f); }, 8000),
               "Sem confirmação: ao voltar vê que tinha chegado e tira o aviso (não manda em dobro)");
        cli.Shutdown();
        srv.Stop();
    }
    SetAppDataDirForTests(real_data);
    std::error_code ec;
    std::filesystem::remove_all(dir, ec);
}

// Anexos de ponta a ponta, com servidor e cliente de verdade neste PC
void TestAttachments() {
    const std::filesystem::path dir = std::filesystem::temp_directory_path() / ("gabcord-anexos-" + std::to_string(GetCurrentProcessId()));
    std::filesystem::create_directories(dir);
    const auto u8 = [](const std::filesystem::path& p) {
        const auto s = p.u8string();
        return std::string(s.begin(), s.end());
    };
    const std::string st = u8(dir / "estado.json");
    const std::string real_data = GetAppDataDirUtf8();
    SetAppDataDirForTests(u8(dir / "dados")); // nada vai para a pasta de quem usa o PC
    const auto until = [](auto pred, int ms) {
        for (int t = 0; t < ms && !pred(); t += 10) std::this_thread::sleep_for(std::chrono::milliseconds(10));
        return static_cast<bool>(pred());
    };
    {
        VeloxServer srv;
        srv.SetAllowGuestsForTesting(true);
        RCHECK(srv.Start(0, st, "Anexos", 0x5865F2, true), "Anexos: servidor de teste");
        const uint16_t port = srv.TcpPort();
        ClientCore cli;
        cli.ConnectAsync("127.0.0.1", port, "");
        uint64_t gid = 0, cid = 0;
        const bool online = until([&] {
            const auto s = cli.GetSnapshotPtr();
            if (s->conn_state != ConnectionState::Connected || s->guilds.empty()) return false;
            gid = s->guilds[0].id;
            for (const auto& ch : s->guilds[0].channels) if (ch.type == ChannelType::Text && cid == 0) cid = ch.id;
            return cid != 0;
        }, 4000);
        RCHECK(online, "Anexos: cliente de teste conectado");
        const auto msgs = [&] { return cli.GetChannelMessagesPtr(cid)->messages; };
        const auto notice = [&] {
            std::string last, one;
            while (cli.PopNotification(one)) last = one;
            return last;
        };
        const auto write = [&](const std::string& name, const std::vector<uint8_t>& b) {
            const std::filesystem::path p = dir / PathFromUtf8(name);
            std::ofstream(p, std::ios::binary).write(reinterpret_cast<const char*>(b.data()), static_cast<std::streamsize>(b.size()));
            return u8(p);
        };
        if (online) {
            // 15 arquivos soltos de uma vez: o servidor aceita 8 conexões por pessoa
            const std::vector<uint8_t> photo = TestPng(900, 600);
            std::vector<std::string> fotos; // gravadas antes: o antivírus no meio não é problema do app
            for (int i = 0; i < 15; ++i) fotos.push_back(write("foto " + std::to_string(i) + ".png", photo));
            const auto t0 = std::chrono::steady_clock::now();
            for (const auto& f : fotos) cli.UploadChatFile(gid, cid, f);
            const auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - t0).count();
            RCHECK(ms < 250, "Anexos: soltar 15 fotos não segura a interface");
            RCHECK(until([&] { return msgs().size() >= 15; }, 20000), "Anexos: 15 fotos de uma vez chegam todas");
            const auto m = msgs();
            RCHECK(m.size() == 15 && std::all_of(m.begin(), m.end(), [](const ChatMessage& x) {
                       return x.attachments.size() == 1 && x.attachments[0].is_image && !x.attachments[0].thumb_hash.empty();
                   }), "Anexos: cada uma com a sua miniatura");
            RCHECK(until([&] { return cli.GetFileTransfers().empty(); }, 3000), "Anexos: o que terminou sai da lista");

            // Arquivos com problema: cada um diz o que houve
            notice();
            RCHECK(cli.UploadChatFile(gid, cid, write("vazio.txt", {})).empty() && notice() == "vazio.txt está vazio.", "Anexos: arquivo vazio");
            RCHECK(cli.UploadChatFile(gid, cid, u8(dir / "nunca.txt")).empty() && notice() == "nunca.txt não existe mais nesta pasta.",
                   "Anexos: arquivo que sumiu");
            RCHECK(cli.UploadChatFile(gid, cid, u8(dir)).empty() && notice().find("é uma pasta") != std::string::npos, "Anexos: pasta");
            const std::string busy = write("ação.txt", {1, 2, 3});
            HANDLE lock = CreateFileW(PathFromUtf8(busy).c_str(), GENERIC_READ, 0, nullptr, OPEN_EXISTING, 0, nullptr);
            RCHECK(cli.UploadChatFile(gid, cid, busy).empty() && notice().find("ação.txt está aberto em outro programa") == 0,
                   "Anexos: arquivo aberto por outro programa");
            CloseHandle(lock);

            // Some entre entrar na fila e chegar a vez; volta e "tentar de novo" envia
            const std::string gone = write("some.bin", std::vector<uint8_t>(300000, 7));
            for (int i = 0; i < 4; ++i) cli.UploadChatFile(gid, cid, write("antes " + std::to_string(i) + ".png", photo));
            const std::string gone_id = cli.UploadChatFile(gid, cid, gone);
            std::filesystem::remove(PathFromUtf8(gone));
            const auto failed = [&] {
                for (const auto& t : cli.GetFileTransfers()) if (t.failed) return t.transfer_id;
                return std::string{};
            };
            RCHECK(until([&] { return !failed().empty(); }, 10000) && failed() == gone_id, "Anexos: sumiu na fila vira falha, não fica enviando");
            RCHECK(!cli.RetryFileTransfer(failed()) && !failed().empty(), "Anexos: tentar de novo sem o arquivo continua falhando");
            write("some.bin", std::vector<uint8_t>(300000, 7));
            RCHECK(cli.RetryFileTransfer(failed()) && until([&] { return msgs().size() == 20; }, 8000), "Anexos: tentar de novo envia");

            // Cancelar na fila e no meio
            const std::string big = write("grande.bin", std::vector<uint8_t>(30u * 1024u * 1024u, 9));
            const std::string a = cli.UploadChatFile(gid, cid, big), b = cli.UploadChatFile(gid, cid, big), c = cli.UploadChatFile(gid, cid, big);
            cli.CancelFileTransfer(c);
            cli.CancelFileTransfer(a);
            cli.CancelFileTransfer(b);
            RCHECK(until([&] { return cli.GetFileTransfers().empty(); }, 8000), "Anexos: cancelar tira da lista");

            // Baixar dois de mesmo nome ao mesmo tempo
            ChatAttachment d0 = msgs()[0].attachments[0], d1 = msgs()[1].attachments[0];
            d0.filename = d1.filename = "igual " + std::to_string(GetCurrentProcessId()) + ".png";
            const std::string i0 = cli.DownloadChatFile(d0);
            RCHECK(cli.DownloadChatFile(d0) == i0, "Baixar: clicar duas vezes não baixa em dobro");
            cli.DownloadChatFile(d1);
            // Quem mandou já tem o arquivo original: só vale quando o caminho passa a ser o da pasta de downloads
            const auto baixado = [&](const ChatAttachment& a) { return cli.GetDownloadedFilePath(a.file_id, true).rfind(GetDownloadsDirUtf8(), 0) == 0; };
            RCHECK(until([&] { return baixado(d0) && baixado(d1); }, 8000) &&
                       cli.GetDownloadedFilePath(d0.file_id) != cli.GetDownloadedFilePath(d1.file_id),
                   "Baixar: dois arquivos de mesmo nome juntos não se atropelam");
            std::ifstream zona(std::filesystem::path(PathFromUtf8(cli.GetDownloadedFilePath(d0.file_id)).wstring() + L":Zone.Identifier"));
            const std::string marca((std::istreambuf_iterator<char>(zona)), {});
            RCHECK(marca.find("ZoneId=3") != std::string::npos, "Baixar: o Windows sabe que o arquivo veio da internet");

            // A conexão cai com arquivos na fila: continuam sozinhos quando ela volta
            const std::string link = cli.BuildShareableInviteLink(gid);
            InviteLinkData inv;
            RCHECK(DecodeInviteLink(link, inv), "Anexos: convite do servidor de teste");
            inv.public_ipv4.clear();
            inv.public_ipv6.clear();
            inv.custom_host.clear();
            inv.lan_ipv4 = "127.0.0.1";
            inv.port = port;
            cli.JoinByInviteLink(EncodeInviteLink(inv));
            until([&] { return cli.GetSnapshotPtr()->conn_state == ConnectionState::Connected && msgs().size() == 20; }, 8000);
            for (int i = 0; i < 6; ++i) cli.UploadChatFile(gid, cid, u8(dir / ("foto " + std::to_string(i) + ".png")));
            srv.Stop();
            until([&] { return cli.GetSnapshotPtr()->conn_state != ConnectionState::Connected; }, 5000);
            RCHECK(cli.GetFileTransfers().size() >= 4, "Anexos: com a conexão caída a fila continua lá");
            notice();
            for (int i = 0; i < 3; ++i) cli.ToggleMessageReaction(gid, cid, 1, "ok");
            cli.SendChatMessage(gid, cid, "escrita logo depois da queda");
            ClientCore::FailedSend perdida;
            RCHECK(cli.PeekFailedSend(perdida) && perdida.content == "escrita logo depois da queda",
                   "Sem conexão: mensagem mandada logo depois da queda não se perde");
            const bool recusou = !cli.DeleteChatMessage(gid, cid, 1) && !cli.EditChatMessage(gid, cid, 1, "novo");
            int avisos = 0; // outros avisos (a queda em si) podem estar na fila
            for (std::string a; cli.PopNotification(a);) avisos += a.rfind("Sem conexão com o servidor", 0) == 0;
            RCHECK(recusou && avisos == 1,
                   "Sem conexão: apagar, editar e reagir avisam uma vez, em vez de não fazer nada");
            srv.Start(port, st, "Anexos", 0x5865F2, true);
            cli.JoinByInviteLink(EncodeInviteLink(inv), true); // o que a interface faz sozinha com a conta conectada
            // Caiu com tudo enviado e só a confirmação faltando: de propósito não repete (postaria em dobro) e fica na
            // lista pedindo para conferir. Depende de em que instante o servidor parou
            const auto conferir = [&] {
                size_t n = 0;
                for (const auto& t : cli.GetFileTransfers()) n += t.failed && t.error.rfind("A conexão caiu no fim do envio", 0) == 0;
                return n;
            };
            RCHECK(until([&] { return msgs().size() + conferir() >= 26; }, 25000), "Anexos: a fila continua depois de reconectar");
            RCHECK(until([&] { return cli.GetFileTransfers().size() == conferir(); }, 3000), "Anexos: e a fila esvazia");
            for (const auto& t : cli.GetFileTransfers()) if (t.failed) std::printf("  %s: %s\n", t.filename.c_str(), t.error.c_str());
        }
        cli.Shutdown();
        srv.Stop();
    }
    SetAppDataDirForTests(real_data);
    std::error_code ec;
    std::filesystem::remove_all(dir, ec);
}

void TestImageToDib() {
    const HRESULT com = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
    // GIF 2x2 de uma cor (a 1ª da paleta, vermelho)
    const std::vector<uint8_t> gif = {'G', 'I', 'F', '8', '9', 'a', 2, 0, 2, 0, 0x91, 0, 0, 0xFF, 0, 0, 0, 0xFF, 0, 0, 0, 0xFF, 0, 0, 0,
                                      0x2C, 0, 0, 0, 0, 2, 0, 2, 0, 0, 2, 2, 0x84, 0x51, 0, 0x3B};
    const auto dib = ImageBytesToDib(gif.data(), gif.size());
    BITMAPINFOHEADER h{};
    if (dib.size() >= sizeof(h)) std::memcpy(&h, dib.data(), sizeof(h));
    RCHECK(dib.size() == sizeof(h) + 16 && h.biWidth == 2 && h.biHeight == 2 && h.biBitCount == 32, "Copiar foto: cabeçalho e tamanho");
    RCHECK(dib.size() > sizeof(h) + 3 && dib[sizeof(h) + 3] == 255, "Copiar foto: sem transparência");
    RCHECK(ImageBytesToDib(gif.data(), 5).empty() && ImageBytesToDib(nullptr, 0).empty(), "Copiar foto: arquivo estragado não copia nada");
    if (SUCCEEDED(com)) CoUninitialize();
}

void TestFullDate() {
    std::tm lt{};
    lt.tm_year = 126; lt.tm_mon = 11; lt.tm_mday = 10; lt.tm_hour = 14; lt.tm_min = 5; lt.tm_isdst = -1;
    const int64_t ms = static_cast<int64_t>(std::mktime(&lt)) * 1000;
    RCHECK(FormatFullDate(ms) == "quinta-feira, 10 de dezembro de 2026 às 14:05", "Data completa da mensagem");
    RCHECK(FormatFullDate(0).empty(), "Data completa: mensagem sem horário não mostra nada");
}

void TestWrapSelection() {
    std::string t = "oi gente";
    size_t a = 3, b = 8;
    WrapSelection(t, a, b, "**", "**");
    RCHECK(t == "oi **gente**" && a == 5 && b == 10, "Formatar: põe em negrito e mantém a seleção");
    WrapSelection(t, a, b, "*", "*");
    RCHECK(t == "oi ***gente***" && a == 6, "Formatar: itálico por cima do negrito");
    WrapSelection(t, a, b, "*", "*");
    RCHECK(t == "oi **gente**" && a == 5, "Formatar: repetir tira só o itálico");
    WrapSelection(t, a, b, "**", "**");
    RCHECK(t == "oi gente" && a == 3 && b == 8, "Formatar: repetir tira o negrito");
    a = 0; b = 3;
    WrapSelection(t, a, b, "~~", "~~");
    RCHECK(t == "~~oi~~ gente", "Formatar: espaço na ponta da seleção fica de fora");
    t = "x";
    a = b = 1;
    WrapSelection(t, a, b, "`", "`");
    RCHECK(t == "x``" && a == 2 && b == 2, "Formatar: sem seleção o cursor fica no meio");
}

void TestChatTextParse() {
    const auto is = [](const char* in, const char* want, const char* what) {
        const std::string got = DumpChatText(in);
        const std::string msg = std::string("Formatação: ") + what + (got == want ? "" : " (veio " + got + ")");
        RCHECK(got == want, msg.c_str());
    };
    is("oi gente", "<>oi gente", "texto puro é um trecho só");
    is("a **b** c", "<>a <b>b<> c", "negrito");
    is("*oi* e ~~nao~~", "<i>oi<> e <s>nao", "itálico e riscado");
    is("***tudo***", "<bi>tudo", "negrito com itálico");
    is("**a *b* c**", "<b>a <bi>b<b> c", "itálico dentro do negrito");
    is("2*3*4 e a * b * c", "<>2*3*4 e a * b * c", "conta de vezes não vira itálico");
    is("**sem par", "<>**sem par", "marcador sem par fica como foi digitado");
    is("`a *b* @c`", "<c>a *b* @c", "dentro do código nada é formatado");
    is("```cpp\nint a;\n\n  b\n```", "<B>int a;\n\n  b", "bloco de código sem o nome da linguagem");
    is("veja ```x``` ok", "<>veja <B>x<> ok", "bloco de código no meio da linha");
    is("```", "<>```", "crases soltas");
    is("> cita\nfora", "<Q><>cita/<>fora", "citação vale só na linha dela");
    is(">:( e 3 > 2", "<>>:( e 3 > 2", "carinha e sinal de maior não viram citação");
    is("oi @gab.", "<>oi <m>@gab<>.", "menção sem o ponto final");
    is("**https://a.com/x_*y*** fim", "<bl>https://a.com/x_*y<b>*<> fim", "link dentro de negrito");
    is("~~https://a.com~~", "<sl>https://a.com", "link riscado não leva os ~~");
    is("||fim **x**|| oi", "<S>fim <bS>x<> oi", "formatação dentro do spoiler");
    is("a |||| b", "<>a |||| b", "quatro barras não são spoiler");
}

void TestChatTextLayout() {
    const ChatMeasure um = [](uint16_t, const char* b, const char* e) { return static_cast<float>(e - b); };
    ChatTextMetrics m;
    m.width = 10.0f;
    m.font_size = 1.0f;
    m.line_h = 2.0f;
    m.pill_pad = 1.0f;
    m.quote_indent = 2.0f;
    m.block_pad = 1.0f;
    const auto piece = [](const ChatTextLayout& l, size_t i) { return l.text.substr(l.runs[i].begin, l.runs[i].end - l.runs[i].begin); };
    auto l = LayoutChatText("aaaa bbbb cccc", m, um);
    RCHECK(l.runs.size() == 2 && piece(l, 0) == "aaaa bbbb" && piece(l, 1) == "cccc" && l.height == 4.0f,
           "Texto: um trecho por linha da tela, sem o espaço da quebra");
    l = LayoutChatText("aaaaaa **bbb**, c", m, um);
    RCHECK(l.runs.size() == 3 && l.runs[1].y == 2.0f && l.runs[2].y == 2.0f && piece(l, 2) == ", c",
           "Texto: a vírgula não se separa da palavra em negrito");
    l = LayoutChatText("https://a.com/abcdefgh", m, um);
    RCHECK(l.runs.size() == 3 && l.runs[2].link == 0 && l.links.size() == 1 && l.links[0] == "https://a.com/abcdefgh",
           "Texto: link comprido quebra e continua sendo um link só");
    l = LayoutChatText("> aa\n> bb\nc", m, um);
    RCHECK(l.boxes.size() == 1 && l.boxes[0].y1 == 4.0f && l.runs[0].x == 2.0f && l.runs[2].x == 0.0f,
           "Texto: citações seguidas ficam com uma barra só");
    l = LayoutChatText("oi\n```\na\nb\n```", m, um);
    RCHECK(l.boxes.size() == 1 && l.boxes[0].code && l.runs.size() == 3 && l.height == l.boxes[0].y1 + 0.5f,
           "Texto: bloco de código no fim não deixa linha vazia embaixo");
    l = LayoutChatText("@abc @abc", m, um);
    RCHECK(l.runs.size() == 2 && l.runs[0].x == 1.0f && l.runs[1].y == 2.0f, "Texto: a folga da menção conta na quebra");
    RCHECK(LayoutChatText("", m, um).height == 2.0f && LayoutChatText("a\n\nb", m, um).height == 6.0f, "Texto: linha vazia ocupa uma linha");
}

void TestWrapText() {
    const CharAdvance um = [](unsigned int) { return 1.0f; };
    const std::string t = "aaa bbb ccc";
    auto l = WrapText(t, 7.0f, um);
    RCHECK(l.size() == 2 && t.substr(l[0].begin, l[0].end - l[0].begin) == "aaa bbb " && l[1].end == t.size(),
           "Quebra de linha: corta no espaço e o espaço do fim não conta");
    l = WrapText("abcdefghij", 4.0f, um);
    RCHECK(l.size() == 3 && l[1].begin == 4 && l[2].end == 10, "Quebra de linha: palavra maior que a linha é cortada");
    l = WrapText("a\n\nb", 10.0f, um);
    RCHECK(l.size() == 3 && l[1].begin == 2 && l[1].end == 3, "Quebra de linha: linha vazia continua existindo");
    RCHECK(WrapText("", 10.0f, um).size() == 1 && WrapText("a\n", 10.0f, um).size() == 2, "Quebra de linha: vazio e Enter no fim");
    const std::string ac = "\xC3\xA9\xC3\xA9\xC3\xA9";
    l = WrapText(ac, 2.0f, um);
    RCHECK(l.size() == 2 && l[0].end == 4, "Quebra de linha: nunca parte um acento");
    l = WrapText(t, 7.0f, um);
    RCHECK(WrapLineAt(t, l, 8) == 1 && WrapLineAt(t, l, 7) == 0 && WrapXAt(t, l[1], 10, um) == 2.0f,
           "Quebra de linha: cursor na quebra aparece na linha de baixo");
    RCHECK(WrapHit(t, l[1], 1.2f, um) == 9 && WrapHit(t, l[1], 50.0f, um) == 11 && WrapHit(t, l[0], -3.0f, um) == 0,
           "Quebra de linha: clique acha a letra mais perto");
}

// O campo de verdade, com teclado e mouse simulados (sem janela nem placa de vídeo)
void TestWrappedInput() {
    ImGuiContext* ant = ImGui::GetCurrentContext();
    ImGuiContext* ctx = ImGui::CreateContext();
    ImGui::SetCurrentContext(ctx);
    ImGuiIO& io = ImGui::GetIO();
    io.DisplaySize = ImVec2(400, 300);
    io.IniFilename = nullptr;
    io.ConfigInputTrickleEventQueue = false;
    unsigned char* px = nullptr;
    int tw = 0, th = 0;
    io.Fonts->GetTexDataAsAlpha8(&px, &tw, &th);

    char buf[256] = "";
    WrappedInputState st;
    bool enviou = false, foco = true;
    const auto quadro = [&]() {
        io.DeltaTime = 1.0f / 60.0f;
        ImGui::NewFrame();
        ImGui::SetNextWindowPos(ImVec2(0, 0));
        ImGui::SetNextWindowSize(ImVec2(400, 300));
        ImGui::Begin("t", nullptr, ImGuiWindowFlags_NoDecoration);
        if (foco) { ImGui::SetKeyboardFocusHere(); foco = false; }
        if (InputTextWrapped("##c", buf, sizeof(buf), 100.0f, 3, ImVec2(4, 4), st)) enviou = true;
        ImGui::End();
        ImGui::Render();
    };
    const auto tecla = [&](ImGuiKey k, ImGuiKey mod = ImGuiKey_None) {
        if (mod != ImGuiKey_None) io.AddKeyEvent(mod, true);
        io.AddKeyEvent(k, true);
        quadro();
        io.AddKeyEvent(k, false);
        if (mod != ImGuiKey_None) io.AddKeyEvent(mod, false);
        quadro();
    };
    const auto digita = [&](const char* s) { io.AddInputCharactersUTF8(s); quadro(); };
    quadro();
    quadro();
    RCHECK(st.active, "Campo: ganha o foco pedido");
    digita("uma frase comprida que quebra");
    RCHECK(st.lines.size() >= 3 && std::string(buf) == "uma frase comprida que quebra",
           "Campo: quebra na tela sem pôr Enter no texto");
    const int fim = st.cursor;
    RCHECK(fim == static_cast<int>(std::string(buf).size()), "Campo: cursor no fim depois de digitar");
    tecla(ImGuiKey_UpArrow);
    const int acima = st.cursor;
    RCHECK(acima < fim && WrapLineAt(buf, st.lines, static_cast<size_t>(acima)) + 2 == st.lines.size(),
           "Campo: seta para cima sobe uma linha da tela, não o texto todo");
    tecla(ImGuiKey_Home);
    RCHECK(st.cursor == static_cast<int>(st.lines[st.lines.size() - 2].begin), "Campo: Home vai para o começo da linha da tela");
    digita("X");
    RCHECK(std::string(buf).find('X') != std::string::npos && buf[st.cursor - 1] == 'X', "Campo: digita onde o cursor está");
    tecla(ImGuiKey_Z, ImGuiMod_Ctrl);
    RCHECK(std::string(buf) == "uma frase comprida que quebra", "Campo: Ctrl+Z desfaz só o que foi digitado");
    tecla(ImGuiKey_Escape);
    RCHECK(std::string(buf) == "uma frase comprida que quebra" && !st.active, "Campo: Esc tira o foco mas não apaga a mensagem");
    st.set_cursor = 3;
    foco = true;
    quadro();
    quadro();
    RCHECK(st.active && st.cursor == 3, "Campo: volta com o cursor na posição pedida");
    tecla(ImGuiKey_Enter, ImGuiMod_Shift);
    RCHECK(!enviou && std::string(buf) == "uma\n frase comprida que quebra", "Campo: Shift+Enter quebra a linha e não envia");
    const float lh = ImGui::GetFontSize();
    io.AddMousePosEvent(st.text_pos.x + 1.0f, st.text_pos.y + lh * 0.5f);
    quadro();
    io.AddMouseButtonEvent(0, true);
    quadro();
    RCHECK(st.cursor == 0, "Campo: clique põe o cursor na letra clicada");
    io.AddMousePosEvent(st.text_pos.x + 200.0f, st.text_pos.y + lh * 0.5f);
    quadro();
    RCHECK(st.sel_start == 0 && st.sel_end == 3, "Campo: arrastar seleciona até o fim da linha");
    io.AddMouseButtonEvent(0, false);
    quadro();
    digita("Z");
    RCHECK(std::string(buf) == "Z\n frase comprida que quebra", "Campo: digitar troca a seleção");
    st.format_keys = true;
    tecla(ImGuiKey_A, ImGuiMod_Ctrl);
    tecla(ImGuiKey_B, ImGuiMod_Ctrl);
    RCHECK(std::string(buf) == "**Z\n frase comprida que quebra**" && st.sel_start == 2, "Campo: Ctrl+B põe a seleção em negrito");
    tecla(ImGuiKey_B, ImGuiMod_Ctrl);
    RCHECK(std::string(buf) == "Z\n frase comprida que quebra", "Campo: Ctrl+B de novo tira");
    st.list_count = 3;
    const int antes = st.cursor;
    tecla(ImGuiKey_DownArrow);
    RCHECK(st.list_sel == 1 && st.list_moved && st.cursor == antes, "Campo: com a lista aberta a seta anda na lista");
    tecla(ImGuiKey_UpArrow);
    tecla(ImGuiKey_UpArrow);
    RCHECK(st.list_sel == 2, "Campo: a lista dá a volta");
    st.list_count = 0;
    tecla(ImGuiKey_Enter);
    RCHECK(enviou, "Campo: Enter envia");
    ImGui::DestroyContext(ctx);
    ImGui::SetCurrentContext(ant);
}

void TestChatLinks() {
    auto l = ExtractChatLinks("veja http://a.com/x e https://b.com/y.");
    RCHECK(l.size() == 2 && l[0] == "http://a.com/x" && l[1] == "https://b.com/y",
           "Links: na ordem em que aparecem e sem o ponto final");
    l = ExtractChatLinks("(https://pt.wikipedia.org/wiki/Teste_(desambiguação)) ok");
    RCHECK(l.size() == 1 && l[0] == "https://pt.wikipedia.org/wiki/Teste_(desambiguação)",
           "Links: parêntese do próprio link fica, o de fora sai");
    l = ExtractChatLinks("||https://segredo.com|| e https://a.com https://a.com");
    RCHECK(l.size() == 2 && l[0] == "https://segredo.com" && l[1] == "https://a.com",
           "Links: para no || do spoiler e não repete");
    RCHECK(ExtractChatLinks("só https:// e nada").empty(), "Links: esquema sozinho não vira botão");
    l = ExtractChatLinks("https://1.com https://2.com https://3.com https://4.com");
    RCHECK(l.size() == 3, "Links: no máximo 3 botões");
}

void TestEmojiAndActivity() {
    const std::string heart_vs = "\xE2\x9D\xA4\xEF\xB8\x8F";             // ❤️
    const std::string thumbs_tone = "\xF0\x9F\x91\x8D\xF0\x9F\x8F\xBD";  // 👍🏽
    RCHECK(StripEmojiModifiers("oi " + heart_vs) == "oi \xE2\x9D\xA4" &&
               StripEmojiModifiers(thumbs_tone) == "\xF0\x9F\x91\x8D" && StripEmojiModifiers("ação") == "ação",
           "Emoji: tira seletor de variação e tom de pele, mantém acentos");
    RCHECK(SanitizeActivity("  Jogando\nCS2  ") == "Jogando CS2", "Atividade: tira quebra de linha e espaços");
    RCHECK(Utf8FromCodepoint(0x1F525) == "\xF0\x9F\x94\xA5" && Utf8FromCodepoint(0xE9) == "\xC3\xA9" &&
               Utf8FromCodepoint(0xD800).empty() && ChatEmojiCodepoints().size() >= 40,
           "Emoji: código vira UTF-8 e o seletor tem 40+ emojis");
    const std::string longa = std::string(70, 'a') + "ção";
    const std::string cut = SanitizeActivity(longa);
    RCHECK(cut.size() <= kMaxActivityBytes && cut == std::string(64, 'a'), "Atividade: corta em 64 bytes");
    const std::string acento = std::string(63, 'a') + "é";
    RCHECK(SanitizeActivity(acento) == std::string(63, 'a'), "Atividade: não corta um caractere UTF-8 no meio");
    RCHECK(SanitizeActivity(std::string("a\xFF\xFE") + "b") == "ab", "Atividade: bytes inválidos somem");
}

void TestGameDetection() {
    const std::vector<GameDef> lista = {{"cs2.exe", "CS2"}, {"valorant-win64-shipping.exe", "VALORANT"}, {"dota2.exe", "Dota 2"}};
    RCHECK(DetectGameFromProcesses({"explorer.exe", "CS2.EXE", "chrome.exe"}, lista) == "CS2",
           "Jogo: acha cs2.exe sem diferenciar maiúsculas");
    RCHECK(DetectGameFromProcesses({"dota2.exe", "valorant-win64-shipping.exe"}, lista) == "VALORANT",
           "Jogo: a ordem da lista é a prioridade");
    RCHECK(DetectGameFromProcesses({"explorer.exe", "discord.exe"}, lista).empty() && DetectGameFromProcesses({}, lista).empty(),
           "Jogo: sem jogo aberto não mostra nada");
    RCHECK(!DefaultGameList().empty() && std::string(DefaultGameList()[0].exe_lower) == "cs2.exe", "Jogo: lista padrão começa no CS2");
}

void TestCs2Gsi() {
    const std::string body = R"({"provider":{"steamid":"765"},"map":{"name":"de_mirage","mode":"competitive","phase":"live",
        "team_ct":{"score":7},"team_t":{"score":5}},"player":{"steamid":"765","team":"T"},"auth":{"token":"abc"}})";
    Cs2GameState st = ParseCs2GameState(body, "abc");
    RCHECK(st.valid && st.auth_ok && st.in_match && st.map_name == "de_mirage" && st.my_team == "T" && st.score_ct == 7 &&
               st.score_t == 5,
           "CS2: lê mapa, placar e time do jogador");
    RCHECK(FormatCs2Activity(st) == "Jogando CS2 — Mirage 5x7", "CS2: placar do time do jogador primeiro");
    st.my_team = "CT";
    RCHECK(FormatCs2Activity(st) == "Jogando CS2 — Mirage 7x5", "CS2: \"Jogando CS2 — Mirage 7x5\"");
    RCHECK(!ParseCs2GameState(body, "outra").auth_ok, "CS2: senha errada é recusada");
    Cs2GameState menu = ParseCs2GameState(R"({"provider":{"steamid":"1"}})", "");
    RCHECK(menu.valid && !menu.in_match && FormatCs2Activity(menu) == "Jogando CS2", "CS2: no menu mostra só Jogando CS2");
    RCHECK(!ParseCs2GameState("{lixo", "").valid && !ParseCs2GameState("", "").valid, "CS2: corpo inválido é ignorado");
    const std::string spec = R"({"provider":{"steamid":"1"},"map":{"name":"de_nuke","phase":"live","team_ct":{"score":1},"team_t":{"score":2}},"player":{"steamid":"2","team":"T"}})";
    RCHECK(ParseCs2GameState(spec, "").my_team.empty(), "CS2: espectando outra pessoa não troca o lado do placar");
    RCHECK(PrettyCs2MapName("de_dust2") == "Dust2" && PrettyCs2MapName("cs_office") == "Office" &&
               PrettyCs2MapName("workshop/123/de_cache") == "Cache",
           "CS2: nome bonito do mapa");
    const std::string cfg = BuildCs2GsiConfig(41234, "tok");
    RCHECK(cfg.find("http://127.0.0.1:41234/") != std::string::npos && cfg.find("\"token\" \"tok\"") != std::string::npos,
           "CS2: arquivo de configuração aponta para 127.0.0.1 com senha");
}

void TestSlashAndNotify() {
    auto all = FilterSlashCommands("/", {kServerFeatureGabbot2});
    auto pl = FilterSlashCommands("/pa");
    RCHECK(all.size() == SlashCommands().size() && pl.size() == 2, "Comandos: / lista tudo e /pa filtra (pause, parar)");
    RCHECK(FilterSlashCommands("/play musica").empty() && FilterSlashCommands("oi").empty(),
           "Comandos: some depois do espaço e fora do /");

    ChatNotifyInput in;
    auto r = DecideChatNotify(in);
    RCHECK(r.mark_unread && r.play_sound && !r.flash, "Notificação: mensagem comum toca som");
    in.mentioned = true;
    r = DecideChatNotify(in);
    RCHECK(r.play_sound && r.flash, "Notificação: menção toca som e mostra balão");
    in.viewing_channel_focused = true;
    r = DecideChatNotify(in);
    RCHECK(!r.play_sound && !r.flash && r.mark_unread, "Notificação: canal aberto com a janela em foco não toca");
    in.viewing_channel_focused = false;
    in.match_mode_active = true;
    r = DecideChatNotify(in);
    RCHECK(!r.play_sound && !r.flash, "Notificação: modo partida cala som e balão");
    in = ChatNotifyInput{};
    in.channel_mode = kNotifyMentions;
    r = DecideChatNotify(in);
    RCHECK(!r.play_sound && r.mark_unread, "Notificação: 'só menções' ignora mensagem comum");
    in.mentioned = true;
    RCHECK(DecideChatNotify(in).play_sound, "Notificação: 'só menções' toca na menção");
    in = ChatNotifyInput{};
    in.channel_mode = kNotifyNone;
    r = DecideChatNotify(in);
    RCHECK(!r.play_sound && !r.mark_unread && !r.flash, "Notificação: canal silenciado não toca nem marca");
    in = ChatNotifyInput{};
    in.from_self = true;
    r = DecideChatNotify(in);
    RCHECK(!r.play_sound && !r.mark_unread, "Notificação: mensagem própria não notifica");
    in = ChatNotifyInput{};
    in.dnd = true;
    in.mentioned = true;
    r = DecideChatNotify(in);
    RCHECK(!r.play_sound && !r.flash, "Notificação: Não perturbe cala tudo");

    SlidingRateLimit rl(2, 1000);
    const bool a = rl.Allow(100), b = rl.Allow(200), c = rl.Allow(300), d = rl.Allow(1150);
    RCHECK(a && b && !c && d, "Limite: 2 por segundo");
}

void TestExtrasConfig() {
    const std::string path = "velox_test_recursos.json";
    std::remove(path.c_str());
    ExtrasConfig e;
    e.channel_notify[42] = kNotifyNone;
    e.channel_notify[43] = kNotifyAll; // padrão: nem é salvo
    e.last_read[42] = 9001;
    e.match_mode = false;
    e.ptt_release_ms = 350;
    e.streamer_mode = true;
    e.sb_hotkeys.push_back({0x70, 7, "builtin:airhorn", "Buzina"});
    RCHECK(e.Save(path), "Preferências extras: salva recursos.json");
    ExtrasConfig l;
    const bool ok = l.Load(path);
    RCHECK(ok && l.NotifyModeFor(42) == kNotifyNone && l.NotifyModeFor(43) == kNotifyAll && l.channel_notify.size() == 1 &&
               l.last_read[42] == 9001 && !l.match_mode && l.ptt_release_ms == 350 && l.streamer_mode &&
               l.sb_hotkeys.size() == 1 && l.sb_hotkeys[0].vk == 0x70 && l.sb_hotkeys[0].sound_key == "builtin:airhorn",
           "Preferências extras: lê de volta igual");
    {
        FILE* f = std::fopen(path.c_str(), "wb");
        if (f) { std::fputs("{\"ptt_release_ms\": 999999, \"channel_notify\": {\"5\": 77}}", f); std::fclose(f); }
    }
    ExtrasConfig z;
    RCHECK(z.Load(path) && z.ptt_release_ms == 2000 && z.NotifyModeFor(5) == kNotifyNone, "Preferências extras: valores fora da faixa são limitados");
    std::remove(path.c_str());
    ExtrasConfig miss;
    RCHECK(!miss.Load("nao_existe_recursos.json") && miss.match_mode && miss.ptt_release_ms == 200,
           "Preferências extras: sem arquivo fica no padrão");
}

// Quanto o atlas de fontes cresce ao juntar os emojis do seletor (Segoe UI Emoji monocromático)
void TestEmojiAtlasGrowth() {
    const char* reg = "C:/Windows/Fonts/segoeui.ttf";
    const char* emo = "C:/Windows/Fonts/seguiemj.ttf";
    FILE* fr = std::fopen(reg, "rb");
    FILE* fe = std::fopen(emo, "rb");
    if (fr) std::fclose(fr);
    if (fe) std::fclose(fe);
    if (!fr || !fe) { std::printf("  (sem Segoe UI / Segoe UI Emoji: medição do atlas pulada)\n"); return; }
    static const ImWchar latin[] = {0x0020, 0x00FF, 0x0100, 0x017F, 0};
    std::vector<ImWchar> er;
    for (uint32_t cp : ChatEmojiCodepoints()) { er.push_back(static_cast<ImWchar>(cp)); er.push_back(static_cast<ImWchar>(cp)); }
    er.push_back(0);
    auto measure = [&](bool with_emoji, int& glyphs) {
        ImFontAtlas atlas;
        ImFontConfig cfg;
        ImFont* f = atlas.AddFontFromFileTTF(reg, 16.0f, &cfg, latin);
        if (with_emoji) {
            ImFontConfig m;
            m.MergeMode = true;
            atlas.AddFontFromFileTTF(emo, 16.0f, &m, er.data());
        }
        atlas.Build();
        glyphs = f ? f->Glyphs.Size : 0;
        return atlas.TexWidth * atlas.TexHeight;
    };
    int g0 = 0, g1 = 0;
    const int a0 = measure(false, g0);
    const int a1 = measure(true, g1);
    std::printf("  atlas 16px: sem emoji %d px (%d glifos), com emoji %d px (%d glifos)\n", a0, g0, a1, g1);
    RCHECK(g1 - g0 >= 40 && a1 <= a0 * 2, "Emoji: os ~46 emojis entram na fonte e o atlas no máximo dobra");
}

} // namespace

// Chamado pelo main dos testes; devolve quantas falhas teve
static void TestNames() {
    RCHECK(UpperUtf8("Moderação ÷ ñ z") == "MODERAÇÃO ÷ Ñ Z" && UpperUtf8("日本 ok") == "日本 OK", "Nome: maiúsculas com acento");
    RCHECK(NameInitials("Érica Souza") == "ÉS" && NameInitials("índio") == "Í" && NameInitials("joão-pedro silva") == "JP",
           "Nome: inicial com acento não é pulada");
    RCHECK(IsProgramFilename("hack do cs.EXE") && IsProgramFilename("foto.png.bat") && IsProgramFilename("x.lnk ") && !IsProgramFilename("exe") &&
               !IsProgramFilename("foto.png") && !IsProgramFilename("cfg.txt"), "Arquivos: reconhece o que executa ao abrir");
    RCHECK(SanitizeAttachmentFilename("foto\xE2\x80\xAEgpj.exe") == "fotogpj.exe" && SanitizeAttachmentFilename("CON.txt") == "_CON.txt" &&
               SanitizeAttachmentFilename("com1") == "_com1" && SanitizeAttachmentFilename("contas.txt") == "contas.txt" &&
               SanitizeAttachmentFilename("preço €.txt") == "preço €.txt", "Arquivos: nome que engana ou que o Windows não aceita é corrigido");
    bool cut = false;
    RCHECK(IsTextFilename("autoexec.CFG") && !IsTextFilename("a.exe") && !IsTextFilename("txt") &&
               TextFilePreview("\xEF\xBB\xBF" "oi\r\n\tcoração\n\n", 20, 4000, cut) == "oi\n    coração" && !cut, "Texto: prévia de UTF-8");
    RCHECK(TextFilePreview("cora\xE7\xE3o", 20, 4000, cut) == "coração" &&
               TextFilePreview(std::string("\xFF\xFE" "a\0\xE3\0=\xD8\0\xDE", 10), 20, 4000, cut) == "aã\xF0\x9F\x98\x80", "Texto: prévia de ANSI e UTF-16");
    RCHECK(TextFilePreview("1\n2\n3\n4", 2, 4000, cut) == "1\n2" && cut && TextFilePreview("1\n2\n", 2, 4000, cut) == "1\n2" && !cut &&
               TextFilePreview(std::string(10, 'x') + "çç", 20, 11, cut) == std::string(10, 'x') && cut, "Texto: prévia cortada sem partir letra");
    RCHECK(TextFilePreview(std::string("MZ\0\1", 4), 20, 4000, cut).empty() && TextFilePreview("", 20, 4000, cut).empty(), "Texto: programa não vira prévia");
    RCHECK(PasteFits(std::string(2047, 'a'), 0, 2048) && !PasteFits(std::string(2048, 'a'), 0, 2048) && !PasteFits("abc", 2045, 2048) &&
               PasteFits("a\r\nb", 2044, 2048), "Colar: sabe quando o texto não cabe no campo");
    RCHECK(NameInitials("") == "G" && NameInitials("\xF0\x9F\x94\xA5 fogo") == "F" && NameInitials("a\xC3") == "A" && NameInitials("\xC3") == "G",
           "Nome: emoji na frente, vazio e UTF-8 quebrado");
}

static void TestFriendList() {
    std::vector<FriendEntry> fr(4);
    const char* nomes[] = {"Zeca", "érica", "Bruno", "Ana"};
    for (size_t i = 0; i < fr.size(); ++i) {
        fr[i].account_id = 10 + i;
        fr[i].display_name = nomes[i];
        fr[i].handle = "conta" + std::to_string(i);
    }
    fr[1].online = fr[2].online = true;
    SharedPart<FriendEntry> part;
    part.Set(fr, nullptr);
    std::vector<PeerInfo> peers(4);
    peers[0].id = 1; peers[0].account_id = 10; peers[0].platform = "android";
    peers[1].id = 2; peers[1].account_id = 10; peers[1].activity = "Jogando CS2";   // o mesmo, no PC
    peers[2].id = 3; peers[2].account_id = 12; peers[2].presence = PresenceStatus::Invisible;
    peers[3].id = 4; // sem conta
    FriendList fl;
    fl.Sync(part);
    auto rows = fl.Rows(peers, false, {});
    const auto order = [&] { std::string s; for (const auto& r : rows) s += r.entry->display_name + (r.online ? "+ " : "- "); return s; };
    RCHECK(order() == "érica+ Zeca+ Ana- Bruno- ", "Amigos: online primeiro, por nome sem ligar para acento; quem está no servidor conta como online");
    RCHECK(rows[1].live && rows[1].live->id == 2 && FriendStatusText(rows[1]) == "Jogando CS2" && FriendAsPeer(rows[1]).id == 2,
           "Amigos: mostra o que a pessoa está fazendo, pela sessão do PC");
    RCHECK(FriendStatusText(rows[0]) == "Online" && FriendStatusText(rows[3]) == "Offline" && !FriendAsPeer(rows[3]).online,
           "Amigos: invisível aparece offline");
    peers[0].voice_channel_id = 5;
    RCHECK(FindLivePeer(peers, 10)->id == 1 && !FindLivePeer(peers, 0) && !FindLivePeer(peers, 999), "Amigos: vale a sessão que está na call");
    rows = fl.Rows(peers, true, {});
    RCHECK(order() == "érica+ Zeca+ ", "Amigos: aba Online só com quem está online");
    rows = fl.Rows(peers, false, FoldSearchText("ÉR"));
    RCHECK(order() == "érica+ ", "Amigos: procura pelo nome");
    std::vector<FriendRequestEntry> antes(2), agora(1);
    antes[0].account_id = 13; antes[0].incoming = false;                                // pedi para a Ana
    antes[1].account_id = 10; antes[1].incoming = true;                                 // o Zeca pediu e eu aceitei
    agora[0].account_id = 77; agora[0].handle = "novata"; agora[0].incoming = true;     // pedido novo, sem nome
    const FriendNews nv = DiffFriends({fr[1], fr[2]}, antes, fr, agora);
    RCHECK(nv.accepted == std::vector<std::string>{"Ana"} && nv.incoming == std::vector<std::string>{"@novata"},
           "Amigos: avisa quem pediu e quem aceitou, não quem eu aceitei");
    const FriendNews nada = DiffFriends(fr, agora, fr, agora);
    RCHECK(nada.accepted.empty() && nada.incoming.empty(), "Amigos: lista igual não avisa nada");
    rows = fl.Rows(peers, false, "conta3");
    RCHECK(order() == "Ana- ", "Amigos: procura pelo @usuário");
}

static void TestVoiceNotes() {
    namespace fs = std::filesystem;
    const fs::path dir = fs::temp_directory_path() / "gabcord_teste_voz";
    std::error_code ec;
    fs::remove_all(dir, ec);
    fs::create_directories(dir, ec);
    std::vector<float> pcm(48000 * 3);
    for (size_t i = 0; i < pcm.size(); ++i) pcm[i] = i < 72000 ? 0.0f : 0.5f * std::sin(static_cast<float>(i) * 0.05f);
    std::vector<uint8_t> wav;
    RCHECK(EncodeVoiceNoteWav24k(pcm.data(), pcm.size(), wav), "Áudio: grava 3 segundos");
    const auto save = [&](const char* name, const std::vector<uint8_t>& b) {
        std::ofstream(dir / name, std::ios::binary).write(reinterpret_cast<const char*>(b.data()), static_cast<std::streamsize>(b.size()));
        return (dir / name).string();
    };
    const std::string bom = save("bom.wav", wav), ruim = save("ruim.wav", {'R', 'I', 'F', 'F', 1, 2, 3});
    const auto wait = [](auto&& cond) {
        for (int i = 0; i < 4000; ++i) { // o Windows abre o leitor dele na primeira vez: com o PC ocupado passa de 2 s
            if (cond()) return true;
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
        }
        return false;
    };
    using St = VoiceNoteCache::State;
    VoiceNoteCache c;
    RCHECK(c.Get("a", bom).state == St::Loading, "Áudio: a primeira vez não espera o arquivo abrir");
    RCHECK(wait([&] { return c.Get("a", bom).state == St::Ready; }), "Áudio: fica pronto em segundo plano");
    const auto info = c.Get("a", bom);
    RCHECK(info.duration_ms >= 2950 && info.duration_ms <= 3050 && info.bars[4] < 0.2f && info.bars[28] > 0.8f, "Áudio: duração e ondinhas certas");
    c.Get("r", ruim);
    c.Get("x", (dir / "sumiu.wav").string());
    RCHECK(wait([&] { return c.Get("r", ruim).state == St::Failed && c.Get("x", (dir / "sumiu.wav").string()).state == St::Failed; }),
           "Áudio: arquivo quebrado ou sumido não fica carregando para sempre");
    // WAV de 8 bits: o leitor do app não conhece, o do Windows sim (o mesmo caminho do .mp3)
    std::vector<uint8_t> w8 = {'R','I','F','F',0,0,0,0,'W','A','V','E','f','m','t',' ',16,0,0,0,1,0,1,0,0x40,0x1F,0,0,0x40,0x1F,0,0,1,0,8,0,'d','a','t','a',0x80,0x3E,0,0};
    for (int i = 0; i < 16000; ++i) w8.push_back(static_cast<uint8_t>(128 + 90 * std::sin(i * 0.3)));
    w8[4] = static_cast<uint8_t>((w8.size() - 8) & 0xFF); w8[5] = static_cast<uint8_t>((w8.size() - 8) >> 8);
    const std::string oito = save("oito.mp3", w8);
    c.Get("8", oito);
    RCHECK(wait([&] { return c.Get("8", oito).state == St::Ready; }) && c.Get("8", oito).duration_ms > 1900 && c.Get("8", oito).duration_ms < 2100,
           "Áudio: formato que só o Windows conhece também toca");
    {
        std::vector<float> dez(480000, 0.1f); // 10 segundos gravados
        std::vector<uint8_t> wav;
        RCHECK(EncodeVoiceNoteWav24k(dez.data(), dez.size(), wav) && VoiceNoteDurationFromSize("audio_20261215_101010.wav", wav.size()) == 10000 &&
                   VoiceNoteDurationFromSize("audio_x.wav", 90000000) == 0 && VoiceNoteDurationFromSize("musica.wav", wav.size()) == 0,
               "Áudio: duração pelo tamanho, antes de baixar");
    }
    {
        // Ogg com Opus, como o áudio do WhatsApp: 2 s de som, 312 amostras de folga no começo e pacotes que passam de uma
        // página para a outra
        std::vector<uint8_t> ogg;
        std::vector<uint8_t> carga, lacos;
        const auto pagina = [&](uint8_t tipo, uint64_t posicao) {
            ogg.insert(ogg.end(), {'O', 'g', 'g', 'S', 0, tipo});
            for (int i = 0; i < 8; ++i) ogg.push_back(static_cast<uint8_t>(posicao >> (8 * i)));
            ogg.insert(ogg.end(), {7, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, static_cast<uint8_t>(lacos.size())});
            ogg.insert(ogg.end(), lacos.begin(), lacos.end());
            ogg.insert(ogg.end(), carga.begin(), carga.end());
            carga.clear();
            lacos.clear();
        };
        const auto pacote = [&](const std::vector<uint8_t>& b) {
            for (size_t n = b.size();; n -= 255) {
                lacos.push_back(static_cast<uint8_t>(std::min<size_t>(n, 255)));
                if (n < 255) break;
            }
            carga.insert(carga.end(), b.begin(), b.end());
        };
        pacote({'O','p','u','s','H','e','a','d', 1, 1, 0x38, 0x01, 0x80, 0xBB, 0, 0, 0, 0, 0});
        pagina(2, 0);
        pacote({'O','p','u','s','T','a','g','s', 0, 0, 0, 0, 0, 0, 0, 0});
        pagina(0, 0);
        OpusCodec enc;
        enc.InitEncoder(1, 256000, true); // pacotes com mais de 255 bytes
        bool continua = false, grande = false;
        for (int q = 0; q < 101; ++q) {
            std::vector<float> som(960);
            for (int i = 0; i < 960; ++i) som[static_cast<size_t>(i)] = 0.5f * static_cast<float>(std::sin((q * 960 + i) * 0.0576) + 0.4 * std::sin((q * 960 + i) * 0.71));
            uint8_t b[1500];
            const int n = enc.Encode(som.data(), 960, b, sizeof(b));
            pacote(std::vector<uint8_t>(b, b + std::max(n, 0)));
            if (q % 10 == 5 && n > 255) { // fecha a página no meio deste pacote
                grande = true;
                const size_t inteiros = static_cast<size_t>(n / 255), resto = carga.size() - static_cast<size_t>(n) + inteiros * 255;
                const std::vector<uint8_t> sobra(carga.begin() + static_cast<std::ptrdiff_t>(resto), carga.end());
                const uint8_t ultimo = lacos.back();
                carga.resize(resto);
                lacos.pop_back();
                pagina(continua ? 1 : 0, static_cast<uint64_t>(q) * 960);
                continua = true;
                carga = sobra;
                lacos = {ultimo};
            }
        }
        pagina(continua ? 5 : 4, 96000 + 312);
        const std::string zap = save("PTT-20261215-WA0001.ogg", ogg);
        c.Get("o", zap);
        RCHECK(wait([&] { return c.Get("o", zap).state == St::Ready; }) && grande && c.Get("o", zap).duration_ms >= 1990 && c.Get("o", zap).duration_ms <= 2000,
               "Áudio: .ogg com Opus (WhatsApp) toca e tem a duração certa");
        bool caiu = false; // arquivo cortado ou estragado em qualquer ponto: não trava nem lê fora
        std::vector<float> pcm;
        std::string erro;
        for (size_t corte = 4; corte < ogg.size(); corte += ogg.size() / 40) {
            std::vector<uint8_t> meio(ogg.begin(), ogg.begin() + static_cast<std::ptrdiff_t>(corte));
            meio[corte / 2] ^= 0xFF;
            DecodeAudioFileToMono48k(save("meio.opus", meio), 10000, pcm, erro);
            caiu = caiu || pcm.size() > 48u * 2100u;
        }
        RCHECK(!caiu, "Áudio: .opus cortado ou estragado não passa do que existe");
    }
    RCHECK(IsChatMusicFilename("Forró do bom.MP3") && IsChatMusicFilename("a.m4a") && !IsChatMusicFilename("a.wav") && !IsChatMusicFilename("mp3"),
           "Áudio: reconhece música pelo nome");
    VoiceNoteCache::Playable p;
    c.RequestPlay("r", ruim, 0.0f);
    c.RequestPlay("a", bom, 0.5f);
    RCHECK(wait([&] { return c.TakePlayable(p); }) && p.ok && p.id == "a" && p.start == 0.5f && p.audio.pcm_48k_mono.size() >= 142000,
           "Áudio: clicou em dois, toca o último");
    RCHECK(!c.TakePlayable(p) && !c.WaitingPlay("a"), "Áudio: toca uma vez só");
    c.RequestPlay("r", ruim, 0.0f);
    RCHECK(wait([&] { return c.TakePlayable(p); }) && !p.ok, "Áudio: o que não abre avisa em vez de ficar mudo");
    c.RequestPlay("a", bom, 0.0f); // fechar com pedido na fila não trava nem cai
    fs::remove_all(dir, ec);
}

static void TestPastedDir() {
    namespace fs = std::filesystem;
    const fs::path dir = fs::temp_directory_path() / "gabcord_teste_colados";
    std::error_code ec;
    fs::remove_all(dir, ec);
    fs::create_directories(dir / "pasta", ec);
    for (const char* n : {"velho.png", "novo.png"}) std::ofstream(dir / n) << "x";
    fs::last_write_time(dir / "velho.png", fs::file_time_type::clock::now() - std::chrono::hours(24 * 8), ec);
    fs::last_write_time(dir / "pasta", fs::file_time_type::clock::now() - std::chrono::hours(24 * 30), ec);
    const size_t n = RemoveOldFiles(dir.string(), std::chrono::hours(24 * 7));
    RCHECK(n == 1 && !fs::exists(dir / "velho.png") && fs::exists(dir / "novo.png") && fs::exists(dir / "pasta"),
           "Colados: sai só o arquivo com mais de 7 dias");
    RCHECK(RemoveOldFiles((dir / "não existe").string(), std::chrono::hours(1)) == 0, "Colados: pasta que não existe não é erro");
    // Dois textos compridos colados no mesmo segundo: o nome era só data e hora, e o segundo trocava o conteúdo do
    // primeiro (que ainda estava na fila de envio)
    const std::string t1 = NewFileInDirUtf8(dir.string(), "texto_20261229_101500", ".txt");
    std::ofstream(PathFromUtf8(t1)) << "primeiro";
    const std::string t2 = NewFileInDirUtf8(dir.string(), "texto_20261229_101500", ".txt");
    std::ofstream(PathFromUtf8(t2)) << "segundo";
    const std::string t3 = NewFileInDirUtf8(dir.string(), "texto_20261229_101500", ".txt");
    std::string c1;
    std::getline(std::ifstream(PathFromUtf8(t1)), c1);
    RCHECK(t1 != t2 && t2 != t3 && t1 != t3 && c1 == "primeiro" && PathFromUtf8(t2).filename() == "texto_20261229_101500_2.txt",
           "Colados: dois textos no mesmo segundo viram dois arquivos (o segundo não apaga o primeiro)");
    fs::remove_all(dir, ec);
}

// ---------------------------------------------------------------------------
// Rodada 3 (29/12): recursos novos do app do PC
// ---------------------------------------------------------------------------

void TestReplyIsMention() {
    std::vector<ChatMessage> canal;
    ChatMessage minha;
    minha.id = 10; minha.author_account_id = 77; minha.author_id = 5; minha.author_name = "Gabriel";
    ChatMessage outra;
    outra.id = 11; outra.author_account_id = 88; outra.author_id = 6; outra.author_name = "Joan";
    canal.push_back(minha);
    canal.push_back(outra);
    ChatMessage resp;
    resp.author_account_id = 88; resp.author_name = "Joan";
    resp.reply_to_id = 10; resp.reply_author = "Gabriel";
    RCHECK(ReplyIsToSelf(canal, resp, 77, 5, "Gabriel"), "Resposta: responder a minha mensagem conta como menção");
    resp.reply_to_id = 11; resp.reply_author = "Joan"; resp.author_account_id = 99;
    RCHECK(!ReplyIsToSelf(canal, resp, 77, 5, "Gabriel"), "Resposta: resposta à mensagem de outro não avisa");
    ChatMessage eu_mesmo;
    eu_mesmo.author_account_id = 77; eu_mesmo.reply_to_id = 10; eu_mesmo.reply_author = "Gabriel";
    RCHECK(!ReplyIsToSelf(canal, eu_mesmo, 77, 5, "Gabriel"), "Resposta: responder a mim mesmo não avisa");
    ChatMessage antiga;
    antiga.author_account_id = 88; antiga.reply_to_id = 3; antiga.reply_author = "Gabriel";
    RCHECK(ReplyIsToSelf(canal, antiga, 77, 5, "Gabriel") && !ReplyIsToSelf(canal, antiga, 77, 5, "Outro"),
           "Resposta: mensagem antiga fora da memória vale pelo nome citado");
    ChatMessage comum;
    comum.author_account_id = 88;
    RCHECK(!ReplyIsToSelf(canal, comum, 77, 5, "Gabriel"), "Resposta: mensagem comum não é resposta");
    // Mesmo nome que o meu, mas a mensagem carregada é de outra conta: vale a conta, não o nome
    ChatMessage xara;
    xara.id = 12; xara.author_account_id = 55; xara.author_name = "Gabriel";
    canal.push_back(xara);
    ChatMessage r2;
    r2.author_account_id = 88; r2.reply_to_id = 12; r2.reply_author = "Gabriel";
    RCHECK(!ReplyIsToSelf(canal, r2, 77, 5, "Gabriel"), "Resposta: xará com outra conta não dispara para mim");
}

void TestSlashBotCommands() {
    // Todo comando que o GABBOT entende aparece no autocompletar (o servidor da VM já tinha estes, o app não sugeria)
    for (const char* c : {"/tocando", "/repetir", "/remover", "/limpar"}) {
        const auto f = FilterSlashCommands(c);
        RCHECK(!f.empty() && std::string(f[0].name) == c && ParseBotCommand(std::string(c) + " 1").cmd != BotCmd::None,
               (std::string("Comandos: ") + c + " aparece no autocompletar e o bot entende").c_str());
    }
    for (const auto& c : SlashCommands()) {
        const std::string n = c.name;
        if (n == "/enquete") continue;
        RCHECK(ParseBotCommand(n == "/play" || n == "/furar" ? n + " x" : n).cmd != BotCmd::None,
               (std::string("Comandos: ") + n + " sugerido é um comando de verdade do GABBOT").c_str());
    }
    // /furar e /embaralhar só aparecem quando o servidor anuncia que entende (o da VM 1.9.1 não entende)
    RCHECK(FilterSlashCommands("/fu").empty() && FilterSlashCommands("/emb").empty(),
           "Comandos: servidor antigo não sugere /furar nem /embaralhar");
    const auto fu = FilterSlashCommands("/fu", {kServerFeatureGabbot2});
    const auto em = FilterSlashCommands("/emb", {"outro", kServerFeatureGabbot2});
    RCHECK(fu.size() == 1 && std::string(fu[0].name) == "/furar" && em.size() == 1,
           "Comandos: servidor novo sugere /furar e /embaralhar");
    const auto pf = ParseBotCommand("/furar lofi");
    RCHECK(pf.cmd == BotCmd::PlayNext && pf.arg == "lofi" && pf.error.empty() && !ParseBotCommand("/furar").error.empty() &&
               ParseBotCommand("/embaralhar").cmd == BotCmd::Shuffle && ParseBotCommand("/shuffle").cmd == BotCmd::Shuffle,
           "Bot: /furar <música> e /embaralhar reconhecidos (sem música o /furar explica)");
    RCHECK(MusicBotHelpText().find("/furar") != std::string::npos && MusicBotHelpText().find("/embaralhar") != std::string::npos,
           "Bot: /ajuda lista /furar e /embaralhar");
}

// Dois apps de verdade num servidor local: recurso anunciado, resposta que avisa e "Marcar como lido"
void TestRev3ClienteServidor() {
    const auto until = [](auto pred, int ms) {
        for (int t = 0; t < ms && !pred(); t += 10) std::this_thread::sleep_for(std::chrono::milliseconds(10));
        return static_cast<bool>(pred());
    };
    const std::string st = (std::filesystem::temp_directory_path() /
                            ("gabcord-rev3-" + std::to_string(GetCurrentProcessId()) + ".json")).string();
    VeloxServer srv;
    srv.SetAllowGuestsForTesting(true);
    srv.SetSingleGuildMode(true);
    RCHECK(srv.Start(0, st, "Rodada 3", 0x5865F2, true), "Rodada 3: servidor de teste");
    ClientCore ana, beto;
    ana.Config().username = "AnaRev3";
    beto.Config().username = "BetoRev3";
    ana.ConnectAsync("127.0.0.1", srv.TcpPort(), "");
    beto.ConnectAsync("127.0.0.1", srv.TcpPort(), "");
    uint64_t gid = 0, cid = 0;
    const bool online = until([&] {
        for (auto* c : {&ana, &beto}) {
            const auto s = c->GetSnapshotPtr();
            if (s->conn_state != ConnectionState::Connected || s->guilds.empty()) return false;
            gid = s->guilds[0].id;
            for (const auto& ch : s->guilds[0].channels) if (ch.type == ChannelType::Text && cid == 0) cid = ch.id;
        }
        return cid != 0;
    }, 6000);
    RCHECK(online, "Rodada 3: dois apps conectados");
    RCHECK(ana.ServerHasFeature(kServerFeatureGabbot2) && !ana.ServerHasFeature("inventado"),
           "Rodada 3: o app guarda os recursos que o servidor anunciou");
    const auto find_msg = [&](ClientCore& c, const std::string& text) -> uint64_t {
        for (const auto& m : c.GetChannelMessagesPtr(cid)->messages) if (m.content == text) return m.id;
        return 0;
    };
    beto.SendChatMessage(gid, cid, "bora de cs?");
    uint64_t beto_msg = 0;
    RCHECK(until([&] { return (beto_msg = find_msg(ana, "bora de cs?")) != 0; }, 4000), "Rodada 3: mensagem do Beto chega");
    ana.SendChatMessage(gid, cid, "bora sim", beto_msg);
    RCHECK(until([&] { return beto.MentionCount(cid) == 1 && beto.HasUnread(cid); }, 4000),
           "Rodada 3: responder a mensagem do Beto acende o selo de menção dele");
    RCHECK(ana.MentionCount(cid) == 0, "Rodada 3: quem respondeu não recebe selo");
    ana.SendChatMessage(gid, cid, "vou pegar água");
    uint64_t last = 0;
    RCHECK(until([&] { return (last = find_msg(beto, "vou pegar água")) != 0; }, 4000) && beto.MentionCount(cid) == 1,
           "Rodada 3: mensagem comum não conta como menção");
    RCHECK(beto.MarkChannelsRead({cid, 999999}) == 1 && !beto.HasUnread(cid) && beto.MentionCount(cid) == 0 &&
               beto.LastReadId(cid) == last,
           "Rodada 3: Marcar como lido apaga a bolinha e o selo e guarda a última como lida");
    RCHECK(beto.MarkChannelsRead({cid}) == 0, "Rodada 3: marcar de novo não conta nada");

    // Som de entrada de verdade: entrar no canal de voz toca o som escolhido (o soundboard entra em espera de 2,5 s)
    uint64_t vch = 0;
    for (const auto& ch : ana.GetSnapshotPtr()->guilds[0].channels) if (ch.type == ChannelType::Voice && vch == 0) vch = ch.id;
    ana.Config().audio.master_output_volume = 0.0f;
    ana.UpdateExtras([](ExtrasConfig& x) {
        x.join_sound_key = BuiltinSounds()[0].id;
        x.join_sound_label = BuiltinSounds()[0].name;
        x.join_sound_guild = 0;
    }, false);
    ana.JoinVoiceChannel(gid, vch);
    const bool entrou = until([&] {
        ana.TickUi();
        return ana.Audio().SoundboardCooldownRemainingMs() > 0;
    }, 6000);
    RCHECK(entrou || !ana.Audio().IsCallActive(), "Rodada 3: entrar na call toca o som de entrada escolhido");
    if (!ana.Audio().IsCallActive()) std::printf("    (sem aparelho de áudio neste PC: som de entrada não conferido)\n");
    ana.LeaveVoiceChannel();
    ana.UpdateExtras([](ExtrasConfig& x) { x.join_sound_key.clear(); x.join_sound_label.clear(); }, false);
    ana.Shutdown();
    beto.Shutdown();
    srv.Stop();
    std::error_code ec;
    std::filesystem::remove(st, ec);
    std::filesystem::remove(st + ".accounts.json", ec);
    std::filesystem::remove(st + ".bak", ec);
}

void TestYoutubeNoChat() {
    RCHECK(FirstYoutubeLinkIn("ouve essa https://youtu.be/exemploId01 kkk") == "https://youtu.be/exemploId01",
           "GABBOT no chat: acha o link do youtu.be no meio do texto");
    RCHECK(FirstYoutubeLinkIn("site https://exemplo.com e https://www.youtube.com/watch?v=abc123.") ==
               "https://www.youtube.com/watch?v=abc123",
           "GABBOT no chat: pula o link de outro site e tira o ponto final");
    RCHECK(FirstYoutubeLinkIn("https://youtube.com.golpe.ru/watch?v=x").empty() && FirstYoutubeLinkIn("sem link").empty() &&
               FirstYoutubeLinkIn("http://user@youtube.com/watch?v=x").empty(),
           "GABBOT no chat: site que só imita o YouTube não vira opção de tocar");
}

void TestMaisJogos() {
    const auto& g = DefaultGameList();
    RCHECK(DetectGameFromProcesses({"explorer.exe", "FiveM.exe", "FiveM_b3258_GTAProcess.exe"}, g) == "FiveM",
           "Jogo: FiveM aparece como FiveM, não como GTA V");
    RCHECK(DetectGameFromProcesses({"ForzaHorizon5.exe"}, g) == "Forza Horizon 5" &&
               DetectGameFromProcesses({"RobloxPlayerBeta.exe"}, g) == "Roblox" &&
               DetectGameFromProcesses({"cod.exe"}, g) == "Call of Duty",
           "Jogo: Forza, Roblox e Call of Duty reconhecidos");
    bool minusculo = true, unico = true;
    std::vector<std::string> vistos;
    for (const auto& d : g) {
        const std::string e = d.exe_lower;
        for (char ch : e) if (ch >= 'A' && ch <= 'Z') minusculo = false;
        if (std::find(vistos.begin(), vistos.end(), e) != vistos.end()) unico = false;
        vistos.push_back(e);
    }
    RCHECK(minusculo && unico && g.size() >= 35, "Jogo: lista com 35+ jogos, nomes em minúsculas e sem repetir");
}

void TestJoinSound() {
    JoinSoundState st;
    RCHECK(!JoinSoundTick(st, 0, 1000, true), "Som de entrada: fora da call não toca");
    RCHECK(!JoinSoundTick(st, 7, 2000, true) && !JoinSoundTick(st, 7, 3100, true),
           "Som de entrada: espera ~1,2 s depois de entrar (a voz ficar pronta)");
    RCHECK(JoinSoundTick(st, 7, 3250, true) && !JoinSoundTick(st, 7, 3600, true), "Som de entrada: toca uma vez só");
    // Caiu e voltou para o mesmo canal em menos de 1 min: reconexão não toca de novo
    JoinSoundTick(st, 0, 20000, true);
    JoinSoundTick(st, 7, 21000, true);
    RCHECK(!JoinSoundTick(st, 7, 23000, true), "Som de entrada: voltar da queda para o mesmo canal não repete");
    JoinSoundTick(st, 9, 30000, true);
    RCHECK(JoinSoundTick(st, 9, 31300, true), "Som de entrada: trocar de canal toca de novo");
    // Mutado (voz não pronta) por mais de 8 s: desiste em vez de tocar quando desmutar muito depois
    JoinSoundState m;
    JoinSoundTick(m, 5, 0, false);
    bool tocou = false;
    for (uint32_t t = 0; t <= 9000; t += 100) tocou |= JoinSoundTick(m, 5, t, false);
    RCHECK(!tocou && !JoinSoundTick(m, 5, 9500, true), "Som de entrada: entrou mutado e desmutou bem depois, não toca");
    JoinSoundState r;
    JoinSoundTick(r, 5, 0, false);
    RCHECK(!JoinSoundTick(r, 5, 1300, false) && JoinSoundTick(r, 5, 1700, true),
           "Som de entrada: voz que demora um pouco a ficar pronta ainda toca");

    const std::string path = "velox_test_entrada.json";
    ExtrasConfig e;
    e.join_sound_key = "builtin:airhorn";
    e.join_sound_label = "Buzina";
    e.join_sound_guild = 0;
    ExtrasConfig l;
    RCHECK(e.Save(path) && l.Load(path) && l.join_sound_key == "builtin:airhorn" && l.join_sound_label == "Buzina",
           "Som de entrada: escolha fica salva no recursos.json");
    std::remove(path.c_str());
}

void TestBotTempo() {
    PeerInfo b;
    b.np_active = true;
    b.np_title = "lofi";
    b.np_pos_s = 30;
    b.np_dur_s = 200;
    nlohmann::json j = b;
    PeerInfo r = j.get<PeerInfo>();
    RCHECK(j["np"].value("dur", 0) == 200 && r.np_dur_s == 200 && r.np_pos_s == 30 && r.np_rx_ms != 0,
           "GABBOT tempo: posição e duração vão e voltam no peer do bot");
    PeerInfo velho; // servidor 1.9.1: sem "pos" e "dur"
    velho.np_active = true;
    nlohmann::json jv = velho;
    RCHECK(!jv["np"].contains("dur") && jv.get<PeerInfo>().np_dur_s == 0, "GABBOT tempo: servidor antigo não manda e o card fica sem barra");
    nlohmann::json lixo = j;
    lixo["np"]["pos"] = 999999;
    lixo["np"]["dur"] = "x";
    RCHECK(lixo.get<PeerInfo>().np_dur_s == 0 && lixo.get<PeerInfo>().np_pos_s == 0, "GABBOT tempo: valor estranho é ignorado");
    r.np_rx_ms = 1000;
    RCHECK(BotCardPosition(r, 1000) == 30 && BotCardPosition(r, 11500) == 40 && BotCardPosition(r, 1000 + 999000) == 200,
           "GABBOT tempo: o app conta o tempo sozinho e para no fim da música");
    r.np_paused = true;
    RCHECK(BotCardPosition(r, 61000) == 30, "GABBOT tempo: pausado não anda");
}

void RunRev3Recursos() {
    TestBotTempo();
    TestJoinSound();
    TestMaisJogos();
    TestYoutubeNoChat();
    TestRev3ClienteServidor();
    TestReplyIsMention();
    TestSlashBotCommands();
}

int RunRecursosTests() {
    std::printf("\n=== Recursos extras: menções, enquete, spoiler, jogo, CS2, notificações e preferências ===\n");
    g_rec_failures = 0;
    TestNames();
    TestFriendList();
    TestVoiceNotes();
    TestPastedDir();
    TestMentions();
    TestPollParser();
    TestSpoilers();
    TestEllipsize();
    TestTypingText();
    TestPollQuickCheck();
    TestMentionToken();
    TestInsertAtCursor();
    TestChatRowsSearch();
    TestChatRowsFacts();
    TestChatPreviewCache();
    TestChatTextSelection();
    TestEmojiNames();
    TestPhotoOrientation();
    TestPreviewWorker();
    TestClipboard();
    TestAttachments();
    TestUnconfirmedMessages();
    TestImageToDib();
    TestFullDate();
    TestWrapSelection();
    TestChatTextParse();
    TestChatTextLayout();
    TestWrapText();
    TestWrappedInput();
    TestChatRowsHeights();
    TestMissingMessage();
    TestChatLinks();
    TestEmojiAndActivity();
    TestGameDetection();
    TestCs2Gsi();
    TestSlashAndNotify();
    TestExtrasConfig();
    TestEmojiAtlasGrowth();
    RunRev3Recursos();
    return g_rec_failures;
}
