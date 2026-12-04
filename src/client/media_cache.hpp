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

constexpr size_t kMaxProfileGifBytes = 2600u * 1024u;        // ~2.5 MiB max raw animated GIF
constexpr size_t kMaxProfileStaticFileBytes = 12u * 1024u * 1024u; // 12 MiB max source image before resize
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
    float u0 = 0.0f; // normalized [0..1] left
    float v0 = 0.0f; // normalized [0..1] top
    float u1 = 1.0f; // normalized [0..1] right
    float v1 = 1.0f; // normalized [0..1] bottom
};

struct CropSourceImage {
    uint32_t source_width = 0;
    uint32_t source_height = 0;
    uint32_t preview_width = 0;
    uint32_t preview_height = 0;
    bool is_animated_gif = false;
    std::vector<uint8_t> preview_rgba; // Downscaled <= 1280px max dim for smooth GPU pan/zoom preview
};

// Pure helpers (testable without D3D11 or ImGui)
std::string ComputeMediaHashHex(const uint8_t* data, size_t len);
std::string MediaBase64Encode(const uint8_t* data, size_t len);
bool MediaBase64Decode(const std::string& b64, std::vector<uint8_t>& out);
bool IsGifBytes(const uint8_t* data, size_t len);

// Native Windows file pickers (all use OFN_NOCHANGEDIR so working directory is preserved)
bool OpenImageFileDialog(HWND owner, std::string& out_utf8_path);
bool OpenAnyFilesDialog(HWND owner, std::vector<std::string>& out_utf8_paths);
bool SaveFileAsDialog(HWND owner, const std::string& default_filename, std::string& out_utf8_path);
// Extracts clipboard screenshot (CF_DIB) or copied files (CF_HDROP) into paths ready to upload in chat
bool ExtractClipboardAttachments(HWND owner, std::vector<std::string>& out_utf8_paths);

// Loads an image or animated GIF from disk and prepares compact network-ready bytes:
// - Animated GIFs: validated and preserved intact (<= 2.5 MiB)
// - Static images (PNG/JPG/BMP/etc.): center-cropped, resized, and PNG-encoded (~20-90 KB)
bool PrepareProfileMediaForUpload(const std::string& utf8_path, bool is_banner,
                                  std::vector<uint8_t>& out_bytes, std::string& out_error);

// Loads an image or GIF frame 0 from disk for interactive Discord-style crop/zoom preview
bool LoadImageForCropPreview(const std::string& utf8_path, CropSourceImage& out, std::string& out_error);

// Crops static images (PNG/JPG/BMP/WEBP -> crisp PNG) OR animated GIFs (frame-by-frame cropped GIF)
// using the normalized crop rectangle selected in the interactive crop editor.
bool PrepareProfileMediaForUploadCropped(const std::string& utf8_path, bool is_banner,
                                         const MediaCropRect& crop,
                                         std::vector<uint8_t>& out_bytes, std::string& out_error);

// Prepares an aspect-preserving preview thumbnail for chat image/GIF attachments (max 640px)
bool PrepareChatPreviewForUpload(const std::string& utf8_path, std::vector<uint8_t>& out_bytes);

// Decodes PNG/JPG/BMP/GIF bytes into RGBA frames via Windows Imaging Component (WIC):
// - Avatars (is_banner == false): center-square cropped, resized, and antialiased circular alpha-masked
// - Banners (is_banner == true): cover-cropped to 320:112 aspect and resized cleanly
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
    void SetMaxEntries(size_t max_entries);
    size_t EntryCount() const { return entries_.size(); }
    size_t MaxEntries() const { return max_entries_; }
    void SetFreezeAnimations(bool freeze) { freeze_animations_ = freeze; }
    bool HasActiveAnimatedEntries() const;

    bool HasEntry(const std::string& hash, bool is_banner) const;
    bool UploadFromBytes(const std::string& hash, bool is_banner, const std::vector<uint8_t>& raw_bytes);

    // Returns current D3D11 SRV (advances GIF frame smoothly according to now_ms, or frame 0 when frozen)
    ID3D11ShaderResourceView* GetSrv(const std::string& hash, bool is_banner, uint32_t now_ms,
                                     bool* out_is_animated = nullptr) const;

    // Aspect-preserving inline chat image/GIF preview helpers
    bool HasChatPreview(const std::string& hash) const;
    bool UploadChatPreview(const std::string& hash, const std::vector<uint8_t>& raw_bytes);
    ID3D11ShaderResourceView* GetChatPreviewSrv(const std::string& hash, uint32_t now_ms,
                                                uint32_t* out_w = nullptr, uint32_t* out_h = nullptr) const;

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
        std::vector<GpuFrame> frames;
    };

    static std::string MakeKey(const std::string& hash, bool is_banner);
    static void ReleaseEntry(Entry& e);
    void EvictIfNeeded();

    ID3D11Device* device_ = nullptr;
    size_t max_entries_ = 36;
    bool freeze_animations_ = false;
    mutable uint64_t lru_clock_ = 0;
    std::unordered_map<std::string, Entry> entries_;
};

} // namespace velox
