#include "video/screen_capture.hpp"
#include "video/driver_thread_rescue.hpp"

#include <windows.h>
#include <algorithm>
#include <atomic>
#include <cstdio>
#include <vector>

namespace velox {

namespace {
std::atomic<int> g_simulated_device_lost{0};
std::atomic<bool> g_synthetic_source{false};
constexpr UINT kSynthW = 1920, kSynthH = 1080, kSynthSrcW = 2048, kSynthSrcH = 1152;

}

void ScreenCapture::SimulateDeviceLostForTesting() { g_simulated_device_lost.fetch_add(1); }

static bool IsDeviceGoneHr(HRESULT hr) { return hr == DXGI_ERROR_DEVICE_REMOVED || hr == DXGI_ERROR_DEVICE_RESET; }


namespace {
std::string WideToUtf8Local(const wchar_t* ws) {
    if (!ws || !*ws) return {};
    int len = WideCharToMultiByte(CP_UTF8, 0, ws, -1, nullptr, 0, nullptr, nullptr);
    if (len <= 1) return {};
    std::string out(static_cast<size_t>(len - 1), '\0');
    WideCharToMultiByte(CP_UTF8, 0, ws, -1, out.data(), len, nullptr, nullptr);
    return out;
}
} // namespace

void ScreenCapture::UseSyntheticSourceForTests(bool on) {
    g_synthetic_source.store(on, std::memory_order_relaxed);
}

ScreenCapture::~ScreenCapture() {
    Shutdown();
}

std::vector<MonitorInfo> ScreenCapture::EnumerateMonitors() {
    std::vector<MonitorInfo> list;
    IDXGIFactory1* factory = nullptr;
    if (FAILED(CreateDXGIFactory1(__uuidof(IDXGIFactory1), reinterpret_cast<void**>(&factory))) || !factory) {
        return list;
    }

    int flat_idx = 0;
    for (UINT a = 0; ; ++a) {
        IDXGIAdapter1* adapter = nullptr;
        if (factory->EnumAdapters1(a, &adapter) == DXGI_ERROR_NOT_FOUND) break;
        if (!adapter) continue;

        for (UINT o = 0; ; ++o) {
            IDXGIOutput* output = nullptr;
            if (adapter->EnumOutputs(o, &output) == DXGI_ERROR_NOT_FOUND) break;
            if (!output) continue;

            DXGI_OUTPUT_DESC desc{};
            if (SUCCEEDED(output->GetDesc(&desc)) && desc.AttachedToDesktop) {
                MonitorInfo mi;
                mi.index = flat_idx++;
                mi.adapter_index = static_cast<int>(a);
                mi.output_index = static_cast<int>(o);
                mi.width = static_cast<uint32_t>(desc.DesktopCoordinates.right - desc.DesktopCoordinates.left);
                mi.height = static_cast<uint32_t>(desc.DesktopCoordinates.bottom - desc.DesktopCoordinates.top);

                DEVMODEW dm{};
                dm.dmSize = sizeof(dm);
                if (EnumDisplaySettingsW(desc.DeviceName, ENUM_CURRENT_SETTINGS, &dm) && dm.dmDisplayFrequency > 0) {
                    mi.refresh_hz = static_cast<int>(dm.dmDisplayFrequency);
                } else {
                    mi.refresh_hz = 60;
                }

                std::string dev = WideToUtf8Local(desc.DeviceName);
                mi.name = "Monitor " + std::to_string(mi.index + 1) + " (" +
                          std::to_string(mi.width) + "x" + std::to_string(mi.height) +
                          " @" + std::to_string(mi.refresh_hz) + "Hz)";
                list.push_back(std::move(mi));
            }
            output->Release();
        }
        adapter->Release();
    }

    factory->Release();
    return list;
}

bool ScreenCapture::Init(int monitor_index) {
    const DriverThreadRescue rescue; // o D3D novo cria as threads do driver em prioridade ociosa
    Shutdown();
    auto monitors = EnumerateMonitors();
    if (monitors.empty()) {
        last_error_ = "Nenhum monitor ativo encontrado via DXGI.";
        return false;
    }
    if (monitor_index < 0 || monitor_index >= static_cast<int>(monitors.size())) {
        monitor_index = 0;
    }

    const auto& mi = monitors[static_cast<size_t>(monitor_index)];
    monitor_index_ = mi.index;
    adapter_index_ = mi.adapter_index;
    output_index_ = mi.output_index;
    width_ = mi.width;
    height_ = mi.height;

    IDXGIFactory1* factory = nullptr;
    if (FAILED(CreateDXGIFactory1(__uuidof(IDXGIFactory1), reinterpret_cast<void**>(&factory))) || !factory) {
        last_error_ = "CreateDXGIFactory1 falhou.";
        return false;
    }

    IDXGIAdapter1* adapter = nullptr;
    HRESULT hr = factory->EnumAdapters1(static_cast<UINT>(adapter_index_), &adapter);
    factory->Release();
    if (FAILED(hr) || !adapter) {
        last_error_ = "Adapter DXGI nao encontrado.";
        return false;
    }

    D3D_FEATURE_LEVEL levels[] = { D3D_FEATURE_LEVEL_11_1, D3D_FEATURE_LEVEL_11_0 };
    D3D_FEATURE_LEVEL chosen{};
    UINT flags = D3D11_CREATE_DEVICE_BGRA_SUPPORT | D3D11_CREATE_DEVICE_VIDEO_SUPPORT;
    hr = D3D11CreateDevice(adapter, D3D_DRIVER_TYPE_UNKNOWN, nullptr, flags,
                           levels, 2, D3D11_SDK_VERSION, &device_, &chosen, &context_);
    if (FAILED(hr)) {
        // Alternativa sem VIDEO_SUPPORT se o driver do adaptador recusar
        hr = D3D11CreateDevice(adapter, D3D_DRIVER_TYPE_UNKNOWN, nullptr, D3D11_CREATE_DEVICE_BGRA_SUPPORT,
                               levels, 2, D3D11_SDK_VERSION, &device_, &chosen, &context_);
    }
    adapter->Release();

    if (FAILED(hr) || !device_ || !context_) {
        last_error_ = "D3D11CreateDevice para captura falhou.";
        Shutdown();
        return false;
    }

    ID3D10Multithread* mt = nullptr;
    if (SUCCEEDED(device_->QueryInterface(__uuidof(ID3D10Multithread), reinterpret_cast<void**>(&mt))) && mt) {
        mt->SetMultithreadProtected(TRUE);
        mt->Release();
    }
    // Jogo com a GPU em 100%: copiar e converter a tela leva fração de ms, mas na fila comum esperava o quadro
    // inteiro do jogo e a transmissão caía para poucos fps. Este dispositivo só faz isso, então pode passar na frente.
    IDXGIDevice* gpu_dev = nullptr;
    if (SUCCEEDED(device_->QueryInterface(__uuidof(IDXGIDevice), reinterpret_cast<void**>(&gpu_dev))) && gpu_dev) {
        gpu_dev->SetGPUThreadPriority(5);
        gpu_dev->Release();
    }

    if (g_synthetic_source.load(std::memory_order_relaxed)) {
        if (!InitSynthetic()) {
            Shutdown();
            return false;
        }
        return true;
    }

    if (!InitDuplicationOnly()) {
        Shutdown();
        return false;
    }

    return true;
}

bool ScreenCapture::InitSynthetic() {
    width_ = kSynthW;
    height_ = kSynthH;
    if (!CreateCachedTexture(DXGI_FORMAT_B8G8R8A8_UNORM)) {
        last_error_ = "Textura da tela sintética falhou.";
        return false;
    }
    // Blocos de 16 pontos com cor sorteada e um degradê por cima: parecido com um jogo, nada que o encoder comprima à toa
    std::vector<uint32_t> px(static_cast<size_t>(kSynthSrcW) * kSynthSrcH);
    uint32_t rng = 0x9E3779B9u;
    for (int k = 0; k < 4; ++k) {
        for (UINT by = 0; by < kSynthSrcH; by += 16) {
            for (UINT bx = 0; bx < kSynthSrcW; bx += 16) {
                rng = rng * 1664525u + 1013904223u;
                const uint32_t base = rng >> 8;
                for (UINT y = by; y < by + 16; ++y) {
                    for (UINT x = bx; x < bx + 16; ++x) {
                        const uint32_t g = (x * 255u / kSynthSrcW + y * 255u / kSynthSrcH + static_cast<uint32_t>(k) * 60u) & 0xFFu;
                        px[static_cast<size_t>(y) * kSynthSrcW + x] = 0xFF000000u | ((base ^ (g * 0x010101u)) & 0x00FFFFFFu);
                    }
                }
            }
        }
        D3D11_TEXTURE2D_DESC td{};
        td.Width = kSynthSrcW;
        td.Height = kSynthSrcH;
        td.MipLevels = td.ArraySize = 1;
        td.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
        td.SampleDesc.Count = 1;
        td.Usage = D3D11_USAGE_IMMUTABLE;
        td.BindFlags = D3D11_BIND_SHADER_RESOURCE;
        D3D11_SUBRESOURCE_DATA init{px.data(), kSynthSrcW * 4u, 0};
        if (FAILED(device_->CreateTexture2D(&td, &init, &synth_src_[k])) || !synth_src_[k]) {
            last_error_ = "Textura da tela sintética falhou.";
            return false;
        }
    }
    synth_frame_ = 0;
    return true;
}

bool ScreenCapture::AcquireSynthetic(ID3D11Texture2D** out_tex, bool& out_new_frame) {
    // Cada quadro anda a imagem e a cada 8 troca a imagem de baixo: tudo muda, como numa partida
    const UINT ox = (synth_frame_ * 6u) % (kSynthSrcW - kSynthW);
    const UINT oy = (synth_frame_ * 2u) % (kSynthSrcH - kSynthH);
    const D3D11_BOX box{ox, oy, 0, ox + kSynthW, oy + kSynthH, 1};
    context_->CopySubresourceRegion(cached_tex_, 0, 0, 0, 0, synth_src_[(synth_frame_ / 8u) % 4u], 0, &box);
    ++synth_frame_;
    has_cached_frame_ = true;
    out_new_frame = true;
    *out_tex = cached_tex_;
    return true;
}

bool ScreenCapture::InitDuplicationOnly() {
    ReleaseDuplication();
    if (!device_) return false;

    IDXGIDevice* dxgi_dev = nullptr;
    if (FAILED(device_->QueryInterface(__uuidof(IDXGIDevice), reinterpret_cast<void**>(&dxgi_dev))) || !dxgi_dev) {
        last_error_ = "QueryInterface IDXGIDevice falhou.";
        return false;
    }
    IDXGIAdapter* adapter = nullptr;
    HRESULT hr = dxgi_dev->GetParent(__uuidof(IDXGIAdapter), reinterpret_cast<void**>(&adapter));
    dxgi_dev->Release();
    if (FAILED(hr) || !adapter) {
        last_error_ = "GetParent IDXGIAdapter falhou.";
        return false;
    }

    IDXGIOutput* output = nullptr;
    hr = adapter->EnumOutputs(static_cast<UINT>(output_index_), &output);
    adapter->Release();
    if (FAILED(hr) || !output) {
        if (hr == DXGI_ERROR_NOT_FOUND) needs_reopen_ = true; // o monitor saiu desta placa: procurar de novo
        last_error_ = "EnumOutputs falhou.";
        return false;
    }
    {
        DXGI_OUTPUT_DESC od{};
        if (SUCCEEDED(output->GetDesc(&od))) {
            origin_x_ = od.DesktopCoordinates.left;
            origin_y_ = od.DesktopCoordinates.top;
        }
    }

    IDXGIOutput1* output1 = nullptr;
    hr = output->QueryInterface(__uuidof(IDXGIOutput1), reinterpret_cast<void**>(&output1));
    output->Release();
    if (FAILED(hr) || !output1) {
        last_error_ = "IDXGIOutput1 nao suportado.";
        return false;
    }

    hr = output1->DuplicateOutput(device_, &dupl_);
    output1->Release();
    if (IsDeviceGoneHr(hr)) needs_reopen_ = true;
    if (FAILED(hr) || !dupl_) {
        char buf[128];
        std::snprintf(buf, sizeof(buf), "DuplicateOutput falhou (hr=0x%08lX).", (unsigned long)hr);
        last_error_ = buf;
        return false;
    }

    DXGI_OUTDUPL_DESC ddesc{};
    dupl_->GetDesc(&ddesc);
    if (ddesc.ModeDesc.Width > 0 && ddesc.ModeDesc.Height > 0) {
        width_ = ddesc.ModeDesc.Width;
        height_ = ddesc.ModeDesc.Height;
    }

    // Cria uma textura persistente em cache na GPU com o tamanho do monitor
    if (!CreateCachedTexture(DXGI_FORMAT_B8G8R8A8_UNORM)) {
        last_error_ = "Falha ao criar textura de cache BGRA.";
        ReleaseDuplication();
        return false;
    }
    has_cached_frame_ = false;
    return true;
}

bool ScreenCapture::CreateCachedTexture(DXGI_FORMAT format) {
    if (cached_tex_) {
        cached_tex_->Release();
        cached_tex_ = nullptr;
    }
    D3D11_TEXTURE2D_DESC td{};
    td.Width = width_;
    td.Height = height_;
    td.MipLevels = 1;
    td.ArraySize = 1;
    td.Format = format;
    td.SampleDesc.Count = 1;
    td.Usage = D3D11_USAGE_DEFAULT;
    td.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_RENDER_TARGET;
    gdi_ok_ = false;
    if (format == DXGI_FORMAT_B8G8R8A8_UNORM) {
        // Compatível com GDI para desenhar o cursor com DrawIconEx (mesma memória de vídeo, sem cópia extra)
        td.MiscFlags = D3D11_RESOURCE_MISC_GDI_COMPATIBLE;
        if (SUCCEEDED(device_->CreateTexture2D(&td, nullptr, &cached_tex_)) && cached_tex_) {
            gdi_ok_ = true;
            return true;
        }
        td.MiscFlags = 0;
    }
    return SUCCEEDED(device_->CreateTexture2D(&td, nullptr, &cached_tex_)) && cached_tex_;
}

void ScreenCapture::DrawCursorOverlay() {
    if (!gdi_ok_ || !cached_tex_) return;
    CURSORINFO ci{};
    ci.cbSize = sizeof(ci);
    if (!GetCursorInfo(&ci) || !(ci.flags & CURSOR_SHOWING) || !ci.hCursor) return;
    ICONINFO ii{};
    if (!GetIconInfo(ci.hCursor, &ii)) return;
    int cw = 32, ch = 32;
    BITMAP bm{};
    if (ii.hbmColor && GetObjectW(ii.hbmColor, sizeof(bm), &bm)) {
        cw = bm.bmWidth;
        ch = bm.bmHeight;
    } else if (ii.hbmMask && GetObjectW(ii.hbmMask, sizeof(bm), &bm)) {
        cw = bm.bmWidth;
        ch = bm.bmHeight / 2; // cursor monocromático: máscara AND + XOR empilhadas
    }
    const int x = ci.ptScreenPos.x - origin_x_ - static_cast<int>(ii.xHotspot);
    const int y = ci.ptScreenPos.y - origin_y_ - static_cast<int>(ii.yHotspot);
    if (ii.hbmColor) DeleteObject(ii.hbmColor);
    if (ii.hbmMask) DeleteObject(ii.hbmMask);
    if (x + cw <= 0 || y + ch <= 0 || x >= static_cast<int>(width_) || y >= static_cast<int>(height_)) return; // em outro monitor

    IDXGISurface1* surf = nullptr;
    if (FAILED(cached_tex_->QueryInterface(__uuidof(IDXGISurface1), reinterpret_cast<void**>(&surf))) || !surf) return;
    HDC hdc = nullptr;
    if (SUCCEEDED(surf->GetDC(FALSE, &hdc)) && hdc) {
        DrawIconEx(hdc, x, y, ci.hCursor, 0, 0, 0, nullptr, DI_NORMAL);
        RECT dirty{std::max(0, x), std::max(0, y), std::min(static_cast<int>(width_), x + cw),
                   std::min(static_cast<int>(height_), y + ch)};
        surf->ReleaseDC(&dirty);
    }
    surf->Release();
}

void ScreenCapture::ReleaseDuplication() {
    if (dupl_) {
        dupl_->Release();
        dupl_ = nullptr;
    }
}

void ScreenCapture::Shutdown() {
    needs_reopen_ = false;
    ReleaseDuplication();
    for (auto*& t : synth_src_) {
        if (t) t->Release();
        t = nullptr;
    }
    if (cached_tex_) {
        cached_tex_->Release();
        cached_tex_ = nullptr;
    }
    if (context_) {
        context_->Release();
        context_ = nullptr;
    }
    if (device_) {
        device_->Release();
        device_ = nullptr;
    }
    has_cached_frame_ = false;
    width_ = height_ = 0;
}

bool ScreenCapture::AcquireFrame(ID3D11Texture2D** out_tex, uint32_t timeout_ms, bool& out_new_frame) {
    out_new_frame = false;
    if (!out_tex) return false;
    *out_tex = nullptr;
    if (g_simulated_device_lost.load() > 0 && g_simulated_device_lost.fetch_sub(1) > 0) needs_reopen_ = true;
    if (!device_) needs_reopen_ = true; // a última tentativa de reabrir falhou: continua pedindo
    if (needs_reopen_) return false; // dispositivo perdido: nada volta até reabrir
    if (synth_src_[0]) return AcquireSynthetic(out_tex, out_new_frame);

    if (!dupl_) {
        // Sem duplicação (área de trabalho segura do UAC, tela de bloqueio, jogo trocando de modo): tenta recriar
        // no máximo 4x por segundo em vez de a cada quadro (até 120 DuplicateOutput/s à toa), e enquanto isso
        // devolve o último quadro, para quem entra ou pede quadro-chave ver a imagem congelada e não tela preta
        const uint32_t now_ms = static_cast<uint32_t>(GetTickCount64());
        if (last_dupl_retry_ms_ == 0 || (now_ms - last_dupl_retry_ms_) >= 250u) {
            last_dupl_retry_ms_ = now_ms;
            if (!InitDuplicationOnly() && device_ && device_->GetDeviceRemovedReason() != S_OK) needs_reopen_ = true;
        }
        if (!dupl_) {
            if (has_cached_frame_ && cached_tex_) {
                *out_tex = cached_tex_;
                return true;
            }
            return false;
        }
    }

    IDXGIResource* desktop_res = nullptr;
    DXGI_OUTDUPL_FRAME_INFO frame_info{};
    const uint32_t wait_ms = has_cached_frame_ ? timeout_ms : std::max<uint32_t>(timeout_ms, 50u);
    HRESULT hr = dupl_->AcquireNextFrame(wait_ms, &frame_info, &desktop_res);
    if (IsDeviceGoneHr(hr)) {
        // Antes caía no "falhou" e devolvia nada para sempre: a transmissão congelava sem aviso
        needs_reopen_ = true;
        return false;
    }

    if (hr == DXGI_ERROR_WAIT_TIMEOUT) {
        if (has_cached_frame_ && cached_tex_) {
            *out_tex = cached_tex_;
            return true;
        }
        return false;
    }

    if (hr == DXGI_ERROR_ACCESS_LOST || hr == DXGI_ERROR_INVALID_CALL) {
        // Troca de modo de tela cheia, mudança de resolução ou área de trabalho segura do UAC
        last_dupl_retry_ms_ = static_cast<uint32_t>(GetTickCount64());
        InitDuplicationOnly();
        if (has_cached_frame_ && cached_tex_) {
            *out_tex = cached_tex_;
            return true;
        }
        return false;
    }

    if (FAILED(hr) || !desktop_res) {
        return false;
    }

    ID3D11Texture2D* acquired_tex = nullptr;
    hr = desktop_res->QueryInterface(__uuidof(ID3D11Texture2D), reinterpret_cast<void**>(&acquired_tex));
    desktop_res->Release();

    if (SUCCEEDED(hr) && acquired_tex) {
        D3D11_TEXTURE2D_DESC ad{};
        acquired_tex->GetDesc(&ad);
        D3D11_TEXTURE2D_DESC cd{};
        if (cached_tex_) cached_tex_->GetDesc(&cd);
        if (ad.Width != width_ || ad.Height != height_ || !cached_tex_ || cd.Format != ad.Format) {
            width_ = ad.Width;
            height_ = ad.Height;
            CreateCachedTexture(ad.Format);
        }
        if (cached_tex_) {
            context_->CopyResource(cached_tex_, acquired_tex);
            DrawCursorOverlay();
            has_cached_frame_ = true;
            out_new_frame = true;
            *out_tex = cached_tex_;
        }
        acquired_tex->Release();
    }

    dupl_->ReleaseFrame();
    return (*out_tex != nullptr);
}

} // namespace velox
