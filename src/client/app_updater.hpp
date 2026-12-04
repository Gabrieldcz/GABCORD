#pragma once

// Atualização automática do GABCORD.exe:
//  1. baixa o novo GABCORD.exe da release oficial do GitHub (só HTTPS e só desse endereço);
//  2. confere o SHA-256 recebido do servidor oficial pelo canal TLS com pin (arquivo adulterado é descartado);
//  3. troca o exe em uso (renomeia o atual para .old), abre a versão nova e fecha a antiga.

#include <atomic>
#include <string>

namespace velox {

// Baixa 'url' para 'dest_path_utf8' conferindo o SHA-256. progress_pct vai de 0 a 100.
bool DownloadVerifiedUpdate(const std::string& url, const std::string& expected_sha256,
                            const std::string& dest_path_utf8, std::atomic<int>& progress_pct,
                            std::string& err);

// Coloca o exe baixado no lugar do atual e abre a versão nova (que espera esta fechar).
// Depois de retornar true, o app deve encerrar.
bool InstallUpdateAndRelaunch(const std::string& new_exe_utf8, std::string& err);

// Na abertura: se veio de uma atualização, espera o processo antigo fechar e apaga o GABCORD.exe.old
void FinishPendingUpdateOnStartup();

} // namespace velox
