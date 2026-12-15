#pragma once

// Texto das mensagens do chat: entende a formatação e decide onde fica cada pedaço na tela.
// É calculado uma vez por mensagem (e de novo só se a largura ou a fonte mudar); desenhar vira percorrer uma lista.
// Sem ImGui: quem usa diz quanto cada trecho mede, então dá para testar.

#include <cstdint>
#include <functional>
#include <string>
#include <vector>

namespace velox {

enum ChatStyle : uint16_t {
    kChatBold = 1,        // **negrito**
    kChatItalic = 2,      // *itálico*
    kChatStrike = 4,      // ~~riscado~~
    kChatCode = 8,        // `código`
    kChatCodeBlock = 16,  // ```bloco de código```
    kChatMention = 32,    // @nome
    kChatLink = 64,
    kChatSpoiler = 128,   // ||spoiler||
    kChatQuote = 256,     // > citação
};

enum class ChatSegType : uint8_t { Text, NewLine, Quote, CodeBlock };

struct ChatSeg {
    ChatSegType type = ChatSegType::Text;
    uint16_t style = 0;
    uint32_t begin = 0, end = 0; // pedaço do texto, já sem os marcadores
    int link = -1;               // índice do link na ordem em que aparece
};

// Separa o texto em trechos com estilo. Marcador sem par fica como foi digitado.
std::vector<ChatSeg> ParseChatText(const std::string& text);

struct ChatRun {
    uint32_t begin = 0, end = 0;
    float x = 0.0f, y = 0.0f, w = 0.0f; // relativo ao canto do texto; y é o topo da linha
    uint16_t style = 0;
    int link = -1;
};

struct ChatBox {
    float x0 = 0.0f, y0 = 0.0f, x1 = 0.0f, y1 = 0.0f;
    bool code = false; // fundo do bloco de código (senão é a barra da citação)
};

// Largura do trecho [b, e) naquele estilo
using ChatMeasure = std::function<float(uint16_t style, const char* b, const char* e)>;

struct ChatTextLayout {
    std::string text; // sem modificadores de emoji nem \r; os trechos apontam para cá
    std::vector<ChatRun> runs;
    std::vector<ChatBox> boxes;
    std::vector<std::string> links;
    float height = 0.0f;
    float width = -1.0f, font_size = 0.0f; // para que largura e fonte foi feito
};

struct ChatTextMetrics {
    float width = 0.0f;
    float font_size = 0.0f;
    float line_h = 0.0f;
    float pill_pad = 0.0f;   // folga dos lados de @menção e `código`
    float quote_indent = 0.0f;
    float block_pad = 0.0f;  // folga em volta do bloco de código
};

ChatTextLayout LayoutChatText(const std::string& content, const ChatTextMetrics& m, const ChatMeasure& measure);

// Seleção com o mouse: posição em `text` mais perto do ponto (relativo ao canto do texto)
size_t ChatTextHit(const ChatTextLayout& l, float x, float y, const ChatMeasure& measure);
// O que está entre as posições a e b, como aparece na tela: sem os marcadores de formatação e sem o spoiler fechado
std::string ChatTextBetween(const ChatTextLayout& l, size_t a, size_t b, bool spoilers_open);

} // namespace velox
