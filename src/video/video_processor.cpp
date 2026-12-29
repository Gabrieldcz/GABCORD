#include "video/video_processor.hpp"

#include <d3dcompiler.h>
#include <algorithm>
#include <cstring>

namespace velox {

namespace {

const char* kNv12VsHlsl = R"(
struct VSOut {
    float4 pos : SV_POSITION;
    float2 uv  : TEXCOORD0;
};
VSOut main(uint id : SV_VertexID) {
    VSOut o;
    float2 uv = float2((id << 1) & 2, id & 2);
    o.uv = uv;
    o.pos = float4(uv.x * 2.0 - 1.0, 1.0 - uv.y * 2.0, 0.0, 1.0);
    return o;
}
)";

// Conversão NV12 -> RGB BT.709 em faixa limitada
const char* kNv12PsHlsl = R"(
Texture2D<float>  texY  : register(t0);
Texture2D<float2> texUV : register(t1);
SamplerState      samp  : register(s0);

struct PSIn {
    float4 pos : SV_POSITION;
    float2 uv  : TEXCOORD0;
};

float4 main(PSIn i) : SV_TARGET {
    float y = texY.Sample(samp, i.uv);
    float2 uv = texUV.Sample(samp, i.uv);

    float Y = (y - 16.0 / 255.0) * (255.0 / 219.0);
    float Cb = (uv.x - 128.0 / 255.0) * (255.0 / 224.0);
    float Cr = (uv.y - 128.0 / 255.0) * (255.0 / 224.0);

    float r = Y + 1.5748 * Cr;
    float g = Y - 0.187324 * Cb - 0.468124 * Cr;
    float b = Y + 1.8556 * Cb;

    return float4(saturate(float3(r, g, b)), 1.0);
}
)";

} // namespace

GpuVideoProcessor::~GpuVideoProcessor() {
    Shutdown();
}

bool GpuVideoProcessor::Init(ID3D11Device* device, ID3D11DeviceContext* ctx,
                             uint32_t src_w, uint32_t src_h, uint32_t dst_w, uint32_t dst_h) {
    Shutdown();
    if (!device || !ctx || src_w < 2 || src_h < 2 || dst_w < 2 || dst_h < 2) {
        last_error_ = "Parametros invalidos para GpuVideoProcessor.";
        return false;
    }

    device_ = device;
    ctx_ = ctx;
    src_w_ = src_w;
    src_h_ = src_h;
    dst_w_ = dst_w & ~1u;
    dst_h_ = dst_h & ~1u;

    if (FAILED(device_->QueryInterface(__uuidof(ID3D11VideoDevice), reinterpret_cast<void**>(&video_dev_))) || !video_dev_) {
        last_error_ = "ID3D11VideoDevice nao disponivel nesta GPU.";
        Shutdown();
        return false;
    }
    if (FAILED(ctx_->QueryInterface(__uuidof(ID3D11VideoContext), reinterpret_cast<void**>(&video_ctx_))) || !video_ctx_) {
        last_error_ = "ID3D11VideoContext nao disponivel.";
        Shutdown();
        return false;
    }

    D3D11_VIDEO_PROCESSOR_CONTENT_DESC desc{};
    desc.InputFrameFormat = D3D11_VIDEO_FRAME_FORMAT_PROGRESSIVE;
    desc.InputWidth = src_w_;
    desc.InputHeight = src_h_;
    desc.OutputWidth = dst_w_;
    desc.OutputHeight = dst_h_;
    desc.Usage = D3D11_VIDEO_USAGE_PLAYBACK_NORMAL;

    HRESULT hr = video_dev_->CreateVideoProcessorEnumerator(&desc, &vp_enum_);
    if (FAILED(hr) || !vp_enum_) {
        last_error_ = "CreateVideoProcessorEnumerator falhou.";
        Shutdown();
        return false;
    }

    hr = video_dev_->CreateVideoProcessor(vp_enum_, 0, &vp_);
    if (FAILED(hr) || !vp_) {
        last_error_ = "CreateVideoProcessor falhou.";
        Shutdown();
        return false;
    }

    // Configura os espaços de cor BT.709 (entrada RGB em faixa completa -> saída NV12 BT.709 em faixa limitada)
    D3D11_VIDEO_PROCESSOR_COLOR_SPACE in_cs{};
    in_cs.Usage = 0;
    in_cs.RGB_Range = 0; // RGB em faixa completa (0-255)
    in_cs.YCbCr_Matrix = 1; // BT.709
    in_cs.Nominal_Range = D3D11_VIDEO_PROCESSOR_NOMINAL_RANGE_0_255;
    video_ctx_->VideoProcessorSetStreamColorSpace(vp_, 0, &in_cs);

    D3D11_VIDEO_PROCESSOR_COLOR_SPACE out_cs{};
    out_cs.Usage = 0;
    out_cs.RGB_Range = 1; // Faixa de estúdio/limitada
    out_cs.YCbCr_Matrix = 1; // BT.709
    out_cs.Nominal_Range = D3D11_VIDEO_PROCESSOR_NOMINAL_RANGE_16_235;
    video_ctx_->VideoProcessorSetOutputColorSpace(vp_, &out_cs);

    // Desliga o "realce automático" do driver (redução de ruído, nitidez, ajuste de cor/contraste da NVIDIA,
    // Intel e AMD), que vem ligado por padrão em alguns drivers: gasta GPU a cada quadro e borra texto da tela
    video_ctx_->VideoProcessorSetStreamAutoProcessingMode(vp_, 0, FALSE);

    RECT src_rect = { 0, 0, static_cast<LONG>(src_w_), static_cast<LONG>(src_h_) };
    RECT dst_rect = { 0, 0, static_cast<LONG>(dst_w_), static_cast<LONG>(dst_h_) };
    video_ctx_->VideoProcessorSetStreamSourceRect(vp_, 0, TRUE, &src_rect);
    video_ctx_->VideoProcessorSetStreamDestRect(vp_, 0, TRUE, &dst_rect);
    video_ctx_->VideoProcessorSetOutputTargetRect(vp_, TRUE, &dst_rect);

    D3D11_TEXTURE2D_DESC td{};
    td.Width = dst_w_;
    td.Height = dst_h_;
    td.MipLevels = 1;
    td.ArraySize = 1;
    td.Format = DXGI_FORMAT_NV12;
    td.SampleDesc.Count = 1;
    td.Usage = D3D11_USAGE_DEFAULT;
    td.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;

    for (size_t i = 0; i < kRingSize; ++i) {
        hr = device_->CreateTexture2D(&td, nullptr, &nv12_ring_[i]);
        if (FAILED(hr) || !nv12_ring_[i]) {
            // Tenta sem SHADER_RESOURCE se o driver restringe as flags de bind do NV12
            td.BindFlags = D3D11_BIND_RENDER_TARGET;
            hr = device_->CreateTexture2D(&td, nullptr, &nv12_ring_[i]);
        }
        if (FAILED(hr) || !nv12_ring_[i]) {
            last_error_ = "Falha ao criar textura NV12 de saida na GPU.";
            Shutdown();
            return false;
        }
        D3D11_VIDEO_PROCESSOR_OUTPUT_VIEW_DESC ovd{};
        ovd.ViewDimension = D3D11_VPOV_DIMENSION_TEXTURE2D;
        ovd.Texture2D.MipSlice = 0;
        hr = video_dev_->CreateVideoProcessorOutputView(nv12_ring_[i], vp_enum_, &ovd, &out_views_[i]);
        if (FAILED(hr) || !out_views_[i]) {
            last_error_ = "CreateVideoProcessorOutputView falhou.";
            Shutdown();
            return false;
        }
    }

    ring_idx_ = 0;
    return true;
}

void GpuVideoProcessor::Shutdown() {
    if (cached_in_view_) { cached_in_view_->Release(); cached_in_view_ = nullptr; }
    if (cached_in_src_) { cached_in_src_->Release(); cached_in_src_ = nullptr; }
    for (size_t i = 0; i < kRingSize; ++i) {
        if (out_views_[i]) { out_views_[i]->Release(); out_views_[i] = nullptr; }
        if (nv12_ring_[i]) { nv12_ring_[i]->Release(); nv12_ring_[i] = nullptr; }
    }
    if (staging_nv12_) { staging_nv12_->Release(); staging_nv12_ = nullptr; }
    if (vp_) { vp_->Release(); vp_ = nullptr; }
    if (vp_enum_) { vp_enum_->Release(); vp_enum_ = nullptr; }
    if (video_ctx_) { video_ctx_->Release(); video_ctx_ = nullptr; }
    if (video_dev_) { video_dev_->Release(); video_dev_ = nullptr; }
    device_ = nullptr;
    ctx_ = nullptr;
}

ID3D11Texture2D* GpuVideoProcessor::ProcessBgraToNv12(ID3D11Texture2D* src_bgra) {
    if (!vp_ || !video_dev_ || !video_ctx_ || !src_bgra) return nullptr;

    // Guarda em cache a view de entrada da textura fixa de captura do desktop (elimina 60-120 alocações COM por segundo!)
    if (src_bgra != cached_in_src_ || !cached_in_view_) {
        if (cached_in_view_) { cached_in_view_->Release(); cached_in_view_ = nullptr; }
        if (cached_in_src_) { cached_in_src_->Release(); cached_in_src_ = nullptr; }

        D3D11_VIDEO_PROCESSOR_INPUT_VIEW_DESC ivd{};
        ivd.FourCC = 0;
        ivd.ViewDimension = D3D11_VPIV_DIMENSION_TEXTURE2D;
        ivd.Texture2D.MipSlice = 0;
        ivd.Texture2D.ArraySlice = 0;

        if (FAILED(video_dev_->CreateVideoProcessorInputView(src_bgra, vp_enum_, &ivd, &cached_in_view_)) ||
            !cached_in_view_) {
            cached_in_view_ = nullptr;
            return nullptr;
        }
        cached_in_src_ = src_bgra;
        cached_in_src_->AddRef();
    }

    size_t idx = ring_idx_;
    ring_idx_ = (ring_idx_ + 1) % kRingSize;

    D3D11_VIDEO_PROCESSOR_STREAM stream{};
    stream.Enable = TRUE;
    stream.pInputSurface = cached_in_view_;

    HRESULT hr = video_ctx_->VideoProcessorBlt(vp_, out_views_[idx], 0, 1, &stream);
    if (FAILED(hr)) return nullptr;

    return nv12_ring_[idx];
}

bool GpuVideoProcessor::ReadbackNv12ToCpu(ID3D11Texture2D* nv12_tex, std::vector<uint8_t>& out_nv12, uint32_t& out_stride) {
    if (!device_ || !ctx_ || !nv12_tex) return false;
    if (!staging_nv12_) {
        D3D11_TEXTURE2D_DESC td{};
        td.Width = dst_w_;
        td.Height = dst_h_;
        td.MipLevels = 1;
        td.ArraySize = 1;
        td.Format = DXGI_FORMAT_NV12;
        td.SampleDesc.Count = 1;
        td.Usage = D3D11_USAGE_STAGING;
        td.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
        if (FAILED(device_->CreateTexture2D(&td, nullptr, &staging_nv12_)) || !staging_nv12_) {
            return false;
        }
    }

    ctx_->CopyResource(staging_nv12_, nv12_tex);
    D3D11_MAPPED_SUBRESOURCE mapped{};
    if (FAILED(ctx_->Map(staging_nv12_, 0, D3D11_MAP_READ, 0, &mapped))) return false;

    const size_t total_rows = static_cast<size_t>(dst_h_) * 3 / 2;
    out_stride = dst_w_;
    out_nv12.resize(static_cast<size_t>(dst_w_) * total_rows);

    const auto* src = static_cast<const uint8_t*>(mapped.pData);
    for (size_t row = 0; row < total_rows; ++row) {
        std::memcpy(out_nv12.data() + row * dst_w_, src + row * mapped.RowPitch, dst_w_);
    }

    ctx_->Unmap(staging_nv12_, 0);
    return true;
}

// ============================================================================
// GpuNv12Renderer (NV12 -> SRV BGRA na GPU do lado de quem recebe, via HLSL)
// ============================================================================

GpuNv12Renderer::~GpuNv12Renderer() {
    Shutdown();
}

bool GpuNv12Renderer::Init(ID3D11Device* ui_device, ID3D11DeviceContext* ui_ctx) {
    Shutdown();
    if (!ui_device || !ui_ctx) return false;
    device_ = ui_device;
    ctx_ = ui_ctx;
    // Adia a compilação do HLSL até chegar o primeiro quadro de vídeo, para a inicialização não tocar em nada de RAM de D3DCompile/shader NV12!
    return true;
}

bool GpuNv12Renderer::EnsureShaders() {
    if (vs_ && ps_ && sampler_ && rs_state_) return true;
    if (!device_) return false;

    ID3DBlob* vs_blob = nullptr;
    ID3DBlob* err_blob = nullptr;
    HRESULT hr = D3DCompile(kNv12VsHlsl, std::strlen(kNv12VsHlsl), "nv12_vs", nullptr, nullptr,
                            "main", "vs_5_0", 0, 0, &vs_blob, &err_blob);
    if (err_blob) { err_blob->Release(); err_blob = nullptr; }
    if (FAILED(hr) || !vs_blob) {
        last_error_ = "D3DCompile VS NV12 falhou.";
        return false;
    }
    hr = device_->CreateVertexShader(vs_blob->GetBufferPointer(), vs_blob->GetBufferSize(), nullptr, &vs_);
    vs_blob->Release();
    if (FAILED(hr) || !vs_) {
        last_error_ = "CreateVertexShader NV12 falhou.";
        return false;
    }

    ID3DBlob* ps_blob = nullptr;
    hr = D3DCompile(kNv12PsHlsl, std::strlen(kNv12PsHlsl), "nv12_ps", nullptr, nullptr,
                    "main", "ps_5_0", 0, 0, &ps_blob, &err_blob);
    if (err_blob) { err_blob->Release(); err_blob = nullptr; }
    if (FAILED(hr) || !ps_blob) {
        last_error_ = "D3DCompile PS NV12 falhou.";
        return false;
    }
    hr = device_->CreatePixelShader(ps_blob->GetBufferPointer(), ps_blob->GetBufferSize(), nullptr, &ps_);
    ps_blob->Release();
    if (FAILED(hr) || !ps_) {
        last_error_ = "CreatePixelShader NV12 falhou.";
        return false;
    }

    D3D11_SAMPLER_DESC sd{};
    sd.Filter = D3D11_FILTER_MIN_MAG_MIP_LINEAR;
    sd.AddressU = D3D11_TEXTURE_ADDRESS_CLAMP;
    sd.AddressV = D3D11_TEXTURE_ADDRESS_CLAMP;
    sd.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP;
    sd.MaxLOD = D3D11_FLOAT32_MAX;
    hr = device_->CreateSamplerState(&sd, &sampler_);
    if (FAILED(hr) || !sampler_) {
        last_error_ = "CreateSamplerState NV12 falhou.";
        return false;
    }

    D3D11_RASTERIZER_DESC rd{};
    rd.FillMode = D3D11_FILL_SOLID;
    rd.CullMode = D3D11_CULL_NONE;
    rd.ScissorEnable = FALSE;
    rd.DepthClipEnable = FALSE;
    hr = device_->CreateRasterizerState(&rd, &rs_state_);
    if (FAILED(hr) || !rs_state_) {
        last_error_ = "CreateRasterizerState NV12 falhou.";
        return false;
    }
    return true;
}

void GpuNv12Renderer::ReleaseTextures() {
    if (y_srv_) { y_srv_->Release(); y_srv_ = nullptr; }
    if (y_tex_) { y_tex_->Release(); y_tex_ = nullptr; }
    if (uv_srv_) { uv_srv_->Release(); uv_srv_ = nullptr; }
    if (uv_tex_) { uv_tex_->Release(); uv_tex_ = nullptr; }
    if (bgra_srv_) { bgra_srv_->Release(); bgra_srv_ = nullptr; }
    if (bgra_rtv_) { bgra_rtv_->Release(); bgra_rtv_ = nullptr; }
    if (bgra_tex_) { bgra_tex_->Release(); bgra_tex_ = nullptr; }
    width_ = height_ = 0;
}

void GpuNv12Renderer::ReleaseShared() {
    for (auto& si : shared_in_) {
        if (si.y) si.y->Release();
        if (si.uv) si.uv->Release();
        if (si.key) si.key->Release();
        if (si.tex) si.tex->Release();
        si = SharedIn{};
    }
}

void GpuNv12Renderer::Shutdown() {
    ReleaseTextures();
    ReleaseShared();
    if (rs_state_) { rs_state_->Release(); rs_state_ = nullptr; }
    if (sampler_) { sampler_->Release(); sampler_ = nullptr; }
    if (ps_) { ps_->Release(); ps_ = nullptr; }
    if (vs_) { vs_->Release(); vs_ = nullptr; }
    device_ = nullptr;
    ctx_ = nullptr;
}

bool GpuNv12Renderer::CanSampleNv12() const {
    if (!device_ || device_->GetFeatureLevel() < D3D_FEATURE_LEVEL_11_0) return false;
    UINT sup = 0;
    if (FAILED(device_->CheckFormatSupport(DXGI_FORMAT_NV12, &sup))) return false;
    return (sup & D3D11_FORMAT_SUPPORT_TEXTURE2D) && (sup & D3D11_FORMAT_SUPPORT_SHADER_SAMPLE);
}

// Só a imagem de saída (BGRA), sem os planos de envio pela CPU: com os quadros compartilhados eles sobram (~3 MB)
bool GpuNv12Renderer::EnsureOutput(uint32_t width, uint32_t height) {
    if (width == width_ && height == height_ && bgra_srv_) return true;
    ReleaseTextures();
    if (!device_ || width < 2 || height < 2) return false;
    D3D11_TEXTURE2D_DESC bd{};
    bd.Width = width;
    bd.Height = height;
    bd.MipLevels = 1;
    bd.ArraySize = 1;
    bd.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
    bd.SampleDesc.Count = 1;
    bd.Usage = D3D11_USAGE_DEFAULT;
    bd.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
    if (FAILED(device_->CreateTexture2D(&bd, nullptr, &bgra_tex_)) ||
        FAILED(device_->CreateRenderTargetView(bgra_tex_, nullptr, &bgra_rtv_)) ||
        FAILED(device_->CreateShaderResourceView(bgra_tex_, nullptr, &bgra_srv_))) {
        ReleaseTextures();
        return false;
    }
    width_ = width;
    height_ = height;
    return true;
}

bool GpuNv12Renderer::ConvertShared(void* shared_handle, uint32_t gen, uint32_t width, uint32_t height) {
    if (!device_ || !ctx_ || !shared_handle) return false;
    if (!EnsureShaders()) return false;
    if (gen != shared_gen_) { // o decodificador recriou o anel: as abertas são de antes
        ReleaseShared();
        shared_gen_ = gen;
    }
    SharedIn* in = nullptr;
    for (auto& si : shared_in_) {
        if (si.handle == shared_handle) { in = &si; break; }
    }
    if (!in) {
        for (auto& si : shared_in_) {
            if (!si.handle) { in = &si; break; }
        }
        if (!in) { // mais texturas do que o anel: começa de novo
            ReleaseShared();
            in = &shared_in_[0];
        }
        ID3D11Texture2D* tex = nullptr;
        if (FAILED(device_->OpenSharedResource(shared_handle, __uuidof(ID3D11Texture2D), reinterpret_cast<void**>(&tex))) || !tex) {
            last_error_ = "Não abri a textura compartilhada do vídeo.";
            return false;
        }
        in->handle = shared_handle;
        in->tex = tex;
        D3D11_SHADER_RESOURCE_VIEW_DESC vd{};
        vd.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
        vd.Texture2D.MipLevels = 1;
        vd.Format = DXGI_FORMAT_R8_UNORM; // plano Y
        const bool ok_y = SUCCEEDED(device_->CreateShaderResourceView(tex, &vd, &in->y)) && in->y;
        vd.Format = DXGI_FORMAT_R8G8_UNORM; // plano UV
        const bool ok_uv = ok_y && SUCCEEDED(device_->CreateShaderResourceView(tex, &vd, &in->uv)) && in->uv;
        const bool ok_key = ok_uv && SUCCEEDED(tex->QueryInterface(__uuidof(IDXGIKeyedMutex), reinterpret_cast<void**>(&in->key))) && in->key;
        if (!ok_key) {
            last_error_ = "A placa de vídeo não lê a textura NV12 compartilhada.";
            ReleaseShared();
            return false;
        }
    }
    if (!EnsureOutput(width, height)) return false;
    // Chave 1 = quadro pronto. Ocupada (o decodificador já está escrevendo um mais novo nela): fica com a imagem
    // anterior, o próximo quadro chega em seguida
    if (in->key->AcquireSync(1, 0) != S_OK) return true;
    const bool ok = Convert(in->y, in->uv, width, height);
    in->key->ReleaseSync(0);
    return ok;
}

bool GpuNv12Renderer::EnsureTextures(uint32_t width, uint32_t height) {
    if (width == width_ && height == height_ && bgra_srv_ && y_tex_ && uv_tex_) return true;
    ReleaseTextures();
    if (!device_ || width < 2 || height < 2) return false;

    D3D11_TEXTURE2D_DESC yd{};
    yd.Width = width;
    yd.Height = height;
    yd.MipLevels = 1;
    yd.ArraySize = 1;
    yd.Format = DXGI_FORMAT_R8_UNORM;
    yd.SampleDesc.Count = 1;
    yd.Usage = D3D11_USAGE_DYNAMIC;
    yd.BindFlags = D3D11_BIND_SHADER_RESOURCE;
    yd.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
    if (FAILED(device_->CreateTexture2D(&yd, nullptr, &y_tex_)) ||
        FAILED(device_->CreateShaderResourceView(y_tex_, nullptr, &y_srv_))) {
        ReleaseTextures();
        return false;
    }

    D3D11_TEXTURE2D_DESC uvd = yd;
    uvd.Width = (width + 1) / 2;
    uvd.Height = (height + 1) / 2;
    uvd.Format = DXGI_FORMAT_R8G8_UNORM;
    if (FAILED(device_->CreateTexture2D(&uvd, nullptr, &uv_tex_)) ||
        FAILED(device_->CreateShaderResourceView(uv_tex_, nullptr, &uv_srv_))) {
        ReleaseTextures();
        return false;
    }

    D3D11_TEXTURE2D_DESC bd{};
    bd.Width = width;
    bd.Height = height;
    bd.MipLevels = 1;
    bd.ArraySize = 1;
    bd.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
    bd.SampleDesc.Count = 1;
    bd.Usage = D3D11_USAGE_DEFAULT;
    bd.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
    if (FAILED(device_->CreateTexture2D(&bd, nullptr, &bgra_tex_)) ||
        FAILED(device_->CreateRenderTargetView(bgra_tex_, nullptr, &bgra_rtv_)) ||
        FAILED(device_->CreateShaderResourceView(bgra_tex_, nullptr, &bgra_srv_))) {
        ReleaseTextures();
        return false;
    }

    width_ = width;
    height_ = height;
    return true;
}

bool GpuNv12Renderer::UploadAndConvert(const uint8_t* y_data, uint32_t y_stride,
                                       const uint8_t* uv_data, uint32_t uv_stride,
                                       uint32_t width, uint32_t height) {
    if (!device_ || !ctx_ || !y_data || !uv_data) return false;
    if (!EnsureShaders()) return false;
    if (!EnsureTextures(width, height)) return false;

    D3D11_MAPPED_SUBRESOURCE map{};
    if (SUCCEEDED(ctx_->Map(y_tex_, 0, D3D11_MAP_WRITE_DISCARD, 0, &map))) {
        auto* dst = static_cast<uint8_t*>(map.pData);
        if (map.RowPitch == y_stride && y_stride == width) {
            std::memcpy(dst, y_data, static_cast<size_t>(width) * height);
        } else {
            for (uint32_t row = 0; row < height; ++row) {
                std::memcpy(dst + row * map.RowPitch, y_data + row * y_stride, width);
            }
        }
        ctx_->Unmap(y_tex_, 0);
    } else {
        return false;
    }

    const uint32_t uv_h = (height + 1) / 2;
    const uint32_t uv_row_bytes = ((width + 1) / 2) * 2;
    if (SUCCEEDED(ctx_->Map(uv_tex_, 0, D3D11_MAP_WRITE_DISCARD, 0, &map))) {
        auto* dst = static_cast<uint8_t*>(map.pData);
        if (map.RowPitch == uv_stride && uv_stride == uv_row_bytes) {
            std::memcpy(dst, uv_data, static_cast<size_t>(uv_row_bytes) * uv_h);
        } else {
            for (uint32_t row = 0; row < uv_h; ++row) {
                std::memcpy(dst + row * map.RowPitch, uv_data + row * uv_stride, uv_row_bytes);
            }
        }
        ctx_->Unmap(uv_tex_, 0);
    } else {
        return false;
    }
    return Convert(y_srv_, uv_srv_, width, height);
}

bool GpuNv12Renderer::Convert(ID3D11ShaderResourceView* y_srv, ID3D11ShaderResourceView* uv_srv,
                              uint32_t width, uint32_t height) {
    // Salva e reseta todo o estado de rasterizer/blend/depth do D3D11!
    // ESSENCIAL: o ImGui deixa ScissorEnable=TRUE com o retângulo de recorte do seu último draw call no contexto D3D11 compartilhado;
    // resetar RSSetState/OMSetBlendState/OMSetDepthStencilState impede que o triângulo de tela cheia NV12->BGRA
    // seja recortado pelo scissor e fique preto ou num canto desatualizado!
    ID3D11RenderTargetView* old_rtv = nullptr;
    ID3D11DepthStencilView* old_dsv = nullptr;
    ctx_->OMGetRenderTargets(1, &old_rtv, &old_dsv);

    ID3D11RasterizerState* old_rs = nullptr;
    ctx_->RSGetState(&old_rs);
    ID3D11BlendState* old_blend = nullptr;
    float old_blend_factor[4]{};
    UINT old_sample_mask = 0xFFFFFFFFu;
    ctx_->OMGetBlendState(&old_blend, old_blend_factor, &old_sample_mask);
    ID3D11DepthStencilState* old_ds = nullptr;
    UINT old_stencil_ref = 0;
    ctx_->OMGetDepthStencilState(&old_ds, &old_stencil_ref);
    // O viewport também: sem devolver, o próximo desenho da interface sairia no tamanho do vídeo
    D3D11_VIEWPORT old_vps[D3D11_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE]{};
    UINT old_vp_count = D3D11_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE;
    ctx_->RSGetViewports(&old_vp_count, old_vps);

    D3D11_VIEWPORT vp{};
    vp.Width = static_cast<float>(width);
    vp.Height = static_cast<float>(height);
    vp.MaxDepth = 1.0f;

    ctx_->OMSetRenderTargets(1, &bgra_rtv_, nullptr);
    ctx_->OMSetBlendState(nullptr, nullptr, 0xFFFFFFFFu);
    ctx_->OMSetDepthStencilState(nullptr, 0);
    ctx_->RSSetState(rs_state_);
    ctx_->RSSetViewports(1, &vp);
    ctx_->IASetInputLayout(nullptr);
    ctx_->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    ctx_->VSSetShader(vs_, nullptr, 0);
    ctx_->GSSetShader(nullptr, nullptr, 0);
    ctx_->HSSetShader(nullptr, nullptr, 0);
    ctx_->DSSetShader(nullptr, nullptr, 0);
    ctx_->PSSetShader(ps_, nullptr, 0);
    ID3D11ShaderResourceView* srvs[2] = { y_srv, uv_srv };
    ctx_->PSSetShaderResources(0, 2, srvs);
    ctx_->PSSetSamplers(0, 1, &sampler_);

    ctx_->Draw(3, 0);

    ID3D11ShaderResourceView* null_srvs[2] = { nullptr, nullptr };
    ctx_->PSSetShaderResources(0, 2, null_srvs);
    ctx_->OMSetRenderTargets(1, &old_rtv, old_dsv);
    ctx_->OMSetBlendState(old_blend, old_blend_factor, old_sample_mask);
    ctx_->OMSetDepthStencilState(old_ds, old_stencil_ref);
    ctx_->RSSetState(old_rs);
    ctx_->RSSetViewports(old_vp_count, old_vp_count > 0 ? old_vps : nullptr);
    if (old_rtv) old_rtv->Release();
    if (old_dsv) old_dsv->Release();
    if (old_rs) old_rs->Release();
    if (old_blend) old_blend->Release();
    if (old_ds) old_ds->Release();

    return true;
}

} // namespace velox
