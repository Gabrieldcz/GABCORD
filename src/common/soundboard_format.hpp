#pragma once

// Soundboard: formato dos sons personalizados do grupo (compartilhado entre cliente e servidor).
// O cliente decodifica o arquivo (.wav/.mp3/.ogg) com o Media Foundation, corta em 5 s e comprime
// em Opus mono 48 kHz (quadros de 20 ms). O servidor só valida a estrutura e guarda os bytes.
//
// Contêiner "GSB1" (little-endian):
//   u32 magic 'GSB1' | u16 quantidade de quadros | u16 reservado (0)
//   para cada quadro: u16 tamanho | bytes Opus

#include <cstddef>
#include <cstdint>
#include <string>
#include <nlohmann/json.hpp>

namespace velox {

constexpr uint32_t kSoundClipMagic = 0x31425347u;      // 'GSB1'
constexpr uint32_t kSoundClipFrameMs = 20;
constexpr uint32_t kSoundClipMaxMs = 5000;             // até ~5 s por som
constexpr uint32_t kSoundClipMaxFrames = kSoundClipMaxMs / kSoundClipFrameMs + 2;
constexpr size_t kSoundClipMaxBytes = 96u * 1024u;     // comprimido (Opus ~64 kbps x 5 s = ~40 KB)
constexpr size_t kSoundFileMaxBytes = 500u * 1024u;    // arquivo original escolhido no cliente
constexpr size_t kSoundboardMaxPerGuild = 48;
constexpr uint32_t kSoundboardCooldownMs = 2500;       // anti-spam: um som a cada 2,5 s

struct SoundboardSoundInfo {
    std::string id;                // 16 hex
    std::string name;              // até 24 caracteres
    std::string emoji;             // símbolo curto escolhido na lista
    uint64_t owner_account_id = 0;
    uint32_t owner_peer_id = 0;    // para convidados sem conta (servidor local)
    std::string owner_name;
    uint32_t duration_ms = 0;
    int64_t created_ms = 0;
};

inline void to_json(nlohmann::json& j, const SoundboardSoundInfo& s) {
    j = nlohmann::json{{"id", s.id}, {"name", s.name}, {"emoji", s.emoji},
                       {"owner_account_id", s.owner_account_id}, {"owner_peer_id", s.owner_peer_id},
                       {"owner_name", s.owner_name}, {"duration_ms", s.duration_ms}, {"created_ms", s.created_ms}};
}

inline void from_json(const nlohmann::json& j, SoundboardSoundInfo& s) {
    s.id = j.value("id", std::string{});
    s.name = j.value("name", std::string{});
    s.emoji = j.value("emoji", std::string{});
    s.owner_account_id = j.value("owner_account_id", uint64_t{0});
    s.owner_peer_id = j.value("owner_peer_id", 0u);
    s.owner_name = j.value("owner_name", std::string{});
    s.duration_ms = j.value("duration_ms", 0u);
    s.created_ms = j.value("created_ms", int64_t{0});
}

// Base64 padrão (RFC 4648) para levar o som pelo canal JSON
inline std::string SoundClipBase64Encode(const uint8_t* data, size_t len) {
    static const char* kTab = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    std::string out;
    out.reserve(((len + 2) / 3) * 4);
    for (size_t i = 0; i < len; i += 3) {
        const uint32_t b0 = data[i];
        const uint32_t b1 = (i + 1 < len) ? data[i + 1] : 0u;
        const uint32_t b2 = (i + 2 < len) ? data[i + 2] : 0u;
        const uint32_t v = (b0 << 16) | (b1 << 8) | b2;
        out.push_back(kTab[(v >> 18) & 63]);
        out.push_back(kTab[(v >> 12) & 63]);
        out.push_back(i + 1 < len ? kTab[(v >> 6) & 63] : '=');
        out.push_back(i + 2 < len ? kTab[v & 63] : '=');
    }
    return out;
}

inline bool SoundClipBase64Decode(const std::string& in, std::string& out, size_t max_out) {
    out.clear();
    if (in.size() % 4 != 0 || in.size() / 4 * 3 > max_out + 3) return false;
    auto val = [](char c) -> int {
        if (c >= 'A' && c <= 'Z') return c - 'A';
        if (c >= 'a' && c <= 'z') return c - 'a' + 26;
        if (c >= '0' && c <= '9') return c - '0' + 52;
        if (c == '+') return 62;
        if (c == '/') return 63;
        return -1;
    };
    out.reserve(in.size() / 4 * 3);
    for (size_t i = 0; i < in.size(); i += 4) {
        const int a = val(in[i]), b = val(in[i + 1]);
        const bool pad2 = in[i + 2] == '=', pad3 = in[i + 3] == '=';
        const int c = pad2 ? 0 : val(in[i + 2]);
        const int d = pad3 ? 0 : val(in[i + 3]);
        if (a < 0 || b < 0 || c < 0 || d < 0 || (pad2 && !pad3) || ((pad2 || pad3) && i + 4 != in.size())) return false;
        const uint32_t v = (static_cast<uint32_t>(a) << 18) | (static_cast<uint32_t>(b) << 12) |
                           (static_cast<uint32_t>(c) << 6) | static_cast<uint32_t>(d);
        out.push_back(static_cast<char>((v >> 16) & 0xFF));
        if (!pad2) out.push_back(static_cast<char>((v >> 8) & 0xFF));
        if (!pad3) out.push_back(static_cast<char>(v & 0xFF));
    }
    return out.size() <= max_out;
}

// Confere o contêiner GSB1 sem decodificar (o servidor não precisa do Opus para isso)
inline bool ValidateSoundClip(const uint8_t* data, size_t len, uint32_t& out_duration_ms) {
    out_duration_ms = 0;
    if (!data || len < 8 || len > kSoundClipMaxBytes) return false;
    const uint32_t magic = static_cast<uint32_t>(data[0]) | (static_cast<uint32_t>(data[1]) << 8) |
                           (static_cast<uint32_t>(data[2]) << 16) | (static_cast<uint32_t>(data[3]) << 24);
    if (magic != kSoundClipMagic) return false;
    const uint32_t frames = static_cast<uint32_t>(data[4]) | (static_cast<uint32_t>(data[5]) << 8);
    if (frames == 0 || frames > kSoundClipMaxFrames) return false;
    size_t off = 8;
    for (uint32_t i = 0; i < frames; ++i) {
        if (off + 2 > len) return false;
        const size_t fl = static_cast<size_t>(data[off]) | (static_cast<size_t>(data[off + 1]) << 8);
        off += 2;
        if (fl == 0 || fl > 1275 || off + fl > len) return false;
        off += fl;
    }
    if (off != len) return false;
    out_duration_ms = frames * kSoundClipFrameMs;
    return true;
}

} // namespace velox
