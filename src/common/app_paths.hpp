#pragma once

#include <chrono>
#include <filesystem>
#include <string>

namespace velox {

// Converte string UTF-8 em std::filesystem::path com segurança no Windows (lida com perfis de usuário com acento).
std::filesystem::path PathFromUtf8(const std::string& utf8);

// Retorna %LOCALAPPDATA%\GABCORD (criado automaticamente se não existir), ex.:
// C:\Users\<User>\AppData\Local\GABCORD
std::string GetAppDataDirUtf8();
// Troca a pasta de dados do app inteiro (configuração, mídia, log) por outra. Só as ferramentas de teste usam,
// antes de qualquer outra chamada, para nunca ler nem gravar a configuração de quem está usando o PC.
void SetAppDataDirForTests(const std::string& utf8_dir);
// A pasta de dados de verdade de quem usa o PC (%LOCALAPPDATA%\GABCORD), sem criar nem guardar. Só para comparar
std::string RealAppDataDirUtf8NoCreate();
// Modo de teste (common/external_launch.hpp): true = o caminho fica na pasta de dados de verdade e não pode ser lido
// nem gravado (a tentativa é contada). Fora do modo de teste, sempre false
bool RefuseRealUserDataInTestMode(const std::string& utf8_path);

// Retorna o caminho UTF-8 completo dentro de %LOCALAPPDATA%\GABCORD\ (criando subdiretórios se precisar)
std::string GetClientConfigPath();   // %LOCALAPPDATA%\GABCORD\client.json
std::string GetAuthConfigPath();     // %LOCALAPPDATA%\GABCORD\auth_config.json
std::string GetServerStatePath();    // %LOCALAPPDATA%\GABCORD\server_state.json
std::string GetAccountsPath();       // %LOCALAPPDATA%\GABCORD\accounts.json
std::string GetAvatarCachePath();    // %LOCALAPPDATA%\GABCORD\media\avatar.dat
std::string GetBannerCachePath();    // %LOCALAPPDATA%\GABCORD\media\banner.dat
std::string GetAccountMediaDirUtf8(); // %LOCALAPPDATA%\GABCORD\media\contas (fotos das contas fora de uso)
std::string GetServerFilesDirUtf8(); // %LOCALAPPDATA%\GABCORD\server_files
std::string GetDownloadsDirUtf8();   // %LOCALAPPDATA%\GABCORD\downloads
// %LOCALAPPDATA%\GABCORD\colados: prints, textos e áudios gravados aqui só para serem enviados. O que tem mais de 7 dias
// é apagado na primeira vez que a pasta é usada (antes cada print colado ficava para sempre em downloads)
std::string GetPastedDirUtf8();
// Caminho de um arquivo que ainda não existe em utf8_dir: <stem><ext>, ou <stem>_2<ext>, <stem>_3<ext>... (dois textos
// colados no mesmo segundo ganhavam o mesmo nome, e o segundo trocava o conteúdo do primeiro que ainda ia ser enviado)
std::string NewFileInDirUtf8(const std::string& utf8_dir, const std::string& stem, const std::string& ext);
// Apaga os arquivos (não as subpastas) que não mudam há mais de max_age. Devolve quantos saíram
size_t RemoveOldFiles(const std::string& utf8_dir, std::chrono::hours max_age);
std::string GetAppLogPath();         // %LOCALAPPDATA%\GABCORD\gabcord.log

// Logger de diagnóstico rotativo e thread-safe em %LOCALAPPDATA%\GABCORD\gabcord.log (máx. ~256 KiB)
void AppendAppLog(const std::string& line);

// Sanitizador seguro de nome de arquivo de anexo (remove travessia de diretório, separadores de caminho e caracteres de controle)
std::string SanitizeAttachmentFilename(const std::string& raw);
// Arquivo que executa alguma coisa ao ser aberto (.exe, .bat, .lnk, .js...): o app pergunta antes de abrir
bool IsProgramFilename(const std::string& filename);
// Marca o arquivo como vindo da internet, como os navegadores fazem: o Windows (SmartScreen, Word) avisa antes de
// abrir o que for perigoso. Em pendrive FAT não dá para marcar, e tudo bem
void MarkFileFromInternet(const std::string& utf8_path);
// Corta o texto em no máximo max_bytes sem partir um caractere UTF-8 no meio
// (o que sobrar de um caractere incompleto no fim também sai)
std::string TruncateUtf8(const std::string& s, size_t max_bytes);
// Formatador de bytes legível ("842 B", "14.2 KB", "128.4 MB", "12.40 GB")
std::string FormatHumanBytes(uint64_t bytes);

// Helper de gravação atômica de arquivo UTF-8 (MoveFileExW MOVEFILE_REPLACE_EXISTING, não deixa nenhum arquivo .tmp)
bool WriteFileAtomicUtf8(const std::string& utf8_path, const std::string& data);
// durable = no Windows, espera o disco confirmar antes de trocar o arquivo (lento: use fora da thread da interface)
bool WriteFileAtomicUtf8(const std::string& utf8_path, const void* data, size_t len, bool durable = false);
bool DeleteFileUtf8(const std::string& utf8_path);

} // namespace velox
