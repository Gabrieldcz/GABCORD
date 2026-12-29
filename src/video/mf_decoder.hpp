#pragma once

#include "common/types.hpp"

#include <d3d11.h>
#include <dxgi.h>
#include <mfapi.h>
#include <mfidl.h>
#include <mftransform.h>

#include <cstdint>
#include <string>
#include <vector>

namespace velox {

struct DecodedNv12Frame {
    uint32_t width = 0;
    uint32_t height = 0;
    uint32_t y_stride = 0;
    uint32_t uv_stride = 0;
    std::vector<uint8_t> y_plane;
    std::vector<uint8_t> uv_plane;
    // Com SetSharedOutput, o quadro fica na placa de vídeo numa textura NV12 compartilhada (handle do Windows,
    // com trava de chave: 1 = quadro pronto para quem mostra, 0 = livre) e os planos acima ficam vazios.
    // gpu_gen muda quando o decodificador recria as texturas.
    void* gpu_shared = nullptr;
    uint32_t gpu_gen = 0;
};

class MfVideoDecoder {
public:
    MfVideoDecoder() = default;
    ~MfVideoDecoder();

    MfVideoDecoder(const MfVideoDecoder&) = delete;
    MfVideoDecoder& operator=(const MfVideoDecoder&) = delete;

    static bool IsCodecSupported(VideoCodec codec);

    // allow_dxva = false decodifica na CPU sem criar um dispositivo D3D11 só para isso (câmeras pequenas, vários ao mesmo tempo)
    bool Init(VideoCodec codec, uint32_t initial_width, uint32_t initial_height, bool allow_dxva = true);
    void Shutdown();

    // Recebe uma access unit Annex-B; retorna o(s) quadro(s) NV12 decodificado(s) se estiverem prontos.
    bool Decode(const uint8_t* annexb_data, size_t len, uint64_t pts_100ns,
                std::vector<DecodedNv12Frame>& out_frames);
    // Versão sem alocação por quadro: 'pool' é reaproveitado entre chamadas (os planos Y/UV mantêm a capacidade);
    // os quadros novos ficam em pool[0 .. out_count-1] e o resto do pool não é apagado.
    bool DecodeInto(const uint8_t* annexb_data, size_t len, uint64_t pts_100ns,
                    std::vector<DecodedNv12Frame>& pool, size_t& out_count);

    // Entrega os quadros do DXVA numa textura compartilhada em vez de copiar para a CPU. Se a placa recusar, segue
    // pela CPU sozinho (SharedOutputFailed)
    void SetSharedOutput(bool on);
    bool SharedOutputFailed() const { return shared_failed_; }
    // A placa do DXVA foi reiniciada (driver atualizado, travou e voltou): nada mais decodifica até abrir de novo.
    // Quem usa fecha e abre o decodificador (o anel de texturas compartilhadas é recriado, com geração nova)
    bool DeviceLost() const;
    // Testes: o próximo DecodeInto falha como se a placa tivesse sido reiniciada
    static void SimulateDeviceLostForTesting();

    VideoCodec Codec() const { return codec_; }
    bool IsHardwareAccelerated() const { return d3d_accel_; }
    const std::string& DecoderName() const { return decoder_name_; }
    const std::string& LastError() const { return last_error_; }

private:
    bool ConfigureOutputType();
    bool ExtractNv12Sample(IMFSample* sample, DecodedNv12Frame& out);
    bool CopyD3D11Nv12ToCpu(ID3D11Texture2D* tex, UINT subresource, DecodedNv12Frame& out);
    bool CopyD3D11Nv12ToShared(ID3D11Texture2D* tex, UINT subresource, DecodedNv12Frame& out);
    void ReleaseShared();

    bool mf_started_ = false;
    bool d3d_accel_ = false;
    bool output_provides_samples_ = false;

    VideoCodec codec_ = VideoCodec::H264;
    uint32_t coded_w_ = 0;
    uint32_t coded_h_ = 0;
    uint32_t display_w_ = 0;
    uint32_t display_h_ = 0;
    int32_t default_stride_ = 0;

    ID3D11Device* d3d_device_ = nullptr;
    ID3D11DeviceContext* d3d_ctx_ = nullptr;
    ID3D11Texture2D* staging_tex_ = nullptr;
    uint32_t staging_w_ = 0;
    uint32_t staging_h_ = 0;

    // Anel de texturas compartilhadas (o decodificador escreve numa enquanto a interface lê outra)
    struct SharedSlot {
        ID3D11Texture2D* tex = nullptr;
        IDXGIKeyedMutex* key = nullptr;
        HANDLE handle = nullptr;
    };
    static constexpr int kSharedSlots = 3;
    SharedSlot shared_[kSharedSlots];
    uint32_t shared_w_ = 0;
    uint32_t shared_h_ = 0;
    uint32_t shared_gen_ = 0;
    int shared_next_ = 0;
    bool shared_wanted_ = false;
    bool shared_failed_ = false;
    bool simulated_lost_ = false; // SimulateDeviceLostForTesting

    IMFDXGIDeviceManager* dxgi_mgr_ = nullptr;
    UINT dxgi_reset_token_ = 0;
    IMFTransform* mft_ = nullptr;
    IMFActivate* activate_ = nullptr; // ativação do MFT escolhido (ShutdownObject no Shutdown)
    IMFSample* sw_out_sample_ = nullptr; // amostra de saída reaproveitada no decodificador de CPU
    DWORD sw_out_bytes_ = 0;
    IMFSample* GetSoftwareOutputSample(DWORD need_bytes);

    std::string decoder_name_;
    std::string last_error_;
};

} // namespace velox
