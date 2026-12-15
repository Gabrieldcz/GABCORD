// Prova de ponta a ponta com a rede ruim e o PC sem CPU sobrando: --rede-ruim
//
// Processo 1 (este): servidor de verdade + um repassador TCP/UDP no meio do caminho, que perde, atrasa, duplica,
//   embaralha, estraga e corta o que passa. Faz o papel da internet e do servidor, que ficam em outra máquina.
// Processo 2: dois ClientCore de verdade numa call, cada um mandando voz a cada 20 ms.
// Processo 3: o "jogo": threads em prioridade alta ocupando todos os núcleos que o processo 2 pode usar.
//   Os dois ficam presos em dois núcleos para a prova não travar o PC de quem roda.
//
// --resistencia [voltas]: conecta, entra na call, troca de canal, conversa e desconecta centenas de vezes e compara
//   memória, handles e threads do começo e do fim.
//
// Nada aqui fala com a internet nem com o Supabase.

#include "rede_teste.hpp"
#include "common/app_paths.hpp"
#include "common/nat_traversal.hpp"
#include "common/net_socket.hpp"
#include "common/protocol.hpp"
#include "server/velox_server.hpp"

#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>
#include <mmsystem.h>
#include <psapi.h>
#include <tlhelp32.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <deque>
#include <filesystem>
#include <functional>
#include <map>
#include <mutex>
#include <queue>
#include <random>
#include <sstream>
#include <string>
#include <thread>
#include <vector>

using namespace velox;

namespace {

int g_rede_failures = 0;

#define RCHECK(cond, msg) do { \
    if (!(cond)) { \
        std::fprintf(stderr, "  [FAIL] %s (line %d)\n", msg, __LINE__); \
        ++g_rede_failures; \
    } else { \
        std::printf("  [PASS] %s\n", msg); \
    } \
} while (0)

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
    void CortaTcp() { ++corta_tcp_; }      // derruba as conexões de uma vez (RST)
    void TrocaPortaNat() { ++troca_nat_; } // o roteador esqueceu o mapeamento: os pacotes saem de outra porta

private:
    struct Pacote {
        uint64_t due = 0;
        uint64_t ordem = 0;
        SOCKET s = INVALID_SOCKET;
        sockaddr_in to{};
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

    void Agenda(SOCKET s, const sockaddr_in& to, const char* d, int n) {
        const PerfilRede p = Agora();
        if (p.udp_mudo || Sorte(rng_udp_, p.perda)) return;
        const int copias = Sorte(rng_udp_, p.duplica) ? 2 : 1;
        for (int i = 0; i < copias; ++i) {
            Pacote k;
            k.s = s;
            k.to = to;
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
                    while ((n = recv(s, buf.data(), static_cast<int>(buf.size()), 0)) > 0) Agenda(udp_listen_, cli, buf.data(), n);
                }
                if (FD_ISSET(udp_listen_, &r)) {
                    sockaddr_in from{};
                    int fl = sizeof(from), n;
                    while ((n = recvfrom(udp_listen_, buf.data(), static_cast<int>(buf.size()), 0,
                                         reinterpret_cast<sockaddr*>(&from), &fl)) > 0) {
                        const uint64_t key = (static_cast<uint64_t>(from.sin_addr.s_addr) << 16) | from.sin_port;
                        auto it = saida.find(key);
                        if (it == saida.end()) {
                            SOCKET s = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
                            sockaddr_in me = Addr("127.0.0.1", 0);
                            bind(s, reinterpret_cast<sockaddr*>(&me), sizeof(me));
                            Prepara(s);
                            it = saida.emplace(key, s).first;
                            volta[s] = from;
                        }
                        Agenda(it->second, srv, buf.data(), n);
                        fl = sizeof(from);
                    }
                }
            }
            now = NowSteadyUs();
            while (!fila_.empty() && fila_.top().due <= now) {
                const Pacote& k = fila_.top();
                sendto(k.s, k.d.data(), static_cast<int>(k.d.size()), 0, reinterpret_cast<const sockaddr*>(&k.to), sizeof(k.to));
                fila_.pop();
            }
        }
        for (auto& [k, s] : saida) closesocket(s);
        for (SOCKET s : velhos) closesocket(s);
    }

    void Move(SOCKET de, SOCKET para, FilaTcp& f, uint64_t& ult, bool& vivo, bool legivel) {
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
                Move(c.a, c.b, c.ab, c.ult_ab, vivo, FD_ISSET(c.a, &r) != 0);
                if (vivo) Move(c.b, c.a, c.ba, c.ult_ba, vivo, FD_ISSET(c.b, &r) != 0);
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

bool Ate(const std::function<bool()>& pred, int timeout_ms, const std::function<void()>& tick) {
    const uint32_t t0 = NowSteadyMs();
    while (!pred()) {
        if (NowSteadyMs() - t0 > static_cast<uint32_t>(timeout_ms)) return false;
        tick();
        Sleep(10);
    }
    return true;
}

// ---------------------------------------------------------------------------
// Processo 2: os dois clientes
// ---------------------------------------------------------------------------

struct LadoVoz {
    std::mutex m;
    std::map<uint32_t, int> vistos; // sequência -> vezes
    std::vector<uint32_t> atraso_us;
    uint64_t ult_us = 0;
    uint32_t maior_buraco_ms = 0;
    uint32_t enviados = 0;
    uint32_t tarde = 0; // passou de 200 ms: já não serve para tocar
};

struct PacoteVozTeste {
    uint64_t t_us;
    uint32_t fase;
    uint32_t n;
    uint8_t resto[72];
};

int RunClientes(uint16_t tcp_port) {
    std::setvbuf(stdout, nullptr, _IONBF, 0);
    timeBeginPeriod(1);
    std::error_code ec;
    const auto dir = std::filesystem::temp_directory_path(ec) / ("gabcord_rede_" + std::to_string(GetCurrentProcessId()));
    std::filesystem::create_directories(dir, ec);
    SetAppDataDirForTests(dir.string());

    InviteLinkData d;
    d.custom_host = kIpRuim;
    d.port = tcp_port;
    d.server_name = "Rede";
    const std::string link = EncodeInviteLink(d);

    ClientCore cs[2];
    LadoVoz lado[2]; // lado[i]: o que o cliente i recebe
    std::atomic<uint32_t> fase{0};
    std::atomic<bool> fala{false}, vivo{true};
    for (int i = 0; i < 2; ++i) {
        cs[i].Config().username = i == 0 ? "Ana" : "Beto";
        RedeTeste::Login(cs[i]);
        RedeTeste::AoReceber(cs[i], [&, i](uint32_t, uint32_t, const uint8_t* p, size_t n) {
            if (n != sizeof(PacoteVozTeste)) return;
            PacoteVozTeste v;
            std::memcpy(&v, p, sizeof(v));
            if (v.fase != fase.load()) return;
            const uint64_t now = NowSteadyUs();
            auto& l = lado[i];
            std::lock_guard<std::mutex> lk(l.m);
            if (++l.vistos[v.n] > 1) return;
            const uint32_t at = static_cast<uint32_t>(now - v.t_us);
            l.atraso_us.push_back(at);
            if (at > 200000u) ++l.tarde;
            if (l.ult_us) l.maior_buraco_ms = std::max(l.maior_buraco_ms, static_cast<uint32_t>((now - l.ult_us) / 1000u));
            l.ult_us = now;
        });
    }
    auto tick = [&] {
        for (auto& c : cs) {
            c.TickUi();
            c.GetSnapshotPtr();
        }
    };
    uint64_t gid = 0, vch = 0, tch = 0;
    auto na_call = [&](int i) {
        auto s = cs[i].GetSnapshotPtr();
        if (s->conn_state != ConnectionState::Connected || s->active_voice_channel_id == 0) return false;
        int n = 0;
        for (const auto& p : s->peers) if (p.voice_channel_id == s->active_voice_channel_id) ++n;
        return n == 2;
    };
    for (auto& c : cs) c.JoinByInviteLink(link);
    const bool conectou = Ate([&] {
        for (auto& c : cs) {
            auto s = c.GetSnapshotPtr();
            if (s->conn_state != ConnectionState::Connected || s->guilds.empty()) return false;
        }
        return true;
    }, 10000, tick);
    if (conectou) {
        auto s = cs[0].GetSnapshotPtr();
        gid = s->guilds[0].id;
        for (const auto& ch : s->guilds[0].channels) {
            if (ch.type == ChannelType::Voice && vch == 0) vch = ch.id;
            if (ch.type == ChannelType::Text && tch == 0) tch = ch.id;
        }
        for (auto& c : cs) c.JoinVoiceChannel(gid, vch);
    } else {
        for (auto& c : cs) std::printf("cliente: %s\n", c.GetSnapshotPtr()->status_message.c_str());
    }
    const bool call = conectou && Ate([&] { return na_call(0) && na_call(1); }, 8000, tick);
    std::printf("PRONTO %d\n", call ? 1 : 0);

    // O microfone de verdade: um pacote a cada 20 ms numa thread de tempo real, como a captura do WASAPI
    std::thread mic([&] {
        SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_TIME_CRITICAL);
        uint32_t seq = 1;
        uint64_t prox = NowSteadyUs();
        while (vivo) {
            prox += 20000;
            const uint64_t now = NowSteadyUs();
            if (prox > now) Sleep(static_cast<DWORD>((prox - now + 999) / 1000));
            else if (now - prox > 200000) prox = now; // o PC congelou: não manda a fala velha de uma vez
            if (!fala) continue;
            ++seq;
            for (int i = 0; i < 2; ++i) {
                PacoteVozTeste v{};
                v.t_us = NowSteadyUs();
                v.fase = fase;
                v.n = seq;
                {
                    std::lock_guard<std::mutex> lk(lado[1 - i].m);
                    ++lado[1 - i].enviados;
                }
                RedeTeste::Voz(cs[i], reinterpret_cast<const uint8_t*>(&v), sizeof(v), seq);
            }
        }
    });

    std::atomic<bool> fim{false};
    std::mutex qm;
    std::queue<std::string> q;
    std::thread leitor([&] {
        char l[256];
        while (std::fgets(l, sizeof(l), stdin)) {
            std::lock_guard<std::mutex> lk(qm);
            q.push(l);
        }
        fim = true;
    });
    uint32_t chat_n = 0;
    while (!fim) {
        std::string cmd;
        {
            std::lock_guard<std::mutex> lk(qm);
            if (!q.empty()) {
                cmd = q.front();
                q.pop();
            }
        }
        if (cmd.empty()) {
            tick();
            Sleep(16);
            continue;
        }
        std::istringstream is(cmd);
        std::string op;
        is >> op;
        if (op == "fim") break;
        if (op == "fala") { // começa uma fase nova
            for (auto& l : lado) {
                std::lock_guard<std::mutex> lk(l.m);
                l.vistos.clear();
                l.atraso_us.clear();
                l.ult_us = 0;
                l.maior_buraco_ms = l.enviados = l.tarde = 0;
            }
            ++fase;
            fala = true;
            std::printf("OK\n");
        } else if (op == "cala") { // para de falar, espera o que está no caminho e conta
            fala = false;
            Ate([] { return false; }, 700, tick);
            uint32_t env = 0, rec = 0, dup = 0, buraco = 0, tarde = 0;
            std::vector<uint32_t> at;
            for (auto& l : lado) {
                std::lock_guard<std::mutex> lk(l.m);
                env += l.enviados;
                rec += static_cast<uint32_t>(l.vistos.size());
                for (auto& [s, n] : l.vistos) if (n > 1) dup += static_cast<uint32_t>(n - 1);
                at.insert(at.end(), l.atraso_us.begin(), l.atraso_us.end());
                buraco = std::max(buraco, l.maior_buraco_ms);
                tarde += l.tarde;
            }
            std::sort(at.begin(), at.end());
            auto pc = [&](double p) {
                return at.empty() ? 0.0 : at[std::min(at.size() - 1, static_cast<size_t>(p * static_cast<double>(at.size())))] / 1000.0;
            };
            std::printf("VOZ %u %u %u %.1f %.1f %.1f %.1f %u %u %d\n", env, rec, dup, pc(0.5), pc(0.95), pc(0.99),
                        at.empty() ? 0.0 : at.back() / 1000.0, buraco, tarde, (na_call(0) && na_call(1)) ? 1 : 0);
        } else if (op == "espera_call") { // quanto demora para os dois estarem na call de novo
            int ms = 0;
            is >> ms;
            const uint32_t t0 = NowSteadyMs();
            const bool ok = Ate([&] { return na_call(0) && na_call(1); }, ms, tick);
            std::printf("CALL %d %u\n", ok ? 1 : 0, NowSteadyMs() - t0);
        } else if (op == "chat") { // uma mensagem de cada um chega no outro, uma vez só
            const std::string txt = "oi " + std::to_string(++chat_n);
            const uint32_t t0 = NowSteadyMs();
            for (auto& c : cs) c.SendChatMessage(gid, tch, txt);
            const bool ok = Ate([&] {
                for (auto& c : cs) {
                    int n = 0;
                    for (const auto& m : c.GetChannelMessagesPtr(tch)->messages) if (m.content == txt) ++n;
                    if (n != 2) return false;
                }
                return true;
            }, 15000, tick);
            std::printf("CHAT %d %u\n", ok ? 1 : 0, NowSteadyMs() - t0);
        }
    }
    vivo = false;
    mic.join();
    for (auto& c : cs) c.Shutdown();
    std::filesystem::remove_all(dir, ec);
    std::printf("FIM\n");
    std::fflush(stdout);
    TerminateProcess(GetCurrentProcess(), 0); // o leitor continua preso na entrada
    return 0;
}

// Processo 3: o jogo em prioridade alta, sem sobrar CPU para mais ninguém
int RunOcupaCpu(int threads, int segundos) {
    std::atomic<bool> vivo{true};
    std::vector<std::thread> ts;
    for (int i = 0; i < threads; ++i) {
        ts.emplace_back([&] {
            volatile double x = 1.0;
            while (vivo) for (int k = 0; k < 100000; ++k) x = x * 1.0000001 + 0.1;
        });
    }
    Sleep(static_cast<DWORD>(segundos) * 1000);
    vivo = false;
    for (auto& t : ts) t.join();
    return 0;
}

struct MedidaVoz {
    unsigned env = 0, rec = 0, dup = 0, buraco = 0, tarde = 0;
    double p50 = 0, p95 = 0, p99 = 0, max = 0;
    int call = 0;
    bool ok = false;
    double Chegou() const { return env ? 100.0 * rec / env : 0.0; }
};

int RunRedeRuim() {
    std::printf("\n=== Rede ruim e PC sem CPU sobrando: dois clientes numa call ===\n");
    WinsockGuard wsa;
    timeBeginPeriod(1);
    SetPriorityClass(GetCurrentProcess(), HIGH_PRIORITY_CLASS); // a internet e o servidor não dividem a CPU com o jogo
    std::error_code ec;
    const auto dir = std::filesystem::temp_directory_path(ec) / ("gabcord_rede_srv_" + std::to_string(GetCurrentProcessId()));
    std::filesystem::create_directories(dir, ec);
    SetAppDataDirForTests(dir.string());

    VeloxServer srv;
    srv.SetAllowGuestsForTesting(true);
    srv.SetSingleGuildMode(true);
    if (!srv.Start(0, (dir / "estado.json").string(), "Rede", 0x5865F2, true)) {
        RCHECK(false, "Servidor de teste no ar");
        return g_rede_failures;
    }
    Repassador net;
    if (!net.Start(srv.TcpPort(), srv.UdpPort())) {
        RCHECK(false, "Repassador no ar (portas em 127.0.0.2)");
        srv.Stop();
        return g_rede_failures;
    }

    DWORD_PTR proc = 0, sys = 0;
    GetProcessAffinityMask(GetCurrentProcess(), &proc, &sys);
    DWORD_PTR nucleos = 0;
    int n = 0;
    for (int b = 63; b >= 0 && n < 2; --b) {
        if (sys & (DWORD_PTR{1} << b)) {
            nucleos |= DWORD_PTR{1} << b;
            ++n;
        }
    }
    if (sys & ~nucleos) SetProcessAffinityMask(GetCurrentProcess(), sys & ~nucleos);

    Filho cli;
    std::string l;
    if (!cli.Start("--rede-clientes " + std::to_string(srv.TcpPort()), nucleos, NORMAL_PRIORITY_CLASS) ||
        !cli.Espera("PRONTO", l, 30000) || l != "PRONTO 1") {
        RCHECK(false, "Os dois clientes conectam e entram na call passando pelo repassador");
        cli.Stop();
        net.Stop();
        srv.Stop();
        return g_rede_failures;
    }
    RCHECK(true, "Os dois clientes conectam e entram na call passando pelo repassador");

    auto mede = [&](const char* nome, int ms, const std::function<void()>& no_meio = {}) {
        MedidaVoz m;
        std::string r;
        cli.Manda("fala");
        if (!cli.Espera("OK", r, 20000)) return m;
        if (no_meio) no_meio();
        Sleep(static_cast<DWORD>(ms));
        cli.Manda("cala");
        if (!cli.Espera("VOZ", r, 30000)) return m;
        m.ok = std::sscanf(r.c_str(), "VOZ %u %u %u %lf %lf %lf %lf %u %u %d", &m.env, &m.rec, &m.dup, &m.p50, &m.p95, &m.p99,
                           &m.max, &m.buraco, &m.tarde, &m.call) == 10;
        std::printf("  %-32s chegou %5.1f%% (%u/%u) atraso p50 %.1f p95 %.1f p99 %.1f max %.1f ms, buraco %u ms, >200 ms %u, dup %u, call %s\n",
                    nome, m.Chegou(), m.rec, m.env, m.p50, m.p95, m.p99, m.max, m.buraco, m.tarde, m.dup, m.call ? "sim" : "NAO");
        return m;
    };
    auto call_de_volta = [&](int ms, unsigned& levou) {
        std::string r;
        int ok = 0;
        levou = 0;
        cli.Manda("espera_call " + std::to_string(ms));
        return cli.Espera("CALL", r, ms + 20000) && std::sscanf(r.c_str(), "CALL %d %u", &ok, &levou) == 2 && ok == 1;
    };
    auto chat = [&](unsigned& levou) {
        std::string r;
        int ok = 0;
        cli.Manda("chat");
        return cli.Espera("CHAT", r, 40000) && std::sscanf(r.c_str(), "CHAT %d %u", &ok, &levou) == 2 && ok == 1;
    };

    PerfilRede limpa, ruim, pessima;
    ruim.perda = 0.05;
    ruim.duplica = 0.03;
    ruim.atraso_ms = 20;
    ruim.variacao_ms = 30;
    pessima.perda = 0.10;
    pessima.duplica = 0.10;
    pessima.estraga = 0.02;
    pessima.corta = 0.02;
    pessima.atraso_ms = 30;
    pessima.variacao_ms = 60;
    unsigned ms = 0;

    // Cada pacote atravessa a rede duas vezes (subida e descida): a perda e o atraso contam dobrado
    MedidaVoz m = mede("rede limpa", 4000);
    RCHECK(m.ok && m.Chegou() > 99.0 && m.call, "Rede limpa: a voz chega inteira");
    net.Perfil(ruim);
    m = mede("wi-fi ruim", 5000);
    RCHECK(m.ok && m.Chegou() > 85.0 && m.dup == 0 && m.call, "Wi-fi ruim: chega tudo o que a rede não perdeu, sem repetir");
    net.Perfil(pessima);
    m = mede("rede pessima", 6000);
    RCHECK(m.ok && m.Chegou() > 65.0 && m.dup == 0 && m.call, "Rede péssima, com pacote estragado e cortado: a call continua");
    RCHECK(chat(ms), "Rede péssima: a mensagem de chat chega, uma vez só");
    net.Perfil(limpa);

    // O jogo toma os núcleos dos clientes
    {
        Filho jogo;
        RCHECK(jogo.Start("--rede-ocupa 6 60", nucleos, HIGH_PRIORITY_CLASS), "Jogo de mentira ocupando a CPU em prioridade alta");
        Sleep(500);
        m = mede("CPU tomada, rede limpa", 8000);
        RCHECK(m.ok && m.Chegou() > 97.0 && m.p95 < 60.0 && m.call, "CPU tomada: a voz continua chegando e sem atraso grande");
        net.Perfil(ruim);
        m = mede("CPU tomada + wi-fi ruim", 8000);
        RCHECK(m.ok && m.Chegou() > 84.0 && m.call, "CPU tomada com wi-fi ruim: a call continua");
        net.Perfil(limpa);
    }

    PerfilRede mudo;
    mudo.udp_mudo = true;
    m = mede("UDP some por 4 s", 3000, [&] {
        Sleep(1000);
        net.Perfil(mudo);
        Sleep(4000);
        net.Perfil(limpa);
    });
    RCHECK(m.ok && m.call && m.buraco < 4600, "UDP some por 4 s: a voz volta na hora em que a rede volta");
    m = mede("roteador troca a porta", 4000, [&] {
        Sleep(1000);
        net.TrocaPortaNat();
    });
    RCHECK(m.ok && m.call && m.buraco < 1500, "Roteador troca a porta do UDP: a voz volta em até 1,5 s");

    PerfilRede parado;
    parado.tcp_parado = true;
    m = mede("TCP parado por 12 s", 2000, [&] {
        net.Perfil(parado);
        Sleep(12000);
        net.Perfil(limpa);
    });
    RCHECK(m.ok && m.call && m.Chegou() > 98.0, "TCP parado por 12 s: a voz nem percebe");

    cli.Congela(true);
    Sleep(15000);
    cli.Congela(false);
    const bool voltou_gelo = call_de_volta(10000, ms);
    std::printf("  PC congelado por 15 s: na call de novo em %u ms\n", ms);
    RCHECK(voltou_gelo && ms < 1500, "PC congelado por 15 s: continua na call, sem reconectar");
    m = mede("depois de congelar", 3000);
    RCHECK(m.ok && m.Chegou() > 98.0 && m.call, "Depois do congelamento a voz chega inteira");

    net.CortaTcp();
    Sleep(100);
    const bool voltou = call_de_volta(15000, ms);
    std::printf("  conexao cortada: na call de novo em %u ms\n", ms);
    RCHECK(voltou && ms < 4000, "Conexão cortada: os dois voltam sozinhos para a call");
    m = mede("depois de reconectar", 3000);
    RCHECK(m.ok && m.Chegou() > 98.0 && m.call, "Depois de reconectar a voz chega inteira");
    RCHECK(chat(ms), "Depois de reconectar o chat funciona");

    cli.Manda("fim");
    RCHECK(cli.Espera("FIM", l, 15000), "Os clientes fecham direito");
    cli.Stop();
    net.Stop();
    srv.Stop();
    std::filesystem::remove_all(dir, ec);
    std::printf("\n%s (%d falha(s))\n", g_rede_failures == 0 ? "REDE RUIM OK" : "REDE RUIM COM FALHAS", g_rede_failures);
    return g_rede_failures;
}

// ---------------------------------------------------------------------------
// --resistencia
// ---------------------------------------------------------------------------

struct Recursos {
    double mb = 0;
    DWORD handles = 0;
    int threads = 0, threads_windows = 0;
};

// Thread do conjunto do próprio Windows (DNS, Winsock): nasce e morre quando ele quer, não é vazamento nosso
bool ThreadDoWindows(DWORD tid) {
    using Fn = LONG(WINAPI*)(HANDLE, int, PVOID, ULONG, PULONG);
    static const HMODULE ntdll = GetModuleHandleW(L"ntdll.dll");
    static const auto query = reinterpret_cast<Fn>(reinterpret_cast<void*>(GetProcAddress(ntdll, "NtQueryInformationThread")));
    HANDLE h = query ? OpenThread(THREAD_QUERY_INFORMATION, FALSE, tid) : nullptr;
    if (!h) return false;
    void* inicio = nullptr;
    const bool ok = query(h, 9 /* ThreadQuerySetWin32StartAddress */, &inicio, sizeof(inicio), nullptr) >= 0;
    CloseHandle(h);
    HMODULE dono = nullptr;
    return ok && GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                                    static_cast<LPCWSTR>(inicio), &dono) && dono == ntdll;
}

Recursos MedeRecursos() {
    Recursos r;
    _heapmin(); // devolve ao Windows o que já foi liberado: sem isto a folga do alocador parece vazamento
    PROCESS_MEMORY_COUNTERS_EX pm{};
    pm.cb = sizeof(pm);
    GetProcessMemoryInfo(GetCurrentProcess(), reinterpret_cast<PROCESS_MEMORY_COUNTERS*>(&pm), sizeof(pm));
    r.mb = static_cast<double>(pm.PrivateUsage) / (1024.0 * 1024.0);
    GetProcessHandleCount(GetCurrentProcess(), &r.handles);
    HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPTHREAD, 0);
    if (snap != INVALID_HANDLE_VALUE) {
        THREADENTRY32 te{};
        te.dwSize = sizeof(te);
        for (BOOL ok = Thread32First(snap, &te); ok; ok = Thread32Next(snap, &te)) {
            if (te.th32OwnerProcessID != GetCurrentProcessId()) continue;
            ++(ThreadDoWindows(te.th32ThreadID) ? r.threads_windows : r.threads);
        }
        CloseHandle(snap);
    }
    return r;
}

int RunResistencia(int voltas) {
    std::printf("\n=== Resistência: %d voltas de conectar, entrar na call, trocar de canal, conversar e sair ===\n", voltas);
    WinsockGuard wsa;
    timeBeginPeriod(1);
    std::error_code ec;
    const auto dir = std::filesystem::temp_directory_path(ec) / ("gabcord_resist_" + std::to_string(GetCurrentProcessId()));
    std::filesystem::create_directories(dir, ec);
    SetAppDataDirForTests(dir.string());
    VeloxServer srv;
    srv.SetAllowGuestsForTesting(true);
    srv.SetSingleGuildMode(true);
    if (!srv.Start(0, (dir / "estado.json").string(), "Resistencia", 0x5865F2, true)) {
        RCHECK(false, "Servidor de teste no ar");
        return g_rede_failures;
    }
    InviteLinkData d;
    d.custom_host = "127.0.0.1";
    d.port = srv.TcpPort();
    d.server_name = "Resistencia";
    const std::string link = EncodeInviteLink(d);

    uint64_t gid = 0, tch = 0;
    std::vector<uint64_t> vozes;
    int falhas = 0, n_msg = 0;
    auto volta = [&](ClientCore& c, bool cai, bool conversa = true) {
        auto tick = [&] { c.TickUi(); };
        c.JoinByInviteLink(link);
        const bool ok = Ate([&] {
            auto s = c.GetSnapshotPtr();
            return s->conn_state == ConnectionState::Connected && !s->guilds.empty();
        }, 8000, tick);
        if (!ok) {
            ++falhas;
            std::printf("    falhou: %s\n", c.GetSnapshotPtr()->status_message.c_str());
            c.Disconnect();
            return;
        }
        auto s = c.GetSnapshotPtr();
        gid = s->guilds[0].id;
        vozes.clear();
        for (const auto& ch : s->guilds[0].channels) {
            if (ch.type == ChannelType::Voice) vozes.push_back(ch.id);
            if (ch.type == ChannelType::Text) tch = ch.id;
        }
        uint32_t seq = 1;
        for (uint64_t v : vozes) {
            c.JoinVoiceChannel(gid, v);
            for (int i = 0; i < 3; ++i) {
                uint8_t q[80]{};
                RedeTeste::Voz(c, q, sizeof(q), ++seq);
                tick();
                Sleep(2);
            }
        }
        const std::string txt = "mensagem " + std::to_string(++n_msg);
        if (conversa) c.SendChatMessage(gid, tch, txt);
        if (conversa && !Ate([&] {
                for (const auto& m : c.GetChannelMessagesPtr(tch)->messages) if (m.content == txt) return true;
                return false;
            }, 5000, tick)) ++falhas;
        if (!cai) c.LeaveVoiceChannel(); // metade das vezes cai com a call aberta
        c.Disconnect();
    };
    auto compara = [&](const char* nome, const Recursos& a, const Recursos& b, double mb_max) {
        std::printf("  %-28s memoria %.1f -> %.1f MB, handles %lu -> %lu, threads %d -> %d (do Windows %d -> %d)\n", nome, a.mb, b.mb,
                    static_cast<unsigned long>(a.handles), static_cast<unsigned long>(b.handles), a.threads, b.threads, a.threads_windows, b.threads_windows);
        RCHECK(b.threads <= a.threads, "Resistência: nenhuma thread ficou para trás");
        RCHECK(b.handles <= a.handles + 12, "Resistência: nenhum handle ficou para trás");
        RCHECK(b.mb <= a.mb + mb_max, "Resistência: a memória não cresce com o uso");
    };

    {
        ClientCore c;
        c.Config().username = "Ana";
        for (int i = 0; i < 60; ++i) volta(c, i % 2 == 0); // aquece: caches, pools do Windows e histórico do canal
        const Recursos a = MedeRecursos();
        const uint32_t t0 = NowSteadyMs();
        for (int i = 0; i < voltas; ++i) volta(c, i % 2 == 0);
        std::printf("  %d voltas em %.1f s\n", voltas, (NowSteadyMs() - t0) / 1000.0);
        Sleep(500);
        // O histórico do canal cresce de propósito (no servidor, no cliente e no retrato da conversa): ~4 KB por mensagem
        compara("mesmo cliente", a, MedeRecursos(), 2.0 + voltas * 4.0 / 1024.0);
        const Recursos s0 = MedeRecursos();
        for (int i = 0; i < voltas; ++i) volta(c, i % 2 == 0, false);
        Sleep(500);
        compara("mesmo cliente, sem conversar", s0, MedeRecursos(), 3.0); // a folga do alocador oscila ~2 MB
    }
    {
        auto vida = [&](int i) {
            ClientCore c;
            c.Config().username = "Beto";
            volta(c, i % 2 == 0);
        };
        for (int i = 0; i < 10; ++i) vida(i);
        const Recursos a = MedeRecursos();
        for (int i = 0; i < voltas / 3; ++i) vida(i);
        Sleep(500);
        compara("abrir e fechar o cliente", a, MedeRecursos(), 6.0);
    }
    RCHECK(falhas == 0, "Resistência: toda volta conectou e recebeu a própria mensagem");
    srv.Stop();
    std::filesystem::remove_all(dir, ec);
    std::printf("\n%s (%d falha(s))\n", g_rede_failures == 0 ? "RESISTÊNCIA OK" : "RESISTÊNCIA COM FALHAS", g_rede_failures);
    return g_rede_failures;
}

// --snapshot-custo: quanto custa refazer o retrato do estado que a interface lê, a cada pessoa que começa a falar
int RunSnapshotCusto() {
    ClientCore c;
    RedeTeste::EncheEstado(c);
    c.GetSnapshotPtr();
    constexpr int kVezes = 20000;
    const uint64_t t0 = NowSteadyUs();
    for (int i = 0; i < kVezes; ++i) {
        RedeTeste::Fala(c, static_cast<size_t>(i % 12), i & 1);
        c.GetSnapshotPtr();
    }
    std::printf("Retrato do estado: %.2f us cada\n", static_cast<double>(NowSteadyUs() - t0) / kVezes);
    return 0;
}

} // namespace

// Devolve -1 quando o argumento não é deste arquivo
int RunRedeArgs(int argc, char** argv) {
    const std::string a = argc >= 2 ? argv[1] : "";
    if (a == "--rede-ruim") return RunRedeRuim() == 0 ? 0 : 1;
    if (a == "--resistencia") return RunResistencia(argc >= 3 ? std::max(1, std::atoi(argv[2])) : 300) == 0 ? 0 : 1;
    if (a == "--snapshot-custo") return RunSnapshotCusto();
    if (a == "--rede-clientes" && argc >= 3) {
        WinsockGuard wsa;
        return RunClientes(static_cast<uint16_t>(std::atoi(argv[2])));
    }
    if (a == "--rede-ocupa" && argc >= 4) return RunOcupaCpu(std::atoi(argv[2]), std::atoi(argv[3]));
    return -1;
}
