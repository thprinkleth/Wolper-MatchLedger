#pragma once

// The PE headers Windows' winnt.h describes, for reading the game's executable where there is no winnt.h (the
// browser viewer). Same layout and names, so code that walks a mapped image compiles on both.
#ifdef _WIN32
#include <windows.h>
#else
#include <cstdint>

using BYTE = std::uint8_t;
using WORD = std::uint16_t;
using DWORD = std::uint32_t;
using LONG = std::int32_t;
using ULONGLONG = std::uint64_t;

inline constexpr WORD IMAGE_DOS_SIGNATURE = 0x5A4D;
inline constexpr DWORD IMAGE_NT_SIGNATURE = 0x00004550;
inline constexpr WORD IMAGE_NT_OPTIONAL_HDR64_MAGIC = 0x20B;
inline constexpr DWORD IMAGE_SCN_MEM_EXECUTE = 0x20000000;

struct IMAGE_DOS_HEADER {
    WORD e_magic;
    WORD e_unused[29];
    LONG e_lfanew;
};

struct IMAGE_FILE_HEADER {
    WORD Machine;
    WORD NumberOfSections;
    DWORD TimeDateStamp;
    DWORD PointerToSymbolTable;
    DWORD NumberOfSymbols;
    WORD SizeOfOptionalHeader;
    WORD Characteristics;
};

struct IMAGE_OPTIONAL_HEADER64 {
    WORD Magic;
    BYTE Unused1[54];
    DWORD SizeOfImage;
    DWORD SizeOfHeaders;
    BYTE Unused2[176];
};

struct IMAGE_NT_HEADERS64 {
    DWORD Signature;
    IMAGE_FILE_HEADER FileHeader;
    IMAGE_OPTIONAL_HEADER64 OptionalHeader;
};

struct IMAGE_SECTION_HEADER {
    BYTE Name[8];
    union {
        DWORD PhysicalAddress;
        DWORD VirtualSize;
    } Misc;
    DWORD VirtualAddress;
    DWORD SizeOfRawData;
    DWORD PointerToRawData;
    DWORD PointerToRelocations;
    DWORD PointerToLinenumbers;
    WORD NumberOfRelocations;
    WORD NumberOfLinenumbers;
    DWORD Characteristics;
};

static_assert(sizeof(IMAGE_DOS_HEADER) == 64 && sizeof(IMAGE_FILE_HEADER) == 20 && sizeof(IMAGE_OPTIONAL_HEADER64) == 240 && sizeof(IMAGE_SECTION_HEADER) == 40);

#define IMAGE_FIRST_SECTION(nt) reinterpret_cast<const IMAGE_SECTION_HEADER*>(reinterpret_cast<const BYTE*>(nt) + 24 + (nt)->FileHeader.SizeOfOptionalHeader)
#endif
