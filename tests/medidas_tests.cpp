// --medidas [rodadas] [cenário]: medidor de leveza reproduzível. Sobe um servidor e clientes de verdade neste PC, cada
// um no seu processo (o gabcord_tests chamado de novo), e mede de fora o que cada processo gasta:
//   CPU      ciclos do processo (QueryProcessCycleTime), em % de um núcleo
//   acordou  trocas de contexto por segundo, somando todas as threads do processo
//   memória  privada (o que o Gerenciador de Tarefas mostra) e conjunto de trabalho
//   rede     bytes que passam pelo repassador entre os clientes e o servidor (sem cabeçalhos de IP/UDP/TCP)
// Cenários: ocioso (60 s), bandeja (60 s), voz4 (4 pessoas falando, 30 s), tela (1 transmite 1080p60 sintético para 3,
// 30 s), carga (voz de 3 pessoas com todos os núcleos ocupados em prioridade acima do normal, 10 s) e exe (tamanho).
// Com várias rodadas, cada número da tabela final é a mediana. Nada fala com a internet nem com o Supabase.

#include "rede_repassador.hpp"
#include "common/app_paths.hpp"
#include "common/net_socket.hpp"
#include "common/protocol.hpp"
#include "server/velox_server.hpp"

#include <winsock2.h>
#include <windows.h>
#include <intrin.h>
#include <psapi.h>

#include <algorithm>
#include <chrono>
#include <cstdlib>
#include <cstdio>
#include <filesystem>
#include <map>
#include <memory>
#include <string>
#include <thread>
#include <vector>

struct VozSobCarga {
    bool ok = false;
    double tocou_pct = 0;
    uint32_t inventados = 0, sem_som = 0, fila_max_ms = 0, buracos = 0, maior_espera_ms = 0, fila_saida_ms = 0;
};
VozSobCarga MedeVozSobCarga(int ms);

using namespace velox;

namespace {

// ---- Leitura dos processos pelo Windows (NtQuerySystemInformation, classe 5), layout de 64 bits ----
struct ThreadDoSistema {
    LARGE_INTEGER kernel, user, criada;
    ULONG espera;
    PVOID inicio;
    struct { HANDLE p, t; } id;
    LONG prio, prio_base;
    ULONG trocas, estado, motivo;
};
struct ProcessoDoSistema {
    ULONG proximo, n_threads;
    LARGE_INTEGER ws_privado;
    ULONG falhas_duras, pico_threads;
    ULONGLONG ciclos;
    LARGE_INTEGER criado, user, kernel;
    struct { USHORT len, max; PWSTR buf; } nome;
    LONG prio_base;
    HANDLE pid, pai;
    ULONG handles, sessao;
    ULONG_PTR chave;
    SIZE_T pico_virtual, virtual_, n_falhas_pad, pico_ws, ws, qppp, qpp, qpnpp, qpnp, privada, pico_privada, paginas_privadas;
    LARGE_INTEGER io[6];
};
static_assert(sizeof(ProcessoDoSistema) == 0x100, "layout do SYSTEM_PROCESS_INFORMATION");
static_assert(sizeof(ThreadDoSistema) == 0x50, "layout do SYSTEM_THREAD_INFORMATION");

struct Amostra {
    uint64_t ciclos = 0, trocas = 0;
    double privada_mb = 0, ws_mb = 0;
    int threads = 0;
    bool achou = false;
};

std::map<DWORD, Amostra> LeProcessos(const std::vector<DWORD>& quais) {
    using Fn = LONG(NTAPI*)(ULONG, PVOID, ULONG, PULONG);
    static const auto query = reinterpret_cast<Fn>(reinterpret_cast<void*>(GetProcAddress(GetModuleHandleW(L"ntdll.dll"), "NtQuerySystemInformation")));
    std::map<DWORD, Amostra> r;
    static std::vector<uint8_t> buf(4u << 20);
    ULONG precisa = 0;
    LONG st;
    while ((st = query(5, buf.data(), static_cast<ULONG>(buf.size()), &precisa)) == static_cast<LONG>(0xC0000004L)) {
        buf.resize(std::max<size_t>(buf.size() * 2, precisa + (1u << 20)));
    }
    if (st < 0) return r;
    for (size_t off = 0;;) {
        const auto* p = reinterpret_cast<const ProcessoDoSistema*>(buf.data() + off);
        const DWORD pid = static_cast<DWORD>(reinterpret_cast<uintptr_t>(p->pid));
        if (std::find(quais.begin(), quais.end(), pid) != quais.end()) {
            Amostra a;
            a.achou = true;
            a.ciclos = p->ciclos;
            a.threads = static_cast<int>(p->n_threads);
            a.privada_mb = static_cast<double>(p->privada) / 1048576.0;
            a.ws_mb = static_cast<double>(p->ws) / 1048576.0;
            const auto* t = reinterpret_cast<const ThreadDoSistema*>(p + 1);
            for (ULONG i = 0; i < p->n_threads; ++i) a.trocas += t[i].trocas;
            r[pid] = a;
        }
        if (p->proximo == 0) break;
        off += p->proximo;
    }
    return r;
}

// Ciclos por segundo do relógio que o Windows usa para contar os ciclos dos processos (o TSC)
double CiclosPorSegundo() {
    static double hz = 0;
    if (hz > 0) return hz;
    LARGE_INTEGER f, a, b;
    QueryPerformanceFrequency(&f);
    QueryPerformanceCounter(&a);
    const uint64_t c0 = __rdtsc();
    Sleep(400);
    const uint64_t c1 = __rdtsc();
    QueryPerformanceCounter(&b);
    hz = static_cast<double>(c1 - c0) / (static_cast<double>(b.QuadPart - a.QuadPart) / static_cast<double>(f.QuadPart));
    return hz;
}

struct Gasto {
    double cpu = 0;    // % de um núcleo
    double trocas = 0; // por segundo
    double privada = 0, ws = 0;
    int threads = 0;
};

Gasto Diferenca(const Amostra& a, const Amostra& b, double segundos) {
    Gasto g;
    g.cpu = 100.0 * static_cast<double>(b.ciclos - a.ciclos) / CiclosPorSegundo() / segundos;
    g.trocas = static_cast<double>(b.trocas - a.trocas) / segundos;
    g.privada = b.privada_mb;
    g.ws = b.ws_mb;
    g.threads = b.threads;
    return g;
}

// Um cenário medido: o que cada processo gastou e o que passou pela rede
struct Rodada {
    bool ok = false;
    std::vector<std::string> modos;
    std::vector<Gasto> clientes;
    Gasto servidor;
    double sobe_kbs = 0, desce_kbs = 0; // total, kB/s
    double maior_sobe_kbs = 0;          // o cliente que mais mandou (quem transmite)
    double desce_outros_kbs = 0;        // média do que os outros receberam
    std::vector<std::string> fins;      // linha FIM de cada cliente
};

Rodada RodaCenario(const char* nome, const std::vector<std::string>& modos, int segundos) {
    Rodada r;
    r.modos = modos;
    std::printf("\n  -- %s: %zu cliente(s), %d s medidos\n", nome, modos.size(), segundos);
    Filho srv;
    std::string l;
    unsigned tcp = 0, udp = 0;
    if (!srv.Start("--medidas-servidor", 0, NORMAL_PRIORITY_CLASS) || !srv.Espera("PRONTO", l, 20000) ||
        std::sscanf(l.c_str(), "PRONTO %u %u", &tcp, &udp) != 2) {
        std::printf("  [ERRO] o servidor não subiu\n");
        return r;
    }
    Repassador net;
    if (!net.Start(static_cast<uint16_t>(tcp), static_cast<uint16_t>(udp))) {
        std::printf("  [ERRO] o repassador não subiu em 127.0.0.2\n");
        return r;
    }
    std::vector<std::unique_ptr<Filho>> cs;
    const int na_call = static_cast<int>(modos.size());
    for (size_t i = 0; i < modos.size(); ++i) {
        cs.push_back(std::make_unique<Filho>());
        const std::string nomep = "Pessoa" + std::to_string(i + 1);
        if (!cs.back()->Start("--ui-medidas-cliente " + std::to_string(tcp) + " " + nomep + " " + modos[i] + " " +
                                  std::to_string(na_call), 0, NORMAL_PRIORITY_CLASS)) {
            std::printf("  [ERRO] não abriu o cliente %zu\n", i + 1);
            return r;
        }
        if (i == 0 && modos[0] == "tela-envia") Sleep(1500); // quem transmite entra antes de quem assiste
    }
    for (size_t i = 0; i < cs.size(); ++i) {
        if (!cs[i]->Espera("PRONTO", l, 90000)) {
            std::printf("  [ERRO] o cliente %zu (%s) não ficou pronto\n", i + 1, modos[i].c_str());
            for (auto& c : cs) c->Manda("fim");
            return r;
        }
    }
    Sleep(5000); // abre os aparelhos, assenta a interface e o encoder: a medida é do regime, não da partida
    std::vector<DWORD> pids{GetProcessId(srv.Processo())};
    for (auto& c : cs) pids.push_back(GetProcessId(c->Processo()));
    net.ZeraConta();
    const auto a = LeProcessos(pids);
    const auto t0 = std::chrono::steady_clock::now();
    Sleep(static_cast<DWORD>(segundos) * 1000u);
    const auto b = LeProcessos(pids);
    const double dt = std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();
    const auto conta = net.Conta();
    for (auto& c : cs) c->Manda("fim");
    for (auto& c : cs) {
        r.fins.push_back(c->Espera("FIM", l, 15000) ? l : "FIM (sem resposta)");
    }
    srv.Manda("fim");
    bool achou = true;
    for (DWORD p : pids) achou = achou && a.count(p) && b.count(p);
    if (!achou) {
        std::printf("  [ERRO] algum processo caiu no meio da medida\n");
        return r;
    }
    r.servidor = Diferenca(a.at(pids[0]), b.at(pids[0]), dt);
    for (size_t i = 1; i < pids.size(); ++i) r.clientes.push_back(Diferenca(a.at(pids[i]), b.at(pids[i]), dt));
    r.sobe_kbs = static_cast<double>(conta.tcp_sobe + conta.udp_sobe) / 1024.0 / dt;
    r.desce_kbs = static_cast<double>(conta.tcp_desce + conta.udp_desce) / 1024.0 / dt;
    uint64_t maior = 0, outros = 0;
    int n_outros = 0;
    for (const auto& [k, v] : conta.udp_por_cliente) maior = std::max(maior, v.first);
    bool pulou = false;
    for (const auto& [k, v] : conta.udp_por_cliente) {
        if (!pulou && v.first == maior) {
            pulou = true;
            continue;
        }
        outros += v.second;
        ++n_outros;
    }
    r.maior_sobe_kbs = static_cast<double>(maior) / 1024.0 / dt;
    r.desce_outros_kbs = n_outros ? static_cast<double>(outros) / 1024.0 / dt / n_outros : 0.0;
    for (size_t i = 0; i < r.clientes.size(); ++i) {
        const Gasto& g = r.clientes[i];
        std::printf("    cliente %zu %-12s CPU %6.2f%%  acorda %7.0f/s  privada %6.1f MB  ws %6.1f MB  threads %3d  | %s\n", i + 1,
                    modos[i].c_str(), g.cpu, g.trocas, g.privada, g.ws, g.threads, r.fins[i].c_str());
    }
    std::printf("    servidor             CPU %6.2f%%  acorda %7.0f/s  privada %6.1f MB  ws %6.1f MB  threads %3d\n", r.servidor.cpu,
                r.servidor.trocas, r.servidor.privada, r.servidor.ws, r.servidor.threads);
    std::printf("    rede: sobe %.1f kB/s, desce %.1f kB/s (quem mais mandou %.1f kB/s, os outros receberam %.1f kB/s cada)\n",
                r.sobe_kbs, r.desce_kbs, r.maior_sobe_kbs, r.desce_outros_kbs);
    r.ok = true;
    return r;
}

double Mediana(std::vector<double> v) {
    if (v.empty()) return 0.0;
    std::sort(v.begin(), v.end());
    return v.size() % 2 ? v[v.size() / 2] : 0.5 * (v[v.size() / 2 - 1] + v[v.size() / 2]);
}

// Uma linha da tabela: nome e a mediana das rodadas
struct Linha {
    std::string nome, unidade;
    std::vector<double> valores;
};

class Tabela {
public:
    void Poe(const std::string& nome, const std::string& unidade, double v) {
        for (auto& l : linhas_) {
            if (l.nome == nome) {
                l.valores.push_back(v);
                return;
            }
        }
        linhas_.push_back({nome, unidade, {v}});
    }
    void Mostra() const {
        std::printf("\n| Medida | Mediana | Rodadas |\n|---|---:|---|\n");
        for (const auto& l : linhas_) {
            std::string todas;
            for (double v : l.valores) {
                char b[32];
                std::snprintf(b, sizeof(b), "%s%.2f", todas.empty() ? "" : " / ", v);
                todas += b;
            }
            std::printf("| %s | %.2f %s | %s |\n", l.nome.c_str(), Mediana(l.valores), l.unidade.c_str(), todas.c_str());
        }
    }

private:
    std::vector<Linha> linhas_;
};

double MediaCpu(const Rodada& r, const std::string& modo) {
    double s = 0;
    int n = 0;
    for (size_t i = 0; i < r.clientes.size(); ++i) {
        if (r.modos[i] == modo) {
            s += r.clientes[i].cpu;
            ++n;
        }
    }
    return n ? s / n : 0.0;
}
template <typename F>
double MediaDe(const Rodada& r, const std::string& modo, F campo) {
    double s = 0;
    int n = 0;
    for (size_t i = 0; i < r.clientes.size(); ++i) {
        if (r.modos[i] == modo) {
            s += campo(r.clientes[i]);
            ++n;
        }
    }
    return n ? s / n : 0.0;
}

void PoeCliente(Tabela& t, const std::string& cena, const Rodada& r, const std::string& modo, const std::string& rotulo) {
    t.Poe(cena + ": CPU " + rotulo, "% de 1 núcleo", MediaCpu(r, modo));
    t.Poe(cena + ": acordadas " + rotulo, "/s", MediaDe(r, modo, [](const Gasto& g) { return g.trocas; }));
    t.Poe(cena + ": memória privada " + rotulo, "MB", MediaDe(r, modo, [](const Gasto& g) { return g.privada; }));
    t.Poe(cena + ": conjunto de trabalho " + rotulo, "MB", MediaDe(r, modo, [](const Gasto& g) { return g.ws; }));
    t.Poe(cena + ": threads " + rotulo, "", MediaDe(r, modo, [](const Gasto& g) { return static_cast<double>(g.threads); }));
}
void PoeServidor(Tabela& t, const std::string& cena, const Rodada& r) {
    t.Poe(cena + ": CPU do servidor", "% de 1 núcleo", r.servidor.cpu);
    t.Poe(cena + ": memória privada do servidor", "MB", r.servidor.privada);
}

bool Quer(const std::string& filtro, const char* cena) { return filtro.empty() || filtro == cena; }

} // namespace

// Diagnóstico (GABCORD_MEDIDAS_PILHAS=1): no próprio processo, conta quantas vezes cada thread acordou em 'segundos'
// e mostra onde as que mais acordam estão paradas (endereços para o addr2line; o exe dos testes tem os símbolos)
void MostraPilhasDasThreadsQueMaisAcordam(int segundos) {
    using Fn = LONG(NTAPI*)(ULONG, PVOID, ULONG, PULONG);
    static const auto query = reinterpret_cast<Fn>(reinterpret_cast<void*>(GetProcAddress(GetModuleHandleW(L"ntdll.dll"), "NtQuerySystemInformation")));
    const DWORD eu = GetCurrentProcessId();
    const auto le = [&] {
        std::map<DWORD, std::pair<ULONG, int64_t>> r; // trocas e tempo de CPU (100 ns)
        std::vector<uint8_t> buf(8u << 20);
        ULONG precisa = 0;
        if (query(5, buf.data(), static_cast<ULONG>(buf.size()), &precisa) < 0) return r;
        for (size_t off = 0;;) {
            const auto* p = reinterpret_cast<const ProcessoDoSistema*>(buf.data() + off);
            if (static_cast<DWORD>(reinterpret_cast<uintptr_t>(p->pid)) == eu) {
                const auto* t = reinterpret_cast<const ThreadDoSistema*>(p + 1);
                for (ULONG i = 0; i < p->n_threads; ++i)
                    r[static_cast<DWORD>(reinterpret_cast<uintptr_t>(t[i].id.t))] = {t[i].trocas, t[i].kernel.QuadPart + t[i].user.QuadPart};
            }
            if (p->proximo == 0) break;
            off += p->proximo;
        }
        return r;
    };
    const auto a = le();
    Sleep(static_cast<DWORD>(segundos) * 1000u);
    const auto b = le();
    std::vector<std::pair<double, DWORD>> ordem;
    std::map<DWORD, double> cpu; // % de um núcleo
    for (const auto& [tid, n] : b) {
        const auto it = a.find(tid);
        ordem.push_back({static_cast<double>(n.first - (it == a.end() ? 0u : it->second.first)) / segundos, tid});
        cpu[tid] = static_cast<double>(n.second - (it == a.end() ? 0 : it->second.second)) / 1e5 / segundos;
    }
    std::sort(ordem.rbegin(), ordem.rend());
    const auto base_exe = reinterpret_cast<uintptr_t>(GetModuleHandleW(nullptr));
    // As que mais acordam e, depois, as que mais gastam CPU
    std::vector<std::pair<double, DWORD>> por_cpu;
    for (const auto& [tid, c] : cpu) por_cpu.push_back({c, tid});
    std::sort(por_cpu.rbegin(), por_cpu.rend());
    ordem.resize(std::min<size_t>(ordem.size(), 12));
    for (size_t i = 0; i < por_cpu.size() && i < 6; ++i) {
        if (std::none_of(ordem.begin(), ordem.end(), [&](const auto& o) { return o.second == por_cpu[i].second; })) {
            const auto it = std::find_if(b.begin(), b.end(), [&](const auto& kv) { return kv.first == por_cpu[i].second; });
            const auto ia = a.find(por_cpu[i].second);
            ordem.push_back({static_cast<double>(it->second.first - (ia == a.end() ? 0u : ia->second.first)) / segundos, por_cpu[i].second});
        }
    }
    for (size_t i = 0; i < ordem.size(); ++i) {
        const DWORD tid = ordem[i].second;
        std::string pilha;
        if (tid != GetCurrentThreadId()) {
            HANDLE h = OpenThread(THREAD_SUSPEND_RESUME | THREAD_GET_CONTEXT | THREAD_QUERY_INFORMATION, FALSE, tid);
            if (h && SuspendThread(h) != static_cast<DWORD>(-1)) {
                CONTEXT ctx{};
                ctx.ContextFlags = CONTEXT_FULL;
                if (GetThreadContext(h, &ctx)) {
                    for (int f = 0; f < 24 && ctx.Rip; ++f) {
                        HMODULE m = nullptr;
                        wchar_t nome[MAX_PATH]{};
                        char b2[96];
                        if (GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                                               reinterpret_cast<LPCWSTR>(ctx.Rip), &m) && m) {
                            GetModuleFileNameW(m, nome, MAX_PATH);
                            const std::wstring w = std::filesystem::path(nome).filename().wstring();
                            if (reinterpret_cast<uintptr_t>(m) == base_exe) {
                                std::snprintf(b2, sizeof(b2), " exe+0x%llx", static_cast<unsigned long long>(ctx.Rip - base_exe));
                            } else {
                                std::snprintf(b2, sizeof(b2), " %ls+0x%llx", w.c_str(), static_cast<unsigned long long>(ctx.Rip - reinterpret_cast<uintptr_t>(m)));
                            }
                            pilha += b2;
                        }
                        DWORD64 img = 0;
                        PRUNTIME_FUNCTION fe = RtlLookupFunctionEntry(ctx.Rip, &img, nullptr);
                        if (!fe) {
                            ctx.Rip = *reinterpret_cast<DWORD64*>(ctx.Rsp);
                            ctx.Rsp += 8;
                            continue;
                        }
                        PVOID dados = nullptr;
                        DWORD64 quadro = 0;
                        RtlVirtualUnwind(UNW_FLAG_NHANDLER, img, ctx.Rip, fe, &ctx, &dados, &quadro, nullptr);
                    }
                }
                ResumeThread(h);
            }
            if (h) CloseHandle(h);
        }
        std::printf("PILHA tid %lu acorda %.0f/s CPU %.1f%%:%s\n", static_cast<unsigned long>(tid), ordem[i].first, cpu[tid], pilha.c_str());
    }
    // Amostras da thread que mais gasta: onde ela está a cada ~5 ms (perfil pobre, mas sem instalar nada)
    if (por_cpu.empty() || !std::getenv("GABCORD_MEDIDAS_AMOSTRAS")) return;
    const DWORD alvo = por_cpu[0].second;
    std::map<std::string, int> contagem;
    int total = 0;
    HANDLE h = OpenThread(THREAD_SUSPEND_RESUME | THREAD_GET_CONTEXT | THREAD_QUERY_INFORMATION, FALSE, alvo);
    for (int n = 0; h && n < 2000; ++n) {
        Sleep(5);
        if (SuspendThread(h) == static_cast<DWORD>(-1)) break;
        CONTEXT ctx{};
        ctx.ContextFlags = CONTEXT_FULL;
        std::string chave;
        if (GetThreadContext(h, &ctx)) {
            int achados = 0;
            for (int f = 0; f < 40 && ctx.Rip && achados < 3; ++f) {
                HMODULE m = nullptr;
                char b2[96];
                if (GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                                       reinterpret_cast<LPCWSTR>(ctx.Rip), &m) && m) {
                    if (reinterpret_cast<uintptr_t>(m) == base_exe) {
                        std::snprintf(b2, sizeof(b2), " exe+0x%llx", static_cast<unsigned long long>(ctx.Rip - base_exe));
                        ++achados;
                    } else if (f == 0) {
                        wchar_t nome[MAX_PATH]{};
                        GetModuleFileNameW(m, nome, MAX_PATH);
                        std::snprintf(b2, sizeof(b2), " [%ls]", std::filesystem::path(nome).filename().wstring().c_str());
                    } else {
                        b2[0] = 0;
                    }
                    chave += b2;
                }
                DWORD64 img = 0;
                PRUNTIME_FUNCTION fe = RtlLookupFunctionEntry(ctx.Rip, &img, nullptr);
                if (!fe) {
                    ctx.Rip = *reinterpret_cast<DWORD64*>(ctx.Rsp);
                    ctx.Rsp += 8;
                    continue;
                }
                PVOID dados = nullptr;
                DWORD64 quadro = 0;
                RtlVirtualUnwind(UNW_FLAG_NHANDLER, img, ctx.Rip, fe, &ctx, &dados, &quadro, nullptr);
            }
        }
        ResumeThread(h);
        ++contagem[chave];
        ++total;
    }
    if (h) CloseHandle(h);
    std::vector<std::pair<int, std::string>> top;
    for (const auto& [k, v] : contagem) top.push_back({v, k});
    std::sort(top.rbegin(), top.rend());
    for (size_t i = 0; i < top.size() && i < 15; ++i)
        std::printf("AMOSTRA tid %lu %4.1f%%:%s\n", static_cast<unsigned long>(alvo), 100.0 * top[i].first / std::max(1, total), top[i].second.c_str());
}

// Processo filho: o servidor, sozinho, até receber "fim"
int RunMedidasServidor() {
    std::setvbuf(stdout, nullptr, _IONBF, 0);
    WinsockGuard wsa;
    std::error_code ec;
    const auto dir = std::filesystem::temp_directory_path(ec) / ("gabcord_medidas_srv_" + std::to_string(GetCurrentProcessId()));
    std::filesystem::create_directories(dir, ec);
    SetAppDataDirForTests(dir.string());
    VeloxServer srv;
    srv.SetAllowGuestsForTesting(true);
    srv.SetSingleGuildMode(true);
    if (!srv.Start(0, (dir / "estado.json").string(), "Medidas", 0x5865F2, true)) {
        std::printf("ERRO\n");
        return 1;
    }
    std::printf("PRONTO %u %u\n", srv.TcpPort(), srv.UdpPort());
    char l[64];
    while (std::fgets(l, sizeof(l), stdin)) {
        if (std::string(l).rfind("fim", 0) == 0) break;
    }
    srv.Stop();
    std::filesystem::remove_all(dir, ec);
    return 0;
}

int RunMedidas(int rodadas, const std::string& filtro) {
    std::printf("\n=== Medidor de leveza: %d rodada(s)%s%s ===\n", rodadas, filtro.empty() ? "" : ", só ", filtro.c_str());
    WinsockGuard wsa;
    std::printf("  relógio dos ciclos: %.0f MHz; %u núcleos\n", CiclosPorSegundo() / 1e6, std::thread::hardware_concurrency());
    Tabela t;
    for (int k = 1; k <= rodadas; ++k) {
        std::printf("\n=== Rodada %d de %d ===\n", k, rodadas);
        if (Quer(filtro, "ocioso")) {
            const Rodada r = RodaCenario("ocioso: conectado, sem call, janela aberta sem foco", {"ocioso"}, 60);
            if (r.ok) {
                PoeCliente(t, "Parado", r, "ocioso", "do app");
                PoeServidor(t, "Parado", r);
                t.Poe("Parado: rede", "B/s", (r.sobe_kbs + r.desce_kbs) * 1024.0);
            }
        }
        if (Quer(filtro, "bandeja")) {
            const Rodada r = RodaCenario("bandeja: conectado, sem call, janela escondida", {"bandeja"}, 60);
            if (r.ok) {
                PoeCliente(t, "Bandeja", r, "bandeja", "do app");
                t.Poe("Bandeja: rede", "B/s", (r.sobe_kbs + r.desce_kbs) * 1024.0);
            }
        }
        if (Quer(filtro, "voz4")) {
            const Rodada r = RodaCenario("voz4: 4 pessoas falando ao mesmo tempo", {"voz", "voz", "voz", "voz"}, 30);
            if (r.ok) {
                PoeCliente(t, "Call de 4", r, "voz", "por cliente");
                PoeServidor(t, "Call de 4", r);
                t.Poe("Call de 4: enviado por cliente", "kB/s", r.sobe_kbs / 4.0);
                t.Poe("Call de 4: recebido por cliente", "kB/s", r.desce_kbs / 4.0);
            }
        }
        if (Quer(filtro, "tela")) {
            const Rodada r = RodaCenario("tela: 1 transmite 1080p60 sintético, 3 assistem", {"tela-envia", "tela-assiste", "tela-assiste", "tela-assiste"}, 30);
            if (r.ok) {
                PoeCliente(t, "Tela", r, "tela-envia", "de quem transmite");
                PoeCliente(t, "Tela", r, "tela-assiste", "de quem assiste");
                PoeServidor(t, "Tela", r);
                t.Poe("Tela: enviado por quem transmite", "kB/s", r.maior_sobe_kbs);
                t.Poe("Tela: recebido por quem assiste", "kB/s", r.desce_outros_kbs);
            }
        }
        if (Quer(filtro, "carga")) {
            std::printf("\n  -- carga: voz de 3 pessoas com todos os núcleos ocupados em prioridade acima do normal, 10 s\n");
            const VozSobCarga v = MedeVozSobCarga(10000);
            if (v.ok) {
                t.Poe("CPU cheia: voz tocada do pacote de verdade", "%", v.tocou_pct);
                t.Poe("CPU cheia: quadros inventados (PLC)", "", v.inventados);
                t.Poe("CPU cheia: quadros sem som", "", v.sem_som);
                t.Poe("CPU cheia: maior fila de voz (atraso)", "ms", v.fila_max_ms);
                t.Poe("CPU cheia: buracos na saída (cortes)", "", v.buracos);
                t.Poe("CPU cheia: maior espera da saída", "ms", v.maior_espera_ms);
                t.Poe("CPU cheia: fila da saída no fim", "ms", v.fila_saida_ms);
            } else {
                std::printf("  [AVISO] sem aparelho de saída: cenário pulado\n");
            }
        }
        if (Quer(filtro, "exe")) {
            wchar_t exe[MAX_PATH * 2]{};
            GetModuleFileNameW(nullptr, exe, MAX_PATH * 2);
            std::error_code ec;
            const auto app = std::filesystem::path(exe).parent_path() / L"GABCORD.exe";
            const auto n = std::filesystem::file_size(app, ec);
            if (!ec) t.Poe("Tamanho do GABCORD.exe", "KB", static_cast<double>(n) / 1024.0);
        }
    }
    t.Mostra();
    return 0;
}

// Diagnóstico: quantas vezes a thread atual já parou e voltou (troca de contexto), pelo mesmo contador do medidor
unsigned long TrocasDaThreadAtual() {
    using Fn = LONG(NTAPI*)(ULONG, PVOID, ULONG, PULONG);
    static const auto query = reinterpret_cast<Fn>(reinterpret_cast<void*>(GetProcAddress(GetModuleHandleW(L"ntdll.dll"), "NtQuerySystemInformation")));
    static std::vector<uint8_t> buf(8u << 20);
    ULONG precisa = 0;
    if (query(5, buf.data(), static_cast<ULONG>(buf.size()), &precisa) < 0) return 0;
    const DWORD eu = GetCurrentProcessId(), minha = GetCurrentThreadId();
    for (size_t off = 0;;) {
        const auto* p = reinterpret_cast<const ProcessoDoSistema*>(buf.data() + off);
        if (static_cast<DWORD>(reinterpret_cast<uintptr_t>(p->pid)) == eu) {
            const auto* t = reinterpret_cast<const ThreadDoSistema*>(p + 1);
            for (ULONG i = 0; i < p->n_threads; ++i)
                if (static_cast<DWORD>(reinterpret_cast<uintptr_t>(t[i].id.t)) == minha) return t[i].trocas;
            return 0;
        }
        if (p->proximo == 0) return 0;
        off += p->proximo;
    }
}

// Diagnóstico (GABCORD_MEDIDAS_MEMORIA=1): para onde vai a memória privada do processo. Soma o que está em uso nos
// heaps do Windows (malloc/new caem aqui) e lista as maiores regiões privadas que não são heap (driver, pilhas, D3D)
void MostraMemoriaPrivada() {
    std::vector<HANDLE> heaps(64);
    const DWORD nh = GetProcessHeaps(static_cast<DWORD>(heaps.size()), heaps.data());
    double em_uso = 0, reservado_heap = 0;
    std::vector<std::pair<uintptr_t, uintptr_t>> faixas_heap;
    for (DWORD i = 0; i < nh && i < heaps.size(); ++i) {
        if (!HeapLock(heaps[i])) continue;
        PROCESS_HEAP_ENTRY e{};
        while (HeapWalk(heaps[i], &e)) {
            if (e.wFlags & PROCESS_HEAP_ENTRY_BUSY) em_uso += e.cbData;
            if (e.wFlags & PROCESS_HEAP_REGION) {
                reservado_heap += e.Region.dwCommittedSize;
                faixas_heap.push_back({reinterpret_cast<uintptr_t>(e.Region.lpFirstBlock), reinterpret_cast<uintptr_t>(e.Region.lpLastBlock)});
            }
        }
        HeapUnlock(heaps[i]);
    }
    std::map<uintptr_t, SIZE_T> por_base;
    MEMORY_BASIC_INFORMATION mb{};
    double privada_total = 0, mapeada = 0, mapeada_rw = 0;
    for (uintptr_t p = 0; VirtualQuery(reinterpret_cast<void*>(p), &mb, sizeof(mb)) == sizeof(mb);
         p = reinterpret_cast<uintptr_t>(mb.BaseAddress) + mb.RegionSize) {
        if (mb.State == MEM_COMMIT && mb.Type == MEM_PRIVATE) {
            privada_total += mb.RegionSize;
            por_base[reinterpret_cast<uintptr_t>(mb.AllocationBase)] += mb.RegionSize;
        }
        if (mb.State == MEM_COMMIT && mb.Type == MEM_MAPPED) {
            mapeada += mb.RegionSize;
            if (mb.Protect & (PAGE_READWRITE | PAGE_WRITECOMBINE | PAGE_NOCACHE)) mapeada_rw += mb.RegionSize;
        }
        if (reinterpret_cast<uintptr_t>(mb.BaseAddress) + mb.RegionSize < p) break;
    }
    std::vector<std::pair<SIZE_T, uintptr_t>> ordem;
    for (const auto& [b, t] : por_base) ordem.push_back({t, b});
    std::sort(ordem.rbegin(), ordem.rend());
    PROCESS_MEMORY_COUNTERS_EX pmc{};
    pmc.cb = sizeof(pmc);
    GetProcessMemoryInfo(GetCurrentProcess(), reinterpret_cast<PROCESS_MEMORY_COUNTERS*>(&pmc), sizeof(pmc));
    std::printf("MEMORIA privada %.1f MB (o Windows conta %.1f) | heaps: %.1f MB em uso de %.1f MB | mapeada %.1f MB (%.1f gravável) | %zu regiões\n",
                privada_total / 1048576.0, pmc.PrivateUsage / 1048576.0, em_uso / 1048576.0, reservado_heap / 1048576.0,
                mapeada / 1048576.0, mapeada_rw / 1048576.0, ordem.size());
    for (size_t i = 0; i < ordem.size() && i < 14; ++i) {
        const uintptr_t b = ordem[i].second;
        const bool heap = std::any_of(faixas_heap.begin(), faixas_heap.end(), [&](const auto& f) { return b <= f.second && b + ordem[i].first >= f.first; });
        std::printf("MEMORIA   %7.2f MB em 0x%llx%s\n", ordem[i].first / 1048576.0, static_cast<unsigned long long>(b), heap ? " (heap)" : "");
    }
}
