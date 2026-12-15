#pragma once

#include <cstdint>
#include <string>
#include <vector>

struct IMFSourceReader;
struct IMFMediaSource;

namespace velox {

struct CameraDeviceInfo {
    std::string id;   // link simbólico do dispositivo (continua o mesmo entre execuções)
    std::string name; // nome amigável mostrado nas configurações
};

// Preset de resolução da câmera: 0 = 480p, 1 = 720p (padrão), 2 = 1080p
void CameraPresetSize(int preset, uint32_t& out_w, uint32_t& out_h);
const char* CameraPresetLabel(int preset);
// Bitrate modesto para a câmera (~1,2 Mbps em 720p30)
uint32_t CameraBitrateKbps(uint32_t width, uint32_t height, uint32_t fps);

// Bitrate conforme o tamanho em que a câmera é vista. Com várias câmeras, ou com uma tela sendo transmitida, cada uma
// vira um cartão pequeno na grade e a imagem cheia é jogada fora na redução. Medido a 720p: a 60% do bitrate o cartão
// (690 px) ainda fica com 43 dB, mais que os 42 dB do bitrate cheio em tela inteira.
uint32_t CameraKbpsForGrid(uint32_t full_kbps, int cameras_in_call, bool screen_shared);

class CameraReaderCallback;

// Captura de câmera pelo Media Foundation (IMFSourceReader assíncrono).
// Aceita qualquer formato do dispositivo (YUY2, MJPG, NV12, RGB...) e entrega NV12 compacto na CPU:
// o processamento de vídeo do próprio source reader decodifica o MJPG, converte a cor e reduz o tamanho.
class CameraCapture {
public:
    enum class ReadResult { Frame, NoFrame, Error };

    CameraCapture() = default;
    ~CameraCapture();

    CameraCapture(const CameraCapture&) = delete;
    CameraCapture& operator=(const CameraCapture&) = delete;

    // Lista as câmeras (webcam USB, câmera virtual, placa de captura...). Precisa de COM na thread.
    static std::vector<CameraDeviceInfo> EnumerateDevices();

    // Abre o dispositivo (id vazio ou não encontrado = primeira câmera). Nunca aumenta além do tamanho nativo.
    bool Open(const std::string& device_id, uint32_t want_w, uint32_t want_h, uint32_t want_fps);
    void Close();
    bool IsOpen() const { return reader_ != nullptr; }

    // Espera o próximo quadro por até timeout_ms. out_nv12 sai compacto (stride = Width()).
    ReadResult ReadFrame(std::vector<uint8_t>& out_nv12, int64_t& out_ts_100ns, uint32_t timeout_ms);

    // Como ReadFrame, mas um erro não desiste na hora: reabre por até 6 s. Logo depois de fechar, ou quando outro
    // programa acabou de largar a câmera, o driver abre e recusa o primeiro quadro; cabo USB com mau contato idem.
    ReadResult ReadFrameOrReopen(std::vector<uint8_t>& out_nv12, int64_t& out_ts_100ns, uint32_t timeout_ms);

    uint32_t Width() const { return width_; }
    uint32_t Height() const { return height_; }
    uint32_t Fps() const { return fps_; }
    const std::string& DeviceName() const { return device_name_; }
    const std::string& InputFormat() const { return input_format_; }
    const std::string& LastError() const { return last_error_; }

private:
    bool ReadCurrentOutputType();
    bool RequestNextSample();

    bool mf_started_ = false;
    IMFMediaSource* source_ = nullptr;
    IMFSourceReader* reader_ = nullptr;
    CameraReaderCallback* callback_ = nullptr;
    bool read_pending_ = false;

    uint32_t width_ = 0;
    uint32_t height_ = 0;
    uint32_t fps_ = 30;
    uint32_t stride_ = 0;
    std::string device_name_;
    std::string input_format_;
    std::string last_error_;

    std::string open_id_; // pedido do último Open, para reabrir igual
    uint32_t open_w_ = 0, open_h_ = 0, open_fps_ = 0;
    uint32_t failing_since_ms_ = 0;
    std::string failing_name_; // câmera que falhou: só ela pode ser reaberta
};

} // namespace velox
