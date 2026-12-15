// Prova de carga do servidor: um processo é o servidor de verdade e outro são os clientes falsos (TLS + UDP cifrado,
// mandando o que o app 1.8 manda). Só roda no Windows e só fala com 127.0.0.1.
//
//   gabcord_carga --host <pasta> [varios]               servidor de teste; diz a porta e sai quando a entrada fecha
//                                                       (varios = não deixa só o primeiro grupo)
//   gabcord_carga --provar <exe do host> chave=valor... roda a carga e imprime uma linha JSON com o que mediu
//
// O mesmo fonte compila com versões antigas do servidor: é assim que duas versões são comparadas com a mesma carga.
// Chaves: pasta=  clientes=  segundos=  aquece=  congela=N  congela_min=  congela_max=  (o servidor para de repente N
// vezes, como a VM Micro sem CPU)  cpu=<centésimos de % do PC>  semente=  matar=1 (derruba o servidor sem aviso)

#include "common/app_paths.hpp"
#include "common/net_socket.hpp"
#include "common/protocol.hpp"
#include "common/secure_channel.hpp"
#include "server/velox_server.hpp"

#include <windows.h>
#include <mmsystem.h>
#include <psapi.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <map>
#include <mutex>
#include <random>
#include <set>
#include <string>
#include <thread>
#include <vector>

using namespace velox;
using nlohmann::json;
namespace fs = std::filesystem;

namespace {

int RodaHost(const std::string& pasta, bool um_grupo) {
    WinsockGuard wsa;
    VeloxServer server;
    server.SetAuthConfig(AuthServerConfig{}); // nada de Supabase nem e-mail
    server.SetAllowGuestsForTesting(true);
    server.SetSingleGuildMode(um_grupo);
    server.SetLogCallback([](const std::string& l) {
        if (l.find("ERRO") != std::string::npos || l.find("Exce") != std::string::npos) std::fprintf(stderr, "[host] %s\n", l.c_str());
    });
    if (!server.Start(0, pasta + "/estado.json", "Carga")) return 2;
    std::printf("PORTA %u %u %s\n", server.TcpPort(), server.UdpPort(), server.TlsPin().c_str());
    std::fflush(stdout);
    std::string linha;
    while (std::getline(std::cin, linha)) {}
    server.Stop();
    return 0;
}

void Dorme(int64_t ms) { if (ms > 0) std::this_thread::sleep_for(std::chrono::milliseconds(ms)); }

struct Medidas { // amostras de atraso em ms
    std::mutex m;
    std::vector<float> v;
    void Poe(double x) { std::lock_guard<std::mutex> lk(m); v.push_back(static_cast<float>(x)); }
    double Pct(double p) {
        std::lock_guard<std::mutex> lk(m);
        if (v.empty()) return -1;
        const size_t k = std::min(v.size() - 1, static_cast<size_t>(p * static_cast<double>(v.size())));
        std::nth_element(v.begin(), v.begin() + static_cast<std::ptrdiff_t>(k), v.end());
        return v[k];
    }
};

struct Global {
    std::atomic<bool> medindo{false};
    std::atomic<bool> fim{false};
    std::atomic<uint64_t> tcp_bytes{0}, tcp_quadros{0}, udp_bytes{0}, udp_pacotes{0};
    std::atomic<uint64_t> state_syncs{0}, state_sync_bytes{0}, peer_updates{0}, erros{0}, quedas{0}, voz_perdida{0}, voz_ok{0};
    std::atomic<uint64_t> retomou_ms{0}; // instante em que o servidor voltou do último congelamento
    Medidas voz, chat, volta_voz;
    uint16_t tcp = 0, udp = 0;
} G;

struct Cliente {
    int idx = 0;
    std::string nome;
    TcpSocket tcp;
    std::mutex tx;
    UdpSocket udp;
    std::shared_ptr<UdpCipher> cifra;
    Endpoint srv;
    uint32_t pid = 0, tok = 0, seq = 0;
    uint64_t gid = 0, texto = 0, voz = 0;
    std::atomic<bool> ligado{false}, saindo{false};
    std::thread leitor, ouvinte;
    std::mutex vm;
    std::map<uint32_t, json> pessoas;        // o que o app mostraria: state_sync troca tudo, peer_update troca um
    std::multiset<std::string> mensagens;
    std::map<uint32_t, uint32_t> ult_seq;
    uint64_t ouviu_desde = 0;

    void Manda(const json& j) { std::lock_guard<std::mutex> lk(tx); if (ligado) tcp.SendJsonFrame(j); }
    void MandaUdp(const uint8_t* p, size_t n) {
        uint8_t w[kMaxUdpDatagramBytes + 64];
        const size_t k = cifra->Seal(kUdpDirClientToServer, pid, p, n, w, sizeof(w));
        if (k) udp.SendTo(w, k, srv);
    }
    void Controle(UdpPacketType t, uint32_t alvo = 0, uint8_t flags = 0) {
        UdpControlPacket c{t, pid, tok, alvo, NowSteadyUs(), flags};
        uint8_t b[kUdpControlPacketSize];
        SerializeUdpControl(c, b);
        MandaUdp(b, sizeof(b));
    }

    static json Resumo(const json& p) {
        return {{"nome", p.value("username", "")}, {"canal", p.value("voice_channel_id", uint64_t{0})},
                {"tela", p.value("streaming", false)}, {"camera", p.value("camera_on", false)},
                {"falando", p.value("speaking", false)}, {"mudo", p.value("muted", false)}};
    }

    void Trata(const json& j, size_t bytes) {
        const std::string t = j.value("type", std::string{});
        if (G.medindo) {
            G.tcp_bytes += bytes; ++G.tcp_quadros;
            if (t == "state_sync") { ++G.state_syncs; G.state_sync_bytes += bytes; }
            if (t == "peer_update") ++G.peer_updates;
            if (t == "error") ++G.erros;
        }
        if (t == "state_sync" || t == "welcome") {
            std::lock_guard<std::mutex> lk(vm);
            pessoas.clear();
            for (const auto& p : j.value("peers", json::array())) pessoas[p.value("id", 0u)] = Resumo(p);
        } else if (t == "peer_update") {
            std::lock_guard<std::mutex> lk(vm);
            pessoas[j["peer"].value("id", 0u)] = Resumo(j["peer"]);
        } else if (t == "chat_message") {
            const std::string c = j["message"].value("content", std::string{});
            { std::lock_guard<std::mutex> lk(vm); mensagens.insert(c); }
            const size_t a = c.find('@');
            if (a != std::string::npos && G.medindo)
                G.chat.Poe(static_cast<double>(NowSteadyUs() - std::stoull(c.substr(a + 1))) / 1000.0);
        }
    }

    // 1 = quadro, 0 = nada, -1 = caiu
    int LeQuadro(json& j, size_t& bytes, int espera) {
        uint32_t magic = 0;
        const int p = tcp.PeekMagic(magic, espera);
        if (p <= 0) return p;
        uint32_t h[2]{};
        if (!tcp.RecvExact(h, 8, 15000) || h[0] != kTcpFrameMagic || h[1] == 0 || h[1] > kMaxTcpFrameBytes) return -1;
        std::string corpo(h[1], '\0');
        if (!tcp.RecvExact(corpo.data(), corpo.size(), 15000)) return -1;
        bytes = corpo.size() + 8;
        j = json::parse(corpo, nullptr, false);
        return j.is_discarded() ? -1 : 1;
    }

    bool Entra() {
        { std::lock_guard<std::mutex> lk(tx); tcp = TcpSocket(); }
        if (!tcp.Connect("127.0.0.1", G.tcp, 8000) || !tcp.StartTlsClient("", 15000)) return false;
        tcp.SendJsonFrame({{"type", "hello"}, {"app_version", "1.8.1"}, {"session_token", ""}, {"supabase_access_token", ""},
                           {"handle", nome}, {"username", nome}, {"accent_color", 0x5865F2}, {"banner_color", 0x5865F2},
                           {"custom_status", ""}, {"bio", ""}, {"avatar_hash", ""}, {"banner_hash", ""}, {"presence", 0},
                           {"protocol_version", 1}});
        const uint64_t ate = NowSteadyUs() + 20000000ull;
        json j; size_t n = 0;
        for (;;) {
            if (NowSteadyUs() > ate) return false;
            const int r = LeQuadro(j, n, 200);
            if (r < 0) return false;
            if (r == 0) continue;
            Trata(j, n);
            if (j.value("type", std::string{}) == "welcome") break;
        }
        pid = j.value("peer_id", 0u); tok = j.value("udp_token", 0u);
        auto nova = UdpCipher::FromHex(j.value("udp_key", std::string{}));
        for (const auto& ch : j["guilds"][0]["channels"]) {
            if (ch.value("type", 0) == 0 && !texto) texto = ch.value("id", uint64_t{0});
            if (ch.value("type", 0) == 1 && !voz) voz = ch.value("id", uint64_t{0});
        }
        gid = j["guilds"][0].value("id", uint64_t{0});
        cifra = nova;
        if (!ResolveEndpoint("127.0.0.1", G.udp, srv, AF_INET)) return false;
        udp.Close();
        udp.Bind(0, "127.0.0.1", 8 * 1024 * 1024);
        ligado = true;
        saindo = false;
        ult_seq.clear();
        ouviu_desde = 0;
        leitor = std::thread([this] { Leitor(); });
        ouvinte = std::thread([this] { Ouvinte(); });
        for (int i = 0; i < 3; ++i) Controle(UdpPacketType::Hello);
        Manda({{"type", "fetch_history"}, {"guild_id", gid}, {"channel_id", texto}, {"limit", 50}, {"before_id", 0}, {"merge", false}});
        Manda({{"type", "join_voice"}, {"guild_id", gid}, {"channel_id", voz}});
        Manda({{"type", "voice_state"}, {"muted", false}, {"deafened", false}, {"speaking", false}});
        return pid != 0;
    }
    void Leitor() {
        while (!saindo) {
            json j; size_t n = 0;
            const int r = LeQuadro(j, n, 100);
            if (r < 0) { if (!saindo) { ++G.quedas; ligado = false; } return; }
            if (r == 1) Trata(j, n);
        }
    }
    void Ouvinte() {
        uint8_t w[kMaxUdpDatagramBytes + 128], p[kMaxUdpDatagramBytes + 128];
        Endpoint de;
        uint64_t ultima_volta = 0;
        while (!saindo) {
            const int n = udp.RecvFrom(w, sizeof(w), de, 100);
            if (n <= 0) continue;
            const size_t k = cifra->Open(kUdpDirServerToClient, w, static_cast<size_t>(n), p, sizeof(p));
            if (G.medindo) { G.udp_bytes += static_cast<uint64_t>(n); ++G.udp_pacotes; }
            UdpAudioPacketHeader h;
            if (k <= kUdpAudioHeaderSize + 8 || p[0] != static_cast<uint8_t>(UdpPacketType::VoiceAudio) ||
                !DeserializeUdpAudioHeader(p, k, h)) continue;
            uint64_t t0 = 0;
            std::memcpy(&t0, p + kUdpAudioHeaderSize, 8);
            const uint64_t agora = NowSteadyUs();
            uint32_t& u = ult_seq[h.sender_id];
            if (G.medindo) {
                G.voz.Poe(static_cast<double>(agora - t0) / 1000.0);
                ++G.voz_ok;
                if (u && h.seq > u + 1 && h.seq - u < 2000) G.voz_perdida += h.seq - u - 1;
            }
            u = std::max(u, h.seq);
            const uint64_t volta = G.retomou_ms.load();
            if (volta && volta != ultima_volta && t0 / 1000 >= volta) { // primeira voz dita depois de o servidor voltar
                ultima_volta = volta;
                G.volta_voz.Poe(static_cast<double>(agora / 1000 - volta));
            }
        }
    }
    void Sai() {
        saindo = true;
        tcp.Shutdown();
        if (leitor.joinable()) leitor.join();
        if (ouvinte.joinable()) ouvinte.join();
        std::lock_guard<std::mutex> lk(tx);
        ligado = false;
        tcp.Close();
    }
    void Fala() {
        uint8_t corpo[240]{}, b[400];
        const uint64_t t = NowSteadyUs();
        std::memcpy(corpo, &t, 8);
        UdpAudioPacketHeader h;
        h.flags = kAudioFlagSpeaking; h.payload_len = sizeof(corpo); h.sender_id = pid; h.udp_token = tok; h.seq = ++seq;
        h.timestamp_ms = NowSteadyMs();
        const size_t n = SerializeUdpAudioInto(h, corpo, sizeof(corpo), b, sizeof(b));
        if (n) MandaUdp(b, n);
    }
    void Quadro(uint8_t tipo, uint32_t id, size_t bytes, bool chave, uint16_t w, uint16_t h) {
        static const std::vector<uint8_t> lixo(1200, 0x5A);
        const size_t total = (bytes + 1199) / 1200;
        std::vector<uint8_t> b;
        for (size_t i = 0; i < total; ++i) {
            UdpVideoFragmentHeader v;
            v.flags = static_cast<uint8_t>((chave ? kVideoFlagKeyframe : 0) | (i + 1 == total ? kVideoFlagEndOfFrame : 0));
            v.kind = tipo; v.sender_id = pid; v.udp_token = tok; v.frame_id = id;
            v.frag_index = static_cast<uint16_t>(i); v.frag_count = static_cast<uint16_t>(total);
            v.width = w; v.height = h; v.timestamp_ms = NowSteadyMs();
            if (SerializeUdpVideoFragment(v, lixo.data(), i + 1 == total ? bytes - i * 1200 : 1200, b)) MandaUdp(b.data(), b.size());
            if (i % 8 == 7) Dorme(1);
        }
    }
};

struct Disco { // conta as gravações do servidor pela troca de nome do .tmp (é assim que ele grava)
    HANDLE dir = INVALID_HANDLE_VALUE;
    std::thread t;
    std::atomic<bool> fim{false};
    std::atomic<uint64_t> vezes{0}, bytes{0};
    void Comeca(const fs::path& p) {
        dir = CreateFileW(p.c_str(), FILE_LIST_DIRECTORY, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr,
                          OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS | FILE_FLAG_OVERLAPPED, nullptr);
        t = std::thread([this, p] {
            alignas(8) char buf[32768];
            OVERLAPPED ov{};
            ov.hEvent = CreateEventW(nullptr, TRUE, FALSE, nullptr);
            while (!fim) {
                ResetEvent(ov.hEvent);
                if (!ReadDirectoryChangesW(dir, buf, sizeof(buf), FALSE, FILE_NOTIFY_CHANGE_FILE_NAME, nullptr, &ov, nullptr)) break;
                while (!fim && WaitForSingleObject(ov.hEvent, 100) == WAIT_TIMEOUT) {}
                if (fim) { CancelIo(dir); DWORD n; GetOverlappedResult(dir, &ov, &n, TRUE); break; }
                DWORD n = 0;
                if (!GetOverlappedResult(dir, &ov, &n, TRUE) || n == 0) continue;
                for (char* q = buf;;) {
                    auto* f = reinterpret_cast<FILE_NOTIFY_INFORMATION*>(q);
                    if (f->Action == FILE_ACTION_RENAMED_NEW_NAME && G.medindo) {
                        std::error_code ec;
                        const auto s = fs::file_size(p / std::wstring(f->FileName, f->FileNameLength / 2), ec);
                        ++vezes;
                        if (!ec) bytes += s;
                    }
                    if (!f->NextEntryOffset) break;
                    q += f->NextEntryOffset;
                }
            }
            CloseHandle(ov.hEvent);
        });
    }
    void Para() { fim = true; if (t.joinable()) t.join(); if (dir != INVALID_HANDLE_VALUE) CloseHandle(dir); }
};

double CpuMs(HANDLE p) {
    FILETIME a, b, k, u;
    GetProcessTimes(p, &a, &b, &k, &u);
    auto f = [](FILETIME x) { return (static_cast<double>(x.dwHighDateTime) * 4294967296.0 + x.dwLowDateTime) / 10000.0; };
    return f(k) + f(u);
}

int Prova(const std::string& host_exe, std::map<std::string, std::string> a) {
    WinsockGuard wsa;
    timeBeginPeriod(1);
    auto num = [&](const char* k, int d) { return a.count(k) ? std::stoi(a[k]) : d; };
    const int N = num("clientes", 5), segundos = num("segundos", 30), aquece = num("aquece", 5);
    const int congela = num("congela", 0), cmin = num("congela_min", 2000), cmax = num("congela_max", 6000);
    std::mt19937 rng(static_cast<unsigned>(num("semente", 1)));
    const std::string pasta = a["pasta"];

    // Servidor em outro processo, com a entrada e a saída ligadas a nós
    SECURITY_ATTRIBUTES sa{sizeof(sa), nullptr, TRUE};
    HANDLE in_r, in_w, out_r, out_w;
    CreatePipe(&in_r, &in_w, &sa, 0); CreatePipe(&out_r, &out_w, &sa, 0);
    SetHandleInformation(in_w, HANDLE_FLAG_INHERIT, 0); SetHandleInformation(out_r, HANDLE_FLAG_INHERIT, 0);
    STARTUPINFOA si{}; si.cb = sizeof(si); si.dwFlags = STARTF_USESTDHANDLES;
    si.hStdInput = in_r; si.hStdOutput = out_w; si.hStdError = GetStdHandle(STD_ERROR_HANDLE);
    PROCESS_INFORMATION pi{};
    std::string cmd = "\"" + host_exe + "\" --host \"" + pasta + "\"";
    HANDLE job = CreateJobObjectW(nullptr, nullptr);
    JOBOBJECT_EXTENDED_LIMIT_INFORMATION lim{};
    lim.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE; // se a prova cair, o servidor cai junto
    SetInformationJobObject(job, JobObjectExtendedLimitInformation, &lim, sizeof(lim));
    if (!CreateProcessA(nullptr, cmd.data(), nullptr, nullptr, TRUE, CREATE_SUSPENDED, nullptr, nullptr, &si, &pi)) return 3;
    AssignProcessToJobObject(job, pi.hProcess);
    ResumeThread(pi.hThread);
    CloseHandle(in_r); CloseHandle(out_w);
    std::string linha; char c; DWORD got = 0;
    while (ReadFile(out_r, &c, 1, &got, nullptr) && got == 1 && c != '\n') linha += c;
    unsigned pt = 0, pu = 0;
    if (std::sscanf(linha.c_str(), "PORTA %u %u", &pt, &pu) != 2) { std::fprintf(stderr, "host não subiu: %s\n", linha.c_str()); return 4; }
    G.tcp = static_cast<uint16_t>(pt); G.udp = static_cast<uint16_t>(pu);

    std::vector<std::unique_ptr<Cliente>> cl;
    for (int i = 0; i < N; ++i) {
        cl.push_back(std::make_unique<Cliente>());
        cl[i]->idx = i; cl[i]->nome = "Pessoa" + std::to_string(i);
        if (!cl[i]->Entra()) { std::fprintf(stderr, "cliente %d não entrou\n", i); return 5; }
    }
    if (a.count("cpu")) { // teto de CPU do processo do servidor (a fatia da VM Micro), depois que todos entraram
        JOBOBJECT_CPU_RATE_CONTROL_INFORMATION r{};
        r.ControlFlags = JOB_OBJECT_CPU_RATE_CONTROL_ENABLE | JOB_OBJECT_CPU_RATE_CONTROL_HARD_CAP;
        r.CpuRate = static_cast<DWORD>(num("cpu", 78));
        if (!SetInformationJobObject(job, JobObjectCpuRateControlInformation, &r, sizeof(r))) return 6;
    }
    // 2 telas (0 e 1) com um terço das pessoas em cada, 1 câmera (2) vista por um terço
    for (int s = 0; s < 2; ++s)
        cl[s]->Manda({{"type", "start_stream"}, {"stream_info", {{"preset", 2}, {"width", 1280}, {"height", 720}, {"fps", 30},
                      {"bitrate_kbps", 3000}, {"codec", 1}, {"capture_system_audio", false}, {"monitor_index", 0}, {"local_preview", false}}}});
    cl[2]->Manda({{"type", "camera_state"}, {"on", true}});
    Dorme(400);
    for (int i = 2; i < N; ++i) {
        if (i % 3 != 2) { cl[i]->Manda({{"type", "watch_stream"}, {"streamer_id", cl[i % 3]->pid}}); cl[i]->Controle(UdpPacketType::VideoPli, cl[i % 3]->pid); }
        if (i % 3 == 0) cl[i]->Manda({{"type", "camera_view"}, {"enabled", true}});
    }

    std::atomic<bool> para{false};
    std::mutex falam_m;
    std::set<int> falam;
    std::set<std::string> enviadas;
    const int volta_idx = N - 1; // esta pessoa cai e volta a cada 15 s
    std::mutex volta_m;          // ninguém mexe nela enquanto reconecta
    std::vector<std::thread> th;
    th.emplace_back([&] { // voz: 50 pacotes por segundo de cada um que está falando
        uint64_t prox = NowSteadyUs();
        while (!para) {
            { std::lock_guard<std::mutex> lk(falam_m); for (int i : falam) cl[i]->Fala(); }
            prox += 20000;
            const int64_t f = static_cast<int64_t>(prox - NowSteadyUs());
            if (f > 0) Dorme(f / 1000); else prox = NowSteadyUs();
        }
    });
    for (int s = 0; s < 3; ++s) th.emplace_back([&, s] { // telas de 3 Mbps e câmera de 1,2 Mbps, 30 quadros por segundo
        const size_t medio = s < 2 ? 12500 : 5000;
        uint64_t prox = NowSteadyUs();
        for (uint32_t id = 1; !para; ++id) {
            const bool chave = id % 165 == 1;
            cl[s]->Quadro(s < 2 ? kVideoKindScreen : kVideoKindCamera, id, chave ? medio * 6 : medio, chave, 1280, 720);
            prox += 33333;
            const int64_t f = static_cast<int64_t>(prox - NowSteadyUs());
            if (f > 0) Dorme(f / 1000); else prox = NowSteadyUs();
        }
    });
    th.emplace_back([&] { // o resto do app: ping, keepalive, quem está falando, conversa, reações e "digitando"
        std::mt19937 r2(7);
        uint64_t t0 = NowSteadyMs(), n_msg = 0;
        std::map<int, uint64_t> feito;
        auto cada = [&](int id, uint64_t ms) {
            const uint64_t agora = NowSteadyMs() - t0;
            if (agora / ms == feito[id]) return false;
            feito[id] = agora / ms;
            return true;
        };
        const int k = std::max(2, N / 5);
        int vez = 0;
        while (!para) {
            {
                std::lock_guard<std::mutex> lk(volta_m);
                if (cada(1, 1000)) for (auto& x : cl) if (x->ligado) x->Controle(UdpPacketType::Ping, 1);
                if (cada(2, 8000)) for (auto& x : cl) x->Manda({{"type", "keepalive"}});
                if (cada(3, 10000)) for (auto& x : cl) x->Manda({{"type", "voice_ping"}, {"ms", static_cast<int>(20 + r2() % 60)}});
                if (cada(4, 2500)) { // troca uma das pessoas que falam (o PC avisa quando começa e quando para)
                    const int novo = vez++ % (N - 1);
                    int sai = -1;
                    { std::lock_guard<std::mutex> l2(falam_m); if (static_cast<int>(falam.size()) >= k) { sai = *std::next(falam.begin(), r2() % falam.size()); falam.erase(sai); } falam.insert(novo); }
                    if (sai >= 0 && sai != novo) cl[sai]->Manda({{"type", "voice_state"}, {"muted", false}, {"deafened", false}, {"speaking", false}});
                    cl[novo]->Manda({{"type", "voice_state"}, {"muted", false}, {"deafened", false}, {"speaking", true}});
                }
                if (cada(5, static_cast<uint64_t>(std::max(300, 10000 / N)))) { // cada pessoa manda uma mensagem a cada ~10 s
                    auto& x = cl[r2() % static_cast<unsigned>(N - 1)];
                    x->Manda({{"type", "typing_start"}, {"guild_id", x->gid}, {"channel_id", x->texto}});
                    const std::string txt = "mensagem de carga número " + std::to_string(++n_msg) + " com um texto de tamanho comum @" + std::to_string(NowSteadyUs());
                    enviadas.insert(txt);
                    x->Manda({{"type", "send_message"}, {"guild_id", x->gid}, {"channel_id", x->texto}, {"content", txt}, {"reply_to_id", 0}});
                }
            }
            Dorme(10);
        }
    });
    th.emplace_back([&] { // uma pessoa com internet ruim, entrando e saindo
        uint64_t prox = NowSteadyMs() + 15000;
        while (!para) {
            Dorme(50);
            if (NowSteadyMs() < prox) continue;
            prox = NowSteadyMs() + 15000;
            std::lock_guard<std::mutex> lk(volta_m);
            cl[volta_idx]->Sai();
            if (!cl[volta_idx]->Entra()) ++G.quedas;
        }
    });

    using FnNt = LONG(NTAPI*)(HANDLE);
    HMODULE nt = GetModuleHandleW(L"ntdll.dll");
    auto suspende = reinterpret_cast<FnNt>(reinterpret_cast<void*>(GetProcAddress(nt, "NtSuspendProcess")));
    auto solta = reinterpret_cast<FnNt>(reinterpret_cast<void*>(GetProcAddress(nt, "NtResumeProcess")));

    Dorme(aquece * 1000);
    Disco disco;
    disco.Comeca(PathFromUtf8(pasta));
    const double cpu0 = CpuMs(pi.hProcess);
    const uint64_t t0 = NowSteadyMs();
    G.medindo = true;
    int64_t parado = 0;
    for (int k = 0; k < congela; ++k) {
        const int64_t fatia = segundos * 1000 / congela;
        const int64_t dur = cmin + static_cast<int64_t>(rng() % static_cast<unsigned>(std::max(1, cmax - cmin + 1)));
        Dorme(500 + static_cast<int64_t>(rng() % 1500));
        suspende(pi.hProcess);
        Dorme(dur);
        G.retomou_ms = NowSteadyUs() / 1000;
        solta(pi.hProcess);
        parado += dur;
        Dorme(static_cast<int64_t>(t0) + (k + 1) * fatia - static_cast<int64_t>(NowSteadyMs()));
    }
    Dorme(static_cast<int64_t>(t0) + segundos * 1000 - static_cast<int64_t>(NowSteadyMs()));
    const double durou = (NowSteadyMs() - t0) / 1000.0;
    const double cpu = CpuMs(pi.hProcess) - cpu0;
    PROCESS_MEMORY_COUNTERS_EX pm{};
    GetProcessMemoryInfo(pi.hProcess, reinterpret_cast<PROCESS_MEMORY_COUNTERS*>(&pm), sizeof(pm));
    G.medindo = false;
    para = true;
    for (auto& t : th) t.join();

    if (num("matar", 0)) TerminateProcess(pi.hProcess, 9);
    else Dorme(3000);

    // Todo mundo tem de enxergar a mesma coisa, e a verdade é o que cada um pediu
    int chat_perdido = 0, visao_errada = 0;
    std::string exemplo;
    for (int i = 0; i < N && !num("matar", 0); ++i) {
        std::lock_guard<std::mutex> lk(cl[i]->vm);
        if (i != volta_idx) for (const auto& m : enviadas) if (cl[i]->mensagens.count(m) != 1) ++chat_perdido;
        if (cl[i]->pessoas.size() != static_cast<size_t>(N)) { ++visao_errada; exemplo = "pessoas=" + std::to_string(cl[i]->pessoas.size()); }
        for (int q = 0; q < N; ++q) {
            const json v = cl[i]->pessoas.count(cl[q]->pid) ? cl[i]->pessoas[cl[q]->pid] : json();
            const json certo = {{"nome", cl[q]->nome}, {"canal", cl[q]->voz}, {"tela", q < 2}, {"camera", q == 2},
                                {"falando", falam.count(q) > 0}, {"mudo", false}};
            if (v != certo) { ++visao_errada; exemplo = v.dump() + " != " + certo.dump(); }
        }
    }
    for (auto& x : cl) x->Sai();
    disco.Para();
    CloseHandle(in_w);
    if (WaitForSingleObject(pi.hProcess, 20000) != WAIT_OBJECT_0) { std::fprintf(stderr, "o servidor não parou\n"); TerminateProcess(pi.hProcess, 1); }
    int fora_do_disco = 0;
    {
        std::ifstream f(PathFromUtf8(pasta + "/estado.json"), std::ios::binary);
        const std::string tudo((std::istreambuf_iterator<char>(f)), std::istreambuf_iterator<char>());
        for (const auto& m : enviadas) if (tudo.find(m) == std::string::npos) ++fora_do_disco;
    }
    json r;
    r["clientes"] = N; r["segundos"] = durou; r["parado_s"] = parado / 1000.0;
    r["cpu_pct_nucleo"] = cpu / (durou * 10.0);
    r["ram_mb"] = pm.PrivateUsage / 1048576.0; r["ram_pico_mb"] = pm.PeakWorkingSetSize / 1048576.0;
    r["tcp_kb_s"] = G.tcp_bytes / 1024.0 / durou; r["udp_mbps"] = G.udp_bytes * 8.0 / 1e6 / durou;
    r["udp_pps"] = G.udp_pacotes / durou;
    r["quadros_s"] = G.tcp_quadros / durou; r["state_syncs"] = G.state_syncs.load(); r["state_sync_kb"] = G.state_sync_bytes / 1024.0;
    r["peer_updates"] = G.peer_updates.load();
    r["disco_vezes"] = disco.vezes.load(); r["disco_mb"] = disco.bytes / 1048576.0;
    r["voz_p50"] = G.voz.Pct(.5); r["voz_p95"] = G.voz.Pct(.95); r["voz_p99"] = G.voz.Pct(.99);
    r["voz_perdida_pct"] = G.voz_ok ? 100.0 * G.voz_perdida / (G.voz_ok + G.voz_perdida) : -1.0;
    r["volta_voz_p50"] = G.volta_voz.Pct(.5); r["volta_voz_max"] = G.volta_voz.Pct(1);
    r["chat_p50"] = G.chat.Pct(.5); r["chat_p95"] = G.chat.Pct(.95); r["chat_max"] = G.chat.Pct(1);
    r["mensagens"] = enviadas.size(); r["chat_perdido"] = chat_perdido; r["fora_do_disco"] = fora_do_disco;
    r["quedas"] = G.quedas.load(); r["visao_errada"] = visao_errada; r["erros"] = G.erros.load();
    if (!exemplo.empty()) r["exemplo"] = exemplo;
    std::printf("%s\n", r.dump().c_str());
    CloseHandle(job);
    return 0;
}

} // namespace

int main(int argc, char** argv) {
    if (argc >= 3 && std::string(argv[1]) == "--host") return RodaHost(argv[2], argc < 4);
    if (argc >= 3 && std::string(argv[1]) == "--provar") {
        std::map<std::string, std::string> a;
        for (int i = 3; i < argc; ++i) {
            const std::string s = argv[i];
            if (const size_t p = s.find('='); p != std::string::npos) a[s.substr(0, p)] = s.substr(p + 1);
        }
        return Prova(argv[2], a);
    }
    std::printf("Uso: gabcord_carga --provar <exe do host> pasta=<pasta vazia> clientes=15 segundos=30\n");
    return 1;
}
