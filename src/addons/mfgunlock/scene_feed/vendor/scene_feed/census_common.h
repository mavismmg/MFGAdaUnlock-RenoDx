#pragma once
// SceneFeed Step 0: what the D3D11 and D3D12 census observers share: the switch, the anti-cheat check and one output
// folder per process, written by one worker so a game thread never waits on the file system.
#include "scene_feed/census_policy.h"
#include <Windows.h>
#include <dxgi.h>
#include <algorithm>
#include <atomic>
#include <condition_variable>
#include <cstdarg>
#include <cstdint>
#include <cstdio>
#include <deque>
#include <filesystem>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <utility>
#include <vector>
#if !defined(MFG_SCENEFEED_TESTING)
#include "single_module.h"
#include "ui_host.h"
#endif

namespace scene_feed::census
{
#if defined(MFG_SCENEFEED_TESTING)
inline std::atomic<bool> gForcedEnabled{false};
inline std::wstring gForcedRoot;
#endif

inline void Log(const wchar_t* text) noexcept
{
#if defined(MFG_SCENEFEED_TESTING)
    fwprintf(stderr, L"%ls\n", text);
#else
    single_module::Log(text);
#endif
}

inline std::string Narrow(const std::wstring& text)
{
    if (text.empty()) return {};
    const int count = WideCharToMultiByte(CP_UTF8, 0, text.c_str(), int(text.size()), nullptr, 0, nullptr, nullptr);
    if (count <= 0) return {};
    std::string out(size_t(count), '\0');
    WideCharToMultiByte(CP_UTF8, 0, text.c_str(), int(text.size()), out.data(), count, nullptr, nullptr);
    return out;
}

inline std::string JsonEscape(const std::string& text)
{
    std::string out;
    out.reserve(text.size() + 8);
    for (const char c : text)
    {
        if (c == '"' || c == '\\') { out.push_back('\\'); out.push_back(c); }
        else if (static_cast<unsigned char>(c) < 0x20)
        {
            char code[8]{};
            snprintf(code, sizeof(code), "\\u%04x", unsigned(static_cast<unsigned char>(c)));
            out += code;
        }
        else out.push_back(c);
    }
    return out;
}

inline void Append(std::string& out, const char* format, ...)
{
    char line[512];
    va_list arguments;
    va_start(arguments, format);
    const int count = vsnprintf(line, sizeof(line), format, arguments);
    va_end(arguments);
    if (count > 0) out.append(line, std::min<size_t>(size_t(count), sizeof(line) - 1));
}

inline double Seconds() noexcept
{
    static const double period = [] { LARGE_INTEGER value{}; QueryPerformanceFrequency(&value); return 1.0 / double(value.QuadPart); }();
    LARGE_INTEGER now{};
    QueryPerformanceCounter(&now);
    return double(now.QuadPart) * period;
}

class Writer
{
public:
    void Start(std::wstring folder)
    {
        folder_ = std::move(folder);
        std::thread([this] { Run(); }).detach();
    }
    void Line(std::string text) { Push(Item{{}, std::move(text), {}, true}); }
    void File(std::wstring name, std::vector<uint8_t> bytes) { Push(Item{std::move(name), {}, std::move(bytes), false}); }
    void Drain()
    {
        std::unique_lock lock(mutex_);
        idle_.wait(lock, [this] { return items_.empty() && !busy_; });
    }
    const std::wstring& Folder() const noexcept { return folder_; }
    uint64_t Dropped() const noexcept { return dropped_.load(std::memory_order_relaxed); }

private:
    struct Item { std::wstring name; std::string text; std::vector<uint8_t> bytes; bool line = false; };
    // A slow disk loses dumps rather than memory.
    static constexpr size_t kMaxQueuedBytes = 512u * 1024u * 1024u;

    void Push(Item item)
    {
        const size_t bytes = item.bytes.size() + item.text.size();
        {
            std::lock_guard lock(mutex_);
            if (queued_ + bytes > kMaxQueuedBytes) { dropped_.fetch_add(1, std::memory_order_relaxed); return; }
            queued_ += bytes;
            items_.push_back(std::move(item));
        }
        ready_.notify_one();
    }
    void Run()
    {
        for (;;)
        {
            Item item;
            {
                std::unique_lock lock(mutex_);
                idle_.notify_all();
                ready_.wait(lock, [this] { return !items_.empty(); });
                item = std::move(items_.front());
                items_.pop_front();
                busy_ = true;
            }
            const size_t bytes = item.bytes.size() + item.text.size();
            Write(item);
            std::lock_guard lock(mutex_);
            queued_ -= bytes;
            busy_ = false;
            if (items_.empty()) idle_.notify_all();
        }
    }
    void Write(const Item& item) noexcept
    {
        const std::wstring path = folder_ + L"\\" + (item.line ? std::wstring(L"census.jsonl") : item.name);
        const HANDLE file = CreateFileW(path.c_str(), item.line ? FILE_APPEND_DATA : GENERIC_WRITE, FILE_SHARE_READ, nullptr,
            item.line ? OPEN_ALWAYS : CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
        if (file == INVALID_HANDLE_VALUE) return;
        DWORD written = 0;
        if (item.line)
        {
            const std::string text = item.text + "\n";
            WriteFile(file, text.data(), DWORD(text.size()), &written, nullptr);
        }
        else if (!item.bytes.empty()) WriteFile(file, item.bytes.data(), DWORD(item.bytes.size()), &written, nullptr);
        CloseHandle(file);
    }

    std::wstring folder_;
    std::mutex mutex_;
    std::condition_variable ready_, idle_;
    std::deque<Item> items_;
    size_t queued_ = 0;
    bool busy_ = false;
    std::atomic<uint64_t> dropped_{0};
};

// env RTXMFG_SCENEFEED_CENSUS=1, or [SceneFeed] Census=1 in RTX40MFG-UI.ini in MFG-Unlocker beside the game. Read once.
inline bool Enabled() noexcept
{
#if defined(MFG_SCENEFEED_TESTING)
    return gForcedEnabled.load();
#else
    static const bool enabled = [] {
        const bool on = [] {
            wchar_t value[8]{};
            if (GetEnvironmentVariableW(L"RTXMFG_SCENEFEED_CENSUS", value, DWORD(std::size(value))) == 1 && value[0] == L'1') return true;
            enum class Setting { eOn, eOff, eInvalid, eMissing };
            try
            {
                const std::wstring path = standalone_ui::SettingsPath("RTX40MFG-UI.ini");
                return standalone_ui::ReadOnOff(L"SceneFeed", L"Census", path.c_str(), Setting::eMissing) == Setting::eOn;
            }
            catch (...) { return false; }
        }();
        // So a run in which no swap chain ever reaches the census says so in its log.
        if (on) Log(L"MFG_SCENEFEED census is on: it starts at the game's first swap chain");
        return on;
    }();
    return enabled;
#endif
}

// Anti-cheat that is actually in this process. Its files alone don't count: Elden Ring keeps them on disk when it is started
// directly, offline, without Easy Anti-Cheat, which is the only way a mod runs in it at all.
inline bool AntiCheatRunning(std::wstring& detail)
{
    for (const wchar_t* name : census_policy::kAntiCheatModules)
        if (GetModuleHandleW(name)) { detail = name; return true; }
    return false;
}

// Anti-cheat files beside a game that isn't running them: recorded in the session line, nothing more.
inline std::wstring AntiCheatFilesOnDisk()
{
    wchar_t executable[32768]{};
    const DWORD length = GetModuleFileNameW(nullptr, executable, DWORD(std::size(executable)));
    if (!length || length >= std::size(executable)) return {};
    std::filesystem::path folder = std::filesystem::path(executable).parent_path();
    for (int level = 0; level < 4 && !folder.empty(); ++level)
    {
        for (const wchar_t* name : census_policy::kAntiCheatPaths)
            if (GetFileAttributesW((folder / name).c_str()) != INVALID_FILE_ATTRIBUTES) return name;
        const std::filesystem::path parent = folder.parent_path();
        if (parent == folder) break;
        folder = parent;
    }
    return {};
}

inline std::wstring OutputRoot()
{
#if defined(MFG_SCENEFEED_TESTING)
    if (gForcedEnabled.load()) return gForcedRoot;
#else
    const std::wstring settings = standalone_ui::SettingsPath("RTX40MFG-UI.ini");
    if (!settings.empty())
    {
        wchar_t configured[1024]{};
        if (GetPrivateProfileStringW(L"SceneFeed", L"CensusDir", L"", configured, DWORD(std::size(configured)), settings.c_str()) && configured[0])
            return configured;
    }
#endif
    wchar_t variable[1024]{};
    if (GetEnvironmentVariableW(L"RTXMFG_SCENEFEED_CENSUS_DIR", variable, DWORD(std::size(variable))) && variable[0]) return variable;
    wchar_t local[1024]{};
    if (GetEnvironmentVariableW(L"LOCALAPPDATA", local, DWORD(std::size(local))) && local[0])
        return std::wstring(local) + L"\\RTXMFG\\SceneFeed-census";
    return L".";
}

// The process's one writer, created on first use. Null with the folder in `failure` when it can't be created.
inline Writer* SharedWriter(std::wstring* failure)
{
    static std::mutex mutex;
    static std::unique_ptr<Writer> writer;
    std::lock_guard lock(mutex);
    if (writer) return writer.get();
    wchar_t executable[32768]{};
    const DWORD length = GetModuleFileNameW(nullptr, executable, DWORD(std::size(executable)));
    const std::wstring stem = std::filesystem::path(std::wstring(executable, length)).stem().wstring();
    SYSTEMTIME time{};
    GetLocalTime(&time);
    wchar_t folderName[320]{};
    swprintf_s(folderName, L"census-%.200ls-%04u%02u%02u-%02u%02u%02u-%lu", stem.c_str(), unsigned(time.wYear), unsigned(time.wMonth), unsigned(time.wDay),
        unsigned(time.wHour), unsigned(time.wMinute), unsigned(time.wSecond), GetCurrentProcessId());
    const std::wstring folder = OutputRoot() + L"\\" + folderName;
    std::error_code error;
    std::filesystem::create_directories(folder, error);
    if (error) { if (failure) *failure = folder; return nullptr; }
    auto created = std::make_unique<Writer>();
    created->Start(folder);
    writer = std::move(created);
    return writer.get();
}

// The session line's fields both APIs share, up to and including "engine_hint", without the closing brace.
inline std::string SessionPrefix(const char* api)
{
    wchar_t executable[32768]{};
    const DWORD length = GetModuleFileNameW(nullptr, executable, DWORD(std::size(executable)));
    const std::filesystem::path path(std::wstring(executable, length));
    const std::wstring leaf = path.filename().wstring(), stem = path.stem().wstring();
    const char* hint = "unknown";
    if (GetModuleHandleW(L"UnityPlayer.dll")) hint = "unity";
    else if (stem.find(L"-Win64-") != std::wstring::npos || stem.find(L"-WinGDK-") != std::wstring::npos) hint = "unreal";
    SYSTEMTIME time{};
    GetLocalTime(&time);
    std::string line;
    line.reserve(1024);
    line += "{\"type\":\"session\",\"version\":1,\"api\":\"";
    line += api;
    line += "\",\"exe\":\"";
    line += JsonEscape(Narrow(leaf));
    line += "\",\"exe_path\":\"";
    line += JsonEscape(Narrow(path.wstring()));
    Append(line, "\",\"pid\":%lu,\"time\":\"%04u-%02u-%02uT%02u:%02u:%02u\",\"build\":\"scenefeed-census-1\",\"engine_hint\":\"%s\",\"anti_cheat_files\":\"",
        GetCurrentProcessId(), unsigned(time.wYear), unsigned(time.wMonth), unsigned(time.wDay), unsigned(time.wHour), unsigned(time.wMinute), unsigned(time.wSecond), hint);
    line += JsonEscape(Narrow(AntiCheatFilesOnDisk()));
    line += '"';
    return line;
}

inline std::string AdapterJson(const DXGI_ADAPTER_DESC& desc)
{
    std::string out;
    Append(out, "{\"name\":\"%s\",\"vendor\":%u,\"device\":%u,\"luid\":\"%08X:%08X\"}", JsonEscape(Narrow(desc.Description)).c_str(),
        desc.VendorId, desc.DeviceId, unsigned(desc.AdapterLuid.HighPart), desc.AdapterLuid.LowPart);
    return out;
}
}
