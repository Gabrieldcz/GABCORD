#include "video/mf_encoder.hpp"
#include "video/driver_thread_rescue.hpp"

#include <strmif.h>
#include <codecapi.h>
#include <mferror.h>

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <thread>

namespace velox {

namespace {

// Define os GUIDs de CODECAPI direto a partir das macros STATIC_CODECAPI_* para garantir zero problema de linker no MinGW e no MSVC
const GUID kGuidAvLowLatencyMode = { STATIC_CODECAPI_AVLowLatencyMode };
const GUID kGuidAvEncRateControlMode = { STATIC_CODECAPI_AVEncCommonRateControlMode };
const GUID kGuidAvEncMeanBitRate = { STATIC_CODECAPI_AVEncCommonMeanBitRate };
const GUID kGuidAvEncForceKeyFrame = { STATIC_CODECAPI_AVEncVideoForceKeyFrame };
const GUID kGuidAvEncGopSize = { STATIC_CODECAPI_AVEncMPVGOPSize };
const GUID kGuidAvEncDefaultBPics = { STATIC_CODECAPI_AVEncMPVDefaultBPictureCount };
const GUID kGuidAvEncQualityVsSpeed = { STATIC_CODECAPI_AVEncCommonQualityVsSpeed };

std::string WideToUtf8Enc(const wchar_t* ws) {
    if (!ws || !*ws) return {};
    int len = WideCharToMultiByte(CP_UTF8, 0, ws, -1, nullptr, 0, nullptr, nullptr);
    if (len <= 1) return {};
    std::string out(static_cast<size_t>(len - 1), '\0');
    WideCharToMultiByte(CP_UTF8, 0, ws, -1, out.data(), len, nullptr, nullptr);
    return out;
}

bool SetCodecApiU32(ICodecAPI* api, const GUID& guid, UINT32 val) {
    if (!api) return false;
    VARIANT v{};
    VariantInit(&v);
    v.vt = VT_UI4;
    v.ulVal = val;
    return SUCCEEDED(api->SetValue(&guid, &v));
}

void SetCodecApiBool(ICodecAPI* api, const GUID& guid, bool val) {
    if (!api) return;
    VARIANT v{};
    VariantInit(&v);
    v.vt = VT_BOOL;
    v.boolVal = val ? VARIANT_TRUE : VARIANT_FALSE;
    api->SetValue(&guid, &v);
}

} // namespace

MfVideoEncoder::~MfVideoEncoder() {
    Shutdown();
    if (brief_timer_) CloseHandle(brief_timer_);
}

void MfVideoEncoder::WaitBrief() {
#ifndef CREATE_WAITABLE_TIMER_HIGH_RESOLUTION
#define CREATE_WAITABLE_TIMER_HIGH_RESOLUTION 0x00000002
#endif
    if (!brief_timer_tried_) {
        brief_timer_tried_ = true;
        brief_timer_ = CreateWaitableTimerExW(nullptr, nullptr, CREATE_WAITABLE_TIMER_HIGH_RESOLUTION, TIMER_ALL_ACCESS);
    }
    if (brief_timer_) {
        LARGE_INTEGER due{};
        due.QuadPart = -3000; // 0,3 ms (intervalos de 100 ns, relativo)
        if (SetWaitableTimer(brief_timer_, &due, 0, nullptr, nullptr, FALSE)) {
            WaitForSingleObject(brief_timer_, 5);
            return;
        }
    }
    // Windows antigo, sem timer de alta resolução: um Sleep(1) podia virar 15 ms e atrasar o quadro; cede a vez
    SwitchToThread();
}

bool MfVideoEncoder::IsHardwareEncoderAvailable(VideoCodec codec) {
    HRESULT co_hr = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    bool mf_ok = SUCCEEDED(MFStartup(MF_VERSION));
    bool found = false;
    if (mf_ok) {
        MFT_REGISTER_TYPE_INFO out_info = { MFMediaType_Video,
            (codec == VideoCodec::HEVC) ? MFVideoFormat_HEVC : MFVideoFormat_H264 };
        IMFActivate** acts = nullptr;
        UINT32 count = 0;
        if (SUCCEEDED(MFTEnumEx(MFT_CATEGORY_VIDEO_ENCODER,
                                MFT_ENUM_FLAG_HARDWARE | MFT_ENUM_FLAG_SORTANDFILTER,
                                nullptr, &out_info, &acts, &count))) {
            found = (count > 0);
            for (UINT32 i = 0; i < count; ++i) acts[i]->Release();
            CoTaskMemFree(acts);
        }
        MFShutdown();
    }
    if (co_hr == S_OK || co_hr == S_FALSE) CoUninitialize();
    return found;
}

bool MfVideoEncoder::Init(VideoCodec codec, uint32_t width, uint32_t height, uint32_t fps,
                          uint32_t bitrate_kbps, ID3D11Device* d3d_device, bool allow_hardware) {
    const DriverThreadRescue rescue; // abrir com a CPU cheia: ver driver_thread_rescue.hpp
    Shutdown();
    if (FAILED(MFStartup(MF_VERSION))) {
        last_error_ = "MFStartup falhou.";
        return false;
    }
    mf_started_ = true;

    codec_ = codec;
    width_ = width & ~1u;
    height_ = height & ~1u;
    fps_ = std::clamp(fps, 15u, 120u);
    bitrate_kbps_ = std::clamp(bitrate_kbps, 300u, 100000u); // a câmera usa bitrate baixo (480p ~0,5 Mbps)
    cached_param_sets_.clear();

    // 1. Tenta primeiro o MFT de encoder de hardware (NVENC / AMF / QuickSync)
    if (allow_hardware && TryActivateAndConfigure(true, codec_, d3d_device)) {
        return true;
    }
    // 2. Alternativa: MFT de encoder de software para o codec escolhido
    if (TryActivateAndConfigure(false, codec_, nullptr)) {
        return true;
    }
    // 3. Se o HEVC falhou por completo, cai para H.264 de hardware e depois de software
    if (codec_ == VideoCodec::HEVC) {
        codec_ = VideoCodec::H264;
        if (allow_hardware && TryActivateAndConfigure(true, VideoCodec::H264, d3d_device)) return true;
        if (TryActivateAndConfigure(false, VideoCodec::H264, nullptr)) return true;
    }

    Shutdown();
    return false;
}

bool MfVideoEncoder::TryActivateAndConfigure(bool hardware, VideoCodec codec, ID3D11Device* d3d_device) {
    MFT_REGISTER_TYPE_INFO out_info = {
        MFMediaType_Video,
        (codec == VideoCodec::HEVC) ? MFVideoFormat_HEVC : MFVideoFormat_H264
    };
    UINT32 enum_flags = hardware
        ? (MFT_ENUM_FLAG_HARDWARE | MFT_ENUM_FLAG_SORTANDFILTER)
        : (MFT_ENUM_FLAG_SYNCMFT | MFT_ENUM_FLAG_ASYNCMFT | MFT_ENUM_FLAG_SORTANDFILTER);

    IMFActivate** activates = nullptr;
    UINT32 count = 0;
    HRESULT hr = MFTEnumEx(MFT_CATEGORY_VIDEO_ENCODER, enum_flags, nullptr, &out_info, &activates, &count);
    if (FAILED(hr) || count == 0 || !activates) {
        last_error_ = hardware ? "Nenhum encoder MFT de hardware encontrado." : "Nenhum encoder MFT de software encontrado.";
        return false;
    }

    bool configured = false;
    for (UINT32 idx = 0; idx < count && !configured; ++idx) {
        IMFTransform* cand_mft = nullptr;
        hr = activates[idx]->ActivateObject(__uuidof(IMFTransform), reinterpret_cast<void**>(&cand_mft));
        if (FAILED(hr) || !cand_mft) continue;
        // Candidato recusado: solta o MFT e fecha o objeto ativado. Só o Release deixava a sessão de
        // hardware (NVENC/AMF/QSV, que têm limite de sessões por GPU) e a fila de eventos do MFT assíncrono vivas.
        auto discard_candidate = [&]() {
            cand_mft->Release();
            activates[idx]->ShutdownObject();
        };

        WCHAR* fname = nullptr;
        UINT32 flen = 0;
        std::string friendly = hardware ? "HW Encoder MFT" : "SW Encoder MFT";
        if (SUCCEEDED(activates[idx]->GetAllocatedString(MFT_FRIENDLY_NAME_Attribute, &fname, &flen)) && fname) {
            friendly = WideToUtf8Enc(fname);
            CoTaskMemFree(fname);
        }

        IMFAttributes* attrs = nullptr;
        bool async_mft = false;
        bool d3d11_aware = false;
        if (SUCCEEDED(cand_mft->GetAttributes(&attrs)) && attrs) {
            async_mft = (MFGetAttributeUINT32(attrs, MF_TRANSFORM_ASYNC, 0) != 0);
            if (async_mft) {
                attrs->SetUINT32(MF_TRANSFORM_ASYNC_UNLOCK, TRUE);
            }
            attrs->SetUINT32(MF_LOW_LATENCY, TRUE);
            d3d11_aware = (MFGetAttributeUINT32(attrs, MF_SA_D3D11_AWARE, 0) != 0);
            attrs->Release();
        }

        IMFMediaEventGenerator* ev_gen = nullptr;
        if (async_mft) {
            if (FAILED(cand_mft->QueryInterface(__uuidof(IMFMediaEventGenerator), reinterpret_cast<void**>(&ev_gen))) || !ev_gen) {
                discard_candidate();
                continue;
            }
        }

        IMFDXGIDeviceManager* mgr = nullptr;
        UINT reset_tok = 0;
        bool d3d_bound = false;
        if (d3d_device && d3d11_aware) {
            if (SUCCEEDED(MFCreateDXGIDeviceManager(&reset_tok, &mgr)) && mgr) {
                if (SUCCEEDED(mgr->ResetDevice(d3d_device, reset_tok))) {
                    if (SUCCEEDED(cand_mft->ProcessMessage(MFT_MESSAGE_SET_D3D_MANAGER, reinterpret_cast<ULONG_PTR>(mgr)))) {
                        d3d_bound = true;
                    }
                }
                if (!d3d_bound) {
                    mgr->Release();
                    mgr = nullptr;
                }
            }
        }

        // Configura o tipo de mídia de saída
        IMFMediaType* out_type = nullptr;
        if (FAILED(hr = MFCreateMediaType(&out_type)) || !out_type) {
            last_error_ = "Sem memória para configurar o encoder de vídeo.";
            if (mgr) mgr->Release();
            if (ev_gen) ev_gen->Release();
            discard_candidate();
            continue;
        }
        out_type->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Video);
        out_type->SetGUID(MF_MT_SUBTYPE, (codec == VideoCodec::HEVC) ? MFVideoFormat_HEVC : MFVideoFormat_H264);
        out_type->SetUINT32(MF_MT_AVG_BITRATE, bitrate_kbps_ * 1000);
        out_type->SetUINT32(MF_MT_INTERLACE_MODE, MFVideoInterlace_Progressive);
        MFSetAttributeSize(out_type, MF_MT_FRAME_SIZE, width_, height_);
        MFSetAttributeRatio(out_type, MF_MT_FRAME_RATE, fps_, 1);
        MFSetAttributeRatio(out_type, MF_MT_PIXEL_ASPECT_RATIO, 1, 1);
        if (codec == VideoCodec::H264) {
            out_type->SetUINT32(MF_MT_MPEG2_PROFILE, eAVEncH264VProfile_High);
        }

        hr = cand_mft->SetOutputType(0, out_type, 0);
        if (FAILED(hr) && codec == VideoCodec::H264) {
            // Tenta de novo com o perfil Main (suporte a mais níveis em alguns encoders)
            out_type->SetUINT32(MF_MT_MPEG2_PROFILE, eAVEncH264VProfile_Main);
            hr = cand_mft->SetOutputType(0, out_type, 0);
        }
        if (FAILED(hr)) {
            // Tenta de novo sem perfil explícito
            out_type->DeleteItem(MF_MT_MPEG2_PROFILE);
            hr = cand_mft->SetOutputType(0, out_type, 0);
        }
        out_type->Release();

        if (FAILED(hr)) {
            char errb[160];
            std::snprintf(errb, sizeof(errb), "%s rejeitou SetOutputType %ux%u@%u (hr=0x%08lX)",
                          friendly.c_str(), width_, height_, fps_, (unsigned long)hr);
            last_error_ = errb;
            if (mgr) mgr->Release();
            if (ev_gen) ev_gen->Release();
            discard_candidate();
            continue;
        }

        // Configura o tipo de mídia de entrada (NV12)
        IMFMediaType* in_type = nullptr;
        if (FAILED(hr = MFCreateMediaType(&in_type)) || !in_type) {
            last_error_ = "Sem memória para configurar o encoder de vídeo.";
            if (mgr) mgr->Release();
            if (ev_gen) ev_gen->Release();
            discard_candidate();
            continue;
        }
        in_type->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Video);
        in_type->SetGUID(MF_MT_SUBTYPE, MFVideoFormat_NV12);
        in_type->SetUINT32(MF_MT_INTERLACE_MODE, MFVideoInterlace_Progressive);
        MFSetAttributeSize(in_type, MF_MT_FRAME_SIZE, width_, height_);
        MFSetAttributeRatio(in_type, MF_MT_FRAME_RATE, fps_, 1);
        MFSetAttributeRatio(in_type, MF_MT_PIXEL_ASPECT_RATIO, 1, 1);

        hr = cand_mft->SetInputType(0, in_type, 0);
        in_type->Release();
        if (FAILED(hr)) {
            char errb[160];
            std::snprintf(errb, sizeof(errb), "%s rejeitou SetInputType NV12 (hr=0x%08lX)",
                          friendly.c_str(), (unsigned long)hr);
            last_error_ = errb;
            if (mgr) mgr->Release();
            if (ev_gen) ev_gen->Release();
            discard_candidate();
            continue;
        }

        // Ajusta as configurações de streaming de latência ultrabaixa via ICodecAPI (mantém a interface para SetBitrate e ForceKeyFrame ao vivo)
        ICodecAPI* capi = nullptr;
        if (SUCCEEDED(cand_mft->QueryInterface(IID_ICodecAPI, reinterpret_cast<void**>(&capi))) && capi) {
            SetCodecApiBool(capi, kGuidAvLowLatencyMode, true);
            SetCodecApiU32(capi, kGuidAvEncRateControlMode, eAVEncCommonRateControlMode_CBR);
            SetCodecApiU32(capi, kGuidAvEncMeanBitRate, bitrate_kbps_ * 1000);
            SetCodecApiU32(capi, kGuidAvEncGopSize, fps_ * 2); // Keyframe a cada 2 segundos
            SetCodecApiU32(capi, kGuidAvEncDefaultBPics, 0);   // Zero B-frames = zero atraso de reordenação
            SetCodecApiU32(capi, kGuidAvEncQualityVsSpeed, 33); // Preset rápido de baixa latência
        }

        MFT_OUTPUT_STREAM_INFO osi{};
        bool provides_samples = false;
        if (SUCCEEDED(cand_mft->GetOutputStreamInfo(0, &osi))) {
            provides_samples = ((osi.dwFlags & MFT_OUTPUT_STREAM_PROVIDES_SAMPLES) != 0) ||
                               ((osi.dwFlags & MFT_OUTPUT_STREAM_CAN_PROVIDE_SAMPLES) != 0);
        }

        cand_mft->ProcessMessage(MFT_MESSAGE_NOTIFY_BEGIN_STREAMING, 0);
        cand_mft->ProcessMessage(MFT_MESSAGE_NOTIFY_START_OF_STREAM, 0);

        mft_ = cand_mft;
        activate_ = activates[idx];
        activate_->AddRef();
        codec_api_ = capi;
        event_gen_ = ev_gen;
        dxgi_mgr_ = mgr;
        dxgi_reset_token_ = reset_tok;
        is_async_ = async_mft;
        is_hardware_ = hardware;
        uses_d3d11_input_ = d3d_bound;
        output_provides_samples_ = provides_samples;
        pending_need_input_ = 0;
        in_flight_ = 0;
        encoder_name_ = friendly + (hardware ? " (HW)" : " (SW)");
        configured = true;
    }

    for (UINT32 i = 0; i < count; ++i) activates[i]->Release();
    CoTaskMemFree(activates);
    return configured;
}

// Espera o encoder assíncrono terminar o que já está na GPU antes de soltar o MFT. O MFT da NVIDIA avisa
// "quadro pronto" por uma thread do sistema (RTWorkQ) que usa o encoder sem segurar referência: soltar com
// aviso pendente fazia essa thread travar uma seção crítica já destruída e derrubava o app inteiro.
// O DRAIN sozinho não basta: ele cancela os avisos e responde na hora, mas um aviso já despachado roda mesmo
// assim, depois do Release. Por isso cada quadro entregue sai primeiro pelo caminho normal.
void MfVideoEncoder::FinishAsyncWork() {
    std::vector<EncodedVideoFrame> descartados;
    const auto espera = [&](bool drain, int ms) {
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(ms);
        while ((drain || in_flight_ > 0) && std::chrono::steady_clock::now() < deadline) {
            IMFMediaEvent* ev = nullptr;
            const HRESULT hr = event_gen_->GetEvent(MF_EVENT_FLAG_NO_WAIT, &ev);
            if (FAILED(hr) || !ev) {
                if (hr != MF_E_NO_EVENTS_AVAILABLE) return; // MFT já encerrado ou GPU removida
                std::this_thread::sleep_for(std::chrono::milliseconds(1));
                continue;
            }
            MediaEventType met = MEUnknown;
            ev->GetType(&met);
            ev->Release();
            if (met == METransformHaveOutput) {
                if (in_flight_ > 0) --in_flight_;
                DrainAvailableOutputs(descartados);
            }
            if (met == METransformDrainComplete) return;
        }
    };
    espera(false, 1000);
    const bool sobrou = in_flight_ > 0; // GPU afogada: o DRAIN abaixo vai cancelar avisos
    mft_->ProcessMessage(MFT_MESSAGE_NOTIFY_END_OF_STREAM, 0);
    if (SUCCEEDED(mft_->ProcessMessage(MFT_MESSAGE_COMMAND_DRAIN, 0))) espera(true, 500);
    if (sobrou) std::this_thread::sleep_for(std::chrono::milliseconds(100)); // tempo para o aviso já despachado acabar
}

void MfVideoEncoder::Shutdown() {
    if (codec_api_) {
        codec_api_->Release();
        codec_api_ = nullptr;
    }
    if (mft_) {
        if (is_async_ && event_gen_) {
            FinishAsyncWork();
        } else {
            mft_->ProcessMessage(MFT_MESSAGE_NOTIFY_END_OF_STREAM, 0);
            mft_->ProcessMessage(MFT_MESSAGE_COMMAND_FLUSH, 0);
        }
        mft_->ProcessMessage(MFT_MESSAGE_NOTIFY_END_STREAMING, 0);
        mft_->Release();
        mft_ = nullptr;
    }
    if (event_gen_) {
        event_gen_->Release();
        event_gen_ = nullptr;
    }
    if (activate_) {
        // Fecha o MFT de verdade: sem isso o MFT assíncrono de hardware (que segura referências a si mesmo
        // pela fila de eventos) e a sessão do encoder da GPU ficavam vivos a cada transmissão encerrada
        activate_->ShutdownObject();
        activate_->Release();
        activate_ = nullptr;
    }
    if (dxgi_mgr_) {
        dxgi_mgr_->Release();
        dxgi_mgr_ = nullptr;
    }
    // Antes do MFShutdown: a amostra é do Media Foundation e não pode sobreviver a ele
    if (out_sample_) {
        out_sample_->Release();
        out_sample_ = nullptr;
    }
    out_sample_bytes_ = 0;
    if (mf_started_) {
        MFShutdown();
        mf_started_ = false;
    }
    is_async_ = false;
    is_hardware_ = false;
    uses_d3d11_input_ = false;
    pending_need_input_ = 0;
    in_flight_ = 0;
    cached_param_sets_.clear();
}

IMFSample* MfVideoEncoder::GetOutputSample(DWORD need_bytes) {
    if (out_sample_ && out_sample_bytes_ >= need_bytes) {
        // Limpa os atributos do quadro anterior (senão o CleanPoint de um quadro-chave ficaria grudado)
        out_sample_->DeleteAllItems();
        IMFMediaBuffer* b = nullptr;
        if (SUCCEEDED(out_sample_->GetBufferByIndex(0, &b)) && b) {
            b->SetCurrentLength(0);
            b->Release();
        }
        return out_sample_;
    }
    if (out_sample_) {
        out_sample_->Release();
        out_sample_ = nullptr;
    }
    out_sample_bytes_ = 0;
    IMFSample* smp = nullptr;
    if (FAILED(MFCreateSample(&smp)) || !smp) return nullptr;
    IMFMediaBuffer* obuf = nullptr;
    if (FAILED(MFCreateMemoryBuffer(need_bytes, &obuf)) || !obuf) {
        smp->Release();
        return nullptr;
    }
    smp->AddBuffer(obuf);
    obuf->Release();
    out_sample_ = smp;
    out_sample_bytes_ = need_bytes;
    return out_sample_;
}

void MfVideoEncoder::PumpAsyncEvents(uint32_t max_wait_ms, bool wait_for_need_input,
                                     std::vector<EncodedVideoFrame>& out_frames) {
    if (!is_async_ || !event_gen_) return;
    auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(max_wait_ms);

    while (true) {
        IMFMediaEvent* ev = nullptr;
        HRESULT hr = event_gen_->GetEvent(MF_EVENT_FLAG_NO_WAIT, &ev);
        if (SUCCEEDED(hr) && ev) {
            MediaEventType met = MEUnknown;
            ev->GetType(&met);
            ev->Release();

            if (met == METransformNeedInput) {
                pending_need_input_++;
            } else if (met == METransformHaveOutput) {
                if (in_flight_ > 0) --in_flight_;
                DrainAvailableOutputs(out_frames);
            }
            continue;
        }

        // Esperando a saída do quadro que acabou de entrar, ou espaço para o próximo
        if (wait_for_need_input ? pending_need_input_ > 0 : in_flight_ <= 0) {
            break;
        }
        if (std::chrono::steady_clock::now() >= deadline) {
            break;
        }
        WaitBrief();
    }
}

bool MfVideoEncoder::EncodeD3D11Texture(ID3D11Texture2D* nv12_tex, uint64_t pts_100ns, uint64_t duration_100ns,
                                        bool force_keyframe, std::vector<EncodedVideoFrame>& out_frames) {
    out_frames.clear();
    if (!mft_ || !nv12_tex || !uses_d3d11_input_) return false;

    IMFMediaBuffer* buf = nullptr;
    HRESULT hr = MFCreateDXGISurfaceBuffer(__uuidof(ID3D11Texture2D), nv12_tex, 0, FALSE, &buf);
    if (FAILED(hr) || !buf) return false;

    IMF2DBuffer* buf2d = nullptr;
    if (SUCCEEDED(buf->QueryInterface(__uuidof(IMF2DBuffer), reinterpret_cast<void**>(&buf2d))) && buf2d) {
        DWORD len2d = 0;
        if (SUCCEEDED(buf2d->GetContiguousLength(&len2d))) {
            buf->SetCurrentLength(len2d);
        }
        buf2d->Release();
    }

    IMFSample* sample = nullptr;
    hr = MFCreateSample(&sample);
    if (FAILED(hr) || !sample) {
        buf->Release();
        return false;
    }
    sample->AddBuffer(buf);
    buf->Release();
    sample->SetSampleTime(static_cast<LONGLONG>(pts_100ns));
    sample->SetSampleDuration(static_cast<LONGLONG>(duration_100ns));

    bool ok = SubmitSample(sample, force_keyframe, out_frames);
    sample->Release();
    return ok;
}

bool MfVideoEncoder::EncodeCpuNv12(const uint8_t* nv12_data, uint32_t stride, uint64_t pts_100ns,
                                   uint64_t duration_100ns, bool force_keyframe,
                                   std::vector<EncodedVideoFrame>& out_frames) {
    out_frames.clear();
    if (!mft_ || !nv12_data) return false;

    const uint32_t total_rows = height_ * 3 / 2;
    const DWORD byte_len = width_ * total_rows;
    IMFMediaBuffer* buf = nullptr;
    if (FAILED(MFCreateMemoryBuffer(byte_len, &buf)) || !buf) return false;

    BYTE* dst = nullptr;
    if (SUCCEEDED(buf->Lock(&dst, nullptr, nullptr)) && dst) {
        for (uint32_t r = 0; r < total_rows; ++r) {
            std::memcpy(dst + r * width_, nv12_data + r * stride, width_);
        }
        buf->Unlock();
        buf->SetCurrentLength(byte_len);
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
    sample->SetSampleDuration(static_cast<LONGLONG>(duration_100ns));

    bool ok = SubmitSample(sample, force_keyframe, out_frames);
    sample->Release();
    return ok;
}

bool MfVideoEncoder::SetBitrate(uint32_t bitrate_kbps) {
    if (!mft_ || !codec_api_) return false;
    const uint32_t clamped = std::clamp(bitrate_kbps, 300u, 100000u);
    if (clamped == bitrate_kbps_) return true;
    if (SetCodecApiU32(codec_api_, kGuidAvEncMeanBitRate, clamped * 1000u)) {
        bitrate_kbps_ = clamped;
        return true;
    }
    return false;
}

bool MfVideoEncoder::SubmitSample(IMFSample* sample, bool force_keyframe,
                                  std::vector<EncodedVideoFrame>& out_frames) {
    auto apply_force_kf = [&]() {
        if (!force_keyframe) return;
        sample->SetUINT32(MFSampleExtension_CleanPoint, 1);
        if (codec_api_) {
            SetCodecApiU32(codec_api_, kGuidAvEncForceKeyFrame, 1);
        }
    };

    if (is_async_) {
        PumpAsyncEvents(50, true, out_frames);
        if (pending_need_input_ <= 0) {
            // O encoder ainda está ocupado com o quadro anterior; retorna false para quem chamou preservar o force_keyframe
            return false;
        }
        apply_force_kf();
        HRESULT hr = mft_->ProcessInput(0, sample, 0);
        pending_need_input_--;
        if (FAILED(hr)) {
            char errb[96];
            std::snprintf(errb, sizeof(errb), "Async ProcessInput falhou (0x%08lX)", (unsigned long)hr);
            last_error_ = errb;
            return false;
        }
        ++in_flight_;
        // Espera a saída deste quadro, até um terço do tempo de um quadro. Sem esperar ele só saía junto com o seguinte:
        // 16 ms de atraso a mais a 60 fps, e até 280 ms num quadro-chave com a tela parada (por isso ele espera mais)
        PumpAsyncEvents(force_keyframe ? 60u : std::max(4u, 333u / fps_), false, out_frames);
        return true;
    } else {
        apply_force_kf();
        HRESULT hr = mft_->ProcessInput(0, sample, 0);
        if (hr == MF_E_NOTACCEPTING) {
            DrainAvailableOutputs(out_frames);
            apply_force_kf();
            hr = mft_->ProcessInput(0, sample, 0);
        }
        if (FAILED(hr)) {
            char errb[96];
            std::snprintf(errb, sizeof(errb), "Sync ProcessInput falhou (0x%08lX)", (unsigned long)hr);
            last_error_ = errb;
            return false;
        }
        DrainAvailableOutputs(out_frames);
        return true;
    }
}

bool MfVideoEncoder::DrainAvailableOutputs(std::vector<EncodedVideoFrame>& out_frames) {
    int stream_changes = 0;
    while (true) {
        MFT_OUTPUT_DATA_BUFFER odb{};
        odb.dwStreamID = 0;

        IMFSample* alloc_sample = nullptr;
        if (!output_provides_samples_) {
            // Encoder de software: a mesma amostra de 1 MB serve para todos os quadros
            // (antes eram duas alocações de 1 MB por quadro, uma delas só para ouvir "precisa de mais entrada")
            MFT_OUTPUT_STREAM_INFO osi{};
            mft_->GetOutputStreamInfo(0, &osi);
            alloc_sample = GetOutputSample(std::max<DWORD>(osi.cbSize, 1024 * 1024));
            odb.pSample = alloc_sample;
        }

        DWORD status = 0;
        HRESULT hr = mft_->ProcessOutput(0, 1, &odb, &status);
        if (odb.pEvents) odb.pEvents->Release();

        if (hr == MF_E_TRANSFORM_NEED_MORE_INPUT) {
            break;
        }
        if (hr == MF_E_TRANSFORM_STREAM_CHANGE) {
            // Renegocia o tipo de saída; se o MFT recusar (ou pedir troca sem parar), desiste desta drenagem
            // em vez de girar para sempre dentro do encode, travando a thread da transmissão
            IMFMediaType* nt = nullptr;
            bool renegotiated = false;
            if (SUCCEEDED(mft_->GetOutputAvailableType(0, 0, &nt)) && nt) {
                renegotiated = SUCCEEDED(mft_->SetOutputType(0, nt, 0));
                nt->Release();
            }
            if (!renegotiated || ++stream_changes > 3) {
                last_error_ = "Encoder pediu troca de formato de saída e não aceitou o novo tipo.";
                break;
            }
            continue;
        }
        if (FAILED(hr)) {
            break;
        }

        if (odb.pSample) {
            ProcessEncodedSample(odb.pSample, out_frames);
            if (odb.pSample != alloc_sample) odb.pSample->Release(); // a amostra reaproveitada continua nossa
        }
        if (is_async_) {
            // No MFT assíncrono, cada METransformHaveOutput corresponde a exatamente uma chamada de ProcessOutput!
            break;
        }
    }
    return true;
}

void MfVideoEncoder::ProcessEncodedSample(IMFSample* sample, std::vector<EncodedVideoFrame>& out_frames) {
    IMFMediaBuffer* contiguous = nullptr;
    if (FAILED(sample->ConvertToContiguousBuffer(&contiguous)) || !contiguous) return;

    BYTE* data = nullptr;
    DWORD cur_len = 0;
    if (SUCCEEDED(contiguous->Lock(&data, nullptr, &cur_len)) && data && cur_len > 0) {
        EncodedVideoFrame frame;
        frame.data.assign(data, data + cur_len);
        frame.keyframe = (MFGetAttributeUINT32(sample, MFSampleExtension_CleanPoint, 0) != 0);
        LONGLONG pts = 0;
        if (SUCCEEDED(sample->GetSampleTime(&pts)) && pts >= 0) {
            frame.pts_100ns = static_cast<uint64_t>(pts);
        }
        contiguous->Unlock();

        InspectAndFixBitstream(frame);
        out_frames.push_back(std::move(frame));
    }
    contiguous->Release();
}

void MfVideoEncoder::InspectAndFixBitstream(EncodedVideoFrame& frame) {
    // Scanner de NALU Annex-B de passada única e sem alocação (elimina as alocações de vector por quadro)
    const uint8_t* data = frame.data.data();
    const size_t len = frame.data.size();
    bool has_param_set = false;
    bool has_idr = false;
    std::vector<uint8_t> extracted_params;

    auto find_next_sc = [&](size_t from, size_t& out_sc, size_t& out_nh) -> bool {
        size_t i = from;
        while (i + 3 < len) {
            if (data[i] == 0 && data[i + 1] == 0) {
                if (data[i + 2] == 1) {
                    out_sc = i;
                    out_nh = i + 3;
                    return true;
                }
                if (i + 4 < len && data[i + 2] == 0 && data[i + 3] == 1) {
                    out_sc = i;
                    out_nh = i + 4;
                    return true;
                }
            }
            ++i;
        }
        return false;
    };

    size_t cur_sc = 0, cur_nh = 0;
    if (find_next_sc(0, cur_sc, cur_nh)) {
        for (;;) {
            size_t next_sc = 0, next_nh = 0;
            const bool has_next = find_next_sc(cur_nh, next_sc, next_nh);
            const size_t end_pos = has_next ? next_sc : len;
            if (cur_nh < end_pos) {
                const uint8_t nal_type = (codec_ == VideoCodec::H264)
                    ? static_cast<uint8_t>(data[cur_nh] & 0x1Fu)
                    : static_cast<uint8_t>((data[cur_nh] >> 1) & 0x3Fu);
                if (codec_ == VideoCodec::H264) {
                    if (nal_type == 7 || nal_type == 8) { // SPS ou PPS
                        has_param_set = true;
                        extracted_params.insert(extracted_params.end(), data + cur_sc, data + end_pos);
                    } else if (nal_type == 5) { // IDR
                        has_idr = true;
                    }
                } else {
                    if (nal_type == 32 || nal_type == 33 || nal_type == 34) { // VPS/SPS/PPS
                        has_param_set = true;
                        extracted_params.insert(extracted_params.end(), data + cur_sc, data + end_pos);
                    } else if (nal_type == 19 || nal_type == 20 || nal_type == 21) { // IDR / CRA
                        has_idr = true;
                    }
                }
            }
            if (!has_next) break;
            cur_sc = next_sc;
            cur_nh = next_nh;
        }
    }

    if (has_param_set && !extracted_params.empty()) {
        cached_param_sets_ = std::move(extracted_params);
    }
    if (has_idr) {
        frame.keyframe = true;
    }
    // Garante que todo keyframe comece com VPS/SPS/PPS para novos espectadores decodificarem na hora
    if (frame.keyframe && !has_param_set && !cached_param_sets_.empty()) {
        std::vector<uint8_t> combined;
        combined.reserve(cached_param_sets_.size() + frame.data.size());
        combined.insert(combined.end(), cached_param_sets_.begin(), cached_param_sets_.end());
        combined.insert(combined.end(), frame.data.begin(), frame.data.end());
        frame.data = std::move(combined);
    }
}

} // namespace velox
