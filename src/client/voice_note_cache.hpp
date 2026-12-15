#pragma once

// Mensagens de áudio do chat: abre o arquivo e mede as ondinhas fora da thread da interface, e guarda só isso (poucos
// bytes por mensagem). O som em si, que ocupa 23 MB por 2 minutos, só existe enquanto está sendo ouvido.
// Antes cada áudio na tela era decodificado na interface e ficava inteiro na memória, até doze de uma vez.

#include "audio/voice_note.hpp"

#include <array>
#include <condition_variable>
#include <cstdint>
#include <deque>
#include <mutex>
#include <string>
#include <thread>
#include <unordered_map>

namespace velox {

class VoiceNoteCache {
public:
    enum class State : uint8_t { Loading, Ready, Failed };
    struct Info {
        State state = State::Loading;
        uint32_t duration_ms = 0;
        std::array<float, kVoiceNoteWaveformBars> bars{};
    };
    struct Playable {
        std::string id;
        DecodedVoiceNote audio;
        float start = 0.0f;
        bool ok = false;
    };

    VoiceNoteCache() = default;
    ~VoiceNoteCache();
    VoiceNoteCache(const VoiceNoteCache&) = delete;
    VoiceNoteCache& operator=(const VoiceNoteCache&) = delete;

    void SetSynchronous(bool on) { sync_ = on; } // testes e vitrine: resolve na hora
    // Duração e ondinhas do arquivo; na primeira vez manda medir e devolve Loading
    Info Get(const std::string& id, const std::string& path);
    // Pede o som para tocar a partir de start (0..1). Fica pronto em TakePlayable; pedir outro desiste do anterior
    void RequestPlay(const std::string& id, const std::string& path, float start);
    bool TakePlayable(Playable& out);
    bool WaitingPlay(const std::string& id) const;
    bool Busy() const; // algo em andamento: a interface continua desenhando para mostrar quando ficar pronto

private:
    struct Entry {
        std::string path;
        Info info;
    };
    struct Job {
        std::string id, path;
        float start = 0.0f;
        bool play = false;
    };
    void Push(Job job);
    void Run(const Job& job);
    void WorkerMain();

    bool sync_ = false;
    mutable std::mutex mtx_;
    std::condition_variable cv_;
    std::thread worker_;
    bool stop_ = false;
    bool working_ = false;
    std::deque<Job> jobs_;
    std::unordered_map<std::string, Entry> entries_;
    std::string play_wanted_; // id do último pedido de tocar; vazio = ninguém espera
    Playable playable_;
    bool has_playable_ = false;
};

} // namespace velox
