// Câmera na call: captura e envio da própria câmera, recepção e decodificação das câmeras dos outros.
// Leveza: nenhum thread existe com a câmera desligada; o decodificador só liga com a tela da call à vista
// e alguém do canal com a câmera ligada; o encoder só roda quando alguém está vendo.
#include "client/client_core.hpp"
#include "common/realtime_thread.hpp"
#include "common/app_paths.hpp"
#include "video/video_load_guard.hpp"

#include <windows.h>

#include <algorithm>
#include <chrono>
#include <cstring>
#include <memory>
#include <thread>
#include <unordered_set>

namespace velox {

std::vector<CameraDeviceInfo> ClientCore::EnumerateCameras() {
    return CameraCapture::EnumerateDevices();
}

bool ClientCore::StartCamera() {
    {
        std::lock_guard<std::mutex> lk(state_mtx_);
        if (conn_state_ != ConnectionState::Connected || active_voice_channel_id_ == 0) {
            status_message_ = "Entre em um canal de voz antes de ligar a câmera.";
            pending_notifications_.push_back(status_message_);
            BumpStateVersion();
            return false;
        }
    }
    std::lock_guard<std::mutex> ctl(camera_ctl_mtx_);
    if (camera_mode_.load() == kCameraModeCall) return true;
    StopCameraThreadLocked(); // fecha a prévia das configurações, se estiver aberta (a câmera só abre uma vez)
    camera_viewers_.store(0);
    camera_pli_count_.store(0);
    camera_force_kf_.store(true);
    SendControl({{"type", "camera_state"}, {"on", true}});
    return StartCameraThreadLocked(kCameraModeCall);
}

void ClientCore::StopCamera() {
    std::lock_guard<std::mutex> ctl(camera_ctl_mtx_);
    if (camera_mode_.load() != kCameraModeTest) StopCameraThreadLocked();
}

void ClientCore::StartCameraTest() {
    std::lock_guard<std::mutex> ctl(camera_ctl_mtx_);
    if (camera_mode_.load() != kCameraModeOff) return; // já está aberta (na call a prévia já aparece)
    StartCameraThreadLocked(kCameraModeTest);
}

void ClientCore::StopCameraTest() {
    std::lock_guard<std::mutex> ctl(camera_ctl_mtx_);
    if (camera_mode_.load() == kCameraModeTest) StopCameraThreadLocked();
}

bool ClientCore::StartCameraThreadLocked(int mode) {
    if (camera_thread_.joinable()) camera_thread_.join(); // thread antigo que já saiu sozinho
    CameraSettings settings;
    {
        std::lock_guard<std::mutex> lk(state_mtx_);
        std::lock_guard<std::recursive_mutex> ck(config_mtx_);
        settings = config_.camera;
    }
    {
        std::lock_guard<std::mutex> lk(camera_status_mtx_);
        camera_status_ = CameraStatus{};
        camera_status_.on = (mode == kCameraModeCall);
        camera_status_.testing = (mode == kCameraModeTest);
        camera_status_.device_name = settings.device_name;
    }
    camera_mode_.store(mode);
    camera_thread_running_.store(true);
    camera_thread_ = std::thread(&ClientCore::CameraCaptureLoop, this, mode, settings);
    BumpStateVersion();
    return true;
}

void ClientCore::StopCameraThreadLocked() {
    const int prev = camera_mode_.exchange(kCameraModeOff);
    if (camera_thread_.joinable()) camera_thread_.join();
    if (prev == kCameraModeCall) {
        SendControl({{"type", "camera_state"}, {"on", false}});
    }
    camera_viewers_.store(0);
    {
        std::lock_guard<std::mutex> lk(cam_frames_mtx_);
        cam_frames_.erase(kLocalCameraKey);
    }
    {
        std::lock_guard<std::mutex> lk(camera_status_mtx_);
        camera_status_.on = false;
        camera_status_.testing = false;
        camera_status_.capturing = false;
    }
    BumpStateVersion();
}

void ClientCore::StopAllCamera(bool include_test) {
    {
        std::lock_guard<std::mutex> ctl(camera_ctl_mtx_);
        if (include_test || camera_mode_.load() != kCameraModeTest) StopCameraThreadLocked();
    }
    {
        std::lock_guard<std::mutex> vlk(cam_view_mtx_);
        StopCameraDecodeLocked();
        cam_view_key_ = 0;
    }
}

CameraStatus ClientCore::GetCameraStatus() const {
    std::lock_guard<std::mutex> lk(camera_status_mtx_);
    CameraStatus s = camera_status_;
    s.viewers = camera_viewers_.load(std::memory_order_relaxed);
    return s;
}

DecodedNv12Frame ClientCore::TakeFreeCamFrameLocked() {
    if (cam_free_frames_.empty()) return DecodedNv12Frame{};
    DecodedNv12Frame f = std::move(cam_free_frames_.back());
    cam_free_frames_.pop_back();
    return f;
}

bool ClientCore::ConsumeCameraFrames(std::vector<std::pair<uint32_t, DecodedNv12Frame>>& out) {
    std::lock_guard<std::mutex> lk(cam_frames_mtx_);
    // Os quadros que a interface já mostrou voltam para o rodízio (no máximo 6 guardados)
    for (auto& [id, f] : out) {
        if (cam_free_frames_.size() < 6 && f.y_plane.capacity() > 0) cam_free_frames_.push_back(std::move(f));
    }
    out.clear();
    if (cam_frames_.empty()) {
        // Câmera desligada e ninguém decodificando: devolve a memória do rodízio
        if (!cam_free_frames_.empty() && camera_mode_.load(std::memory_order_relaxed) == kCameraModeOff &&
            !cam_rx_enabled_.load(std::memory_order_relaxed)) {
            std::vector<DecodedNv12Frame>().swap(cam_free_frames_);
        }
        return false;
    }
    out.reserve(cam_frames_.size());
    for (auto& [id, f] : cam_frames_) out.emplace_back(id, std::move(f));
    cam_frames_.clear();
    return true;
}

void ClientCore::HandleCameraPli() {
    camera_force_kf_.store(true);
    camera_pli_count_.fetch_add(1, std::memory_order_relaxed);
}

void ClientCore::SendCameraPli(uint32_t sender_id) {
    if (sender_id == 0) return;
    uint32_t pid = 0, tok = 0;
    Endpoint ep;
    {
        std::lock_guard<std::mutex> lk(state_mtx_);
        pid = self_peer_id_;
        tok = udp_token_;
        ep = server_udp_ep_;
    }
    if (!ep.valid || pid == 0) return;
    UdpControlPacket pli{};
    pli.type = UdpPacketType::VideoPli;
    pli.flags = kPliFlagCamera;
    pli.peer_id = pid;
    pli.udp_token = tok;
    pli.target_id = sender_id;
    pli.timestamp_us = NowSteadyUs();
    uint8_t out[kUdpControlPacketSize];
    SerializeUdpControl(pli, out);
    SendUdpSafe(out, sizeof(out), ep);
}

void ClientCore::CameraCaptureLoop(int mode, CameraSettings settings) {
    CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    // Como o compartilhamento de tela: abre na frente da fila e depois nunca rouba CPU de um jogo aberto
    VideoThreadPriority priority;

    uint32_t want_w = 1280, want_h = 720;
    CameraPresetSize(settings.preset, want_w, want_h);
    const uint32_t want_fps = std::clamp(settings.fps, 15u, 30u);
    auto still_wanted = [&] { return camera_mode_.load() == mode; };

    std::string err;
    CameraCapture cam;
    MfVideoEncoder enc;
    bool opened = cam.Open(settings.device_id, want_w, want_h, want_fps);
    if (!opened) {
        err = cam.LastError();
    } else {
        std::lock_guard<std::mutex> lk(camera_status_mtx_);
        camera_status_.capturing = true;
        camera_status_.width = cam.Width();
        camera_status_.height = cam.Height();
        camera_status_.fps = cam.Fps();
        camera_status_.device_name = cam.DeviceName();
        camera_status_.input_format = cam.InputFormat();
        AppendAppLog("[Camera] Aberta: " + cam.DeviceName() + " (" + cam.InputFormat() + ") -> NV12 " +
                     std::to_string(cam.Width()) + "x" + std::to_string(cam.Height()) + "@" + std::to_string(cam.Fps()));
    }
    if (opened) BumpStateVersion();

    const uint32_t fps = opened ? std::max(5u, cam.Fps()) : want_fps;
    const uint64_t interval_us = 1000000ULL / fps;
    std::vector<uint8_t> nv12;
    std::vector<EncodedVideoFrame> encoded;
    std::vector<std::vector<uint8_t>> packets;
    bool enc_ready = false;
    uint32_t enc_w = 0, enc_h = 0;
    uint32_t full_kbps = 0, target_kbps = 0, cur_kbps = 0;
    int cameras_in_call = 1;
    bool screen_shared = false;
    uint32_t frame_id = 1;
    uint64_t last_frame_us = 0;
    const uint64_t start_us = NowSteadyUs();
    uint64_t last_pts = 0;
    uint32_t no_viewers_since_ms = 0;
    uint32_t last_pli_seen = camera_pli_count_.load();
    uint32_t last_rate_change_ms = NowSteadyMs();
    uint32_t stat_frames = 0;
    uint32_t stat_t0_ms = NowSteadyMs();
    // PC sem folga: menos quadros por segundo (a resolução vem do aparelho) e prioridade se o jogo segurar a CPU
    VideoLoadGuard load_guard(false);
    CaptureLag cam_lag;

    while (opened && still_wanted()) {
        if (load_guard.Evaluate(NowSteadyMs())) {
            AppendAppLog("[Camera] Folga do PC mudou: " + std::to_string(load_guard.FpsCap(fps)) + " fps.");
        }
        priority.Working(NowSteadyMs());
        if (load_guard.CpuStarved()) priority.Starved();
        if (load_guard.TakeProbe()) priority.Probe();
        if (mode == kCameraModeCall) {
            if (!net_running_.load()) break;
            std::lock_guard<std::mutex> lk(state_mtx_);
            if (active_voice_channel_id_ == 0 || conn_state_ != ConnectionState::Connected) break;
            cameras_in_call = 1;
            screen_shared = false;
            for (const auto& p : peers_) {
                if (p.voice_channel_id != active_voice_channel_id_) continue;
                if (p.camera_on && p.id != self_peer_id_) ++cameras_in_call;
                screen_shared = screen_shared || p.streaming;
            }
        }

        int64_t ts_100ns = 0;
        const auto r = cam.ReadFrameOrReopen(nv12, ts_100ns, 250);
        if (r == CameraCapture::ReadResult::Error) {
            err = cam.LastError();
            break;
        }
        if (r != CameraCapture::ReadResult::Frame) continue;

        // Segura no fps escolhido (webcams de 60 fps não gastam o dobro de CPU)
        const uint64_t now_us = NowSteadyUs();
        const uint64_t guard_interval_us = 1000000ULL / std::max(5u, load_guard.FpsCap(fps));
        if (last_frame_us != 0 && (now_us - last_frame_us) < guard_interval_us * 85 / 100) continue;
        const float late_ms = cam_lag.OnFrame(ts_100ns / 10, static_cast<int64_t>(now_us));
        last_frame_us = now_us;
        const uint32_t cw = cam.Width();
        const uint32_t ch = cam.Height();
        if (nv12.size() < static_cast<size_t>(cw) * ch * 3 / 2) continue;

        // Prévia local só quando alguém está olhando (configurações ou tela da call)
        if (mode == kCameraModeTest || camera_preview_wanted_.load(std::memory_order_relaxed)) {
            std::lock_guard<std::mutex> lk(cam_frames_mtx_);
            auto it = cam_frames_.find(kLocalCameraKey);
            if (it == cam_frames_.end()) it = cam_frames_.emplace(kLocalCameraKey, TakeFreeCamFrameLocked()).first;
            DecodedNv12Frame& pf = it->second; // reaproveita os buffers (assign mantém a capacidade)
            pf.width = cw;
            pf.height = ch;
            pf.y_stride = cw;
            pf.uv_stride = cw;
            pf.y_plane.assign(nv12.begin(), nv12.begin() + static_cast<ptrdiff_t>(cw) * ch);
            pf.uv_plane.assign(nv12.begin() + static_cast<ptrdiff_t>(cw) * ch,
                               nv12.begin() + static_cast<ptrdiff_t>(cw) * ch * 3 / 2);
        }
        if (mode != kCameraModeCall) continue;

        const uint32_t now_ms = NowSteadyMs();
        // Ninguém vendo: não codifica nem manda nada; solta o encoder depois de 5 s
        if (camera_viewers_.load(std::memory_order_relaxed) == 0) {
            if (no_viewers_since_ms == 0) no_viewers_since_ms = now_ms;
            if (enc_ready && (now_ms - no_viewers_since_ms) >= 5000u) {
                enc.Shutdown();
                enc_ready = false;
                priority.Idle();
                load_guard.Pause();
            }
            continue;
        }
        no_viewers_since_ms = 0;

        const bool in_relay = relay_mode_.load(std::memory_order_relaxed);
        if (!enc_ready || enc_w != cw || enc_h != ch) {
            full_kbps = CameraBitrateKbps(cw, ch, fps);
            target_kbps = CameraKbpsForGrid(full_kbps, cameras_in_call, screen_shared);
            cur_kbps = in_relay ? std::min(target_kbps, 900u) : target_kbps;
            // Sempre H.264: todo Windows decodifica, e câmera não precisa do ganho do HEVC
            priority.Idle(); // abrir o encoder também é na frente da fila
            if (!enc.Init(VideoCodec::H264, cw, ch, fps, cur_kbps, nullptr)) {
                err = "Encoder de vídeo da câmera falhou: " + enc.LastError();
                break;
            }
            enc_ready = true;
            enc_w = cw;
            enc_h = ch;
            camera_force_kf_.store(true);
            last_rate_change_ms = now_ms;
            std::lock_guard<std::mutex> lk(camera_status_mtx_);
            camera_status_.encoder_name = enc.EncoderName();
            camera_status_.bitrate_kbps = cur_kbps;
        }

        // Controle de taxa simples (AIMD): pedido de quadro-chave = perda na rede -> desce 20%;
        // 4 s sem perda -> sobe 8% até o alvo. No Relay TLS 443 o teto é menor.
        {
            // Entrou ou saiu câmera da grade: o alvo muda junto, e quem estava no alvo já vai direto para o novo
            const uint32_t grid_kbps = CameraKbpsForGrid(full_kbps, cameras_in_call, screen_shared);
            const bool at_target = cur_kbps >= target_kbps;
            const bool target_changed = grid_kbps != target_kbps;
            target_kbps = grid_kbps;
            const uint32_t plis = camera_pli_count_.load(std::memory_order_relaxed);
            const uint32_t cap_kbps = in_relay ? std::min(target_kbps, 900u) : target_kbps;
            const uint32_t floor_kbps = std::max(300u, target_kbps * 35u / 100u);
            const uint32_t new_plis = plis - last_pli_seen;
            uint32_t next = cur_kbps;
            if (new_plis >= 3u && (now_ms - last_rate_change_ms) >= 800u) {
                next = std::max(floor_kbps, cur_kbps * 80u / 100u);
                last_pli_seen = plis;
                last_rate_change_ms = now_ms;
            } else if ((now_ms - last_rate_change_ms) >= 4000u) {
                if (new_plis == 0 && cur_kbps < cap_kbps) next = std::min(cap_kbps, cur_kbps * 108u / 100u + 10u);
                last_pli_seen = plis;
                last_rate_change_ms = now_ms;
            }
            if (target_changed && at_target) next = cap_kbps;
            next = std::min(next, cap_kbps);
            if (next != cur_kbps && enc.SetBitrate(next)) {
                cur_kbps = next;
                std::lock_guard<std::mutex> lk(camera_status_mtx_);
                camera_status_.bitrate_kbps = cur_kbps;
            }
        }

        const bool force_kf = camera_force_kf_.exchange(false) || frame_id == 1;
        uint64_t pts = (now_us - start_us) * 10ULL;
        if (pts <= last_pts) pts = last_pts + 10000ULL;
        last_pts = pts;
        encoded.clear();
        const bool enc_ok = enc.EncodeCpuNv12(nv12.data(), cw, pts, interval_us * 10ULL, force_kf, encoded);
        load_guard.OnFrame(static_cast<float>(NowSteadyUs() - now_us) / 1000.0f, late_ms, !enc_ok,
                           static_cast<float>(guard_interval_us) / 1000.0f);
        if (!enc_ok) {
            if (force_kf) camera_force_kf_.store(true);
            if (encoded.empty()) continue; // os quadros anteriores que o encoder devolveu ainda precisam ir
        }

        uint32_t pid = 0, tok = 0;
        Endpoint ep;
        {
            std::lock_guard<std::mutex> lk(state_mtx_);
            pid = self_peer_id_;
            tok = udp_token_;
            ep = server_udp_ep_;
        }
        const uint32_t ts_ms = NowSteadyMs();
        for (auto& ef : encoded) {
            if (ef.data.empty()) continue;
            if (!ep.valid || pid == 0) break;
            if (!VideoPacketizer::Packetize(pid, tok, frame_id++, VideoCodec::H264, ef.keyframe,
                                            static_cast<uint16_t>(cw), static_cast<uint16_t>(ch), ts_ms,
                                            ef.data.data(), ef.data.size(), packets, kVideoKindCamera)) {
                continue;
            }
            for (size_t i = 0; i < packets.size(); ++i) {
                SendUdpSafe(packets[i].data(), packets[i].size(), ep);
                // Quadro-chave grande sai em rajadas de 8 pacotes para o roteador Wi-Fi não perder nada
                if (!in_relay && ef.keyframe && ((i + 1) % 8) == 0 && (i + 1) < packets.size()) {
                    std::this_thread::sleep_for(std::chrono::milliseconds(1));
                }
            }
            ++stat_frames;
        }
        if (now_ms - stat_t0_ms >= 1000u) {
            std::lock_guard<std::mutex> lk(camera_status_mtx_);
            camera_status_.send_fps = static_cast<float>(stat_frames) * 1000.0f / static_cast<float>(now_ms - stat_t0_ms);
            stat_frames = 0;
            stat_t0_ms = now_ms;
        }
    }

    enc.Shutdown();
    cam.Close();
    {
        std::lock_guard<std::mutex> lk(cam_frames_mtx_);
        cam_frames_.erase(kLocalCameraKey);
    }

    // Saiu sozinho (erro, saiu da call, caiu a conexão): desliga e avisa o servidor
    int expected = mode;
    if (camera_mode_.compare_exchange_strong(expected, kCameraModeOff)) {
        if (mode == kCameraModeCall && net_running_.load()) {
            SendControl({{"type", "camera_state"}, {"on", false}});
        }
        if (!err.empty()) {
            std::lock_guard<std::mutex> lk(state_mtx_);
            pending_notifications_.push_back("Câmera: " + err);
        }
    }
    if (!err.empty()) AppendAppLog("[Camera] " + err);
    {
        std::lock_guard<std::mutex> lk(camera_status_mtx_);
        camera_status_.on = false;
        camera_status_.testing = false;
        camera_status_.capturing = false;
        camera_status_.send_fps = 0.0f;
        if (!err.empty()) camera_status_.error = err;
    }
    camera_viewers_.store(0);
    camera_thread_running_.store(false);
    BumpStateVersion();
    CoUninitialize();
}

void ClientCore::HandleCameraFragment(const UdpVideoFragmentHeader& hdr, const uint8_t* payload, size_t payload_len) {
    if (!cam_rx_enabled_.load(std::memory_order_relaxed)) return;
    bool need_pli = false;
    bool queued = false;
    {
        std::lock_guard<std::mutex> lk(cam_rx_mtx_);
        auto& p = cam_rx_[hdr.sender_id];
        p.reassembler.SetNetworkProfile(relay_mode_.load(std::memory_order_relaxed),
                                        rtt_ms_.load(std::memory_order_relaxed));
        AssembledVideoFrame frame;
        const uint32_t now_ms = NowSteadyMs();
        if (p.reassembler.PushFragment(hdr, payload, payload_len, now_ms, frame, need_pli)) {
            if (frame.keyframe) {
                p.queue.clear();
                p.wait_keyframe = false;
                p.backlog.OnKeyframe();
            } else if (p.backlog.Full(p.queue.size())) {
                // Decodificação atrasou: joga fora e espera o próximo quadro-chave (sem imagem quebrada)
                p.queue.clear();
                p.wait_keyframe = true;
                p.kf_pacer.OnOverflow(NowSteadyMs());
            }
            // Repete enquanto espera: o pedido vai por UDP, e um só que se perdesse deixava a câmera congelada até o
            // próximo quadro-chave espontâneo (que depende do encoder de quem manda)
            if (p.wait_keyframe && p.kf_pacer.ShouldRequest(NowSteadyMs())) need_pli = true;
            if (!p.wait_keyframe) {
                p.queue.push_back(std::move(frame));
                queued = true;
            }
        }
    }
    if (queued) cam_rx_cv_.notify_one();
    if (need_pli) SendCameraPli(hdr.sender_id);
}

void ClientCore::SetCameraGridVisible(bool visible) {
    const bool vis = visible && window_visible_.load(std::memory_order_relaxed);
    camera_preview_wanted_.store(vis, std::memory_order_relaxed);

    bool connected = false;
    uint64_t ch = 0;
    bool any_remote_cam = false;
    {
        std::lock_guard<std::mutex> lk(state_mtx_);
        connected = (conn_state_ == ConnectionState::Connected);
        ch = active_voice_channel_id_;
        if (ch != 0) {
            for (const auto& p : peers_) {
                if (p.id != self_peer_id_ && p.voice_channel_id == ch && p.camera_on) {
                    any_remote_cam = true;
                    break;
                }
            }
        }
    }

    std::lock_guard<std::mutex> vlk(cam_view_mtx_);
    const uint64_t key = (vis && connected && ch != 0) ? ch : 0;
    if (key != cam_view_key_) {
        const bool was_on = (cam_view_key_ != 0);
        cam_view_key_ = key;
        if (connected && (key != 0 || was_on)) {
            SendControl({{"type", "camera_view"}, {"enabled", key != 0}});
        }
    }

    const bool want_decode = (key != 0) && any_remote_cam;
    if (want_decode && !cam_rx_enabled_.load()) {
        if (cam_decode_thread_.joinable()) cam_decode_thread_.join();
        cam_rx_enabled_.store(true);
        cam_decode_thread_ = std::thread(&ClientCore::CameraDecodeLoop, this);
    } else if (!want_decode && cam_rx_enabled_.load()) {
        StopCameraDecodeLocked();
    }
}

void ClientCore::StopCameraDecodeLocked() {
    cam_rx_enabled_.store(false);
    cam_rx_cv_.notify_all();
    if (cam_decode_thread_.joinable()) cam_decode_thread_.join();
}

void ClientCore::CameraDecodeLoop() {
    CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    VideoThreadPriority priority;

    struct PeerDecoder {
        std::unique_ptr<MfVideoDecoder> dec;
        VideoCodec codec = VideoCodec::H264;
        uint16_t w = 0;
        uint16_t h = 0;
        uint32_t last_pli_ms = 0;
    };
    std::unordered_map<uint32_t, PeerDecoder> decoders;
    std::vector<std::pair<uint32_t, AssembledVideoFrame>> work;
    std::vector<DecodedNv12Frame> decoded;
    uint32_t last_prune_ms = NowSteadyMs();

    auto request_pli = [&](uint32_t id, PeerDecoder& d) {
        const uint32_t now = NowSteadyMs();
        if (d.last_pli_ms == 0 || (now - d.last_pli_ms) >= 600u) {
            d.last_pli_ms = now;
            SendCameraPli(id);
        }
    };

    while (cam_rx_enabled_.load()) {
        {
            std::unique_lock<std::mutex> lk(cam_rx_mtx_);
            cam_rx_cv_.wait_for(lk, std::chrono::milliseconds(500), [&] {
                if (!cam_rx_enabled_.load()) return true;
                for (const auto& [id, p] : cam_rx_) {
                    if (!p.queue.empty()) return true;
                }
                return false;
            });
            for (auto& [id, p] : cam_rx_) {
                if (!p.queue.empty()) p.backlog.OnTaken(p.queue.front().keyframe, p.queue.size() - 1);
                while (!p.queue.empty()) {
                    work.emplace_back(id, std::move(p.queue.front()));
                    p.queue.pop_front();
                }
            }
        }
        if (!cam_rx_enabled_.load()) break;

        for (auto& [id, frame] : work) {
            auto& d = decoders[id];
            const bool dims_changed = frame.keyframe && frame.width > 0 && frame.height > 0 &&
                                      (frame.width != d.w || frame.height != d.h);
            if (!d.dec || d.codec != frame.codec || dims_changed) {
                if (!frame.keyframe) {
                    request_pli(id, d);
                    continue;
                }
                d.dec = std::make_unique<MfVideoDecoder>();
                // Sem DXVA: câmera é pequena e cada decodificador de hardware criaria um dispositivo D3D11 inteiro
                if (!d.dec->Init(frame.codec, frame.width, frame.height, false)) {
                    AppendAppLog("[Camera] Decoder falhou: " + d.dec->LastError());
                    d.dec.reset();
                    continue;
                }
                d.codec = frame.codec;
                d.w = frame.width;
                d.h = frame.height;
            }
            size_t n_dec = 0;
            if (!d.dec->DecodeInto(frame.bitstream.data(), frame.bitstream.size(),
                                   static_cast<uint64_t>(frame.timestamp_ms) * 10000ULL, decoded, n_dec)) {
                d.dec.reset();
                request_pli(id, d);
                continue;
            }
            if (n_dec > 0) {
                std::lock_guard<std::mutex> lk(cam_frames_mtx_);
                auto it = cam_frames_.find(id);
                if (it == cam_frames_.end()) it = cam_frames_.emplace(id, TakeFreeCamFrameLocked()).first;
                std::swap(it->second, decoded[n_dec - 1]); // o quadro velho volta para o pool do decodificador
            }
        }
        if (!work.empty()) priority.Working(NowSteadyMs());
        work.clear();

        // A cada 1 s solta decodificador/remontagem de quem desligou a câmera ou saiu do canal
        const uint32_t now_ms = NowSteadyMs();
        if (now_ms - last_prune_ms >= 1000u) {
            last_prune_ms = now_ms;
            std::unordered_set<uint32_t> live;
            {
                std::lock_guard<std::mutex> lk(state_mtx_);
                const uint64_t ch = active_voice_channel_id_;
                for (const auto& p : peers_) {
                    if (ch != 0 && p.id != self_peer_id_ && p.voice_channel_id == ch && p.camera_on) live.insert(p.id);
                }
            }
            for (auto it = decoders.begin(); it != decoders.end(); ) {
                if (!live.count(it->first)) it = decoders.erase(it);
                else ++it;
            }
            {
                std::lock_guard<std::mutex> lk(cam_rx_mtx_);
                for (auto it = cam_rx_.begin(); it != cam_rx_.end(); ) {
                    if (!live.count(it->first)) it = cam_rx_.erase(it);
                    else ++it;
                }
            }
            {
                std::lock_guard<std::mutex> lk(cam_frames_mtx_);
                for (auto it = cam_frames_.begin(); it != cam_frames_.end(); ) {
                    if (it->first != kLocalCameraKey && !live.count(it->first)) it = cam_frames_.erase(it);
                    else ++it;
                }
            }
        }
        size_t active = 0;
        for (const auto& [id, d] : decoders) {
            if (d.dec) ++active;
        }
        cam_decoder_count_.store(active);
        if (active == 0) priority.Idle();
    }

    decoders.clear();
    cam_decoder_count_.store(0);
    {
        std::lock_guard<std::mutex> lk(cam_rx_mtx_);
        cam_rx_.clear();
    }
    {
        std::lock_guard<std::mutex> lk(cam_frames_mtx_);
        for (auto it = cam_frames_.begin(); it != cam_frames_.end(); ) {
            if (it->first != kLocalCameraKey) it = cam_frames_.erase(it);
            else ++it;
        }
    }
    CoUninitialize();
}

} // namespace velox
