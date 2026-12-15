#pragma once

// Campo de texto de várias linhas que quebra a linha sozinho ao chegar na borda, como o do Discord.
// O InputText desta versão do ImGui só quebra onde há Enter: uma mensagem comprida sumia para a direita.
// Aqui o InputText continua cuidando da edição (digitar, desfazer, copiar e colar, IME) com o texto invisível,
// e este arquivo cuida de quebrar, desenhar, rolar, clicar e andar com as setas.

#include <imgui.h>

#include <cstddef>
#include <functional>
#include <string>
#include <vector>

namespace velox {

struct WrapLine {
    size_t begin = 0;
    size_t end = 0; // com o espaço (ou o Enter) que fechou a linha
};

using CharAdvance = std::function<float(unsigned int codepoint)>;

// Quebra em linhas de até width, de preferência nos espaços. Sempre devolve pelo menos uma linha.
std::vector<WrapLine> WrapText(const std::string& text, float width, const CharAdvance& adv);
// Linha em que o cursor aparece (na quebra automática ele aparece no começo da linha de baixo)
size_t WrapLineAt(const std::string& text, const std::vector<WrapLine>& lines, size_t index);
// Distância do começo da linha até o cursor
float WrapXAt(const std::string& text, const WrapLine& line, size_t index, const CharAdvance& adv);
// Posição do texto mais perto de x naquela linha
size_t WrapHit(const std::string& text, const WrapLine& line, float x, const CharAdvance& adv);

struct WrappedInputState {
    // O que quem usa o campo pode ler ou pedir
    int cursor = 0;             // onde o cursor está (bytes); vale também com o campo sem foco
    int set_cursor = -1;        // posição pedida para quando o campo tiver o foco (-1 = nenhuma)
    int set_sel_from = -1;      // com set_cursor: seleciona daqui até ele
    bool active = false;        // o campo estava com o foco neste quadro
    bool escaped = false;       // Esc neste quadro (o texto continua no campo)
    std::function<void(ImGuiInputTextCallbackData*)> on_tab;
    bool format_keys = false;   // Ctrl+B, Ctrl+I, Ctrl+E e Ctrl+Shift+X formatam a seleção, como no Discord
    // Lista aberta por cima do campo (@menção, /comando): as setas e o Enter são dela
    int list_count = 0;
    int list_sel = 0;
    bool list_moved = false;    // andou na lista com as setas

    // Interno
    int sel_start = 0, sel_end = 0;
    float scroll_y = 0.0f;
    float keep_x = -1.0f;       // coluna mantida ao subir e descer
    bool dragging = false;
    int drag_anchor = 0;
    bool hold_selection = false; // clique duplo ou triplo: a seleção fica enquanto o botão estiver apertado
    float blink = 0.0f;
    std::string laid_text;      // texto, largura e fonte das linhas guardadas
    float laid_w = -1.0f, laid_font = -1.0f;
    std::vector<WrapLine> lines;
    ImVec2 text_pos{0.0f, 0.0f};
    ImVec2 frame_min{0.0f, 0.0f}, frame_max{0.0f, 0.0f};
};

// Quantas linhas o texto ocupa nessa largura de campo (para reservar a altura antes de desenhar)
int WrappedInputLines(WrappedInputState& st, const char* text, float field_width, float pad_x);

// Desenha o campo. Enter envia (devolve true), Shift+Enter quebra a linha. A altura acompanha o texto até max_lines;
// depois disso rola por dentro.
bool InputTextWrapped(const char* id, char* buf, size_t buf_size, float width, int max_lines, ImVec2 pad, WrappedInputState& st);

} // namespace velox
