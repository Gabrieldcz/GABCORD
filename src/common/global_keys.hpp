#pragma once
// Teclas globais (atalhos e push-to-talk) lidas por Raw Input.
//
// Por que Raw Input: antes os atalhos eram lidos com GetAsyncKeyState a cada TickUi. Com o app na
// bandeja o TickUi roda a cada 45/150 ms, então um toque rápido podia cair entre duas leituras e
// sumir; e o push-to-talk fazia uma chamada ao sistema a cada quadro de áudio. Com Raw Input
// (RIDEV_INPUTSINK) o Windows entrega cada tecla mesmo com outro app em foco (jogo), e aqui só se guarda o
// estado e conta os toques: nenhum toque se perde e ler o estado é um load atômico.
//
// As teclas chegam numa thread própria, de prioridade máxima e trabalho de microssegundos. Quando chegavam na
// janela, um jogo em prioridade alta ocupando a CPU atrasava a interface, e com ela o mudo e o push-to-talk.
//
// Botões do mouse (VK_LBUTTON..VK_XBUTTON2) continuam por GetAsyncKeyState: registrar o mouse em
// Raw Input faria a janela receber uma mensagem a cada movimento (1000/s num mouse gamer).
//
// ---------------------------------------------------------------------------------------------
// Como acrescentar um atalho global novo (ex.: "ligar/desligar câmera"):
//   1. Em ClientConfig (src/client/client_config.hpp/.cpp) crie o campo do código da tecla, por
//      exemplo `int hotkey_camera_vk = 0;`, e leia/grave no JSON como os outros hotkey_*_vk.
//   2. Em ClientCore::TickUi (src/client/client_core.cpp), copie o valor para uma variável junto
//      com hk_mute/hk_deafen/hk_leave e acrescente uma linha na tabela `table[]`:
//      {hk_camera, &ClientCore::HotkeyToggleCamera}  (a ação é um método sem argumentos;
//      declare-o em client_core.hpp ao lado de HotkeyToggleMute).
//      A tabela é lida com global_keys::ConsumePress, que conta toques mesmo rápidos.
//   3. Na tela de Configurações (app_ui.cpp), copie o bloco de captura de tecla de um atalho
//      existente (o capturador usa o mesmo código de tecla virtual VK_*).
// Nada mais: o registro do Raw Input já recebe todas as teclas do teclado.
// ---------------------------------------------------------------------------------------------
#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#endif

namespace velox::global_keys {

#ifdef _WIN32
// Liga a thread das teclas. Quem chama é a thread da interface: quando uma tecla com consumidor é apertada, ela
// ganha prioridade máxima e a janela recebe wake_msg; depois de atender, chame HotkeyHandled.
bool Start(HWND wake_hwnd, UINT wake_msg);
void Stop();
void HotkeyHandled();
#endif

// Raw Input ligado (com janela). Sem ele (testes, sem janela) tudo cai no GetAsyncKeyState.
bool IsActive();
// A tecla está apertada agora? VK_SHIFT/VK_CONTROL/VK_MENU valem para o lado esquerdo ou direito.
bool IsDown(int vk);
// Houve toque (tecla descendo) desde a última chamada para esta tecla? Cada tecla tem um só consumidor.
bool ConsumePress(int vk);
// Tecla marcada apertada mas o sistema diz que está solta (perdeu a soltura): corrige. Barato.
void RevalidateStuckKeys();
// Só para testes: simula o pacote de tecla do Raw Input (vk, apertada/solta) e liga o modo Raw Input sem janela.
void InjectForTest(int vk, bool down);
void SetActiveForTest(bool active);
#ifdef _WIN32
void SetWakeForTest(HWND wake_hwnd, UINT wake_msg); // como o Start, sem a thread das teclas
#endif

} // namespace velox::global_keys
