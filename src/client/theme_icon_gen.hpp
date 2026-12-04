#pragma once

#include "client/gabcord_logo_data.hpp"
#include "common/app_paths.hpp"

#include <windows.h>
#include <shlobj.h>
#include <shobjidl.h>
#include <objbase.h>

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <string>
#include <vector>

namespace velox {

// Gera um logo RGBA 128x128 nítido e temático a partir de kGabcordLogoRgba, preservando o anti-aliasing.
// Os pixels brancos do emblema continuam branco puro; os pixels saturados da marca são retingidos suavemente para o tema ativo.
inline void GenerateThemedLogoRgba(int theme_id, std::vector<uint8_t>& out_rgba) {
    constexpr uint32_t w = kGabcordLogoWidth;
    constexpr uint32_t h = kGabcordLogoHeight;
    out_rgba.resize(static_cast<size_t>(w) * h * 4u);

    theme_id = std::clamp(theme_id, 0, 3);
    if (theme_id == 0) {
        std::memcpy(out_rgba.data(), kGabcordLogoRgba, out_rgba.size());
        return;
    }

    // Matizes da marca do tema de destino (graus), escala de saturação, escala de valor
    float target_h = 235.0f;
    float sat_mul  = 1.0f;
    float val_mul  = 1.0f;
    float dark_mix = 0.0f; // Mistura de selo obsidian preto absoluto AMOLED sobre a área saturada da marca
    if (theme_id == 1) {        // Midnight AMOLED: squircle obsidian preto absoluto com um leve toque de índigo elétrico
        target_h = 236.0f;
        sat_mul  = 0.72f;
        val_mul  = 0.24f;
        dark_mix = 0.25f;
    } else if (theme_id == 2) { // Nordic Slate: azul-ciano ártico nítido (#3898EC)
        target_h = 208.0f;
        sat_mul  = 0.94f;
        val_mul  = 0.98f;
    } else if (theme_id == 3) { // Crimson Dark: carmesim brasa intenso (#E0455A)
        target_h = 352.0f;
        sat_mul  = 1.04f;
        val_mul  = 0.94f;
    }

    auto hsv_to_rgb = [](float hh, float ss, float vv, float& r, float& g, float& b) {
        float c = vv * ss;
        float hp = std::fmod(hh, 360.0f) / 60.0f;
        if (hp < 0.0f) hp += 6.0f;
        float x = c * (1.0f - std::fabs(std::fmod(hp, 2.0f) - 1.0f));
        float m = vv - c;
        if (hp < 1.0f)      { r = c; g = x; b = 0; }
        else if (hp < 2.0f) { r = x; g = c; b = 0; }
        else if (hp < 3.0f) { r = 0; g = c; b = x; }
        else if (hp < 4.0f) { r = 0; g = x; b = c; }
        else if (hp < 5.0f) { r = x; g = 0; b = c; }
        else                { r = c; g = 0; b = x; }
        r = std::clamp(r + m, 0.0f, 1.0f);
        g = std::clamp(g + m, 0.0f, 1.0f);
        b = std::clamp(b + m, 0.0f, 1.0f);
    };

    const size_t n_px = static_cast<size_t>(w) * h;
    for (size_t i = 0; i < n_px; ++i) {
        const uint8_t r8 = kGabcordLogoRgba[i * 4 + 0];
        const uint8_t g8 = kGabcordLogoRgba[i * 4 + 1];
        const uint8_t b8 = kGabcordLogoRgba[i * 4 + 2];
        const uint8_t a8 = kGabcordLogoRgba[i * 4 + 3];
        if (a8 == 0) {
            out_rgba[i * 4 + 0] = 0;
            out_rgba[i * 4 + 1] = 0;
            out_rgba[i * 4 + 2] = 0;
            out_rgba[i * 4 + 3] = 0;
            continue;
        }
        const float rf = static_cast<float>(r8) / 255.0f;
        const float gf = static_cast<float>(g8) / 255.0f;
        const float bf = static_cast<float>(b8) / 255.0f;
        const float mx = std::max({rf, gf, bf});
        const float mn = std::min({rf, gf, bf});
        const float delta = mx - mn;
        const float s = (mx > 1e-5f) ? (delta / mx) : 0.0f;
        const float v = mx;

        // Peso de mistura suave pela saturação, para o glifo branco e as bordas suavizadas continuarem bem nítidos!
        const float w_tint = std::clamp((s - 0.06f) / 0.42f, 0.0f, 1.0f);
        if (w_tint <= 0.001f) {
            out_rgba[i * 4 + 0] = r8;
            out_rgba[i * 4 + 1] = g8;
            out_rgba[i * 4 + 2] = b8;
            out_rgba[i * 4 + 3] = a8;
            continue;
        }

        const float ns = std::clamp(s * (1.0f - w_tint) + (s * sat_mul) * w_tint, 0.0f, 1.0f);
        float nv = std::clamp(v * (1.0f - w_tint) + (v * val_mul) * w_tint, 0.0f, 1.0f);
        if (dark_mix > 0.0f) {
            nv = nv * (1.0f - dark_mix * w_tint) + 0.055f * (dark_mix * w_tint);
        }
        float nr = rf, ng = gf, nb = bf;
        hsv_to_rgb(target_h, ns, nv, nr, ng, nb);

        // Preserva linearmente a borda AA branco puro quando parcialmente dessaturada
        nr = rf * (1.0f - w_tint) + nr * w_tint;
        ng = gf * (1.0f - w_tint) + ng * w_tint;
        nb = bf * (1.0f - w_tint) + nb * w_tint;

        out_rgba[i * 4 + 0] = static_cast<uint8_t>(std::clamp(std::round(nr * 255.0f), 0.0f, 255.0f));
        out_rgba[i * 4 + 1] = static_cast<uint8_t>(std::clamp(std::round(ng * 255.0f), 0.0f, 255.0f));
        out_rgba[i * 4 + 2] = static_cast<uint8_t>(std::clamp(std::round(nb * 255.0f), 0.0f, 255.0f));
        out_rgba[i * 4 + 3] = a8;
    }
}

// Redução de alta qualidade por média de área de RGBA 128x128 para RGBA NxN de destino
inline void DownsampleRgbaArea(const std::vector<uint8_t>& src, uint32_t sw, uint32_t sh,
                               uint32_t dw, uint32_t dh, std::vector<uint8_t>& dst) {
    dst.assign(static_cast<size_t>(dw) * dh * 4u, 0);
    if (src.size() < static_cast<size_t>(sw) * sh * 4u || dw == 0 || dh == 0) return;
    const float sx = static_cast<float>(sw) / static_cast<float>(dw);
    const float sy = static_cast<float>(sh) / static_cast<float>(dh);
    for (uint32_t y = 0; y < dh; ++y) {
        uint32_t y0 = static_cast<uint32_t>(std::floor(y * sy));
        uint32_t y1 = std::min(sh, std::max(y0 + 1u, static_cast<uint32_t>(std::ceil((y + 1u) * sy))));
        for (uint32_t x = 0; x < dw; ++x) {
            uint32_t x0 = static_cast<uint32_t>(std::floor(x * sx));
            uint32_t x1 = std::min(sw, std::max(x0 + 1u, static_cast<uint32_t>(std::ceil((x + 1u) * sx))));
            double r_sum = 0.0, g_sum = 0.0, b_sum = 0.0, a_sum = 0.0;
            uint32_t cnt = 0;
            for (uint32_t py = y0; py < y1; ++py) {
                for (uint32_t px = x0; px < x1; ++px) {
                    const size_t idx = (static_cast<size_t>(py) * sw + px) * 4u;
                    double a = static_cast<double>(src[idx + 3]) / 255.0;
                    r_sum += static_cast<double>(src[idx + 0]) * a;
                    g_sum += static_cast<double>(src[idx + 1]) * a;
                    b_sum += static_cast<double>(src[idx + 2]) * a;
                    a_sum += a;
                    ++cnt;
                }
            }
            const size_t didx = (static_cast<size_t>(y) * dw + x) * 4u;
            if (cnt > 0 && a_sum > 1e-6) {
                dst[didx + 0] = static_cast<uint8_t>(std::clamp(std::round(r_sum / a_sum), 0.0, 255.0));
                dst[didx + 1] = static_cast<uint8_t>(std::clamp(std::round(g_sum / a_sum), 0.0, 255.0));
                dst[didx + 2] = static_cast<uint8_t>(std::clamp(std::round(b_sum / a_sum), 0.0, 255.0));
                dst[didx + 3] = static_cast<uint8_t>(std::clamp(std::round((a_sum / cnt) * 255.0), 0.0, 255.0));
            }
        }
    }
}

// Cria um HICON ARGB 32-bit Win32 ao vivo para a barra de título da janela, barra de tarefas, Alt-Tab e bandeja do sistema
inline HICON CreateThemedHiconFromRgba128(const std::vector<uint8_t>& rgba128, uint32_t icon_sz) {
    std::vector<uint8_t> scaled;
    if (icon_sz == kGabcordLogoWidth && rgba128.size() == static_cast<size_t>(kGabcordLogoWidth) * kGabcordLogoHeight * 4u) {
        scaled = rgba128;
    } else {
        DownsampleRgbaArea(rgba128, kGabcordLogoWidth, kGabcordLogoHeight, icon_sz, icon_sz, scaled);
    }

    BITMAPV5HEADER bi{};
    bi.bV5Size        = sizeof(BITMAPV5HEADER);
    bi.bV5Width       = static_cast<LONG>(icon_sz);
    bi.bV5Height      = -static_cast<LONG>(icon_sz); // DIB de cima para baixo
    bi.bV5Planes      = 1;
    bi.bV5BitCount    = 32;
    bi.bV5Compression = BI_BITFIELDS;
    bi.bV5RedMask     = 0x00FF0000;
    bi.bV5GreenMask   = 0x0000FF00;
    bi.bV5BlueMask    = 0x000000FF;
    bi.bV5AlphaMask   = 0xFF000000;

    void* bits = nullptr;
    HDC hdc = GetDC(nullptr);
    HBITMAP hColor = CreateDIBSection(hdc, reinterpret_cast<BITMAPINFO*>(&bi), DIB_RGB_COLORS, &bits, nullptr, 0);
    ReleaseDC(nullptr, hdc);
    if (!hColor || !bits) {
        if (hColor) DeleteObject(hColor);
        return nullptr;
    }

    auto* dst = static_cast<uint8_t*>(bits);
    const size_t n = static_cast<size_t>(icon_sz) * icon_sz;
    for (size_t i = 0; i < n; ++i) {
        dst[i * 4 + 0] = scaled[i * 4 + 2]; // B
        dst[i * 4 + 1] = scaled[i * 4 + 1]; // G
        dst[i * 4 + 2] = scaled[i * 4 + 0]; // R
        dst[i * 4 + 3] = scaled[i * 4 + 3]; // A
    }

    HBITMAP hMask = CreateBitmap(static_cast<int>(icon_sz), static_cast<int>(icon_sz), 1, 1, nullptr);
    ICONINFO ii{};
    ii.fIcon    = TRUE;
    ii.hbmMask  = hMask;
    ii.hbmColor = hColor;
    HICON hicon = CreateIconIndirect(&ii);
    DeleteObject(hColor);
    if (hMask) DeleteObject(hMask);
    return hicon;
}

// Grava um arquivo ICO genuíno do Windows com várias resoluções (DIBs BGRA 32-bit de 128, 48, 32 e 16 px + máscara AND)
inline bool WriteThemedIcoFile(const std::vector<uint8_t>& rgba128, const std::string& ico_path) {
    const uint32_t sizes[4] = { 128u, 48u, 32u, 16u };
    std::vector<std::vector<uint8_t>> images(4);

    for (size_t k = 0; k < 4; ++k) {
        const uint32_t sz = sizes[k];
        std::vector<uint8_t> rgba;
        if (sz == kGabcordLogoWidth) rgba = rgba128;
        else DownsampleRgbaArea(rgba128, kGabcordLogoWidth, kGabcordLogoHeight, sz, sz, rgba);

        const uint32_t xor_bytes = sz * sz * 4u;
        const uint32_t and_stride = ((sz + 31u) / 32u) * 4u;
        const uint32_t and_bytes = and_stride * sz;

        std::vector<uint8_t> dib(sizeof(BITMAPINFOHEADER) + xor_bytes + and_bytes, 0);
        BITMAPINFOHEADER bih{};
        bih.biSize        = sizeof(BITMAPINFOHEADER);
        bih.biWidth       = static_cast<LONG>(sz);
        bih.biHeight      = static_cast<LONG>(sz * 2u); // altura combinada XOR + AND
        bih.biPlanes      = 1;
        bih.biBitCount    = 32;
        bih.biCompression = BI_RGB;
        bih.biSizeImage   = xor_bytes + and_bytes;
        std::memcpy(dib.data(), &bih, sizeof(bih));

        // Bitmap XOR BGRA de baixo para cima
        uint8_t* px = dib.data() + sizeof(BITMAPINFOHEADER);
        uint8_t* mask = px + xor_bytes;
        for (uint32_t y = 0; y < sz; ++y) {
            const uint32_t src_y = sz - 1u - y;
            for (uint32_t x = 0; x < sz; ++x) {
                const size_t si = (static_cast<size_t>(src_y) * sz + x) * 4u;
                const size_t di = (static_cast<size_t>(y) * sz + x) * 4u;
                px[di + 0] = rgba[si + 2]; // B
                px[di + 1] = rgba[si + 1]; // G
                px[di + 2] = rgba[si + 0]; // R
                px[di + 3] = rgba[si + 3]; // A
                if (rgba[si + 3] < 16u) {
                    mask[y * and_stride + (x >> 3)] |= static_cast<uint8_t>(0x80u >> (x & 7u));
                }
            }
        }
        images[k] = std::move(dib);
    }

    // Cabeçalho ICO (6 bytes) + 4 entradas de diretório (64 bytes)
    std::vector<uint8_t> out;
    const uint32_t header_sz = 6u + 4u * 16u;
    size_t total_sz = header_sz;
    for (const auto& im : images) total_sz += im.size();
    out.resize(total_sz, 0);

    // ICONDIR
    out[0] = 0; out[1] = 0; // reservado
    out[2] = 1; out[3] = 0; // tipo = ICO
    out[4] = 4; out[5] = 0; // quantidade = 4

    uint32_t offset = header_sz;
    for (size_t k = 0; k < 4; ++k) {
        uint8_t* e = out.data() + 6u + k * 16u;
        const uint32_t sz = sizes[k];
        const uint32_t bytes = static_cast<uint32_t>(images[k].size());
        e[0] = (sz >= 256u) ? 0u : static_cast<uint8_t>(sz);
        e[1] = (sz >= 256u) ? 0u : static_cast<uint8_t>(sz);
        e[2] = 0; // paleta
        e[3] = 0; // reservado
        e[4] = 1; e[5] = 0; // planos
        e[6] = 32; e[7] = 0; // bpp
        std::memcpy(e + 8, &bytes, 4);
        std::memcpy(e + 12, &offset, 4);
        std::memcpy(out.data() + offset, images[k].data(), bytes);
        offset += bytes;
    }

    try {
        std::filesystem::path p = PathFromUtf8(ico_path);
        std::error_code ec;
        std::filesystem::create_directories(p.parent_path(), ec);
        std::ofstream f(p, std::ios::binary | std::ios::trunc);
        if (!f.is_open()) return false;
        f.write(reinterpret_cast<const char*>(out.data()), static_cast<std::streamsize>(out.size()));
        return f.good();
    } catch (...) {
        return false;
    }
}

inline std::string GetThemedIcoPath(int theme_id) {
    theme_id = std::clamp(theme_id, 0, 3);
    return GetAppDataDirUtf8() + "\\theme_icon_" + std::to_string(theme_id) + ".ico";
}

// Atualiza os atalhos GABCORD.lnk existentes na Área de Trabalho e no Menu Iniciar (ou cria Desktop\GABCORD.lnk se create_desktop_shortcut=true)
// e força o Windows Explorer a atualizar o ícone na hora via SHChangeNotify.
inline bool SyncGabcordShortcutsWithThemeIcon(int theme_id, bool create_desktop_shortcut = false) {
    std::vector<uint8_t> rgba;
    GenerateThemedLogoRgba(theme_id, rgba);
    const std::string ico_utf8 = GetThemedIcoPath(theme_id);
    if (!WriteThemedIcoFile(rgba, ico_utf8)) return false;

    const std::wstring w_ico = PathFromUtf8(ico_utf8).wstring();

    wchar_t exe_buf[MAX_PATH * 2]{};
    DWORD exe_len = GetModuleFileNameW(nullptr, exe_buf, static_cast<DWORD>(std::size(exe_buf)));
    if (exe_len == 0) return false;
    std::filesystem::path exe_path(exe_buf);
    std::wstring exe_dir = exe_path.parent_path().wstring();

    auto update_or_create_lnk = [&](const std::filesystem::path& lnk_path, bool allow_create) -> bool {
        std::error_code ec;
        const bool exists = std::filesystem::exists(lnk_path, ec);
        if (!exists && !allow_create) return false;

        IShellLinkW* psl = nullptr;
        HRESULT hr = CoCreateInstance(CLSID_ShellLink, nullptr, CLSCTX_INPROC_SERVER,
                                      IID_IShellLinkW, reinterpret_cast<void**>(&psl));
        if (FAILED(hr) || !psl) return false;

        IPersistFile* ppf = nullptr;
        hr = psl->QueryInterface(IID_IPersistFile, reinterpret_cast<void**>(&ppf));
        if (FAILED(hr) || !ppf) {
            psl->Release();
            return false;
        }

        if (exists) {
            ppf->Load(lnk_path.wstring().c_str(), STGM_READWRITE);
        } else {
            psl->SetPath(exe_path.wstring().c_str());
            psl->SetWorkingDirectory(exe_dir.c_str());
            psl->SetDescription(L"GABCORD - Call Ultra-Leve e Chat");
        }
        psl->SetIconLocation(w_ico.c_str(), 0);
        hr = ppf->Save(lnk_path.wstring().c_str(), TRUE);
        ppf->Release();
        psl->Release();
        if (SUCCEEDED(hr)) {
            SHChangeNotify(SHCNE_UPDATEITEM, SHCNF_PATHW | SHCNF_FLUSHNOWAIT, lnk_path.wstring().c_str(), nullptr);
            return true;
        }
        return false;
    };

    bool any_updated = false;
    PWSTR desk_w = nullptr;
    if (SUCCEEDED(SHGetKnownFolderPath(FOLDERID_Desktop, 0, nullptr, &desk_w)) && desk_w) {
        std::filesystem::path desk_lnk = std::filesystem::path(desk_w) / L"GABCORD.lnk";
        if (update_or_create_lnk(desk_lnk, create_desktop_shortcut)) any_updated = true;
        CoTaskMemFree(desk_w);
    }

    PWSTR prog_w = nullptr;
    if (SUCCEEDED(SHGetKnownFolderPath(FOLDERID_Programs, 0, nullptr, &prog_w)) && prog_w) {
        std::filesystem::path sm_lnk = std::filesystem::path(prog_w) / L"GABCORD.lnk";
        if (update_or_create_lnk(sm_lnk, false)) any_updated = true;
        CoTaskMemFree(prog_w);
    }

    if (any_updated) {
        SHChangeNotify(SHCNE_ASSOCCHANGED, SHCNF_IDLIST, nullptr, nullptr);
    }
    return any_updated || !create_desktop_shortcut;
}

} // namespace velox
