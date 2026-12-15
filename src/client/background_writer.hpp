#pragma once

#include "common/app_paths.hpp"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <map>
#include <mutex>
#include <string>
#include <thread>

namespace velox {

// Grava arquivos pequenos (preferências) numa thread própria: disco ocupado ou antivírus segurando o arquivo
// não param a interface. Só a versão mais nova de cada arquivo é gravada, e texto igual ao do disco é pulado.
class BackgroundFileWriter {
public:
    BackgroundFileWriter() = default;
    ~BackgroundFileWriter() { Stop(); }
    BackgroundFileWriter(const BackgroundFileWriter&) = delete;
    BackgroundFileWriter& operator=(const BackgroundFileWriter&) = delete;

    void Post(const std::string& path, std::string text) {
        if (path.empty() || text.empty()) return;
        {
            std::lock_guard<std::mutex> lk(mtx_);
            pending_[path] = std::move(text);
            if (!thread_.joinable()) {
                stop_ = false;
                thread_ = std::thread(&BackgroundFileWriter::Run, this);
            }
        }
        cv_.notify_one();
    }

    // Grava o que falta e encerra a thread. Um Post depois disso a abre de novo.
    void Stop() {
        {
            std::lock_guard<std::mutex> lk(mtx_);
            stop_ = true;
        }
        cv_.notify_one();
        if (thread_.joinable()) thread_.join();
    }

    // Faz alguns segundos que nada grava: disco cheio ou pasta sem permissão, não um arquivo preso por instantes
    bool Stuck() const { return stuck_.load(std::memory_order_relaxed); }

    uint32_t WritesDone() const {
        std::lock_guard<std::mutex> lk(mtx_);
        return writes_;
    }

private:
    static constexpr uint32_t kStopTries = 4;

    void Run() {
        std::unique_lock<std::mutex> lk(mtx_);
        uint32_t failures = 0, stop_failures = 0;
        for (;;) {
            cv_.wait(lk, [&] { return stop_ || !pending_.empty(); });
            if (pending_.empty()) return; // só sai com tudo gravado
            auto node = pending_.extract(pending_.begin());
            auto it = written_.find(node.key());
            if (it != written_.end() && it->second == node.mapped()) continue;
            lk.unlock();
            const bool ok = WriteFileAtomicUtf8(node.key(), node.mapped().data(), node.mapped().size(), true);
            lk.lock();
            if (ok) {
                ++writes_;
                written_[node.key()] = std::move(node.mapped());
                failures = 0;
                stuck_.store(false, std::memory_order_relaxed);
                continue;
            }
            // Disco cheio ou antivírus segurando o arquivo: guarda (se não chegou versão mais nova) e tenta de novo.
            // Encerrando, insiste só por um instante para não prender o fechamento do app
            if (stop_ && ++stop_failures >= kStopTries) continue;
            pending_.insert(std::move(node));
            if (failures >= 3) stuck_.store(true, std::memory_order_relaxed);
            const uint32_t wait_ms = stop_ ? 150u : std::min(500u << std::min(failures++, 4u), 5000u);
            cv_.wait_for(lk, std::chrono::milliseconds(wait_ms), [&, stopping = stop_] { return stop_ && !stopping; });
        }
    }

    mutable std::mutex mtx_;
    std::condition_variable cv_;
    std::map<std::string, std::string> pending_;
    std::map<std::string, std::string> written_;
    std::thread thread_;
    uint32_t writes_ = 0;
    bool stop_ = false;
    std::atomic<bool> stuck_{false};
};

} // namespace velox
