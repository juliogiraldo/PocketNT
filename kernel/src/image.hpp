// PE images and section objects.
#pragma once
#include <functional>
#include <memory>
#include <string>
#include <vector>

#include "object.hpp"

namespace pn {

constexpr u16 IMAGE_FILE_MACHINE_ARM64 = 0xAA64;
constexpr u16 IMAGE_FILE_MACHINE_AMD64 = 0x8664;
constexpr u16 IMAGE_FILE_MACHINE_I386 = 0x14C;
constexpr u16 IMAGE_FILE_DLL = 0x2000;

struct ImageInfo {
    u16 machine = 0;
    u16 characteristics = 0;
    u64 image_base = 0;
    u32 size_of_image = 0;
    u32 size_of_headers = 0;
    u32 entry_rva = 0;
    u16 subsystem = 0;
    u16 dll_characteristics = 0;
    u16 subsystem_major = 0, subsystem_minor = 0;
    u16 os_major = 0, os_minor = 0;
    u64 stack_reserve = 0, stack_commit = 0;
    u32 loader_flags = 0;
    u32 checksum = 0;
    u32 file_size = 0;
    bool contains_code = false;
    u32 reloc_rva = 0, reloc_size = 0;
    u32 functions_rva = 0, functions_size = 0;  // the exception directory
    struct Sec {
        char name[9];
        u32 va, vsize, raw_off, raw_size, chars;
    };
    std::vector<Sec> sections;
    // .NET code for any CPU: a 32-bit header, but no machine code. The loader in ntdll and the runtime do the rest.
    bool il_only = false;
    bool wide = true;  // PE32+; else the header has 32-bit fields
    bool x86() const { return !wide && !il_only; }
    // A file with two views, x64 as it is on disk and ARM64 with these changes made (ARM64X).
    struct Change {
        u32 rva;
        u8 size;
        bool add;   // to the 32-bit value there; else the bytes themselves
        u64 value;
    };
    std::vector<Change> changes;
    bool runs() const;
};

// SECTION_IMAGE_INFORMATION
struct SectionImageInformation {
    u64 TransferAddress;
    u32 ZeroBits;
    u32 pad;
    u64 MaximumStackSize;
    u64 CommittedStackSize;
    u32 SubSystemType;
    u16 SubSystemMinorVersion;
    u16 SubSystemMajorVersion;
    u16 MinorOperatingSystemVersion;
    u16 MajorOperatingSystemVersion;
    u16 ImageCharacteristics;
    u16 DllCharacteristics;
    u16 Machine;
    u8 ImageContainsCode;
    u8 ImageFlags;
    u32 LoaderFlags;
    u32 ImageFileSize;
    u32 CheckSum;
};
static_assert(sizeof(SectionImageInformation) == 0x40);

// SECTION_MAP_READ and the like: what the generic rights are for sections.
inline constexpr u32 kSectionRights[4] = {0x20005, 0x20002, 0x20008, 0xF001F};

struct Section : Object {
    Section() : Object(ObjType::Section) {}
    ~Section() override;
    bool image = false;
    u64 size = 0;
    u32 prot = 0;    // section page protection
    u32 attrs = 0;   // SEC_* flags
    int fd = -1;     // image: source file; data: memfd or file
    u64 fd_base = 0; // where in it the section starts
    ImageInfo img;
    std::string host_path;
    std::u16string nt_path;  // for images: \??\C:\... of the file
    void use_file(int file);  // takes it for its own; `image` is set already
};
int reopen_file(int fd);  // an open file of its own for fd's file: what it is marked with ends with it

// ---- x64 programs ---------------------------------------------------------------------------
// Windows brings their translator, xtajit64.dll; docs/architecture.md says what the kernel does for it. In the process of such
// a program system DLLs run in their x64 view, which is ARM64 code with x64's calling convention. The names of the fields are
// those in ntdll's public type information.
constexpr u32 kPebEcCodeBitMap = 0x368, kPebChpeV2ProcessInfo = 0x338, kTebChpeV2CpuAreaInfo = 0x1788;
extern bool g_ec;                                // this is one
bool x64_allowed();                              // the translator is there
void ec_mark(u64 at, u64 size, bool native);     // in the map of what is ARM64 code
void ec_mark_image(u64 base);
bool ec_native(u64 at);
extern u64 g_translator, g_translator_end;  // where xtajit64 is

// ---- x86 programs ---------------------------------------------------------------------------
// Windows runs them in a 64-bit process: its wow64.dll turns their system calls into 64-bit ones, and xtajit.dll translates
// their code. The kernel makes the process as they expect it: two ntdlls, two PEBs, and two TEBs and stacks for each thread,
// with what the program can see below 2 GB.
extern bool g_wow;       // this is one
extern u64 g_peb32;
constexpr u64 kTeb32 = 0x2000;  // from the 64-bit TEB
bool x86_allowed();      // wow64.dll, the translator and the 32-bit DLLs are there
constexpr u64 kLow2G = 0x7FFEFFFF;  // as zero_bits: a mask of the addresses
NTSTATUS read_image_info(int fd, ImageInfo& out);
// Processes share the images of installed programs, by copies next to the root. tidy: throw away the outdated ones.
void images_init(const std::string& root, bool tidy);
// Maps an image section. base is in-out (0 = preferred base, then anywhere).
NTSTATUS map_image(const std::shared_ptr<Section>& sec, u64& base);
SectionImageInformation image_information(const ImageInfo& img);

u64 pe_export(u64 base, const char* name);
void pe_exports(u64 base, const std::function<void(const char* name, u64 va)>& fn);
// The raw bytes of a named section of a file on disk, e.g. ".apiset".
std::vector<u8> pe_section_bytes(const std::string& host_path, const char* section);

}  // namespace pn
