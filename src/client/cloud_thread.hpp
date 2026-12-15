#pragma once

#include "common/supabase_client.hpp"

#include <windows.h>

#include <atomic>
#include <cstdint>
#include <thread>
#include <utility>

namespace velox {

// Thread que conversa com a nuvem (login, amigos). Com a internet fora um pedido HTTP fica ~20 s parado, e quem
// espera a thread (fechar o app, sair da conta) ficava junto. O Join dá um tempo para o pedido terminar por bem e
// só então corta: cortar na hora perderia a resposta de uma renovação de sessão que o servidor já aceitou.
class CloudThread {
public:
    static constexpr uint32_t kGraceMs = 1200;

    CloudThread() = default;
    ~CloudThread() { Join(0); }
    CloudThread(const CloudThread&) = delete;
    CloudThread& operator=(const CloudThread&) = delete;

    template <class Fn>
    void Start(Fn fn) {
        Join();
        cancel_.Reset();
        done_.store(false, std::memory_order_release);
        thread_ = std::thread([this, fn = std::move(fn)]() mutable {
            {
                SupabaseCancelScope scope(cancel_);
                fn();
            }
            done_.store(true, std::memory_order_release);
        });
    }

    bool Done() const { return done_.load(std::memory_order_acquire); }

    void Join(uint32_t grace_ms = kGraceMs) {
        if (!thread_.joinable() || thread_.get_id() == std::this_thread::get_id()) return;
        const ULONGLONG t0 = GetTickCount64();
        while (!done_.load(std::memory_order_acquire) && GetTickCount64() - t0 < grace_ms) Sleep(5);
        if (!done_.load(std::memory_order_acquire)) cancel_.Cancel();
        thread_.join();
    }

private:
    std::thread thread_;
    std::atomic<bool> done_{true};
    SupabaseCancel cancel_;
};

} // namespace velox
