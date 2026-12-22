// SPDX-License-Identifier: MIT
// The version strings of a loaded module, from MFG-Unlocker 1.8.1's optiscaler_host.cpp (dashdogy, MIT).
#include "optiscaler_host.h"

#include <algorithm>
#include <cstdint>
#include <cstring>
#include <cwchar>

namespace optiscaler_host
{
namespace
{
bool ImageBounds(HMODULE module, const uint8_t*& base, uint32_t& size) noexcept
{
    base = reinterpret_cast<const uint8_t*>(module);
    size = 0;
    if (!base) return false;
    const auto* dos = reinterpret_cast<const IMAGE_DOS_HEADER*>(base);
    if (dos->e_magic != IMAGE_DOS_SIGNATURE || dos->e_lfanew <= 0
        || dos->e_lfanew > 0x1000) return false;
    const auto* nt = reinterpret_cast<const IMAGE_NT_HEADERS64*>(base + dos->e_lfanew);
    if (nt->Signature != IMAGE_NT_SIGNATURE
        || nt->OptionalHeader.Magic != IMAGE_NT_OPTIONAL_HDR64_MAGIC) return false;
    size = nt->OptionalHeader.SizeOfImage;
    return size > static_cast<uint32_t>(dos->e_lfanew) + sizeof(IMAGE_NT_HEADERS64);
}

bool Inside(uint32_t size, uint64_t offset, uint64_t bytes) noexcept
{
    return offset <= size && bytes <= size - offset;
}

// Resource directory: RT_VERSION -> first name -> first language.
bool FindVersionResource(HMODULE module, const uint8_t*& data, uint32_t& bytes) noexcept
{
    const uint8_t* base = nullptr;
    uint32_t size = 0;
    data = nullptr;
    bytes = 0;
    if (!ImageBounds(module, base, size)) return false;
    const auto* dos = reinterpret_cast<const IMAGE_DOS_HEADER*>(base);
    const auto* nt = reinterpret_cast<const IMAGE_NT_HEADERS64*>(base + dos->e_lfanew);
    if (nt->OptionalHeader.NumberOfRvaAndSizes <= IMAGE_DIRECTORY_ENTRY_RESOURCE) return false;
    const IMAGE_DATA_DIRECTORY directory =
        nt->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_RESOURCE];
    if (!directory.VirtualAddress || !directory.Size
        || !Inside(size, directory.VirtualAddress, directory.Size)) return false;
    const uint32_t rootOffset = directory.VirtualAddress;
    const uint32_t rootSize = directory.Size;

    auto entries = [&](uint32_t directoryOffset, const IMAGE_RESOURCE_DIRECTORY_ENTRY*& first,
                       uint32_t& count) noexcept -> bool {
        if (!Inside(rootSize, directoryOffset, sizeof(IMAGE_RESOURCE_DIRECTORY))) return false;
        const auto* dir = reinterpret_cast<const IMAGE_RESOURCE_DIRECTORY*>(
            base + rootOffset + directoryOffset);
        count = static_cast<uint32_t>(dir->NumberOfNamedEntries) + dir->NumberOfIdEntries;
        if (!count || !Inside(rootSize, directoryOffset + sizeof(IMAGE_RESOURCE_DIRECTORY),
                static_cast<uint64_t>(count) * sizeof(IMAGE_RESOURCE_DIRECTORY_ENTRY))) return false;
        first = reinterpret_cast<const IMAGE_RESOURCE_DIRECTORY_ENTRY*>(dir + 1);
        return true;
    };

    const IMAGE_RESOURCE_DIRECTORY_ENTRY* level = nullptr;
    uint32_t count = 0;
    if (!entries(0, level, count)) return false;
    const IMAGE_RESOURCE_DIRECTORY_ENTRY* type = nullptr;
    for (uint32_t i = 0; i < count; ++i)
        if (!level[i].NameIsString && level[i].Id == 16) { type = &level[i]; break; }
    if (!type || !type->DataIsDirectory) return false;
    if (!entries(type->OffsetToDirectory, level, count) || !level[0].DataIsDirectory) return false;
    if (!entries(level[0].OffsetToDirectory, level, count) || level[0].DataIsDirectory) return false;
    const uint32_t dataEntryOffset = level[0].OffsetToData;
    if (!Inside(rootSize, dataEntryOffset, sizeof(IMAGE_RESOURCE_DATA_ENTRY))) return false;
    const auto* entry = reinterpret_cast<const IMAGE_RESOURCE_DATA_ENTRY*>(
        base + rootOffset + dataEntryOffset);
    if (!entry->OffsetToData || entry->Size < 6 || entry->Size > 64 * 1024
        || !Inside(size, entry->OffsetToData, entry->Size)) return false;
    data = base + entry->OffsetToData;
    bytes = entry->Size;
    return true;
}

struct Node
{
    uint32_t length{};
    uint32_t valueLength{};
    uint32_t type{};
    const wchar_t* key{};
    size_t keyLength{};
    const uint8_t* value{};
    const uint8_t* children{};
    const uint8_t* end{};
};

const uint8_t* Align4(const uint8_t* origin, const uint8_t* p) noexcept
{
    const size_t offset = static_cast<size_t>(p - origin);
    return origin + ((offset + 3) & ~size_t{3});
}

bool ReadNode(const uint8_t* origin, const uint8_t* p, const uint8_t* limit, Node& node) noexcept
{
    if (p < origin || p + 6 > limit) return false;
    const auto* words = reinterpret_cast<const uint16_t*>(p);
    node.length = words[0];
    node.valueLength = words[1];
    node.type = words[2];
    if (node.length < 6 || p + node.length > limit) return false;
    node.end = p + node.length;
    node.key = reinterpret_cast<const wchar_t*>(p + 6);
    const size_t maxKey = static_cast<size_t>(node.end - (p + 6)) / sizeof(wchar_t);
    node.keyLength = wcsnlen(node.key, maxKey);
    if (node.keyLength == maxKey) return false;
    node.value = Align4(origin, p + 6 + (node.keyLength + 1) * sizeof(wchar_t));
    const size_t valueBytes = node.type == 1
        ? static_cast<size_t>(node.valueLength) * sizeof(wchar_t)
        : node.valueLength;
    if (node.value > node.end || valueBytes > static_cast<size_t>(node.end - node.value)) return false;
    node.children = Align4(origin, node.value + valueBytes);
    if (node.children > node.end) node.children = node.end;
    return true;
}

bool KeyIs(const Node& node, const wchar_t* key) noexcept
{
    const size_t length = wcslen(key);
    return node.keyLength == length && _wcsnicmp(node.key, key, length) == 0;
}

bool CopyString(const wchar_t* text, size_t available, wchar_t* output, size_t count) noexcept
{
    if (!output || !count) return false;
    const size_t length = wcsnlen(text, available);
    if (!length || length >= count) { output[0] = L'\0'; return false; }
    wmemcpy(output, text, length);
    output[length] = L'\0';
    return true;
}
}

bool ReadVersionString(HMODULE module, const wchar_t* key, wchar_t* output, size_t count) noexcept
{
    if (output && count) output[0] = L'\0';
    if (!key || !output || !count) return false;
    const uint8_t* data = nullptr;
    uint32_t bytes = 0;
    if (!FindVersionResource(module, data, bytes)) return false;
    const uint8_t* limit = data + bytes;
    Node root{};
    if (!ReadNode(data, data, limit, root) || !KeyIs(root, L"VS_VERSION_INFO")) return false;
    for (const uint8_t* p = root.children; p + 6 <= root.end;)
    {
        Node block{};
        if (!ReadNode(data, p, root.end, block)) return false;
        if (KeyIs(block, L"StringFileInfo"))
        {
            for (const uint8_t* t = block.children; t + 6 <= block.end;)
            {
                Node table{};
                if (!ReadNode(data, t, block.end, table)) return false;
                for (const uint8_t* s = table.children; s + 6 <= table.end;)
                {
                    Node string{};
                    if (!ReadNode(data, s, table.end, string)) return false;
                    if (KeyIs(string, key))
                        return CopyString(reinterpret_cast<const wchar_t*>(string.value),
                            static_cast<size_t>(string.end - string.value) / sizeof(wchar_t),
                            output, count);
                    s = Align4(data, string.end);
                }
                t = Align4(data, table.end);
            }
        }
        p = Align4(data, block.end);
    }
    return false;
}
}
