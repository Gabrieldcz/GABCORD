#pragma once

// Quantos quadros podem esperar a vez de ser decodificados (tela e câmera de quem assiste).
// Em dia, 3: passou disso, a decodificação atrasou, e o melhor é limpar a fila e pedir um quadro-chave. Mas o próprio
// quadro-chave não pode sair da fila: com um jogo ocupando a CPU, a thread leva mais de 3 quadros para ter a vez e para
// abrir o decodificador, e a imagem só aparecia no próximo quadro-chave, que podia ser jogado fora do mesmo jeito.
// Então, do quadro-chave até a fila esvaziar, cabe mais.

#include <cstddef>

namespace velox {

class DecodeBacklog {
public:
    void OnKeyframe() { catching_up_ = true; }
    // Cabe mais um quadro comum, com `waiting` já na fila?
    bool Full(size_t waiting) const { return waiting >= (catching_up_ ? 30u : 3u); }
    // A thread pegou um quadro (ou vários) e deixou `left` para depois
    void OnTaken(bool had_keyframe, size_t left) {
        if (!had_keyframe && left == 0) catching_up_ = false;
    }

private:
    bool catching_up_ = false;
};

} // namespace velox
