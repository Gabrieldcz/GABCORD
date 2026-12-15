// --resistencia-only [ciclos] [camera]: abre e fecha microfone, saída, som do PC, tela, encoder e decoder centenas de
// vezes e confere se sobrou memória, handle ou thread. A câmera de verdade só entra se pedirem (a luz dela acende).

#include "audio/wasapi_audio.hpp"
#include "video/camera_capture.hpp"
#include "video/mf_decoder.hpp"
#include "video/mf_encoder.hpp"
#include "video/screen_capture.hpp"

#include <windows.h>
#include <objbase.h>
#include <psapi.h>
#include <tlhelp32.h>

#include <chrono>
#include <cstdio>
#include <functional>
#include <string>
#include <thread>
#include <vector>

using namespace velox;

namespace {

int g_resistencia_failures = 0;

struct Uso {
    long handles = 0, threads = 0, gdi = 0, user = 0;
    double mb = 0.0;
};

Uso Agora() {
    Uso u;
    DWORD h = 0;
    GetProcessHandleCount(GetCurrentProcess(), &h);
    u.handles = static_cast<long>(h);
    u.gdi = static_cast<long>(GetGuiResources(GetCurrentProcess(), GR_GDIOBJECTS));
    u.user = static_cast<long>(GetGuiResources(GetCurrentProcess(), GR_USEROBJECTS));
    PROCESS_MEMORY_COUNTERS_EX mem{};
    GetProcessMemoryInfo(GetCurrentProcess(), reinterpret_cast<PROCESS_MEMORY_COUNTERS*>(&mem), sizeof(mem));
    u.mb = static_cast<double>(mem.PrivateUsage) / 1048576.0;
    HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPTHREAD, 0);
    if (snap != INVALID_HANDLE_VALUE) {
        THREADENTRY32 te{};
        te.dwSize = sizeof(te);
        for (BOOL ok = Thread32First(snap, &te); ok; ok = Thread32Next(snap, &te)) {
            if (te.th32OwnerProcessID == GetCurrentProcessId()) ++u.threads;
        }
        CloseHandle(snap);
    }
    return u;
}

// Compara depois do aquecimento (1/4 dos ciclos) com o fim: cache e pool do Windows enchem no começo e não contam
// cache_mb: o driver da placa enche um cache de ~20 a 40 MB nos primeiros 60 ciclos e para ali (medido até 150)
void Repete(const char* nome, int ciclos, const std::function<bool(int)>& ciclo, double cache_mb = 4.0) {
    const int aquece = std::max(5, ciclos / 4);
    Uso base;
    int falhas = 0;
    const auto t0 = std::chrono::steady_clock::now();
    for (int i = 0; i < aquece + ciclos; ++i) {
        if (i == aquece) {
            std::this_thread::sleep_for(std::chrono::milliseconds(300));
            base = Agora();
        }
        if (!ciclo(i)) ++falhas;
        if (falhas > 5 && falhas == i + 1) {
            std::printf("  [PULADO] %s: não abre neste PC\n", nome);
            return;
        }
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(600));
    const Uso fim = Agora();
    const double s = std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();
    const bool ok = falhas == 0 && fim.handles - base.handles < ciclos / 8 + 8 && fim.threads - base.threads < 6 &&
                    fim.gdi - base.gdi < 5 && fim.user - base.user < 5 && fim.mb - base.mb < cache_mb + ciclos * 0.02;
    std::printf("  [%s] %s, %d vezes: handles %+ld, threads %+ld, GDI %+ld, USER %+ld, memória %+.1f MB (%.0f ms por vez, %d falhas)\n",
                ok ? "PASS" : "FAIL", nome, ciclos, fim.handles - base.handles, fim.threads - base.threads,
                fim.gdi - base.gdi, fim.user - base.user, fim.mb - base.mb, 1000.0 * s / (aquece + ciclos), falhas);
    if (!ok) ++g_resistencia_failures;
}

void NvFake(std::vector<uint8_t>& nv12, uint32_t w, uint32_t h, int n) {
    nv12.resize(static_cast<size_t>(w) * h * 3 / 2);
    for (size_t i = 0; i < nv12.size(); ++i) nv12[i] = static_cast<uint8_t>((i * 7 + static_cast<size_t>(n) * 31) >> 3);
}

bool EncodeDecode(uint32_t w, uint32_t h, bool hardware, bool dxva, int i) {
    MfVideoEncoder enc;
    MfVideoDecoder dec;
    if (!enc.Init(VideoCodec::H264, w, h, 30, 1500, nullptr, hardware)) return false;
    if (!dec.Init(VideoCodec::H264, w, h, dxva)) return false;
    std::vector<uint8_t> nv12;
    std::vector<EncodedVideoFrame> out;
    std::vector<DecodedNv12Frame> quadros;
    int saiu = 0;
    for (int n = 0; n < 6; ++n) {
        NvFake(nv12, w, h, i + n);
        out.clear();
        enc.EncodeCpuNv12(nv12.data(), w, static_cast<uint64_t>(n) * 333333u, 333333u, n == 0, out);
        for (const auto& f : out) {
            quadros.clear();
            dec.Decode(f.data.data(), f.data.size(), f.pts_100ns, quadros);
            ++saiu;
        }
    }
    return saiu > 0;
}

} // namespace

int RunResistenciaTests(int ciclos, bool camera) {
    g_resistencia_failures = 0;
    std::printf("\n=== Resistência: abrir e fechar %d vezes ===\n", ciclos);
    CoInitializeEx(nullptr, COINIT_MULTITHREADED);

    AudioEngineSettings cfg;
    cfg.master_output_volume = 0.0f;
    cfg.call_sounds_enabled = false;
    Repete("Motor de áudio inteiro", ciclos / 4, [&](int) {
        AudioEngine a;
        a.SetMuted(true);
        a.SetCallActive(true);
        const bool ok = a.Start(cfg, [](const uint8_t*, size_t, uint32_t, bool) {});
        std::this_thread::sleep_for(std::chrono::milliseconds(60));
        a.Stop();
        return ok;
    });
    {
        AudioEngine a;
        a.SetMuted(true);
        a.Start(cfg, [](const uint8_t*, size_t, uint32_t, bool) {});
        Repete("Entrar e sair da call (microfone e saída)", ciclos, [&](int) {
            const uint32_t antes = a.GetHealth().capture_frames;
            a.SetCallActive(true);
            bool ok = false;
            for (int k = 0; k < 300 && !ok; ++k) {
                std::this_thread::sleep_for(std::chrono::milliseconds(5));
                ok = a.GetHealth().capture_frames != antes;
            }
            a.SetCallActive(false);
            for (int k = 0; k < 100 && !a.IsCaptureStandby(); ++k) std::this_thread::sleep_for(std::chrono::milliseconds(5));
            return ok;
        });
        a.SetCallActive(true);
        std::this_thread::sleep_for(std::chrono::milliseconds(300));
        uint32_t pior = 0, soma = 0;
        int trocas = 0;
        Repete("Trocar de aparelho no meio da call", ciclos, [&](int i) {
            a.ResetHealth();
            const auto t0 = std::chrono::steady_clock::now();
            a.NotifyDefaultDeviceChanged((i % 2) == 0); // o Windows avisou que o padrão mudou: reabre
            std::this_thread::sleep_for(std::chrono::milliseconds(15));
            const AudioEngine::Health h0 = a.GetHealth();
            bool ok = false;
            for (int k = 0; k < 400 && !ok; ++k) {
                std::this_thread::sleep_for(std::chrono::milliseconds(5));
                const AudioEngine::Health h = a.GetHealth();
                ok = h.capture_frames > h0.capture_frames + 1 && h.render_frames > h0.render_frames + 1;
            }
            const uint32_t ms = static_cast<uint32_t>(std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - t0).count());
            pior = std::max(pior, ms);
            soma += ms;
            ++trocas;
            return ok;
        });
        std::printf("  troca de aparelho: som de volta em %u ms em média, pior %u ms\n", soma / static_cast<uint32_t>(std::max(1, trocas)), pior);
        a.Stop();
    }
    {
        AudioEngine a;
        a.Start(cfg, [](const uint8_t*, size_t, uint32_t, bool) {});
        Repete("Som do PC na transmissão", ciclos / 2, [&](int) {
            const bool ok = a.StartLoopbackCapture([](const uint8_t*, size_t, uint32_t, bool) {});
            std::this_thread::sleep_for(std::chrono::milliseconds(40));
            a.StopLoopbackCapture();
            return ok;
        });
        a.Stop();
    }
    Repete("Captura de tela", ciclos, [&](int) {
        ScreenCapture cap;
        if (!cap.Init(0)) return false;
        ID3D11Texture2D* tex = nullptr;
        bool novo = false;
        cap.AcquireFrame(&tex, 30, novo);
        cap.Shutdown();
        return true;
    }, 48.0);
    Repete("Encoder da placa de vídeo + decoder da placa", ciclos / 2, [&](int i) { return EncodeDecode(1280, 720, true, true, i); }, 48.0);
    Repete("Encoder e decoder da câmera (CPU)", ciclos, [&](int i) { return EncodeDecode(640, 360, false, false, i); });
    if (camera) {
        Repete("Câmera de verdade", ciclos / 4, [&](int) {
            CameraCapture cam;
            if (!cam.Open("", 640, 360, 30)) return false;
            std::vector<uint8_t> nv12;
            int64_t ts = 0;
            bool ok = false;
            for (int k = 0; k < 80 && !ok; ++k) ok = cam.ReadFrameOrReopen(nv12, ts, 100) == CameraCapture::ReadResult::Frame;
            cam.Close();
            return ok;
        });
    }
    CoUninitialize();
    return g_resistencia_failures;
}
