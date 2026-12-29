#include "video/camera_capture.hpp"
#include "video/driver_thread_rescue.hpp"

#include <windows.h>
#include <mfapi.h>
#include <mfidl.h>
#include <mferror.h>
#include <mfreadwrite.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstdio>
#include <cstring>
#include <mutex>

namespace velox {

namespace {

std::string WideToUtf8Cam(const wchar_t* ws) {
    if (!ws || !*ws) return {};
    int len = WideCharToMultiByte(CP_UTF8, 0, ws, -1, nullptr, 0, nullptr, nullptr);
    if (len <= 1) return {};
    std::string out(static_cast<size_t>(len - 1), '\0');
    WideCharToMultiByte(CP_UTF8, 0, ws, -1, out.data(), len, nullptr, nullptr);
    return out;
}

std::wstring Utf8ToWideCam(const std::string& s) {
    if (s.empty()) return {};
    int len = MultiByteToWideChar(CP_UTF8, 0, s.c_str(), -1, nullptr, 0);
    if (len <= 1) return {};
    std::wstring out(static_cast<size_t>(len - 1), L'\0');
    MultiByteToWideChar(CP_UTF8, 0, s.c_str(), -1, out.data(), len);
    return out;
}

std::string SubtypeLabel(const GUID& g) {
    if (g == MFVideoFormat_NV12) return "NV12";
    if (g == MFVideoFormat_YUY2) return "YUY2";
    if (g == MFVideoFormat_MJPG) return "MJPG";
    if (g == MFVideoFormat_RGB32) return "RGB32";
    if (g == MFVideoFormat_RGB24) return "RGB24";
    if (g == MFVideoFormat_I420) return "I420";
    if (g == MFVideoFormat_IYUV) return "IYUV";
    if (g == MFVideoFormat_UYVY) return "UYVY";
    if (g == MFVideoFormat_H264) return "H264";
    char buf[16];
    const uint32_t fcc = g.Data1;
    std::snprintf(buf, sizeof(buf), "%c%c%c%c", static_cast<char>(fcc & 0xFF), static_cast<char>((fcc >> 8) & 0xFF),
                  static_cast<char>((fcc >> 16) & 0xFF), static_cast<char>((fcc >> 24) & 0xFF));
    return buf;
}

// Penalidade do formato nativo: sem compressão sai mais barato; MJPG é o que a maioria das webcams USB usa em 720p/1080p
int SubtypePenalty(const GUID& g) {
    if (g == MFVideoFormat_NV12) return 0;
    if (g == MFVideoFormat_YUY2) return 4;
    if (g == MFVideoFormat_MJPG) return 6;
    if (g == MFVideoFormat_I420 || g == MFVideoFormat_IYUV || g == MFVideoFormat_UYVY) return 6;
    if (g == MFVideoFormat_RGB32 || g == MFVideoFormat_RGB24) return 12;
    return -1; // H.264/HEVC nativos e formatos estranhos ficam de fora
}

struct ComInit {
    bool uninit = false;
    ComInit() {
        const HRESULT hr = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
        uninit = SUCCEEDED(hr); // RPC_E_CHANGED_MODE: a thread já tem COM, só usa
    }
    ~ComInit() { if (uninit) CoUninitialize(); }
};

} // namespace

void CameraPresetSize(int preset, uint32_t& out_w, uint32_t& out_h) {
    switch (preset) {
        case 0: out_w = 854; out_h = 480; break;
        case 2: out_w = 1920; out_h = 1080; break;
        default: out_w = 1280; out_h = 720; break;
    }
}

const char* CameraPresetLabel(int preset) {
    switch (preset) {
        case 0: return "480p";
        case 2: return "1080p";
        default: return "720p";
    }
}

uint32_t CameraBitrateKbps(uint32_t width, uint32_t height, uint32_t fps) {
    // ~0,043 bit por pixel: 720p30 = 1,2 Mbps, 480p30 ≈ 0,55 Mbps, 1080p30 ≈ 2,6 Mbps
    const double px = static_cast<double>(width) * static_cast<double>(height) * std::max(1u, fps);
    const double kbps = px * 0.0434 / 1000.0;
    return static_cast<uint32_t>(std::clamp(kbps, 350.0, 3500.0));
}

uint32_t CameraKbpsForGrid(uint32_t full_kbps, int cameras_in_call, bool screen_shared) {
    const uint32_t pct = (screen_shared || cameras_in_call >= 4) ? 60u : cameras_in_call == 3 ? 75u : 100u;
    return std::min(full_kbps, std::max(350u, full_kbps * pct / 100u));
}

// Recebe os quadros do source reader assíncrono (chamado nas threads de trabalho do Media Foundation)
class CameraReaderCallback final : public IMFSourceReaderCallback {
public:
    STDMETHODIMP QueryInterface(REFIID riid, void** ppv) override {
        if (!ppv) return E_POINTER;
        if (riid == __uuidof(IUnknown) || riid == __uuidof(IMFSourceReaderCallback)) {
            *ppv = static_cast<IMFSourceReaderCallback*>(this);
            AddRef();
            return S_OK;
        }
        *ppv = nullptr;
        return E_NOINTERFACE;
    }
    STDMETHODIMP_(ULONG) AddRef() override { return static_cast<ULONG>(++ref_); }
    STDMETHODIMP_(ULONG) Release() override {
        const long r = --ref_;
        if (r == 0) delete this;
        return static_cast<ULONG>(r);
    }

    STDMETHODIMP OnReadSample(HRESULT hr, DWORD, DWORD flags, LONGLONG ts, IMFSample* sample) override {
        std::lock_guard<std::mutex> lk(mtx_);
        if (sample) sample->AddRef();
        if (sample_) sample_->Release();
        sample_ = sample;
        status_ = hr;
        flags_ |= flags;
        ts_ = ts;
        done_ = true;
        cv_.notify_all();
        return S_OK;
    }
    STDMETHODIMP OnFlush(DWORD) override {
        std::lock_guard<std::mutex> lk(mtx_);
        flushed_ = true;
        cv_.notify_all();
        return S_OK;
    }
    STDMETHODIMP OnEvent(DWORD, IMFMediaEvent*) override { return S_OK; }

    // Espera a leitura pendente terminar. Devolve false no timeout.
    bool Wait(uint32_t timeout_ms, IMFSample*& out_sample, HRESULT& out_hr, DWORD& out_flags, LONGLONG& out_ts) {
        std::unique_lock<std::mutex> lk(mtx_);
        if (!cv_.wait_for(lk, std::chrono::milliseconds(timeout_ms), [&] { return done_; })) return false;
        out_sample = sample_;
        sample_ = nullptr;
        out_hr = status_;
        out_flags = flags_;
        out_ts = ts_;
        flags_ = 0;
        done_ = false;
        return true;
    }
    void ResetFlush() {
        std::lock_guard<std::mutex> lk(mtx_);
        flushed_ = false;
    }
    bool WaitFlush(uint32_t timeout_ms) {
        std::unique_lock<std::mutex> lk(mtx_);
        return cv_.wait_for(lk, std::chrono::milliseconds(timeout_ms), [&] { return flushed_; });
    }

private:
    ~CameraReaderCallback() {
        if (sample_) sample_->Release();
    }

    std::atomic<long> ref_{1};
    std::mutex mtx_;
    std::condition_variable cv_;
    IMFSample* sample_ = nullptr;
    HRESULT status_ = S_OK;
    DWORD flags_ = 0;
    LONGLONG ts_ = 0;
    bool done_ = false;
    bool flushed_ = false;
};

CameraCapture::~CameraCapture() {
    Close();
}

std::vector<CameraDeviceInfo> CameraCapture::EnumerateDevices() {
    std::vector<CameraDeviceInfo> list;
    ComInit com;
    if (FAILED(MFStartup(MF_VERSION, MFSTARTUP_LITE))) return list;

    IMFAttributes* attrs = nullptr;
    if (SUCCEEDED(MFCreateAttributes(&attrs, 1)) && attrs) {
        attrs->SetGUID(MF_DEVSOURCE_ATTRIBUTE_SOURCE_TYPE, MF_DEVSOURCE_ATTRIBUTE_SOURCE_TYPE_VIDCAP_GUID);
        IMFActivate** devs = nullptr;
        UINT32 count = 0;
        if (SUCCEEDED(MFEnumDeviceSources(attrs, &devs, &count)) && devs) {
            for (UINT32 i = 0; i < count; ++i) {
                CameraDeviceInfo info;
                WCHAR* s = nullptr;
                UINT32 n = 0;
                if (SUCCEEDED(devs[i]->GetAllocatedString(MF_DEVSOURCE_ATTRIBUTE_FRIENDLY_NAME, &s, &n)) && s) {
                    info.name = WideToUtf8Cam(s);
                    CoTaskMemFree(s);
                }
                s = nullptr;
                if (SUCCEEDED(devs[i]->GetAllocatedString(MF_DEVSOURCE_ATTRIBUTE_SOURCE_TYPE_VIDCAP_SYMBOLIC_LINK, &s, &n)) && s) {
                    info.id = WideToUtf8Cam(s);
                    CoTaskMemFree(s);
                }
                if (info.name.empty()) info.name = "Câmera " + std::to_string(i + 1);
                if (!info.id.empty()) list.push_back(std::move(info));
                devs[i]->Release();
            }
            CoTaskMemFree(devs);
        }
        attrs->Release();
    }
    MFShutdown();
    return list;
}

bool CameraCapture::Open(const std::string& device_id, uint32_t want_w, uint32_t want_h, uint32_t want_fps) {
    const DriverThreadRescue rescue; // abrir com a CPU cheia: ver driver_thread_rescue.hpp
    Close();
    last_error_.clear();
    open_id_ = device_id;
    open_w_ = want_w;
    open_h_ = want_h;
    open_fps_ = want_fps;
    if (FAILED(MFStartup(MF_VERSION, MFSTARTUP_LITE))) {
        last_error_ = "MFStartup falhou.";
        return false;
    }
    mf_started_ = true;
    want_fps = std::clamp(want_fps, 5u, 60u);
    want_h = std::max(want_h, 144u);
    want_w = std::max(want_w, 176u);

    // 1. Acha o dispositivo pelo link simbólico salvo; se não existir mais, usa a primeira câmera
    auto devices = EnumerateDevices();
    if (devices.empty()) {
        last_error_ = "Nenhuma câmera encontrada.";
        Close();
        return false;
    }
    const CameraDeviceInfo* chosen = &devices[0];
    for (const auto& d : devices) {
        if (!device_id.empty() && d.id == device_id) { chosen = &d; break; }
    }
    device_name_ = chosen->name;

    IMFAttributes* dev_attrs = nullptr;
    HRESULT hr = MFCreateAttributes(&dev_attrs, 2);
    if (SUCCEEDED(hr) && dev_attrs) {
        dev_attrs->SetGUID(MF_DEVSOURCE_ATTRIBUTE_SOURCE_TYPE, MF_DEVSOURCE_ATTRIBUTE_SOURCE_TYPE_VIDCAP_GUID);
        const std::wstring wid = Utf8ToWideCam(chosen->id);
        dev_attrs->SetString(MF_DEVSOURCE_ATTRIBUTE_SOURCE_TYPE_VIDCAP_SYMBOLIC_LINK, wid.c_str());
        hr = MFCreateDeviceSource(dev_attrs, &source_);
        dev_attrs->Release();
    }
    if (FAILED(hr) || !source_) {
        char b[160];
        std::snprintf(b, sizeof(b), "Não deu para abrir a câmera (talvez outro app esteja usando). hr=0x%08lX",
                      static_cast<unsigned long>(hr));
        last_error_ = b;
        Close();
        return false;
    }

    // 2. Source reader assíncrono com o processamento de vídeo ligado (decodifica MJPG, converte para NV12 e reduz)
    callback_ = new CameraReaderCallback();
    IMFAttributes* rd_attrs = nullptr;
    MFCreateAttributes(&rd_attrs, 4);
    if (rd_attrs) {
        rd_attrs->SetUnknown(MF_SOURCE_READER_ASYNC_CALLBACK, static_cast<IUnknown*>(callback_));
        rd_attrs->SetUINT32(MF_SOURCE_READER_ENABLE_ADVANCED_VIDEO_PROCESSING, TRUE);
        rd_attrs->SetUINT32(MF_READWRITE_DISABLE_CONVERTERS, FALSE);
        rd_attrs->SetUINT32(MF_LOW_LATENCY, TRUE);
    }
    hr = MFCreateSourceReaderFromMediaSource(source_, rd_attrs, &reader_);
    if (rd_attrs) rd_attrs->Release();
    if (FAILED(hr) || !reader_) {
        char b[128];
        std::snprintf(b, sizeof(b), "Falha ao criar o leitor da câmera (hr=0x%08lX).", static_cast<unsigned long>(hr));
        last_error_ = b;
        Close();
        return false;
    }
    const DWORD vstream = static_cast<DWORD>(MF_SOURCE_READER_FIRST_VIDEO_STREAM);
    reader_->SetStreamSelection(static_cast<DWORD>(MF_SOURCE_READER_ALL_STREAMS), FALSE);
    reader_->SetStreamSelection(vstream, TRUE);

    // 3. Escolhe o formato nativo mais próximo do pedido (fps primeiro, depois resolução e formato)
    const double want_aspect = static_cast<double>(want_w) / static_cast<double>(want_h);
    IMFMediaType* best = nullptr;
    double best_score = 1e18;
    uint32_t best_w = 0, best_h = 0, best_fps = 0;
    GUID best_sub{};
    for (DWORD i = 0; ; ++i) {
        IMFMediaType* t = nullptr;
        if (FAILED(reader_->GetNativeMediaType(vstream, i, &t)) || !t) break;
        GUID sub{};
        UINT32 w = 0, h = 0, num = 0, den = 0;
        t->GetGUID(MF_MT_SUBTYPE, &sub);
        MFGetAttributeSize(t, MF_MT_FRAME_SIZE, &w, &h);
        MFGetAttributeRatio(t, MF_MT_FRAME_RATE, &num, &den);
        const int sub_pen = SubtypePenalty(sub);
        if (sub_pen < 0 || w < 16 || h < 16) { t->Release(); continue; }
        const double fps = (den > 0) ? static_cast<double>(num) / static_cast<double>(den) : 30.0;
        double score = sub_pen;
        if (fps + 0.5 < want_fps) score += 600.0 * (want_fps - fps);      // fps baixo trava a imagem: pior caso
        else score += (fps - want_fps) * 0.8;                              // fps acima só gasta CPU
        if (h >= want_h) score += (h - want_h) * 0.08;                     // reduzir um pouco é barato
        else score += (want_h - h) * 0.9;                                  // menor que o pedido perde qualidade
        const double aspect = static_cast<double>(w) / static_cast<double>(h);
        if (std::fabs(aspect - want_aspect) > 0.05) score += 25.0;
        if (score < best_score) {
            if (best) best->Release();
            best = t;
            best_score = score;
            best_w = w;
            best_h = h;
            best_fps = static_cast<uint32_t>(std::lround(fps));
            best_sub = sub;
        } else {
            t->Release();
        }
    }
    if (!best) {
        last_error_ = "A câmera não oferece nenhum formato de vídeo suportado.";
        Close();
        return false;
    }
    hr = reader_->SetCurrentMediaType(vstream, nullptr, best);
    best->Release();
    if (FAILED(hr)) {
        // Alguns drivers não deixam trocar o formato: segue com o atual do dispositivo
        IMFMediaType* cur = nullptr;
        if (SUCCEEDED(reader_->GetCurrentMediaType(vstream, &cur)) && cur) {
            UINT32 w = 0, h = 0, num = 0, den = 0;
            cur->GetGUID(MF_MT_SUBTYPE, &best_sub);
            MFGetAttributeSize(cur, MF_MT_FRAME_SIZE, &w, &h);
            MFGetAttributeRatio(cur, MF_MT_FRAME_RATE, &num, &den);
            best_w = w;
            best_h = h;
            best_fps = (den > 0) ? (num / den) : 30u;
            cur->Release();
        }
    }
    input_format_ = SubtypeLabel(best_sub) + " " + std::to_string(best_w) + "x" + std::to_string(best_h) +
                    "@" + std::to_string(best_fps);

    // 4. Saída NV12 sem nunca aumentar: altura = min(nativa, pedida), largura na mesma proporção (pares para o encoder)
    uint32_t out_h = std::min(best_h, want_h);
    uint32_t out_w = static_cast<uint32_t>(std::lround(static_cast<double>(best_w) * out_h / std::max(1u, best_h)));
    out_w &= ~1u;
    out_h &= ~1u;
    fps_ = std::clamp(std::min(best_fps > 0 ? best_fps : want_fps, want_fps), 5u, 60u);

    auto try_output = [&](uint32_t w, uint32_t h) -> bool {
        IMFMediaType* out = nullptr;
        if (FAILED(MFCreateMediaType(&out)) || !out) return false;
        out->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Video);
        out->SetGUID(MF_MT_SUBTYPE, MFVideoFormat_NV12);
        out->SetUINT32(MF_MT_INTERLACE_MODE, MFVideoInterlace_Progressive);
        MFSetAttributeSize(out, MF_MT_FRAME_SIZE, w, h);
        MFSetAttributeRatio(out, MF_MT_PIXEL_ASPECT_RATIO, 1, 1);
        const HRESULT h2 = reader_->SetCurrentMediaType(vstream, nullptr, out);
        out->Release();
        return SUCCEEDED(h2);
    };
    bool out_ok = try_output(out_w, out_h);
    if (!out_ok && (out_w != (best_w & ~1u) || out_h != (best_h & ~1u))) {
        out_ok = try_output(best_w & ~1u, best_h & ~1u);
    }
    if (!out_ok) {
        last_error_ = "A câmera não converte para NV12 (" + input_format_ + ").";
        Close();
        return false;
    }
    if (!ReadCurrentOutputType()) {
        Close();
        return false;
    }
    read_pending_ = false;
    if (!RequestNextSample()) {
        Close();
        return false;
    }
    return true;
}

bool CameraCapture::ReadCurrentOutputType() {
    IMFMediaType* cur = nullptr;
    if (FAILED(reader_->GetCurrentMediaType(static_cast<DWORD>(MF_SOURCE_READER_FIRST_VIDEO_STREAM), &cur)) || !cur) {
        last_error_ = "Não deu para ler o formato de saída da câmera.";
        return false;
    }
    UINT32 w = 0, h = 0;
    MFGetAttributeSize(cur, MF_MT_FRAME_SIZE, &w, &h);
    UINT32 stride = 0;
    if (FAILED(cur->GetUINT32(MF_MT_DEFAULT_STRIDE, &stride))) stride = w;
    cur->Release();
    const int32_t sstride = static_cast<int32_t>(stride);
    width_ = w & ~1u;
    height_ = h & ~1u;
    stride_ = static_cast<uint32_t>(sstride < 0 ? -sstride : sstride);
    if (stride_ < w) stride_ = w;
    if (width_ < 16 || height_ < 16) {
        last_error_ = "Tamanho de vídeo inválido vindo da câmera.";
        return false;
    }
    return true;
}

bool CameraCapture::RequestNextSample() {
    if (!reader_ || read_pending_) return reader_ != nullptr;
    const HRESULT hr = reader_->ReadSample(static_cast<DWORD>(MF_SOURCE_READER_FIRST_VIDEO_STREAM), 0,
                                           nullptr, nullptr, nullptr, nullptr);
    if (FAILED(hr)) {
        char b[96];
        std::snprintf(b, sizeof(b), "Leitura da câmera falhou (hr=0x%08lX).", static_cast<unsigned long>(hr));
        last_error_ = b;
        return false;
    }
    read_pending_ = true;
    return true;
}

CameraCapture::ReadResult CameraCapture::ReadFrameOrReopen(std::vector<uint8_t>& out_nv12, int64_t& out_ts_100ns,
                                                           uint32_t timeout_ms) {
    const ReadResult r = ReadFrame(out_nv12, out_ts_100ns, timeout_ms);
    if (r != ReadResult::Error) {
        if (r == ReadResult::Frame) failing_since_ms_ = 0;
        return r;
    }
    const uint32_t now_ms = static_cast<uint32_t>(GetTickCount64()) | 1u;
    if (failing_since_ms_ == 0) failing_since_ms_ = now_ms;
    if (now_ms - failing_since_ms_ >= 6000u) return ReadResult::Error;
    const uint32_t since = failing_since_ms_;
    const std::string why = last_error_;
    if (reader_) failing_name_ = device_name_;
    Close();
    Sleep(400);
    if (!Open(std::string(open_id_), open_w_, open_h_, open_fps_)) {
        last_error_ = why; // a causa é a primeira, não a da tentativa
    } else if (device_name_ != failing_name_) {
        // A escolhida sumiu e o Open pegou outra: nunca liga sozinho uma câmera que a pessoa não escolheu
        Close();
        last_error_ = why;
    }
    failing_since_ms_ = since;
    return ReadResult::NoFrame;
}

CameraCapture::ReadResult CameraCapture::ReadFrame(std::vector<uint8_t>& out_nv12, int64_t& out_ts_100ns,
                                                   uint32_t timeout_ms) {
    if (!reader_ || !callback_) return ReadResult::Error;
    if (!read_pending_ && !RequestNextSample()) return ReadResult::Error;

    IMFSample* sample = nullptr;
    HRESULT hr = S_OK;
    DWORD flags = 0;
    LONGLONG ts = 0;
    if (!callback_->Wait(timeout_ms, sample, hr, flags, ts)) return ReadResult::NoFrame;
    read_pending_ = false;

    if (FAILED(hr) || (flags & (MF_SOURCE_READERF_ERROR | MF_SOURCE_READERF_ENDOFSTREAM))) {
        if (sample) sample->Release();
        char b[128];
        const bool in_use = hr == static_cast<HRESULT>(0xC00D3704L) || hr == static_cast<HRESULT>(0xC00D3EA3L);
        std::snprintf(b, sizeof(b), in_use ? "A câmera está em uso por outro programa (hr=0x%08lX)."
                                           : "A câmera parou de mandar vídeo (desconectada?) hr=0x%08lX.",
                      static_cast<unsigned long>(hr));
        last_error_ = b;
        return ReadResult::Error;
    }
    if (flags & MF_SOURCE_READERF_CURRENTMEDIATYPECHANGED) {
        if (!ReadCurrentOutputType()) {
            if (sample) sample->Release();
            return ReadResult::Error;
        }
    }
    // Já pede o próximo quadro enquanto este é convertido e codificado
    const bool next_ok = RequestNextSample();
    if (!sample) return next_ok ? ReadResult::NoFrame : ReadResult::Error;

    ReadResult result = ReadResult::NoFrame;
    // Copia o NV12 de um bloco com 'pitch' bytes por linha e 'len' bytes no total
    auto copy_nv12 = [&](const uint8_t* p, size_t pitch, size_t len) -> bool {
        // Linhas totais do buffer (a altura pode vir alinhada a 16): o plano UV começa depois de todas as linhas Y
        const size_t rows_total = (pitch > 0) ? (len / pitch) : 0;
        const size_t aligned_h = (rows_total * 2) / 3;
        if (aligned_h < height_ || pitch < width_) return false;
        const size_t w = width_;
        const size_t h = height_;
        out_nv12.resize(w * h * 3 / 2);
        const uint8_t* y_src = p;
        const uint8_t* uv_src = p + pitch * aligned_h;
        for (size_t r = 0; r < h; ++r) std::memcpy(out_nv12.data() + r * w, y_src + r * pitch, w);
        for (size_t r = 0; r < h / 2; ++r) std::memcpy(out_nv12.data() + w * h + r * w, uv_src + r * pitch, w);
        out_ts_100ns = ts;
        return true;
    };

    // Caminho direto: buffer 2D travado com o pitch de verdade. O Lock() comum num buffer 2D faz o Media
    // Foundation copiar o quadro inteiro para um bloco contíguo antes (uma cópia a mais por quadro), e o
    // MF_MT_DEFAULT_STRIDE do tipo nem sempre bate com o pitch real do driver (imagem torta ou quadro jogado fora).
    DWORD buf_count = 0;
    if (SUCCEEDED(sample->GetBufferCount(&buf_count)) && buf_count == 1) {
        IMFMediaBuffer* mb = nullptr;
        if (SUCCEEDED(sample->GetBufferByIndex(0, &mb)) && mb) {
            IMF2DBuffer2* b2d = nullptr;
            if (SUCCEEDED(mb->QueryInterface(__uuidof(IMF2DBuffer2), reinterpret_cast<void**>(&b2d))) && b2d) {
                BYTE* scan0 = nullptr;
                BYTE* start = nullptr;
                LONG pitch = 0;
                DWORD len = 0;
                if (SUCCEEDED(b2d->Lock2DSize(MF2DBuffer_LockFlags_Read, &scan0, &pitch, &start, &len)) && scan0) {
                    // Pitch negativo = imagem de baixo para cima (não acontece com NV12): deixa para o caminho comum
                    if (pitch > 0 && scan0 == start && copy_nv12(scan0, static_cast<size_t>(pitch), len)) {
                        result = ReadResult::Frame;
                    }
                    b2d->Unlock2D();
                }
                b2d->Release();
            }
            mb->Release();
        }
    }

    IMFMediaBuffer* buf = nullptr;
    if (result != ReadResult::Frame && SUCCEEDED(sample->ConvertToContiguousBuffer(&buf)) && buf) {
        BYTE* p = nullptr;
        DWORD cur_len = 0;
        if (SUCCEEDED(buf->Lock(&p, nullptr, &cur_len)) && p) {
            if (copy_nv12(p, stride_, cur_len)) result = ReadResult::Frame;
            buf->Unlock();
        }
        buf->Release();
    }
    sample->Release();
    if (!next_ok) return ReadResult::Error;
    return result;
}

void CameraCapture::Close() {
    if (reader_) {
        if (read_pending_ && callback_) {
            // Cancela a leitura pendente e espera o Media Foundation confirmar antes de soltar o leitor
            callback_->ResetFlush();
            if (SUCCEEDED(reader_->Flush(static_cast<DWORD>(MF_SOURCE_READER_ALL_STREAMS)))) {
                callback_->WaitFlush(1000);
            }
        }
        reader_->Release();
        reader_ = nullptr;
    }
    read_pending_ = false;
    if (source_) {
        source_->Shutdown(); // libera a câmera para outros apps (a luz da webcam apaga)
        source_->Release();
        source_ = nullptr;
    }
    if (callback_) {
        callback_->Release();
        callback_ = nullptr;
    }
    if (mf_started_) {
        MFShutdown();
        mf_started_ = false;
    }
    width_ = height_ = stride_ = 0;
}

} // namespace velox
