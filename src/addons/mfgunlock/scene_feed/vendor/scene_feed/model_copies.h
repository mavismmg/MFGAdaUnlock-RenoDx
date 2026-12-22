#pragma once
// olddriver.1: copies of the models NVIDIA's driver downloaded, under the names NGX looks for. An older NGX core does not
// look at the downloads until it finds a model of the process's own (driver_cache_policy.h, kModelFromCacheDriver), and a
// game without DLSS has none. Each model has a folder of its own, so a game with one of the two in RTXMFG-Streamline is
// never given a copy of that one. The folders are the user's, one set for every game (82 MB), outside the games: a scan of
// a game's files never meets them. NGX checks NVIDIA's signature on a model before it loads it, on these as on any other.
#include <Windows.h>
#include <filesystem>
#include <string>
#include <system_error>

namespace scene_feed::model_copies
{
enum class Copy { eCurrent, eMade, eOlder, eFailed };   // eOlder: not replaced (`error`), but the one there will do

inline bool Stamp(const std::wstring& path, WIN32_FILE_ATTRIBUTE_DATA& data) noexcept
{
    return GetFileAttributesExW(path.c_str(), GetFileExInfoStandard, &data)
        && !(data.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY);
}

// A copy keeps its source's size and time of last change.
inline bool SameStamp(const std::wstring& a, const std::wstring& b) noexcept
{
    WIN32_FILE_ATTRIBUTE_DATA x{}, y{};
    return Stamp(a, x) && Stamp(b, y) && x.nFileSizeLow == y.nFileSizeLow && x.nFileSizeHigh == y.nFileSizeHigh
        && !CompareFileTime(&x.ftLastWriteTime, &y.ftLastWriteTime);
}

// %LOCALAPPDATA%\RTXMFG\NGX-models, or "" without the variable.
inline std::wstring Root()
{
    wchar_t local[1024]{};
    const DWORD length = GetEnvironmentVariableW(L"LOCALAPPDATA", local, DWORD(sizeof(local) / sizeof(local[0])));
    if (!length || length >= sizeof(local) / sizeof(local[0])) return {};
    return std::wstring(local, length) + L"\\RTXMFG\\NGX-models";
}

// `source` as <folder>\<name>, copied only when what is there differs. Written beside the target first, so a copy cut
// short is never taken for the model. A copy another game has loaded cannot be replaced; NGX takes a newer download over
// it anyway.
inline Copy Keep(const std::wstring& source, const std::wstring& folder, const wchar_t* name, DWORD& error)
{
    error = ERROR_SUCCESS;
    const std::wstring target = folder + L"\\" + name;
    if (SameStamp(source, target)) return Copy::eCurrent;
    std::error_code ignored;
    std::filesystem::create_directories(folder, ignored);
    const std::wstring part = target + L".tmp";
    if (CopyFileW(source.c_str(), part.c_str(), FALSE)) {
        SetFileAttributesW(part.c_str(), FILE_ATTRIBUTE_NORMAL);   // a read-only copy could not be replaced later
        if (MoveFileExW(part.c_str(), target.c_str(), MOVEFILE_REPLACE_EXISTING)) return Copy::eMade;
    }
    error = GetLastError();
    DeleteFileW(part.c_str());
    WIN32_FILE_ATTRIBUTE_DATA there{};
    return Stamp(target, there) ? Copy::eOlder : Copy::eFailed;
}
}
