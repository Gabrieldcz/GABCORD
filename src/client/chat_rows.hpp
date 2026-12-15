#pragma once

// O que o feed do chat precisa saber de cada mensagem, calculado uma vez só e guardado entre quadros
// (antes tudo era refeito a cada quadro, para todas as mensagens do canal). Sem ImGui: dá para testar.

#include "client/chat_text.hpp"
#include "common/types.hpp"

#include <cstdint>
#include <memory>
#include <string>
#include <vector>

namespace velox {

struct ChatRow {
    uint64_t id = 0;
    uint64_t author_key = 0;  // conta de quem mandou (ou o peer, se não tem conta): junta mensagens seguidas
    int64_t day_key = 0;      // dia local AAAAMMDD, para o separador de data
    bool is_poll = false;
    bool has_spoiler = false;
    bool mentions_self = false;
    std::vector<std::string> links;        // até 3 links clicáveis do texto
    std::vector<std::string> links_masked; // os que aparecem com o spoiler ainda fechado
    std::shared_ptr<const ChatTextLayout> text; // texto já formatado e quebrado em linhas (só depois de aparecer)
    float height = -1.0f;     // altura no feed, medida quando foi desenhada (-1 = ainda não medida)
    float old_height = -1.0f; // altura antes de a mensagem mudar (para não mexer no que está sendo lido)
    bool height_grouped = false; // a altura vale para a mensagem com (false) ou sem (true) avatar e nome em cima
    bool match = true;        // passa no filtro da busca aberta
    bool search_ready = false;
    std::string search_text;  // autor, texto e nomes de arquivo sem acento e em minúsculas (só quando há busca)
};

// Busca do canal. Todas as palavras têm que aparecer (em qualquer ordem); "entre aspas" procura a frase inteira;
// de:nome filtra quem mandou; tem:foto, tem:arquivo, tem:audio, tem:link e tem:enquete filtram o tipo.
struct ChatSearch {
    std::vector<std::string> words; // sem acento e em minúsculas
    std::string from;
    enum Has : uint8_t { kPhoto = 1, kFile = 2, kAudio = 4, kLink = 8, kPoll = 16 };
    uint8_t has = 0;
    bool empty() const { return words.empty() && from.empty() && has == 0; }
};
ChatSearch ParseChatSearch(const std::string& folded);

class ChatRows {
public:
    // Acompanha a lista de mensagens do canal. stamp muda a cada lista nova (igual = nada a fazer).
    // As mensagens que não mudaram ficam com o que já estava calculado. Devolve true se refez.
    bool Sync(const std::vector<ChatMessage>& msgs, uint64_t channel_id, const void* stamp);
    // Filtro já sem acento e em minúsculas ("" = sem busca). Só refaz se o filtro ou a lista mudou.
    void ApplyFilter(const std::vector<ChatMessage>& msgs, const std::string& folded_filter);

    // Nomes de quem usa o app, em minúsculas, para destacar as mensagens que o mencionam
    void SetSelfNames(const std::vector<ChatMessage>& msgs, const std::string& handle, const std::string& username);

    // Largura do feed, fonte ou escala mudou: as alturas guardadas não valem mais
    void SetLayoutKey(float width, float font_size);

    ChatRow& operator[](size_t i) { return rows_[i]; }
    const ChatRow& operator[](size_t i) const { return rows_[i]; }
    size_t size() const { return rows_.size(); }
    int matches() const { return matches_; }
    const ChatSearch& search() const { return search_; }

private:
    std::vector<ChatRow> rows_;
    std::vector<uint64_t> sigs_; // resumo do que aparece em cada mensagem (para saber o que mudou)
    uint64_t channel_id_ = 0;
    const void* stamp_ = nullptr;
    std::string filter_;
    ChatSearch search_;
    bool filter_dirty_ = true;
    float layout_w_ = 0.0f, layout_font_ = 0.0f;
    std::string self_handle_, self_username_;
    int matches_ = 0;
};

// A mensagem pode ser pulada (só ocupa o lugar) porque está fora da parte visível do feed, com folga?
bool CanSkipChatRow(const ChatRow& r, bool grouped, float y, float view_top, float view_bottom, float margin);

// Dia local de um horário (AAAAMMDD)
int64_t LocalDayKey(int64_t epoch_ms);

// Resumo de tudo o que muda o desenho de uma mensagem (texto, reações, anexos, fixada, editada...)
uint64_t ChatMessageSignature(const ChatMessage& m);

} // namespace velox
