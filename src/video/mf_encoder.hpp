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
    std::vector<uint8_t> data; // Annex-B bitstream (with VPS/SPS/PPS guaranteed on keyframes)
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

    // d3d_device is optional (enables zero-copy GPU NV12 input when supported by the HW MFT)
    bool Init(VideoCodec codec, uint32_t width, uint32_t height, uint32_t fps,
              uint32_t bitrate_kbps, ID3D11Device* d3d_device);
    void Shutdown();

    // Encodes an NV12 GPU texture (zero-copy if encoder accepts D3D11 surfaces).
    // Returns true if call succeeded (out_frames may receive 0, 1, or more frames).
    bool EncodeD3D11Texture(ID3D11Texture2D* nv12_tex, uint64_t pts_100ns, uint64_t duration_100ns,
                            bool force_keyframe, std::vector<EncodedVideoFrame>& out_frames);

    // Fallback CPU NV12 buffer input (used when encoder doesn't accept D3D11 surfaces)
    bool EncodeCpuNv12(const uint8_t* nv12_data, uint32_t stride, uint64_t pts_100ns, uint64_t duration_100ns,
                       bool force_keyframe, std::vector<EncodedVideoFrame>& out_frames);

    // Live zero-restart bitrate update via ICodecAPI (for adaptive congestion & Relay TLS 443 control)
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
    void PumpAsyncEvents(uint32_t max_wait_ms, bool wait_for_need_input, std::vector<EncodedVideoFrame>& out_frames);
    void InspectAndFixBitstream(EncodedVideoFrame& frame);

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
    ICodecAPI* codec_api_ = nullptr;
    IMFMediaEventGenerator* event_gen_ = nullptr;
    IMFDXGIDeviceManager* dxgi_mgr_ = nullptr;
    UINT dxgi_reset_token_ = 0;
    int pending_need_input_ = 0;

    std::vector<uint8_t> cached_param_sets_; // SPS+PPS (H.264) or VPS+SPS+PPS (HEVC)
    std::string encoder_name_;
    std::string last_error_;
};

} // namespace velox
