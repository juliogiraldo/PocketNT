// Process creation: everything the Windows kernel prepares before the first instruction of
// ntdll!LdrInitializeThunk runs.
#include "boot.hpp"
#include "console.hpp"
#include "registry.hpp"
#include "oldcpu.hpp"
#include "spawn.hpp"

#include <filesystem>
#include <asm/hwcap.h>
#include <fcntl.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <time.h>
#include <unistd.h>

#include <algorithm>
#include <thread>

#include "file.hpp"
#include "fs.hpp"
#include "image.hpp"
#include "debug.hpp"
#include "ke.hpp"
#include "log.hpp"
#include "nt/accounts.hpp"
#include "timezone.hpp"
#include "nt/token.hpp"
#include "syscall.hpp"
#include "vm.hpp"

namespace pn {

BootConfig g_config;

// ---- KUSER_SHARED_DATA --------------------------------------------------------------------

namespace kusd {
constexpr u32 TickCountMultiplier = 0x004, InterruptTime = 0x008, SystemTime = 0x014,
              TimeZoneBias = 0x020, TimeZoneId = 0x240, ImageNumberLow = 0x02C, ImageNumberHigh = 0x02E, NtSystemRoot = 0x030, NtBuildNumber = 0x260,
              NtProductType = 0x264, ProductTypeIsValid = 0x268, NativeProcessorArchitecture = 0x26A,
              NtMajorVersion = 0x26C, NtMinorVersion = 0x270, ProcessorFeatures = 0x274, SuiteMask = 0x2D0,
              ActiveConsoleId = 0x2D8, CyclesPerYield = 0x2D6, NumberOfPhysicalPages = 0x2E8, QpcFrequency = 0x300, TickCount = 0x320,
              Cookie = 0x330, ActiveProcessorCount = 0x3C0, ActiveGroupCount = 0x3C4,
              QpcBypassEnabled = 0x3C6, QpcShift = 0x3C7;
}

static u8* g_kusd_rw = nullptr;  // the kernel's writable alias of the shared page

constexpr u64 kEpochDelta = 116444736000000000ull;  // 1601-01-01 to 1970-01-01 in 100 ns

static u64 now_100ns(clockid_t clk) {
    timespec ts;
    clock_gettime(clk, &ts);
    return static_cast<u64>(ts.tv_sec) * 10000000ull + ts.tv_nsec / 100;
}

u64 system_time_100ns() { return now_100ns(CLOCK_REALTIME) + kEpochDelta; }
u64 interrupt_time_100ns() { return now_100ns(CLOCK_BOOTTIME); }

static void put_ksystem_time(u8* at, u64 v) {
    // Readers retry until High1Time == High2Time.
    auto* p = reinterpret_cast<volatile u32*>(at);
    p[2] = static_cast<u32>(v >> 32);
    __atomic_thread_fence(__ATOMIC_RELEASE);
    p[0] = static_cast<u32>(v);
    __atomic_thread_fence(__ATOMIC_RELEASE);
    p[1] = static_cast<u32>(v >> 32);
}

static void update_kusd() {
    u64 it = interrupt_time_100ns();
    put_ksystem_time(g_kusd_rw + kusd::InterruptTime, it);
    put_ksystem_time(g_kusd_rw + kusd::SystemTime, system_time_100ns());
    // TickCount counts 15.625 ms ticks; TickCountMultiplier scales them to milliseconds.
    u64 ticks = it / 156250;
    put_ksystem_time(g_kusd_rw + kusd::TickCount, ticks);
}

static void update_timezone() {
    u32 id;
    put_ksystem_time(g_kusd_rw + kusd::TimeZoneBias, static_cast<u64>(timezone_bias(id)));
    *reinterpret_cast<u32*>(g_kusd_rw + kusd::TimeZoneId) = id;
}

// One page for the whole session, so that only one thread has to keep the time in it.
static void map_kusd() {
    void* p = mmap(nullptr, kPage, PROT_READ | PROT_WRITE, MAP_SHARED, win32k::kTimeFd, 0);
    if (p == MAP_FAILED) fatal("cannot map the time: %s", strerror(errno));
    g_kusd_rw = static_cast<u8*>(p);
}

void keep_time(const std::atomic<u32>& microseconds) {
    map_kusd();
    for (;;) {
        update_kusd();
        usleep(microseconds);
    }
}

// Every process writes the same here, but for the cookie.
static void setup_kusd() {
    const int fd = win32k::kTimeFd;
    map_kusd();
    u64 at = kUserSharedData;
    auto map = [&] { return nt_success(AddressSpace::get().map_view(at, kPage, MEM_PRIVATE, PAGE_READONLY, fd, 0, true, nullptr)); };
    if (!map()) {
        // On a tablet of Huawei's something is there already. What is only kept, and not used, makes room.
        const int why = errno;
        bool kept = false;
        if (FILE* f = std::fopen("/proc/self/maps", "re")) {
            char line[512];
            unsigned long long a, b;
            char how[8];
            while (std::fgets(line, sizeof line, f)) {
                if (std::sscanf(line, "%llx-%llx %7s", &a, &b, how) != 3 || a >= 1ull << 32) continue;
                PN_INFO("[vm] there already: %.*s", static_cast<int>(std::strcspn(line, "\n")), line);
                kept |= a <= at && at + kPage <= b && !std::strncmp(how, "---", 3);
            }
            std::fclose(f);
        }
        if (!kept || munmap(reinterpret_cast<void*>(at), kPage) != 0 || !map())
            fatal("cannot map KUSER_SHARED_DATA at 0x7FFE0000: %s", strerror(why));
    }

    u8* k = g_kusd_rw;
    *reinterpret_cast<u32*>(k + kusd::TickCountMultiplier) = 0x0FA00000;
    *reinterpret_cast<u16*>(k + kusd::ImageNumberLow) = 0xAA64;
    *reinterpret_cast<u16*>(k + kusd::ImageNumberHigh) = 0xAA64;
    const char16_t* root = u"C:\\Windows";
    std::memcpy(k + kusd::NtSystemRoot, root, 2 * std::char_traits<char16_t>::length(root));
    *reinterpret_cast<u32*>(k + kusd::NtBuildNumber) = g_config.build;
    *reinterpret_cast<u32*>(k + kusd::NtProductType) = 1;  // NtProductWinNt
    k[kusd::ProductTypeIsValid] = 1;
    *reinterpret_cast<u16*>(k + kusd::NativeProcessorArchitecture) = 12;  // PROCESSOR_ARCHITECTURE_ARM64
    *reinterpret_cast<u32*>(k + kusd::NtMajorVersion) = 10;
    *reinterpret_cast<u32*>(k + kusd::NtMinorVersion) = 0;
    // PF_* feature flags: those of every ARM64 processor, and those Linux says this one has. JavaScript engines
    // write FJCVTZS where flag 44 is set, and a processor before ARMv8.3 ends the program there.
    for (int f : {2, 12, 19, 23, 25, 26, 27, 29}) k[kusd::ProcessorFeatures + f] = 1;
    const unsigned long has = processor_features(), crypto = HWCAP_AES | HWCAP_PMULL | HWCAP_SHA1 | HWCAP_SHA2;
    const struct { int flag; unsigned long needs; } optional[] = {
        {30, crypto}, {31, HWCAP_CRC32}, {34, HWCAP_ATOMICS}, {43, HWCAP_ASIMDDP}, {44, HWCAP_JSCVT}, {45, HWCAP_LRCPC}};
    for (auto& f : optional) k[kusd::ProcessorFeatures + f.flag] = (has & f.needs) == f.needs;
    *reinterpret_cast<u32*>(k + kusd::SuiteMask) = 0x110;  // single user terminal server
    *reinterpret_cast<u32*>(k + kusd::ActiveConsoleId) = 1;
    // Spin-wait backoff divides by this; Windows measures it at boot.
    *reinterpret_cast<u16*>(k + kusd::CyclesPerYield) = 10;
    *reinterpret_cast<u32*>(k + kusd::NumberOfPhysicalPages) =
        static_cast<u32>(sysconf(_SC_PHYS_PAGES) * (sysconf(_SC_PAGESIZE) / 4096));
    // Programs ask for the performance counter thousands of times a second: ntdll reads the processor's own, without a
    // system call, where this says so. QpcBias stays 0.
    *reinterpret_cast<u64*>(k + kusd::QpcFrequency) = performance_frequency();
    k[kusd::QpcShift] = 0;
    k[kusd::QpcBypassEnabled] = counter_frequency() != 0;
    u32 none = 0;
    __atomic_compare_exchange_n(reinterpret_cast<u32*>(k + kusd::Cookie), &none,
                                static_cast<u32>(now_100ns(CLOCK_MONOTONIC) * 2654435761u) | 1, false, __ATOMIC_SEQ_CST,
                                __ATOMIC_SEQ_CST);
    *reinterpret_cast<u32*>(k + kusd::ActiveProcessorCount) = g_config.cpus;
    k[kusd::ActiveGroupCount] = 1;
    update_kusd();
    std::thread([] {
        for (;; sleep(60)) update_timezone();  // daylight saving time may begin or end
    }).detach();
}

// ---- helpers ------------------------------------------------------------------------------

static VmPlacement low_if_x86() {
    VmPlacement where{};
    if (g_wow) where.zero_bits = kLow2G;
    return where;
}

static u64 alloc_guest(u64 size, u32 prot = PAGE_READWRITE) {
    u64 base = 0, sz = size;
    if (!nt_success(AddressSpace::get().allocate(base, sz, MEM_RESERVE | MEM_COMMIT, prot, low_if_x86()))) fatal("out of memory");
    return base;
}

static u64 load_file_readonly(const std::string& host, u64* size_out = nullptr) {
    int fd = ::open(host.c_str(), O_RDONLY | O_CLOEXEC);
    if (fd < 0) return 0;
    struct stat sb;
    fstat(fd, &sb);
    u64 base = alloc_guest(std::max<u64>(sb.st_size, 1));
    u64 off = 0;
    while (off < static_cast<u64>(sb.st_size)) {
        ssize_t n = pread(fd, gp<void>(base + off), sb.st_size - off, off);
        if (n <= 0) break;
        off += n;
    }
    close(fd);
    u64 b = base, s = std::max<u64>(sb.st_size, 1);
    u32 old;
    AddressSpace::get().protect(b, s, PAGE_READONLY, old);
    if (size_out) *size_out = sb.st_size;
    return base;
}

static std::string system32_file(const char* name) {
    ResolvedPath rp;
    resolve_nt_path(u"\\??\\C:\\Windows\\System32\\" + widen(name), rp);
    return rp.exists ? rp.host : std::string();
}

static void put_ustr(u64 at, u64& pool, const std::u16string& s) {
    auto* us = gp<UnicodeString>(at);
    us->Length = static_cast<u16>(s.size() * 2);
    us->MaximumLength = static_cast<u16>(s.size() * 2 + 2);
    us->Buffer = pool;
    std::memcpy(gp<void>(pool), s.data(), s.size() * 2);
    *gp<char16_t>(pool + s.size() * 2) = 0;
    pool += align_up(s.size() * 2 + 2, 8);
}

std::shared_ptr<Section> open_image_section(const std::u16string& nt_path, NTSTATUS& status) {
    ResolvedPath rp;
    status = resolve_nt_path(nt_path, rp);
    if (!nt_success(status)) return nullptr;
    if (!rp.exists) {
        status = st::OBJECT_NAME_NOT_FOUND;
        return nullptr;
    }
    int fd = ::open(rp.host.c_str(), O_RDONLY | O_CLOEXEC);
    if (fd < 0) {
        status = st::ACCESS_DENIED;
        return nullptr;
    }
    auto sec = std::make_shared<Section>();
    sec->image = true;
    sec->use_file(fd);
    sec->host_path = rp.host;
    sec->nt_path = nt_path;
    sec->attrs = SEC_IMAGE;
    sec->prot = PAGE_EXECUTE_WRITECOPY;
    status = read_image_info(fd, sec->img);
    if (!nt_success(status)) return nullptr;
    sec->size = sec->img.size_of_image;
    return sec;
}

// ---- threads ------------------------------------------------------------------------------

namespace teb {
constexpr u32 ExceptionList = 0x0, StackBase = 0x8, StackLimit = 0x10, Self = 0x30, ClientId = 0x40,
              Peb = 0x60, CurrentLocale = 0x108, ActivationStack = 0x290, ActivationContextStackPointer = 0x2C8,
              GdiTebBatch = 0x2F0, RealClientId = 0x7D8, StaticUnicodeString = 0x1258, StaticUnicodeBuffer = 0x1268,
              DeallocationStack = 0x1478, SameTebFlags = 0x17EE;
}

// RTL_USER_PROCESS_PARAMETERS for an x86 program: the same as `pp`, with 32-bit fields and its own strings and environment.
static u64 x86_parameters(u64 pp) {
    // The strings: where they are in the one and the other.
    static constexpr u32 kStrings[][2] = {{0x38, 0x24}, {0x50, 0x30}, {0x60, 0x38}, {0x70, 0x40}, {0xB0, 0x70}, {0xC0, 0x78},
                                          {0xD0, 0x80}, {0xE0, 0x88}, {0x410, 0x2A4}, {0x420, 0x2AC}};
    constexpr u32 kSize = 0x400;  // more than public headers have: newer versions look at fields after 0x2C0
    const u64 env = *gp<u64>(pp + 0x80), env_size = env ? *gp<u64>(pp + 0x3F0) : 0;
    u64 size = kSize;
    for (auto& f : kStrings) size += align_up(gp<UnicodeString>(pp + f[0])->MaximumLength, 8);
    const u64 q = alloc_guest(size);
    auto from = [&](u32 off) { return *gp<u32>(pp + off); };
    auto at = [&](u32 off) -> u32& { return *gp<u32>(q + off); };
    at(0x0) = at(0x4) = static_cast<u32>(size);
    at(0x8) = from(0x8), at(0xC) = from(0xC);
    // Handles, ConsoleFlags; what follows is the same from StartingX to ShowWindowFlags.
    at(0x10) = from(0x10), at(0x14) = from(0x18), at(0x18) = from(0x20), at(0x1C) = from(0x28), at(0x20) = from(0x30), at(0x2C) = from(0x48);
    std::memcpy(gp<void>(q + 0x4C), gp<void>(pp + 0x88), 0x24);
    at(0x29C) = from(0x408), at(0x2A0) = from(0x40C);  // ProcessGroupId, LoaderThreads
    u64 to = q + kSize;
    for (auto& f : kStrings) {
        const auto* us = gp<UnicodeString>(pp + f[0]);
        if (!us->Buffer) continue;
        *gp<u16>(q + f[1]) = us->Length, *gp<u16>(q + f[1] + 2) = us->MaximumLength;
        at(f[1] + 4) = static_cast<u32>(to);
        std::memcpy(gp<void>(to), gp<void>(us->Buffer), us->MaximumLength);
        to += align_up(us->MaximumLength, 8);
    }
    if (env_size) {
        const u64 e = alloc_guest(env_size);
        std::memcpy(gp<void>(e), gp<void>(env), env_size);
        at(0x48) = static_cast<u32>(e), at(0x290) = static_cast<u32>(env_size);
    }
    return q;
}

// What a thread of an x86 program has besides: the 32-bit TEB after the other one, its own stack, and its registers at the top
// of the 64-bit stack, where wow64.dll looks for them (TLS slot 1). The names are those of the public type information.
static NTSTATUS setup_x86_thread(Thread* th, u64 reserve, u64& top) {
    const u64 t = th->teb, t32 = t + kTeb32;
    auto at = [&](u32 off) -> u32& { return *gp<u32>(t32 + off); };
    u64 sb = 0, ss = align_up(reserve ? reserve : 1 << 20, kAllocationGranularity);
    NTSTATUS s = AddressSpace::get().allocate(sb, ss, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE, low_if_x86());
    if (!nt_success(s)) return s;
    std::memset(gp<void>(t32), 0, 0x2000);  // it is 0x1038 bytes, and something is read behind it
    at(0x0) = ~0u;                              // ExceptionList: none
    at(0x4) = static_cast<u32>(sb + ss);        // StackBase
    at(0x8) = static_cast<u32>(sb);             // StackLimit
    at(0x18) = static_cast<u32>(t32);           // Self
    at(0x20) = at(0x6B4) = static_cast<u32>(process().pid);
    at(0x24) = at(0x6B8) = static_cast<u32>(th->tid);
    at(0x30) = static_cast<u32>(g_peb32);
    at(0xC4) = g_config.lcid;
    const u32 stack = static_cast<u32>(t32 + 0x1AC);  // ActivationStack; the pointer to it is before it
    at(0x1A8) = stack;
    at(0x1B0) = at(0x1B4) = stack + 4;          // FrameListCache: an empty list
    at(0x1AC + 0xC) = 2;
    at(0x1D4) = 0x4D8 / 4;                      // GdiTebBatch.Offset: full
    *gp<u16>(t32 + 0xBFA) = 261 * 2;            // StaticUnicodeString
    at(0xBFC) = static_cast<u32>(t32 + 0xC00);
    at(0xE0C) = static_cast<u32>(sb);           // DeallocationStack
    at(0xF70) = static_cast<u32>(t);            // GdiBatchCount: the 64-bit TEB
    at(0xFDC) = static_cast<u32>(-kTeb32);      // WowTebOffset
    *gp<u64>(t + teb::ExceptionList) = t32;
    *gp<i32>(t + 0x180C) = kTeb32;              // WowTebOffset
    // WOW64_CPURESERVED {Flags, Machine}, and the x86 CONTEXT after it. wow64.dll writes behind that too: a CONTEXT_EX and the
    // extended state have their place there.
    constexpr u32 kContext = 0x2CC, kExtended = 0x800;
    top = align_down(top - 4 - kContext - kExtended, 16);
    std::memset(gp<void>(top), 0, 4 + kContext + kExtended);
    *gp<u16>(top + 2) = IMAGE_FILE_MACHINE_I386;
    *gp<u64>(t + 0x1480 + 8) = top;
    auto reg = [&](u32 off) -> u32& { return *gp<u32>(top + 4 + off); };
    reg(0x0) = 0x1003F;                         // CONTEXT_i386, all of it
    reg(0x1C) = 0x27F, reg(0x24) = 0xFFFF;      // FloatSave: control and tag words
    reg(0x8C) = 0x2B, reg(0x90) = 0x53, reg(0x94) = 0x2B, reg(0x98) = 0x2B, reg(0xBC) = 0x23, reg(0xC8) = 0x2B;
    reg(0xA4) = static_cast<u32>(th->param);    // Ebx
    reg(0xB0) = static_cast<u32>(th->start);    // Eax
    reg(0xB8) = static_cast<u32>(g_ntdll32.RtlUserThreadStart);
    reg(0xC0) = 0x202;
    reg(0xC4) = static_cast<u32>(sb + ss - 0x10);
    reg(0xCC) = 0x27F, reg(0xCC + 0x18) = 0x1F80;  // ExtendedRegisters: FCW, MXCSR
    th->stack32 = sb;
    return st::SUCCESS;
}

NTSTATUS setup_thread_memory(Thread* th, u64 reserve, u64 commit) {
    (void)commit;
    auto& as = AddressSpace::get();
    const u64 reserve32 = reserve;
    if (g_wow) reserve = 0x40000;
    u64 t = 0, ts = g_wow ? 0x4000 : 0x2000;
    NTSTATUS s = as.allocate(t, ts, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE, low_if_x86());
    if (!nt_success(s)) return s;
    if (!reserve) reserve = 1 << 20;
    reserve = align_up(reserve, kAllocationGranularity);
    u64 sb = 0, ss = reserve;
    s = as.allocate(sb, ss, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE, low_if_x86());
    if (!nt_success(s)) return s;
    th->teb = t;
    th->stack_alloc = sb;
    th->stack_base = sb + ss;

    std::memset(gp<void>(t), 0, 0x2000);
    *gp<u64>(t + teb::ExceptionList) = 0;
    *gp<u64>(t + teb::StackBase) = sb + ss;
    *gp<u64>(t + teb::StackLimit) = sb;
    *gp<u64>(t + teb::Self) = t;
    *gp<u64>(t + teb::ClientId) = process().pid;
    *gp<u64>(t + teb::ClientId + 8) = th->tid;
    *gp<u64>(t + teb::RealClientId) = process().pid;
    *gp<u64>(t + teb::RealClientId + 8) = th->tid;
    *gp<u64>(t + teb::Peb) = process().peb;
    *gp<u32>(t + teb::CurrentLocale) = g_config.lcid;
    *gp<u64>(t + teb::ActivationContextStackPointer) = t + teb::ActivationStack;
    u64 cache = t + teb::ActivationStack + 8;  // FrameListCache: an empty list
    *gp<u64>(cache) = cache;
    *gp<u64>(cache + 8) = cache;
    // GdiTebBatch.Offset: a full batch. gdi32 then calls the kernel for every operation, where
    // otherwise it would leave some in the TEB for the kernel to play back at the next call.
    *gp<u32>(t + teb::GdiTebBatch) = 0x4D8;
    // Flags: the stack lives in the TEB, so thread exit must not hand it to RtlFreeHeap.
    *gp<u32>(t + teb::ActivationStack + 0x18) = 2;
    auto* us = gp<UnicodeString>(t + teb::StaticUnicodeString);
    us->Length = 0;
    us->MaximumLength = 261 * 2;
    us->Buffer = t + teb::StaticUnicodeBuffer;
    *gp<u64>(t + teb::DeallocationStack) = sb;
    if (g_ec) {  // CHPEV2_CPUAREA_INFO, the x64 context, the doorbell, and the translator's own stack
        const u64 area = alloc_guest(0x43000), stack = area + 0x3000;
        *gp<u64>(area + 8) = stack + 0x40000;
        *gp<u64>(area + 0x10) = stack;
        *gp<u64>(area + 0x18) = area + 0x1000;
        *gp<u64>(area + 0x20) = area + 0x2000;
        *gp<u64>(t + kTebChpeV2CpuAreaInfo) = area;
    }
    if (g_wow) return setup_x86_thread(th, reserve32, th->stack_base);
    return st::SUCCESS;
}

// ---- the process --------------------------------------------------------------------------

static std::u16string quote_arg(const std::u16string& a) {
    if (!a.empty() && a.find_first_of(u" \t\"") == std::u16string::npos) return a;
    std::u16string o = u"\"";
    size_t bs = 0;
    for (char16_t c : a) {
        if (c == u'\\') {
            ++bs;
            continue;
        }
        if (c == u'"') o.append(bs * 2 + 1, u'\\');
        else o.append(bs, u'\\');
        bs = 0;
        o += c;
    }
    o.append(bs * 2, u'\\');
    return o + u"\"";
}

// Takes the variables a key of the registry keeps, as a logon does: a path adds to the one before it.
static void registry_environment(std::vector<std::u16string>& env, const std::u16string& path) {
    auto name_of = [](const std::u16string& s) { return upcase(s.substr(0, s.find(u'='))); };
    auto find = [&](const std::u16string& name) {
        return std::find_if(env.begin(), env.end(), [&](auto& s) { return name_of(s) == upcase(name); });
    };
    RegistryLock lk;
    std::shared_ptr<RegNode> key;
    if (!nt_success(reg_open(path, false, key))) return;
    reg_load(*key);
    for (const RegValue& v : key->values) {
        std::u16string name = upcase(v.name);
        // Those are the user's own, not the system account's.
        if (name == u"USERNAME" || name == u"TEMP" || name == u"TMP" || name == u"PROCESSOR_ARCHITECTURE") continue;
        if (v.type != reg::REG_SZ && v.type != reg::REG_EXPAND_SZ) continue;
        std::u16string raw(reinterpret_cast<const char16_t*>(v.data.data()), v.data.size() / 2), text;
        raw.resize(std::min(raw.size(), raw.find(u'\0')));
        for (size_t i = 0; i < raw.size(); ++i) {
            size_t end = raw[i] == u'%' ? raw.find(u'%', i + 1) : std::u16string::npos;
            auto it = end == std::u16string::npos ? env.end() : find(raw.substr(i + 1, end - i - 1));
            if (v.type != reg::REG_EXPAND_SZ || it == env.end()) {
                text += raw[i];
                continue;
            }
            text += it->substr(it->find(u'=') + 1);
            i = end;
        }
        auto it = find(v.name);
        if (it == env.end()) env.push_back(v.name + u"=" + text);
        else if (name != u"PATH") *it = v.name + u"=" + text;
        else if (it->back() == u'=' || it->back() == u';') *it += text;
        else *it += u";" + text;
    }
}

static std::vector<std::u16string> default_environment() {
    std::string cpus = std::to_string(g_config.cpus);
    std::vector<std::string> e = {
        "ALLUSERSPROFILE=C:\\ProgramData",
        "APPDATA=C:\\Users\\user\\AppData\\Roaming",
        "CommonProgramFiles=C:\\Program Files\\Common Files",
        "CommonProgramFiles(x86)=C:\\Program Files (x86)\\Common Files",
        "CommonProgramW6432=C:\\Program Files\\Common Files",
        "COMPUTERNAME=POCKETNT",
        "ComSpec=C:\\Windows\\system32\\cmd.exe",
        "HOMEDRIVE=C:",
        "HOMEPATH=\\Users\\user",
        "LOCALAPPDATA=C:\\Users\\user\\AppData\\Local",
        "NUMBER_OF_PROCESSORS=" + cpus,
        "OS=Windows_NT",
        "Path=",
        "PATHEXT=.COM;.EXE;.BAT;.CMD",
        "PROCESSOR_ARCHITECTURE=ARM64",
        "ProgramData=C:\\ProgramData",
        "ProgramFiles=C:\\Program Files",
        "ProgramFiles(x86)=C:\\Program Files (x86)",
        "ProgramW6432=C:\\Program Files",
        "PUBLIC=C:\\Users\\Public",
        "SystemDrive=C:",
        "SystemRoot=C:\\Windows",
        "TEMP=C:\\Users\\user\\AppData\\Local\\Temp",
        "TMP=C:\\Users\\user\\AppData\\Local\\Temp",
        "USERDOMAIN=POCKETNT",
        "USERNAME=user",
        "USERPROFILE=C:\\Users\\user",
        "windir=C:\\Windows",
    };
    std::vector<std::u16string> out;
    for (auto& s : e) out.push_back(widen(s));
    registry_environment(out, u"\\REGISTRY\\MACHINE\\SYSTEM\\CurrentControlSet\\Control\\Session Manager\\Environment");
    registry_environment(out, u"\\REGISTRY\\USER\\S-1-5-21-1385281523-3014575127-2380912836-1000\\Environment");
    for (auto& s : out)
        if (s == u"Path=") s = u"Path=C:\\Windows\\system32;C:\\Windows";
    return out;
}

// RTL_USER_PROCESS_PARAMETERS offsets.
namespace upp {
constexpr u32 MaximumLength = 0x0, Length = 0x4, Flags = 0x8, ConsoleHandle = 0x10,
              StandardInput = 0x20, StandardOutput = 0x28, StandardError = 0x30, CurrentDirectory = 0x38,
              CurrentDirectoryHandle = 0x48, DllPath = 0x50, ImagePathName = 0x60, CommandLine = 0x70,
              Environment = 0x80, StartingX = 0x88, ShowWindowFlags = 0xA8, WindowTitle = 0xB0, DesktopInfo = 0xC0,
              ShellInfo = 0xD0, RuntimeData = 0xE0, EnvironmentSize = 0x3F0, Size = 0x448;
}

// PEB offsets.
namespace peb {
constexpr u32 Mutant = 0x8, ImageBaseAddress = 0x10, ProcessParameters = 0x20, ApiSetMap = 0x68,
              AnsiCodePageData = 0xA0, OemCodePageData = 0xA8, UnicodeCaseTableData = 0xB0,
              NumberOfProcessors = 0xB8, CriticalSectionTimeout = 0xC0, HeapSegmentReserve = 0xC8,
              HeapSegmentCommit = 0xD0, HeapDeCommitTotalFreeThreshold = 0xD8,
              HeapDeCommitFreeBlockThreshold = 0xE0, MaximumNumberOfHeaps = 0xEC, ProcessHeaps = 0xF0,
              OSMajorVersion = 0x118, OSMinorVersion = 0x11C, OSBuildNumber = 0x120, OSPlatformId = 0x124,
              ImageSubsystem = 0x128, ImageSubsystemMajorVersion = 0x12C, ImageSubsystemMinorVersion = 0x130,
              ActiveProcessAffinityMask = 0x138, SessionId = 0x2C0, ActivationContextData = 0x2F8;
constexpr u32 kHeapsArray = 0x800;
}

std::u16string command_line(const std::vector<std::u16string>& argv) {
    std::u16string line;
    for (size_t i = 0; i < argv.size(); ++i) {
        if (i) line += u' ';
        line += quote_arg(argv[i]);
    }
    return line;
}

// The process's handles: a child takes over the ones its parent passed, at the same values.
static void install_inherited(const BootSpec& spec) {
    std::vector<int> fds;
    for (auto& h : spec.handles)
        if (h.fd >= 0) {
            if (fds.size() <= static_cast<size_t>(h.fd)) fds.resize(static_cast<size_t>(h.fd) + 1, -1);
            fds[static_cast<size_t>(h.fd)] = kChildFirstInheritedFd + h.fd;
        }
    for (auto& h : spec.handles) {
        auto o = ke::decode_object(h, fds);
        if (!o || !handles().insert_at(h.value, o, h.access, h.attributes))
            PN_INFO("[boot] inherited handle %llx is taken or gone", (unsigned long long)h.value);
    }
}

// Android allows all apps together 32 processes of this kind, and a browser alone makes a dozen. What Chromium does on a phone
// with little memory is asked for here: services within the browser, no page in waiting, and pages that share processes from
// a few on. Pages of different sites stay apart as before. Whoever chooses features themselves has their way.
// Gives the command line back, with that in it.
static std::u16string fewer_processes(const std::u16string& image, const std::u16string& line) {
    const std::u16string name = upcase(image.substr(image.rfind(u'\\') + 1));
    if ((name != u"MSEDGE.EXE" && name != u"CHROME.EXE") || line.find(u"--type=") != line.npos || line.find(u"able-features") != line.npos ||
        line.find(u"--renderer-process-limit") != line.npos)
        return line;
    // After the program: what follows --single-argument is an address, whatever it is.
    size_t at = line.rfind(u'"', 0) == 0 ? line.find(u'"', 1) : line.find(u' ');
    at = at == line.npos ? line.size() : at + (line[at] == u'"');
    return line.substr(0, at) + u" --renderer-process-limit=3 --enable-features=NetworkServiceInProcess2 --disable-features=RendererAppContainer,"
           u"SpareRendererForSitePerProcess,AudioServiceOutOfProcess,StorageServiceOutOfProcess,msEntityExtraction" + line.substr(at);
}

[[noreturn]] void boot(const BootSpec& spec) {
    auto& as = AddressSpace::get();
    auto& proc = process();
    proc.pid = static_cast<u64>(getpid()) * 8;
    if (spec.child) set_process_token(spec.token);
    ke::attach(spec.parent_pid);

    setup_kusd();

    NTSTATUS s;
    auto exe = open_image_section(dos_to_nt(spec.image), s);
    g_wow = exe && exe->img.x86();
    if (exe && x64_allowed()) g_ec = exe->img.machine == IMAGE_FILE_MACHINE_AMD64 && !exe->img.il_only;
    // A program that cannot be moved has its place before anything else takes some of it.
    u64 eb = 0;
    if (exe && exe->img.runs() && !exe->img.reloc_rva && !nt_success(map_image(exe, eb))) eb = 0;
    if (g_ec) {
        proc.peb = alloc_guest(0x1000);
        *gp<u64>(proc.peb + kPebEcCodeBitMap) = alloc_guest(16 << 20);
        const u64 info = alloc_guest(0x1000);
        *gp<u16>(info + 4) = IMAGE_FILE_MACHINE_ARM64, *gp<u16>(info + 6) = IMAGE_FILE_MACHINE_AMD64;
        *gp<u64>(proc.peb + kPebChpeV2ProcessInfo) = info;
        PN_INFO("[ec] an x64 program");
    }
    // ntdll first: it tells us the system call numbers of this Windows build.
    auto ntdll = open_image_section(u"\\??\\C:\\Windows\\System32\\ntdll.dll", s);
    if (!ntdll) fatal("cannot open ntdll.dll under %s (0x%x)", fs_root().c_str(), s);
    u64 nb = 0;
    s = map_image(ntdll, nb);
    if (!nt_success(s)) fatal("cannot map ntdll.dll (0x%x)", s);
    g_ntdll.base = nb;
    g_ntdll.LdrInitializeThunk = pe_export(nb, "LdrInitializeThunk");
    g_ntdll.RtlUserThreadStart = pe_export(nb, "RtlUserThreadStart");
    g_ntdll.KiUserExceptionDispatcher = pe_export(nb, "KiUserExceptionDispatcher");
    g_ntdll.KiUserApcDispatcher = pe_export(nb, "KiUserApcDispatcher");
    g_ntdll.KiUserCallbackDispatcher = pe_export(nb, "KiUserCallbackDispatcher");
    g_ntdll.KiUserEmulationDispatcher = pe_export(nb, "KiUserEmulationDispatcher");
    g_ntdll.LdrSystemDllInitBlock = pe_export(nb, "LdrSystemDllInitBlock");
    if (!g_ntdll.LdrInitializeThunk || !g_ntdll.RtlUserThreadStart) fatal("ntdll.dll lacks its entry points");
    bind_syscalls(nb, "ntdll.dll");
    if (g_wow) {
        // The other ntdll, and where it is: PS_SYSTEM_DLL_INIT_BLOCK, which Windows' kernel fills in too.
        auto other = open_image_section(u"\\??\\C:\\Windows\\SysWOW64\\ntdll.dll", s);
        if (!other || !nt_success(s = map_image(other, g_ntdll32.base))) fatal("cannot map the 32-bit ntdll.dll (0x%x)", s);
        g_ntdll32.RtlUserThreadStart = pe_export(g_ntdll32.base, "RtlUserThreadStart");
        const u64 block = g_ntdll.LdrSystemDllInitBlock;
        if (!block) fatal("ntdll.dll has no LdrSystemDllInitBlock");
        PN_INFO("[wow] an x86 program; its ntdll at %llx, init block of 0x%x bytes", (unsigned long long)g_ntdll32.base, *gp<u32>(block));
        u64 at = align_down(block, kPage), n = 2 * kPage;
        u32 old, ignored;
        as.protect(at, n, PAGE_READWRITE, old);
        *gp<u64>(block + 8) = g_ntdll32.base - other->img.image_base;
        *gp<u64>(block + 0x10) = nb - ntdll->img.image_base;
        const char* const names[] = {"LdrInitializeThunk", "KiUserExceptionDispatcher", "KiUserApcDispatcher", "KiUserCallbackDispatcher",
            "ExpInterlockedPopEntrySListFault", "ExpInterlockedPopEntrySListResume", "ExpInterlockedPopEntrySListEnd",
            "RtlUserThreadStart", "RtlpQueryProcessDebugInformationRemote", nullptr, "LdrSystemDllInitBlock"};
        u64* slot = gp<u64>(block + 0x18);
        for (const char* name : names) {  // the places of those that newer versions do not have are gone too
            if (const u64 va = name ? pe_export(g_ntdll32.base, name) : g_ntdll32.base) *slot++ = va;
        }
        as.protect(at, n, old, ignored);
    }
    // The folders of the user's profile. Programs expect the shell to have made them.
    for (const char* d : {"Desktop", "Documents", "Downloads", "Pictures", "Music", "Videos", "Favorites", "Links",
                          "Saved Games", "Searches", "Contacts", "AppData/Local/Temp", "AppData/LocalLow",
                          "AppData/Roaming/Microsoft/Windows/Recent", "AppData/Roaming/Microsoft/Windows/SendTo",
                          "AppData/Roaming/Microsoft/Windows/Start Menu/Programs", "AppData/Local/Microsoft/Windows/INetCache"}) {
        std::error_code ec;
        std::filesystem::create_directories(fs_root() + "/Users/user/" + d, ec);
    }
    registry_init(fs_root(), u"S-1-5-21-1385281523-3014575127-2380912836-1000");
    if (const u32 build = installed_build()) {
        g_config.build = build;
        *reinterpret_cast<u32*>(g_kusd_rw + kusd::NtBuildNumber) = build;
    }
    csr_init();
    timezone_init();
    update_timezone();

    // The program.
    std::u16string image_dos = spec.image;
    // One separator, but for a share's first two: ntdll of x86 programs damages its heap with "C:\\\\a.exe".
    for (size_t i = 2; (i = image_dos.find(u"\\\\", i)) != std::u16string::npos;) image_dos.erase(i, 1);
    if (!exe) exe = open_image_section(dos_to_nt(image_dos), s);
    if (!exe) fatal("cannot open %s (0x%x)", narrow(image_dos).c_str(), s);
    if (!exe->img.runs()) fatal("%s is not a 64-bit program", narrow(image_dos).c_str());
    s = eb ? st::SUCCESS : map_image(exe, eb);
    if (!nt_success(s)) fatal("cannot map %s (0x%x)", narrow(image_dos).c_str(), s);
    proc.image_base = eb;
    proc.image_path = dos_to_nt(image_dos);
    prepare_accounts(proc.image_path);

    // PEB.
    u64 p = proc.peb ? proc.peb : alloc_guest(g_wow ? 0x2000 : 0x1000);
    proc.peb = p;
    if (g_wow) g_peb32 = p + 0x1000;  // where query_remote_process() expects it
    *gp<u64>(p + peb::Mutant) = ~0ull;
    *gp<u64>(p + peb::ImageBaseAddress) = eb;
    *gp<u32>(p + peb::NumberOfProcessors) = g_config.cpus;
    // Debugging aid: POCKETNT_GFLAGS sets NtGlobalFlag (0x70 = heap tail, free and parameter checks).
    if (const char* gf = std::getenv("POCKETNT_GFLAGS")) *gp<u32>(p + 0xBC) = static_cast<u32>(std::strtoul(gf, nullptr, 0));
    *gp<int64_t>(p + peb::CriticalSectionTimeout) = -2592000ll * 10000000ll;
    *gp<u64>(p + peb::HeapSegmentReserve) = 0x100000;
    *gp<u64>(p + peb::HeapSegmentCommit) = 0x2000;
    *gp<u64>(p + peb::HeapDeCommitTotalFreeThreshold) = 0x10000;
    *gp<u64>(p + peb::HeapDeCommitFreeBlockThreshold) = 0x1000;
    *gp<u32>(p + peb::MaximumNumberOfHeaps) = (0x1000 - peb::kHeapsArray) / 8;
    *gp<u64>(p + peb::ProcessHeaps) = p + peb::kHeapsArray;
    *gp<u32>(p + peb::OSMajorVersion) = 10;
    *gp<u32>(p + peb::OSMinorVersion) = 0;
    *gp<u16>(p + peb::OSBuildNumber) = static_cast<u16>(g_config.build);
    *gp<u32>(p + peb::OSPlatformId) = 2;
    *gp<u32>(p + peb::ImageSubsystem) = exe->img.subsystem;
    *gp<u32>(p + peb::ImageSubsystemMajorVersion) = exe->img.subsystem_major;
    *gp<u32>(p + peb::ImageSubsystemMinorVersion) = exe->img.subsystem_minor;
    *gp<u64>(p + peb::ActiveProcessAffinityMask) = (1ull << g_config.cpus) - 1;
    *gp<u32>(p + peb::SessionId) = 1;

    // API set schema: the .apiset section of apisetschema.dll.
    auto apiset = pe_section_bytes(system32_file("apisetschema.dll"), ".apiset");
    if (apiset.empty()) fatal("cannot read the API set schema");
    u64 am = alloc_guest(apiset.size());
    std::memcpy(gp<void>(am), apiset.data(), apiset.size());
    {
        u64 b = am, sz = apiset.size();
        u32 old;
        as.protect(b, sz, PAGE_READONLY, old);
    }
    *gp<u64>(p + peb::ApiSetMap) = am;

    auto actctx = default_activation_context(exe->nt_path, eb);
    u64 ac = alloc_guest(actctx.size());
    std::memcpy(gp<void>(ac), actctx.data(), actctx.size());
    *gp<u64>(p + peb::ActivationContextData) = ac;

    // Code page tables.
    char acp[32], oem[32];
    std::snprintf(acp, sizeof(acp), "C_%u.NLS", g_config.acp);
    std::snprintf(oem, sizeof(oem), "C_%u.NLS", g_config.oemcp);
    u64 acp_data = load_file_readonly(system32_file(acp));
    u64 oem_data = g_config.oemcp == g_config.acp ? acp_data : load_file_readonly(system32_file(oem));
    u64 case_data = load_file_readonly(system32_file("l_intl.nls"));
    if (!acp_data || !oem_data || !case_data) fatal("missing code page tables (%s, %s, l_intl.nls)", acp, oem);
    *gp<u64>(p + peb::AnsiCodePageData) = acp_data;
    *gp<u64>(p + peb::OemCodePageData) = oem_data;
    *gp<u64>(p + peb::UnicodeCaseTableData) = case_data;

    if (g_wow) {  // PEB32: the same, in 32 bits
        const u64 q = g_peb32;
        auto at = [&](u32 off) -> u32& { return *gp<u32>(q + off); };
        at(0x4) = ~0u;
        at(0x8) = static_cast<u32>(eb);
        at(0x38) = static_cast<u32>(am);
        at(0x58) = static_cast<u32>(acp_data), at(0x5C) = static_cast<u32>(oem_data), at(0x60) = static_cast<u32>(case_data);
        at(0x64) = g_config.cpus;
        *gp<int64_t>(q + 0x70) = -2592000ll * 10000000ll;
        at(0x78) = 0x100000, at(0x7C) = 0x2000, at(0x80) = 0x10000, at(0x84) = 0x1000;
        at(0x8C) = (0x1000 - 0x800) / 4, at(0x90) = static_cast<u32>(q + 0x800);
        at(0xA4) = 10, at(0xAC) = static_cast<u16>(g_config.build), at(0xB0) = 2;
        at(0xB4) = exe->img.subsystem, at(0xB8) = exe->img.subsystem_major, at(0xBC) = exe->img.subsystem_minor;
        at(0xC0) = (1u << g_config.cpus) - 1;
        at(0x1D4) = 1;
        at(0x1F8) = static_cast<u32>(ac);
    }

    // A console program without a terminal still has a console, and so do the programs it starts.
    if (!console_enabled() && !spec.console_windows && (spec.child || exe->img.subsystem == 3)) {
        ConsoleState cs = spec.child ? spec.console_state() : ConsoleState{};
        console_init_hidden(spec.child ? &cs : nullptr);
    }
    // Standard handles: the host's stdin, stdout and stderr.
    auto dev_of = [](int fd) {
        struct stat sb;
        if (fstat(fd, &sb) == 0 && S_ISREG(sb.st_mode)) return Device::Disk;
        return Device::Pipe;
    };
    // A terminal becomes a Windows console: the process gets a console reference and console handles.
    auto std_file = [&](int fd) {
        if (console_enabled() && (isatty(fd) || console_forced())) {
            auto f = console_file(fd == 0 ? ConKind::Input : ConKind::Output);
            f->fd = fd;
            return f;
        }
        return make_fd_file(fd, false, dev_of(fd));
    };
    u64 hin, hout, herr, hcon;
    if (spec.child) {
        install_inherited(spec);
        hin = spec.std_in;
        hout = spec.std_out;
        herr = spec.std_err;
        hcon = spec.console;
        PN_INFO("[boot] child: console %llx, std %llx %llx %llx, %zu handles", (unsigned long long)hcon,
                (unsigned long long)hin, (unsigned long long)hout, (unsigned long long)herr, spec.handles.size());
        // No console (0) or a new one (-2, or -3 without a window): it gets the one terminal we
        // have; without a terminal the process runs detached (-1) on its std handles.
        // Where consoles are windows, kernelbase makes one itself (nt/condrv.cpp).
        g_config.console_windows = spec.console_windows;
        if ((hcon == 0 || hcon == ~0ull - 1 || hcon == ~0ull - 2) && (console_enabled() || !g_config.console_windows))
            hcon = console_enabled() ? handles().insert(console_file(ConKind::Reference), 0x12019F) : ~0ull;
    } else {
        hin = handles().insert(std_file(0), 0x12019F);
        hout = handles().insert(std_file(1), 0x12019F);
        herr = handles().insert(std_file(2), 0x12019F);
        // A program with windows, started without a terminal: the console programs it starts get windows too.
        g_config.console_windows = !console_enabled() && exe->img.subsystem == 2;
        hcon = console_enabled() ? handles().insert(console_file(ConKind::Reference), 0x12019F) : g_config.console_windows ? 0 : ~0ull;
    }

    // Current directory.
    std::u16string cwd = spec.cwd.empty() ? g_config.cwd : spec.cwd;
    if (cwd.empty() || cwd.back() != u'\\') cwd += u'\\';
    u64 hcwd = 0;
    {
        ResolvedPath rp;
        if (nt_success(resolve_nt_path(dos_to_nt(cwd), rp)) && rp.exists) {
            int fd = ::open(rp.host.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC);
            if (fd >= 0) {
                auto f = make_fd_file(fd, true, Device::Disk);
                f->directory = true;
                f->host_path = rp.host;
                f->nt_path = dos_to_nt(cwd);
                f->options = FILE_SYNCHRONOUS_IO_NONALERT | FILE_DIRECTORY_FILE;
                hcwd = handles().insert(f, 0x100020);
            }
        }
    }

    // Process parameters, normalized: every pointer is absolute.
    const std::u16string cmdline = fewer_processes(spec.image, spec.cmdline);
    // The environment: a child's block as its parent gave it, else ours, sorted as Windows keeps it.
    std::vector<std::u16string> env;
    if (!spec.environment.empty()) {
        for (size_t i = 0; i < spec.environment.size() && spec.environment[i];) {
            size_t e = spec.environment.find(u'\0', i);
            if (e == std::u16string::npos) e = spec.environment.size();
            env.push_back(spec.environment.substr(i, e - i));
            i = e + 1;
        }
    } else {
        env = default_environment();
        std::sort(env.begin(), env.end(), [](const std::u16string& a, const std::u16string& b) { return upcase(a) < upcase(b); });
    }
    size_t env_chars = 1;
    for (auto& e : env) env_chars += e.size() + 1;

    u64 pp = alloc_guest(0x10000 + env_chars * 2 + cmdline.size() * 2 + spec.runtime_data.size() + spec.title.size() * 2 +
                         spec.dll_path.size() * 2 + spec.desktop.size() * 2 + spec.shell_info.size() * 2);
    u64 pool = pp + align_up(upp::Size, 16);
    *gp<u32>(pp + upp::MaximumLength) = upp::Size;
    *gp<u32>(pp + upp::Length) = upp::Size;
    *gp<u32>(pp + upp::Flags) = 0x1;  // RTL_USER_PROC_PARAMS_NORMALIZED
    // Without a terminal: CONSOLE_DETACHED_PROCESS, the std handles are files or pipes.
    *gp<u64>(pp + upp::ConsoleHandle) = hcon;
    *gp<u64>(pp + upp::StandardInput) = hin;
    *gp<u64>(pp + upp::StandardOutput) = hout;
    *gp<u64>(pp + upp::StandardError) = herr;
    put_ustr(pp + upp::CurrentDirectory, pool, cwd);
    gp<UnicodeString>(pp + upp::CurrentDirectory)->MaximumLength = 520;
    pool += 520;
    *gp<u64>(pp + upp::CurrentDirectoryHandle) = hcwd;
    put_ustr(pp + upp::DllPath, pool, spec.dll_path);
    put_ustr(pp + upp::ImagePathName, pool, image_dos);
    put_ustr(pp + upp::CommandLine, pool, cmdline);
    put_ustr(pp + upp::WindowTitle, pool, spec.title.empty() ? image_dos : spec.title);
    put_ustr(pp + upp::DesktopInfo, pool, spec.desktop.empty() ? u"WinSta0\\Default" : spec.desktop);
    put_ustr(pp + upp::ShellInfo, pool, spec.shell_info);
    {  // RuntimeData is bytes: the C runtime's table of inherited descriptors
        auto* us = gp<UnicodeString>(pp + upp::RuntimeData);
        us->Length = us->MaximumLength = static_cast<u16>(spec.runtime_data.size());
        us->Buffer = spec.runtime_data.empty() ? 0 : pool;
        std::memcpy(gp<void>(pool), spec.runtime_data.data(), spec.runtime_data.size());
        pool += align_up(spec.runtime_data.size(), 8);
    }
    if (spec.window.size() == upp::ShowWindowFlags + 4 - upp::StartingX)
        std::memcpy(gp<void>(pp + upp::StartingX), spec.window.data(), spec.window.size());
    else
        *gp<u32>(pp + upp::ShowWindowFlags) = 1;  // SW_SHOWNORMAL
    pool = align_up(pool, 16);
    // The block's length covers the structure and its strings; ntdll copies exactly that.
    *gp<u32>(pp + upp::MaximumLength) = static_cast<u32>(pool - pp);
    *gp<u32>(pp + upp::Length) = static_cast<u32>(pool - pp);
    u64 envp = pool;
    for (auto& e : env) {
        std::memcpy(gp<void>(pool), e.data(), e.size() * 2);
        pool += e.size() * 2;
        *gp<char16_t>(pool) = 0;
        pool += 2;
    }
    *gp<char16_t>(pool) = 0;
    *gp<u64>(pp + upp::Environment) = envp;
    *gp<u64>(pp + upp::EnvironmentSize) = env_chars * 2;
    *gp<u64>(p + peb::ProcessParameters) = pp;
    if (g_wow) *gp<u32>(g_peb32 + 0x10) = static_cast<u32>(x86_parameters(pp));

    // The initial thread.
    auto th = std::make_shared<Thread>();
    th->tid = static_cast<u64>(gettid()) * 8 + 4;
    th->start = eb + exe->img.entry_rva;
    if (g_wow) th->param = g_peb32;
    s = setup_thread_memory(th.get(), std::max<u64>(exe->img.stack_reserve, 1 << 20), exe->img.stack_commit);
    if (!nt_success(s)) fatal("cannot allocate the initial thread");
    *gp<u16>(th->teb + teb::SameTebFlags) = 0x400;  // InitialThread: ntdll gives .NET programs their entry point by it
    handles().insert(th, 0x1FFFFF);  // keeps it alive; Windows code never sees this handle
    register_thread(th);

    Context ctx{};
    ctx.ContextFlags = CONTEXT_FULL;
    ctx.Pc = g_ntdll.RtlUserThreadStart;
    debug_image_mapped(narrow(exe->nt_path), eb);
    debug_image_mapped("ntdll.dll", nb);
    ctx.X[0] = eb + exe->img.entry_rva;
    ctx.X[1] = p;
    ctx.X[18] = th->teb;
    ctx.Sp = th->stack_base;
    PN_INFO("[boot] %s at %llx, ntdll at %llx, PEB %llx, TEB %llx", narrow(image_dos).c_str(), (unsigned long long)eb,
            (unsigned long long)nb, (unsigned long long)p, (unsigned long long)th->teb);
    // A child tells its parent where things are, then waits for NtResumeThread.
    proc.main_tid = th->tid;
    proc.params = pp;
    proc.command_line = cmdline;
    proc.image = image_information(exe->img);
    proc.image.TransferAddress = eb + exe->img.entry_rva;
    ensure_namespace();
    ke::start();
    if (spec.child) {
        child_report_ready(p, pp, th->tid);
        child_wait_resume();
    }
    run_initial_thread(th.get(), ctx);
}

}  // namespace pn
