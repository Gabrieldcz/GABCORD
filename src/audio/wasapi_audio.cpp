#include "audio/wasapi_audio.hpp"
#include "audio/realtime_thread.hpp"
#include "audio/voice_note.hpp"
#include "common/app_paths.hpp"
#include "common/global_keys.hpp"
#include "common/protocol.hpp"

#include <windows.h>
#include <audioclient.h>
#include <avrt.h>
#include <functiondiscoverykeys_devpkey.h>
#include <mmdeviceapi.h>
#include <propsys.h>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstring>

#if defined(__SSE__) || defined(_M_X64) || defined(_M_IX86)
#include <xmmintrin.h>
#endif

#ifndef AUDCLNT_STREAMFLAGS_AUTOCONVERTPCM
#define AUDCLNT_STREAMFLAGS_AUTOCONVERTPCM 0x80000000
#endif
#ifndef AUDCLNT_STREAMFLAGS_SRC_DEFAULT_QUALITY
#define AUDCLNT_STREAMFLAGS_SRC_DEFAULT_QUALITY 0x08000000
#endif

namespace velox {

namespace {

// Liga flush-to-zero + denormals-are-zero na thread de áudio. Os filtros IIR (passa-altas, EQ), o RNNoise e o
// Opus decaem para números subnormais no silêncio, e cada conta com subnormal custa ~100x mais na CPU x86:
// picos de CPU justamente quando ninguém está falando. Para áudio esses valores (< 1e-38) são silêncio puro.
void EnableAudioThreadFlushToZero() {
#if defined(__SSE__) || defined(_M_X64) || defined(_M_IX86)
    _mm_setcsr(_mm_getcsr() | 0x8040u); // FTZ (bit 15) + DAZ (bit 6)
#endif
}

// Buffer de captura (microfone e som da tela) de 200 ms: o Windows entrega cada 10 ms assim que chegam, então o
// tamanho não atrasa nada; é só quanto a thread pode ficar sem rodar antes de perder um pedaço da fala.
// Com os 40 ms de antes, qualquer parada um pouco maior cortava sílabas.
constexpr REFERENCE_TIME kCaptureBufferHns = 2000000;

template <typename T>
struct ComPtr {
    T* ptr = nullptr;
    ComPtr() = default;
    ~ComPtr() { Reset(); }
    ComPtr(const ComPtr&) = delete;
    ComPtr& operator=(const ComPtr&) = delete;
    void Reset() {
        if (ptr) {
            ptr->Release();
            ptr = nullptr;
        }
    }
    T** Addr() { Reset(); return &ptr; }
    T* operator->() const { return ptr; }
    explicit operator bool() const { return ptr != nullptr; }
};

std::string WideToUtf8(const wchar_t* ws) {
    if (!ws || !*ws) return {};
    int len = WideCharToMultiByte(CP_UTF8, 0, ws, -1, nullptr, 0, nullptr, nullptr);
    if (len <= 1) return {};
    std::string out(static_cast<size_t>(len - 1), '\0');
    WideCharToMultiByte(CP_UTF8, 0, ws, -1, out.data(), len, nullptr, nullptr);
    return out;
}

std::wstring Utf8ToWide(const std::string& s) {
    if (s.empty()) return {};
    int len = MultiByteToWideChar(CP_UTF8, 0, s.c_str(), -1, nullptr, 0);
    if (len <= 1) return {};
    std::wstring out(static_cast<size_t>(len - 1), L'\0');
    MultiByteToWideChar(CP_UTF8, 0, s.c_str(), -1, out.data(), len);
    return out;
}

WAVEFORMATEXTENSIBLE MakeFloatFormat(int sample_rate, int channels) {
    WAVEFORMATEXTENSIBLE wf{};
    wf.Format.wFormatTag = WAVE_FORMAT_EXTENSIBLE;
    wf.Format.nChannels = static_cast<WORD>(channels);
    wf.Format.nSamplesPerSec = static_cast<DWORD>(sample_rate);
    wf.Format.wBitsPerSample = 32;
    wf.Format.nBlockAlign = static_cast<WORD>(channels * 4);
    wf.Format.nAvgBytesPerSec = static_cast<DWORD>(sample_rate * channels * 4);
    wf.Format.cbSize = sizeof(WAVEFORMATEXTENSIBLE) - sizeof(WAVEFORMATEX);
    wf.Samples.wValidBitsPerSample = 32;
    wf.dwChannelMask = (channels == 1) ? SPEAKER_FRONT_CENTER : (SPEAKER_FRONT_LEFT | SPEAKER_FRONT_RIGHT);
    wf.SubFormat = KSDATAFORMAT_SUBTYPE_IEEE_FLOAT;
    return wf;
}

WAVEFORMATEX MakePcm16Format(int sample_rate, int channels) {
    WAVEFORMATEX wf{};
    wf.wFormatTag = WAVE_FORMAT_PCM;
    wf.nChannels = static_cast<WORD>(channels);
    wf.nSamplesPerSec = static_cast<DWORD>(sample_rate);
    wf.wBitsPerSample = 16;
    wf.nBlockAlign = static_cast<WORD>(channels * 2);
    wf.nAvgBytesPerSec = static_cast<DWORD>(sample_rate * channels * 2);
    wf.cbSize = 0;
    return wf;
}

// API de ativação de Process Loopback do Windows 10 2004+ / Windows 11 (exclui as vozes da própria call do GABCORD!)
constexpr wchar_t kVirtualAudioDeviceProcessLoopback[] = L"VAD\\Process_Loopback";
constexpr DWORD kActivationTypeProcessLoopback = 1;
constexpr DWORD kProcessLoopbackModeExcludeTree = 1;

struct VeloxProcessLoopbackParams {
    DWORD TargetProcessId;
    DWORD ProcessLoopbackMode;
};

struct VeloxAudioClientActivationParams {
    DWORD ActivationType;
    VeloxProcessLoopbackParams ProcessLoopbackParams;
};

// IID_IAgileObject: {94EA2B94-E9CC-49E0-C0FF-EE64CA8F5B90}
static const GUID kIidAgileObject = {
    0x94ea2b94, 0xe9cc, 0x49e0, { 0xc0, 0xff, 0xee, 0x64, 0xca, 0x8f, 0x5b, 0x90 }
};

class ProcessLoopbackActivationHandler final : public IActivateAudioInterfaceCompletionHandler {
public:
    HANDLE done_event = nullptr;
    HRESULT activate_hr = E_FAIL;
    IAudioClient* activated_client = nullptr;

    ProcessLoopbackActivationHandler() {
        done_event = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    }

    ~ProcessLoopbackActivationHandler() {
        if (activated_client) {
            activated_client->Release();
            activated_client = nullptr;
        }
        if (done_event) {
            CloseHandle(done_event);
            done_event = nullptr;
        }
    }

    ULONG STDMETHODCALLTYPE AddRef() override {
        return static_cast<ULONG>(InterlockedIncrement(&refs_));
    }

    ULONG STDMETHODCALLTYPE Release() override {
        ULONG r = static_cast<ULONG>(InterlockedDecrement(&refs_));
        if (r == 0) delete this;
        return r;
    }

    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void** ppv) override {
        if (!ppv) return E_POINTER;
        if (IsEqualIID(riid, IID_IUnknown) ||
            IsEqualIID(riid, __uuidof(IActivateAudioInterfaceCompletionHandler)) ||
            IsEqualIID(riid, kIidAgileObject)) {
            *ppv = static_cast<IActivateAudioInterfaceCompletionHandler*>(this);
            AddRef();
            return S_OK;
        }
        *ppv = nullptr;
        return E_NOINTERFACE;
    }

    HRESULT STDMETHODCALLTYPE ActivateCompleted(IActivateAudioInterfaceAsyncOperation* op) override {
        HRESULT hr_res = E_FAIL;
        IUnknown* unk = nullptr;
        if (op && SUCCEEDED(op->GetActivateResult(&hr_res, &unk))) {
            activate_hr = hr_res;
            if (SUCCEEDED(hr_res) && unk) {
                unk->QueryInterface(__uuidof(IAudioClient), reinterpret_cast<void**>(&activated_client));
            }
            if (unk) unk->Release();
        }
        if (done_event) SetEvent(done_event);
        return S_OK;
    }

private:
    LONG refs_ = 1;
};

using PfnActivateAudioInterfaceAsync = HRESULT(WINAPI*)(
    LPCWSTR, REFIID, PROPVARIANT*, IActivateAudioInterfaceCompletionHandler*,
    IActivateAudioInterfaceAsyncOperation**);

bool ActivateProcessExcludedLoopbackClient(IAudioClient** out_client) {
    if (!out_client) return false;
    *out_client = nullptr;

    HMODULE h_mmdev = GetModuleHandleW(L"mmdevapi.dll");
    if (!h_mmdev) h_mmdev = LoadLibraryW(L"mmdevapi.dll");
    if (!h_mmdev) return false;

    auto pfn = reinterpret_cast<PfnActivateAudioInterfaceAsync>(
        reinterpret_cast<void*>(GetProcAddress(h_mmdev, "ActivateAudioInterfaceAsync")));
    if (!pfn) return false;

    VeloxAudioClientActivationParams params{};
    params.ActivationType = kActivationTypeProcessLoopback;
    params.ProcessLoopbackParams.TargetProcessId = GetCurrentProcessId();
    params.ProcessLoopbackParams.ProcessLoopbackMode = kProcessLoopbackModeExcludeTree;

    PROPVARIANT activate_params{};
    activate_params.vt = VT_BLOB;
    activate_params.blob.cbSize = sizeof(params);
    activate_params.blob.pBlobData = reinterpret_cast<BYTE*>(&params);

    auto* handler = new ProcessLoopbackActivationHandler();
    if (!handler->done_event) {
        handler->Release();
        return false;
    }

    ComPtr<IActivateAudioInterfaceAsyncOperation> async_op;
    HRESULT hr = pfn(kVirtualAudioDeviceProcessLoopback, __uuidof(IAudioClient),
                     &activate_params, handler, async_op.Addr());
    if (FAILED(hr)) {
        handler->Release();
        return false;
    }

    DWORD wait_res = WaitForSingleObject(handler->done_event, 3000);
    bool ok = (wait_res == WAIT_OBJECT_0 && SUCCEEDED(handler->activate_hr) && handler->activated_client != nullptr);
    if (ok) {
        *out_client = handler->activated_client;
        (*out_client)->AddRef();
    }
    handler->Release();
    return ok;
}

std::string EndpointIdOf(IMMDevice* dev) {
    std::string id;
    LPWSTR wid = nullptr;
    if (dev && SUCCEEDED(dev->GetId(&wid)) && wid) {
        id = WideToUtf8(wid);
        CoTaskMemFree(wid);
    }
    return id;
}

// Abre o aparelho escolhido; se ele não existir mais ou estiver desconectado (NOTPRESENT/UNPLUGGED/DISABLED),
// cai no padrão do Windows para o papel usado e marca *fell_back (a interface mostra um aviso curto).
// Marca o microfone como "Comunicações" antes do Initialize: o Windows liga o cancelamento de eco
// (e a supressão do driver, se houver) usando o que sai nas caixas como referência.
void ApplyCaptureCategory(IAudioClient* client, bool echo_cancellation) {
    if (!client || !echo_cancellation) return;
    IAudioClient2* c2 = nullptr;
    if (SUCCEEDED(client->QueryInterface(__uuidof(IAudioClient2), reinterpret_cast<void**>(&c2))) && c2) {
        AudioClientProperties props{};
        props.cbSize = sizeof(props);
        props.bIsOffload = FALSE;
        props.eCategory = AudioCategory_Communications;
        props.Options = AUDCLNT_STREAMOPTIONS_NONE;
        c2->SetClientProperties(&props);
        c2->Release();
    }
}

bool OpenEndpointDevice(IMMDeviceEnumerator* enumerator, EDataFlow flow, const std::string& device_id,
                        IMMDevice** out_dev, bool* fell_back = nullptr) {
    if (fell_back) *fell_back = false;
    if (!device_id.empty()) {
        std::wstring wid = Utf8ToWide(device_id);
        IMMDevice* dev = nullptr;
        if (SUCCEEDED(enumerator->GetDevice(wid.c_str(), &dev)) && dev) {
            DWORD state = 0;
            if (SUCCEEDED(dev->GetState(&state)) && state == DEVICE_STATE_ACTIVE) {
                *out_dev = dev;
                return true;
            }
            dev->Release();
        }
        if (fell_back) *fell_back = true;
    }
    ERole role = (flow == eCapture) ? eCommunications : eConsole;
    if (SUCCEEDED(enumerator->GetDefaultAudioEndpoint(flow, role, out_dev)) && *out_dev) {
        return true;
    }
    return SUCCEEDED(enumerator->GetDefaultAudioEndpoint(flow, eConsole, out_dev)) && *out_dev;
}

struct CaptureConvertState {
    double phase = 0.0; // posição de leitura relativa ao começo do próximo pacote (-1 = última amostra do anterior)
    float ch0_rms = 0.01f;
    float ch1_rms = 0.01f;
    float last[2] = {0.0f, 0.0f}; // última amostra do pacote anterior: a interpolação emenda sem degrau
    bool has_last = false;
    std::vector<float> tmp; // Buffer de rascunho reaproveitado -> zero alocação no heap a cada callback de 10ms do WASAPI!
    void Reset() {
        phase = 0.0;
        ch0_rms = 0.01f;
        ch1_rms = 0.01f;
        has_last = false;
    }
};

// Converte um buffer em qualquer formato de mixagem do WASAPI para as amostras float de destino.
// Mantém a fase de reamostragem contínua entre pacotes e detecta interfaces USB de um canal só
// (ex.: Focusrite/Behringer que anunciam 2 canais com o R mudo) para o microfone não perder -6 dB!
void ConvertCapturedAudio(const uint8_t* src, UINT32 num_frames, const WAVEFORMATEX* fmt,
                          int target_channels, std::vector<float>& dst,
                          CaptureConvertState* state = nullptr) {
    if (!src || num_frames == 0 || !fmt) return;
    int src_ch = fmt->nChannels;
    if (src_ch <= 0) return;

    bool is_float = (fmt->wFormatTag == WAVE_FORMAT_IEEE_FLOAT);
    if (fmt->wFormatTag == WAVE_FORMAT_EXTENSIBLE && fmt->cbSize >= 22) {
        const auto* ext = reinterpret_cast<const WAVEFORMATEXTENSIBLE*>(fmt);
        is_float = (std::memcmp(&ext->SubFormat, &KSDATAFORMAT_SUBTYPE_IEEE_FLOAT, sizeof(GUID)) == 0);
    }

    auto read_sample = [&](UINT32 i, int c) -> float {
        if (is_float && fmt->wBitsPerSample == 32) {
            const auto* fp = reinterpret_cast<const float*>(src + (i * src_ch + c) * 4);
            return std::isfinite(*fp) ? *fp : 0.0f;
        } else if (fmt->wBitsPerSample == 16) {
            const auto* sp = reinterpret_cast<const int16_t*>(src + (i * src_ch + c) * 2);
            return static_cast<float>(*sp) / 32768.0f;
        } else if (fmt->wBitsPerSample == 24) {
            const uint8_t* bp = src + (i * src_ch + c) * 3;
            int32_t v = (bp[0]) | (bp[1] << 8) | (static_cast<int8_t>(bp[2]) << 16);
            return static_cast<float>(v) / 8388608.0f;
        } else if (fmt->wBitsPerSample == 32) {
            const auto* ip = reinterpret_cast<const int32_t*>(src + (i * src_ch + c) * 4);
            return static_cast<float>(*ip) / 2147483648.0f;
        }
        return 0.0f;
    };

    // Detecta de forma limpa interfaces de microfone USB estéreo com um canal morto
    int mono_pick = -1; // -1 = média de todos os canais, 0 = só L, 1 = só R
    if (target_channels == 1 && src_ch == 2 && state) {
        double s0 = 0.0, s1 = 0.0;
        for (UINT32 i = 0; i < num_frames; ++i) {
            float l = read_sample(i, 0);
            float r = read_sample(i, 1);
            s0 += static_cast<double>(l) * l;
            s1 += static_cast<double>(r) * r;
        }
        float r0 = static_cast<float>(std::sqrt(s0 / static_cast<double>(num_frames)));
        float r1 = static_cast<float>(std::sqrt(s1 / static_cast<double>(num_frames)));
        state->ch0_rms = 0.92f * state->ch0_rms + 0.08f * r0;
        state->ch1_rms = 0.92f * state->ch1_rms + 0.08f * r1;
        if (state->ch0_rms > 0.002f && state->ch1_rms < state->ch0_rms * 0.05f) mono_pick = 0;
        else if (state->ch1_rms > 0.002f && state->ch0_rms < state->ch1_rms * 0.05f) mono_pick = 1;
    }

    std::vector<float> local_tmp;
    std::vector<float>& tmp = state ? state->tmp : local_tmp;
    tmp.resize(static_cast<size_t>(num_frames) * static_cast<size_t>(target_channels));

    for (UINT32 i = 0; i < num_frames; ++i) {
        if (target_channels == 1) {
            if (mono_pick == 0) {
                tmp[i] = read_sample(i, 0);
            } else if (mono_pick == 1) {
                tmp[i] = read_sample(i, 1);
            } else {
                float sum = 0.0f;
                for (int c = 0; c < src_ch; ++c) sum += read_sample(i, c);
                tmp[i] = sum / static_cast<float>(src_ch);
            }
        } else {
            float l = read_sample(i, 0);
            float r = (src_ch >= 2) ? read_sample(i, 1) : l;
            tmp[i * 2] = l;
            tmp[i * 2 + 1] = r;
        }
    }

    if (fmt->nSamplesPerSec == static_cast<DWORD>(kAudioSampleRate)) {
        dst.insert(dst.end(), tmp.begin(), tmp.end());
    } else {
        // Interpolação linear contínua entre pacotes: a posição -1 é a última amostra do pacote anterior,
        // então o trecho entre dois pacotes é interpolado de verdade (antes repetia a última amostra = degrau/estalo)
        const double step = static_cast<double>(fmt->nSamplesPerSec) / static_cast<double>(kAudioSampleRate);
        const bool has_last = state && state->has_last;
        double pos = state ? state->phase : 0.0;
        if (!has_last && pos < 0.0) pos = 0.0;
        const double end = static_cast<double>(num_frames - 1);
        while (pos < end) {
            const double fl = std::floor(pos);
            const long long i0 = static_cast<long long>(fl);
            const float frac = static_cast<float>(pos - fl);
            for (int c = 0; c < target_channels; ++c) {
                const float a = (i0 < 0) ? state->last[c] : tmp[static_cast<size_t>(i0) * target_channels + c];
                const float b = tmp[static_cast<size_t>(i0 + 1) * target_channels + c];
                dst.push_back(a + (b - a) * frac);
            }
            pos += step;
        }
        if (state) {
            state->phase = pos - static_cast<double>(num_frames); // fica em [-1, 0): continua no próximo pacote
            if (state->phase < -1.0) state->phase = -1.0;
            for (int c = 0; c < target_channels && c < 2; ++c) {
                state->last[c] = tmp[static_cast<size_t>(num_frames - 1) * target_channels + c];
            }
            state->has_last = true;
        } else if (num_frames > 0) {
            // Sem estado: fecha o pacote com a última amostra (comportamento antigo)
            for (int c = 0; c < target_channels; ++c) dst.push_back(tmp[static_cast<size_t>(num_frames - 1) * target_channels + c]);
        }
    }
}

// IMMNotificationClient COM para hot-plug instantâneo e sem cortes de dispositivos de áudio USB / Bluetooth
class DeviceHotPlugClient final : public IMMNotificationClient {
public:
    explicit DeviceHotPlugClient(AudioEngine* engine) : engine_(engine) {}

    ULONG STDMETHODCALLTYPE AddRef() override {
        return static_cast<ULONG>(ref_count_.fetch_add(1, std::memory_order_relaxed) + 1);
    }

    ULONG STDMETHODCALLTYPE Release() override {
        LONG prev = ref_count_.fetch_sub(1, std::memory_order_acq_rel);
        if (prev == 1) {
            delete this;
            return 0;
        }
        return static_cast<ULONG>(prev - 1);
    }

    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, VOID** ppv) override {
        if (!ppv) return E_POINTER;
        if (riid == __uuidof(IUnknown) || riid == __uuidof(IMMNotificationClient)) {
            *ppv = static_cast<IMMNotificationClient*>(this);
            AddRef();
            return S_OK;
        }
        *ppv = nullptr;
        return E_NOINTERFACE;
    }

    HRESULT STDMETHODCALLTYPE OnDeviceStateChanged(LPCWSTR pwstrDeviceId, DWORD /*dwNewState*/) override {
        if (engine_) {
            engine_->NotifyDeviceStateChanged(WideToUtf8(pwstrDeviceId));
        }
        return S_OK;
    }

    HRESULT STDMETHODCALLTYPE OnDeviceAdded(LPCWSTR /*pwstrDeviceId*/) override {
        if (engine_) engine_->NotifyDeviceListChanged();
        return S_OK;
    }

    HRESULT STDMETHODCALLTYPE OnDeviceRemoved(LPCWSTR pwstrDeviceId) override {
        if (engine_) {
            engine_->NotifyDeviceStateChanged(WideToUtf8(pwstrDeviceId));
            engine_->NotifyDeviceListChanged();
        }
        return S_OK;
    }

    HRESULT STDMETHODCALLTYPE OnDefaultDeviceChanged(EDataFlow flow, ERole role, LPCWSTR pwstrDefaultDeviceId) override {
        // Só o papel que cada lado usa: a captura abre o padrão de comunicação e a saída o padrão do console
        if (engine_) {
            const std::string new_id = pwstrDefaultDeviceId ? WideToUtf8(pwstrDefaultDeviceId) : std::string();
            if (flow == eCapture && role == eCommunications) {
                engine_->NotifyDefaultDeviceChanged(true, new_id);
            } else if (flow == eRender && role == eConsole) {
                engine_->NotifyDefaultDeviceChanged(false, new_id);
            }
        }
        return S_OK;
    }

    HRESULT STDMETHODCALLTYPE OnPropertyValueChanged(LPCWSTR /*pwstrDeviceId*/, const PROPERTYKEY /*key*/) override {
        return S_OK;
    }

private:
    std::atomic<LONG> ref_count_{1};
    AudioEngine* engine_ = nullptr;
};

} // namespace

AudioEngine::AudioEngine() = default;

AudioEngine::~AudioEngine() {
    Stop();
}

std::vector<AudioDeviceInfo> AudioEngine::EnumerateDevices(bool capture) {
    std::vector<AudioDeviceInfo> result;
    HRESULT co_hr = CoInitializeEx(nullptr, COINIT_MULTITHREADED);

    ComPtr<IMMDeviceEnumerator> enumerator;
    if (SUCCEEDED(CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr, CLSCTX_ALL,
                                   __uuidof(IMMDeviceEnumerator), reinterpret_cast<void**>(enumerator.Addr())))) {
        EDataFlow flow = capture ? eCapture : eRender;
        std::string default_id;
        ComPtr<IMMDevice> def_dev;
        if (SUCCEEDED(enumerator->GetDefaultAudioEndpoint(flow, capture ? eCommunications : eConsole, def_dev.Addr()))) {
            LPWSTR wid = nullptr;
            if (SUCCEEDED(def_dev->GetId(&wid)) && wid) {
                default_id = WideToUtf8(wid);
                CoTaskMemFree(wid);
            }
        }

        ComPtr<IMMDeviceCollection> coll;
        if (SUCCEEDED(enumerator->EnumAudioEndpoints(flow, DEVICE_STATE_ACTIVE, coll.Addr()))) {
            UINT count = 0;
            coll->GetCount(&count);
            for (UINT i = 0; i < count; ++i) {
                ComPtr<IMMDevice> dev;
                if (FAILED(coll->Item(i, dev.Addr()))) continue;
                AudioDeviceInfo info;
                LPWSTR wid = nullptr;
                if (SUCCEEDED(dev->GetId(&wid)) && wid) {
                    info.id = WideToUtf8(wid);
                    CoTaskMemFree(wid);
                }
                ComPtr<IPropertyStore> props;
                if (SUCCEEDED(dev->OpenPropertyStore(STGM_READ, props.Addr()))) {
                    PROPVARIANT var;
                    PropVariantInit(&var);
                    if (SUCCEEDED(props->GetValue(PKEY_Device_FriendlyName, &var)) && var.vt == VT_LPWSTR && var.pwszVal) {
                        info.name = WideToUtf8(var.pwszVal);
                    }
                    PropVariantClear(&var);
                }
                if (info.name.empty()) info.name = "Dispositivo de Audio #" + std::to_string(i + 1);
                info.is_default = (!default_id.empty() && info.id == default_id);
                result.push_back(std::move(info));
            }
        }
    }

    if (co_hr == S_OK || co_hr == S_FALSE) {
        CoUninitialize();
    }
    return result;
}

bool AudioEngine::Start(const AudioEngineSettings& settings, PacketCallback on_voice_packet) {
    if (running_.load()) return true;
    {
        const RealtimeLock lk(settings_mtx_);
        settings_ = settings;
        voice_cb_ = std::move(on_voice_packet);
        settings_version_.fetch_add(1, std::memory_order_release);
    }
    running_.store(true);
    restart_capture_.store(false);
    restart_render_.store(false);
    capture_thread_ = std::thread(&AudioEngine::CaptureLoop, this);
    render_thread_ = std::thread(&AudioEngine::RenderLoop, this);
    return true;
}

void AudioEngine::Stop() {
    StopLoopbackCapture();
    if (!running_.exchange(false)) return;
    {
        std::lock_guard<std::mutex> lk(wake_mtx_);
        call_active_.store(false);
        mic_test_.store(false);
        voice_note_recording_.store(false, std::memory_order_release);
        voice_note_playing_.store(false, std::memory_order_release);
    }
    cap_cv_.notify_all();
    ren_cv_.notify_all();
    if (capture_thread_.joinable()) capture_thread_.join();
    if (render_thread_.joinable()) render_thread_.join();
    capture_standby_.store(true, std::memory_order_release);
    render_standby_.store(true, std::memory_order_release);
    {
        const RealtimeLock lk(playback_mtx_);
        peer_streams_.clear();
        recent_voice_.Clear();
        remote_stream_audio_.reset();
        mic_test_fifo_.clear();
    }
    local_speaking_.store(false);
    speaking_while_muted_.store(false);
    local_mic_db_.store(-90.0f);
    local_neural_vad_.store(0.0f);
}

void AudioEngine::SetCallActive(bool active) {
    {
        std::lock_guard<std::mutex> lk(wake_mtx_);
        call_active_.store(active);
    }
    cap_cv_.notify_all();
    ren_cv_.notify_all();
}

void AudioEngine::SetMicTestEnabled(bool enabled) {
    {
        std::lock_guard<std::mutex> lk(wake_mtx_);
        mic_test_.store(enabled);
    }
    cap_cv_.notify_all();
    ren_cv_.notify_all();
}

void AudioEngine::NotifyDefaultDeviceChanged(bool is_capture, const std::string& new_default_id) {
    device_topology_version_.fetch_add(1, std::memory_order_relaxed);
    const RealtimeLock lk(settings_mtx_);
    // Só reinicia quem está no padrão (escolheu "padrão" ou caiu nele porque o escolhido sumiu)
    // e só se o padrão novo não for o aparelho que já está aberto
    if (is_capture) {
        const bool on_default = settings_.capture_device_id.empty() || capture_device_missing_.load();
        if (on_default && (new_default_id.empty() || new_default_id != opened_capture_id_)) {
            restart_capture_.store(true);
        }
    } else {
        const bool on_default = settings_.render_device_id.empty() || render_device_missing_.load();
        if (on_default && (new_default_id.empty() || new_default_id != opened_render_id_)) {
            restart_render_.store(true);
            restart_loopback_.store(true);
        }
    }
}

void AudioEngine::NotifyDeviceStateChanged(const std::string& device_id) {
    device_topology_version_.fetch_add(1, std::memory_order_relaxed);
    if (device_id.empty()) return;
    const RealtimeLock lk(settings_mtx_);
    // Reinicia só se o evento é do aparelho aberto agora, ou do escolhido que estava faltando (voltou)
    if (device_id == opened_capture_id_ ||
        (capture_device_missing_.load() && device_id == settings_.capture_device_id)) {
        restart_capture_.store(true);
    }
    if (device_id == opened_render_id_ ||
        (render_device_missing_.load() && device_id == settings_.render_device_id)) {
        restart_render_.store(true);
        restart_loopback_.store(true);
    }
}

void AudioEngine::SetOpenedDevice(bool is_capture, const std::string& opened_id, bool fell_back) {
    {
        const RealtimeLock lk(settings_mtx_);
        (is_capture ? opened_capture_id_ : opened_render_id_) = opened_id;
    }
    std::atomic<bool>& missing = is_capture ? capture_device_missing_ : render_device_missing_;
    if (missing.exchange(fell_back) != fell_back) {
        device_topology_version_.fetch_add(1, std::memory_order_relaxed);
    }
}

void AudioEngine::NotifyDeviceListChanged() {
    device_topology_version_.fetch_add(1, std::memory_order_relaxed);
}

void AudioEngine::UpdateSettings(const AudioEngineSettings& settings) {
    const RealtimeLock lk(settings_mtx_);
    if (settings.capture_device_id != settings_.capture_device_id ||
        settings.echo_cancellation != settings_.echo_cancellation) {
        restart_capture_.store(true);
    }
    if (settings.render_device_id != settings_.render_device_id) {
        restart_render_.store(true);
        restart_loopback_.store(true);
    }
    settings_ = settings;
    settings_version_.fetch_add(1, std::memory_order_release);
}

AudioEngineSettings AudioEngine::GetSettings() const {
    const RealtimeLock lk(settings_mtx_);
    return settings_;
}

bool AudioEngine::StartLoopbackCapture(PacketCallback on_stream_audio_packet) {
    StopLoopbackCapture();
    {
        const RealtimeLock lk(loopback_cb_mtx_);
        loopback_cb_ = std::move(on_stream_audio_packet);
    }
    loopback_running_.store(true);
    loopback_thread_ = std::thread(&AudioEngine::LoopbackLoop, this);
    return true;
}

void AudioEngine::StopLoopbackCapture() {
    if (!loopback_running_.exchange(false)) return;
    if (loopback_thread_.joinable()) loopback_thread_.join();
}

void AudioEngine::PushRemoteVoicePacket(uint32_t peer_id, uint32_t seq, const uint8_t* opus_data, size_t len, bool stereo) {
    if (!opus_data || len == 0 || len > 1200 || deafened_.load()) return;
    {
        const RealtimeLock lk(playback_mtx_);
        const uint32_t now_ms = NowSteadyMs();
        auto& st = peer_streams_[peer_id];
        const int want_ch = stereo ? 2 : 1;
        if (!st) {
            st = std::make_unique<PeerPlaybackState>();
            st->channels = want_ch;
            st->decoder.InitDecoder(want_ch);
        } else if (st->channels != want_ch) {
            // O peer mudou de mono para estéreo (ou o contrário): decoder novo, mantendo volume/mute locais
            st->channels = want_ch;
            st->decoder.InitDecoder(want_ch);
            st->jitter_buf.clear();
            st->seq_init = false;
            st->consecutive_missing = 0;
        }
        const bool new_talkspurt = !st->seq_init || (st->jitter_buf.empty() && (now_ms - st->last_rx_ms) > 160u);
        if (!st->seq_init) {
            st->next_seq = seq;
            st->seq_init = true;
        } else if (static_cast<int32_t>(seq - st->next_seq) < -10) {
            // Salto grande para trás (o peer reiniciou o stream)
            st->jitter_buf.clear();
            st->next_seq = seq;
        } else if (static_cast<int32_t>(seq - st->next_seq) > 30) {
            // Pula para a frente para manter a latência baixa
            st->jitter_buf.clear();
            st->next_seq = seq;
        }

        // Fila seca e o pacote chega logo depois: não era pausa na fala, era atraso
        const bool late = st->starved && !new_talkspurt;
        st->starved = false;
        if (new_talkspurt || (late && st->cushion.OnStarved(now_ms))) {
            st->prebuffering = true;
            st->prebuf_start_ms = now_ms;
        }

        if (static_cast<int32_t>(seq - st->next_seq) >= 0) {
            st->jitter_buf.Put(seq, opus_data, len);
            // Música (estéreo, bot) aguenta mais atraso e precisa de mais folga que voz
            // (a janela de sequências fica em até 30, abaixo da capacidade do anel)
            const size_t max_buf = (st->channels == 2) ? 60u : 12u;
            while (st->jitter_buf.size() > max_buf) {
                st->jitter_buf.EraseOldest(st->next_seq);
                st->jitter_buf.Oldest(st->next_seq, st->next_seq);
            }
        }
        st->last_rx_ms = now_ms;
        recent_voice_.Touch(peer_id, now_ms);
    }
    if (render_standby_.load(std::memory_order_acquire)) {
        std::lock_guard<std::mutex> wlk(wake_mtx_);
        ren_cv_.notify_one();
    }
}

AudioEngine::SoundboardResult AudioEngine::PlaySoundboard(SoundPcm pcm, uint32_t* out_wait_ms) {
    if (out_wait_ms) *out_wait_ms = 0;
    if (!pcm || pcm->empty()) return SoundboardResult::Empty;
    if (!call_active_.load()) return SoundboardResult::NotInCall;
    if (muted_.load() || deafened_.load()) return SoundboardResult::Muted;
    const uint32_t now = NowSteadyMs();
    if (!sb_cooldown_.TryAcquire(now)) {
        if (out_wait_ms) *out_wait_ms = sb_cooldown_.RemainingMs(now);
        return SoundboardResult::Cooldown;
    }
    float vol = 0.8f;
    {
        const RealtimeLock lk(settings_mtx_);
        vol = std::clamp(settings_.soundboard_volume, 0.0f, 1.5f);
    }
    sb_send_.Play(pcm, vol);
    sb_local_.Play(std::move(pcm), vol);
    if (render_standby_.load(std::memory_order_acquire)) {
        std::lock_guard<std::mutex> wlk(wake_mtx_);
        ren_cv_.notify_one();
    }
    return SoundboardResult::Ok;
}

uint32_t AudioEngine::SoundboardCooldownRemainingMs() const {
    return sb_cooldown_.RemainingMs(NowSteadyMs());
}

void AudioEngine::PreviewSoundboard(SoundPcm pcm) {
    if (!pcm || pcm->empty()) return;
    float vol = 0.8f;
    {
        const RealtimeLock lk(settings_mtx_);
        vol = std::clamp(settings_.soundboard_volume, 0.0f, 1.5f);
    }
    sb_local_.Play(std::move(pcm), vol);
    if (render_standby_.load(std::memory_order_acquire)) {
        std::lock_guard<std::mutex> wlk(wake_mtx_);
        ren_cv_.notify_one();
    }
}

void AudioEngine::PlaySoundCue(SoundCue cue, float gain) {
    bool enabled = true;
    {
        const RealtimeLock lk(settings_mtx_);
        enabled = settings_.call_sounds_enabled && settings_.call_sounds_volume > 0.001f;
    }
    if (!enabled) return; // volume zero também não acorda a saída à toa
    sfx_.Play(cue, gain);
    if (render_standby_.load(std::memory_order_acquire)) {
        std::lock_guard<std::mutex> wlk(wake_mtx_);
        ren_cv_.notify_one();
    }
}

bool AudioEngine::StartVoiceNoteRecording() {
    if (!running_.load()) return false;
    // Espaço para a gravação mais longa, reservado aqui e não na thread do microfone: passando de 10 s o vetor
    // crescia lá, copiando megabytes no meio da captura. O Windows só gasta RAM do que for gravado de fato.
    std::vector<float> pcm;
    pcm.reserve(static_cast<size_t>(kAudioSampleRate) * (kVoiceNoteMaxDurationMs / 1000u) + static_cast<size_t>(kAudioFrameSamples));
    {
        const RealtimeLock lk(voice_rec_mtx_);
        voice_rec_pcm_.swap(pcm);
        voice_rec_bars_.fill(0.08f);
        voice_rec_bar_cursor_ = 0;
    }
    voice_note_recording_.store(true, std::memory_order_release);
    {
        std::lock_guard<std::mutex> wlk(wake_mtx_);
        cap_cv_.notify_one();
    }
    return true;
}

void AudioEngine::CancelVoiceNoteRecording() {
    voice_note_recording_.store(false, std::memory_order_release);
    std::vector<float> velho; // solta os megabytes fora da trava
    {
        const RealtimeLock lk(voice_rec_mtx_);
        voice_rec_pcm_.swap(velho);
        voice_rec_bars_.fill(0.08f);
        voice_rec_bar_cursor_ = 0;
    }
    {
        std::lock_guard<std::mutex> wlk(wake_mtx_);
        cap_cv_.notify_one();
    }
}

bool AudioEngine::StopVoiceNoteRecording(std::vector<float>& out_pcm_48k, uint32_t& out_duration_ms) {
    out_pcm_48k.clear();
    out_duration_ms = 0;
    voice_note_recording_.store(false, std::memory_order_release);
    {
        std::lock_guard<std::mutex> wlk(wake_mtx_);
        cap_cv_.notify_one();
    }
    {
        const RealtimeLock lk(voice_rec_mtx_);
        out_pcm_48k.swap(voice_rec_pcm_);
        voice_rec_bars_.fill(0.08f);
        voice_rec_bar_cursor_ = 0;
    }
    if (out_pcm_48k.size() < static_cast<size_t>(kAudioSampleRate / 5)) { // < 200ms
        out_pcm_48k.clear();
        return false;
    }
    out_duration_ms = static_cast<uint32_t>((static_cast<uint64_t>(out_pcm_48k.size()) * 1000ULL) / kAudioSampleRate);
    return true;
}

uint32_t AudioEngine::GetVoiceNoteRecordingMs() const {
    if (!voice_note_recording_.load(std::memory_order_acquire)) return 0;
    const RealtimeLock lk(voice_rec_mtx_);
    return static_cast<uint32_t>((static_cast<uint64_t>(voice_rec_pcm_.size()) * 1000ULL) / kAudioSampleRate);
}

std::array<float, 24> AudioEngine::GetVoiceNoteLiveBars() const {
    const RealtimeLock lk(voice_rec_mtx_);
    std::array<float, 24> ordered{};
    for (size_t i = 0; i < ordered.size(); ++i) {
        ordered[i] = voice_rec_bars_[(voice_rec_bar_cursor_ + i) % ordered.size()];
    }
    return ordered;
}

bool AudioEngine::PlayVoiceNote(const std::string& id, std::vector<float> pcm_48k_mono,
                                uint32_t duration_ms, float start_progress) {
    if (id.empty() || pcm_48k_mono.empty()) return false;
    {
        const RealtimeLock lk(voice_play_mtx_);
        voice_play_id_ = id;
        voice_play_pcm_.swap(pcm_48k_mono); // o áudio anterior é solto no fim da função, fora da trava
        voice_play_duration_ms_ = std::max<uint32_t>(
            100u, duration_ms ? duration_ms
                              : static_cast<uint32_t>((static_cast<uint64_t>(voice_play_pcm_.size()) * 1000ULL) / kAudioSampleRate));
        float p = std::clamp(start_progress, 0.0f, 0.995f);
        voice_play_pos_ = static_cast<size_t>(p * static_cast<float>(voice_play_pcm_.size()));
    }
    voice_note_playing_.store(true, std::memory_order_release);
    if (render_standby_.load(std::memory_order_acquire)) {
        std::lock_guard<std::mutex> wlk(wake_mtx_);
        ren_cv_.notify_one();
    }
    return true;
}

void AudioEngine::TogglePauseVoiceNote() {
    bool has_data = false;
    {
        const RealtimeLock lk(voice_play_mtx_);
        has_data = !voice_play_pcm_.empty();
        if (has_data && !voice_note_playing_.load(std::memory_order_acquire) &&
            voice_play_pos_ >= voice_play_pcm_.size()) {
            voice_play_pos_ = 0;
        }
    }
    if (!has_data) {
        voice_note_playing_.store(false, std::memory_order_release);
        return;
    }
    bool next = !voice_note_playing_.load(std::memory_order_acquire);
    voice_note_playing_.store(next, std::memory_order_release);
    if (next && render_standby_.load(std::memory_order_acquire)) {
        std::lock_guard<std::mutex> wlk(wake_mtx_);
        ren_cv_.notify_one();
    }
}

void AudioEngine::SeekVoiceNote(float progress_01) {
    const RealtimeLock lk(voice_play_mtx_);
    if (voice_play_pcm_.empty()) return;
    float p = std::clamp(progress_01, 0.0f, 0.999f);
    voice_play_pos_ = static_cast<size_t>(p * static_cast<float>(voice_play_pcm_.size()));
}

void AudioEngine::StopVoiceNote() {
    voice_note_playing_.store(false, std::memory_order_release);
    std::vector<float> velho; // soltar 2 min de áudio com a trava na mão fazia a saída de som esperar
    const RealtimeLock lk(voice_play_mtx_);
    voice_play_id_.clear();
    voice_play_pcm_.swap(velho);
    voice_play_pos_ = 0;
    voice_play_duration_ms_ = 0;
}

AudioEngine::VoiceNotePlaybackState AudioEngine::GetVoiceNotePlaybackState() const {
    VoiceNotePlaybackState st{};
    const RealtimeLock lk(voice_play_mtx_);
    st.active_id = voice_play_id_;
    st.playing = voice_note_playing_.load(std::memory_order_acquire) && !voice_play_pcm_.empty();
    st.duration_ms = voice_play_duration_ms_;
    if (!voice_play_pcm_.empty()) {
        size_t pos = std::min(voice_play_pos_, voice_play_pcm_.size());
        st.progress = static_cast<float>(pos) / static_cast<float>(voice_play_pcm_.size());
        st.position_ms = static_cast<uint32_t>((static_cast<uint64_t>(pos) * 1000ULL) / kAudioSampleRate);
    }
    return st;
}

void AudioEngine::SetNetworkHint(uint32_t jitter_ms, uint8_t loss_pct, bool relay_mode) {
    net_jitter_ms_.store(jitter_ms, std::memory_order_relaxed);
    net_loss_pct_.store(loss_pct, std::memory_order_relaxed);
    net_relay_mode_.store(relay_mode, std::memory_order_relaxed);
}

void AudioEngine::PushRemoteStreamAudioPacket(uint32_t seq, const uint8_t* opus_data, size_t len) {
    if (!opus_data || len == 0 || len > 1200 || deafened_.load()) return;
    {
        const RealtimeLock lk(playback_mtx_);
        const uint32_t now_ms = NowSteadyMs();
        if (!remote_stream_audio_) {
            remote_stream_audio_ = std::make_unique<PeerPlaybackState>();
            remote_stream_audio_->channels = 2;
            remote_stream_audio_->decoder.InitDecoder(2);
        }
        auto& st = *remote_stream_audio_;
        const bool fresh_stream = !st.seq_init || (st.last_rx_ms != 0 && (now_ms - st.last_rx_ms) > 300u);
        if (fresh_stream || static_cast<int32_t>(seq - st.next_seq) < -10 ||
            static_cast<int32_t>(seq - st.next_seq) > 30) {
            st.jitter_buf.clear();
            st.next_seq = seq;
            st.seq_init = true;
            st.prebuffering = true;
            st.prebuf_start_ms = now_ms;
            st.consecutive_missing = 0;
            st.drain.Reset();
        }
        if (static_cast<int32_t>(seq - st.next_seq) >= 0) {
            st.jitter_buf.Put(seq, opus_data, len);
            while (st.jitter_buf.size() > 10) {
                st.jitter_buf.EraseOldest(st.next_seq);
                st.jitter_buf.Oldest(st.next_seq, st.next_seq);
            }
        }
        st.last_rx_ms = now_ms;
    }
    if (render_standby_.load(std::memory_order_acquire)) {
        std::lock_guard<std::mutex> wlk(wake_mtx_);
        ren_cv_.notify_one();
    }
}

void AudioEngine::ClearRemoteStreamAudio() {
    const RealtimeLock lk(playback_mtx_);
    remote_stream_audio_.reset();
}

void AudioEngine::SetPeerVolume(uint32_t peer_id, float volume) {
    const RealtimeLock lk(playback_mtx_);
    auto& st = peer_streams_[peer_id];
    if (!st) {
        st = std::make_unique<PeerPlaybackState>();
        st->decoder.InitDecoder(1);
    }
    st->volume = std::clamp(volume, 0.0f, 2.0f);
}

float AudioEngine::GetPeerVolume(uint32_t peer_id) const {
    const RealtimeLock lk(playback_mtx_);
    auto it = peer_streams_.find(peer_id);
    return (it != peer_streams_.end() && it->second) ? it->second->volume : 1.0f;
}

void AudioEngine::SetPeerLocalMute(uint32_t peer_id, bool muted) {
    const RealtimeLock lk(playback_mtx_);
    auto& st = peer_streams_[peer_id];
    if (!st) {
        st = std::make_unique<PeerPlaybackState>();
        st->decoder.InitDecoder(1);
    }
    st->local_mute = muted;
}

bool AudioEngine::GetPeerLocalMute(uint32_t peer_id) const {
    const RealtimeLock lk(playback_mtx_);
    auto it = peer_streams_.find(peer_id);
    return (it != peer_streams_.end() && it->second) ? it->second->local_mute : false;
}

bool AudioEngine::IsPeerSpeaking(uint32_t peer_id) const {
    return recent_voice_.HeardWithin(peer_id, NowSteadyMs(), 250);
}

AudioEngine::Health AudioEngine::GetHealth() const {
    Health h;
    h.render_frames = health_.render_frames.load(std::memory_order_relaxed);
    h.render_underruns = health_.render_underruns.load(std::memory_order_relaxed);
    h.render_queue_ms = render_queue_ms_.load(std::memory_order_relaxed);
    h.render_max_gap_ms = health_.render_max_gap_ms.load(std::memory_order_relaxed);
    h.voice_ok = health_.voice_ok.load(std::memory_order_relaxed);
    h.voice_concealed = health_.voice_concealed.load(std::memory_order_relaxed);
    h.voice_missing = health_.voice_missing.load(std::memory_order_relaxed);
    h.voice_backlog_max = health_.voice_backlog_max.load(std::memory_order_relaxed);
    h.capture_frames = health_.capture_frames.load(std::memory_order_relaxed);
    h.capture_cost_us = capture_cost_us_.load(std::memory_order_relaxed);
    h.capture_guard = capture_guard_.load(std::memory_order_relaxed);
    h.capture_glitches = health_.capture_glitches.load(std::memory_order_relaxed);
    return h;
}

void AudioEngine::ResetHealth() {
    for (auto* c : {&health_.render_frames, &health_.render_underruns, &health_.render_max_gap_ms, &health_.voice_ok,
                    &health_.voice_concealed, &health_.voice_missing, &health_.voice_backlog_max, &health_.capture_frames,
                    &health_.capture_glitches}) {
        c->store(0, std::memory_order_relaxed);
    }
}

void AudioEngine::CaptureLoop() {
    CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    EnableAudioThreadFlushToZero();

    // Inicializado sob demanda na primeira call de voz / teste de microfone, para que a inicialização ociosa não aloque nada de heap de RNNoise/Opus!
    std::unique_ptr<VoiceDsp> dsp;
    std::unique_ptr<OpusCodec> encoder;
    int active_bitrate_kbps = 96;
    uint32_t seq = 1;
    std::vector<float> pcm_accum;
    std::vector<uint8_t> opus_out;
    // Cópia local das configurações: só é refeita quando a versão muda (nada de copiar strings a cada 20 ms)
    AudioEngineSettings cfg;
    PacketCallback cb;
    uint32_t cfg_version = 0;
    DspGuard guard; // corta qualidade do microfone quando o PC não dá conta de tratar 20 ms em bem menos que 20 ms
    int guard_level = DspGuard::kFull;
    VoiceDspConfig dsp_cfg;

    while (running_.load()) {
        // Standby com zero CPU: fora de call de voz, sem teste de microfone e sem gravar mensagem de voz, libera a captura WASAPI por completo!
        if (!call_active_.load() && !mic_test_.load() && !voice_note_recording_.load(std::memory_order_acquire)) {
            local_speaking_.store(false);
            speaking_while_muted_.store(false);
            local_mic_db_.store(-90.0f);
            local_neural_vad_.store(0.0f);
            capture_standby_.store(true, std::memory_order_release);
            {
                std::unique_lock<std::mutex> lk(wake_mtx_);
                cap_cv_.wait(lk, [&] {
                    return !running_.load() || call_active_.load() || mic_test_.load() ||
                           voice_note_recording_.load(std::memory_order_acquire);
                });
            }
            if (!running_.load()) break;
            capture_standby_.store(false, std::memory_order_release);
        }

        if (!dsp) {
            dsp = std::make_unique<VoiceDsp>();
        }
        if (!encoder) {
            encoder = std::make_unique<OpusCodec>();
            {
                const RealtimeLock lk(settings_mtx_);
                active_bitrate_kbps = settings_.voice_bitrate_kbps;
            }
            encoder->InitEncoder(1, active_bitrate_kbps * 1000, false);
            pcm_accum.reserve(kAudioFrameSamples * 4);
            opus_out.resize(1024);
        }

        restart_capture_.store(false);
        std::string dev_id;
        bool echo_cancel = false;
        {
            const RealtimeLock lk(settings_mtx_);
            dev_id = settings_.capture_device_id;
            echo_cancel = settings_.echo_cancellation;
        }

        ComPtr<IMMDeviceEnumerator> enumerator;
        ComPtr<IMMDevice> device;
        ComPtr<IAudioClient> client;
        ComPtr<IAudioCaptureClient> cap_client;
        bool cap_fell_back = false;

        if (FAILED(CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr, CLSCTX_ALL,
                                    __uuidof(IMMDeviceEnumerator), reinterpret_cast<void**>(enumerator.Addr()))) ||
            !OpenEndpointDevice(enumerator.ptr, eCapture, dev_id, device.Addr(), &cap_fell_back) ||
            FAILED(device->Activate(__uuidof(IAudioClient), CLSCTX_ALL, nullptr, reinterpret_cast<void**>(client.Addr())))) {
            SetOpenedDevice(true, std::string(), !dev_id.empty());
            std::this_thread::sleep_for(std::chrono::milliseconds(400));
            continue;
        }
        SetOpenedDevice(true, EndpointIdOf(device.ptr), cap_fell_back);
        ApplyCaptureCategory(client.ptr, echo_cancel);

        WAVEFORMATEXTENSIBLE desired = MakeFloatFormat(kAudioSampleRate, 1);
        WAVEFORMATEX* actual_fmt = nullptr;
        bool own_fmt = false;
        bool use_event = false;
        HANDLE cap_event = CreateEventW(nullptr, FALSE, FALSE, nullptr);

        DWORD flags = AUDCLNT_STREAMFLAGS_AUTOCONVERTPCM | AUDCLNT_STREAMFLAGS_SRC_DEFAULT_QUALITY;
        HRESULT hr = E_FAIL;
        if (cap_event) {
            hr = client->Initialize(AUDCLNT_SHAREMODE_SHARED, flags | AUDCLNT_STREAMFLAGS_EVENTCALLBACK,
                                    kCaptureBufferHns, 0, &desired.Format, nullptr);
            if (SUCCEEDED(hr) && SUCCEEDED(client->SetEventHandle(cap_event))) {
                actual_fmt = &desired.Format;
                use_event = true;
            } else {
                // Reativa um IAudioClient novo de forma limpa antes de tentar os modos alternativos
                client.Reset();
                if (FAILED(device->Activate(__uuidof(IAudioClient), CLSCTX_ALL, nullptr, reinterpret_cast<void**>(client.Addr())))) {
                    CloseHandle(cap_event);
                    std::this_thread::sleep_for(std::chrono::milliseconds(400));
                    continue;
                }
                ApplyCaptureCategory(client.ptr, echo_cancel);
                hr = E_FAIL;
            }
        }
        if (FAILED(hr)) {
            hr = client->Initialize(AUDCLNT_SHAREMODE_SHARED, flags, kCaptureBufferHns, 0, &desired.Format, nullptr);
            if (SUCCEEDED(hr)) {
                actual_fmt = &desired.Format;
            } else {
                if (SUCCEEDED(client->GetMixFormat(&actual_fmt)) && actual_fmt) {
                    own_fmt = true;
                    if (cap_event && SUCCEEDED(client->Initialize(AUDCLNT_SHAREMODE_SHARED, AUDCLNT_STREAMFLAGS_EVENTCALLBACK,
                                                                  kCaptureBufferHns, 0, actual_fmt, nullptr)) &&
                        SUCCEEDED(client->SetEventHandle(cap_event))) {
                        hr = S_OK;
                        use_event = true;
                    } else {
                        client.Reset();
                        if (SUCCEEDED(device->Activate(__uuidof(IAudioClient), CLSCTX_ALL, nullptr, reinterpret_cast<void**>(client.Addr())))) {
                            ApplyCaptureCategory(client.ptr, echo_cancel);
                            hr = client->Initialize(AUDCLNT_SHAREMODE_SHARED, 0, kCaptureBufferHns, 0, actual_fmt, nullptr);
                        }
                    }
                }
            }
        }

        if (FAILED(hr) || FAILED(client->GetService(__uuidof(IAudioCaptureClient),
                                                    reinterpret_cast<void**>(cap_client.Addr()))) ||
            FAILED(client->Start())) {
            if (own_fmt && actual_fmt) CoTaskMemFree(actual_fmt);
            if (cap_event) CloseHandle(cap_event);
            std::this_thread::sleep_for(std::chrono::milliseconds(400));
            continue;
        }

        auto realtime = std::make_unique<RealtimeThreadScope>(RealtimeThreadScope::Use::Audio);

        pcm_accum.clear();
        dsp->Reset();
        CaptureConvertState conv_state{};
        int trailing_silence = 0;
        int muted_speech_frames = 0;
        QuietFrameSaver quiet_saver;
        // O cancelamento do Windows depende do driver e muitas vezes não faz nada; o nosso tira o que sobrar
        std::unique_ptr<EchoCanceller> echo_canceller;
        std::vector<float> echo_frame;
        if (echo_cancel) {
            echo_canceller = std::make_unique<EchoCanceller>();
            echo_frame.resize(kAudioFrameSamples);
            echo_ref_.Unsync();
        }
        echo_ref_on_.store(echo_cancel, std::memory_order_relaxed);
        int unsent_frames = 0; // quadros seguidos que ficaram sem transmitir (gate fechado)
        uint32_t burst_frames = 0; // quadros tratados sem a fila do aparelho esvaziar (= atraso acumulado)
        bool was_muted = false;
        bool first_packet = true; // o primeiro pacote depois do Start sempre vem marcado como descontínuo
        bool dev_failed = false; // o aparelho deu erro (desconectado, driver travou): reabre com uma pausa curta

        while (!dev_failed && running_.load() && !restart_capture_.load() &&
               (call_active_.load() || mic_test_.load() || voice_note_recording_.load(std::memory_order_acquire))) {
            UINT32 pkt_len = 0;
            if (FAILED(cap_client->GetNextPacketSize(&pkt_len))) {
                dev_failed = true;
                break;
            }

            if (pkt_len == 0) {
                burst_frames = 0;
                if (use_event && cap_event) {
                    WaitForSingleObject(cap_event, 35);
                } else {
                    std::this_thread::sleep_for(std::chrono::milliseconds(5));
                }
                continue;
            }

            while (pkt_len > 0 && running_.load() && !restart_capture_.load() &&
                   (call_active_.load() || mic_test_.load() || voice_note_recording_.load(std::memory_order_acquire))) {
                BYTE* data = nullptr;
                UINT32 frames = 0;
                DWORD buf_flags = 0;
                hr = cap_client->GetBuffer(&data, &frames, &buf_flags, nullptr, nullptr);
                if (FAILED(hr)) {
                    dev_failed = true;
                    break;
                }

                if ((buf_flags & AUDCLNT_BUFFERFLAGS_DATA_DISCONTINUITY) && !first_packet) {
                    health_.capture_glitches.fetch_add(1, std::memory_order_relaxed);
                }
                first_packet = false;

                if ((buf_flags & AUDCLNT_BUFFERFLAGS_SILENT) || !data) {
                    size_t target_frames = static_cast<size_t>(
                        static_cast<uint64_t>(frames) * kAudioSampleRate / std::max<DWORD>(1, actual_fmt->nSamplesPerSec));
                    pcm_accum.insert(pcm_accum.end(), target_frames, 0.0f);
                } else {
                    ConvertCapturedAudio(data, frames, actual_fmt, 1, pcm_accum, &conv_state);
                }
                cap_client->ReleaseBuffer(frames);

                size_t rd = 0; // quadros saem do começo sem mover a fila a cada 20 ms; compacta uma vez no fim
                while (pcm_accum.size() - rd >= static_cast<size_t>(kAudioFrameSamples)) {
                    const auto cost_t0 = std::chrono::steady_clock::now();
                    float* frame = pcm_accum.data() + rd;
                    const uint32_t sv = settings_version_.load(std::memory_order_acquire);
                    if (sv != cfg_version) {
                        const RealtimeLock lk(settings_mtx_);
                        cfg = settings_;
                        if (!cb) cb = voice_cb_; // nunca muda depois do Start; recopiar perderia o destino guardado nele
                        cfg_version = sv;
                    }
                    if (cfg.voice_bitrate_kbps != active_bitrate_kbps) {
                        active_bitrate_kbps = cfg.voice_bitrate_kbps;
                    }
                    // Ajusta dinamicamente a redundância do FEC in-band do Opus conforme a perda de rede ao vivo / estado do Relay
                    {
                        const int base_loss = net_relay_mode_.load(std::memory_order_relaxed) ? 8 : 3;
                        const int live_loss = static_cast<int>(net_loss_pct_.load(std::memory_order_relaxed));
                        encoder->SetExpectedPacketLoss(std::clamp(std::max(base_loss, live_loss + 5), 3, 30));
                    }

                    bool ptt_down = false;
                    if (cfg.dsp.use_push_to_talk && cfg.ptt_virtual_key > 0) {
                        ptt_down = global_keys::IsDown(cfg.ptt_virtual_key); // estado do Raw Input: load atômico, sem chamada ao sistema
                    }
                    if (cfg.dsp.use_push_to_talk) {
                        // Soltou a tecla: segura a transmissão mais um pouco (não corta o fim da frase) + bipe opcional
                        static thread_local uint32_t ptt_last_down_ms = 0;
                        static thread_local bool ptt_prev_real = false;
                        const uint32_t now_ptt = NowSteadyMs();
                        if (ptt_down != ptt_prev_real) {
                            ptt_prev_real = ptt_down;
                            if (ptt_beep_.load(std::memory_order_relaxed) && call_active_.load()) {
                                PlaySoundCue(ptt_down ? SoundCue::Unmute : SoundCue::Mute, 0.45f);
                            }
                        }
                        if (ptt_down) {
                            ptt_last_down_ms = now_ptt;
                        } else if (ptt_last_down_ms != 0 &&
                                   now_ptt - ptt_last_down_ms < static_cast<uint32_t>(ptt_release_ms_.load(std::memory_order_relaxed))) {
                            ptt_down = true;
                        }
                    }

                    float level_db = -90.0f;
                    bool voice_active = false;
                    const bool rec_voice_note = voice_note_recording_.load(std::memory_order_acquire);
                    bool is_muted = !rec_voice_note && (muted_.load() || deafened_.load());
                    if (echo_canceller) { // também no mudo, para não ter de reaprender a sala ao voltar
                        const bool whole = echo_ref_.Read(echo_frame.data(), kAudioFrameSamples);
                        echo_canceller->Process(frame, echo_frame.data(), whole);
                    }
                    if (is_muted) {
                        // Detector leve de "falando enquanto mutado" (nunca transmite nenhum pacote!)
                        if (muted_.load() && !deafened_.load()) {
                            double sq = 0.0;
                            const float gain = std::clamp(cfg.dsp.input_gain, 0.0f, 3.0f);
                            for (size_t i = 0; i < static_cast<size_t>(kAudioFrameSamples); ++i) {
                                float x = frame[i] * gain;
                                sq += static_cast<double>(x) * x;
                            }
                            float raw_rms = static_cast<float>(std::sqrt(sq / static_cast<double>(kAudioFrameSamples) + 1e-12));
                            float raw_db = 20.0f * std::log10(raw_rms + 1e-9f);
                            float alert_db = std::max(-38.0f, cfg.dsp.vad_threshold_db + 4.0f);
                            if (raw_db > alert_db) {
                                muted_speech_frames = std::min(muted_speech_frames + 1, 80);
                            } else {
                                muted_speech_frames = std::max(muted_speech_frames - 2, 0);
                            }
                            speaking_while_muted_.store(muted_speech_frames >= 35); // ~700ms de fala contínua
                        } else {
                            muted_speech_frames = 0;
                            speaking_while_muted_.store(false);
                        }
                        std::fill_n(frame, kAudioFrameSamples, 0.0f);
                    } else {
                        muted_speech_frames = 0;
                        speaking_while_muted_.store(false);
                        if (was_muted) dsp->ResumeAfterMute();
                        dsp_cfg = cfg.dsp;
                        if (guard_level >= DspGuard::kNoDenoise) dsp_cfg.noise_suppression_enabled = false;
                        // Só oferece o que ainda não foi transmitido, e só na call (gravação e teste seguem em linha)
                        dsp->AllowOnset((!rec_voice_note && call_active_.load()) ? unsent_frames : 0);
                        dsp->ProcessFrame(frame, kAudioFrameSamples, dsp_cfg,
                                          ptt_down, level_db, voice_active);
                    }

                    was_muted = is_muted;

                    // Soundboard: entra DEPOIS do supressor de ruído/gate (para não ser cortado) e só fora da gravação de nota de voz
                    const bool sb_active = !rec_voice_note && call_active_.load() &&
                                           MixSoundboardIntoVoiceFrame(sb_send_, frame, kAudioFrameSamples, is_muted);
                    if (sb_active) voice_active = true;

                    local_mic_db_.store(level_db);
                    local_neural_vad_.store(is_muted ? 0.0f : dsp->LastNeuralVadProb());
                    local_effective_vad_db_.store(dsp->EffectiveVadThresholdDb());
                    local_speaking_.store(!rec_voice_note && !is_muted && voice_active);

                    if (rec_voice_note) {
                        double sq = 0.0;
                        for (size_t i = 0; i < static_cast<size_t>(kAudioFrameSamples); ++i) {
                            const float s = frame[i];
                            sq += static_cast<double>(s) * s;
                        }
                        const float rms = static_cast<float>(std::sqrt(sq / static_cast<double>(kAudioFrameSamples)));
                        const float bar = std::clamp(0.10f + std::sqrt(std::clamp(rms * 4.5f, 0.0f, 1.0f)) * 0.90f, 0.10f, 1.0f);
                        const size_t max_rec_samples = static_cast<size_t>(kAudioSampleRate) * (kVoiceNoteMaxDurationMs / 1000u);
                        const RealtimeLock rlk(voice_rec_mtx_);
                        if (voice_rec_pcm_.size() + static_cast<size_t>(kAudioFrameSamples) <= max_rec_samples) {
                            voice_rec_pcm_.insert(voice_rec_pcm_.end(), frame, frame + kAudioFrameSamples);
                        }
                        voice_rec_bars_[voice_rec_bar_cursor_] = bar;
                        voice_rec_bar_cursor_ = (voice_rec_bar_cursor_ + 1u) % voice_rec_bars_.size();
                    }

                    if (!rec_voice_note && mic_test_.load() && !is_muted) {
                        const RealtimeLock lk(playback_mtx_);
                        mic_test_fifo_.Push(frame);
                    }

                    bool should_send = false;
                    if (!rec_voice_note && call_active_.load()) {
                        if (!is_muted && voice_active) {
                            should_send = true;
                            trailing_silence = 3;
                        } else if (trailing_silence > 0) {
                            should_send = true;
                            --trailing_silence;
                        }
                    }

                    unsent_frames = (should_send || is_muted) ? 0 : std::min(unsent_frames + 1, VoiceDsp::kMaxOnsetFrames);
                    if (should_send && cb && !is_muted) {
                        // Começo da frase que passou antes de o gate abrir: vai na frente, em pacotes seguidos
                        const std::vector<float>& onset = dsp->OnsetFrames();
                        if (!onset.empty()) encoder->SetBitrate(active_bitrate_kbps * 1000);
                        for (size_t off = 0; off + kAudioFrameSamples <= onset.size(); off += kAudioFrameSamples) {
                            const int encoded = encoder->Encode(onset.data() + off, kAudioFrameSamples,
                                                                opus_out.data(), static_cast<int>(opus_out.size()));
                            if (encoded > 0) cb(opus_out.data(), static_cast<size_t>(encoded), seq++, true);
                        }
                    }
                    if (should_send && cb) {
                        encoder->SetBitrate(quiet_saver.Bitrate(frame, kAudioFrameSamples, active_bitrate_kbps * 1000));
                        int encoded = encoder->Encode(frame, kAudioFrameSamples,
                                                      opus_out.data(), static_cast<int>(opus_out.size()));
                        if (encoded > 0) {
                            cb(opus_out.data(), static_cast<size_t>(encoded), seq++, voice_active);
                        }
                    }

                    health_.capture_frames.fetch_add(1, std::memory_order_relaxed);
                    rd += static_cast<size_t>(kAudioFrameSamples);
                    if (!is_muted) {
                        const float cost_ms = std::chrono::duration<float, std::milli>(std::chrono::steady_clock::now() - cost_t0).count();
                        guard_level = guard.OnFrame(cost_ms, ++burst_frames * 20u, NowSteadyMs());
                        encoder->SetComplexity(guard_level >= DspGuard::kLightCodec ? 1 : 5);
                        const uint32_t us = static_cast<uint32_t>(cost_ms * 1000.0f);
                        const uint32_t avg = capture_cost_us_.load(std::memory_order_relaxed);
                        capture_cost_us_.store(avg - avg / 16u + us / 16u, std::memory_order_relaxed);
                        capture_guard_.store(static_cast<uint32_t>(guard_level), std::memory_order_relaxed);
                    }
                }
                if (rd > 0) pcm_accum.erase(pcm_accum.begin(), pcm_accum.begin() + static_cast<ptrdiff_t>(rd));

                if (FAILED(cap_client->GetNextPacketSize(&pkt_len))) {
                    pkt_len = 0;
                    dev_failed = true;
                    break;
                }
            }
        }

        realtime.reset();
        client->Stop();
        if (own_fmt && actual_fmt) CoTaskMemFree(actual_fmt);
        if (cap_event) CloseHandle(cap_event);
        // Sem a pausa, um driver que falha logo depois do Start prendia a thread num ciclo de abrir/falhar a 100% de CPU
        if (dev_failed && running_.load()) std::this_thread::sleep_for(std::chrono::milliseconds(150));
    }

    capture_standby_.store(true, std::memory_order_release);
    CoUninitialize();
}

void AudioEngine::LoopbackLoop() {
    CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    EnableAudioThreadFlushToZero();
    const RealtimeThreadScope realtime(RealtimeThreadScope::Use::Audio);

    OpusCodec encoder;
    encoder.InitEncoder(2, 160000, true); // Áudio de jogo/sistema estéreo nítido a 160 kbps

    uint32_t seq = 1;
    std::vector<float> pcm_accum;
    pcm_accum.reserve(kAudioFrameSamples * 2 * 4);
    std::vector<uint8_t> opus_out(1200);
    CaptureConvertState conv_state;
    PacketCallback cb; // definido antes de a thread nascer; copiar a cada quadro alocava memória e perdia o estado dele
    {
        const RealtimeLock lk(loopback_cb_mtx_);
        cb = loopback_cb_;
    }

    while (loopback_running_.load()) {
        restart_loopback_.store(false);
        conv_state.Reset();
        std::string render_id;
        {
            const RealtimeLock lk(settings_mtx_);
            render_id = settings_.render_device_id;
        }

        ComPtr<IMMDeviceEnumerator> enumerator;
        ComPtr<IMMDevice> device;
        ComPtr<IAudioClient> client;
        ComPtr<IAudioCaptureClient> cap_client;

        WAVEFORMATEXTENSIBLE float_fmt = MakeFloatFormat(kAudioSampleRate, 2);
        WAVEFORMATEX pcm16_fmt = MakePcm16Format(kAudioSampleRate, 2);
        WAVEFORMATEX* mix_fmt = nullptr;
        bool own_mix_fmt = false;
        bool proc_excluded = false;
        HANDLE loop_event = CreateEventW(nullptr, FALSE, FALSE, nullptr);
        bool use_event = false;
        HRESULT hr = E_FAIL;

        // Caminho principal (Windows 10 2004+ / Windows 11): Process Loopback do WASAPI excluindo o PID do próprio GABCORD.exe!
        // Captura 100% dos jogos, navegadores e áudio do sistema, excluindo com precisão as vozes dos participantes da call!
        if (ActivateProcessExcludedLoopbackClient(client.Addr())) {
            DWORD base_flags = AUDCLNT_STREAMFLAGS_LOOPBACK;
            if (loop_event) {
                hr = client->Initialize(AUDCLNT_SHAREMODE_SHARED, base_flags | AUDCLNT_STREAMFLAGS_EVENTCALLBACK,
                                        kCaptureBufferHns, 0, &float_fmt.Format, nullptr);
                if (SUCCEEDED(hr) && SUCCEEDED(client->SetEventHandle(loop_event))) {
                    mix_fmt = &float_fmt.Format;
                    use_event = true;
                    proc_excluded = true;
                } else {
                    client.Reset();
                    if (ActivateProcessExcludedLoopbackClient(client.Addr())) {
                        hr = client->Initialize(AUDCLNT_SHAREMODE_SHARED, base_flags | AUDCLNT_STREAMFLAGS_EVENTCALLBACK,
                                                0, 0, &pcm16_fmt, nullptr);
                        if (SUCCEEDED(hr) && SUCCEEDED(client->SetEventHandle(loop_event))) {
                            mix_fmt = &pcm16_fmt;
                            use_event = true;
                            proc_excluded = true;
                        }
                    }
                }
            }
            if (!proc_excluded) {
                client.Reset();
                if (ActivateProcessExcludedLoopbackClient(client.Addr())) {
                    hr = client->Initialize(AUDCLNT_SHAREMODE_SHARED, base_flags, kCaptureBufferHns, 0, &pcm16_fmt, nullptr);
                    if (SUCCEEDED(hr)) {
                        mix_fmt = &pcm16_fmt;
                        proc_excluded = true;
                    }
                }
            }
        }

        // Alternativa legada (Windows anterior ao 2004): loopback padrão do endpoint de renderização
        if (!proc_excluded) {
            client.Reset();
            use_event = false;
            if (FAILED(CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr, CLSCTX_ALL,
                                        __uuidof(IMMDeviceEnumerator), reinterpret_cast<void**>(enumerator.Addr()))) ||
                !OpenEndpointDevice(enumerator.ptr, eRender, render_id, device.Addr()) ||
                FAILED(device->Activate(__uuidof(IAudioClient), CLSCTX_ALL, nullptr, reinterpret_cast<void**>(client.Addr()))) ||
                FAILED(client->GetMixFormat(&mix_fmt)) || !mix_fmt) {
                if (loop_event) CloseHandle(loop_event);
                loopback_process_excluded_.store(false, std::memory_order_release);
                std::this_thread::sleep_for(std::chrono::milliseconds(400));
                continue;
            }
            own_mix_fmt = true;
            hr = client->Initialize(AUDCLNT_SHAREMODE_SHARED, AUDCLNT_STREAMFLAGS_LOOPBACK,
                                    kCaptureBufferHns, 0, mix_fmt, nullptr);
        }

        if (FAILED(hr) || FAILED(client->GetService(__uuidof(IAudioCaptureClient),
                                                    reinterpret_cast<void**>(cap_client.Addr()))) ||
            FAILED(client->Start())) {
            if (own_mix_fmt && mix_fmt) CoTaskMemFree(mix_fmt);
            if (loop_event) CloseHandle(loop_event);
            loopback_process_excluded_.store(false, std::memory_order_release);
            std::this_thread::sleep_for(std::chrono::milliseconds(400));
            continue;
        }

        loopback_process_excluded_.store(proc_excluded, std::memory_order_release);
        AppendAppLog(proc_excluded
            ? ("[Audio] Loopback de tela iniciado SEM ECO da call (Process Loopback excluindo PID " + std::to_string(GetCurrentProcessId()) + ").")
            : "[Audio] Loopback de tela iniciado em modo legado (fallback).");

        pcm_accum.clear();
        bool dev_failed = false;
        int trailing_silence = 0; // quadros de silêncio que ainda vão depois do fim de um som
        while (!dev_failed && loopback_running_.load() && !restart_loopback_.load()) {
            UINT32 pkt_len = 0;
            if (FAILED(cap_client->GetNextPacketSize(&pkt_len))) {
                dev_failed = true;
                break;
            }
            if (pkt_len == 0) {
                if (use_event && loop_event) {
                    WaitForSingleObject(loop_event, 25);
                } else {
                    std::this_thread::sleep_for(std::chrono::milliseconds(5));
                }
                continue;
            }

            while (pkt_len > 0 && loopback_running_.load() && !restart_loopback_.load()) {
                BYTE* data = nullptr;
                UINT32 frames = 0;
                DWORD buf_flags = 0;
                if (FAILED(cap_client->GetBuffer(&data, &frames, &buf_flags, nullptr, nullptr))) {
                    dev_failed = true;
                    break;
                }

                if ((buf_flags & AUDCLNT_BUFFERFLAGS_SILENT) || !data) {
                    size_t target_frames = static_cast<size_t>(
                        static_cast<uint64_t>(frames) * kAudioSampleRate / std::max<DWORD>(1, mix_fmt->nSamplesPerSec));
                    pcm_accum.insert(pcm_accum.end(), target_frames * 2, 0.0f);
                } else {
                    ConvertCapturedAudio(data, frames, mix_fmt, 2, pcm_accum, &conv_state);
                }
                cap_client->ReleaseBuffer(frames);

                const size_t stereo_frame_floats = static_cast<size_t>(kAudioFrameSamples) * 2;
                while (pcm_accum.size() >= stereo_frame_floats) {
                    // Ajusta dinamicamente o FEC do áudio do jogo conforme a perda ao vivo / estado do Relay
                    {
                        const int base_loss = net_relay_mode_.load(std::memory_order_relaxed) ? 8 : 3;
                        const int live_loss = static_cast<int>(net_loss_pct_.load(std::memory_order_relaxed));
                        encoder.SetExpectedPacketLoss(std::clamp(std::max(base_loss, live_loss + 4), 3, 25));
                    }
                    // Verifica se não está em silêncio, para economizar banda quando o jogo está quieto
                    float peak = 0.0f;
                    for (size_t i = 0; i < stereo_frame_floats; ++i) {
                        peak = std::max(peak, std::fabs(pcm_accum[i]));
                    }
                    // Depois do último quadro com som, manda mais 3 quadros de silêncio (como o microfone já faz).
                    // Sem isso o stream parava de repente e quem assiste ouvia o PLC do Opus inventando a
                    // continuação do som (um "zumbido" curto no fim de cada efeito do jogo).
                    bool send_frame = false;
                    if (peak > 1e-4f) {
                        send_frame = true;
                        trailing_silence = 3;
                    } else if (trailing_silence > 0) {
                        send_frame = true;
                        --trailing_silence;
                    }
                    if (send_frame) {
                        if (cb) {
                            int encoded = encoder.Encode(pcm_accum.data(), kAudioFrameSamples,
                                                         opus_out.data(), static_cast<int>(opus_out.size()));
                            if (encoded > 0) {
                                cb(opus_out.data(), static_cast<size_t>(encoded), seq++, true);
                            }
                        }
                    }
                    pcm_accum.erase(pcm_accum.begin(), pcm_accum.begin() + static_cast<ptrdiff_t>(stereo_frame_floats));
                }

                if (FAILED(cap_client->GetNextPacketSize(&pkt_len))) {
                    pkt_len = 0;
                    dev_failed = true;
                    break;
                }
            }
        }

        client->Stop();
        if (own_mix_fmt && mix_fmt) CoTaskMemFree(mix_fmt);
        if (loop_event) CloseHandle(loop_event);
        if (dev_failed && loopback_running_.load()) std::this_thread::sleep_for(std::chrono::milliseconds(150));
    }

    loopback_process_excluded_.store(false, std::memory_order_release);
    CoUninitialize();
}

int AudioEngine::DecodeJitterFrame(PeerPlaybackState& st, float* out, size_t target, uint32_t force_drop_ms,
                                   uint32_t now_ms) {
    const size_t frame_values = static_cast<size_t>(kAudioFrameSamples) * static_cast<size_t>(st.channels);
    size_t len = 0;
    const uint8_t* pkt = st.jitter_buf.Find(st.next_seq, len);

    // Fila acima do alvo + 2 por ~1 s: descarta um quadro (de preferência silêncio) para a latência voltar ao alvo.
    // Só quando o quadro seguinte já chegou, para nunca trocar um quadro real por PLC.
    st.drain.far_above = (target >= 8) ? 24u : 6u;
    const auto action = st.drain.Check(st.jitter_buf.size(), target, now_ms, force_drop_ms);
    bool blend = false;
    static thread_local std::array<float, static_cast<size_t>(kAudioFrameSamples) * 2> dropped;
    if (action != JitterDrainPolicy::kNone && pkt && st.jitter_buf.Contains(st.next_seq + 1)) {
        const int d = st.decoder.Decode(pkt, static_cast<int>(len), out, kAudioFrameSamples, false);
        st.jitter_buf.Erase(st.next_seq);
        st.next_seq++;
        st.consecutive_missing = 0;
        const bool quiet = (d == kAudioFrameSamples) && JitterDrainPolicy::IsQuiet(out, frame_values);
        if (action == JitterDrainPolicy::kDropIfQuiet && !quiet && d == kAudioFrameSamples) {
            return d; // não era silêncio: toca normalmente e tenta de novo no próximo quadro
        }
        st.drain.OnDropped(now_ms);
        if (d == kAudioFrameSamples) {
            std::copy_n(out, frame_values, dropped.begin());
            blend = true;
        }
        pkt = st.jitter_buf.Find(st.next_seq, len);
    }

    int decoded = 0;
    st.last_concealed = !pkt;
    if (pkt) {
        decoded = st.decoder.Decode(pkt, static_cast<int>(len), out, kAudioFrameSamples, false);
        if (decoded != kAudioFrameSamples) {
            // Pacote corrompido ou com duração diferente de 20 ms: em vez de um buraco de silêncio
            // (estalo), o PLC do Opus inventa a continuação do som
            decoded = st.decoder.Decode(nullptr, 0, out, kAudioFrameSamples, false);
        }
        if (blend && decoded == kAudioFrameSamples) {
            JitterDrainPolicy::BlendDroppedFrame(dropped.data(), out, static_cast<size_t>(kAudioFrameSamples), st.channels);
        }
        st.jitter_buf.Erase(st.next_seq);
        st.next_seq++;
        st.consecutive_missing = 0;
    } else if (!st.jitter_buf.empty()) {
        // FEC com lookahead ou PLC se o próximo pacote estiver faltando
        size_t nlen = 0;
        const uint8_t* next_pkt = st.jitter_buf.Find(st.next_seq + 1, nlen);
        if (next_pkt) {
            decoded = st.decoder.Decode(next_pkt, static_cast<int>(nlen), out, kAudioFrameSamples, true);
        }
        if (decoded != kAudioFrameSamples) {
            decoded = st.decoder.Decode(nullptr, 0, out, kAudioFrameSamples, false);
        }
        st.next_seq++;
        if (++st.consecutive_missing > 3 && !st.jitter_buf.empty()) {
            st.jitter_buf.Oldest(st.next_seq, st.next_seq);
            st.consecutive_missing = 0;
        }
    } else if (st.consecutive_missing < 2 && (now_ms - st.last_rx_ms) < 120) {
        // Ponte curta de PLC durante uma pequena lacuna de jitter
        decoded = st.decoder.Decode(nullptr, 0, out, kAudioFrameSamples, false);
        st.consecutive_missing++;
    }
    return decoded;
}

void AudioEngine::RenderLoop() {
    CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    EnableAudioThreadFlushToZero();

    std::vector<float> mix_stereo(static_cast<size_t>(kAudioFrameSamples) * 2, 0.0f);
    std::vector<float> decode_mono(static_cast<size_t>(kAudioFrameSamples), 0.0f);
    std::vector<float> decode_stereo(static_cast<size_t>(kAudioFrameSamples) * 2, 0.0f);
    // O buffer do aparelho tem espaço para a fila máxima; quanto dele é usado quem decide é a RenderQueuePolicy
    constexpr REFERENCE_TIME kRenderBufferHns = static_cast<REFERENCE_TIME>(RenderQueuePolicy::kMaxMs + 40) * 10000;
    RenderQueuePolicy queue; // fora do laço: trocar de fone não esquece que este PC precisa de mais folga

    // Registra uma vez o IMMNotificationClient COM para hot-plug ao vivo de USB / Bluetooth na captura, na renderização e no loopback
    ComPtr<IMMDeviceEnumerator> hotplug_enum;
    DeviceHotPlugClient* hotplug_cb = nullptr;
    if (SUCCEEDED(CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr, CLSCTX_ALL,
                                   __uuidof(IMMDeviceEnumerator), reinterpret_cast<void**>(hotplug_enum.Addr())))) {
        hotplug_cb = new DeviceHotPlugClient(this);
        if (FAILED(hotplug_enum->RegisterEndpointNotificationCallback(hotplug_cb))) {
            hotplug_cb->Release();
            hotplug_cb = nullptr;
        }
    }

    auto needs_render = [&]() -> bool {
        if (call_active_.load() || mic_test_.load() || sfx_.HasActiveVoices() || sb_local_.HasActive() ||
            voice_note_playing_.load(std::memory_order_acquire)) {
            return true;
        }
        if (!deafened_.load()) {
            const RealtimeLock plk(playback_mtx_);
            if (!mic_test_fifo_.empty()) return true;
            if (remote_stream_audio_ && !remote_stream_audio_->jitter_buf.empty()) return true;
            for (const auto& [pid, st] : peer_streams_) {
                if (st && !st->jitter_buf.empty()) return true;
            }
        }
        return false;
    };

    while (running_.load()) {
        // Standby com zero CPU: fora de call e sem sons/áudio pendentes, para a renderização WASAPI por completo!
        if (!needs_render()) {
            render_standby_.store(true, std::memory_order_release);
            {
                std::unique_lock<std::mutex> lk(wake_mtx_);
                ren_cv_.wait(lk, [&] {
                    return !running_.load() || needs_render();
                });
            }
            if (!running_.load()) break;
            render_standby_.store(false, std::memory_order_release);
        }

        restart_render_.store(false);
        std::string dev_id;
        {
            const RealtimeLock lk(settings_mtx_);
            dev_id = settings_.render_device_id;
        }

        ComPtr<IMMDeviceEnumerator> enumerator;
        ComPtr<IMMDevice> device;
        ComPtr<IAudioClient> client;
        ComPtr<IAudioRenderClient> render_client;
        bool ren_fell_back = false;

        if (FAILED(CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr, CLSCTX_ALL,
                                    __uuidof(IMMDeviceEnumerator), reinterpret_cast<void**>(enumerator.Addr()))) ||
            !OpenEndpointDevice(enumerator.ptr, eRender, dev_id, device.Addr(), &ren_fell_back) ||
            FAILED(device->Activate(__uuidof(IAudioClient), CLSCTX_ALL, nullptr, reinterpret_cast<void**>(client.Addr())))) {
            SetOpenedDevice(false, std::string(), !dev_id.empty());
            std::this_thread::sleep_for(std::chrono::milliseconds(400));
            continue;
        }
        SetOpenedDevice(false, EndpointIdOf(device.ptr), ren_fell_back);

        WAVEFORMATEXTENSIBLE desired = MakeFloatFormat(kAudioSampleRate, 2);
        DWORD flags = AUDCLNT_STREAMFLAGS_AUTOCONVERTPCM | AUDCLNT_STREAMFLAGS_SRC_DEFAULT_QUALITY;
        HANDLE ren_event = CreateEventW(nullptr, FALSE, FALSE, nullptr);
        bool use_event = false;
        HRESULT hr = E_FAIL;

        if (ren_event) {
            hr = client->Initialize(AUDCLNT_SHAREMODE_SHARED, flags | AUDCLNT_STREAMFLAGS_EVENTCALLBACK,
                                    kRenderBufferHns, 0, &desired.Format, nullptr);
            if (SUCCEEDED(hr) && SUCCEEDED(client->SetEventHandle(ren_event))) {
                use_event = true;
            } else {
                client.Reset();
                if (FAILED(device->Activate(__uuidof(IAudioClient), CLSCTX_ALL, nullptr, reinterpret_cast<void**>(client.Addr())))) {
                    CloseHandle(ren_event);
                    std::this_thread::sleep_for(std::chrono::milliseconds(400));
                    continue;
                }
                hr = E_FAIL;
            }
        }
        if (FAILED(hr)) {
            hr = client->Initialize(AUDCLNT_SHAREMODE_SHARED, flags, kRenderBufferHns, 0, &desired.Format, nullptr);
        }
        if (FAILED(hr)) {
            if (ren_event) CloseHandle(ren_event);
            std::this_thread::sleep_for(std::chrono::milliseconds(400));
            continue;
        }

        UINT32 buf_frames = 0;
        client->GetBufferSize(&buf_frames);
        if (FAILED(client->GetService(__uuidof(IAudioRenderClient), reinterpret_cast<void**>(render_client.Addr()))) ||
            FAILED(client->Start())) {
            if (ren_event) CloseHandle(ren_event);
            std::this_thread::sleep_for(std::chrono::milliseconds(400));
            continue;
        }

        auto realtime = std::make_unique<RealtimeThreadScope>(RealtimeThreadScope::Use::Audio);
        uint32_t last_active_audio_ms = NowSteadyMs();
        bool dev_failed = false; // a saída deu erro (fone desconectado, driver travou): reabre com uma pausa curta
        bool wrote_any = false;
        uint32_t last_write_ms = 0;
        float applied_master_vol = -1.0f; // volume geral do último quadro (mudança vira rampa); < 0 = ainda nenhum

        while (running_.load() && !restart_render_.load()) {
            UINT32 padding = 0;
            if (FAILED(client->GetCurrentPadding(&padding))) {
                dev_failed = true;
                break;
            }
            const uint32_t pad_now_ms = NowSteadyMs();
            if (wrote_any && padding == 0) {
                health_.render_underruns.fetch_add(1, std::memory_order_relaxed);
                queue.OnUnderrun(pad_now_ms);
            }
            queue.OnFrame(pad_now_ms);
            render_queue_ms_.store(queue.TargetMs(), std::memory_order_relaxed);
            const UINT32 queue_frames = std::min<UINT32>(buf_frames, queue.TargetMs() * (kAudioSampleRate / 1000));
            UINT32 avail = (queue_frames > padding) ? (queue_frames - padding) : 0;

            if (avail < static_cast<UINT32>(kAudioFrameSamples)) {
                if (use_event && ren_event) {
                    WaitForSingleObject(ren_event, 25);
                } else {
                    std::this_thread::sleep_for(std::chrono::milliseconds(5));
                }
                continue;
            }

            std::fill(mix_stereo.begin(), mix_stereo.end(), 0.0f);

            float master_vol = 1.0f;
            float stream_vol = 0.85f;
            bool sfx_enabled = true;
            float sfx_vol = 0.85f;
            {
                const RealtimeLock lk(settings_mtx_);
                master_vol = std::clamp(settings_.master_output_volume, 0.0f, 1.5f);
                stream_vol = std::clamp(settings_.stream_output_volume, 0.0f, 1.5f);
                sfx_enabled = settings_.call_sounds_enabled;
                sfx_vol = std::clamp(settings_.call_sounds_volume, 0.0f, 1.5f);
            }

            bool frame_had_audio = false;
            const uint32_t frame_now_ms = NowSteadyMs();

            if (!deafened_.load()) {
                const RealtimeLock lk(playback_mtx_);
                const uint32_t now_ms = frame_now_ms;

                // Colchão adaptativo de jitter: 2 pacotes (40ms) em Direct/P2P limpo, 3 pacotes (60ms) no Relay ou em Wi-Fi com muito jitter
                const bool high_jitter = net_relay_mode_.load(std::memory_order_relaxed) ||
                                         (net_jitter_ms_.load(std::memory_order_relaxed) >= 22u);
                const size_t target_prebuf = high_jitter ? 3u : 2u;
                const uint32_t max_prebuf_ms = high_jitter ? 55u : 35u;

                // 1. Mixa todos os peers de voz ativos (com colchão adaptativo de jitter por talkspurt + lookahead do FEC in-band do Opus!)
                for (auto& [pid, st] : peer_streams_) {
                    if (!st || st->local_mute || st->volume <= 0.001f) {
                        if (st) {
                            st->jitter_buf.clear();
                            st->applied_volume = 0.0f; // ao desmutar a pessoa, a voz entra em rampa
                        }
                        continue;
                    }
                    if (!st->seq_init) continue;
                    if (st->jitter_buf.size() > health_.voice_backlog_max.load(std::memory_order_relaxed)) {
                        health_.voice_backlog_max.store(static_cast<uint32_t>(st->jitter_buf.size()), std::memory_order_relaxed);
                    }
                    if ((now_ms - st->last_rx_ms) > 400 && st->jitter_buf.empty()) continue;

                    // Música do bot (estéreo): colchão de ~160 ms em vez de 40 ms. Atraso não importa para
                    // música, e o servidor (VM fraca) às vezes atrasa alguns pacotes: sem folga isso vira picote
                    const bool music_peer = (st->channels == 2);
                    const size_t extra = music_peer ? 0u : st->cushion.Extra();
                    const size_t peer_prebuf = music_peer ? 8u : target_prebuf + extra;
                    const uint32_t peer_prebuf_ms = music_peer ? 400u : max_prebuf_ms + static_cast<uint32_t>(extra) * 20u;
                    if (music_peer && !st->prebuffering && st->jitter_buf.empty() && st->consecutive_missing >= 1) {
                        // Esvaziou: em vez de inventar som (PLC soa estranho em música), espera encher de novo
                        st->prebuffering = true;
                        st->prebuf_start_ms = now_ms;
                        st->consecutive_missing = 0;
                    }
                    if (st->prebuffering) {
                        if (st->jitter_buf.size() < peer_prebuf && (now_ms - st->prebuf_start_ms) < peer_prebuf_ms) {
                            frame_had_audio = true;
                            health_.voice_missing.fetch_add(1, std::memory_order_relaxed);
                            continue;
                        }
                        st->prebuffering = false;
                        st->drain.Reset();
                        st->jitter_buf.Oldest(st->next_seq, st->next_seq);
                    }

                    const bool peer_stereo = (st->channels == 2);
                    float* dec_buf = peer_stereo ? decode_stereo.data() : decode_mono.data();
                    // Drena até o alvo do peer: música (alvo 8) espera mais por um trecho baixo antes de forçar
                    const int decoded = DecodeJitterFrame(*st, dec_buf, peer_prebuf, music_peer ? 3000u : 1000u, now_ms);

                    if (!music_peer) {
                        if (st->last_concealed && st->jitter_buf.empty()) {
                            st->starved = true;
                        } else {
                            st->cushion.OnPlayed(now_ms);
                        }
                    }
                    auto& contador = (decoded != kAudioFrameSamples) ? health_.voice_missing
                                     : st->last_concealed            ? health_.voice_concealed
                                                                     : health_.voice_ok;
                    contador.fetch_add(1, std::memory_order_relaxed);
                    if (decoded == kAudioFrameSamples) {
                        frame_had_audio = true;
                        // Volume novo entra em rampa de 20 ms (arrastar o controle de volume da pessoa estalava)
                        const float v = st->volume;
                        AddStereoWithGainRamp(mix_stereo.data(), dec_buf, kAudioFrameSamples, peer_stereo ? 2 : 1,
                                              st->applied_volume, v);
                        st->applied_volume = v;
                    }
                }

                // 2. Mixa o áudio estéreo do compartilhamento de tela assistido (com prebuffer adaptativo + lookahead do FEC in-band do Opus!)
                if (remote_stream_audio_ && stream_vol <= 0.001f) remote_stream_audio_->applied_volume = 0.0f;
                if (remote_stream_audio_ && stream_vol > 0.001f && remote_stream_audio_->seq_init) {
                    auto& st = *remote_stream_audio_;
                    bool ready = true;
                    if (st.prebuffering) {
                        if (st.jitter_buf.size() < target_prebuf && (now_ms - st.prebuf_start_ms) < max_prebuf_ms) {
                            ready = false;
                            frame_had_audio = true;
                        } else {
                            st.prebuffering = false;
                            st.drain.Reset();
                            st.jitter_buf.Oldest(st.next_seq, st.next_seq);
                        }
                    }
                    if (ready) {
                        const int decoded = DecodeJitterFrame(st, decode_stereo.data(), target_prebuf, 1500u, now_ms);
                        if (decoded == kAudioFrameSamples) {
                            frame_had_audio = true;
                            AddStereoWithGainRamp(mix_stereo.data(), decode_stereo.data(), kAudioFrameSamples, 2,
                                                  st.applied_volume, stream_vol);
                            st.applied_volume = stream_vol;
                        }
                    }
                }

                // 3. Mixa o retorno do teste de microfone local (se o usuário ligou "Testar Microfone" nas configurações)
                if (!mic_test_fifo_.empty()) {
                    frame_had_audio = true;
                    const float* frame = mic_test_fifo_.Front();
                    for (size_t i = 0; i < static_cast<size_t>(kAudioFrameSamples); ++i) {
                        mix_stereo[i * 2] += frame[i];
                        mix_stereo[i * 2 + 1] += frame[i];
                    }
                    mic_test_fifo_.Pop();
                }
            }

            // 4. Mixa os sons sintetizados de call/interface (tocam mesmo ensurdecido, para os avisos de Deafen/Undeafen/Leave sempre serem ouvidos!)
            const bool sfx_active = sfx_enabled && sfx_vol > 0.001f && sfx_.HasActiveVoices();
            if (sfx_active) {
                frame_had_audio = true;
                sfx_.MixInto(mix_stereo.data(), kAudioFrameSamples, sfx_vol);
            } else if (sfx_.HasActiveVoices()) {
                // Sons de call desligados ou volume zero: descarta o que estava na fila. Sem isso as vozes
                // nunca terminavam e o needs_render() deixava a saída WASAPI acordada para sempre fora da call.
                sfx_.Clear();
            }

            // 4b. Soundboard: o efeito que você mandou para a call, para você também ouvir
            if (sb_local_.HasActive() && sb_local_.MixStereo(mix_stereo.data(), kAudioFrameSamples)) {
                frame_had_audio = true;
            }

            // 5. Mixa a reprodução da mensagem de voz inline ativa do chat
            if (voice_note_playing_.load(std::memory_order_acquire)) {
                const RealtimeLock vlk(voice_play_mtx_);
                if (!voice_play_pcm_.empty() && voice_play_pos_ < voice_play_pcm_.size()) {
                    const size_t avail_n = std::min<size_t>(static_cast<size_t>(kAudioFrameSamples),
                                                            voice_play_pcm_.size() - voice_play_pos_);
                    for (size_t i = 0; i < avail_n; ++i) {
                        const float s = voice_play_pcm_[voice_play_pos_ + i];
                        mix_stereo[i * 2] += s;
                        mix_stereo[i * 2 + 1] += s;
                    }
                    voice_play_pos_ += avail_n;
                    frame_had_audio = true;
                    if (voice_play_pos_ >= voice_play_pcm_.size()) {
                        voice_play_pos_ = voice_play_pcm_.size();
                        voice_note_playing_.store(false, std::memory_order_release);
                    }
                } else {
                    voice_note_playing_.store(false, std::memory_order_release);
                }
            }

            if (call_active_.load() || mic_test_.load() || voice_note_playing_.load(std::memory_order_acquire) || frame_had_audio) {
                last_active_audio_ms = frame_now_ms;
            } else if ((frame_now_ms - last_active_audio_ms) >= 2000u) {
                // Fora de call e em silêncio por 2s -> libera o cliente de renderização WASAPI de forma limpa e volta ao standby com 0% de CPU!
                break;
            }

            const uint32_t write_ms = NowSteadyMs();
            if (wrote_any && (write_ms - last_write_ms) > health_.render_max_gap_ms.load(std::memory_order_relaxed)) {
                health_.render_max_gap_ms.store(write_ms - last_write_ms, std::memory_order_relaxed);
            }
            wrote_any = true;
            last_write_ms = write_ms;
            health_.render_frames.fetch_add(1, std::memory_order_relaxed);

            BYTE* out_buf = nullptr;
            if (FAILED(render_client->GetBuffer(kAudioFrameSamples, &out_buf))) {
                dev_failed = true;
                break;
            }
            if (frame_had_audio) {
                auto* dst = reinterpret_cast<float*>(out_buf);
                // Volume geral em rampa ao longo do quadro: arrastar o controle de saída estalava como o por pessoa
                const float g0 = (applied_master_vol < 0.0f) ? master_vol : applied_master_vol;
                const float g_step = (master_vol - g0) / static_cast<float>(kAudioFrameSamples);
                float g = g0;
                for (int i = 0; i < kAudioFrameSamples; ++i) {
                    g += g_step;
                    // Satura suave acima de 0,90 e encosta em 0,99 (sem o degrau que estalava nos picos)
                    dst[i * 2] = SoftClipSample(mix_stereo[i * 2] * g, 0.90f, 0.99f);
                    dst[i * 2 + 1] = SoftClipSample(mix_stereo[i * 2 + 1] * g, 0.90f, 0.99f);
                }
                applied_master_vol = master_vol;
                if (echo_ref_on_.load(std::memory_order_relaxed)) echo_ref_.Write(dst, kAudioFrameSamples);
                render_client->ReleaseBuffer(kAudioFrameSamples, 0);
            } else {
                applied_master_vol = master_vol; // em silêncio a mudança não se ouve: a próxima fala já sai no valor novo
                // Dica de quadro silencioso com zero CPU para o Windows Audio Engine (pula o loop float de 1920 amostras!)
                if (echo_ref_on_.load(std::memory_order_relaxed)) echo_ref_.Write(nullptr, kAudioFrameSamples);
                render_client->ReleaseBuffer(kAudioFrameSamples, AUDCLNT_BUFFERFLAGS_SILENT);
            }
        }

        realtime.reset();
        client->Stop();
        if (ren_event) CloseHandle(ren_event);
        if (dev_failed && running_.load()) std::this_thread::sleep_for(std::chrono::milliseconds(150));

        // Ao entrar em standby fora de call, libera os decoders Opus dos peers antigos, preservando as preferências de volume/mute do usuário
        if (!call_active_.load()) {
            const RealtimeLock plk(playback_mtx_);
            const uint32_t now_ms = NowSteadyMs();
            for (auto it = peer_streams_.begin(); it != peer_streams_.end(); ) {
                if (!it->second || (it->second->jitter_buf.empty() &&
                                    std::fabs(it->second->volume - 1.0f) < 0.001f &&
                                    !it->second->local_mute &&
                                    (now_ms - it->second->last_rx_ms) > 15000u)) {
                    it = peer_streams_.erase(it);
                } else {
                    ++it;
                }
            }
        }
    }

    if (hotplug_enum && hotplug_cb) {
        hotplug_enum->UnregisterEndpointNotificationCallback(hotplug_cb);
        hotplug_cb->Release();
        hotplug_cb = nullptr;
    }
    hotplug_enum.Reset();

    render_standby_.store(true, std::memory_order_release);
    CoUninitialize();
}

} // namespace velox
