#pragma once

// Canal seguro do GABCORD:
//  - TLS 1.2 (ECDHE-ECDSA + AES-GCM/ChaCha20) no canal TCP de controle e de arquivos, com certificado
//    autoassinado do servidor e fixação (pin) da chave pública do servidor oficial no cliente;
//  - envelope AES-256-GCM nos pacotes UDP de voz/vídeo entre cliente e servidor, com chave por sessão
//    entregue pelo canal TLS e proteção contra repetição (replay).

#include <cstddef>
#include <cstdint>
#include <memory>
#include <mutex>
#include <string>

namespace velox {

// ---------------------------------------------------------------------------
// Aleatoriedade criptográfica (thread-safe)
// ---------------------------------------------------------------------------
bool SecureRandomBytes(void* out, size_t len);
std::string SecureRandomHex(size_t num_bytes);

// ---------------------------------------------------------------------------
// Envelope UDP
// ---------------------------------------------------------------------------
// Formato: [0x20][peer_id u32 LE][contador u64 LE][texto cifrado][tag GCM 16 bytes]
constexpr uint8_t kUdpSecureEnvelopeType = 0x20;
constexpr size_t  kUdpEnvelopeHeaderBytes = 13;
constexpr size_t  kUdpEnvelopeTagBytes = 16;
constexpr size_t  kUdpEnvelopeOverhead = kUdpEnvelopeHeaderBytes + kUdpEnvelopeTagBytes;
constexpr uint8_t kUdpDirClientToServer = 1;
constexpr uint8_t kUdpDirServerToClient = 2;

class UdpCipher {
public:
    // hex64 = chave de 32 bytes em hexadecimal; retorna nullptr se inválida
    static std::shared_ptr<UdpCipher> FromHex(const std::string& hex64);
    ~UdpCipher();
    UdpCipher(const UdpCipher&) = delete;
    UdpCipher& operator=(const UdpCipher&) = delete;

    // Cifra 'plain' para a direção 'dir'. Retorna o tamanho gravado em 'out' (0 em erro).
    size_t Seal(uint8_t dir, uint32_t peer_id, const uint8_t* plain, size_t len, uint8_t* out, size_t cap);
    // Abre um envelope da direção 'dir'. Retorna o tamanho do texto puro (0 = rejeitado: tag inválida ou repetido).
    size_t Open(uint8_t dir, const uint8_t* wire, size_t n, uint8_t* out, size_t cap, uint32_t* out_peer_id = nullptr);

    static bool IsEnvelope(const uint8_t* wire, size_t n);
    static bool PeekPeerId(const uint8_t* wire, size_t n, uint32_t& out_peer_id);

private:
    UdpCipher();
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

// ---------------------------------------------------------------------------
// TLS
// ---------------------------------------------------------------------------
class TlsServerIdentity;

// Carrega (ou cria na primeira vez) a chave ECDSA P-256 e o certificado autoassinado do servidor em 'dir_utf8'
// (arquivos gabcord_tls_key.pem / gabcord_tls_cert.pem). Retorna nullptr em erro.
std::shared_ptr<TlsServerIdentity> LoadOrCreateTlsIdentity(const std::string& dir_utf8, std::string& out_error);
// SHA-256 (hex minúsculo) da chave pública (SubjectPublicKeyInfo DER) do servidor: é o valor fixado no cliente.
std::string TlsIdentityPin(const TlsServerIdentity& id);

class TlsSession {
public:
    // sock = handle nativo do socket TCP já conectado (bloqueante).
    // pin_hex vazio = criptografa sem fixar a chave (servidores locais/amigos); preenchido = exige a chave fixada.
    static std::unique_ptr<TlsSession> Client(uintptr_t sock, const std::string& pin_hex, int timeout_ms, std::string& err);
    static std::unique_ptr<TlsSession> Server(uintptr_t sock, const std::shared_ptr<TlsServerIdentity>& id,
                                              int timeout_ms, std::string& err);
    ~TlsSession();
    TlsSession(const TlsSession&) = delete;
    TlsSession& operator=(const TlsSession&) = delete;

    // >0 = bytes lidos; 0 = nada decifrado ainda (aguardar o socket); -1 = fechado/erro
    int Read(void* buf, size_t max_len);
    bool Write(const void* data, size_t len);
    bool HasBuffered();
    // Desliga a sessão do socket (chamado no Close, possivelmente de outra thread)
    void Detach();
    std::string PeerPin();

    struct Impl; // público só para os callbacks de I/O do mbedtls

private:
    TlsSession();
    std::unique_ptr<Impl> impl_;
};

} // namespace velox
