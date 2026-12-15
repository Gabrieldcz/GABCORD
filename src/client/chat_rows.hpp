#pragma once

// O que o feed do chat precisa saber de cada mensagem, calculado uma vez só e guardado entre quadros
// (antes tudo era refeito a cada quadro, para todas as mensagens do canal). Sem ImGui: dá para testar.

#include "common/types.hpp"

#include <cstdint>
#include <string>
#include <vector>

namespace velox {

struct ChatRow {
    uint64_t id = 0;
    bool match = true;        // passa no filtro da busca aberta
    bool search_ready = false;
    std::string search_text;  // autor, texto e nomes de arquivo sem acento e em minúsculas (só quando há busca)
};

class ChatRows {
public:
    // Acompanha a lista de mensagens do canal. stamp muda a cada lista nova (igual = nada a fazer).
    // As mensagens que não mudaram ficam com o que já estava calculado. Devolve true se refez.
    bool Sync(const std::vector<ChatMessage>& msgs, uint64_t channel_id, const void* stamp);
    // Filtro já sem acento e em minúsculas ("" = sem busca). Só refaz se o filtro ou a lista mudou.
    void ApplyFilter(const std::vector<ChatMessage>& msgs, const std::string& folded_filter);

    ChatRow& operator[](size_t i) { return rows_[i]; }
    const ChatRow& operator[](size_t i) const { return rows_[i]; }
    size_t size() const { return rows_.size(); }
    int matches() const { return matches_; }

private:
    std::vector<ChatRow> rows_;
    std::vector<uint64_t> sigs_; // resumo do que aparece em cada mensagem (para saber o que mudou)
    uint64_t channel_id_ = 0;
    const void* stamp_ = nullptr;
    std::string filter_;
    bool filter_dirty_ = true;
    int matches_ = 0;
};

// Resumo de tudo o que muda o desenho de uma mensagem (texto, reações, anexos, fixada, editada...)
uint64_t ChatMessageSignature(const ChatMessage& m);

} // namespace velox
