#pragma once

#include "common/types.hpp"

#include <d3d11.h>
#include <mfapi.h>
#include <mfidl.h>
#include <mftransform.h>

#include <cstdint>
#include <string>
#include <vector>

struct ICodecAPI;

namespace velox {

struct EncodedVideoFrame {
    std::vector<uint8_t> data; // Bitstream Annex-B (com VPS/SPS/PPS garantidos nos keyframes)
    bool keyframe = false;
    uint64_t pts_100ns = 0;
};

class MfVideoEncoder {
public:
    MfVideoEncoder() = default;
    ~MfVideoEncoder();

    MfVideoEncoder(const MfVideoEncoder&) = delete;
    MfVideoEncoder& operator=(const MfVideoEncoder&) = delete;

    static bool IsHardwareEncoderAvailable(VideoCodec codec);

    // d3d_device é opcional (ativa a entrada NV12 na GPU sem cópia quando o MFT de hardware suporta)
    // allow_hardware = false vai direto para o encoder de software (usado nos testes do caminho de CPU)
    bool Init(VideoCodec codec, uint32_t width, uint32_t height, uint32_t fps,
              uint32_t bitrate_kbps, ID3D11Device* d3d_device, bool allow_hardware = true);
    void Shutdown();

    // Codifica uma textura NV12 da GPU (sem cópia se o encoder aceita superfícies D3D11).
    // Retorna true se a chamada deu certo (out_frames pode receber 0, 1 ou mais quadros).
    bool EncodeD3D11Texture(ID3D11Texture2D* nv12_tex, uint64_t pts_100ns, uint64_t duration_100ns,
                            bool force_keyframe, std::vector<EncodedVideoFrame>& out_frames);

    // Alternativa de entrada por buffer NV12 na CPU (usada quando o encoder não aceita superfícies D3D11)
    bool EncodeCpuNv12(const uint8_t* nv12_data, uint32_t stride, uint64_t pts_100ns, uint64_t duration_100ns,
                       bool force_keyframe, std::vector<EncodedVideoFrame>& out_frames);

    // Atualização de bitrate ao vivo sem reiniciar via ICodecAPI (para o controle adaptativo de congestionamento e do Relay TLS 443)
    bool SetBitrate(uint32_t bitrate_kbps);
    uint32_t BitrateKbps() const { return bitrate_kbps_; }

    bool UsesD3D11Input() const { return uses_d3d11_input_; }
    bool IsHardware() const { return is_hardware_; }
    VideoCodec ActiveCodec() const { return codec_; }
    const std::string& EncoderName() const { return encoder_name_; }
    const std::string& LastError() const { return last_error_; }

private:
    bool TryActivateAndConfigure(bool hardware, VideoCodec codec, ID3D11Device* d3d_device);
    bool SubmitSample(IMFSample* sample, bool force_keyframe, std::vector<EncodedVideoFrame>& out_frames);
    bool DrainAvailableOutputs(std::vector<EncodedVideoFrame>& out_frames);
    void ProcessEncodedSample(IMFSample* sample, std::vector<EncodedVideoFrame>& out_frames);
    void FinishAsyncWork();
    void PumpAsyncEvents(uint32_t max_wait_ms, bool wait_for_need_input, std::vector<EncodedVideoFrame>& out_frames);
    void InspectAndFixBitstream(EncodedVideoFrame& frame);
    IMFSample* GetOutputSample(DWORD need_bytes);

    bool mf_started_ = false;
    bool is_async_ = false;
    bool is_hardware_ = false;
    bool uses_d3d11_input_ = false;
    bool output_provides_samples_ = false;

    VideoCodec codec_ = VideoCodec::H264;
    uint32_t width_ = 0;
    uint32_t height_ = 0;
    uint32_t fps_ = 60;
    uint32_t bitrate_kbps_ = 8000;

    IMFTransform* mft_ = nullptr;
    IMFActivate* activate_ = nullptr; // ativação do MFT escolhido: o ShutdownObject fecha a sessão do NVENC/AMF/QSV
    ICodecAPI* codec_api_ = nullptr;
    IMFMediaEventGenerator* event_gen_ = nullptr;
    IMFDXGIDeviceManager* dxgi_mgr_ = nullptr;
    UINT dxgi_reset_token_ = 0;
    int pending_need_input_ = 0;
    // Espera curta de verdade (~0,3 ms) entre uma olhada e outra nos avisos do encoder assíncrono. O sleep_for de
    // menos de 1 ms deste compilador volta na hora: a thread da transmissão girava sem parar até o quadro sair
    HANDLE brief_timer_ = nullptr;
    bool brief_timer_tried_ = false;
    void WaitBrief();
    int in_flight_ = 0; // quadros entregues ao MFT assíncrono que ainda não viraram METransformHaveOutput
    IMFSample* out_sample_ = nullptr; // amostra de saída reaproveitada nos encoders que não alocam a própria
    DWORD out_sample_bytes_ = 0;

    std::vector<uint8_t> cached_param_sets_; // SPS+PPS (H.264) ou VPS+SPS+PPS (HEVC)
    std::string encoder_name_;
    std::string last_error_;
};

} // namespace velox
