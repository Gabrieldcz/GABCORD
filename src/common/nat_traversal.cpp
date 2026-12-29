#include "common/nat_traversal.hpp"
#include "common/net_socket.hpp"
#include "common/types.hpp"

#ifdef _WIN32
#include <windows.h>
#endif
#include <nlohmann/json.hpp>

#include <algorithm>
#include <cctype>
#include <cstdio>
#include <cstring>
#include <random>

namespace velox {

namespace {

constexpr uint32_t kStunMagicCookie = 0x2112A442u;

// Porta digitada/colada: só dígitos e dentro de 1..65535. O static_cast<uint16_t>(stoi(...)) de antes
// transformava "70000" em 4464 e "-1" em 65535 sem avisar (conectava na porta errada)
bool ParsePortText(const std::string& txt, uint16_t& out) {
    if (txt.empty() || txt.size() > 5) return false;
    uint32_t v = 0;
    for (char c : txt) {
        if (c < '0' || c > '9') return false;
        v = v * 10u + static_cast<uint32_t>(c - '0');
    }
    if (v == 0 || v > 65535u) return false;
    out = static_cast<uint16_t>(v);
    return true;
}

bool IsPrivateOrCgnatIPv4(const std::string& ip) {
    in_addr a{};
    if (inet_pton(AF_INET, ip.c_str(), &a) != 1) return true;
    uint32_t h = ntohl(a.s_addr);
    uint8_t o1 = static_cast<uint8_t>((h >> 24) & 0xFF);
    uint8_t o2 = static_cast<uint8_t>((h >> 16) & 0xFF);
    if (o1 == 10) return true;
    if (o1 == 127) return true;
    if (o1 == 172 && (o2 >= 16 && o2 <= 31)) return true;
    if (o1 == 192 && o2 == 168) return true;
    if (o1 == 100 && (o2 >= 64 && o2 <= 127)) return true; // RFC 6598 CGNAT!
    if (o1 == 169 && o2 == 254) return true;
    return false;
}

bool IsCgnatRange(const std::string& ip) {
    in_addr a{};
    if (inet_pton(AF_INET, ip.c_str(), &a) != 1) return false;
    uint32_t h = ntohl(a.s_addr);
    uint8_t o1 = static_cast<uint8_t>((h >> 24) & 0xFF);
    uint8_t o2 = static_cast<uint8_t>((h >> 16) & 0xFF);
    return (o1 == 100 && o2 >= 64 && o2 <= 127);
}

bool QueryStunServer(const std::string& host, uint16_t port, std::string& out_ip,
                     uint16_t* out_mapped_port, int timeout_ms) {
    Endpoint ep;
    if (!ResolveEndpoint(host, port, ep, AF_INET)) return false;

    UdpSocket sock;
    if (!sock.BindIPv4(0, "0.0.0.0", 64 * 1024)) return false;

    uint8_t req[20]{};
    // Tipo de mensagem: 0x0001 (Binding Request), tamanho: 0x0000
    req[0] = 0x00;
    req[1] = 0x01;
    req[2] = 0x00;
    req[3] = 0x00;
    uint32_t cookie_be = htonl(kStunMagicCookie);
    std::memcpy(req + 4, &cookie_be, 4);

    std::mt19937 rng(std::random_device{}());
    for (int i = 8; i < 20; ++i) req[i] = static_cast<uint8_t>(rng() & 0xFF);

    if (!sock.SendTo(req, sizeof(req), ep)) return false;

    uint8_t resp[512]{};
    Endpoint from;
    int n = sock.RecvFrom(resp, sizeof(resp), from, timeout_ms);
    if (n < 20) return false;

    // Valida a Binding Success Response (0x0101), o magic cookie e o ID da transação
    if (resp[0] != 0x01 || resp[1] != 0x01) return false;
    if (std::memcmp(resp + 4, req + 4, 16) != 0) return false;

    uint16_t msg_len = static_cast<uint16_t>((resp[2] << 8) | resp[3]);
    size_t pos = 20;
    size_t limit = std::min<size_t>(static_cast<size_t>(n), 20u + msg_len);

    while (pos + 4 <= limit) {
        uint16_t attr_type = static_cast<uint16_t>((resp[pos] << 8) | resp[pos + 1]);
        uint16_t attr_len = static_cast<uint16_t>((resp[pos + 2] << 8) | resp[pos + 3]);
        pos += 4;
        if (pos + attr_len > limit) break;

        if (attr_type == 0x0020 && attr_len >= 8 && resp[pos + 1] == 0x01) { // XOR-MAPPED-ADDRESS IPv4
            uint16_t xport = static_cast<uint16_t>((resp[pos + 2] << 8) | resp[pos + 3]);
            uint16_t mport = xport ^ static_cast<uint16_t>(kStunMagicCookie >> 16);
            uint32_t xaddr = 0;
            std::memcpy(&xaddr, resp + pos + 4, 4);
            uint32_t addr_be = xaddr ^ htonl(kStunMagicCookie);
            in_addr ina{};
            ina.s_addr = addr_be;
            char buf[INET_ADDRSTRLEN]{};
            if (inet_ntop(AF_INET, &ina, buf, sizeof(buf))) {
                out_ip = buf;
                if (out_mapped_port) *out_mapped_port = mport;
                return true;
            }
        } else if (attr_type == 0x0001 && attr_len >= 8 && resp[pos + 1] == 0x01) { // MAPPED-ADDRESS IPv4
            uint16_t mport = static_cast<uint16_t>((resp[pos + 2] << 8) | resp[pos + 3]);
            in_addr ina{};
            std::memcpy(&ina.s_addr, resp + pos + 4, 4);
            char buf[INET_ADDRSTRLEN]{};
            if (inet_ntop(AF_INET, &ina, buf, sizeof(buf))) {
                out_ip = buf;
                if (out_mapped_port) *out_mapped_port = mport;
                return true;
            }
        }

        pos += (attr_len + 3u) & ~3u; // padding de 4 bytes
    }
    return false;
}

struct ParsedUrl {
    std::string host;
    uint16_t port = 80;
    std::string path = "/";
};

bool ParseHttpUrl(const std::string& url, ParsedUrl& out) {
    std::string s = url;
    const std::string prefix = "http://";
    if (s.rfind(prefix, 0) == 0) s = s.substr(prefix.size());
    size_t slash = s.find('/');
    std::string hostport = (slash == std::string::npos) ? s : s.substr(0, slash);
    out.path = (slash == std::string::npos) ? "/" : s.substr(slash);

    size_t colon = hostport.rfind(':');
    if (colon != std::string::npos) {
        out.host = hostport.substr(0, colon);
        if (!ParsePortText(hostport.substr(colon + 1), out.port)) return false;
    } else {
        out.host = hostport;
        out.port = 80;
    }
    return !out.host.empty() && out.port > 0;
}

bool HttpRequest(const ParsedUrl& u, const std::string& raw_req, std::string& out_resp, int timeout_ms = 2000) {
    TcpSocket sock;
    if (!sock.Connect(u.host, u.port, timeout_ms)) return false;
    if (!sock.SendAll(raw_req.data(), raw_req.size())) return false;

    out_resp.clear();
    char buf[4096];
    for (int iter = 0; iter < 32; ++iter) {
        int n = sock.RecvSome(buf, sizeof(buf), 600);
        if (n <= 0) break;
        out_resp.append(buf, static_cast<size_t>(n));
        if (out_resp.size() > 128 * 1024) break;
    }
    return !out_resp.empty();
}

std::string ExtractXmlTag(const std::string& xml, const std::string& tag) {
    std::string open = "<" + tag + ">";
    std::string close = "</" + tag + ">";
    size_t p1 = xml.find(open);
    if (p1 == std::string::npos) return {};
    p1 += open.size();
    size_t p2 = xml.find(close, p1);
    if (p2 == std::string::npos) return {};
    return xml.substr(p1, p2 - p1);
}

bool DiscoverUpnpIgd(std::string& out_control_url, std::string& out_service_type) {
    UdpSocket sock;
    if (!sock.BindIPv4(0, "0.0.0.0", 64 * 1024)) return false;

    Endpoint mcast;
    if (!ResolveEndpoint("239.255.255.250", 1900, mcast, AF_INET)) return false;

    const char* targets[] = {
        "urn:schemas-upnp-org:device:InternetGatewayDevice:1",
        "urn:schemas-upnp-org:device:InternetGatewayDevice:2",
        "urn:schemas-upnp-org:service:WANIPConnection:1",
        "urn:schemas-upnp-org:service:WANPPPConnection:1"
    };

    for (const char* st : targets) {
        std::string msearch =
            "M-SEARCH * HTTP/1.1\r\n"
            "HOST: 239.255.255.250:1900\r\n"
            "MAN: \"ssdp:discover\"\r\n"
            "MX: 1\r\n"
            "ST: " + std::string(st) + "\r\n\r\n";
        sock.SendTo(msearch.data(), msearch.size(), mcast);
    }

    std::vector<std::string> locations;
    char buf[2048];
    for (int i = 0; i < 12; ++i) {
        Endpoint from;
        int n = sock.RecvFrom(buf, sizeof(buf) - 1, from, i == 0 ? 700 : 180);
        if (n <= 0) break;
        buf[n] = '\0';
        std::string resp(buf, static_cast<size_t>(n));

        // Busca sem diferenciar maiúsculas por "LOCATION:"
        std::string lower = resp;
        for (char& c : lower) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
        size_t pos = lower.find("location:");
        if (pos == std::string::npos) continue;
        pos += 9;
        while (pos < resp.size() && (resp[pos] == ' ' || resp[pos] == '\t')) ++pos;
        size_t eol = resp.find_first_of("\r\n", pos);
        std::string loc = (eol == std::string::npos) ? resp.substr(pos) : resp.substr(pos, eol - pos);
        if (!loc.empty() && std::find(locations.begin(), locations.end(), loc) == locations.end()) {
            locations.push_back(loc);
        }
    }

    const char* wan_services[] = {
        "urn:schemas-upnp-org:service:WANIPConnection:2",
        "urn:schemas-upnp-org:service:WANIPConnection:1",
        "urn:schemas-upnp-org:service:WANPPPConnection:1"
    };

    for (const auto& loc : locations) {
        ParsedUrl u;
        if (!ParseHttpUrl(loc, u)) continue;
        std::string get_req = "GET " + u.path + " HTTP/1.1\r\nHost: " + u.host + ":" +
                              std::to_string(u.port) + "\r\nConnection: close\r\n\r\n";
        std::string xml;
        if (!HttpRequest(u, get_req, xml, 1500)) continue;

        for (const char* svc : wan_services) {
            size_t sp = xml.find(svc);
            if (sp == std::string::npos) continue;
            size_t svc_end = xml.find("</service>", sp);
            std::string block = (svc_end == std::string::npos) ? xml.substr(sp) : xml.substr(sp, svc_end - sp);
            std::string ctrl = ExtractXmlTag(block, "controlURL");
            if (ctrl.empty()) continue;

            if (ctrl.rfind("http://", 0) == 0) {
                out_control_url = ctrl;
            } else {
                if (!ctrl.empty() && ctrl.front() != '/') ctrl = "/" + ctrl;
                out_control_url = "http://" + u.host + ":" + std::to_string(u.port) + ctrl;
            }
            out_service_type = svc;
            return true;
        }
    }
    return false;
}

bool UpnpSoapAction(const std::string& control_url, const std::string& service_type,
                    const std::string& action, const std::string& body_inner, std::string& out_resp) {
    ParsedUrl u;
    if (!ParseHttpUrl(control_url, u)) return false;

    std::string soap =
        "<?xml version=\"1.0\"?>\r\n"
        "<s:Envelope xmlns:s=\"http://schemas.xmlsoap.org/soap/envelope/\" "
        "s:encodingStyle=\"http://schemas.xmlsoap.org/soap/encoding/\">"
        "<s:Body><u:" + action + " xmlns:u=\"" + service_type + "\">" +
        body_inner +
        "</u:" + action + "></s:Body></s:Envelope>";

    std::string req =
        "POST " + u.path + " HTTP/1.1\r\n"
        "Host: " + u.host + ":" + std::to_string(u.port) + "\r\n"
        "Content-Type: text/xml; charset=\"utf-8\"\r\n"
        "SOAPAction: \"" + service_type + "#" + action + "\"\r\n"
        "Content-Length: " + std::to_string(soap.size()) + "\r\n"
        "Connection: close\r\n\r\n" + soap;

    if (!HttpRequest(u, req, out_resp, 1800)) return false;
    return out_resp.find("200 OK") != std::string::npos;
}

// Base64 seguro para URL (RFC 4648 seção 5, sem padding)
std::string Base64UrlEncode(const std::string& in) {
    static const char kTbl[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789-_";
    std::string out;
    out.reserve(((in.size() + 2) / 3) * 4);
    // Acumulador sem sinal e com só os bits que ainda faltam sair: com int crescendo sem limite a conta
    // estourava (comportamento indefinido em C++) a partir do quarto byte
    uint32_t val = 0;
    int valb = -6;
    for (unsigned char c : in) {
        val = ((val << 8) | c) & 0xFFFFu;
        valb += 8;
        while (valb >= 0) {
            out.push_back(kTbl[(val >> valb) & 0x3F]);
            valb -= 6;
        }
    }
    if (valb > -6) out.push_back(kTbl[((val << 8) >> (valb + 8)) & 0x3F]);
    return out;
}

bool Base64UrlDecode(const std::string& in, std::string& out) {
    // Tabela montada uma vez só, de forma segura entre threads (antes o "if (!init)" podia rodar em duas
    // threads ao mesmo tempo: links chegam pela interface e pela thread de conexão)
    struct DecTable {
        int v[256];
        DecTable() {
            std::fill(std::begin(v), std::end(v), -1);
            const char* tbl = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789-_";
            for (int i = 0; i < 64; ++i) v[static_cast<unsigned char>(tbl[i])] = i;
            v[static_cast<unsigned char>('+')] = 62;
            v[static_cast<unsigned char>('/')] = 63;
        }
    };
    static const DecTable kDec;
    out.clear();
    uint32_t val = 0;
    int valb = -8;
    for (unsigned char c : in) {
        if (c == '=') break;
        int d = kDec.v[c];
        if (d == -1) return false;
        val = ((val << 6) | static_cast<uint32_t>(d)) & 0xFFFFu;
        valb += 6;
        if (valb >= 0) {
            out.push_back(static_cast<char>((val >> valb) & 0xFF));
            valb -= 8;
        }
    }
    return !out.empty();
}

} // namespace

bool IsPrivateOrCgnatIPv4Addr(const std::string& ip) {
    return IsPrivateOrCgnatIPv4(ip);
}

void BuildStunBindingRequest(uint8_t out_pkt[20], uint8_t out_tx_id[12]) {
    std::memset(out_pkt, 0, 20);
    out_pkt[0] = 0x00;
    out_pkt[1] = 0x01; // Binding Request
    uint32_t cookie_be = htonl(kStunMagicCookie);
    std::memcpy(out_pkt + 4, &cookie_be, 4);
    std::mt19937 rng(std::random_device{}());
    for (int i = 0; i < 12; ++i) {
        uint8_t b = static_cast<uint8_t>(rng() & 0xFFu);
        out_pkt[8 + i] = b;
        if (out_tx_id) out_tx_id[i] = b;
    }
}

bool StunResponseMatchesTx(const uint8_t* data, size_t len, const uint8_t tx_id[12]) {
    return data && tx_id && len >= 20 && std::memcmp(data + 8, tx_id, 12) == 0;
}

bool IsStunBindingResponse(const uint8_t* data, size_t len) {
    if (!data || len < 20) return false;
    if (data[0] != 0x01 || data[1] != 0x01) return false;
    uint32_t cookie_be = htonl(kStunMagicCookie);
    return std::memcmp(data + 4, &cookie_be, 4) == 0;
}

bool ParseStunBindingResponse(const uint8_t* data, size_t len, std::string& out_ip, uint16_t& out_port) {
    out_ip.clear();
    out_port = 0;
    if (!IsStunBindingResponse(data, len)) return false;

    uint16_t msg_len = static_cast<uint16_t>((data[2] << 8) | data[3]);
    size_t pos = 20;
    size_t limit = std::min<size_t>(len, 20u + msg_len);

    while (pos + 4 <= limit) {
        uint16_t attr_type = static_cast<uint16_t>((data[pos] << 8) | data[pos + 1]);
        uint16_t attr_len = static_cast<uint16_t>((data[pos + 2] << 8) | data[pos + 3]);
        pos += 4;
        if (pos + attr_len > limit) break;

        if (attr_type == 0x0020 && attr_len >= 8 && data[pos + 1] == 0x01) { // XOR-MAPPED-ADDRESS IPv4
            uint16_t xport = static_cast<uint16_t>((data[pos + 2] << 8) | data[pos + 3]);
            uint16_t mport = xport ^ static_cast<uint16_t>(kStunMagicCookie >> 16);
            uint32_t xaddr = 0;
            std::memcpy(&xaddr, data + pos + 4, 4);
            uint32_t addr_be = xaddr ^ htonl(kStunMagicCookie);
            in_addr ina{};
            ina.s_addr = addr_be;
            char buf[INET_ADDRSTRLEN]{};
            if (inet_ntop(AF_INET, &ina, buf, sizeof(buf))) {
                out_ip = buf;
                out_port = mport;
                return true;
            }
        } else if (attr_type == 0x0020 && attr_len >= 20 && data[pos + 1] == 0x02) { // XOR-MAPPED-ADDRESS IPv6
            uint16_t xport = static_cast<uint16_t>((data[pos + 2] << 8) | data[pos + 3]);
            uint16_t mport = xport ^ static_cast<uint16_t>(kStunMagicCookie >> 16);
            uint8_t ip6b[16]{};
            for (int k = 0; k < 16; ++k) {
                ip6b[k] = static_cast<uint8_t>(data[pos + 4 + k] ^ data[4 + k]);
            }
            in6_addr in6a{};
            std::memcpy(&in6a, ip6b, 16);
            char buf[INET6_ADDRSTRLEN]{};
            if (inet_ntop(AF_INET6, &in6a, buf, sizeof(buf))) {
                out_ip = buf;
                out_port = mport;
                return true;
            }
        } else if (attr_type == 0x0001 && attr_len >= 8 && data[pos + 1] == 0x01) { // MAPPED-ADDRESS IPv4
            uint16_t mport = static_cast<uint16_t>((data[pos + 2] << 8) | data[pos + 3]);
            in_addr ina{};
            std::memcpy(&ina.s_addr, data + pos + 4, 4);
            char buf[INET_ADDRSTRLEN]{};
            if (inet_ntop(AF_INET, &ina, buf, sizeof(buf))) {
                out_ip = buf;
                out_port = mport;
                return true;
            }
        } else if (attr_type == 0x0001 && attr_len >= 20 && data[pos + 1] == 0x02) { // MAPPED-ADDRESS IPv6
            uint16_t mport = static_cast<uint16_t>((data[pos + 2] << 8) | data[pos + 3]);
            in6_addr in6a{};
            std::memcpy(&in6a, data + pos + 4, 16);
            char buf[INET6_ADDRSTRLEN]{};
            if (inet_ntop(AF_INET6, &in6a, buf, sizeof(buf))) {
                out_ip = buf;
                out_port = mport;
                return true;
            }
        }

        pos += (attr_len + 3u) & ~3u;
    }
    return false;
}

bool DiscoverPublicIPv4ViaStun(std::string& out_ip, uint16_t* out_mapped_port, int timeout_ms) {
    const std::pair<const char*, uint16_t> servers[] = {
        {"stun.l.google.com", 19302},
        {"stun.cloudflare.com", 3478},
        {"stun1.l.google.com", 19302}
    };
    for (const auto& [host, port] : servers) {
        if (QueryStunServer(host, port, out_ip, out_mapped_port, timeout_ms)) {
            return true;
        }
    }
    return false;
}

NatDiscoveryResult SetupHostConnectivity(uint16_t tcp_port, uint16_t udp_port) {
    NatDiscoveryResult res;
    res.lan_ipv4 = GetPreferredLanIPv4();

    auto v6s = GetGlobalIPv6Addresses();
    if (!v6s.empty()) {
        res.public_ipv6 = v6s[0];
    }

    DiscoverPublicIPv4ViaStun(res.stun_public_ipv4, nullptr, 1200);

    // Tenta o mapeamento automático de porta UPnP IGD no roteador (zero configuração manual!)
    if (!res.lan_ipv4.empty() && DiscoverUpnpIgd(res.upnp_control_url, res.upnp_service_type)) {
        res.upnp_found = true;

        std::string resp;
        if (UpnpSoapAction(res.upnp_control_url, res.upnp_service_type, "GetExternalIPAddress", "", resp)) {
            res.upnp_external_ipv4 = ExtractXmlTag(resp, "NewExternalIPAddress");
        }

        auto add_map = [&](uint16_t port, const char* proto) -> bool {
            std::string body =
                "<NewRemoteHost></NewRemoteHost>"
                "<NewExternalPort>" + std::to_string(port) + "</NewExternalPort>"
                "<NewProtocol>" + std::string(proto) + "</NewProtocol>"
                "<NewInternalPort>" + std::to_string(port) + "</NewInternalPort>"
                "<NewInternalClient>" + res.lan_ipv4 + "</NewInternalClient>"
                "<NewEnabled>1</NewEnabled>"
                "<NewPortMappingDescription>GABCORD</NewPortMappingDescription>"
                "<NewLeaseDuration>7200</NewLeaseDuration>";
            std::string mresp;
            return UpnpSoapAction(res.upnp_control_url, res.upnp_service_type, "AddPortMapping", body, mresp);
        };

        res.upnp_tcp_mapped = add_map(tcp_port, "TCP");
        res.upnp_udp_mapped = add_map(udp_port, "UDP");
    }

    // Heurística de CGNAT: o IP WAN do roteador está em 100.64.0.0/10 OU é privado RFC1918 OU difere do IP público do STUN
    if (res.upnp_found && !res.upnp_external_ipv4.empty()) {
        if (IsCgnatRange(res.upnp_external_ipv4) || IsPrivateOrCgnatIPv4(res.upnp_external_ipv4)) {
            res.cgnat_detected = true;
        } else if (!res.stun_public_ipv4.empty() && res.upnp_external_ipv4 != res.stun_public_ipv4) {
            res.cgnat_detected = true;
        }
    }

    const bool ipv4_ready = (res.upnp_tcp_mapped && res.upnp_udp_mapped && !res.cgnat_detected &&
                             !res.stun_public_ipv4.empty());
    const bool ipv6_ready = !res.public_ipv6.empty();
    res.direct_internet_ready = (ipv4_ready || ipv6_ready);

    if (ipv4_ready && ipv6_ready) {
        res.summary = "Conexao Direta Pronta (IPv6 Publico + UPnP IPv4 automatico)";
    } else if (ipv6_ready && res.cgnat_detected) {
        res.summary = "IPv6 Publico Direto ativo (ignora CGNAT IPv4 — pronto para amigos com IPv6)";
    } else if (ipv6_ready) {
        res.summary = "IPv6 Publico Direto ativo (sem Radmin/ZeroTier)";
    } else if (ipv4_ready) {
        res.summary = "UPnP automatico ativo (portas TCP/UDP abertas no roteador)";
    } else if (res.cgnat_detected) {
        res.summary = "CGNAT IPv4 detectado e sem IPv6 (use um servidor relay ou ative IPv6 no roteador)";
    } else {
        res.summary = "Link gerado (LAN + IP publico; se o roteador bloquear UPnP, abra a porta " +
                      std::to_string(tcp_port) + " ou use IPv6)";
    }
    return res;
}

void TeardownUpnpMappings(const NatDiscoveryResult& info, uint16_t tcp_port, uint16_t udp_port) {
    if (!info.upnp_found || info.upnp_control_url.empty()) return;
    auto del_map = [&](uint16_t port, const char* proto) {
        std::string body =
            "<NewRemoteHost></NewRemoteHost>"
            "<NewExternalPort>" + std::to_string(port) + "</NewExternalPort>"
            "<NewProtocol>" + std::string(proto) + "</NewProtocol>";
        std::string resp;
        UpnpSoapAction(info.upnp_control_url, info.upnp_service_type, "DeletePortMapping", body, resp);
    };
    if (info.upnp_tcp_mapped) del_map(tcp_port, "TCP");
    if (info.upnp_udp_mapped) del_map(udp_port, "UDP");
}

std::vector<std::pair<std::string, uint16_t>> InviteLinkData::BuildCandidates() const {
    std::vector<std::pair<std::string, uint16_t>> list;
    auto add_unique = [&](const std::string& h) {
        if (h.empty() || port == 0) return;
        for (const auto& [eh, ep] : list) {
            if (eh == h && ep == port) return;
        }
        list.push_back({h, port});
    };
    // Disputa ao mesmo tempo os caminhos mais rápidos/diretos via Happy Eyeballs
    add_unique(custom_host);
    add_unique(lan_ipv4);
    add_unique(public_ipv6);
    add_unique(public_ipv4);
    return list;
}

std::string EncodeInviteLink(const InviteLinkData& data) {
    nlohmann::json j;
    if (!data.server_name.empty()) j["n"] = data.server_name;
    if (!data.invite_code.empty()) j["c"] = data.invite_code;
    j["p"] = data.port;
    if (!data.public_ipv4.empty()) j["v4"] = data.public_ipv4;
    if (!data.public_ipv6.empty()) j["v6"] = data.public_ipv6;
    if (!data.lan_ipv4.empty()) j["l"] = data.lan_ipv4;
    if (!data.custom_host.empty()) j["h"] = data.custom_host;
    return "gabcord://join/" + Base64UrlEncode(j.dump());
}

bool DecodeInviteLink(const std::string& input, InviteLinkData& out) {
    out = InviteLinkData{};
    std::string s = input;
    while (!s.empty() && std::isspace(static_cast<unsigned char>(s.front()))) s.erase(s.begin());
    while (!s.empty() && std::isspace(static_cast<unsigned char>(s.back()))) s.pop_back();
    if (s.empty()) return false;

    // Remove as aspas em volta se veio pelo disparo de protocolo do shell do Windows
    if (s.size() >= 2 && s.front() == '"' && s.back() == '"') {
        s = s.substr(1, s.size() - 2);
    }

    const std::string p1 = "gabcord://join/";
    const std::string p2 = "gabcord://";
    std::string b64;
    if (s.rfind(p1, 0) == 0) {
        b64 = s.substr(p1.size());
    } else if (s.rfind(p2, 0) == 0) {
        b64 = s.substr(p2.size());
    }

    if (!b64.empty()) {
        while (!b64.empty() && b64.back() == '/') b64.pop_back();
        std::string json_str;
        if (!Base64UrlDecode(b64, json_str)) return false;
        try {
            auto j = nlohmann::json::parse(json_str);
            out.server_name = j.value("n", std::string{});
            out.invite_code = j.value("c", std::string{});
            const int64_t jp = (j.contains("p") && j["p"].is_number_integer()) ? j["p"].get<int64_t>() : kDefaultPort;
            if (jp <= 0 || jp > 65535) return false;
            out.port = static_cast<uint16_t>(jp);
            out.public_ipv4 = j.value("v4", std::string{});
            out.public_ipv6 = j.value("v6", std::string{});
            out.lan_ipv4 = j.value("l", std::string{});
            out.custom_host = j.value("h", std::string{});
            return out.port > 0 && (!out.BuildCandidates().empty() || !out.invite_code.empty());
        } catch (...) {
            return false;
        }
    }

    // Alternativa: "[IPv6]:porta" ou "host:porta" direto, ou IP/hostname puro
    if (s.front() == '[') {
        size_t rb = s.find(']');
        if (rb == std::string::npos) return false;
        out.public_ipv6 = s.substr(1, rb - 1);
        out.port = kDefaultPort;
        if (rb + 1 < s.size()) {
            if (s[rb + 1] != ':' || !ParsePortText(s.substr(rb + 2), out.port)) return false;
        }
        return !out.public_ipv6.empty();
    }

    // Verifica se parece ser só um código de convite de guild (GAB-XXXXXX ou VLX-XXXXXX)
    if (s.rfind("GAB-", 0) == 0 || s.rfind("VLX-", 0) == 0) {
        out.invite_code = s;
        return true;
    }

    size_t colon = s.rfind(':');
    size_t first_colon = s.find(':');
    if (colon != std::string::npos && colon == first_colon) {
        out.custom_host = s.substr(0, colon);
        if (!ParsePortText(s.substr(colon + 1), out.port)) return false;
    } else {
        out.custom_host = s;
        out.port = kDefaultPort;
    }
    return !out.custom_host.empty();
}

bool RegisterGabcordUrlProtocol() {
#ifdef _WIN32
    wchar_t exe_path[MAX_PATH]{};
    if (GetModuleFileNameW(nullptr, exe_path, MAX_PATH) == 0) return false;

    auto set_reg_str = [](HKEY root, const wchar_t* subkey, const wchar_t* val_name, const std::wstring& data) -> bool {
        HKEY hk = nullptr;
        if (RegCreateKeyExW(root, subkey, 0, nullptr, 0, KEY_WRITE, nullptr, &hk, nullptr) != ERROR_SUCCESS) {
            return false;
        }
        LONG r = RegSetValueExW(hk, val_name, 0, REG_SZ,
                                reinterpret_cast<const BYTE*>(data.c_str()),
                                static_cast<DWORD>((data.size() + 1) * sizeof(wchar_t)));
        RegCloseKey(hk);
        return r == ERROR_SUCCESS;
    };

    std::wstring exe(exe_path);
    bool ok = true;
    ok &= set_reg_str(HKEY_CURRENT_USER, L"Software\\Classes\\gabcord", nullptr, L"URL:GABCORD Invite Link");
    ok &= set_reg_str(HKEY_CURRENT_USER, L"Software\\Classes\\gabcord", L"URL Protocol", L"");
    ok &= set_reg_str(HKEY_CURRENT_USER, L"Software\\Classes\\gabcord\\DefaultIcon", nullptr, exe + L",0");
    ok &= set_reg_str(HKEY_CURRENT_USER, L"Software\\Classes\\gabcord\\shell\\open\\command", nullptr,
                      L"\"" + exe + L"\" \"%1\"");
    return ok;
#else
    return false;
#endif
}

} // namespace velox
