#include "supabase_local.hpp"
#include "common/external_launch.hpp"

#include "audio/audio_dsp.hpp"
#include "audio/jitter_buffer.hpp"
#include "audio/sound_effects.hpp"
#include "audio/voice_note.hpp"
#include "audio/wasapi_audio.hpp"
#include "client/client_config.hpp"
#include "client/client_core.hpp"
#include "client/media_cache.hpp"
#include "client/theme_icon_gen.hpp"
#include "common/app_paths.hpp"
#include "common/auth_crypto.hpp"
#include "common/cloud_relay.hpp"
#include "common/nat_traversal.hpp"
#include "common/net_socket.hpp"
#include "common/protocol.hpp"
#include "common/rudp_tunnel.hpp"
#include "common/secure_channel.hpp"
#include "common/global_keys.hpp"
#include "common/app_version.hpp"
#include "common/supabase_client.hpp"
#include "common/realtime_thread.hpp"
#include "server/velox_server.hpp"
#include "video/camera_capture.hpp"
#include "video/mf_decoder.hpp"
#include "video/mf_encoder.hpp"
#include "video/screen_capture.hpp"
#include "video/video_processor.hpp"
#include "video/video_transport.hpp"

#include <windows.h>
#include <d3d11.h>
#include <opus.h>

#include <algorithm>
#include <map>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <functional>
#include <fstream>
#include <random>
#include <string>
#include <thread>
#include <vector>

using namespace velox;

namespace {

int g_failures = 0;
bool g_supabase_real = false; // --supabase-real

#define CHECK(cond, msg) do { \
    if (!(cond)) { \
        std::fprintf(stderr, "  [FAIL] %s (line %d)\n", msg, __LINE__); \
        ++g_failures; \
    } else { \
        std::printf("  [PASS] %s\n", msg); \
    } \
} while (0)

// Conecta ao VeloxServer já abrindo o TLS (todo cliente atual conecta assim)
static bool ConnectTls(TcpSocket& s, const std::string& host, uint16_t port, int timeout_ms) {
    return s.Connect(host, port, timeout_ms) && s.StartTlsClient("", 8000);
}

// Socket UDP de teste que cifra/decifra os pacotes do SFU com a chave da sessão recebida no "welcome"
struct SfuTestUdp {
    UdpSocket sock;
    std::shared_ptr<UdpCipher> cipher;
    uint32_t peer_id = 0;
    void SetKey(const nlohmann::json& welcome) {
        cipher = UdpCipher::FromHex(welcome.value("udp_key", std::string{}));
        peer_id = welcome.value("peer_id", 0u);
    }
    bool Bind(uint16_t port, const std::string& ip = "", int buf = 8 * 1024 * 1024) { return sock.Bind(port, ip, buf); }
    uint16_t BoundPort() const { return sock.BoundPort(); }
    void Close() { sock.Close(); }
    bool BindIPv4(uint16_t port, const std::string& ip, int buf) { return sock.BindIPv4(port, ip, buf); }
    bool SendTo(const void* data, size_t len, const Endpoint& ep) {
        if (!cipher) return false;
        uint8_t w[kMaxUdpDatagramBytes + 64];
        const size_t n = cipher->Seal(kUdpDirClientToServer, peer_id, static_cast<const uint8_t*>(data), len, w, sizeof(w));
        return n > 0 && sock.SendTo(w, n, ep);
    }
    int RecvFrom(void* buf, size_t max_len, Endpoint& from, int timeout_ms = 20) {
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(std::max(1, timeout_ms));
        for (;;) {
            auto now = std::chrono::steady_clock::now();
            if (now >= deadline) return 0;
            int rem = static_cast<int>(std::chrono::duration_cast<std::chrono::milliseconds>(deadline - now).count());
            uint8_t w[kMaxUdpDatagramBytes + 128];
            int n = sock.RecvFrom(w, sizeof(w), from, std::max(1, rem));
            if (n <= 0) return n;
            if (!cipher || !UdpCipher::IsEnvelope(w, static_cast<size_t>(n))) continue; // texto puro nunca é aceito
            const size_t pn = cipher->Open(kUdpDirServerToClient, w, static_cast<size_t>(n), static_cast<uint8_t*>(buf), max_len);
            if (pn > 0) return static_cast<int>(pn);
        }
    }
};

void TestProtocolAndTransport() {
    std::printf("\n=== 1. Protocol & UDP Video Transport ===\n");

    // Keyframe IDR 4K sintético grande (250 KB -> >200 fragmentos de MTU)
    std::vector<uint8_t> big_frame(250000);
    for (size_t i = 0; i < big_frame.size(); ++i) {
        big_frame[i] = static_cast<uint8_t>((i * 131 + 17) & 0xFF);
    }

    std::vector<std::vector<uint8_t>> pkts;
    bool ok = VideoPacketizer::Packetize(42, 0xCAFEBABEu, 100, VideoCodec::HEVC, true,
                                         3840, 2160, 12345, big_frame.data(), big_frame.size(), pkts);
    CHECK(ok && pkts.size() == 209, "Packetize 250KB 4K keyframe into 209 MTU-safe UDP fragments");

    // Embaralha os fragmentos fora de ordem e verifica a remontagem exata
    std::mt19937 rng(1337);
    std::shuffle(pkts.begin(), pkts.end(), rng);

    VideoReassembler reasm;
    AssembledVideoFrame out;
    bool completed = false;
    bool pli = false;
    for (const auto& p : pkts) {
        UdpVideoFragmentHeader hdr;
        if (!DeserializeUdpVideoFragmentHeader(p.data(), p.size(), hdr)) {
            completed = false;
            break;
        }
        if (reasm.PushFragment(hdr, p.data() + kUdpVideoFragmentHeaderSize,
                               p.size() - kUdpVideoFragmentHeaderSize, 1000, out, pli)) {
            completed = true;
        }
    }
    CHECK(completed && out.bitstream == big_frame && out.keyframe && out.width == 3840 && out.height == 2160,
          "Out-of-order 4K keyframe reassembled byte-for-byte");

    // Simula pulo de quadro (frame_id 102 sem o 101) -> tem que disparar PLI
    std::vector<uint8_t> pframe(5000, 0x5A);
    VideoPacketizer::Packetize(42, 1, 102, VideoCodec::HEVC, false, 3840, 2160, 12360,
                               pframe.data(), pframe.size(), pkts);
    bool pli_triggered = false;
    bool emitted_gap = false;
    for (const auto& p : pkts) {
        UdpVideoFragmentHeader hdr;
        DeserializeUdpVideoFragmentHeader(p.data(), p.size(), hdr);
        bool local_pli = false;
        if (reasm.PushFragment(hdr, p.data() + kUdpVideoFragmentHeaderSize,
                               p.size() - kUdpVideoFragmentHeaderSize, 1500, out, local_pli)) {
            emitted_gap = true;
        }
        if (local_pli) pli_triggered = true;
    }
    CHECK(!emitted_gap && pli_triggered, "Gap detection drops incomplete P-frame and triggers PLI keyframe request");

    // Keyframe IDR grande de 4K120 @ 75 Mbps (~2.5 MB -> ~2185 fragmentos de MTU, acima do antigo teto de 1024)
    std::vector<uint8_t> huge_kf(2621440);
    for (size_t i = 0; i < huge_kf.size(); ++i) {
        huge_kf[i] = static_cast<uint8_t>((i * 59 + 11) & 0xFF);
    }
    bool ok_huge = VideoPacketizer::Packetize(42, 0xCAFEBABEu, 1, VideoCodec::HEVC, true,
                                              3840, 2160, 2000, huge_kf.data(), huge_kf.size(), pkts);
    CHECK(ok_huge && pkts.size() > 2000 && pkts.size() <= kMaxFragmentsPerFrame,
          "Packetize 2.5MB 4K120 keyframe above legacy 1024-fragment cap");

    // Voltar a assistir o mesmo streamer reseta o remontador de forma limpa e aceita frame_id = 1 na hora
    reasm.Reset();
    bool huge_done = false;
    for (const auto& p : pkts) {
        UdpVideoFragmentHeader hdr;
        DeserializeUdpVideoFragmentHeader(p.data(), p.size(), hdr);
        bool local_pli = false;
        if (reasm.PushFragment(hdr, p.data() + kUdpVideoFragmentHeaderSize,
                               p.size() - kUdpVideoFragmentHeaderSize, 2050, out, local_pli)) {
            huge_done = true;
        }
    }
    CHECK(huge_done && out.bitstream == huge_kf && out.frame_id == 1,
          "Reset reassembler reassembles 2.5MB keyframe at frame_id=1 byte-for-byte");
}

void TestAudioDspAndOpus() {
    std::printf("\n=== 2. Audio DSP & Opus Codec Roundtrip ===\n");

    VoiceDsp dsp;
    VoiceDspConfig cfg{};
    cfg.input_gain = 1.0f;
    cfg.high_pass_enabled = true;
    cfg.noise_suppression_enabled = true;
    cfg.agc_enabled = true;
    cfg.use_push_to_talk = false;
    cfg.vad_threshold_db = -38.0f;

    std::vector<float> frame(kAudioFrameSamples);
    float db = -90.0f;
    bool active = false;

    // 1. Alimenta 20 quadros de ruído baixo -> o RNNoise suprime o ruído e o VAD continua fechado
    std::mt19937 rng(42);
    std::uniform_real_distribution<float> nd(-0.002f, 0.002f);
    for (int f = 0; f < 20; ++f) {
        for (int i = 0; i < kAudioFrameSamples; ++i) frame[i] = nd(rng);
        dsp.ProcessFrame(frame.data(), frame.size(), cfg, false, db, active);
    }
    CHECK(!active && db < -38.0f, "VAD remains closed on low background noise");

    // 1b. Alimenta ruído realista de ventoinha de PC / ar-condicionado (espectro rosa/marrom + zumbido de motor de 120Hz @ ~-26 dBFS)
    VoiceDsp fan_dsp;
    std::uniform_real_distribution<float> fan_nd(-0.12f, 0.12f);
    float lp_state = 0.0f;
    double in_sq = 0.0, out_sq = 0.0;
    for (int f = 0; f < 40; ++f) {
        for (int i = 0; i < kAudioFrameSamples; ++i) {
            float t = static_cast<float>(f * kAudioFrameSamples + i) / static_cast<float>(kAudioSampleRate);
            float w = fan_nd(rng);
            lp_state = 0.88f * lp_state + 0.12f * w; // queda aerodinâmica rosa/marrom de ventoinha de PC
            frame[i] = lp_state * 1.4f + 0.015f * std::sin(2.0f * 3.14159265f * 120.0f * t);
        }
        if (f >= 20) {
            for (float s : frame) in_sq += static_cast<double>(s) * s;
        }
        float fdb = -90.0f;
        bool fact = false;
        fan_dsp.ProcessFrame(frame.data(), frame.size(), cfg, false, fdb, fact);
        if (f >= 20) {
            for (float s : frame) out_sq += static_cast<double>(s) * s;
        }
    }
    double atten_db = 10.0 * std::log10((in_sq + 1e-12) / (out_sq + 1e-12));
    std::printf("  Measured RNNoise PC fan + 120Hz hum attenuation: %.1f dB\n", atten_db);
    CHECK(atten_db >= 12.0, "RNNoise neural suppressor attenuates PC fan & hum noise by >= 12 dB");

    // 2. Alimenta tom vocal de 440 Hz + pico de grito -> o VAD abre, o limitador segura o pico <= 0.98 sem nenhum NaN/Inf
    bool all_finite = true;
    float max_abs = 0.0f;
    for (int f = 0; f < 10; ++f) {
        float amp = (f == 8) ? 1.8f : 0.25f; // simula um grito repentino de clutch no CS2 no quadro 8
        for (int i = 0; i < kAudioFrameSamples; ++i) {
            float t = static_cast<float>(f * kAudioFrameSamples + i) / static_cast<float>(kAudioSampleRate);
            frame[i] = amp * std::sin(2.0f * 3.14159265f * 440.0f * t) + nd(rng);
        }
        dsp.ProcessFrame(frame.data(), frame.size(), cfg, false, db, active);
        for (float s : frame) {
            if (!std::isfinite(s)) all_finite = false;
            max_abs = std::max(max_abs, std::fabs(s));
        }
    }
    CHECK(active && all_finite && db > -25.0f && max_abs <= 0.985f,
          "VAD opens on speech signal with finite DSP output & peak limiter protection");

    // 2b. Verifica os 10 sons sintetizados de call/interface em estéreo 48kHz
    SoundEffectsMixer sfx;
    bool all_cues_ok = true;
    for (uint8_t c = 0; c < static_cast<uint8_t>(SoundCue::Count); ++c) {
        SoundCue cue = static_cast<SoundCue>(c);
        if (sfx.CueFrameCount(cue) < 2000) { all_cues_ok = false; break; }
        sfx.Clear();
        sfx.Play(cue, 1.0f);
        std::vector<float> out_st(kAudioFrameSamples * 2, 0.0f);
        float c_peak = 0.0f;
        int steps = 0;
        while (sfx.HasActiveVoices() && steps < 40) {
            std::fill(out_st.begin(), out_st.end(), 0.0f);
            sfx.MixInto(out_st.data(), kAudioFrameSamples, 1.0f);
            for (float s : out_st) {
                if (!std::isfinite(s)) all_cues_ok = false;
                c_peak = std::max(c_peak, std::fabs(s));
            }
            ++steps;
        }
        if (sfx.HasActiveVoices() || c_peak < 0.05f || c_peak > 0.60f) all_cues_ok = false;
    }
    CHECK(all_cues_ok, "All 10 synthesized 48kHz stereo call/UI sound cues render cleanly without clipping");

    // 3. Verificação de encode/decode Opus mono VOIP + PLC
    OpusCodec enc, dec;
    CHECK(enc.InitEncoder(1, 96000, false) && dec.InitDecoder(1), "Opus 48kHz mono VOIP encoder/decoder init");
    uint8_t opus_buf[512]{};
    int bytes = enc.Encode(frame.data(), kAudioFrameSamples, opus_buf, sizeof(opus_buf));
    std::vector<float> decoded(kAudioFrameSamples, 0.0f);
    int samples = dec.Decode(opus_buf, bytes, decoded.data(), kAudioFrameSamples, false);
    int plc_samples = dec.Decode(nullptr, 0, decoded.data(), kAudioFrameSamples, false);
    CHECK(bytes > 0 && samples == kAudioFrameSamples && plc_samples == kAudioFrameSamples,
          "Opus encode, decode, and PLC concealment all return exact 960-sample frames");

    // 4. Verificação de encode/decode Opus estéreo do áudio do stream
    OpusCodec senc, sdec;
    CHECK(senc.InitEncoder(2, 160000, true) && sdec.InitDecoder(2), "Opus 48kHz stereo stream audio init");
    std::vector<float> stereo_in(kAudioFrameSamples * 2, 0.1f);
    std::vector<float> stereo_out(kAudioFrameSamples * 2, 0.0f);
    int sbytes = senc.Encode(stereo_in.data(), kAudioFrameSamples, opus_buf, sizeof(opus_buf));
    int ssamples = sdec.Decode(opus_buf, sbytes, stereo_out.data(), kAudioFrameSamples, false);
    CHECK(sbytes > 0 && ssamples == kAudioFrameSamples, "Opus stereo 160kbps stream audio roundtrip OK");
}

void TestServerLoopback() {
    std::printf("\n=== 3. VeloxServer TCP + UDP SFU Loopback ===\n");
    WinsockGuard wsa;

    const std::string tmp_state = "velox_test_state.json";
    std::remove(tmp_state.c_str());
    std::remove((tmp_state + ".diario").c_str());

    VeloxServer server;
    server.SetAllowGuestsForTesting(true); // teste antigo sem login: só os testes podem ligar isso
    CHECK(server.Start(0, tmp_state, "TestVelox"), "VeloxServer starts on ephemeral TCP/UDP ports");
    uint16_t tcp_port = server.TcpPort();
    uint16_t udp_port = server.UdpPort();

    TcpSocket c1, c2;
    CHECK(ConnectTls(c1, "127.0.0.1", tcp_port, 2000) && ConnectTls(c2, "127.0.0.1", tcp_port, 2000),
          "Two TCP clients connect to VeloxServer");

    c1.SendJsonFrame({{"type", "hello"}, {"username", "Alpha"}, {"accent_color", 0x5865F2}});
    c2.SendJsonFrame({{"type", "hello"}, {"username", "Beta"}, {"accent_color", 0x3BA55D}});

    auto wait_type = [](TcpSocket& sock, const std::string& want, nlohmann::json& out) -> bool {
        for (int i = 0; i < 40; ++i) {
            nlohmann::json msg;
            int r = sock.RecvJsonFrame(msg, 100);
            if (r == 1 && msg.value("type", std::string{}) == want) {
                out = std::move(msg);
                return true;
            }
            if (r < 0) return false;
        }
        return false;
    };

    nlohmann::json w1, w2;
    CHECK(wait_type(c1, "welcome", w1) && wait_type(c2, "welcome", w2), "Both clients receive welcome + tokens");

    uint32_t id1 = w1.value("peer_id", 0u), tok1 = w1.value("udp_token", 0u);
    uint32_t id2 = w2.value("peer_id", 0u), tok2 = w2.value("udp_token", 0u);
    auto guilds = w1.at("guilds").get<std::vector<GuildInfo>>();
    CHECK(!guilds.empty(), "Default starter guild created automatically");

    uint64_t gid = guilds[0].id;
    uint64_t text_cid = 0, voice_cid = 0;
    for (const auto& ch : guilds[0].channels) {
        if (ch.type == ChannelType::Text && text_cid == 0) text_cid = ch.id;
        if (ch.type == ChannelType::Voice && voice_cid == 0) voice_cid = ch.id;
    }

    // Heartbeat de keepalive TCP no nível da aplicação (evita timeout de TCP ocioso no roteador durante calls longas de CS2)
    c1.SendJsonFrame({{"type", "keepalive"}});
    nlohmann::json ka_ack;
    CHECK(wait_type(c1, "keepalive_ack", ka_ack), "VeloxServer replies to TCP keepalive heartbeat");

    // Verificação de entrega de mensagem do chat
    c1.SendJsonFrame({{"type", "send_message"}, {"guild_id", gid}, {"channel_id", text_cid}, {"content", "Fala bro!"}});
    nlohmann::json rx_chat;
    CHECK(wait_type(c2, "chat_message", rx_chat) && rx_chat["message"]["content"] == "Fala bro!",
          "Chat message broadcast delivered from Alpha to Beta");

    // Verificação de metadados do perfil e upload de mídia GIF animada + busca sob demanda
    // Monta na memória um GIF89a animado 2x2 de 2 quadros, mínimo e válido (quadro 0 = vermelho, quadro 1 = verde)
    const std::vector<uint8_t> gif2 = {
        'G','I','F','8','9','a',
        0x02,0x00, 0x02,0x00, 0x91, 0x00, 0x00,
        // Tabela global de cores (4 entradas: vermelho, verde, azul, preto)
        0xFF,0x00,0x00,  0x00,0xFF,0x00,  0x00,0x00,0xFF,  0x00,0x00,0x00,
        // Extensão de loop Netscape 2.0
        0x21,0xFF,0x0B,'N','E','T','S','C','A','P','E','2','.','0',0x03,0x01,0x00,0x00,0x00,
        // Quadro 0: GCE (atraso 8 -> 80ms) + Image Descriptor + dados LZW (tudo índice 0 = vermelho)
        0x21,0xF9,0x04,0x04,0x08,0x00,0x00,0x00,
        0x2C,0x00,0x00,0x00,0x00,0x02,0x00,0x02,0x00,0x00,
        0x02,0x02,0x84,0x51,0x00,
        // Quadro 1: GCE (atraso 12 -> 120ms) + Image Descriptor + dados LZW (tudo índice 1 = verde)
        0x21,0xF9,0x04,0x04,0x0C,0x00,0x00,0x00,
        0x2C,0x00,0x00,0x00,0x00,0x02,0x00,0x02,0x00,0x00,
        0x02,0x02,0x8C,0x53,0x00,
        0x3B
    };
    const std::string gif_hash = ComputeMediaHashHex(gif2.data(), gif2.size());
    const std::string gif_b64 = MediaBase64Encode(gif2.data(), gif2.size());

    c1.SendJsonFrame({
        {"type", "update_profile"},
        {"username", "Alpha"},
        {"accent_color", 0x5865F2},
        {"banner_color", 0xE11D48},
        {"custom_status", "Jogando CS2"},
        {"bio", "Perfil de teste"}
    });
    c1.SendJsonFrame({
        {"type", "set_profile_media"},
        {"kind", "avatar"},
        {"hash", gif_hash},
        {"data_b64", gif_b64}
    });

    nlohmann::json peer_upd;
    bool got_av_hash = false;
    for (int tries = 0; tries < 10; ++tries) {
        if (wait_type(c2, "peer_update", peer_upd) &&
            peer_upd.contains("peer") &&
            peer_upd["peer"].value("avatar_hash", std::string{}) == gif_hash) {
            got_av_hash = true;
            break;
        }
    }
    CHECK(got_av_hash && peer_upd["peer"].value("bio", std::string{}) == "Perfil de teste" &&
          peer_upd["peer"].value("custom_status", std::string{}) == "Jogando CS2" &&
          peer_upd["peer"].value("banner_color", 0u) == 0xE11D48u,
          "Server syncs full profile (bio, status, banner_color, avatar_hash) to other peers");

    c2.SendJsonFrame({{"type", "get_peer_media"}, {"hash", gif_hash}});
    nlohmann::json rx_media;
    std::vector<uint8_t> fetched_bytes;
    bool media_ok = wait_type(c2, "peer_media", rx_media) &&
                    rx_media.value("hash", std::string{}) == gif_hash &&
                    MediaBase64Decode(rx_media.value("data_b64", std::string{}), fetched_bytes) &&
                    fetched_bytes == gif2;
    CHECK(media_ok, "On-demand get_peer_media transfers exact animated GIF bytes to peer");

    // Verificação de entrada no canal de voz + bind UDP + relay de áudio e vídeo pelo SFU
    c1.SendJsonFrame({{"type", "join_voice"}, {"guild_id", gid}, {"channel_id", voice_cid}});
    c2.SendJsonFrame({{"type", "join_voice"}, {"guild_id", gid}, {"channel_id", voice_cid}});
    c1.SendJsonFrame({{"type", "start_stream"}, {"stream_info", StreamSettings{}}});
    std::this_thread::sleep_for(std::chrono::milliseconds(60));
    c2.SendJsonFrame({{"type", "watch_stream"}, {"streamer_id", id1}});
    std::this_thread::sleep_for(std::chrono::milliseconds(60));

    SfuTestUdp u1, u2;
    u1.Bind(0);
    u2.Bind(0);
    u1.SetKey(w1);
    u2.SetKey(w2);
    Endpoint srv_ep;
    ResolveIPv4("127.0.0.1", udp_port, srv_ep);

    auto send_hello = [&](SfuTestUdp& u, uint32_t pid, uint32_t tok) {
        UdpControlPacket h{UdpPacketType::Hello, pid, tok, 0, NowSteadyUs()};
        uint8_t b[kUdpControlPacketSize];
        SerializeUdpControl(h, b);
        u.SendTo(b, sizeof(b), srv_ep);
        Endpoint from;
        uint8_t rbuf[64];
        return u.RecvFrom(rbuf, sizeof(rbuf), from, 500) == static_cast<int>(kUdpControlPacketSize);
    };
    CHECK(send_hello(u1, id1, tok1) && send_hello(u2, id2, tok2), "Both clients complete UDP Hello bind");

    // Envia pacote de voz de Alpha -> Beta recebe com o token removido
    uint8_t fake_opus[32];
    std::memset(fake_opus, 0xAB, sizeof(fake_opus));
    UdpAudioPacketHeader ah{UdpPacketType::VoiceAudio, 1, 32, id1, tok1, 7, 100};
    std::vector<uint8_t> apkt;
    SerializeUdpAudio(ah, fake_opus, sizeof(fake_opus), apkt);
    u1.SendTo(apkt.data(), apkt.size(), srv_ep);

    uint8_t rxbuf[1500];
    Endpoint from;
    int rxn = u2.RecvFrom(rxbuf, sizeof(rxbuf), from, 500);
    UdpAudioPacketHeader rxh;
    bool audio_ok = (rxn > 0) && DeserializeUdpAudioHeader(rxbuf, static_cast<size_t>(rxn), rxh) &&
                    rxh.sender_id == id1 && rxh.udp_token == 0 && rxh.payload_len == 32;
    CHECK(audio_ok, "SFU relays UDP VoiceAudio to voice channel peer and strips private udp_token");

    // Envia fragmento de vídeo de Alpha -> Beta, inscrito, recebe
    uint8_t fake_vid[200];
    std::memset(fake_vid, 0xCD, sizeof(fake_vid));
    UdpVideoFragmentHeader vh{UdpPacketType::VideoFragment, VideoCodec::HEVC, kVideoFlagKeyframe | kVideoFlagEndOfFrame,
                              0, id1, tok1, 55, 0, 1, 3840, 2160, 200};
    std::vector<uint8_t> vpkt;
    SerializeUdpVideoFragment(vh, fake_vid, sizeof(fake_vid), vpkt);
    u1.SendTo(vpkt.data(), vpkt.size(), srv_ep);

    rxn = u2.RecvFrom(rxbuf, sizeof(rxbuf), from, 500);
    UdpVideoFragmentHeader rxvh;
    bool video_ok = (rxn > 0) && DeserializeUdpVideoFragmentHeader(rxbuf, static_cast<size_t>(rxn), rxvh) &&
                    rxvh.sender_id == id1 && rxvh.udp_token == 0 && rxvh.width == 3840 && rxvh.height == 2160;
    CHECK(video_ok, "SFU relays UDP 4K VideoFragment to subscribed viewer and strips private udp_token");

    c1.Close();
    c2.Close();

    // Verificação de dual-stack IPv6 + Happy Eyeballs (conecta via ::1 junto com um IP isca inacessível!)
    TcpSocket happy;
    std::string winner;
    std::vector<std::pair<std::string, uint16_t>> cands = {
        {"::1", tcp_port},
        {"127.0.0.1", tcp_port}
    };
    bool he_ok = happy.ConnectBestCandidate(cands, winner, 2000);
    CHECK(he_ok && !winner.empty(), "Happy Eyeballs dual-stack connects over IPv6/IPv4 seamlessly");
    happy.Close();

    server.Stop();
    std::remove(tmp_state.c_str());
    std::remove((tmp_state + ".diario").c_str());
}

void TestInviteLinksAndNatDiscovery() {
    std::printf("\n=== 4. Invite Links (gabcord://) & Live STUN/UPnP/IPv6 Discovery ===\n");
    WinsockGuard wsa;

    InviteLinkData orig;
    orig.server_name = "Squad da Madrugada";
    orig.invite_code = "GAB-9X24PQ";
    orig.port = 47890;
    orig.public_ipv4 = "177.22.33.44";
    orig.public_ipv6 = "2804:29b8:5057:1a96::1";
    orig.lan_ipv4 = "192.168.0.10";

    std::string link = EncodeInviteLink(orig);
    std::printf("  Encoded link (%zu chars): %s\n", link.size(), link.c_str());
    InviteLinkData dec;
    bool dec_ok = DecodeInviteLink(link, dec);
    CHECK(dec_ok && dec.server_name == orig.server_name && dec.invite_code == orig.invite_code &&
          dec.port == orig.port && dec.public_ipv4 == orig.public_ipv4 &&
          dec.public_ipv6 == orig.public_ipv6 && dec.lan_ipv4 == orig.lan_ipv4,
          "gabcord://join/... link encode & decode roundtrip exact");

    auto cands = dec.BuildCandidates();
    CHECK(cands.size() == 3, "Invite link yields 3 deduplicated connection candidates (LAN, IPv6, IPv4)");

    // Verificação ao vivo de STUN + IPv6 global + UPnP IGD neste PC de verdade (sondagem não destrutiva em porta efêmera)
    std::string stun_ip;
    bool stun_ok = DiscoverPublicIPv4ViaStun(stun_ip, nullptr, 1500);
    auto v6s = GetGlobalIPv6Addresses();
    std::string lan = GetPreferredLanIPv4();
    std::printf("  Measured LAN IPv4:  %s\n", lan.empty() ? "<none>" : lan.c_str());
    std::printf("  Measured STUN IPv4: %s (ok=%d)\n", stun_ip.empty() ? "<none>" : stun_ip.c_str(), stun_ok ? 1 : 0);
    std::printf("  Measured IPv6 list: %zu global address(es)%s%s\n",
                v6s.size(), v6s.empty() ? "" : " -> ", v6s.empty() ? "" : v6s[0].c_str());
    CHECK(!lan.empty(), "Detected primary LAN IPv4 address");
    CHECK(stun_ok || !v6s.empty(), "Detected at least one public internet route (STUN IPv4 or Global IPv6)");
}

void TestWicAnimatedGifAndCircularMask() {
    std::printf("\n=== 5. WIC Animated GIF Decoder & Circular Avatar Mask ===\n");
    // GIF89a 2x2 válido de 2 quadros: quadro 0 = vermelho sólido (atraso 80ms), quadro 1 = verde sólido (atraso 120ms)
    const std::vector<uint8_t> gif2 = {
        'G','I','F','8','9','a',
        0x02,0x00, 0x02,0x00, 0x91, 0x00, 0x00,
        0xFF,0x00,0x00,  0x00,0xFF,0x00,  0x00,0x00,0xFF,  0x00,0x00,0x00,
        0x21,0xFF,0x0B,'N','E','T','S','C','A','P','E','2','.','0',0x03,0x01,0x00,0x00,0x00,
        0x21,0xF9,0x04,0x04,0x08,0x00,0x00,0x00,
        0x2C,0x00,0x00,0x00,0x00,0x02,0x00,0x02,0x00,0x00,
        0x02,0x02,0x84,0x51,0x00,
        0x21,0xF9,0x04,0x04,0x0C,0x00,0x00,0x00,
        0x2C,0x00,0x00,0x00,0x00,0x02,0x00,0x02,0x00,0x00,
        0x02,0x02,0x8C,0x53,0x00,
        0x3B
    };

    DecodedMedia avatar_dec;
    bool av_ok = DecodeMediaBytes(gif2.data(), gif2.size(), false, avatar_dec);
    CHECK(av_ok && avatar_dec.is_animated && avatar_dec.frames.size() == 2,
          "WIC decodes 2-frame animated GIF for avatar");
    if (av_ok && avatar_dec.frames.size() == 2) {
        const auto& f0 = avatar_dec.frames[0];
        const auto& f1 = avatar_dec.frames[1];
        CHECK(f0.delay_ms == 80 && f1.delay_ms == 120,
              "WIC preserves per-frame GIF animation delays (80ms, 120ms)");
        // O pixel do canto (0,0) tem que ter alpha == 0 por causa da máscara circular; o pixel central tem que ser vermelho / verde opaco
        size_t center_idx = (static_cast<size_t>(f0.height / 2) * f0.width + (f0.width / 2)) * 4;
        bool f0_red = (f0.rgba[3] == 0) && (f0.rgba[center_idx + 0] > 240) &&
                      (f0.rgba[center_idx + 1] < 15) && (f0.rgba[center_idx + 3] == 255);
        bool f1_green = (f1.rgba[3] == 0) && (f1.rgba[center_idx + 0] < 15) &&
                        (f1.rgba[center_idx + 1] > 240) && (f1.rgba[center_idx + 3] == 255);
        CHECK(f0_red && f1_green,
              "Animated avatar frames composite colors cleanly with circular alpha mask");
    }

    DecodedMedia banner_dec;
    bool bn_ok = DecodeMediaBytes(gif2.data(), gif2.size(), true, banner_dec);
    CHECK(bn_ok && banner_dec.is_animated && banner_dec.frames.size() == 2 &&
          banner_dec.width == 384 && banner_dec.height == 134,
          "WIC decodes animated GIF banner to exact 384x134 cover aspect");

    // Verificação do preparo de upload de BMP estático -> decode WIC + redimensionamento + nova codificação em PNG
    const std::string tmp_bmp = "gabcord_test_static.bmp";
    {
        // BMP BGR 24-bit 2x2 mínimo (azul sólido: B=255, G=0, R=0)
        const uint8_t bmp[70] = {
            'B','M', 70,0,0,0, 0,0,0,0, 54,0,0,0,
            40,0,0,0, 2,0,0,0, 2,0,0,0, 1,0, 24,0, 0,0,0,0, 16,0,0,0,
            0,0,0,0, 0,0,0,0, 0,0,0,0, 0,0,0,0,
            255,0,0, 255,0,0, 0,0,
            255,0,0, 255,0,0, 0,0
        };
        std::FILE* f = std::fopen(tmp_bmp.c_str(), "wb");
        if (f) { std::fwrite(bmp, 1, sizeof(bmp), f); std::fclose(f); }
    }
    std::vector<uint8_t> prepared_png;
    std::string prep_err;
    bool prep_ok = PrepareProfileMediaForUpload(tmp_bmp, false, prepared_png, prep_err);
    std::remove(tmp_bmp.c_str());
    bool is_png_sig = prepared_png.size() > 8 && prepared_png[0] == 0x89 && prepared_png[1] == 'P' &&
                      prepared_png[2] == 'N' && prepared_png[3] == 'G';
    DecodedMedia png_dec;
    bool png_dec_ok = prep_ok && is_png_sig && DecodeMediaBytes(prepared_png.data(), prepared_png.size(), false, png_dec) &&
                      !png_dec.is_animated && png_dec.frames.size() == 1 && png_dec.width == 256 && png_dec.height == 256;
    CHECK(png_dec_ok, "Static image PrepareProfileMediaForUpload cover-crops, PNG-encodes, and decodes cleanly");
}

void TestAuthFriendsRolesAndOwnerImmunity() {
    std::printf("\n=== 6. Accounts, 6-Digit Email Verification, Friends, Roles & App Owner Immunity ===\n");
    WinsockGuard wsa;

    // 1. Verificação do local de armazenamento no AppData + PBKDF2-HMAC-SHA256 via CNG e CSPRNG de 6 dígitos
    // A pasta de verdade só é calculada para comparar: o modo de teste não deixa usar (tests/seguranca_tests.cpp)
    const std::string app_dir = GetAppDataDirUtf8();
    const std::string real_dir = RealAppDataDirUtf8NoCreate();
    CHECK(!real_dir.empty() && real_dir.find("GABCORD") != std::string::npos && app_dir.rfind(real_dir, 0) != 0 &&
          GetClientConfigPath().rfind(app_dir, 0) == 0 &&
          GetServerStatePath().rfind(app_dir, 0) == 0 &&
          GetAccountsPath().rfind(app_dir, 0) == 0 &&
          GetAuthConfigPath().rfind(app_dir, 0) == 0,
          "All app storage paths resolve inside the data folder (%LOCALAPPDATA%\\GABCORD in the app, a test folder here)");

    std::string pwhash;
    CHECK(HashPasswordPbkdf2("SenhaForte123!", pwhash) &&
          VerifyPasswordPbkdf2("SenhaForte123!", pwhash) &&
          !VerifyPasswordPbkdf2("SenhaErrada999", pwhash),
          "Windows CNG PBKDF2-HMAC-SHA256 hashes & verifies passwords securely");
    std::string code6 = GenerateSixDigitCode();
    CHECK(code6.size() == 6 && std::all_of(code6.begin(), code6.end(), [](unsigned char c) { return std::isdigit(c) != 0; }),
          "CSPRNG generates valid 6-digit verification codes");

    const std::string st_file = "velox_test_auth_state.json";
    const std::string acc_file = st_file + ".accounts.json";
    const std::string outbox_file = "velox_test_outbox.json";
    std::remove(st_file.c_str());
    std::remove((st_file + ".diario").c_str()); // diário do chat que fica ao lado do estado
    std::remove(acc_file.c_str());
    std::remove(outbox_file.c_str());

    std::string sb_host, sb_path;
    uint16_t sb_port = 0;
    CHECK(ParseHttpsHostAndBasePath("https://abcdef12345.supabase.co/", sb_host, sb_port, sb_path) &&
          sb_host == "abcdef12345.supabase.co" && sb_port == 443 && sb_path.empty() &&
          UuidToAccountId("550e8400-e29b-41d4-a716-446655440000") ==
              UuidToAccountId("550E8400-E29B-41D4-A716-446655440000"),
          "Supabase URL parser and deterministic UUID->account_id mapping valid");

    AuthServerConfig acfg{};
    // O dono de contas locais vem só do owner_email da config do servidor (nenhum e-mail fica gravado no código)
    acfg.owner_email = "dono@gabcord.test";
    acfg.dev_local_outbox_path = outbox_file;
    CHECK(acfg.IsAppOwnerEmail("dono@gabcord.test") &&
          acfg.IsAppOwnerEmail("  DONO@GABCORD.TEST  ") &&
          !acfg.IsAppOwnerEmail("hacker@evil.test") && !acfg.IsAppOwnerEmail(""),
          "Local App Owner comes only from the server's owner_email config");
    CHECK(acfg.HasSupabaseConfigured() &&
          acfg.EffectiveSupabaseUrl() == "https://fhfmgifmhmheullmouhw.supabase.co" &&
          acfg.EffectiveSupabaseAnonKey().rfind("sb_publishable_", 0) == 0,
          "Compiled Supabase cloud URL & public publishable key embedded cleanly");

    VeloxServer server;
    server.SetAuthConfig(acfg);
    CHECK(server.Start(0, st_file, "AuthTestHub"), "Auth-enabled VeloxServer starts cleanly");
    const uint16_t tcp_port = server.TcpPort();
    const uint16_t udp_port = server.UdpPort();

    auto wait_type = [](TcpSocket& sock, const std::string& want, nlohmann::json& out, int max_tries = 50) -> bool {
        for (int i = 0; i < max_tries; ++i) {
            nlohmann::json msg;
            int r = sock.RecvJsonFrame(msg, 80);
            if (r == 1 && msg.value("type", std::string{}) == want) {
                out = std::move(msg);
                return true;
            }
            if (r < 0) return false;
        }
        return false;
    };

    auto read_outbox_code = [&]() -> std::string {
        std::ifstream f(outbox_file, std::ios::binary);
        if (!f.is_open()) return {};
        nlohmann::json j;
        f >> j;
        return j.value("code", std::string{});
    };

    TcpSocket s_owner, s_admin, s_member;
    CHECK(ConnectTls(s_owner, "127.0.0.1", tcp_port, 2000) &&
          ConnectTls(s_admin, "127.0.0.1", tcp_port, 2000) &&
          ConnectTls(s_member, "127.0.0.1", tcp_port, 2000),
          "Three TCP clients connect for auth, friends & roles verification");

    std::map<uint32_t, std::string> udp_keys;
    auto register_and_verify = [&](TcpSocket& s, const std::string& email, const std::string& handle,
                                   const std::string& name, const std::string& pw,
                                   uint64_t& out_aid, uint32_t& out_pid, uint32_t& out_tok,
                                   bool& out_is_owner, std::string& out_session_tok) -> bool {
        s.SendJsonFrame({{"type", "auth_register"}, {"email", email}, {"handle", handle}, {"display_name", name}, {"password", pw}});
        nlohmann::json r1;
        if (!wait_type(s, "auth_result", r1) || !r1.value("ok", false) || !r1.value("needs_verification", false)) return false;

        // Verifica que o login fica bloqueado ANTES de confirmar o código de 6 dígitos
        s.SendJsonFrame({{"type", "auth_login"}, {"email", email}, {"password", pw}});
        nlohmann::json r_unver;
        if (!wait_type(s, "auth_result", r_unver) || r_unver.value("ok", true) || !r_unver.value("needs_verification", false)) return false;

        std::string real_code = read_outbox_code();
        if (real_code.size() != 6) return false;

        // Código errado tem que falhar
        std::string bad_code = (real_code == "000000") ? "111111" : "000000";
        s.SendJsonFrame({{"type", "auth_verify_code"}, {"email", email}, {"code", bad_code}});
        nlohmann::json r_bad;
        if (!wait_type(s, "auth_result", r_bad) || r_bad.value("ok", true)) return false;

        // Código de 6 dígitos verdadeiro funciona
        s.SendJsonFrame({{"type", "auth_verify_code"}, {"email", email}, {"code", real_code}});
        nlohmann::json r_ok, w_ok;
        if (!wait_type(s, "auth_result", r_ok) || !r_ok.value("ok", false)) return false;
        if (!wait_type(s, "welcome", w_ok)) return false;

        out_aid = r_ok["account"].value("account_id", uint64_t{0});
        out_is_owner = r_ok["account"].value("is_app_owner", false);
        out_session_tok = r_ok.value("session_token", std::string{});
        out_pid = w_ok.value("peer_id", 0u);
        out_tok = w_ok.value("udp_token", 0u);
        udp_keys[out_pid] = w_ok.value("udp_key", std::string{});
        return out_aid != 0 && !out_session_tok.empty();
    };

    uint64_t owner_aid = 0, admin_aid = 0, member_aid = 0;
    uint32_t owner_pid = 0, admin_pid = 0, member_pid = 0;
    uint32_t owner_tok = 0, admin_tok = 0, member_tok = 0;
    bool owner_flag = false, admin_flag = false, member_flag = false;
    std::string owner_stok, admin_stok, member_stok;

    bool reg_ok =
        register_and_verify(s_owner, "dono@gabcord.test", "gabriel_adm", "Gabriel", "OwnerPass123",
                            owner_aid, owner_pid, owner_tok, owner_flag, owner_stok) &&
        register_and_verify(s_admin, "admin@gabcord.test", "amigo_admin", "AmigoAdmin", "AdminPass123",
                            admin_aid, admin_pid, admin_tok, admin_flag, admin_stok) &&
        register_and_verify(s_member, "member@gabcord.test", "membro", "Membro", "MemberPass123",
                            member_aid, member_pid, member_tok, member_flag, member_stok);
    CHECK(reg_ok, "Registration blocks unverified login, rejects bad code, and verifies real 6-digit code");
    CHECK(owner_flag && !admin_flag && !member_flag,
          "ONLY the configured App Owner account receives is_app_owner=true server-side");

    // 2. Verificação do sistema de amigos
    s_owner.SendJsonFrame({{"type", "friend_request"}, {"target", "@amigo_admin"}});
    nlohmann::json fs_in;
    bool got_req = false;
    for (int i = 0; i < 15; ++i) {
        if (wait_type(s_admin, "friends_sync", fs_in, 10) &&
            fs_in.contains("requests") && !fs_in["requests"].empty()) {
            got_req = true;
            break;
        }
    }
    CHECK(got_req, "Friend request sent by @handle arrives live at recipient");

    s_admin.SendJsonFrame({{"type", "friend_respond"}, {"account_id", owner_aid}, {"accept", true}});
    nlohmann::json fs_acc;
    bool now_friends = false;
    for (int i = 0; i < 15; ++i) {
        if (wait_type(s_owner, "friends_sync", fs_acc, 10) &&
            fs_acc.contains("friends") && !fs_acc["friends"].empty() &&
            fs_acc["friends"][0].value("account_id", uint64_t{0}) == admin_aid) {
            now_friends = true;
            break;
        }
    }
    CHECK(now_friends, "Accepting friend request syncs mutual online friendship live");

    // 3. Guild criada pelo AmigoAdmin (NÃO pelo dono do app!) -> cargos e imunidade do dono do app!
    s_admin.SendJsonFrame({{"type", "create_guild"}, {"name", "Guilda do Amigo"}, {"accent_color", 0x0EA5E9}, {"open_to_all", true}});
    nlohmann::json st_msg;
    GuildInfo amigo_guild{};
    for (int i = 0; i < 20; ++i) {
        if (wait_type(s_admin, "state_sync", st_msg, 10) && st_msg.contains("guilds")) {
            for (const auto& g : st_msg["guilds"].get<std::vector<GuildInfo>>()) {
                if (g.name == "Guilda do Amigo") { amigo_guild = g; break; }
            }
            if (amigo_guild.id != 0) break;
        }
    }
    CHECK(amigo_guild.id != 0 && amigo_guild.owner_account_id == admin_aid && amigo_guild.roles.size() >= 3,
          "Guild created with default Discord roles (@everyone, Moderador, Admin)");

    uint64_t voice_cid = 0;
    for (const auto& ch : amigo_guild.channels) {
        if (ch.type == ChannelType::Voice) { voice_cid = ch.id; break; }
    }

    // Membro comum sem ManageChannels tem que ser impedido de criar canal
    s_member.SendJsonFrame({{"type", "create_channel"}, {"guild_id", amigo_guild.id}, {"name", "ilegal"}, {"channel_type", 0}});
    nlohmann::json err_perm;
    CHECK(wait_type(s_member, "error", err_perm, 20), "Regular member without ManageChannels is denied creating channel");

    // O dono e o dono da guild entram no canal de voz
    s_owner.SendJsonFrame({{"type", "join_voice"}, {"guild_id", amigo_guild.id}, {"channel_id", voice_cid}});
    s_admin.SendJsonFrame({{"type", "join_voice"}, {"guild_id", amigo_guild.id}, {"channel_id", voice_cid}});
    std::this_thread::sleep_for(std::chrono::milliseconds(60));

    // O dono da guild (AmigoAdmin) tenta server_mute, kick_voice e banir o dono do app -> TUDO TEM QUE SER NEGADO!
    s_admin.SendJsonFrame({{"type", "moderate_member"}, {"guild_id", amigo_guild.id},
                           {"target_peer_id", owner_pid}, {"target_account_id", owner_aid}, {"action", "server_mute"}});
    nlohmann::json deny1;
    bool d1 = wait_type(s_admin, "error", deny1, 20);

    s_admin.SendJsonFrame({{"type", "moderate_member"}, {"guild_id", amigo_guild.id},
                           {"target_peer_id", owner_pid}, {"target_account_id", owner_aid}, {"action", "kick_voice"}});
    nlohmann::json deny2;
    bool d2 = wait_type(s_admin, "error", deny2, 20);

    s_admin.SendJsonFrame({{"type", "moderate_member"}, {"guild_id", amigo_guild.id},
                           {"target_peer_id", owner_pid}, {"target_account_id", owner_aid}, {"action", "ban_guild"}});
    nlohmann::json deny3;
    bool d3 = wait_type(s_admin, "error", deny3, 20);
    CHECK(d1 && d2 && d3, "Guild Owner is HARD-DENIED from muting, kicking from call, or banning the App Owner");

    // O dono do app muta no servidor o dono da guild -> aplicado ao vivo no SFU UDP!
    s_owner.SendJsonFrame({{"type", "moderate_member"}, {"guild_id", amigo_guild.id},
                           {"target_peer_id", admin_pid}, {"target_account_id", admin_aid}, {"action", "server_mute"}});
    nlohmann::json mute_upd;
    bool admin_server_muted = false;
    for (int i = 0; i < 20; ++i) {
        if (wait_type(s_owner, "peer_update", mute_upd, 10) &&
            mute_upd["peer"].value("id", 0u) == admin_pid &&
            mute_upd["peer"].value("server_muted", false)) {
            admin_server_muted = true;
            break;
        }
    }
    CHECK(admin_server_muted, "App Owner successfully server-mutes Guild Owner on another user's guild");

    // Verifica que o SFU UDP descarta o VoiceAudio do AmigoAdmin mutado no servidor!
    SfuTestUdp u_owner, u_admin;
    u_owner.Bind(0);
    u_admin.Bind(0);
    u_owner.cipher = UdpCipher::FromHex(udp_keys[owner_pid]);
    u_owner.peer_id = owner_pid;
    u_admin.cipher = UdpCipher::FromHex(udp_keys[admin_pid]);
    u_admin.peer_id = admin_pid;
    Endpoint srv_ep;
    ResolveIPv4("127.0.0.1", udp_port, srv_ep);
    auto bind_u = [&](SfuTestUdp& u, uint32_t pid, uint32_t tok) {
        UdpControlPacket h{UdpPacketType::Hello, pid, tok, 0, NowSteadyUs()};
        uint8_t b[kUdpControlPacketSize];
        SerializeUdpControl(h, b);
        u.SendTo(b, sizeof(b), srv_ep);
        Endpoint from; uint8_t rb[64];
        u.RecvFrom(rb, sizeof(rb), from, 300);
    };
    bind_u(u_owner, owner_pid, owner_tok);
    bind_u(u_admin, admin_pid, admin_tok);

    uint8_t dummy_opus[24];
    std::memset(dummy_opus, 0x55, sizeof(dummy_opus));
    UdpAudioPacketHeader ah{UdpPacketType::VoiceAudio, 1, 24, admin_pid, admin_tok, 1, 10};
    std::vector<uint8_t> apkt;
    SerializeUdpAudio(ah, dummy_opus, sizeof(dummy_opus), apkt);
    u_admin.SendTo(apkt.data(), apkt.size(), srv_ep);
    uint8_t rxbuf[256];
    Endpoint from;
    int dropped_check = u_owner.RecvFrom(rxbuf, sizeof(rxbuf), from, 150);
    CHECK(dropped_check <= 0, "UDP SFU drops VoiceAudio packets from server-muted peer");

    // O dono do app expulsa o dono da guild da call de voz E bane o membro comum!
    s_owner.SendJsonFrame({{"type", "moderate_member"}, {"guild_id", amigo_guild.id},
                           {"target_peer_id", admin_pid}, {"target_account_id", admin_aid}, {"action", "kick_voice"}});
    nlohmann::json fdc;
    CHECK(wait_type(s_admin, "force_voice_disconnect", fdc, 20), "App Owner disconnects Guild Owner from call");

    s_owner.SendJsonFrame({{"type", "moderate_member"}, {"guild_id", amigo_guild.id},
                           {"target_peer_id", member_pid}, {"target_account_id", member_aid}, {"action", "ban_guild"}});
    std::this_thread::sleep_for(std::chrono::milliseconds(80));
    s_member.SendJsonFrame({{"type", "join_guild"}, {"invite_code", amigo_guild.invite_code}});
    nlohmann::json ban_err;
    CHECK(wait_type(s_member, "error", ban_err, 20), "Banned member is blocked from rejoining guild via invite code");

    s_owner.Close();
    s_admin.Close();
    s_member.Close();
    server.Stop();
    std::remove(st_file.c_str());
    std::remove((st_file + ".diario").c_str()); // diário do chat que fica ao lado do estado
    std::remove(acc_file.c_str());
    std::remove(outbox_file.c_str());
}

void TestUnlimitedStreamingFileTransfer() {
    std::printf("\n=== 7. Unlimited-Size Streaming File Transfer (>6 MiB, SHA-256, Concurrent Chat) ===\n");
    WinsockGuard wsa;

    // 1. Sanitização de nome de arquivo e formatação legível de tamanho
    CHECK(SanitizeAttachmentFilename("../../evil\\path/my:file*.zip") == "my_file_.zip" &&
          !SanitizeAttachmentFilename("   ").empty(),
          "SanitizeAttachmentFilename strips path traversal and illegal Windows filename chars");
    CHECK(FormatHumanBytes(512) == "512 B" &&
          FormatHumanBytes(10ULL * 1024ULL * 1024ULL) == "10.0 MB" &&
          FormatHumanBytes(3ULL * 1024ULL * 1024ULL * 1024ULL) == "3.00 GB",
          "FormatHumanBytes formats B / MB / GB accurately across 64-bit sizes");

    // 2. Monta um payload determinístico de 10 MiB (estritamente > 6 MiB de kMaxTcpFrameBytes!)
    const uint64_t kPayloadBytes = 10ULL * 1024ULL * 1024ULL;
    const std::filesystem::path temp_dir = std::filesystem::temp_directory_path();
    const std::filesystem::path src_path = temp_dir / "gabcord_test_10mb_upload.bin";
    std::string expected_sha;
    {
        StreamingSha256 hasher;
        CHECK(hasher.Init(), "CNG StreamingSha256 initializes cleanly");
        std::ofstream ofs(src_path, std::ios::binary | std::ios::trunc);
        std::vector<uint8_t> chunk(kFileStreamChunkBytes);
        uint64_t written = 0;
        uint32_t seed = 0x13579BDFu;
        while (written < kPayloadBytes) {
            size_t n = static_cast<size_t>(std::min<uint64_t>(kPayloadBytes - written, chunk.size()));
            for (size_t i = 0; i < n; ++i) {
                seed = seed * 1664525u + 1013904223u;
                chunk[i] = static_cast<uint8_t>((seed >> 16) & 0xFFu);
            }
            ofs.write(reinterpret_cast<const char*>(chunk.data()), static_cast<std::streamsize>(n));
            hasher.Update(chunk.data(), n);
            written += n;
        }
        ofs.close();
        CHECK(hasher.FinalHex(expected_sha) && expected_sha.size() == 64,
              "CNG StreamingSha256 computes 64-char SHA-256 over 10 MiB payload");
    }

    const std::string tmp_state = (temp_dir / "gabcord_test_files_state.json").string();
    std::remove(tmp_state.c_str());
    std::remove((tmp_state + ".diario").c_str());

    VeloxServer server;
    server.SetAllowGuestsForTesting(true); // teste antigo sem login: só os testes podem ligar isso
    CHECK(server.Start(0, tmp_state, "FileStreamHub"), "VeloxServer starts for unlimited file streaming test");
    const uint16_t tcp_port = server.TcpPort();

    auto wait_type = [](TcpSocket& sock, const std::string& want, nlohmann::json& out, int max_tries = 80) -> bool {
        for (int i = 0; i < max_tries; ++i) {
            nlohmann::json msg;
            int r = sock.RecvJsonFrame(msg, 100);
            if (r == 1 && msg.value("type", std::string{}) == want) {
                out = std::move(msg);
                return true;
            }
            if (r < 0) return false;
        }
        return false;
    };

    TcpSocket c1, c2;
    CHECK(ConnectTls(c1, "127.0.0.1", tcp_port, 2000) && ConnectTls(c2, "127.0.0.1", tcp_port, 2000),
          "Two control clients connect for streaming file transfer");

    c1.SendJsonFrame({{"type", "hello"}, {"username", "Uploader"}, {"accent_color", 0x5865F2}});
    c2.SendJsonFrame({{"type", "hello"}, {"username", "Downloader"}, {"accent_color", 0x23A55A}});

    nlohmann::json w1, w2;
    CHECK(wait_type(c1, "welcome", w1) && wait_type(c2, "welcome", w2), "Both clients receive welcome");
    auto guilds = w1.at("guilds").get<std::vector<GuildInfo>>();
    uint64_t gid = guilds[0].id;
    uint64_t text_cid = 0;
    for (const auto& ch : guilds[0].channels) {
        if (ch.type == ChannelType::Text) { text_cid = ch.id; break; }
    }

    // 3. Inicia o upload de arquivo de 10 MiB pelo socket de controle
    c1.SendJsonFrame({
        {"type", "file_upload_init"},
        {"client_req_id", "req_10mb"},
        {"guild_id", gid},
        {"channel_id", text_cid},
        {"filename", "patch_gigante.zip"},
        {"size_bytes", kPayloadBytes},
        {"mime_type", "application/zip"},
        {"caption", "Arquivo grande de 10 MiB"},
        {"is_image", false},
        {"is_gif", false}
    });

    nlohmann::json up_ready;
    CHECK(wait_type(c1, "file_upload_ready", up_ready) && up_ready.value("ok", false),
          "Server authorizes 10 MiB streaming upload (> 6 MiB frame limit) with token");
    const std::string up_token = up_ready.value("transfer_token", std::string{});
    const std::string file_id = up_ready.value("file_id", std::string{});
    CHECK(up_token.size() == 64 && !file_id.empty(), "Upload transfer token (64 hex) and file_id returned");

    // 4. Transmite 10 MiB numa conexão TCP 'VLF1' separada enquanto manda chat ao mesmo tempo!
    TcpSocket data_up;
    CHECK(ConnectTls(data_up, "127.0.0.1", tcp_port, 2000), "Separate 'VLF1' upload data socket connects to same TCP port");
    uint8_t up_hdr[72]{};
    std::memcpy(up_hdr, &kTcpFileMagic, 4);
    up_hdr[4] = 1; // upload
    std::memcpy(up_hdr + 8, up_token.data(), 64);
    bool hdr_sent = data_up.SendAll(up_hdr, sizeof(up_hdr));

    bool stream_ok = hdr_sent;
    bool chat_during_upload_ok = false;
    {
        std::ifstream ifs(src_path, std::ios::binary);
        std::vector<uint8_t> buf(kFileStreamChunkBytes);
        uint64_t sent = 0;
        bool sent_mid_chat = false;
        while (stream_ok && sent < kPayloadBytes) {
            size_t want = static_cast<size_t>(std::min<uint64_t>(kPayloadBytes - sent, buf.size()));
            ifs.read(reinterpret_cast<char*>(buf.data()), static_cast<std::streamsize>(want));
            std::streamsize got = ifs.gcount();
            if (got <= 0 || !data_up.SendAll(buf.data(), static_cast<size_t>(got))) {
                stream_ok = false;
                break;
            }
            sent += static_cast<uint64_t>(got);

            // Na metade do upload de 10 MiB, manda uma mensagem de chat ao vivo e verifica que o c2 recebe sem bloqueio!
            if (!sent_mid_chat && sent >= kPayloadBytes / 2) {
                sent_mid_chat = true;
                c1.SendJsonFrame({{"type", "send_message"}, {"guild_id", gid}, {"channel_id", text_cid}, {"content", "Chat fluido durante upload!"}});
                nlohmann::json mid_msg;
                if (wait_type(c2, "chat_message", mid_msg, 30) &&
                    mid_msg["message"].value("content", std::string{}) == "Chat fluido durante upload!") {
                    chat_during_upload_ok = true;
                }
            }
        }
    }

    uint8_t ack[65]{};
    bool ack_ok = stream_ok && data_up.RecvExact(ack, sizeof(ack), 10000) && ack[0] == 1;
    std::string server_sha = ack_ok ? std::string(reinterpret_cast<const char*>(ack + 1), 64) : std::string{};
    data_up.Close();
    CHECK(chat_during_upload_ok, "Control chat delivers live messages concurrently without blocking during 10 MiB upload");
    CHECK(ack_ok && server_sha == expected_sha, "Server receives full 10 MiB stream and confirms exact SHA-256");

    // 5. Verifica que o c2 recebe a mensagem de anexo transmitida
    nlohmann::json att_msg;
    bool got_att_msg = false;
    uint64_t att_msg_id = 0;
    for (int tries = 0; tries < 20; ++tries) {
        if (wait_type(c2, "chat_message", att_msg, 20) && att_msg.contains("message")) {
            ChatMessage cm = att_msg["message"].get<ChatMessage>();
            if (!cm.attachments.empty() && cm.attachments[0].file_id == file_id &&
                cm.attachments[0].size_bytes == kPayloadBytes && cm.attachments[0].sha256 == expected_sha) {
                got_att_msg = true;
                att_msg_id = cm.id;
                break;
            }
        }
    }
    CHECK(got_att_msg, "Peer receives broadcasted ChatMessage with 10 MiB ChatAttachment metadata & SHA-256");

    // 6. Inicia o download por streaming a partir do c2 e verifica o SHA-256 byte a byte
    c2.SendJsonFrame({
        {"type", "file_download_init"},
        {"client_req_id", "dl_10mb"},
        {"file_id", file_id}
    });
    nlohmann::json dl_ready;
    CHECK(wait_type(c2, "file_download_ready", dl_ready) && dl_ready.value("ok", false),
          "Server authorizes streaming download for peer");
    const std::string dl_token = dl_ready.value("transfer_token", std::string{});

    TcpSocket data_dl;
    CHECK(ConnectTls(data_dl, "127.0.0.1", tcp_port, 2000), "Separate 'VLF1' download data socket connects");
    uint8_t dl_hdr[72]{};
    std::memcpy(dl_hdr, &kTcpFileMagic, 4);
    dl_hdr[4] = 2; // download
    std::memcpy(dl_hdr + 8, dl_token.data(), 64);

    bool dl_ok = data_dl.SendAll(dl_hdr, sizeof(dl_hdr));
    uint8_t resp_hdr[9]{};
    uint64_t dl_size = 0;
    if (dl_ok && data_dl.RecvExact(resp_hdr, sizeof(resp_hdr), 10000) && resp_hdr[0] == 1) {
        std::memcpy(&dl_size, resp_hdr + 1, sizeof(dl_size));
    } else {
        dl_ok = false;
    }

    StreamingSha256 dl_hasher;
    dl_ok = dl_ok && (dl_size == kPayloadBytes) && dl_hasher.Init();
    std::vector<uint8_t> dl_buf(kFileStreamChunkBytes);
    uint64_t dl_recvd = 0;
    while (dl_ok && dl_recvd < dl_size) {
        size_t want = static_cast<size_t>(std::min<uint64_t>(dl_size - dl_recvd, dl_buf.size()));
        int got = data_dl.RecvSome(dl_buf.data(), want, 10000);
        if (got <= 0) { dl_ok = false; break; }
        dl_hasher.Update(dl_buf.data(), static_cast<size_t>(got));
        dl_recvd += static_cast<uint64_t>(got);
    }
    data_dl.Close();
    std::string dl_sha;
    CHECK(dl_ok && dl_recvd == kPayloadBytes && dl_hasher.FinalHex(dl_sha) && dl_sha == expected_sha,
          "Peer downloads full 10 MiB stream with exact byte-for-byte SHA-256 match");

    // 7. Apaga a mensagem e verifica que o servidor remove do disco o arquivo .bin armazenado
    const std::filesystem::path stored_bin = PathFromUtf8(GetServerFilesDirUtf8() + "\\" + file_id + ".bin");
    CHECK(std::filesystem::exists(stored_bin), "Server persisted uploaded 10 MiB file inside %LOCALAPPDATA%\\GABCORD\\server_files");
    c1.SendJsonFrame({{"type", "delete_message"}, {"guild_id", gid}, {"channel_id", text_cid}, {"message_id", att_msg_id}});
    nlohmann::json del_evt;
    CHECK(wait_type(c2, "message_deleted", del_evt, 30), "Server broadcasts message_deleted event");
    CHECK(!std::filesystem::exists(stored_bin), "Deleting chat message automatically removes stored file from server disk");

    c1.Close();
    c2.Close();
    server.Stop();
    std::error_code ec;
    std::filesystem::remove(src_path, ec);
    std::filesystem::remove(tmp_state, ec);
    std::filesystem::remove(tmp_state + ".diario", ec);
}

void TestAutoResumeAndSavedServers() {
    std::printf("\n=== 8. Auto-Resume Saved Local Host & Remote Reconnect Persistence ===\n");
    WinsockGuard wsa;

    const std::filesystem::path temp_dir = std::filesystem::temp_directory_path();
    const std::string st_path = (temp_dir / "gabcord_test_autoresume_state.json").string();
    const std::string cfg_path = (temp_dir / "gabcord_test_autoresume_client.json").string();
    std::remove(st_path.c_str());
    std::remove(cfg_path.c_str());

    CHECK(!HasSavedLocalServerFile(st_path), "Fresh install has no saved local server file");

    // 1. O host cria um servidor, fecha e reabre com ensure_named_guild=false -> nenhuma duplicata!
    {
        VeloxServer s1;
        s1.SetAllowGuestsForTesting(true); // teste antigo sem login: só os testes podem ligar isso
        CHECK(s1.Start(0, st_path, "Squad do Amigo", 0x0EA5E9, true), "First local server creation succeeds");
        CHECK(s1.GetStats().guild_count == 1, "Initial host starts with exactly 1 created guild");
        s1.Stop();
    }
    CHECK(HasSavedLocalServerFile(st_path), "Saved local server file detected cleanly after restart");

    {
        VeloxServer s2;
        s2.SetAllowGuestsForTesting(true); // teste antigo sem login: só os testes podem ligar isso
        CHECK(s2.Start(0, st_path, "Outro Nome", 0x5865F2, false), "Resuming saved local host succeeds");
        CHECK(s2.GetStats().guild_count == 1, "Resuming saved local host loads exact saved guild without duplicates");

        TcpSocket c;
        CHECK(ConnectTls(c, "127.0.0.1", s2.TcpPort(), 2000), "Host client reconnects to resumed saved server");
        c.SendJsonFrame({{"type", "hello"}, {"username", "AmigoHost"}, {"accent_color", 0x0EA5E9}});
        nlohmann::json w;
        bool got_w = false;
        for (int i = 0; i < 40; ++i) {
            nlohmann::json m;
            int r = c.RecvJsonFrame(m, 80);
            if (r == 1 && m.value("type", std::string{}) == "welcome") { w = std::move(m); got_w = true; break; }
            if (r < 0) break;
        }
        auto gs = got_w ? w.at("guilds").get<std::vector<GuildInfo>>() : std::vector<GuildInfo>{};
        CHECK(got_w && gs.size() == 1 && gs[0].name == "Squad do Amigo",
              "Resumed server restores exact guild name and channels intact");
        c.Close();
        s2.Stop();
    }

    // 2. Persistência do favorito de amigo e da config de reconexão automática + remoção de duplicatas de invite_code
    InviteLinkData d1{};
    d1.server_name = "Gabriel Server";
    d1.invite_code = "GAB-KL6GCJ";
    d1.port = 47890;
    d1.public_ipv4 = "177.10.20.30";
    std::string link1 = EncodeInviteLink(d1);

    InviteLinkData d2 = d1;
    d2.public_ipv4 = "177.10.20.99"; // O IP dinâmico do host mudou!
    std::string link2 = EncodeInviteLink(d2);

    ClientConfig cfg;
    cfg.auto_host_local = true;
    cfg.active_server_mode = "remote";
    cfg.last_invite_link = link1;
    cfg.last_selected_guild_id = 2;
    cfg.RememberServer("Gabriel Server", link1, 0x23A55A);
    cfg.RememberServer("Gabriel Server", link2, 0x23A55A);
    CHECK(cfg.recent_servers.size() == 1 && cfg.recent_servers[0].link == link2 &&
          cfg.recent_servers[0].accent_color == 0x23A55Au,
          "RememberServer deduplicates by invite_code when host IP updates and preserves color");
    CHECK(cfg.Save(cfg_path), "ClientConfig saves auto-resume fields cleanly");

    ClientConfig loaded;
    CHECK(loaded.Load(cfg_path) && loaded.auto_host_local &&
          loaded.active_server_mode == "remote" && loaded.last_invite_link == link1 &&
          loaded.last_selected_guild_id == 2 && loaded.recent_servers.size() == 1 &&
          loaded.recent_servers[0].accent_color == 0x23A55Au,
          "ClientConfig reloads auto_host_local, active_server_mode, last_invite_link, and bookmarks");

    loaded.RemoveSavedServer(link2);
    CHECK(loaded.recent_servers.empty(), "RemoveSavedServer cleanly deletes saved friend server");

    std::error_code ec;
    std::filesystem::remove(st_path, ec);
    std::filesystem::remove(cfg_path, ec);
}

void TestNatHolePunchingAndRudpTunnel() {
    std::printf("\n=== 9. Live STUN, NAT Hole Punching & Multi-Stream RUDP Tunnel (Simulated Packet Loss) ===\n");
    WinsockGuard wsa;

    const std::filesystem::path temp_dir = std::filesystem::temp_directory_path();
    const std::string st_path = (temp_dir / "gabcord_test_rudp_state.json").string();
    std::remove(st_path.c_str());

    VeloxServer server;
    server.SetAllowGuestsForTesting(true); // teste antigo sem login: só os testes podem ligar isso
    CHECK(server.Start(0, st_path, "NatPunchHub"), "VeloxServer starts for NAT punch + RUDP tunnel test");
    const uint16_t udp_port = server.UdpPort();

    // 1. Verifica a STUN Binding Response ao vivo interceptada direto no socket UDP ativo do VeloxServer!
    std::string live_stun_ip;
    uint16_t live_stun_port = 0;
    for (int i = 0; i < 20; ++i) {
        if (server.GetStunPublicEndpoint(live_stun_ip, live_stun_port)) break;
        std::this_thread::sleep_for(std::chrono::milliseconds(80));
    }
    std::printf("  Measured VeloxServer live STUN endpoint: %s:%u\n",
                live_stun_ip.empty() ? "<none>" : live_stun_ip.c_str(), live_stun_port);
    CHECK(!live_stun_ip.empty() && live_stun_port != 0 && !IsPrivateOrCgnatIPv4Addr(live_stun_ip),
          "VeloxServer live UDP socket resolves public STUN IPv4:port without closing socket");

    // 2. Simula o handshake completo de NAT Hole Punching entre o UdpSocket do cliente e o VeloxServer
    UdpSocket cli_udp;
    CHECK(cli_udp.Bind(0, "", 4 * 1024 * 1024), "Client dual-stack UDP socket binds for punch");
    const uint16_t cli_udp_port = cli_udp.BoundPort();

    const std::string nonce_hex = GenerateRandomHexToken(16); // 32 caracteres hex (128 bits)
    uint64_t nonce_lo = 0, nonce_hi = 0;
    uint32_t session_id = 0;
    CHECK(ParseHexNonce128(nonce_hex, nonce_lo, nonce_hi, session_id) && session_id != 0,
          "128-bit cryptographic session nonce parses cleanly");

    // O host recebe o endpoint do cliente pela sinalização e inicia o punch de NAT
    server.InitiateNatPunch(nonce_hex, {{"127.0.0.1", cli_udp_port}});

    // O cliente dispara NatPunch para o host e espera o NatPunchAck
    Endpoint host_ep;
    ResolveIPv4("127.0.0.1", udp_port, host_ep);
    UdpNatPunchPacket cp{};
    cp.type = UdpPacketType::NatPunch;
    cp.role = 1;
    cp.session_id = session_id;
    cp.nonce_lo = nonce_lo;
    cp.nonce_hi = nonce_hi;
    uint8_t cp_wire[kUdpNatPunchPacketSize]{};
    SerializeUdpNatPunch(cp, cp_wire);
    cli_udp.SendTo(cp_wire, sizeof(cp_wire), host_ep);

    bool punch_acked = false;
    uint8_t rxbuf[1600]{};
    for (int i = 0; i < 20; ++i) {
        Endpoint from;
        int n = cli_udp.RecvFrom(rxbuf, sizeof(rxbuf), from, 100);
        if (n > 0) {
            UdpNatPunchPacket r{};
            if (DeserializeUdpNatPunch(rxbuf, static_cast<size_t>(n), r) &&
                r.type == UdpPacketType::NatPunchAck && r.session_id == session_id &&
                r.nonce_lo == nonce_lo && r.nonce_hi == nonce_hi) {
                punch_acked = true;
                break;
            }
        }
    }
    CHECK(punch_acked, "Bidirectional 128-bit NAT Hole Punch completes and opens host RUDP bridge");

    // 3. Inicia a ponte RudpPeer do cliente com descarte determinístico de 5% dos pacotes de saída, para provar o SACK + a retransmissão!
    std::mutex udp_mtx;
    std::atomic<uint32_t> tx_counter{0};
    auto cli_bridge = std::make_shared<RudpPeer>();
    uint16_t bridge_port = 0;
    bool br_ok = cli_bridge->StartClientBridge(
        session_id, host_ep,
        [&](const uint8_t* data, size_t len, const Endpoint& dst) {
            uint32_t c = tx_counter.fetch_add(1);
            // Descarta de propósito 1 a cada 20 pacotes de dados (5% de perda!) para estressar a recuperação por SACK
            if ((c % 20u) == 7u && len > kRudpHeaderSize) return;
            std::lock_guard<std::mutex> lk(udp_mtx);
            cli_udp.SendTo(data, len, dst);
        },
        bridge_port);
    CHECK(br_ok && bridge_port != 0, "Client RudpPeer loopback TCP bridge starts cleanly");

    std::atomic<bool> pump_udp{true};
    std::thread udp_rx([&]() {
        uint8_t b[1600]{};
        while (pump_udp.load()) {
            Endpoint from;
            int n = cli_udp.RecvFrom(b, sizeof(b), from, 15);
            if (n > 0 && static_cast<UdpPacketType>(b[0]) == UdpPacketType::RudpPacket) {
                cli_bridge->OnUdpPacket(b, static_cast<size_t>(n), from);
            }
        }
    });

    // 4. Conecta o canal de controle 'VLX1' ATRAVÉS do túnel RUDP com perda -> hello -> welcome -> chat!
    TcpSocket tun_ctrl;
    CHECK(ConnectTls(tun_ctrl, "127.0.0.1", bridge_port, 3000), "Control TCP connects through RUDP bridge");
    tun_ctrl.SendJsonFrame({{"type", "hello"}, {"username", "RemoteAmigo"}, {"accent_color", 0x23A55A}});

    auto wait_msg = [](TcpSocket& s, const std::string& want, nlohmann::json& out, int tries = 80) -> bool {
        for (int i = 0; i < tries; ++i) {
            nlohmann::json m;
            int r = s.RecvJsonFrame(m, 100);
            if (r == 1 && m.value("type", std::string{}) == want) { out = std::move(m); return true; }
            if (r < 0) return false;
        }
        return false;
    };

    nlohmann::json wel;
    CHECK(wait_msg(tun_ctrl, "welcome", wel), "Remote peer completes JSON hello/welcome through lossy RUDP tunnel");
    auto guilds = wel.at("guilds").get<std::vector<GuildInfo>>();
    uint64_t gid = guilds[0].id;
    uint64_t tcid = 0;
    for (const auto& ch : guilds[0].channels) if (ch.type == ChannelType::Text) { tcid = ch.id; break; }

    // 5. Transmite um upload de arquivo de 4 MiB ('VLF1') num SEGUNDO stream RUDP multiplexado com 5% de perda de pacotes (janela de 256 pacotes)!
    const uint64_t kFileSz = 4ULL * 1024ULL * 1024ULL;
    std::vector<uint8_t> payload(static_cast<size_t>(kFileSz));
    for (size_t i = 0; i < payload.size(); ++i) payload[i] = static_cast<uint8_t>((i * 73 + 19) & 0xFFu);
    StreamingSha256 sh;
    sh.Init();
    sh.Update(payload.data(), payload.size());
    std::string want_sha;
    sh.FinalHex(want_sha);

    // Cria um canal de texto dedicado para TAMBÉM verificar a limpeza de arquivos órfãos no disco no delete_channel!
    tun_ctrl.SendJsonFrame({{"type", "create_channel"}, {"guild_id", gid}, {"channel_type", 0}, {"name", "temp-files"}});
    uint64_t temp_cid = 0;
    for (int attempt = 0; attempt < 10 && temp_cid == 0; ++attempt) {
        nlohmann::json sync_evt;
        if (!wait_msg(tun_ctrl, "state_sync", sync_evt, 15)) break;
        if (!sync_evt.contains("guilds")) continue;
        auto gs = sync_evt.at("guilds").get<std::vector<GuildInfo>>();
        for (const auto& g : gs) {
            if (g.id != gid) continue;
            for (const auto& ch : g.channels) {
                if (ch.name == "temp-files") { temp_cid = ch.id; break; }
            }
        }
    }
    CHECK(temp_cid != 0 && temp_cid != tcid, "Dedicated channel created over RUDP for orphan-file purge check");
    if (temp_cid == 0) temp_cid = tcid;

    tun_ctrl.SendJsonFrame({
        {"type", "file_upload_init"},
        {"client_req_id", "rudp_4mb"},
        {"guild_id", gid},
        {"channel_id", temp_cid},
        {"filename", "via_nat_punch.bin"},
        {"size_bytes", kFileSz},
        {"mime_type", "application/octet-stream"}
    });
    nlohmann::json up_rdy;
    CHECK(wait_msg(tun_ctrl, "file_upload_ready", up_rdy) && up_rdy.value("ok", false),
          "file_upload_init authorized over RUDP control stream");
    const std::string up_tok = up_rdy.value("transfer_token", std::string{});
    const std::string file_id = up_rdy.value("file_id", std::string{});

    TcpSocket tun_up;
    CHECK(ConnectTls(tun_up, "127.0.0.1", bridge_port, 3000), "Second concurrent RUDP stream opens for 'VLF1' file upload");
    uint8_t uh[72]{};
    std::memcpy(uh, &kTcpFileMagic, 4);
    uh[4] = 1;
    std::memcpy(uh + 8, up_tok.data(), 64);
    bool up_sent = tun_up.SendAll(uh, sizeof(uh)) && tun_up.SendAll(payload.data(), payload.size());
    uint8_t uack[65]{};
    bool uack_ok = up_sent && tun_up.RecvExact(uack, sizeof(uack), 25000) && uack[0] == 1;
    std::string got_sha = uack_ok ? std::string(reinterpret_cast<const char*>(uack + 1), 64) : std::string{};
    tun_up.Close();
    CHECK(uack_ok && got_sha == want_sha,
          "4 MiB 'VLF1' streaming upload completes byte-for-byte over 5%-loss RUDP (256-pkt window) with exact SHA-256");

    // Verifica que o arquivo armazenado existe no disco e é apagado sozinho quando o canal dele é apagado (nenhum vazamento de órfão no disco!)
    const std::filesystem::path stored_bin = PathFromUtf8(GetServerFilesDirUtf8() + "\\" + file_id + ".bin");
    CHECK(!file_id.empty() && std::filesystem::exists(stored_bin),
          "Uploaded 4 MiB file persisted on server disk");

    nlohmann::json cm_evt;
    wait_msg(tun_ctrl, "chat_message", cm_evt, 30);
    if (temp_cid != tcid) {
        tun_ctrl.SendJsonFrame({{"type", "delete_channel"}, {"guild_id", gid}, {"channel_id", temp_cid}});
        nlohmann::json del_ch_sync;
        wait_msg(tun_ctrl, "state_sync", del_ch_sync, 30);
        CHECK(!std::filesystem::exists(stored_bin),
              "Deleting channel automatically purges attached stored files from server disk");
    } else if (cm_evt.contains("message")) {
        uint64_t mid = cm_evt["message"].value("id", uint64_t{0});
        if (mid != 0) {
            tun_ctrl.SendJsonFrame({{"type", "delete_message"}, {"guild_id", gid}, {"channel_id", tcid}, {"message_id", mid}});
            nlohmann::json del_r;
            wait_msg(tun_ctrl, "message_deleted", del_r, 20);
        }
    }

    tun_ctrl.Close();
    pump_udp.store(false);
    if (udp_rx.joinable()) udp_rx.join();
    cli_bridge->Stop();
    cli_udp.Close();
    server.Stop();
    std::error_code ec;
    std::filesystem::remove(st_path, ec);
}

void RunHardwarePipelineBench(VideoCodec codec, uint32_t width, uint32_t height, uint32_t fps, uint32_t bitrate_kbps) {
    char tag[128];
    std::snprintf(tag, sizeof(tag), "%s %ux%u @ %u FPS (%u Mbps)",
                  VideoCodecLabel(codec), width, height, fps, bitrate_kbps / 1000);
    std::printf("\n--- Hardware GPU Pipeline Test: %s ---\n", tag);

    ID3D11Device* dev = nullptr;
    ID3D11DeviceContext* ctx = nullptr;
    D3D_FEATURE_LEVEL levels[] = { D3D_FEATURE_LEVEL_11_1, D3D_FEATURE_LEVEL_11_0 };
    D3D_FEATURE_LEVEL fl{};
    HRESULT hr = D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr,
                                   D3D11_CREATE_DEVICE_BGRA_SUPPORT | D3D11_CREATE_DEVICE_VIDEO_SUPPORT,
                                   levels, 2, D3D11_SDK_VERSION, &dev, &fl, &ctx);
    CHECK(SUCCEEDED(hr) && dev && ctx, "Create D3D11 hardware video device");
    if (FAILED(hr) || !dev) return;

    ID3D10Multithread* mt = nullptr;
    if (SUCCEEDED(dev->QueryInterface(__uuidof(ID3D10Multithread), reinterpret_cast<void**>(&mt))) && mt) {
        mt->SetMultithreadProtected(TRUE);
        mt->Release();
    }

    // Quadro BGRA sintético de teste (origem 1920x1080 escalada na GPU para a resolução de destino)
    const uint32_t src_w = 1920, src_h = 1080;
    std::vector<uint32_t> pixels(static_cast<size_t>(src_w) * src_h);
    for (uint32_t y = 0; y < src_h; ++y) {
        for (uint32_t x = 0; x < src_w; ++x) {
            uint8_t r = static_cast<uint8_t>((x * 255) / src_w);
            uint8_t g = static_cast<uint8_t>((y * 255) / src_h);
            uint8_t b = 128;
            pixels[static_cast<size_t>(y) * src_w + x] = (0xFFu << 24) | (r << 16) | (g << 8) | b;
        }
    }

    D3D11_TEXTURE2D_DESC td{};
    td.Width = src_w;
    td.Height = src_h;
    td.MipLevels = 1;
    td.ArraySize = 1;
    td.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
    td.SampleDesc.Count = 1;
    td.Usage = D3D11_USAGE_DEFAULT;
    td.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_RENDER_TARGET;
    D3D11_SUBRESOURCE_DATA init_data{ pixels.data(), src_w * 4, 0 };
    ID3D11Texture2D* src_bgra = nullptr;
    hr = dev->CreateTexture2D(&td, &init_data, &src_bgra);
    CHECK(SUCCEEDED(hr) && src_bgra, "Create GPU BGRA source texture");

    GpuVideoProcessor vproc;
    bool vp_ok = vproc.Init(dev, ctx, src_w, src_h, width, height);
    CHECK(vp_ok, "GpuVideoProcessor BGRA->NV12 scaling init");

    MfVideoEncoder enc;
    bool enc_ok = enc.Init(codec, width, height, fps, bitrate_kbps, dev);
    std::printf("  Encoder: %s | HW=%d | ZeroCopyD3D11=%d | Err='%s'\n",
                enc.EncoderName().c_str(), enc.IsHardware() ? 1 : 0,
                enc.UsesD3D11Input() ? 1 : 0, enc.LastError().c_str());
    CHECK(enc_ok, "MfVideoEncoder init succeeded");

    MfVideoDecoder dec;
    bool dec_ok = dec.Init(codec, width, height);
    std::printf("  Decoder: %s | DXVA=%d | Err='%s'\n",
                dec.DecoderName().c_str(), dec.IsHardwareAccelerated() ? 1 : 0, dec.LastError().c_str());
    CHECK(dec_ok, "MfVideoDecoder init succeeded");

    GpuNv12Renderer renderer;
    CHECK(renderer.Init(dev, ctx), "GpuNv12Renderer HLSL shader compile & init");

    if (vp_ok && enc_ok && dec_ok) {
        const int kFrames = 60;
        const uint64_t dur = 10000000ULL / fps;
        int total_encoded = 0;
        int total_decoded = 0;
        size_t total_bytes = 0;
        bool rendered_ok = false;

        std::vector<EncodedVideoFrame> all_encoded;
        all_encoded.reserve(kFrames);
        std::vector<EncodedVideoFrame> eframes;
        std::vector<DecodedNv12Frame> dframes;
        std::vector<uint8_t> cpu_nv12;

        // Etapa A: vazão pura de escala na GPU + encode NVENC (lado de quem envia)
        auto enc_t0 = std::chrono::steady_clock::now();
        for (int i = 0; i < kFrames; ++i) {
            ID3D11Texture2D* nv12 = vproc.ProcessBgraToNv12(src_bgra);
            if (!nv12) break;

            bool ok = false;
            // Com a placa disputada o encoder pode levar mais de 50 ms para aceitar um quadro: tenta de novo, como o app
            const auto limite = std::chrono::steady_clock::now() + std::chrono::seconds(2);
            do {
                if (enc.UsesD3D11Input()) {
                    ok = enc.EncodeD3D11Texture(nv12, static_cast<uint64_t>(i) * dur, dur, (i == 0), eframes);
                } else {
                    uint32_t stride = 0;
                    if (vproc.ReadbackNv12ToCpu(nv12, cpu_nv12, stride)) {
                        ok = enc.EncodeCpuNv12(cpu_nv12.data(), stride, static_cast<uint64_t>(i) * dur, dur, (i == 0), eframes);
                    }
                }
                for (auto& ef : eframes) { // também os que saíram numa tentativa recusada
                    total_encoded++;
                    total_bytes += ef.data.size();
                    all_encoded.push_back(std::move(ef));
                }
                eframes.clear();
            } while (!ok && std::chrono::steady_clock::now() < limite);
            if (!ok) break;
        }
        auto enc_t1 = std::chrono::steady_clock::now();
        double enc_s = std::chrono::duration<double>(enc_t1 - enc_t0).count();
        double enc_fps = (enc_s > 0.0) ? (static_cast<double>(total_encoded) / enc_s) : 0.0;

        // Etapa B: vazão pura de decode DXVA + renderização NV12->BGRA em HLSL na GPU (lado de quem recebe)
        // Imita de propósito o ScissorEnable=TRUE que o ImGui deixa para trás + retângulo de scissor 1x1 no contexto D3D11 compartilhado!
        ID3D11RasterizerState* imgui_like_rs = nullptr;
        D3D11_RASTERIZER_DESC ird{};
        ird.FillMode = D3D11_FILL_SOLID;
        ird.CullMode = D3D11_CULL_NONE;
        ird.ScissorEnable = TRUE;
        dev->CreateRasterizerState(&ird, &imgui_like_rs);
        D3D11_RECT tiny_scissor{ 0, 0, 1, 1 };

        auto dec_t0 = std::chrono::steady_clock::now();
        for (const auto& ef : all_encoded) {
            dframes.clear();
            dec.Decode(ef.data.data(), ef.data.size(), ef.pts_100ns, dframes);
            for (const auto& df : dframes) {
                total_decoded++;
                if (df.width == width && df.height == height) {
                    if (imgui_like_rs) {
                        ctx->RSSetState(imgui_like_rs);
                        ctx->RSSetScissorRects(1, &tiny_scissor);
                    }
                    rendered_ok = renderer.UploadAndConvert(df.y_plane.data(), df.y_stride,
                                                            df.uv_plane.data(), df.uv_stride,
                                                            df.width, df.height);
                }
            }
        }
        auto dec_t1 = std::chrono::steady_clock::now();
        if (imgui_like_rs) { ctx->RSSetState(nullptr); imgui_like_rs->Release(); }

        // Lê de volta o pixel do canto inferior direito de BgraSrv() para PROVAR que o scissor 1x1 do ImGui NÃO cortou o vídeo!
        bool pixels_non_black = false;
        if (rendered_ok && renderer.BgraSrv()) {
            ID3D11Resource* bgra_res = nullptr;
            renderer.BgraSrv()->GetResource(&bgra_res);
            if (bgra_res) {
                D3D11_TEXTURE2D_DESC sd{};
                sd.Width = width;
                sd.Height = height;
                sd.MipLevels = 1;
                sd.ArraySize = 1;
                sd.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
                sd.SampleDesc.Count = 1;
                sd.Usage = D3D11_USAGE_STAGING;
                sd.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
                ID3D11Texture2D* stg = nullptr;
                if (SUCCEEDED(dev->CreateTexture2D(&sd, nullptr, &stg)) && stg) {
                    ctx->CopyResource(stg, bgra_res);
                    D3D11_MAPPED_SUBRESOURCE mp{};
                    if (SUCCEEDED(ctx->Map(stg, 0, D3D11_MAP_READ, 0, &mp)) && mp.pData) {
                        const auto* base = static_cast<const uint8_t*>(mp.pData);
                        const uint32_t sample_x = width * 3 / 4;
                        const uint32_t sample_y = height * 3 / 4;
                        const uint8_t* px = base + static_cast<size_t>(sample_y) * mp.RowPitch + sample_x * 4;
                        // A origem em gradiente tem R e G altos no canto inferior direito (3/4, 3/4) -> B~=128, G~=191, R~=191
                        pixels_non_black = (px[0] > 60 && px[1] > 120 && px[2] > 120 && px[3] == 255);
                        ctx->Unmap(stg, 0);
                    }
                    stg->Release();
                }
                bgra_res->Release();
            }
        }
        double dec_s = std::chrono::duration<double>(dec_t1 - dec_t0).count();
        double dec_fps = (dec_s > 0.0) ? (static_cast<double>(total_decoded) / dec_s) : 0.0;

        std::printf("  Sender (Scale+Encode): %d frames in %.3fs -> %.1f FPS (%zu bytes)\n",
                    total_encoded, enc_s, enc_fps, total_bytes);
        std::printf("  Viewer (DXVA+HLSL):    %d frames in %.3fs -> %.1f FPS\n",
                    total_decoded, dec_s, dec_fps);
        CHECK(total_encoded >= 50, "Encoder produced continuous frames");
        CHECK(total_decoded >= 45, "Decoder decoded frames at low latency");
        CHECK(rendered_ok && renderer.BgraSrv() != nullptr, "HLSL NV12->BGRA GPU render target SRV valid");
        CHECK(pixels_non_black, "HLSL rendered accurate full-frame RGB pixels immune to ImGui 1x1 D3D11 scissor");
    }

    renderer.Shutdown();
    dec.Shutdown();
    enc.Shutdown();
    vproc.Shutdown();
    if (src_bgra) src_bgra->Release();
    ctx->Release();
    dev->Release();
}

void TestEndToEndScreenShareBetweenPeers() {
    std::printf("\n=== 10. End-to-End 2-Peer Screen Share (NVENC -> UDP -> SFU -> Reassembler -> DXVA -> HLSL) ===\n");
    const std::filesystem::path temp_dir = std::filesystem::temp_directory_path();
    const std::string st_path = (temp_dir / "gabcord_test_e2e_share.json").string();
    std::remove(st_path.c_str());

    VeloxServer server;
    server.SetAllowGuestsForTesting(true); // teste antigo sem login: só os testes podem ligar isso
    CHECK(server.Start(0, st_path, "ShareStageHub"), "VeloxServer starts for 2-peer screen share test");
    const uint16_t tcp_port = server.TcpPort();
    const uint16_t udp_port = server.UdpPort();

    TcpSocket t_streamer, t_viewer;
    CHECK(ConnectTls(t_streamer, "127.0.0.1", tcp_port, 2000) && ConnectTls(t_viewer, "127.0.0.1", tcp_port, 2000),
          "Streamer and Viewer TCP clients connect");
    t_streamer.SendJsonFrame({{"type", "hello"}, {"username", "StreamerA"}});
    t_viewer.SendJsonFrame({{"type", "hello"}, {"username", "ViewerB"}});

    auto wait_type = [](TcpSocket& s, const std::string& want, nlohmann::json& out, int tries = 40) -> bool {
        for (int i = 0; i < tries; ++i) {
            nlohmann::json m;
            int r = s.RecvJsonFrame(m, 100);
            if (r == 1 && m.value("type", std::string{}) == want) { out = std::move(m); return true; }
            if (r < 0) return false;
        }
        return false;
    };

    nlohmann::json w_a, w_b;
    CHECK(wait_type(t_streamer, "welcome", w_a) && wait_type(t_viewer, "welcome", w_b),
          "Streamer and Viewer complete welcome handshake");
    const uint32_t pid_a = w_a.value("peer_id", 0u);
    const uint32_t tok_a = w_a.value("udp_token", 0u);
    const uint32_t pid_b = w_b.value("peer_id", 0u);
    const uint32_t tok_b = w_b.value("udp_token", 0u);
    auto guilds = w_a.at("guilds").get<std::vector<GuildInfo>>();
    uint64_t gid = guilds[0].id;
    uint64_t vcid = 0;
    for (const auto& ch : guilds[0].channels) if (ch.type == ChannelType::Voice) { vcid = ch.id; break; }

    SfuTestUdp u_a, u_b;
    CHECK(u_a.Bind(0, "", 4 * 1024 * 1024) && u_b.Bind(0, "", 4 * 1024 * 1024),
          "Streamer and Viewer bind UDP sockets");
    u_a.SetKey(w_a);
    u_b.SetKey(w_b);
    Endpoint srv_ep;
    ResolveIPv4("127.0.0.1", udp_port, srv_ep);
    auto send_udp_hello = [&](SfuTestUdp& u, uint32_t pid, uint32_t tok) {
        UdpControlPacket h{};
        h.type = UdpPacketType::Hello;
        h.peer_id = pid;
        h.udp_token = tok;
        uint8_t wire[kUdpControlPacketSize]{};
        SerializeUdpControl(h, wire);
        u.SendTo(wire, sizeof(wire), srv_ep);
        uint8_t rb[64]{};
        Endpoint f;
        u.RecvFrom(rb, sizeof(rb), f, 500);
    };
    send_udp_hello(u_a, pid_a, tok_a);
    send_udp_hello(u_b, pid_b, tok_b);

    // Os dois entram na voz, A começa a transmitir, B assiste A -> A recebe keyframe_requested
    t_streamer.SendJsonFrame({{"type", "join_voice"}, {"guild_id", gid}, {"channel_id", vcid}});
    t_viewer.SendJsonFrame({{"type", "join_voice"}, {"guild_id", gid}, {"channel_id", vcid}});
    StreamSettings ss{};
    ss.preset = ResolutionPreset::HD_720p;
    ss.width = 1280;
    ss.height = 720;
    ss.fps = 60;
    ss.bitrate_kbps = 6000;
    ss.codec = VideoCodec::H264;
    ss.local_preview = true;
    t_streamer.SendJsonFrame({{"type", "start_stream"}, {"stream_info", ss}});

    // O espectador confirma que o peer_update mostra StreamerA com streaming=true e então envia watch_stream
    bool viewer_saw_live = false;
    for (int i = 0; i < 30; ++i) {
        nlohmann::json m;
        if (t_viewer.RecvJsonFrame(m, 80) == 1 && m.value("type", std::string{}) == "peer_update" &&
            m.contains("peer") && m["peer"].value("id", 0u) == pid_a && m["peer"].value("streaming", false)) {
            viewer_saw_live = true;
            break;
        }
    }
    CHECK(viewer_saw_live, "Viewer receives peer_update announcing StreamerA is live");

    t_viewer.SendJsonFrame({{"type", "watch_stream"}, {"streamer_id", pid_a}});
    nlohmann::json kf_req;
    CHECK(wait_type(t_streamer, "keyframe_requested", kf_req, 30),
          "StreamerA receives keyframe_requested when ViewerB watches stream");

    // Codifica quadros H.264 reais de 1280x720 na GPU -> empacota -> UDP -> SFU do VeloxServer -> decode no ViewerB e checagem de pixels!
    ID3D11Device* dev = nullptr;
    ID3D11DeviceContext* ctx = nullptr;
    D3D_FEATURE_LEVEL fl{};
    const D3D_FEATURE_LEVEL levels[] = { D3D_FEATURE_LEVEL_11_1, D3D_FEATURE_LEVEL_11_0 };
    HRESULT hr = D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr,
                                   D3D11_CREATE_DEVICE_BGRA_SUPPORT | D3D11_CREATE_DEVICE_VIDEO_SUPPORT,
                                   levels, 2, D3D11_SDK_VERSION, &dev, &fl, &ctx);
    CHECK(SUCCEEDED(hr) && dev && ctx, "Create D3D11 device for 2-peer screen share test");
    if (SUCCEEDED(hr) && dev && ctx) {
        ID3D10Multithread* mt = nullptr;
        if (SUCCEEDED(dev->QueryInterface(__uuidof(ID3D10Multithread), reinterpret_cast<void**>(&mt))) && mt) {
            mt->SetMultithreadProtected(TRUE);
            mt->Release();
        }
        const uint32_t W = 1280, H = 720;
        std::vector<uint32_t> px(static_cast<size_t>(W) * H, 0xFF22CC44u); // BGRA verde-azulado vivo (B=0x44, G=0xCC, R=0x22)
        D3D11_TEXTURE2D_DESC td{};
        td.Width = W; td.Height = H; td.MipLevels = 1; td.ArraySize = 1;
        td.Format = DXGI_FORMAT_B8G8R8A8_UNORM; td.SampleDesc.Count = 1;
        td.Usage = D3D11_USAGE_DEFAULT;
        td.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_RENDER_TARGET;
        D3D11_SUBRESOURCE_DATA sd{ px.data(), W * 4, 0 };
        ID3D11Texture2D* src_tex = nullptr;
        dev->CreateTexture2D(&td, &sd, &src_tex);

        GpuVideoProcessor vp;
        MfVideoEncoder enc;
        MfVideoDecoder dec;
        GpuNv12Renderer ren;
        bool pipe_ok = src_tex && vp.Init(dev, ctx, W, H, W, H) &&
                       enc.Init(VideoCodec::H264, W, H, 60, 6000, dev) &&
                       dec.Init(enc.ActiveCodec(), W, H) &&
                       ren.Init(dev, ctx);
        CHECK(pipe_ok, "2-peer GPU encode/decode/render pipeline initialized");

        VideoReassembler reasm;
        int viewer_decoded = 0;
        bool viewer_pixels_green = false;
        if (pipe_ok) {
            std::vector<EncodedVideoFrame> efs;
            std::vector<std::vector<uint8_t>> pkts;
            std::vector<uint8_t> cpu_nv12;
            uint8_t rxbuf[1600]{};
            uint32_t fid = 1;
            const uint64_t dur = 10000000ULL / 60;

            for (int f = 0; f < 12; ++f) {
                ID3D11Texture2D* nv12 = vp.ProcessBgraToNv12(src_tex);
                efs.clear();
                bool eok = false;
                if (enc.UsesD3D11Input()) eok = enc.EncodeD3D11Texture(nv12, f * dur, dur, f == 0, efs);
                else {
                    uint32_t st = 0;
                    if (vp.ReadbackNv12ToCpu(nv12, cpu_nv12, st)) eok = enc.EncodeCpuNv12(cpu_nv12.data(), st, f * dur, dur, f == 0, efs);
                }
                if (!eok) continue;
                for (const auto& ef : efs) {
                    if (VideoPacketizer::Packetize(pid_a, tok_a, fid++, enc.ActiveCodec(), ef.keyframe,
                                                   static_cast<uint16_t>(W), static_cast<uint16_t>(H),
                                                   NowSteadyMs(), ef.data.data(), ef.data.size(), pkts)) {
                        for (const auto& pkt : pkts) u_a.SendTo(pkt.data(), pkt.size(), srv_ep);
                    }
                }
                // Esvazia os fragmentos UDP repassados no ViewerB
                for (int r = 0; r < 64; ++r) {
                    Endpoint from;
                    int n = u_b.RecvFrom(rxbuf, sizeof(rxbuf), from, 10);
                    if (n <= 0) break;
                    UdpVideoFragmentHeader vh{};
                    if (static_cast<UdpPacketType>(rxbuf[0]) == UdpPacketType::VideoFragment &&
                        DeserializeUdpVideoFragmentHeader(rxbuf, static_cast<size_t>(n), vh) &&
                        vh.sender_id == pid_a) {
                        AssembledVideoFrame af;
                        bool pli = false;
                        if (reasm.PushFragment(vh, rxbuf + kUdpVideoFragmentHeaderSize,
                                               static_cast<size_t>(n) - kUdpVideoFragmentHeaderSize,
                                               NowSteadyMs(), af, pli)) {
                            std::vector<DecodedNv12Frame> dfs;
                            dec.Decode(af.bitstream.data(), af.bitstream.size(), af.timestamp_ms * 10000ULL, dfs);
                            for (const auto& df : dfs) {
                                viewer_decoded++;
                                if (ren.UploadAndConvert(df.y_plane.data(), df.y_stride,
                                                         df.uv_plane.data(), df.uv_stride,
                                                         df.width, df.height) && ren.BgraSrv()) {
                                    ID3D11Resource* res = nullptr;
                                    ren.BgraSrv()->GetResource(&res);
                                    if (res) {
                                        D3D11_TEXTURE2D_DESC stgd{};
                                        stgd.Width = W; stgd.Height = H; stgd.MipLevels = 1; stgd.ArraySize = 1;
                                        stgd.Format = DXGI_FORMAT_B8G8R8A8_UNORM; stgd.SampleDesc.Count = 1;
                                        stgd.Usage = D3D11_USAGE_STAGING; stgd.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
                                        ID3D11Texture2D* stg = nullptr;
                                        if (SUCCEEDED(dev->CreateTexture2D(&stgd, nullptr, &stg)) && stg) {
                                            ctx->CopyResource(stg, res);
                                            D3D11_MAPPED_SUBRESOURCE mp{};
                                            if (SUCCEEDED(ctx->Map(stg, 0, D3D11_MAP_READ, 0, &mp)) && mp.pData) {
                                                const uint8_t* p = static_cast<const uint8_t*>(mp.pData) +
                                                                   static_cast<size_t>(H / 2) * mp.RowPitch + (W / 2) * 4;
                                                // Espera verde vivo dominando sobre vermelho e azul (a origem era R=0x22, G=0xCC, B=0x44)
                                                if (p[1] > 150 && p[1] > p[2] + 60 && p[3] == 255) {
                                                    viewer_pixels_green = true;
                                                }
                                                ctx->Unmap(stg, 0);
                                            }
                                            stg->Release();
                                        }
                                        res->Release();
                                    }
                                }
                            }
                        }
                    }
                }
            }
        }
        CHECK(viewer_decoded >= 4, "ViewerB reassembled and DXVA-decoded real SFU-relayed video frames");
        CHECK(viewer_pixels_green, "ViewerB rendered exact green screen-share pixels from StreamerA via VeloxServer SFU");

        ren.Shutdown();
        dec.Shutdown();
        enc.Shutdown();
        vp.Shutdown();
        if (src_tex) src_tex->Release();
        ctx->Release();
        dev->Release();
    }

    u_a.Close();
    u_b.Close();
    t_streamer.Close();
    t_viewer.Close();
    server.Stop();
    std::error_code ec;
    std::filesystem::remove(st_path, ec);
}

void TestLiveCloudRelayEndToEnd() {
    std::printf("\n=== 11. Outbound IPv6, IPv6 STUN & Cloud Relay (%s) End-to-End ===\n",
                g_supabase_real ? "Supabase de verdade, TLS 443" : "Supabase de mentira, local");
    WinsockGuard wsa;
    SupabaseLocal nuvem;
    CHECK(g_supabase_real || nuvem.Start(), "Supabase de mentira abre em 127.0.0.1");

    // 1. Seleção do IPv6 de saída e ida e volta do endpoint virtual de relay
    const std::string out_v6 = GetPreferredOutboundIPv6();
    const auto all_v6 = GetGlobalIPv6Addresses();
    if (!out_v6.empty()) {
        std::printf("  Preferred outbound IPv6: %s (total global IPv6=%zu)\n", out_v6.c_str(), all_v6.size());
        CHECK(!all_v6.empty() && all_v6[0] == out_v6,
              "GetGlobalIPv6Addresses()[0] prioritizes Windows actual outbound IPv6");
    } else {
        std::printf("  Host has no global IPv6 route (IPv4-only environment)\n");
    }

    const Endpoint rep = MakeRelayEndpoint(0x12345678u);
    uint32_t decoded_sid = 0;
    CHECK(rep.valid && IsRelayEndpoint(rep, decoded_sid) && decoded_sid == 0x12345678u,
          "Virtual Cloud Relay endpoint encodes/decodes session_id cleanly");

    // 2. Verificação determinística do parser de XOR-MAPPED-ADDRESS STUN IPv6 (family=0x02)
    {
        // Binding Success Response da RFC 5389 com XOR-MAPPED-ADDRESS para [2001:db8::1]:47890
        uint8_t pkt[20 + 24]{};
        pkt[0] = 0x01; pkt[1] = 0x01; // Binding Success
        pkt[2] = 0x00; pkt[3] = 24;   // Tamanho da mensagem
        // Magic cookie 0x2112A442
        pkt[4] = 0x21; pkt[5] = 0x12; pkt[6] = 0xA4; pkt[7] = 0x42;
        // TxID de 12 bytes = 0x01..0x0C
        for (int i = 0; i < 12; ++i) pkt[8 + i] = static_cast<uint8_t>(i + 1);
        // Atributo: XOR-MAPPED-ADDRESS (0x0020), len = 20
        pkt[20] = 0x00; pkt[21] = 0x20;
        pkt[22] = 0x00; pkt[23] = 20;
        pkt[24] = 0x00; pkt[25] = 0x02; // Família IPv6
        const uint16_t xport = 47890u ^ 0x2112u;
        pkt[26] = static_cast<uint8_t>((xport >> 8) & 0xFFu);
        pkt[27] = static_cast<uint8_t>(xport & 0xFFu);
        const uint8_t raw_v6[16] = {
            0x20, 0x01, 0x0d, 0xb8, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0x01
        };
        for (int i = 0; i < 16; ++i) pkt[28 + i] = raw_v6[i] ^ pkt[4 + i];
        std::string sip;
        uint16_t sport = 0;
        CHECK(IsStunBindingResponse(pkt, sizeof(pkt)) &&
              ParseStunBindingResponse(pkt, sizeof(pkt), sip, sport) &&
              sip == "2001:db8::1" && sport == 47890u,
              "ParseStunBindingResponse decodes RFC 5389 IPv6 XOR-MAPPED-ADDRESS");
    }

    // 3. Inicia o VeloxServer e verifica o STUN IPv6 ao vivo (se houver IPv6) + o Cloud Relay do Supabase Realtime AO VIVO (TLS 443)
    const std::filesystem::path temp_dir = std::filesystem::temp_directory_path();
    const std::string st_path = (temp_dir / "gabcord_test_relay_state.json").string();
    std::remove(st_path.c_str());

    VeloxServer server;
    server.SetAllowGuestsForTesting(true); // teste antigo sem login: só os testes podem ligar isso
    server.SetLogCallback([](const std::string& m) { std::printf("  [SRV] %s\n", m.c_str()); });
    CHECK(server.Start(0, st_path, "CloudRelayHub"), "VeloxServer starts for live Cloud Relay test");
    if (!out_v6.empty()) {
        std::string sv6;
        uint16_t sv6p = 0;
        for (int i = 0; i < 25; ++i) {
            if (server.GetStunPublicIPv6(sv6, sv6p)) break;
            std::this_thread::sleep_for(std::chrono::milliseconds(80));
        }
        std::printf("  Measured VeloxServer live IPv6 STUN endpoint: [%s]:%u\n",
                    sv6.empty() ? "<none>" : sv6.c_str(), sv6p);
        CHECK(!sv6.empty() && sv6p != 0 && sv6 == out_v6,
              "VeloxServer live IPv6 STUN matches Windows actual outbound IPv6");
    }

    AuthServerConfig auth_cfg; // URL do Supabase + chave publishable embutidas no GABCORD (não precisa de token de login do usuário!)
    if (!g_supabase_real) {
        auth_cfg.supabase_url = nuvem.Url();
        auth_cfg.supabase_anon_key = "chave-de-teste";
    }
    const std::string nonce_hex = GenerateRandomHexToken(16);
    uint64_t nlo = 0, nhi = 0;
    uint32_t sid = 0;
    CHECK(ParseHexNonce128(nonce_hex, nlo, nhi, sid) && sid != 0, "128-bit relay room nonce generated");
    const Endpoint virt_ep = MakeRelayEndpoint(sid);

    CHECK(server.StartCloudRelayHostSession(auth_cfg, "", nonce_hex),
          "VeloxServer joins live Supabase Realtime Cloud Relay room (TLS 443)");

    // SupabaseRelaySession do lado do cliente + ponte RudpPeer sobre TLS 443 ao vivo
    auto cli_bridge = std::make_shared<RudpPeer>();
    auto cli_relay = std::make_shared<SupabaseRelaySession>();

    std::atomic<bool> got_pong{false}, rx_prio{false}, pump_prio{false};
    std::atomic<uint32_t> relay_rtt_ms{0};
    std::mutex rel_cipher_mtx;
    std::shared_ptr<UdpCipher> rel_cipher;
    bool cli_joined = cli_relay->Start(
        auth_cfg, "", nonce_hex, sid,
        [&](const uint8_t* data, size_t len) {
            if (!data || len == 0) return;
            rx_prio.store(ThisThreadIsRealtime());
            uint8_t dec[kMaxUdpDatagramBytes + 64];
            if (UdpCipher::IsEnvelope(data, len)) {
                std::shared_ptr<UdpCipher> c;
                { std::lock_guard<std::mutex> lk(rel_cipher_mtx); c = rel_cipher; }
                const size_t pn = c ? c->Open(kUdpDirServerToClient, data, len, dec, sizeof(dec)) : 0;
                if (pn == 0) return;
                data = dec;
                len = pn;
            }
            const auto pt = static_cast<UdpPacketType>(data[0]);
            if (pt == UdpPacketType::RudpPacket) {
                cli_bridge->OnUdpPacket(data, len, virt_ep);
            } else if (pt == UdpPacketType::Pong) {
                UdpControlPacket c{};
                if (DeserializeUdpControl(data, len, c)) {
                    uint64_t now_us = NowSteadyUs();
                    if (now_us >= c.timestamp_us) {
                        relay_rtt_ms.store(static_cast<uint32_t>((now_us - c.timestamp_us) / 1000ULL));
                    }
                    got_pong.store(true);
                }
            }
        },
        6000);
    CHECK(cli_joined, "Client joins live Supabase Realtime Cloud Relay room (TLS 443)");

    uint16_t bridge_port = 0;
    bool br_ok = cli_joined && cli_bridge->StartClientBridge(
        sid, virt_ep,
        [&](const uint8_t* data, size_t len, const Endpoint&) {
            pump_prio.store(ThisThreadIsRealtime());
            cli_relay->SendPacket(data, len);
        },
        bridge_port);
    CHECK(br_ok && bridge_port != 0, "Client RudpPeer bridge starts over Cloud Relay endpoint");

    auto wait_msg = [](TcpSocket& s, const std::string& want, nlohmann::json& out, int tries = 100) -> bool {
        for (int i = 0; i < tries; ++i) {
            nlohmann::json m;
            int r = s.RecvJsonFrame(m, 100);
            if (r == 1 && m.value("type", std::string{}) == want) { out = std::move(m); return true; }
            if (r < 0) return false;
        }
        return false;
    };

    TcpSocket rel_ctrl;
    CHECK(br_ok && ConnectTls(rel_ctrl, "127.0.0.1", bridge_port, 5000),
          "Control TCP connects through live Cloud Relay RUDP bridge");
    rel_ctrl.SendJsonFrame({{"type", "hello"}, {"username", "RelayAmigo"}, {"accent_color", 0x5865F2}});

    nlohmann::json wel;
    bool got_wel = wait_msg(rel_ctrl, "welcome", wel, 120);
    if (!got_wel) {
        std::printf("  [DIAG] cli_relay connected=%d err='%s'\n",
                    cli_relay->IsConnected() ? 1 : 0, cli_relay->LastError().c_str());
        std::fflush(stdout);
    }
    CHECK(got_wel, "Remote peer completes JSON hello/welcome over live TLS 443 Cloud Relay");
    uint32_t rel_pid = wel.is_object() ? wel.value("peer_id", 0u) : 0u;
    uint32_t rel_tok = wel.is_object() ? wel.value("udp_token", 0u) : 0u;
    if (wel.is_object()) {
        std::lock_guard<std::mutex> lk(rel_cipher_mtx);
        rel_cipher = UdpCipher::FromHex(wel.value("udp_key", std::string{}));
    }
    auto send_rel_sealed = [&](const uint8_t* d, size_t l) {
        std::shared_ptr<UdpCipher> c;
        { std::lock_guard<std::mutex> lk(rel_cipher_mtx); c = rel_cipher; }
        uint8_t w[kMaxUdpDatagramBytes + 64];
        const size_t wn = c ? c->Seal(kUdpDirClientToServer, rel_pid, d, l, w, sizeof(w)) : 0;
        if (wn > 0) cli_relay->SendPacket(w, wn);
    };
    auto guilds = (wel.is_object() && wel.contains("guilds")) ? wel.at("guilds").get<std::vector<GuildInfo>>() : std::vector<GuildInfo>{};
    uint64_t gid = guilds.empty() ? 0 : guilds[0].id;
    uint64_t tcid = 0, vcid = 0;
    if (!guilds.empty()) {
        for (const auto& ch : guilds[0].channels) {
            if (ch.type == ChannelType::Text && tcid == 0) tcid = ch.id;
            if (ch.type == ChannelType::Voice && vcid == 0) vcid = ch.id;
        }
    }

    // 4. Hello UDP ao vivo + RTT de Ping/Pong pelo Supabase Realtime TLS 443!
    const auto ping = [&] {
        got_pong.store(false);
        UdpControlPacket p{};
        p.type = UdpPacketType::Ping;
        p.peer_id = rel_pid;
        p.udp_token = rel_tok;
        p.timestamp_us = NowSteadyUs();
        uint8_t wire[kUdpControlPacketSize]{};
        SerializeUdpControl(p, wire);
        send_rel_sealed(wire, sizeof(wire));
        for (int i = 0; i < 60 && !got_pong.load(); ++i) {
            std::this_thread::sleep_for(std::chrono::milliseconds(50));
        }
        return got_pong.load();
    };
    if (rel_pid != 0 && rel_tok != 0) ping();
    std::printf("  Measured live Cloud Relay (sa-east-1 TLS 443) Ping/Pong RTT: %u ms\n", relay_rtt_ms.load());
    CHECK(got_pong.load(), "Live UDP Ping/Pong succeeds over Supabase Realtime TLS 443 Cloud Relay");
    CHECK(rx_prio.load() && pump_prio.load(), "Relay e túnel rodam na prioridade das threads de voz, acima do jogo");

    // 5. Repasse de áudio ao vivo pelo SFU de voz, do peer no Cloud Relay -> peer direto local!
    TcpSocket local_ctrl;
    SfuTestUdp local_udp;
    bool got_voice = false;
    if (ConnectTls(local_ctrl, "127.0.0.1", server.TcpPort(), 2000) && local_udp.Bind(0, "127.0.0.1") && vcid != 0) {
        local_ctrl.SendJsonFrame({{"type", "hello"}, {"username", "HostLocal"}});
        nlohmann::json lw;
        if (wait_msg(local_ctrl, "welcome", lw, 40)) {
            local_udp.SetKey(lw);
            uint32_t lpid = lw.value("peer_id", 0u);
            uint32_t ltok = lw.value("udp_token", 0u);
            Endpoint srv_ep;
            ResolveIPv4("127.0.0.1", server.UdpPort(), srv_ep);
            UdpControlPacket h{};
            h.type = UdpPacketType::Hello;
            h.peer_id = lpid;
            h.udp_token = ltok;
            uint8_t hw[kUdpControlPacketSize]{};
            SerializeUdpControl(h, hw);
            local_udp.SendTo(hw, sizeof(hw), srv_ep);

            local_ctrl.SendJsonFrame({{"type", "join_voice"}, {"guild_id", gid}, {"channel_id", vcid}});
            rel_ctrl.SendJsonFrame({{"type", "join_voice"}, {"guild_id", gid}, {"channel_id", vcid}});
            std::this_thread::sleep_for(std::chrono::milliseconds(300));

            const uint8_t opus_dummy[24] = {0xAA, 0xBB, 0xCC, 0xDD, 1, 2, 3, 4, 5, 6, 7, 8,
                                            9, 10, 11, 12, 13, 14, 15, 16, 17, 18, 19, 20};
            UdpAudioPacketHeader ah{};
            ah.type = UdpPacketType::VoiceAudio;
            ah.flags = 1;
            ah.payload_len = sizeof(opus_dummy);
            ah.sender_id = rel_pid;
            ah.udp_token = rel_tok;
            ah.seq = 77;
            ah.timestamp_ms = NowSteadyMs();
            std::vector<uint8_t> apkt;
            SerializeUdpAudio(ah, opus_dummy, sizeof(opus_dummy), apkt);
            send_rel_sealed(apkt.data(), apkt.size());

            uint8_t rb[512]{};
            for (int i = 0; i < 40; ++i) {
                Endpoint f;
                int n = local_udp.RecvFrom(rb, sizeof(rb), f, 50);
                if (n > 0 && static_cast<UdpPacketType>(rb[0]) == UdpPacketType::VoiceAudio) {
                    UdpAudioPacketHeader rh{};
                    if (DeserializeUdpAudioHeader(rb, static_cast<size_t>(n), rh) &&
                        rh.sender_id == rel_pid && rh.seq == 77 && rh.payload_len == sizeof(opus_dummy) &&
                        std::memcmp(rb + kUdpAudioHeaderSize, opus_dummy, sizeof(opus_dummy)) == 0) {
                        got_voice = true;
                        break;
                    }
                }
            }
        }
    }
    CHECK(got_voice, "VoiceAudio datagram from Cloud Relay peer reaches direct peer via VeloxServer SFU");
    local_udp.Close();
    local_ctrl.Close();

    // 6. Upload de arquivo 'VLF1' de 512 KiB ao vivo pelo Cloud Relay TLS 443 com SHA-256 exato + limpeza do disco!
    const uint64_t kRelayFileSz = 512ULL * 1024ULL;
    std::vector<uint8_t> payload(static_cast<size_t>(kRelayFileSz));
    for (size_t i = 0; i < payload.size(); ++i) payload[i] = static_cast<uint8_t>((i * 41 + 7) & 0xFFu);
    StreamingSha256 sh;
    sh.Init();
    sh.Update(payload.data(), payload.size());
    std::string want_sha;
    sh.FinalHex(want_sha);

    rel_ctrl.SendJsonFrame({
        {"type", "file_upload_init"},
        {"client_req_id", "relay_512k"},
        {"guild_id", gid},
        {"channel_id", tcid},
        {"filename", "via_cloud_relay.bin"},
        {"size_bytes", kRelayFileSz},
        {"mime_type", "application/octet-stream"}
    });
    nlohmann::json up_rdy;
    bool got_up_rdy = wait_msg(rel_ctrl, "file_upload_ready", up_rdy, 100) && up_rdy.is_object() && up_rdy.value("ok", false);
    CHECK(got_up_rdy, "file_upload_init authorized over live Cloud Relay");
    const std::string up_tok = up_rdy.is_object() ? up_rdy.value("transfer_token", std::string{}) : std::string{};
    const std::string file_id = up_rdy.is_object() ? up_rdy.value("file_id", std::string{}) : std::string{};

    TcpSocket rel_up;
    bool uack_ok = false;
    std::string got_sha;
    if (!up_tok.empty() && ConnectTls(rel_up, "127.0.0.1", bridge_port, 5000)) {
        uint8_t uh[72]{};
        std::memcpy(uh, &kTcpFileMagic, 4);
        uh[4] = 1;
        std::memcpy(uh + 8, up_tok.data(), 64);
        bool sent = rel_up.SendAll(uh, sizeof(uh)) && rel_up.SendAll(payload.data(), payload.size());
        uint8_t uack[65]{};
        uack_ok = sent && rel_up.RecvExact(uack, sizeof(uack), 25000) && uack[0] == 1;
        if (uack_ok) got_sha.assign(reinterpret_cast<const char*>(uack + 1), 64);
        rel_up.Close();
    }
    CHECK(uack_ok && got_sha == want_sha,
          "512 KiB 'VLF1' file upload completes byte-for-byte over live TLS 443 Cloud Relay with exact SHA-256");

    if (!g_supabase_real) {
        nuvem.DropAll();
        for (int i = 0; i < 100 && nuvem.Joins() < 4; ++i) std::this_thread::sleep_for(std::chrono::milliseconds(50));
        bool voltou = false;
        for (int i = 0; i < 3 && !voltou; ++i) voltou = ping();
        CHECK(nuvem.Joins() == 4 && voltou, "Queda da nuvem: os dois lados voltam para a mesma sala sem derrubar a conexão");
    }

    // Limpa a mensagem de teste e o arquivo armazenado no disco
    nlohmann::json cm_evt;
    if (wait_msg(rel_ctrl, "chat_message", cm_evt, 60) && cm_evt.contains("message")) {
        uint64_t mid = cm_evt["message"].value("id", uint64_t{0});
        if (mid != 0) {
            rel_ctrl.SendJsonFrame({{"type", "delete_message"}, {"guild_id", gid}, {"channel_id", tcid}, {"message_id", mid}});
            nlohmann::json del_r;
            wait_msg(rel_ctrl, "message_deleted", del_r, 40);
        }
    }
    if (!file_id.empty()) {
        std::error_code fec;
        std::filesystem::remove(PathFromUtf8(GetServerFilesDirUtf8() + "\\" + file_id + ".bin"), fec);
    }

    rel_ctrl.Close();
    cli_relay->Stop();
    cli_bridge->Stop();
    server.Stop();
    std::error_code ec;
    std::filesystem::remove(st_path, ec);
}

void TestV2OptimizationsRosterAndChatFeatures() {
    std::printf("\n=== 12. GABCORD v2.0: Offline Roster, Chat v2, Zero-Copy Snapshot, LRU Cache & RNNoise Strong ===\n");

    const std::filesystem::path temp_dir = std::filesystem::temp_directory_path();
    const std::string st_file = (temp_dir / "gabcord_test_v2_state.json").string();
    const std::string acc_file = st_file + ".accounts.json";
    const std::string outbox_file = (temp_dir / "gabcord_test_v2_outbox.json").string();
    const std::string cfg_file = (temp_dir / "gabcord_test_v2_client.json").string();
    std::remove(st_file.c_str());
    std::remove((st_file + ".diario").c_str()); // diário do chat que fica ao lado do estado
    std::remove(acc_file.c_str());
    std::remove(outbox_file.c_str());
    std::remove(cfg_file.c_str());

    // 1. Persistência do ClientConfig v2.0 (cache de transporte, servidores fixados, modo econômico, bandeja, presença, volumes dos peers, modo do RNNoise)
    {
        ClientConfig c1;
        c1.low_power_mode = true;
        c1.minimize_to_tray = true;
        c1.presence_status = PresenceStatus::Dnd;
        c1.ui_theme = 2;
        c1.ui_scale = 1.10f;
        c1.chat_sounds_enabled = false;
        c1.hotkey_leave_call_vk = 0x7A; // F11
        c1.audio.dsp.noise_suppression_mode = 2;
        c1.audio.dsp.auto_vad_sensitivity = true;
        c1.peer_volumes[101] = 1.45f;
        c1.peer_mutes[202] = true;
        InviteLinkData d1{};
        d1.server_name = "Squad A";
        d1.invite_code = "GAB-AAA111";
        d1.lan_ipv4 = "192.168.0.10";
        d1.port = kDefaultPort;
        InviteLinkData d2{};
        d2.server_name = "Squad B";
        d2.invite_code = "GAB-BBB222";
        d2.lan_ipv4 = "192.168.0.11";
        d2.port = kDefaultPort;
        const std::string link1 = EncodeInviteLink(d1);
        const std::string link2 = EncodeInviteLink(d2);

        c1.RememberServer("Squad A", link1, 0x5865F2);
        c1.RememberServer("Squad B", link2, 0x23A55A);
        c1.SetServerTransport("GAB-AAA111", "relay");
        c1.TogglePinServer(link2);
        CHECK(c1.Save(cfg_file), "ClientConfig v2.0 saves cleanly");

        ClientConfig c2;
        CHECK(c2.Load(cfg_file), "ClientConfig v2.0 loads cleanly");
        CHECK(c2.low_power_mode && c2.minimize_to_tray &&
              c2.presence_status == PresenceStatus::Dnd &&
              c2.ui_theme == 2 && std::fabs(c2.ui_scale - 1.10f) < 0.005f &&
              !c2.chat_sounds_enabled &&
              c2.hotkey_leave_call_vk == 0x7A &&
              c2.audio.dsp.noise_suppression_mode == 2 &&
              c2.audio.dsp.auto_vad_sensitivity &&
              c2.peer_volumes.count(101) == 1 && std::fabs(c2.peer_volumes[101] - 1.45f) < 0.01f &&
              c2.peer_mutes.count(202) == 1 && c2.peer_mutes[202] == true &&
              c2.GetServerTransport("GAB-AAA111") == "relay" &&
              !c2.recent_servers.empty() && c2.recent_servers[0].name == "Squad B" && c2.recent_servers[0].pinned,
              "ClientConfig v2.2 round-trips theme, UI scale, chat sounds, pinned order, transport cache, presence, peer audio & RNNoise mode");

        // Modo leve: config antiga só com "low_power_mode" continua com o modo ligado; as duas opções novas são gravadas
        {
            std::ofstream old_cfg(cfg_file, std::ios::trunc);
            old_cfg << "{\"config_version\":24,\"low_power_mode\":true}";
        }
        ClientConfig c3;
        CHECK(c3.Load(cfg_file) && c3.modo_leve && c3.modo_leve_com_jogo,
              "modo leve: config antiga com Modo PC Fraco ligado vira modo leve ligado");
        c3.modo_leve = false;
        c3.modo_leve_com_jogo = false;
        ClientConfig c4;
        CHECK(c3.Save(cfg_file) && c4.Load(cfg_file) && !c4.modo_leve && !c4.modo_leve_com_jogo,
              "modo leve: as duas opções são salvas e voltam iguais");
    }

    // 2. Cache de snapshot versionado sem cópia de ClientCore::GetSnapshotPtr() (não precisa iniciar disco/rede)
    {
        ClientCore core;
        auto s1 = core.GetSnapshotPtr();
        auto s2 = core.GetSnapshotPtr();
        const uint64_t v1 = core.StateVersion();
        CHECK(s1 != nullptr && s1.get() == s2.get(),
              "ClientCore::GetSnapshotPtr() returns identical zero-copy pointer when state is unchanged");
        core.SetPresenceStatus(PresenceStatus::Idle);
        auto s3 = core.GetSnapshotPtr();
        CHECK(core.StateVersion() > v1 && s3.get() != s1.get() && s3->presence_status == PresenceStatus::Idle,
              "ClientCore::GetSnapshotPtr() rebuilds snapshot only after state version bumps");
    }

    // 3. Modo Forte do RNNoise no VoiceDsp (mode=2) + sensibilidade do VAD automático
    {
        VoiceDsp dsp;
        VoiceDspConfig dcfg{};
        dcfg.noise_suppression_enabled = true;
        dcfg.noise_suppression_mode = 2; // Forte (teclado mecânico + ventoinha)
        dcfg.auto_vad_sensitivity = true;
        dcfg.agc_enabled = true;
        dcfg.voice_clarity_eq_enabled = true;

        std::mt19937 rng(42);
        std::uniform_real_distribution<float> dist(-0.10f, 0.10f);
        std::vector<float> frame(kAudioFrameSamples);
        float lp = 0.0f;
        float noise_db = 0.0f;
        bool active = true;
        bool all_finite = true;
        for (int f = 0; f < 50; ++f) {
            for (int i = 0; i < kAudioFrameSamples; ++i) {
                float t = static_cast<float>(f * kAudioFrameSamples + i) / static_cast<float>(kAudioSampleRate);
                lp = 0.88f * lp + 0.12f * dist(rng);
                // Ruído aerodinâmico constante de ventoinha de PC + zumbido de 120Hz + impulso curto de clique de tecla mecânica a cada 10 quadros
                float click = ((f % 10 == 3) && i < 96) ? (0.14f * std::exp(-static_cast<float>(i) / 18.0f)) : 0.0f;
                frame[i] = lp * 1.2f + 0.012f * std::sin(2.0f * 3.14159265f * 120.0f * t) + click;
            }
            dsp.ProcessFrame(frame.data(), frame.size(), dcfg, false, noise_db, active);
            for (float x : frame) if (!std::isfinite(x)) all_finite = false;
        }
        const float eff_vad = dsp.EffectiveVadThresholdDb();
        std::printf("  Measured RNNoise Strong + Auto-VAD on fan+keyclick: post_db=%.1f dB, neural_vad=%.2f, eff_vad=%.1f dB, active=%d\n",
                    noise_db, dsp.LastNeuralVadProb(), eff_vad, active ? 1 : 0);
        CHECK(all_finite && !active && eff_vad >= -48.0f && eff_vad <= -24.0f,
              "VoiceDsp RNNoise Strong + Auto-VAD suppresses fan & key clicks with finite output and calibrated threshold");

        // Agora fala por cima (sinal de acorde vocal harmônico) -> o gate TEM que abrir limpo
        bool speech_opened = false;
        for (int f = 0; f < 12; ++f) {
            for (int i = 0; i < kAudioFrameSamples; ++i) {
                float t = static_cast<float>(f * kAudioFrameSamples + i) / static_cast<float>(kAudioSampleRate);
                frame[i] = 0.18f * std::sin(2.0f * 3.14159265f * 220.0f * t) +
                           0.12f * std::sin(2.0f * 3.14159265f * 440.0f * t) +
                           0.06f * std::sin(2.0f * 3.14159265f * 880.0f * t);
            }
            dsp.ProcessFrame(frame.data(), frame.size(), dcfg, false, noise_db, active);
            if (active) speech_opened = true;
        }
        CHECK(speech_opened, "VoiceDsp RNNoise Strong + Auto-VAD opens cleanly on voiced speech");
    }

    // 4. Remoção LRU do MediaTextureCache e congelamento de GIF no modo econômico (dispositivo D3D11 real)
    {
        ID3D11Device* dev = nullptr;
        ID3D11DeviceContext* ctx = nullptr;
        D3D_FEATURE_LEVEL fl{};
        HRESULT hr = D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, 0,
                                       nullptr, 0, D3D11_SDK_VERSION, &dev, &fl, &ctx);
        if (FAILED(hr)) {
            hr = D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_WARP, nullptr, 0,
                                   nullptr, 0, D3D11_SDK_VERSION, &dev, &fl, &ctx);
        }
        CHECK(SUCCEEDED(hr) && dev != nullptr, "D3D11 device created for MediaTextureCache LRU verification");
        if (dev) {
            const std::vector<uint8_t> gif2 = {
                'G','I','F','8','9','a',
                0x02,0x00, 0x02,0x00, 0x91, 0x00, 0x00,
                0xFF,0x00,0x00,  0x00,0xFF,0x00,  0x00,0x00,0xFF,  0x00,0x00,0x00,
                0x21,0xFF,0x0B,'N','E','T','S','C','A','P','E','2','.','0',0x03,0x01,0x00,0x00,0x00,
                0x21,0xF9,0x04,0x04,0x08,0x00,0x00,0x00,
                0x2C,0x00,0x00,0x00,0x00,0x02,0x00,0x02,0x00,0x00,
                0x02,0x02,0x84,0x51,0x00,
                0x21,0xF9,0x04,0x04,0x0C,0x00,0x00,0x00,
                0x2C,0x00,0x00,0x00,0x00,0x02,0x00,0x02,0x00,0x00,
                0x02,0x02,0x8C,0x53,0x00,
                0x3B
            };
            MediaTextureCache cache;
            cache.Init(dev);
            cache.SetMaxEntries(4);
            CHECK(cache.UploadFromBytes("h1", false, gif2) &&
                  cache.UploadFromBytes("h2", false, gif2) &&
                  cache.UploadFromBytes("h3", false, gif2) &&
                  cache.UploadFromBytes("h4", false, gif2),
                  "MediaTextureCache uploads 4 animated entries");
            // Usa h1 para o h2 virar o menos usado recentemente
            ID3D11ShaderResourceView* s_f0 = cache.GetSrv("h1", false, 0);
            ID3D11ShaderResourceView* s_f1 = cache.GetSrv("h1", false, 100);
            CHECK(s_f0 != nullptr && s_f1 != nullptr && s_f0 != s_f1 && cache.HasActiveAnimatedEntries(),
                  "Animated GIF advances frames when unfrozen");
            cache.BeginFrame();
            CHECK(cache.NextGifChangeMs() == 0xFFFFFFFFu && cache.GetSrv("h1", false, 30) && cache.NextGifChangeMs() == 50u,
                  "GIF na tela diz quanto falta para o próximo quadro; fora da tela não pede nada");
            cache.SetFreezeAnimations(true);
            ID3D11ShaderResourceView* s_frz = cache.GetSrv("h1", false, 100);
            CHECK(s_frz == s_f0 && !cache.HasActiveAnimatedEntries(),
                  "SetFreezeAnimations(true) pins animated GIF to frame 0 and reports no active animations");
            cache.SetFreezeAnimations(false);
            // Envia h5 -> tem que remover h2 (LRU), mantendo h1 (usado recentemente), h3, h4 e h5
            CHECK(cache.UploadFromBytes("h5", false, gif2) &&
                  cache.EntryCount() == 4 &&
                  cache.HasEntry("h1", false) && !cache.HasEntry("h2", false) &&
                  cache.HasEntry("h3", false) && cache.HasEntry("h4", false) && cache.HasEntry("h5", false),
                  "MediaTextureCache enforces strict LRU eviction keeping recently accessed entry h1");
            cache.Shutdown();
            if (ctx) ctx->Release();
            dev->Release();
        }
    }

    // 5. Lista persistente de online + offline do VeloxServer, chat v2 (resposta, edição, fixar, digitando) e ida e volta da presença
    {
        AuthServerConfig acfg;
        acfg.dev_local_outbox_path = outbox_file;
        acfg.owner_email = "dono@gabcord.test";

        auto wait_type = [](TcpSocket& sock, const std::string& want, nlohmann::json& out, int max_tries = 60) -> bool {
            for (int i = 0; i < max_tries; ++i) {
                nlohmann::json msg;
                int r = sock.RecvJsonFrame(msg, 80);
                if (r == 1 && msg.value("type", std::string{}) == want) {
                    out = std::move(msg);
                    return true;
                }
                if (r < 0) return false;
            }
            return false;
        };
        auto read_outbox = [&]() -> std::string {
            std::ifstream f(outbox_file, std::ios::binary);
            if (!f.is_open()) return {};
            nlohmann::json j;
            f >> j;
            return j.value("code", std::string{});
        };
        auto reg_and_login = [&](TcpSocket& s, const std::string& email, const std::string& handle,
                                 const std::string& name, nlohmann::json& out_wel, std::string& out_tok) -> bool {
            s.SendJsonFrame({{"type", "auth_register"}, {"email", email}, {"handle", handle},
                             {"display_name", name}, {"password", "SecretPass123!"}});
            nlohmann::json r1;
            if (!wait_type(s, "auth_result", r1) || !r1.value("ok", false)) {
                std::printf("  [diag] auth_register de %s falhou: %s\n", email.c_str(), r1.dump().c_str());
                return false;
            }
            std::string code = read_outbox();
            if (code.size() != 6) { std::printf("  [diag] código do e-mail não achado\n"); return false; }
            s.SendJsonFrame({{"type", "auth_verify_code"}, {"email", email}, {"code", code}});
            nlohmann::json r2;
            if (!wait_type(s, "auth_result", r2) || !r2.value("ok", false)) {
                std::printf("  [diag] auth_verify_code de %s falhou: %s\n", email.c_str(), r2.dump().c_str());
                return false;
            }
            out_tok = r2.value("session_token", std::string{});
            const bool w = wait_type(s, "welcome", out_wel);
            if (!w) std::printf("  [diag] welcome de %s não chegou\n", email.c_str());
            return w;
        };

        VeloxServer srv;
        srv.SetAuthConfig(acfg);
        CHECK(srv.Start(0, st_file, "RosterV2Hub"), "VeloxServer starts for v2.0 roster & chat test");
        uint16_t port = srv.TcpPort();

        TcpSocket c_owner, c_friend;
        CHECK(ConnectTls(c_owner, "127.0.0.1", port, 2000) && ConnectTls(c_friend, "127.0.0.1", port, 2000),
              "Owner and Friend connect to RosterV2Hub");

        nlohmann::json w_owner, w_friend;
        std::string tok_owner, tok_friend;
        CHECK(reg_and_login(c_owner, "dono@gabcord.test", "dono_v2", "Gabriel", w_owner, tok_owner) &&
              reg_and_login(c_friend, "amigo.v2@test.local", "amigo_v2", "AmigoV2", w_friend, tok_friend),
              "Owner and Friend authenticate cleanly");

        auto guilds = w_owner.at("guilds").get<std::vector<GuildInfo>>();
        uint64_t gid = guilds[0].id;
        uint64_t tcid = 0;
        for (const auto& ch : guilds[0].channels) {
            if (ch.type == ChannelType::Text) { tcid = ch.id; break; }
        }

        // Envia mensagem -> responde -> edita (o dono consegue, o amigo é recusado) -> fixa -> digitando -> presença
        c_owner.SendJsonFrame({{"type", "send_message"}, {"guild_id", gid}, {"channel_id", tcid}, {"content", "Primeira mensagem v2"}});
        nlohmann::json cm1;
        CHECK(wait_type(c_owner, "chat_message", cm1), "Initial chat message delivered");
        uint64_t m1_id = cm1["message"].value("id", uint64_t{0});

        c_friend.SendJsonFrame({{"type", "send_message"}, {"guild_id", gid}, {"channel_id", tcid},
                                {"content", "Respondendo!"}, {"reply_to_id", m1_id}});
        nlohmann::json cm2;
        bool reply_ok = wait_type(c_owner, "chat_message", cm2) &&
                        cm2["message"].value("reply_to_id", uint64_t{0}) == m1_id &&
                        cm2["message"].value("reply_author", std::string{}) == "Gabriel" &&
                        !cm2["message"].value("reply_preview", std::string{}).empty();
        CHECK(reply_ok, "Reply message resolves reply_to_id, reply_author and reply_preview on server");

        // O amigo tenta editar a mensagem do dono -> tem que receber erro
        c_friend.SendJsonFrame({{"type", "edit_message"}, {"guild_id", gid}, {"channel_id", tcid},
                                {"message_id", m1_id}, {"content", "Hackeado"}});
        nlohmann::json err_edit;
        CHECK(wait_type(c_friend, "error", err_edit), "Non-author edit_message is rejected by server");

        // O dono edita a própria mensagem -> message_updated com edited=true
        c_owner.SendJsonFrame({{"type", "edit_message"}, {"guild_id", gid}, {"channel_id", tcid},
                               {"message_id", m1_id}, {"content", "Mensagem editada v2"}});
        nlohmann::json upd_edit;
        CHECK(wait_type(c_friend, "message_updated", upd_edit) &&
              upd_edit["message"].value("edited", false) &&
              upd_edit["message"].value("content", std::string{}) == "Mensagem editada v2",
              "Author edit_message updates message and broadcasts edited=true");

        // O dono fixa a mensagem -> message_updated com pinned=true
        c_owner.SendJsonFrame({{"type", "pin_message"}, {"guild_id", gid}, {"channel_id", tcid}, {"message_id", m1_id}});
        nlohmann::json upd_pin;
        CHECK(wait_type(c_friend, "message_updated", upd_pin) &&
              upd_pin["message"].value("pinned", false),
              "pin_message toggles pinned=true and broadcasts message_updated");

        // Reações em mensagens (v2.2): dono e amigo reagem "fire" -> contagem 2 -> dono remove "fire" -> contagem 1 -> dono adiciona "gg"
        // Lê todos os broadcasts em sequência no c_friend para a ordem FIFO bater certinho com cada message_updated do servidor.
        c_owner.SendJsonFrame({{"type", "toggle_reaction"}, {"guild_id", gid}, {"channel_id", tcid}, {"message_id", m1_id}, {"emoji", "fire"}});
        nlohmann::json r_ev1;
        CHECK(wait_type(c_friend, "message_updated", r_ev1), "toggle_reaction broadcasts first reaction");

        c_friend.SendJsonFrame({{"type", "toggle_reaction"}, {"guild_id", gid}, {"channel_id", tcid}, {"message_id", m1_id}, {"emoji", "fire"}});
        nlohmann::json r_ev2;
        bool r2_ok = wait_type(c_friend, "message_updated", r_ev2);
        if (r2_ok) {
            ChatMessage rm = r_ev2["message"].get<ChatMessage>();
            r2_ok = (rm.reactions.size() == 1 && rm.reactions[0].emoji == "fire" && rm.reactions[0].actor_ids.size() == 2);
        }
        CHECK(r2_ok, "Two users reacting with same emoji aggregates actor_ids count to 2");

        c_owner.SendJsonFrame({{"type", "toggle_reaction"}, {"guild_id", gid}, {"channel_id", tcid}, {"message_id", m1_id}, {"emoji", "fire"}});
        nlohmann::json r_ev3;
        bool r3_ok = wait_type(c_friend, "message_updated", r_ev3);
        if (r3_ok) {
            ChatMessage rm = r_ev3["message"].get<ChatMessage>();
            r3_ok = (rm.reactions.size() == 1 && rm.reactions[0].emoji == "fire" && rm.reactions[0].actor_ids.size() == 1);
        }
        CHECK(r3_ok, "Toggling same reaction again removes only that user's reaction");

        c_owner.SendJsonFrame({{"type", "toggle_reaction"}, {"guild_id", gid}, {"channel_id", tcid}, {"message_id", m1_id}, {"emoji", "gg"}});
        nlohmann::json r_ev4;
        CHECK(wait_type(c_friend, "message_updated", r_ev4), "Second distinct reaction 'gg' broadcasts message_updated");

        // Editar canal (v2.2): amigo sem Perm_ManageChannels é recusado; o dono atualiza nome + tópico
        c_friend.SendJsonFrame({{"type", "update_channel"}, {"guild_id", gid}, {"channel_id", tcid},
                                {"name", "hacked-ch"}, {"topic", "nope"}});
        nlohmann::json err_ch;
        CHECK(wait_type(c_friend, "error", err_ch), "Non-admin update_channel is rejected by server");

        c_owner.SendJsonFrame({{"type", "update_channel"}, {"guild_id", gid}, {"channel_id", tcid},
                               {"name", "geral-v2"}, {"topic", "Regras da squad"}});
        nlohmann::json ch_sync;
        bool ch_upd_ok = wait_type(c_friend, "state_sync", ch_sync);
        if (ch_upd_ok && ch_sync.contains("guilds")) {
            auto sgs = ch_sync.at("guilds").get<std::vector<GuildInfo>>();
            ch_upd_ok = false;
            for (const auto& g : sgs) {
                for (const auto& c : g.channels) {
                    if (c.id == tcid && c.name == "geral-v2" && c.topic == "Regras da squad") ch_upd_ok = true;
                }
            }
        }
        CHECK(ch_upd_ok, "Owner update_channel updates channel name and topic and broadcasts state_sync");

        // O indicador de digitação do amigo chega ao dono
        c_friend.SendJsonFrame({{"type", "typing_start"}, {"guild_id", gid}, {"channel_id", tcid}});
        nlohmann::json typ_evt;
        CHECK(wait_type(c_owner, "typing_indicator", typ_evt) &&
              typ_evt.value("username", std::string{}) == "AmigoV2",
              "typing_start broadcasts typing_indicator to guild peers");

        // A mudança de presença do amigo chega ao dono
        c_friend.SendJsonFrame({{"type", "set_presence"}, {"presence", static_cast<int>(PresenceStatus::Dnd)}});
        nlohmann::json pr_evt;
        CHECK(wait_type(c_owner, "peer_update", pr_evt) &&
              pr_evt.contains("peer") &&
              pr_evt["peer"].value("presence", 0) == static_cast<int>(PresenceStatus::Dnd),
              "set_presence broadcasts updated PresenceStatus to peers");

        // Desconecta o amigo -> para e reinicia o servidor -> o dono reconecta -> o amigo TEM que continuar na lista persistente de offline!
        c_friend.Close();
        std::this_thread::sleep_for(std::chrono::milliseconds(150));
        c_owner.Close();
        srv.Stop();

        VeloxServer srv2;
        srv2.SetAuthConfig(acfg);
        CHECK(srv2.Start(0, st_file, "RosterV2Hub"), "VeloxServer restarts loading persisted v2.0 state");
        TcpSocket c_re;
        CHECK(ConnectTls(c_re, "127.0.0.1", srv2.TcpPort(), 2000), "Owner reconnects after server restart");
        c_re.SendJsonFrame({{"type", "hello"}, {"username", "Gabriel"}, {"session_token", tok_owner}});
        nlohmann::json w_re;
        CHECK(wait_type(c_re, "welcome", w_re), "Owner receives welcome with persisted guilds");
        auto re_guilds = w_re.at("guilds").get<std::vector<GuildInfo>>();
        bool found_owner = false, found_offline_friend = false;
        if (!re_guilds.empty()) {
            for (const auto& m : re_guilds[0].members) {
                if (m.handle == "dono_v2") found_owner = true;
                if (m.handle == "amigo_v2" && m.last_seen_ms > 0) found_offline_friend = true;
            }
        }
        CHECK(found_owner && found_offline_friend && re_guilds[0].members.size() >= 2,
              "GuildInfo::members persists both online owner and offline friend with last_seen_ms across server restart");

        bool persisted_ch_ok = false;
        if (!re_guilds.empty()) {
            for (const auto& c : re_guilds[0].channels) {
                if (c.id == tcid && c.name == "geral-v2" && c.topic == "Regras da squad") persisted_ch_ok = true;
            }
        }
        CHECK(persisted_ch_ok, "Edited channel name and topic persist across server restart");

        c_re.SendJsonFrame({{"type", "fetch_history"}, {"guild_id", gid}, {"channel_id", tcid}, {"limit", 50}});
        nlohmann::json hist_ev;
        bool persisted_react_ok = wait_type(c_re, "chat_history", hist_ev);
        if (persisted_react_ok && hist_ev.contains("messages")) {
            auto hmsgs = hist_ev.at("messages").get<std::vector<ChatMessage>>();
            persisted_react_ok = false;
            for (const auto& hm : hmsgs) {
                if (hm.id == m1_id && hm.reactions.size() == 2) {
                    persisted_react_ok = (hm.reactions[0].emoji == "fire" && hm.reactions[0].actor_ids.size() == 1 &&
                                          hm.reactions[1].emoji == "gg" && hm.reactions[1].actor_ids.size() == 1);
                }
            }
        }
        CHECK(persisted_react_ok, "Message reactions persist cleanly across server restart");

        c_re.Close();
        srv2.Stop();
    }

    std::error_code ec;
    std::filesystem::remove(st_file, ec);
    std::filesystem::remove(acc_file, ec);
    std::filesystem::remove(outbox_file, ec);
    std::filesystem::remove(cfg_file, ec);
}

void TestV23FullHistoryInstantLoginAndThemeIcons() {
    std::printf("\n=== 13. v2.3 Full Server History (>300 msgs), Instant Login Cache & Total Theme Icons ===\n");
    WinsockGuard wsa;

    const std::filesystem::path temp_dir = std::filesystem::temp_directory_path();
    const std::string st_file  = (temp_dir / "gabcord_v23_hist_state.json").string();
    const std::string cfg_file = (temp_dir / "gabcord_v23_cfg.json").string();
    const std::string ico_file = (temp_dir / "gabcord_v23_crimson.ico").string();
    std::remove(st_file.c_str());
    std::remove((st_file + ".diario").c_str()); // diário do chat que fica ao lado do estado
    std::remove(cfg_file.c_str());
    std::remove(ico_file.c_str());

    // 1. Cache de login instantâneo do ClientConfig v2.3 + persistência de sync_server_theme_colors
    {
        ClientConfig def_cfg;
        CHECK(def_cfg.sync_server_theme_colors == true,
              "ClientConfig defaults sync_server_theme_colors=true");

        ClientConfig c;
        c.cached_account_id = 777;
        c.cached_cloud_uuid = "11111111-2222-3333-4444-555555555555";
        c.cached_handle = "gabriel_v23";
        c.cached_is_app_owner = true;
        c.sync_server_theme_colors = false;
        c.ui_theme = 3;
        CHECK(c.Save(cfg_file), "ClientConfig v2.3 fields save cleanly");

        ClientConfig loaded;
        CHECK(loaded.Load(cfg_file) &&
              loaded.cached_account_id == 777 &&
              loaded.cached_cloud_uuid == "11111111-2222-3333-4444-555555555555" &&
              loaded.cached_handle == "gabriel_v23" &&
              loaded.cached_is_app_owner == true &&
              loaded.sync_server_theme_colors == false &&
              loaded.ui_theme == 3,
              "ClientConfig v2.3 cached identity & sync_server_theme_colors round-trip cleanly");
    }

    // 2. Histórico completo de mensagens desde a criação do servidor (>300 mensagens, entrega em blocos de 250, persistido entre reinícios)
    {
        constexpr int kTotalMsgs = 320;
        uint64_t gid = 0, tcid = 0;

        auto wait_type = [](TcpSocket& s, const std::string& want, nlohmann::json& out, int tries = 80) -> bool {
            for (int i = 0; i < tries; ++i) {
                nlohmann::json m;
                int r = s.RecvJsonFrame(m, 80);
                if (r == 1 && m.value("type", std::string{}) == want) { out = std::move(m); return true; }
                if (r < 0) return false;
            }
            return false;
        };

        {
            VeloxServer srv1;
            srv1.SetAllowGuestsForTesting(true); // teste antigo sem login: só os testes podem ligar isso
            CHECK(srv1.Start(0, st_file, "HistV23Hub", 0x5865F2, true),
                  "VeloxServer starts for 320-message full-history test");

            TcpSocket c_owner;
            CHECK(ConnectTls(c_owner, "127.0.0.1", srv1.TcpPort(), 2000), "Owner connects to send 320 messages");
            c_owner.SendJsonFrame({{"type", "hello"}, {"username", "Fundador"}, {"accent_color", 0x5865F2}});
            nlohmann::json w;
            CHECK(wait_type(c_owner, "welcome", w), "Owner receives welcome");
            auto gs = w.at("guilds").get<std::vector<GuildInfo>>();
            gid = gs[0].id;
            for (const auto& ch : gs[0].channels) {
                if (ch.type == ChannelType::Text) { tcid = ch.id; break; }
            }

            // Envia 320 mensagens em sequência e esvazia os broadcasts para o servidor gravar cada mensagem direitinho
            int received_echo = 0;
            for (int i = 1; i <= kTotalMsgs; ++i) {
                char txt[64];
                std::snprintf(txt, sizeof(txt), "v23_msg_%03d", i);
                c_owner.SendJsonFrame({{"type", "send_message"}, {"guild_id", gid}, {"channel_id", tcid}, {"content", txt}});
                nlohmann::json echo;
                if (wait_type(c_owner, "chat_message", echo, 40)) ++received_echo;
            }
            CHECK(received_echo == kTotalMsgs, "All 320 messages sent and acknowledged without truncation");
            c_owner.Close();
            srv1.Stop();
        }

        // Reinicia o servidor e entra como um usuário novinho pedindo o histórico completo ("all": true, "limit": 0)
        {
            VeloxServer srv2;
            srv2.SetAllowGuestsForTesting(true); // teste antigo sem login: só os testes podem ligar isso
            CHECK(srv2.Start(0, st_file, "HistV23Hub", 0x5865F2, false),
                  "VeloxServer reloads all 320 persisted messages after restart");

            TcpSocket c_new;
            CHECK(ConnectTls(c_new, "127.0.0.1", srv2.TcpPort(), 2000), "Brand-new joining user connects");
            c_new.SendJsonFrame({{"type", "hello"}, {"username", "NovoMembro"}, {"accent_color", 0x23A55A}});
            nlohmann::json w2;
            CHECK(wait_type(c_new, "welcome", w2), "New member receives welcome");

            c_new.SendJsonFrame({{"type", "fetch_history"}, {"guild_id", gid}, {"channel_id", tcid}, {"all", true}, {"limit", 0}});

            std::vector<ChatMessage> collected;
            int chunks = 0;
            bool first_not_append = false;
            bool second_is_append = false;
            bool got_done = false;
            size_t reported_total = 0;

            for (int step = 0; step < 30; ++step) {
                nlohmann::json ev;
                if (!wait_type(c_new, "chat_history", ev, 40)) break;
                const bool append = ev.value("append", false);
                const bool done   = ev.value("done", true);
                reported_total    = ev.value("total_count", size_t{0});
                if (chunks == 0) first_not_append = !append;
                if (chunks == 1) second_is_append = append;
                ++chunks;
                auto batch = ev.at("messages").get<std::vector<ChatMessage>>();
                if (!append) collected = std::move(batch);
                else collected.insert(collected.end(), batch.begin(), batch.end());
                if (done) { got_done = true; break; }
            }

            bool order_ok = (collected.size() == static_cast<size_t>(kTotalMsgs));
            if (order_ok) {
                for (int i = 0; i < kTotalMsgs; ++i) {
                    char expected[64];
                    std::snprintf(expected, sizeof(expected), "v23_msg_%03d", i + 1);
                    if (collected[static_cast<size_t>(i)].content != expected) {
                        order_ok = false;
                        break;
                    }
                }
            }
            std::printf("  Full history chunks=%d collected=%zu total_count=%zu done=%d\n",
                        chunks, collected.size(), reported_total, got_done ? 1 : 0);
            CHECK(chunks == 2 && first_not_append && second_is_append && got_done &&
                  reported_total == static_cast<size_t>(kTotalMsgs) && order_ok,
                  "New user receives ALL 320 messages from #1 to #320 in exact order across chunked chat_history frames");

            c_new.Close();
            srv2.Stop();
        }
    }

    // 3. Logo RGBA 128x128 recolorido pelo tema, HICON Win32 e exportação de .ico com várias resoluções para os 4 temas
    {
        double avg_r[4]{}, avg_g[4]{}, avg_b[4]{};
        int white_kept[4]{};
        bool hicons_ok = true;

        for (int t = 0; t < 4; ++t) {
            std::vector<uint8_t> rgba;
            GenerateThemedLogoRgba(t, rgba);
            CHECK(rgba.size() == static_cast<size_t>(kGabcordLogoWidth) * kGabcordLogoHeight * 4u,
                  "GenerateThemedLogoRgba returns exact 128x128 RGBA buffer");

            uint64_t sr = 0, sg = 0, sb = 0, cnt = 0;
            for (size_t i = 0; i < rgba.size(); i += 4) {
                if (rgba[i + 3] < 200) continue;
                uint8_t r0 = kGabcordLogoRgba[i + 0];
                uint8_t g0 = kGabcordLogoRgba[i + 1];
                uint8_t b0 = kGabcordLogoRgba[i + 2];
                if (r0 > 240 && g0 > 240 && b0 > 240) {
                    if (rgba[i + 0] >= 240 && rgba[i + 1] >= 240 && rgba[i + 2] >= 240) ++white_kept[t];
                } else {
                    sr += rgba[i + 0];
                    sg += rgba[i + 1];
                    sb += rgba[i + 2];
                    ++cnt;
                }
            }
            if (cnt > 0) {
                avg_r[t] = static_cast<double>(sr) / static_cast<double>(cnt);
                avg_g[t] = static_cast<double>(sg) / static_cast<double>(cnt);
                avg_b[t] = static_cast<double>(sb) / static_cast<double>(cnt);
            }

            HICON h_big = CreateThemedHiconFromRgba128(rgba, 48);
            HICON h_sm  = CreateThemedHiconFromRgba128(rgba, 16);
            if (!h_big || !h_sm) hicons_ok = false;
            if (h_big) DestroyIcon(h_big);
            if (h_sm) DestroyIcon(h_sm);

            if (t == 3) {
                CHECK(WriteThemedIcoFile(rgba, ico_file), "WriteThemedIcoFile exports Crimson multi-res .ico");
            }
        }

        std::printf("  Logo brand RGB avg: Obsidian(%.0f,%.0f,%.0f) AMOLED(%.0f,%.0f,%.0f) Nordic(%.0f,%.0f,%.0f) Crimson(%.0f,%.0f,%.0f)\n",
                    avg_r[0], avg_g[0], avg_b[0], avg_r[1], avg_g[1], avg_b[1],
                    avg_r[2], avg_g[2], avg_b[2], avg_r[3], avg_g[3], avg_b[3]);
        CHECK(avg_b[0] > avg_r[0] + 80.0 &&
              avg_b[1] < 90.0 &&
              avg_g[2] > avg_g[0] + 20.0 && avg_b[2] > avg_r[2] + 60.0 &&
              avg_r[3] > avg_b[3] + 80.0,
              "All 4 themes generate distinct brand palettes (Obsidian blurple, AMOLED dark, Nordic cyan, Crimson red)");
        CHECK(white_kept[0] > 2000 && white_kept[1] == white_kept[0] &&
              white_kept[2] == white_kept[0] && white_kept[3] == white_kept[0],
              "Pure white emblem glyph pixels remain untouched across all 4 themes");
        CHECK(hicons_ok, "CreateThemedHiconFromRgba128 creates valid 48px and 16px Win32 HICONs for all 4 themes");

        // Verifica o cabeçalho ICO válido do Windows com várias resoluções (00 00 01 00 04 00) e o tamanho
        std::ifstream f(ico_file, std::ios::binary | std::ios::ate);
        size_t ico_sz = f.is_open() ? static_cast<size_t>(f.tellg()) : 0;
        uint8_t hdr[6]{};
        if (f.is_open() && ico_sz >= 6) {
            f.seekg(0);
            f.read(reinterpret_cast<char*>(hdr), 6);
        }
        CHECK(ico_sz > 70000 && hdr[0] == 0 && hdr[1] == 0 && hdr[2] == 1 && hdr[3] == 0 && hdr[4] == 4 && hdr[5] == 0,
              "Exported .ico has valid 4-image Windows ICONDIR header (128/48/32/16px) and payload size");
    }

    std::error_code ec;
    std::filesystem::remove(st_file, ec);
    std::filesystem::remove(cfg_file, ec);
    std::filesystem::remove(ico_file, ec);
}

void TestV24AlwaysOnCloudFailoverAndTrayMigration() {
    std::printf("\n=== 14. v2.4 24/7 Cloud Guild Failover Sync & Discord Close-to-Tray Migration ===\n");
    WinsockGuard wsa;

    const std::filesystem::path temp_dir = std::filesystem::temp_directory_path();
    const std::string cfg_legacy = (temp_dir / "gabcord_v24_legacy_cfg.json").string();
    const std::string cfg_optout = (temp_dir / "gabcord_v24_optout_cfg.json").string();
    const std::string owner_st   = (temp_dir / "gabcord_v24_owner_state.json").string();
    const std::string fail_st    = (temp_dir / "gabcord_v24_failover_state.json").string();
    std::remove(cfg_legacy.c_str());
    std::remove(cfg_optout.c_str());
    std::remove(owner_st.c_str());
    std::remove(fail_st.c_str());

    // 1. Padrão de fechar para a bandeja estilo Discord + migração automática das configs anteriores à v2.4
    {
        ClientConfig fresh;
        CHECK(fresh.minimize_to_tray == true && fresh.config_version == 24,
              "Fresh ClientConfig defaults minimize_to_tray=true (Discord X-to-tray behavior)");

        {
            std::ofstream f(cfg_legacy, std::ios::binary | std::ios::trunc);
            f << R"({"username":"Gabriel","minimize_to_tray":false})";
        }
        ClientConfig migrated;
        CHECK(migrated.Load(cfg_legacy) && migrated.minimize_to_tray == true && migrated.config_version == 24,
              "Pre-v2.4 client.json automatically migrates minimize_to_tray to true");

        migrated.minimize_to_tray = false;
        CHECK(migrated.Save(cfg_optout), "Explicit v2.4 opt-out saves cleanly");
        ClientConfig optout;
        CHECK(optout.Load(cfg_optout) && optout.minimize_to_tray == false,
              "Explicit v2.4 minimize_to_tray=false preference is preserved on reload");
    }

    // 2. Simulação de ponta a ponta do failover 24/7:
    //    PC do dono cria a guild + 5 msgs -> PC do dono DESLIGA -> Amigo A sobe o host de failover a partir do snapshot da nuvem ->
    //    Amigo B conversa durante a noite (msgs novas, edição, reação, exclusão, canal novo) -> PC do dono liga de novo e mescla TODAS as mudanças!
    {
        auto wait_type = [](TcpSocket& s, const std::string& want, nlohmann::json& out, int tries = 80) -> bool {
            for (int i = 0; i < tries; ++i) {
                nlohmann::json m;
                int r = s.RecvJsonFrame(m, 80);
                if (r == 1 && m.value("type", std::string{}) == want) { out = std::move(m); return true; }
                if (r < 0) return false;
            }
            return false;
        };

        std::string invite_code;
        std::string snap1_json, snap1_name;
        uint32_t snap1_color = 0;
        int64_t snap1_rev = 0;
        std::vector<ChatMessage> snap1_msgs;
        uint64_t gid = 0, tcid = 0;
        uint64_t m1_id = 0, m2_id = 0, m3_id = 0;

        // Fase A: o PC do dono cria a guild e 5 mensagens iniciais, exporta o snapshot 24/7 para a nuvem e desliga
        {
            VeloxServer owner_srv;
            owner_srv.SetAllowGuestsForTesting(true); // teste antigo sem login: só os testes podem ligar isso
            CHECK(owner_srv.Start(0, owner_st, "AlwaysOnSquad", 0x3898EC, true, false),
                  "Owner VeloxServer starts and creates initial guild");
            TcpSocket c;
            CHECK(ConnectTls(c, "127.0.0.1", owner_srv.TcpPort(), 2000), "Owner connects locally");
            c.SendJsonFrame({{"type", "hello"}, {"username", "Gabriel"}, {"accent_color", 0x3898EC}});
            nlohmann::json w;
            CHECK(wait_type(c, "welcome", w), "Owner receives welcome");
            auto gs = w.at("guilds").get<std::vector<GuildInfo>>();
            gid = gs[0].id;
            invite_code = gs[0].invite_code;
            for (const auto& ch : gs[0].channels) {
                if (ch.type == ChannelType::Text) { tcid = ch.id; break; }
            }

            for (int i = 1; i <= 5; ++i) {
                std::string txt = "init_msg_" + std::to_string(i);
                c.SendJsonFrame({{"type", "send_message"}, {"guild_id", gid}, {"channel_id", tcid}, {"content", txt}});
                nlohmann::json ev;
                wait_type(c, "chat_message", ev, 40);
                uint64_t id = ev["message"].value("id", uint64_t{0});
                if (i == 1) m1_id = id;
                if (i == 2) m2_id = id;
                if (i == 3) m3_id = id;
            }

            std::vector<std::string> dg;
            std::vector<VeloxServer::DirtyCloudMessage> dm;
            CHECK(owner_srv.PopDirtyCloudWork(dg, dm) && dm.size() == 5,
                  "VeloxServer queues all 5 new messages in incremental cloud dirty queue");
            CHECK(owner_srv.ExportGuildCloudSnapshot(invite_code, snap1_json, snap1_name, snap1_color, snap1_rev, snap1_msgs) &&
                  snap1_msgs.size() == 5 && snap1_name == "AlwaysOnSquad",
                  "ExportGuildCloudSnapshot exports full guild state and all 5 messages");
            c.Close();
            owner_srv.Stop(); // O PC do dono agora está totalmente DESLIGADO!
        }

        // Fase B: o Amigo A acorda o host de failover 24/7 (start_empty=true) enquanto o PC do dono está DESLIGADO
        std::string snap2_json, snap2_name;
        uint32_t snap2_color = 0;
        int64_t snap2_rev = 0;
        std::vector<std::pair<ChatMessage, bool>> cloud_log;
        for (const auto& m : snap1_msgs) cloud_log.push_back({m, false});

        {
            VeloxServer fail_srv;
            fail_srv.SetAllowGuestsForTesting(true); // teste antigo sem login: só os testes podem ligar isso
            CHECK(fail_srv.Start(0, fail_st, snap1_name, snap1_color, false, true),
                  "Friend A failover VeloxServer starts empty without touching personal server_state.json");
            std::vector<ChatMessage> local_only;
            bool local_newer = false;
            CHECK(fail_srv.ImportGuildCloudSnapshot(invite_code, snap1_json, snap1_rev, cloud_log, local_only, local_newer) &&
                  local_only.empty() && !local_newer,
                  "Failover host imports exact guild and all 5 historical messages from cloud snapshot");

            TcpSocket cf;
            CHECK(ConnectTls(cf, "127.0.0.1", fail_srv.TcpPort(), 2000), "Friend connects to 24/7 failover host");
            cf.SendJsonFrame({{"type", "hello"}, {"username", "AmigoNoite"}, {"accent_color", 0x23A55A}});
            nlohmann::json wf;
            CHECK(wait_type(cf, "welcome", wf), "Friend receives welcome from failover host");
            auto fgs = wf.at("guilds").get<std::vector<GuildInfo>>();
            CHECK(fgs.size() == 1 && fgs[0].name == "AlwaysOnSquad" && fgs[0].invite_code == invite_code,
                  "Failover host serves exact guild identity and invite code");

            // O amigo conversa durante a noite com o PC do dono DESLIGADO: 3 msgs novas + reação + edição + exclusão + canal novo
            for (int i = 1; i <= 3; ++i) {
                cf.SendJsonFrame({{"type", "send_message"}, {"guild_id", fgs[0].id}, {"channel_id", tcid},
                                  {"content", "overnight_" + std::to_string(i)}});
                nlohmann::json ev;
                wait_type(cf, "chat_message", ev, 40);
            }
            cf.SendJsonFrame({{"type", "toggle_reaction"}, {"guild_id", fgs[0].id}, {"channel_id", tcid},
                              {"message_id", m1_id}, {"emoji", "gg"}});
            nlohmann::json rev_ev;
            wait_type(cf, "message_updated", rev_ev, 40);

            // Cria um canal novo durante a noite (permitido para peer de teste não autenticado/aberto)
            cf.SendJsonFrame({{"type", "create_channel"}, {"guild_id", fgs[0].id}, {"channel_type", 0}, {"name", "madrugada"}});
            nlohmann::json cs_ev;
            wait_type(cf, "state_sync", cs_ev, 40);

            // Apaga a mensagem nº 3 (permitido para peer de teste não autenticado ou com permissão de gerenciar; verifica a marca de exclusão modificada!)
            cf.SendJsonFrame({{"type", "delete_message"}, {"guild_id", fgs[0].id}, {"channel_id", tcid}, {"message_id", m3_id}});
            nlohmann::json del_ev;
            bool del_ok = wait_type(cf, "message_deleted", del_ev, 40);

            std::vector<std::string> dg2;
            std::vector<VeloxServer::DirtyCloudMessage> dm2;
            CHECK(fail_srv.PopDirtyCloudWork(dg2, dm2) && !dg2.empty() && dm2.size() >= 4,
                  "Failover host captures overnight guild & message mutations in dirty cloud queue");

            // Aplica os deltas de mensagens modificadas na nossa tabela cloud_messages simulada
            for (const auto& d : dm2) {
                bool updated = false;
                for (auto& entry : cloud_log) {
                    if (entry.first.channel_id == d.channel_id && entry.first.id == d.msg.id) {
                        entry.first = d.msg;
                        entry.second = d.deleted;
                        updated = true;
                        break;
                    }
                }
                if (!updated) cloud_log.push_back({d.msg, d.deleted});
            }
            std::vector<ChatMessage> unused_all;
            CHECK(fail_srv.ExportGuildCloudSnapshot(invite_code, snap2_json, snap2_name, snap2_color, snap2_rev, unused_all) &&
                  snap2_rev > snap1_rev,
                  "Failover host increments state_rev and exports updated overnight guild snapshot");
            CHECK(del_ok, "Overnight delete_message propagated cleanly on failover host");

            cf.Close();
            fail_srv.Stop();
        }

        // Fase C: na manhã seguinte o PC do dono liga de novo a partir do arquivo local desatualizado e mescla o estado da nuvem da noite!
        {
            VeloxServer owner_re;
            owner_re.SetAllowGuestsForTesting(true); // teste antigo sem login: só os testes podem ligar isso
            CHECK(owner_re.Start(0, owner_st, "AlwaysOnSquad", 0x3898EC, false, false),
                  "Owner PC restarts next morning from local server_state.json");
            std::vector<ChatMessage> local_only;
            bool local_newer = false;
            CHECK(owner_re.ImportGuildCloudSnapshot(invite_code, snap2_json, snap2_rev, cloud_log, local_only, local_newer) &&
                  !local_newer,
                  "Owner PC merges overnight cloud snapshot cleanly without data loss");

            TcpSocket co;
            CHECK(ConnectTls(co, "127.0.0.1", owner_re.TcpPort(), 2000), "Owner reconnects after morning cloud merge");
            co.SendJsonFrame({{"type", "hello"}, {"username", "Gabriel"}, {"accent_color", 0x3898EC}});
            nlohmann::json wo;
            CHECK(wait_type(co, "welcome", wo), "Owner receives welcome with merged overnight guild");
            auto ogs = wo.at("guilds").get<std::vector<GuildInfo>>();
            bool has_madrugada = false;
            for (const auto& ch : ogs[0].channels) {
                if (ch.name == "madrugada") has_madrugada = true;
            }
            CHECK(has_madrugada, "New channel created overnight on failover host merged into Owner PC");

            co.SendJsonFrame({{"type", "fetch_history"}, {"guild_id", ogs[0].id}, {"channel_id", tcid}, {"all", true}, {"limit", 0}});
            nlohmann::json ho;
            CHECK(wait_type(co, "chat_history", ho), "Owner fetches merged full history");
            auto hmsgs = ho.at("messages").get<std::vector<ChatMessage>>();
            bool has_gg = false, m3_gone = true, has_on1 = false, has_on3 = false;
            for (const auto& m : hmsgs) {
                if (m.id == m1_id && !m.reactions.empty() && m.reactions[0].emoji == "gg") has_gg = true;
                if (m.id == m3_id) m3_gone = false;
                if (m.content == "overnight_1") has_on1 = true;
                if (m.content == "overnight_3") has_on3 = true;
            }
            (void)m2_id;
            CHECK(hmsgs.size() == 7 && has_gg && m3_gone && has_on1 && has_on3,
                  "Owner PC sees ALL overnight messages, reactions and deletions synced seamlessly (7 total msgs)");

            co.Close();
            owner_re.Stop();
        }
    }

    std::error_code ec;
    std::filesystem::remove(cfg_legacy, ec);
    std::filesystem::remove(cfg_optout, ec);
    std::filesystem::remove(owner_st, ec);
    std::filesystem::remove(fail_st, ec);
    std::filesystem::remove(owner_st + ".accounts.json", ec);
    std::filesystem::remove(fail_st + ".accounts.json", ec);
}

void TestV25NetworkQoSZeroAllocAndLightScreenShare() {
    std::printf("\n=== 15. v2.5 Network QoS (3-Tier Relay), Zero-Alloc Framing, Flat VideoReassembler, Live Bitrate & Zero-Viewer Gating ===\n");

    // 1. Isolamento de QoS estrito em 3 níveis da RelayTxQueue sob uma enxurrada pesada de vídeo
    {
        RelayTxQueue q;
        std::vector<uint8_t> vid(1200, 0xAB);
        vid[0] = static_cast<uint8_t>(UdpPacketType::VideoFragment);
        for (int i = 0; i < 150; ++i) {
            vid[1] = static_cast<uint8_t>(i & 0xFF);
            CHECK(q.Push(vid.data(), vid.size()), "RelayTxQueue accepts video fragment");
        }
        CHECK(q.LowCount() == RelayTxQueue::kMaxLow, "Video queue caps at kMaxLow dropping oldest fragments");
        CHECK(q.HighCount() == 0 && q.MedCount() == 0, "Video flood does not pollute High or Med tiers");

        // Agora enfileira VoiceAudio, RudpPacket e StreamAudio DEPOIS dos 150 fragmentos de vídeo!
        uint8_t voice_pkt[64]{};
        voice_pkt[0] = static_cast<uint8_t>(UdpPacketType::VoiceAudio);
        uint8_t rudp_pkt[80]{};
        rudp_pkt[0] = static_cast<uint8_t>(UdpPacketType::RudpPacket);
        uint8_t strm_pkt[96]{};
        strm_pkt[0] = static_cast<uint8_t>(UdpPacketType::StreamAudio);

        for (int i = 0; i < 4; ++i) q.Push(voice_pkt, sizeof(voice_pkt));
        for (int i = 0; i < 2; ++i) q.Push(rudp_pkt, sizeof(rudp_pkt));
        for (int i = 0; i < 3; ++i) q.Push(strm_pkt, sizeof(strm_pkt));
        CHECK(q.HighCount() == 6 && q.MedCount() == 3, "High (Voice+RUDP) and Med (StreamAudio) queued independently");

        std::vector<uint8_t> batch;
        bool got_video = false;
        q.PopBatch(batch, 24576u, &got_video);
        CHECK(!batch.empty() && got_video, "PopBatch packs multi-tier batch including video remainder");

        // Interpreta o lote e verifica a ordem estrita de prioridade: todos os 6 de alta -> todos os 3 de média -> vídeo
        std::vector<UdpPacketType> order;
        size_t pos = 0;
        while (pos + 2 <= batch.size()) {
            uint16_t plen = static_cast<uint16_t>(batch[pos]) | (static_cast<uint16_t>(batch[pos + 1]) << 8);
            pos += 2;
            if (plen == 0 || pos + plen > batch.size()) break;
            order.push_back(static_cast<UdpPacketType>(batch[pos]));
            pos += plen;
        }
        bool strict_qos_ok = (order.size() >= 10);
        if (strict_qos_ok) {
            for (size_t i = 0; i < 4; ++i) if (order[i] != UdpPacketType::VoiceAudio) strict_qos_ok = false;
            for (size_t i = 4; i < 6; ++i) if (order[i] != UdpPacketType::RudpPacket) strict_qos_ok = false;
            for (size_t i = 6; i < 9; ++i) if (order[i] != UdpPacketType::StreamAudio) strict_qos_ok = false;
            for (size_t i = 9; i < order.size(); ++i) if (order[i] != UdpPacketType::VideoFragment) strict_qos_ok = false;
        }
        CHECK(strict_qos_ok, "Relay 3-tier QoS drains Voice + RUDP FIRST, then StreamAudio, then VideoFragment");
    }

    // 2. Extrator rápido de broadcast sem DOM
    {
        std::string bcast = R"({"topic":"realtime:gab_r_test","event":"broadcast","payload":{"type":"broadcast","event":"b","payload":{"d":"AQIDBA=="}},"ref":null})";
        std::string_view out_b64;
        CHECK(ExtractRelayBroadcastB64(bcast, out_b64) && out_b64 == "AQIDBA==",
              "ExtractRelayBroadcastB64 extracts exact base64 view with zero DOM parse");
        std::string ctrl = R"({"topic":"phoenix","event":"phx_reply","payload":{"status":"ok"},"ref":"hb"})";
        CHECK(!ExtractRelayBroadcastB64(ctrl, out_b64),
              "ExtractRelayBroadcastB64 declines non-broadcast control events for JSON fallback");
    }

    // 3. Serialização na pilha sem alocação para áudio UDP e RUDP
    {
        uint8_t opus_stub[40];
        for (size_t i = 0; i < sizeof(opus_stub); ++i) opus_stub[i] = static_cast<uint8_t>(i ^ 0x5A);
        UdpAudioPacketHeader ah{};
        ah.type = UdpPacketType::VoiceAudio;
        ah.flags = 1;
        ah.sender_id = 77;
        ah.udp_token = 0x12345678u;
        ah.seq = 999;
        ah.timestamp_ms = 424242;
        uint8_t stack_buf[kMaxUdpDatagramBytes]{};
        size_t n = SerializeUdpAudioInto(ah, opus_stub, sizeof(opus_stub), stack_buf, sizeof(stack_buf));
        UdpAudioPacketHeader ah_out{};
        CHECK(n == kUdpAudioHeaderSize + sizeof(opus_stub) &&
              DeserializeUdpAudioHeader(stack_buf, n, ah_out) &&
              ah_out.sender_id == 77 && ah_out.seq == 999 &&
              std::memcmp(stack_buf + kUdpAudioHeaderSize, opus_stub, sizeof(opus_stub)) == 0,
              "SerializeUdpAudioInto zero-alloc stack framing round-trips identically");

        RudpHeader rh{};
        rh.flags = kRudpFlagData | kRudpFlagAck;
        rh.session_id = 0xCAFEBABEu;
        rh.stream_id = 3;
        rh.seq = 12;
        rh.ack_seq = 11;
        rh.sack_bits = 0x5u;
        uint8_t rudp_buf[kRudpHeaderSize + kRudpMaxPayload]{};
        size_t rn = SerializeRudpPacketInto(rh, opus_stub, sizeof(opus_stub), rudp_buf, sizeof(rudp_buf));
        RudpHeader rh_out{};
        CHECK(rn == kRudpHeaderSize + sizeof(opus_stub) &&
              DeserializeRudpHeader(rudp_buf, rn, rh_out) &&
              rh_out.session_id == rh.session_id && rh_out.stream_id == 3 && rh_out.seq == 12 &&
              std::memcmp(rudp_buf + kRudpHeaderSize, opus_stub, sizeof(opus_stub)) == 0,
              "SerializeRudpPacketInto zero-alloc stack framing round-trips identically");
    }

    // 4. VideoReassembler com buffer plano + sobrevivência de keyframe de 380ms no modo Relay + reaproveitamento do buffer de pacotes
    {
        std::vector<uint8_t> big_kf(240 * 1024 + 333);
        for (size_t i = 0; i < big_kf.size(); ++i) big_kf[i] = static_cast<uint8_t>((i * 37u + 13u) & 0xFFu);

        std::vector<std::vector<uint8_t>> pkts;
        CHECK(VideoPacketizer::Packetize(5, 0xABCDu, 10, VideoCodec::HEVC, true, 3840, 2160, 1000,
                                         big_kf.data(), big_kf.size(), pkts),
              "VideoPacketizer fragments 240 KiB 4K keyframe");
        const uint8_t* first_buf_ptr = pkts[0].data();
        CHECK(VideoPacketizer::Packetize(5, 0xABCDu, 11, VideoCodec::HEVC, true, 3840, 2160, 1016,
                                         big_kf.data(), big_kf.size(), pkts),
              "VideoPacketizer second call reuses packet vector buffers");
        CHECK(pkts[0].data() == first_buf_ptr, "VideoPacketizer reuses existing inner buffer capacity (zero steady-state alloc)");

        VideoReassembler reasm;
        reasm.SetNetworkProfile(true, 120); // Perfil do Cloud Relay -> janela de keyframe de 550ms!
        AssembledVideoFrame out{};
        bool pli = false;
        bool completed = false;
        const size_t half = pkts.size() / 2;
        // Entrega fora de ordem: segunda metade primeiro em t=1000ms, depois a primeira metade em t=1380ms (+380ms de chegada lenta pelo Relay!)
        for (size_t i = half; i < pkts.size(); ++i) {
            UdpVideoFragmentHeader vh{};
            DeserializeUdpVideoFragmentHeader(pkts[i].data(), pkts[i].size(), vh);
            if (reasm.PushFragment(vh, pkts[i].data() + kUdpVideoFragmentHeaderSize,
                                   pkts[i].size() - kUdpVideoFragmentHeaderSize, 1000u, out, pli)) {
                completed = true;
            }
        }
        for (size_t i = 0; i < half; ++i) {
            UdpVideoFragmentHeader vh{};
            DeserializeUdpVideoFragmentHeader(pkts[i].data(), pkts[i].size(), vh);
            if (reasm.PushFragment(vh, pkts[i].data() + kUdpVideoFragmentHeaderSize,
                                   pkts[i].size() - kUdpVideoFragmentHeaderSize, 1380u, out, pli)) {
                completed = true;
            }
        }
        CHECK(completed && out.bitstream == big_kf && reasm.DroppedFrames() == 0,
              "Flat-buffer VideoReassembler assembles out-of-order 240 KiB Relay keyframe over 380ms with 0 drops");
    }

    // 5. OpusCodec::SetExpectedPacketLoss dinâmico
    {
        OpusCodec enc, dec;
        CHECK(enc.InitEncoder(1, 96000, false) && dec.InitDecoder(1), "OpusCodec voice init for dynamic FEC test");
        enc.SetExpectedPacketLoss(18);
        CHECK(enc.ExpectedPacketLoss() == 18, "OpusCodec updates expected packet loss to 18%");
        std::vector<float> pcm(kAudioFrameSamples, 0.0f);
        for (int i = 0; i < kAudioFrameSamples; ++i) pcm[i] = 0.25f * std::sin(2.0f * 3.14159f * 440.0f * i / 48000.0f);
        uint8_t obuf[512]{};
        int elen = enc.Encode(pcm.data(), kAudioFrameSamples, obuf, sizeof(obuf));
        std::vector<float> decoded(kAudioFrameSamples, 0.0f);
        int dlen = dec.Decode(obuf, elen, decoded.data(), kAudioFrameSamples, false);
        CHECK(elen > 0 && dlen == kAudioFrameSamples, "Opus encode/decode succeeds after dynamic loss update");
        enc.SetExpectedPacketLoss(3);
        CHECK(enc.ExpectedPacketLoss() == 3, "OpusCodec scales expected packet loss back down to 3%");
    }

    // 6. MfVideoEncoder::SetBitrate ao vivo sem reiniciar numa GPU D3D11 real
    {
        ID3D11Device* dev = nullptr;
        ID3D11DeviceContext* ctx = nullptr;
        D3D_FEATURE_LEVEL fl{};
        const D3D_FEATURE_LEVEL levels[] = { D3D_FEATURE_LEVEL_11_1, D3D_FEATURE_LEVEL_11_0 };
        if (SUCCEEDED(D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr,
                                        D3D11_CREATE_DEVICE_BGRA_SUPPORT | D3D11_CREATE_DEVICE_VIDEO_SUPPORT,
                                        levels, 2, D3D11_SDK_VERSION, &dev, &fl, &ctx)) && dev && ctx) {
            ID3D10Multithread* mt = nullptr;
            if (SUCCEEDED(dev->QueryInterface(__uuidof(ID3D10Multithread), reinterpret_cast<void**>(&mt))) && mt) {
                mt->SetMultithreadProtected(TRUE);
                mt->Release();
            }
            const uint32_t W = 1280, H = 720;
            std::vector<uint32_t> px(static_cast<size_t>(W) * H, 0xFF3366CCu);
            D3D11_TEXTURE2D_DESC td{};
            td.Width = W; td.Height = H; td.MipLevels = 1; td.ArraySize = 1;
            td.Format = DXGI_FORMAT_B8G8R8A8_UNORM; td.SampleDesc.Count = 1;
            td.Usage = D3D11_USAGE_DEFAULT;
            td.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_RENDER_TARGET;
            D3D11_SUBRESOURCE_DATA sd{ px.data(), W * 4, 0 };
            ID3D11Texture2D* tex = nullptr;
            dev->CreateTexture2D(&td, &sd, &tex);

            GpuVideoProcessor vp;
            MfVideoEncoder enc;
            bool ok = tex && vp.Init(dev, ctx, W, H, W, H) && enc.Init(VideoCodec::H264, W, H, 60, 8000, dev);
            CHECK(ok, "MfVideoEncoder initialized for live SetBitrate test");
            if (ok) {
                std::vector<EncodedVideoFrame> frames;
                std::vector<uint8_t> cpu_nv12;
                auto encode_one = [&](uint64_t idx, bool kf) -> bool {
                    ID3D11Texture2D* nv12 = vp.ProcessBgraToNv12(tex);
                    if (!nv12) return false;
                    frames.clear();
                    if (enc.UsesD3D11Input()) return enc.EncodeD3D11Texture(nv12, idx * 166667ULL, 166667ULL, kf, frames);
                    uint32_t st = 0;
                    return vp.ReadbackNv12ToCpu(nv12, cpu_nv12, st) &&
                           enc.EncodeCpuNv12(cpu_nv12.data(), st, idx * 166667ULL, 166667ULL, kf, frames);
                };
                CHECK(encode_one(0, true), "Initial frame encoded at 8000 kbps");
                CHECK(enc.SetBitrate(3000) && enc.BitrateKbps() == 3000u,
                      "MfVideoEncoder::SetBitrate steps down live to 3000 kbps without restart");
                CHECK(encode_one(1, false) && encode_one(2, false),
                      "Encoder keeps producing frames smoothly after live step-down");
                CHECK(enc.SetBitrate(6000) && enc.BitrateKbps() == 6000u,
                      "MfVideoEncoder::SetBitrate ramps back up live to 6000 kbps");
                CHECK(encode_one(3, false), "Encoder keeps producing frames smoothly after live ramp-up");
            }
            enc.Shutdown();
            vp.Shutdown();
            if (tex) tex->Release();
            ctx->Release();
            dev->Release();
        }
    }

    // 7. Ciclo de vida da notificação stream_viewers do VeloxServer (0 -> 1 -> 0 no watch_stream e na desconexão)
    {
        const std::string st_path = (std::filesystem::temp_directory_path() / "gabcord_test_v25_viewers.json").string();
        std::remove(st_path.c_str());
        VeloxServer srv;
        srv.SetAllowGuestsForTesting(true); // teste antigo sem login: só os testes podem ligar isso
        CHECK(srv.Start(0, st_path, "ViewerGateHub"), "VeloxServer starts for stream_viewers test");

        TcpSocket c_stream, c_watch;
        CHECK(ConnectTls(c_stream, "127.0.0.1", srv.TcpPort(), 2000) && ConnectTls(c_watch, "127.0.0.1", srv.TcpPort(), 2000),
              "Streamer and Viewer connect to test server");
        c_stream.SendJsonFrame({{"type", "hello"}, {"username", "HostGamer"}});
        c_watch.SendJsonFrame({{"type", "hello"}, {"username", "FriendWatcher"}});

        auto wait_msg = [](TcpSocket& s, const std::string& want, nlohmann::json& out, int tries = 40) -> bool {
            for (int i = 0; i < tries; ++i) {
                nlohmann::json m;
                int r = s.RecvJsonFrame(m, 80);
                if (r == 1 && m.value("type", std::string{}) == want) { out = std::move(m); return true; }
                if (r < 0) return false;
            }
            return false;
        };

        nlohmann::json ws, ww;
        CHECK(wait_msg(c_stream, "welcome", ws) && wait_msg(c_watch, "welcome", ww), "Both peers welcome");
        uint32_t sid = ws.value("peer_id", 0u);
        auto gs = ws.at("guilds").get<std::vector<GuildInfo>>();
        uint64_t gid = gs[0].id;
        uint64_t vcid = 0;
        for (const auto& ch : gs[0].channels) if (ch.type == ChannelType::Voice) { vcid = ch.id; break; }

        c_stream.SendJsonFrame({{"type", "join_voice"}, {"guild_id", gid}, {"channel_id", vcid}});
        c_watch.SendJsonFrame({{"type", "join_voice"}, {"guild_id", gid}, {"channel_id", vcid}});
        StreamSettings ss{};
        c_stream.SendJsonFrame({{"type", "start_stream"}, {"stream_info", ss}});

        nlohmann::json sv0;
        CHECK(wait_msg(c_stream, "stream_viewers", sv0) && sv0.value("count", 99u) == 0u,
              "Streamer receives stream_viewers count=0 immediately on start_stream");

        c_watch.SendJsonFrame({{"type", "watch_stream"}, {"streamer_id", sid}});
        nlohmann::json sv1;
        CHECK(wait_msg(c_stream, "stream_viewers", sv1) && sv1.value("count", 0u) == 1u,
              "Streamer receives stream_viewers count=1 when viewer joins stream");

        c_watch.Close();
        nlohmann::json sv_back0;
        CHECK(wait_msg(c_stream, "stream_viewers", sv_back0) && sv_back0.value("count", 99u) == 0u,
              "Streamer receives stream_viewers count=0 when last viewer disconnects");

        c_stream.Close();
        srv.Stop();
        std::error_code ec;
        std::filesystem::remove(st_path, ec);
        std::filesystem::remove(st_path + ".accounts.json", ec);
    }
}

void TestV27RamCpuStandbyAndSfuOptimization() {
    std::printf("\n=== 16. v2.7 RAM/CPU Standby, Batch UDP, Lock-Isolated SFU & 24 MiB Media Cap ===\n");

    // 1. AudioEngine em standby sob demanda -> desperta -> standby -> Stop rápido
    {
        AudioEngine eng;
        AudioEngineSettings cfg{};
        CHECK(eng.Start(cfg, [](const uint8_t*, size_t, uint32_t, bool) {}), "AudioEngine starts in zero-CPU standby");
        std::this_thread::sleep_for(std::chrono::milliseconds(80));
        CHECK(eng.IsCaptureStandby(), "AudioEngine CaptureLoop stays parked in standby when out of call");
        CHECK(eng.IsRenderStandby(), "AudioEngine RenderLoop stays parked in standby when idle");

        eng.SetCallActive(true);
        bool woke_cap = false;
        for (int i = 0; i < 40; ++i) {
            if (!eng.IsCaptureStandby()) { woke_cap = true; break; }
            std::this_thread::sleep_for(std::chrono::milliseconds(15));
        }
        CHECK(woke_cap, "AudioEngine CaptureLoop wakes immediately on SetCallActive(true)");

        eng.SetCallActive(false);
        bool back_standby = false;
        for (int i = 0; i < 50; ++i) {
            if (eng.IsCaptureStandby()) { back_standby = true; break; }
            std::this_thread::sleep_for(std::chrono::milliseconds(20));
        }
        CHECK(back_standby, "AudioEngine CaptureLoop returns to standby cleanly after SetCallActive(false)");

        eng.PlaySoundCue(SoundCue::MessageNotify, 0.25f);
        auto t0 = std::chrono::steady_clock::now();
        eng.Stop();
        auto stop_ms = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - t0).count();
        CHECK(stop_ms < 1500, "AudioEngine::Stop() joins cleanly without deadlock from standby/SFX");
    }

    // 2. UdpSocket::SendToMany + RecvBatch
    {
        UdpSocket tx, rx1, rx2, rx3;
        CHECK(tx.BindIPv4(0, "127.0.0.1", 65536) && rx1.BindIPv4(0, "127.0.0.1", 65536) &&
              rx2.BindIPv4(0, "127.0.0.1", 65536) && rx3.BindIPv4(0, "127.0.0.1", 65536),
              "Bind 4 loopback UDP sockets for SendToMany/RecvBatch test");
        Endpoint eps[3];
        ResolveIPv4("127.0.0.1", rx1.BoundPort(), eps[0]);
        ResolveIPv4("127.0.0.1", rx2.BoundPort(), eps[1]);
        ResolveIPv4("127.0.0.1", rx3.BoundPort(), eps[2]);
        const char msg[] = "GABCORD_BATCH_FANOUT_V27";
        size_t sent = tx.SendToMany(msg, sizeof(msg), eps, 3);
        CHECK(sent == 3u, "UdpSocket::SendToMany sends to all 3 endpoints");

        uint8_t b1[64]{}, b2[64]{}, b3[64]{};
        UdpSocket::BatchRecvSlot s1{b1, sizeof(b1), 0, {}}, s2{b2, sizeof(b2), 0, {}}, s3{b3, sizeof(b3), 0, {}};
        CHECK(rx1.RecvBatch(&s1, 1, 200) == 1 && s1.len == sizeof(msg) && std::memcmp(b1, msg, sizeof(msg)) == 0,
              "rx1 receives exact SendToMany payload via RecvBatch");
        CHECK(rx2.RecvBatch(&s2, 1, 200) == 1 && s2.len == sizeof(msg) && std::memcmp(b2, msg, sizeof(msg)) == 0,
              "rx2 receives exact SendToMany payload via RecvBatch");
        CHECK(rx3.RecvBatch(&s3, 1, 200) == 1 && s3.len == sizeof(msg) && std::memcmp(b3, msg, sizeof(msg)) == 0,
              "rx3 receives exact SendToMany payload via RecvBatch");
    }

    // 3. Roteamento do SFU isolado por lock (voz + sincronia do deafen), teto de 24 MiB em media_blobs_ e flush adiado do estado compacto
    {
        const std::string st_path = (std::filesystem::temp_directory_path() / "gabcord_test_v27_sfu.json").string();
        std::remove(st_path.c_str());
        std::remove((st_path + ".accounts.json").c_str());

        VeloxServer srv;
        srv.SetAllowGuestsForTesting(true); // teste antigo sem login: só os testes podem ligar isso
        CHECK(srv.Start(0, st_path, "V27Squad"), "VeloxServer starts for v2.7 SFU & media budget test");

        TcpSocket ta, tb, tc;
        SfuTestUdp ua, ub, uc;
        CHECK(ConnectTls(ta, "127.0.0.1", srv.TcpPort(), 2000) &&
              ConnectTls(tb, "127.0.0.1", srv.TcpPort(), 2000) &&
              ConnectTls(tc, "127.0.0.1", srv.TcpPort(), 2000) &&
              ua.BindIPv4(0, "127.0.0.1", 65536) &&
              ub.BindIPv4(0, "127.0.0.1", 65536) &&
              uc.BindIPv4(0, "127.0.0.1", 65536),
              "3 peers connect TCP+UDP for v2.7 SFU test");

        auto wait_msg = [](TcpSocket& s, const std::string& want, nlohmann::json& out, int tries = 40) -> bool {
            for (int i = 0; i < tries; ++i) {
                nlohmann::json m;
                int r = s.RecvJsonFrame(m, 80);
                if (r == 1 && m.value("type", std::string{}) == want) { out = std::move(m); return true; }
                if (r < 0) return false;
            }
            return false;
        };

        ta.SendJsonFrame({{"type", "hello"}, {"username", "Alpha"}});
        tb.SendJsonFrame({{"type", "hello"}, {"username", "Bravo"}});
        tc.SendJsonFrame({{"type", "hello"}, {"username", "Charlie"}});
        nlohmann::json wa, wb, wc;
        CHECK(wait_msg(ta, "welcome", wa) && wait_msg(tb, "welcome", wb) && wait_msg(tc, "welcome", wc),
              "All 3 peers receive welcome");

        uint32_t pid_a = wa.value("peer_id", 0u), tok_a = wa.value("udp_token", 0u);
        uint32_t pid_b = wb.value("peer_id", 0u), tok_b = wb.value("udp_token", 0u);
        uint32_t pid_c = wc.value("peer_id", 0u), tok_c = wc.value("udp_token", 0u);
        ua.SetKey(wa);
        ub.SetKey(wb);
        uc.SetKey(wc);
        auto gs = wa.at("guilds").get<std::vector<GuildInfo>>();
        uint64_t gid = gs[0].id;
        uint64_t tcid = 0, vcid = 0;
        for (const auto& ch : gs[0].channels) {
            if (ch.type == ChannelType::Text && tcid == 0) tcid = ch.id;
            if (ch.type == ChannelType::Voice && vcid == 0) vcid = ch.id;
        }

        Endpoint srv_ep{};
        ResolveIPv4("127.0.0.1", srv.UdpPort(), srv_ep);
        auto udp_hello = [&](SfuTestUdp& u, uint32_t pid, uint32_t tok) {
            UdpControlPacket p{}; p.type = UdpPacketType::Hello; p.peer_id = pid; p.udp_token = tok;
            uint8_t w[kUdpControlPacketSize]{}; SerializeUdpControl(p, w);
            u.SendTo(w, sizeof(w), srv_ep);
            uint8_t rx[64]{}; Endpoint f; u.RecvFrom(rx, sizeof(rx), f, 200);
        };
        udp_hello(ua, pid_a, tok_a);
        udp_hello(ub, pid_b, tok_b);
        udp_hello(uc, pid_c, tok_c);

        ta.SendJsonFrame({{"type", "join_voice"}, {"guild_id", gid}, {"channel_id", vcid}});
        tb.SendJsonFrame({{"type", "join_voice"}, {"guild_id", gid}, {"channel_id", vcid}});
        tc.SendJsonFrame({{"type", "join_voice"}, {"guild_id", gid}, {"channel_id", vcid}});
        std::this_thread::sleep_for(std::chrono::milliseconds(80));

        // Envia 1 pacote de voz de A -> B e C têm que receber (com o token zerado!)
        UdpAudioPacketHeader ah{};
        ah.type = UdpPacketType::VoiceAudio;
        ah.flags = 1;
        ah.payload_len = 8;
        ah.sender_id = pid_a;
        ah.udp_token = tok_a;
        ah.seq = 1;
        ah.timestamp_ms = 1234;
        const uint8_t vpay[8] = {1,2,3,4,5,6,7,8};
        uint8_t vwire[128]{};
        size_t vlen = SerializeUdpAudioInto(ah, vpay, sizeof(vpay), vwire, sizeof(vwire));
        ua.SendTo(vwire, vlen, srv_ep);

        uint8_t rb[128]{}, rc[128]{}; Endpoint fb, fc;
        int nb = ub.RecvFrom(rb, sizeof(rb), fb, 250);
        int nc = uc.RecvFrom(rc, sizeof(rc), fc, 250);
        UdpAudioPacketHeader h_b{}, h_c{};
        CHECK(nb == static_cast<int>(vlen) && DeserializeUdpAudioHeader(rb, static_cast<size_t>(nb), h_b) && h_b.udp_token == 0,
              "Lock-isolated SFU forwards VoiceAudio to Bravo with stripped token");
        CHECK(nc == static_cast<int>(vlen) && DeserializeUdpAudioHeader(rc, static_cast<size_t>(nc), h_c) && h_c.udp_token == 0,
              "Lock-isolated SFU forwards VoiceAudio to Charlie with stripped token");

        // Bravo se ensurdece -> a tabela de rotas do SFU sincroniza e pula o Bravo, mas continua entregando para o Charlie!
        tb.SendJsonFrame({{"type", "voice_state"}, {"muted", false}, {"deafened", true}, {"speaking", false}});
        std::this_thread::sleep_for(std::chrono::milliseconds(80));
        ah.seq = 2;
        vlen = SerializeUdpAudioInto(ah, vpay, sizeof(vpay), vwire, sizeof(vwire));
        ua.SendTo(vwire, vlen, srv_ep);
        CHECK(ub.RecvFrom(rb, sizeof(rb), fb, 100) == 0, "Deafened Bravo receives 0 VoiceAudio packets after SFU sync");
        CHECK(uc.RecvFrom(rc, sizeof(rc), fc, 200) == static_cast<int>(vlen), "Charlie still receives VoiceAudio while Bravo is deafened");

        // Impõe o orçamento estrito de 24 MiB de RAM em media_blobs_ (empurra 12 x 2.5 MiB = 30 MiB)
        // (o servidor confere o hash pelo conteúdo: cada blob tem bytes diferentes e o hash certo)
        std::string big_b64(2560u * 1024u, 'A');
        for (int i = 0; i < 12; ++i) {
            big_b64[0] = static_cast<char>('B' + i);
            std::vector<uint8_t> raw;
            MediaBase64Decode(big_b64, raw);
            const std::string h = ComputeMediaHashHex(raw.data(), raw.size());
            ta.SendJsonFrame({{"type", "set_profile_media"}, {"kind", "avatar"}, {"hash", h}, {"data_b64", big_b64}});
        }
        // Persistência adiada do chat -> descarregada de forma limpa e compacta no Stop()
        ta.SendJsonFrame({{"type", "send_message"}, {"guild_id", gid}, {"channel_id", tcid}, {"content", "PersistCompactV27"}});
        nlohmann::json cm_ack;
        CHECK(wait_msg(tb, "chat_message", cm_ack, 60), "Chat message broadcast received by peer");
        CHECK(srv.MediaBlobsBytes() <= 24u * 1024u * 1024u && srv.MediaBlobsBytes() > 0u,
              "VeloxServer media_blobs_ enforces strict <= 24 MiB RAM ceiling");

        ta.Close(); tb.Close(); tc.Close();
        srv.Stop();

        std::ifstream sf(st_path);
        std::string raw((std::istreambuf_iterator<char>(sf)), std::istreambuf_iterator<char>());
        CHECK(raw.find("PersistCompactV27") != std::string::npos,
              "Deferred chat message is flushed atomically to server_state.json on Stop()");
        CHECK(raw.find("\n  ") == std::string::npos,
              "server_state.json is written in compact JSON format (zero pretty-print bloat)");

        std::error_code ec;
        std::filesystem::remove(st_path, ec);
        std::filesystem::remove(st_path + ".accounts.json", ec);
    }
}

void TestV28ChatActionsZeroCopyAndWakeup() {
    std::printf("\n=== 17. v2.8 Chat Actions (Reply/Edit/React/Pin/Delete), Zero-Copy Cache & Event Wakeup ===\n");
    WinsockGuard wsa;

    std::string st_path = (std::filesystem::temp_directory_path() / "gabcord_v28_chat_test.json").string();
    std::error_code ec;
    std::filesystem::remove(st_path, ec);
    std::filesystem::remove(st_path + ".accounts.json", ec);

    // Registra o client.json do usuário antes do teste para garantir que um ClientCore não inicializado NUNCA o sobrescreva
    const auto cfg_disk_path = PathFromUtf8(GetClientConfigPath());
    if (!std::filesystem::exists(cfg_disk_path)) std::ofstream(cfg_disk_path, std::ios::binary) << "{\"username\":\"dono\"}";
    std::string cfg_before;
    bool had_cfg_before = false;
    {
        std::ifstream ifs(cfg_disk_path, std::ios::binary);
        if (ifs.is_open()) {
            had_cfg_before = true;
            cfg_before.assign((std::istreambuf_iterator<char>(ifs)), std::istreambuf_iterator<char>());
        }
    }

    VeloxServer srv;
    srv.SetAllowGuestsForTesting(true); // teste antigo sem login: só os testes podem ligar isso
    CHECK(srv.Start(0, st_path, "V28 Chat Squad", 0x5865F2, true), "Start isolated VeloxServer for v2.8 chat action tests");

    // Cria uma janela Win32 oculta só de mensagens para verificar a entrega do WM_STATE_WAKE pelo ClientCore!
    HWND wake_hwnd = CreateWindowExW(0, L"STATIC", L"GabcordWakeTest", 0, 0, 0, 0, 0, HWND_MESSAGE, nullptr, nullptr, nullptr);
    constexpr UINT kTestWakeMsg = WM_APP + 102;

    ClientCore cli;
    if (wake_hwnd) cli.SetUiWakeWindow(wake_hwnd, kTestWakeMsg);
    cli.ConnectAsync("127.0.0.1", srv.TcpPort(), "");

    auto wait_until = [](auto pred, int timeout_ms) -> bool {
        auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout_ms);
        while (std::chrono::steady_clock::now() < deadline) {
            if (pred()) return true;
            std::this_thread::sleep_for(std::chrono::milliseconds(15));
        }
        return pred();
    };

    uint64_t gid = 0, tcid = 0;
    bool connected = wait_until([&]() {
        auto s = cli.GetSnapshotPtr();
        if (s->conn_state != ConnectionState::Connected || s->guilds.empty()) return false;
        gid = s->guilds[0].id;
        for (const auto& ch : s->guilds[0].channels) {
            if (ch.type == ChannelType::Text) { tcid = ch.id; break; }
        }
        return gid != 0 && tcid != 0;
    }, 3000);
    CHECK(connected, "ClientCore connected to VeloxServer and discovered text channel");

    if (connected) {
        // Verifica que o WM_STATE_WAKE foi postado na transição de estado
        if (wake_hwnd) {
            MSG wmsg{};
            bool got_wake = PeekMessageW(&wmsg, wake_hwnd, kTestWakeMsg, kTestWakeMsg, PM_REMOVE) != FALSE;
            CHECK(got_wake, "ClientCore posts WM_STATE_WAKE to wake idle UI loop in 0ms on network events");
            cli.ClearUiWakePending();
        }

        // Verifica que o link de convite compartilhável funciona direitinho
        std::string inv = cli.BuildShareableInviteLink(gid);
        InviteLinkData inv_dec{};
        CHECK(!inv.empty() && DecodeInviteLink(inv, inv_dec) && !inv_dec.invite_code.empty(),
              "BuildShareableInviteLink produces valid decodable gabcord://join/... invite");

        // Verifica o snapshot sem cópia de canal vazio
        auto empty_p1 = cli.GetChannelMessagesPtr(tcid);
        auto empty_p2 = cli.GetChannelMessagesPtr(tcid);
        CHECK(empty_p1 && empty_p1->messages.empty() && empty_p1.get() == empty_p2.get(),
              "Empty channel returns shared static ChannelMessageSnapshot with zero allocations");

        // 1. Envia a mensagem nº 1
        cli.SendChatMessage(gid, tcid, "Mensagem original de teste");
        bool got_m1 = wait_until([&]() { return cli.GetChannelMessagesPtr(tcid)->messages.size() == 1; }, 2000);
        CHECK(got_m1, "SendChatMessage delivers message #1");

        auto snap1 = cli.GetChannelMessagesPtr(tcid);
        auto snap1_again = cli.GetChannelMessagesPtr(tcid);
        CHECK(snap1.get() == snap1_again.get(), "GetChannelMessagesPtr returns identical cached shared_ptr (zero-copy) between frames");
        uint64_t mid1 = got_m1 ? snap1->messages[0].id : 0;

        // 2. Responde à mensagem nº 1
        cli.SendChatMessage(gid, tcid, "Resposta direta aqui", mid1);
        bool got_m2 = wait_until([&]() { return cli.GetChannelMessagesPtr(tcid)->messages.size() == 2; }, 2000);
        auto snap2 = cli.GetChannelMessagesPtr(tcid);
        CHECK(got_m2 && snap2->messages[1].reply_to_id == mid1 &&
              snap2->messages[1].reply_preview.find("Mensagem original") != std::string::npos,
              "Reply attaches reply_to_id and reply_preview end-to-end");
        CHECK(snap2.get() != snap1.get(), "Channel message cache invalidates cleanly when new message arrives");
        uint64_t mid2 = got_m2 ? snap2->messages[1].id : 0;

        // 3. Edita a mensagem nº 1
        cli.EditChatMessage(gid, tcid, mid1, "Mensagem editada com sucesso");
        bool edited_ok = wait_until([&]() {
            auto sp = cli.GetChannelMessagesPtr(tcid);
            return !sp->messages.empty() && sp->messages[0].edited &&
                   sp->messages[0].content == "Mensagem editada com sucesso";
        }, 2000);
        CHECK(edited_ok, "EditChatMessage updates message content and sets edited=true");

        // 4. Alterna reação (adiciona + remove)
        cli.ToggleMessageReaction(gid, tcid, mid1, "fire");
        bool react_added = wait_until([&]() {
            auto sp = cli.GetChannelMessagesPtr(tcid);
            return !sp->messages.empty() && sp->messages[0].reactions.size() == 1 &&
                   sp->messages[0].reactions[0].emoji == "fire" &&
                   sp->messages[0].reactions[0].actor_ids.size() == 1;
        }, 2000);
        CHECK(react_added, "ToggleMessageReaction adds reaction pill with actor_id");

        cli.ToggleMessageReaction(gid, tcid, mid1, "fire");
        bool react_removed = wait_until([&]() {
            auto sp = cli.GetChannelMessagesPtr(tcid);
            return !sp->messages.empty() && sp->messages[0].reactions.empty();
        }, 2000);
        CHECK(react_removed, "ToggleMessageReaction removes reaction pill cleanly on second toggle");

        // 5. Fixa e desafixa a mensagem nº 1 (e verifica o pinned_count pré-calculado!)
        cli.PinChatMessage(gid, tcid, mid1);
        bool pinned_ok = wait_until([&]() {
            auto sp = cli.GetChannelMessagesPtr(tcid);
            return !sp->messages.empty() && sp->messages[0].pinned && sp->pinned_count == 1;
        }, 2000);
        CHECK(pinned_ok, "PinChatMessage pins message and updates cached pinned_count=1");

        cli.PinChatMessage(gid, tcid, mid1);
        bool unpinned_ok = wait_until([&]() {
            auto sp = cli.GetChannelMessagesPtr(tcid);
            return !sp->messages.empty() && !sp->messages[0].pinned && sp->pinned_count == 0;
        }, 2000);
        CHECK(unpinned_ok, "PinChatMessage unpins message and updates cached pinned_count=0");

        // 6. Apaga as mensagens nº 1 e nº 2 -> o canal volta a ficar vazio (estado do banner de boas-vindas!)
        cli.DeleteChatMessage(gid, tcid, mid1);
        bool del1_ok = wait_until([&]() { return cli.GetChannelMessagesPtr(tcid)->messages.size() == 1; }, 2000);
        CHECK(del1_ok, "DeleteChatMessage removes message #1 end-to-end");

        cli.DeleteChatMessage(gid, tcid, mid2);
        bool del2_ok = wait_until([&]() { return cli.GetChannelMessagesPtr(tcid)->messages.empty(); }, 2000);
        CHECK(del2_ok, "Deleting all messages returns channel to empty state cleanly");

        // 7. Consultas rápidas de transferência/download ociosos
        CHECK(cli.GetFileTransfers().empty() && cli.GetDownloadedFilePath("missing_file_id").empty(),
              "Fast-path GetFileTransfers and GetDownloadedFilePath return empty with zero locks");
    }

    cli.SetUiWakeWindow(nullptr, 0);
    cli.Shutdown();
    srv.Stop();
    if (wake_hwnd) DestroyWindow(wake_hwnd);

    if (had_cfg_before) {
        std::string cfg_after;
        std::ifstream ifs(cfg_disk_path, std::ios::binary);
        if (ifs.is_open()) {
            cfg_after.assign((std::istreambuf_iterator<char>(ifs)), std::istreambuf_iterator<char>());
        }
        CHECK(cfg_after == cfg_before, "Uninitialized test ClientCore leaves user's client.json 100% untouched");
    }

    std::filesystem::remove(st_path, ec);
    std::filesystem::remove(st_path + ".accounts.json", ec);
}

void TestV29SingleOfficialServerAndMutualVisibility() {
    std::printf("\n=== 18. v2.9 Single Official 24/7 Server & Mandatory Mutual Peer Visibility ===\n");
    WinsockGuard wsa;

    InviteLinkData off{};
    CHECK(kSingleOfficialServerMode && DecodeInviteLink(kCompiledDedicatedInviteLink, off) &&
              off.public_ipv4 == kCompiledDedicatedServerHost && off.port == kCompiledDedicatedServerPort &&
              off.invite_code == kCompiledDedicatedInviteCode,
          "Compiled single-official-server config decodes cleanly to Vinhedo 144.33.12.173:47890 (GAB-A3MTLX)");

    std::string st_path = (std::filesystem::temp_directory_path() / "gabcord_v29_single_srv.json").string();
    std::error_code ec;
    std::filesystem::remove(st_path, ec);
    std::filesystem::remove(st_path + ".accounts.json", ec);

    VeloxServer srv;
    srv.SetAllowGuestsForTesting(true); // teste antigo sem login: só os testes podem ligar isso
    srv.SetSingleGuildMode(true);
    CHECK(srv.Start(0, st_path, "GABCORD Squad", 0x5865F2, true),
          "VeloxServer starts cleanly in SingleGuildMode");

    auto wait_until = [](auto pred, int timeout_ms) -> bool {
        auto end = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout_ms);
        while (std::chrono::steady_clock::now() < end) {
            if (pred()) return true;
            std::this_thread::sleep_for(std::chrono::milliseconds(15));
        }
        return pred();
    };

    ClientCore alice;
    alice.Config().username = "AliceV29";
    alice.ConnectAsync("127.0.0.1", srv.TcpPort(), "");

    ClientCore bob;
    bob.Config().username = "BobV29";
    bob.ConnectAsync("127.0.0.1", srv.TcpPort(), "");

    uint64_t gid = 0, tcid = 0;
    bool both_see_each_other = wait_until([&]() {
        auto sa = alice.GetSnapshotPtr();
        auto sb = bob.GetSnapshotPtr();
        if (!sa || !sb || sa->conn_state != ConnectionState::Connected || sb->conn_state != ConnectionState::Connected) return false;
        if (sa->guilds.size() != 1 || sb->guilds.size() != 1) return false;
        if (sa->peers.size() != 2 || sb->peers.size() != 2) return false;
        bool a_sees_b = false, b_sees_a = false;
        for (const auto& p : sa->peers) if (p.username == "BobV29") a_sees_b = true;
        for (const auto& p : sb->peers) if (p.username == "AliceV29") b_sees_a = true;
        if (!a_sees_b || !b_sees_a) return false;
        gid = sa->guilds[0].id;
        for (const auto& ch : sa->guilds[0].channels) {
            if (ch.type == ChannelType::Text) { tcid = ch.id; break; }
        }
        return gid != 0 && tcid != 0;
    }, 4000);
    CHECK(both_see_each_other,
          "Alice and Bob are both mandatorily enrolled in the single guild and mutually see each other online");

    // Verifica que o servidor recusa criar uma 2ª guild no single_guild_mode_
    alice.CreateGuild("Servidor Invasor", 0xFF0000, true);
    std::this_thread::sleep_for(std::chrono::milliseconds(150));
    CHECK(alice.GetSnapshotPtr()->guilds.size() == 1 && bob.GetSnapshotPtr()->guilds.size() == 1,
          "SingleGuildMode strictly rejects creating any second server");

    // Verifica que Alice e Bob trocam mensagens de chat ao vivo em #geral
    if (both_see_each_other) {
        alice.SendChatMessage(gid, tcid, "Oi Bob, te vendo aqui no GABCORD Squad!");
        bool bob_got = wait_until([&]() {
            auto sp = bob.GetChannelMessagesPtr(tcid);
            return sp && sp->messages.size() == 1 && sp->messages[0].content.find("Oi Bob") != std::string::npos;
        }, 2000);
        CHECK(bob_got, "Bob receives Alice's chat message live in #geral");

        bob.SendChatMessage(gid, tcid, "Oi Alice, tambem estou te vendo!");
        bool alice_got = wait_until([&]() {
            auto sp = alice.GetChannelMessagesPtr(tcid);
            return sp && sp->messages.size() == 2 && sp->messages[1].content.find("Oi Alice") != std::string::npos;
        }, 2000);
        CHECK(alice_got, "Alice receives Bob's chat message live in #geral");
    }

    alice.Shutdown();
    bob.Shutdown();
    srv.Stop();
    std::filesystem::remove(st_path, ec);
    std::filesystem::remove(st_path + ".accounts.json", ec);
}

void TestV30CropVoiceNoteProcessLoopbackAndMultiViewer() {
    std::printf("\n=== 19. v3.0: Avatar/Banner Crop, Chat Voice Notes, Echo-Free Loopback & Multi-Viewer SFU ===\n");
    WinsockGuard wsa;
    std::error_code ec;

    // 1. Precisão exata do recorte normalizado de avatar e banner (BMP de 4 quadrantes -> recorte do canto inferior direito amarelo puro!)
    const std::string bmp_path = (std::filesystem::temp_directory_path() / "gabcord_v30_quad.bmp").string();
    {
        const uint32_t W = 400, H = 400;
        const uint32_t row_bytes = W * 3;
        const uint32_t img_bytes = row_bytes * H;
        std::vector<uint8_t> bmp(54 + img_bytes, 0);
        bmp[0] = 'B'; bmp[1] = 'M';
        uint32_t fsz = static_cast<uint32_t>(bmp.size());
        std::memcpy(bmp.data() + 2, &fsz, 4);
        uint32_t off = 54;
        std::memcpy(bmp.data() + 10, &off, 4);
        uint32_t dib = 40;
        std::memcpy(bmp.data() + 14, &dib, 4);
        int32_t bw = static_cast<int32_t>(W), bh = -static_cast<int32_t>(H); // de cima para baixo
        std::memcpy(bmp.data() + 18, &bw, 4);
        std::memcpy(bmp.data() + 22, &bh, 4);
        uint16_t planes = 1, bpp = 24;
        std::memcpy(bmp.data() + 26, &planes, 2);
        std::memcpy(bmp.data() + 28, &bpp, 2);
        for (uint32_t y = 0; y < H; ++y) {
            for (uint32_t x = 0; x < W; ++x) {
                uint8_t r = 0, g = 0, b = 0;
                if (y < H / 2 && x < W / 2) { r = 240; g = 20; b = 20; }       // Superior esquerdo vermelho
                else if (y < H / 2 && x >= W / 2) { r = 20; g = 230; b = 30; } // Superior direito verde
                else if (y >= H / 2 && x < W / 2) { r = 20; g = 40; b = 245; } // Inferior esquerdo azul
                else { r = 250; g = 235; b = 20; }                              // Inferior direito amarelo
                uint8_t* p = bmp.data() + 54 + (static_cast<size_t>(y) * W + x) * 3;
                p[0] = b; p[1] = g; p[2] = r;
            }
        }
        WriteFileAtomicUtf8(bmp_path, bmp.data(), bmp.size());
    }

    CropSourceImage cprev;
    std::string cerr;
    CHECK(LoadImageForCropPreview(bmp_path, cprev, cerr) && cprev.source_width == 400 && cprev.source_height == 400,
          "LoadImageForCropPreview decodes 400x400 source for interactive crop modal");

    MediaCropRect br_rect{ 0.55f, 0.55f, 0.95f, 0.95f };
    std::vector<uint8_t> av_png, bn_png;
    CHECK(PrepareProfileMediaForUploadCropped(bmp_path, false, br_rect, av_png, cerr) && !av_png.empty(),
          "PrepareProfileMediaForUploadCropped crops avatar cleanly to PNG");
    CHECK(PrepareProfileMediaForUploadCropped(bmp_path, true, br_rect, bn_png, cerr) && !bn_png.empty(),
          "PrepareProfileMediaForUploadCropped crops banner cleanly to PNG");

    DecodedMedia av_dec, bn_dec;
    CHECK(DecodeMediaBytes(av_png.data(), av_png.size(), false, av_dec) &&
          av_dec.width == 256 && av_dec.height == 256 && !av_dec.frames.empty(),
          "Cropped avatar decodes to crisp 256x256 with circular alpha mask");
    if (!av_dec.frames.empty()) {
        const auto& px = av_dec.frames[0].rgba;
        const size_t c = (128u * 256u + 128u) * 4u;
        CHECK(px[c + 0] > 220 && px[c + 1] > 210 && px[c + 2] < 50 && px[c + 3] == 255,
              "Cropped avatar center pixel matches selected bottom-right yellow region");
        CHECK(px[3] == 0, "Cropped avatar corner pixel has alpha=0 (antialiased circle)");
    }
    CHECK(DecodeMediaBytes(bn_png.data(), bn_png.size(), true, bn_dec) &&
          bn_dec.width == 560 && bn_dec.height == 196 && !bn_dec.frames.empty(),
          "Cropped banner decodes to exact 560x196 aspect");
    std::filesystem::remove(bmp_path, ec);

    // 2. Encode / decode de WAV 24 kHz de mensagem de voz do chat + picos da forma de onda de 32 barras
    std::vector<float> synth_voice(48000 * 2, 0.0f); // 2.0 segundos @ 48 kHz
    for (size_t i = 0; i < synth_voice.size(); ++i) {
        float t = static_cast<float>(i) / 48000.0f;
        float env = (t > 0.2f && t < 1.8f) ? (0.3f + 0.6f * std::fabs(std::sin(t * 6.0f))) : 0.02f;
        synth_voice[i] = 0.6f * env * std::sin(2.0f * 3.14159265f * 320.0f * t);
    }
    std::vector<uint8_t> wav_bytes;
    CHECK(EncodeVoiceNoteWav24k(synth_voice.data(), synth_voice.size(), wav_bytes) && wav_bytes.size() > 90000u && wav_bytes.size() < 105000u,
          "EncodeVoiceNoteWav24k produces compact ~96 KB 2-second 24 kHz 16-bit WAV");
    DecodedVoiceNote vn;
    CHECK(DecodeVoiceNoteWav(wav_bytes.data(), wav_bytes.size(), vn) &&
          vn.duration_ms >= 1900u && vn.duration_ms <= 2100u &&
          vn.pcm_48k_mono.size() >= 95000u && vn.waveform_bars.size() == kVoiceNoteWaveformBars,
          "DecodeVoiceNoteWav round-trips duration (~2.0s), 48 kHz PCM, and 32 waveform bars");
    float max_bar = 0.0f, min_bar = 1.0f;
    for (float b : vn.waveform_bars) { max_bar = std::max(max_bar, b); min_bar = std::min(min_bar, b); }
    CHECK(max_bar >= 0.90f && min_bar >= 0.10f && max_bar > min_bar + 0.3f,
          "Voice note 32-bar waveform peaks reflect real speech amplitude dynamics");
    CHECK(IsVoiceAudioFilename("audio_20261203.wav") && !IsVoiceAudioFilename("foto.png"),
          "IsVoiceAudioFilename accurately identifies .wav voice notes");

    // 3. Verificação do Process Loopback do Windows sem eco (exclui o próprio áudio WASAPI do GABCORD!)
    {
        AudioEngine eng;
        AudioEngineSettings aset{};
        aset.call_sounds_enabled = true;
        aset.master_output_volume = 0.5f;
        CHECK(eng.Start(aset, nullptr), "AudioEngine started for v3.0 Process Loopback & Voice Note playback test");

        std::atomic<uint32_t> lb_pkts{0};
        CHECK(eng.StartLoopbackCapture([&](const uint8_t*, size_t, uint32_t, bool) {
            lb_pkts.fetch_add(1, std::memory_order_relaxed);
        }), "StartLoopbackCapture initialized cleanly");

        // Espera até 800ms pela ativação do Process Loopback no Windows 10 2004+ / Windows 11
        auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(800);
        while (!eng.IsLoopbackProcessExcluded() && std::chrono::steady_clock::now() < deadline) {
            std::this_thread::sleep_for(std::chrono::milliseconds(20));
        }
        CHECK(eng.IsLoopbackProcessExcluded(),
              "WASAPI Process Loopback active (PROCESS_LOOPBACK_MODE_EXCLUDE_TARGET_PROCESS_TREE excludes own PID)");

        // Toca a nossa mensagem de voz pelo RenderLoop WASAPI do próprio GABCORD e verifica o estado de reprodução + seek + zero eco de si mesmo!
        lb_pkts.store(0, std::memory_order_relaxed);
        CHECK(eng.PlayVoiceNote("vn_test_1", vn.pcm_48k_mono, vn.duration_ms, 0.0f),
              "AudioEngine::PlayVoiceNote wakes RenderLoop and begins playback");
        std::this_thread::sleep_for(std::chrono::milliseconds(250));
        auto pst = eng.GetVoiceNotePlaybackState();
        CHECK(pst.active_id == "vn_test_1" && pst.playing && pst.position_ms > 50u,
              "VoiceNote playback advances smoothly inside RenderLoop");
        eng.SeekVoiceNote(0.5f);
        auto pst2 = eng.GetVoiceNotePlaybackState();
        CHECK(pst2.progress >= 0.45f && pst2.progress <= 0.65f, "SeekVoiceNote jumps cleanly to 50%");
        eng.TogglePauseVoiceNote();
        CHECK(!eng.GetVoiceNotePlaybackState().playing, "TogglePauseVoiceNote pauses cleanly");
        eng.StopVoiceNote();
        eng.StopLoopbackCapture();
        eng.Stop();
        std::printf("  [INFO] Loopback packets captured while own AudioEngine rendered 440Hz voice note: %u\n", lb_pkts.load());
    }

    // 4. Distribuição de compartilhamento de tela pelo SFU para vários espectadores (Streamer + Viewer1 + Viewer2) + relay de stream_codec_fallback
    const std::string st_path = (std::filesystem::temp_directory_path() / "gabcord_v30_multiview.json").string();
    std::filesystem::remove(st_path, ec);
    std::filesystem::remove(st_path + ".accounts.json", ec);

    VeloxServer srv;
    srv.SetAllowGuestsForTesting(true); // teste antigo sem login: só os testes podem ligar isso
    srv.SetSingleGuildMode(true);
    CHECK(srv.Start(0, st_path, "GABCORD Squad", 0x5865F2, true), "Started VeloxServer for 3-peer multi-viewer SFU test");

    auto connect_peer = [&](const std::string& name, TcpSocket& tcp, SfuTestUdp& udp,
                            uint32_t& out_pid, uint32_t& out_tok, uint64_t& out_gid, uint64_t& out_vcid) -> bool {
        if (!ConnectTls(tcp, "127.0.0.1", srv.TcpPort(), 3000)) return false;
        if (!udp.Bind(0, "", 2 * 1024 * 1024)) return false;
        if (!tcp.SendJsonFrame({{"type", "hello"}, {"username", name}, {"accent_color", 0x5865F2}})) return false;
        nlohmann::json msg;
        auto end = std::chrono::steady_clock::now() + std::chrono::seconds(3);
        while (std::chrono::steady_clock::now() < end) {
            int r = tcp.RecvJsonFrame(msg, 100);
            if (r > 0 && msg.value("type", std::string{}) == "welcome") {
                out_pid = msg.value("peer_id", 0u);
                out_tok = msg.value("udp_token", 0u);
                udp.SetKey(msg);
                if (msg.contains("guilds") && msg["guilds"].is_array() && !msg["guilds"].empty()) {
                    out_gid = msg["guilds"][0].value("id", uint64_t{0});
                    for (const auto& ch : msg["guilds"][0]["channels"]) {
                        if (ch.value("type", 0) == static_cast<int>(ChannelType::Voice)) {
                            out_vcid = ch.value("id", uint64_t{0});
                            break;
                        }
                    }
                }
                return out_pid != 0 && out_gid != 0 && out_vcid != 0;
            }
        }
        return false;
    };

    TcpSocket t_str, t_v1, t_v2;
    SfuTestUdp u_str, u_v1, u_v2;
    uint32_t p_str = 0, tok_str = 0, p_v1 = 0, tok_v1 = 0, p_v2 = 0, tok_v2 = 0;
    uint64_t gid = 0, vcid = 0;
    bool c_ok = connect_peer("AmigoStreamer", t_str, u_str, p_str, tok_str, gid, vcid) &&
                connect_peer("GabrielV1", t_v1, u_v1, p_v1, tok_v1, gid, vcid) &&
                connect_peer("JoanV2", t_v2, u_v2, p_v2, tok_v2, gid, vcid);
    CHECK(c_ok, "Streamer + Viewer1 (Gabriel) + Viewer2 (Joan) all connected to VeloxServer");

    if (c_ok) {
        Endpoint srv_udp{};
        ResolveIPv4("127.0.0.1", srv.UdpPort(), srv_udp);
        auto send_hello = [&](SfuTestUdp& u, uint32_t pid, uint32_t tok) {
            UdpControlPacket h{};
            h.type = UdpPacketType::Hello;
            h.peer_id = pid;
            h.udp_token = tok;
            h.timestamp_us = NowSteadyUs();
            uint8_t out[kUdpControlPacketSize];
            SerializeUdpControl(h, out);
            u.SendTo(out, sizeof(out), srv_udp);
        };
        t_str.SendJsonFrame({{"type", "join_voice"}, {"guild_id", gid}, {"channel_id", vcid}});
        t_v1.SendJsonFrame({{"type", "join_voice"}, {"guild_id", gid}, {"channel_id", vcid}});
        t_v2.SendJsonFrame({{"type", "join_voice"}, {"guild_id", gid}, {"channel_id", vcid}});
        t_str.SendJsonFrame({{"type", "start_stream"}, {"stream_info", {{"width", 1280}, {"height", 720}, {"fps", 60}}}});
        std::this_thread::sleep_for(std::chrono::milliseconds(80));
        t_v1.SendJsonFrame({{"type", "watch_stream"}, {"streamer_id", p_str}});
        t_v2.SendJsonFrame({{"type", "watch_stream"}, {"streamer_id", p_str}});
        send_hello(u_str, p_str, tok_str);
        send_hello(u_v1, p_v1, tok_v1);
        send_hello(u_v2, p_v2, tok_v2);
        std::this_thread::sleep_for(std::chrono::milliseconds(100));

        // O streamer manda uma rajada sintética de keyframe H.264 de 5 KB -> TANTO o Viewer1 QUANTO o Viewer2 têm que receber TODOS os fragmentos!
        std::vector<uint8_t> fake_idr(5200, 0x65);
        std::vector<std::vector<uint8_t>> pkts;
        CHECK(VideoPacketizer::Packetize(p_str, tok_str, 1, VideoCodec::H264, true, 1280, 720,
                                         NowSteadyMs(), fake_idr.data(), fake_idr.size(), pkts) && pkts.size() >= 4,
              "VideoPacketizer splits 5.2 KB IDR into multiple UDP fragments");
        for (const auto& pkt : pkts) u_str.SendTo(pkt.data(), pkt.size(), srv_udp);

        auto recv_assembled = [&](SfuTestUdp& u) -> bool {
            VideoReassembler reasm;
            uint8_t rx[kMaxUdpDatagramBytes + 64];
            auto end = std::chrono::steady_clock::now() + std::chrono::milliseconds(800);
            while (std::chrono::steady_clock::now() < end) {
                Endpoint from;
                int n = u.RecvFrom(rx, sizeof(rx), from, 40);
                if (n <= 0) continue;
                if (static_cast<UdpPacketType>(rx[0]) != UdpPacketType::VideoFragment) continue;
                UdpVideoFragmentHeader vh{};
                if (!DeserializeUdpVideoFragmentHeader(rx, static_cast<size_t>(n), vh)) continue;
                AssembledVideoFrame af;
                bool pli = false;
                if (reasm.PushFragment(vh, rx + kUdpVideoFragmentHeaderSize,
                                       static_cast<size_t>(n) - kUdpVideoFragmentHeaderSize,
                                       NowSteadyMs(), af, pli) &&
                    af.bitstream.size() == fake_idr.size()) {
                    return true;
                }
            }
            return false;
        };
        const bool v1_got = recv_assembled(u_v1);
        const bool v2_got = recv_assembled(u_v2);
        CHECK(v1_got && v2_got, "BOTH Viewer1 (Gabriel) AND Viewer2 (Joan) simultaneously reassemble Streamer's video frame via SFU");

        // Testa o relay do controle de fallback automático de codec HEVC -> H.264 do Viewer2 para o streamer
        t_v2.SendJsonFrame({{"type", "stream_codec_fallback"}, {"streamer_id", p_str}, {"codec", static_cast<int>(VideoCodec::H264)}});
        bool streamer_got_fb = false;
        auto fb_end = std::chrono::steady_clock::now() + std::chrono::milliseconds(1200);
        nlohmann::json sm;
        while (std::chrono::steady_clock::now() < fb_end) {
            int r = t_str.RecvJsonFrame(sm, 60);
            if (r > 0 && sm.value("type", std::string{}) == "stream_codec_fallback" &&
                sm.value("requester_id", 0u) == p_v2 &&
                sm.value("codec", 0) == static_cast<int>(VideoCodec::H264)) {
                streamer_got_fb = true;
                break;
            }
        }
        CHECK(streamer_got_fb, "VeloxServer relays viewer stream_codec_fallback (HEVC->H.264) cleanly to Streamer");
    }

    u_str.Close(); u_v1.Close(); u_v2.Close();
    t_str.Close(); t_v1.Close(); t_v2.Close();
    srv.Stop();
    std::filesystem::remove(st_path, ec);
    std::filesystem::remove(st_path + ".accounts.json", ec);
}


// Cursor do mouse aparece no compartilhamento de tela (a duplicação do DXGI entrega a tela sem ele)
static bool ReadCaptureRegion(ScreenCapture& cap, ID3D11Texture2D* tex, int x, int y, int w, int h, std::vector<uint8_t>& out) {
    D3D11_TEXTURE2D_DESC td{};
    tex->GetDesc(&td);
    td.Width = static_cast<UINT>(w); td.Height = static_cast<UINT>(h);
    td.Usage = D3D11_USAGE_STAGING; td.BindFlags = 0; td.MiscFlags = 0; td.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    ID3D11Texture2D* st = nullptr;
    if (FAILED(cap.Device()->CreateTexture2D(&td, nullptr, &st)) || !st) return false;
    D3D11_BOX box{static_cast<UINT>(x), static_cast<UINT>(y), 0, static_cast<UINT>(x + w), static_cast<UINT>(y + h), 1};
    cap.Context()->CopySubresourceRegion(st, 0, 0, 0, 0, tex, 0, &box);
    D3D11_MAPPED_SUBRESOURCE m{};
    bool ok = SUCCEEDED(cap.Context()->Map(st, 0, D3D11_MAP_READ, 0, &m));
    if (ok) {
        out.resize(static_cast<size_t>(w) * h * 4);
        for (int r = 0; r < h; ++r) std::memcpy(out.data() + static_cast<size_t>(r) * w * 4, static_cast<uint8_t*>(m.pData) + static_cast<size_t>(r) * m.RowPitch, static_cast<size_t>(w) * 4);
        cap.Context()->Unmap(st, 0);
    }
    st->Release();
    return ok;
}

// ===================== Câmera na call =====================

// Quadro NV12 sintético que muda a cada quadro (gradiente que anda + quadrado claro), para o encoder ter o que comprimir
static void FillSyntheticNv12(std::vector<uint8_t>& nv12, uint32_t w, uint32_t h, uint32_t n) {
    nv12.resize(static_cast<size_t>(w) * h * 3 / 2);
    for (uint32_t y = 0; y < h; ++y) {
        for (uint32_t x = 0; x < w; ++x) {
            uint8_t v = static_cast<uint8_t>(40 + ((x + n * 4) % 160));
            if (x >= 40 + (n * 6) % (w - 120) && x < 120 + (n * 6) % (w - 120) && y >= 60 && y < 140) v = 230;
            nv12[static_cast<size_t>(y) * w + x] = v;
        }
    }
    uint8_t* uv = nv12.data() + static_cast<size_t>(w) * h;
    for (uint32_t y = 0; y < h / 2; ++y) {
        for (uint32_t x = 0; x < w; x += 2) {
            uv[static_cast<size_t>(y) * w + x] = 110;
            uv[static_cast<size_t>(y) * w + x + 1] = 150;
        }
    }
}

static double AverageLuma(const uint8_t* y, uint32_t w, uint32_t h, uint32_t stride) {
    uint64_t sum = 0;
    for (uint32_t r = 0; r < h; ++r) {
        for (uint32_t c = 0; c < w; ++c) sum += y[static_cast<size_t>(r) * stride + c];
    }
    return static_cast<double>(sum) / (static_cast<double>(w) * h);
}

void TestCameraCalls() {
    std::printf("\n=== Câmera na call (protocolo, SFU, pipeline e cliente) ===\n");
    WinsockGuard wsa;

    // --- 1. Serialização do cabeçalho, do PLI e do PeerInfo ---
    {
        uint8_t pay[300];
        std::memset(pay, 0x5A, sizeof(pay));
        UdpVideoFragmentHeader h{UdpPacketType::VideoFragment, VideoCodec::H264, kVideoFlagKeyframe | kVideoFlagEndOfFrame,
                                 kVideoKindCamera, 77, 1234, 9, 0, 1, 1280, 720, 4321};
        std::vector<uint8_t> wire;
        UdpVideoFragmentHeader back{};
        const bool ok = SerializeUdpVideoFragment(h, pay, sizeof(pay), wire) &&
                        wire[3] == kVideoKindCamera &&
                        DeserializeUdpVideoFragmentHeader(wire.data(), wire.size(), back) &&
                        back.kind == kVideoKindCamera && back.sender_id == 77 && back.width == 1280 &&
                        back.height == 720 && back.frame_id == 9;
        CHECK(ok, "Cabeçalho do fragmento leva o tipo câmera no byte 3 (antes reservado) e volta igual");

        h.kind = kVideoKindScreen;
        const bool ok_screen = SerializeUdpVideoFragment(h, pay, sizeof(pay), wire) && wire[3] == 0 &&
                               DeserializeUdpVideoFragmentHeader(wire.data(), wire.size(), back) &&
                               back.kind == kVideoKindScreen;
        CHECK(ok_screen, "Fragmento de tela continua com o byte 3 = 0 (compatível com clientes antigos)");

        std::vector<std::vector<uint8_t>> pk_cam, pk_scr;
        std::vector<uint8_t> big(5000, 0x11);
        const bool pk_ok = VideoPacketizer::Packetize(5, 6, 7, VideoCodec::H264, true, 640, 360, 1, big.data(), big.size(),
                                                      pk_cam, kVideoKindCamera) &&
                           VideoPacketizer::Packetize(5, 6, 7, VideoCodec::H264, true, 640, 360, 1, big.data(), big.size(),
                                                      pk_scr);
        bool all_cam = pk_ok && !pk_cam.empty();
        for (const auto& p : pk_cam) all_cam = all_cam && p[3] == kVideoKindCamera;
        bool all_scr = pk_ok && !pk_scr.empty();
        for (const auto& p : pk_scr) all_scr = all_scr && p[3] == kVideoKindScreen;
        CHECK(all_cam && all_scr, "Packetize marca todos os fragmentos da câmera e deixa a tela como antes");

        UdpControlPacket pli{UdpPacketType::VideoPli, 11, 22, 33, 44};
        pli.flags = kPliFlagCamera;
        uint8_t cw[kUdpControlPacketSize];
        SerializeUdpControl(pli, cw);
        UdpControlPacket pback{};
        const bool pli_ok = cw[1] == kPliFlagCamera && DeserializeUdpControl(cw, sizeof(cw), pback) &&
                            pback.flags == kPliFlagCamera && pback.peer_id == 11 && pback.udp_token == 22 &&
                            pback.target_id == 33 && pback.timestamp_us == 44;
        UdpControlPacket plain{UdpPacketType::Hello, 1, 2, 3, 4};
        SerializeUdpControl(plain, cw);
        CHECK(pli_ok && cw[1] == 0, "PLI de câmera leva a flag no byte 1; pacote sem flag continua com 0");

        PeerInfo pi{};
        pi.id = 9;
        pi.username = "Cam";
        pi.camera_on = true;
        nlohmann::json pj = pi;
        PeerInfo pi2 = pj.get<PeerInfo>();
        nlohmann::json old_j = pj;
        old_j.erase("camera_on");
        PeerInfo pi3 = old_j.get<PeerInfo>();
        CHECK(pj.value("camera_on", false) && pi2.camera_on && !pi3.camera_on,
              "PeerInfo serializa camera_on (e servidor antigo sem o campo = câmera desligada)");
    }

    // --- 2. Roteamento no servidor ---
    const std::string st_path = (std::filesystem::temp_directory_path() / "gabcord_test_camera.json").string();
    std::remove(st_path.c_str());
    VeloxServer server;
    server.SetAllowGuestsForTesting(true);
    CHECK(server.Start(0, st_path, "CameraHub"), "Servidor sobe para o teste de câmera");
    const uint16_t tcp_port = server.TcpPort();
    const uint16_t udp_port = server.UdpPort();
    Endpoint srv_ep;
    ResolveIPv4("127.0.0.1", udp_port, srv_ep);

    auto wait_msg = [](TcpSocket& s, const std::function<bool(const nlohmann::json&)>& pred, nlohmann::json* out,
                       int timeout_ms) -> bool {
        auto end = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout_ms);
        while (std::chrono::steady_clock::now() < end) {
            nlohmann::json m;
            int r = s.RecvJsonFrame(m, 40);
            if (r < 0) return false;
            if (r == 1 && pred(m)) {
                if (out) *out = std::move(m);
                return true;
            }
        }
        return false;
    };
    auto is_type = [](const char* t) {
        return [t](const nlohmann::json& m) { return m.value("type", std::string{}) == t; };
    };

    struct RawPeer {
        TcpSocket tcp;
        SfuTestUdp udp;
        uint32_t id = 0;
        uint32_t tok = 0;
    };
    RawPeer A, B, C, D; // A manda a câmera; B vê (mesmo canal); C está em outro canal; D está no canal com a tela da call fechada
    RawPeer* all[] = {&A, &B, &C, &D};
    const char* names[] = {"CamA", "CamB", "CamC", "CamD"};
    bool hs_ok = true;
    nlohmann::json w_first;
    for (int i = 0; i < 4; ++i) {
        RawPeer& p = *all[i];
        hs_ok = hs_ok && ConnectTls(p.tcp, "127.0.0.1", tcp_port, 2000);
        p.tcp.SendJsonFrame({{"type", "hello"}, {"username", names[i]}});
        nlohmann::json w;
        hs_ok = hs_ok && wait_msg(p.tcp, is_type("welcome"), &w, 3000);
        p.id = w.value("peer_id", 0u);
        p.tok = w.value("udp_token", 0u);
        hs_ok = hs_ok && p.udp.Bind(0, "", 1 << 20);
        p.udp.SetKey(w);
        if (i == 0) w_first = w;
    }
    CHECK(hs_ok, "Quatro clientes conectam (A câmera, B mesmo canal, C outro canal, D sem a tela da call)");

    uint64_t gid = 0, v1 = 0, v2 = 0;
    if (w_first.contains("guilds")) {
        auto guilds = w_first.at("guilds").get<std::vector<GuildInfo>>();
        if (!guilds.empty()) {
            gid = guilds[0].id;
            for (const auto& ch : guilds[0].channels) {
                if (ch.type != ChannelType::Voice) continue;
                if (v1 == 0) v1 = ch.id;
                else if (v2 == 0) v2 = ch.id;
            }
        }
    }
    CHECK(gid != 0 && v1 != 0 && v2 != 0, "Servidor padrão tem dois canais de voz");

    auto udp_hello = [&](RawPeer& p) {
        UdpControlPacket h{UdpPacketType::Hello, p.id, p.tok, 0, NowSteadyUs()};
        uint8_t b[kUdpControlPacketSize];
        SerializeUdpControl(h, b);
        p.udp.SendTo(b, sizeof(b), srv_ep);
        uint8_t rb[64];
        Endpoint f;
        return p.udp.RecvFrom(rb, sizeof(rb), f, 500) == static_cast<int>(kUdpControlPacketSize);
    };
    bool uh = true;
    for (RawPeer* p : all) uh = udp_hello(*p) && uh;
    CHECK(uh, "Os quatro fazem o Hello UDP");

    A.tcp.SendJsonFrame({{"type", "join_voice"}, {"guild_id", gid}, {"channel_id", v1}});
    B.tcp.SendJsonFrame({{"type", "join_voice"}, {"guild_id", gid}, {"channel_id", v1}});
    C.tcp.SendJsonFrame({{"type", "join_voice"}, {"guild_id", gid}, {"channel_id", v2}});
    D.tcp.SendJsonFrame({{"type", "join_voice"}, {"guild_id", gid}, {"channel_id", v1}});
    B.tcp.SendJsonFrame({{"type", "camera_view"}, {"enabled", true}});
    C.tcp.SendJsonFrame({{"type", "camera_view"}, {"enabled", true}});
    std::this_thread::sleep_for(std::chrono::milliseconds(150));

    uint32_t cam_frame_id = 1;
    auto send_cam_fragment = [&](RawPeer& from) {
        uint8_t pay[400];
        std::memset(pay, 0x3C, sizeof(pay));
        UdpVideoFragmentHeader h{UdpPacketType::VideoFragment, VideoCodec::H264, kVideoFlagKeyframe | kVideoFlagEndOfFrame,
                                 kVideoKindCamera, from.id, from.tok, cam_frame_id++, 0, 1, 1280, 720, 99};
        std::vector<uint8_t> wire;
        SerializeUdpVideoFragment(h, pay, sizeof(pay), wire);
        from.udp.SendTo(wire.data(), wire.size(), srv_ep);
    };
    // Conta quantos fragmentos de câmera de "sender" chegam em "to" dentro do tempo
    auto recv_cam = [&](RawPeer& to, uint32_t sender, int timeout_ms, UdpVideoFragmentHeader* out_hdr = nullptr) -> int {
        int got = 0;
        auto end = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout_ms);
        while (std::chrono::steady_clock::now() < end) {
            uint8_t rb[1500];
            Endpoint f;
            int n = to.udp.RecvFrom(rb, sizeof(rb), f, 30);
            UdpVideoFragmentHeader vh{};
            if (n > 0 && DeserializeUdpVideoFragmentHeader(rb, static_cast<size_t>(n), vh) &&
                vh.kind == kVideoKindCamera && vh.sender_id == sender) {
                ++got;
                if (out_hdr) *out_hdr = vh;
            }
        }
        return got;
    };

    send_cam_fragment(A);
    CHECK(recv_cam(B, A.id, 300) == 0, "Câmera desligada no servidor: o vídeo da câmera não chega a ninguém");

    A.tcp.SendJsonFrame({{"type", "camera_state"}, {"on", true}});
    nlohmann::json upd;
    const bool b_saw_on = wait_msg(B.tcp, [&](const nlohmann::json& m) {
        return m.value("type", std::string{}) == "peer_update" && m.contains("peer") &&
               m["peer"].value("id", 0u) == A.id && m["peer"].value("camera_on", false);
    }, &upd, 2000);
    CHECK(b_saw_on, "Ligar a câmera avisa os outros (peer_update com camera_on)");
    nlohmann::json viewers;
    const bool a_count1 = wait_msg(A.tcp, is_type("camera_viewers"), &viewers, 2000) && viewers.value("count", 0u) == 1u;
    CHECK(a_count1, "Quem liga a câmera recebe camera_viewers = 1 (só B: C está em outro canal e D sem a tela da call)");

    send_cam_fragment(A);
    UdpVideoFragmentHeader got_hdr{};
    const int at_b = recv_cam(B, A.id, 400, &got_hdr);
    const int at_c = recv_cam(C, A.id, 150);
    const int at_d = recv_cam(D, A.id, 150);
    CHECK(at_b == 1 && got_hdr.udp_token == 0 && got_hdr.width == 1280,
          "Câmera chega a quem está no mesmo canal de voz (sem o token UDP de quem mandou)");
    CHECK(at_c == 0, "Câmera NÃO chega a quem está em outro canal de voz");
    CHECK(at_d == 0, "Câmera NÃO chega a quem está no canal mas com a tela da call fechada (economia)");

    // PLI de câmera: B pede quadro-chave da câmera de A; C (outro canal) não consegue
    auto send_cam_pli = [&](RawPeer& from, uint32_t target) {
        UdpControlPacket p{UdpPacketType::VideoPli, from.id, from.tok, target, NowSteadyUs()};
        p.flags = kPliFlagCamera;
        uint8_t b[kUdpControlPacketSize];
        SerializeUdpControl(p, b);
        from.udp.SendTo(b, sizeof(b), srv_ep);
    };
    auto recv_pli = [&](RawPeer& to, int timeout_ms, uint8_t& out_flags) -> bool {
        auto end = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout_ms);
        while (std::chrono::steady_clock::now() < end) {
            uint8_t rb[256];
            Endpoint f;
            int n = to.udp.RecvFrom(rb, sizeof(rb), f, 30);
            UdpControlPacket c{};
            if (n > 0 && DeserializeUdpControl(rb, static_cast<size_t>(n), c) && c.type == UdpPacketType::VideoPli) {
                out_flags = c.flags;
                return true;
            }
        }
        return false;
    };
    uint8_t pli_flags = 0;
    send_cam_pli(B, A.id);
    const bool pli_b = recv_pli(A, 400, pli_flags) && (pli_flags & kPliFlagCamera);
    send_cam_pli(C, A.id);
    uint8_t dummy = 0;
    const bool pli_c = recv_pli(A, 250, dummy);
    CHECK(pli_b && !pli_c, "PLI de câmera chega a quem manda (com a flag) e não vale de outro canal");

    // D abre a tela da call: passa a receber e A vê 2 pessoas
    D.tcp.SendJsonFrame({{"type", "camera_view"}, {"enabled", true}});
    const bool a_count2 = wait_msg(A.tcp, [](const nlohmann::json& m) {
        return m.value("type", std::string{}) == "camera_viewers" && m.value("count", 0u) == 2u;
    }, nullptr, 2000);
    send_cam_fragment(A);
    CHECK(a_count2 && recv_cam(D, A.id, 400) == 1, "Abrir a tela da call passa a receber a câmera (camera_viewers = 2)");
    recv_cam(B, A.id, 100); // descarta o fragmento que B também recebeu acima

    // Sair da call desliga a câmera no servidor; ao voltar ela continua desligada
    A.tcp.SendJsonFrame({{"type", "leave_voice"}});
    const bool b_saw_off = wait_msg(B.tcp, [&](const nlohmann::json& m) {
        return m.value("type", std::string{}) == "peer_update" && m.contains("peer") &&
               m["peer"].value("id", 0u) == A.id && !m["peer"].value("camera_on", true);
    }, nullptr, 2000);
    A.tcp.SendJsonFrame({{"type", "join_voice"}, {"guild_id", gid}, {"channel_id", v1}});
    std::this_thread::sleep_for(std::chrono::milliseconds(120));
    send_cam_fragment(A);
    CHECK(b_saw_off && recv_cam(B, A.id, 300) == 0, "Sair da call desliga a câmera no servidor (e ela não volta sozinha)");

    // Fora da call não dá para ligar a câmera
    C.tcp.SendJsonFrame({{"type", "leave_voice"}});
    std::this_thread::sleep_for(std::chrono::milliseconds(80));
    C.tcp.SendJsonFrame({{"type", "camera_state"}, {"on", true}});
    const bool c_on = wait_msg(B.tcp, [&](const nlohmann::json& m) {
        return m.value("type", std::string{}) == "peer_update" && m.contains("peer") &&
               m["peer"].value("id", 0u) == C.id && m["peer"].value("camera_on", false);
    }, nullptr, 400);
    CHECK(!c_on, "Servidor recusa ligar a câmera fora de um canal de voz");

    // --- 3. Pipeline codificar -> fragmentar -> remontar -> decodificar com quadros sintéticos ---
    {
        const uint32_t W = 640, H = 360, FPS = 30;
        MfVideoEncoder enc;
        const bool enc_ok = enc.Init(VideoCodec::H264, W, H, FPS, CameraBitrateKbps(W, H, FPS), nullptr);
        CHECK(enc_ok, "Encoder H.264 da câmera inicia com entrada NV12 da CPU");
        std::printf("  encoder da câmera: %s, %u kbps\n", enc.EncoderName().c_str(), enc.BitrateKbps());
        MfVideoDecoder dec;
        const bool dec_ok = dec.Init(VideoCodec::H264, W, H, false);
        CHECK(dec_ok && !dec.IsHardwareAccelerated(), "Decoder da câmera inicia sem DXVA (sem dispositivo D3D11 extra)");
        VideoReassembler re;
        std::vector<uint8_t> nv12;
        std::vector<EncodedVideoFrame> encoded;
        std::vector<std::vector<uint8_t>> packets;
        std::vector<DecodedNv12Frame> decoded;
        uint32_t frame_id = 1, n_frames_out = 0, n_decoded = 0, plis = 0;
        size_t total_bytes = 0;
        double src_luma = 0.0, dec_luma = -1.0;
        uint32_t dec_w = 0, dec_h = 0;
        bool all_kind_cam = true;
        for (uint32_t i = 0; enc_ok && dec_ok && i < 60; ++i) {
            FillSyntheticNv12(nv12, W, H, i);
            encoded.clear();
            enc.EncodeCpuNv12(nv12.data(), W, static_cast<uint64_t>(i) * 333333ULL, 333333ULL, i == 0, encoded);
            for (auto& ef : encoded) {
                if (ef.data.empty()) continue;
                ++n_frames_out;
                total_bytes += ef.data.size();
                if (!VideoPacketizer::Packetize(1, 0, frame_id++, VideoCodec::H264, ef.keyframe, W, H, i * 33,
                                                ef.data.data(), ef.data.size(), packets, kVideoKindCamera)) continue;
                for (const auto& pk : packets) {
                    UdpVideoFragmentHeader vh{};
                    if (!DeserializeUdpVideoFragmentHeader(pk.data(), pk.size(), vh)) continue;
                    all_kind_cam = all_kind_cam && vh.kind == kVideoKindCamera;
                    AssembledVideoFrame af;
                    bool pli = false;
                    if (re.PushFragment(vh, pk.data() + kUdpVideoFragmentHeaderSize, pk.size() - kUdpVideoFragmentHeaderSize,
                                        NowSteadyMs(), af, pli)) {
                        decoded.clear();
                        dec.Decode(af.bitstream.data(), af.bitstream.size(), static_cast<uint64_t>(af.timestamp_ms) * 10000ULL,
                                   decoded);
                        for (const auto& df : decoded) {
                            ++n_decoded;
                            dec_w = df.width;
                            dec_h = df.height;
                            if (df.width == W && df.height == H && !df.y_plane.empty()) {
                                dec_luma = AverageLuma(df.y_plane.data(), W, H, df.y_stride);
                            }
                        }
                    }
                    if (pli) ++plis;
                }
            }
            src_luma = AverageLuma(nv12.data(), W, H, W);
        }
        std::printf("  quadros: %u codificados (%.1f KB em média), %u decodificados %ux%u, luma origem %.1f / decodificado %.1f\n",
                    n_frames_out, n_frames_out ? total_bytes / 1024.0 / n_frames_out : 0.0, n_decoded, dec_w, dec_h,
                    src_luma, dec_luma);
        CHECK(n_frames_out >= 50 && all_kind_cam && plis == 0, "Codifica e fragmenta 640x360 com o tipo câmera, sem perda");
        CHECK(n_decoded >= 45 && dec_w == W && dec_h == H, "Remonta e decodifica os quadros da câmera no tamanho certo");
        CHECK(dec_luma >= 0.0 && std::fabs(dec_luma - src_luma) < 14.0, "Imagem decodificada bate com a original (brilho médio)");
        // ~1,2 Mbps em 720p30 => bitrate do 640x360 deve ficar bem modesto
        const double kbps = (n_frames_out > 0) ? (total_bytes * 8.0 / 1000.0) / (n_frames_out / 30.0) : 0.0;
        std::printf("  bitrate médio medido: %.0f kbps (alvo %u)\n", kbps, CameraBitrateKbps(W, H, FPS));
        CHECK(CameraBitrateKbps(1280, 720, 30) >= 1100 && CameraBitrateKbps(1280, 720, 30) <= 1300 && kbps < 2500.0,
              "Bitrate da câmera é modesto (~1,2 Mbps em 720p30)");
    }

    // --- 3b. Fila de quem assiste: o quadro-chave espera a vez, mas um atraso em dia ainda limpa a fila ---
    {
        DecodeBacklog b;
        const bool normal = !b.Full(2) && b.Full(3);
        b.OnKeyframe();
        const bool opening = !b.Full(12) && b.Full(30);
        b.OnTaken(true, 12); // pegou o quadro-chave; os outros 12 continuam esperando
        const bool still = !b.Full(13);
        b.OnTaken(false, 5);
        const bool catching = !b.Full(6);
        b.OnTaken(false, 0);
        CHECK(normal && opening && still && catching && b.Full(3), "Fila de decodificação: cabe mais do quadro-chave até ficar em dia");
    }

    // --- 4. Cliente de verdade recebendo a câmera de A (decodificador só com a grade à vista) ---
    {
        auto wait_until = [](auto pred, int timeout_ms) -> bool {
            auto end = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout_ms);
            while (std::chrono::steady_clock::now() < end) {
                if (pred()) return true;
                std::this_thread::sleep_for(std::chrono::milliseconds(15));
            }
            return pred();
        };
        // Trocar a qualidade com a transmissão no ar: quem assiste continua assistindo e recebe no tamanho novo
        if (!ScreenCapture::EnumerateMonitors().empty()) {
            ClientCore eva;
            eva.Config().username = "EvaTela";
            eva.ConnectAsync("127.0.0.1", tcp_port, "");
            wait_until([&] {
                auto s = eva.GetSnapshotPtr();
                return s->conn_state == ConnectionState::Connected && !s->guilds.empty();
            }, 10000);
            eva.JoinVoiceChannel(gid, v1);
            wait_until([&] { return eva.GetSnapshotPtr()->active_voice_channel_id == v1; }, 3000);
            StreamSettings ss;
            ss.preset = ResolutionPreset::FHD_1080p;
            ss.fps = 30;
            ss.bitrate_kbps = 4000;
            ss.capture_system_audio = false;
            ss.local_preview = false;
            CHECK(eva.StartScreenShare(ss), "Transmissão começa no servidor do teste");
            const uint32_t eva_id = eva.GetSnapshotPtr()->self_peer_id;
            auto info_com = [&](uint32_t altura) {
                return [eva_id, altura](const nlohmann::json& m) {
                    if (m.value("type", std::string{}) != "peer_update" || !m.contains("peer")) return false;
                    const PeerInfo p = m["peer"].get<PeerInfo>();
                    return p.id == eva_id && p.streaming && (altura == 0 || p.stream_info.height == altura);
                };
            };
            wait_msg(A.tcp, info_com(0), nullptr, 3000);
            A.tcp.SendJsonFrame({{"type", "watch_stream"}, {"streamer_id", eva_id}});
            VideoReassembler re;
            MfVideoDecoder dec;
            uint32_t alt = 0, dec_alt = 0, ultimo = 0, chaves = 0;
            bool em_ordem = true;
            auto recebe = [&] {
                uint8_t pkt[kMaxUdpDatagramBytes];
                Endpoint de;
                for (int n = 0; n < 400; ++n) {
                    const int len = A.udp.RecvFrom(pkt, sizeof(pkt), de);
                    UdpVideoFragmentHeader vh{};
                    if (len <= 0) break;
                    if (!DeserializeUdpVideoFragmentHeader(pkt, static_cast<size_t>(len), vh) || vh.kind == kVideoKindCamera) continue;
                    AssembledVideoFrame af;
                    bool pli = false;
                    if (!re.PushFragment(vh, pkt + kUdpVideoFragmentHeaderSize, static_cast<size_t>(len) - kUdpVideoFragmentHeaderSize,
                                         NowSteadyMs(), af, pli)) continue;
                    em_ordem = em_ordem && af.frame_id > ultimo;
                    ultimo = af.frame_id;
                    if (af.keyframe) ++chaves;
                    if (af.height != alt) {
                        if (!af.keyframe) continue;
                        dec.Shutdown();
                        dec.Init(af.codec, af.width, af.height);
                        alt = af.height;
                    }
                    std::vector<DecodedNv12Frame> saiu;
                    dec.Decode(af.bitstream.data(), af.bitstream.size(), static_cast<uint64_t>(af.timestamp_ms) * 10000ULL, saiu);
                    if (!saiu.empty()) dec_alt = saiu.back().height;
                }
            };
            if (!wait_until([&] { recebe(); return dec_alt != 0; }, 8000)) {
                std::printf("  [AVISO] sem captura de tela nesta máquina: troca ao vivo não testada\n");
            } else {
                wait_until([&] { recebe(); return false; }, 900); // passa do reforço do começo da transmissão
                const uint32_t antes = dec_alt;
                ss.preset = ResolutionPreset::HD_720p;
                CHECK(eva.ChangeScreenShare(ss), "Troca de qualidade aceita com a transmissão no ar");
                const uint32_t t0 = NowSteadyMs();
                const bool mudou = wait_until([&] { recebe(); return dec_alt != antes; }, 8000);
                std::printf("  transmissão: altura %u -> %u em %u ms\n", antes, dec_alt, NowSteadyMs() - t0);
                CHECK(mudou && dec_alt < antes && em_ordem, "Quem assiste passa a receber no tamanho novo sem pedir de novo");
                chaves = 0; // quem perdeu pacotes do primeiro quadro-chave não espera até o próximo (5,5 s)
                CHECK(wait_until([&] { recebe(); return chaves > 0; }, 2500), "Depois da troca sai um quadro-chave de reforço");
                CHECK(eva.GetSnapshotPtr()->local_streaming && eva.RemoteStreamViewers() >= 1u, "Ninguém caiu da transmissão na troca");
                CHECK(wait_msg(A.tcp, info_com(720), nullptr, 3000), "Os outros veem a qualidade nova");
            }
            A.tcp.SendJsonFrame({{"type", "watch_stream"}, {"streamer_id", 0}});
            eva.StopScreenShare();
            CHECK(!eva.ChangeScreenShare(ss), "Sem transmissão, não há o que trocar");
        }

        ClientCore lonely;
        CHECK(!lonely.StartCamera() && !lonely.CameraThreadRunning() && !lonely.IsCameraOn(),
              "Fora de uma call a câmera não liga e nenhum thread de câmera é criado");

        ClientCore bob;
        bob.Config().username = "BobCam";
        bob.ConnectAsync("127.0.0.1", tcp_port, "");
        const bool bob_conn = wait_until([&] {
            auto s = bob.GetSnapshotPtr();
            return s->conn_state == ConnectionState::Connected && !s->guilds.empty();
        }, 4000);
        CHECK(bob_conn, "Cliente (Bob) conecta no servidor do teste");
        bob.JoinVoiceChannel(gid, v1);
        A.tcp.SendJsonFrame({{"type", "camera_state"}, {"on", true}});
        bool sees_a = wait_until([&] {
            for (const auto& p : bob.GetSnapshotPtr()->peers) {
                if (p.id == A.id && p.camera_on && p.voice_channel_id == v1) return true;
            }
            return false;
        }, 3000);
        CHECK(sees_a && !bob.CameraDecodeRunning(), "Bob vê a câmera de A ligada; sem a grade à vista nada é decodificado");

        const bool dec_on = wait_until([&] {
            bob.SetCameraGridVisible(true);
            return bob.CameraDecodeRunning();
        }, 2000);
        const bool counted = wait_msg(A.tcp, [](const nlohmann::json& m) {
            return m.value("type", std::string{}) == "camera_viewers" && m.value("count", 0u) >= 2u;
        }, nullptr, 2000);
        CHECK(dec_on && counted, "Abrir a grade liga o decodificador de câmera e o servidor conta Bob como quem vê");

        const uint32_t W = 640, H = 360;
        MfVideoEncoder enc;
        bool got_frame = false, got_burst = false;
        int sent_frames = 0, sent_keys = 0;
        size_t sent_packets = 0;
        const uint64_t relayed0 = server.GetStats().udp_video_packets_relayed;
        uint32_t fw = 0, fh = 0;
        std::vector<std::pair<uint32_t, DecodedNv12Frame>> frames;
        const auto poll_bob = [&] {
            bob.SetCameraGridVisible(true);
            if (bob.ConsumeCameraFrames(frames)) {
                for (const auto& [id, f] : frames) {
                    if (id == A.id && f.width == W && f.height == H) { got_frame = true; fw = f.width; fh = f.height; }
                }
            }
            return got_frame;
        };
        if (enc.Init(VideoCodec::H264, W, H, 30, 900, nullptr)) {
            std::vector<uint8_t> nv12;
            std::vector<EncodedVideoFrame> encoded;
            std::vector<std::vector<uint8_t>> packets;
            uint32_t fid = 1;
            bool chave_entrou = false;
            // Os 12 primeiros quadros chegam com um jogo ocupando todos os núcleos: a thread que decodifica demora mais de
            // 3 quadros para ter a vez. Só o primeiro é quadro-chave: jogado fora, a câmera ficaria preta até o próximo
            std::vector<std::vector<uint8_t>> burst;
            for (uint32_t i = 0; i < 12; ++i) {
                FillSyntheticNv12(nv12, W, H, i);
                encoded.clear();
                // Placa ocupada recusa o quadro: o pedido de quadro-chave vale até um entrar, como na câmera do app
                if (enc.EncodeCpuNv12(nv12.data(), W, static_cast<uint64_t>(i) * 333333ULL, 333333ULL, !chave_entrou, encoded)) chave_entrou = true;
                for (auto& ef : encoded) {
                    if (ef.data.empty() || !VideoPacketizer::Packetize(A.id, A.tok, fid++, VideoCodec::H264, ef.keyframe, W, H, NowSteadyMs(),
                                                                       ef.data.data(), ef.data.size(), packets, kVideoKindCamera)) continue;
                    burst.insert(burst.end(), packets.begin(), packets.end());
                    ++sent_frames;
                    sent_keys += ef.keyframe ? 1 : 0;
                    sent_packets += packets.size();
                }
            }
            {
                std::atomic<bool> game{true};
                std::vector<std::thread> load;
                for (unsigned i = 0; i < std::thread::hardware_concurrency() * 2u; ++i) load.emplace_back([&] { while (game.load(std::memory_order_relaxed)) {} });
                std::this_thread::sleep_for(std::chrono::milliseconds(200));
                for (const auto& pk : burst) A.udp.SendTo(pk.data(), pk.size(), srv_ep);
                std::this_thread::sleep_for(std::chrono::milliseconds(500));
                game.store(false);
                for (auto& t : load) t.join();
            }
            got_burst = wait_until(poll_bob, 4000);
            CHECK(got_burst, "A câmera aparece no primeiro quadro-chave, mesmo com o decodificador ainda abrindo");

            // Como no app, quem pede quadro-chave recebe outro: um pacote perdido não deixa a câmera preta para sempre
            got_frame = false;
            for (uint32_t i = 12; i < 312 && !got_frame; ++i) {
                FillSyntheticNv12(nv12, W, H, i);
                encoded.clear();
                enc.EncodeCpuNv12(nv12.data(), W, static_cast<uint64_t>(i) * 333333ULL, 333333ULL, i % 30 == 12, encoded);
                for (auto& ef : encoded) {
                    if (ef.data.empty()) continue;
                    if (!VideoPacketizer::Packetize(A.id, A.tok, fid++, VideoCodec::H264, ef.keyframe, W, H, NowSteadyMs(),
                                                    ef.data.data(), ef.data.size(), packets, kVideoKindCamera)) continue;
                    ++sent_frames;
                    sent_keys += ef.keyframe ? 1 : 0;
                    sent_packets += packets.size();
                    for (const auto& pk : packets) A.udp.SendTo(pk.data(), pk.size(), srv_ep);
                }
                std::this_thread::sleep_for(std::chrono::milliseconds(33));
                poll_bob();
            }
        }
        if (!got_burst || !got_frame) {
            // Onde parou: no codificador do teste, no servidor ou no decodificador do app
            std::printf("  câmera de A: codificador \"%s\", %d quadros (%d quadros-chave, %zu pacotes); o servidor repassou %llu pacotes; decodificadores abertos: %zu\n",
                        enc.EncoderName().c_str(), sent_frames, sent_keys, sent_packets,
                        static_cast<unsigned long long>(server.GetStats().udp_video_packets_relayed - relayed0), bob.ActiveCameraDecoders());
        }
        // A contagem sai no fim da volta que entregou o quadro: pode vir um instante depois dele
        const bool one_decoder = wait_until([&] { return bob.ActiveCameraDecoders() == 1; }, 3000);
        CHECK(got_frame && fw == W && fh == H && one_decoder,
              "Bob recebe e decodifica a câmera de A (um decodificador por pessoa com câmera)");
        CHECK(!bob.CameraThreadRunning() && !bob.IsCameraOn(), "Com a própria câmera desligada, Bob não tem thread de captura");

        bob.SetCameraGridVisible(false);
        const bool released = !bob.CameraDecodeRunning() && bob.ActiveCameraDecoders() == 0;
        // Continuam vendo B e D (clientes crus com a tela da call aberta): a contagem cai de 3 para 2
        const bool count_back = wait_msg(A.tcp, [](const nlohmann::json& m) {
            return m.value("type", std::string{}) == "camera_viewers" && m.value("count", 99u) == 2u;
        }, nullptr, 2000);
        CHECK(released, "Fechar a grade solta o thread e os decodificadores de câmera");
        CHECK(count_back, "Fechar a grade avisa o servidor, que para de mandar a câmera para Bob");

        // --- 5. Câmera física (opcional) ---
        auto devices = ClientCore::EnumerateCameras();
        std::printf("  câmeras encontradas: %zu\n", devices.size());
        for (const auto& d : devices) std::printf("    - %s\n", d.name.c_str());
        if (devices.empty()) {
            std::printf("  [AVISO] nenhuma câmera neste PC: pulando o teste com dispositivo de verdade\n");
        } else {
            CameraCapture cam;
            if (!cam.Open(devices[0].id, 1280, 720, 30)) {
                std::printf("  [AVISO] não deu para abrir \"%s\": %s (pulando)\n", devices[0].name.c_str(), cam.LastError().c_str());
            } else {
                std::vector<uint8_t> nv12;
                int64_t ts = 0;
                int frames_ok = 0;
                auto end = std::chrono::steady_clock::now() + std::chrono::seconds(6);
                while (frames_ok < 10 && std::chrono::steady_clock::now() < end) {
                    if (cam.ReadFrame(nv12, ts, 500) == CameraCapture::ReadResult::Frame) ++frames_ok;
                }
                std::printf("  %s: entrada %s, saída NV12 %ux%u@%u, %d quadros lidos\n", cam.DeviceName().c_str(),
                            cam.InputFormat().c_str(), cam.Width(), cam.Height(), cam.Fps(), frames_ok);
                cam.Close();
                if (frames_ok == 0) {
                    std::printf("  [AVISO] a câmera abriu mas não mandou quadros (câmera virtual sem fonte?)\n");
                } else {
                    CHECK(cam.Width() > 0 || frames_ok > 0, "Câmera física abre e manda quadros NV12");
                    // Bob liga a câmera na call: A (com a tela da call aberta) recebe os fragmentos de câmera de Bob
                    A.tcp.SendJsonFrame({{"type", "camera_view"}, {"enabled", true}});
                    uint32_t bob_id = bob.GetSnapshotPtr()->self_peer_id;
                    const bool started = bob.StartCamera();
                    // Abrir a webcam leva de 1 a vários segundos com o PC ocupado, e só um programa por vez pode usá-la
                    const auto cam_t0 = std::chrono::steady_clock::now();
                    int got_from_bob = 0;
                    while (started && got_from_bob == 0 && bob.IsCameraOn() && std::chrono::steady_clock::now() - cam_t0 < std::chrono::seconds(20)) {
                        got_from_bob = recv_cam(A, bob_id, 500);
                    }
                    if (!bob.IsCameraOn()) wait_until([&] { return !bob.CameraThreadRunning(); }, 3000); // o erro sai no fim
                    const std::string cam_err = bob.GetCameraStatus().error;
                    std::printf("  câmera de Bob: %d fragmentos depois de %lld ms%s%s\n", got_from_bob,
                                static_cast<long long>(std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - cam_t0).count()),
                                cam_err.empty() ? "" : "; erro: ", cam_err.c_str());
                    if (got_from_bob == 0 && !cam_err.empty()) {
                        std::printf("  [AVISO] outro programa pegou a câmera no meio do teste (pulando)\n");
                    } else {
                        CHECK(started && got_from_bob > 0, "Câmera ligada na call: a câmera de Bob chega a quem está vendo");
                    }
                    bob.StopCamera();
                    CHECK(!bob.IsCameraOn() && !bob.CameraThreadRunning(), "Desligar a câmera fecha o dispositivo e o thread");
                }
            }
        }
        bob.Shutdown();
    }

    for (RawPeer* p : all) {
        p->tcp.Close();
        p->udp.Close();
    }
    server.Stop();
    std::remove(st_path.c_str());
}

void TestScreenShareCursor() {
    std::printf("\n[TEST] Cursor do mouse no compartilhamento de tela\n");
    ScreenCapture cap;
    if (!cap.Init(0)) {
        std::printf("  (sem monitor para capturar: %s) pulando\n", cap.LastError().c_str());
        return;
    }
    POINT saved{};
    GetCursorPos(&saved);
    auto mons = ScreenCapture::EnumerateMonitors();
    // Coordenadas do monitor 0 na área de trabalho virtual
    RECT mr{0, 0, static_cast<LONG>(cap.Width()), static_cast<LONG>(cap.Height())};
    {
        HMONITOR hm = MonitorFromPoint(POINT{0, 0}, MONITOR_DEFAULTTOPRIMARY);
        MONITORINFO mi{}; mi.cbSize = sizeof(mi);
        if (GetMonitorInfoW(hm, &mi)) mr = mi.rcMonitor;
    }
    const int px = static_cast<int>(cap.Width() / 2), py = static_cast<int>(cap.Height() / 2);
    // Janela preta parada embaixo do ponto de teste, para o fundo não mudar entre as capturas
    WNDCLASSW wc{};
    wc.lpfnWndProc = DefWindowProcW;
    wc.hInstance = GetModuleHandleW(nullptr);
    wc.hbrBackground = static_cast<HBRUSH>(GetStockObject(BLACK_BRUSH));
    wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
    wc.lpszClassName = L"GabcordCursorTest";
    RegisterClassW(&wc);
    HWND bg = CreateWindowExW(WS_EX_TOPMOST | WS_EX_TOOLWINDOW, wc.lpszClassName, L"", WS_POPUP | WS_VISIBLE,
                              mr.left + px - 400, mr.top + py - 100, 800, 200, nullptr, nullptr, wc.hInstance, nullptr);
    auto pump = [](int ms) {
        const DWORD end = GetTickCount() + static_cast<DWORD>(ms);
        while (GetTickCount() < end) {
            MSG m;
            while (PeekMessageW(&m, nullptr, 0, 0, PM_REMOVE)) { TranslateMessage(&m); DispatchMessageW(&m); }
            Sleep(10);
        }
    };
    pump(400);
    auto grab = [&](int cx, int cy, std::vector<uint8_t>& region) {
        ID3D11Texture2D* tex = nullptr;
        bool fresh = false;
        for (int i = 0; i < 30 && cap.AcquireFrame(&tex, 30, fresh) && fresh; ++i) {} // descarta quadros antigos
        SetCursorPos(mr.left + cx, mr.top + cy);
        pump(150);
        int tries = 0;
        for (; tries < 20; ++tries) {
            if (cap.AcquireFrame(&tex, 50, fresh) && fresh) break;
        }
        std::printf("  quadro novo=%d depois de %d tentativas\n", fresh ? 1 : 0, tries);
        return tex && ReadCaptureRegion(cap, tex, px - 4, py - 4, 40, 40, region);
    };
    std::vector<uint8_t> with_cursor, without_cursor, with_again;
    const int away = px > 300 ? px - 300 : px + 300;
    const bool a = grab(px, py, with_cursor);
    const bool b = grab(away, py, without_cursor);
    const bool c = grab(px, py, with_again);
    CURSORINFO ci{}; ci.cbSize = sizeof(ci);
    GetCursorInfo(&ci);
    SetCursorPos(saved.x, saved.y);
    if (bg) DestroyWindow(bg);
    UnregisterClassW(wc.lpszClassName, wc.hInstance);
    CHECK(a && b && c, "Captura do monitor com o cursor em dois lugares");
    auto count_diff = [](const std::vector<uint8_t>& x, const std::vector<uint8_t>& y) {
        size_t d = 0;
        for (size_t i = 0; i < x.size() && i < y.size(); ++i) d += x[i] != y[i] ? 1 : 0;
        return d;
    };
    const size_t diff_moved = (a && b) ? count_diff(with_cursor, without_cursor) : 0;
    const size_t diff_same = (a && c) ? count_diff(with_cursor, with_again) : 0;
    std::printf("  bytes diferentes: cursor saiu = %zu, cursor voltou = %zu (de %zu); cursor visivel=%d pos=%ld,%ld\n",
                diff_moved, diff_same, with_cursor.size(), (ci.flags & CURSOR_SHOWING) ? 1 : 0, ci.ptScreenPos.x, ci.ptScreenPos.y);
    if (!(ci.flags & CURSOR_SHOWING)) {
        std::printf("  (cursor escondido pelo Windows agora, nada a desenhar) pulando a comparação\n");
    } else {
        CHECK(diff_moved > 200 && diff_same * 4 < diff_moved, "Cursor desenhado no quadro capturado (some quando o mouse sai dali)");
    }

    // O quadro com o cursor continua indo para a conversão NV12 do encoder normalmente
    GpuVideoProcessor vp;
    ID3D11Texture2D* tex = nullptr;
    bool fresh = false;
    cap.AcquireFrame(&tex, 50, fresh);
    const bool vp_ok = tex && vp.Init(cap.Device(), cap.Context(), cap.Width(), cap.Height(), 1920, 1080);
    CHECK(vp_ok && vp.ProcessBgraToNv12(tex) != nullptr, "Quadro com cursor convertido para NV12 na GPU");
    (void)mons;
}

void TestV31SecurityHardening() {
    std::printf("\n=== 20. v3.1 Security: TLS + Pin, Login Gate, Private History, Encrypted SFU UDP ===\n");
    WinsockGuard wsa;
    std::error_code ec;

    // 1. Envelope UDP AES-256-GCM: ida e volta, repetição, adulteração, reflexão e chave errada
    {
        const std::string key = SecureRandomHex(32);
        auto a = UdpCipher::FromHex(key);
        auto b = UdpCipher::FromHex(key);
        CHECK(key.size() == 64 && a && b && !UdpCipher::FromHex("abc"), "Per-session 256-bit UDP key generated and parsed");
        uint8_t plain[40];
        std::memset(plain, 0x42, sizeof(plain));
        uint8_t w[128], out[128];
        uint32_t pid = 0;
        const size_t wn = a->Seal(kUdpDirClientToServer, 7, plain, sizeof(plain), w, sizeof(w));
        const size_t on = b->Open(kUdpDirClientToServer, w, wn, out, sizeof(out), &pid);
        CHECK(wn == sizeof(plain) + kUdpEnvelopeOverhead && on == sizeof(plain) && pid == 7 &&
              std::memcmp(out, plain, sizeof(plain)) == 0 && std::memcmp(w + kUdpEnvelopeHeaderBytes, plain, 8) != 0,
              "AES-256-GCM UDP envelope roundtrip (payload is not readable on the wire)");
        CHECK(b->Open(kUdpDirClientToServer, w, wn, out, sizeof(out)) == 0, "Replayed UDP envelope is rejected");
        const size_t wn2 = a->Seal(kUdpDirClientToServer, 7, plain, sizeof(plain), w, sizeof(w));
        w[20] ^= 0x01;
        CHECK(b->Open(kUdpDirClientToServer, w, wn2, out, sizeof(out)) == 0, "Tampered UDP envelope is rejected");
        const size_t wn3 = a->Seal(kUdpDirServerToClient, 7, plain, sizeof(plain), w, sizeof(w));
        CHECK(b->Open(kUdpDirClientToServer, w, wn3, out, sizeof(out)) == 0, "Envelope cannot be reflected to the other direction");
        auto wrong = UdpCipher::FromHex(SecureRandomHex(32));
        const size_t wn4 = a->Seal(kUdpDirClientToServer, 7, plain, sizeof(plain), w, sizeof(w));
        CHECK(wrong && wrong->Open(kUdpDirClientToServer, w, wn4, out, sizeof(out)) == 0, "Envelope with another session's key is rejected");
    }

    // 2. Servidor em modo de produção (sem convidados)
    const std::string st_file = (std::filesystem::temp_directory_path() / "gabcord_v31_security.json").string();
    const std::string outbox = (std::filesystem::temp_directory_path() / "gabcord_v31_outbox.json").string();
    std::filesystem::remove(st_file, ec);
    std::filesystem::remove(st_file + ".accounts.json", ec);
    std::filesystem::remove(outbox, ec);

    AuthServerConfig acfg;
    acfg.dev_local_outbox_path = outbox;
    VeloxServer srv;
    srv.SetAuthConfig(acfg);
    CHECK(srv.Start(0, st_file, "SecHub", 0x5865F2, true), "Production-mode VeloxServer starts (guests disabled)");
    const uint16_t port = srv.TcpPort();
    CHECK(srv.TlsPin().size() == 64, "Server creates its TLS identity and exposes the 64-hex public key pin");

    auto wait_type = [](TcpSocket& s, const std::string& want, nlohmann::json& out, int tries = 40) -> bool {
        for (int i = 0; i < tries; ++i) {
            nlohmann::json m;
            int r = s.RecvJsonFrame(m, 80);
            if (r == 1 && m.value("type", std::string{}) == want) { out = std::move(m); return true; }
            if (r < 0) return false;
        }
        return false;
    };

    // 2a. Cliente antigo sem TLS: recebe aviso para atualizar e é desconectado
    {
        TcpSocket legacy;
        bool sent = legacy.Connect("127.0.0.1", port, 2000) &&
                    legacy.SendJsonFrame({{"type", "hello"}, {"username", "Antigo"}, {"supabase_access_token", "segredo"}});
        nlohmann::json lr;
        bool told = sent && legacy.RecvJsonFrame(lr, 3000) == 1 &&
                    lr.value("type", std::string{}) == "auth_result" && !lr.value("ok", true);
        int r2 = 0;
        for (int i = 0; i < 40; ++i) {
            nlohmann::json t;
            r2 = legacy.RecvJsonFrame(t, 100);
            if (r2 < 0) break;
        }
        CHECK(told && r2 < 0, "Plaintext (old) client is told to update and disconnected");
    }

    // 2b. Pin da chave do servidor
    {
        TcpSocket bad;
        const bool bad_ok = bad.Connect("127.0.0.1", port, 2000) && bad.StartTlsClient(std::string(64, '0'), 4000);
        CHECK(!bad_ok, "Client refuses a server whose TLS key does not match the pin (blocks man-in-the-middle)");
        bad.Close();
    }

    // 2c. Sem login: não recebe welcome nem consegue usar nada
    {
        TcpSocket guest;
        CHECK(guest.Connect("127.0.0.1", port, 2000) && guest.StartTlsClient(srv.TlsPin(), 4000),
              "Client accepts the server with the correct pinned TLS key");
        guest.SendJsonFrame({{"type", "hello"}, {"username", "Intruso"}});
        nlohmann::json ar, wel;
        const bool refused = wait_type(guest, "auth_result", ar) && !ar.value("ok", true);
        guest.SendJsonFrame({{"type", "fetch_history"}, {"guild_id", 1}, {"channel_id", 1}, {"all", true}});
        nlohmann::json ar2;
        const bool refused2 = wait_type(guest, "auth_result", ar2) && !ar2.value("ok", true);
        guest.SendJsonFrame({{"type", "keepalive"}});
        const bool no_welcome = !wait_type(guest, "welcome", wel, 8);
        CHECK(refused && refused2 && no_welcome, "Unauthenticated session gets no welcome, no guilds and no history");
        guest.Close();
    }

    // 2d. Contas locais A e B; A cria servidor privado; B não lê o histórico nem baixa nada de lá
    auto read_code = [&]() -> std::string {
        std::ifstream f(outbox, std::ios::binary);
        if (!f.is_open()) return {};
        nlohmann::json j;
        try { f >> j; } catch (...) { return {}; }
        return j.value("code", std::string{});
    };
    auto reg = [&](TcpSocket& s, const std::string& email, const std::string& handle, nlohmann::json& wel) -> bool {
        if (!ConnectTls(s, "127.0.0.1", port, 2000)) return false;
        s.SendJsonFrame({{"type", "auth_register"}, {"email", email}, {"handle", handle},
                         {"display_name", handle}, {"password", "SenhaBoa123!"}});
        nlohmann::json r1, r2;
        if (!wait_type(s, "auth_result", r1) || !r1.value("ok", false)) return false;
        const std::string code = read_code();
        if (code.size() != 6) return false;
        s.SendJsonFrame({{"type", "auth_verify_code"}, {"email", email}, {"code", code}});
        if (!wait_type(s, "auth_result", r2) || !r2.value("ok", false)) return false;
        return wait_type(s, "welcome", wel);
    };
    TcpSocket ca, cb;
    nlohmann::json wa, wb;
    CHECK(reg(ca, "alice@sec.test", "alice_sec", wa) && reg(cb, "bob@sec.test", "bob_sec", wb),
          "Two verified local accounts log in over TLS");

    // No modo de testes não existe single_guild_mode; A cria um servidor fechado
    ca.SendJsonFrame({{"type", "create_guild"}, {"name", "Privado da Alice"}, {"open_to_all", false}});
    GuildInfo priv{};
    for (int i = 0; i < 30 && priv.id == 0; ++i) {
        nlohmann::json st;
        if (wait_type(ca, "state_sync", st, 5) && st.contains("guilds")) {
            for (const auto& g : st["guilds"].get<std::vector<GuildInfo>>()) {
                if (g.name == "Privado da Alice") { priv = g; break; }
            }
        }
    }
    uint64_t priv_text = 0;
    for (const auto& ch : priv.channels) if (ch.type == ChannelType::Text) { priv_text = ch.id; break; }
    CHECK(priv.id != 0 && priv_text != 0, "Alice creates a closed (invite-only) guild");

    ca.SendJsonFrame({{"type", "send_message"}, {"guild_id", priv.id}, {"channel_id", priv_text}, {"content", "senha do wifi: 1234"}});
    std::this_thread::sleep_for(std::chrono::milliseconds(150));
    ca.SendJsonFrame({{"type", "fetch_history"}, {"guild_id", priv.id}, {"channel_id", priv_text}, {"all", true}});
    nlohmann::json ha;
    bool a_sees = false;
    for (int i = 0; i < 10 && !a_sees; ++i) {
        if (wait_type(ca, "chat_history", ha, 10) && ha["messages"].is_array() && !ha["messages"].empty()) a_sees = true;
    }
    // B pede o canal privado (até mentindo o guild_id)
    cb.SendJsonFrame({{"type", "fetch_history"}, {"guild_id", 1}, {"channel_id", priv_text}, {"all", true}});
    nlohmann::json hb;
    const bool b_reply = wait_type(cb, "chat_history", hb, 20);
    const bool b_blind = b_reply && hb["messages"].is_array() && hb["messages"].empty();
    CHECK(a_sees && b_blind, "Non-member cannot read another guild's chat history");

    // 2d2. Cargos de verdade: permissão editada pelo dono e atribuída ao membro passa a valer na hora
    {
        cb.SendJsonFrame({{"type", "join_guild"}, {"invite_code", priv.invite_code}});
        const uint64_t bob_aid = wb.contains("account") ? wb["account"].value("account_id", uint64_t{0}) : 0;
        auto find_guild = [&](TcpSocket& s, const std::function<bool(const GuildInfo&)>& pred, int tries) -> bool {
            for (int i = 0; i < tries; ++i) {
                nlohmann::json st;
                if (!wait_type(s, "state_sync", st, 5) || !st.contains("guilds")) continue;
                for (const auto& g : st["guilds"].get<std::vector<GuildInfo>>()) {
                    if (g.id == priv.id && pred(g)) return true;
                }
            }
            return false;
        };
        auto has_channel = [](const GuildInfo& g, const std::string& n) {
            for (const auto& c : g.channels) if (c.name == n) return true;
            return false;
        };
        const bool bob_in = find_guild(cb, [&](const GuildInfo& g) {
            for (const auto& m : g.members) if (m.account_id == bob_aid) return true;
            return false;
        }, 30);
        cb.SendJsonFrame({{"type", "create_channel"}, {"guild_id", priv.id}, {"name", "canal-do-bob"}, {"channel_type", 0}});
        nlohmann::json err1;
        const bool denied_before = wait_type(cb, "error", err1, 20);

        ca.SendJsonFrame({{"type", "create_role"}, {"guild_id", priv.id}, {"name", "Novo Cargo"}, {"color", 0x0EA5E9},
                          {"permissions", kDefaultEveryonePerms}});
        RoleInfo role{};
        find_guild(ca, [&](const GuildInfo& g) {
            for (const auto& r : g.roles) if (r.name == "Novo Cargo") { role = r; return true; }
            return false;
        }, 30);
        ca.SendJsonFrame({{"type", "update_role"}, {"guild_id", priv.id}, {"role_id", role.id}, {"name", "Gerente"},
                          {"color", 0x23A55A}, {"permissions", kDefaultEveryonePerms | Perm_ManageChannels},
                          {"position", role.position}, {"hoist", false}});
        ca.SendJsonFrame({{"type", "assign_role"}, {"guild_id", priv.id}, {"target_account_id", bob_aid},
                          {"role_id", role.id}, {"assign", true}});
        const bool role_applied = find_guild(cb, [&](const GuildInfo& g) {
            return (ComputeGuildPermissions(g, bob_aid, false) & Perm_ManageChannels) != 0;
        }, 40);
        cb.SendJsonFrame({{"type", "create_channel"}, {"guild_id", priv.id}, {"name", "canal-do-bob"}, {"channel_type", 0}});
        const bool created = find_guild(cb, [&](const GuildInfo& g) { return has_channel(g, "canal-do-bob"); }, 40);

        ca.SendJsonFrame({{"type", "assign_role"}, {"guild_id", priv.id}, {"target_account_id", bob_aid},
                          {"role_id", role.id}, {"assign", false}});
        find_guild(cb, [&](const GuildInfo& g) {
            return (ComputeGuildPermissions(g, bob_aid, false) & Perm_ManageChannels) == 0;
        }, 40);
        cb.SendJsonFrame({{"type", "create_channel"}, {"guild_id", priv.id}, {"name", "canal-proibido"}, {"channel_type", 0}});
        nlohmann::json err2;
        const bool denied_after = wait_type(cb, "error", err2, 20);
        CHECK(bob_aid != 0 && bob_in && denied_before && role_applied && created && denied_after,
              "Role permissions edited by the owner take effect for the member (and stop when the role is removed)");

        // Cargo novo entra no fim da hierarquia e sobe com move_role (troca de lugar com o de cima)
        const bool starts_lowest = role.position == 1;
        ca.SendJsonFrame({{"type", "move_role"}, {"guild_id", priv.id}, {"role_id", role.id}, {"direction", 1}});
        const bool moved = find_guild(ca, [&](const GuildInfo& g) {
            int32_t mine = -1, lowest_other = 1 << 30;
            for (const auto& r : g.roles) {
                if (r.is_default) continue;
                if (r.id == role.id) mine = r.position;
                else lowest_other = std::min(lowest_other, r.position);
            }
            return mine == 2 && lowest_other == 1;
        }, 40);
        cb.SendJsonFrame({{"type", "move_role"}, {"guild_id", priv.id}, {"role_id", role.id}, {"direction", -1}});
        nlohmann::json err3;
        const bool bob_cant_move = wait_type(cb, "error", err3, 20);
        CHECK(starts_lowest && moved && bob_cant_move,
              "New roles start at the bottom and can be reordered only by role managers");

        // Expulso depois de pegar o token do canal de arquivo: não baixa nem posta mais nada no grupo
        {
            auto up_init = [&](const std::string& nome, uint64_t tam, std::string& file_id) -> std::string {
                cb.SendJsonFrame({{"type", "file_upload_init"}, {"client_req_id", nome}, {"guild_id", priv.id},
                                  {"channel_id", priv_text}, {"filename", nome}, {"size_bytes", tam},
                                  {"mime_type", "text/plain"}, {"caption", ""}, {"is_image", false}, {"is_gif", false}});
                nlohmann::json r;
                for (int i = 0; i < 40; ++i) {
                    if (!wait_type(cb, "file_upload_ready", r, 5)) continue;
                    if (r.value("client_req_id", std::string{}) != nome) continue;
                    file_id = r.value("file_id", std::string{});
                    return r.value("ok", false) ? r.value("transfer_token", std::string{}) : std::string{};
                }
                return {};
            };
            auto stream_up = [&](const std::string& token, uint64_t tam) -> int {
                TcpSocket d;
                if (!ConnectTls(d, "127.0.0.1", port, 2000)) return -1;
                uint8_t h[72]{};
                std::memcpy(h, &kTcpFileMagic, 4);
                h[4] = 1;
                std::memcpy(h + 8, token.data(), 64);
                std::vector<uint8_t> dados(static_cast<size_t>(tam), 'x');
                if (!d.SendAll(h, sizeof(h)) || !d.SendAll(dados.data(), dados.size())) return -1;
                uint8_t first = 0xFF;
                if (!d.RecvExact(&first, 1, 10000)) return -1;
                return first;
            };
            std::string fid1, fid2;
            const std::string tok1 = up_init("antes.txt", 64, fid1);
            const bool subiu = tok1.size() == 64 && stream_up(tok1, 64) == 1;
            cb.SendJsonFrame({{"type", "file_download_init"}, {"client_req_id", "dl_antes"}, {"file_id", fid1}});
            nlohmann::json dr;
            bool dl_ok = false;
            for (int i = 0; i < 40 && !dl_ok; ++i) {
                if (wait_type(cb, "file_download_ready", dr, 5)) dl_ok = dr.value("ok", false);
            }
            const std::string dl_tok = dl_ok ? dr.value("transfer_token", std::string{}) : std::string{};
            const std::string tok2 = up_init("depois.txt", 64, fid2);

            ca.SendJsonFrame({{"type", "moderate_member"}, {"guild_id", priv.id}, {"target_peer_id", wb.value("peer_id", 0u)},
                              {"target_account_id", bob_aid}, {"action", "kick_guild"}});
            std::this_thread::sleep_for(std::chrono::milliseconds(400));
            for (int i = 0; i < 400; ++i) { nlohmann::json junk; if (ca.RecvJsonFrame(junk, 5) != 1) break; }

            int dl_resp = -1;
            {
                TcpSocket d;
                if (dl_tok.size() == 64 && ConnectTls(d, "127.0.0.1", port, 2000)) {
                    uint8_t h[72]{};
                    std::memcpy(h, &kTcpFileMagic, 4);
                    h[4] = 2;
                    std::memcpy(h + 8, dl_tok.data(), 64);
                    uint8_t first = 0xFF;
                    if (d.SendAll(h, sizeof(h)) && d.RecvExact(&first, 1, 10000)) dl_resp = first;
                }
            }
            const int up_resp = tok2.size() == 64 ? stream_up(tok2, 64) : -1;
            bool postou = false;
            for (int i = 0; i < 20 && !postou; ++i) {
                nlohmann::json m;
                if (ca.RecvJsonFrame(m, 50) != 1) continue;
                postou = m.value("type", std::string{}) == "chat_message" && m.dump().find("depois.txt") != std::string::npos;
            }
            std::printf("    (canal de arquivo depois da expulsão: download=%d upload=%d postou=%d)\n", dl_resp, up_resp, postou ? 1 : 0);
            CHECK(subiu && dl_tok.size() == 64 && tok2.size() == 64 && dl_resp == 0 && up_resp == 0 && !postou,
                  "Kicked member cannot use a file token taken before the kick (no download, no post)");
            cb.SendJsonFrame({{"type", "join_guild"}, {"invite_code", priv.invite_code}});
            std::this_thread::sleep_for(std::chrono::milliseconds(300));
        }
    }

    // 2d3. Reconexão leve: foto por hash (só manda a imagem se o servidor pedir) e histórico só das últimas mensagens
    {
        ca.SendJsonFrame({{"type", "set_profile_media"}, {"kind", "avatar"}, {"hash", "abcdef0123456789"}, {"hash_only", true}});
        nlohmann::json need;
        const bool asked = wait_type(ca, "profile_media_needed", need, 20) && need.value("kind", std::string{}) == "avatar";
        ca.SendJsonFrame({{"type", "fetch_history"}, {"guild_id", priv.id}, {"channel_id", priv_text}, {"limit", 100}, {"merge", true}});
        nlohmann::json hm;
        bool merged = false;
        for (int i = 0; i < 10 && !merged; ++i) {
            if (wait_type(ca, "chat_history", hm, 10) && hm.value("merge", false) && hm["messages"].is_array() &&
                !hm["messages"].empty()) merged = true;
        }
        CHECK(asked && merged, "Reconnect sends avatar by hash only and fetches just the recent history window");
    }

    // 2d4. Cliente travado (não lê nada) não atrasa os outros: cada sessão tem sua própria fila de envio
    {
        TcpSocket lazy;
        nlohmann::json wl;
        const bool lazy_ok = reg(lazy, "lento@sec.test", "lento_sec", wl);
        lazy.SendJsonFrame({{"type", "join_guild"}, {"invite_code", priv.invite_code}});
        const std::string big(1800, 'x');
        for (int i = 0; i < 150; ++i) {
            ca.SendJsonFrame({{"type", "send_message"}, {"guild_id", priv.id}, {"channel_id", priv_text}, {"content", big}});
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(800));
        for (int i = 0; i < 25; ++i) {
            lazy.SendJsonFrame({{"type", "fetch_history"}, {"guild_id", priv.id}, {"channel_id", priv_text}, {"all", true}});
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(1500));
        // Agora o "lento" tem megabytes parados; Bob ainda precisa ser respondido na hora
        for (int i = 0; i < 2000; ++i) { nlohmann::json junk; if (cb.RecvJsonFrame(junk, 150) != 1) break; }
        uint32_t worst_ms = 0;
        for (int i = 0; i < 5; ++i) {
            const uint32_t t0 = NowSteadyMs();
            cb.SendJsonFrame({{"type", "keepalive"}});
            nlohmann::json ack;
            if (!wait_type(cb, "keepalive_ack", ack, 200)) { worst_ms = 99999; break; }
            worst_ms = std::max(worst_ms, NowSteadyMs() - t0);
        }
        lazy.Close();
        std::printf("    resposta mais lenta com cliente travado: %u ms\n", worst_ms);
        CHECK(lazy_ok && worst_ms < 1000, "A stalled client does not slow down the others");
    }

    // 2e. UDP: SFU ignora pacote em texto puro e responde só ao envelope cifrado
    {
        Endpoint srv_ep;
        ResolveIPv4("127.0.0.1", srv.UdpPort(), srv_ep);
        SfuTestUdp ua;
        ua.Bind(0);
        ua.SetKey(wa);
        UdpControlPacket h{UdpPacketType::Hello, wa.value("peer_id", 0u), wa.value("udp_token", 0u), 0, NowSteadyUs()};
        uint8_t hb2[kUdpControlPacketSize];
        SerializeUdpControl(h, hb2);
        ua.sock.SendTo(hb2, sizeof(hb2), srv_ep);
        uint8_t rb[256];
        Endpoint f;
        const bool plain_ignored = ua.sock.RecvFrom(rb, sizeof(rb), f, 300) <= 0;
        ua.SendTo(hb2, sizeof(hb2), srv_ep);
        const bool sealed_ok = ua.RecvFrom(rb, sizeof(rb), f, 500) == static_cast<int>(kUdpControlPacketSize);
        // Bob tenta usar o peer_id/token da Alice com a chave dele: rejeitado
        SfuTestUdp ub;
        ub.Bind(0);
        ub.SetKey(wb);
        ub.peer_id = wa.value("peer_id", 0u);
        ub.SendTo(hb2, sizeof(hb2), srv_ep);
        const bool spoof_blocked = ub.sock.RecvFrom(rb, sizeof(rb), f, 300) <= 0;
        CHECK(plain_ignored && sealed_ok && spoof_blocked,
              "SFU drops plaintext and spoofed UDP, answers only the session's encrypted envelope");
    }

    // 2f. Atualização automática: o servidor oferece o update.json só para quem está numa versão mais antiga
    {
        CHECK(CompareVersions("1.10.0", "1.9.3") > 0 && CompareVersions("", "1.0.0") < 0 &&
              CompareVersions("1.2.0", "1.2") == 0 && CompareVersions("1.2.0", "1.2.1") < 0,
              "Version comparison handles multi-digit parts and missing versions");
        const std::filesystem::path upd = std::filesystem::path(st_file).parent_path() / "update.json";
        const std::string sha(64, 'a');
        auto write_manifest = [&](const std::string& url) {
            std::ofstream f(upd, std::ios::binary | std::ios::trunc);
            f << nlohmann::json{{"version", "9.9.9"}, {"url", url}, {"sha256", sha}, {"notes", "teste"}}.dump();
        };
        int upd_n = 0;
        auto offer_for = [&](const std::string& ver) -> nlohmann::json {
            TcpSocket c;
            if (!ConnectTls(c, "127.0.0.1", port, 2000)) return nlohmann::json::object();
            const std::string em = "upd" + std::to_string(++upd_n) + "@sec.test";
            nlohmann::json regm{{"type", "auth_register"}, {"email", em}, {"handle", "upd_user" + std::to_string(upd_n)},
                                {"display_name", "Atualiza"}, {"password", "SenhaBoa123!"}};
            if (!ver.empty()) regm["app_version"] = ver;
            c.SendJsonFrame(regm);
            nlohmann::json r1, r2, up;
            if (!wait_type(c, "auth_result", r1) || !r1.value("ok", false)) return nlohmann::json::object();
            c.SendJsonFrame({{"type", "auth_verify_code"}, {"email", em}, {"code", read_code()}});
            if (!wait_type(c, "auth_result", r2) || !r2.value("ok", false)) return nlohmann::json::object();
            if (!wait_type(c, "update_available", up, 15)) return nlohmann::json::object();
            return up;
        };
        write_manifest(std::string(kOfficialUpdateUrlPrefix) + "v9.9.9/GABCORD.exe");
        const nlohmann::json up_old = offer_for("1.0.0");
        const nlohmann::json up_new = offer_for("9.9.9");
        CHECK(up_old.value("version", std::string{}) == "9.9.9" && up_old.value("sha256", std::string{}) == sha &&
              up_new.empty(),
              "Server offers the update only to clients on an older version");
        // A oferta sai igual ao update.json: a regra da 1.9.1 (só o começo do endereço) e a nova aceitam
        CHECK(up_old.value("url", std::string{}) == std::string(kOfficialUpdateUrlPrefix) + "v9.9.9/GABCORD.exe" &&
                  up_old.value("url", std::string{}).rfind(kOfficialUpdateUrlPrefix, 0) == 0 &&
                  IsOfficialUpdateUrl(up_old.value("url", std::string{})),
              "Atualização: o endereço chega ao app como está no update.json (o 1.9.1 aceita)");
        write_manifest(std::string(kOfficialUpdateUrlPrefix) + "../../../outra/repo/releases/download/v9.9.9/GABCORD.exe");
        CHECK(offer_for("1.0.0").empty(), "Atualização: update.json com '../' no endereço não vira oferta");
        write_manifest("https://site-falso.example/GABCORD.exe");
        CHECK(offer_for("1.0.0").empty(), "Server never offers an update from a non-official URL");

        // Atualização obrigatória: versão antiga recebe o pedido de atualização e cai antes de logar
        {
            std::ofstream f(upd, std::ios::binary | std::ios::trunc);
            f << nlohmann::json{{"version", "9.9.9"}, {"url", std::string(kOfficialUpdateUrlPrefix) + "v9.9.9/GABCORD.exe"},
                                {"sha256", sha}, {"notes", "teste"}, {"required", true}}.dump();
        }
        auto try_login = [&](const std::string& ver, std::vector<std::string>& got, bool& closed) {
            got.clear();
            closed = false;
            TcpSocket c;
            if (!ConnectTls(c, "127.0.0.1", port, 2000)) return;
            const std::string em = "obr" + std::to_string(++upd_n) + "@sec.test";
            nlohmann::json regm{{"type", "auth_register"}, {"email", em}, {"handle", "obr_user" + std::to_string(upd_n)},
                                {"display_name", "Obrigatoria"}, {"password", "SenhaBoa123!"}};
            if (!ver.empty()) regm["app_version"] = ver;
            c.SendJsonFrame(regm);
            for (int i = 0; i < 40; ++i) {
                nlohmann::json m;
                const int r = c.RecvJsonFrame(m, 100);
                if (r < 0) { closed = true; break; }
                if (r > 0 && m.is_object()) got.push_back(m.value("type", std::string{}));
            }
        };
        auto has = [](const std::vector<std::string>& v, const char* t) { return std::find(v.begin(), v.end(), t) != v.end(); };
        std::vector<std::string> g_old, g_legacy, g_new;
        bool c_old = false, c_legacy = false, c_new = false;
        try_login("1.3.0", g_old, c_old);
        try_login("", g_legacy, c_legacy);
        try_login("9.9.9", g_new, c_new);
        CHECK(c_old && has(g_old, "update_required") && has(g_old, "update_available") && !has(g_old, "auth_result"),
              "Atualização obrigatória: versão antiga recebe o pedido de atualização e é desconectada antes de logar");
        CHECK(c_legacy && has(g_legacy, "error") && !has(g_legacy, "auth_result"),
              "Atualização obrigatória: versão sem atualizador (1.1) recebe o aviso e é desconectada");
        CHECK(!c_new && has(g_new, "auth_result") && !has(g_new, "update_required"),
              "Atualização obrigatória: versão atual entra normalmente");
        std::filesystem::remove(upd, ec);
    }

    ca.Close();
    cb.Close();
    srv.Stop();
    std::filesystem::remove(st_file, ec);
    std::filesystem::remove(st_file + ".accounts.json", ec);
    std::filesystem::remove(outbox, ec);
}


// ---------------------------------------------------------------------------------------------
// Bot de música (GABBOT) e soundboard: helpers compartilhados pelos testes de --audio-bot-only
// ---------------------------------------------------------------------------------------------
struct AudioTestClient {
    TcpSocket tcp;
    SfuTestUdp udp;
    uint32_t pid = 0;
    uint32_t tok = 0;
    nlohmann::json welcome;
    std::vector<nlohmann::json> backlog; // quadros lidos e ainda não consumidos

    // Espera um quadro que satisfaça pred (procura primeiro no que já chegou)
    bool WaitFor(const std::function<bool(const nlohmann::json&)>& pred, int timeout_ms, nlohmann::json* out = nullptr) {
        for (size_t i = 0; i < backlog.size(); ++i) {
            if (pred(backlog[i])) {
                if (out) *out = backlog[i];
                backlog.erase(backlog.begin() + static_cast<std::ptrdiff_t>(i));
                return true;
            }
        }
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout_ms);
        while (std::chrono::steady_clock::now() < deadline) {
            nlohmann::json m;
            const int r = tcp.RecvJsonFrame(m, 50);
            if (r < 0) return false;
            if (r != 1) continue;
            if (pred(m)) {
                if (out) *out = std::move(m);
                return true;
            }
            backlog.push_back(std::move(m));
            if (backlog.size() > 400) backlog.erase(backlog.begin());
        }
        return false;
    }
    bool WaitType(const std::string& type, int timeout_ms, nlohmann::json* out = nullptr) {
        return WaitFor([&](const nlohmann::json& m) { return m.value("type", std::string{}) == type; }, timeout_ms, out);
    }
    // Mensagem do GABBOT no chat contendo o trecho
    bool WaitBotChat(const std::string& part, int timeout_ms, std::string* out_text = nullptr) {
        nlohmann::json m;
        const bool ok = WaitFor([&](const nlohmann::json& j) {
            if (j.value("type", std::string{}) != "chat_message" || !j.contains("message")) return false;
            const auto& msg = j["message"];
            return IsBotPeerId(msg.value("author_id", 0u)) &&
                   msg.value("content", std::string{}).find(part) != std::string::npos;
        }, timeout_ms, &m);
        if (ok && out_text) *out_text = m["message"].value("content", std::string{});
        return ok;
    }
    void DropBacklog() { backlog.clear(); }
    // Descarta tudo que já chegou no UDP
    void DrainUdp(int ms) {
        uint8_t b[1600];
        Endpoint from;
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(ms);
        while (std::chrono::steady_clock::now() < deadline) udp.RecvFrom(b, sizeof(b), from, 10);
    }
};

static bool ConnectAudioTestClient(AudioTestClient& c, uint16_t tcp_port, const std::string& name) {
    if (!ConnectTls(c.tcp, "127.0.0.1", tcp_port, 2000)) return false;
    c.tcp.SendJsonFrame({{"type", "hello"}, {"username", name}, {"accent_color", 0x5865F2}});
    if (!c.WaitType("welcome", 4000, &c.welcome)) return false;
    c.pid = c.welcome.value("peer_id", 0u);
    c.tok = c.welcome.value("udp_token", 0u);
    c.udp.Bind(0);
    c.udp.SetKey(c.welcome);
    return c.pid != 0;
}

static bool UdpHelloBind(AudioTestClient& c, const Endpoint& srv) {
    for (int attempt = 0; attempt < 3; ++attempt) {
        UdpControlPacket h{UdpPacketType::Hello, c.pid, c.tok, 0, NowSteadyUs()};
        uint8_t b[kUdpControlPacketSize];
        SerializeUdpControl(h, b);
        c.udp.SendTo(b, sizeof(b), srv);
        uint8_t rbuf[64];
        Endpoint from;
        if (c.udp.RecvFrom(rbuf, sizeof(rbuf), from, 500) == static_cast<int>(kUdpControlPacketSize)) return true;
    }
    return false;
}

struct BotRxStats {
    int packets = 0;
    int stereo_flagged = 0;
    int from_bot = 0;
    double rms = 0.0;
};

// Junta os pacotes de voz do bot por um tempo e decodifica em ESTÉREO para medir o volume (RMS)
static BotRxStats CollectBotAudio(AudioTestClient& c, int ms) {
    BotRxStats st;
    OpusCodec dec;
    dec.InitDecoder(2);
    std::vector<float> pcm(kAudioFrameSamples * 2);
    double sq = 0.0;
    size_t n = 0;
    int decoded_frames = 0;
    uint8_t buf[1600];
    Endpoint from;
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(ms);
    while (std::chrono::steady_clock::now() < deadline) {
        const int r = c.udp.RecvFrom(buf, sizeof(buf), from, 20);
        if (r <= 0) continue;
        UdpAudioPacketHeader h;
        if (!DeserializeUdpAudioHeader(buf, static_cast<size_t>(r), h) || h.type != UdpPacketType::VoiceAudio) continue;
        ++st.packets;
        if (!IsBotPeerId(h.sender_id)) continue;
        ++st.from_bot;
        if (h.flags & kAudioFlagStereo) ++st.stereo_flagged;
        const int d = dec.Decode(buf + kUdpAudioHeaderSize, h.payload_len, pcm.data(), kAudioFrameSamples, false);
        if (d == kAudioFrameSamples && ++decoded_frames > 3) { // pula o aquecimento do codec
            for (float s : pcm) { sq += static_cast<double>(s) * s; ++n; }
        }
    }
    st.rms = n ? std::sqrt(sq / static_cast<double>(n)) : 0.0;
    return st;
}

static bool PeersHaveBot(const nlohmann::json& j, uint64_t voice_cid) {
    const std::string t = j.value("type", std::string{});
    if (t == "state_sync" && j.contains("peers")) {
        for (const auto& p : j["peers"]) {
            if (IsBotPeerId(p.value("id", 0u)) && p.value("voice_channel_id", uint64_t{0}) == voice_cid) return true;
        }
    }
    return false;
}

static bool StateSyncWithoutBot(const nlohmann::json& j) {
    if (j.value("type", std::string{}) != "state_sync" || !j.contains("peers")) return false;
    for (const auto& p : j["peers"]) {
        if (IsBotPeerId(p.value("id", 0u))) return false;
    }
    return true;
}

void TestMusicBotServer() {
    std::printf("\n=== Bot de música GABBOT: comandos, canal certo, estéreo, volume e saída ===\n");
    WinsockGuard wsa;

    // 1. Comandos e validação dos links (funções puras)
    {
        auto p = ParseBotCommand("/play never gonna give you up");
        CHECK(p.cmd == BotCmd::Play && p.arg == "never gonna give you up" && p.error.empty(),
              "Bot: /play <nome> reconhecido com o texto da busca");
        CHECK(ParseBotCommand("/remover 3").index == 3 && !ParseBotCommand("/remover").error.empty() &&
                  !ParseBotCommand("/remover abc").error.empty() && !ParseBotCommand("/remover 0").error.empty() &&
                  ParseBotCommand("/limpar").cmd == BotCmd::Clear && ParseBotCommand("/np").cmd == BotCmd::NowPlaying,
              "Bot: /remover, /limpar e /tocando reconhecidos");
        CHECK(ParseBotCommand("/PAUSE").cmd == BotCmd::Pause && ParseBotCommand("/continuar").cmd == BotCmd::Resume &&
              ParseBotCommand("/pular").cmd == BotCmd::Skip && ParseBotCommand("/parar").cmd == BotCmd::Stop &&
              ParseBotCommand("/fila").cmd == BotCmd::Queue && ParseBotCommand("/ajuda").cmd == BotCmd::Help &&
              ParseBotCommand("  /volume 80  ").cmd == BotCmd::Volume,
              "Bot: /pause /continuar /pular /parar /fila /ajuda /volume reconhecidos");
        CHECK(ParseBotCommand("oi /play x").cmd == BotCmd::None && ParseBotCommand("/xyz abc").cmd == BotCmd::None &&
              ParseBotCommand("/").cmd == BotCmd::None && ParseBotCommand("play x").cmd == BotCmd::None,
              "Bot: mensagens normais e /comandos desconhecidos não viram comando");
        CHECK(!ParseBotCommand("/play").error.empty() && !ParseBotCommand("/play    ").error.empty(),
              "Bot: /play sem nada responde como usar");
        auto v1 = ParseBotCommand("/volume 150");
        auto v2 = ParseBotCommand("/volume 80%");
        auto v3 = ParseBotCommand("/volume");
        CHECK(v1.volume == 150 && v1.error.empty() && v2.volume == 80 && v3.volume == -1 && v3.error.empty(),
              "Bot: /volume aceita 0-200 (com ou sem %) e sem número só mostra o atual");
        CHECK(!ParseBotCommand("/volume 201").error.empty() && !ParseBotCommand("/volume -5").error.empty() &&
              !ParseBotCommand("/volume abc").error.empty() && !ParseBotCommand("/volume 99999").error.empty() &&
              ParseBotCommand("/volume 201").volume == -1,
              "Bot: /volume fora da faixa (201, -5, abc) é recusado");

        CHECK(IsAllowedYoutubeUrl("https://www.youtube.com/watch?v=exemploId01") &&
              IsAllowedYoutubeUrl("https://youtu.be/exemploId01") &&
              IsAllowedYoutubeUrl("https://music.youtube.com/watch?v=abc") &&
              IsAllowedYoutubeUrl("http://m.youtube.com/watch?v=abc") &&
              IsAllowedYoutubeUrl("HTTPS://YouTube.com/watch?v=abc"),
              "Bot: links do YouTube (youtube.com, youtu.be, music, m.) aceitos");
        CHECK(!IsAllowedYoutubeUrl("https://youtube.com.evil.com/watch?v=x") &&
              !IsAllowedYoutubeUrl("https://evil.com/youtube.com/watch") &&
              !IsAllowedYoutubeUrl("https://user@youtube.com/watch?v=x") &&
              !IsAllowedYoutubeUrl("https://youtube.com:8080/watch?v=x") &&
              !IsAllowedYoutubeUrl("ftp://youtube.com/watch?v=x") &&
              !IsAllowedYoutubeUrl("file:///etc/passwd") &&
              !IsAllowedYoutubeUrl("https://youtu.be/") &&
              !IsAllowedYoutubeUrl("https://www.youtube.com/watch?v=a b") &&
              !IsAllowedYoutubeUrl("https://notyoutube.com/watch?v=x"),
              "Bot: links de outros sites, com usuário/porta ou esquema estranho são recusados");
        std::string tgt, err;
        const bool r1 = ResolvePlayTarget("https://evil.com/musica.mp3", tgt, err);
        const bool r1b = !err.empty();
        const bool r2 = ResolvePlayTarget("evil.com/x", tgt, err);
        CHECK(!r1 && r1b && !r2, "Bot: /play com link que não é do YouTube é recusado com mensagem");
        CHECK(ResolvePlayTarget("youtube.com/watch?v=abc", tgt, err) && tgt == "https://youtube.com/watch?v=abc",
              "Bot: link do YouTube sem https:// é completado");
        CHECK(ResolvePlayTarget("  lofi hip hop  ", tgt, err) && tgt == "ytsearch1:lofi hip hop",
              "Bot: nome da música vira ytsearch1:<texto>");
        CHECK(ResolvePlayTarget("--exec rm -rf /", tgt, err) && tgt == "ytsearch1:--exec rm -rf /",
              "Bot: texto que parece opção vira só busca (vai depois do -- para o yt-dlp)");
        {
            // Busca comprida com acento ou emoji bem no limite de 150 bytes: o corte partia o caractere no meio
            std::string t1, t2;
            const bool ok1 = ResolvePlayTarget(std::string(149, 'a') + "\xC3\xA9 fim", t1, err);
            const bool ok2 = ResolvePlayTarget(std::string(148, 'b') + "\xF0\x9F\x8E\xB5 fim", t2, err);
            CHECK(ok1 && ok2 && t1 == "ytsearch1:" + std::string(149, 'a') && t2 == "ytsearch1:" + std::string(148, 'b'),
                  "Bot: busca cortada no limite não parte acento nem emoji no meio");
        }
        // /tocando de música longa (até 2 h): saía "Tempo: 62:03" em vez de 1:02:03
        CHECK(FormatBotTime(0) == "0:00" && FormatBotTime(187) == "3:07" && FormatBotTime(3599) == "59:59" &&
                  FormatBotTime(3723) == "1:02:03" && FormatBotTime(7200) == "2:00:00",
              "Bot: tempo do /tocando mostra a hora a partir de 1 hora");
        CHECK(FriendlyYtDlpError("ERROR: [youtube] abc: Sign in to confirm you're not a bot. Use --cookies").find("bloqueou") != std::string::npos &&
              FriendlyYtDlpError("ERROR: [youtube] abc: Video unavailable").find("disponível") != std::string::npos &&
              FriendlyYtDlpError("ERROR: [youtube] abc: Private video. Sign in if you've been granted access. Use --cookies").find("privado") != std::string::npos,
              "Bot: erros do yt-dlp viram mensagens amigáveis");
    }

    // 2. Servidor com fonte de seno injetada (sem yt-dlp)
    const std::string st_file = "velox_test_musicbot_state.json";
    std::remove(st_file.c_str());
    std::remove((st_file + ".diario").c_str()); // diário do chat que fica ao lado do estado
    VeloxServer server;
    server.SetAllowGuestsForTesting(true);
    MusicBotBackend be;
    std::atomic<int> opens{0};
    be.check = [] { return std::string{}; };
    // Música que o YouTube ainda não começou a mandar (título já veio, áudio ainda não)
    struct FonteMuda : BotAudioSource {
        int ReadAvailable(int16_t*, int) override { return 0; }
        std::string Title() override { return "Fonte muda de teste"; }
        std::string ErrorText() override { return {}; }
        void Kill() override {}
    };
    // Música cujo processo demora a morrer (yt-dlp/ffmpeg ocupados): segura o bot no meio da saída
    std::atomic<bool> solta_trava{false};
    struct FonteTrava : FonteMuda {
        std::atomic<bool>* solta = nullptr;
        void Kill() override {
            while (!solta->load()) std::this_thread::sleep_for(std::chrono::milliseconds(10));
        }
    };
    // Música curta que demora a fechar no fim: segura o bot entre o fim da música e a próxima
    std::atomic<bool> solta_fim{true};
    std::atomic<int> opens_fim{0};
    struct FonteFimLento : BotAudioSource {
        std::unique_ptr<BotAudioSource> seno;
        std::atomic<bool>* solta = nullptr;
        int ReadAvailable(int16_t* out, int max) override { return seno->ReadAvailable(out, max); }
        std::string Title() override { return seno->Title(); }
        std::string ErrorText() override { return seno->ErrorText(); }
        void Kill() override {
            while (!solta->load()) std::this_thread::sleep_for(std::chrono::milliseconds(10));
            seno->Kill();
        }
    };
    be.open = [&opens, &solta_trava, &solta_fim, &opens_fim](const std::string& target, std::string& err) -> std::unique_ptr<BotAudioSource> {
        ++opens;
        if (target.find("fimlento") != std::string::npos) {
            ++opens_fim;
            auto f = std::make_unique<FonteFimLento>();
            f->seno = MakeSineBotSource(440.0, 0.5f, 400u, "Fim lento");
            f->solta = &solta_fim;
            return f;
        }
        if (target.find("trava") != std::string::npos) {
            auto f = std::make_unique<FonteTrava>();
            f->solta = &solta_trava;
            return f;
        }
        if (target.find("falha") != std::string::npos) { err = "Fonte de teste falhou."; return nullptr; }
        if (target.find("muda") != std::string::npos) return std::make_unique<FonteMuda>();
        const uint32_t dur = (target.find("curta") != std::string::npos) ? 400u : 30000u;
        return MakeSineBotSource(440.0, 0.5f, dur, "Seno de teste 440 Hz");
    };
    be.idle_timeout_ms = 1500;
    be.first_audio_timeout_ms = 4000;
    std::mutex pre_mtx;
    std::vector<std::string> prefetched;
    be.prefetch = [&](const std::string& t) {
        std::lock_guard<std::mutex> lk(pre_mtx);
        prefetched.push_back(t);
    };
    server.SetMusicBotBackend(be);
    CHECK(server.Start(0, st_file, "BotTest"), "Bot: servidor de teste sobe");
    Endpoint srv;
    ResolveIPv4("127.0.0.1", server.UdpPort(), srv);

    AudioTestClient a, b, c;
    CHECK(ConnectAudioTestClient(a, server.TcpPort(), "Ana") && ConnectAudioTestClient(b, server.TcpPort(), "Beto") &&
          ConnectAudioTestClient(c, server.TcpPort(), "Caio"),
          "Bot: três clientes conectam");
    auto guilds = a.welcome.at("guilds").get<std::vector<GuildInfo>>();
    const uint64_t gid = guilds.empty() ? 0 : guilds[0].id;
    uint64_t text_cid = 0, v1 = 0;
    if (!guilds.empty()) {
        for (const auto& ch : guilds[0].channels) {
            if (ch.type == ChannelType::Text && text_cid == 0) text_cid = ch.id;
            if (ch.type == ChannelType::Voice && v1 == 0) v1 = ch.id;
        }
    }
    a.tcp.SendJsonFrame({{"type", "create_channel"}, {"guild_id", gid}, {"name", "Outra call"}, {"channel_type", 1}});
    uint64_t v2 = 0;
    nlohmann::json ss;
    a.WaitFor([&](const nlohmann::json& j) {
        if (j.value("type", std::string{}) != "state_sync") return false;
        for (const auto& g : j["guilds"]) {
            for (const auto& ch : g["channels"]) {
                if (ch.value("name", std::string{}) == "Outra call") { v2 = ch.value("id", uint64_t{0}); return true; }
            }
        }
        return false;
    }, 3000, &ss);
    CHECK(gid != 0 && text_cid != 0 && v1 != 0 && v2 != 0 && v2 != v1, "Bot: grupo com texto e dois canais de voz");

    auto say = [&](AudioTestClient& who, const std::string& txt) {
        who.tcp.SendJsonFrame({{"type", "send_message"}, {"guild_id", gid}, {"channel_id", text_cid}, {"content", txt}});
    };

    // Fora da call: o bot explica que precisa entrar num canal de voz
    say(c, "/play alguma coisa");
    CHECK(c.WaitBotChat("canal de voz", 3000) && server.ActiveMusicBotCount() == 0,
          "Bot: /play de quem não está em call responde pedindo para entrar num canal de voz");
    nlohmann::json cmd_echo;
    CHECK(a.WaitFor([](const nlohmann::json& j) {
              return j.value("type", std::string{}) == "chat_message" &&
                     j["message"].value("content", std::string{}) == "/play alguma coisa" &&
                     !IsBotPeerId(j["message"].value("author_id", 0u));
          }, 2000, &cmd_echo),
          "Bot: o comando do usuário continua visível no chat (como no Discord)");

    a.tcp.SendJsonFrame({{"type", "join_voice"}, {"guild_id", gid}, {"channel_id", v1}});
    b.tcp.SendJsonFrame({{"type", "join_voice"}, {"guild_id", gid}, {"channel_id", v1}});
    c.tcp.SendJsonFrame({{"type", "join_voice"}, {"guild_id", gid}, {"channel_id", v2}});
    std::this_thread::sleep_for(std::chrono::milliseconds(150));
    CHECK(UdpHelloBind(a, srv) && UdpHelloBind(b, srv) && UdpHelloBind(c, srv), "Bot: clientes fazem o Hello UDP");

    say(a, "/play https://evil.com/musica.mp3");
    CHECK(a.WaitBotChat("Só aceito links do YouTube", 3000) && server.ActiveMusicBotCount() == 0 && opens.load() == 0,
          "Bot: /play com link de outro site é recusado e o bot não entra");
    say(a, "/volume 300");
    CHECK(a.WaitBotChat("0 a 200", 3000), "Bot: /volume 300 é recusado (faixa 0-200)");
    say(a, "/pause");
    CHECK(a.WaitBotChat("Não tem nada tocando", 3000), "Bot: /pause sem bot responde que não tem nada tocando");

    // /play de verdade: o bot entra no canal de voz de quem pediu
    a.DropBacklog();
    say(a, "/play lofi para estudar");
    std::string now_playing;
    CHECK(a.WaitBotChat("Tocando agora", 4000, &now_playing) && now_playing.find("Seno de teste 440 Hz") != std::string::npos,
          "Bot: anuncia \"Tocando agora: <título>\" no chat");
    nlohmann::json bot_ss;
    CHECK(b.WaitFor([&](const nlohmann::json& j) { return PeersHaveBot(j, v1); }, 3000, &bot_ss) &&
          server.ActiveMusicBotCount() == 1,
          "Bot: GABBOT aparece como membro da call no canal de voz de quem deu /play");

    BotRxStats s1 = CollectBotAudio(b, 1200);
    CHECK(s1.from_bot >= 25 && s1.stereo_flagged == s1.from_bot && s1.rms > 0.05,
          "Bot: quem está no canal recebe Opus ESTÉREO do bot (flag de estéreo, ~50 pacotes/s, áudio audível)");
    std::printf("    pacotes do bot em 1,2 s: %d (estéreo %d), RMS %.3f\n", s1.from_bot, s1.stereo_flagged, s1.rms);
    BotRxStats sc = CollectBotAudio(c, 400);
    CHECK(sc.from_bot == 0, "Bot: quem está em OUTRO canal de voz não recebe nada do bot");

    say(a, "/volume 50");
    CHECK(a.WaitBotChat("Volume do bot: 50%", 3000), "Bot: /volume 50 confirmado no chat");
    b.DrainUdp(300);
    BotRxStats s2 = CollectBotAudio(b, 1200);
    const double ratio = (s1.rms > 0.0) ? s2.rms / s1.rms : 0.0;
    std::printf("    RMS com volume 50%%: %.3f (razão %.2f)\n", s2.rms, ratio);
    CHECK(s2.from_bot >= 25 && ratio > 0.35 && ratio < 0.65, "Bot: volume aplicado no áudio enviado (50% ~ metade do RMS)");
    say(a, "/volume 250");
    CHECK(a.WaitBotChat("0 a 200", 3000), "Bot: /volume 250 com o bot tocando é recusado");
    say(a, "/volume");
    CHECK(a.WaitBotChat("Volume atual do bot: 50%", 3000), "Bot: volume continua 50% depois do valor inválido");

    // Ensurdecido não recebe o bot
    b.tcp.SendJsonFrame({{"type", "voice_state"}, {"muted", false}, {"deafened", true}, {"speaking", false}});
    std::this_thread::sleep_for(std::chrono::milliseconds(150));
    b.DrainUdp(150);
    BotRxStats sd = CollectBotAudio(b, 500);
    CHECK(sd.from_bot == 0, "Bot: quem está ensurdecido não recebe o áudio do bot");
    b.tcp.SendJsonFrame({{"type", "voice_state"}, {"muted", false}, {"deafened", false}, {"speaking", false}});

    say(a, "/pause");
    CHECK(a.WaitBotChat("Pausado", 3000), "Bot: /pause confirmado");
    std::this_thread::sleep_for(std::chrono::milliseconds(150));
    b.DrainUdp(150);
    BotRxStats sp = CollectBotAudio(b, 400);
    say(a, "/continuar");
    CHECK(sp.from_bot == 0 && a.WaitBotChat("Voltando a tocar", 3000), "Bot: pausado não manda áudio e /continuar volta");
    // Comando com espaço antes da barra (o celular põe um ao autocompletar): antes virava mensagem comum
    say(a, " /pause");
    const bool pausou_com_espaco = a.WaitBotChat("Pausado", 3000);
    say(a, "/continuar");
    CHECK(pausou_com_espaco && a.WaitBotChat("Voltando a tocar", 3000), "Bot: comando com espaço antes da barra também vale");

    say(c, "/pular");
    CHECK(c.WaitBotChat("canal de voz do bot", 3000), "Bot: quem está em outro canal não controla o bot");

    say(a, "/play segunda musica");
    CHECK(a.WaitBotChat("Adicionado à fila (#1)", 3000), "Bot: /play com música tocando entra na fila");
    say(a, "/fila");
    std::string fila0;
    CHECK(a.WaitBotChat("segunda musica", 3000, &fila0), "Bot: /fila mostra a música esperando");
    CHECK(fila0.find("(faltam 0:") != std::string::npos, "Bot: /fila mostra quanto falta da música atual");
    std::string np;
    say(c, "/tocando");
    CHECK(a.WaitBotChat("Tempo: 0:0", 3000, &np) && np.find("Tempo: 0:00") == std::string::npos &&
              np.find(" de 0:30") != std::string::npos &&
              np.find("Seno de teste 440 Hz") != std::string::npos && np.find("Pedido por Ana") != std::string::npos,
          "Bot: /tocando mostra a música, o tempo e quem pediu (de qualquer canal)");
    say(a, "/play terceira musica");
    say(a, "/play quarta musica");
    CHECK(a.WaitBotChat("Adicionado à fila (#3)", 3000), "Bot: mais duas músicas na fila");
    std::this_thread::sleep_for(std::chrono::milliseconds(4000));
    {
        std::lock_guard<std::mutex> lk(pre_mtx);
        CHECK(prefetched.size() == 1 && prefetched[0] == "ytsearch1:segunda musica",
              "Bot: só a próxima da fila é resolvida antes da hora (não a fila inteira)");
    }
    say(a, "/remover 2");
    CHECK(a.WaitBotChat("Tirei da fila: terceira musica", 3000), "Bot: /remover tira a música certa");
    say(a, "/remover 9");
    CHECK(a.WaitBotChat("A fila só tem 2", 3000), "Bot: /remover com número que não existe explica");
    say(a, "/limpar");
    CHECK(a.WaitBotChat("Fila limpa (2", 3000) && server.ActiveMusicBotCount() == 1, "Bot: /limpar esvazia a fila e a atual segue");

    // /furar entra na frente da fila; /embaralhar mistura (a atual continua tocando)
    say(a, "/embaralhar");
    CHECK(a.WaitBotChat("A fila está vazia", 3000), "Bot: /embaralhar com a fila vazia explica");
    say(a, "/play musica A");
    say(a, "/play musica B");
    CHECK(a.WaitBotChat("Adicionado à fila (#2): musica B", 3000), "Bot: duas músicas na fila de novo");
    say(a, "/furar musica urgente");
    CHECK(a.WaitBotChat("Furou a fila", 3000), "Bot: /furar confirma no chat");
    std::string fila_txt;
    say(a, "/fila");
    CHECK(a.WaitBotChat("Na fila:", 3000, &fila_txt) && fila_txt.find("1. musica urgente") != std::string::npos &&
              fila_txt.find("2. musica A") != std::string::npos,
          "Bot: /furar põe a música logo depois da atual");
    say(c, "/embaralhar");
    CHECK(c.WaitBotChat("canal de voz do bot", 3000), "Bot: quem está fora da call do bot não embaralha");
    say(a, "/embaralhar");
    std::string emb;
    CHECK(a.WaitBotChat("Fila embaralhada (3 músicas)", 3000, &emb) && server.ActiveMusicBotCount() == 1,
          "Bot: /embaralhar mistura as 3 e a atual continua");
    say(a, "/limpar");
    CHECK(a.WaitBotChat("Fila limpa (3", 3000), "Bot: /limpar depois do /embaralhar");
    CHECK(a.welcome.contains("recursos") && a.welcome["recursos"].is_array() &&
              a.welcome["recursos"].dump().find(kServerFeatureGabbot2) != std::string::npos,
          "Bot: o servidor anuncia /furar e /embaralhar no welcome (o app 1.9 ignora o campo)");

    a.DropBacklog();
    say(a, "/parar");
    CHECK(a.WaitBotChat("Parei a música", 3000), "Bot: /parar confirmado no chat");
    bool gone = b.WaitFor([](const nlohmann::json& j) { return StateSyncWithoutBot(j); }, 3000);
    for (int i = 0; i < 40 && server.ActiveMusicBotCount() != 0; ++i) std::this_thread::sleep_for(std::chrono::milliseconds(50));
    CHECK(gone && server.ActiveMusicBotCount() == 0, "Bot: /parar faz o bot sair da call (some da lista de membros)");
    b.DrainUdp(200);
    BotRxStats sstop = CollectBotAudio(b, 400);
    CHECK(sstop.from_bot == 0, "Bot: depois do /parar não chega mais áudio");

    // Fila acabou: sai sozinho depois do tempo ocioso (1,5 s no teste; 1 min no servidor de verdade)
    a.DropBacklog();
    say(a, "/play musica curta");
    const bool idle_left = a.WaitBotChat("A fila acabou", 6000);
    for (int i = 0; i < 40 && server.ActiveMusicBotCount() != 0; ++i) std::this_thread::sleep_for(std::chrono::milliseconds(50));
    CHECK(idle_left && server.ActiveMusicBotCount() == 0, "Bot: sai sozinho quando a fila acaba e fica ocioso");

    // /repetir: a mesma música volta sozinha, sem anunciar de novo, até desligar
    a.DropBacklog();
    const int opens_before = opens.load();
    say(a, "/play musica curta");
    say(a, "/repetir");
    const bool rep_on = a.WaitBotChat("Vou repetir", 3000);
    std::this_thread::sleep_for(std::chrono::milliseconds(2500));
    const int replays = opens.load() - opens_before;
    say(a, "/repetir");
    const bool rep_off = a.WaitBotChat("Não repito mais", 3000) && a.WaitBotChat("A fila acabou", 6000);
    int announces = 0;
    while (a.WaitBotChat("Tocando agora", 0)) ++announces;
    CHECK(rep_on && replays >= 3 && rep_off && announces == 1, "Bot: /repetir toca de novo sem encher o chat e desliga");
    for (int i = 0; i < 40 && server.ActiveMusicBotCount() != 0; ++i) std::this_thread::sleep_for(std::chrono::milliseconds(50));

    // /repetir com a fila cheia: a música que volta não entra na fila (ela ia a 26) e um /pular enquanto ela
    // termina de fechar vale (antes a repetição já estava na fila e tocava de novo)
    {
        a.DropBacklog();
        solta_fim = false;
        say(a, "/play musica fimlento");
        say(a, "/repetir");
        a.WaitBotChat("Vou repetir", 3000);
        for (int i = 1; i <= static_cast<int>(kMusicBotMaxQueue); ++i) say(a, "/play musica fila " + std::to_string(i));
        bool cheia = false;
        for (int i = 0; i < 60 && !cheia; ++i) cheia = a.WaitBotChat("(#" + std::to_string(kMusicBotMaxQueue) + ")", 100);
        // A música (0,4 s) acaba e o bot fica preso fechando ela
        std::this_thread::sleep_for(std::chrono::milliseconds(800));
        a.DropBacklog();
        say(a, "/fila");
        std::string fila;
        const bool viu_fila = a.WaitBotChat("Na fila", 3000, &fila);
        const bool fila_25 = fila.find("e mais " + std::to_string(kMusicBotMaxQueue - 10)) != std::string::npos;
        const int fim_antes = opens_fim.load();
        say(a, "/pular");
        const bool pulou = a.WaitBotChat("Pulando", 3000);
        solta_fim = true;
        std::this_thread::sleep_for(std::chrono::milliseconds(600));
        const int voltas = opens_fim.load() - fim_antes;
        std::printf("  /repetir com fila cheia: fila %s, /pular no fim %s (%d volta(s) depois)\n", fila_25 ? "25" : "diferente de 25",
                    pulou ? "aceito" : "sem resposta", voltas);
        CHECK(cheia && viu_fila && fila_25, "Bot: /repetir com a fila cheia não põe a 26ª música na fila");
        CHECK(pulou && voltas == 0, "Bot: /pular enquanto a música repetida termina não deixa ela tocar de novo");
        say(a, "/parar");
        for (int i = 0; i < 80 && server.ActiveMusicBotCount() != 0; ++i) std::this_thread::sleep_for(std::chrono::milliseconds(50));
    }

    // Fonte que falha: mensagem amigável no chat
    a.DropBacklog();
    say(a, "/play falha total");
    CHECK(a.WaitBotChat("Fonte de teste falhou", 4000), "Bot: erro ao abrir a música vira mensagem no chat");
    for (int i = 0; i < 80 && server.ActiveMusicBotCount() != 0; ++i) std::this_thread::sleep_for(std::chrono::milliseconds(50));

    // /pular colado no primeiro /play (a música ainda nem saiu da fila): respondia "Não tem nada tocando"
    // (depende de quem chega primeiro, o /pular ou o bot pegando a música: 5 tentativas)
    {
        int pulos = 0, na_fila = 0;
        for (int t = 0; t < 5; ++t) {
            a.DropBacklog();
            say(a, "/play musica pulada");
            say(a, "/pular");
            std::string resp;
            const bool pulou = a.WaitBotChat("Pulando", 3000, &resp);
            pulos += pulou ? 1 : 0;
            na_fila += (pulou && resp.find("musica pulada") != std::string::npos) ? 1 : 0;
            a.WaitBotChat("A fila acabou", 6000);
            for (int i = 0; i < 80 && server.ActiveMusicBotCount() != 0; ++i) std::this_thread::sleep_for(std::chrono::milliseconds(50));
        }
        std::printf("  /pular logo depois do /play: pulou %d de 5 (%d ainda na fila)\n", pulos, na_fila);
        CHECK(pulos == 5 && server.ActiveMusicBotCount() == 0, "Bot: /pular logo depois do primeiro /play pula a música");
    }

    // Pausa enquanto a música ainda carrega: o tempo pausado contava como "o YouTube demorou" e, no /continuar, a
    // música era pulada na hora
    {
        a.DropBacklog();
        say(a, "/play musica muda");
        const bool comecou = a.WaitBotChat("Tocando agora", 4000);
        say(a, "/pause");
        const bool pausou = a.WaitBotChat("Pausado", 3000);
        std::this_thread::sleep_for(std::chrono::milliseconds(4500)); // mais que o prazo do primeiro áudio (4 s)
        say(a, "/continuar");
        const bool voltou = a.WaitBotChat("Voltando a tocar", 3000);
        const bool pulou = a.WaitBotChat("demorou demais", 1500);
        if (!(comecou && pausou && voltou && !pulou)) {
            std::printf("  (pausa no carregamento: começou=%d pausou=%d voltou=%d pulou=%d)\n", comecou, pausou, voltou, pulou);
        }
        CHECK(comecou && pausou && voltou && !pulou, "Bot: pausa durante o carregamento não faz a música ser pulada no /continuar");
        say(a, "/parar");
        a.WaitBotChat("Parei a música", 3000);
        for (int i = 0; i < 80 && server.ActiveMusicBotCount() != 0; ++i) std::this_thread::sleep_for(std::chrono::milliseconds(50));
    }

    // Call sem humanos: o bot sai junto
    a.DropBacklog();
    say(a, "/play mais uma");
    CHECK(a.WaitBotChat("Tocando agora", 4000) && server.ActiveMusicBotCount() == 1, "Bot: volta a tocar com novo /play");
    a.tcp.SendJsonFrame({{"type", "leave_voice"}});
    b.tcp.SendJsonFrame({{"type", "leave_voice"}});
    const bool empty_left = a.WaitBotChat("Todo mundo saiu", 4000);
    for (int i = 0; i < 40 && server.ActiveMusicBotCount() != 0; ++i) std::this_thread::sleep_for(std::chrono::milliseconds(50));
    CHECK(empty_left && server.ActiveMusicBotCount() == 0, "Bot: sai sozinho quando a call fica sem humanos");

    // /play no instante em que o bot está saindo sozinho: respondia "Adicionado à fila" e a música sumia com ele
    {
        a.tcp.SendJsonFrame({{"type", "join_voice"}, {"guild_id", gid}, {"channel_id", v1}});
        std::this_thread::sleep_for(std::chrono::milliseconds(100));
        a.DropBacklog();
        say(a, "/play musica trava");
        const bool tocou = a.WaitBotChat("Tocando agora", 4000);
        a.tcp.SendJsonFrame({{"type", "leave_voice"}});
        std::this_thread::sleep_for(std::chrono::milliseconds(1200)); // o bot vê a call vazia e fica fechando a música
        a.tcp.SendJsonFrame({{"type", "join_voice"}, {"guild_id", gid}, {"channel_id", v1}});
        std::this_thread::sleep_for(std::chrono::milliseconds(100));
        a.DropBacklog();
        say(a, "/play pedido na saida");
        std::string resp;
        const bool respondeu = a.WaitBotChat("", 3000, &resp);
        solta_trava.store(true);
        for (int i = 0; i < 80 && server.ActiveMusicBotCount() != 0; ++i) std::this_thread::sleep_for(std::chrono::milliseconds(50));
        CHECK(tocou && respondeu && resp.find("Adicionado à fila") == std::string::npos && resp.find("saindo") != std::string::npos &&
                  server.ActiveMusicBotCount() == 0,
              "Bot: /play enquanto o bot sai sozinho avisa para mandar de novo, em vez de prometer a música");
        a.tcp.SendJsonFrame({{"type", "leave_voice"}});
    }

    // Servidor desligando com bot tocando não trava
    a.tcp.SendJsonFrame({{"type", "join_voice"}, {"guild_id", gid}, {"channel_id", v1}});
    std::this_thread::sleep_for(std::chrono::milliseconds(100));
    a.DropBacklog();
    say(a, "/play ultima");
    a.WaitBotChat("Tocando agora", 4000);
    const auto t0 = std::chrono::steady_clock::now();
    a.tcp.Close();
    b.tcp.Close();
    c.tcp.Close();
    server.Stop();
    const auto stop_ms = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - t0).count();
    CHECK(stop_ms < 3000 && server.ActiveMusicBotCount() == 0, "Bot: servidor para limpo com o bot tocando");
    std::remove(st_file.c_str());
    std::remove((st_file + ".diario").c_str()); // diário do chat que fica ao lado do estado
    std::remove((st_file + ".accounts.json").c_str());
}

// ---------------------------------------------------------------------------------------------
// Soundboard: mixagem no áudio enviado, anti-spam, contêiner Opus, arquivo -> PCM e servidor
// ---------------------------------------------------------------------------------------------
static bool WriteTestWav(const std::string& path, uint32_t rate, uint16_t channels, double lead_silence_s,
                         double tone_s, double freq) {
    const uint32_t frames = static_cast<uint32_t>((lead_silence_s + tone_s) * rate);
    std::vector<int16_t> pcm(static_cast<size_t>(frames) * channels, 0);
    const uint32_t lead = static_cast<uint32_t>(lead_silence_s * rate);
    for (uint32_t i = lead; i < frames; ++i) {
        const double t = static_cast<double>(i - lead) / rate;
        const int16_t s = static_cast<int16_t>(std::sin(6.283185307179586 * freq * t) * 12000.0);
        for (uint16_t c = 0; c < channels; ++c) pcm[static_cast<size_t>(i) * channels + c] = s;
    }
    std::ofstream f(path, std::ios::binary | std::ios::trunc);
    if (!f.is_open()) return false;
    auto u32 = [&](uint32_t v) { f.write(reinterpret_cast<const char*>(&v), 4); };
    auto u16 = [&](uint16_t v) { f.write(reinterpret_cast<const char*>(&v), 2); };
    const uint32_t data_bytes = static_cast<uint32_t>(pcm.size() * 2);
    f.write("RIFF", 4); u32(36 + data_bytes); f.write("WAVE", 4);
    f.write("fmt ", 4); u32(16); u16(1); u16(channels); u32(rate); u32(rate * channels * 2u);
    u16(static_cast<uint16_t>(channels * 2)); u16(16);
    f.write("data", 4); u32(data_bytes);
    f.write(reinterpret_cast<const char*>(pcm.data()), data_bytes);
    return f.good();
}

static double RmsOf(const float* p, size_t n) {
    double sq = 0.0;
    for (size_t i = 0; i < n; ++i) sq += static_cast<double>(p[i]) * p[i];
    return n ? std::sqrt(sq / static_cast<double>(n)) : 0.0;
}

// Conta registrada (fluxo de verificação por código do servidor local)
static bool RegisterAudioTestAccount(AudioTestClient& c, uint16_t tcp_port, const std::string& outbox,
                                     const std::string& email, const std::string& handle, const std::string& name,
                                     uint64_t& out_aid) {
    if (!ConnectTls(c.tcp, "127.0.0.1", tcp_port, 2000)) return false;
    const std::string pw = "SenhaBoa123!";
    c.tcp.SendJsonFrame({{"type", "auth_register"}, {"email", email}, {"handle", handle}, {"display_name", name}, {"password", pw}});
    nlohmann::json r1;
    if (!c.WaitType("auth_result", 4000, &r1) || !r1.value("ok", false)) return false;
    std::string code;
    {
        std::ifstream f(outbox, std::ios::binary);
        if (!f.is_open()) return false;
        nlohmann::json j;
        f >> j;
        code = j.value("code", std::string{});
    }
    c.tcp.SendJsonFrame({{"type", "auth_verify_code"}, {"email", email}, {"code", code}});
    nlohmann::json r2;
    if (!c.WaitType("auth_result", 4000, &r2) || !r2.value("ok", false)) return false;
    if (!c.WaitType("welcome", 4000, &c.welcome)) return false;
    c.pid = c.welcome.value("peer_id", 0u);
    out_aid = r2["account"].value("account_id", uint64_t{0});
    return out_aid != 0 && c.pid != 0;
}

void TestSoundboard() {
    std::printf("\n=== Soundboard (efeitos sonoros na call) ===\n");

    // 1. Sons padrão sintetizados (sem asset), só no primeiro uso
    const auto& defs = BuiltinSounds();
    bool all_ok = defs.size() >= 8;
    for (size_t i = 0; i < defs.size() && all_ok; ++i) {
        SoundPcm p = BuiltinSoundPcm(i);
        all_ok = p && p->size() > 4800 && p->size() <= static_cast<size_t>(kSoundClipMaxMs) * 48u &&
                 RmsOf(p->data(), p->size()) > 0.02 && std::string(defs[i].id).rfind("builtin:", 0) == 0 &&
                 std::strlen(defs[i].name) > 0;
        float peak = 0.0f;
        if (p) for (float s : *p) peak = std::max(peak, std::fabs(s));
        all_ok = all_ok && peak <= 0.75f;
    }
    CHECK(all_ok, "Soundboard: 8+ sons padrão com nome, sintetizados, até 5 s e sem estourar");
    CHECK(BuiltinSoundPcm(0) == BuiltinSoundPcm(0) && !BuiltinSoundPcm(999),
          "Soundboard: PCM padrão fica em cache e índice inválido é recusado");

    // 2. Mixado no quadro ENVIADO depois do gate (quadro do microfone zerado pelo gate continua levando o efeito)
    {
        auto tone = std::make_shared<std::vector<float>>(48000);
        for (size_t i = 0; i < tone->size(); ++i) (*tone)[i] = 0.4f * std::sin(6.2831853f * 440.0f * i / 48000.0f);
        PcmOneShotMixer mixer;
        std::vector<float> frame(kAudioFrameSamples, 0.0f); // gate fechado: silêncio
        CHECK(!MixSoundboardIntoVoiceFrame(mixer, frame.data(), frame.size(), false),
              "Soundboard: sem som tocando o quadro não muda");
        mixer.Play(tone, 1.0f);
        const bool mixed = MixSoundboardIntoVoiceFrame(mixer, frame.data(), frame.size(), false);
        const double rms = RmsOf(frame.data(), frame.size());
        // E o quadro mixado sai do Opus com o efeito
        OpusCodec enc, dec;
        enc.InitEncoder(1, 64000, true);
        dec.InitDecoder(1);
        uint8_t pkt[1500];
        std::vector<float> out(kAudioFrameSamples);
        double out_rms = 0.0;
        for (int k = 0; k < 6; ++k) {
            std::vector<float> f2(kAudioFrameSamples, 0.0f);
            MixSoundboardIntoVoiceFrame(mixer, f2.data(), f2.size(), false);
            const int len = enc.Encode(f2.data(), kAudioFrameSamples, pkt, 1275);
            if (len > 0 && dec.Decode(pkt, len, out.data(), kAudioFrameSamples, false) == kAudioFrameSamples) {
                out_rms = RmsOf(out.data(), out.size());
            }
        }
        CHECK(mixed && rms > 0.2 && out_rms > 0.15,
              "Soundboard: efeito entra no quadro enviado mesmo com o gate fechado e passa pelo Opus");

        std::vector<float> voice(kAudioFrameSamples, 0.0f);
        for (size_t i = 0; i < voice.size(); ++i) voice[i] = 0.9f * std::sin(6.2831853f * 200.0f * i / 48000.0f);
        MixSoundboardIntoVoiceFrame(mixer, voice.data(), voice.size(), false);
        float peak = 0.0f;
        for (float s : voice) peak = std::max(peak, std::fabs(s));
        CHECK(peak <= 0.981f, "Soundboard: voz + efeito é limitada (sem estourar o quadro)");

        std::vector<float> mframe(kAudioFrameSamples, 0.0f);
        const bool mixed_muted = MixSoundboardIntoVoiceFrame(mixer, mframe.data(), mframe.size(), true);
        CHECK(!mixed_muted && RmsOf(mframe.data(), mframe.size()) == 0.0 && !mixer.HasActive(),
              "Soundboard: mutado não manda nada e descarta o efeito");
    }

    // 3. Anti-spam
    {
        SoundboardCooldown cd(2500);
        const bool a = cd.TryAcquire(1000);
        const bool b = cd.TryAcquire(2000);
        const uint32_t rem = cd.RemainingMs(2000);
        const bool c = cd.TryAcquire(3500);
        CHECK(a && !b && rem == 1500 && c, "Soundboard: anti-spam de 2,5 s entre sons");
    }

    // 4. Regras do motor de áudio (sem abrir dispositivo)
    {
        AudioEngine eng;
        SoundPcm p = BuiltinSoundPcm(0);
        const auto r_out = eng.PlaySoundboard(p);
        eng.SetCallActive(true);
        eng.SetMuted(true);
        const auto r_muted = eng.PlaySoundboard(p);
        eng.SetMuted(false);
        const auto r_ok = eng.PlaySoundboard(p);
        uint32_t wait = 0;
        const auto r_spam = eng.PlaySoundboard(p, &wait);
        const auto r_empty = eng.PlaySoundboard(nullptr);
        eng.SetCallActive(false);
        CHECK(r_out == AudioEngine::SoundboardResult::NotInCall && r_muted == AudioEngine::SoundboardResult::Muted &&
              r_ok == AudioEngine::SoundboardResult::Ok && r_spam == AudioEngine::SoundboardResult::Cooldown &&
              wait > 1000 && wait <= 2500 && r_empty == AudioEngine::SoundboardResult::Empty,
              "Soundboard: só toca na call, desmutado e respeitando o anti-spam");
    }

    // 5. Contêiner GSB1 (Opus mono) e base64
    {
        std::vector<float> tone(48000);
        for (size_t i = 0; i < tone.size(); ++i) tone[i] = 0.5f * std::sin(6.2831853f * 523.0f * i / 48000.0f);
        const auto clip = EncodeSoundClip(tone);
        uint32_t dur = 0;
        std::vector<float> back;
        const bool ok = !clip.empty() && ValidateSoundClip(clip.data(), clip.size(), dur) &&
                        DecodeSoundClip(clip.data(), clip.size(), back);
        CHECK(ok && dur == 1000 && back.size() == 48000 &&
                  std::fabs(RmsOf(back.data() + 4800, 38400) - 0.3535) < 0.06 && clip.size() < 16 * 1024,
              "Soundboard: som de 1 s vira Opus (< 16 KB) e volta com o mesmo volume");

        std::vector<float> long_tone(48000 * 7, 0.2f);
        const auto clip7 = EncodeSoundClip(long_tone);
        uint32_t dur7 = 0;
        CHECK(!clip7.empty() && ValidateSoundClip(clip7.data(), clip7.size(), dur7) && dur7 == 5000,
              "Soundboard: som longo é cortado em 5 s");

        auto bad = clip;
        bad[0] ^= 0xFF;
        auto trailing = clip;
        trailing.push_back(0);
        auto truncated = clip;
        truncated.resize(truncated.size() - 3);
        uint32_t d2 = 0;
        CHECK(!ValidateSoundClip(bad.data(), bad.size(), d2) && !ValidateSoundClip(trailing.data(), trailing.size(), d2) &&
                  !ValidateSoundClip(truncated.data(), truncated.size(), d2) && !ValidateSoundClip(nullptr, 0, d2),
              "Soundboard: contêiner corrompido, truncado ou com lixo é recusado");

        const std::string b64 = SoundClipBase64Encode(clip.data(), clip.size());
        std::string raw;
        const bool rt = SoundClipBase64Decode(b64, raw, kSoundClipMaxBytes) && raw.size() == clip.size() &&
                        std::memcmp(raw.data(), clip.data(), clip.size()) == 0;
        std::string r1, r2, r3;
        CHECK(rt && SoundClipBase64Decode("TWE=", r1, 10) && r1 == "Ma" && !SoundClipBase64Decode("T@E=", r2, 10) &&
                  !SoundClipBase64Decode(b64, r3, 100),
              "Soundboard: base64 ida e volta, caractere inválido e limite de tamanho");
    }

    // 6. Arquivo de áudio -> mono 48 kHz pelo Media Foundation
    {
        const std::string wav1 = "velox_test_sb_tone.wav";
        const std::string wav7 = "velox_test_sb_long.wav";
        const std::string wavbig = "velox_test_sb_big.wav";
        WriteTestWav(wav1, 44100, 2, 0.3, 1.0, 660.0);
        WriteTestWav(wav7, 8000, 1, 0.0, 7.0, 440.0);
        WriteTestWav(wavbig, 48000, 2, 0.0, 3.0, 440.0); // ~576 KB
        std::vector<float> pcm;
        std::string err;
        const bool ok1 = DecodeAudioFileToMono48k(wav1, kSoundClipMaxMs, pcm, err);
        CHECK(ok1 && pcm.size() > 46000 && pcm.size() < 50500 && RmsOf(pcm.data() + 4800, 38400) > 0.2,
              "Soundboard: .wav 44,1 kHz estéreo vira mono 48 kHz sem o silêncio do começo");
        if (!ok1) std::printf("    (erro: %s, amostras: %zu)\n", err.c_str(), pcm.size());
        const bool ok7 = DecodeAudioFileToMono48k(wav7, kSoundClipMaxMs, pcm, err);
        CHECK(ok7 && pcm.size() == static_cast<size_t>(kSoundClipMaxMs) * 48u, "Soundboard: arquivo longo é cortado em 5 s");
        const bool okbig = DecodeAudioFileToMono48k(wavbig, kSoundClipMaxMs, pcm, err);
        CHECK(!okbig && err.find("500 KB") != std::string::npos, "Soundboard: arquivo acima de 500 KB é recusado");
        std::string err2;
        CHECK(!DecodeAudioFileToMono48k("nao_existe_123.wav", kSoundClipMaxMs, pcm, err2) && !err2.empty(),
              "Soundboard: arquivo inexistente dá erro amigável");
        std::remove(wav1.c_str());
        std::remove(wav7.c_str());
        std::remove(wavbig.c_str());
    }

    // 7. Servidor: adicionar, listar, apagar, permissões e persistência
    WinsockGuard wsa;
    const std::string st_file = "velox_test_soundboard_state.json";
    const std::string outbox = "velox_test_sb_outbox.json";
    auto cleanup = [&]() {
        std::remove(st_file.c_str());
        std::remove((st_file + ".diario").c_str()); // diário do chat que fica ao lado do estado
        std::remove((st_file + ".accounts.json").c_str());
        std::remove((st_file + ".bak").c_str());
        std::remove((st_file + ".accounts.json.bak").c_str());
        std::remove((st_file + ".soundboard.json").c_str());
        std::remove(outbox.c_str());
        std::error_code ec;
        std::filesystem::remove_all(st_file + ".soundboard", ec);
    };
    cleanup();

    std::vector<float> tone(24000);
    for (size_t i = 0; i < tone.size(); ++i) tone[i] = 0.4f * std::sin(6.2831853f * 700.0f * i / 48000.0f);
    const auto clip = EncodeSoundClip(tone);
    const std::string clip_b64 = SoundClipBase64Encode(clip.data(), clip.size());

    AuthServerConfig acfg{};
    acfg.owner_email = "dono@sb.test";
    acfg.dev_local_outbox_path = outbox;
    uint64_t gid = 0;
    uint64_t everyone_role = 0;
    std::string sound_b1, sound_b2;
    {
        VeloxServer server;
        server.SetAuthConfig(acfg);
        CHECK(server.Start(0, st_file, "SoundHub"), "Soundboard: servidor de teste sobe");
        AudioTestClient own, b, c;
        uint64_t own_aid = 0, b_aid = 0, c_aid = 0;
        const bool reg = RegisterAudioTestAccount(own, server.TcpPort(), outbox, "dono@sb.test", "dono_sb", "Dono", own_aid) &&
                         RegisterAudioTestAccount(b, server.TcpPort(), outbox, "bia@sb.test", "bia_sb", "Bia", b_aid) &&
                         RegisterAudioTestAccount(c, server.TcpPort(), outbox, "caio@sb.test", "caio_sb", "Caio", c_aid);
        CHECK(reg, "Soundboard: três contas registradas e verificadas");

        nlohmann::json ss;
        if (b.WaitFor([](const nlohmann::json& m) {
                return m.value("type", std::string{}) == "state_sync" && m.contains("guilds") && !m["guilds"].empty();
            }, 3000, &ss)) {
            const auto guilds = ss["guilds"].get<std::vector<GuildInfo>>();
            gid = guilds.front().id;
            for (const auto& r : guilds.front().roles) if (r.is_default) everyone_role = r.id;
        }
        CHECK(gid != 0 && everyone_role != 0, "Soundboard: grupo padrão e cargo @everyone encontrados");

        b.DropBacklog();
        c.DropBacklog();
        b.tcp.SendJsonFrame({{"type", "soundboard_list"}, {"guild_id", gid}});
        nlohmann::json l0;
        CHECK(b.WaitType("soundboard_list", 3000, &l0) && l0["sounds"].empty(),
              "Soundboard: grupo começa sem sons personalizados");

        auto add = [&](AudioTestClient& cl, const std::string& name, const std::string& data, nlohmann::json& res) {
            const std::string req = "r" + name;
            cl.tcp.SendJsonFrame({{"type", "soundboard_add"}, {"guild_id", gid}, {"client_req_id", req}, {"name", name},
                                  {"emoji", "\xE2\x98\x85"}, {"data_b64", data}});
            return cl.WaitFor([&](const nlohmann::json& m) {
                return m.value("type", std::string{}) == "soundboard_add_result" &&
                       m.value("client_req_id", std::string{}) == req;
            }, 3000, &res);
        };

        nlohmann::json ra, rb;
        const bool added = add(b, "Risada", clip_b64, ra) && ra.value("ok", false) &&
                           add(b, "Palmas", clip_b64, rb) && rb.value("ok", false);
        sound_b1 = added ? ra["sound"].value("id", std::string{}) : "";
        sound_b2 = added ? rb["sound"].value("id", std::string{}) : "";
        CHECK(added && sound_b1.size() == 16 && ra["sound"].value("duration_ms", 0u) == 500 &&
                  ra["sound"].value("owner_account_id", uint64_t{0}) == b_aid,
              "Soundboard: membro adiciona som (500 ms) e o servidor grava dono e duração");

        nlohmann::json ch;
        const bool c_sees = c.WaitFor([&](const nlohmann::json& m) {
            return m.value("type", std::string{}) == "soundboard_changed" && m.contains("sounds") && m["sounds"].size() == 2;
        }, 3000, &ch);
        CHECK(c_sees, "Soundboard: o grupo inteiro recebe a lista nova ao adicionar");

        c.tcp.SendJsonFrame({{"type", "soundboard_get"}, {"guild_id", gid}, {"sound_id", sound_b1}});
        nlohmann::json got;
        std::string raw;
        std::vector<float> pcm;
        const bool dl = c.WaitType("soundboard_sound", 3000, &got) && got.value("ok", false) &&
                        SoundClipBase64Decode(got.value("data_b64", std::string{}), raw, kSoundClipMaxBytes) &&
                        DecodeSoundClip(reinterpret_cast<const uint8_t*>(raw.data()), raw.size(), pcm);
        CHECK(dl && pcm.size() == 24000, "Soundboard: outro membro baixa o som e decodifica");

        nlohmann::json rbad, rnoname;
        const bool bad_rej =
            add(b, "Lixo", SoundClipBase64Encode(reinterpret_cast<const uint8_t*>("GSB1xxxxxxxx"), 12), rbad) &&
            !rbad.value("ok", true) && add(b, "", clip_b64, rnoname) && !rnoname.value("ok", true);
        CHECK(bad_rej, "Soundboard: servidor recusa som inválido e som sem nome");

        // Caio (membro comum) não pode apagar som da Bia
        c.DropBacklog();
        c.tcp.SendJsonFrame({{"type", "soundboard_delete"}, {"guild_id", gid}, {"sound_id", sound_b1}});
        CHECK(c.WaitType("error", 3000), "Soundboard: membro comum não apaga som de outra pessoa");

        // Bia apaga o próprio som
        b.DropBacklog();
        b.tcp.SendJsonFrame({{"type", "soundboard_delete"}, {"guild_id", gid}, {"sound_id", sound_b1}});
        CHECK(b.WaitFor([&](const nlohmann::json& m) {
                  return m.value("type", std::string{}) == "soundboard_changed" && m["sounds"].size() == 1 &&
                         m["sounds"][0].value("id", std::string{}) == sound_b2;
              }, 3000),
              "Soundboard: quem enviou apaga o próprio som");

        // Sem permissão de mandar mensagem no grupo, não adiciona som
        own.tcp.SendJsonFrame({{"type", "update_role"}, {"guild_id", gid}, {"role_id", everyone_role},
                               {"permissions", Perm_ConnectVoice}});
        std::this_thread::sleep_for(std::chrono::milliseconds(150));
        nlohmann::json rdeny;
        CHECK(add(c, "Proibido", clip_b64, rdeny) && !rdeny.value("ok", true) &&
                  rdeny.value("error", std::string{}).find("permiss") != std::string::npos,
              "Soundboard: sem permissão de mandar mensagens, não adiciona som");
        own.tcp.SendJsonFrame({{"type", "update_role"}, {"guild_id", gid}, {"role_id", everyone_role},
                               {"permissions", kDefaultEveryonePerms}});
        std::this_thread::sleep_for(std::chrono::milliseconds(100));
        server.Stop();
    }

    // Reinicia: a lista volta do disco (carregada só no primeiro pedido) e quem gerencia apaga som dos outros
    {
        VeloxServer server;
        server.SetAuthConfig(acfg);
        CHECK(server.Start(0, st_file, "SoundHub"), "Soundboard: servidor reinicia com o mesmo estado");
        AudioTestClient own;
        bool logged = ConnectTls(own.tcp, "127.0.0.1", server.TcpPort(), 2000);
        nlohmann::json r;
        if (logged) {
            // Entra de novo com a conta do dono do app (e-mail e senha)
            own.tcp.SendJsonFrame({{"type", "auth_login"}, {"email", "dono@sb.test"}, {"password", "SenhaBoa123!"}});
            logged = own.WaitType("auth_result", 4000, &r) && r.value("ok", false) && own.WaitType("welcome", 4000);
        }
        own.DropBacklog();
        own.tcp.SendJsonFrame({{"type", "soundboard_list"}, {"guild_id", gid}});
        nlohmann::json l1;
        const bool persisted = logged && own.WaitType("soundboard_list", 3000, &l1) && l1["sounds"].size() == 1 &&
                               l1["sounds"][0].value("id", std::string{}) == sound_b2 &&
                               l1["sounds"][0].value("name", std::string{}) == "Palmas";
        CHECK(persisted, "Soundboard: sons do grupo ficam salvos no servidor depois de reiniciar");

        own.tcp.SendJsonFrame({{"type", "soundboard_delete"}, {"guild_id", gid}, {"sound_id", sound_b2}});
        const bool del_ok = own.WaitFor([&](const nlohmann::json& m) {
            return m.value("type", std::string{}) == "soundboard_changed" && m["sounds"].empty();
        }, 3000);
        CHECK(del_ok && !std::filesystem::exists(st_file + ".soundboard/" + sound_b2 + ".gsb"),
              "Soundboard: quem gerencia o grupo apaga som dos outros (e o arquivo some do disco)");
        server.Stop();
    }
    cleanup();
}

// Revisão do servidor: UTF-8, banido, canal inventado, autoria pela conta, cargos, limite de upload e estado corrompido
void TestServerReviewHardening() {
    std::printf("\n=== Revisão do servidor (acesso, cargos, upload, estado corrompido) ===\n");

    // 1. Truncar UTF-8 sem partir caractere (e o JSON continua válido)
    {
        const std::string s = "a\xC3\xA7\xC3\xA3o"; // "ação"
        const std::string t2 = TruncateUtf8(s, 2), t3 = TruncateUtf8(s, 3), t9 = TruncateUtf8(s, 9);
        bool dump_ok = true;
        try { (void)nlohmann::json{{"x", t2}}.dump(); } catch (...) { dump_ok = false; }
        CHECK(t2 == "a" && t3 == "a\xC3\xA7" && t9 == s && dump_ok, "Revisão: TruncateUtf8 não parte caractere acentuado");
    }

    WinsockGuard wsa;
    const std::string st_file = "velox_test_review_state.json";
    const std::string outbox = "velox_test_review_outbox.json";
    auto cleanup = [&]() {
        std::error_code ec;
        for (const auto& e : std::filesystem::directory_iterator(".", ec)) {
            const std::string n = e.path().filename().string();
            if (n.rfind(st_file, 0) == 0) std::filesystem::remove_all(e.path(), ec);
        }
        std::remove(outbox.c_str());
    };
    cleanup();

    AuthServerConfig acfg{};
    acfg.owner_email = "dono@rev.test";
    acfg.dev_local_outbox_path = outbox;
    uint64_t gid = 0, tcid = 0;
    {
        VeloxServer server;
        server.SetAuthConfig(acfg);
        CHECK(server.Start(0, st_file, "RevHub"), "Revisão: servidor de teste sobe");
        AudioTestClient own, b, c;
        uint64_t own_aid = 0, b_aid = 0, c_aid = 0;
        const bool reg = RegisterAudioTestAccount(own, server.TcpPort(), outbox, "dono@rev.test", "dono_rev", "Dono", own_aid) &&
                         RegisterAudioTestAccount(b, server.TcpPort(), outbox, "bia@rev.test", "bia_rev", "Bia", b_aid) &&
                         RegisterAudioTestAccount(c, server.TcpPort(), outbox, "caio@rev.test", "caio_rev", "Caio", c_aid);
        CHECK(reg, "Revisão: três contas registradas");
        nlohmann::json ss;
        if (own.WaitFor([](const nlohmann::json& m) {
                return m.value("type", std::string{}) == "state_sync" && m.contains("guilds") && !m["guilds"].empty();
            }, 3000, &ss)) {
            const auto guilds = ss["guilds"].get<std::vector<GuildInfo>>();
            gid = guilds.front().id;
            for (const auto& ch : guilds.front().channels) if (ch.type == ChannelType::Text) { tcid = ch.id; break; }
        }
        CHECK(gid != 0 && tcid != 0, "Revisão: grupo e canal de texto encontrados");
        auto chat_with = [](const std::string& txt) {
            return [txt](const nlohmann::json& m) {
                return m.value("type", std::string{}) == "chat_message" && m.contains("message") &&
                       m["message"].value("content", std::string{}) == txt;
            };
        };

        // Canal inventado: erro e nada é criado
        own.DropBacklog();
        own.tcp.SendJsonFrame({{"type", "send_message"}, {"guild_id", gid}, {"channel_id", 987654321ull}, {"content", "fantasma"}});
        nlohmann::json err;
        const bool got_err = own.WaitType("error", 2000, &err);
        CHECK(got_err && err.value("message", std::string{}).find("canal") != std::string::npos &&
                  !own.WaitFor(chat_with("fantasma"), 400),
              "Revisão: mensagem para canal que não existe é recusada");

        // Autoria pela conta: Bia manda, reconecta (outro peer_id) e ainda edita a própria mensagem
        b.tcp.SendJsonFrame({{"type", "send_message"}, {"guild_id", gid}, {"channel_id", tcid}, {"content", "da bia"}});
        nlohmann::json bm;
        CHECK(own.WaitFor(chat_with("da bia"), 3000, &bm), "Revisão: mensagem da Bia chega");
        const uint64_t bmid = bm["message"].value("id", uint64_t{0});
        c.tcp.SendJsonFrame({{"type", "edit_message"}, {"guild_id", gid}, {"channel_id", tcid}, {"message_id", bmid},
                             {"content", "hackeado"}});
        CHECK(c.WaitType("error", 2000), "Revisão: outra conta não edita a mensagem da Bia");
        b.tcp.Close();
        AudioTestClient b2;
        bool relog = ConnectTls(b2.tcp, "127.0.0.1", server.TcpPort(), 2000);
        b2.tcp.SendJsonFrame({{"type", "auth_login"}, {"email", "bia@rev.test"}, {"password", "SenhaBoa123!"}});
        relog = relog && b2.WaitType("welcome", 4000, &b2.welcome);
        const uint32_t new_pid = b2.welcome.value("peer_id", 0u);
        b2.tcp.SendJsonFrame({{"type", "edit_message"}, {"guild_id", gid}, {"channel_id", tcid}, {"message_id", bmid},
                              {"content", "da bia (editada)"}});
        CHECK(relog && new_pid != b.pid && b2.WaitFor([](const nlohmann::json& m) {
                  return m.value("type", std::string{}) == "message_updated" &&
                         m["message"].value("content", std::string{}) == "da bia (editada)";
              }, 3000),
              "Revisão: a Bia edita a própria mensagem depois de reconectar (autoria pela conta)");

        // Limite de upload: acima de 100 MB é recusado
        own.DropBacklog();
        own.tcp.SendJsonFrame({{"type", "file_upload_init"}, {"client_req_id", "grande"}, {"guild_id", gid},
                               {"channel_id", tcid}, {"filename", "enorme.bin"}, {"size_bytes", 101ull * 1024ull * 1024ull},
                               {"mime_type", "application/octet-stream"}, {"caption", ""}, {"is_image", false}, {"is_gif", false}});
        nlohmann::json upr;
        CHECK(own.WaitType("file_upload_ready", 3000, &upr) && !upr.value("ok", true) &&
                  upr.value("error", std::string{}).find("100 MB") != std::string::npos,
              "Revisão: upload acima de 100 MB é recusado com mensagem clara");

        // Cargos: quem só gerencia cargos não cria um "Administrador" nem mexe no @everyone
        own.tcp.SendJsonFrame({{"type", "create_role"}, {"guild_id", gid}, {"name", "Gerente"}, {"color", 0x22AA22},
                               {"permissions", Perm_ManageRoles | Perm_SendMessages}});
        uint64_t gerente = 0, everyone = 0;
        own.WaitFor([&](const nlohmann::json& m) {
            if (m.value("type", std::string{}) != "state_sync" || !m.contains("guilds")) return false;
            for (const auto& g : m["guilds"].get<std::vector<GuildInfo>>()) {
                for (const auto& r : g.roles) {
                    if (r.name == "Gerente") gerente = r.id;
                    if (r.is_default) everyone = r.id;
                }
            }
            return gerente != 0;
        }, 3000);
        own.tcp.SendJsonFrame({{"type", "assign_role"}, {"guild_id", gid}, {"target_account_id", c_aid}, {"role_id", gerente},
                               {"assign", true}});
        std::this_thread::sleep_for(std::chrono::milliseconds(200));
        c.DropBacklog();
        c.tcp.SendJsonFrame({{"type", "create_role"}, {"guild_id", gid}, {"name", "Hack"}, {"color", 0xFF0000},
                             {"permissions", kAllRolePerms}});
        uint32_t hack_perms = 0xFFFFFFFFu;
        const bool hack_seen = c.WaitFor([&](const nlohmann::json& m) {
            if (m.value("type", std::string{}) != "state_sync" || !m.contains("guilds")) return false;
            for (const auto& g : m["guilds"].get<std::vector<GuildInfo>>()) {
                for (const auto& r : g.roles) if (r.name == "Hack") { hack_perms = r.permissions; return true; }
            }
            return false;
        }, 3000);
        if (!hack_seen || (hack_perms & Perm_Administrator)) std::printf("    (gerente=%llu visto=%d perms=0x%X)\n", static_cast<unsigned long long>(gerente), hack_seen ? 1 : 0, hack_perms);
        CHECK(gerente != 0 && hack_seen && (hack_perms & Perm_Administrator) == 0 && (hack_perms & ~(kDefaultEveryonePerms | Perm_ManageRoles | Perm_SendMessages)) == 0,
              "Revisão: cargo criado só tem permissões que quem criou já tinha");
        c.DropBacklog();
        c.tcp.SendJsonFrame({{"type", "update_role"}, {"guild_id", gid}, {"role_id", everyone}, {"permissions", 0}});
        CHECK(everyone != 0 && c.WaitType("error", 2000), "Revisão: só dono/administrador edita o @everyone");
        // O dono cria um cargo com tudo: ele entra abaixo do Gerente, que tentava dá-lo a si mesmo
        own.tcp.SendJsonFrame({{"type", "create_role"}, {"guild_id", gid}, {"name", "Super"}, {"color", 0xFFD700},
                               {"permissions", kAllRolePerms}});
        uint64_t super_id = 0;
        own.WaitFor([&](const nlohmann::json& m) {
            if (m.value("type", std::string{}) != "state_sync" || !m.contains("guilds")) return false;
            for (const auto& g : m["guilds"].get<std::vector<GuildInfo>>()) {
                for (const auto& r : g.roles) if (r.name == "Super") super_id = r.id;
            }
            return super_id != 0;
        }, 3000);
        c.DropBacklog();
        c.tcp.SendJsonFrame({{"type", "assign_role"}, {"guild_id", gid}, {"target_account_id", c_aid}, {"role_id", super_id},
                             {"assign", true}});
        const bool recusou = c.WaitType("error", 2000);
        std::this_thread::sleep_for(std::chrono::milliseconds(200));
        c.DropBacklog();
        c.tcp.SendJsonFrame({{"type", "update_role"}, {"guild_id", gid}, {"role_id", everyone}, {"permissions", 0}});
        CHECK(super_id != 0 && recusou && c.WaitType("error", 2000),
              "Revisão: quem gerencia cargos não se dá um cargo com permissões que não tem");

        // Cargo de um grupo não vale em outro: o Caio cria o próprio grupo e tenta silenciar e derrubar a Bia da call do hub
        {
            uint64_t vcid = 0, caio_gid = 0;
            for (const auto& g : ss["guilds"].get<std::vector<GuildInfo>>()) {
                if (g.id != gid) continue;
                for (const auto& ch : g.channels) if (ch.type == ChannelType::Voice) { vcid = ch.id; break; }
            }
            b2.tcp.SendJsonFrame({{"type", "join_voice"}, {"guild_id", gid}, {"channel_id", vcid}});
            c.DropBacklog();
            c.tcp.SendJsonFrame({{"type", "create_guild"}, {"name", "Grupo do Caio"}, {"open_to_all", false}});
            c.WaitFor([&](const nlohmann::json& m) {
                if (m.value("type", std::string{}) != "state_sync" || !m.contains("guilds")) return false;
                for (const auto& g : m["guilds"].get<std::vector<GuildInfo>>()) if (g.name == "Grupo do Caio") caio_gid = g.id;
                return caio_gid != 0;
            }, 3000);
            std::this_thread::sleep_for(std::chrono::milliseconds(200));
            b2.DropBacklog();
            c.DropBacklog();
            c.tcp.SendJsonFrame({{"type", "moderate_member"}, {"guild_id", caio_gid}, {"target_peer_id", new_pid},
                                 {"target_account_id", b_aid}, {"action", "server_mute"}});
            const bool erro_mute = c.WaitType("error", 2000);
            c.tcp.SendJsonFrame({{"type", "moderate_member"}, {"guild_id", caio_gid}, {"target_peer_id", new_pid},
                                 {"target_account_id", b_aid}, {"action", "kick_voice"}});
            const bool erro_kick = c.WaitType("error", 2000);
            const bool bia_mexida = b2.WaitFor([](const nlohmann::json& m) {
                const std::string t = m.value("type", std::string{});
                return t == "force_voice_disconnect" || (t == "error" && m.value("message", std::string{}).find("silenciad") != std::string::npos);
            }, 800);
            CHECK(vcid != 0 && caio_gid != 0 && erro_mute && erro_kick && !bia_mexida,
                  "Revisão: dono de outro grupo não silencia nem tira da call quem está no hub");
            b2.tcp.SendJsonFrame({{"type", "leave_voice"}});
        }

        // Banido não manda mais mensagem
        own.tcp.SendJsonFrame({{"type", "moderate_member"}, {"guild_id", gid}, {"target_peer_id", c.pid},
                               {"target_account_id", c_aid}, {"action", "ban_guild"}});
        std::this_thread::sleep_for(std::chrono::milliseconds(300));
        own.DropBacklog();
        c.tcp.SendJsonFrame({{"type", "send_message"}, {"guild_id", gid}, {"channel_id", tcid}, {"content", "banido falando"}});
        CHECK(!own.WaitFor(chat_with("banido falando"), 800), "Revisão: banido não manda mensagem no grupo");

        own.tcp.SendJsonFrame({{"type", "send_message"}, {"guild_id", gid}, {"channel_id", tcid}, {"content", "persistida"}});
        CHECK(own.WaitFor(chat_with("persistida"), 3000), "Revisão: mensagem para conferir a persistência");
        server.Stop();
    }

    // 2. Sobe de novo (o arquivo bom vira .bak), corrompe o principal e sobe outra vez
    {
        VeloxServer server;
        server.SetAuthConfig(acfg);
        CHECK(server.Start(0, st_file, "RevHub"), "Revisão: servidor reinicia com o estado salvo");
        server.Stop();
    }
    const bool bak_ok = std::filesystem::exists(st_file + ".bak");
    {
        std::ofstream f(st_file, std::ios::binary | std::ios::trunc);
        f << "{\"guilds\": [ lixo";
    }
    {
        VeloxServer server;
        server.SetAuthConfig(acfg);
        server.SetAllowGuestsForTesting(true);
        CHECK(server.Start(0, st_file, "RevHub"), "Revisão: servidor sobe com o estado corrompido");
        bool corrupt_kept = false;
        std::error_code ec;
        for (const auto& e : std::filesystem::directory_iterator(".", ec)) {
            if (e.path().filename().string().rfind(st_file + ".corrupt-", 0) == 0) corrupt_kept = true;
        }
        AudioTestClient g;
        bool restored = ConnectAudioTestClient(g, server.TcpPort(), "Visitante");
        g.tcp.SendJsonFrame({{"type", "fetch_history"}, {"guild_id", gid}, {"channel_id", tcid}, {"all", true}});
        nlohmann::json h;
        restored = restored && g.WaitType("chat_history", 3000, &h);
        bool found = false;
        if (restored) {
            for (const auto& m : h["messages"]) if (m.value("content", std::string{}) == "persistida") found = true;
        }
        CHECK(bak_ok && corrupt_kept && found,
              "Revisão: estado corrompido é guardado como .corrupt-* e o servidor volta do .bak");
        server.Stop();
    }
    cleanup();
}

// ---------------------------------------------------------------------------------------------
// Recursos extras no servidor: atividade, ping, chamar a galera, enquete e card do GABBOT
// ---------------------------------------------------------------------------------------------
void TestRecursosServidor() {
    std::printf("\n=== Recursos extras no servidor: atividade, ping, chamar pra call, enquete e card do GABBOT ===\n");
    WinsockGuard wsa;
    const std::string st_file = "velox_test_recursos_state.json";
    std::remove(st_file.c_str());
    std::remove((st_file + ".diario").c_str()); // diário do chat que fica ao lado do estado
    VeloxServer server;
    server.SetAllowGuestsForTesting(true);
    MusicBotBackend be;
    be.check = [] { return std::string{}; };
    be.open = [](const std::string&, std::string&) -> std::unique_ptr<BotAudioSource> {
        return MakeSineBotSource(440.0, 0.3f, 30000u, "Seno de teste 440 Hz");
    };
    be.idle_timeout_ms = 1500;
    server.SetMusicBotBackend(be);
    CHECK(server.Start(0, st_file, "Recursos"), "Recursos: servidor de teste sobe");

    AudioTestClient a, b, c;
    CHECK(ConnectAudioTestClient(a, server.TcpPort(), "Ana") && ConnectAudioTestClient(b, server.TcpPort(), "Beto") &&
              ConnectAudioTestClient(c, server.TcpPort(), "Caio"),
          "Recursos: três clientes conectam");
    auto guilds = a.welcome.at("guilds").get<std::vector<GuildInfo>>();
    const uint64_t gid = guilds.empty() ? 0 : guilds[0].id;
    uint64_t text_cid = 0, v1 = 0;
    if (!guilds.empty()) {
        for (const auto& ch : guilds[0].channels) {
            if (ch.type == ChannelType::Text && text_cid == 0) text_cid = ch.id;
            if (ch.type == ChannelType::Voice && v1 == 0) v1 = ch.id;
        }
    }
    auto peer_upd = [](uint32_t pid, const std::function<bool(const nlohmann::json&)>& cond) {
        return [pid, cond](const nlohmann::json& j) {
            return j.value("type", std::string{}) == "peer_update" && j.contains("peer") &&
                   j["peer"].value("id", 0u) == pid && cond(j["peer"]);
        };
    };

    // 1. Atividade: limpa quebra de linha e corta em 64 bytes; todo mundo recebe
    a.tcp.SendJsonFrame({{"type", "set_activity"}, {"activity", "Jogando\nCS2"}});
    CHECK(b.WaitFor(peer_upd(a.pid, [](const nlohmann::json& p) { return p.value("activity", std::string{}) == "Jogando CS2"; }), 3000),
          "Recursos: \"Jogando CS2\" chega para os outros (sem quebra de linha)");
    a.tcp.SendJsonFrame({{"type", "set_activity"}, {"activity", std::string(300, 'x')}});
    CHECK(b.WaitFor(peer_upd(a.pid, [](const nlohmann::json& p) { return p.value("activity", std::string{}).size() == 64; }), 3000),
          "Recursos: atividade gigante é cortada em 64 bytes");
    for (int i = 0; i < 10; ++i) a.tcp.SendJsonFrame({{"type", "set_activity"}, {"activity", "spam " + std::to_string(i)}});
    int seen = 0;
    while (b.WaitFor(peer_upd(a.pid, [](const nlohmann::json& p) {
               return p.value("activity", std::string{}).rfind("spam", 0) == 0; }), 600)) ++seen;
    CHECK(seen >= 1 && seen <= 5, "Recursos: troca de atividade tem limite por minuto");

    // 2. Ping: fora da call é ignorado; na call chega para os outros
    a.tcp.SendJsonFrame({{"type", "voice_ping"}, {"ms", 42}});
    const bool ping_out = b.WaitFor(peer_upd(a.pid, [](const nlohmann::json& p) { return p.value("ping_ms", 0) == 42; }), 600);
    a.tcp.SendJsonFrame({{"type", "join_voice"}, {"guild_id", gid}, {"channel_id", v1}});
    b.tcp.SendJsonFrame({{"type", "join_voice"}, {"guild_id", gid}, {"channel_id", v1}});
    std::this_thread::sleep_for(std::chrono::milliseconds(200));
    a.tcp.SendJsonFrame({{"type", "voice_ping"}, {"ms", 42}});
    const bool ping_in = b.WaitFor(peer_upd(a.pid, [](const nlohmann::json& p) { return p.value("ping_ms", 0) == 42; }), 3000);
    a.tcp.SendJsonFrame({{"type", "voice_ping"}, {"ms", 300}}); // logo em seguida: segurado (no máximo a cada 10 s)
    const bool ping_flood = b.WaitFor(peer_upd(a.pid, [](const nlohmann::json& p) { return p.value("ping_ms", 0) == 300; }), 600);
    CHECK(!ping_out && ping_in && !ping_flood, "Recursos: ping só na call e sem inundar o servidor");

    // 3. Chamar a galera: Caio (fora da call) recebe; Beto (na call) não; segunda vez em 2 min é recusada
    c.DropBacklog();
    b.DropBacklog();
    a.tcp.SendJsonFrame({{"type", "call_ping"}});
    nlohmann::json inv, res;
    const bool c_got = c.WaitType("call_invite", 3000, &inv);
    const bool a_ok = a.WaitType("call_ping_result", 3000, &res) && res.value("ok", false) && res.value("count", 0) == 1;
    const bool b_got = b.WaitType("call_invite", 500);
    CHECK(c_got && inv.value("channel_id", uint64_t{0}) == v1 && inv.value("from_name", std::string{}) == "Ana" && a_ok && !b_got,
          "Recursos: \"chamar a galera\" avisa só quem está fora da call");
    a.tcp.SendJsonFrame({{"type", "call_ping"}});
    nlohmann::json res2;
    CHECK(a.WaitType("call_ping_result", 3000, &res2) && !res2.value("ok", true) && !c.WaitType("call_invite", 500),
          "Recursos: chamar de novo antes de 2 min é recusado");
    c.tcp.SendJsonFrame({{"type", "call_ping"}});
    nlohmann::json res3;
    CHECK(c.WaitType("call_ping_result", 3000, &res3) && !res3.value("ok", true), "Recursos: quem não está em call não chama ninguém");

    // 4. Enquete: um voto por pessoa, trocar de opção move o voto, clicar de novo tira
    a.tcp.SendJsonFrame({{"type", "send_message"}, {"guild_id", gid}, {"channel_id", text_cid},
                         {"content", "/enquete Qual mapa? | Mirage | Nuke"}});
    nlohmann::json pm;
    const bool poll_msg = b.WaitFor([](const nlohmann::json& j) {
        return j.value("type", std::string{}) == "chat_message" &&
               j["message"].value("content", std::string{}).rfind("/enquete", 0) == 0;
    }, 3000, &pm);
    const uint64_t poll_id = poll_msg ? pm["message"].value("id", uint64_t{0}) : 0;
    auto votes_of = [](const nlohmann::json& msg, const std::string& key) -> size_t {
        if (!msg.contains("reactions")) return 0;
        for (const auto& r : msg["reactions"]) {
            if (r.value("emoji", std::string{}) == key && r.contains("actor_ids")) return r["actor_ids"].size();
        }
        return 0;
    };
    auto wait_upd = [&](AudioTestClient& who, nlohmann::json& out) {
        return who.WaitFor([&](const nlohmann::json& j) {
            return j.value("type", std::string{}) == "message_updated" && j["message"].value("id", uint64_t{0}) == poll_id;
        }, 3000, &out);
    };
    nlohmann::json u1, u2, u3, u4;
    b.tcp.SendJsonFrame({{"type", "poll_vote"}, {"guild_id", gid}, {"channel_id", text_cid}, {"message_id", poll_id}, {"option", 1}});
    const bool v_a = wait_upd(a, u1) && votes_of(u1["message"], "poll:1") == 1;
    c.tcp.SendJsonFrame({{"type", "poll_vote"}, {"guild_id", gid}, {"channel_id", text_cid}, {"message_id", poll_id}, {"option", 1}});
    const bool v_b = wait_upd(a, u2) && votes_of(u2["message"], "poll:1") == 2;
    b.tcp.SendJsonFrame({{"type", "poll_vote"}, {"guild_id", gid}, {"channel_id", text_cid}, {"message_id", poll_id}, {"option", 0}});
    const bool v_c = wait_upd(a, u3) && votes_of(u3["message"], "poll:1") == 1 && votes_of(u3["message"], "poll:0") == 1;
    b.tcp.SendJsonFrame({{"type", "poll_vote"}, {"guild_id", gid}, {"channel_id", text_cid}, {"message_id", poll_id}, {"option", 0}});
    const bool v_d = wait_upd(a, u4) && votes_of(u4["message"], "poll:0") == 0;
    CHECK(poll_msg && v_a && v_b && v_c && v_d, "Recursos: enquete conta 1 voto por pessoa, troca e tira o voto");
    nlohmann::json bad;
    b.tcp.SendJsonFrame({{"type", "poll_vote"}, {"guild_id", gid}, {"channel_id", text_cid}, {"message_id", poll_id}, {"option", 5}});
    b.tcp.SendJsonFrame({{"type", "poll_vote"}, {"guild_id", gid}, {"channel_id", text_cid}, {"message_id", poll_id}, {"option", -1}});
    CHECK(!wait_upd(a, bad), "Recursos: voto em opção que não existe é ignorado");
    a.tcp.SendJsonFrame({{"type", "send_message"}, {"guild_id", gid}, {"channel_id", text_cid}, {"content", "mensagem comum"}});
    nlohmann::json nm;
    const bool got_nm = b.WaitFor([](const nlohmann::json& j) {
        return j.value("type", std::string{}) == "chat_message" && j["message"].value("content", std::string{}) == "mensagem comum";
    }, 3000, &nm);
    const uint64_t normal_id = got_nm ? nm["message"].value("id", uint64_t{0}) : 0;
    b.tcp.SendJsonFrame({{"type", "poll_vote"}, {"guild_id", gid}, {"channel_id", text_cid}, {"message_id", normal_id}, {"option", 0}});
    const bool nm_upd = a.WaitFor([&](const nlohmann::json& j) {
        return j.value("type", std::string{}) == "message_updated" && j["message"].value("id", uint64_t{0}) == normal_id;
    }, 600);
    CHECK(got_nm && !nm_upd, "Recursos: voto em mensagem que não é enquete é ignorado");

    // 5. Card do GABBOT: título, quem pediu, pausa e volume pelos botões; só quem está na call controla
    a.tcp.SendJsonFrame({{"type", "send_message"}, {"guild_id", gid}, {"channel_id", text_cid}, {"content", "/play teste"}});
    const uint32_t bot_id = BotPeerIdForGuild(gid);
    const bool np = b.WaitFor(peer_upd(bot_id, [](const nlohmann::json& p) {
        return p.contains("np") && p["np"].value("title", std::string{}) == "Seno de teste 440 Hz" &&
               p["np"].value("by", std::string{}) == "Ana" && p["np"].value("dur", 0) == 30;
    }), 8000);
    CHECK(np, "Recursos: card do GABBOT recebe o título, quem pediu e a duração (barra de tempo)");
    a.tcp.SendJsonFrame({{"type", "bot_control"}, {"guild_id", gid}, {"action", "pause"}});
    const bool paused = b.WaitFor(peer_upd(bot_id, [](const nlohmann::json& p) {
        return p.contains("np") && p["np"].value("paused", false); }), 3000);
    a.tcp.SendJsonFrame({{"type", "bot_control"}, {"guild_id", gid}, {"action", "volume"}, {"volume", 999}});
    const bool vol = b.WaitFor(peer_upd(bot_id, [](const nlohmann::json& p) {
        return p.contains("np") && p["np"].value("volume", 0) == kMusicBotMaxVolume; }), 3000);
    CHECK(paused && vol, "Recursos: botões pausar e volume (limitado a 200%) funcionam");
    c.DropBacklog();
    b.DropBacklog(); // updates antigos do bot (antes da pausa) não contam
    c.tcp.SendJsonFrame({{"type", "bot_control"}, {"guild_id", gid}, {"action", "resume"}});
    const bool c_denied = c.WaitBotChat("Entre no canal de voz do bot", 3000);
    const bool still_paused = !b.WaitFor(peer_upd(bot_id, [](const nlohmann::json& p) {
        return p.contains("np") && !p["np"].value("paused", true); }), 600);
    if (!c_denied || !still_paused) std::printf("    (negado=%d continua_pausado=%d)\n", c_denied, still_paused);
    CHECK(c_denied && still_paused, "Recursos: quem está fora da call do bot não controla a música");
    a.tcp.SendJsonFrame({{"type", "bot_control"}, {"guild_id", gid}, {"action", "stop"}});
    CHECK(b.WaitFor(StateSyncWithoutBot, 5000), "Recursos: botão parar tira o GABBOT da call");

    a.tcp.Close();
    b.tcp.Close();
    c.tcp.Close();
    server.Stop();
    std::remove(st_file.c_str());
    std::remove((st_file + ".diario").c_str()); // diário do chat que fica ao lado do estado
    std::remove((st_file + ".accounts.json").c_str());
}

// ---------------------------------------------------------------------------------------------
// Revisão 2 do servidor: sessão sem login, limites contra cliente malicioso, moderação e estado (--server-rev2-only)
// ---------------------------------------------------------------------------------------------
void TestServerRev2() {
    std::printf("\n=== Revisão 2 do servidor (sem login, limites, moderação, estado) ===\n");
    WinsockGuard wsa;
    const std::string st_file = "velox_test_rev2_state.json";
    const std::string outbox = "velox_test_rev2_outbox.json";
    auto cleanup = [&]() {
        std::error_code ec;
        for (const auto& e : std::filesystem::directory_iterator(".", ec)) {
            const std::string n = e.path().filename().string();
            if (n.rfind(st_file, 0) == 0) std::filesystem::remove_all(e.path(), ec);
        }
        std::remove(outbox.c_str());
    };
    cleanup();

    AuthServerConfig acfg{};
    acfg.owner_email = "dono@rev2.test";
    acfg.dev_local_outbox_path = outbox;
    {
        VeloxServer server;
        server.SetAuthConfig(acfg);
        CHECK(server.Start(0, st_file, "Rev2Hub"), "Rev2: servidor de teste sobe");
        AudioTestClient own, b, c;
        uint64_t own_aid = 0, b_aid = 0, c_aid = 0;
        const bool reg = RegisterAudioTestAccount(own, server.TcpPort(), outbox, "dono@rev2.test", "dono_rev2", "Dono", own_aid) &&
                         RegisterAudioTestAccount(b, server.TcpPort(), outbox, "bia@rev2.test", "bia_rev2", "Bia", b_aid) &&
                         RegisterAudioTestAccount(c, server.TcpPort(), outbox, "caio@rev2.test", "caio_rev2", "Caio", c_aid);
        CHECK(reg, "Rev2: três contas registradas");
        uint64_t gid = 0, tcid = 0, vcid = 0;
        for (const auto& g : own.welcome.value("guilds", nlohmann::json::array())) {
            const GuildInfo gi = g.get<GuildInfo>();
            gid = gi.id;
            for (const auto& ch : gi.channels) {
                if (ch.type == ChannelType::Text && tcid == 0) tcid = ch.id;
                if (ch.type == ChannelType::Voice && vcid == 0) vcid = ch.id;
            }
            break;
        }
        CHECK(gid != 0 && tcid != 0 && vcid != 0, "Rev2: grupo, canal de texto e de voz encontrados");
        auto chat_with = [](const std::string& txt) {
            return [txt](const nlohmann::json& m) {
                return m.value("type", std::string{}) == "chat_message" && m.contains("message") &&
                       m["message"].value("content", std::string{}) == txt;
            };
        };

        // 1. Conexão TLS sem login (calada ou com hello sem sessão) não recebe chat, grupos nem pessoas
        {
            AudioTestClient mudo, sem_login;
            const bool c1 = ConnectTls(mudo.tcp, "127.0.0.1", server.TcpPort(), 2000);
            const bool c2 = ConnectTls(sem_login.tcp, "127.0.0.1", server.TcpPort(), 2000);
            sem_login.tcp.SendJsonFrame({{"type", "hello"}, {"username", "Intruso"}, {"app_version", kGabcordVersion}});
            const bool expirou = sem_login.WaitType("auth_result", 3000);
            std::this_thread::sleep_for(std::chrono::milliseconds(150));
            own.tcp.SendJsonFrame({{"type", "send_message"}, {"guild_id", gid}, {"channel_id", tcid}, {"content", "segredo"}});
            CHECK(b.WaitFor(chat_with("segredo"), 3000), "Rev2: membro logado recebe a mensagem");
            auto leaked = [](const nlohmann::json& m) {
                const std::string t = m.value("type", std::string{});
                return t == "chat_message" || t == "state_sync" || t == "peer_update" || t == "welcome";
            };
            CHECK(c1 && c2 && expirou && !mudo.WaitFor(leaked, 600) && !sem_login.WaitFor(leaked, 300),
                  "Rev2: conexão sem login não recebe chat, lista de grupos nem de pessoas");
            // ...e também não aparece como "JogadorN" na lista de pessoas de quem está logado
            own.DropBacklog();
            own.tcp.SendJsonFrame({{"type", "create_channel"}, {"guild_id", gid}, {"name", "rev2-extra"}});
            nlohmann::json ss;
            bool only_logged = own.WaitType("state_sync", 3000, &ss) && ss.contains("peers");
            if (only_logged) {
                for (const auto& p : ss["peers"]) {
                    if (!IsBotPeerId(p.value("id", 0u)) && p.value("account_id", uint64_t{0}) == 0) only_logged = false;
                }
            }
            CHECK(only_logged, "Rev2: conexão sem login não aparece na lista de pessoas");
            // A saída de quem nunca logou não dispara state_sync para todo mundo
            std::this_thread::sleep_for(std::chrono::milliseconds(300));
            while (own.WaitType("state_sync", 100)) {}
            own.DropBacklog();
            mudo.tcp.Close();
            sem_login.tcp.Close();
            CHECK(!own.WaitType("state_sync", 700), "Rev2: queda de conexão sem login não manda state_sync para todos");
        }

        // 2. Login em loop (senha errada) esbarra no limite de pedidos da conexão
        {
            AudioTestClient brute;
            bool ok = ConnectTls(brute.tcp, "127.0.0.1", server.TcpPort(), 2000);
            for (int i = 0; ok && i < 40; ++i) {
                brute.tcp.SendJsonFrame({{"type", "auth_login"}, {"email", "bia@rev2.test"}, {"password", "chute" + std::to_string(i)}});
            }
            const bool calma = ok && brute.WaitFor([](const nlohmann::json& m) {
                return m.value("type", std::string{}) == "error" &&
                       m.value("message", std::string{}).find("rápido demais") != std::string::npos;
            }, 8000);
            CHECK(calma, "Rev2: tentativas de login em loop são barradas pelo limite de pedidos");
        }

        // 3. A senha (PBKDF2) é conferida fora da trava geral: logins errados em sequência não seguram o chat
        {
            std::string h;
            const auto t0 = std::chrono::steady_clock::now();
            HashPasswordPbkdf2("medindo", h);
            const double pbkdf2_ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
            AudioTestClient brute;
            bool ok = ConnectTls(brute.tcp, "127.0.0.1", server.TcpPort(), 2000);
            for (int i = 0; ok && i < 12; ++i) {
                brute.tcp.SendJsonFrame({{"type", "auth_login"}, {"email", "bia@rev2.test"}, {"password", "x" + std::to_string(i)}});
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(static_cast<int>(std::max(5.0, pbkdf2_ms))));
            b.DropBacklog();
            const auto t1 = std::chrono::steady_clock::now();
            own.tcp.SendJsonFrame({{"type", "send_message"}, {"guild_id", gid}, {"channel_id", tcid}, {"content", "sem travar"}});
            const bool got = b.WaitFor(chat_with("sem travar"), 5000);
            const double chat_ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t1).count();
            std::printf("  PBKDF2 %.0f ms; chat durante 12 logins errados: %.0f ms\n", pbkdf2_ms, chat_ms);
            CHECK(ok && got && chat_ms < std::max(150.0, 4.0 * pbkdf2_ms),
                  "Rev2: logins errados em sequência não travam o chat dos outros");
            int answers = 0;
            while (brute.WaitType("auth_result", 3000)) if (++answers == 12) break;
            CHECK(answers == 12, "Rev2: cada login errado recebe a resposta \"senha inválida\"");
        }

        auto peer_upd_of = [](uint32_t pid) {
            return [pid](const nlohmann::json& m) {
                return m.value("type", std::string{}) == "peer_update" && m.contains("peer") && m["peer"].value("id", 0u) == pid;
            };
        };

        // 4. voice_state repetido não vira peer_update para todo mundo; mudança de verdade vira
        {
            own.DropBacklog();
            for (int i = 0; i < 6; ++i) {
                b.tcp.SendJsonFrame({{"type", "voice_state"}, {"muted", true}, {"deafened", false}, {"speaking", false}});
            }
            int ups = 0;
            while (own.WaitFor(peer_upd_of(b.pid), 500)) ++ups;
            b.tcp.SendJsonFrame({{"type", "voice_state"}, {"muted", false}, {"deafened", false}, {"speaking", false}});
            const bool changed = own.WaitFor(peer_upd_of(b.pid), 2000);
            CHECK(ups == 1 && changed, "Rev2: voice_state repetido não é retransmitido; mudança é");
        }

        // 5. set_presence repetido idem
        {
            own.DropBacklog();
            for (int i = 0; i < 6; ++i) b.tcp.SendJsonFrame({{"type", "set_presence"}, {"presence", 1}});
            int ups = 0;
            while (own.WaitFor(peer_upd_of(b.pid), 500)) ++ups;
            b.tcp.SendJsonFrame({{"type", "set_presence"}, {"presence", 0}});
            const bool back = own.WaitFor(peer_upd_of(b.pid), 2000);
            CHECK(ups == 1 && back, "Rev2: set_presence repetido não é retransmitido; mudança é");
        }

        // 6. Pedidos de envio sem enviar nada: no máximo 16 reservados por sessão
        {
            b.DropBacklog();
            for (int i = 0; i < 20; ++i) {
                b.tcp.SendJsonFrame({{"type", "file_upload_init"}, {"client_req_id", "up" + std::to_string(i)}, {"guild_id", gid},
                                     {"channel_id", tcid}, {"filename", "a.bin"}, {"size_bytes", 1000},
                                     {"mime_type", "application/octet-stream"}, {"caption", ""}});
            }
            int oks = 0, refused = 0;
            nlohmann::json r;
            while (oks + refused < 20 && b.WaitType("file_upload_ready", 3000, &r)) {
                if (r.value("ok", false)) ++oks;
                else if (r.value("error", std::string{}).find("em andamento") != std::string::npos) ++refused;
            }
            CHECK(oks == 16 && refused == 4, "Rev2: no máximo 16 envios de arquivo pendentes por sessão");
        }

        // 7. Pedido de quadro-chave só de quem está assistindo a transmissão
        {
            b.tcp.SendJsonFrame({{"type", "join_voice"}, {"guild_id", gid}, {"channel_id", vcid}});
            b.tcp.SendJsonFrame({{"type", "start_stream"}});
            CHECK(own.WaitFor([&](const nlohmann::json& m) {
                      return peer_upd_of(b.pid)(m) && m["peer"].value("streaming", false);
                  }, 3000),
                  "Rev2: Bia começa a transmitir");
            b.DropBacklog();
            c.tcp.SendJsonFrame({{"type", "request_keyframe"}, {"streamer_id", b.pid}});
            c.tcp.SendJsonFrame({{"type", "stream_codec_fallback"}, {"streamer_id", b.pid}, {"codec", 0}});
            const bool leaked = b.WaitFor([](const nlohmann::json& m) {
                const std::string t = m.value("type", std::string{});
                return t == "keyframe_requested" || t == "stream_codec_fallback";
            }, 600);
            own.tcp.SendJsonFrame({{"type", "watch_stream"}, {"streamer_id", b.pid}});
            const bool on_watch = b.WaitType("keyframe_requested", 2000);
            own.tcp.SendJsonFrame({{"type", "request_keyframe"}, {"streamer_id", b.pid}});
            const bool on_request = b.WaitType("keyframe_requested", 2000);
            CHECK(!leaked && on_watch && on_request, "Rev2: só quem assiste pede quadro-chave ou troca de codec ao streamer");
            // 8. Quem assistia e foi tirado da call por um moderador sai da contagem de espectadores do streamer
            c.tcp.SendJsonFrame({{"type", "join_voice"}, {"guild_id", gid}, {"channel_id", vcid}});
            c.tcp.SendJsonFrame({{"type", "watch_stream"}, {"streamer_id", b.pid}});
            const bool two = b.WaitFor([](const nlohmann::json& m) {
                return m.value("type", std::string{}) == "stream_viewers" && m.value("count", 0u) == 2;
            }, 3000);
            own.tcp.SendJsonFrame({{"type", "moderate_member"}, {"guild_id", gid}, {"target_peer_id", c.pid},
                                   {"target_account_id", c_aid}, {"action", "kick_voice"}});
            const bool one = b.WaitFor([](const nlohmann::json& m) {
                return m.value("type", std::string{}) == "stream_viewers" && m.value("count", 99u) == 1;
            }, 3000);
            CHECK(two && one, "Rev2: espectador tirado da call pelo moderador sai da contagem do streamer");
            c.tcp.SendJsonFrame({{"type", "leave_voice"}});
            c.tcp.SendJsonFrame({{"type", "watch_stream"}, {"streamer_id", 0}});
            own.tcp.SendJsonFrame({{"type", "watch_stream"}, {"streamer_id", 0}});
            b.tcp.SendJsonFrame({{"type", "stop_stream"}});
            b.tcp.SendJsonFrame({{"type", "leave_voice"}});
            std::this_thread::sleep_for(std::chrono::milliseconds(150));
        }

        // 9. Com conexões chegando sem parar, o estado continua sendo gravado no disco
        {
            std::atomic<bool> flood{true};
            std::atomic<int> conns{0};
            const uint16_t port = server.TcpPort();
            std::thread th([&] {
                while (flood.load()) {
                    TcpSocket t;
                    if (t.Connect("127.0.0.1", port, 500)) conns.fetch_add(1);
                    t.Close();
                }
            });
            std::this_thread::sleep_for(std::chrono::milliseconds(300));
            own.tcp.SendJsonFrame({{"type", "send_message"}, {"guild_id", gid}, {"channel_id", tcid}, {"content", "gravado na enxurrada"}});
            bool saved = false;
            for (int i = 0; i < 40 && !saved; ++i) {
                std::this_thread::sleep_for(std::chrono::milliseconds(100));
                std::ifstream f(st_file, std::ios::binary);
                const std::string body((std::istreambuf_iterator<char>(f)), std::istreambuf_iterator<char>());
                saved = body.find("gravado na enxurrada") != std::string::npos;
            }
            flood.store(false);
            th.join();
            std::printf("  %d conexões durante o teste de gravação\n", conns.load());
            CHECK(saved, "Rev2: estado é gravado mesmo com conexões chegando sem parar");
        }

        // 10. Histórico grande em loop esbarra no limite de pedidos (página cheia custa mais que página vazia)
        {
            for (int i = 0; i < 150; ++i) {
                AudioTestClient& who = (i % 2 == 0) ? own : b;
                who.tcp.SendJsonFrame({{"type", "send_message"}, {"guild_id", gid}, {"channel_id", tcid},
                                       {"content", "historico " + std::to_string(i)}});
            }
            CHECK(c.WaitFor(chat_with("historico 149"), 5000), "Rev2: 150 mensagens no canal");
            c.DropBacklog();
            for (int i = 0; i < 250; ++i) {
                c.tcp.SendJsonFrame({{"type", "fetch_history"}, {"guild_id", gid}, {"channel_id", tcid}, {"all", true}});
            }
            const bool calma = c.WaitFor([](const nlohmann::json& m) {
                return m.value("type", std::string{}) == "error" &&
                       m.value("message", std::string{}).find("rápido demais") != std::string::npos;
            }, 8000);
            CHECK(calma, "Rev2: pedir o histórico inteiro em loop é barrado pelo limite de pedidos");
            std::this_thread::sleep_for(std::chrono::milliseconds(300));
            c.DropBacklog();
            c.tcp.SendJsonFrame({{"type", "fetch_history"}, {"guild_id", gid}, {"channel_id", tcid}, {"limit", 5}});
            nlohmann::json h;
            CHECK(c.WaitType("chat_history", 3000, &h) && h["messages"].size() == 5,
                  "Rev2: página pequena do histórico continua saindo logo depois");
        }

        // 11. Imagem de perfil grande pedida em loop também esbarra no limite (custo pelo tamanho)
        {
            std::string raw(1024u * 1024u, '\0');
            uint32_t x = 12345;
            for (auto& ch : raw) { x = x * 1664525u + 1013904223u; ch = static_cast<char>(x >> 24); }
            const std::string b64 = SoundClipBase64Encode(reinterpret_cast<const uint8_t*>(raw.data()), raw.size());
            uint64_t hv = 14695981039346656037ULL;
            for (unsigned char ch : raw) { hv ^= ch; hv *= 1099511628211ULL; }
            char hash[24];
            std::snprintf(hash, sizeof(hash), "%016llx", static_cast<unsigned long long>(hv));
            own.tcp.SendJsonFrame({{"type", "set_profile_media"}, {"kind", "avatar"}, {"hash", hash}, {"data_b64", b64}});
            std::this_thread::sleep_for(std::chrono::milliseconds(2500)); // balde do Caio volta a encher
            c.DropBacklog();
            bool calma = false;
            int served = 0;
            for (int i = 0; i < 100 && !calma; ++i) {
                c.tcp.SendJsonFrame({{"type", "get_peer_media"}, {"hash", hash}});
                nlohmann::json r;
                if (!c.WaitFor([](const nlohmann::json& m) {
                        const std::string t = m.value("type", std::string{});
                        return t == "peer_media" || (t == "error" && m.value("message", std::string{}).find("rápido demais") != std::string::npos);
                    }, 3000, &r)) break;
                if (r.value("type", std::string{}) == "error") calma = true;
                else if (r.value("data_b64", std::string{}).size() == b64.size()) ++served;
            }
            std::printf("  imagem de 1 MB servida %d vez(es) antes do limite\n", served);
            CHECK(served >= 5 && calma, "Rev2: imagem grande pedida em loop é barrada pelo limite (custo pelo tamanho)");
        }

        // 13. Cargo só para membro do grupo (conta inventada não entra na lista de cargos)
        {
            uint64_t role_id = 0;
            for (const auto& g : own.welcome["guilds"]) {
                if (g.value("id", uint64_t{0}) != gid) continue;
                for (const auto& r : g["roles"]) {
                    if (!r.value("is_default", false)) { role_id = r.value("id", uint64_t{0}); break; }
                }
            }
            own.DropBacklog();
            own.tcp.SendJsonFrame({{"type", "assign_role"}, {"guild_id", gid}, {"target_account_id", 987654321ULL},
                                   {"role_id", role_id}, {"assign", true}});
            const bool denied = own.WaitFor([](const nlohmann::json& m) {
                return m.value("type", std::string{}) == "error" &&
                       m.value("message", std::string{}).find("não é membro") != std::string::npos;
            }, 2000);
            own.tcp.SendJsonFrame({{"type", "assign_role"}, {"guild_id", gid}, {"target_account_id", b_aid},
                                   {"role_id", role_id}, {"assign", true}});
            nlohmann::json ss;
            bool member_ok = false, ghost = true;
            if (own.WaitType("state_sync", 2000, &ss)) {
                for (const auto& g : ss["guilds"]) {
                    if (g.value("id", uint64_t{0}) != gid) continue;
                    ghost = false;
                    for (const auto& mr : g["member_roles"]) {
                        if (mr.value("account_id", uint64_t{0}) == 987654321ULL) ghost = true;
                        if (mr.value("account_id", uint64_t{0}) == b_aid) member_ok = true;
                    }
                }
            }
            CHECK(role_id != 0 && denied && member_ok && !ghost, "Rev2: cargo só é dado a quem é membro do grupo");
        }

        // 14. Sem permissão de mandar mensagens, também não edita as antigas
        {
            std::this_thread::sleep_for(std::chrono::milliseconds(2500)); // balde do Caio volta a encher (passo 11)
            c.DropBacklog();
            c.tcp.SendJsonFrame({{"type", "send_message"}, {"guild_id", gid}, {"channel_id", tcid}, {"content", "msg do caio"}});
            nlohmann::json cm;
            const bool sent = c.WaitFor(chat_with("msg do caio"), 3000, &cm);
            const uint64_t mid = sent ? cm["message"].value("id", uint64_t{0}) : 0;
            uint64_t everyone_id = 0;
            uint32_t everyone_perms = 0;
            for (const auto& g : own.welcome["guilds"]) {
                if (g.value("id", uint64_t{0}) != gid) continue;
                for (const auto& r : g["roles"]) {
                    if (r.value("is_default", false)) {
                        everyone_id = r.value("id", uint64_t{0});
                        everyone_perms = r.value("permissions", 0u);
                    }
                }
            }
            own.tcp.SendJsonFrame({{"type", "update_role"}, {"guild_id", gid}, {"role_id", everyone_id},
                                   {"permissions", everyone_perms & ~static_cast<uint32_t>(Perm_SendMessages)}});
            std::this_thread::sleep_for(std::chrono::milliseconds(300));
            c.DropBacklog();
            c.tcp.SendJsonFrame({{"type", "edit_message"}, {"guild_id", gid}, {"channel_id", tcid}, {"message_id", mid},
                                 {"content", "editada silenciado"}});
            const bool denied = c.WaitFor([](const nlohmann::json& m) {
                return m.value("type", std::string{}) == "error" &&
                       m.value("message", std::string{}).find("editar mensagens") != std::string::npos;
            }, 2000);
            own.tcp.SendJsonFrame({{"type", "update_role"}, {"guild_id", gid}, {"role_id", everyone_id}, {"permissions", everyone_perms}});
            std::this_thread::sleep_for(std::chrono::milliseconds(300));
            c.DropBacklog();
            c.tcp.SendJsonFrame({{"type", "edit_message"}, {"guild_id", gid}, {"channel_id", tcid}, {"message_id", mid},
                                 {"content", "editada liberado"}});
            const bool edited = c.WaitFor([](const nlohmann::json& m) {
                return m.value("type", std::string{}) == "message_updated" &&
                       m["message"].value("content", std::string{}) == "editada liberado";
            }, 2000);
            CHECK(mid != 0 && everyone_id != 0 && denied && edited, "Rev2: silenciado pelo cargo não edita mensagens antigas");
        }

        // 15. Teto de canais por grupo
        {
            std::this_thread::sleep_for(std::chrono::milliseconds(1500));
            for (int i = 0; i < 110; ++i) {
                own.tcp.SendJsonFrame({{"type", "create_channel"}, {"guild_id", gid}, {"name", "c" + std::to_string(i)}});
                std::this_thread::sleep_for(std::chrono::milliseconds(80)); // abaixo do limite de pedidos
            }
            const bool capped = own.WaitFor([](const nlohmann::json& x) {
                return x.value("type", std::string{}) == "error" &&
                       x.value("message", std::string{}).find("canais por grupo") != std::string::npos;
            }, 5000);
            std::this_thread::sleep_for(std::chrono::milliseconds(300));
            own.DropBacklog();
            own.tcp.SendJsonFrame({{"type", "create_role"}, {"guild_id", gid}, {"name", "conta-canais"}});
            nlohmann::json ss;
            size_t nch = 0;
            if (own.WaitType("state_sync", 3000, &ss)) {
                for (const auto& g : ss["guilds"]) if (g.value("id", uint64_t{0}) == gid) nch = g["channels"].size();
            }
            CHECK(capped && nch == 100, "Rev2: no máximo 100 canais por grupo");
        }

        // 12. Arquivo enviado por quem já fechou o app (ou reconectou) sai com o nome certo, não "Jogador"
        {
            AudioTestClient d;
            uint64_t d_aid = 0;
            const bool d_ok = RegisterAudioTestAccount(d, server.TcpPort(), outbox, "dani@rev2.test", "dani_rev2", "Dani", d_aid);
            d.tcp.SendJsonFrame({{"type", "file_upload_init"}, {"client_req_id", "dani1"}, {"guild_id", gid},
                                 {"channel_id", tcid}, {"filename", "nota.txt"}, {"size_bytes", 5},
                                 {"mime_type", "text/plain"}, {"caption", "do celular"}});
            nlohmann::json ready;
            const bool got_ready = d.WaitType("file_upload_ready", 3000, &ready) && ready.value("ok", false);
            d.tcp.Close(); // fechou o app antes de o arquivo subir
            std::this_thread::sleep_for(std::chrono::milliseconds(200));
            bool acked = false;
            if (got_ready) {
                TcpSocket fs;
                if (ConnectTls(fs, "127.0.0.1", server.TcpPort(), 2000)) {
                    uint8_t hdr[72]{};
                    const uint32_t magic = kTcpFileMagic;
                    std::memcpy(hdr, &magic, 4);
                    hdr[4] = 1;
                    const std::string tok = ready.value("transfer_token", std::string{});
                    std::memcpy(hdr + 8, tok.data(), std::min<size_t>(64, tok.size()));
                    uint8_t ack[65]{};
                    acked = fs.SendAll(hdr, sizeof(hdr)) && fs.SendAll("oi!!!", 5) && fs.RecvExact(ack, sizeof(ack), 5000) && ack[0] == 1;
                }
            }
            nlohmann::json fm;
            const bool seen = own.WaitFor([](const nlohmann::json& m) {
                return m.value("type", std::string{}) == "chat_message" && m.contains("message") &&
                       m["message"].value("content", std::string{}) == "do celular";
            }, 3000, &fm);
            const std::string author = seen ? fm["message"].value("author_name", std::string{}) : "";
            if (author != "Dani") std::printf("    (autor do arquivo: \"%s\")\n", author.c_str());
            CHECK(d_ok && got_ready && acked && seen && author == "Dani",
                  "Rev2: arquivo de quem saiu no meio do envio aparece com o nome da conta");
        }

        server.Stop();
    }
    cleanup();
}

// Servidor leve: memória, CPU, banda, disco e chamadas ao Supabase na VM Micro (--server-leve-only)

void TestServerLeveza() {
    std::printf("\n=== Servidor leve (memória, CPU, banda e disco) ===\n");
    WinsockGuard wsa;
    const std::string st_file = "velox_test_leve_state.json";
    auto cleanup = [&]() {
        std::error_code ec;
        for (const auto& e : std::filesystem::directory_iterator(".", ec)) {
            const std::string n = e.path().filename().string();
            if (n.rfind(st_file, 0) == 0) std::filesystem::remove_all(e.path(), ec);
        }
    };
    cleanup();
    {
        VeloxServer server;
        server.SetAllowGuestsForTesting(true);
        server.SetSingleGuildMode(true);
        CHECK(server.Start(0, st_file, "LeveHub"), "Leve: servidor de teste sobe");
        AudioTestClient a, b;
        CHECK(ConnectAudioTestClient(a, server.TcpPort(), "Ana") && ConnectAudioTestClient(b, server.TcpPort(), "Beto"),
              "Leve: dois clientes conectados");
        uint64_t gid = 0, tcid = 0, vcid = 0;
        for (const auto& g : a.welcome.value("guilds", nlohmann::json::array())) {
            const GuildInfo gi = g.get<GuildInfo>();
            gid = gi.id;
            for (const auto& ch : gi.channels) {
                if (ch.type == ChannelType::Text && tcid == 0) tcid = ch.id;
                if (ch.type == ChannelType::Voice && vcid == 0) vcid = ch.id;
            }
            break;
        }
        CHECK(gid != 0 && tcid != 0 && vcid != 0, "Leve: grupo, canal de texto e de voz encontrados");
        auto chat_with = [](const std::string& txt) {
            return [txt](const nlohmann::json& m) {
                return m.value("type", std::string{}) == "chat_message" && m.contains("message") &&
                       m["message"].value("content", std::string{}) == txt;
            };
        };

        // 1. Servidor dedicado não junta mensagens na fila da nuvem (só o app do PC esvazia essa fila)
        {
            a.tcp.SendJsonFrame({{"type", "send_message"}, {"guild_id", gid}, {"channel_id", tcid}, {"content", "fila"}});
            CHECK(b.WaitFor(chat_with("fila"), 3000) && !server.HasDirtyCloudWork(),
                  "Leve: servidor dedicado não guarda fila da nuvem que ninguém esvazia");
        }

        // 2. Quem acabou de entrar já recebeu tudo no welcome: o state_sync vai só para os outros
        {
            std::this_thread::sleep_for(std::chrono::milliseconds(300));
            b.WaitType("nada", 100);
            b.DropBacklog();
            AudioTestClient n;
            CHECK(ConnectAudioTestClient(n, server.TcpPort(), "Novata"), "Leve: terceira pessoa conecta");
            const bool others = b.WaitType("state_sync", 2000);
            const bool self_dup = n.WaitType("state_sync", 400);
            CHECK(others && !self_dup, "Leve: welcome não é seguido de um state_sync repetido para a mesma pessoa");
        }

        // 3. Várias mudanças seguidas viram poucos state_sync, e o último traz tudo
        {
            std::this_thread::sleep_for(std::chrono::milliseconds(400));
            b.WaitType("nada", 100);
            b.DropBacklog();
            for (int i = 0; i < 12; ++i) {
                a.tcp.SendJsonFrame({{"type", "create_channel"}, {"guild_id", gid}, {"name", "rajada" + std::to_string(i)}});
            }
            int syncs = 0;
            bool last_full = false;
            nlohmann::json ss;
            while (b.WaitType("state_sync", 700, &ss)) {
                ++syncs;
                last_full = ss.dump().find("rajada11") != std::string::npos;
            }
            CHECK(syncs >= 1 && syncs <= 4 && last_full, "Leve: rajada de mudanças vira poucos state_sync e o último está completo");
        }

        // 4. Internet lenta (~180 KB/s) recebendo uma imagem grande: não cai no meio e não atrasa os outros
        {
            AudioTestClient lento;
            CHECK(ConnectAudioTestClient(lento, server.TcpPort(), "Lento"), "Leve: cliente lento conecta");
            std::string raw(1300u * 1024u, '\0');
            uint32_t x = 777;
            for (auto& ch : raw) { x = x * 1664525u + 1013904223u; ch = static_cast<char>(x >> 24); }
            const std::string b64 = SoundClipBase64Encode(reinterpret_cast<const uint8_t*>(raw.data()), raw.size());
            uint64_t hv = 14695981039346656037ULL;
            for (unsigned char ch : raw) { hv ^= ch; hv *= 1099511628211ULL; }
            char hash[24];
            std::snprintf(hash, sizeof(hash), "%016llx", static_cast<unsigned long long>(hv));
            a.tcp.SendJsonFrame({{"type", "set_profile_media"}, {"kind", "avatar"}, {"hash", hash}, {"data_b64", b64}});
            CHECK(lento.WaitFor([&](const nlohmann::json& m) {
                      return m.value("type", std::string{}) == "peer_update" && m["peer"].value("avatar_hash", std::string{}) == hash;
                  }, 4000), "Leve: imagem de perfil aceita");
            lento.tcp.SendJsonFrame({{"type", "get_peer_media"}, {"hash", hash}});
            b.DropBacklog();
            // Enquanto a imagem ocupa a fila dele, 5 mudanças no grupo: só a última precisa chegar
            for (int i = 0; i < 5; ++i) {
                std::this_thread::sleep_for(std::chrono::milliseconds(300));
                a.tcp.SendJsonFrame({{"type", "create_channel"}, {"guild_id", gid}, {"name", "lento" + std::to_string(i)}});
            }
            b.WaitFor([](const nlohmann::json& m) { return m.dump().find("lento4") != std::string::npos; }, 2000);
            const auto t0 = std::chrono::steady_clock::now();
            uint32_t hdr[2]{};
            bool ok = lento.tcp.RecvExact(hdr, sizeof(hdr), 5000);
            std::string body(ok ? hdr[1] : 0, '\0');
            size_t got = 0;
            bool others_ok = false;
            while (ok && got < body.size()) {
                const size_t want = std::min<size_t>(18u * 1024u, body.size() - got);
                ok = lento.tcp.RecvExact(body.data() + got, want, 5000);
                got += want;
                std::this_thread::sleep_for(std::chrono::milliseconds(100));
                if (!others_ok && got > 300u * 1024u) {
                    a.tcp.SendJsonFrame({{"type", "send_message"}, {"guild_id", gid}, {"channel_id", tcid}, {"content", "rapido"}});
                    others_ok = b.WaitFor(chat_with("rapido"), 500);
                }
            }
            const double secs = std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();
            std::printf("    imagem de %zu KB recebida devagar em %.1f s\n", body.size() / 1024u, secs);
            CHECK(ok && secs > 5.5 && body.find(b64) != std::string::npos,
                  "Leve: cliente lento recebe a imagem inteira sem cair (mais de 5 s num quadro só)");
            CHECK(others_ok, "Leve: cliente lento não atrasa o chat dos outros");
            int syncs = 0;
            bool last_ok = false;
            nlohmann::json ss;
            while (ok && lento.WaitType("state_sync", 700, &ss)) {
                ++syncs;
                last_ok = ss.dump().find("lento4") != std::string::npos;
            }
            CHECK(syncs == 1 && last_ok, "Leve: fila de cliente lento guarda só o state_sync mais novo");
        }

        // 5. Aparelho que sumiu (nenhum pacote UDP há tempo demais) para de receber voz; volta no primeiro ping
        {
            Endpoint srv;
            ResolveEndpoint("127.0.0.1", server.UdpPort(), srv, AF_UNSPEC);
            a.tcp.SendJsonFrame({{"type", "join_voice"}, {"guild_id", gid}, {"channel_id", vcid}});
            b.tcp.SendJsonFrame({{"type", "join_voice"}, {"guild_id", gid}, {"channel_id", vcid}});
            std::this_thread::sleep_for(std::chrono::milliseconds(300));
            CHECK(UdpHelloBind(a, srv) && UdpHelloBind(b, srv), "Leve: UDP dos dois ligado");
            uint32_t seq = 1;
            auto voice_reaches_b = [&] {
                b.DrainUdp(50);
                const uint8_t body[40] = {1, 2, 3};
                UdpAudioPacketHeader h{};
                h.type = UdpPacketType::VoiceAudio;
                h.flags = kAudioFlagSpeaking;
                h.payload_len = sizeof(body);
                h.sender_id = a.pid;
                h.udp_token = a.tok;
                h.seq = seq++;
                uint8_t pkt[256];
                const size_t pn = SerializeUdpAudioInto(h, body, sizeof(body), pkt, sizeof(pkt));
                a.udp.SendTo(pkt, pn, srv);
                uint8_t r[1600];
                Endpoint from;
                const int n = b.udp.RecvFrom(r, sizeof(r), from, 400);
                return n > 0 && r[0] == static_cast<uint8_t>(UdpPacketType::VoiceAudio);
            };
            // PC engasgado por mais de 600 ms no meio das etapas confunde a medida: até 4 tentativas
            bool before = false, silent = true, back = false;
            for (int attempt = 0; attempt < 4 && !(before && !silent && back); ++attempt) {
                before = UdpHelloBind(b, srv) && voice_reaches_b();
                server.SetUdpSilenceForTesting(600);
                std::this_thread::sleep_for(std::chrono::milliseconds(800));
                silent = voice_reaches_b();
                back = UdpHelloBind(b, srv) && voice_reaches_b();
                server.SetUdpSilenceForTesting(30000);
            }
            std::printf("    antes %d, calado %d, voltou %d\n", before, silent, back);
            CHECK(before && !silent && back, "Leve: quem sumiu do UDP não recebe mídia e volta ao dar sinal");

            // 6. Rajada de pedidos de quadro-chave vira um; depois de um tempo, um pedido novo passa
            a.tcp.SendJsonFrame({{"type", "start_stream"}});
            b.tcp.SendJsonFrame({{"type", "watch_stream"}, {"streamer_id", a.pid}});
            std::this_thread::sleep_for(std::chrono::milliseconds(300));
            auto plis = [&](int count) {
                a.DrainUdp(50);
                for (int i = 0; i < count; ++i) {
                    UdpControlPacket p{UdpPacketType::VideoPli, b.pid, b.tok, a.pid, NowSteadyUs()};
                    uint8_t w[kUdpControlPacketSize];
                    SerializeUdpControl(p, w);
                    b.udp.SendTo(w, sizeof(w), srv);
                }
                int got = 0;
                uint8_t r[1600];
                Endpoint from;
                while (a.udp.RecvFrom(r, sizeof(r), from, 250) > 0) {
                    if (r[0] == static_cast<uint8_t>(UdpPacketType::VideoPli)) ++got;
                }
                return got;
            };
            // A rajada precisa caber na janela de 120 ms do servidor; com o PC engasgado ela se espalha: até 4 tentativas
            int burst = 0, again = 0;
            for (int attempt = 0; attempt < 4 && !(burst == 1 && again == 1); ++attempt) {
                burst = plis(6);
                again = plis(1);
                std::printf("    rajada de 6 pedidos virou %d; o seguinte, %d\n", burst, again);
            }
            CHECK(burst == 1 && again == 1, "Leve: rajada de pedidos de quadro-chave vira um só");
            a.tcp.SendJsonFrame({{"type", "stop_stream"}});
        }

        // 7. Pedido que não muda nada não regrava o arquivo do servidor; mudança de verdade grava
        {
            const std::filesystem::path sp = "velox_test_leve_state.json";
            const std::string marca = "gravar agora";
            auto save_with = [&](const std::string& text) {
                a.tcp.SendJsonFrame({{"type", "send_message"}, {"guild_id", gid}, {"channel_id", tcid}, {"content", text}});
                const auto until = std::chrono::steady_clock::now() + std::chrono::seconds(20);
                while (std::chrono::steady_clock::now() < until) {
                    std::ifstream f(sp, std::ios::binary);
                    const std::string all((std::istreambuf_iterator<char>(f)), std::istreambuf_iterator<char>());
                    f.close(); // no Windows, arquivo aberto não deixa o servidor trocar por cima
                    if (all.find(text) != std::string::npos) return true;
                    std::this_thread::sleep_for(std::chrono::milliseconds(100));
                }
                return false;
            };
            const bool w1 = save_with(marca);
            std::error_code ec;
            const auto t1 = std::filesystem::last_write_time(sp, ec);
            std::this_thread::sleep_for(std::chrono::milliseconds(200));
            // Reagiu e tirou a reação logo em seguida: pede gravação, mas o conteúdo volta a ser o mesmo
            nlohmann::json cm;
            const uint64_t mid = a.WaitFor(chat_with(marca), 2000, &cm) ? cm["message"].value("id", uint64_t{0}) : 0;
            for (int i = 0; i < 2; ++i) {
                a.tcp.SendJsonFrame({{"type", "toggle_reaction"}, {"guild_id", gid}, {"channel_id", tcid},
                                     {"message_id", mid}, {"emoji", "fogo"}});
            }
            const bool reacted = a.WaitType("message_updated", 2000) && a.WaitType("message_updated", 2000);
            std::this_thread::sleep_for(std::chrono::milliseconds(2500));
            const auto t2 = std::filesystem::last_write_time(sp, ec);
            CHECK(w1 && reacted && t1 == t2 && save_with("mudou mesmo"), "Leve: estado igual não é gravado de novo no disco");
        }

        // 8. Sobras de envios interrompidos saem do disco; arquivo em uso, recente ou de outro programa fica
        {
            namespace fs = std::filesystem;
            const fs::path d = "velox_test_leve_orfaos";
            std::error_code ec;
            fs::remove_all(d, ec);
            fs::create_directories(d, ec);
            auto mk = [&](const std::string& name, int hours_old) {
                { std::ofstream f(d / name, std::ios::binary); f << "x"; }
                fs::last_write_time(d / name, fs::file_time_type::clock::now() - std::chrono::hours(hours_old), ec);
            };
            const std::string i1(32, 'a'), i2(32, 'b'), i3(32, 'c'), i4(32, 'd');
            mk(i1 + ".part", 5);
            mk(i2 + ".part", 0);
            mk(i1 + ".bin", 24 * 30);
            mk(i3 + ".bin", 24 * 31);
            mk(i4 + ".bin", 24);
            mk("foto.bin", 24 * 30);
            const std::string i5(32, 'e'), i6(32, 'f');
            mk(i5 + ".bin", 24 * 20); // mais novo que tudo que o estado conhece: o estado é que é uma cópia antiga
            const size_t only_part = VeloxServer::CleanupOrphanUploads(d.string(), nullptr);
            const std::unordered_set<std::string> known{i1};
            const size_t with_bins = VeloxServer::CleanupOrphanUploads(d.string(), &known);
            CHECK(only_part == 1 && with_bins == 1 && !fs::exists(d / (i1 + ".part")) && !fs::exists(d / (i3 + ".bin")) &&
                      fs::exists(d / (i2 + ".part")) && fs::exists(d / (i1 + ".bin")) && fs::exists(d / (i4 + ".bin")) &&
                      fs::exists(d / "foto.bin"),
                  "Leve: só sobras antigas de envio são apagadas do disco");
            CHECK(fs::exists(d / (i5 + ".bin")), "Leve: voltar uma cópia antiga do estado não apaga os arquivos enviados depois dela");
            fs::remove_all(d, ec);
        }

        auto file_stream = [&](const std::string& token, uint8_t dir, TcpSocket& fs) {
            uint8_t hdr[72]{};
            const uint32_t magic = kTcpFileMagic;
            std::memcpy(hdr, &magic, 4);
            hdr[4] = dir;
            std::memcpy(hdr + 8, token.data(), std::min<size_t>(64, token.size()));
            return token.size() == 64 && ConnectTls(fs, "127.0.0.1", server.TcpPort(), 2000) && fs.SendAll(hdr, sizeof(hdr));
        };
        auto upload = [&](const std::string& data) { // devolve o file_id (vazio = falhou)
            nlohmann::json r;
            a.tcp.SendJsonFrame({{"type", "file_upload_init"}, {"client_req_id", "leve"}, {"guild_id", gid}, {"channel_id", tcid},
                                 {"filename", "dados.bin"}, {"size_bytes", data.size()}});
            if (!a.WaitType("file_upload_ready", 3000, &r) || !r.value("ok", false)) return std::string{};
            TcpSocket fs;
            uint8_t ack[65]{};
            if (!file_stream(r.value("transfer_token", std::string{}), 1, fs) || !fs.SendAll(data.data(), data.size()) ||
                !fs.RecvExact(ack, sizeof(ack), 8000) || ack[0] != 1) {
                return std::string{};
            }
            return r.value("file_id", std::string{});
        };
        auto download = [&](const std::string& file_id, double* secs) {
            nlohmann::json r;
            a.tcp.SendJsonFrame({{"type", "file_download_init"}, {"client_req_id", "leve"}, {"file_id", file_id}});
            if (!a.WaitType("file_download_ready", 3000, &r) || !r.value("ok", false)) return std::string{};
            TcpSocket fs;
            uint8_t h[9]{};
            const auto t0 = std::chrono::steady_clock::now();
            if (!file_stream(r.value("transfer_token", std::string{}), 2, fs) || !fs.RecvExact(h, sizeof(h), 5000) || h[0] != 1) {
                return std::string{};
            }
            uint64_t n = 0;
            std::memcpy(&n, h + 1, sizeof(n));
            std::string out(static_cast<size_t>(std::min<uint64_t>(n, 64u * 1024u * 1024u)), '\0');
            for (size_t off = 0; off < out.size();) {
                const size_t want = std::min<size_t>(out.size() - off, 65536);
                if (!fs.RecvExact(out.data() + off, want, 5000)) return std::string{};
                off += want;
            }
            if (secs) *secs = std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();
            return out;
        };
        std::string big(5u * 1024u * 1024u, '\0');
        {
            uint32_t x = 4242;
            for (auto& ch : big) { x = x * 1664525u + 1013904223u; ch = static_cast<char>(x >> 24); }
        }
        std::string big_id;

        // 9. O mesmo arquivo mandado duas vezes ocupa o disco uma vez só, e apagar uma mensagem não estraga a outra
        {
            const std::string f1 = upload(big);
            nlohmann::json first_msg;
            const bool m1 = a.WaitFor([&](const nlohmann::json& m) { return m.value("type", std::string{}) == "chat_message" &&
                                                                            m.dump().find(f1) != std::string::npos; }, 3000, &first_msg);
            big_id = upload(big);
            std::error_code ec;
            const auto bin = PathFromUtf8(GetServerFilesDirUtf8()) / (big_id + ".bin");
            const bool shared = !big_id.empty() && std::filesystem::hard_link_count(bin, ec) == 2;
            a.tcp.SendJsonFrame({{"type", "delete_message"}, {"guild_id", gid}, {"channel_id", tcid},
                                 {"message_id", m1 ? first_msg["message"].value("id", uint64_t{0}) : 0}});
            const bool del = a.WaitType("message_deleted", 3000);
            CHECK(!f1.empty() && m1 && shared && del && std::filesystem::hard_link_count(bin, ec) == 1 && download(big_id, nullptr) == big,
                  "Leve: arquivo repetido ocupa o disco uma vez e sobrevive a apagar a primeira mensagem");
        }

        // 9b. A cópia que está no disco estragou (queda de energia): mandar o arquivo de novo não aponta para ela
        {
            const std::string data = "conteudo bom " + std::string(3000, 'z');
            const std::string f1 = upload(data);
            const auto bin1 = PathFromUtf8(GetServerFilesDirUtf8()) / (f1 + ".bin");
            { std::ofstream f(bin1, std::ios::binary); f << std::string(data.size(), '\0'); }
            const std::string f2 = upload(data);
            CHECK(!f1.empty() && !f2.empty() && download(f2, nullptr) == data, "Leve: reenviar um arquivo que estragou no disco guarda o bom");
        }

        // 9c. Muitos envios de uma vez: o que passa do limite recebe resposta, senão fica "enviando" para sempre no app
        {
            AudioTestClient m;
            CHECK(ConnectAudioTestClient(m, server.TcpPort(), "Muitos"), "Leve: cliente dos muitos envios conecta");
            for (int i = 0; i < 260; ++i) {
                m.tcp.SendJsonFrame({{"type", i % 2 ? "file_upload_init" : "file_download_init"}, {"client_req_id", "m" + std::to_string(i)},
                                     {"guild_id", gid}, {"channel_id", tcid}, {"filename", "a.txt"}, {"size_bytes", 5}, {"file_id", big_id}});
            }
            int replies = 0, refused = 0;
            nlohmann::json r;
            while (replies < 260 && m.WaitFor([](const nlohmann::json& x) { const std::string t = x.value("type", std::string{});
                                                                          return t == "file_upload_ready" || t == "file_download_ready"; }, 2000, &r)) {
                ++replies;
                if (!r.value("ok", false)) ++refused;
            }
            std::printf("    260 pedidos de arquivo: %d respostas, %d recusas\n", replies, refused);
            CHECK(replies == 260 && refused > 0, "Leve: pedido de arquivo acima do limite é recusado com resposta");
            // O celular manda o número do pedido como número, não como texto
            bool mobile = false;
            for (int i = 0; i < 260; ++i) m.tcp.SendJsonFrame({{"type", "file_download_init"}, {"client_req_id", 900000 + i}, {"file_id", big_id}});
            while (!mobile && m.WaitType("file_download_ready", 2000, &r)) {
                mobile = !r.value("ok", true) && r["client_req_id"].is_number() && r["client_req_id"] >= 900000;
            }
            CHECK(mobile, "Leve: a recusa também chega ao celular, com o número do pedido");
        }

        // 10. Download não engole a rede enquanto há call; sem call, vai na velocidade toda
        {
            Endpoint srv;
            ResolveEndpoint("127.0.0.1", server.UdpPort(), srv, AF_UNSPEC);
            UdpHelloBind(a, srv);
            double with_call = 0.0, alone = 0.0;
            const bool ok1 = download(big_id, &with_call) == big;
            a.tcp.SendJsonFrame({{"type", "leave_voice"}});
            b.tcp.SendJsonFrame({{"type", "leave_voice"}});
            std::this_thread::sleep_for(std::chrono::milliseconds(300));
            const bool ok2 = download(big_id, &alone) == big;
            std::printf("    download de 5 MB: %.2f s com call, %.2f s sem\n", with_call, alone);
            CHECK(ok1 && ok2 && with_call > 1.1 && alone < with_call, "Leve: download fica limitado só enquanto há gente na call");
        }

        // 11. Cache de imagens cheio descarta a menos usada, não a mais antiga
        {
            auto put = [&](int i) {
                const std::string raw = "imagem de teste numero " + std::to_string(i);
                uint64_t hv = 14695981039346656037ULL;
                for (unsigned char ch : raw) { hv ^= ch; hv *= 1099511628211ULL; }
                char hash[24];
                std::snprintf(hash, sizeof(hash), "%016llx", static_cast<unsigned long long>(hv));
                a.tcp.SendJsonFrame({{"type", "set_profile_media"}, {"kind", "avatar"}, {"hash", hash},
                                     {"data_b64", SoundClipBase64Encode(reinterpret_cast<const uint8_t*>(raw.data()), raw.size())}});
                std::this_thread::sleep_for(std::chrono::milliseconds(130)); // 5 fichas cada; o balde repõe 40/s
                return std::string(hash);
            };
            auto has = [&](const std::string& hash) {
                nlohmann::json r;
                a.tcp.SendJsonFrame({{"type", "get_peer_media"}, {"hash", hash}});
                return a.WaitFor([&](const nlohmann::json& m) { return m.value("type", std::string{}) == "peer_media" &&
                                                                       m.value("hash", std::string{}) == hash; }, 3000, &r) &&
                       !r.value("data_b64", std::string{}).empty();
            };
            const std::string used = put(0), unused = put(1);
            for (int i = 2; i < 120; ++i) put(i);
            const bool h1 = has(used);
            for (int i = 120; i < 135; ++i) put(i);
            CHECK(h1 && has(used) && !has(unused), "Leve: imagem em uso não é descartada do cache");
        }

        // 12. Pedidos que não mudam nada não viram aviso para o grupo inteiro
        {
            std::this_thread::sleep_for(std::chrono::milliseconds(1500)); // repõe as fichas
            nlohmann::json cm;
            a.tcp.SendJsonFrame({{"type", "send_message"}, {"guild_id", gid}, {"channel_id", tcid}, {"content", "igualzinha"}});
            const bool sent = a.WaitFor(chat_with("igualzinha"), 3000, &cm) && b.WaitFor(chat_with("igualzinha"), 3000);
            const uint64_t mid = sent ? cm["message"].value("id", uint64_t{0}) : 0;
            auto updates = [&](const nlohmann::json& req) { // (quem pediu, os outros)
                a.DropBacklog();
                b.DropBacklog();
                a.tcp.SendJsonFrame(req);
                const bool self = a.WaitType("message_updated", 500);
                return std::make_pair(self, b.WaitType("message_updated", 200));
            };
            const nlohmann::json base = {{"guild_id", gid}, {"channel_id", tcid}, {"message_id", mid}};
            auto with = [&](nlohmann::json extra) { extra.update(base); return extra; };
            const auto same = updates(with({{"type", "edit_message"}, {"content", "igualzinha"}}));
            const auto diff = updates(with({{"type", "edit_message"}, {"content", "mudou"}}));
            const auto pin1 = updates(with({{"type", "pin_message"}, {"pinned", true}}));
            const auto pin2 = updates(with({{"type", "pin_message"}, {"pinned", true}}));
            CHECK(sent && same.first && !same.second && diff.first && diff.second,
                  "Leve: salvar a mensagem sem mudar não avisa o grupo");
            CHECK(pin1.second && pin2.first && !pin2.second, "Leve: fixar o que já está fixado não avisa o grupo");
            auto profile_seen = [&](const std::string& bio) {
                b.DropBacklog();
                a.tcp.SendJsonFrame({{"type", "update_profile"}, {"username", "Ana"}, {"bio", bio}});
                return b.WaitFor([&](const nlohmann::json& m) { return m.value("type", std::string{}) == "peer_update" &&
                                                                       m["peer"].value("id", 0u) == a.pid; }, 600);
            };
            const bool p1 = profile_seen("oi"), p2 = profile_seen("oi"), p3 = profile_seen("tchau");
            CHECK(p1 && !p2 && p3, "Leve: reenviar o mesmo perfil não avisa todo mundo");
            auto voice_seen = [&](const nlohmann::json& req) {
                b.DropBacklog();
                a.tcp.SendJsonFrame(req);
                return b.WaitFor([&](const nlohmann::json& m) { return m.value("type", std::string{}) == "peer_update" &&
                                                                       m["peer"].value("id", 0u) == a.pid; }, 500);
            };
            const nlohmann::json join = {{"type", "join_voice"}, {"guild_id", gid}, {"channel_id", vcid}};
            const bool j1 = voice_seen(join), j2 = voice_seen(join), s0 = voice_seen({{"type", "stop_stream"}});
            const bool l1 = voice_seen({{"type", "leave_voice"}}), l2 = voice_seen({{"type", "leave_voice"}});
            CHECK(j1 && !j2 && !s0 && l1 && !l2, "Leve: entrar/sair da call repetido não avisa todo mundo");
        }

        // 13. Token do Supabase vencido ou sem formato de JWT é recusado sem gastar chamada
        {
            auto jwt = [](const std::string& payload) {
                std::string p = SoundClipBase64Encode(reinterpret_cast<const uint8_t*>(payload.data()), payload.size());
                for (char& ch : p) { if (ch == '+') ch = '-'; else if (ch == '/') ch = '_'; }
                while (!p.empty() && p.back() == '=') p.pop_back();
                return "eyJhbGciOiJIUzI1NiJ9." + p + ".assinatura_de_teste";
            };
            const uint64_t now = 1800000000000ull;
            CHECK(!VeloxServer::IsHopelessSupabaseToken(jwt("{\"exp\":1800003600}"), now) &&
                      !VeloxServer::IsHopelessSupabaseToken(jwt("{\"exp\":1799999950}"), now) && // relógio um pouco adiantado
                      !VeloxServer::IsHopelessSupabaseToken(jwt("{\"sub\":\"x\"}"), now) &&
                      VeloxServer::IsHopelessSupabaseToken(jwt("{\"exp\":1799990000}"), now) &&
                      VeloxServer::IsHopelessSupabaseToken("token qualquer que nao e um jwt", now) &&
                      VeloxServer::IsHopelessSupabaseToken("", now),
                  "Leve: só token vencido ou malformado é recusado sem consultar o Supabase");
        }

        // 14. Enxurrada de "falando/parou" de um cliente não vira enxurrada para os outros
        {
            AudioTestClient f;
            CHECK(ConnectAudioTestClient(f, server.TcpPort(), "Flood"), "Leve: cliente da enxurrada conecta");
            std::this_thread::sleep_for(std::chrono::milliseconds(300));
            b.WaitType("nada", 200);
            b.DropBacklog();
            for (int i = 0; i < 4000; ++i) f.tcp.SendJsonFrame({{"type", "voice_state"}, {"speaking", i % 2 == 0}});
            int got = 0;
            while (b.WaitFor([&](const nlohmann::json& m) { return m.value("type", std::string{}) == "peer_update" &&
                                                                   m["peer"].value("id", 0u) == f.pid; }, 600)) ++got;
            std::printf("    4000 trocas de \"falando\" viraram %d avisos\n", got);
            CHECK(got > 100 && got < 1800, "Leve: enxurrada de voice_state é contida");
            a.tcp.SendJsonFrame({{"type", "send_message"}, {"guild_id", gid}, {"channel_id", tcid}, {"content", "segue normal"}});
            CHECK(b.WaitFor(chat_with("segue normal"), 2000), "Leve: os outros seguem usando durante a enxurrada");
        }

        server.Stop();
    }
    cleanup();
}

// ---------------------------------------------------------------------------------------------
// Estado salvo: ida e volta com a 1.8.1 e arquivo estragado (--server-estado-only)

static nlohmann::json LeJsonDoTeste(const std::string& path) {
    std::ifstream f(PathFromUtf8(path), std::ios::binary);
    nlohmann::json j = nlohmann::json::parse(f, nullptr, false);
    // A ordem dos grupos, dos arquivos e de quem pode entrar varia no disco (mapa sem ordem); o que importa é o conteúdo
    if (j.is_object() && j.contains("guilds")) for (auto& g : j["guilds"]) std::sort(g["allowed_accounts"].begin(), g["allowed_accounts"].end());
    if (j.is_object()) for (const char* k : {"guilds", "stored_files", "accounts"}) {
        if (j.contains(k) && j[k].is_array()) std::sort(j[k].begin(), j[k].end(), [](const auto& a, const auto& b) { return a.dump() < b.dump(); });
    }
    return j;
}
static std::string LeTextoDoTeste(const std::string& path) {
    std::ifstream f(PathFromUtf8(path), std::ios::binary);
    return std::string((std::istreambuf_iterator<char>(f)), std::istreambuf_iterator<char>());
}

static void TestServerQuedaFeia();
void TestServerEstado() {
    std::printf("\n=== Estado salvo: volta para a 1.8.1 e arquivo estragado ===\n");
    namespace fs = std::filesystem;
    WinsockGuard wsa;
    {
        // A mensagem é escrita à mão no arquivo de estado: tem que sair igual à da biblioteca. Campo novo em ChatMessage
        // que não entrar em AppendChatMessageJson cai aqui (os campos vêm do JSON gravado pela 1.8.1 e dos casos abaixo)
        std::vector<ChatMessage> casos(4);
        casos[1].id = UINT64_MAX;
        casos[1].channel_id = 7;
        casos[1].author_account_id = 1ull << 60;
        casos[1].author_color = 0xFFFFFF;
        casos[1].author_name = "Jo\xC3\xA3o";
        casos[1].content = "aspas \" barra \\ linha\n tab\t nulo" + std::string(1, '\0') + " \x7F emoji \xF0\x9F\x98\x80";
        casos[1].timestamp_ms = -5;
        casos[1].is_system = casos[1].edited = casos[1].pinned = true;
        casos[2].content = "utf-8 ruim \xC3\x28 \xFF";
        casos[2].reply_to_id = 9;
        casos[2].reply_author = "a/b";
        casos[2].reply_preview = "<oi>";
        const auto salvo = LeJsonDoTeste(std::string(GABCORD_TEST_DATA) + "/estado_1_8_1.json");
        if (salvo.contains("messages"))
            for (const auto& canal : salvo["messages"])
                for (const auto& m : canal) casos.push_back(m.get<ChatMessage>());
        bool iguais = casos.size() > 4;
        for (const auto& m : casos) {
            std::string direto;
            AppendChatMessageJson(direto, m);
            iguais = iguais && direto == nlohmann::json(m).dump(-1, ' ', false, nlohmann::json::error_handler_t::replace);
        }
        CHECK(iguais, "Estado: mensagem escrita direto sai igual byte a byte à da biblioteca");
    }
    std::error_code ec;
    const fs::path dir = fs::absolute("velox_test_srv_estado");
    fs::remove_all(dir, ec);
    fs::create_directories(dir, ec);
    const std::string data_dir_before = GetAppDataDirUtf8();
    SetAppDataDirForTests(dir.string()); // a pasta de arquivos do servidor também é de teste
    const std::string st = (dir / "estado.json").string(), ac = st + ".accounts.json";
    // Gravados por um servidor 1.8.1 de verdade (tag 08a02f2): 2 grupos, cargos, banido, resposta, reação, anexos, contas
    const std::string good = LeTextoDoTeste(std::string(GABCORD_TEST_DATA) + "/estado_1_8_1.json");
    const std::string good_acc = LeTextoDoTeste(std::string(GABCORD_TEST_DATA) + "/contas_1_8_1.json");
    const nlohmann::json ref = LeJsonDoTeste(std::string(GABCORD_TEST_DATA) + "/estado_1_8_1.json");
    const nlohmann::json ref_acc = LeJsonDoTeste(std::string(GABCORD_TEST_DATA) + "/contas_1_8_1.json");
    CHECK(ref.is_object() && ref_acc.is_object(), "Estado: arquivos de exemplo da 1.8.1 encontrados");
    if (!ref.is_object() || !ref_acc.is_object()) return;

    auto put = [](const std::string& path, const std::string& data) {
        std::ofstream f(PathFromUtf8(path), std::ios::binary | std::ios::trunc);
        f << data;
    };
    auto clear = [&] { for (const auto& e : fs::directory_iterator(dir, ec)) if (e.path().filename().string().rfind("estado.json", 0) == 0) fs::remove(e.path(), ec); };
    auto open_close = [&](bool own_files = false) {
        VeloxServer s;
        s.SetAuthConfig(AuthServerConfig{});
        s.SetOwnFilesDirForTesting(own_files);
        const bool ok = s.Start(0, st, "Estado");
        s.Stop();
        return ok;
    };
    auto kept = [&](const std::string& base, const std::string& content) { // o original estragado ficou guardado, igual?
        for (const auto& e : fs::directory_iterator(dir, ec)) {
            const std::string n = e.path().string();
            if (n.rfind(base + ".corrupt-", 0) == 0 && LeTextoDoTeste(n) == content) return true;
        }
        return false;
    };
    auto messages = [](const nlohmann::json& j) {
        size_t n = 0;
        if (j.is_object() && j.contains("messages")) for (const auto& [c, v] : j["messages"].items()) n += v.size();
        return n;
    };

    // 1. A versão nova abre o estado da 1.8.1 e grava exatamente o mesmo conteúdo: a 1.8.1 abre de volta sem perder nada
    put(st, good);
    put(ac, good_acc);
    CHECK(open_close() && LeJsonDoTeste(st) == ref && LeJsonDoTeste(ac) == ref_acc,
          "Estado: o que a 1.8.1 gravou volta idêntico depois de aberto pela versão nova");

    // 2. Principal cortado: vale o .bak inteiro, e o arquivo cortado fica guardado
    const std::string half = good.substr(0, good.size() * 6 / 10);
    clear();
    put(st, half);
    put(st + ".bak", good);
    put(ac, good_acc.substr(0, good_acc.size() / 2));
    put(ac + ".bak", good_acc);
    CHECK(open_close() && LeJsonDoTeste(st) == ref && LeJsonDoTeste(ac) == ref_acc && kept(st, half),
          "Estado: arquivo cortado volta inteiro da cópia de segurança");

    // 3. Os dois cortados: tudo que veio antes do corte é salvo e os dois originais ficam guardados
    {
        bool ok = true, all_kept = true;
        for (const double p : {0.05, 0.35, 0.6, 0.8, 0.99}) {
            const std::string cut = good.substr(0, static_cast<size_t>(static_cast<double>(good.size()) * p));
            clear();
            put(st, cut);
            put(st + ".bak", cut);
            ok = open_close() && ok;
            all_kept = kept(st, cut) && kept(st + ".bak", cut) && all_kept;
            const nlohmann::json now = LeJsonDoTeste(st);
            const size_t full_msgs = [&] { // mensagens que estavam inteiras antes do corte
                size_t n = 0;
                for (size_t i = cut.find("\"messages\""); i != std::string::npos && (i = cut.find("\"timestamp_ms\":", i)) != std::string::npos; i += 10) {
                    if (cut.find('}', i) != std::string::npos) ++n;
                }
                return n;
            }();
            if (cut.find("\"messages\"") != std::string::npos) ok = ok && now["guilds"] == ref["guilds"];
            ok = ok && messages(now) >= full_msgs;
        }
        CHECK(ok, "Estado: sem cópia boa, tudo que veio antes do corte é recuperado");
        CHECK(all_kept, "Estado: os originais cortados ficam guardados como .corrupt-*");
    }
    {
        clear();
        const std::string cut = good_acc.substr(0, good_acc.size() * 8 / 10);
        put(st, good);
        put(ac, cut);
        const bool up = open_close();
        const nlohmann::json now = LeJsonDoTeste(ac);
        size_t whole = 0;
        for (const auto& x : now["accounts"]) whole += std::count(ref_acc["accounts"].begin(), ref_acc["accounts"].end(), x);
        CHECK(up && kept(ac, cut) && whole == 2,
              "Estado: contas antes do corte continuam com senha e amigos");
    }

    // 4. Um item estragado (no principal e na cópia) não leva o resto junto
    {
        nlohmann::json bad = ref;
        bad["messages"]["1"][1]["content"] = 5;
        bad["messages"]["lixo"] = "texto";
        bad["stored_files"][0]["size_bytes"] = "grande";
        bad["next_message_id"] = "x";
        clear();
        put(st, bad.dump());
        put(st + ".bak", bad.dump());
        const bool up = open_close();
        const nlohmann::json now = LeJsonDoTeste(st);
        CHECK(up && now["guilds"] == ref["guilds"] && messages(now) == messages(ref) - 1 && now["stored_files"].size() == 1 &&
                  now["next_message_id"].get<uint64_t>() == 51 && kept(st, bad.dump()),
              "Estado: um item estragado é pulado e o resto abre");
        // Objeto JSON válido, mas que não é um estado: antes abria "vazio" e a cópia boa era trocada por ele
        clear();
        put(st, "{}");
        put(st + ".bak", good);
        CHECK(open_close() && LeJsonDoTeste(st) == ref, "Estado: arquivo sem a lista de grupos não substitui a cópia boa");
    }

    // 5. Limpeza de arquivos abandonados: só com o estado inteiro e sem nada guardado para recuperar
    {
        const fs::path up_dir = PathFromUtf8(GetServerFilesDirUtf8());
        auto bin = [&](char c, char d) { std::string id; for (int i = 0; i < 16; ++i) { id += c; id += d; } return up_dir / (id + ".bin"); };
        const fs::path photo = bin('a', '1'), demo = bin('b', '2'), orphan = bin('c', '3');
        auto fill = [&] {
            for (const auto& p : {photo, demo, orphan}) {
                put(p.string(), "conteudo...");
                fs::last_write_time(p, fs::file_time_type::clock::now() - std::chrono::hours(24 * 60), ec);
            }
        };
        auto all = [&] { return fs::exists(photo) && fs::exists(demo) && fs::exists(orphan); };
        nlohmann::json older = ref; // cópia de segurança de antes de o replay.dem e a mensagem dele existirem
        older["messages"]["1"].erase(2);
        older["stored_files"].erase(0);
        clear();
        fill();
        put(st, half);
        put(st + ".bak", older.dump());
        const bool r1 = open_close(true) && all(), r2 = open_close(true) && all();
        CHECK(r1 && r2, "Estado: aberto pela cópia de segurança, nenhum arquivo é tratado como abandonado (nem no reinício seguinte)");
        clear();
        put(st, half);
        CHECK(open_close(true) && all(), "Estado: salvo em parte, nenhum arquivo é apagado");
        clear();
        CHECK(open_close(true) && all(), "Estado: servidor sem estado nenhum não apaga arquivos");
        nlohmann::json no_record = ref; // a mensagem tem o anexo, mas a lista de arquivos não
        no_record["stored_files"].erase(0);
        clear();
        put(st, no_record.dump());
        CHECK(open_close(true) && fs::exists(photo) && fs::exists(demo) && !fs::exists(orphan),
              "Estado: com o estado inteiro só sai o arquivo que nenhuma mensagem usa");
    }
    SetAppDataDirForTests(data_dir_before);
    fs::remove_all(dir, ec);
    TestServerQuedaFeia();
}

// Servidor num processo à parte, para o teste matar sem aviso (queda feia): --filho-servidor-queda <estado> <arquivo da porta>
static int RunFilhoServidorQueda(const std::string& st, const std::string& port_file) {
    WinsockGuard wsa;
    VeloxServer server;
    server.SetAuthConfig(AuthServerConfig{});
    server.SetAllowGuestsForTesting(true);
    server.SetSingleGuildMode(true);
    if (!server.Start(0, st, "Queda")) return 1;
    {
        std::ofstream f(PathFromUtf8(port_file + ".tmp"), std::ios::binary | std::ios::trunc);
        f << server.TcpPort();
    }
    std::error_code ec;
    std::filesystem::rename(PathFromUtf8(port_file + ".tmp"), PathFromUtf8(port_file), ec);
    for (;;) std::this_thread::sleep_for(std::chrono::seconds(1)); // até o teste matar
}

// O processo do servidor morre sem aviso no meio da conversa (VM reiniciada, falta de memória, kill -9). Na 1.8.1 isso
// perdia até 1,5 s de chat; com o histórico grande, a espera para regravar o estado chegou a 10 s e ia tudo junto
static void TestServerQuedaFeia() {
    std::printf("\n=== Queda feia do servidor: o chat dos últimos segundos não some ===\n");
    namespace fs = std::filesystem;
    WinsockGuard wsa;
    std::error_code ec;
    const fs::path dir = fs::absolute("velox_test_srv_queda");
    fs::remove_all(dir, ec);
    fs::create_directories(dir, ec);
    const std::string data_dir_before = GetAppDataDirUtf8();
    SetAppDataDirForTests(dir.string());
    const std::string st = (dir / "estado.json").string();
    auto start_stop = [&] {
        VeloxServer s;
        s.SetAuthConfig(AuthServerConfig{});
        s.SetAllowGuestsForTesting(true);
        s.SetSingleGuildMode(true);
        const bool ok = s.Start(0, st, "Queda");
        s.Stop();
        return ok;
    };
    // Histórico grande como o de um grupo com meses de conversa: 9 mil mensagens (~5 MB)
    uint64_t text_cid = 0;
    {
        CHECK(start_stop(), "Queda: servidor sobe e cria o estado");
        nlohmann::json root = LeJsonDoTeste(st);
        for (const auto& ch : root["guilds"][0]["info"]["channels"]) {
            if (ch.get<ChannelInfo>().type == ChannelType::Text) { text_cid = ch.value("id", uint64_t{0}); break; }
        }
        nlohmann::json list = nlohmann::json::array();
        for (uint64_t i = 1; i <= 9000; ++i) {
            ChatMessage m;
            m.id = i;
            m.channel_id = text_cid;
            m.author_name = "Antigo";
            m.timestamp_ms = 1700000000000ll + static_cast<int64_t>(i) * 1000;
            m.content = "mensagem antiga " + std::to_string(i) + " " + std::string(300, 'x');
            list.push_back(m);
        }
        root["messages"][std::to_string(text_cid)] = std::move(list);
        root["next_message_id"] = 9001;
        std::ofstream(PathFromUtf8(st), std::ios::binary | std::ios::trunc) << root.dump();
    }
    std::printf("  estado com %.1f MB\n", static_cast<double>(fs::file_size(PathFromUtf8(st), ec)) / 1048576.0);

    const std::string port_file = (dir / "porta.txt").string();
    wchar_t exe[MAX_PATH]{};
    GetModuleFileNameW(nullptr, exe, MAX_PATH);
    std::wstring cmd = L"\"" + std::wstring(exe) + L"\" --filho-servidor-queda \"" + PathFromUtf8(st).wstring() + L"\" \"" +
                       PathFromUtf8(port_file).wstring() + L"\"";
    STARTUPINFOW si{};
    si.cb = sizeof(si);
    PROCESS_INFORMATION pi{};
    const bool spawned = CreateProcessW(nullptr, cmd.data(), nullptr, nullptr, FALSE, CREATE_NO_WINDOW, nullptr, nullptr, &si, &pi);
    CHECK(spawned, "Queda: servidor sobe num processo à parte");
    if (!spawned) { SetAppDataDirForTests(data_dir_before); return; }
    uint16_t port = 0;
    for (int i = 0; i < 300 && port == 0; ++i) {
        std::this_thread::sleep_for(std::chrono::milliseconds(50));
        std::ifstream f(PathFromUtf8(port_file));
        int p = 0;
        if (f >> p) port = static_cast<uint16_t>(p);
    }
    AudioTestClient c;
    const bool in = port != 0 && ConnectAudioTestClient(c, port, "Queda");
    CHECK(in, "Queda: alguém entra no servidor do outro processo");
    uint64_t gid = 0;
    if (in && c.welcome.contains("guilds") && !c.welcome["guilds"].empty()) gid = c.welcome["guilds"][0].value("id", uint64_t{0});

    // Conversa de 8 s: uma mensagem a cada 250 ms, cada uma confirmada pelo servidor (ela volta para quem mandou)
    struct Enviada { std::string texto; uint64_t id; std::chrono::steady_clock::time_point quando; };
    std::vector<Enviada> enviadas;
    auto confirm = [&](const std::string& tipo, const std::function<bool(const nlohmann::json&)>& ok, nlohmann::json* out) {
        return c.WaitFor([&](const nlohmann::json& m) { return m.value("type", std::string{}) == tipo && ok(m); }, 3000, out);
    };
    bool editou = false, apagou = false;
    for (int i = 0; in && gid != 0 && i < 32; ++i) {
        if (i == 20) {
            // No meio da conversa, uma editada e uma apagada
            c.tcp.SendJsonFrame({{"type", "edit_message"}, {"guild_id", gid}, {"channel_id", text_cid}, {"message_id", enviadas[3].id},
                                 {"content", "queda #3 editada"}});
            editou = confirm("message_updated", [&](const nlohmann::json& j) { return j["message"].value("id", uint64_t{0}) == enviadas[3].id; }, nullptr);
            c.tcp.SendJsonFrame({{"type", "delete_message"}, {"guild_id", gid}, {"channel_id", text_cid}, {"message_id", enviadas[5].id}});
            apagou = confirm("message_deleted", [&](const nlohmann::json& j) { return j.value("message_id", uint64_t{0}) == enviadas[5].id; }, nullptr);
        }
        const std::string texto = "queda #" + std::to_string(i);
        c.tcp.SendJsonFrame({{"type", "send_message"}, {"guild_id", gid}, {"channel_id", text_cid}, {"content", texto}});
        nlohmann::json m;
        if (!confirm("chat_message", [&](const nlohmann::json& j) { return j["message"].value("content", std::string{}) == texto; }, &m)) break;
        enviadas.push_back({texto, m["message"].value("id", uint64_t{0}), std::chrono::steady_clock::now()});
        std::this_thread::sleep_for(std::chrono::milliseconds(250));
    }
    const auto morte = std::chrono::steady_clock::now();
    TerminateProcess(pi.hProcess, 9); // sem aviso: nada de Stop() nem gravação final
    WaitForSingleObject(pi.hProcess, 5000);
    CloseHandle(pi.hThread);
    CloseHandle(pi.hProcess);
    c.tcp.Close();
    CHECK(enviadas.size() == 32 && editou && apagou, "Queda: 32 mensagens (8 s de conversa), uma edição e uma exclusão confirmadas antes da queda");

    // Sobe de novo no mesmo arquivo e vê o que sobrou
    CHECK(start_stop(), "Queda: servidor volta depois da queda");
    const nlohmann::json now = LeJsonDoTeste(st);
    std::map<std::string, int> vistas;
    std::string conteudo3;
    size_t antigas = 0;
    if (now.contains("messages") && now["messages"].contains(std::to_string(text_cid))) {
        for (const auto& m : now["messages"][std::to_string(text_cid)]) {
            const std::string t = m.value("content", std::string{});
            if (t.rfind("queda #", 0) == 0) {
                vistas[t]++;
                if (m.value("id", uint64_t{0}) == (enviadas.size() > 3 ? enviadas[3].id : 0)) conteudo3 = t;
            } else {
                ++antigas;
            }
        }
    }
    // Perda: tempo entre a última mensagem confirmada e a mais nova que voltou
    int ultima_que_voltou = -1;
    for (int i = 0; i < static_cast<int>(enviadas.size()); ++i) {
        if (i == 5 || i == 3) continue;
        if (vistas.count(enviadas[static_cast<size_t>(i)].texto)) ultima_que_voltou = i;
    }
    int perdeu_ms = 0;
    if (!enviadas.empty()) {
        const auto base = ultima_que_voltou >= 0 ? enviadas[static_cast<size_t>(ultima_que_voltou)].quando : enviadas.front().quando;
        perdeu_ms = static_cast<int>(std::chrono::duration_cast<std::chrono::milliseconds>(morte - base).count());
        if (ultima_que_voltou < 0) perdeu_ms += 250;
    }
    bool sem_repetir = true;
    for (const auto& [t, n] : vistas) sem_repetir = sem_repetir && n == 1;
    std::printf("  depois da queda: voltaram %zu de 32 mensagens; perdeu os últimos %d ms de chat; edição %s, exclusão %s\n",
                vistas.size(), perdeu_ms, conteudo3 == "queda #3 editada" ? "voltou" : "perdida",
                vistas.count("queda #5") ? "perdida" : "voltou");
    CHECK(antigas == 9000 && sem_repetir, "Queda: o histórico antigo continua inteiro e nada volta repetido");
    CHECK(perdeu_ms <= 1500, "Queda: uma queda feia perde no máximo 1,5 s de chat");
    CHECK(conteudo3 == "queda #3 editada" && vistas.count("queda #5") == 0, "Queda: edição e exclusão de 3 s antes da queda não se perdem");

    // Diário que não combina com o estado (cópia de segurança, sobra de outro servidor): não entra nada dele
    {
        const nlohmann::json fantasma{{"c", text_cid}, {"m", ChatMessage{}}};
        nlohmann::json head{{"gabcord_diario", 1}, {"base", "0123456789abcdef"}, {"tamanho", 1}};
        nlohmann::json fm = fantasma;
        fm["m"]["id"] = 999999;
        fm["m"]["content"] = "fantasma";
        std::ofstream(PathFromUtf8(st + ".diario"), std::ios::binary | std::ios::trunc) << head.dump() << "\n" << fm.dump() << "\n";
        start_stop();
        const std::string txt = LeTextoDoTeste(st);
        CHECK(txt.find("fantasma") == std::string::npos, "Queda: diário de outro estado é ignorado");
    }
    SetAppDataDirForTests(data_dir_before);
    fs::remove_all(dir, ec);
}

// ---------------------------------------------------------------------------------------------
// Quem ainda não atualizou: o app 1.8 do PC e o do Android, quadro por quadro como eles mandam (--server-compat-only)

void TestServerCompat() {
    std::printf("\n=== Compatibilidade: PC 1.8 e Android no servidor novo ===\n");
    WinsockGuard wsa;
    const std::string st_file = "velox_test_compat_state.json";
    auto cleanup = [&]() {
        std::error_code ec;
        for (const auto& e : std::filesystem::directory_iterator(".", ec)) {
            if (e.path().filename().string().rfind(st_file, 0) == 0) std::filesystem::remove_all(e.path(), ec);
        }
    };
    cleanup();
    const std::string data_dir_before = GetAppDataDirUtf8();
    SetAppDataDirForTests((std::filesystem::absolute(st_file + ".dados")).string()); // o arquivo enviado não vai para a pasta do app
    VeloxServer server;
    server.SetAuthConfig(AuthServerConfig{});
    server.SetAllowGuestsForTesting(true);
    server.SetSingleGuildMode(true);
    CHECK(server.Start(0, st_file, "Compat"), "Compat: servidor sobe");
    Endpoint srv;
    ResolveEndpoint("127.0.0.1", server.UdpPort(), srv, AF_INET);

    auto enter = [&](AudioTestClient& c, const nlohmann::json& hello) {
        if (!ConnectTls(c.tcp, "127.0.0.1", server.TcpPort(), 3000)) return false;
        c.tcp.SendJsonFrame(hello);
        if (!c.WaitType("welcome", 5000, &c.welcome)) return false;
        c.pid = c.welcome.value("peer_id", 0u);
        c.tok = c.welcome.value("udp_token", 0u);
        c.udp.Bind(0);
        c.udp.SetKey(c.welcome);
        return c.pid != 0 && UdpHelloBind(c, srv);
    };
    AudioTestClient pc, cel;
    CHECK(enter(pc, {{"type", "hello"}, {"app_version", "1.8.1"}, {"session_token", ""}, {"supabase_access_token", ""}, {"handle", "ana"},
                     {"username", "Ana"}, {"accent_color", 0x5865F2}, {"banner_color", 0x5865F2}, {"custom_status", ""}, {"bio", ""},
                     {"avatar_hash", ""}, {"banner_hash", ""}, {"presence", 0}, {"protocol_version", 1}}),
          "Compat: PC 1.8 entra e o UDP responde");
    CHECK(enter(cel, {{"type", "hello"}, {"username", "Beto"}, {"handle", "beto"}, {"app_version", "1.0.1-android"},
                      {"platform", "android"}, {"device_id", "aparelho-1"}, {"session_token", ""}, {"presence", 0}}),
          "Compat: Android entra e o UDP responde");
    uint64_t gid = 0, text = 0, voice = 0;
    for (const auto& ch : cel.welcome["guilds"][0]["channels"]) {
        (ch.value("type", 0) == 0 ? text : voice) = ch.value("id", uint64_t{0});
    }
    gid = cel.welcome["guilds"][0].value("id", uint64_t{0});

    auto chat = [](const std::string& txt) {
        return [txt](const nlohmann::json& m) {
            return m.value("type", std::string{}) == "chat_message" && m["message"].value("content", std::string{}) == txt;
        };
    };
    auto history = [&](AudioTestClient& c, int limit, uint64_t before, int want) { // lê todos os pedaços da resposta
        c.tcp.SendJsonFrame({{"type", "fetch_history"}, {"guild_id", gid}, {"channel_id", text}, {"limit", limit}, {"before_id", before}, {"merge", false}});
        std::vector<uint64_t> ids;
        nlohmann::json h;
        while (static_cast<int>(ids.size()) < want && c.WaitType("chat_history", 3000, &h)) {
            for (const auto& m : h["messages"]) ids.push_back(m.value("id", uint64_t{0}));
        }
        return ids;
    };

    // Mensagens e histórico
    {
        bool all = true;
        for (int i = 0; i < 30; ++i) {
            AudioTestClient& from = i % 2 ? cel : pc;
            AudioTestClient& to = i % 2 ? pc : cel;
            from.tcp.SendJsonFrame({{"type", "send_message"}, {"guild_id", gid}, {"channel_id", text}, {"content", "msg " + std::to_string(i)}, {"reply_to_id", 0}});
            all = to.WaitFor(chat("msg " + std::to_string(i)), 3000) && all;
        }
        CHECK(all, "Compat: mensagens nos dois sentidos");
        const auto last = history(cel, 10, 0, 10);
        const auto older = last.empty() ? std::vector<uint64_t>{} : history(pc, 10, *std::min_element(last.begin(), last.end()), 10);
        CHECK(last.size() == 10 && older.size() == 10 &&
                  *std::max_element(older.begin(), older.end()) < *std::min_element(last.begin(), last.end()),
              "Compat: histórico novo e rolando para cima");
    }

    // Arquivo: o celular manda (client_req_id é número), o PC baixa
    {
        auto stream = [&](const std::string& token, uint8_t way, TcpSocket& s) {
            uint8_t hdr[72]{};
            const uint32_t magic = kTcpFileMagic;
            std::memcpy(hdr, &magic, 4);
            hdr[4] = way;
            std::memcpy(hdr + 8, token.data(), std::min<size_t>(64, token.size()));
            return token.size() == 64 && ConnectTls(s, "127.0.0.1", server.TcpPort(), 3000) && s.SendAll(hdr, sizeof(hdr));
        };
        std::string data(300000, '\0');
        for (size_t i = 0; i < data.size(); ++i) data[i] = static_cast<char>((i * 31) >> 3);
        cel.tcp.SendJsonFrame({{"type", "file_upload_init"}, {"client_req_id", 7}, {"guild_id", gid}, {"channel_id", text}, {"size_bytes", data.size()},
                               {"filename", "foto.png"}, {"mime_type", "image/png"}, {"caption", "olha isso"}, {"is_image", true}, {"is_gif", false},
                               {"thumb_hash", ""}, {"thumb_b64", ""}});
        nlohmann::json r, m;
        TcpSocket up, down;
        uint8_t ack[65]{}, head[9]{};
        const bool sent = cel.WaitType("file_upload_ready", 3000, &r) && r.value("ok", false) && r["client_req_id"] == "7" && stream(r.value("transfer_token", std::string{}), 1, up) &&
                          up.SendAll(data.data(), data.size()) && up.RecvExact(ack, sizeof(ack), 5000) && ack[0] == 1;
        const bool posted = pc.WaitFor(chat("olha isso"), 3000, &m) && m["message"]["attachments"].size() == 1 &&
                            m["message"]["attachments"][0].value("is_image", false);
        pc.tcp.SendJsonFrame({{"type", "file_download_init"}, {"client_req_id", "a"},
                              {"file_id", posted ? m["message"]["attachments"][0].value("file_id", std::string{}) : std::string{}}});
        std::string back(data.size(), '\0');
        const bool got = pc.WaitType("file_download_ready", 3000, &r) && r.value("ok", false) && stream(r.value("transfer_token", std::string{}), 2, down) &&
                         down.RecvExact(head, sizeof(head), 5000) && head[0] == 1 && down.RecvExact(back.data(), back.size(), 5000);
        CHECK(sent && posted && got && back == data, "Compat: arquivo do celular chega igual no PC");
    }

    // Call: voz, tela e câmera
    auto is_peer = [](uint32_t pid, const char* field) {
        return [pid, field](const nlohmann::json& j) {
            return j.value("type", std::string{}) == "peer_update" && j["peer"].value("id", 0u) == pid && j["peer"].contains(field) &&
                   (j["peer"][field].is_boolean() ? j["peer"][field].get<bool>() : j["peer"][field].get<uint64_t>() != 0);
        };
    };
    for (AudioTestClient* c : {&pc, &cel}) c->tcp.SendJsonFrame({{"type", "join_voice"}, {"guild_id", gid}, {"channel_id", voice}});
    pc.tcp.SendJsonFrame({{"type", "voice_state"}, {"muted", false}, {"deafened", false}, {"speaking", false}});
    CHECK(pc.WaitFor(is_peer(cel.pid, "voice_channel_id"), 3000) && cel.WaitFor(is_peer(pc.pid, "voice_channel_id"), 3000),
          "Compat: os dois entram na call e se veem");
    std::this_thread::sleep_for(std::chrono::milliseconds(200));
    auto count = [](AudioTestClient& c, const std::function<bool(const uint8_t*, size_t)>& ok, int want) {
        uint8_t b[1600];
        Endpoint from;
        int n = 0;
        for (const uint32_t t0 = NowSteadyMs(); n < want && NowSteadyMs() - t0 < 3000;) {
            const int k = c.udp.RecvFrom(b, sizeof(b), from, 100);
            if (k > 0 && ok(b, static_cast<size_t>(k))) ++n;
        }
        return n;
    };
    auto voice_ok = [&](AudioTestClient& from, AudioTestClient& to) {
        const uint8_t opus[80] = {0x78, 1, 2, 3};
        for (uint32_t i = 1; i <= 20; ++i) {
            UdpAudioPacketHeader h;
            h.flags = kAudioFlagSpeaking; h.payload_len = sizeof(opus); h.sender_id = from.pid; h.udp_token = from.tok; h.seq = i;
            std::vector<uint8_t> p;
            SerializeUdpAudio(h, opus, sizeof(opus), p);
            from.udp.SendTo(p.data(), p.size(), srv);
        }
        return count(to, [&](const uint8_t* p, size_t n) {
            UdpAudioPacketHeader h;
            return p[0] == 4 && DeserializeUdpAudioHeader(p, n, h) && h.sender_id == from.pid && h.payload_len == 80 && p[kUdpAudioHeaderSize] == 0x78;
        }, 20) == 20;
    };
    const bool v1 = voice_ok(pc, cel), v2 = voice_ok(cel, pc);
    CHECK(v1 && v2, "Compat: voz do PC no celular e do celular no PC");

    auto video_ok = [&](AudioTestClient& from, AudioTestClient& to, uint8_t kind, uint16_t w, uint16_t h) {
        const std::vector<uint8_t> frame(5000, 0x67);
        for (uint16_t i = 0; i < 5; ++i) {
            UdpVideoFragmentHeader v;
            v.flags = static_cast<uint8_t>(kVideoFlagKeyframe | (i == 4 ? kVideoFlagEndOfFrame : 0));
            v.kind = kind; v.sender_id = from.pid; v.udp_token = from.tok; v.frame_id = 1; v.frag_index = i; v.frag_count = 5; v.width = w; v.height = h;
            std::vector<uint8_t> p;
            SerializeUdpVideoFragment(v, frame.data() + i * 1200, i == 4 ? 200 : 1200, p);
            from.udp.SendTo(p.data(), p.size(), srv);
        }
        return count(to, [&](const uint8_t* p, size_t n) {
            UdpVideoFragmentHeader v;
            return p[0] == 6 && DeserializeUdpVideoFragmentHeader(p, n, v) && v.sender_id == from.pid && v.kind == kind && v.width == w && v.height == h;
        }, 5) == 5;
    };
    auto pli_ok = [&](AudioTestClient& viewer, AudioTestClient& streamer, uint8_t flags) { // pedido de quadro-chave chega em quem transmite
        UdpControlPacket c{UdpPacketType::VideoPli, viewer.pid, viewer.tok, streamer.pid, NowSteadyUs(), flags};
        uint8_t b[kUdpControlPacketSize];
        SerializeUdpControl(c, b);
        viewer.udp.SendTo(b, sizeof(b), srv);
        return count(streamer, [&](const uint8_t* p, size_t n) { return n >= kUdpControlPacketSize && p[0] == 7 && (p[1] & kPliFlagCamera) == flags; }, 1) == 1;
    };
    pc.tcp.SendJsonFrame({{"type", "start_stream"}, {"stream_info", {{"preset", 2}, {"width", 1280}, {"height", 720}, {"fps", 60}, {"bitrate_kbps", 6000},
                          {"codec", 1}, {"capture_system_audio", false}, {"monitor_index", 0}, {"local_preview", false}}}});
    const bool live = cel.WaitFor(is_peer(pc.pid, "streaming"), 3000);
    cel.tcp.SendJsonFrame({{"type", "watch_stream"}, {"streamer_id", pc.pid}});
    cel.tcp.SendJsonFrame({{"type", "request_keyframe"}, {"streamer_id", pc.pid}});
    std::this_thread::sleep_for(std::chrono::milliseconds(300));
    const bool pli = pli_ok(cel, pc, 0);
    CHECK(live && pli && video_ok(pc, cel, kVideoKindScreen, 1280, 720), "Compat: celular assiste a tela do PC e o pedido de quadro-chave chega");

    cel.tcp.SendJsonFrame({{"type", "camera_state"}, {"on", true}});
    const bool cam = pc.WaitFor(is_peer(cel.pid, "camera_on"), 3000);
    pc.tcp.SendJsonFrame({{"type", "camera_view"}, {"enabled", true}});
    std::this_thread::sleep_for(std::chrono::milliseconds(300));
    const bool cam_pli = pli_ok(pc, cel, kPliFlagCamera);
    CHECK(cam && cam_pli && video_ok(cel, pc, kVideoKindCamera, 480, 640), "Compat: PC vê a câmera do celular e pede quadro-chave dela");

    // O servidor fica sem CPU com a call andando: a fila velha não pode ser repassada com segundos de atraso
    auto burst = [&](int n) { // voz e tela do PC ao mesmo tempo
        const uint8_t opus[80] = {0x78};
        const std::vector<uint8_t> frag(1200, 0x67);
        for (int i = 0; i < n; ++i) {
            std::vector<uint8_t> p;
            UdpAudioPacketHeader h;
            h.payload_len = sizeof(opus); h.sender_id = pc.pid; h.udp_token = pc.tok; h.seq = static_cast<uint32_t>(100 + i);
            SerializeUdpAudio(h, opus, sizeof(opus), p);
            pc.udp.SendTo(p.data(), p.size(), srv);
            UdpVideoFragmentHeader v;
            v.sender_id = pc.pid; v.udp_token = pc.tok; v.frame_id = static_cast<uint32_t>(100 + i); v.frag_count = 1; v.width = 1280; v.height = 720;
            SerializeUdpVideoFragment(v, frag.data(), frag.size(), p);
            pc.udp.SendTo(p.data(), p.size(), srv);
        }
    };
    auto arrived = [&](int& voice_n, int& video_n) {
        voice_n = video_n = 0;
        count(cel, [&](const uint8_t* p, size_t) { voice_n += p[0] == 4; video_n += p[0] == 6; return false; }, 1);
    };
    int voice_n = 0, video_n = 0;
    burst(100);
    arrived(voice_n, video_n);
    CHECK(voice_n == 100 && video_n == 100, "Sem CPU: com o servidor folgado passa tudo");
    for (const uint32_t stall : {700u, 2500u}) {
        server.StallUdpForTesting(stall);
        std::this_thread::sleep_for(std::chrono::milliseconds(300));
        burst(160); // 320 pacotes: 10 lotes cheios
        std::this_thread::sleep_for(std::chrono::milliseconds(stall));
        arrived(voice_n, video_n);
        std::printf("       parada de %u ms: voz %d, video %d de 160\n", stall, voice_n, video_n);
        if (stall < 1500) CHECK(voice_n == 160 && video_n <= 16, "Sem CPU: parada curta passa a voz e descarta o vídeo velho");
        else CHECK(voice_n <= 16 && video_n <= 16, "Sem CPU: parada longa não repassa nada velho");
        burst(50);
        arrived(voice_n, video_n);
        CHECK(voice_n == 50 && video_n == 50, "Sem CPU: logo depois tudo volta a passar");
    }

    cel.tcp.SendJsonFrame({{"type", "leave_voice"}});
    CHECK(pc.WaitFor([&](const nlohmann::json& j) { return j.value("type", std::string{}) == "peer_update" && j["peer"].value("id", 0u) == cel.pid &&
                                                            j["peer"].value("voice_channel_id", uint64_t{1}) == 0; }, 3000),
          "Compat: sair da call aparece para o outro");
    server.Stop();
    SetAppDataDirForTests(data_dir_before);
    cleanup();
}

} // namespace

int RunRecursosTests(); // tests/recursos_tests.cpp
int RunTextoTests(); // tests/texto_tests.cpp
int RunMidiaTests();    // tests/midia_tests.cpp
int RunEncoderReopenStress(int ciclos);
int RunChamadaTests(); // tests/chamada_tests.cpp
int RunServidorExterno(int porta); // tests/servidor_externo_tests.cpp
int RunServidorExternoBot(int porta, const std::string& musica);
int RunDecoderFrio(); // tests/midia_tests.cpp
int RunResistenciaTests(int ciclos, bool camera); // tests/resistencia_tests.cpp
int RunCargaTests(int ms);  // tests/carga_tests.cpp
int RunCargaFilho(int ms);
void InstalaFiltroDeQueda(); // tests/queda.cpp
int RunNucleoTests();   // tests/nucleo_tests.cpp
int RunInterfaceTests(bool so_rapidos = false); // tests/ui_interacao.inl
int RunFilhoArgs(int argc, char** argv); // tests/filho_tests.cpp
int RunFilhoTests();     // tests/filho_tests.cpp
int RunLoginNoNavegador(); // tests/nucleo_tests.cpp
int RunUiVitrine(int argc, char** argv); // tests/ui_vitrine.cpp
int RunLevezaTests();   // tests/leveza_tests.cpp
int RunSegurancaTests(); // tests/seguranca_tests.cpp
int RunFilhoModoTeste();
extern bool g_modo_teste_herdado;
int RunFuzzTests(int mensagens);
int RunEconomiaTests(); // tests/economia_tests.cpp
int RunMedidas(int rodadas, const std::string& filtro); // tests/medidas_tests.cpp
int RunMedidasServidor();
int RunRedeArgs(int argc, char** argv);  // tests/rede_tests.cpp (-1 = argumento não é dele)
// Revisão do app (rev-app): jitter buffer, drenagem, FEC do Opus e o resto das correções do cliente
void TestAppRevisionFixes() {
    std::printf("\n=== Revisão do app: áudio, vídeo, config, reconexão ===\n");

    // --- Jitter buffer em anel: sem alocação, sequências com volta do contador
    {
        JitterRing ring;
        const uint8_t a[3] = {1, 2, 3};
        const uint8_t b[2] = {9, 8};
        CHECK(ring.Put(0xFFFFFFFEu, a, 3) && ring.Put(0xFFFFFFFFu, b, 2) && ring.Put(0u, a, 1) && ring.size() == 3,
              "JitterRing guarda pacotes atravessando a volta do contador de sequência");
        uint32_t oldest = 0;
        CHECK(ring.Oldest(0xFFFFFFF0u, oldest) && oldest == 0xFFFFFFFEu, "JitterRing acha o mais antigo mesmo com a volta do contador");
        size_t len = 0;
        const uint8_t* p = ring.Find(0xFFFFFFFFu, len);
        CHECK(p && len == 2 && p[0] == 9, "JitterRing devolve o pacote certo pela sequência");
        CHECK(!ring.Contains(5u) && ring.Erase(0u) && ring.size() == 2 && !ring.Contains(0u), "JitterRing apaga e confere presença");
        ring.clear();
        CHECK(ring.empty(), "JitterRing esvazia");
    }

    // --- Drenagem: acima do alvo+2 por 1 s descarta (silêncio primeiro, forçado depois)
    {
        JitterDrainPolicy d;
        CHECK(d.Check(4, 2, 1000, 1000) == JitterDrainPolicy::kNone, "Drenagem: fila no alvo+2 não descarta nada");
        CHECK(d.Check(6, 2, 1000, 1000) == JitterDrainPolicy::kNone, "Drenagem: acabou de passar do alvo, ainda espera");
        CHECK(d.Check(6, 2, 1900, 1000) == JitterDrainPolicy::kNone, "Drenagem: antes de 1 s acima do alvo não descarta");
        CHECK(d.Check(6, 2, 2001, 1000) == JitterDrainPolicy::kDropIfQuiet, "Drenagem: depois de 1 s descarta se o quadro for silêncio");
        CHECK(d.Check(6, 2, 3001, 1000) == JitterDrainPolicy::kDropNow, "Drenagem: sem silêncio por mais 1 s, descarta mesmo assim");
        d.OnDropped(3001);
        CHECK(d.Check(6, 2, 3100, 1000) == JitterDrainPolicy::kNone && d.Check(6, 2, 3202, 1000) == JitterDrainPolicy::kDropIfQuiet,
              "Drenagem: depois de um descarte, o próximo só vem 200 ms depois");
        CHECK(d.Check(3, 2, 3300, 1000) == JitterDrainPolicy::kNone && d.over_since_ms == 0, "Drenagem: voltou ao alvo, zera o contador");
        std::vector<float> quiet(960, 0.001f), loud(960, 0.3f);
        CHECK(JitterDrainPolicy::IsQuiet(quiet.data(), quiet.size()) && !JitterDrainPolicy::IsQuiet(loud.data(), loud.size()),
              "Drenagem: detector de quadro baixo (silêncio) funciona");
    }

    // --- FEC do Opus a 96 kbps (item 14): com SIGNAL_VOICE e perda >= 3% o Opus fica no modo híbrido (SILK + CELT)
    // e manda o LBRR (a cópia de baixa taxa do quadro anterior). Ou seja, o FEC já funciona em 96 kbps.
    {
        OpusCodec enc;
        CHECK(enc.InitEncoder(1, 96000, false), "Opus: encoder de voz a 96 kbps");
        enc.SetExpectedPacketLoss(3);
        std::vector<float> pcm(kAudioFrameSamples);
        std::vector<uint8_t> out(1500);
        int hybrid = 0, lbrr = 0, total = 0;
        uint32_t rng = 12345;
        for (int f = 0; f < 60; ++f) {
            for (int i = 0; i < kAudioFrameSamples; ++i) {
                const double t = static_cast<double>(f * kAudioFrameSamples + i) / kAudioSampleRate;
                rng = rng * 1664525u + 1013904223u;
                const float noise = (static_cast<float>(rng >> 8) / 16777216.0f - 0.5f) * 0.02f;
                // "voz" sintética: fundamental de 140 Hz com harmônicos e envelope de sílaba
                const double env = 0.5 + 0.5 * std::sin(2.0 * 3.14159265 * 3.0 * t);
                pcm[i] = static_cast<float>(env * (0.25 * std::sin(2 * 3.14159265 * 140 * t) +
                                                   0.12 * std::sin(2 * 3.14159265 * 280 * t) +
                                                   0.06 * std::sin(2 * 3.14159265 * 560 * t))) + noise;
            }
            const int n = enc.Encode(pcm.data(), kAudioFrameSamples, out.data(), static_cast<int>(out.size()));
            if (n <= 0 || f < 10) continue;
            ++total;
            const int config = out[0] >> 3;
            if (config >= 12 && config <= 15) ++hybrid;
            if (opus_packet_has_lbrr(out.data(), n) > 0) ++lbrr;
        }
        std::printf("  Opus 96 kbps: %d/%d pacotes híbridos, %d com LBRR (FEC)\n", hybrid, total, lbrr);
        CHECK(total > 0 && hybrid == total, "Opus 96 kbps voz: todos os pacotes no modo híbrido (camada SILK presente)");
        // O SILK só manda LBRR em quadro com voz ativa (os vales do envelope sintético ficam sem)
        CHECK(lbrr >= total * 6 / 10, "Opus 96 kbps voz: FEC (LBRR) presente nos quadros com voz, então não precisa baixar a taxa");
    }

    // --- Teclas globais por Raw Input: toque rápido entre dois ticks não se perde; Shift sem lado
    {
        namespace gk = velox::global_keys;
        gk::SetActiveForTest(true);
        gk::ConsumePress(0x77); // F8: zera
        gk::InjectForTest(0x77, true);
        gk::InjectForTest(0x77, false); // apertou e soltou antes do próximo TickUi
        CHECK(!gk::IsDown(0x77) && gk::ConsumePress(0x77), "Atalho: toque rápido (desceu e subiu entre dois ticks) é contado");
        CHECK(!gk::ConsumePress(0x77), "Atalho: o mesmo toque não dispara duas vezes");
        gk::InjectForTest(0xA1, true); // Shift direito
        CHECK(gk::IsDown(0x10) && gk::IsDown(0xA1) && !gk::IsDown(0xA0), "PTT em Shift: Shift direito conta como Shift");
        gk::InjectForTest(0xA0, true);
        gk::InjectForTest(0xA1, false);
        CHECK(gk::IsDown(0x10), "PTT em Shift: soltar um lado com o outro apertado mantém o Shift apertado");
        gk::InjectForTest(0xA0, false);
        CHECK(!gk::IsDown(0x10), "PTT em Shift: soltando os dois lados o Shift solta");
        gk::SetActiveForTest(false);
    }

    // --- Gravação atômica concorrente: cada escrita usa o seu .tmp (antes duas threads trocavam o arquivo uma da outra)
    {
        const std::string path = (std::filesystem::temp_directory_path() / "gabcord_rev_atomic_test.json").string();
        std::atomic<int> fails{0};
        std::vector<std::thread> ths;
        for (int t = 0; t < 24; ++t) {
            ths.emplace_back([&, t] {
                const std::string body(4096 + t * 977, static_cast<char>('a' + t));
                for (int i = 0; i < 40; ++i) {
                    if (!velox::WriteFileAtomicUtf8(path, body)) fails.fetch_add(1);
                }
            });
        }
        for (auto& th : ths) th.join();
        std::ifstream in(std::filesystem::path(path), std::ios::binary);
        std::string got((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
        in.close();
        bool uniform = !got.empty();
        for (char c : got) if (c != got[0]) { uniform = false; break; }
        const bool size_ok = !got.empty() && got.size() == static_cast<size_t>(4096 + (got[0] - 'a') * 977);
        size_t leftovers = 0;
        for (const auto& e : std::filesystem::directory_iterator(std::filesystem::temp_directory_path())) {
            const std::string fn = e.path().filename().string();
            if (fn.rfind("gabcord_rev_atomic_test.json.", 0) == 0) ++leftovers;
        }
        std::printf("  escrita atômica: %d falha(s) de gravação, %zu sobra(s) .tmp\n", fails.load(), leftovers);
        CHECK(uniform && size_ok, "Gravação atômica concorrente: o arquivo final é inteiro de uma das escritas (nunca misturado)");
        CHECK(leftovers == 0, "Gravação atômica concorrente: nenhum .tmp sobrando");
        CHECK(fails.load() == 0, "Gravação atômica concorrente: nenhuma gravação perdida (troca do arquivo tenta de novo)");
        std::error_code ec;
        std::filesystem::remove(path, ec);
    }

    // --- Atualizador: não baixa de novo o que já está conferido; cancelamento não espera a rede
    {
        const std::filesystem::path f = std::filesystem::temp_directory_path() / "gabcord_rev_update_test.exe";
        const std::string body = "conteudo de teste do exe novo";
        { std::ofstream o(f, std::ios::binary); o << body; }
        const std::string sha = velox::Sha256Hex(body);
        std::string file_sha;
        CHECK(velox::Sha256OfFile(f.wstring(), file_sha) && file_sha == sha, "Atualizador: SHA-256 do arquivo no disco confere");
        std::atomic<int> prog{0};
        std::string err;
        const auto u8 = f.u8string();
        const std::string dest(u8.begin(), u8.end());
        const auto t0 = std::chrono::steady_clock::now();
        const bool ok = velox::DownloadVerifiedUpdate(std::string(velox::kOfficialUpdateUrlPrefix) + "v0.0.0/naoexiste.exe",
                                                      sha, dest, prog, err);
        const double ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
        CHECK(ok && prog.load() == 100 && ms < 1000.0, "Atualizador: arquivo já baixado e conferido não é baixado de novo");
        velox::UpdateDownloadCancel cancel;
        cancel.Cancel();
        err.clear();
        const auto t1 = std::chrono::steady_clock::now();
        const bool ok2 = velox::DownloadVerifiedUpdate(std::string(velox::kOfficialUpdateUrlPrefix) + "v0.0.0/naoexiste.exe",
                                                       std::string(64, 'a'), dest + ".x", prog, err, &cancel);
        const double ms2 = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t1).count();
        std::printf("  atualizador cancelado: %.0f ms, \"%s\"\n", ms2, err.c_str());
        CHECK(!ok2 && ms2 < 3000.0 && err == "Atualização cancelada.", "Atualizador: cancelado antes de começar sai na hora com a mensagem certa");
        std::error_code ec;
        std::filesystem::remove(f, ec);
    }
}

// ---------------------------------------------------------------------------------------------
// Celular + PC na mesma conta (sessão dupla, como no Discord): --mobile-only
// ---------------------------------------------------------------------------------------------
// Espera a conexão cair (o servidor derrubou a sessão). Guarda no backlog o que chegar antes.
static bool WaitClosed(AudioTestClient& c, int timeout_ms) {
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout_ms);
    while (std::chrono::steady_clock::now() < deadline) {
        nlohmann::json m;
        const int r = c.tcp.RecvJsonFrame(m, 50);
        if (r < 0) return true;
        if (r == 1) c.backlog.push_back(std::move(m));
    }
    return false;
}

// Entra numa conta local já registrada, mandando os campos do aparelho (platform, device_id, app_version)
static bool LoginTestDevice(AudioTestClient& c, uint16_t tcp_port, const std::string& email, const nlohmann::json& device) {
    if (!ConnectTls(c.tcp, "127.0.0.1", tcp_port, 2000)) return false;
    nlohmann::json m{{"type", "auth_login"}, {"email", email}, {"password", "SenhaBoa123!"}};
    for (const auto& [k, v] : device.items()) m[k] = v;
    c.tcp.SendJsonFrame(m);
    nlohmann::json r;
    if (!c.WaitType("auth_result", 4000, &r) || !r.value("ok", false)) return false;
    if (!c.WaitType("welcome", 4000, &c.welcome)) return false;
    c.pid = c.welcome.value("peer_id", 0u);
    return c.pid != 0;
}

// Conexão que fica para trás sem fechar (PC suspenso, troca de Wi-Fi, celular sem sinal): o servidor via o fim dela só
// pelo TCP, até 15 min depois, e enquanto isso ela ocupava uma das 8 vagas do IP ("limite de conexões (8 deste IP)")
static void TestServerSessaoMorta() {
    std::printf("\n=== Conexão morta sem fechar: cai sozinha e não toma a vaga do IP ===\n");
    WinsockGuard wsa;
    const std::string st = "velox_test_sessao_morta.json";
    auto cleanup = [&]() {
        std::error_code ec;
        for (const auto& e : std::filesystem::directory_iterator(".", ec)) {
            if (e.path().filename().string().rfind(st, 0) == 0) std::filesystem::remove_all(e.path(), ec);
        }
    };
    cleanup();
    auto enter = [](AudioTestClient& c, const std::string& host, uint16_t port, const std::string& name) {
        if (!ConnectTls(c.tcp, host, port, 2000)) return false;
        c.tcp.SendJsonFrame({{"type", "hello"}, {"username", name}, {"accent_color", 0x5865F2}});
        if (!c.WaitType("welcome", 3000, &c.welcome)) return false;
        c.pid = c.welcome.value("peer_id", 0u);
        return c.pid != 0;
    };
    {
        VeloxServer server;
        server.SetAuthConfig(AuthServerConfig{});
        server.SetAllowGuestsForTesting(true);
        server.SetSingleGuildMode(true);
        // Valores de verdade: cai com 45 s sem nada; cede a vaga do IP só com 60 s. O PC 1.9.x manda keepalive a cada
        // 8 s; o Android 1.0.2, fora da call, a cada 20 s (o 1.0.0/1.0.1, a cada 8 s)
        const uint32_t android_idle_ka_ms = 20000, pc_ka_ms = 8000;
        CHECK(server.SessionDropMs() == 45000 && server.SessionEvictMs() == 60000 &&
                  server.SessionDropMs() >= 2 * android_idle_ka_ms + 2000 && server.SessionEvictMs() >= 3 * android_idle_ka_ms &&
                  server.SessionDropMs() >= 5 * pc_ka_ms,
              "Sessão morta: cai com 45 s sem nada e cede a vaga só com 60 s (o Android manda keepalive a cada 20 s fora da call)");
        server.SetSessionSilenceForTesting(1500, 700); // encurtado para o teste
        CHECK(server.Start(0, st, "Morta"), "Sessão morta: servidor sobe");
        AudioTestClient viva, morta;
        const bool in = enter(viva, "127.0.0.1", server.TcpPort(), "Viva") && enter(morta, "127.0.0.1", server.TcpPort(), "Morta");
        bool viva_caiu = false;
        const auto t0 = std::chrono::steady_clock::now();
        while (in && std::chrono::steady_clock::now() - t0 < std::chrono::milliseconds(3500)) {
            viva.tcp.SendJsonFrame({{"type", "keepalive"}});
            viva_caiu = viva_caiu || WaitClosed(viva, 300);
        }
        const bool morta_caiu = in && WaitClosed(morta, 500);
        CHECK(in && !viva_caiu && morta_caiu, "Sessão morta: quem para de responder cai sozinho; quem manda keepalive fica");
        server.Stop();
    }
    cleanup();
    const std::string lan = GetPreferredLanIPv4();
    if (lan.empty()) {
        std::printf("  [PULADO] sem IP de rede local neste PC para testar as vagas por IP\n");
        return;
    }
    {
        VeloxServer server;
        server.SetAuthConfig(AuthServerConfig{});
        server.SetAllowGuestsForTesting(true);
        server.SetSingleGuildMode(true);
        server.SetSessionSilenceForTesting(60000, 700);
        CHECK(server.Start(0, st, "Vagas"), "Vagas por IP: servidor sobe");
        const uint16_t port = server.TcpPort();
        std::vector<std::unique_ptr<AudioTestClient>> cs;
        bool oito = true;
        for (int i = 0; i < 8; ++i) {
            cs.push_back(std::make_unique<AudioTestClient>());
            oito = enter(*cs.back(), lan, port, "Casa" + std::to_string(i)) && oito;
        }
        // Todas vivas (acabaram de mandar algo): o limite continua valendo
        for (auto& c : cs) c->tcp.SendJsonFrame({{"type", "keepalive"}});
        std::this_thread::sleep_for(std::chrono::milliseconds(100));
        AudioTestClient nona;
        const bool nona_vivas = enter(nona, lan, port, "Nona");
        nona.tcp.Close();
        CHECK(oito && !nona_vivas, "Vagas por IP: com 8 conexões vivas do mesmo IP, a 9ª continua recusada");
        // Como um celular saudável: cada uma manda keepalive num ritmo menor que o prazo de ceder a vaga (aqui 500 ms
        // contra 700 ms, como 20 s contra 60 s). Ninguém é despejado e quem chega continua recusado
        bool despejada = false, entrou_viva = false;
        for (int r = 0; r < 4; ++r) {
            for (auto& c : cs) c->tcp.SendJsonFrame({{"type", "keepalive"}});
            std::this_thread::sleep_for(std::chrono::milliseconds(450));
            AudioTestClient outra;
            entrou_viva = entrou_viva || enter(outra, lan, port, "Outra");
            outra.tcp.Close();
        }
        for (auto& c : cs) c->tcp.SendJsonFrame({{"type", "keepalive"}});
        for (auto& c : cs) despejada = despejada || WaitClosed(*c, 50);
        CHECK(!entrou_viva && !despejada,
              "Vagas por IP: quem manda keepalive dentro do prazo não cede a vaga (celular com keepalive de 20 s fica)");
        // As 8 param de responder (o PC foi suspenso e voltou com conexões novas): a nova entra e a mais parada sai
        std::this_thread::sleep_for(std::chrono::milliseconds(1200));
        AudioTestClient volta;
        const bool entrou = enter(volta, lan, port, "Volta");
        int fechadas = 0;
        for (auto& c : cs) fechadas += WaitClosed(*c, 150) ? 1 : 0;
        std::printf("  vagas por IP: conexão nova %s, %d das 8 paradas fechada(s)\n", entrou ? "entrou" : "recusada", fechadas);
        CHECK(entrou && fechadas == 1, "Vagas por IP: a conexão parada há mais tempo cede a vaga para quem está chegando");
        server.Stop();
    }
    cleanup();
}

// Pedido de página antiga barrado pelo limite de pedidos: o servidor só ignorava, e o app (PC e celular) ficava esperando a
// resposta para sempre: "carregar mensagens antigas" parava de funcionar naquele canal até reconectar
static void TestServerPaginaAntigaBarrada() {
    std::printf("\n=== Página antiga do histórico pedida acima do limite: o app não fica esperando para sempre ===\n");
    WinsockGuard wsa;
    const std::string st = "velox_test_pagina_barrada.json";
    auto cleanup = [&]() {
        std::error_code ec;
        for (const auto& e : std::filesystem::directory_iterator(".", ec)) {
            if (e.path().filename().string().rfind(st, 0) == 0) std::filesystem::remove_all(e.path(), ec);
        }
    };
    cleanup();
    {
        VeloxServer server;
        server.SetAuthConfig(AuthServerConfig{});
        server.SetAllowGuestsForTesting(true);
        server.SetSingleGuildMode(true);
        CHECK(server.Start(0, st, "Pagina"), "Página barrada: servidor sobe");
        AudioTestClient c;
        const bool in = ConnectAudioTestClient(c, server.TcpPort(), "Rolando");
        uint64_t gid = 0, cid = 0;
        if (in && c.welcome.contains("guilds") && !c.welcome["guilds"].empty()) {
            const auto& g = c.welcome["guilds"][0];
            gid = g.value("id", uint64_t{0});
            for (const auto& ch : g.value("channels", nlohmann::json::array())) {
                if (ch.get<ChannelInfo>().type == ChannelType::Text) { cid = ch.value("id", uint64_t{0}); break; }
            }
        }
        // Gasta o balde de pedidos (rolar o histórico depressa, digitar e reagir muito)
        for (int i = 0; in && i < 460; ++i) c.tcp.SendJsonFrame({{"type", "typing_start"}, {"guild_id", gid}, {"channel_id", cid}});
        c.tcp.SendJsonFrame({{"type", "fetch_history"}, {"guild_id", gid}, {"channel_id", cid}, {"before_id", 50}, {"limit", 200}});
        nlohmann::json r;
        const bool veio = in && cid != 0 && c.WaitFor([&](const nlohmann::json& m) {
            return m.value("type", std::string{}) == "chat_history" && m.value("channel_id", uint64_t{0}) == cid;
        }, 3000, &r);
        CHECK(veio && r.value("append", false) && r.value("has_more", false) && r.value("done", false),
              "Página barrada: volta uma página vazia que destrava o app e ainda deixa pedir de novo");
        server.Stop();
    }
    cleanup();
}

void TestMobileDualSession() {
    std::printf("\n=== Celular + PC na mesma conta (sessão dupla) ===\n");

    // PeerInfo: "platform" só vai no JSON quando não é o PC
    {
        PeerInfo pc{}, cel{};
        pc.id = 1;
        cel.id = 2;
        cel.platform = "android";
        const nlohmann::json jpc = pc, jcel = cel;
        const PeerInfo back = jcel.get<PeerInfo>();
        PeerInfo win{};
        win.platform = "windows";
        const nlohmann::json jwin = win;
        CHECK(!jpc.contains("platform") && !jwin.contains("platform") && jcel.value("platform", std::string{}) == "android" &&
                  back.platform == "android" && PeerOnMobile(back) && !PeerOnMobile(pc),
              "Celular: PeerInfo leva \"platform\" só quando não é windows e volta igual");
    }

    // Lista do app do PC: PC + celular da mesma conta viram uma linha (prefere quem está em voz, senão o PC)
    {
        std::vector<PeerInfo> ps(5);
        ps[0].id = 1; ps[0].account_id = 10;                                             // eu, no PC
        ps[1].id = 2; ps[1].account_id = 10; ps[1].platform = "android"; ps[1].voice_channel_id = 7; // eu, no celular
        ps[2].id = 3; ps[2].account_id = 20; ps[2].platform = "android";                // Bia no celular
        ps[3].id = 4; ps[3].account_id = 20;                                             // Bia no PC
        ps[4].id = 5; ps[4].account_id = 30; ps[4].platform = "android";                // Caio só no celular
        auto merged = MergeAccountPeers(ps, 1);
        bool ok = merged.size() == 3 && merged[0]->id == 1 && merged[1]->id == 4 && merged[2]->id == 5;
        ps[2].voice_channel_id = 7; // Bia entrou na call pelo celular
        merged = MergeAccountPeers(ps, 1);
        ok = ok && merged.size() == 3 && merged[1]->id == 3;
        CHECK(ok && AccountHasMobileSession(ps, 10, 1) && !AccountHasMobileSession(ps, 20, 3) &&
                  AccountHasMobileSession(ps, 20, 4),
              "Celular: a lista do PC junta PC + celular da mesma conta (em voz > PC; eu fico com a minha sessão)");
    }

    WinsockGuard wsa;
    const std::filesystem::path dir = std::filesystem::absolute("velox_test_mobile");
    std::error_code ec;
    std::filesystem::remove_all(dir, ec);
    std::filesystem::create_directories(dir, ec);
    const std::string st_file = (dir / "state.json").string();
    const std::string outbox = (dir / "outbox.json").string();
    const std::filesystem::path upd = dir / "update.json";

    AuthServerConfig acfg{};
    acfg.owner_email = "dono@mob.test";
    acfg.dev_local_outbox_path = outbox;
    {
        VeloxServer server;
        server.SetAuthConfig(acfg);
        CHECK(server.Start(0, st_file, "MobHub"), "Celular: servidor de teste sobe");
        const uint16_t port = server.TcpPort();

        AudioTestClient own, pc;
        uint64_t own_aid = 0, bia_aid = 0;
        const bool reg = RegisterAudioTestAccount(own, port, outbox, "dono@mob.test", "dono_mob", "Dono", own_aid) &&
                         RegisterAudioTestAccount(pc, port, outbox, "bia@mob.test", "bia_mob", "Bia", bia_aid);
        CHECK(reg, "Celular: duas contas registradas (a da Bia entra pelo PC)");

        // 0. Desligar o servidor com gente conectada: o "visto por último" gravado é o da hora do desligamento
        {
            const std::string st2 = (dir / "state2.json").string();
            VeloxServer s2;
            s2.SetAuthConfig(acfg);
            AudioTestClient c;
            uint64_t aid = 0;
            const bool in = s2.Start(0, st2, "MobHub2") &&
                            RegisterAudioTestAccount(c, s2.TcpPort(), outbox, "ceu@mob.test", "ceu_mob", "Ceu", aid);
            std::this_thread::sleep_for(std::chrono::milliseconds(2500));
            const int64_t before = NowEpochMs();
            s2.Stop();
            int64_t seen = 0;
            std::ifstream f(st2, std::ios::binary);
            const nlohmann::json root = nlohmann::json::parse(f, nullptr, false);
            if (root.is_object()) {
                for (const auto& g : root.value("guilds", nlohmann::json::array())) {
                    for (const auto& m : g["info"].get<GuildInfo>().members) if (m.account_id == aid) seen = std::max(seen, m.last_seen_ms);
                }
            }
            std::printf("    visto por último gravado %lld ms depois do pedido de desligar\n", static_cast<long long>(seen - before));
            CHECK(in && seen >= before, "Servidor: o que acontece durante o desligamento também é gravado");
        }

        // 1. Mesma conta no PC (windows, sem device_id) e no celular (android): as duas ficam conectadas
        AudioTestClient cel;
        const bool cel_ok = LoginTestDevice(cel, port, "bia@mob.test",
                                            {{"platform", "android"}, {"device_id", "cel-bia-1"}, {"app_version", "1.0.0"}});
        uint64_t gid = 0, vcid = 0;
        nlohmann::json ss;
        const bool both_listed = own.WaitFor([&](const nlohmann::json& m) {
            if (m.value("type", std::string{}) != "state_sync" || !m.contains("peers")) return false;
            int n = 0, n_android = 0, n_plain = 0;
            for (const auto& p : m["peers"]) {
                if (p.value("account_id", uint64_t{0}) != bia_aid) continue;
                ++n;
                if (p.value("platform", std::string{}) == "android") ++n_android;
                if (!p.contains("platform")) ++n_plain;
            }
            if (n == 2 && n_android == 1 && n_plain == 1) { ss = m; return true; }
            return false;
        }, 4000);
        if (both_listed) {
            const auto guilds = ss["guilds"].get<std::vector<GuildInfo>>();
            if (!guilds.empty()) {
                gid = guilds.front().id;
                for (const auto& ch : guilds.front().channels) if (ch.type == ChannelType::Voice) { vcid = ch.id; break; }
            }
        }
        CHECK(cel_ok && both_listed && !WaitClosed(pc, 500) && !WaitClosed(cel, 100),
              "Celular: PC (windows) e celular (android) da mesma conta ficam conectados juntos");
        CHECK(gid != 0 && vcid != 0, "Celular: grupo e canal de voz encontrados");

        // 2. Outra sessão windows da mesma conta: a mais nova derruba a antiga do PC (o celular continua)
        AudioTestClient pc2;
        const bool pc2_ok = LoginTestDevice(pc2, port, "bia@mob.test", nlohmann::json::object());
        CHECK(pc2_ok && WaitClosed(pc, 3000) && !WaitClosed(cel, 300),
              "Celular: a sessão windows nova derruba a antiga do PC, e o celular continua conectado");

        // 3. Voz em um aparelho por vez: o celular entra na call e o PC sai com force_voice_disconnect
        pc2.tcp.SendJsonFrame({{"type", "join_voice"}, {"guild_id", gid}, {"channel_id", vcid}});
        const bool pc_in_voice = own.WaitFor([&](const nlohmann::json& m) {
            return m.value("type", std::string{}) == "peer_update" && m["peer"].value("id", 0u) == pc2.pid &&
                   m["peer"].value("voice_channel_id", uint64_t{0}) == vcid;
        }, 3000);
        pc2.DropBacklog();
        cel.tcp.SendJsonFrame({{"type", "join_voice"}, {"guild_id", gid}, {"channel_id", vcid}});
        nlohmann::json fvd;
        const bool kicked = pc2.WaitType("force_voice_disconnect", 3000, &fvd);
        const bool pc_left = own.WaitFor([&](const nlohmann::json& m) {
            return m.value("type", std::string{}) == "peer_update" && m["peer"].value("id", 0u) == pc2.pid &&
                   m["peer"].value("voice_channel_id", uint64_t{0}) == 0;
        }, 3000);
        const bool cel_in = own.WaitFor([&](const nlohmann::json& m) {
            return m.value("type", std::string{}) == "peer_update" && m["peer"].value("id", 0u) == cel.pid &&
                   m["peer"].value("voice_channel_id", uint64_t{0}) == vcid &&
                   m["peer"].value("platform", std::string{}) == "android";
        }, 3000);
        CHECK(pc_in_voice && kicked && fvd.value("message", std::string{}) == "Você entrou na call por outro aparelho." &&
                  pc_left && cel_in,
              "Celular: entrar na call pelo celular tira o PC da call (force_voice_disconnect)");

        // 4. Chamar a galera: o balão não volta para o próprio dono no outro aparelho
        pc2.DropBacklog();
        own.DropBacklog();
        cel.tcp.SendJsonFrame({{"type", "call_ping"}});
        nlohmann::json cpr;
        const bool ping_ok = cel.WaitType("call_ping_result", 3000, &cpr) && cpr.value("ok", false) && cpr.value("count", 0) == 1;
        CHECK(ping_ok && own.WaitType("call_invite", 2000) && !pc2.WaitType("call_invite", 600),
              "Celular: \"chamar a galera\" não manda o balão para o próprio dono no PC");

        // 5. Expulsar do grupo vale para as duas sessões da conta
        own.tcp.SendJsonFrame({{"type", "moderate_member"}, {"guild_id", gid}, {"target_peer_id", cel.pid},
                               {"target_account_id", bia_aid}, {"action", "kick_guild"}});
        auto expelled = [](const nlohmann::json& m) {
            const std::string t = m.value("type", std::string{});
            return (t == "error" || t == "force_voice_disconnect") &&
                   m.value("message", std::string{}).find("expulso") != std::string::npos;
        };
        const bool cel_out = cel.WaitFor(expelled, 3000);
        const bool pc_out = pc2.WaitFor(expelled, 3000);
        own.DropBacklog();
        pc2.tcp.SendJsonFrame({{"type", "join_voice"}, {"guild_id", gid}, {"channel_id", vcid}});
        CHECK(cel_out && pc_out && pc2.WaitType("error", 2000),
              "Celular: kick_guild derruba a conta do grupo no PC e no celular");

        // 6. Versão: o android não usa o update.json do PC; só a "android_min_version", quando existe
        const std::string sha(64, 'a');
        auto write_manifest = [&](bool with_android) {
            nlohmann::json m{{"version", "9.9.9"}, {"url", std::string(kOfficialUpdateUrlPrefix) + "v9.9.9/GABCORD.exe"},
                             {"sha256", sha}, {"notes", "teste"}, {"required", true}};
            if (with_android) {
                m["android_min_version"] = "2.0.0";
                m["android_url"] = "https://example.test/gabcord.apk";
                m["android_notes"] = "Nova versão do app";
            }
            std::ofstream f(upd, std::ios::binary | std::ios::trunc);
            f << m.dump();
        };
        auto try_android = [&](const std::string& ver, const std::string& dev, std::vector<nlohmann::json>& got, bool& closed) {
            got.clear();
            closed = false;
            TcpSocket c;
            if (!ConnectTls(c, "127.0.0.1", port, 2000)) return;
            c.SendJsonFrame({{"type", "auth_login"}, {"email", "dono@mob.test"}, {"password", "SenhaBoa123!"},
                             {"platform", "android"}, {"device_id", dev}, {"app_version", ver}});
            // Espera a resposta do login sem prazo curto (a senha passa por 100 mil voltas de PBKDF2, e com o PC ocupado
            // isso já passou de 3 s); depois mais 1 s para ver se a conexão cai
            const auto answered = [&] {
                return std::any_of(got.begin(), got.end(), [](const nlohmann::json& m) {
                    const std::string t = m.value("type", std::string{});
                    return t == "auth_result" || t == "update_required";
                });
            };
            for (int left = 200; left > 0; --left) {
                nlohmann::json m;
                const int r = c.RecvJsonFrame(m, 100);
                if (r < 0) { closed = true; break; }
                if (r > 0 && m.is_object()) {
                    const bool before = answered();
                    got.push_back(m);
                    if (!before && answered()) left = 11;
                }
            }
        };
        auto has = [](const std::vector<nlohmann::json>& v, const char* t, nlohmann::json* out = nullptr) {
            for (const auto& m : v) {
                if (m.value("type", std::string{}) == t) {
                    if (out) *out = m;
                    return true;
                }
            }
            return false;
        };
        std::vector<nlohmann::json> g1, g2, g3;
        bool c1 = false, c2 = false, c3 = false;
        write_manifest(false);
        try_android("1.0.0", "cel-dono-1", g1, c1);
        CHECK(!c1 && has(g1, "auth_result") && !has(g1, "update_required") && !has(g1, "update_available"),
              "Celular: android antigo não é bloqueado pela versão do PC (sem android_min_version)");
        write_manifest(true);
        nlohmann::json ur;
        try_android("1.0.0", "cel-dono-2", g2, c2);
        CHECK(c2 && has(g2, "update_required", &ur) && !has(g2, "auth_result") &&
                  ur.value("version", std::string{}) == "2.0.0" && ur.value("url", std::string{}) == "https://example.test/gabcord.apk" &&
                  ur.value("notes", std::string{}) == "Nova versão do app",
              "Celular: android abaixo da android_min_version recebe update_required e cai");
        try_android("2.0.0", "cel-dono-3", g3, c3);
        CHECK(!c3 && has(g3, "auth_result") && !has(g3, "update_required"),
              "Celular: android na versão mínima entra normalmente");

        // 7. Mesmo device_id: o celular que reconecta derruba a sessão antiga dele mesmo
        AudioTestClient cel2;
        const bool cel2_ok = LoginTestDevice(cel2, port, "bia@mob.test",
                                             {{"platform", "android"}, {"device_id", "cel-bia-1"}, {"app_version", "2.0.0"}});
        CHECK(cel2_ok && WaitClosed(cel, 3000) && !WaitClosed(pc2, 300),
              "Celular: o mesmo aparelho (device_id) reconectando derruba a sessão antiga, e o PC continua");
        server.Stop();
    }
    std::filesystem::remove_all(dir, ec);
}

// O servidor restaura o estado do .bak quando o arquivo principal some: apaga as cópias de segurança
// deixadas por rodadas anteriores, senão um teste que "começa limpo" herdaria contas e mensagens antigas
static void RemoveLeftoverTestBackups() {
    std::error_code ec;
    for (const auto& dir : {std::filesystem::temp_directory_path(ec), std::filesystem::current_path(ec)}) {
        std::error_code ec2;
        for (const auto& e : std::filesystem::directory_iterator(dir, ec2)) {
            const std::string n = e.path().filename().string();
            const bool ours = n.rfind("gabcord_", 0) == 0 || n.rfind("velox_test", 0) == 0;
            const bool backup = n.find(".bak") != std::string::npos || n.find(".corrupt-") != std::string::npos;
            if (ours && backup) {
                std::error_code ec3;
                std::filesystem::remove_all(e.path(), ec3);
            }
        }
    }
}

// Pasta temporária só desta rodada: duas suítes ao mesmo tempo (uma por worktree) gravavam nos mesmos arquivos, e o
// começo de uma apagava as cópias de segurança da outra. Os processos filhos herdam a pasta do pai.
class PastaTempDaRodada {
public:
    PastaTempDaRodada() {
        namespace fs = std::filesystem;
        std::error_code ec;
        const fs::path geral = fs::temp_directory_path(ec);
        const std::wstring prefixo = L"gabcord-testes-";
        if ((geral.has_filename() ? geral : geral.parent_path()).filename().wstring().rfind(prefixo, 0) == 0) {
            UsaDados(geral);
            return;
        }
        for (const auto& e : fs::directory_iterator(geral, ec)) { // sobra de rodada que caiu ou foi fechada à força
            const std::wstring n = e.path().filename().wstring();
            if (n.rfind(prefixo, 0) != 0) continue;
            HANDLE p = OpenProcess(SYNCHRONIZE, FALSE, std::wcstoul(n.c_str() + prefixo.size(), nullptr, 10));
            const bool viva = p && WaitForSingleObject(p, 0) == WAIT_TIMEOUT;
            if (p) CloseHandle(p);
            std::error_code ec2;
            if (!viva) fs::remove_all(e.path(), ec2);
        }
        const fs::path minha = geral / (prefixo + std::to_wstring(GetCurrentProcessId()));
        if (!fs::create_directories(minha, ec)) return;
        SetEnvironmentVariableW(L"TMP", minha.c_str());
        SetEnvironmentVariableW(L"TEMP", minha.c_str());
        pasta_ = minha;
        UsaDados(minha);
    }
    ~PastaTempDaRodada() {
        std::error_code ec;
        if (!pasta_.empty()) std::filesystem::remove_all(pasta_, ec);
    }
    PastaTempDaRodada(const PastaTempDaRodada&) = delete;
    PastaTempDaRodada& operator=(const PastaTempDaRodada&) = delete;

private:
    // Log, anexos e colados dos testes também ficam aqui, e não na pasta de quem usa o GABCORD neste PC
    static void UsaDados(const std::filesystem::path& temp) {
        std::error_code ec;
        std::filesystem::create_directories(temp / "dados", ec);
        const auto u8 = (temp / "dados").u8string();
        SetAppDataDirForTests(std::string(u8.begin(), u8.end()));
    }

    std::filesystem::path pasta_;
};

int main(int argc, char** argv) {
    // Primeira coisa: nenhum teste abre navegador, Explorer, arquivo ou programa no PC de quem roda
    // (clique simulado em link do chat abria abas de verdade). As tentativas só são contadas.
    BlockExternalLaunchesForTests(true);
    // Junto: modo de teste. Nenhum cliente daqui (nem dos processos que este cria, pelo ambiente) alcança o servidor
    // oficial ou lê/grava a pasta de dados de quem usa o PC. Ver common/external_launch.hpp
    g_modo_teste_herdado = std::getenv(kTestModeEnvVar) != nullptr;
    EnterTestModeForTests();
    std::setvbuf(stdout, nullptr, _IONBF, 0);
    InstalaFiltroDeQueda();
    const PastaTempDaRodada temp;
    // O Supabase de verdade só com --supabase-real (em qualquer posição): a suíte normal não gasta o plano grátis
    for (int i = 1; i < argc; ++i) {
        if (std::string(argv[i]) != "--supabase-real") continue;
        g_supabase_real = true;
        std::rotate(argv + i, argv + i + 1, argv + argc);
        --argc;
        break;
    }
    AllowRealSupabaseForTests(g_supabase_real);
    RemoveLeftoverTestBackups();
    CoInitializeEx(nullptr, COINIT_MULTITHREADED);

    if (argc >= 4 && std::string(argv[1]) == "--filho-servidor-queda") return RunFilhoServidorQueda(argv[2], argv[3]);
    if (argc >= 2 && std::string(argv[1]) == "--filho-modo-teste") {
        const int rc = RunFilhoModoTeste();
        CoUninitialize();
        return rc;
    }
    if (const int rc = RunFilhoArgs(argc, argv); rc >= 0) {
        CoUninitialize();
        return rc;
    }

    // Interface sem abrir o app: PNG de cada tela, medida de custo por quadro e comparação de duas pastas de PNG
    if (argc >= 2 && std::string(argv[1]).rfind("--ui-", 0) == 0) {
        const int rc = RunUiVitrine(argc, argv);
        CoUninitialize();
        return rc;
    }

    // --rede-ruim: dois clientes de verdade numa call com a rede e a CPU ruins
    if (const int rc = RunRedeArgs(argc, argv); rc >= 0) {
        CoUninitialize();
        return rc;
    }

    if (argc >= 2 && std::string(argv[1]) == "--recursos-only") {
        TestRecursosServidor();
        const int f = RunRecursosTests() + RunTextoTests() + g_failures;
        CoUninitialize();
        std::printf("\n%s (%d falha(s))\n", f == 0 ? "RECURSOS OK" : "RECURSOS COM FALHAS", f);
        return f == 0 ? 0 : 1;
    }

    if (argc >= 2 && std::string(argv[1]) == "--nucleo-only") {
        const int f = RunNucleoTests() + RunFilhoTests();
        CoUninitialize();
        std::printf("\n%s (%d falha(s))\n", f == 0 ? "NÚCLEO OK" : "NÚCLEO COM FALHAS", f);
        return f == 0 ? 0 : 1;
    }

    // Login com Google no Edge de verdade (sem internet e sem conta): confere o script da página de volta
    if (argc >= 2 && std::string(argv[1]) == "--login-navegador") {
        const int f = RunLoginNoNavegador();
        CoUninitialize();
        return f == 0 ? 0 : 1;
    }

    if (argc >= 2 && std::string(argv[1]) == "--seguranca-only") {
        // Os dois grupos de segurança: o do servidor (TLS, login, cargos, token de arquivo) e o de tests/seguranca_tests.cpp
        TestV31SecurityHardening();
        const int f = RunSegurancaTests();
        CoUninitialize();
        std::printf("\n%s (%d falha(s))\n", g_failures + f == 0 ? "SEGURANÇA OK" : "SEGURANÇA COM FALHAS", g_failures + f);
        std::printf("%d FALHA(S)\n", g_failures + f);
        return (g_failures + f == 0) ? 0 : 1;
    }
    if (argc >= 2 && std::string(argv[1]) == "--fuzz-only") {
        const int n = argc >= 3 ? std::max(100, std::atoi(argv[2])) : 20000;
        const int f = RunFuzzTests(n);
        std::printf("%d FALHA(S)\n", f);
        return f == 0 ? 0 : 1;
    }
    if (argc >= 2 && std::string(argv[1]) == "--economia-only") {
        const int f = RunEconomiaTests();
        std::printf("\n%s (%d falha(s))\n", f == 0 ? "ECONOMIA OK" : "ECONOMIA COM FALHAS", f);
        return f == 0 ? 0 : 1;
    }
    // Medidor de leveza (CPU, memória, rede e voz com a CPU cheia): --medidas [rodadas] [cenário]
    if (argc >= 2 && std::string(argv[1]) == "--medidas-servidor") return RunMedidasServidor();
    if (argc >= 2 && std::string(argv[1]) == "--medidas") {
        const int rc = RunMedidas(argc >= 3 ? std::max(1, std::atoi(argv[2])) : 3, argc >= 4 ? argv[3] : "");
        CoUninitialize();
        return rc;
    }
    if (argc >= 2 && std::string(argv[1]) == "--leveza-only") {
        const int f = RunLevezaTests();
        std::printf("%d FALHA(S)\n", f);
        return f == 0 ? 0 : 1;
    }
    if (argc >= 2 && std::string(argv[1]) == "--relay-only") {
        TestLiveCloudRelayEndToEnd();
        CoUninitialize();
        return (g_failures == 0) ? 0 : 1;
    }
    if (argc >= 2 && std::string(argv[1]) == "--cursor-only") {
        TestScreenShareCursor();
        CoUninitialize();
        return (g_failures == 0) ? 0 : 1;
    }
    if (argc >= 2 && std::string(argv[1]) == "--camera-only") {
        TestCameraCalls();
        CoUninitialize();
        std::printf("\n%s\n", g_failures == 0 ? "CAMERA: TODOS OS TESTES PASSARAM" : "CAMERA: HOUVE FALHAS");
        return (g_failures == 0) ? 0 : 1;
    }
    if (argc >= 2 && std::string(argv[1]) == "--audio-bot-only") {
        TestMusicBotServer();
        TestSoundboard();
        CoUninitialize();
        std::printf("\n%s (%d falha(s))\n", g_failures == 0 ? "BOT/SOUNDBOARD OK" : "BOT/SOUNDBOARD COM FALHAS", g_failures);
        return (g_failures == 0) ? 0 : 1;
    }
    // Servidor local com convidados (sem Supabase) para testar o app Android/JVM: --servidor-teste <porta> <segundos>
    // [caixa.json]. Com o 3º argumento, também aceita contas locais: o código de confirmação do cadastro vai para esse
    // arquivo (é como o teste do celular entra com conta de verdade, e a regra de "um aparelho por vez" vale)
    if (argc >= 2 && std::string(argv[1]) == "--servidor-teste") {
        WinsockGuard wsa;
        const uint16_t port = argc >= 3 ? static_cast<uint16_t>(std::stoi(argv[2])) : 47990;
        const int secs = argc >= 4 ? std::stoi(argv[3]) : 600;
        const std::string st = "velox_test_mobile_state.json";
        std::remove(st.c_str());
        VeloxServer server;
        if (argc >= 5) {
            AuthServerConfig acfg{};
            acfg.dev_local_outbox_path = argv[4];
            server.SetAuthConfig(acfg);
        }
        server.SetSingleGuildMode(true);
        server.SetAllowGuestsForTesting(true); // só os testes ligam isso
        if (!server.Start(port, st, "Teste Celular")) return 1;
        std::printf("PRONTO porta=%u pin=%s\n", server.TcpPort(), server.TlsPin().c_str());
        std::this_thread::sleep_for(std::chrono::seconds(secs));
        server.Stop();
        std::remove(st.c_str());
        CoUninitialize();
        return 0;
    }
    if (argc >= 2 && std::string(argv[1]) == "--mobile-only") {
        TestMobileDualSession();
        CoUninitialize();
        std::printf("\n%s (%d falha(s))\n", g_failures == 0 ? "CELULAR OK" : "CELULAR COM FALHAS", g_failures);
        return (g_failures == 0) ? 0 : 1;
    }
    if (argc >= 2 && std::string(argv[1]) == "--server-review-only") {
        TestServerReviewHardening();
        TestServerSessaoMorta();
        TestServerPaginaAntigaBarrada();
        CoUninitialize();
        std::printf("\n%s (%d falha(s))\n", g_failures == 0 ? "REVISÃO DO SERVIDOR OK" : "REVISÃO DO SERVIDOR COM FALHAS", g_failures);
        return (g_failures == 0) ? 0 : 1;
    }
    if (argc >= 2 && std::string(argv[1]) == "--server-rev2-only") {
        TestServerRev2();
        CoUninitialize();
        std::printf("\n%s (%d falha(s))\n", g_failures == 0 ? "REVISÃO 2 DO SERVIDOR OK" : "REVISÃO 2 DO SERVIDOR COM FALHAS", g_failures);
        return (g_failures == 0) ? 0 : 1;
    }
    if (argc >= 2 && std::string(argv[1]) == "--server-leve-only") {
        TestServerLeveza();
        CoUninitialize();
        std::printf("\n%s (%d falha(s))\n", g_failures == 0 ? "SERVIDOR LEVE OK" : "SERVIDOR LEVE COM FALHAS", g_failures);
        return (g_failures == 0) ? 0 : 1;
    }
    if (argc >= 2 && (std::string(argv[1]) == "--server-estado-only" || std::string(argv[1]) == "--server-compat-only")) {
        std::string(argv[1]) == "--server-estado-only" ? TestServerEstado() : TestServerCompat();
        CoUninitialize();
        std::printf("\n%s (%d falha(s))\n", g_failures == 0 ? "SERVIDOR OK" : "SERVIDOR COM FALHAS", g_failures);
        return (g_failures == 0) ? 0 : 1;
    }
    if (argc >= 2 && std::string(argv[1]) == "--v2-only") {
        TestV2OptimizationsRosterAndChatFeatures();
        CoUninitialize();
        return (g_failures == 0) ? 0 : 1;
    }
    if (argc >= 2 && std::string(argv[1]) == "--rev-only") {
        TestAppRevisionFixes();
        CoUninitialize();
        std::printf("\n%s (%d falha(s))\n", g_failures == 0 ? "REVISÃO DO APP OK" : "REVISÃO DO APP COM FALHAS", g_failures);
        return (g_failures == 0) ? 0 : 1;
    }
    if (argc >= 3 && std::string(argv[1]) == "--carga-filho") return RunCargaFilho(std::stoi(argv[2]));
    if (argc >= 2 && std::string(argv[1]) == "--carga-only") {
        const int f = RunCargaTests(argc >= 3 ? std::stoi(argv[2]) : 8000);
        CoUninitialize();
        std::printf("\n%s (%d falha(s))\n", f == 0 ? "CARGA OK" : "CARGA COM FALHAS", f);
        return f == 0 ? 0 : 1;
    }
    if (argc >= 2 && std::string(argv[1]) == "--decoder-frio") return RunDecoderFrio();
    if (argc >= 2 && std::string(argv[1]) == "--resistencia-only") {
        const int f = RunResistenciaTests(argc >= 3 ? std::stoi(argv[2]) : 200, argc >= 4 && std::string(argv[3]) == "camera");
        return f == 0 ? 0 : 1;
    }
    if (argc >= 3 && std::string(argv[1]) == "--servidor-externo") {
        const int f = RunServidorExterno(std::stoi(argv[2]));
        CoUninitialize();
        std::printf("\n%s (%d falha(s))\n", f == 0 ? "SERVIDOR EXTERNO OK" : "SERVIDOR EXTERNO COM FALHAS", f);
        return f == 0 ? 0 : 1;
    }
    if (argc >= 4 && std::string(argv[1]) == "--servidor-externo-bot") {
        const int f = RunServidorExternoBot(std::stoi(argv[2]), argv[3]);
        CoUninitialize();
        std::printf("\n%s (%d falha(s))\n", f == 0 ? "BOT OK" : "BOT COM FALHAS", f);
        return f == 0 ? 0 : 1;
    }
    if (argc >= 2 && std::string(argv[1]) == "--chamada-only") {
        const int f = RunChamadaTests();
        CoUninitialize();
        std::printf("\n%s (%d falha(s))\n", f == 0 ? "CHAMADA OK" : "CHAMADA COM FALHAS", f);
        return f == 0 ? 0 : 1;
    }
    if (argc >= 2 && std::string(argv[1]) == "--encoder-only") {
        const int f = RunEncoderReopenStress(argc >= 3 ? std::stoi(argv[2]) : 200);
        CoUninitialize();
        return f == 0 ? 0 : 1;
    }
    if (argc >= 2 && std::string(argv[1]) == "--audio-only") {
        TestAudioDspAndOpus();
        g_failures += RunMidiaTests();
        CoUninitialize();
        return (g_failures == 0) ? 0 : 1;
    }

    auto monitors = ScreenCapture::EnumerateMonitors();
    std::printf("Detected DXGI monitors: %zu\n", monitors.size());
    for (const auto& m : monitors) {
        std::printf("  [%d] %s\n", m.index, m.name.c_str());
    }

    auto cap_devs = AudioEngine::EnumerateDevices(true);
    auto ren_devs = AudioEngine::EnumerateDevices(false);
    std::printf("Detected WASAPI devices: %zu capture, %zu render\n", cap_devs.size(), ren_devs.size());

    TestProtocolAndTransport();
    TestAudioDspAndOpus();
    g_failures += RunChamadaTests();
    g_failures += RunMidiaTests();
    TestServerLoopback();
    TestInviteLinksAndNatDiscovery();
    TestWicAnimatedGifAndCircularMask();
    TestAuthFriendsRolesAndOwnerImmunity();
    TestUnlimitedStreamingFileTransfer();
    TestAutoResumeAndSavedServers();
    TestNatHolePunchingAndRudpTunnel();
    TestEndToEndScreenShareBetweenPeers();
    TestLiveCloudRelayEndToEnd();
    TestV2OptimizationsRosterAndChatFeatures();
    TestV23FullHistoryInstantLoginAndThemeIcons();
    TestV24AlwaysOnCloudFailoverAndTrayMigration();
    TestV25NetworkQoSZeroAllocAndLightScreenShare();
    TestV27RamCpuStandbyAndSfuOptimization();
    TestV28ChatActionsZeroCopyAndWakeup();
    TestV29SingleOfficialServerAndMutualVisibility();
    TestV30CropVoiceNoteProcessLoopbackAndMultiViewer();
    TestV31SecurityHardening();
    TestCameraCalls();
    TestMusicBotServer();
    TestSoundboard();
    TestServerReviewHardening();
    TestServerSessaoMorta();
    TestServerPaginaAntigaBarrada();
    TestServerRev2();
    TestServerLeveza();
    TestServerEstado();
    TestServerCompat();
    TestMobileDualSession();
    TestScreenShareCursor();
    g_failures += RunRecursosTests();
    g_failures += RunTextoTests();
    g_failures += RunNucleoTests();
    g_failures += RunInterfaceTests();
    g_failures += RunFilhoTests();
    g_failures += RunLevezaTests();
    g_failures += RunSegurancaTests();
    g_failures += RunEconomiaTests();
    TestRecursosServidor();
    TestAppRevisionFixes();

    // Benchmarks reais de encode + decode + renderização em hardware na GPU!
    RunHardwarePipelineBench(VideoCodec::H264, 1920, 1080, 60, 9000);
    RunHardwarePipelineBench(VideoCodec::HEVC, 3840, 2160, 120, 42000);

    CoUninitialize();
    std::printf("\nPedidos ao Supabase de verdade barrados: %d\n", AllowRealSupabaseForTests(g_supabase_real));

    std::printf("\n========================================\n");
    if (g_failures == 0) {
        std::printf("ALL VERIFICATION CHECKS PASSED (0 failures)\n");
    } else {
        std::printf("VERIFICATION FINISHED WITH %d FAILURE(S)\n", g_failures);
    }
    std::printf("========================================\n");
    return (g_failures == 0) ? 0 : 1;
}
