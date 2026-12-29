#pragma once

#include <d3d11.h>
#include <dxgi.h>
#include <cstdint>
#include <string>
#include <vector>

namespace velox {

// Processador de vídeo na GPU do lado de quem envia: escala a textura BGRA do desktop -> resolução de destino NV12 numa passada só na GPU
class GpuVideoProcessor {
public:
    GpuVideoProcessor() = default;
    ~GpuVideoProcessor();

    GpuVideoProcessor(const GpuVideoProcessor&) = delete;
    GpuVideoProcessor& operator=(const GpuVideoProcessor&) = delete;

    bool Init(ID3D11Device* device, ID3D11DeviceContext* ctx,
              uint32_t src_w, uint32_t src_h, uint32_t dst_w, uint32_t dst_h);
    void Shutdown();

    // Converte e escala src_bgra numa textura NV12 interna da GPU, tirada de um pequeno ring buffer.
    ID3D11Texture2D* ProcessBgraToNv12(ID3D11Texture2D* src_bgra);

    // Helper opcional de leitura de volta para a CPU (usado só ao cair para o encoder de software)
    bool ReadbackNv12ToCpu(ID3D11Texture2D* nv12_tex, std::vector<uint8_t>& out_nv12, uint32_t& out_stride);

    uint32_t DstWidth() const { return dst_w_; }
    uint32_t DstHeight() const { return dst_h_; }
    const std::string& LastError() const { return last_error_; }

private:
    static constexpr size_t kRingSize = 4;

    ID3D11Device* device_ = nullptr;       // não é dono
    ID3D11DeviceContext* ctx_ = nullptr;   // não é dono
    ID3D11VideoDevice* video_dev_ = nullptr;
    ID3D11VideoContext* video_ctx_ = nullptr;
    ID3D11VideoProcessorEnumerator* vp_enum_ = nullptr;
    ID3D11VideoProcessor* vp_ = nullptr;

    ID3D11Texture2D* nv12_ring_[kRingSize]{};
    ID3D11VideoProcessorOutputView* out_views_[kRingSize]{};
    ID3D11Texture2D* cached_in_src_ = nullptr; // Com AddRef enquanto cached_in_view_ está ativo
    ID3D11VideoProcessorInputView* cached_in_view_ = nullptr;
    ID3D11Texture2D* staging_nv12_ = nullptr;
    size_t ring_idx_ = 0;

    uint32_t src_w_ = 0, src_h_ = 0;
    uint32_t dst_w_ = 0, dst_h_ = 0;
    std::string last_error_;
};

// Quando desistir do quadro direto da placa. Um quadro que ficou na fila de um anel que o decodificador acabou de
// refazer (placa reiniciada, troca de codec ou de tamanho) não abre mais: isso é uma falha só, e o próximo quadro já
// vem do anel novo. Só falhas seguidas querem dizer que esta placa não lê o anel; aí os quadros vêm pela CPU
struct SharedFrameFailures {
    static constexpr int kGiveUpAfter = 3;
    int seguidas = 0;
    // true = desista (passe a pedir os quadros pela CPU)
    bool OnResult(bool ok) {
        seguidas = ok ? 0 : seguidas + 1;
        return seguidas >= kGiveUpAfter;
    }
};

// Renderizador NV12 -> BGRA na GPU do lado de quem recebe via shader HLSL (renderiza direto no SRV do ImGui, no dispositivo D3D11 da interface)
class GpuNv12Renderer {
public:
    GpuNv12Renderer() = default;
    ~GpuNv12Renderer();

    GpuNv12Renderer(const GpuNv12Renderer&) = delete;
    GpuNv12Renderer& operator=(const GpuNv12Renderer&) = delete;

    bool Init(ID3D11Device* ui_device, ID3D11DeviceContext* ui_ctx);
    void Shutdown();
    void Clear() { ReleaseTextures(); ReleaseShared(); }

    // Envia os planos NV12 decodificados e executa a conversão BT.709 na GPU para dentro de BgraSrv()
    bool UploadAndConvert(const uint8_t* y_data, uint32_t y_stride,
                          const uint8_t* uv_data, uint32_t uv_stride,
                          uint32_t width, uint32_t height);

    // O mesmo, com o quadro já na placa de vídeo: textura NV12 compartilhada pelo decodificador (DecodedNv12Frame::
    // gpu_shared). Falso se esta placa não abre a textura; aí quem chama volta para o caminho pela CPU
    bool ConvertShared(void* shared_handle, uint32_t gen, uint32_t width, uint32_t height);
    // A placa da interface consegue ler NV12 direto (condição para pedir os quadros compartilhados)
    bool CanSampleNv12() const;

    ID3D11ShaderResourceView* BgraSrv() const { return bgra_srv_; }
    uint32_t Width() const { return width_; }
    uint32_t Height() const { return height_; }
    const std::string& LastError() const { return last_error_; }

private:
    bool EnsureShaders();
    bool EnsureTextures(uint32_t width, uint32_t height);
    bool EnsureOutput(uint32_t width, uint32_t height);
    void ReleaseTextures();
    void ReleaseShared();
    bool Convert(ID3D11ShaderResourceView* y_srv, ID3D11ShaderResourceView* uv_srv, uint32_t width, uint32_t height);

    ID3D11Device* device_ = nullptr;
    ID3D11DeviceContext* ctx_ = nullptr;

    ID3D11VertexShader* vs_ = nullptr;
    ID3D11PixelShader* ps_ = nullptr;
    ID3D11SamplerState* sampler_ = nullptr;
    ID3D11RasterizerState* rs_state_ = nullptr;

    ID3D11Texture2D* y_tex_ = nullptr;
    ID3D11ShaderResourceView* y_srv_ = nullptr;
    ID3D11Texture2D* uv_tex_ = nullptr;
    ID3D11ShaderResourceView* uv_srv_ = nullptr;

    // Texturas compartilhadas já abertas nesta placa (o decodificador usa um anel de 3)
    struct SharedIn {
        void* handle = nullptr;
        ID3D11Texture2D* tex = nullptr;
        IDXGIKeyedMutex* key = nullptr;
        ID3D11ShaderResourceView* y = nullptr;
        ID3D11ShaderResourceView* uv = nullptr;
    };
    SharedIn shared_in_[4];
    uint32_t shared_gen_ = 0;

    ID3D11Texture2D* bgra_tex_ = nullptr;
    ID3D11RenderTargetView* bgra_rtv_ = nullptr;
    ID3D11ShaderResourceView* bgra_srv_ = nullptr;

    uint32_t width_ = 0;
    uint32_t height_ = 0;
    std::string last_error_;
};

} // namespace velox
