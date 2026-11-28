#include "pch.h"
#include "Files.h"

#include <fileapifromapp.h>

namespace fs = std::filesystem;

namespace tlou::files {

namespace {

bool Attributes(const fs::path& path, WIN32_FILE_ATTRIBUTE_DATA& data) {
    if (GetFileAttributesExFromAppW(path.c_str(), GetFileExInfoStandard, &data)) return true;
    return GetFileAttributesExW(path.c_str(), GetFileExInfoStandard, &data) != 0;
}

} // namespace

bool Exists(const fs::path& path) {
    WIN32_FILE_ATTRIBUTE_DATA data{};
    return Attributes(path, data);
}

bool IsFile(const fs::path& path) {
    WIN32_FILE_ATTRIBUTE_DATA data{};
    return Attributes(path, data) && !(data.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY);
}

bool IsFolder(const fs::path& path) {
    WIN32_FILE_ATTRIBUTE_DATA data{};
    return Attributes(path, data) && (data.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY);
}

uint64_t Stamp(const fs::path& file) {
    WIN32_FILE_ATTRIBUTE_DATA data{};
    if (!Attributes(file, data)) return 0;
    const uint64_t size = uint64_t(data.nFileSizeHigh) << 32 | data.nFileSizeLow;
    const uint64_t time = uint64_t(data.ftLastWriteTime.dwHighDateTime) << 32 | data.ftLastWriteTime.dwLowDateTime;
    return size * 0x9E3779B97F4A7C15ull ^ time;
}

std::optional<std::string> Read(const fs::path& file) {
    HANDLE h = CreateFileFromAppW(file.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING,
                                  FILE_FLAG_SEQUENTIAL_SCAN, nullptr);
    if (h == INVALID_HANDLE_VALUE) {
        CREATEFILE2_EXTENDED_PARAMETERS p{sizeof p};
        p.dwFileFlags = FILE_FLAG_SEQUENTIAL_SCAN;
        h = CreateFile2(file.c_str(), GENERIC_READ, FILE_SHARE_READ, OPEN_EXISTING, &p);
    }
    if (h == INVALID_HANDLE_VALUE) return std::nullopt;
    LARGE_INTEGER size{};
    std::optional<std::string> out;
    if (GetFileSizeEx(h, &size) && size.QuadPart < (1ll << 31)) {
        std::string data(size_t(size.QuadPart), '\0');
        size_t done = 0;
        while (done < data.size()) {
            DWORD got = 0;
            const DWORD want = DWORD(std::min<size_t>(data.size() - done, 64u << 20));
            if (!ReadFile(h, data.data() + done, want, &got, nullptr) || got == 0) break;
            done += got;
        }
        if (done == data.size()) out = std::move(data);
    }
    CloseHandle(h);
    return out;
}

std::vector<std::pair<std::wstring, bool>> List(const fs::path& folder) {
    std::vector<std::pair<std::wstring, bool>> out;
    WIN32_FIND_DATAW data{};
    const std::wstring pattern = (folder / L"*").wstring();
    HANDLE h = FindFirstFileExFromAppW(pattern.c_str(), FindExInfoBasic, &data, FindExSearchNameMatch, nullptr, 0);
    if (h == INVALID_HANDLE_VALUE)
        h = FindFirstFileExW(pattern.c_str(), FindExInfoBasic, &data, FindExSearchNameMatch, nullptr, 0);
    if (h == INVALID_HANDLE_VALUE) return out;
    do {
        const std::wstring name = data.cFileName;
        if (name == L"." || name == L"..") continue;
        out.emplace_back(name, (data.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0);
    } while (FindNextFileW(h, &data));
    FindClose(h);
    return out;
}

} // namespace tlou::files
