// Testes da leveza do app: ritmo dos quadros, segundo plano, texturas e cópias de estado.
// Rodam na suíte completa e sozinhos com "gabcord_tests.exe --leveza-only".

#include "client/frame_pacing.hpp"
#include "common/global_keys.hpp"
#include "client/process_power.hpp"
#include "client/window_cover.hpp"
#include "video/mf_decoder.hpp"
#include "video/mf_encoder.hpp"
#include "video/video_processor.hpp"

#include <objbase.h>

#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <functional>
#include <set>

namespace velox {
namespace {

int g_lev_failures = 0;

#define LCHECK(cond, ...) do { \
    if (cond) { std::printf("  [PASS] "); } \
    else { std::printf("  [FAIL] "); ++g_lev_failures; } \
    std::printf(__VA_ARGS__); std::printf("\n"); \
} while (0)

// Simula um minuto da janela, milissegundo a milissegundo, num monitor de 144 Hz
int FramesPerMinute(const std::function<void(FramePace&, uint32_t)>& situation) {
    int frames = 0;
    uint32_t last_draw = 0, last_input = 0xF0000000u;
    for (uint32_t t = 1; t <= 60000; ++t) {
        FramePace p;
        situation(p, t);
        if (p.input) last_input = t;
        p.since_input_ms = last_input == 0xF0000000u ? 0xFFFFFFu : t - last_input;
        p.since_draw_ms = t - last_draw;
        if (p.since_draw_ms < 7u) continue; // vsync
        if (MsUntilNextFrame(p) > 0) continue;
        ++frames;
        last_draw = t;
    }
    return frames;
}

// O aviso do atalho chega na thread da interface, e só para teclas que são atalho
void TestHotkeyWake() {
    const HWND wnd = CreateWindowExW(0, L"STATIC", L"", 0, 0, 0, 0, 0, HWND_MESSAGE, nullptr, GetModuleHandleW(nullptr), nullptr);
    constexpr UINT kWake = WM_APP + 7;
    MSG m{};
    const auto woke = [&] { return PeekMessageW(&m, wnd, kWake, kWake, PM_REMOVE) != 0; };
    global_keys::SetActiveForTest(true);
    global_keys::SetWakeForTest(wnd, kWake);
    global_keys::ConsumePress(0x78); // F9 passa a ser um atalho
    global_keys::InjectForTest(0x57, true); // W, a tecla de andar do jogo
    global_keys::InjectForTest(0x57, false);
    LCHECK(!woke(), "tecla do jogo não acorda a interface");
    global_keys::InjectForTest(0x78, true);
    LCHECK(woke(), "atalho acorda a interface na hora");
    LCHECK(global_keys::ConsumePress(0x78), "e o toque está lá para ser atendido");
    global_keys::RevalidateStuckKeys();
    LCHECK(global_keys::IsDown(0x78), "tecla recém-apertada não é tomada por presa");
    global_keys::InjectForTest(0x78, false);
    global_keys::SetWakeForTest(nullptr, 0);
    global_keys::SetActiveForTest(false);
    DestroyWindow(wnd);

    // A thread de verdade liga e desliga sozinha, sem travar
    const bool ok = global_keys::Start(nullptr, 0);
    const bool active = global_keys::IsActive();
    global_keys::Stop();
    LCHECK(ok == active && !global_keys::IsActive(), "thread das teclas liga e desliga");
}

void TestFramePacing() {
    const int idle = FramesPerMinute([](FramePace&, uint32_t) {});
    LCHECK(idle <= 120, "janela parada: %d quadros por minuto", idle);

    const int speaking = FramesPerMinute([](FramePace& p, uint32_t) { p.animating = true; });
    LCHECK(speaking >= 1700 && speaking <= 2000, "alguém falando com a janela em foco: %d quadros por minuto", speaking);

    const int away = FramesPerMinute([](FramePace& p, uint32_t) { p.animating = true; p.focused = false; });
    LCHECK(away <= 1000 && away >= 850, "alguém falando com um jogo em foco: %d quadros por minuto", away);
    const int away_busy = FramesPerMinute([](FramePace& p, uint32_t t) { p.changed = t % 20 == 0; p.focused = false; });
    LCHECK(away_busy <= 1000, "call agitada (50 mudanças por segundo) sem foco: %d quadros por minuto", away_busy);
    LCHECK(UiTickMs(true, false) == 45 && UiTickMs(false, true) == 150 && UiTickMs(false, false) == 500,
           "ronda do TickUi: curta em call, longa com tudo parado");
    const int away_idle = FramesPerMinute([](FramePace& p, uint32_t) { p.focused = false; });
    LCHECK(away_idle <= 60, "parada e sem foco: %d quadros por minuto", away_idle);
    const int fluid = FramesPerMinute([](FramePace& p, uint32_t) { p.fluid = true; });
    LCHECK(fluid >= 8500 && fluid <= 8700, "arrastar, rolar e abrir janela seguem os 144 Hz do monitor: %d quadros por minuto", fluid);
    const int fluid_game = FramesPerMinute([](FramePace& p, uint32_t) { p.fluid = true; p.hover = true; p.game_open = true; });
    LCHECK(fluid_game <= 4100 && fluid_game >= 3000, "com jogo aberto o mesmo movimento fica em 60: %d quadros por minuto", fluid_game);
    const int passeio = FramesPerMinute([](FramePace& p, uint32_t) { p.hover = true; });
    LCHECK(passeio <= 4100, "só passear o mouse continua em 60: %d quadros por minuto", passeio);
    FramePace touch;
    touch.input = true;
    touch.focused = false;
    LCHECK(MsUntilNextFrame(touch) == 0, "passar o mouse na janela sem foco desenha na hora");

    FramePace click;
    click.input = true;
    LCHECK(MsUntilNextFrame(click) == 0, "clique e tecla desenham na hora, mesmo logo depois de outro quadro");
    FramePace news;
    news.changed = true;
    LCHECK(MsUntilNextFrame(news) == 0, "mensagem nova aparece na hora");
    FramePace after;
    after.since_input_ms = 60;
    after.since_draw_ms = 16;
    LCHECK(MsUntilNextFrame(after) == 0, "logo depois do clique segue a 60 quadros por segundo");
    FramePace toast;
    toast.since_draw_ms = 100;
    toast.due_in_ms = 200;
    LCHECK(MsUntilNextFrame(toast) == 200, "aviso na tela: dorme até a hora de ele sumir");
    toast.due_in_ms = 0;
    toast.focused = false;
    toast.since_draw_ms = 20;
    LCHECK(MsUntilNextFrame(toast) == 40, "hora marcada não fura o teto da janela sem foco");
    const int hover = FramesPerMinute([](FramePace& p, uint32_t) { p.hover = true; });
    LCHECK(hover <= 4000 && hover >= 3600, "mouse passeando num monitor de 144 Hz: %d quadros por minuto", hover);
    const int drag = FramesPerMinute([](FramePace& p, uint32_t) { p.input = true; });
    LCHECK(drag > 8000, "arrastar e rolar seguem na taxa do monitor: %d quadros por minuto", drag);
}

void TestWindowCover() {
    const RECT me{100, 100, 900, 700};
    LCHECK(RectsCoverAll(me, {{0, 0, 1920, 1080}}), "jogo em tela cheia tapa a janela");
    LCHECK(RectsCoverAll(me, {{0, 0, 500, 1080}, {500, 0, 1920, 1080}}), "duas janelas lado a lado tapam a janela");
    LCHECK(!RectsCoverAll(me, {{0, 0, 899, 1080}}), "uma coluna de 1 pixel aparecendo já conta como visível");
    LCHECK(!RectsCoverAll(me, {{200, 200, 300, 300}}) && !RectsCoverAll(me, {}), "janela pequena por cima não tapa");

    // Com janelas de verdade, escondidas fora da tela
    const wchar_t* cls = L"GabcordTesteTapada";
    WNDCLASSW wc{};
    wc.lpfnWndProc = DefWindowProcW;
    wc.hInstance = GetModuleHandleW(nullptr);
    wc.lpszClassName = cls;
    RegisterClassW(&wc);
    auto janela = [&](int x, int y, int w, int h) {
        HWND wnd = CreateWindowExW(WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE, cls, L"", WS_POPUP, x, y, w, h, nullptr, nullptr, wc.hInstance, nullptr);
        ShowWindow(wnd, SW_SHOWNOACTIVATE);
        return wnd;
    };
    HWND below = janela(-20000, -20000, 400, 300);
    LCHECK(!IsWindowFullyCovered(below), "janela sozinha não está tapada");
    HWND top = janela(-20010, -20010, 500, 400);
    SetWindowPos(top, HWND_TOP, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
    SetWindowPos(below, top, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
    LCHECK(IsWindowFullyCovered(below), "janela maior por cima tapa");
    LCHECK(!IsWindowFullyCovered(top), "a de cima continua visível");
    LARGE_INTEGER f, a, b;
    QueryPerformanceFrequency(&f);
    QueryPerformanceCounter(&a);
    for (int i = 0; i < 200; ++i) IsWindowFullyCovered(below);
    QueryPerformanceCounter(&b);
    std::printf("  conferir se está tapada: %.0f us\n", static_cast<double>(b.QuadPart - a.QuadPart) * 1e6 / static_cast<double>(f.QuadPart) / 200.0);
    ShowWindow(top, SW_HIDE);
    LCHECK(!IsWindowFullyCovered(below), "saiu de cima: volta a ser visível");
    DestroyWindow(top);
    DestroyWindow(below);
}

void TestPowerMode() {
    auto state = [] {
        PROCESS_POWER_THROTTLING_STATE st{};
        st.Version = PROCESS_POWER_THROTTLING_CURRENT_VERSION;
        GetProcessInformation(GetCurrentProcess(), ProcessPowerThrottling, &st, sizeof(st));
        return st;
    };
    LCHECK(ApplyPowerMode(PowerMode::Economy) && (state().StateMask & PROCESS_POWER_THROTTLING_EXECUTION_SPEED),
           "na bandeja sem call o processo entra no modo econômico do Windows");
    LCHECK(ApplyPowerMode(PowerMode::Call) && (state().ControlMask & PROCESS_POWER_THROTTLING_EXECUTION_SPEED) &&
               (state().StateMask & PROCESS_POWER_THROTTLING_EXECUTION_SPEED) == 0,
           "em call o modo econômico fica proibido, mesmo minimizado");
    LCHECK(ApplyPowerMode(PowerMode::Normal) && state().ControlMask == 0, "janela aberta sem call: o Windows decide");
}

// Lê a imagem BGRA do renderizador para a CPU (média dos canais e os pixels, para comparar)
bool LeBgra(ID3D11Device* dev, ID3D11DeviceContext* ctx, const GpuNv12Renderer& r, std::vector<uint8_t>& px) {
    if (!r.BgraSrv()) return false;
    ID3D11Resource* res = nullptr;
    r.BgraSrv()->GetResource(&res);
    if (!res) return false;
    D3D11_TEXTURE2D_DESC sd{};
    sd.Width = r.Width();
    sd.Height = r.Height();
    sd.MipLevels = 1;
    sd.ArraySize = 1;
    sd.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
    sd.SampleDesc.Count = 1;
    sd.Usage = D3D11_USAGE_STAGING;
    sd.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    ID3D11Texture2D* stg = nullptr;
    bool ok = false;
    if (SUCCEEDED(dev->CreateTexture2D(&sd, nullptr, &stg)) && stg) {
        ctx->CopyResource(stg, res);
        D3D11_MAPPED_SUBRESOURCE mp{};
        if (SUCCEEDED(ctx->Map(stg, 0, D3D11_MAP_READ, 0, &mp)) && mp.pData) {
            px.resize(static_cast<size_t>(sd.Width) * sd.Height * 4);
            for (uint32_t y = 0; y < sd.Height; ++y)
                std::memcpy(px.data() + static_cast<size_t>(y) * sd.Width * 4, static_cast<const uint8_t*>(mp.pData) + static_cast<size_t>(y) * mp.RowPitch, sd.Width * 4);
            ctx->Unmap(stg, 0);
            ok = true;
        }
        stg->Release();
    }
    res->Release();
    return ok;
}

// Quem assiste uma transmissão: o quadro decodificado pela placa vai direto para a interface, sem passar pela CPU,
// e a imagem é a mesma do caminho antigo (que continua valendo quando a placa não deixa)
void TestQuadroNaPlaca() {
    CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    constexpr uint32_t W = 1280, H = 720;
    ID3D11Device* dev = nullptr; // o de quem transmite (codifica)
    ID3D11DeviceContext* ctx = nullptr;
    ID3D11Device* ui = nullptr; // o da janela, com as mesmas opções do client_main (sem VIDEO_SUPPORT)
    ID3D11DeviceContext* ui_ctx = nullptr;
    const D3D_FEATURE_LEVEL lv[] = {D3D_FEATURE_LEVEL_11_1, D3D_FEATURE_LEVEL_11_0};
    if (FAILED(D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr,
                                 D3D11_CREATE_DEVICE_BGRA_SUPPORT | D3D11_CREATE_DEVICE_VIDEO_SUPPORT,
                                 lv, 2, D3D11_SDK_VERSION, &dev, nullptr, &ctx)) || !dev ||
        FAILED(D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr,
                                 D3D11_CREATE_DEVICE_BGRA_SUPPORT | D3D11_CREATE_DEVICE_PREVENT_INTERNAL_THREADING_OPTIMIZATIONS,
                                 lv, 2, D3D11_SDK_VERSION, &ui, nullptr, &ui_ctx)) || !ui) {
        std::printf("  [PULA] sem placa de vídeo: quadro na placa não testado\n");
        if (ctx) ctx->Release();
        if (dev) dev->Release();
        return;
    }
    // Imagem com detalhe (blocos, degradê e texto fino) para a diferença aparecer se algo sair torto
    std::vector<uint8_t> src(static_cast<size_t>(W) * H * 4);
    for (uint32_t y = 0; y < H; ++y)
        for (uint32_t x = 0; x < W; ++x) {
            uint8_t* p = &src[(static_cast<size_t>(y) * W + x) * 4];
            const bool bloco = ((x / 32) + (y / 32)) % 2;
            p[0] = static_cast<uint8_t>(bloco ? 200 : (x * 255) / W);
            p[1] = static_cast<uint8_t>((y * 255) / H);
            p[2] = static_cast<uint8_t>((x % 7 == 0 || y % 9 == 0) ? 240 : 40);
            p[3] = 255;
        }
    D3D11_TEXTURE2D_DESC td{};
    td.Width = W;
    td.Height = H;
    td.MipLevels = 1;
    td.ArraySize = 1;
    td.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
    td.SampleDesc.Count = 1;
    td.Usage = D3D11_USAGE_DEFAULT;
    td.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_RENDER_TARGET;
    const D3D11_SUBRESOURCE_DATA init{src.data(), W * 4, 0};
    ID3D11Texture2D* bgra = nullptr;
    dev->CreateTexture2D(&td, &init, &bgra);
    GpuVideoProcessor vp;
    MfVideoEncoder enc;
    const bool pronto = bgra && vp.Init(dev, ctx, W, H, W, H) && enc.Init(VideoCodec::H264, W, H, 60, 6000, dev);
    LCHECK(pronto, "codificador da transmissão abre (%s)", enc.EncoderName().c_str());
    std::vector<EncodedVideoFrame> quadros, saida;
    std::vector<uint8_t> cpu_nv12;
    for (int i = 0; pronto && i < 12; ++i) {
        ID3D11Texture2D* nv12 = vp.ProcessBgraToNv12(bgra);
        const auto limite = std::chrono::steady_clock::now() + std::chrono::seconds(2);
        bool ok = false;
        do {
            if (enc.UsesD3D11Input()) {
                ok = nv12 && enc.EncodeD3D11Texture(nv12, i * 166666ull, 166666ull, i == 0, saida);
            } else {
                uint32_t stride = 0;
                ok = nv12 && vp.ReadbackNv12ToCpu(nv12, cpu_nv12, stride) &&
                     enc.EncodeCpuNv12(cpu_nv12.data(), stride, i * 166666ull, 166666ull, i == 0, saida);
            }
            for (auto& f : saida) quadros.push_back(std::move(f));
            saida.clear();
        } while (!ok && std::chrono::steady_clock::now() < limite);
    }
    LCHECK(quadros.size() >= 6, "%zu quadros codificados", quadros.size());

    // Os dois caminhos, cada um com o seu decodificador, e a interface num terceiro dispositivo (o da janela)
    const auto decodifica = [&](MfVideoDecoder& d, bool placa, std::vector<DecodedNv12Frame>& pool, size_t& n,
                                std::set<void*>* texturas) {
        d.SetSharedOutput(placa);
        DecodedNv12Frame ultimo;
        bool tem = false;
        for (const auto& q : quadros) {
            if (!d.DecodeInto(q.data.data(), q.data.size(), q.pts_100ns, pool, n)) return false;
            for (size_t i = 0; i < n; ++i) {
                if (texturas && pool[i].gpu_shared) texturas->insert(pool[i].gpu_shared);
                std::swap(ultimo, pool[i]);
                tem = true;
            }
        }
        if (tem) std::swap(pool[0], ultimo);
        n = tem ? 1 : 0;
        return tem;
    };
    MfVideoDecoder dec_cpu, dec_placa;
    std::vector<DecodedNv12Frame> pool_cpu, pool_placa;
    size_t n_cpu = 0, n_placa = 0;
    std::set<void*> texturas;
    const bool ok_cpu = dec_cpu.Init(VideoCodec::H264, W, H) && decodifica(dec_cpu, false, pool_cpu, n_cpu, nullptr);
    const bool ok_placa = dec_placa.Init(VideoCodec::H264, W, H) && decodifica(dec_placa, true, pool_placa, n_placa, &texturas);
    LCHECK(ok_cpu && ok_placa, "os dois decodificadores entregam quadros");
    GpuNv12Renderer r_cpu, r_placa;
    r_cpu.Init(ui, ui_ctx);
    r_placa.Init(ui, ui_ctx);
    if (ok_cpu && ok_placa && dec_placa.IsHardwareAccelerated() && r_placa.CanSampleNv12()) {
        const DecodedNv12Frame& fc = pool_cpu[0];
        const DecodedNv12Frame& fp = pool_placa[0];
        LCHECK(fc.gpu_shared == nullptr && !fc.y_plane.empty(), "sem pedir, o quadro vem pela CPU como antes");
        LCHECK(fp.gpu_shared != nullptr && fp.y_plane.capacity() == 0 && !dec_placa.SharedOutputFailed(),
               "pedindo, o quadro fica na placa (sem os ~1,4 MB na CPU deste tamanho)");
        LCHECK(texturas.size() >= 2 && texturas.size() <= 3, "o decodificador gira num anel de %zu texturas sem ninguém ler", texturas.size());
        const bool up = r_cpu.UploadAndConvert(fc.y_plane.data(), fc.y_stride, fc.uv_plane.data(), fc.uv_stride, fc.width, fc.height);
        const bool sh = r_placa.ConvertShared(fp.gpu_shared, fp.gpu_gen, fp.width, fp.height);
        std::vector<uint8_t> a, b;
        const bool lidos = up && sh && LeBgra(ui, ui_ctx, r_cpu, a) && LeBgra(ui, ui_ctx, r_placa, b) && a.size() == b.size();
        double dif = 1e9, media = 0;
        if (lidos) {
            uint64_t soma = 0, soma_a = 0;
            for (size_t i = 0; i < a.size(); ++i) {
                soma += static_cast<uint64_t>(std::abs(int(a[i]) - int(b[i])));
                soma_a += a[i];
            }
            dif = static_cast<double>(soma) / a.size();
            media = static_cast<double>(soma_a) / a.size();
        }
        LCHECK(lidos && dif < 0.5 && media > 40, "a imagem direto da placa é a mesma da CPU (diferença média %.3f, brilho %.0f)", dif, media);
        // O mesmo quadro de novo: a chave já voltou para o decodificador, a interface fica com a imagem que tem
        LCHECK(r_placa.ConvertShared(fp.gpu_shared, fp.gpu_gen, fp.width, fp.height), "quadro repetido não trava nem falha");
        // Desligou (a interface recusou): os próximos quadros voltam a vir pela CPU, no mesmo decodificador
        size_t n2 = 0;
        dec_placa.SetSharedOutput(false);
        bool voltou = false;
        for (const auto& q : quadros) {
            dec_placa.DecodeInto(q.data.data(), q.data.size(), q.pts_100ns, pool_placa, n2);
            for (size_t i = 0; i < n2; ++i) voltou = voltou || (pool_placa[i].gpu_shared == nullptr && !pool_placa[i].y_plane.empty());
        }
        LCHECK(voltou, "desligado no meio, volta para a CPU sem recriar nada");
    } else {
        std::printf("  [PULA] esta placa não decodifica na GPU ou não lê NV12: fica o caminho pela CPU\n");
    }
    // Um handle que não abre: falha (para a interface voltar para a CPU), sem quebrar o renderizador
    GpuNv12Renderer r_ruim;
    r_ruim.Init(ui, ui_ctx);
    LCHECK(!r_ruim.ConvertShared(reinterpret_cast<void*>(static_cast<uintptr_t>(0x12345678)), 1, W, H), "textura que não abre é recusada");
    r_cpu.Shutdown();
    r_placa.Shutdown();
    r_ruim.Shutdown();
    dec_cpu.Shutdown();
    dec_placa.Shutdown();
    enc.Shutdown();
    vp.Shutdown();
    if (bgra) bgra->Release();
    ui_ctx->Release();
    ui->Release();
    ctx->Release();
    dev->Release();
}

} // namespace
} // namespace velox

int RunLevezaTests() {
    using namespace velox;
    std::printf("\n=== Leveza do app: quadros, segundo plano e memória ===\n");
    g_lev_failures = 0;
    TestHotkeyWake();
    TestFramePacing();
    TestWindowCover();
    TestPowerMode();
    TestQuadroNaPlaca();
    return g_lev_failures;
}
