#pragma once

// Atualização automática do GABCORD.exe:
//  1. baixa o novo GABCORD.exe da release oficial do GitHub (só HTTPS e só desse endereço);
//  2. confere o SHA-256 recebido do servidor oficial pelo canal TLS com pin (arquivo adulterado é descartado);
//  3. troca o exe em uso (renomeia o atual para .old), abre a versão nova e fecha a antiga.

#include "common/auth_crypto.hpp"

#include <atomic>
#include <mutex>
#include <string>

namespace velox {

// Cancela um download em andamento de outra thread (ex.: o app fechando no meio do download).
// Fecha a requisição HTTP na hora, então a thread do download não fica presa no tempo limite da rede.
class UpdateDownloadCancel {
public:
    void Cancel();
    bool Cancelled() const { return cancelled_.load(std::memory_order_acquire); }
    void Reset() { cancelled_.store(false, std::memory_order_release); }
    // Uso interno do download
    bool Attach(void* request_handle);  // false se já cancelado
    bool Detach();                      // true se a requisição ainda é nossa (não foi fechada pelo Cancel)
private:
    std::mutex mtx_;
    void* req_ = nullptr;
    std::atomic<bool> cancelled_{false};
};

// Baixa 'url' para 'dest_path_utf8' conferindo o SHA-256. progress_pct vai de 0 a 100.
// Se o arquivo já está lá com o SHA-256 certo (ex.: "Tentar de novo" depois de falha ao instalar), não baixa de novo.
bool DownloadVerifiedUpdate(const std::string& url, const std::string& expected_sha256,
                            const std::string& dest_path_utf8, std::atomic<int>& progress_pct,
                            std::string& err, UpdateDownloadCancel* cancel = nullptr);

// O arquivo que está sendo baixado: fica como "destino.part" e só ganha o nome final depois de conferido (SHA-256) e
// garantido no disco. Sem a garantia, queda de energia logo depois de atualizar deixava um GABCORD.exe do tamanho
// certo e cheio de zeros, que não abre nunca mais. Sem Commit, o .part é apagado.
class UpdateFile {
public:
    UpdateFile() = default;
    ~UpdateFile() { Discard(); }
    UpdateFile(const UpdateFile&) = delete;
    UpdateFile& operator=(const UpdateFile&) = delete;

    bool Open(const std::string& dest_utf8, std::string& err);
    bool Write(const void* data, size_t len, std::string& err);
    bool Commit(const std::string& expected_sha256, std::string& err);

private:
    void Discard();
    void* file_ = nullptr;
    std::wstring dest_, part_;
    StreamingSha256 sha_;
};

// SHA-256 (hex minúsculo) de um arquivo do disco. false se não abriu.
bool Sha256OfFile(const std::wstring& path, std::string& out_hex);

// Coloca o exe baixado no lugar do atual e abre a versão nova (que espera esta fechar).
// Se a pasta do GABCORD não deixa gravar (ex.: Arquivos de Programas), pede ao Windows para fazer a troca
// como administrador (aparece o aviso do UAC); o app novo continua abrindo como usuário normal.
// Depois de retornar true, o app deve encerrar.
bool InstallUpdateAndRelaunch(const std::string& new_exe_utf8, std::string& err);

// Na abertura: se veio de uma atualização, espera o processo antigo fechar e apaga o GABCORD.exe.old
void FinishPendingUpdateOnStartup();

} // namespace velox
