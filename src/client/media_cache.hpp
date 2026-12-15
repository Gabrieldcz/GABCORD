#pragma once

#include <windows.h>
#include <d3d11.h>

#include <cstddef>
#include <cstdint>
#include <deque>
#include <string>
#include <unordered_map>
#include <vector>

namespace velox {

constexpr size_t kMaxProfileGifBytes = 2600u * 1024u;        // ~2.5 MiB no máximo de GIF animado bruto
constexpr size_t kMaxProfileStaticFileBytes = 12u * 1024u * 1024u; // 12 MiB no máximo de imagem de origem antes de redimensionar
constexpr uint32_t kMaxGifAnimationFrames = 120;

struct DecodedMediaFrame {
    uint32_t width = 0;
    uint32_t height = 0;
    uint32_t delay_ms = 100;
    std::vector<uint8_t> rgba;
};

struct DecodedMedia {
    uint32_t width = 0;
    uint32_t height = 0;
    bool is_animated = false;
    std::vector<DecodedMediaFrame> frames;
};

struct MediaCropRect {
    float u0 = 0.0f; // [0..1] normalizado, esquerda
    float v0 = 0.0f; // [0..1] normalizado, topo
    float u1 = 1.0f; // [0..1] normalizado, direita
    float v1 = 1.0f; // [0..1] normalizado, base
};

struct CropSourceImage {
    uint32_t source_width = 0;
    uint32_t source_height = 0;
    uint32_t preview_width = 0;
    uint32_t preview_height = 0;
    bool is_animated_gif = false;
    std::vector<uint8_t> preview_rgba; // Reduzida para no máximo 1280px na maior dimensão, para o pan/zoom da prévia ficar suave na GPU
};

// Helpers puros (testáveis sem D3D11 nem ImGui)
std::string ComputeMediaHashHex(const uint8_t* data, size_t len);
std::string MediaBase64Encode(const uint8_t* data, size_t len);
bool MediaBase64Decode(const std::string& b64, std::vector<uint8_t>& out);
bool IsGifBytes(const uint8_t* data, size_t len);

// Seletores de arquivo nativos do Windows (todos usam OFN_NOCHANGEDIR para preservar o diretório de trabalho)
bool OpenImageFileDialog(HWND owner, std::string& out_utf8_path);
bool OpenAnyFilesDialog(HWND owner, std::vector<std::string>& out_utf8_paths);
bool SaveFileAsDialog(HWND owner, const std::string& default_filename, std::string& out_utf8_path);
// Extrai o print da área de transferência (CF_DIB) ou os arquivos copiados (CF_HDROP) em caminhos prontos para enviar no chat
bool ExtractClipboardAttachments(HWND owner, std::vector<std::string>& out_utf8_paths);

// Imagem (PNG/JPG/GIF...) no formato que o Windows usa para colar (CF_DIB); de GIF vai o primeiro quadro.
// Parte transparente vira branco: quase nenhum programa entende transparência nesse formato. Vazio se não abrir.
std::vector<uint8_t> ImageBytesToDib(const uint8_t* bytes, size_t len);
// Põe na área de transferência a imagem do arquivo; sem arquivo (ou se ele não abrir), a dos bytes dados
bool CopyImageToClipboard(HWND owner, const std::string& utf8_path, const std::vector<uint8_t>& fallback_bytes);

// Carrega uma imagem ou GIF animado do disco e prepara bytes compactos prontos para a rede:
// - GIFs animados: validados e preservados intactos (<= 2.5 MiB)
// - Imagens estáticas (PNG/JPG/BMP/etc.): recortadas no centro, redimensionadas e codificadas em PNG (~20-90 KB)
bool PrepareProfileMediaForUpload(const std::string& utf8_path, bool is_banner,
                                  std::vector<uint8_t>& out_bytes, std::string& out_error);

// Carrega uma imagem ou o quadro 0 de um GIF do disco para a prévia interativa de recorte/zoom estilo Discord
bool LoadImageForCropPreview(const std::string& utf8_path, CropSourceImage& out, std::string& out_error);

// Recorta imagens estáticas (PNG/JPG/BMP/WEBP -> PNG nítido) OU GIFs animados (GIF recortado quadro a quadro)
// usando o retângulo de recorte normalizado escolhido no editor interativo de recorte.
bool PrepareProfileMediaForUploadCropped(const std::string& utf8_path, bool is_banner,
                                         const MediaCropRect& crop,
                                         std::vector<uint8_t>& out_bytes, std::string& out_error);

// Prepara uma miniatura de prévia que preserva a proporção para anexos de imagem/GIF do chat (máx. 640px)
bool PrepareChatPreviewForUpload(const std::string& utf8_path, std::vector<uint8_t>& out_bytes);

// Decodifica bytes PNG/JPG/BMP/GIF em quadros RGBA via Windows Imaging Component (WIC):
// - Avatares (is_banner == false): recortados num quadrado central, redimensionados e com máscara alfa circular suavizada
// - Banners (is_banner == true): recorte de cobertura na proporção 320:112 e redimensionados de forma limpa
bool DecodeMediaBytes(const uint8_t* bytes, size_t len, bool is_banner, DecodedMedia& out);
bool DecodeChatPreviewBytes(const uint8_t* bytes, size_t len, DecodedMedia& out);

class MediaTextureCache {
public:
    MediaTextureCache() = default;
    ~MediaTextureCache();

    MediaTextureCache(const MediaTextureCache&) = delete;
    MediaTextureCache& operator=(const MediaTextureCache&) = delete;

    void Init(ID3D11Device* device);
    void Shutdown();
    void TrimChatPreviews();
    // Solta da placa de vídeo as fotos do chat que não aparecem na tela há esse tempo (rolou para longe, trocou de
    // canal). Elas voltam do disco quando aparecerem de novo. Devolve quantas soltou.
    size_t DropIdleChatPreviews(uint32_t idle_ms);
    void SetMaxEntries(size_t max_entries);
    size_t EntryCount() const { return entries_.size(); }
    size_t MaxEntries() const { return max_entries_; }
    void SetFreezeAnimations(bool freeze) { freeze_animations_ = freeze; }
    bool HasActiveAnimatedEntries() const;
    // GIFs pedidos desde o BeginFrame: quanto falta para o primeiro deles trocar de quadro (0xFFFFFFFF = nenhum)
    void BeginFrame() { next_gif_change_ms_ = 0xFFFFFFFFu; }
    uint32_t NextGifChangeMs() const { return next_gif_change_ms_; }

    bool HasEntry(const std::string& hash, bool is_banner) const;
    bool UploadFromBytes(const std::string& hash, bool is_banner, const std::vector<uint8_t>& raw_bytes);

    // Retorna o SRV D3D11 atual (avança o quadro do GIF suavemente de acordo com now_ms, ou quadro 0 quando congelado)
    ID3D11ShaderResourceView* GetSrv(const std::string& hash, bool is_banner, uint32_t now_ms,
                                     bool* out_is_animated = nullptr) const;

    // Helpers de prévia inline de imagem/GIF do chat que preservam a proporção
    bool HasChatPreview(const std::string& hash) const;
    bool UploadChatPreview(const std::string& hash, const std::vector<uint8_t>& raw_bytes);
    ID3D11ShaderResourceView* GetChatPreviewSrv(const std::string& hash, uint32_t now_ms,
                                                uint32_t* out_w = nullptr, uint32_t* out_h = nullptr) const;
    // Tamanho de uma foto que já foi aberta, mesmo depois de solta: o lugar dela no feed não muda enquanto recarrega
    bool ChatPreviewSize(const std::string& hash, uint32_t& out_w, uint32_t& out_h) const;

private:
    struct GpuFrame {
        ID3D11Texture2D* tex = nullptr;
        ID3D11ShaderResourceView* srv = nullptr;
        uint32_t delay_ms = 100;
    };

    struct Entry {
        bool ready = false;
        bool is_animated = false;
        uint32_t width = 0;
        uint32_t height = 0;
        uint32_t total_duration_ms = 0;
        mutable uint64_t last_used_tick = 0;
        mutable uint64_t last_drawn_ms = 0; // 0 = ainda não foi para a tela
        std::vector<GpuFrame> frames;
    };

    ID3D11ShaderResourceView* AnimatedSrv(const Entry& e, uint32_t now_ms) const;
    static std::string MakeKey(const std::string& hash, bool is_banner);
    static void ReleaseEntry(Entry& e);
    void EvictIfNeeded();

    ID3D11Device* device_ = nullptr;
    size_t max_entries_ = 36;
    bool freeze_animations_ = false;
    mutable uint64_t lru_clock_ = 0;
    mutable uint32_t next_gif_change_ms_ = 0xFFFFFFFFu;
    std::unordered_map<std::string, Entry> entries_;
    std::unordered_map<std::string, std::pair<uint32_t, uint32_t>> chat_sizes_;
};

} // namespace velox
