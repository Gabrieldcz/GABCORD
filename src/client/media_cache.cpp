#include "client/media_cache.hpp"
#include "common/app_paths.hpp"
#include "common/protocol.hpp"

#include <commdlg.h>
#include <objbase.h>
#include <propidl.h>
#include <shellapi.h>
#include <wincodec.h>

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <fstream>

namespace velox {

namespace {

template <typename T>
struct ComPtr {
    T* p = nullptr;
    ComPtr() = default;
    ~ComPtr() { Reset(); }
    ComPtr(const ComPtr&) = delete;
    ComPtr& operator=(const ComPtr&) = delete;
    void Reset() {
        if (p) {
            p->Release();
            p = nullptr;
        }
    }
    T** Put() {
        Reset();
        return &p;
    }
    T* operator->() const { return p; }
    explicit operator bool() const { return p != nullptr; }
};

std::wstring Utf8ToWide(const std::string& s) {
    if (s.empty()) return {};
    int n = MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), nullptr, 0);
    if (n <= 0) return {};
    std::wstring out(static_cast<size_t>(n), L'\0');
    MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), out.data(), n);
    return out;
}

std::string WideToUtf8(const wchar_t* ws) {
    if (!ws || !*ws) return {};
    int n = WideCharToMultiByte(CP_UTF8, 0, ws, -1, nullptr, 0, nullptr, nullptr);
    if (n <= 1) return {};
    std::string out(static_cast<size_t>(n - 1), '\0');
    WideCharToMultiByte(CP_UTF8, 0, ws, -1, out.data(), n, nullptr, nullptr);
    return out;
}

bool ReadWholeFileWide(const std::wstring& wpath, size_t max_bytes, std::vector<uint8_t>& out, std::string& out_err) {
    HANDLE h = CreateFileW(wpath.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE,
                           nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE) {
        out_err = "Não foi possível abrir o arquivo selecionado.";
        return false;
    }
    LARGE_INTEGER fsz{};
    if (!GetFileSizeEx(h, &fsz) || fsz.QuadPart <= 0) {
        CloseHandle(h);
        out_err = "Arquivo vazio ou inválido.";
        return false;
    }
    if (static_cast<uint64_t>(fsz.QuadPart) > max_bytes) {
        CloseHandle(h);
        out_err = "Arquivo muito grande.";
        return false;
    }

    out.resize(static_cast<size_t>(fsz.QuadPart));
    size_t total = 0;
    while (total < out.size()) {
        DWORD chunk = static_cast<DWORD>(std::min<size_t>(out.size() - total, 1u << 20));
        DWORD got = 0;
        if (!ReadFile(h, out.data() + total, chunk, &got, nullptr) || got == 0) {
            CloseHandle(h);
            out.clear();
            out_err = "Erro ao ler o arquivo.";
            return false;
        }
        total += got;
    }
    CloseHandle(h);
    return true;
}

bool ReadMetadataUInt(IWICMetadataQueryReader* reader, const wchar_t* query, uint32_t& out_val) {
    if (!reader) return false;
    PROPVARIANT pv;
    PropVariantInit(&pv);
    HRESULT hr = reader->GetMetadataByName(query, &pv);
    bool ok = false;
    if (SUCCEEDED(hr)) {
        switch (pv.vt) {
            case VT_UI1: out_val = pv.bVal; ok = true; break;
            case VT_UI2: out_val = pv.uiVal; ok = true; break;
            case VT_UI4: out_val = pv.ulVal; ok = true; break;
            case VT_I2:  out_val = (pv.iVal >= 0) ? static_cast<uint32_t>(pv.iVal) : 0u; ok = true; break;
            case VT_I4:  out_val = (pv.lVal >= 0) ? static_cast<uint32_t>(pv.lVal) : 0u; ok = true; break;
            default: break;
        }
    }
    PropVariantClear(&pv);
    return ok;
}

// Recorte + redimensionamento de alta qualidade de [u0..u1] x [v0..v1] normalizados para dst_w x dst_h.
// Usa filtro box com supersampling ao reduzir muito, para fotos 4K continuarem bem nítidas.
void CropResizeRgba(const uint8_t* src, uint32_t src_w, uint32_t src_h,
                    double u0, double v0, double u1, double v1,
                    uint32_t dst_w, uint32_t dst_h, std::vector<uint8_t>& dst) {
    dst.resize(static_cast<size_t>(dst_w) * dst_h * 4);
    if (!src || src_w == 0 || src_h == 0 || dst_w == 0 || dst_h == 0) return;

    u0 = std::clamp(u0, 0.0, 0.999);
    v0 = std::clamp(v0, 0.0, 0.999);
    u1 = std::clamp(u1, u0 + 0.001, 1.0);
    v1 = std::clamp(v1, v0 + 0.001, 1.0);

    const double crop_x = u0 * static_cast<double>(src_w);
    const double crop_y = v0 * static_cast<double>(src_h);
    const double crop_w = (u1 - u0) * static_cast<double>(src_w);
    const double crop_h = (v1 - v0) * static_cast<double>(src_h);

    const double sx_step = crop_w / static_cast<double>(dst_w);
    const double sy_step = crop_h / static_cast<double>(dst_h);

    auto sample_bilinear = [&](double fx, double fy, double out_rgba[4]) {
        fx = std::clamp(fx, 0.0, static_cast<double>(src_w - 1));
        fy = std::clamp(fy, 0.0, static_cast<double>(src_h - 1));
        uint32_t x0 = static_cast<uint32_t>(fx);
        uint32_t y0 = static_cast<uint32_t>(fy);
        uint32_t x1 = std::min(x0 + 1, src_w - 1);
        uint32_t y1 = std::min(y0 + 1, src_h - 1);
        const double wx = fx - static_cast<double>(x0);
        const double wy = fy - static_cast<double>(y0);

        const uint8_t* p00 = src + (static_cast<size_t>(y0) * src_w + x0) * 4;
        const uint8_t* p10 = src + (static_cast<size_t>(y0) * src_w + x1) * 4;
        const uint8_t* p01 = src + (static_cast<size_t>(y1) * src_w + x0) * 4;
        const uint8_t* p11 = src + (static_cast<size_t>(y1) * src_w + x1) * 4;

        const double w00 = (1.0 - wx) * (1.0 - wy);
        const double w10 = wx * (1.0 - wy);
        const double w01 = (1.0 - wx) * wy;
        const double w11 = wx * wy;
        for (int c = 0; c < 4; ++c) {
            out_rgba[c] = p00[c] * w00 + p10[c] * w10 + p01[c] * w01 + p11[c] * w11;
        }
    };

    const int ss_x = (sx_step > 3.5) ? 3 : ((sx_step > 1.75) ? 2 : 1);
    const int ss_y = (sy_step > 3.5) ? 3 : ((sy_step > 1.75) ? 2 : 1);
    const double inv_ss = 1.0 / static_cast<double>(ss_x * ss_y);

    for (uint32_t y = 0; y < dst_h; ++y) {
        for (uint32_t x = 0; x < dst_w; ++x) {
            double acc[4] = { 0.0, 0.0, 0.0, 0.0 };
            for (int iy = 0; iy < ss_y; ++iy) {
                const double oy = (static_cast<double>(iy) + 0.5) / static_cast<double>(ss_y);
                const double fy = crop_y + (static_cast<double>(y) + oy) * sy_step - 0.5;
                for (int ix = 0; ix < ss_x; ++ix) {
                    const double ox = (static_cast<double>(ix) + 0.5) / static_cast<double>(ss_x);
                    const double fx = crop_x + (static_cast<double>(x) + ox) * sx_step - 0.5;
                    double tap[4];
                    sample_bilinear(fx, fy, tap);
                    for (int c = 0; c < 4; ++c) acc[c] += tap[c];
                }
            }
            uint8_t* out_px = dst.data() + (static_cast<size_t>(y) * dst_w + x) * 4;
            for (int c = 0; c < 4; ++c) {
                out_px[c] = static_cast<uint8_t>(std::clamp(std::lround(acc[c] * inv_ss), 0L, 255L));
            }
        }
    }
}

// Recorte de cobertura bilinear de alta qualidade + redimensionamento (mapeia o recorte central com proporção de src em dst_w x dst_h)
void CoverCropResizeRgba(const uint8_t* src, uint32_t src_w, uint32_t src_h,
                         uint32_t dst_w, uint32_t dst_h, std::vector<uint8_t>& dst) {
    if (!src || src_w == 0 || src_h == 0 || dst_w == 0 || dst_h == 0) {
        dst.resize(static_cast<size_t>(dst_w) * dst_h * 4);
        return;
    }
    const double src_aspect = static_cast<double>(src_w) / static_cast<double>(src_h);
    const double dst_aspect = static_cast<double>(dst_w) / static_cast<double>(dst_h);

    double u0 = 0.0, v0 = 0.0, u1 = 1.0, v1 = 1.0;
    if (src_aspect > dst_aspect) {
        double frac = dst_aspect / src_aspect;
        u0 = (1.0 - frac) * 0.5;
        u1 = u0 + frac;
    } else if (src_aspect < dst_aspect) {
        double frac = src_aspect / dst_aspect;
        v0 = (1.0 - frac) * 0.5;
        v1 = v0 + frac;
    }
    CropResizeRgba(src, src_w, src_h, u0, v0, u1, v1, dst_w, dst_h, dst);
}

void ApplyCircularAlphaMask(std::vector<uint8_t>& rgba, uint32_t w, uint32_t h) {
    if (w == 0 || h == 0 || rgba.size() < static_cast<size_t>(w) * h * 4) return;
    const float cx = (static_cast<float>(w) - 1.0f) * 0.5f;
    const float cy = (static_cast<float>(h) - 1.0f) * 0.5f;
    const float radius = std::min(cx, cy) - 0.5f;
    const float feather = 1.25f;

    for (uint32_t y = 0; y < h; ++y) {
        const float dy = static_cast<float>(y) - cy;
        for (uint32_t x = 0; x < w; ++x) {
            const float dx = static_cast<float>(x) - cx;
            const float dist = std::sqrt(dx * dx + dy * dy);
            uint8_t& a = rgba[(static_cast<size_t>(y) * w + x) * 4 + 3];
            if (dist >= radius + feather) {
                a = 0;
            } else if (dist > radius - feather) {
                float t = std::clamp((radius + feather - dist) / (2.0f * feather), 0.0f, 1.0f);
                a = static_cast<uint8_t>(std::lround(static_cast<float>(a) * t));
            }
        }
    }
}

// Foto de celular é gravada deitada, com uma anotação (EXIF) dizendo para girar. Sem ler isso ela aparecia de lado
void OrientPixels(std::vector<uint8_t>& px, uint32_t& w, uint32_t& h, uint32_t orientation) {
    if (orientation < 2 || orientation > 8) return;
    const bool swap = orientation >= 5;
    const uint32_t nw = swap ? h : w, nh = swap ? w : h;
    std::vector<uint8_t> out(px.size());
    for (uint32_t y = 0; y < h; ++y) {
        for (uint32_t x = 0; x < w; ++x) {
            uint32_t nx = x, ny = y;
            switch (orientation) {
                case 2: nx = w - 1 - x; break;
                case 3: nx = w - 1 - x; ny = h - 1 - y; break;
                case 4: ny = h - 1 - y; break;
                case 5: nx = y; ny = x; break;
                case 6: nx = h - 1 - y; ny = x; break;
                case 7: nx = h - 1 - y; ny = w - 1 - x; break;
                default: nx = y; ny = w - 1 - x; break;
            }
            std::memcpy(out.data() + (static_cast<size_t>(ny) * nw + nx) * 4u, px.data() + (static_cast<size_t>(y) * w + x) * 4u, 4);
        }
    }
    px.swap(out);
    w = nw;
    h = nh;
}

constexpr uint64_t kMaxDecodePixels = 200'000'000ull;

// Pixels RGBA da foto já em pé, com o lado maior em até max_side. Reduz lendo por faixas: abrir uma foto de
// 48 megapixels inteira pedia 190 MB de uma vez
bool LoadUprightRgba(IWICImagingFactory* factory, IWICBitmapFrameDecode* frame, uint32_t max_side,
                     uint32_t& w, uint32_t& h, std::vector<uint8_t>& px) {
    UINT sw = 0, sh = 0;
    if (FAILED(frame->GetSize(&sw, &sh)) || sw == 0 || sh == 0 || sw > 32768 || sh > 32768) return false;
    // Bomba de imagem: um PNG de 700 KB pode dizer 30000x30000 e prender a CPU por 10 s no "copiar imagem" do chat.
    // 200 megapixels cobre a foto do maior celular (16320x12240)
    if (static_cast<uint64_t>(sw) * sh > kMaxDecodePixels) return false;
    uint32_t orientation = 1;
    {
        ComPtr<IWICMetadataQueryReader> meta;
        if (SUCCEEDED(frame->GetMetadataQueryReader(meta.Put())) && meta) ReadMetadataUInt(meta.p, L"/app1/ifd/{ushort=274}", orientation);
    }
    w = sw;
    h = sh;
    if (sw > max_side || sh > max_side) {
        const double sc = static_cast<double>(max_side) / std::max(sw, sh);
        w = std::clamp<uint32_t>(static_cast<uint32_t>(std::lround(sw * sc)), 1u, max_side);
        h = std::clamp<uint32_t>(static_cast<uint32_t>(std::lround(sh * sc)), 1u, max_side);
    }
    ComPtr<IWICFormatConverter> pre, conv;
    ComPtr<IWICBitmapScaler> scaler;
    if (FAILED(factory->CreateFormatConverter(conv.Put()))) return false;
    IWICBitmapSource* src = frame;
    if (w != sw || h != sh) {
        // Reduz com o alfa multiplicado: senão a borda do desenho transparente escurece
        if (FAILED(factory->CreateFormatConverter(pre.Put())) || FAILED(factory->CreateBitmapScaler(scaler.Put())) ||
            FAILED(pre->Initialize(frame, GUID_WICPixelFormat32bppPRGBA, WICBitmapDitherTypeNone, nullptr, 0.0, WICBitmapPaletteTypeCustom)) ||
            FAILED(scaler->Initialize(pre.p, w, h, WICBitmapInterpolationModeFant))) {
            return false;
        }
        src = scaler.p;
    }
    if (FAILED(conv->Initialize(src, GUID_WICPixelFormat32bppRGBA, WICBitmapDitherTypeNone, nullptr, 0.0, WICBitmapPaletteTypeCustom))) return false;
    px.resize(static_cast<size_t>(w) * h * 4u);
    if (FAILED(conv->CopyPixels(nullptr, w * 4u, static_cast<UINT>(px.size()), px.data()))) return false;
    OrientPixels(px, w, h, orientation);
    return true;
}

// JPEG sem transparência (miniatura de foto) ou PNG
bool EncodeRgbaImage(IWICImagingFactory* factory, const uint8_t* rgba, uint32_t w, uint32_t h, bool jpeg,
                     std::vector<uint8_t>& out_png) {
    if (!factory || !rgba || w == 0 || h == 0) return false;

    // Converte RGBA -> BGRA (PNG) ou BGR (JPEG) para o encoder do WIC
    const size_t bpp = jpeg ? 3 : 4;
    const size_t count = static_cast<size_t>(w) * h;
    std::vector<uint8_t> bgra(count * bpp);
    for (size_t i = 0; i < count; ++i) {
        uint8_t* d = bgra.data() + i * bpp;
        const uint8_t* p = rgba + i * 4;
        d[0] = p[2];
        d[1] = p[1];
        d[2] = p[0];
        if (!jpeg) d[3] = p[3];
    }

    ComPtr<IStream> mem_stream;
    if (FAILED(CreateStreamOnHGlobal(nullptr, TRUE, mem_stream.Put())) || !mem_stream) return false;

    ComPtr<IWICBitmapEncoder> encoder;
    if (FAILED(factory->CreateEncoder(jpeg ? GUID_ContainerFormatJpeg : GUID_ContainerFormatPng, nullptr, encoder.Put())) || !encoder) return false;
    if (FAILED(encoder->Initialize(mem_stream.p, WICBitmapEncoderNoCache))) return false;

    ComPtr<IWICBitmapFrameEncode> frame;
    ComPtr<IPropertyBag2> props;
    if (FAILED(encoder->CreateNewFrame(frame.Put(), props.Put())) || !frame) return false;
    if (jpeg && props) {
        PROPBAG2 opt{};
        wchar_t name[] = L"ImageQuality";
        opt.pstrName = name;
        VARIANT v{};
        v.vt = VT_R4;
        v.fltVal = 0.88f;
        props->Write(1, &opt, &v);
    }
    if (FAILED(frame->Initialize(props.p))) return false;
    if (FAILED(frame->SetSize(w, h))) return false;

    WICPixelFormatGUID fmt = jpeg ? GUID_WICPixelFormat24bppBGR : GUID_WICPixelFormat32bppBGRA;
    if (FAILED(frame->SetPixelFormat(&fmt))) return false;
    if (FAILED(frame->WritePixels(h, w * static_cast<UINT>(bpp), static_cast<UINT>(bgra.size()), bgra.data()))) return false;
    if (FAILED(frame->Commit())) return false;
    if (FAILED(encoder->Commit())) return false;

    STATSTG stat{};
    if (FAILED(mem_stream->Stat(&stat, STATFLAG_NONAME)) || stat.cbSize.QuadPart == 0) return false;

    LARGE_INTEGER zero{};
    mem_stream->Seek(zero, STREAM_SEEK_SET, nullptr);
    out_png.resize(static_cast<size_t>(stat.cbSize.QuadPart));
    ULONG read_bytes = 0;
    if (FAILED(mem_stream->Read(out_png.data(), static_cast<ULONG>(out_png.size()), &read_bytes))) {
        out_png.clear();
        return false;
    }
    out_png.resize(read_bytes);
    return !out_png.empty();
}

bool EncodeRgbaToPngBytes(IWICImagingFactory* factory, const uint8_t* rgba, uint32_t w, uint32_t h, std::vector<uint8_t>& out_png) {
    return EncodeRgbaImage(factory, rgba, w, h, false, out_png);
}

bool EncodeFramesToGifBytes(IWICImagingFactory* factory, const std::vector<DecodedMediaFrame>& frames,
                            std::vector<uint8_t>& out_gif) {
    out_gif.clear();
    if (!factory || frames.empty() || frames[0].width == 0 || frames[0].height == 0) return false;

    ComPtr<IStream> mem_stream;
    if (FAILED(CreateStreamOnHGlobal(nullptr, TRUE, mem_stream.Put())) || !mem_stream) return false;

    ComPtr<IWICBitmapEncoder> encoder;
    if (FAILED(factory->CreateEncoder(GUID_ContainerFormatGif, nullptr, encoder.Put())) || !encoder) return false;
    if (FAILED(encoder->Initialize(mem_stream.p, WICBitmapEncoderNoCache))) return false;

    // Grava a extensão de aplicação NETSCAPE2.0 de loop infinito
    {
        ComPtr<IWICMetadataQueryWriter> emeta;
        if (SUCCEEDED(encoder->GetMetadataQueryWriter(emeta.Put())) && emeta) {
            BYTE app_bytes[11] = { 'N','E','T','S','C','A','P','E','2','.','0' };
            PROPVARIANT pv_app;
            PropVariantInit(&pv_app);
            pv_app.vt = VT_UI1 | VT_VECTOR;
            pv_app.caub.cElems = sizeof(app_bytes);
            pv_app.caub.pElems = app_bytes;
            emeta->SetMetadataByName(L"/appext/application", &pv_app);

            BYTE data_bytes[4] = { 3, 1, 0, 0 }; // contagem de loops = 0 (infinito)
            PROPVARIANT pv_data;
            PropVariantInit(&pv_data);
            pv_data.vt = VT_UI1 | VT_VECTOR;
            pv_data.caub.cElems = sizeof(data_bytes);
            pv_data.caub.pElems = data_bytes;
            emeta->SetMetadataByName(L"/appext/data", &pv_data);
        }
    }

    for (const auto& df : frames) {
        if (df.width == 0 || df.height == 0 || df.rgba.size() < static_cast<size_t>(df.width) * df.height * 4u) continue;
        std::vector<uint8_t> bgra(static_cast<size_t>(df.width) * df.height * 4u);
        for (size_t i = 0; i < bgra.size(); i += 4) {
            bgra[i + 0] = df.rgba[i + 2];
            bgra[i + 1] = df.rgba[i + 1];
            bgra[i + 2] = df.rgba[i + 0];
            bgra[i + 3] = df.rgba[i + 3];
        }

        ComPtr<IWICBitmap> bmp;
        if (FAILED(factory->CreateBitmapFromMemory(df.width, df.height, GUID_WICPixelFormat32bppBGRA,
                                                   df.width * 4u, static_cast<UINT>(bgra.size()),
                                                   bgra.data(), bmp.Put())) || !bmp) {
            return false;
        }
        ComPtr<IWICPalette> pal;
        if (FAILED(factory->CreatePalette(pal.Put())) || !pal) return false;
        if (FAILED(pal->InitializeFromBitmap(bmp.p, 255, TRUE))) return false;

        ComPtr<IWICFormatConverter> conv;
        if (FAILED(factory->CreateFormatConverter(conv.Put())) || !conv) return false;
        if (FAILED(conv->Initialize(bmp.p, GUID_WICPixelFormat8bppIndexed, WICBitmapDitherTypeErrorDiffusion,
                                    pal.p, 50.0, WICBitmapPaletteTypeCustom))) {
            return false;
        }

        ComPtr<IWICBitmapFrameEncode> fenc;
        if (FAILED(encoder->CreateNewFrame(fenc.Put(), nullptr)) || !fenc) return false;
        if (FAILED(fenc->Initialize(nullptr))) return false;
        if (FAILED(fenc->SetSize(df.width, df.height))) return false;
        {
            ComPtr<IWICMetadataQueryWriter> fmeta;
            if (SUCCEEDED(fenc->GetMetadataQueryWriter(fmeta.Put())) && fmeta) {
                PROPVARIANT pv_delay;
                PropVariantInit(&pv_delay);
                pv_delay.vt = VT_UI2;
                pv_delay.uiVal = static_cast<USHORT>(std::clamp<uint32_t>(df.delay_ms / 10u, 2u, 500u));
                fmeta->SetMetadataByName(L"/grctlext/Delay", &pv_delay);

                PROPVARIANT pv_disp;
                PropVariantInit(&pv_disp);
                pv_disp.vt = VT_UI1;
                pv_disp.bVal = 2; // Restaura o fundo
                fmeta->SetMetadataByName(L"/grctlext/Disposal", &pv_disp);
            }
        }
        if (FAILED(fenc->SetPalette(pal.p))) return false;
        WICPixelFormatGUID pfmt = GUID_WICPixelFormat8bppIndexed;
        if (FAILED(fenc->SetPixelFormat(&pfmt))) return false;
        if (FAILED(fenc->WriteSource(conv.p, nullptr))) return false;
        if (FAILED(fenc->Commit())) return false;
    }

    if (FAILED(encoder->Commit())) return false;

    STATSTG stat{};
    if (FAILED(mem_stream->Stat(&stat, STATFLAG_NONAME)) || stat.cbSize.QuadPart == 0) return false;
    LARGE_INTEGER zero{};
    mem_stream->Seek(zero, STREAM_SEEK_SET, nullptr);
    out_gif.resize(static_cast<size_t>(stat.cbSize.QuadPart));
    ULONG read_bytes = 0;
    if (FAILED(mem_stream->Read(out_gif.data(), static_cast<ULONG>(out_gif.size()), &read_bytes))) {
        out_gif.clear();
        return false;
    }
    out_gif.resize(read_bytes);
    return !out_gif.empty();
}

} // namespace

std::string ComputeMediaHashHex(const uint8_t* data, size_t len) {
    if (!data || len == 0) return {};
    uint64_t h = 14695981039346656037ULL;
    for (size_t i = 0; i < len; ++i) {
        h ^= static_cast<uint64_t>(data[i]);
        h *= 1099511628211ULL;
    }
    char buf[24];
    std::snprintf(buf, sizeof(buf), "%016llx", static_cast<unsigned long long>(h));
    return buf;
}

std::string MediaBase64Encode(const uint8_t* data, size_t len) {
    static const char kTbl[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    if (!data || len == 0) return {};
    std::string out;
    out.reserve(((len + 2) / 3) * 4);
    for (size_t i = 0; i < len; i += 3) {
        uint32_t v = static_cast<uint32_t>(data[i]) << 16;
        if (i + 1 < len) v |= static_cast<uint32_t>(data[i + 1]) << 8;
        if (i + 2 < len) v |= static_cast<uint32_t>(data[i + 2]);
        out.push_back(kTbl[(v >> 18) & 0x3F]);
        out.push_back(kTbl[(v >> 12) & 0x3F]);
        out.push_back((i + 1 < len) ? kTbl[(v >> 6) & 0x3F] : '=');
        out.push_back((i + 2 < len) ? kTbl[v & 0x3F] : '=');
    }
    return out;
}

bool MediaBase64Decode(const std::string& b64, std::vector<uint8_t>& out) {
    out.clear();
    if (b64.empty()) return true;

    // Acumulador sem sinal mantendo só os bits pendentes: o int de antes crescia sem limite e estourava
    // (comportamento indefinido) logo nos primeiros caracteres de toda foto recebida
    uint32_t val = 0;
    int valb = -8;
    out.reserve((b64.size() * 3) / 4);
    for (unsigned char c : b64) {
        int d = -1;
        if (c >= 'A' && c <= 'Z') d = c - 'A';
        else if (c >= 'a' && c <= 'z') d = c - 'a' + 26;
        else if (c >= '0' && c <= '9') d = c - '0' + 52;
        else if (c == '+') d = 62;
        else if (c == '/') d = 63;
        else if (c == '=') break;
        else if (c == '\r' || c == '\n' || c == ' ') continue;
        else return false;

        val = ((val << 6) | static_cast<uint32_t>(d)) & 0xFFFFu;
        valb += 6;
        if (valb >= 0) {
            out.push_back(static_cast<uint8_t>((val >> valb) & 0xFF));
            valb -= 8;
        }
    }
    return true;
}

bool IsGifBytes(const uint8_t* data, size_t len) {
    if (!data || len < 6) return false;
    return (std::memcmp(data, "GIF87a", 6) == 0) || (std::memcmp(data, "GIF89a", 6) == 0);
}

bool OpenImageFileDialog(HWND owner, std::string& out_utf8_path) {
    out_utf8_path.clear();
    wchar_t file_buf[MAX_PATH * 4]{};
    OPENFILENAMEW ofn{};
    ofn.lStructSize = sizeof(ofn);
    ofn.hwndOwner = owner;
    ofn.lpstrFilter =
        L"Imagens e GIFs (*.png;*.jpg;*.jpeg;*.gif;*.bmp)\0*.png;*.jpg;*.jpeg;*.gif;*.bmp\0"
        L"GIF animado (*.gif)\0*.gif\0"
        L"Todos os arquivos (*.*)\0*.*\0\0";
    ofn.lpstrFile = file_buf;
    ofn.nMaxFile = static_cast<DWORD>(sizeof(file_buf) / sizeof(wchar_t));
    ofn.lpstrTitle = L"Escolher imagem ou GIF";
    ofn.Flags = OFN_EXPLORER | OFN_FILEMUSTEXIST | OFN_PATHMUSTEXIST | OFN_NOCHANGEDIR | OFN_HIDEREADONLY;

    if (!GetOpenFileNameW(&ofn)) {
        return false;
    }
    out_utf8_path = WideToUtf8(file_buf);
    return !out_utf8_path.empty();
}

bool OpenAnyFilesDialog(HWND owner, std::vector<std::string>& out_utf8_paths) {
    out_utf8_paths.clear();
    std::vector<wchar_t> file_buf(65536, L'\0');
    OPENFILENAMEW ofn{};
    ofn.lStructSize = sizeof(ofn);
    ofn.hwndOwner = owner;
    ofn.lpstrFilter =
        L"Todos os arquivos (*.*)\0*.*\0"
        L"Imagens e GIFs (*.png;*.jpg;*.jpeg;*.gif;*.bmp;*.webp)\0*.png;*.jpg;*.jpeg;*.gif;*.bmp;*.webp\0"
        L"Vídeos e áudios (*.mp4;*.mkv;*.mov;*.webm;*.mp3;*.wav;*.flac)\0*.mp4;*.mkv;*.mov;*.webm;*.mp3;*.wav;*.flac\0"
        L"Compactados (*.zip;*.rar;*.7z)\0*.zip;*.rar;*.7z\0\0";
    ofn.lpstrFile = file_buf.data();
    ofn.nMaxFile = static_cast<DWORD>(file_buf.size());
    ofn.lpstrTitle = L"Enviar arquivo(s) no chat";
    ofn.Flags = OFN_EXPLORER | OFN_ALLOWMULTISELECT | OFN_FILEMUSTEXIST | OFN_PATHMUSTEXIST |
                OFN_NOCHANGEDIR | OFN_HIDEREADONLY;

    if (!GetOpenFileNameW(&ofn)) {
        return false;
    }

    const wchar_t* p = file_buf.data();
    std::wstring first(p);
    if (first.empty()) return false;
    p += first.size() + 1;
    if (*p == L'\0') {
        out_utf8_paths.push_back(WideToUtf8(first.c_str()));
    } else {
        while (*p != L'\0') {
            std::wstring name(p);
            std::wstring full = first;
            if (!full.empty() && full.back() != L'\\' && full.back() != L'/') full.push_back(L'\\');
            full += name;
            out_utf8_paths.push_back(WideToUtf8(full.c_str()));
            p += name.size() + 1;
        }
    }
    return !out_utf8_paths.empty();
}

bool SaveFileAsDialog(HWND owner, const std::string& default_filename, std::string& out_utf8_path) {
    out_utf8_path.clear();
    std::wstring wdef = Utf8ToWide(SanitizeAttachmentFilename(default_filename));
    wchar_t file_buf[MAX_PATH * 4]{};
    wcsncpy_s(file_buf, wdef.c_str(), _TRUNCATE);

    OPENFILENAMEW ofn{};
    ofn.lStructSize = sizeof(ofn);
    ofn.hwndOwner = owner;
    ofn.lpstrFilter = L"Todos os arquivos (*.*)\0*.*\0\0";
    ofn.lpstrFile = file_buf;
    ofn.nMaxFile = static_cast<DWORD>(sizeof(file_buf) / sizeof(wchar_t));
    ofn.lpstrTitle = L"Salvar arquivo como";
    ofn.Flags = OFN_EXPLORER | OFN_OVERWRITEPROMPT | OFN_PATHMUSTEXIST | OFN_NOCHANGEDIR;

    if (!GetSaveFileNameW(&ofn)) {
        return false;
    }
    out_utf8_path = WideToUtf8(file_buf);
    return !out_utf8_path.empty();
}

// O histórico do Windows e os gerenciadores de área de transferência seguram ela por um instante a cada cópia
static bool OpenClipboardRetry(HWND owner) {
    for (int i = 0; i < 15; ++i) {
        if (OpenClipboard(owner)) return true;
        Sleep(10);
    }
    return false;
}

bool CopyTextToClipboard(HWND owner, const std::string& utf8) {
    const std::wstring ws = Utf8ToWide(utf8);
    const size_t bytes = (ws.size() + 1) * sizeof(wchar_t);
    HGLOBAL mem = GlobalAlloc(GMEM_MOVEABLE, bytes);
    if (!mem) return false;
    if (void* p = GlobalLock(mem)) {
        std::memcpy(p, ws.c_str(), bytes);
        GlobalUnlock(mem);
        if (OpenClipboardRetry(owner)) {
            EmptyClipboard();
            const bool ok = SetClipboardData(CF_UNICODETEXT, mem) != nullptr;
            CloseClipboard();
            if (ok) return true;
        }
    }
    GlobalFree(mem);
    return false;
}

bool ClipboardHasAttachment() {
    if (IsClipboardFormatAvailable(CF_HDROP)) return true;
    return IsClipboardFormatAvailable(CF_DIB) && !IsClipboardFormatAvailable(CF_UNICODETEXT);
}

// Pasta vai junto na lista: quem recebe diz que é pasta e que precisa compactar (antes ela sumia sem aviso)
std::vector<std::string> PathsFromDrop(HDROP drop) {
    std::vector<std::string> out;
    const UINT count = drop ? std::min(DragQueryFileW(drop, 0xFFFFFFFFu, nullptr, 0), 200u) : 0u;
    for (UINT i = 0; i < count; ++i) {
        const UINT len = DragQueryFileW(drop, i, nullptr, 0);
        if (len == 0 || len >= 32768u) continue;
        std::wstring path(len + 1, L'\0');
        DragQueryFileW(drop, i, path.data(), len + 1);
        out.push_back(WideToUtf8(path.c_str()));
    }
    return out;
}

bool ExtractClipboardAttachments(HWND owner, std::vector<std::string>& out_utf8_paths) {
    out_utf8_paths.clear();
    if (!OpenClipboardRetry(owner)) return false;

    // 1. Verifica arquivos copiados (CF_HDROP)
    if (HANDLE hdrop = GetClipboardData(CF_HDROP)) {
        out_utf8_paths = PathsFromDrop(static_cast<HDROP>(hdrop));
        CloseClipboard();
        return !out_utf8_paths.empty();
    }

    // 2. Verifica print / bitmap copiado (CF_DIB)
    if (HANDLE hdib = GetClipboardData(CF_DIB)) {
        const auto* hdr = static_cast<const BITMAPINFOHEADER*>(GlobalLock(hdib));
        SIZE_T dib_sz = GlobalSize(hdib);
        std::vector<uint8_t> rgba;
        uint32_t w = 0, h = 0;
        if (hdr && dib_sz >= sizeof(BITMAPINFOHEADER) && hdr->biSize >= sizeof(BITMAPINFOHEADER)) {
            int bw = hdr->biWidth;
            int bh = hdr->biHeight;
            bool top_down = (bh < 0);
            w = bw > 0 ? static_cast<uint32_t>(bw) : 0u;
            h = (bh < 0) ? static_cast<uint32_t>(-bh) : static_cast<uint32_t>(bh);
            const uint16_t bpp = hdr->biBitCount;
            if (w > 0 && h > 0 && w <= 8192 && h <= 8192 &&
                (bpp == 24 || bpp == 32) && (hdr->biCompression == BI_RGB || hdr->biCompression == BI_BITFIELDS)) {
                size_t extra_masks = (hdr->biCompression == BI_BITFIELDS && hdr->biSize == sizeof(BITMAPINFOHEADER)) ? 12u : 0u;
                size_t pal_bytes = static_cast<size_t>(hdr->biClrUsed) * 4u;
                size_t px_off = static_cast<size_t>(hdr->biSize) + extra_masks + pal_bytes;
                size_t stride = ((static_cast<size_t>(w) * (bpp / 8u)) + 3u) & ~3u;
                if (px_off + stride * h <= dib_sz) {
                    const uint8_t* src = reinterpret_cast<const uint8_t*>(hdr) + px_off;
                    rgba.resize(static_cast<size_t>(w) * h * 4u);
                    for (uint32_t y = 0; y < h; ++y) {
                        uint32_t sy = top_down ? y : (h - 1u - y);
                        const uint8_t* row = src + static_cast<size_t>(sy) * stride;
                        uint8_t* dst = rgba.data() + static_cast<size_t>(y) * w * 4u;
                        for (uint32_t x = 0; x < w; ++x) {
                            const uint8_t* sp = row + x * (bpp / 8u);
                            dst[x * 4 + 0] = sp[2];
                            dst[x * 4 + 1] = sp[1];
                            dst[x * 4 + 2] = sp[0];
                            dst[x * 4 + 3] = 255;
                        }
                    }
                }
            }
        }
        GlobalUnlock(hdib);
        CloseClipboard();

        if (!rgba.empty() && w > 0 && h > 0) {
            ComPtr<IWICImagingFactory> factory;
            if (SUCCEEDED(CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER,
                                           IID_PPV_ARGS(factory.Put()))) && factory) {
                std::vector<uint8_t> png_bytes;
                if (EncodeRgbaToPngBytes(factory.p, rgba.data(), w, h, png_bytes) && !png_bytes.empty()) {
                    std::string out_file = GetPastedDirUtf8() + "\\imagem_" + std::to_string(NowEpochMs()) + ".png";
                    if (WriteFileAtomicUtf8(out_file, png_bytes.data(), png_bytes.size())) {
                        out_utf8_paths.push_back(out_file);
                        return true;
                    }
                }
            }
        }
        return false;
    }

    CloseClipboard();
    return false;
}

std::vector<uint8_t> ImageBytesToDib(const uint8_t* bytes, size_t len) {
    ComPtr<IWICImagingFactory> factory;
    if (!bytes || len == 0 ||
        FAILED(CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(factory.Put()))) || !factory) {
        return {};
    }
    ComPtr<IWICStream> stream;
    ComPtr<IWICBitmapDecoder> decoder;
    ComPtr<IWICBitmapFrameDecode> frame;
    uint32_t w = 0, h = 0;
    std::vector<uint8_t> px;
    if (FAILED(factory->CreateStream(stream.Put())) ||
        FAILED(stream->InitializeFromMemory(const_cast<BYTE*>(bytes), static_cast<DWORD>(len))) ||
        FAILED(factory->CreateDecoderFromStream(stream.p, nullptr, WICDecodeMetadataCacheOnDemand, decoder.Put())) ||
        FAILED(decoder->GetFrame(0, frame.Put())) || !LoadUprightRgba(factory.p, frame.p, 8192u, w, h, px)) {
        return {};
    }
    const size_t stride = static_cast<size_t>(w) * 4u;

    std::vector<uint8_t> dib(sizeof(BITMAPINFOHEADER) + px.size());
    BITMAPINFOHEADER hdr{};
    hdr.biSize = sizeof(hdr);
    hdr.biWidth = static_cast<LONG>(w);
    hdr.biHeight = static_cast<LONG>(h); // positivo: de baixo para cima, o que todo programa lê
    hdr.biPlanes = 1;
    hdr.biBitCount = 32;
    hdr.biCompression = BI_RGB;
    hdr.biSizeImage = static_cast<DWORD>(px.size());
    std::memcpy(dib.data(), &hdr, sizeof(hdr));
    for (UINT y = 0; y < h; ++y) {
        const uint8_t* src = px.data() + stride * y;
        uint8_t* dst = dib.data() + sizeof(hdr) + stride * (h - 1 - y);
        for (UINT x = 0; x < w; ++x, src += 4, dst += 4) {
            const uint32_t a = src[3];
            for (int c = 0; c < 3; ++c) dst[c] = static_cast<uint8_t>((src[2 - c] * a + 255u * (255u - a) + 127u) / 255u);
            dst[3] = 255;
        }
    }
    return dib;
}

bool CopyImageToClipboard(HWND owner, const std::string& utf8_path, const std::vector<uint8_t>& fallback_bytes) {
    std::vector<uint8_t> raw, dib;
    std::string err;
    if (!utf8_path.empty() && ReadWholeFileWide(Utf8ToWide(utf8_path), 64u * 1024u * 1024u, raw, err)) {
        dib = ImageBytesToDib(raw.data(), raw.size());
    }
    if (dib.empty()) dib = ImageBytesToDib(fallback_bytes.data(), fallback_bytes.size());
    if (dib.empty() || !OpenClipboardRetry(owner)) return false;
    EmptyClipboard();
    bool ok = false;
    if (HGLOBAL mem = GlobalAlloc(GMEM_MOVEABLE, dib.size())) {
        if (void* p = GlobalLock(mem)) {
            std::memcpy(p, dib.data(), dib.size());
            GlobalUnlock(mem);
            ok = SetClipboardData(CF_DIB, mem) != nullptr;
        }
        if (!ok) GlobalFree(mem);
    }
    CloseClipboard();
    return ok;
}

bool IsImageFilename(const std::string& name) {
    const size_t dot = name.rfind('.');
    if (dot == std::string::npos) return false;
    std::string ext = name.substr(dot + 1);
    for (char& c : ext) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    for (const char* e : {"png", "jpg", "jpeg", "jfif", "gif", "bmp", "webp"}) if (ext == e) return true; // .jfif: foto do WhatsApp
    return false;
}

bool ReadFileBytes(const std::string& utf8_path, size_t max_bytes, std::vector<uint8_t>& out_bytes) {
    std::string err;
    return ReadWholeFileWide(Utf8ToWide(utf8_path), max_bytes, out_bytes, err);
}

bool PrepareChatPreviewForUpload(const std::string& utf8_path, std::vector<uint8_t>& out_bytes) {
    out_bytes.clear();
    std::wstring wpath = Utf8ToWide(utf8_path);
    if (wpath.empty()) return false;

    std::vector<uint8_t> raw;
    std::string dummy_err;
    if (!ReadWholeFileWide(wpath, 64u * 1024u * 1024u, raw, dummy_err) || raw.empty()) {
        return false;
    }

    if (IsGifBytes(raw.data(), raw.size())) {
        if (raw.size() <= 2u * 1024u * 1024u) {
            out_bytes = std::move(raw);
            return true;
        }
        // GIF grande demais: cai para a miniatura estática do quadro 0, para o chat ainda mostrar uma prévia
    }

    ComPtr<IWICImagingFactory> factory;
    if (FAILED(CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER,
                                IID_PPV_ARGS(factory.Put()))) || !factory) {
        return false;
    }
    ComPtr<IWICStream> stream;
    if (FAILED(factory->CreateStream(stream.Put())) || !stream) return false;
    if (FAILED(stream->InitializeFromMemory(raw.data(), static_cast<DWORD>(raw.size())))) return false;

    ComPtr<IWICBitmapDecoder> decoder;
    if (FAILED(factory->CreateDecoderFromStream(stream.p, nullptr, WICDecodeMetadataCacheOnLoad, decoder.Put())) || !decoder) {
        return false;
    }
    ComPtr<IWICBitmapFrameDecode> frame;
    if (FAILED(decoder->GetFrame(0, frame.Put())) || !frame) return false;

    uint32_t w = 0, h = 0;
    std::vector<uint8_t> px;
    if (!LoadUprightRgba(factory.p, frame.p, 640u, w, h, px) || !EncodeRgbaToPngBytes(factory.p, px.data(), w, h, out_bytes)) return false;
    // Print e desenho continuam em PNG, que fica nítido. Foto em PNG passa de 500 KB, e todo mundo do canal baixa
    // essa miniatura: em JPEG dá uns 60 KB com a mesma cara
    if (out_bytes.size() > 160u * 1024u) {
        bool opaque = true;
        for (size_t i = 3; i < px.size() && opaque; i += 4) opaque = px[i] == 255;
        std::vector<uint8_t> jpg;
        if (opaque && EncodeRgbaImage(factory.p, px.data(), w, h, true, jpg) && jpg.size() < out_bytes.size() / 2) out_bytes = std::move(jpg);
    }
    return true;
}

bool PrepareProfileMediaForUpload(const std::string& utf8_path, bool is_banner,
                                  std::vector<uint8_t>& out_bytes, std::string& out_error) {
    out_bytes.clear();
    out_error.clear();

    std::wstring wpath = Utf8ToWide(utf8_path);
    if (wpath.empty()) {
        out_error = "Caminho de arquivo inválido.";
        return false;
    }

    std::vector<uint8_t> raw;
    if (!ReadWholeFileWide(wpath, kMaxProfileStaticFileBytes, raw, out_error)) {
        return false;
    }

    if (IsGifBytes(raw.data(), raw.size())) {
        if (raw.size() > kMaxProfileGifBytes) {
            out_error = "GIF muito grande (máximo 2,5 MB).";
            return false;
        }
        // Confere se o WIC consegue decodificar este GIF direitinho antes de aceitar
        DecodedMedia test_dec;
        if (!DecodeMediaBytes(raw.data(), raw.size(), is_banner, test_dec) || test_dec.frames.empty()) {
            out_error = "Não foi possível decodificar este GIF.";
            return false;
        }
        out_bytes = std::move(raw);
        return true;
    }

    // Imagem estática: decodifica o quadro 0 via WIC, recorte de cobertura + redimensionamento nas dimensões nítidas do Discord, codifica num PNG compacto
    ComPtr<IWICImagingFactory> factory;
    if (FAILED(CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER,
                                IID_PPV_ARGS(factory.Put()))) || !factory) {
        out_error = "Falha ao inicializar decodificador WIC.";
        return false;
    }

    ComPtr<IWICStream> stream;
    if (FAILED(factory->CreateStream(stream.Put())) || !stream) {
        out_error = "Falha interna ao ler imagem.";
        return false;
    }
    if (FAILED(stream->InitializeFromMemory(raw.data(), static_cast<DWORD>(raw.size())))) {
        out_error = "Falha ao carregar imagem na memória.";
        return false;
    }

    ComPtr<IWICBitmapDecoder> decoder;
    if (FAILED(factory->CreateDecoderFromStream(stream.p, nullptr, WICDecodeMetadataCacheOnLoad, decoder.Put())) || !decoder) {
        out_error = "Formato de imagem não suportado.";
        return false;
    }

    ComPtr<IWICBitmapFrameDecode> frame;
    if (FAILED(decoder->GetFrame(0, frame.Put())) || !frame) {
        out_error = "Imagem corrompida.";
        return false;
    }

    uint32_t sw = 0, sh = 0;
    std::vector<uint8_t> src_rgba;
    if (!LoadUprightRgba(factory.p, frame.p, 4096u, sw, sh, src_rgba)) {
        out_error = "Não deu para ler esta imagem.";
        return false;
    }

    const uint32_t target_w = is_banner ? 480u : 160u;
    const uint32_t target_h = is_banner ? 168u : 160u;
    std::vector<uint8_t> resized;
    CoverCropResizeRgba(src_rgba.data(), sw, sh, target_w, target_h, resized);

    if (!EncodeRgbaToPngBytes(factory.p, resized.data(), target_w, target_h, out_bytes)) {
        out_error = "Falha ao comprimir imagem em PNG.";
        return false;
    }
    return true;
}

bool LoadImageForCropPreview(const std::string& utf8_path, CropSourceImage& out, std::string& out_error) {
    out = CropSourceImage{};
    out_error.clear();

    std::wstring wpath = Utf8ToWide(utf8_path);
    if (wpath.empty()) {
        out_error = "Caminho de arquivo inválido.";
        return false;
    }

    std::vector<uint8_t> raw;
    if (!ReadWholeFileWide(wpath, kMaxProfileStaticFileBytes, raw, out_error)) {
        return false;
    }

    ComPtr<IWICImagingFactory> factory;
    if (FAILED(CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER,
                                IID_PPV_ARGS(factory.Put()))) || !factory) {
        out_error = "Falha ao inicializar decodificador WIC.";
        return false;
    }
    ComPtr<IWICStream> stream;
    if (FAILED(factory->CreateStream(stream.Put())) || !stream) {
        out_error = "Falha interna ao ler imagem.";
        return false;
    }
    if (FAILED(stream->InitializeFromMemory(raw.data(), static_cast<DWORD>(raw.size())))) {
        out_error = "Falha ao carregar imagem na memória.";
        return false;
    }
    ComPtr<IWICBitmapDecoder> decoder;
    if (FAILED(factory->CreateDecoderFromStream(stream.p, nullptr, WICDecodeMetadataCacheOnLoad, decoder.Put())) || !decoder) {
        out_error = "Formato de imagem não suportado.";
        return false;
    }

    UINT frame_count = 0;
    decoder->GetFrameCount(&frame_count);
    const bool is_gif = IsGifBytes(raw.data(), raw.size()) && frame_count > 1;

    ComPtr<IWICBitmapFrameDecode> frame;
    if (FAILED(decoder->GetFrame(0, frame.Put())) || !frame) {
        out_error = "Imagem corrompida.";
        return false;
    }

    uint32_t sw = 0, sh = 0;
    std::vector<uint8_t> src_rgba;
    if (!LoadUprightRgba(factory.p, frame.p, 4096u, sw, sh, src_rgba)) {
        out_error = "Não deu para ler esta imagem.";
        return false;
    }

    out.source_width = sw;
    out.source_height = sh;
    out.is_animated_gif = is_gif;

    constexpr uint32_t kMaxPreviewSide = 1280u;
    uint32_t pw = sw, ph = sh;
    if (pw > kMaxPreviewSide || ph > kMaxPreviewSide) {
        double sc = std::min(static_cast<double>(kMaxPreviewSide) / static_cast<double>(pw),
                             static_cast<double>(kMaxPreviewSide) / static_cast<double>(ph));
        pw = std::max<uint32_t>(1u, static_cast<uint32_t>(std::round(pw * sc)));
        ph = std::max<uint32_t>(1u, static_cast<uint32_t>(std::round(ph * sc)));
        CropResizeRgba(src_rgba.data(), sw, sh, 0.0, 0.0, 1.0, 1.0, pw, ph, out.preview_rgba);
    } else {
        out.preview_rgba = std::move(src_rgba);
    }
    out.preview_width = pw;
    out.preview_height = ph;
    return !out.preview_rgba.empty();
}

bool PrepareProfileMediaForUploadCropped(const std::string& utf8_path, bool is_banner,
                                         const MediaCropRect& crop,
                                         std::vector<uint8_t>& out_bytes, std::string& out_error) {
    out_bytes.clear();
    out_error.clear();

    std::wstring wpath = Utf8ToWide(utf8_path);
    if (wpath.empty()) {
        out_error = "Caminho de arquivo inválido.";
        return false;
    }

    std::vector<uint8_t> raw;
    if (!ReadWholeFileWide(wpath, kMaxProfileStaticFileBytes, raw, out_error)) {
        return false;
    }

    ComPtr<IWICImagingFactory> factory;
    if (FAILED(CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER,
                                IID_PPV_ARGS(factory.Put()))) || !factory) {
        out_error = "Falha ao inicializar decodificador WIC.";
        return false;
    }
    ComPtr<IWICStream> stream;
    if (FAILED(factory->CreateStream(stream.Put())) || !stream) {
        out_error = "Falha interna ao ler imagem.";
        return false;
    }
    if (FAILED(stream->InitializeFromMemory(raw.data(), static_cast<DWORD>(raw.size())))) {
        out_error = "Falha ao carregar imagem na memória.";
        return false;
    }
    ComPtr<IWICBitmapDecoder> decoder;
    if (FAILED(factory->CreateDecoderFromStream(stream.p, nullptr, WICDecodeMetadataCacheOnLoad, decoder.Put())) || !decoder) {
        out_error = "Formato de imagem não suportado.";
        return false;
    }

    UINT frame_count = 0;
    if (FAILED(decoder->GetFrameCount(&frame_count)) || frame_count == 0) {
        out_error = "Imagem corrompida.";
        return false;
    }

    const bool is_anim_gif = IsGifBytes(raw.data(), raw.size()) && frame_count > 1;
    if (is_anim_gif) {
        uint32_t canvas_w = 0, canvas_h = 0;
        {
            ComPtr<IWICMetadataQueryReader> meta;
            if (SUCCEEDED(decoder->GetMetadataQueryReader(meta.Put())) && meta) {
                ReadMetadataUInt(meta.p, L"/logscrdesc/Width", canvas_w);
                ReadMetadataUInt(meta.p, L"/logscrdesc/Height", canvas_h);
            }
        }
        if (canvas_w == 0 || canvas_h == 0) {
            ComPtr<IWICBitmapFrameDecode> f0;
            if (SUCCEEDED(decoder->GetFrame(0, f0.Put())) && f0) {
                UINT fw = 0, fh = 0;
                if (SUCCEEDED(f0->GetSize(&fw, &fh))) { canvas_w = fw; canvas_h = fh; }
            }
        }
        if (canvas_w == 0 || canvas_h == 0 || canvas_w > 4096 || canvas_h > 4096) {
            out_error = "Dimensões de GIF inválidas.";
            return false;
        }

        const uint32_t max_frames = std::min<uint32_t>(frame_count, 90u);
        const uint32_t out_w = is_banner ? 384u : 160u;
        const uint32_t out_h = is_banner ? 134u : 160u;
        std::vector<uint8_t> canvas(static_cast<size_t>(canvas_w) * canvas_h * 4u, 0);
        std::vector<uint8_t> prev_canvas;
        std::vector<uint8_t> frame_buf;
        std::vector<DecodedMediaFrame> cropped_frames;
        cropped_frames.reserve(max_frames);

        for (uint32_t i = 0; i < max_frames; ++i) {
            ComPtr<IWICBitmapFrameDecode> frame;
            if (FAILED(decoder->GetFrame(i, frame.Put())) || !frame) break;
            UINT fw = 0, fh = 0;
            // Quadro gigante (até 65535x65535 no GIF) faria o buffer passar de 16 GiB e derrubar o app
            if (FAILED(frame->GetSize(&fw, &fh)) || fw == 0 || fh == 0 || fw > 4096 || fh > 4096) continue;

            uint32_t left = 0, top = 0, delay_cs = 10, disposal = 0;
            {
                ComPtr<IWICMetadataQueryReader> fmeta;
                if (SUCCEEDED(frame->GetMetadataQueryReader(fmeta.Put())) && fmeta) {
                    ReadMetadataUInt(fmeta.p, L"/imgdesc/Left", left);
                    ReadMetadataUInt(fmeta.p, L"/imgdesc/Top", top);
                    if (!ReadMetadataUInt(fmeta.p, L"/grctlext/Delay", delay_cs)) delay_cs = 10;
                    ReadMetadataUInt(fmeta.p, L"/grctlext/Disposal", disposal);
                }
            }
            uint32_t delay_ms = std::clamp<uint32_t>((delay_cs < 2u) ? 100u : (delay_cs * 10u), 20u, 5000u);
            if (disposal == 3u) prev_canvas = canvas;

            ComPtr<IWICFormatConverter> conv;
            if (FAILED(factory->CreateFormatConverter(conv.Put())) || !conv) continue;
            if (FAILED(conv->Initialize(frame.p, GUID_WICPixelFormat32bppRGBA, WICBitmapDitherTypeNone,
                                        nullptr, 0.0, WICBitmapPaletteTypeCustom))) continue;
            frame_buf.resize(static_cast<size_t>(fw) * fh * 4u);
            if (FAILED(conv->CopyPixels(nullptr, fw * 4u, static_cast<UINT>(frame_buf.size()), frame_buf.data()))) continue;

            for (uint32_t y = 0; y < fh; ++y) {
                uint32_t cy = top + y;
                if (cy >= canvas_h) break;
                for (uint32_t x = 0; x < fw; ++x) {
                    uint32_t cx = left + x;
                    if (cx >= canvas_w) break;
                    const uint8_t* sp = frame_buf.data() + (static_cast<size_t>(y) * fw + x) * 4u;
                    if (sp[3] > 0) {
                        uint8_t* dp = canvas.data() + (static_cast<size_t>(cy) * canvas_w + cx) * 4u;
                        if (sp[3] == 255) {
                            dp[0] = sp[0]; dp[1] = sp[1]; dp[2] = sp[2]; dp[3] = 255;
                        } else {
                            uint32_t a = sp[3], inv = 255u - a;
                            dp[0] = static_cast<uint8_t>((sp[0] * a + dp[0] * inv) / 255u);
                            dp[1] = static_cast<uint8_t>((sp[1] * a + dp[1] * inv) / 255u);
                            dp[2] = static_cast<uint8_t>((sp[2] * a + dp[2] * inv) / 255u);
                            dp[3] = static_cast<uint8_t>(std::min<uint32_t>(255u, a + (dp[3] * inv) / 255u));
                        }
                    }
                }
            }

            DecodedMediaFrame df;
            df.width = out_w;
            df.height = out_h;
            df.delay_ms = delay_ms;
            CropResizeRgba(canvas.data(), canvas_w, canvas_h, crop.u0, crop.v0, crop.u1, crop.v1, out_w, out_h, df.rgba);
            cropped_frames.push_back(std::move(df));

            if (disposal == 2u) {
                for (uint32_t y = 0; y < fh; ++y) {
                    uint32_t cy = top + y;
                    if (cy >= canvas_h) break;
                    uint32_t max_x = std::min(canvas_w, left + fw);
                    if (left < max_x) {
                        std::memset(canvas.data() + (static_cast<size_t>(cy) * canvas_w + left) * 4u,
                                    0, static_cast<size_t>(max_x - left) * 4u);
                    }
                }
            } else if (disposal == 3u && prev_canvas.size() == canvas.size()) {
                canvas = prev_canvas;
            }
        }

        if (!cropped_frames.empty() && EncodeFramesToGifBytes(factory.p, cropped_frames, out_bytes)) {
            if (out_bytes.size() <= kMaxProfileGifBytes) {
                return true;
            }
            // Se o GIF recortado passou de 2.5 MiB, descarta um quadro sim, um não (dobrando o atraso) para continuar nítido e leve
            std::vector<DecodedMediaFrame> thinned;
            for (size_t i = 0; i < cropped_frames.size(); i += 2) {
                DecodedMediaFrame f = std::move(cropped_frames[i]);
                if (i + 1 < cropped_frames.size()) f.delay_ms = std::min<uint32_t>(5000u, f.delay_ms + cropped_frames[i + 1].delay_ms);
                thinned.push_back(std::move(f));
            }
            if (EncodeFramesToGifBytes(factory.p, thinned, out_bytes) && out_bytes.size() <= kMaxProfileGifBytes) {
                return true;
            }
            out_bytes.clear();
            out_error = "GIF recortado muito grande (máximo 2,5 MB).";
            return false;
        }
        out_error = "Falha ao codificar GIF recortado.";
        return false;
    }

    // Imagem estática: recorte normalizado exato -> PNG HiDPI bem nítido (avatar 256x256, banner 560x196)
    ComPtr<IWICBitmapFrameDecode> frame;
    if (FAILED(decoder->GetFrame(0, frame.Put())) || !frame) {
        out_error = "Imagem corrompida.";
        return false;
    }
    uint32_t sw = 0, sh = 0;
    std::vector<uint8_t> src_rgba;
    if (!LoadUprightRgba(factory.p, frame.p, 4096u, sw, sh, src_rgba)) {
        out_error = "Não deu para ler esta imagem.";
        return false;
    }

    const uint32_t target_w = is_banner ? 560u : 256u;
    const uint32_t target_h = is_banner ? 196u : 256u;
    std::vector<uint8_t> cropped;
    CropResizeRgba(src_rgba.data(), sw, sh, crop.u0, crop.v0, crop.u1, crop.v1, target_w, target_h, cropped);

    if (!EncodeRgbaToPngBytes(factory.p, cropped.data(), target_w, target_h, out_bytes)) {
        out_error = "Falha ao comprimir imagem em PNG.";
        return false;
    }
    return true;
}

bool DecodeMediaBytes(const uint8_t* bytes, size_t len, bool is_banner, DecodedMedia& out) {
    out = DecodedMedia{};
    if (!bytes || len == 0 || len > kMaxProfileStaticFileBytes) return false;

    ComPtr<IWICImagingFactory> factory;
    if (FAILED(CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER,
                                IID_PPV_ARGS(factory.Put()))) || !factory) {
        return false;
    }

    ComPtr<IWICStream> stream;
    if (FAILED(factory->CreateStream(stream.Put())) || !stream) return false;
    if (FAILED(stream->InitializeFromMemory(const_cast<BYTE*>(bytes), static_cast<DWORD>(len)))) return false;

    ComPtr<IWICBitmapDecoder> decoder;
    if (FAILED(factory->CreateDecoderFromStream(stream.p, nullptr, WICDecodeMetadataCacheOnDemand, decoder.Put())) || !decoder) {
        return false;
    }

    GUID container_guid{};
    decoder->GetContainerFormat(&container_guid);
    const bool is_gif = (IsEqualGUID(container_guid, GUID_ContainerFormatGif) != FALSE) || IsGifBytes(bytes, len);

    UINT frame_count = 0;
    if (FAILED(decoder->GetFrameCount(&frame_count)) || frame_count == 0) return false;

    const uint32_t max_frames = is_gif ? std::min<uint32_t>(frame_count, kMaxGifAnimationFrames) : 1u;
    const bool multi_frame = (is_gif && max_frames > 1);

    // Resolução compacta de textura na GPU: nítida em HiDPI mantendo a VRAM dos GIFs animados bem leve!
    const uint32_t out_w = is_banner ? (multi_frame ? 384u : 560u) : (multi_frame ? 128u : 256u);
    const uint32_t out_h = is_banner ? (multi_frame ? 134u : 196u) : (multi_frame ? 128u : 256u);

    if (!multi_frame) {
        ComPtr<IWICBitmapFrameDecode> frame;
        if (FAILED(decoder->GetFrame(0, frame.Put())) || !frame) return false;
        UINT sw = 0, sh = 0;
        // Foto de perfil vinda da rede: quem envia já reduz para 256/560 px. Um PNG pequeno declarando
        // 16384x16384 faria alocar 1 GiB aqui (bomba de descompressão), então o teto é 4096
        if (FAILED(frame->GetSize(&sw, &sh)) || sw == 0 || sh == 0 || sw > 4096 || sh > 4096) return false;

        ComPtr<IWICFormatConverter> conv;
        if (FAILED(factory->CreateFormatConverter(conv.Put())) || !conv) return false;
        if (FAILED(conv->Initialize(frame.p, GUID_WICPixelFormat32bppRGBA, WICBitmapDitherTypeNone,
                                    nullptr, 0.0, WICBitmapPaletteTypeCustom))) {
            return false;
        }
        std::vector<uint8_t> src_rgba(static_cast<size_t>(sw) * sh * 4);
        if (FAILED(conv->CopyPixels(nullptr, sw * 4, static_cast<UINT>(src_rgba.size()), src_rgba.data()))) {
            return false;
        }

        DecodedMediaFrame df;
        df.width = out_w;
        df.height = out_h;
        df.delay_ms = 100;
        CoverCropResizeRgba(src_rgba.data(), sw, sh, out_w, out_h, df.rgba);
        if (!is_banner) {
            ApplyCircularAlphaMask(df.rgba, out_w, out_h);
        }

        out.width = out_w;
        out.height = out_h;
        out.is_animated = false;
        out.frames.push_back(std::move(df));
        return true;
    }

    // Compositor de canvas completo para GIF animado (trata quadros em sub-retângulo, transparência e modos de descarte 0/1/2/3)
    uint32_t canvas_w = 0, canvas_h = 0;
    {
        ComPtr<IWICMetadataQueryReader> meta;
        if (SUCCEEDED(decoder->GetMetadataQueryReader(meta.Put())) && meta) {
            ReadMetadataUInt(meta.p, L"/logscrdesc/Width", canvas_w);
            ReadMetadataUInt(meta.p, L"/logscrdesc/Height", canvas_h);
        }
    }
    if (canvas_w == 0 || canvas_h == 0) {
        ComPtr<IWICBitmapFrameDecode> f0;
        if (SUCCEEDED(decoder->GetFrame(0, f0.Put())) && f0) {
            UINT fw = 0, fh = 0;
            if (SUCCEEDED(f0->GetSize(&fw, &fh))) {
                canvas_w = fw;
                canvas_h = fh;
            }
        }
    }
    if (canvas_w == 0 || canvas_h == 0 || canvas_w > 4096 || canvas_h > 4096) return false;

    std::vector<uint8_t> canvas(static_cast<size_t>(canvas_w) * canvas_h * 4, 0);
    std::vector<uint8_t> prev_canvas;
    std::vector<uint8_t> frame_buf;

    out.width = out_w;
    out.height = out_h;
    out.is_animated = true;
    out.frames.reserve(max_frames);

    for (uint32_t i = 0; i < max_frames; ++i) {
        ComPtr<IWICBitmapFrameDecode> frame;
        if (FAILED(decoder->GetFrame(i, frame.Put())) || !frame) break;

        UINT fw = 0, fh = 0;
        // Quadro gigante (até 65535x65535 no GIF) faria o buffer passar de 16 GiB e derrubar o app
        if (FAILED(frame->GetSize(&fw, &fh)) || fw == 0 || fh == 0 || fw > 4096 || fh > 4096) continue;

        uint32_t left = 0, top = 0, delay_cs = 10, disposal = 0;
        {
            ComPtr<IWICMetadataQueryReader> fmeta;
            if (SUCCEEDED(frame->GetMetadataQueryReader(fmeta.Put())) && fmeta) {
                ReadMetadataUInt(fmeta.p, L"/imgdesc/Left", left);
                ReadMetadataUInt(fmeta.p, L"/imgdesc/Top", top);
                if (!ReadMetadataUInt(fmeta.p, L"/grctlext/Delay", delay_cs)) delay_cs = 10;
                ReadMetadataUInt(fmeta.p, L"/grctlext/Disposal", disposal);
            }
        }
        // Limite padrão de atraso de GIF dos navegadores/Discord: atrasos de 0 ou 10ms viram 100ms
        uint32_t delay_ms = (delay_cs < 2u) ? 100u : (delay_cs * 10u);
        delay_ms = std::clamp(delay_ms, 20u, 5000u);

        if (disposal == 3u) {
            prev_canvas = canvas;
        }

        ComPtr<IWICFormatConverter> conv;
        if (FAILED(factory->CreateFormatConverter(conv.Put())) || !conv) continue;
        if (FAILED(conv->Initialize(frame.p, GUID_WICPixelFormat32bppRGBA, WICBitmapDitherTypeNone,
                                    nullptr, 0.0, WICBitmapPaletteTypeCustom))) {
            continue;
        }

        frame_buf.resize(static_cast<size_t>(fw) * fh * 4);
        if (FAILED(conv->CopyPixels(nullptr, fw * 4, static_cast<UINT>(frame_buf.size()), frame_buf.data()))) {
            continue;
        }

        // Compõe o quadro sobre o canvas em (left, top)
        for (uint32_t y = 0; y < fh; ++y) {
            uint32_t cy = top + y;
            if (cy >= canvas_h) break;
            for (uint32_t x = 0; x < fw; ++x) {
                uint32_t cx = left + x;
                if (cx >= canvas_w) break;
                const uint8_t* sp = frame_buf.data() + (static_cast<size_t>(y) * fw + x) * 4;
                if (sp[3] > 0) {
                    uint8_t* dp = canvas.data() + (static_cast<size_t>(cy) * canvas_w + cx) * 4;
                    if (sp[3] == 255) {
                        dp[0] = sp[0]; dp[1] = sp[1]; dp[2] = sp[2]; dp[3] = 255;
                    } else {
                        uint32_t a = sp[3];
                        uint32_t inv = 255 - a;
                        dp[0] = static_cast<uint8_t>((sp[0] * a + dp[0] * inv) / 255);
                        dp[1] = static_cast<uint8_t>((sp[1] * a + dp[1] * inv) / 255);
                        dp[2] = static_cast<uint8_t>((sp[2] * a + dp[2] * inv) / 255);
                        dp[3] = static_cast<uint8_t>(std::min<uint32_t>(255, a + (dp[3] * inv) / 255));
                    }
                }
            }
        }

        DecodedMediaFrame df;
        df.width = out_w;
        df.height = out_h;
        df.delay_ms = delay_ms;
        CoverCropResizeRgba(canvas.data(), canvas_w, canvas_h, out_w, out_h, df.rgba);
        if (!is_banner) {
            ApplyCircularAlphaMask(df.rgba, out_w, out_h);
        }
        out.frames.push_back(std::move(df));

        // Descarte do GIF depois do quadro
        if (disposal == 2u) {
            for (uint32_t y = 0; y < fh; ++y) {
                uint32_t cy = top + y;
                if (cy >= canvas_h) break;
                uint32_t max_x = std::min(canvas_w, left + fw);
                if (left < max_x) {
                    std::memset(canvas.data() + (static_cast<size_t>(cy) * canvas_w + left) * 4,
                                0, static_cast<size_t>(max_x - left) * 4);
                }
            }
        } else if (disposal == 3u && prev_canvas.size() == canvas.size()) {
            canvas = prev_canvas;
        }
    }

    if (out.frames.size() <= 1) {
        out.is_animated = false;
    }
    return !out.frames.empty();
}

bool DecodeChatPreviewBytes(const uint8_t* bytes, size_t len, DecodedMedia& out, uint32_t max_w, uint32_t max_h) {
    out = DecodedMedia{};
    if (!bytes || len == 0 || len > kMaxProfileStaticFileBytes) return false;

    ComPtr<IWICImagingFactory> factory;
    if (FAILED(CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER,
                                IID_PPV_ARGS(factory.Put()))) || !factory) {
        return false;
    }
    ComPtr<IWICStream> stream;
    if (FAILED(factory->CreateStream(stream.Put())) || !stream) return false;
    if (FAILED(stream->InitializeFromMemory(const_cast<BYTE*>(bytes), static_cast<DWORD>(len)))) return false;

    ComPtr<IWICBitmapDecoder> decoder;
    if (FAILED(factory->CreateDecoderFromStream(stream.p, nullptr, WICDecodeMetadataCacheOnDemand, decoder.Put())) || !decoder) {
        return false;
    }

    GUID container_guid{};
    decoder->GetContainerFormat(&container_guid);
    const bool is_gif = (IsEqualGUID(container_guid, GUID_ContainerFormatGif) != FALSE) || IsGifBytes(bytes, len);

    UINT frame_count = 0;
    if (FAILED(decoder->GetFrameCount(&frame_count)) || frame_count == 0) return false;
    const uint32_t max_frames = is_gif ? std::min<uint32_t>(frame_count, kMaxGifAnimationFrames) : 1u;

    uint32_t canvas_w = 0, canvas_h = 0;
    if (is_gif) {
        ComPtr<IWICMetadataQueryReader> meta;
        if (SUCCEEDED(decoder->GetMetadataQueryReader(meta.Put())) && meta) {
            ReadMetadataUInt(meta.p, L"/logscrdesc/Width", canvas_w);
            ReadMetadataUInt(meta.p, L"/logscrdesc/Height", canvas_h);
        }
    }
    if (canvas_w == 0 || canvas_h == 0) {
        ComPtr<IWICBitmapFrameDecode> f0;
        if (FAILED(decoder->GetFrame(0, f0.Put())) || !f0) return false;
        UINT fw = 0, fh = 0;
        if (FAILED(f0->GetSize(&fw, &fh)) || fw == 0 || fh == 0) return false;
        canvas_w = fw;
        canvas_h = fh;
    }
    if (canvas_w == 0 || canvas_h == 0 || canvas_w > 8192 || canvas_h > 8192) return false;
    // O GIF é montado num quadro inteiro do tamanho original: 16 milhões de pontos já são 64 MB
    if (max_frames > 1 && static_cast<uint64_t>(canvas_w) * canvas_h > 16'000'000ull) return false;

    const uint32_t max_dim = (max_frames > 1) ? 420u : 640u;
    uint32_t out_w = canvas_w, out_h = canvas_h;
    if (out_w > max_dim || out_h > max_dim) {
        double sc = std::min(static_cast<double>(max_dim) / static_cast<double>(out_w),
                             static_cast<double>(max_dim) / static_cast<double>(out_h));
        out_w = std::max<uint32_t>(1u, static_cast<uint32_t>(std::round(out_w * sc)));
        out_h = std::max<uint32_t>(1u, static_cast<uint32_t>(std::round(out_h * sc)));
    }

    out.width = out_w;
    out.height = out_h;
    // Textura do tamanho em que aparece: a foto de 640 px ocupava 4 vezes mais memória do que os 320 px mostrados
    if (max_w != 0 && max_h != 0 && (out_w > max_w || out_h > max_h)) {
        const double sc = std::min(static_cast<double>(max_w) / out_w, static_cast<double>(max_h) / out_h);
        out_w = std::max<uint32_t>(1u, static_cast<uint32_t>(std::ceil(out_w * sc)));
        out_h = std::max<uint32_t>(1u, static_cast<uint32_t>(std::ceil(out_h * sc)));
    }

    if (max_frames == 1) {
        // O redutor do Windows lê a imagem por faixas: um PNG de 8192x8192 não aloca mais 256 MB de uma vez
        ComPtr<IWICBitmapFrameDecode> frame;
        ComPtr<IWICFormatConverter> pre, conv;
        ComPtr<IWICBitmapScaler> scaler;
        const auto convert = [](IWICFormatConverter* c, IWICBitmapSource* src, REFWICPixelFormatGUID fmt) {
            return SUCCEEDED(c->Initialize(src, fmt, WICBitmapDitherTypeNone, nullptr, 0.0, WICBitmapPaletteTypeCustom));
        };
        if (FAILED(decoder->GetFrame(0, frame.Put())) || FAILED(factory->CreateFormatConverter(pre.Put())) ||
            FAILED(factory->CreateFormatConverter(conv.Put())) || FAILED(factory->CreateBitmapScaler(scaler.Put())) ||
            !convert(pre.p, frame.p, GUID_WICPixelFormat32bppPRGBA) || // com alfa multiplicado a borda não fica escura
            FAILED(scaler->Initialize(pre.p, out_w, out_h, WICBitmapInterpolationModeFant)) ||
            !convert(conv.p, scaler.p, GUID_WICPixelFormat32bppRGBA)) {
            return false;
        }
        DecodedMediaFrame df;
        df.width = out_w;
        df.height = out_h;
        df.delay_ms = 100;
        df.rgba.resize(static_cast<size_t>(out_w) * out_h * 4u);
        if (FAILED(conv->CopyPixels(nullptr, out_w * 4u, static_cast<UINT>(df.rgba.size()), df.rgba.data()))) return false;
        out.is_animated = false;
        out.frames.push_back(std::move(df));
        return true;
    }

    std::vector<uint8_t> canvas(static_cast<size_t>(canvas_w) * canvas_h * 4u, 0);
    std::vector<uint8_t> prev_canvas;
    std::vector<uint8_t> frame_buf;
    out.is_animated = true;
    out.frames.reserve(max_frames);

    for (uint32_t i = 0; i < max_frames; ++i) {
        ComPtr<IWICBitmapFrameDecode> frame;
        if (FAILED(decoder->GetFrame(i, frame.Put())) || !frame) break;
        UINT fw = 0, fh = 0;
        // Quadro gigante (até 65535x65535 no GIF) faria o buffer passar de 16 GiB e derrubar o app
        if (FAILED(frame->GetSize(&fw, &fh)) || fw == 0 || fh == 0 || fw > 4096 || fh > 4096) continue;

        uint32_t left = 0, top = 0, delay_cs = 10, disposal = 0;
        {
            ComPtr<IWICMetadataQueryReader> fmeta;
            if (SUCCEEDED(frame->GetMetadataQueryReader(fmeta.Put())) && fmeta) {
                ReadMetadataUInt(fmeta.p, L"/imgdesc/Left", left);
                ReadMetadataUInt(fmeta.p, L"/imgdesc/Top", top);
                if (!ReadMetadataUInt(fmeta.p, L"/grctlext/Delay", delay_cs)) delay_cs = 10;
                ReadMetadataUInt(fmeta.p, L"/grctlext/Disposal", disposal);
            }
        }
        uint32_t delay_ms = std::clamp<uint32_t>((delay_cs < 2u) ? 100u : (delay_cs * 10u), 20u, 5000u);
        if (disposal == 3u) prev_canvas = canvas;

        ComPtr<IWICFormatConverter> conv;
        if (FAILED(factory->CreateFormatConverter(conv.Put())) || !conv) continue;
        if (FAILED(conv->Initialize(frame.p, GUID_WICPixelFormat32bppRGBA, WICBitmapDitherTypeNone,
                                    nullptr, 0.0, WICBitmapPaletteTypeCustom))) {
            continue;
        }
        frame_buf.resize(static_cast<size_t>(fw) * fh * 4u);
        if (FAILED(conv->CopyPixels(nullptr, fw * 4u, static_cast<UINT>(frame_buf.size()), frame_buf.data()))) continue;

        for (uint32_t y = 0; y < fh; ++y) {
            uint32_t cy = top + y;
            if (cy >= canvas_h) break;
            for (uint32_t x = 0; x < fw; ++x) {
                uint32_t cx = left + x;
                if (cx >= canvas_w) break;
                const uint8_t* sp = frame_buf.data() + (static_cast<size_t>(y) * fw + x) * 4u;
                if (sp[3] > 0) {
                    uint8_t* dp = canvas.data() + (static_cast<size_t>(cy) * canvas_w + cx) * 4u;
                    if (sp[3] == 255) {
                        dp[0] = sp[0]; dp[1] = sp[1]; dp[2] = sp[2]; dp[3] = 255;
                    } else {
                        uint32_t a = sp[3], inv = 255u - a;
                        dp[0] = static_cast<uint8_t>((sp[0] * a + dp[0] * inv) / 255u);
                        dp[1] = static_cast<uint8_t>((sp[1] * a + dp[1] * inv) / 255u);
                        dp[2] = static_cast<uint8_t>((sp[2] * a + dp[2] * inv) / 255u);
                        dp[3] = static_cast<uint8_t>(std::min<uint32_t>(255u, a + (dp[3] * inv) / 255u));
                    }
                }
            }
        }

        DecodedMediaFrame df;
        df.width = out_w;
        df.height = out_h;
        df.delay_ms = delay_ms;
        CoverCropResizeRgba(canvas.data(), canvas_w, canvas_h, out_w, out_h, df.rgba);
        out.frames.push_back(std::move(df));

        if (disposal == 2u) {
            for (uint32_t y = 0; y < fh; ++y) {
                uint32_t cy = top + y;
                if (cy >= canvas_h) break;
                uint32_t max_x = std::min(canvas_w, left + fw);
                if (left < max_x) {
                    std::memset(canvas.data() + (static_cast<size_t>(cy) * canvas_w + left) * 4u,
                                0, static_cast<size_t>(max_x - left) * 4u);
                }
            }
        } else if (disposal == 3u && prev_canvas.size() == canvas.size()) {
            canvas = prev_canvas;
        }
    }
    if (out.frames.size() <= 1) out.is_animated = false;
    return !out.frames.empty();
}

// ---------- MediaTextureCache ----------

MediaTextureCache::~MediaTextureCache() {
    Shutdown();
}

void MediaTextureCache::Init(ID3D11Device* device) {
    Shutdown();
    device_ = device;
}

void MediaTextureCache::Shutdown() {
    for (auto& [k, e] : entries_) {
        ReleaseEntry(e);
    }
    entries_.clear();
    lru_clock_ = 0;
    device_ = nullptr;
    StopWorker();
}

void MediaTextureCache::TrimChatPreviews() {
    for (auto it = entries_.begin(); it != entries_.end(); ) {
        if (it->first[0] == 'c') {
            ReleaseEntry(it->second);
            it = entries_.erase(it);
        } else {
            ++it;
        }
    }
}

void MediaTextureCache::ReleaseAll() {
    // Um GIF pela metade voltaria para a placa logo depois. Não espera a thread terminar: com um jogo ocupando a CPU
    // ela pode levar segundos, e a que sobrar é ignorada no Pump
    if (worker_) {
        std::lock_guard<std::mutex> lk(worker_->mtx);
        worker_->queue.clear();
        worker_->done.clear();
    }
    in_flight_.clear();
    uploads_.clear();
    for (auto it = entries_.begin(); it != entries_.end(); ) {
        if (it->second.ready) {
            ReleaseEntry(it->second);
            it = entries_.erase(it);
        } else {
            ++it; // a estragada continua marcada: não é lida do disco de novo
        }
    }
}

size_t MediaTextureCache::DropIdleChatPreviews(uint32_t idle_ms) {
    const uint64_t now = GetTickCount64();
    size_t dropped = 0;
    for (auto it = entries_.begin(); it != entries_.end(); ) {
        // A que não abriu (arquivo estragado) fica marcada, senão seria lida do disco de novo a cada quadro
        if (it->second.ready && it->first[0] == 'c' && now - it->second.last_drawn_ms >= idle_ms) {
            ReleaseEntry(it->second);
            it = entries_.erase(it);
            ++dropped;
        } else {
            ++it;
        }
    }
    return dropped;
}

bool MediaTextureCache::ChatPreviewSize(const std::string& hash, uint32_t& out_w, uint32_t& out_h) const {
    auto it = chat_sizes_.find(hash);
    if (it == chat_sizes_.end()) return false;
    out_w = it->second.first;
    out_h = it->second.second;
    return true;
}

void MediaTextureCache::SetMaxEntries(size_t max_entries) {
    max_entries_ = std::clamp<size_t>(max_entries, 4u, 256u);
    EvictIfNeeded();
}

bool MediaTextureCache::HasActiveAnimatedEntries() const {
    if (freeze_animations_) return false;
    for (const auto& [k, e] : entries_) {
        if (e.ready && e.is_animated && !e.loading && e.frames.size() > 1) return true;
    }
    return false;
}

std::string MediaTextureCache::MakeKey(const std::string& hash, bool is_banner) {
    return (is_banner ? "bn:" : "av:") + hash;
}

void MediaTextureCache::ReleaseEntry(Entry& e) {
    for (auto& f : e.frames) {
        if (f.srv) { f.srv->Release(); f.srv = nullptr; }
        if (f.tex) { f.tex->Release(); f.tex = nullptr; }
    }
    e.frames.clear();
    gpu_bytes_ -= std::min(gpu_bytes_, e.bytes);
    e.bytes = 0;
    e.ready = false;
}

std::string MediaTextureCache::KeyFor(MediaKind kind, const std::string& hash) {
    static const char* kPrefix[] = {"av:", "bn:", "ch:", "cl:"}; // as do chat começam com 'c'
    return kPrefix[static_cast<size_t>(kind)] + hash;
}

void MediaTextureCache::EvictIfNeeded() {
    const uint64_t now = GetTickCount64();
    while (entries_.size() > max_entries_ || gpu_bytes_ > 48u * 1024u * 1024u) {
        auto victim = entries_.end();
        for (auto it = entries_.begin(); it != entries_.end(); ++it) {
            // O que está na tela não sai: com mais imagens visíveis do que o limite, uma expulsava a outra e todas
            // eram lidas do disco e abertas de novo a cada quadro
            if (!it->second.ready) continue; // não abriu: não ocupa a placa, e sair daqui só faria tentar de novo
            if (it->second.last_drawn_ms != 0 && now - it->second.last_drawn_ms < 1000u) continue;
            if (victim == entries_.end() || it->second.last_used_tick < victim->second.last_used_tick) {
                victim = it;
            }
        }
        if (victim == entries_.end()) break;
        ReleaseEntry(victim->second);
        entries_.erase(victim);
    }
}

bool MediaTextureCache::HasEntry(const std::string& hash, bool is_banner) const {
    if (hash.empty()) return false;
    return entries_.find(MakeKey(hash, is_banner)) != entries_.end();
}

bool MediaTextureCache::AddFrame(Entry& entry, const DecodedMediaFrame& df) {
    D3D11_TEXTURE2D_DESC td{};
    td.Width = df.width;
    td.Height = df.height;
    td.MipLevels = 1;
    td.ArraySize = 1;
    td.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    td.SampleDesc.Count = 1;
    td.Usage = D3D11_USAGE_IMMUTABLE;
    td.BindFlags = D3D11_BIND_SHADER_RESOURCE;
    D3D11_SUBRESOURCE_DATA init{};
    init.pSysMem = df.rgba.data();
    init.SysMemPitch = df.width * 4u;

    ID3D11Texture2D* tex = nullptr;
    ID3D11ShaderResourceView* srv = nullptr;
    if (FAILED(device_->CreateTexture2D(&td, &init, &tex)) || !tex) return false;
    if (FAILED(device_->CreateShaderResourceView(tex, nullptr, &srv)) || !srv) {
        tex->Release();
        return false;
    }
    entry.frames.push_back(GpuFrame{tex, srv, df.delay_ms});
    entry.total_duration_ms += df.delay_ms;
    entry.bytes += df.rgba.size();
    gpu_bytes_ += df.rgba.size();
    return true;
}

// Guarda a entrada, mesmo a que não abriu: sem isso ela seria lida e tentada de novo a cada quadro
void MediaTextureCache::Finish(const std::string& key, const std::string& hash, Entry&& e) {
    e.ready = !e.frames.empty();
    e.last_used_tick = ++lru_clock_;
    if (e.ready && key[0] == 'c') {
        if (chat_sizes_.size() > 4000) chat_sizes_.clear();
        chat_sizes_[hash] = {e.width, e.height};
        e.last_drawn_ms = GetTickCount64(); // acabou de ser pedida: não é solta antes de aparecer
    }
    if (auto it = entries_.find(key); it != entries_.end()) ReleaseEntry(it->second);
    entries_[key] = std::move(e);
    EvictIfNeeded();
}

bool MediaTextureCache::UploadNow(const std::string& key, const std::string& hash, DecodedMedia& dec, bool ok) {
    Entry entry;
    if (ok) {
        entry.width = dec.width;
        entry.height = dec.height;
        entry.is_animated = dec.is_animated && dec.frames.size() > 1;
        entry.frames.reserve(dec.frames.size());
        for (const auto& df : dec.frames) AddFrame(entry, df);
    }
    const bool ready = !entry.frames.empty();
    Finish(key, hash, std::move(entry));
    return ready && entries_.count(key) != 0;
}

bool MediaTextureCache::Decode(const Job& job, const std::vector<uint8_t>& raw, DecodedMedia& out) {
    if (raw.empty()) return false;
    const bool ok = job.kind == MediaKind::Avatar || job.kind == MediaKind::Banner
                        ? DecodeMediaBytes(raw.data(), raw.size(), job.kind == MediaKind::Banner, out)
                        : DecodeChatPreviewBytes(raw.data(), raw.size(), out, job.max_w, job.max_h);
    return ok && !out.frames.empty();
}

void MediaTextureCache::WorkerMain(Worker* w, Loader loader) {
    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_BELOW_NORMAL); // quem joga não sente a foto abrindo
    const HRESULT com = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    std::unique_lock<std::mutex> lk(w->mtx);
    for (;;) {
        // Com 6 prontas esperando a interface, para: cada GIF aberto são vários MB de RAM
        w->cv.wait(lk, [&] { return w->stop || (!w->queue.empty() && w->done.size() < 6); });
        if (w->stop) break;
        // A pedida mais recentemente primeiro: é a que está na tela agora
        const auto it = std::max_element(w->queue.begin(), w->queue.end(), [](const Job& a, const Job& b) { return a.frame < b.frame; });
        Done d;
        d.job = std::move(*it);
        w->queue.erase(it);
        if (d.job.frame + 20 >= w->frame) { // a que já passou rolando não é aberta à toa
            lk.unlock();
            std::vector<uint8_t> raw;
            d.have_bytes = loader && loader(d.job.hash, raw) && !raw.empty();
            if (d.have_bytes && !Decode(d.job, raw, d.dec)) d.dec = DecodedMedia{};
            lk.lock();
        } else {
            d.job.frame = 0; // deixada de lado: pode ser pedida de novo já
        }
        w->done.push_back(std::move(d));
    }
    lk.unlock();
    if (SUCCEEDED(com)) CoUninitialize();
}

void MediaTextureCache::StopWorker() {
    if (worker_) {
        {
            std::lock_guard<std::mutex> lk(worker_->mtx);
            worker_->stop = true;
        }
        worker_->cv.notify_all();
        if (worker_->th.joinable()) worker_->th.join();
        worker_.reset();
    }
    in_flight_.clear();
    uploads_.clear();
    retry_at_.clear();
}

bool MediaTextureCache::IsLoading(MediaKind kind, const std::string& hash) const {
    return in_flight_.count(KeyFor(kind, hash)) != 0;
}

void MediaTextureCache::Request(MediaKind kind, const std::string& hash, uint32_t max_w, uint32_t max_h) {
    if (!device_ || !loader_ || hash.empty()) return;
    const std::string key = KeyFor(kind, hash);
    if (entries_.count(key)) return;
    if (auto it = retry_at_.find(key); it != retry_at_.end() && GetTickCount64() < it->second) return;
    Job job{key, hash, kind, max_w, max_h, 1};
    if (synchronous_) {
        std::vector<uint8_t> raw;
        DecodedMedia dec;
        if (loader_(hash, raw) && UploadNow(key, hash, dec, Decode(job, raw, dec))) entries_[key].last_drawn_ms = GetTickCount64();
        return;
    }
    if (!worker_) {
        worker_ = std::make_unique<Worker>();
        worker_->frame = 1;
        worker_->th = std::thread(WorkerMain, worker_.get(), loader_);
    }
    {
        std::lock_guard<std::mutex> lk(worker_->mtx);
        job.frame = worker_->frame;
        if (!in_flight_.insert(key).second) {
            for (auto& j : worker_->queue) if (j.key == key) j.frame = job.frame;
            return;
        }
        worker_->queue.push_back(std::move(job));
    }
    worker_->cv.notify_one();
}

void MediaTextureCache::Pump(size_t max_bytes, uint32_t max_us) {
    if (!device_ || !worker_) return;
    std::vector<Done> done;
    {
        std::lock_guard<std::mutex> lk(worker_->mtx);
        ++worker_->frame;
        done.swap(worker_->done);
    }
    if (!done.empty()) worker_->cv.notify_one();
    for (auto& d : done) {
        if (!in_flight_.count(d.job.key)) continue; // ReleaseAll desistiu desta
        if (!d.have_bytes) {
            in_flight_.erase(d.job.key);
            if (retry_at_.size() > 500) retry_at_.clear();
            if (d.job.frame != 0) retry_at_[d.job.key] = GetTickCount64() + 2000;
        } else if (d.dec.frames.empty()) {
            in_flight_.erase(d.job.key);
            Finish(d.job.key, d.job.hash, Entry{});
        } else {
            uploads_.push_back(Upload{d.job.key, d.job.hash, std::move(d.dec), 0});
        }
    }
    if (uploads_.empty()) return;

    LARGE_INTEGER freq, t0, t1;
    QueryPerformanceFrequency(&freq);
    QueryPerformanceCounter(&t0);
    size_t sent = 0;
    const auto spent = [&] {
        QueryPerformanceCounter(&t1);
        return sent >= max_bytes || static_cast<uint64_t>(t1.QuadPart - t0.QuadPart) * 1000000ull / static_cast<uint64_t>(freq.QuadPart) >= max_us;
    };
    // Primeiro o quadro inicial de cada uma (todas aparecem logo), depois o resto dos GIFs
    for (auto& u : uploads_) {
        if (u.next != 0) continue;
        if (sent != 0 && spent()) return;
        Entry e;
        e.width = u.dec.width;
        e.height = u.dec.height;
        e.is_animated = u.dec.is_animated && u.dec.frames.size() > 1;
        e.loading = e.is_animated;
        e.last_drawn_ms = GetTickCount64(); // senão a próxima que chega neste mesmo quadro expulsaria esta
        AddFrame(e, u.dec.frames[0]);
        sent += u.dec.frames[0].rgba.size();
        u.next = 1;
        in_flight_.erase(u.key);
        Finish(u.key, u.hash, std::move(e));
    }
    while (!uploads_.empty()) {
        Upload& u = uploads_.front();
        const auto it = entries_.find(u.key);
        if (it != entries_.end() && it->second.ready) {
            while (u.next < u.dec.frames.size()) {
                if (sent != 0 && spent()) return;
                DecodedMediaFrame& df = u.dec.frames[u.next++];
                AddFrame(it->second, df);
                sent += df.rgba.size();
                std::vector<uint8_t>().swap(df.rgba); // já está na placa: solta da RAM
            }
            it->second.loading = false;
        }
        uploads_.erase(uploads_.begin());
    }
    EvictIfNeeded();
}

bool MediaTextureCache::UploadFromBytes(const std::string& hash, bool is_banner, const std::vector<uint8_t>& raw_bytes) {
    if (!device_ || hash.empty()) return false;
    const std::string key = MakeKey(hash, is_banner);
    if (auto it = entries_.find(key); it != entries_.end()) {
        it->second.last_used_tick = ++lru_clock_;
        return it->second.ready;
    }
    DecodedMedia dec;
    const bool ok = !raw_bytes.empty() && DecodeMediaBytes(raw_bytes.data(), raw_bytes.size(), is_banner, dec);
    return UploadNow(key, hash, dec, ok);
}

ID3D11ShaderResourceView* MediaTextureCache::GetSrv(const std::string& hash, bool is_banner, uint32_t now_ms,
                                                    bool* out_is_animated) const {
    if (out_is_animated) *out_is_animated = false;
    if (hash.empty()) return nullptr;

    auto it = entries_.find(MakeKey(hash, is_banner));
    if (it == entries_.end() || !it->second.ready || it->second.frames.empty()) {
        return nullptr;
    }

    const Entry& e = it->second;
    e.last_used_tick = ++lru_clock_;
    e.last_drawn_ms = GetTickCount64();
    if (out_is_animated) *out_is_animated = e.is_animated && !freeze_animations_;
    if (freeze_animations_ || e.loading || e.frames.size() == 1 || e.total_duration_ms == 0) {
        return e.frames[0].srv;
    }

    return AnimatedSrv(e, now_ms);
}

ID3D11ShaderResourceView* MediaTextureCache::AnimatedSrv(const Entry& e, uint32_t now_ms) const {
    const uint32_t t = now_ms % e.total_duration_ms;
    uint32_t acc = 0;
    for (const auto& f : e.frames) {
        acc += f.delay_ms;
        if (t < acc) {
            next_gif_change_ms_ = std::min(next_gif_change_ms_, acc - t);
            return f.srv;
        }
    }
    next_gif_change_ms_ = std::min(next_gif_change_ms_, e.total_duration_ms - t);
    return e.frames.back().srv;
}

bool MediaTextureCache::HasChatPreview(const std::string& hash) const {
    if (hash.empty()) return false;
    return entries_.find("ch:" + hash) != entries_.end();
}

bool MediaTextureCache::UploadChatPreview(const std::string& hash, const std::vector<uint8_t>& raw_bytes) {
    if (!device_ || hash.empty()) return false;
    const std::string key = "ch:" + hash;
    if (auto it = entries_.find(key); it != entries_.end()) {
        it->second.last_used_tick = ++lru_clock_;
        return it->second.ready;
    }
    DecodedMedia dec;
    const bool ok = !raw_bytes.empty() && DecodeChatPreviewBytes(raw_bytes.data(), raw_bytes.size(), dec);
    return UploadNow(key, hash, dec, ok);
}

ID3D11ShaderResourceView* MediaTextureCache::GetChatPreviewSrv(const std::string& hash, uint32_t now_ms,
                                                               uint32_t* out_w, uint32_t* out_h, bool large) const {
    if (out_w) *out_w = 0;
    if (out_h) *out_h = 0;
    if (hash.empty()) return nullptr;

    auto it = entries_.find((large ? "cl:" : "ch:") + hash);
    if (it == entries_.end() || !it->second.ready || it->second.frames.empty()) return nullptr;

    const Entry& e = it->second;
    e.last_used_tick = ++lru_clock_;
    e.last_drawn_ms = GetTickCount64();
    if (out_w) *out_w = e.width;
    if (out_h) *out_h = e.height;
    if (freeze_animations_ || e.loading || e.frames.size() == 1 || e.total_duration_ms == 0) {
        return e.frames[0].srv;
    }
    return AnimatedSrv(e, now_ms);
}

} // namespace velox
