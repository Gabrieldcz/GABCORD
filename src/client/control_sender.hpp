#pragma once

#include <nlohmann/json.hpp>

#include <chrono>
#include <condition_variable>
#include <deque>
#include <functional>
#include <mutex>
#include <thread>
#include <utility>

namespace velox {

// Manda as mensagens de controle numa thread própria, na ordem em que foram pedidas. Com a internet engasgada o
// envio TCP pode esperar segundos; quem clica num botão ou fala no microfone não espera junto.
class ControlSender {
public:
    static constexpr size_t kMaxQueued = 2000;

    using SendFn = std::function<bool(const nlohmann::json&)>;
    using LostFn = std::function<void(const nlohmann::json&)>; // mensagem que não saiu (a conexão caiu antes)

    ~ControlSender() { Stop(); }

    void Start(SendFn send, LostFn lost) {
        Stop();
        std::lock_guard<std::mutex> lk(mtx_);
        send_ = std::move(send);
        lost_ = std::move(lost);
        stop_ = broken_ = false;
        thread_ = std::thread(&ControlSender::Run, this);
    }

    // false = sem conexão (ou fila cheia): a mensagem não foi aceita
    bool Push(nlohmann::json j) {
        {
            std::lock_guard<std::mutex> lk(mtx_);
            if (stop_ || broken_ || queue_.size() >= kMaxQueued) return false;
            queue_.push_back(std::move(j));
        }
        cv_.notify_all();
        return true;
    }

    // O outro lado caiu. O socket continua "válido" por alguns segundos e o Windows aceita escrever nele: sem isto a
    // mensagem mandada logo depois da queda dava certo aqui e não chegava a lugar nenhum
    void Break() {
        std::lock_guard<std::mutex> lk(mtx_);
        broken_ = true;
        idle_cv_.notify_all();
    }

    // Espera a fila esvaziar, no máximo timeout_ms (saída do app logo depois de mandar algo)
    void Drain(int timeout_ms) {
        std::unique_lock<std::mutex> lk(mtx_);
        idle_cv_.wait_for(lk, std::chrono::milliseconds(timeout_ms), [&] { return broken_ || (queue_.empty() && !sending_); });
    }

    // Chamar depois de fechar o socket: um envio parado sai na hora
    void Stop() {
        {
            std::lock_guard<std::mutex> lk(mtx_);
            stop_ = true;
        }
        cv_.notify_all();
        if (thread_.joinable()) thread_.join();
        std::deque<nlohmann::json> left;
        {
            std::lock_guard<std::mutex> lk(mtx_);
            left.swap(queue_);
        }
        for (const auto& j : left) if (lost_) lost_(j);
    }

private:
    void Run() {
        std::unique_lock<std::mutex> lk(mtx_);
        while (!stop_) {
            if (queue_.empty() || broken_) {
                cv_.wait(lk, [&] { return stop_ || (!queue_.empty() && !broken_); });
                continue;
            }
            nlohmann::json j = std::move(queue_.front());
            queue_.pop_front();
            sending_ = true;
            lk.unlock();
            const bool ok = send_(j);
            if (!ok && lost_) lost_(j);
            lk.lock();
            sending_ = false;
            if (!ok) broken_ = true; // o resto da fila sai como perdido no Stop
            if (queue_.empty() || broken_) idle_cv_.notify_all();
        }
    }

    std::mutex mtx_;
    std::condition_variable cv_, idle_cv_;
    std::deque<nlohmann::json> queue_;
    SendFn send_;
    LostFn lost_;
    std::thread thread_;
    bool stop_ = true; // só aceita mensagem entre o Start e o Stop
    bool broken_ = false;
    bool sending_ = false;
};

} // namespace velox
