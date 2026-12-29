#pragma once

// Abrir a tela, o encoder ou o decoder com todos os núcleos ocupados às vezes levava de 2 a 12 s. Medido com as threads
// do processo fotografadas a cada 20 ms: ao criar o dispositivo D3D, o driver de vídeo (nvwgf2umx.dll na NVIDIA) cria
// threads em prioridade ociosa, e a abertura espera por elas. Com a CPU cheia elas ficam prontas e sem rodar até o
// Windows dar o empurrão de quem passa fome (~3 a 4 s), às vezes mais de uma vez.
//
// Enquanto algum DriverThreadRescue existir (e 0,3 s depois), uma thread guardiã olha as threads do próprio processo a
// cada 15 ms e sobe por um instante as que estão em prioridade ociosa e prontas sem CPU. Assim que uma delas roda, volta
// para a prioridade que tinha (trabalho comprido do driver não passa a disputar o núcleo com o jogo). Fora das aberturas
// a guardiã dorme sem acordar.

namespace velox {

class DriverThreadRescue {
public:
    DriverThreadRescue();
    ~DriverThreadRescue();
    DriverThreadRescue(const DriverThreadRescue&) = delete;
    DriverThreadRescue& operator=(const DriverThreadRescue&) = delete;

    // Cria a thread guardiã já (com a CPU folgada): criar thread na hora do aperto também espera a vez
    static void Prepare();
    // Quantas threads já foram socorridas neste processo (para os testes)
    static unsigned RescuedCount();
};

} // namespace velox
