#pragma once

#include <d3d11.h>
#include <cstdint>
#include <string>
#include <vector>

namespace velox {

// Sender-side GPU Video Processor: scales BGRA desktop texture -> NV12 target resolution in 1 GPU pass
class GpuVideoProcessor {
public:
    GpuVideoProcessor() = default;
    ~GpuVideoProcessor();

    GpuVideoProcessor(const GpuVideoProcessor&) = delete;
    GpuVideoProcessor& operator=(const GpuVideoProcessor&) = delete;

    bool Init(ID3D11Device* device, ID3D11DeviceContext* ctx,
              uint32_t src_w, uint32_t src_h, uint32_t dst_w, uint32_t dst_h);
    void Shutdown();

    // Converts & scales src_bgra into an internal NV12 GPU texture from a small ring buffer.
    ID3D11Texture2D* ProcessBgraToNv12(ID3D11Texture2D* src_bgra);

    // Optional CPU readback helper (used only when falling back to software encoder)
    bool ReadbackNv12ToCpu(ID3D11Texture2D* nv12_tex, std::vector<uint8_t>& out_nv12, uint32_t& out_stride);

    uint32_t DstWidth() const { return dst_w_; }
    uint32_t DstHeight() const { return dst_h_; }
    const std::string& LastError() const { return last_error_; }

private:
    static constexpr size_t kRingSize = 4;

    ID3D11Device* device_ = nullptr;       // non-owning
    ID3D11DeviceContext* ctx_ = nullptr;   // non-owning
    ID3D11VideoDevice* video_dev_ = nullptr;
    ID3D11VideoContext* video_ctx_ = nullptr;
    ID3D11VideoProcessorEnumerator* vp_enum_ = nullptr;
    ID3D11VideoProcessor* vp_ = nullptr;

    ID3D11Texture2D* nv12_ring_[kRingSize]{};
    ID3D11VideoProcessorOutputView* out_views_[kRingSize]{};
    ID3D11Texture2D* cached_in_src_ = nullptr; // AddRef'd while cached_in_view_ is live
    ID3D11VideoProcessorInputView* cached_in_view_ = nullptr;
    ID3D11Texture2D* staging_nv12_ = nullptr;
    size_t ring_idx_ = 0;

    uint32_t src_w_ = 0, src_h_ = 0;
    uint32_t dst_w_ = 0, dst_h_ = 0;
    std::string last_error_;
};

// Receiver-side GPU NV12 -> BGRA renderer via HLSL shader (renders directly to ImGui SRV on UI D3D11 device)
class GpuNv12Renderer {
public:
    GpuNv12Renderer() = default;
    ~GpuNv12Renderer();

    GpuNv12Renderer(const GpuNv12Renderer&) = delete;
    GpuNv12Renderer& operator=(const GpuNv12Renderer&) = delete;

    bool Init(ID3D11Device* ui_device, ID3D11DeviceContext* ui_ctx);
    void Shutdown();
    void Clear() { ReleaseTextures(); }

    // Uploads decoded NV12 planes and executes GPU BT.709 conversion into BgraSrv()
    bool UploadAndConvert(const uint8_t* y_data, uint32_t y_stride,
                          const uint8_t* uv_data, uint32_t uv_stride,
                          uint32_t width, uint32_t height);

    ID3D11ShaderResourceView* BgraSrv() const { return bgra_srv_; }
    uint32_t Width() const { return width_; }
    uint32_t Height() const { return height_; }
    const std::string& LastError() const { return last_error_; }

private:
    bool EnsureShaders();
    bool EnsureTextures(uint32_t width, uint32_t height);
    void ReleaseTextures();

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

    ID3D11Texture2D* bgra_tex_ = nullptr;
    ID3D11RenderTargetView* bgra_rtv_ = nullptr;
    ID3D11ShaderResourceView* bgra_srv_ = nullptr;

    uint32_t width_ = 0;
    uint32_t height_ = 0;
    std::string last_error_;
};

} // namespace velox
