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
#include "rede_repassador.hpp"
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
