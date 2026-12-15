#include "common/secure_channel.hpp"

#include "common/app_paths.hpp"
#include "common/net_socket.hpp"

#include <mbedtls/ctr_drbg.h>
#include <mbedtls/ecp.h>
#include <mbedtls/entropy.h>
#include <mbedtls/error.h>
#include <mbedtls/gcm.h>
#include <mbedtls/net_sockets.h>
#include <mbedtls/pk.h>
#include <mbedtls/sha256.h>
#include <mbedtls/ssl.h>
#include <mbedtls/x509_crt.h>
#include <psa/crypto.h>

#ifndef _WIN32
#include <poll.h>
#endif

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <sstream>
#include <system_error>
#include <thread>
#include <vector>

namespace velox {

namespace {

#ifdef _WIN32
constexpr int kTlsSendFlags = 0;
#else
constexpr int kTlsSendFlags = MSG_NOSIGNAL;
#endif

// ---------------------------------------------------------------------------
// Gerador aleatório único do processo, protegido por mutex (mbedtls sem MBEDTLS_THREADING_C)
// ---------------------------------------------------------------------------
std::once_flag g_rng_once;
std::mutex g_rng_mtx;
mbedtls_entropy_context g_entropy;
mbedtls_ctr_drbg_context g_drbg;
bool g_rng_ok = false;

void InitRngOnce() {
    std::call_once(g_rng_once, [] {
        psa_crypto_init();
        mbedtls_entropy_init(&g_entropy);
        mbedtls_ctr_drbg_init(&g_drbg);
        static const char kPers[] = "gabcord-secure-channel-v1";
        g_rng_ok = mbedtls_ctr_drbg_seed(&g_drbg, mbedtls_entropy_func, &g_entropy,
                                         reinterpret_cast<const unsigned char*>(kPers), sizeof(kPers) - 1) == 0;
    });
}

int RngCallback(void*, unsigned char* out, size_t len) {
    InitRngOnce();
    if (!g_rng_ok) return MBEDTLS_ERR_CTR_DRBG_ENTROPY_SOURCE_FAILED;
    std::lock_guard<std::mutex> lk(g_rng_mtx);
    while (len > 0) {
        const size_t k = std::min<size_t>(len, MBEDTLS_CTR_DRBG_MAX_REQUEST);
        int r = mbedtls_ctr_drbg_random(&g_drbg, out, k);
        if (r != 0) return r;
        out += k;
        len -= k;
    }
    return 0;
}

std::string ToHex(const uint8_t* p, size_t n) {
    static const char* kHex = "0123456789abcdef";
    std::string s;
    s.reserve(n * 2);
    for (size_t i = 0; i < n; ++i) {
        s.push_back(kHex[p[i] >> 4]);
        s.push_back(kHex[p[i] & 0x0F]);
    }
    return s;
}

bool FromHex(const std::string& hex, std::vector<uint8_t>& out) {
    if (hex.size() % 2 != 0) return false;
    auto nib = [](char c) -> int {
        if (c >= '0' && c <= '9') return c - '0';
        if (c >= 'a' && c <= 'f') return c - 'a' + 10;
        if (c >= 'A' && c <= 'F') return c - 'A' + 10;
        return -1;
    };
    out.clear();
    out.reserve(hex.size() / 2);
    for (size_t i = 0; i < hex.size(); i += 2) {
        int hi = nib(hex[i]), lo = nib(hex[i + 1]);
        if (hi < 0 || lo < 0) return false;
        out.push_back(static_cast<uint8_t>((hi << 4) | lo));
    }
    return true;
}

void WriteLE32(uint8_t* p, uint32_t v) {
    for (int i = 0; i < 4; ++i) p[i] = static_cast<uint8_t>(v >> (8 * i));
}
void WriteLE64(uint8_t* p, uint64_t v) {
    for (int i = 0; i < 8; ++i) p[i] = static_cast<uint8_t>(v >> (8 * i));
}
uint32_t ReadLE32(const uint8_t* p) {
    uint32_t v = 0;
    for (int i = 0; i < 4; ++i) v |= static_cast<uint32_t>(p[i]) << (8 * i);
    return v;
}
uint64_t ReadLE64(const uint8_t* p) {
    uint64_t v = 0;
    for (int i = 0; i < 8; ++i) v |= static_cast<uint64_t>(p[i]) << (8 * i);
    return v;
}

std::string MbedErr(int code) {
    char buf[160]{};
    mbedtls_strerror(code, buf, sizeof(buf));
    std::ostringstream os;
    os << buf << " (-0x" << std::hex << (code < 0 ? -code : code) << ")";
    return os.str();
}

bool SockWaitReadable(SOCKET s, int timeout_ms) {
    if (s == INVALID_SOCKET) return false;
#ifdef _WIN32
    fd_set rfds;
    FD_ZERO(&rfds);
    FD_SET(s, &rfds);
    timeval tv{};
    tv.tv_sec = timeout_ms / 1000;
    tv.tv_usec = (timeout_ms % 1000) * 1000;
    int r = select(0, &rfds, nullptr, nullptr, &tv);
    return r > 0 && FD_ISSET(s, &rfds);
#else
    pollfd pfd{};
    pfd.fd = s;
    pfd.events = POLLIN;
    int r = poll(&pfd, 1, timeout_ms);
    return r > 0 && (pfd.revents & (POLLIN | POLLERR | POLLHUP)) != 0;
#endif
}

// Só TLS 1.2 com troca de chaves efêmera (sigilo futuro) e cifras AEAD
const int kTlsSuites[] = {
    MBEDTLS_TLS_ECDHE_ECDSA_WITH_AES_256_GCM_SHA384,
    MBEDTLS_TLS_ECDHE_ECDSA_WITH_CHACHA20_POLY1305_SHA256,
    MBEDTLS_TLS_ECDHE_ECDSA_WITH_AES_128_GCM_SHA256,
    0
};

void ApplyCommonTlsConfig(mbedtls_ssl_config* conf) {
    mbedtls_ssl_conf_rng(conf, RngCallback, nullptr);
    mbedtls_ssl_conf_min_tls_version(conf, MBEDTLS_SSL_VERSION_TLS1_2);
    mbedtls_ssl_conf_max_tls_version(conf, MBEDTLS_SSL_VERSION_TLS1_2);
    mbedtls_ssl_conf_ciphersuites(conf, kTlsSuites);
    mbedtls_ssl_conf_authmode(conf, MBEDTLS_SSL_VERIFY_NONE); // a chave do servidor é conferida pelo pin, depois do handshake
}

std::string PinFromPk(const mbedtls_pk_context* pk) {
    unsigned char der[600];
    int len = mbedtls_pk_write_pubkey_der(pk, der, sizeof(der));
    if (len <= 0) return {};
    unsigned char digest[32];
    if (mbedtls_sha256(der + sizeof(der) - len, static_cast<size_t>(len), digest, 0) != 0) return {};
    return ToHex(digest, sizeof(digest));
}

bool ReadWholeFile(const std::filesystem::path& p, std::string& out) {
    std::ifstream f(p, std::ios::binary);
    if (!f.is_open()) return false;
    std::ostringstream ss;
    ss << f.rdbuf();
    out = ss.str();
    return !out.empty();
}

bool WriteWholeFile(const std::filesystem::path& p, const std::string& data, bool secret) {
    {
        std::ofstream f(p, std::ios::binary | std::ios::trunc);
        if (!f.is_open()) return false;
        f.write(data.data(), static_cast<std::streamsize>(data.size()));
        if (!f.good()) return false;
    }
    if (secret) {
        std::error_code ec;
        std::filesystem::permissions(p, std::filesystem::perms::owner_read | std::filesystem::perms::owner_write,
                                     std::filesystem::perm_options::replace, ec);
    }
    return true;
}

} // namespace

// ===========================================================================
// Aleatoriedade
// ===========================================================================

bool SecureRandomBytes(void* out, size_t len) {
    return RngCallback(nullptr, static_cast<unsigned char*>(out), len) == 0;
}

std::string SecureRandomHex(size_t num_bytes) {
    std::vector<uint8_t> b(num_bytes);
    if (!SecureRandomBytes(b.data(), b.size())) return {};
    return ToHex(b.data(), b.size());
}

// ===========================================================================
// UdpCipher (AES-256-GCM)
// ===========================================================================

struct UdpCipher::Impl {
    std::mutex mtx;
    mbedtls_gcm_context gcm;
    uint64_t send_ctr[3] = {0, 0, 0};
    uint64_t rx_max[3] = {0, 0, 0};
    uint64_t rx_mask[3] = {0, 0, 0};
    bool rx_any[3] = {false, false, false};
};

UdpCipher::UdpCipher() : impl_(std::make_unique<Impl>()) {
    mbedtls_gcm_init(&impl_->gcm);
}

UdpCipher::~UdpCipher() {
    mbedtls_gcm_free(&impl_->gcm);
}

std::shared_ptr<UdpCipher> UdpCipher::FromHex(const std::string& hex64) {
    std::vector<uint8_t> key;
    if (hex64.size() != 64 || !velox::FromHex(hex64, key) || key.size() != 32) return nullptr;
    std::shared_ptr<UdpCipher> c(new UdpCipher());
    if (mbedtls_gcm_setkey(&c->impl_->gcm, MBEDTLS_CIPHER_ID_AES, key.data(), 256) != 0) return nullptr;
    std::fill(key.begin(), key.end(), 0);
    return c;
}

static void MakeUdpNonce(uint8_t dir, uint64_t ctr, uint8_t iv[12]) {
    iv[0] = dir;
    iv[1] = 'G';
    iv[2] = 'C';
    iv[3] = 'D';
    WriteLE64(iv + 4, ctr);
}

size_t UdpCipher::Seal(uint8_t dir, uint32_t peer_id, const uint8_t* plain, size_t len, uint8_t* out, size_t cap) {
    if (dir < 1 || dir > 2 || !plain || !out || len == 0 || cap < len + kUdpEnvelopeOverhead) return 0;
    std::lock_guard<std::mutex> lk(impl_->mtx);
    const uint64_t ctr = ++impl_->send_ctr[dir];
    out[0] = kUdpSecureEnvelopeType;
    WriteLE32(out + 1, peer_id);
    WriteLE64(out + 5, ctr);
    uint8_t iv[12];
    MakeUdpNonce(dir, ctr, iv);
    int r = mbedtls_gcm_crypt_and_tag(&impl_->gcm, MBEDTLS_GCM_ENCRYPT, len, iv, sizeof(iv),
                                      out, kUdpEnvelopeHeaderBytes, plain, out + kUdpEnvelopeHeaderBytes,
                                      kUdpEnvelopeTagBytes, out + kUdpEnvelopeHeaderBytes + len);
    return r == 0 ? len + kUdpEnvelopeOverhead : 0;
}

size_t UdpCipher::Open(uint8_t dir, const uint8_t* wire, size_t n, uint8_t* out, size_t cap, uint32_t* out_peer_id) {
    if (dir < 1 || dir > 2 || !IsEnvelope(wire, n)) return 0;
    const size_t clen = n - kUdpEnvelopeOverhead;
    if (clen == 0 || cap < clen) return 0;
    const uint32_t peer = ReadLE32(wire + 1);
    const uint64_t ctr = ReadLE64(wire + 5);
    if (ctr == 0) return 0;

    std::lock_guard<std::mutex> lk(impl_->mtx);
    // Janela anti-repetição de 64 pacotes
    if (impl_->rx_any[dir] && ctr <= impl_->rx_max[dir]) {
        const uint64_t diff = impl_->rx_max[dir] - ctr;
        if (diff >= 64) return 0;
        if ((impl_->rx_mask[dir] >> diff) & 1u) return 0;
    }
    uint8_t iv[12];
    MakeUdpNonce(dir, ctr, iv);
    int r = mbedtls_gcm_auth_decrypt(&impl_->gcm, clen, iv, sizeof(iv), wire, kUdpEnvelopeHeaderBytes,
                                     wire + n - kUdpEnvelopeTagBytes, kUdpEnvelopeTagBytes,
                                     wire + kUdpEnvelopeHeaderBytes, out);
    if (r != 0) return 0;
    if (!impl_->rx_any[dir] || ctr > impl_->rx_max[dir]) {
        const uint64_t shift = impl_->rx_any[dir] ? ctr - impl_->rx_max[dir] : 64;
        impl_->rx_mask[dir] = (shift >= 64) ? 0 : (impl_->rx_mask[dir] << shift);
        impl_->rx_mask[dir] |= 1u;
        impl_->rx_max[dir] = ctr;
        impl_->rx_any[dir] = true;
    } else {
        impl_->rx_mask[dir] |= (uint64_t{1} << (impl_->rx_max[dir] - ctr));
    }
    if (out_peer_id) *out_peer_id = peer;
    return clen;
}

bool UdpCipher::IsEnvelope(const uint8_t* wire, size_t n) {
    return wire && n > kUdpEnvelopeOverhead && wire[0] == kUdpSecureEnvelopeType;
}

bool UdpCipher::PeekPeerId(const uint8_t* wire, size_t n, uint32_t& out_peer_id) {
    if (!IsEnvelope(wire, n)) return false;
    out_peer_id = ReadLE32(wire + 1);
    return true;
}

// ===========================================================================
// Identidade TLS do servidor
// ===========================================================================

class TlsServerIdentity {
public:
    TlsServerIdentity() {
        mbedtls_x509_crt_init(&crt);
        mbedtls_pk_init(&key);
        mbedtls_ssl_config_init(&conf);
    }
    ~TlsServerIdentity() {
        mbedtls_ssl_config_free(&conf);
        mbedtls_pk_free(&key);
        mbedtls_x509_crt_free(&crt);
    }
    mbedtls_x509_crt crt;
    mbedtls_pk_context key;
    mbedtls_ssl_config conf;
    std::string pin;
};

static bool GenerateIdentityPem(std::string& key_pem, std::string& crt_pem, std::string& err) {
    mbedtls_pk_context key;
    mbedtls_pk_init(&key);
    mbedtls_x509write_cert w;
    mbedtls_x509write_crt_init(&w);
    bool ok = false;
    do {
        int r = mbedtls_pk_setup(&key, mbedtls_pk_info_from_type(MBEDTLS_PK_ECKEY));
        if (r != 0) { err = "pk_setup: " + MbedErr(r); break; }
        r = mbedtls_ecp_gen_key(MBEDTLS_ECP_DP_SECP256R1, mbedtls_pk_ec(key), RngCallback, nullptr);
        if (r != 0) { err = "ecp_gen_key: " + MbedErr(r); break; }

        std::vector<unsigned char> buf(4096, 0);
        r = mbedtls_pk_write_key_pem(&key, buf.data(), buf.size());
        if (r != 0) { err = "write_key_pem: " + MbedErr(r); break; }
        key_pem.assign(reinterpret_cast<const char*>(buf.data()));

        mbedtls_x509write_crt_set_version(&w, MBEDTLS_X509_CRT_VERSION_3);
        mbedtls_x509write_crt_set_md_alg(&w, MBEDTLS_MD_SHA256);
        mbedtls_x509write_crt_set_subject_key(&w, &key);
        mbedtls_x509write_crt_set_issuer_key(&w, &key);
        r = mbedtls_x509write_crt_set_subject_name(&w, "CN=GABCORD Server,O=GABCORD");
        if (r == 0) r = mbedtls_x509write_crt_set_issuer_name(&w, "CN=GABCORD Server,O=GABCORD");
        unsigned char serial[16];
        if (r == 0 && !SecureRandomBytes(serial, sizeof(serial))) r = -1;
        serial[0] = static_cast<unsigned char>((serial[0] & 0x7F) | 0x01);
        if (r == 0) r = mbedtls_x509write_crt_set_serial_raw(&w, serial, sizeof(serial));
        if (r == 0) r = mbedtls_x509write_crt_set_validity(&w, "20260101000000", "20491231235959");
        if (r == 0) r = mbedtls_x509write_crt_set_basic_constraints(&w, 0, -1);
        if (r != 0) { err = "x509write: " + MbedErr(r); break; }

        std::fill(buf.begin(), buf.end(), 0);
        r = mbedtls_x509write_crt_pem(&w, buf.data(), buf.size(), RngCallback, nullptr);
        if (r != 0) { err = "write_crt_pem: " + MbedErr(r); break; }
        crt_pem.assign(reinterpret_cast<const char*>(buf.data()));
        std::fill(buf.begin(), buf.end(), 0);
        ok = true;
    } while (false);
    mbedtls_x509write_crt_free(&w);
    mbedtls_pk_free(&key);
    return ok;
}

std::shared_ptr<TlsServerIdentity> LoadOrCreateTlsIdentity(const std::string& dir_utf8, std::string& out_error) {
    InitRngOnce();
    std::error_code ec;
    const std::filesystem::path dir = PathFromUtf8(dir_utf8.empty() ? std::string(".") : dir_utf8);
    std::filesystem::create_directories(dir, ec);
    const std::filesystem::path key_p = dir / "gabcord_tls_key.pem";
    const std::filesystem::path crt_p = dir / "gabcord_tls_cert.pem";

    std::string key_pem, crt_pem;
    if (!ReadWholeFile(key_p, key_pem) || !ReadWholeFile(crt_p, crt_pem)) {
        if (!GenerateIdentityPem(key_pem, crt_pem, out_error)) return nullptr;
        if (!WriteWholeFile(key_p, key_pem, true) || !WriteWholeFile(crt_p, crt_pem, false)) {
            out_error = "não foi possível gravar a identidade TLS em " + dir_utf8;
            return nullptr;
        }
    }

    auto id = std::make_shared<TlsServerIdentity>();
    int r = mbedtls_x509_crt_parse(&id->crt, reinterpret_cast<const unsigned char*>(crt_pem.c_str()), crt_pem.size() + 1);
    if (r != 0) { out_error = "certificado TLS inválido: " + MbedErr(r); return nullptr; }
    r = mbedtls_pk_parse_key(&id->key, reinterpret_cast<const unsigned char*>(key_pem.c_str()), key_pem.size() + 1,
                             nullptr, 0, RngCallback, nullptr);
    std::fill(key_pem.begin(), key_pem.end(), '\0');
    if (r != 0) { out_error = "chave TLS inválida: " + MbedErr(r); return nullptr; }
    r = mbedtls_pk_check_pair(&id->crt.pk, &id->key, RngCallback, nullptr);
    if (r != 0) { out_error = "chave TLS não corresponde ao certificado: " + MbedErr(r); return nullptr; }

    r = mbedtls_ssl_config_defaults(&id->conf, MBEDTLS_SSL_IS_SERVER, MBEDTLS_SSL_TRANSPORT_STREAM,
                                    MBEDTLS_SSL_PRESET_DEFAULT);
    if (r != 0) { out_error = "ssl_config_defaults: " + MbedErr(r); return nullptr; }
    ApplyCommonTlsConfig(&id->conf);
    r = mbedtls_ssl_conf_own_cert(&id->conf, &id->crt, &id->key);
    if (r != 0) { out_error = "ssl_conf_own_cert: " + MbedErr(r); return nullptr; }

    id->pin = PinFromPk(&id->crt.pk);
    if (id->pin.empty()) { out_error = "falha ao calcular o pin TLS"; return nullptr; }
    return id;
}

std::string TlsIdentityPin(const TlsServerIdentity& id) {
    return id.pin;
}

// ===========================================================================
// TlsSession
// ===========================================================================

struct TlsSession::Impl {
    std::mutex mtx;
    SOCKET sock = INVALID_SOCKET;
    mbedtls_ssl_context ssl;
    mbedtls_ssl_config client_conf;
    bool has_client_conf = false;
    std::shared_ptr<TlsServerIdentity> identity;
};

static int BioSend(void* ctx, const unsigned char* buf, size_t len) {
    auto* impl = static_cast<TlsSession::Impl*>(ctx);
    if (impl->sock == INVALID_SOCKET) return MBEDTLS_ERR_NET_INVALID_CONTEXT;
    const int chunk = static_cast<int>(std::min<size_t>(len, 65536));
    int n = static_cast<int>(send(impl->sock, reinterpret_cast<const char*>(buf), chunk, kTlsSendFlags));
    if (n > 0) return n;
    return MBEDTLS_ERR_NET_SEND_FAILED;
}

// Leitura não bloqueante: quem chama espera o socket ficar legível FORA da trava da sessão
static int BioRecv(void* ctx, unsigned char* buf, size_t len) {
    auto* impl = static_cast<TlsSession::Impl*>(ctx);
    if (impl->sock == INVALID_SOCKET) return MBEDTLS_ERR_NET_INVALID_CONTEXT;
    if (!SockWaitReadable(impl->sock, 0)) return MBEDTLS_ERR_SSL_WANT_READ;
    const int chunk = static_cast<int>(std::min<size_t>(len, 65536));
    int n = static_cast<int>(recv(impl->sock, reinterpret_cast<char*>(buf), chunk, 0));
    if (n > 0) return n;
    if (n == 0) return MBEDTLS_ERR_NET_CONN_RESET;
    return MBEDTLS_ERR_NET_RECV_FAILED;
}

TlsSession::TlsSession() : impl_(std::make_unique<Impl>()) {
    mbedtls_ssl_init(&impl_->ssl);
    mbedtls_ssl_config_init(&impl_->client_conf);
}

TlsSession::~TlsSession() {
    mbedtls_ssl_free(&impl_->ssl);
    mbedtls_ssl_config_free(&impl_->client_conf);
}

static bool RunHandshake(TlsSession::Impl* impl, int timeout_ms, std::string& err) {
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(std::max(500, timeout_ms));
    for (;;) {
        int r;
        {
            std::lock_guard<std::mutex> lk(impl->mtx);
            r = mbedtls_ssl_handshake(&impl->ssl);
        }
        if (r == 0) return true;
        if (r != MBEDTLS_ERR_SSL_WANT_READ && r != MBEDTLS_ERR_SSL_WANT_WRITE) {
            err = "handshake TLS: " + MbedErr(r);
            return false;
        }
        if (std::chrono::steady_clock::now() >= deadline) {
            err = "handshake TLS: tempo esgotado";
            return false;
        }
        if (r == MBEDTLS_ERR_SSL_WANT_READ) SockWaitReadable(impl->sock, 50);
        else std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
}

std::unique_ptr<TlsSession> TlsSession::Client(uintptr_t sock, const std::string& pin_hex, int timeout_ms, std::string& err) {
    InitRngOnce();
    std::unique_ptr<TlsSession> s(new TlsSession());
    Impl* impl = s->impl_.get();
    impl->sock = static_cast<SOCKET>(sock);
    int r = mbedtls_ssl_config_defaults(&impl->client_conf, MBEDTLS_SSL_IS_CLIENT, MBEDTLS_SSL_TRANSPORT_STREAM,
                                        MBEDTLS_SSL_PRESET_DEFAULT);
    if (r != 0) { err = "ssl_config_defaults: " + MbedErr(r); return nullptr; }
    ApplyCommonTlsConfig(&impl->client_conf);
    impl->has_client_conf = true;
    r = mbedtls_ssl_setup(&impl->ssl, &impl->client_conf);
    if (r != 0) { err = "ssl_setup: " + MbedErr(r); return nullptr; }
    mbedtls_ssl_set_hostname(&impl->ssl, "gabcord");
    mbedtls_ssl_set_bio(&impl->ssl, impl, BioSend, BioRecv, nullptr);
    if (!RunHandshake(impl, timeout_ms, err)) return nullptr;

    if (!pin_hex.empty()) {
        const std::string got = s->PeerPin();
        bool same = got.size() == pin_hex.size();
        unsigned diff = 0;
        for (size_t i = 0; same && i < got.size(); ++i) {
            diff |= static_cast<unsigned>(static_cast<unsigned char>(got[i]) ^ static_cast<unsigned char>(pin_hex[i]));
        }
        if (!same || diff != 0) {
            err = "a chave do servidor não confere (possível interceptação)";
            return nullptr;
        }
    }
    return s;
}

std::unique_ptr<TlsSession> TlsSession::Server(uintptr_t sock, const std::shared_ptr<TlsServerIdentity>& id,
                                               int timeout_ms, std::string& err) {
    if (!id) { err = "servidor sem identidade TLS"; return nullptr; }
    std::unique_ptr<TlsSession> s(new TlsSession());
    Impl* impl = s->impl_.get();
    impl->sock = static_cast<SOCKET>(sock);
    impl->identity = id;
    int r = mbedtls_ssl_setup(&impl->ssl, &id->conf);
    if (r != 0) { err = "ssl_setup: " + MbedErr(r); return nullptr; }
    mbedtls_ssl_set_bio(&impl->ssl, impl, BioSend, BioRecv, nullptr);
    if (!RunHandshake(impl, timeout_ms, err)) return nullptr;
    return s;
}

int TlsSession::Read(void* buf, size_t max_len) {
    if (!buf || max_len == 0) return -1;
    std::lock_guard<std::mutex> lk(impl_->mtx);
    if (impl_->sock == INVALID_SOCKET) return -1;
    int r = mbedtls_ssl_read(&impl_->ssl, static_cast<unsigned char*>(buf), std::min<size_t>(max_len, 16384));
    if (r > 0) return r;
    if (r == MBEDTLS_ERR_SSL_WANT_READ || r == MBEDTLS_ERR_SSL_WANT_WRITE) return 0;
    return -1;
}

bool TlsSession::Write(const void* data, size_t len) {
    if (len == 0) return true;
    if (!data) return false;
    std::lock_guard<std::mutex> lk(impl_->mtx);
    const auto* p = static_cast<const unsigned char*>(data);
    size_t off = 0;
    int stalls = 0;
    // Prazo total: um cliente que aceita poucos bytes de cada vez não segura a trava da sessão para sempre
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
    while (off < len) {
        if (impl_->sock == INVALID_SOCKET) return false;
        int r = mbedtls_ssl_write(&impl_->ssl, p + off, len - off);
        if (r > 0) {
            off += static_cast<size_t>(r);
            stalls = 0;
            // Só depois de tentar: se foi este PC que ficou parado, o socket está livre e o envio passa
            if (off < len && std::chrono::steady_clock::now() >= deadline) return false;
            continue;
        }
        if ((r == MBEDTLS_ERR_SSL_WANT_WRITE || r == MBEDTLS_ERR_SSL_WANT_READ) && ++stalls < 3000 &&
            std::chrono::steady_clock::now() < deadline) {
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
            continue;
        }
        return false;
    }
    return true;
}

bool TlsSession::HasBuffered() {
    std::lock_guard<std::mutex> lk(impl_->mtx);
    return mbedtls_ssl_get_bytes_avail(&impl_->ssl) > 0;
}

void TlsSession::Detach() {
    std::lock_guard<std::mutex> lk(impl_->mtx);
    impl_->sock = INVALID_SOCKET;
}

std::string TlsSession::PeerPin() {
    std::lock_guard<std::mutex> lk(impl_->mtx);
    const mbedtls_x509_crt* pc = mbedtls_ssl_get_peer_cert(&impl_->ssl);
    if (!pc) return {};
    return PinFromPk(&pc->pk);
}

} // namespace velox
