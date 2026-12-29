#pragma once

#include <d3d11.h>
#include <dxgi1_2.h>

#include <cstdint>
#include <string>
#include <vector>

namespace velox {

struct MonitorInfo {
    int index = 0;
    int adapter_index = 0;
    int output_index = 0;
    std::string name;
    uint32_t width = 0;
    uint32_t height = 0;
    int refresh_hz = 60;
};

class ScreenCapture {
public:
    ScreenCapture() = default;
    ~ScreenCapture();

    ScreenCapture(const ScreenCapture&) = delete;
    ScreenCapture& operator=(const ScreenCapture&) = delete;

    static std::vector<MonitorInfo> EnumerateMonitors();

    // Só os testes ligam: no lugar da tela, uma imagem 1080p que muda a cada quadro (desenhada na placa, sem custo
    // de CPU), para medir a transmissão sem depender do que está aberto no PC
    static void UseSyntheticSourceForTests(bool on);

    bool Init(int monitor_index);
    void Shutdown();

    // Captura o quadro mais recente numa textura BGRA interna da GPU.
    // Retorna true se out_tex é válida (seja recém-atualizada ou a do cache no timeout).
    // out_new_frame é true se o desktop de fato mudou desde a última chamada.
    bool AcquireFrame(ID3D11Texture2D** out_tex, uint32_t timeout_ms, bool& out_new_frame);

    ID3D11Device* Device() const { return device_; }
    ID3D11DeviceContext* Context() const { return context_; }
    uint32_t Width() const { return width_; }
    uint32_t Height() const { return height_; }
    int MonitorIndex() const { return monitor_index_; }
    const std::string& LastError() const { return last_error_; }
    // A placa de vídeo foi reiniciada (driver atualizado, travou e voltou) ou o monitor sumiu: a captura não volta
    // sozinha, quem usa precisa fechar e abrir de novo (Shutdown + Init), junto com o que usa o mesmo dispositivo
    bool NeedsReopen() const { return needs_reopen_; }
    // Teste: a próxima captura (de qualquer instância) age como se a placa de vídeo tivesse sido removida
    static void SimulateDeviceLostForTesting();

private:
    bool InitDuplicationOnly();
    void ReleaseDuplication();
    bool CreateCachedTexture(DXGI_FORMAT format);
    // Desenha o cursor do mouse por cima do quadro (a duplicação do DXGI entrega a tela sem ele)
    void DrawCursorOverlay();
    bool InitSynthetic();
    bool AcquireSynthetic(ID3D11Texture2D** out_tex, bool& out_new_frame);

    int monitor_index_ = 0;
    int adapter_index_ = 0;
    int output_index_ = 0;
    uint32_t width_ = 0;
    uint32_t height_ = 0;
    int origin_x_ = 0; // canto do monitor na área de trabalho virtual (para posicionar o cursor)
    int origin_y_ = 0;
    bool gdi_ok_ = false; // textura aceita GDI (BGRA 8 bits): dá para desenhar o cursor

    ID3D11Device* device_ = nullptr;
    ID3D11DeviceContext* context_ = nullptr;
    IDXGIOutputDuplication* dupl_ = nullptr;
    ID3D11Texture2D* cached_tex_ = nullptr;
    bool has_cached_frame_ = false;
    bool needs_reopen_ = false;
    uint32_t last_dupl_retry_ms_ = 0; // última tentativa de recriar a duplicação (tela do UAC, bloqueio, troca de modo)
    std::string last_error_;
    ID3D11Texture2D* synth_src_[4] = {};
    uint32_t synth_frame_ = 0;
};

} // namespace velox
