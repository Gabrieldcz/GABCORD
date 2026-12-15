#pragma once

// Supabase Realtime de mentira, em 127.0.0.1 e sem TLS: só o que o relay do GABCORD usa (entrar na sala, batida e
// repasse para os outros da mesma sala). A suíte normal fala com ele em vez de gastar o plano grátis de verdade.

#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>
#include <bcrypt.h>

#include <nlohmann/json.hpp>

#include <atomic>
#include <cstdint>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

class SupabaseLocal {
public:
    bool Start() {
        listener_ = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
        sockaddr_in sin{};
        sin.sin_family = AF_INET;
        sin.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        int len = sizeof(sin);
        if (listener_ == INVALID_SOCKET || bind(listener_, reinterpret_cast<sockaddr*>(&sin), len) != 0 ||
            listen(listener_, 8) != 0 || getsockname(listener_, reinterpret_cast<sockaddr*>(&sin), &len) != 0) {
            return false;
        }
        port_ = ntohs(sin.sin_port);
        accept_ = std::thread([this] {
            for (;;) {
                const SOCKET s = accept(listener_, nullptr, nullptr);
                if (s == INVALID_SOCKET) return;
                std::lock_guard<std::mutex> lk(mtx_);
                clients_.push_back(std::make_shared<Client>(s));
                threads_.emplace_back([this, c = clients_.back()] { Serve(*c); });
            }
        });
        return true;
    }
    ~SupabaseLocal() {
        if (listener_ != INVALID_SOCKET) closesocket(listener_);
        if (accept_.joinable()) accept_.join();
        DropAll();
        for (auto& t : threads_) t.join();
        for (auto& c : clients_) closesocket(c->sock);
    }

    std::string Url() const { return "http://127.0.0.1:" + std::to_string(port_); }
    int Joins() const { return joins_; }
    // Queda da nuvem: corta todo mundo na hora (quem estava na sala tem que voltar sozinho)
    void DropAll() {
        std::lock_guard<std::mutex> lk(mtx_);
        for (auto& c : clients_) shutdown(c->sock, SD_BOTH);
    }

private:
    struct Client {
        explicit Client(SOCKET s) : sock(s) {}
        SOCKET sock;
        std::string topic; // protegido por mtx_
        std::mutex tx;
    };

    static bool RecvAll(SOCKET s, void* dst, size_t n) {
        char* p = static_cast<char*>(dst);
        while (n > 0) {
            const int r = recv(s, p, static_cast<int>(n), 0);
            if (r <= 0) return false;
            p += r;
            n -= static_cast<size_t>(r);
        }
        return true;
    }

    static void SendText(Client& c, const std::string& text) {
        std::string f(1, static_cast<char>(0x81));
        if (text.size() < 126) {
            f += static_cast<char>(text.size());
        } else if (text.size() < 65536) {
            f += static_cast<char>(126);
            f += static_cast<char>(text.size() >> 8);
            f += static_cast<char>(text.size());
        } else {
            f += static_cast<char>(127);
            for (int i = 7; i >= 0; --i) f += static_cast<char>(static_cast<uint64_t>(text.size()) >> (8 * i));
        }
        f += text;
        std::lock_guard<std::mutex> lk(c.tx);
        for (size_t off = 0; off < f.size();) {
            const int r = send(c.sock, f.data() + off, static_cast<int>(f.size() - off), 0);
            if (r <= 0) return;
            off += static_cast<size_t>(r);
        }
    }

    static std::string AcceptKey(const std::string& key) {
        const std::string in = key + "258EAFA5-E914-47DA-95CA-C5AB0DC85B11";
        uint8_t h[20]{};
        BCRYPT_ALG_HANDLE alg = nullptr;
        BCryptOpenAlgorithmProvider(&alg, BCRYPT_SHA1_ALGORITHM, nullptr, 0);
        BCryptHash(alg, nullptr, 0, reinterpret_cast<PUCHAR>(const_cast<char*>(in.data())), static_cast<ULONG>(in.size()), h, sizeof(h));
        BCryptCloseAlgorithmProvider(alg, 0);
        static const char* t = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
        std::string out;
        for (int i = 0; i < 20; i += 3) {
            const uint32_t v = (h[i] << 16) | ((i + 1 < 20 ? h[i + 1] : 0) << 8) | (i + 2 < 20 ? h[i + 2] : 0);
            out += t[v >> 18];
            out += t[(v >> 12) & 63];
            out += t[(v >> 6) & 63];
            out += i + 2 < 20 ? t[v & 63] : '=';
        }
        return out;
    }

    void Serve(Client& c) {
        std::string head;
        char ch;
        while (head.find("\r\n\r\n") == std::string::npos) {
            if (head.size() > 16384 || recv(c.sock, &ch, 1, 0) != 1) return;
            head += ch;
        }
        const std::string mark = "Sec-WebSocket-Key: ";
        const size_t k = head.find(mark);
        if (k == std::string::npos || head.rfind("GET /realtime/v1/websocket?", 0) != 0) {
            shutdown(c.sock, SD_BOTH);
            return;
        }
        const std::string key = head.substr(k + mark.size(), head.find("\r\n", k) - k - mark.size());
        const std::string up = "HTTP/1.1 101 Switching Protocols\r\nUpgrade: websocket\r\nConnection: Upgrade\r\n"
                               "Sec-WebSocket-Accept: " + AcceptKey(key) + "\r\n\r\n";
        send(c.sock, up.data(), static_cast<int>(up.size()), 0);

        std::string msg;
        for (;;) {
            uint8_t h[2];
            if (!RecvAll(c.sock, h, 2)) return;
            uint64_t len = h[1] & 0x7F;
            if (len >= 126) {
                uint8_t ext[8];
                const size_t n = len == 126 ? 2 : 8;
                if (!RecvAll(c.sock, ext, n)) return;
                len = 0;
                for (size_t i = 0; i < n; ++i) len = (len << 8) | ext[i];
            }
            uint8_t mask[4]{};
            if ((h[1] & 0x80) && !RecvAll(c.sock, mask, 4)) return;
            if (len > (1u << 20)) return;
            std::string part(static_cast<size_t>(len), '\0');
            if (!RecvAll(c.sock, part.data(), part.size())) return;
            for (size_t i = 0; i < part.size(); ++i) part[i] = static_cast<char>(part[i] ^ mask[i & 3]);
            const int op = h[0] & 0x0F;
            if (op == 8) {
                shutdown(c.sock, SD_BOTH);
                return;
            }
            if (op > 2) continue;
            msg += part;
            if (!(h[0] & 0x80)) continue;
            OnMessage(c, msg);
            msg.clear();
        }
    }

    void OnMessage(Client& c, const std::string& msg) {
        const nlohmann::json j = nlohmann::json::parse(msg, nullptr, false);
        if (!j.is_object()) return;
        const std::string ev = j.value("event", std::string{}), topic = j.value("topic", std::string{});
        if (ev == "phx_join" || ev == "heartbeat") {
            if (ev == "phx_join") {
                std::lock_guard<std::mutex> lk(mtx_);
                c.topic = topic;
                ++joins_;
            }
            SendText(c, nlohmann::json{{"event", "phx_reply"}, {"topic", topic}, {"ref", j.value("ref", std::string{})},
                                       {"payload", {{"status", "ok"}, {"response", nlohmann::json::object()}}}}.dump());
        } else if (ev == "broadcast") {
            std::vector<std::shared_ptr<Client>> room;
            {
                std::lock_guard<std::mutex> lk(mtx_);
                for (auto& o : clients_) if (o.get() != &c && o->topic == topic) room.push_back(o);
            }
            const std::string text = j.dump();
            for (auto& o : room) SendText(*o, text);
        }
    }

    SOCKET listener_ = INVALID_SOCKET;
    uint16_t port_ = 0;
    std::atomic<int> joins_{0};
    std::thread accept_;
    std::mutex mtx_;
    std::vector<std::shared_ptr<Client>> clients_;
    std::vector<std::thread> threads_;
};
