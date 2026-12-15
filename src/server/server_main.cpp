#include "common/app_paths.hpp"
#include "common/nat_traversal.hpp"
#include "common/net_socket.hpp"
#include "server/velox_server.hpp"

#include <atomic>
#include <chrono>
#include <csignal>
#include <cstdio>
#include <string>
#include <thread>
#ifdef __GLIBC__
#include <malloc.h>
#endif

namespace {
std::atomic<bool> g_stop{false};

void HandleSignal(int) {
    g_stop.store(true);
}
} // namespace

int main(int argc, char** argv) {
#ifdef __GLIBC__
    // Cada pessoa tem duas threads, e a glibc dava a cada uma um bolsão de memória que não volta para o sistema. Com 2
    // bolsões, e devolvendo blocos grandes (histórico, imagens, estado) assim que liberados, sobra RAM na VM de 1 GB
    mallopt(M_ARENA_MAX, 2);
    mallopt(M_MMAP_THRESHOLD, 256 * 1024);
    mallopt(M_TRIM_THRESHOLD, 1024 * 1024);
#endif
    uint16_t port = velox::kDefaultPort;
    std::string state_file = velox::GetServerStatePath();
    std::string server_name = "GABCORD Squad";
    std::string public_ip_override;

    for (int i = 1; i < argc; ++i) {
        std::string arg = argv[i];
        if ((arg == "--port" || arg == "-p") && i + 1 < argc) {
            port = static_cast<uint16_t>(std::stoi(argv[++i]));
        } else if ((arg == "--state" || arg == "-s") && i + 1 < argc) {
            state_file = argv[++i];
        } else if ((arg == "--name" || arg == "-n") && i + 1 < argc) {
            server_name = argv[++i];
        } else if ((arg == "--public-ip" || arg == "-i") && i + 1 < argc) {
            public_ip_override = argv[++i];
        } else if (arg == "--help" || arg == "-h") {
            std::printf("Uso: gabcord_server [--port 47890] [--state /var/lib/gabcord/server_state.json] [--name \"GABCORD Squad\"] [--public-ip 1.2.3.4]\n");
            return 0;
        }
    }

    std::signal(SIGINT, HandleSignal);
    std::signal(SIGTERM, HandleSignal);
#ifndef _WIN32
    std::signal(SIGPIPE, SIG_IGN);
#endif

    velox::VeloxServer server;
    server.SetSingleGuildMode(true);
    server.SetLogCallback([](const std::string& line) {
        std::printf("%s\n", line.c_str());
        std::fflush(stdout);
    });

    if (!server.Start(port, state_file, server_name)) {
        std::fprintf(stderr, "Erro fatal ao iniciar GABCORD Server na porta %u\n", port);
        return 1;
    }

    auto nat = velox::SetupHostConnectivity(server.TcpPort(), server.UdpPort());
    velox::InviteLinkData link_data;
    link_data.server_name = server_name;
    auto hosted = server.GetHostedGuildSummaries();
    if (!hosted.empty()) {
        link_data.server_name = hosted[0].name;
        link_data.invite_code = hosted[0].invite_code;
    }
    link_data.port = server.TcpPort();
    if (!public_ip_override.empty()) {
        link_data.public_ipv4 = public_ip_override;
    } else {
        link_data.public_ipv4 = !nat.upnp_external_ipv4.empty() ? nat.upnp_external_ipv4 : nat.stun_public_ipv4;
    }
    link_data.public_ipv6 = nat.public_ipv6;
    if (public_ip_override.empty()) {
        link_data.lan_ipv4 = nat.lan_ipv4;
    }
    std::string invite_link = velox::EncodeInviteLink(link_data);

    std::printf("\nStatus Rede: %s\n", nat.summary.c_str());
    std::printf("IP Publico:  %s:%u\n", link_data.public_ipv4.empty() ? "(não detectado)" : link_data.public_ipv4.c_str(), link_data.port);
    if (!link_data.invite_code.empty()) {
        std::printf("Codigo:      %s\n", link_data.invite_code.c_str());
    }
    std::printf("Link de convite (envie aos seus amigos):\n  %s\n\n", invite_link.c_str());
    std::printf("Servidor 24/7 pronto. Pressione Ctrl+C para encerrar.\n");
    std::fflush(stdout);

    while (!g_stop.load()) {
        std::this_thread::sleep_for(std::chrono::milliseconds(200));
    }

    velox::TeardownUpnpMappings(nat, server.TcpPort(), server.UdpPort());
    server.Stop();
    return 0;
}
