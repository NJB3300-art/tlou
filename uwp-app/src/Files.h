// Files outside the package (the game on a USB drive, E:\TLOU): the *FromApp calls, which the
// broadFileSystemAccess capability opens to the app; plain C++ streams only reach its own folders.
#pragma once
#include "pch.h"

namespace tlou::files {

bool Exists(const std::filesystem::path& path);
bool IsFile(const std::filesystem::path& path);
bool IsFolder(const std::filesystem::path& path);
std::optional<std::string> Read(const std::filesystem::path& file);
// The entries of a folder: (name, is a folder).
std::vector<std::pair<std::wstring, bool>> List(const std::filesystem::path& folder);
// Size and last write time, for "has this file changed" (0 when it is missing).
uint64_t Stamp(const std::filesystem::path& file);

} // namespace tlou::files
