#include "video/mf_decoder.hpp"
#include "video/driver_thread_rescue.hpp"
#include "common/realtime_thread.hpp"

#include <strmif.h>
#include <codecapi.h>
#include <mferror.h>

#include <algorithm>
#include <atomic>
#include <cstdio>
#include <cstring>

namespace velox {

namespace {

const GUID kGuidDecLowLatencyMode = { STATIC_CODECAPI_AVLowLatencyMode };
std::atomic<uint32_t> g_shared_gen{0}; // única entre decodificadores: quem mostra sabe quando refazer o cache
std::atomic<int> g_dec_simulated_lost{0};  // SimulateDeviceLostForTesting

std::string WideToUtf8Dec(const wchar_t* ws) {
    if (!ws || !*ws) return {};
    int len = WideCharToMultiByte(CP_UTF8, 0, ws, -1, nullptr, 0, nullptr, nullptr);
    if (len <= 1) return {};
    std::string out(static_cast<size_t>(len - 1), '\0');
    WideCharToMultiByte(CP_UTF8, 0, ws, -1, out.data(), len, nullptr, nullptr);
    return out;
}

} // namespace

MfVideoDecoder::~MfVideoDecoder() {
    Shutdown();
}

bool MfVideoDecoder::IsCodecSupported(VideoCodec codec) {
    HRESULT co_hr = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    bool mf_ok = SUCCEEDED(MFStartup(MF_VERSION));
    bool found = false;
    if (mf_ok) {
        MFT_REGISTER_TYPE_INFO in_info = { MFMediaType_Video,
            (codec == VideoCodec::HEVC) ? MFVideoFormat_HEVC : MFVideoFormat_H264 };
        IMFActivate** acts = nullptr;
        UINT32 count = 0;
        if (SUCCEEDED(MFTEnumEx(MFT_CATEGORY_VIDEO_DECODER,
                                MFT_ENUM_FLAG_SYNCMFT | MFT_ENUM_FLAG_ASYNCMFT | MFT_ENUM_FLAG_HARDWARE | MFT_ENUM_FLAG_SORTANDFILTER,
                                &in_info, nullptr, &acts, &count))) {
            found = (count > 0);
            for (UINT32 i = 0; i < count; ++i) acts[i]->Release();
            CoTaskMemFree(acts);
        }
        MFShutdown();
    }
    if (co_hr == S_OK || co_hr == S_FALSE) CoUninitialize();
    return found;
}

// Sobe a prioridade da thread atual até o fim do escopo (não desce a de quem já está acima)
class ThreadPriorityScope {
public:
    explicit ThreadPriorityScope(int wanted) : old_(GetThreadPriority(GetCurrentThread())) {
        raised_ = old_ != THREAD_PRIORITY_ERROR_RETURN && old_ < wanted && SetThreadPriority(GetCurrentThread(), wanted);
    }
    ~ThreadPriorityScope() { if (raised_) SetThreadPriority(GetCurrentThread(), old_); }
    ThreadPriorityScope(const ThreadPriorityScope&) = delete;
    ThreadPriorityScope& operator=(const ThreadPriorityScope&) = delete;

private:
    int old_;
    bool raised_ = false;
};

bool MfVideoDecoder::Init(VideoCodec codec, uint32_t initial_width, uint32_t initial_height, bool allow_dxva) {
    // Quem decodifica roda abaixo do normal para não tirar quadros do jogo. Com todos os núcleos ocupados, porém, cada
    // etapa da abertura ficava esperando a vez, e a imagem chegava a demorar 6 s para aparecer. Abrir é
    // raro e curto: só aqui a thread passa na frente
    const ThreadPriorityScope opening(THREAD_PRIORITY_ABOVE_NORMAL);
    // E o D3D do DXVA cria as threads do driver em prioridade ociosa, que a abertura espera: ver driver_thread_rescue.hpp
    const DriverThreadRescue rescue;
    Shutdown();
    if (FAILED(MFStartup(MF_VERSION))) {
        last_error_ = "MFStartup falhou no decoder.";
        return false;
    }
    mf_started_ = true;
    codec_ = codec;
    coded_w_ = display_w_ = (initial_width >= 16) ? initial_width : 1920;
    coded_h_ = display_h_ = (initial_height >= 16) ? initial_height : 1080;

    // Cria um dispositivo D3D11 dedicado para a decodificação acelerada por hardware via DXVA
    D3D_FEATURE_LEVEL levels[] = { D3D_FEATURE_LEVEL_11_1, D3D_FEATURE_LEVEL_11_0 };
    D3D_FEATURE_LEVEL chosen{};
    if (allow_dxva && SUCCEEDED(D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr,
                                    D3D11_CREATE_DEVICE_VIDEO_SUPPORT | D3D11_CREATE_DEVICE_BGRA_SUPPORT,
                                    levels, 2, D3D11_SDK_VERSION, &d3d_device_, &chosen, &d3d_ctx_))) {
        ID3D10Multithread* mt = nullptr;
        if (SUCCEEDED(d3d_device_->QueryInterface(__uuidof(ID3D10Multithread), reinterpret_cast<void**>(&mt))) && mt) {
            mt->SetMultithreadProtected(TRUE);
            mt->Release();
        }
        if (SUCCEEDED(MFCreateDXGIDeviceManager(&dxgi_reset_token_, &dxgi_mgr_)) && dxgi_mgr_) {
            dxgi_mgr_->ResetDevice(d3d_device_, dxgi_reset_token_);
        }
    }

    MFT_REGISTER_TYPE_INFO in_info = {
        MFMediaType_Video,
        (codec_ == VideoCodec::HEVC) ? MFVideoFormat_HEVC : MFVideoFormat_H264
    };
    IMFActivate** activates = nullptr;
    UINT32 count = 0;
    HRESULT hr = MFTEnumEx(MFT_CATEGORY_VIDEO_DECODER,
                           MFT_ENUM_FLAG_SYNCMFT | MFT_ENUM_FLAG_ASYNCMFT | MFT_ENUM_FLAG_HARDWARE | MFT_ENUM_FLAG_SORTANDFILTER,
                           &in_info, nullptr, &activates, &count);
    if (FAILED(hr) || count == 0 || !activates) {
        last_error_ = (codec_ == VideoCodec::HEVC)
            ? "Decoder HEVC nao encontrado (instale a Extensao de Video HEVC do Windows ou use H.264)."
            : "Decoder H.264 do Windows nao encontrado.";
        Shutdown();
        return false;
    }

    bool ok = false;
    for (UINT32 i = 0; i < count && !ok; ++i) {
        // Esta classe usa o MFT no modo síncrono (ProcessInput/ProcessOutput direto). Os decodificadores de
        // hardware assíncronos (ex.: Intel Quick Sync, que o SORTANDFILTER põe primeiro) só aceitam entrada
        // depois do evento METransformNeedInput: aqui recusariam todo quadro e a imagem nunca apareceria.
        // O decodificador síncrono da Microsoft continua usando a GPU pelo DXVA.
        UINT32 mft_flags = 0;
        if (SUCCEEDED(activates[i]->GetUINT32(MF_TRANSFORM_FLAGS_Attribute, &mft_flags)) &&
            (mft_flags & MFT_ENUM_FLAG_ASYNCMFT) != 0) {
            continue;
        }
        IMFTransform* cand = nullptr;
        if (FAILED(activates[i]->ActivateObject(__uuidof(IMFTransform), reinterpret_cast<void**>(&cand))) || !cand) {
            continue;
        }

        WCHAR* fname = nullptr;
        UINT32 flen = 0;
        std::string friendly = "MF Video Decoder";
        if (SUCCEEDED(activates[i]->GetAllocatedString(MFT_FRIENDLY_NAME_Attribute, &fname, &flen)) && fname) {
            friendly = WideToUtf8Dec(fname);
            CoTaskMemFree(fname);
        }

        IMFAttributes* attrs = nullptr;
        bool d3d11_aware = false;
        bool async_mft = false;
        if (SUCCEEDED(cand->GetAttributes(&attrs)) && attrs) {
            async_mft = (MFGetAttributeUINT32(attrs, MF_TRANSFORM_ASYNC, 0) != 0);
            attrs->SetUINT32(MF_LOW_LATENCY, TRUE);
            d3d11_aware = (MFGetAttributeUINT32(attrs, MF_SA_D3D11_AWARE, 0) != 0);
            attrs->Release();
        }
        if (async_mft) { // registrado sem a flag, mas assíncrono de fato: mesmo motivo acima
            cand->Release();
            activates[i]->ShutdownObject();
            continue;
        }

        // Ativa a baixa latência sem buffer via ICodecAPI
        ICodecAPI* capi = nullptr;
        if (SUCCEEDED(cand->QueryInterface(IID_ICodecAPI, reinterpret_cast<void**>(&capi))) && capi) {
            VARIANT v{};
            VariantInit(&v);
            v.vt = VT_BOOL;
            v.boolVal = VARIANT_TRUE;
            capi->SetValue(&kGuidDecLowLatencyMode, &v);
            capi->Release();
        }

        bool bound_dxva = false;
        if (d3d11_aware && dxgi_mgr_) {
            if (SUCCEEDED(cand->ProcessMessage(MFT_MESSAGE_SET_D3D_MANAGER, reinterpret_cast<ULONG_PTR>(dxgi_mgr_)))) {
                bound_dxva = true;
            }
        }

        IMFMediaType* in_type = nullptr;
        if (FAILED(MFCreateMediaType(&in_type)) || !in_type) {
            last_error_ = "Sem memória para configurar o decodificador de vídeo.";
            cand->Release();
            activates[i]->ShutdownObject();
            continue;
        }
        in_type->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Video);
        in_type->SetGUID(MF_MT_SUBTYPE, (codec_ == VideoCodec::HEVC) ? MFVideoFormat_HEVC : MFVideoFormat_H264);
        in_type->SetUINT32(MF_MT_INTERLACE_MODE, MFVideoInterlace_Progressive);
        MFSetAttributeSize(in_type, MF_MT_FRAME_SIZE, display_w_, display_h_);

        hr = cand->SetInputType(0, in_type, 0);
        in_type->Release();
        if (FAILED(hr)) {
            cand->Release();
            activates[i]->ShutdownObject(); // fecha o candidato recusado de verdade, não só o ponteiro
            continue;
        }

        mft_ = cand;
        d3d_accel_ = bound_dxva;
        decoder_name_ = friendly + (bound_dxva ? " (DXVA HW)" : " (SW)");

        if (!ConfigureOutputType()) {
            mft_->Release();
            mft_ = nullptr;
            activates[i]->ShutdownObject();
            continue;
        }

        {
            // Aqui o decoder da Microsoft fixa a thread em cada núcleo, um por um, para conhecer a CPU. Com um jogo em
            // prioridade alta ocupando qualquer um deles, a thread ficava esperando a vez naquele núcleo: a
            // primeira transmissão levava de 5 a 18 s para aparecer. O passo gasta ~1 ms de CPU.
            const BriefPriorityBoost boost;
            mft_->ProcessMessage(MFT_MESSAGE_NOTIFY_BEGIN_STREAMING, 0);
        }
        mft_->ProcessMessage(MFT_MESSAGE_NOTIFY_START_OF_STREAM, 0);
        activate_ = activates[i];
        activate_->AddRef();
        ok = true;
    }

    for (UINT32 i = 0; i < count; ++i) activates[i]->Release();
    CoTaskMemFree(activates);

    if (!ok) {
        if (last_error_.empty()) last_error_ = "Falha ao configurar MFT decoder.";
        Shutdown();
        return false;
    }
    return true;
}

bool MfVideoDecoder::ConfigureOutputType() {
    if (!mft_) return false;
    for (DWORD idx = 0; ; ++idx) {
        IMFMediaType* out_type = nullptr;
        HRESULT hr = mft_->GetOutputAvailableType(0, idx, &out_type);
        if (FAILED(hr) || !out_type) break;

        GUID sub{};
        if (SUCCEEDED(out_type->GetGUID(MF_MT_SUBTYPE, &sub)) && sub == MFVideoFormat_NV12) {
            hr = mft_->SetOutputType(0, out_type, 0);
            if (SUCCEEDED(hr)) {
                UINT32 w = 0, h = 0;
                if (SUCCEEDED(MFGetAttributeSize(out_type, MF_MT_FRAME_SIZE, &w, &h)) && w > 0 && h > 0) {
                    coded_w_ = w;
                    coded_h_ = h;
                    display_w_ = w;
                    display_h_ = h;
                }
                MFVideoArea area{};
                UINT32 blob_sz = 0;
                if (SUCCEEDED(out_type->GetBlob(MF_MT_MINIMUM_DISPLAY_APERTURE,
                                                reinterpret_cast<UINT8*>(&area), sizeof(area), &blob_sz)) &&
                    blob_sz == sizeof(area) && area.Area.cx > 0 && area.Area.cy > 0) {
                    display_w_ = static_cast<uint32_t>(area.Area.cx);
                    display_h_ = static_cast<uint32_t>(area.Area.cy);
                }
                UINT32 stride_u32 = 0;
                if (SUCCEEDED(out_type->GetUINT32(MF_MT_DEFAULT_STRIDE, &stride_u32))) {
                    default_stride_ = static_cast<int32_t>(stride_u32);
                } else {
                    default_stride_ = static_cast<int32_t>(coded_w_);
                }
                out_type->Release();

                MFT_OUTPUT_STREAM_INFO osi{};
                if (SUCCEEDED(mft_->GetOutputStreamInfo(0, &osi))) {
                    output_provides_samples_ = ((osi.dwFlags & MFT_OUTPUT_STREAM_PROVIDES_SAMPLES) != 0) ||
                                               ((osi.dwFlags & MFT_OUTPUT_STREAM_CAN_PROVIDE_SAMPLES) != 0);
                }
                return true;
            }
        }
        out_type->Release();
    }
    return false;
}

void MfVideoDecoder::Shutdown() {
    if (mft_) {
        mft_->ProcessMessage(MFT_MESSAGE_COMMAND_FLUSH, 0);
        mft_->Release();
        mft_ = nullptr;
    }
    if (activate_) {
        // Libera o MFT e os recursos dele (superfícies DXVA, threads) na hora, não quando o COM resolver
        activate_->ShutdownObject();
        activate_->Release();
        activate_ = nullptr;
    }
    if (staging_tex_) { staging_tex_->Release(); staging_tex_ = nullptr; }
    staging_w_ = staging_h_ = 0;
    ReleaseShared();
    simulated_lost_ = false;
    if (sw_out_sample_) { sw_out_sample_->Release(); sw_out_sample_ = nullptr; }
    sw_out_bytes_ = 0;
    if (dxgi_mgr_) { dxgi_mgr_->Release(); dxgi_mgr_ = nullptr; }
    if (d3d_ctx_) { d3d_ctx_->Release(); d3d_ctx_ = nullptr; }
    if (d3d_device_) { d3d_device_->Release(); d3d_device_ = nullptr; }
    if (mf_started_) {
        MFShutdown();
        mf_started_ = false;
    }
    d3d_accel_ = false;
}

bool MfVideoDecoder::Decode(const uint8_t* annexb_data, size_t len, uint64_t pts_100ns,
                            std::vector<DecodedNv12Frame>& out_frames) {
    size_t n = 0;
    const bool ok = DecodeInto(annexb_data, len, pts_100ns, out_frames, n);
    out_frames.resize(n);
    return ok;
}

IMFSample* MfVideoDecoder::GetSoftwareOutputSample(DWORD need_bytes) {
    if (sw_out_sample_ && sw_out_bytes_ >= need_bytes) {
        IMFMediaBuffer* b = nullptr;
        if (SUCCEEDED(sw_out_sample_->GetBufferByIndex(0, &b)) && b) {
            b->SetCurrentLength(0);
            b->Release();
        }
        return sw_out_sample_;
    }
    if (sw_out_sample_) { sw_out_sample_->Release(); sw_out_sample_ = nullptr; }
    sw_out_bytes_ = 0;
    IMFSample* s = nullptr;
    if (FAILED(MFCreateSample(&s)) || !s) return nullptr;
    IMFMediaBuffer* obuf = nullptr;
    if (FAILED(MFCreateMemoryBuffer(need_bytes, &obuf)) || !obuf) {
        s->Release();
        return nullptr;
    }
    s->AddBuffer(obuf);
    obuf->Release();
    sw_out_sample_ = s;
    sw_out_bytes_ = need_bytes;
    return sw_out_sample_;
}

void MfVideoDecoder::SimulateDeviceLostForTesting() { g_dec_simulated_lost.fetch_add(1); }

bool MfVideoDecoder::DeviceLost() const {
    if (simulated_lost_) return true;
    return d3d_device_ && d3d_device_->GetDeviceRemovedReason() != S_OK;
}

bool MfVideoDecoder::DecodeInto(const uint8_t* annexb_data, size_t len, uint64_t pts_100ns,
                                std::vector<DecodedNv12Frame>& out_frames, size_t& out_count) {
    out_count = 0;
    // Teste: a partir daqui este decodificador fica "sem placa", como de verdade, até ser fechado e aberto de novo
    if (g_dec_simulated_lost.load() > 0 && g_dec_simulated_lost.fetch_sub(1) > 0) simulated_lost_ = true;
    if (simulated_lost_) return false;
    if (!mft_ || !annexb_data || len == 0) return false;
    auto next_slot = [&]() -> DecodedNv12Frame& {
        if (out_count >= out_frames.size()) out_frames.emplace_back();
        return out_frames[out_count];
    };

    IMFMediaBuffer* buf = nullptr;
    if (FAILED(MFCreateMemoryBuffer(static_cast<DWORD>(len), &buf)) || !buf) return false;
    BYTE* dst = nullptr;
    if (SUCCEEDED(buf->Lock(&dst, nullptr, nullptr)) && dst) {
        std::memcpy(dst, annexb_data, len);
        buf->Unlock();
        buf->SetCurrentLength(static_cast<DWORD>(len));
    } else {
        buf->Release();
        return false;
    }

    IMFSample* sample = nullptr;
    if (FAILED(MFCreateSample(&sample)) || !sample) {
        buf->Release();
        return false;
    }
    sample->AddBuffer(buf);
    buf->Release();
    sample->SetSampleTime(static_cast<LONGLONG>(pts_100ns));

    // Esvazia todos os quadros decodificados já prontos
    auto drain_outputs = [&]() {
        while (true) {
            MFT_OUTPUT_DATA_BUFFER odb{};
            odb.dwStreamID = 0;
            IMFSample* alloc_sample = nullptr;

            if (!output_provides_samples_) {
                // Decodificador de CPU: a mesma amostra de saída serve para todos os quadros (antes ~3 MB novos por quadro)
                MFT_OUTPUT_STREAM_INFO osi{};
                mft_->GetOutputStreamInfo(0, &osi);
                DWORD need_bytes = std::max<DWORD>(osi.cbSize, coded_w_ * coded_h_ * 3 / 2 + 4096);
                alloc_sample = GetSoftwareOutputSample(need_bytes);
                odb.pSample = alloc_sample;
            }

            DWORD status = 0;
            const HRESULT ohr = mft_->ProcessOutput(0, 1, &odb, &status);
            if (odb.pEvents) odb.pEvents->Release();

            if (ohr == MF_E_TRANSFORM_STREAM_CHANGE) {
                if (!ConfigureOutputType()) break;
                continue;
            }
            if (ohr == MF_E_TRANSFORM_NEED_MORE_INPUT || FAILED(ohr)) {
                break;
            }

            if (odb.pSample) {
                if (ExtractNv12Sample(odb.pSample, next_slot())) ++out_count;
                if (odb.pSample != alloc_sample) odb.pSample->Release(); // a amostra reaproveitada continua nossa
            }
        }
    };

    HRESULT hr = mft_->ProcessInput(0, sample, 0);
    if (hr == MF_E_NOTACCEPTING) {
        // Esvazia primeiro e depois tenta de novo. Antes o esvaziamento ia sem amostra de saída, o que o
        // decodificador de CPU recusa: o quadro novo era perdido e a imagem quebrava até o próximo quadro-chave.
        drain_outputs();
        hr = mft_->ProcessInput(0, sample, 0);
    }
    sample->Release();
    if (FAILED(hr)) {
        return false;
    }

    drain_outputs();
    return true;
}

void MfVideoDecoder::SetSharedOutput(bool on) {
    if (on == shared_wanted_) return;
    shared_wanted_ = on;
    if (!on) ReleaseShared();
}

void MfVideoDecoder::ReleaseShared() {
    for (auto& sl : shared_) {
        if (sl.key) { sl.key->Release(); sl.key = nullptr; }
        if (sl.tex) { sl.tex->Release(); sl.tex = nullptr; }
        sl.handle = nullptr;
    }
    shared_w_ = shared_h_ = 0;
    shared_next_ = 0;
}

// O quadro decodificado vai para uma textura compartilhada com a interface: nada passa pela CPU (antes eram ~3 MB
// lidos da placa e mais ~3 MB devolvidos a ela a cada quadro, com a thread parada esperando a leitura)
bool MfVideoDecoder::CopyD3D11Nv12ToShared(ID3D11Texture2D* tex, UINT subresource, DecodedNv12Frame& out) {
    if (!d3d_device_ || !d3d_ctx_ || !tex) return false;
    D3D11_TEXTURE2D_DESC td{};
    tex->GetDesc(&td);
    if (td.Format != DXGI_FORMAT_NV12) return false;
    const uint32_t w = std::min(display_w_, td.Width) & ~1u; // NV12 copia em pares de pixels
    const uint32_t h = std::min(display_h_, td.Height) & ~1u;
    if (w < 16 || h < 16) return false;

    if (!shared_[0].tex || shared_w_ != w || shared_h_ != h) {
        ReleaseShared();
        D3D11_TEXTURE2D_DESC sd{};
        sd.Width = w;
        sd.Height = h;
        sd.MipLevels = 1;
        sd.ArraySize = 1;
        sd.Format = DXGI_FORMAT_NV12;
        sd.SampleDesc.Count = 1;
        sd.Usage = D3D11_USAGE_DEFAULT;
        sd.BindFlags = D3D11_BIND_SHADER_RESOURCE;
        sd.MiscFlags = D3D11_RESOURCE_MISC_SHARED_KEYEDMUTEX;
        for (auto& sl : shared_) {
            IDXGIResource* res = nullptr;
            const bool ok = SUCCEEDED(d3d_device_->CreateTexture2D(&sd, nullptr, &sl.tex)) && sl.tex &&
                            SUCCEEDED(sl.tex->QueryInterface(__uuidof(IDXGIKeyedMutex), reinterpret_cast<void**>(&sl.key))) && sl.key &&
                            SUCCEEDED(sl.tex->QueryInterface(__uuidof(IDXGIResource), reinterpret_cast<void**>(&res))) && res &&
                            SUCCEEDED(res->GetSharedHandle(&sl.handle)) && sl.handle;
            if (res) res->Release();
            if (!ok) {
                ReleaseShared();
                shared_failed_ = true; // placa sem textura NV12 compartilhada: segue pela CPU
                return false;
            }
        }
        shared_w_ = w;
        shared_h_ = h;
        shared_gen_ = g_shared_gen.fetch_add(1, std::memory_order_relaxed) + 1;
    }

    // Uma textura livre (0) ou com um quadro que ninguém pegou (1); a que está sendo lida agora fica para depois
    for (int k = 0; k < kSharedSlots; ++k) {
        const int i = (shared_next_ + k) % kSharedSlots;
        SharedSlot& sl = shared_[i];
        if (sl.key->AcquireSync(0, 0) != S_OK && sl.key->AcquireSync(1, 0) != S_OK) continue;
        const D3D11_BOX box{0, 0, 0, w, h, 1};
        d3d_ctx_->CopySubresourceRegion(sl.tex, 0, 0, 0, 0, tex, subresource, &box);
        sl.key->ReleaseSync(1);
        shared_next_ = (i + 1) % kSharedSlots;
        out.width = w;
        out.height = h;
        out.y_stride = 0;
        out.uv_stride = 0;
        if (out.y_plane.capacity() != 0) std::vector<uint8_t>().swap(out.y_plane);
        if (out.uv_plane.capacity() != 0) std::vector<uint8_t>().swap(out.uv_plane);
        out.gpu_shared = sl.handle;
        out.gpu_gen = shared_gen_;
        return true;
    }
    return false;
}

bool MfVideoDecoder::CopyD3D11Nv12ToCpu(ID3D11Texture2D* tex, UINT subresource, DecodedNv12Frame& out) {
    if (!d3d_device_ || !d3d_ctx_ || !tex) return false;
    D3D11_TEXTURE2D_DESC td{};
    tex->GetDesc(&td);

    if (!staging_tex_ || staging_w_ != td.Width || staging_h_ != td.Height) {
        if (staging_tex_) { staging_tex_->Release(); staging_tex_ = nullptr; }
        D3D11_TEXTURE2D_DESC sd{};
        sd.Width = td.Width;
        sd.Height = td.Height;
        sd.MipLevels = 1;
        sd.ArraySize = 1;
        sd.Format = DXGI_FORMAT_NV12;
        sd.SampleDesc.Count = 1;
        sd.Usage = D3D11_USAGE_STAGING;
        sd.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
        if (FAILED(d3d_device_->CreateTexture2D(&sd, nullptr, &staging_tex_)) || !staging_tex_) {
            return false;
        }
        staging_w_ = td.Width;
        staging_h_ = td.Height;
    }

    d3d_ctx_->CopySubresourceRegion(staging_tex_, 0, 0, 0, 0, tex, subresource, nullptr);

    D3D11_MAPPED_SUBRESOURCE map{};
    if (FAILED(d3d_ctx_->Map(staging_tex_, 0, D3D11_MAP_READ, 0, &map))) return false;

    const uint32_t w = std::min(display_w_, td.Width);
    const uint32_t h = std::min(display_h_, td.Height);
    const uint32_t uv_h = (h + 1) / 2;
    const uint32_t uv_w_bytes = ((w + 1) / 2) * 2;

    out.width = w;
    out.height = h;
    out.y_stride = w;
    out.uv_stride = uv_w_bytes;
    out.y_plane.resize(static_cast<size_t>(w) * h);
    out.uv_plane.resize(static_cast<size_t>(uv_w_bytes) * uv_h);

    const auto* base = static_cast<const uint8_t*>(map.pData);
    if (map.RowPitch == w) {
        std::memcpy(out.y_plane.data(), base, static_cast<size_t>(w) * h);
    } else {
        for (uint32_t r = 0; r < h; ++r) {
            std::memcpy(out.y_plane.data() + static_cast<size_t>(r) * w, base + static_cast<size_t>(r) * map.RowPitch, w);
        }
    }
    const auto* uv_base = base + static_cast<size_t>(td.Height) * map.RowPitch;
    if (map.RowPitch == uv_w_bytes) {
        std::memcpy(out.uv_plane.data(), uv_base, static_cast<size_t>(uv_w_bytes) * uv_h);
    } else {
        for (uint32_t r = 0; r < uv_h; ++r) {
            std::memcpy(out.uv_plane.data() + static_cast<size_t>(r) * uv_w_bytes,
                        uv_base + static_cast<size_t>(r) * map.RowPitch, uv_w_bytes);
        }
    }

    d3d_ctx_->Unmap(staging_tex_, 0);
    return true;
}

bool MfVideoDecoder::ExtractNv12Sample(IMFSample* sample, DecodedNv12Frame& out) {
    out.gpu_shared = nullptr; // o pool é reaproveitado: só o caminho compartilhado põe de volta
    IMFMediaBuffer* buf = nullptr;
    if (FAILED(sample->GetBufferByIndex(0, &buf)) || !buf) return false;

    // 1. Caminho de textura na GPU via DXVA (o mais rápido)
    IMFDXGIBuffer* dxgi_buf = nullptr;
    if (SUCCEEDED(buf->QueryInterface(__uuidof(IMFDXGIBuffer), reinterpret_cast<void**>(&dxgi_buf))) && dxgi_buf) {
        ID3D11Texture2D* tex = nullptr;
        UINT sub = 0;
        bool ok = false;
        if (SUCCEEDED(dxgi_buf->GetResource(__uuidof(ID3D11Texture2D), reinterpret_cast<void**>(&tex))) && tex) {
            dxgi_buf->GetSubresourceIndex(&sub);
            ok = (shared_wanted_ && !shared_failed_ && CopyD3D11Nv12ToShared(tex, sub, out)) ||
                 CopyD3D11Nv12ToCpu(tex, sub, out);
            tex->Release();
        }
        dxgi_buf->Release();
        buf->Release();
        return ok;
    }

    // 2. Caminho de CPU via IMF2DBuffer
    IMF2DBuffer* buf2d = nullptr;
    if (SUCCEEDED(buf->QueryInterface(__uuidof(IMF2DBuffer), reinterpret_cast<void**>(&buf2d))) && buf2d) {
        BYTE* scan0 = nullptr;
        LONG pitch = 0;
        if (SUCCEEDED(buf2d->Lock2D(&scan0, &pitch)) && scan0 && pitch > 0) {
            const uint32_t w = display_w_;
            const uint32_t h = display_h_;
            const uint32_t uv_h = (h + 1) / 2;
            const uint32_t uv_w_bytes = ((w + 1) / 2) * 2;
            out.width = w;
            out.height = h;
            out.y_stride = w;
            out.uv_stride = uv_w_bytes;
            out.y_plane.resize(static_cast<size_t>(w) * h);
            out.uv_plane.resize(static_cast<size_t>(uv_w_bytes) * uv_h);

            for (uint32_t r = 0; r < h; ++r) {
                std::memcpy(out.y_plane.data() + static_cast<size_t>(r) * w, scan0 + static_cast<size_t>(r) * pitch, w);
            }
            const BYTE* uv_base = scan0 + static_cast<size_t>(coded_h_) * pitch;
            for (uint32_t r = 0; r < uv_h; ++r) {
                std::memcpy(out.uv_plane.data() + static_cast<size_t>(r) * uv_w_bytes,
                            uv_base + static_cast<size_t>(r) * pitch, uv_w_bytes);
            }
            buf2d->Unlock2D();
            buf2d->Release();
            buf->Release();
            return true;
        }
        buf2d->Release();
    }

    // 3. Alternativa com IMFMediaBuffer plano
    BYTE* ptr = nullptr;
    DWORD cur_len = 0;
    bool ok = false;
    if (SUCCEEDED(buf->Lock(&ptr, nullptr, &cur_len)) && ptr) {
        const uint32_t stride = (default_stride_ > 0) ? static_cast<uint32_t>(default_stride_) : coded_w_;
        const size_t min_needed = static_cast<size_t>(stride) * coded_h_ +
                                  static_cast<size_t>(stride) * ((display_h_ + 1) / 2);
        if (cur_len >= min_needed) {
            const uint32_t w = display_w_;
            const uint32_t h = display_h_;
            const uint32_t uv_h = (h + 1) / 2;
            const uint32_t uv_w_bytes = ((w + 1) / 2) * 2;
            out.width = w;
            out.height = h;
            out.y_stride = w;
            out.uv_stride = uv_w_bytes;
            out.y_plane.resize(static_cast<size_t>(w) * h);
            out.uv_plane.resize(static_cast<size_t>(uv_w_bytes) * uv_h);

            for (uint32_t r = 0; r < h; ++r) {
                std::memcpy(out.y_plane.data() + static_cast<size_t>(r) * w, ptr + static_cast<size_t>(r) * stride, w);
            }
            const BYTE* uv_base = ptr + static_cast<size_t>(coded_h_) * stride;
            for (uint32_t r = 0; r < uv_h; ++r) {
                std::memcpy(out.uv_plane.data() + static_cast<size_t>(r) * uv_w_bytes,
                            uv_base + static_cast<size_t>(r) * stride, uv_w_bytes);
            }
            ok = true;
        }
        buf->Unlock();
    }
    buf->Release();
    return ok;
}

} // namespace velox
