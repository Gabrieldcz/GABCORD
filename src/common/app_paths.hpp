#pragma once

#include <filesystem>
#include <string>

namespace velox {

// Converts UTF-8 string to std::filesystem::path safely on Windows (handles accented user profiles).
std::filesystem::path PathFromUtf8(const std::string& utf8);

// Returns %LOCALAPPDATA%\GABCORD (created automatically if missing), e.g.:
// C:\Users\<User>\AppData\Local\GABCORD
std::string GetAppDataDirUtf8();

// Returns full UTF-8 path inside %LOCALAPPDATA%\GABCORD\ (creating subdirectories if needed)
std::string GetClientConfigPath();   // %LOCALAPPDATA%\GABCORD\client.json
std::string GetAuthConfigPath();     // %LOCALAPPDATA%\GABCORD\auth_config.json
std::string GetServerStatePath();    // %LOCALAPPDATA%\GABCORD\server_state.json
std::string GetAccountsPath();       // %LOCALAPPDATA%\GABCORD\accounts.json
std::string GetAvatarCachePath();    // %LOCALAPPDATA%\GABCORD\media\avatar.dat
std::string GetBannerCachePath();    // %LOCALAPPDATA%\GABCORD\media\banner.dat
std::string GetServerFilesDirUtf8(); // %LOCALAPPDATA%\GABCORD\server_files
std::string GetDownloadsDirUtf8();   // %LOCALAPPDATA%\GABCORD\downloads
std::string GetAppLogPath();         // %LOCALAPPDATA%\GABCORD\gabcord.log

// Thread-safe rolling diagnostic logger inside %LOCALAPPDATA%\GABCORD\gabcord.log (max ~256 KiB)
void AppendAppLog(const std::string& line);

// Safe attachment filename sanitizer (strips traversal, path separators, control chars)
std::string SanitizeAttachmentFilename(const std::string& raw);
// Human-readable byte formatter ("842 B", "14.2 KB", "128.4 MB", "12.40 GB")
std::string FormatHumanBytes(uint64_t bytes);

// Atomic UTF-8 file write helper (MoveFileExW MOVEFILE_REPLACE_EXISTING, leaves zero .tmp files)
bool WriteFileAtomicUtf8(const std::string& utf8_path, const std::string& data);
bool WriteFileAtomicUtf8(const std::string& utf8_path, const void* data, size_t len);
bool DeleteFileUtf8(const std::string& utf8_path);

} // namespace velox
