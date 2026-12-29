#pragma once
// Peças dos testes com vários processos (--rede-ruim e --medidas): o repassador que faz o papel da internet entre
// os clientes e o servidor, e o processo filho ligado por canos. Cada arquivo de teste leva a sua cópia.

#include "common/protocol.hpp"

#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>

#include <algorithm>
#include <atomic>
#include <cstdio>
#include <deque>
#include <functional>
#include <map>
#include <mutex>
#include <queue>
#include <random>
#include <string>
#include <thread>
#include <vector>

namespace velox {
namespace {

constexpr const char* kIpRuim = "127.0.0.2"; // o repassador atende aqui, nas mesmas portas do servidor (127.0.0.1)

struct PerfilRede {
    double perda = 0, duplica = 0, estraga = 0, corta = 0; // 0..1
    int atraso_ms = 0, variacao_ms = 0;
    bool udp_mudo = false;
    bool tcp_parado = false;
};

class Repassador {
public:
    bool Start(uint16_t tcp_port, uint16_t udp_port) {
        tcp_port_ = tcp_port;
        udp_port_ = udp_port;
        udp_listen_ = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
        tcp_listen_ = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
        int reuse = 1;
        setsockopt(udp_listen_, SOL_SOCKET, SO_REUSEADDR, reinterpret_cast<char*>(&reuse), sizeof(reuse));
        setsockopt(tcp_listen_, SOL_SOCKET, SO_REUSEADDR, reinterpret_cast<char*>(&reuse), sizeof(reuse));
        sockaddr_in a = Addr(kIpRuim, udp_port);
        if (bind(udp_listen_, reinterpret_cast<sockaddr*>(&a), sizeof(a)) != 0) return false;
        Prepara(udp_listen_);
        a = Addr(kIpRuim, tcp_port);
        if (bind(tcp_listen_, reinterpret_cast<sockaddr*>(&a), sizeof(a)) != 0 || listen(tcp_listen_, 8) != 0) return false;
        run_ = true;
        udp_th_ = std::thread([this] { UdpLoop(); });
        tcp_th_ = std::thread([this] { TcpLoop(); });
        return true;
    }
    void Stop() {
        run_ = false;
        if (udp_th_.joinable()) udp_th_.join();
        if (tcp_th_.joinable()) tcp_th_.join();
        if (udp_listen_ != INVALID_SOCKET) closesocket(udp_listen_);
        if (tcp_listen_ != INVALID_SOCKET) closesocket(tcp_listen_);
        udp_listen_ = tcp_listen_ = INVALID_SOCKET;
    }
    ~Repassador() { Stop(); }

    void Perfil(const PerfilRede& p) {
        std::lock_guard<std::mutex> lk(m_);
        perfil_ = p;
    }
    // Bytes que passaram (sem os cabeçalhos de IP/UDP/TCP): subida = cliente -> servidor, descida = o contrário
    struct Contagem {
        uint64_t tcp_sobe = 0, tcp_desce = 0, udp_sobe = 0, udp_desce = 0;
        std::map<uint64_t, std::pair<uint64_t, uint64_t>> udp_por_cliente; // ip:porta do cliente -> (sobe, desce)
    };
    Contagem Conta() {
        std::lock_guard<std::mutex> lk(conta_m_);
        return conta_;
    }
    void ZeraConta() {
        std::lock_guard<std::mutex> lk(conta_m_);
        conta_ = {};
    }
    void CortaTcp() { ++corta_tcp_; }      // derruba as conexões de uma vez (RST)
    void TrocaPortaNat() { ++troca_nat_; } // o roteador esqueceu o mapeamento: os pacotes saem de outra porta

private:
    struct Pacote {
        uint64_t due = 0;
        uint64_t ordem = 0;
        SOCKET s = INVALID_SOCKET;
        sockaddr_in to{};
        uint64_t cliente = 0;
        bool sobe = false;
        std::vector<char> d;
        bool operator<(const Pacote& o) const { return due != o.due ? due > o.due : ordem > o.ordem; }
    };
    using FilaTcp = std::deque<std::pair<uint64_t, std::vector<char>>>;
    struct ConexaoTcp {
        SOCKET a = INVALID_SOCKET, b = INVALID_SOCKET;
        FilaTcp ab, ba;
        uint64_t ult_ab = 0, ult_ba = 0;
    };

    static sockaddr_in Addr(const char* ip, uint16_t port) {
        sockaddr_in a{};
        a.sin_family = AF_INET;
        a.sin_port = htons(port);
        inet_pton(AF_INET, ip, &a.sin_addr);
        return a;
    }
    static void Prepara(SOCKET s) {
        int b = 8 * 1024 * 1024;
        setsockopt(s, SOL_SOCKET, SO_RCVBUF, reinterpret_cast<char*>(&b), sizeof(b));
        u_long nb = 1;
        ioctlsocket(s, FIONBIO, &nb);
        DWORD off = 0, got = 0; // sem isto um ICMP "porta fechada" vira erro no recvfrom seguinte
        WSAIoctl(s, 0x9800000Cu /* SIO_UDP_CONNRESET */, &off, sizeof(off), nullptr, 0, &got, nullptr, nullptr);
    }
    PerfilRede Agora() {
        std::lock_guard<std::mutex> lk(m_);
        return perfil_;
    }
    static bool Sorte(std::mt19937& r, double p) { return p > 0 && std::uniform_real_distribution<double>(0, 1)(r) < p; }

    void Agenda(SOCKET s, const sockaddr_in& to, const char* d, int n, uint64_t cliente, bool sobe) {
        const PerfilRede p = Agora();
        if (p.udp_mudo || Sorte(rng_udp_, p.perda)) return;
        const int copias = Sorte(rng_udp_, p.duplica) ? 2 : 1;
        for (int i = 0; i < copias; ++i) {
            Pacote k;
            k.s = s;
            k.to = to;
            k.cliente = cliente;
            k.sobe = sobe;
            k.d.assign(d, d + n);
            if (n > 1 && Sorte(rng_udp_, p.corta)) k.d.resize(1 + rng_udp_() % static_cast<unsigned>(n - 1));
            if (Sorte(rng_udp_, p.estraga)) k.d[rng_udp_() % k.d.size()] ^= static_cast<char>(1u << (rng_udp_() % 8));
            const int var = p.variacao_ms > 0 ? static_cast<int>(rng_udp_() % static_cast<unsigned>(p.variacao_ms + 1)) : 0;
            k.due = NowSteadyUs() + static_cast<uint64_t>(p.atraso_ms + var) * 1000u;
            k.ordem = ++ordem_;
            fila_.push(std::move(k));
        }
    }

    void UdpLoop() {
        SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_TIME_CRITICAL);
        const sockaddr_in srv = Addr("127.0.0.1", udp_port_);
        std::map<uint64_t, SOCKET> saida; // cliente (ip:porta) -> socket para o servidor
        std::map<SOCKET, sockaddr_in> volta;
        const auto chave = [](const sockaddr_in& a) { return (static_cast<uint64_t>(a.sin_addr.s_addr) << 16) | a.sin_port; };
        std::vector<SOCKET> velhos;
        int nat = 0;
        std::vector<char> buf(65536);
        while (run_) {
            if (nat != troca_nat_) {
                nat = troca_nat_;
                for (auto& [k, s] : saida) velhos.push_back(s);
                saida.clear();
                volta.clear(); // o que vier para a porta antiga se perde, como num roteador
            }
            fd_set r;
            FD_ZERO(&r);
            FD_SET(udp_listen_, &r);
            for (auto& [s, c] : volta) FD_SET(s, &r);
            uint64_t now = NowSteadyUs();
            long espera = 5000;
            if (!fila_.empty()) {
                espera = fila_.top().due <= now ? 0 : static_cast<long>(std::min<uint64_t>(fila_.top().due - now, 5000));
            }
            timeval tv{0, espera};
            if (select(0, &r, nullptr, nullptr, &tv) > 0) {
                for (auto& [s, cli] : volta) {
                    if (!FD_ISSET(s, &r)) continue;
                    int n;
                    while ((n = recv(s, buf.data(), static_cast<int>(buf.size()), 0)) > 0) Agenda(udp_listen_, cli, buf.data(), n, chave(cli), false);
                }
                if (FD_ISSET(udp_listen_, &r)) {
                    sockaddr_in from{};
                    int fl = sizeof(from), n;
                    while ((n = recvfrom(udp_listen_, buf.data(), static_cast<int>(buf.size()), 0,
                                         reinterpret_cast<sockaddr*>(&from), &fl)) > 0) {
                        const uint64_t key = chave(from);
                        auto it = saida.find(key);
                        if (it == saida.end()) {
                            SOCKET s = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
                            sockaddr_in me = Addr("127.0.0.1", 0);
                            bind(s, reinterpret_cast<sockaddr*>(&me), sizeof(me));
                            Prepara(s);
                            it = saida.emplace(key, s).first;
                            volta[s] = from;
                        }
                        Agenda(it->second, srv, buf.data(), n, key, true);
                        fl = sizeof(from);
                    }
                }
            }
            now = NowSteadyUs();
            while (!fila_.empty() && fila_.top().due <= now) {
                const Pacote& k = fila_.top();
                if (sendto(k.s, k.d.data(), static_cast<int>(k.d.size()), 0, reinterpret_cast<const sockaddr*>(&k.to), sizeof(k.to)) > 0) {
                    std::lock_guard<std::mutex> lk(conta_m_);
                    auto& c = conta_.udp_por_cliente[k.cliente];
                    (k.sobe ? conta_.udp_sobe : conta_.udp_desce) += k.d.size();
                    (k.sobe ? c.first : c.second) += k.d.size();
                }
                fila_.pop();
            }
        }
        for (auto& [k, s] : saida) closesocket(s);
        for (SOCKET s : velhos) closesocket(s);
    }

    void Move(SOCKET de, SOCKET para, FilaTcp& f, uint64_t& ult, bool& vivo, bool legivel, bool sobe) {
        const PerfilRede p = Agora();
        if (legivel && f.size() < 64) {
            char buf[16384];
            const int n = recv(de, buf, sizeof(buf), 0);
            if (n == 0 || (n < 0 && WSAGetLastError() != WSAEWOULDBLOCK)) {
                vivo = false;
                return;
            }
            if (n > 0) {
                // Perda no TCP não some com dado nenhum: vira espera de retransmissão para tudo que vem atrás
                uint64_t due = NowSteadyUs() + static_cast<uint64_t>(p.atraso_ms) * 1000u + (Sorte(rng_tcp_, p.perda) ? 250000u : 0u);
                due = std::max(due, ult);
                ult = due;
                f.emplace_back(due, std::vector<char>(buf, buf + n));
            }
        }
        while (!p.tcp_parado && !f.empty() && f.front().first <= NowSteadyUs()) {
            auto& d = f.front().second;
            const int n = send(para, d.data(), static_cast<int>(d.size()), 0);
            if (n <= 0) {
                if (WSAGetLastError() != WSAEWOULDBLOCK) vivo = false;
                break;
            }
            {
                std::lock_guard<std::mutex> lk(conta_m_);
                (sobe ? conta_.tcp_sobe : conta_.tcp_desce) += static_cast<uint64_t>(n);
            }
            d.erase(d.begin(), d.begin() + n);
            if (!d.empty()) break;
            f.pop_front();
        }
    }

    static void Fecha(ConexaoTcp& c, bool rst) {
        for (SOCKET s : {c.a, c.b}) {
            if (s == INVALID_SOCKET) continue;
            linger l{1, 0};
            if (rst) setsockopt(s, SOL_SOCKET, SO_LINGER, reinterpret_cast<char*>(&l), sizeof(l));
            closesocket(s);
        }
    }

    void TcpLoop() {
        SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_TIME_CRITICAL);
        std::vector<ConexaoTcp> cs;
        int cortes = 0;
        while (run_) {
            if (cortes != corta_tcp_) {
                cortes = corta_tcp_;
                for (auto& c : cs) Fecha(c, true);
                cs.clear();
            }
            fd_set r;
            FD_ZERO(&r);
            FD_SET(tcp_listen_, &r);
            bool pendente = false;
            for (auto& c : cs) {
                if (c.ab.size() < 64) FD_SET(c.a, &r);
                if (c.ba.size() < 64) FD_SET(c.b, &r);
                pendente = pendente || !c.ab.empty() || !c.ba.empty();
            }
            timeval tv{0, pendente ? 1000 : 20000};
            if (select(0, &r, nullptr, nullptr, &tv) < 0) FD_ZERO(&r);
            if (FD_ISSET(tcp_listen_, &r)) {
                ConexaoTcp c;
                c.a = accept(tcp_listen_, nullptr, nullptr);
                c.b = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
                sockaddr_in s = Addr("127.0.0.1", tcp_port_);
                if (c.a != INVALID_SOCKET && connect(c.b, reinterpret_cast<sockaddr*>(&s), sizeof(s)) == 0) {
                    u_long nb = 1;
                    int nd = 1;
                    for (SOCKET k : {c.a, c.b}) {
                        ioctlsocket(k, FIONBIO, &nb);
                        setsockopt(k, IPPROTO_TCP, TCP_NODELAY, reinterpret_cast<char*>(&nd), sizeof(nd));
                    }
                    cs.push_back(std::move(c));
                } else {
                    Fecha(c, true);
                }
                continue; // a lista mudou: refaz o conjunto do select
            }
            for (size_t i = 0; i < cs.size();) {
                auto& c = cs[i];
                bool vivo = true;
                Move(c.a, c.b, c.ab, c.ult_ab, vivo, FD_ISSET(c.a, &r) != 0, true);
                if (vivo) Move(c.b, c.a, c.ba, c.ult_ba, vivo, FD_ISSET(c.b, &r) != 0, false);
                if (vivo) {
                    ++i;
                    continue;
                }
                Fecha(c, false);
                cs.erase(cs.begin() + static_cast<ptrdiff_t>(i));
            }
        }
        for (auto& c : cs) Fecha(c, false);
    }

    SOCKET udp_listen_ = INVALID_SOCKET, tcp_listen_ = INVALID_SOCKET;
    uint16_t tcp_port_ = 0, udp_port_ = 0;
    std::atomic<bool> run_{false};
    std::atomic<int> corta_tcp_{0}, troca_nat_{0};
    std::mutex m_;
    PerfilRede perfil_;
    std::mutex conta_m_;
    Contagem conta_;
    std::mt19937 rng_udp_{20251215u}, rng_tcp_{20251216u};
    uint64_t ordem_ = 0;
    std::priority_queue<Pacote> fila_;
    std::thread udp_th_, tcp_th_;
};

// Processo filho com a entrada e a saída ligadas por canos; morre junto com este
class Filho {
public:
    bool Start(const std::string& args, DWORD_PTR nucleos, DWORD prioridade) {
        SECURITY_ATTRIBUTES sa{sizeof(sa), nullptr, TRUE};
        HANDLE in_r = nullptr, out_w = nullptr;
        if (!CreatePipe(&in_r, &in_w_, &sa, 0) || !CreatePipe(&out_r_, &out_w, &sa, 0)) return false;
        SetHandleInformation(in_w_, HANDLE_FLAG_INHERIT, 0);
        SetHandleInformation(out_r_, HANDLE_FLAG_INHERIT, 0);
        job_ = CreateJobObjectW(nullptr, nullptr);
        JOBOBJECT_EXTENDED_LIMIT_INFORMATION li{};
        li.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE;
        SetInformationJobObject(job_, JobObjectExtendedLimitInformation, &li, sizeof(li));
        STARTUPINFOW si{};
        si.cb = sizeof(si);
        si.dwFlags = STARTF_USESTDHANDLES;
        si.hStdInput = in_r;
        si.hStdOutput = out_w;
        si.hStdError = GetStdHandle(STD_ERROR_HANDLE);
        wchar_t exe[MAX_PATH * 2]{};
        GetModuleFileNameW(nullptr, exe, MAX_PATH * 2);
        std::wstring cmd = L"\"" + std::wstring(exe) + L"\" " + std::wstring(args.begin(), args.end());
        const bool ok = CreateProcessW(nullptr, cmd.data(), nullptr, nullptr, TRUE,
                                       CREATE_SUSPENDED | CREATE_NO_WINDOW | prioridade, nullptr, nullptr, &si, &pi_) != FALSE;
        CloseHandle(in_r);
        CloseHandle(out_w);
        if (!ok) return false;
        AssignProcessToJobObject(job_, pi_.hProcess);
        if (nucleos) SetProcessAffinityMask(pi_.hProcess, nucleos);
        ResumeThread(pi_.hThread);
        return true;
    }
    void Manda(const std::string& s) {
        DWORD w = 0;
        WriteFile(in_w_, (s + "\n").data(), static_cast<DWORD>(s.size() + 1), &w, nullptr);
    }
    // Próxima linha que começa com "pre"; as outras são mostradas
    bool Espera(const std::string& pre, std::string& linha, int timeout_ms) {
        const uint32_t t0 = NowSteadyMs();
        for (;;) {
            size_t p;
            while ((p = buf_.find('\n')) != std::string::npos) {
                std::string l = buf_.substr(0, p);
                buf_.erase(0, p + 1);
                if (!l.empty() && l.back() == '\r') l.pop_back();
                if (l.rfind(pre, 0) == 0) {
                    linha = l;
                    return true;
                }
                if (!l.empty()) std::printf("    | %s\n", l.c_str());
            }
            DWORD av = 0;
            if (!PeekNamedPipe(out_r_, nullptr, 0, nullptr, &av, nullptr)) return false;
            if (av > 0) {
                char t[4096];
                DWORD got = 0;
                if (ReadFile(out_r_, t, std::min<DWORD>(av, sizeof(t)), &got, nullptr)) buf_.append(t, got);
                continue;
            }
            if (NowSteadyMs() - t0 > static_cast<uint32_t>(timeout_ms)) return false;
            Sleep(10);
        }
    }
    HANDLE Processo() const { return pi_.hProcess; }
    void Congela(bool on) {
        using Fn = LONG(NTAPI*)(HANDLE);
        const HMODULE nt = GetModuleHandleW(L"ntdll.dll");
        const auto fn = reinterpret_cast<Fn>(reinterpret_cast<void*>(GetProcAddress(nt, on ? "NtSuspendProcess" : "NtResumeProcess")));
        if (fn) fn(pi_.hProcess);
    }
    void Stop() {
        if (job_) CloseHandle(job_); // encerra o filho
        for (HANDLE h : {in_w_, out_r_, pi_.hProcess, pi_.hThread}) if (h) CloseHandle(h);
        job_ = in_w_ = out_r_ = nullptr;
        pi_ = {};
    }
    ~Filho() { Stop(); }

private:
    HANDLE in_w_ = nullptr, out_r_ = nullptr, job_ = nullptr;
    PROCESS_INFORMATION pi_{};
    std::string buf_;
};

[[maybe_unused]] bool Ate(const std::function<bool()>& pred, int timeout_ms, const std::function<void()>& tick) {
    const uint32_t t0 = NowSteadyMs();
    while (!pred()) {
        if (NowSteadyMs() - t0 > static_cast<uint32_t>(timeout_ms)) return false;
        tick();
        Sleep(10);
    }
    return true;
}

} // namespace
} // namespace velox
