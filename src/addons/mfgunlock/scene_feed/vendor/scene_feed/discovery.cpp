// discovery.1 (V1.8): the game card, the report and the status file's discovery* keys (discovery.h).
//
// The card is gathered on a thread of its own, after the game's first swap chain (or 20 s): folder listings, the
// loaded modules, a Unity file header and a search of the executable's image for Unreal Engine's build branch. Nothing
// here runs on a game thread except OnChain (one line a chain) and UpdateFacts (a copy, and the report's lines formatted
// about once a second into a fixed buffer, logged every two minutes).
#include "scene_feed/discovery.h"
#include "scene_feed/discovery_status.h"
#include "scene_feed/census_policy.h"
#include "scene_feed/engine_fingerprint.h"
#include "scene_feed/engine_motion.h"
#include "scene_feed/creation_screen.h"
#include "scene_feed/live.h"
#include "diagnostic_paths.h"
#include "dxvk_module.h"
#include "engine_module.h"
#include "overlay_application_imports.h"
#include "session_diagnostics.h"
#include "single_module.h"
#include "xess/module_list.h"
#include <algorithm>
#include <atomic>
#include <cstdarg>
#include <cstdio>
#include <cstring>
#include <cwchar>
#include <mutex>
#include <string>
#include <utility>
#include <vector>

namespace scene_feed::discovery
{
namespace
{
namespace fp = engine_fingerprint;

constexpr DWORD kCardWaitMs = 20000;           // the card waits this long for the game's first swap chain
constexpr double kNoGraphicsSeconds = 30.0;    // the card comes without one when the process is this old
constexpr uint64_t kFirstReportMs = 30000;     // the first report after the feed's first facts
constexpr uint64_t kReportMs = 120000;         // then this often
constexpr size_t kLineChars = 760;             // the module's log keeps 768 characters of a line
constexpr size_t kReportLines = 24;
constexpr size_t kListCap = 400;               // names kept per folder
constexpr size_t kMaxChains = 16;

// ---------------------------------------------------------------- log
void LogLine(const wchar_t* text) noexcept { single_module::Log(text); }

void Logf(const wchar_t* format, ...) noexcept
{
    wchar_t line[1024]{};
    va_list arguments;
    va_start(arguments, format);
    _vsnwprintf_s(line, std::size(line), _TRUNCATE, format, arguments);
    va_end(arguments);
    LogLine(line);
}

std::string Narrow(const std::wstring& text)
{
    if (text.empty()) return {};
    const int count = WideCharToMultiByte(CP_UTF8, 0, text.data(), int(text.size()), nullptr, 0, nullptr, nullptr);
    if (count <= 0) return {};
    std::string out(size_t(count), '\0');
    WideCharToMultiByte(CP_UTF8, 0, text.data(), int(text.size()), out.data(), count, nullptr, nullptr);
    return out;
}

std::string LowerNarrow(const std::wstring& text) { return fp::LowerCopy(Narrow(text)); }

// Items packed into as few lines as fit: "<head> a b c", then "<head> (more) d e".
void LogList(const wchar_t* head, const std::vector<std::string>& items, const char* separator = " ")
{
    std::string line;
    bool more = false;
    const auto flush = [&] {
        Logf(L"SCENEFEED_CARD %s%s %hs", head, more ? L" (more)" : L"", line.empty() ? "-" : line.c_str());
        line.clear();
        more = true;
    };
    for (const std::string& item : items)
    {
        if (!line.empty() && line.size() + item.size() + 2 > 600) flush();
        if (!line.empty()) line += separator;
        line += item;
    }
    if (!line.empty() || !more) flush();
}

// ---------------------------------------------------------------- paths
std::wstring ModulePath(HMODULE module)
{
    std::wstring path(32768, L'\0');
    const DWORD count = GetModuleFileNameW(module, path.data(), DWORD(path.size()));
    if (!count || count >= path.size()) return {};
    path.resize(count);
    return path;
}

std::wstring Parent(const std::wstring& path)
{
    const size_t cut = path.find_last_of(L"\\/");
    return cut == std::wstring::npos ? std::wstring{} : path.substr(0, cut);
}

std::wstring Leaf(const std::wstring& path)
{
    const size_t cut = path.find_last_of(L"\\/");
    return cut == std::wstring::npos ? path : path.substr(cut + 1);
}

bool SameText(const std::wstring& a, const wchar_t* b) { return _wcsicmp(a.c_str(), b) == 0; }

// The player's profile folder becomes %USERPROFILE%: logs are posted in public.
std::wstring Private(const std::wstring& path)
{
    wchar_t profile[MAX_PATH]{};
    const DWORD count = GetEnvironmentVariableW(L"USERPROFILE", profile, DWORD(std::size(profile)));
    if (count && count < std::size(profile) && path.size() >= count && !_wcsnicmp(path.c_str(), profile, count))
        return L"%USERPROFILE%" + path.substr(count);
    return path;
}

// The game's root: out of the engines' usual binary folders, two levels at most, never into a library's "common".
std::wstring Root(const std::wstring& exeDir)
{
    static constexpr const wchar_t* kLeaves[] = {L"win64", L"win32", L"wingdk", L"binaries", L"x64", L"x64_dx12", L"x86",
        L"bin", L"bin64", L"game"};
    std::wstring root = exeDir;
    for (int level = 0; level < 2; ++level)
    {
        const std::wstring parent = Parent(root);
        if (parent.size() <= 3 || SameText(Leaf(parent), L"common")) break;
        const std::wstring leaf = Leaf(root);
        bool climb = false;
        for (const wchar_t* name : kLeaves) climb = climb || SameText(leaf, name);
        if (!climb) break;
        root = parent;
    }
    return root;
}

// ---------------------------------------------------------------- folders
struct Folder
{
    bool read = false;
    std::vector<std::string> names;                       // lowercased, folders end with '\'
    std::vector<std::pair<std::string, uint64_t>> kinds;  // extension -> bytes
    uint32_t files = 0, folders = 0;
};

Folder List(const std::wstring& path)
{
    Folder folder;
    if (path.empty()) return folder;
    WIN32_FIND_DATAW data{};
    const HANDLE find = FindFirstFileExW((path + L"\\*").c_str(), FindExInfoBasic, &data, FindExSearchNameMatch, nullptr,
        FIND_FIRST_EX_LARGE_FETCH);
    if (find == INVALID_HANDLE_VALUE) return folder;
    folder.read = true;
    do
    {
        if (!wcscmp(data.cFileName, L".") || !wcscmp(data.cFileName, L"..")) continue;
        const bool directory = (data.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0;
        std::string name = LowerNarrow(data.cFileName);
        if (directory) { ++folder.folders; name.push_back('\\'); }
        else
        {
            ++folder.files;
            const size_t dot = name.find_last_of('.');
            const std::string kind = dot == std::string::npos ? std::string("(none)") : name.substr(dot);
            const uint64_t bytes = (uint64_t(data.nFileSizeHigh) << 32) | data.nFileSizeLow;
            auto entry = std::find_if(folder.kinds.begin(), folder.kinds.end(), [&](const auto& k) { return k.first == kind; });
            if (entry == folder.kinds.end()) folder.kinds.emplace_back(kind, bytes);
            else entry->second += bytes;
        }
        if (folder.names.size() < kListCap) folder.names.push_back(std::move(name));
    } while (FindNextFileW(find, &data));
    FindClose(find);
    std::sort(folder.names.begin(), folder.names.end());
    return folder;
}

// A Unity file header's printable characters (globalgamemanagers, or a UnityFS data.unity3d).
std::string Header(const std::wstring& path)
{
    const HANDLE file = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr,
        OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (file == INVALID_HANDLE_VALUE) return {};
    char bytes[64]{};
    DWORD read = 0;
    const BOOL ok = ReadFile(file, bytes, DWORD(sizeof(bytes)), &read, nullptr);
    CloseHandle(file);
    std::string out;
    if (!ok) return out;
    for (DWORD i = 0; i < read; ++i) out.push_back(bytes[i] >= 32 && bytes[i] < 127 ? bytes[i] : ' ');
    return out;
}

// ---------------------------------------------------------------- the image
// Unreal Engine's build branch ("++UE4+Release-4.21") stored as UTF-16 in an image's read-only data. Each committed,
// readable region is searched under SEH: a protected executable may have pages that fault.
constexpr uint8_t kBranchNeedle[] = {'+', 0, '+', 0, 'U', 0, 'E', 0};

bool SearchRegion(const uint8_t* begin, size_t size, char* out, size_t outSize) noexcept
{
    __try
    {
        if (size < 64) return false;
        const uint8_t* end = begin + size - 64;
        for (const uint8_t* at = begin; at < end; ++at)
        {
            at = static_cast<const uint8_t*>(memchr(at, '+', size_t(end - at)));
            if (!at) return false;
            if (memcmp(at, kBranchNeedle, sizeof(kBranchNeedle)) != 0 || at[8] < '1' || at[8] > '9' || at[9] != 0) continue;
            size_t used = 0;
            for (const uint8_t* c = at; c + 1 < end + 64 && used + 1 < outSize; c += 2)
            {
                if (c[1] != 0 || c[0] < 0x21 || c[0] > 0x7E) break;
                out[used++] = char(c[0]);
            }
            out[used] = '\0';
            if (used >= 10) return true;
        }
    }
    __except (EXCEPTION_EXECUTE_HANDLER) {}
    return false;
}

bool SearchImage(HMODULE module, char* out, size_t outSize) noexcept
{
    if (!module) return false;
    const auto base = reinterpret_cast<const uint8_t*>(module);
    MEMORY_BASIC_INFORMATION info{};
    size_t imageSize = 0;
    __try
    {
        const auto dos = reinterpret_cast<const IMAGE_DOS_HEADER*>(base);
        if (dos->e_magic != IMAGE_DOS_SIGNATURE) return false;
        const auto nt = reinterpret_cast<const IMAGE_NT_HEADERS*>(base + dos->e_lfanew);
        if (nt->Signature != IMAGE_NT_SIGNATURE) return false;
        imageSize = nt->OptionalHeader.SizeOfImage;
    }
    __except (EXCEPTION_EXECUTE_HANDLER) { return false; }
    if (!imageSize || imageSize > (size_t(1) << 30)) return false;
    for (const uint8_t* at = base; at < base + imageSize;)
    {
        if (!VirtualQuery(at, &info, sizeof(info)) || !info.RegionSize) break;
        const auto regionBase = static_cast<const uint8_t*>(info.BaseAddress);
        const uint8_t* regionEnd = regionBase + info.RegionSize;
        if (regionEnd > base + imageSize) regionEnd = base + imageSize;
        const DWORD protect = info.Protect & 0xFF;
        const bool readable = info.State == MEM_COMMIT && !(info.Protect & PAGE_GUARD)
            && (protect == PAGE_READONLY || protect == PAGE_READWRITE || protect == PAGE_WRITECOPY
                || protect == PAGE_EXECUTE_READ || protect == PAGE_EXECUTE_READWRITE || protect == PAGE_EXECUTE_WRITECOPY);
        if (readable && regionEnd > at && SearchRegion(at, size_t(regionEnd - at), out, outSize)) return true;
        at = regionEnd;
    }
    return false;
}

// The DLL names an image imports (and delay-loads), read from its headers in memory, lowercased into `found`.
constexpr size_t kImportNames = 64, kImportChars = 64;

// Called inside ImportNames' __try (a fault while reading the name ends the list there).
void CopyImportName(const uint8_t* base, DWORD size, DWORD rva, char (*found)[kImportChars], size_t& count)
{
    if (!rva || rva >= size || count >= kImportNames) return;
    const char* name = reinterpret_cast<const char*>(base + rva);
    size_t i = 0;
    for (; i + 1 < kImportChars && rva + i < size && name[i]; ++i) found[count][i] = fp::Lower(name[i]);
    found[count][i] = '\0';
    if (i) ++count;
}

size_t ImportNames(HMODULE module, char (*found)[kImportChars]) noexcept
{
    size_t count = 0;
    __try
    {
        const auto base = reinterpret_cast<const uint8_t*>(module);
        const auto dos = reinterpret_cast<const IMAGE_DOS_HEADER*>(base);
        if (dos->e_magic != IMAGE_DOS_SIGNATURE) return 0;
        const auto nt = reinterpret_cast<const IMAGE_NT_HEADERS*>(base + dos->e_lfanew);
        if (nt->Signature != IMAGE_NT_SIGNATURE) return 0;
        const DWORD size = nt->OptionalHeader.SizeOfImage;
        const IMAGE_DATA_DIRECTORY& imports = nt->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_IMPORT];
        if (imports.VirtualAddress && imports.VirtualAddress < size)
            for (auto entry = reinterpret_cast<const IMAGE_IMPORT_DESCRIPTOR*>(base + imports.VirtualAddress);
                 reinterpret_cast<const uint8_t*>(entry + 1) <= base + size && entry->Name && count < kImportNames; ++entry)
                CopyImportName(base, size, entry->Name, found, count);
        const IMAGE_DATA_DIRECTORY& delayed = nt->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_DELAY_IMPORT];
        if (delayed.VirtualAddress && delayed.VirtualAddress < size)
            for (auto entry = reinterpret_cast<const IMAGE_DELAYLOAD_DESCRIPTOR*>(base + delayed.VirtualAddress);
                 reinterpret_cast<const uint8_t*>(entry + 1) <= base + size && entry->DllNameRVA && count < kImportNames; ++entry)
                CopyImportName(base, size, entry->DllNameRVA, found, count);
    }
    __except (EXCEPTION_EXECUTE_HANDLER) {}
    return count;
}

uint32_t TimeStamp(HMODULE module) noexcept
{
    __try
    {
        const auto base = reinterpret_cast<const uint8_t*>(module);
        const auto dos = reinterpret_cast<const IMAGE_DOS_HEADER*>(base);
        if (dos->e_magic != IMAGE_DOS_SIGNATURE) return 0;
        const auto nt = reinterpret_cast<const IMAGE_NT_HEADERS*>(base + dos->e_lfanew);
        return nt->Signature == IMAGE_NT_SIGNATURE ? nt->FileHeader.TimeDateStamp : 0;
    }
    __except (EXCEPTION_EXECUTE_HANDLER) { return 0; }
}

// ---------------------------------------------------------------- version resources
struct FileVersion
{
    std::string version, product, company, productVersion;
};

FileVersion VersionOf(const std::wstring& path)
{
    FileVersion out;
    DWORD ignored = 0;
    const DWORD bytes = GetFileVersionInfoSizeW(path.c_str(), &ignored);
    if (!bytes) return out;
    std::vector<uint8_t> data(bytes);
    if (!GetFileVersionInfoW(path.c_str(), 0, bytes, data.data())) return out;
    VS_FIXEDFILEINFO* fixed = nullptr;
    UINT fixedBytes = 0;
    if (VerQueryValueW(data.data(), L"\\", reinterpret_cast<void**>(&fixed), &fixedBytes) && fixed && fixedBytes >= sizeof(*fixed))
    {
        char text[48]{};
        snprintf(text, sizeof(text), "%u.%u.%u.%u", HIWORD(fixed->dwFileVersionMS), LOWORD(fixed->dwFileVersionMS),
            HIWORD(fixed->dwFileVersionLS), LOWORD(fixed->dwFileVersionLS));
        out.version = text;
    }
    struct Translation { WORD language, codePage; };
    Translation* translations = nullptr;
    UINT translationBytes = 0;
    if (!VerQueryValueW(data.data(), L"\\VarFileInfo\\Translation", reinterpret_cast<void**>(&translations), &translationBytes)
        || !translations || translationBytes < sizeof(Translation))
        return out;
    const auto read = [&](const wchar_t* key) {
        wchar_t query[96]{};
        swprintf_s(query, L"\\StringFileInfo\\%04x%04x\\%s", translations[0].language, translations[0].codePage, key);
        wchar_t* value = nullptr;
        UINT chars = 0;
        if (!VerQueryValueW(data.data(), query, reinterpret_cast<void**>(&value), &chars) || !value || !chars) return std::string{};
        std::string text = Narrow(std::wstring(value, wcsnlen(value, chars)));
        for (char& c : text) if (c == '"' || c == '\\' || static_cast<unsigned char>(c) < 32) c = ' ';
        if (text.size() > 80) text.resize(80);
        return text;
    };
    out.product = read(L"ProductName");
    out.company = read(L"CompanyName");
    out.productVersion = read(L"ProductVersion");
    return out;
}

// ---------------------------------------------------------------- what the card found
struct Module
{
    std::string name;      // lowercased file name
    std::wstring path;
};

std::vector<Module> Modules()
{
    std::vector<Module> out;
    std::vector<HMODULE> handles;
    xess_mod::ModuleListStats stats;
    if (!xess_mod::LoadedModules(handles, stats, xess_mod::ToolhelpList::eFallback)) return out;
    for (HMODULE handle : handles)
    {
        Module module;
        module.path = ModulePath(handle);
        if (module.path.empty()) continue;
        module.name = LowerNarrow(Leaf(module.path));
        out.push_back(std::move(module));
    }
    return out;
}

struct Chain
{
    char api[8]{};
    wchar_t windowClass[64]{};
    uint32_t width = 0, height = 0, format = 0, buffers = 0, effect = 0, flags = 0, samples = 0, scaling = 0;
};

struct CardState
{
    bool ready = false;
    fp::Verdict verdict;
    bool tested = false;
    std::string store, wayIn, api;
};

struct FactsCopy
{
    Facts facts;
    std::string strings[14];
};

struct State
{
    std::mutex mutex;
    bool wanted = false;
    std::string refusal;
    std::wstring detail;
    uint64_t gateMs = 0;
    Chain chains[kMaxChains];
    uint32_t chainCount = 0, chainsSeen = 0;
    HWND firstWindow = nullptr;
    CardState card;
    FactsCopy facts;
    bool haveFacts = false;
    uint64_t firstFactsMs = 0, lastReportMs = 0;
    uint32_t reports = 0;
};
State gState;
std::atomic<bool> gStarted{false};             // the card's thread
std::atomic<bool> gGated{false};               // the feed's gate was decided
std::atomic<engine_motion::Family> gMotionFamily{engine_motion::Family::eNone};

HANDLE FirstChainEvent() noexcept
{
    static const HANDLE event = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    return event;
}

// The report's last lines, for session_diagnostics' closing record (no heap, no lock it could wait on there). The
// report is formatted straight into it, under the lock held exclusive.
SRWLOCK gClosingLock = SRWLOCK_INIT;
wchar_t gClosing[kReportLines][kLineChars]{};
uint32_t gClosingCount = 0;

struct ClosingExclusive
{
    ClosingExclusive() noexcept { AcquireSRWLockExclusive(&gClosingLock); }
    ~ClosingExclusive() { ReleaseSRWLockExclusive(&gClosingLock); }
    ClosingExclusive(const ClosingExclusive&) = delete;
    ClosingExclusive& operator=(const ClosingExclusive&) = delete;
};

// One report line into gClosing (gClosingLock held exclusive).
void AddLine(const wchar_t* format, ...) noexcept
{
    if (gClosingCount >= kReportLines) return;
    wchar_t* line = gClosing[gClosingCount];
    const int prefix = swprintf_s(line, kLineChars, L"SCENEFEED_REPORT ");
    va_list arguments;
    va_start(arguments, format);
    if (prefix > 0) _vsnwprintf_s(line + prefix, kLineChars - size_t(prefix), _TRUNCATE, format, arguments);
    va_end(arguments);
    ++gClosingCount;
}

// At DLL_PROCESS_DETACH: skipped when a thread the process ended mid-report still holds the lock.
void WriteClosing(void (*line)(const wchar_t*))
{
    if (!line || !TryAcquireSRWLockExclusive(&gClosingLock)) return;
    for (uint32_t i = 0; i < gClosingCount; ++i) line(gClosing[i]);
    ReleaseSRWLockExclusive(&gClosingLock);
}

double ProcessSeconds() noexcept
{
    FILETIME now{};
    GetSystemTimeAsFileTime(&now);
    const uint64_t current = (uint64_t(now.dwHighDateTime) << 32) | now.dwLowDateTime;
    const uint64_t birth = diagnostic_paths::ProcessBirth();
    return birth && current > birth ? double(current - birth) / 1e7 : 0.0;
}

const char* FormatName(uint32_t format) noexcept
{
    switch (format)
    {
    case DXGI_FORMAT_R16G16B16A16_FLOAT: return "R16G16B16A16_FLOAT";
    case DXGI_FORMAT_R10G10B10A2_UNORM: return "R10G10B10A2_UNORM";
    case DXGI_FORMAT_R8G8B8A8_UNORM: return "R8G8B8A8_UNORM";
    case DXGI_FORMAT_R8G8B8A8_UNORM_SRGB: return "R8G8B8A8_UNORM_SRGB";
    case DXGI_FORMAT_B8G8R8A8_UNORM: return "B8G8R8A8_UNORM";
    case DXGI_FORMAT_B8G8R8A8_UNORM_SRGB: return "B8G8R8A8_UNORM_SRGB";
    case DXGI_FORMAT_R16G16_FLOAT: return "R16G16_FLOAT";
    case DXGI_FORMAT_R16G16_UNORM: return "R16G16_UNORM";
    case DXGI_FORMAT_R16G16_SNORM: return "R16G16_SNORM";
    case DXGI_FORMAT_R32G32_FLOAT: return "R32G32_FLOAT";
    case DXGI_FORMAT_R8G8_UNORM: return "R8G8_UNORM";
    case DXGI_FORMAT_D32_FLOAT: return "D32_FLOAT";
    case DXGI_FORMAT_D24_UNORM_S8_UINT: return "D24_UNORM_S8_UINT";
    case DXGI_FORMAT_D32_FLOAT_S8X24_UINT: return "D32_FLOAT_S8X24_UINT";
    case DXGI_FORMAT_R32_FLOAT: return "R32_FLOAT";
    case DXGI_FORMAT_R24_UNORM_X8_TYPELESS: return "R24_UNORM_X8_TYPELESS";
    case DXGI_FORMAT_R32_TYPELESS: return "R32_TYPELESS";
    case DXGI_FORMAT_R24G8_TYPELESS: return "R24G8_TYPELESS";
    case DXGI_FORMAT_D16_UNORM: return "D16_UNORM";
    default: return "";
    }
}

std::string FormatText(uint32_t format)
{
    char text[48]{};
    const char* name = FormatName(format);
    if (*name) snprintf(text, sizeof(text), "%s(%u)", name, format);
    else snprintf(text, sizeof(text), "%u", format);
    return text;
}

const char* EffectName(uint32_t effect) noexcept
{
    switch (effect)
    {
    case DXGI_SWAP_EFFECT_DISCARD: return "discard";
    case DXGI_SWAP_EFFECT_SEQUENTIAL: return "sequential";
    case DXGI_SWAP_EFFECT_FLIP_SEQUENTIAL: return "flip_sequential";
    case DXGI_SWAP_EFFECT_FLIP_DISCARD: return "flip_discard";
    default: return "?";
    }
}

bool Matches(const std::string& name, const char* pattern) { return fp::Glob(pattern, name); }

// ---------------------------------------------------------------- the card
void GatherCard() noexcept
try
{
    const std::wstring exePath = ModulePath(nullptr);
    if (exePath.empty()) return;
    const std::wstring exeDir = Parent(exePath);
    const std::wstring exeName = Leaf(exePath);
    std::wstring stemWide = exeName;
    if (const size_t dot = stemWide.find_last_of(L'.'); dot != std::wstring::npos) stemWide.resize(dot);
    const std::wstring root = Root(exeDir);
    const std::wstring dataDir = exeDir + L"\\" + stemWide + L"_Data";

    fp::Observation observation;
    observation.stem = LowerNarrow(stemWide);
    observation[fp::Place::eExe].push_back(LowerNarrow(exeName));
    const Folder exeFolder = List(exeDir);
    const Folder rootFolder = root != exeDir ? List(root) : Folder{};
    const Folder dataFolder = List(dataDir);
    observation[fp::Place::eExeDir] = exeFolder.names;
    observation[fp::Place::eRoot] = root != exeDir ? rootFolder.names : exeFolder.names;
    observation[fp::Place::eData] = dataFolder.names;
    if (dataFolder.read) observation[fp::Place::eManaged] = List(dataDir + L"\\Managed").names;
    // Unreal: <install>\<project>\Binaries\<platform>\game.exe.
    const std::wstring platform = Leaf(exeDir), binaries = Leaf(Parent(exeDir));
    if (SameText(binaries, L"Binaries") && (SameText(platform, L"Win64") || SameText(platform, L"Win32") || SameText(platform, L"WinGDK")))
    {
        const std::wstring project = Parent(Parent(exeDir));
        observation[fp::Place::eLayout].push_back("binaries");
        observation[fp::Place::eProject] = List(project).names;
        observation[fp::Place::eInstall] = List(Parent(project)).names;
    }
    if (dataFolder.read)
    {
        observation.unityHeader = Header(dataDir + L"\\globalgamemanagers");
        if (observation.unityHeader.empty()) observation.unityHeader = Header(dataDir + L"\\data.unity3d");
    }
    const std::vector<Module> modules = Modules();
    for (const Module& module : modules) observation[fp::Place::eModule].push_back(module.name);

    HWND window = nullptr;
    uint32_t chains = 0;
    {
        std::lock_guard lock(gState.mutex);
        window = gState.firstWindow;
        chains = gState.chainsSeen;
    }
    wchar_t windowClass[128]{};
    if (window && GetClassNameW(window, windowClass, int(std::size(windowClass))) > 0)
        observation[fp::Place::eWindow].push_back(LowerNarrow(windowClass));

    // Unreal Engine's build branch: in the executable, or in a modular build's Core module.
    char branch[96]{};
    bool branchFound = SearchImage(GetModuleHandleW(nullptr), branch, sizeof(branch));
    for (const Module& module : modules)
        if (!branchFound && Matches(module.name, "*-core-win*-shipping.dll"))
            branchFound = SearchImage(GetModuleHandleW(module.path.c_str()), branch, sizeof(branch));
    if (branchFound)
    {
        observation.unrealBranch = branch;
        observation[fp::Place::eBranch].push_back(fp::LowerCopy(branch));
    }

    const FileVersion exeVersion = VersionOf(exePath);
    observation.fileVersion = exeVersion.version;
    fp::Verdict verdict = fp::Identify(observation);
    if (verdict.confidence != fp::Confidence::eNone)
        gMotionFamily.store(engine_motion::FamilyOf(verdict.engine, verdict.flavour, verdict.pipeline), std::memory_order_release);
    if (verdict.engine == "creation") creation_screen::Start();   // gameprofile.4
    const std::string exeLower = LowerNarrow(exePath);
    const char* store = fp::Store(exeLower, observation);

    // ---- game and engine
    const uint32_t stamp = TimeStamp(GetModuleHandleW(nullptr));
    Logf(L"SCENEFEED_CARD game: exe=%s file=%hs product=\"%hs\" company=\"%hs\" product_version=%hs pe_time=0x%08X store=%hs "
         L"root=%s", exeName.c_str(), exeVersion.version.empty() ? "-" : exeVersion.version.c_str(), exeVersion.product.c_str(),
        exeVersion.company.c_str(), exeVersion.productVersion.empty() ? "-" : exeVersion.productVersion.c_str(), stamp, store,
        Private(root).c_str());
    const bool tested = fp::Tested(verdict);
    Logf(L"SCENEFEED_CARD engine: %hs%hs%hs flavour=%hs pipeline=%hs confidence=%hs tested_with_scenefeed=%hs evidence=%hs%hs%hs",
        verdict.engine.empty() ? "unknown" : fp::EngineDisplayName(verdict.engine), verdict.version.empty() ? "" : " ",
        verdict.version.c_str(), verdict.flavour.empty() ? "-" : verdict.flavour.c_str(),
        verdict.pipeline.empty() ? "-" : verdict.pipeline.c_str(), fp::ConfidenceName(verdict.confidence), tested ? "yes" : "no",
        verdict.evidence.empty() ? "-" : verdict.evidence.c_str(), verdict.runnerUp.empty() ? "" : " runner_up=",
        verdict.runnerUp.c_str());
    if (!observation.unityHeader.empty() && verdict.engine != "unity")
        Logf(L"SCENEFEED_CARD unity header without a Unity verdict: %hs", observation.unityHeader.c_str());
    Logf(L"SCENEFEED_CARD unreal branch: %hs; window class: %s", branchFound ? branch : "not found in the image",
        windowClass[0] ? windowClass : L"(no window yet)");

    // ---- how the mod got in
    const std::wstring selfPath = ModulePath(single_module::Self());
    static constexpr const char* kProxies[] = {"version.dll", "dinput8.dll", "winmm.dll", "d3d9.dll", "d3d10.dll", "d3d11.dll",
        "d3d12.dll", "dxgi.dll", "dsound.dll", "wininet.dll", "winhttp.dll", "binkw64.dll", "bink2w64.dll", "xinput1_1.dll",
        "xinput1_2.dll", "xinput1_3.dll", "xinput1_4.dll", "xinput9_1_0.dll", "xinputuap.dll"};
    static char importNames[kImportNames][kImportChars];
    std::vector<std::string> imports;
    const size_t importCount = ImportNames(GetModuleHandleW(nullptr), importNames);
    for (size_t i = 0; i < importCount; ++i) imports.emplace_back(importNames[i]);
    std::string proxies;
    for (const std::string& name : imports)
        for (const char* proxy : kProxies)
            if (name == proxy && proxies.find(name) == std::string::npos) proxies += (proxies.empty() ? "" : ",") + name;
    double gateSeconds = 0.0;
    {
        std::lock_guard lock(gState.mutex);
        gateSeconds = double(gState.gateMs) / 1000.0;
    }
    Logf(L"SCENEFEED_CARD way_in: module=%s path=%s feed_gate_at=%.1fs exe_imports_proxy_names=%hs (of %zu imported dlls)",
        Leaf(selfPath).c_str(), Private(selfPath).c_str(), gateSeconds, proxies.empty() ? "none" : proxies.c_str(), imports.size());

    // ---- graphics modules and layers
    const std::wstring systemDir = [] {
        wchar_t path[MAX_PATH]{};
        const UINT count = GetSystemDirectoryW(path, MAX_PATH);
        return count && count < MAX_PATH ? std::wstring(path, count) : std::wstring{};
    }();
    std::vector<std::string> graphics;
    std::string api = "none";
    static constexpr const char* kGraphics[] = {"d3d8.dll", "d3d9.dll", "d3d10.dll", "d3d10_1.dll", "d3d10core.dll", "d3d11.dll",
        "d3d12.dll", "d3d12core.dll", "dxgi.dll", "d3d11on12.dll", "vulkan-1.dll", "opengl32.dll", "dxvk_d3d9.dll", "dxvk_d3d11.dll",
        "libvkd3d-proton-d3d12.dll"};
    for (const char* wanted : kGraphics)
        for (const Module& module : modules)
            if (module.name == wanted)
            {
                const std::wstring folder = Parent(module.path);
                const bool system = !systemDir.empty() && SameText(folder, systemDir.c_str());
                // V1.8.1: a DXVK runtime under a DirectX name is told apart, and both copies are listed when Windows' own
                // is loaded beside it.
                const wchar_t* const leaf = wcsrchr(module.path.c_str(), L'\\');
                const bool dxvk = !system && leaf && dxvk_module::Is(GetModuleHandleW(module.path.c_str()), leaf + 1);
                graphics.push_back(module.name + (system ? "(system)" : std::string(dxvk ? "(dxvk, " : "(") + Narrow(Private(folder)) + ")"));
            }
    {
        std::lock_guard lock(gState.mutex);
        if (gState.chainCount) api = gState.chains[0].api;
    }
    LogList(L"graphics:", graphics);

    // ---- middleware, overlays and tools, anti-cheat
    static constexpr const char* kMiddleware[] = {"sl.interposer.dll", "sl.common.dll", "sl.dlss_g.dll", "sl.dlss.dll",
        "nvngx_dlss.dll", "nvngx_dlssg.dll", "nvngx_dlssd.dll", "libxess*.dll", "amd_fidelityfx*.dll", "ffx_*.dll",
        "nvlowlatencyvk.dll", "gfsdk_aftermath_lib.x64.dll", "dstorage.dll", "amd_ags_x64.dll", "optiscaler*.dll",
        "nvunityplugin.dll", "amdunityplugin.dll", "nvcamerasdk64.dll"};
    std::vector<std::string> middleware;
    for (const Module& module : modules)
        for (const char* pattern : kMiddleware)
            if (Matches(module.name, pattern))
            {
                const FileVersion version = VersionOf(module.path);
                middleware.push_back(module.name + "=" + (version.version.empty() ? "?" : version.version));
                break;
            }
    LogList(L"middleware:", middleware);
    static constexpr const char* kTools[] = {"gameoverlayrenderer64.dll", "discordhook64.dll", "rtsshooks64.dll", "igo64.dll",
        "graphics-hook64.dll", "nvspcap64.dll", "eosovh-win64-shipping.dll", "reshade*.dll", "specialk*.dll", "dxvk*.dll"};
    std::vector<std::string> tools;
    for (const Module& module : modules)
    {
        bool known = false;
        for (const char* pattern : kTools) known = known || Matches(module.name, pattern);
        // ReShade loaded under a proxy name (dxgi.dll, d3d11.dll ...) is told by its add-on export.
        if (!known && GetProcAddress(GetModuleHandleW(module.path.c_str()), "ReShadeRegisterAddon"))
        {
            tools.push_back(module.name + "(reshade)");
            continue;
        }
        if (known) tools.push_back(module.name);
    }
    LogList(L"overlays and tools:", tools);
    std::vector<std::string> antiCheat;
    for (const wchar_t* name : census_policy::kAntiCheatModules)
        if (GetModuleHandleW(name)) antiCheat.push_back(LowerNarrow(name) + "(loaded)");
    for (const wchar_t* name : census_policy::kAntiCheatPaths)
    {
        const std::string lower = LowerNarrow(name);
        for (const std::vector<std::string>* names : {&exeFolder.names, &rootFolder.names})
            if (std::find(names->begin(), names->end(), lower) != names->end()
                || std::find(names->begin(), names->end(), lower + "\\") != names->end())
            {
                antiCheat.push_back(lower + "(on disk)");
                break;
            }
    }
    LogList(L"anti-cheat:", antiCheat);
    {
        std::lock_guard lock(gState.mutex);
        Logf(L"SCENEFEED_CARD feed gate: %hs%hs%hs%s%s; swap chains seen so far %u", gState.wanted ? "available" : "off",
            gState.wanted ? "" : " reason=", gState.wanted ? "" : gState.refusal.c_str(), gState.detail.empty() ? L"" : L" ",
            gState.detail.c_str(), chains);
    }

    // ---- no swap chain: which of the game's DLLs look DirectX up themselves, and whether the menu's gateways answer
    // them. One that is not hooked is where the game draws (enginedll.1).
    if (!chains)
    {
        std::vector<std::string> lookups;
        for (const Module& module : modules)
        {
            if (module.path.size() <= root.size() || _wcsnicmp(module.path.c_str(), root.c_str(), root.size())
                || engine_module::Middleware(Leaf(module.path).c_str())) continue;
            HMODULE handle = nullptr;
            if (!GetModuleHandleExW(0, module.path.c_str(), &handle) || !handle) continue;   // stays loaded over the search
            if (handle != single_module::Self() && handle != GetModuleHandleW(nullptr) && engine_module::LooksUpDirectX(handle))
                lookups.push_back(module.name + (single_overlay::application_imports::Armed(handle) ? "(hooked)" : "(not hooked)"));
            FreeLibrary(handle);
        }
        LogList(L"no swap chain; the game's DLLs that look DirectX up themselves:", lookups);
    }

    // ---- for an engine no signature knows: what a person needs to tell it
    if (verdict.confidence != fp::Confidence::eKnown)
    {
        LogList(L"unknown engine, exe folder:", exeFolder.names);
        if (root != exeDir) LogList(L"unknown engine, root folder:", rootFolder.names);
        std::vector<std::string> own;
        const std::wstring rootLower = root;
        for (const Module& module : modules)
            if (module.path.size() > rootLower.size() && !_wcsnicmp(module.path.c_str(), rootLower.c_str(), rootLower.size()))
                own.push_back(module.name);
        LogList(L"unknown engine, the game's own modules:", own);
        std::vector<std::pair<std::string, uint64_t>> kinds = exeFolder.kinds;
        for (const auto& kind : rootFolder.kinds)
        {
            auto entry = std::find_if(kinds.begin(), kinds.end(), [&](const auto& k) { return k.first == kind.first; });
            if (entry == kinds.end()) kinds.push_back(kind);
            else entry->second += kind.second;
        }
        std::sort(kinds.begin(), kinds.end(), [](const auto& a, const auto& b) { return a.second > b.second; });
        std::vector<std::string> largest;
        for (size_t i = 0; i < kinds.size() && i < 10; ++i)
        {
            char text[64]{};
            snprintf(text, sizeof(text), "%s=%.0fMB", kinds[i].first.c_str(), double(kinds[i].second) / (1024.0 * 1024.0));
            largest.push_back(text);
        }
        LogList(L"unknown engine, largest file kinds:", largest);
    }

    std::lock_guard lock(gState.mutex);
    gState.card.verdict = std::move(verdict);
    gState.card.tested = tested;
    gState.card.store = store;
    gState.card.wayIn = LowerNarrow(Leaf(selfPath));
    gState.card.api = api;
    gState.card.ready = true;
}
catch (...)
{
    LogLine(L"SCENEFEED_CARD the card stopped on an exception");
}

void FormatReport(const char* reason, bool log) noexcept;

// The card, then a report. While the feed may act but has not reported a frame (no generator took the game's chain),
// a report every two minutes says so; the feed's own reports take over once it has.
DWORD WINAPI CardThread(void* waitMs)
{
    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_BELOW_NORMAL);
    WaitForSingleObject(FirstChainEvent(), DWORD(reinterpret_cast<uintptr_t>(waitMs)));
    GatherCard();
    FormatReport("after the card", true);
    for (;;)
    {
        Sleep(DWORD(kReportMs));
        bool unattached = false;
        {
            std::lock_guard lock(gState.mutex);
            unattached = gState.wanted && !gState.haveFacts;
        }
        if (!unattached) continue;
        FormatReport("every two minutes, the feed has not attached", true);
    }
}

// ---------------------------------------------------------------- the report
const char* Or(const std::string& text, const char* fallback = "-") { return text.empty() ? fallback : text.c_str(); }

void FormatReport(const char* reason, bool log) noexcept
try
{
    Facts f{};
    std::string s[14];
    CardState card;
    Chain chain{};
    uint32_t chainCount = 0;
    bool wanted = false, haveFacts = false;
    std::string refusal;
    {
        std::lock_guard lock(gState.mutex);
        haveFacts = gState.haveFacts;
        if (gState.haveFacts)
        {
            f = gState.facts.facts;
            for (size_t i = 0; i < std::size(s); ++i) s[i] = gState.facts.strings[i];
        }
        card = gState.card;
        chainCount = gState.chainCount;
        if (chainCount) chain = gState.chains[0];
        wanted = gState.wanted;
        refusal = gState.refusal;
    }
    // The copied strings, in UpdateFacts' order.
    const std::string& state = s[0]; const std::string& seat = s[1]; const std::string& rowsOnWordOf = s[2];
    const std::string& edges = s[3]; const std::string& audit = s[4]; const std::string& motion = s[5];
    const std::string& generatorLens = s[6]; const std::string& taaRefused = s[7]; const std::string& dlss = s[8];
    const std::string& dlssQuality = s[9]; const std::string& dlssWhy = s[10]; const std::string& resolutionWhy = s[11];
    const std::string& unityRuntime = s[12];

    ClosingExclusive exclusive;
    gClosingCount = 0;
    const auto add = AddLine;
    add(L"begin (%hs) %.0f s into the session; facts from %llu feed frames", reason, ProcessSeconds(),
        static_cast<unsigned long long>(f.frames));
    const fp::Verdict& v = card.verdict;
    add(L"game: engine=%hs%hs%hs flavour=%hs pipeline=%hs confidence=%hs tested_with_scenefeed=%hs store=%hs way_in=%hs api=%hs "
        L"feed=%hs%hs%hs", card.ready ? (v.engine.empty() ? "unknown" : fp::EngineDisplayName(v.engine)) : "(card not written yet)",
        v.version.empty() ? "" : " ", v.version.c_str(), Or(v.flavour), Or(v.pipeline), fp::ConfidenceName(v.confidence),
        card.tested ? "yes" : "no", Or(card.store), Or(card.wayIn), Or(card.api), wanted ? "available" : "off",
        wanted ? "" : " reason=", wanted ? "" : refusal.c_str());
    const double fedShare = f.frames ? 100.0 * double(f.fed) / double(f.frames) : 0.0;
    add(L"fact feed: state=%hs seat=%hs bridged=%d frames=%llu fed=%llu (%.0f%%)", Or(state), Or(seat), f.bridged,
        static_cast<unsigned long long>(f.frames), static_cast<unsigned long long>(f.fed), fedShare);
    const char* reversed = !f.reversedKnown ? "unknown" : f.reversed ? "yes" : "no";
    if (f.depth && f.depthWidth)
        add(L"fact depth: ok %ux%u format=%hs draws=%u targets=%u reversed=%hs rows=%hs (on the word of %hs) edges_say=%hs",
            f.depthWidth, f.depthHeight, FormatText(f.depthFormat).c_str(), f.depthDraws, f.depthTargets, reversed,
            f.rowsMirrored ? "mirrored" : "as_stored", Or(rowsOnWordOf), Or(edges));
    else
        add(L"fact depth: missing scene_sized_depth_targets=%u (the observer line below says where the draws went)", f.depthTargets);
    const char* velocityVerdict = audit == "proven" ? "ok" : audit == "rejected" ? "rejected"
        : f.velocityFormat || f.velocityCandidates ? "open" : "missing";
    add(L"fact velocity: %hs format=%hs %ux%u draws=%u candidates=%u audit=%hs pairs=%u best=%hs %.3f runner_up=%hs %.3f "
        L"no_data=%.2f rejections=%u losses=%u written=%hs", velocityVerdict, FormatText(f.velocityFormat).c_str(),
        f.velocityWidth, f.velocityHeight, f.velocityDraws, f.velocityCandidates, Or(audit), f.auditPairs, f.best[0] ? f.best : "-",
        f.bestRatio, f.runnerUp[0] ? f.runnerUp : "-", f.runnerUpRatio, f.noData, f.rejections, f.losses, Or(motion));
    if (f.gameCameraFrames)
        add(L"fact camera: ok source=game (the engine's view buffer) frames=%llu now=%d lens=%hs fov=%.1f",
            static_cast<unsigned long long>(f.gameCameraFrames), f.gameCamera, Or(generatorLens), double(f.generatorFov));
    else if (f.unityLens)
        add(L"fact camera: ok source=unity (main camera's lens) fov=%.1f generator_fits=%llu", double(f.unityFov),
            static_cast<unsigned long long>(f.pictureFits));
    else if (f.pictureFits)
        add(L"fact camera: fitted source=picture_or_vectors fits=%llu lens=%hs fov=%.1f (the engine's own camera not found)",
            static_cast<unsigned long long>(f.pictureFits), Or(generatorLens), double(f.generatorFov));
    else
        add(L"fact camera: missing (no game camera, no fit yet)");
    if (f.gameJitterPeriod)
        add(L"fact jitter: ok game period=%u taa_left_out=%d taa_kept=%d", f.gameJitterPeriod, f.taaLeftOut, f.taaKept);
    else
        add(L"fact jitter: none found (no camera offset of the game's own, or it was not read) taa_kept=%d", f.taaKept);
    if (f.unreal)
        add(L"fact aa_pass: unreal_taa scene_frames=%llu shown=%llu given_up=%d", static_cast<unsigned long long>(f.sceneFrames),
            static_cast<unsigned long long>(f.sceneShown), f.sceneGivenUp);
    else if (f.taaOffered)
        add(L"fact aa_pass: d3d12 offered=%llu taken=%llu last_refusal=%hs", static_cast<unsigned long long>(f.taaOffered),
            static_cast<unsigned long long>(f.taaTaken), Or(taaRefused));
    else if (f.sceneFrames)
        add(L"fact aa_pass: scene_event frames=%llu shown=%llu given_up=%d", static_cast<unsigned long long>(f.sceneFrames),
            static_cast<unsigned long long>(f.sceneShown), f.sceneGivenUp);
    else
        add(L"fact aa_pass: none found");
    const char* route = unityRuntime.size() && unityRuntime != "none" ? "unity" : f.fromsoftware ? "fromsoftware" : f.unreal ? "unreal" : "none";
    add(L"fact resolution: route=%hs unity_runtime=%hs why=%hs", route, Or(unityRuntime), Or(resolutionWhy));
    if (chainCount)
        add(L"fact presentation: chains=%u first=%hs %ux%u format=%hs effect=%hs buffers=%u flags=0x%X samples=%u window=%s%hs",
            chainCount, chain.api, chain.width, chain.height, FormatText(chain.format).c_str(), EffectName(chain.effect), chain.buffers,
            chain.flags, chain.samples, chain.windowClass[0] ? chain.windowClass : L"-",
            chain.format == DXGI_FORMAT_R16G16B16A16_FLOAT ? " colour=fp16_scrgb"
                : chain.format == DXGI_FORMAT_R10G10B10A2_UNORM ? " colour=10bit" : "");
    else
        add(L"fact presentation: no swap chain seen");
    add(L"fact dlss: %hs quality=%hs frames=%llu why=%hs", Or(dlss), Or(dlssQuality), static_cast<unsigned long long>(f.dlssFrames),
        Or(dlssWhy));
    add(L"fact generator: seat=%hs dlssg_on=%d status=0x%X presented=%u max=%u", Or(seat), f.dlssgOn, f.dlssgStatus, f.dlssgPresented,
        f.dlssgMax);
    if (f.observer[0]) add(L"observer: %hs", f.observer);

    // What stands in the way, named so the issue can be sorted at a glance.
    std::string blockers;
    const auto block = [&](const char* text) { blockers += (blockers.empty() ? "" : "; ") + std::string(text); };
    if (!wanted) block(("feed_off:" + refusal).c_str());
    if (wanted && !chainCount) block("no_swap_chain_seen (the mod may load too late, or the game is not DirectX 11/12)");
    if (chainCount && chain.format == DXGI_FORMAT_R16G16B16A16_FLOAT)
        block(!strcmp(chain.api, "d3d11") ? "fp16_back_buffer (DirectX 11: presented as HDR10 while [SceneFeed] Hdr10=1)"
            : "fp16_back_buffer (DLSS-G generates nothing on an FP16 scRGB chain)");
    if (wanted && chainCount && !haveFacts) block("feed_not_attached (no generator took the chain: see the feed's seat lines)");
    // flat2d.4: a target the game never writes to is a 2D game, or a flat menu, and no fault.
    if (f.frames > 1800 && !f.depth) block(f.depthEmpty ? "2d_no_depth (expected: DLSS stays off, frame generation runs)" : "no_scene_depth");
    if (audit == "rejected") block("vectors_rejected");
    if (f.frames > 1800 && velocityVerdict == std::string("missing")) block("no_velocity_target");
    if (f.sceneGivenUp) block("scene_event_given_up");
    if (dlss == "unavailable") block(("dlss_unavailable:" + dlssWhy).c_str());
    if (card.ready && !card.tested) block("engine_new_to_scenefeed");
    add(L"blockers: %hs", blockers.empty() ? "none" : blockers.c_str());
    add(L"end");

    if (log)
        for (uint32_t i = 0; i < gClosingCount; ++i) LogLine(gClosing[i]);
}
catch (...) {}

// Once a process. `waitMs`: how long the card still waits for the game's first swap chain.
void StartCard(DWORD waitMs) noexcept
{
    if (gStarted.exchange(true)) return;
    try {
#if MFG_UNLOCK_SESSION_DIAGNOSTICS
        session_diagnostics::SetClosingWriter(&WriteClosing);
#endif
        FirstChainEvent();
        // The card's thread lives as long as the process: the module stays loaded under it.
        HMODULE self = nullptr;
        if (!GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_PIN,
                reinterpret_cast<LPCWSTR>(&CardThread), &self))
            LogLine(L"SCENEFEED_CARD the module could not be pinned: no card");
        else if (const HANDLE thread = CreateThread(nullptr, 0, &CardThread,
                reinterpret_cast<void*>(uintptr_t(waitMs)), 0, nullptr)) CloseHandle(thread);
        else LogLine(L"SCENEFEED_CARD the card's thread could not start");
    } catch (...) {}
}
} // namespace

void OnGate(bool wanted, const char* refusal, const wchar_t* detail) noexcept
{
    if (gGated.exchange(true)) return;
    try {
        std::lock_guard lock(gState.mutex);
        gState.wanted = wanted;
        gState.refusal = refusal ? refusal : "";
        gState.detail = detail ? Private(detail) : L"";
        gState.gateMs = uint64_t(ProcessSeconds() * 1000.0);
    } catch (...) {}
    StartCard(kCardWaitMs);
}

void WatchForGraphics() noexcept
{
    if (gStarted.load(std::memory_order_acquire) || ProcessSeconds() < kNoGraphicsSeconds || !live::Config().discovery) return;
    try {
        std::lock_guard lock(gState.mutex);
        // The gate, decided meanwhile, keeps its own answer.
        if (!gGated.load(std::memory_order_acquire)) gState.refusal = "no_swap_chain_reached_the_mod";
    } catch (...) {}
    StartCard(0);
}

void OnChain(const char* api, HWND window, const DXGI_SWAP_CHAIN_DESC1& desc) noexcept
{
    try {
        Chain chain{};
        strncpy_s(chain.api, api ? api : "?", _TRUNCATE);
        if (window) GetClassNameW(window, chain.windowClass, int(std::size(chain.windowClass)));
        chain.width = desc.Width;
        chain.height = desc.Height;
        chain.format = uint32_t(desc.Format);
        chain.buffers = desc.BufferCount;
        chain.effect = uint32_t(desc.SwapEffect);
        chain.flags = desc.Flags;
        chain.samples = desc.SampleDesc.Count;
        chain.scaling = uint32_t(desc.Scaling);
        uint32_t index = 0;
        {
            std::lock_guard lock(gState.mutex);
            index = gState.chainsSeen++;
            if (gState.chainCount < kMaxChains) gState.chains[gState.chainCount++] = chain;
            if (!gState.firstWindow && window) gState.firstWindow = window;
        }
        if (index < kMaxChains)
            Logf(L"SCENEFEED_CARD chain %u: api=%hs window_class=%s %ux%u format=%hs effect=%hs buffers=%u flags=0x%X samples=%u "
                 L"scaling=%u at %.1fs", index, chain.api, chain.windowClass[0] ? chain.windowClass : L"-", chain.width, chain.height,
                FormatText(chain.format).c_str(), EffectName(chain.effect), chain.buffers, chain.flags, chain.samples, chain.scaling,
                ProcessSeconds());
        if (const HANDLE event = FirstChainEvent()) SetEvent(event);
    } catch (...) {}
}

void UpdateFacts(const Facts& facts) noexcept
{
    try {
        const uint64_t now = GetTickCount64();
        bool due = false;
        {
            std::lock_guard lock(gState.mutex);
            gState.facts.facts = facts;
            const char* strings[] = {facts.state, facts.seat, facts.rowsOnWordOf, facts.edges, facts.audit, facts.motion,
                facts.generatorLens, facts.taaRefused, facts.dlss, facts.dlssQuality, facts.dlssWhy, facts.resolutionWhy,
                facts.unityRuntime};
            for (size_t i = 0; i < std::size(strings); ++i) gState.facts.strings[i] = strings[i] ? strings[i] : "";
            if (!gState.haveFacts) { gState.haveFacts = true; gState.firstFactsMs = now; }
            const uint64_t wait = gState.reports ? kReportMs : kFirstReportMs;
            const uint64_t since = gState.reports ? gState.lastReportMs : gState.firstFactsMs;
            if (now - since >= wait) { due = true; gState.lastReportMs = now; ++gState.reports; }
        }
        FormatReport(due ? "every two minutes" : "the last state the feed reported", due);
    } catch (...) {}
}

bool RequestReport() noexcept
{
    {
        std::lock_guard lock(gState.mutex);
        if (!gState.card.ready && !gState.haveFacts) return false;
    }
    FormatReport("saved from the menu", true);
    return true;
}

engine_motion::Family MotionFamily() noexcept { return gMotionFamily.load(std::memory_order_acquire); }

Card Snapshot() noexcept
{
    Card card;
    try {
        std::lock_guard lock(gState.mutex);
        if (!gState.card.ready) return card;
        const fp::Verdict& v = gState.card.verdict;
        card.ready = true;
        card.tested = gState.card.tested;
        strncpy_s(card.engine, v.engine.empty() ? "Unknown" : fp::EngineDisplayName(v.engine), _TRUNCATE);
        strncpy_s(card.version, v.version.c_str(), _TRUNCATE);
        strncpy_s(card.confidence, fp::ConfidenceName(v.confidence), _TRUNCATE);
    } catch (...) {}
    return card;
}

std::string StatusJson()
{
    std::lock_guard lock(gState.mutex);
    if (!gState.card.ready) return {};
    const fp::Verdict& v = gState.card.verdict;
    StatusFields fields;
    fields.engine = v.engine.empty() ? "unknown" : v.engine;
    fields.engineName = v.engine.empty() ? "Unknown" : fp::EngineDisplayName(v.engine);
    fields.version = v.version;
    fields.flavour = v.flavour;
    fields.pipeline = v.pipeline;
    fields.confidence = fp::ConfidenceName(v.confidence);
    fields.tested = gState.card.tested;
    fields.store = gState.card.store;
    fields.wayIn = gState.card.wayIn;
    fields.api = gState.card.api;
    fields.feed = gState.wanted ? std::string("available") : std::string(gState.refusal);
    fields.swapChains = unsigned(gState.chainsSeen);
    return StatusText(fields);
}
}
