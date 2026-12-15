#pragma once

// Prioridade das threads que não podem esperar a vez (som e recepção da rede). Um jogo em prioridade Alta
// num PC fraco ocupa todos os núcleos e qualquer thread comum passa centenas de ms sem rodar.

#include <windows.h>
#include <avrt.h>

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <memory>
#include <mutex>
#include <thread>

namespace velox {

enum class RealtimeLevel {
    None = 0,     // nada deu certo: prioridade normal
    TimeCritical, // plano B: prioridade máxima da classe do processo (acima de um jogo em prioridade Alta)
    Mmcss,        // serviço de multimídia do Windows (reserva CPU para o som mesmo com tudo ocupado)
};

// true na thread que está dentro de um RealtimeThreadScope
inline bool& ThisThreadIsRealtime() {
    static thread_local bool rt = false;
    return rt;
}

// Sobe a prioridade da thread atual enquanto existir. Tenta o MMCSS ("Pro Audio" para som, "Games" para rede) e,
// se o serviço estiver parado, sem vagas ou sem a tarefa no registro (comum em Windows "enxuto"), usa TIME_CRITICAL.
class RealtimeThreadScope {
public:
    enum class Use { Audio, Network };

    explicit RealtimeThreadScope(Use use, bool allow_mmcss = true)
        : prev_priority_(GetThreadPriority(GetCurrentThread())), was_realtime_(ThisThreadIsRealtime()) {
        if (allow_mmcss) {
            const wchar_t* tasks[2] = {L"Pro Audio", L"Games"};
            if (use == Use::Network) tasks[0] = L"Games";
            for (const wchar_t* t : tasks) {
                DWORD idx = 0;
                mmcss_ = AvSetMmThreadCharacteristicsW(t, &idx);
                if (mmcss_) break;
            }
        }
        if (mmcss_) {
            if (use == Use::Audio) AvSetMmThreadPriority(mmcss_, AVRT_PRIORITY_HIGH);
            level_ = RealtimeLevel::Mmcss;
        } else if (SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_TIME_CRITICAL)) {
            level_ = RealtimeLevel::TimeCritical;
        }
        // Janela minimizada atrás do jogo: o Windows 11 põe o processo em modo econômico (EcoQoS) e a thread
        // cairia nos núcleos lentos em clock baixo. A voz fica de fora disso.
        THREAD_POWER_THROTTLING_STATE pt{};
        pt.Version = THREAD_POWER_THROTTLING_CURRENT_VERSION;
        pt.ControlMask = THREAD_POWER_THROTTLING_EXECUTION_SPEED;
        pt.StateMask = 0;
        SetThreadInformation(GetCurrentThread(), ThreadPowerThrottling, &pt, sizeof(pt));
        ThisThreadIsRealtime() = level_ != RealtimeLevel::None;
    }

    ~RealtimeThreadScope() {
        if (mmcss_) AvRevertMmThreadCharacteristics(mmcss_);
        if (level_ == RealtimeLevel::TimeCritical) SetThreadPriority(GetCurrentThread(), prev_priority_);
        ThisThreadIsRealtime() = was_realtime_;
    }

    RealtimeThreadScope(const RealtimeThreadScope&) = delete;
    RealtimeThreadScope& operator=(const RealtimeThreadScope&) = delete;

    RealtimeLevel Level() const { return level_; }

private:
    HANDLE mmcss_ = nullptr;
    int prev_priority_ = THREAD_PRIORITY_NORMAL;
    bool was_realtime_ = false;
    RealtimeLevel level_ = RealtimeLevel::None;
};

// Trava compartilhada com as threads de som. std::mutex no Windows não herda prioridade: se a interface perder a
// CPU com a trava na mão, a thread de som (que tem prioridade) espera junto e a voz picota. Quem não é de som sobe
// para TIME_CRITICAL só enquanto segura a trava (trechos de microssegundos) e volta ao normal ao soltar.
class RealtimeLock {
public:
    explicit RealtimeLock(std::mutex& m) : m_(m) {
        if (!ThisThreadIsRealtime()) {
            prev_priority_ = GetThreadPriority(GetCurrentThread());
            raised_ = prev_priority_ < THREAD_PRIORITY_TIME_CRITICAL &&
                      SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_TIME_CRITICAL) != 0;
        }
        m_.lock();
    }
    ~RealtimeLock() {
        m_.unlock();
        if (raised_) SetThreadPriority(GetCurrentThread(), prev_priority_);
    }

    RealtimeLock(const RealtimeLock&) = delete;
    RealtimeLock& operator=(const RealtimeLock&) = delete;

private:
    std::mutex& m_;
    int prev_priority_ = THREAD_PRIORITY_NORMAL;
    bool raised_ = false;
};

// Prioridade máxima por um instante, para uma chamada curta que não pode ficar na fila da CPU
class BriefPriorityBoost {
public:
    BriefPriorityBoost() : before_(GetThreadPriority(GetCurrentThread())) {
        if (before_ != THREAD_PRIORITY_ERROR_RETURN) SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_TIME_CRITICAL);
    }
    ~BriefPriorityBoost() {
        if (before_ != THREAD_PRIORITY_ERROR_RETURN) SetThreadPriority(GetCurrentThread(), before_);
    }
    BriefPriorityBoost(const BriefPriorityBoost&) = delete;
    BriefPriorityBoost& operator=(const BriefPriorityBoost&) = delete;

private:
    int before_;
};

// Há CPU sobrando no PC? Pelos contadores do Windows, entre uma chamada e a seguinte, sem esperar nada: quem está na
// prioridade baixa com todos os núcleos tomados não pode cochilar para descobrir, porque demora segundos para voltar.
class CpuUsageWatch {
public:
    enum class State { Unknown, Spare, Full };

    CpuUsageWatch() { Restart(); }
    void Restart() { Read(idle_, total_); }

    // Mede desde a última resposta. Intervalo curto demais não diz nada: os contadores andam de 15 em 15 ms
    State Check() {
        uint64_t idle = 0, total = 0;
        if (!Read(idle, total)) return State::Unknown;
        const State st = Judge(idle - idle_, total - total_, std::max(1u, std::thread::hardware_concurrency()));
        if (st == State::Unknown) return st;
        idle_ = idle;
        total_ = total;
        return st;
    }
    static State Judge(uint64_t idle, uint64_t total, uint32_t cores) {
        if (total < static_cast<uint64_t>(cores) * 400000u) return State::Unknown; // 40 ms, em unidades de 100 ns
        return idle * 100u < total * 8u ? State::Full : State::Spare;
    }

private:
    static bool Read(uint64_t& idle, uint64_t& total) {
        FILETIME i{}, k{}, u{};
        if (!GetSystemTimes(&i, &k, &u)) return false;
        const auto n = [](const FILETIME& f) { return (static_cast<uint64_t>(f.dwHighDateTime) << 32) | f.dwLowDateTime; };
        idle = n(i);
        total = n(k) + n(u); // o tempo do kernel já inclui o ocioso
        return true;
    }
    uint64_t idle_ = 0, total_ = 0;
};

// Vídeo roda abaixo da prioridade normal para não tirar quadro do jogo. Mas com um jogo em prioridade Alta isso
// vira zero: a imagem congela para quem assiste. Quando a thread prova que não está recebendo a CPU na hora,
// sobe para a faixa de tempo real (o gasto dela é de poucos ms por quadro) até alguém chamar Release.
class StarvationBoost {
public:
    void Update(bool starved) {
        if (!starved || scope_) return;
        before_ = GetThreadPriority(GetCurrentThread());
        // O serviço multimídia do Windows sozinho não segura com todos os núcleos tomados: a thread ainda parava 1 a 2 s.
        // Tem que ser antes de entrar nele: depois o Windows ignora o pedido
        SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_TIME_CRITICAL);
        scope_ = std::make_unique<RealtimeThreadScope>(RealtimeThreadScope::Use::Network);
    }
    // O quadro demora mais do que devia: é o encoder que é lento ou é a CPU que não vem? Perdendo a vez no meio da
    // conta, as duas coisas parecem iguais. Dormir 1 ms responde: com a CPU livre volta em 1 ou 2 ms; com um jogo em
    // prioridade Alta volta em dezenas. Custa ~5 ms e só roda quando já está atrasado (no máximo uma vez por segundo).
    void Probe() {
        if (scope_) return;
        const auto t0 = std::chrono::steady_clock::now();
        // Para no primeiro cochilo longo: com todos os núcleos tomados cada um deles podia durar segundos
        long long ms = 0;
        for (int i = 0; i < 3 && ms <= 60; ++i) {
            Sleep(1);
            ms = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - t0).count();
        }
        Update(ms > 60); // sem o timer de 1 ms ligado, 3 x Sleep(1) folgado dá até ~47 ms
    }
    void Release() {
        if (!scope_) return;
        scope_.reset();
        if (before_ != THREAD_PRIORITY_ERROR_RETURN) SetThreadPriority(GetCurrentThread(), before_);
    }
    bool Active() const { return scope_ != nullptr; }

private:
    std::unique_ptr<RealtimeThreadScope> scope_;
    int before_ = THREAD_PRIORITY_ERROR_RETURN;
};

// Prioridade das threads de vídeo (tela, câmera e quem assiste): abaixo do jogo enquanto há CPU sobrando, na frente
// quando todos os núcleos estão tomados, senão a imagem congela ou nem chega a abrir. Confere uma vez por segundo.
class VideoThreadPriority {
public:
    VideoThreadPriority() { Idle(); }

    // Abrindo ou sem trabalho: dormir não gasta CPU, e assim a thread acorda e abre câmera, encoder ou decoder na hora
    void Idle() {
        if (low_) SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_TIME_CRITICAL);
        low_ = held_ = false;
        checked_ms_ = 0;
        watch_.Restart();
    }
    void Working(uint32_t now_ms) {
        if (checked_ms_ != 0 && now_ms - checked_ms_ < 1000u) return;
        const auto st = watch_.Check();
        if (st == CpuUsageWatch::State::Unknown) return; // cedo demais: continua como está e pergunta no próximo quadro
        checked_ms_ = now_ms | 1u;
        if (st == CpuUsageWatch::State::Full) Boost();
        else if (!held_) Drop();
    }
    // A thread provou que não recebe a CPU na hora (jogo em prioridade Alta): fica na frente até o próximo Idle
    void Starved() {
        held_ = true;
        Boost();
    }
    bool Boosted() const { return boost_.Active(); }
    void Probe() {
        if (Boosted()) return;
        boost_.Probe();
        if (Boosted()) {
            held_ = true;
            low_ = false;
        }
    }

private:
    // Nunca desce para subir em seguida: com a CPU tomada, um instante na prioridade baixa custa segundos na fila
    void Boost() {
        boost_.Update(true);
        low_ = false;
    }
    void Drop() {
        if (low_) return;
        boost_.Release();
        SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_BELOW_NORMAL);
        low_ = true;
    }
    CpuUsageWatch watch_;
    StarvationBoost boost_;
    bool low_ = true;
    bool held_ = false;
    uint32_t checked_ms_ = 0;
};

} // namespace velox
