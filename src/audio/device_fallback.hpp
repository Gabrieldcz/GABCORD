#pragma once
// Aparelho escolhido que existe mas não abre: outro programa (DAW, jogo, player) tomou em modo exclusivo, ou o driver
// travou. Ficar tentando só ele deixava a pessoa sem microfone ou sem som, sem nenhum aviso.

#include <algorithm>
#include <atomic>
#include <cstdint>
#include <string>
#include <thread>
#include <utility>

namespace velox {

// Decide quando usar o padrão do Windows no lugar do escolhido e quando conferir se o escolhido voltou
class BusyDevicePolicy {
public:
    static constexpr int kTries = 3;                // 3 tentativas a cada 400 ms: pula o soluço de trocar de perfil Bluetooth
    static constexpr uint32_t kProbeEveryMs = 8000;

    bool Avoid(const std::string& chosen) const { return !chosen.empty() && chosen == id_ && fails_ >= kTries; }
    void OnOpenFailed(const std::string& chosen, bool was_default, uint32_t now_ms) {
        if (was_default) { // nem o padrão abriu: volta a tentar o escolhido também
            Clear();
            return;
        }
        if (chosen.empty()) return;
        if (chosen != id_) {
            id_ = chosen;
            fails_ = 0;
        }
        fails_ = std::min(fails_ + 1, kTries);
        next_probe_ms_ = now_ms + kProbeEveryMs;
    }
    void OnOpened(const std::string& chosen, bool was_default) {
        if (!was_default || chosen != id_) Clear();
    }
    bool ProbeDue(uint32_t now_ms) {
        if (fails_ < kTries || static_cast<int32_t>(now_ms - next_probe_ms_) < 0) return false;
        next_probe_ms_ = now_ms + kProbeEveryMs;
        return true;
    }
    void Clear() {
        id_.clear();
        fails_ = 0;
    }

private:
    std::string id_;
    int fails_ = 0;
    uint32_t next_probe_ms_ = 0;
};

// Confere em outra thread se o aparelho já abre: no driver isso pode levar dezenas de ms e a thread de áudio não espera
class DeviceProbe {
public:
    ~DeviceProbe() {
        if (thread_.joinable()) thread_.join();
    }
    template <typename Fn>
    void Start(Fn opens) {
        if (busy_.load(std::memory_order_acquire)) return;
        if (thread_.joinable()) thread_.join();
        busy_.store(true, std::memory_order_relaxed);
        thread_ = std::thread([this, opens = std::move(opens)] {
            if (opens()) free_.store(true, std::memory_order_relaxed);
            busy_.store(false, std::memory_order_release);
        });
    }
    bool TakeFree() { return free_.exchange(false, std::memory_order_relaxed); }

private:
    std::thread thread_;
    std::atomic<bool> busy_{false};
    std::atomic<bool> free_{false};
};

} // namespace velox
