#include "inline_hook.h"

#include <cstring>
#include <vector>

#include "hosihikari_abi.h"

#if defined(_WIN32)
#include <memoryapi.h>
#include <tlhelp32.h>
#include <windows.h>
#else
#include <link.h>
#include <sys/mman.h>
#include <unistd.h>

#if !defined(MAP_FIXED_NOREPLACE)
#define MAP_FIXED_NOREPLACE 0x100000
#endif
#endif

namespace hosihikari {
namespace inline_hook {
namespace {

#if !defined(_WIN32)
struct module_context {
    std::uintptr_t base;
    bool           found;
};
#endif

std::uintptr_t resolve_module_base()
{
#if defined(_WIN32)
    static std::uintptr_t const base = [] {
        HMODULE module = ::GetModuleHandleW(L"bedrock_server");
        if (module == nullptr) {
            module = ::GetModuleHandleW(L"bedrock_server.exe");
        }
        if (module == nullptr) {
            module = ::GetModuleHandleW(L"bedrock_server.dll");
        }
        if (module == nullptr) {
            module = ::GetModuleHandleW(nullptr);
        }
        return reinterpret_cast<std::uintptr_t>(module);
    }();
    return base;
#else
    static std::uintptr_t const base = [] {
        module_context context{0, false};
        ::dl_iterate_phdr(
            [](struct dl_phdr_info* info, std::size_t, void* data) {
                char const* name = info->dlpi_name != nullptr ? info->dlpi_name : "";
                char const* slash = std::strrchr(name, '/');
                char const* baseName = slash != nullptr ? slash + 1 : name;
                if (*baseName == '\0' || std::strcmp(baseName, "bedrock_server") == 0) {
                    auto* out = static_cast<module_context*>(data);
                    out->base = static_cast<std::uintptr_t>(info->dlpi_addr);
                    out->found = true;
                    return 1;
                }
                return 0;
            },
            &context
        );
        return context.found ? context.base : static_cast<std::uintptr_t>(0);
    }();
    return base;
#endif
}

#if defined(_WIN32)
// Other threads paused for one patch. Threads are suspended first and only then inspected:
// SuspendThread is asynchronous, so the RIP is re-read until it is outside the patch window.
struct thread_pause {
    std::vector<HANDLE> handles;

    ~thread_pause()
    {
        for (auto it = handles.rbegin(); it != handles.rend(); ++it) {
            ::ResumeThread(*it);
            ::CloseHandle(*it);
        }
    }
};

bool pause_other_threads(void const* begin, std::size_t size)
{
    auto const first = reinterpret_cast<std::uintptr_t>(begin);
    auto const last = first + size;
    auto const self = ::GetCurrentThreadId();

    thread_pause pause;
    HANDLE const snapshot = ::CreateToolhelp32Snapshot(TH32CS_SNAPTHREAD, 0);
    if (snapshot == INVALID_HANDLE_VALUE) {
        return false;
    }
    THREADENTRY32 entry{};
    entry.dwSize = sizeof(entry);
    pause.handles.reserve(64);
    if (::Thread32First(snapshot, &entry) != 0) {
        do {
            if (entry.th32OwnerProcessID != ::GetCurrentProcessId()
                || entry.th32ThreadID == self) {
                continue;
            }
            HANDLE const thread = ::OpenThread(
                THREAD_SUSPEND_RESUME | THREAD_GET_CONTEXT | THREAD_QUERY_INFORMATION,
                FALSE,
                entry.th32ThreadID
            );
            if (thread == nullptr) {
                continue;
            }
            if (::SuspendThread(thread) == static_cast<DWORD>(-1)) {
                ::CloseHandle(thread);
                continue;
            }
            pause.handles.push_back(thread);
        } while (::Thread32Next(snapshot, &entry) != 0);
    }
    ::CloseHandle(snapshot);

    for (int attempt = 0; attempt < 100; ++attempt) {
        bool inside = false;
        for (HANDLE const thread : pause.handles) {
            CONTEXT context{};
            context.ContextFlags = CONTEXT_CONTROL;
            if (::GetThreadContext(thread, &context) == 0) {
                continue;
            }
            auto const rip = static_cast<std::uintptr_t>(context.Rip);
            if (rip >= first && rip < last) {
                inside = true;
                break;
            }
        }
        if (!inside) {
            return true;
        }
        ::Sleep(0);
    }
    return false;
}
#endif

// Writes the 12-byte absolute jump to `detour` at `target`.
void make_entry_patch(void* detour, std::uint8_t* out)
{
    out[0] = 0x48;
    out[1] = 0xB8;
    auto const entry = reinterpret_cast<std::uintptr_t>(detour);
    std::memcpy(out + 2, &entry, sizeof(entry));
    out[10] = 0xFF;
    out[11] = 0xE0;
}

}  // namespace

std::size_t decode_instruction(std::uint8_t const* code, decoded_instruction& out)
{
    out = {0, no_offset, no_offset, false, false};
    std::size_t cursor = 0;
    for (std::size_t prefixes = 0; prefixes < 4; ++prefixes) {
        switch (code[cursor]) {
        case 0x66: case 0x67: case 0xF0: case 0xF2: case 0xF3:
        case 0x2E: case 0x36: case 0x3E: case 0x26: case 0x64: case 0x65:
            ++cursor;
            continue;
        default:
            break;
        }
        break;
    }
    bool wide = false;
    if ((code[cursor] & 0xF0) == 0x40) {
        wide = (code[cursor] & 0x08) != 0;
        ++cursor;
    }

    auto const op = code[cursor++];
    auto modRm = [&]() -> bool {
        auto const modrm = code[cursor++];
        auto const mod = static_cast<std::uint8_t>(modrm >> 6);
        auto const rm = static_cast<std::uint8_t>(modrm & 0x07);
        if (mod == 3) { return true; }
        if (rm == 4) {
            auto const sib = code[cursor++];
            if (mod == 0 && (sib & 0x07) == 5) { cursor += 4; }
        } else if (rm == 5 && mod == 0) {
            out.rip_disp = cursor;
            cursor += 4;
            return true;
        }
        if (mod == 1) { cursor += 1; }
        if (mod == 2) { cursor += 4; }
        return true;
    };

    if (op == 0x0F) {
        auto const op2 = code[cursor++];
        if (op2 >= 0x80 && op2 <= 0x8F) {
            out.branch_disp = cursor;
            cursor += 4;
        } else {
            bool const hasModRm =
                (op2 >= 0x10 && op2 <= 0x17) || op2 == 0x1E || (op2 >= 0x28 && op2 <= 0x2F)
                || (op2 >= 0x40 && op2 <= 0x6F) || op2 == 0x70 || op2 == 0x74 || op2 == 0x75
                || op2 == 0x76 || op2 == 0x7E || op2 == 0x7F || (op2 >= 0x90 && op2 <= 0x9F)
                || op2 == 0xA3 || op2 == 0xA4 || op2 == 0xA5 || op2 == 0xAB || op2 == 0xAC
                || op2 == 0xAF || (op2 >= 0xB0 && op2 <= 0xBF) || op2 == 0xC0 || op2 == 0xC1
                || op2 == 0xC7 || op2 == 0xD6 || op2 == 0xEF || op2 == 0x1F;
            if (!hasModRm || !modRm()) { return 0; }
            if (op2 == 0x70 || (op2 >= 0x71 && op2 <= 0x73) || op2 == 0xC0 || op2 == 0xC1
                || op2 == 0xC7 || op2 == 0xBA) {
                cursor += 1;
            }
        }
    } else if (op >= 0x50 && op <= 0x5F) {
        // push/pop r64
    } else if (op >= 0x90 && op <= 0x97) {
        // nop / xchg eax, r
    } else if (op >= 0xB0 && op <= 0xB7) {
        cursor += 1;
    } else if (op >= 0xB8 && op <= 0xBF) {
        cursor += wide ? 8 : 4;
    } else if (op >= 0x04 && op <= 0x3C && (op & 0x07) == 4) {
        cursor += 1;  // AL, imm8
    } else if (op >= 0x05 && op <= 0x3D && (op & 0x07) == 5) {
        cursor += wide ? 4 : 4;  // eAX, imm
    } else if (op == 0x68) {
        cursor += 4;
    } else if (op == 0x6A) {
        cursor += 1;
    } else if (op == 0xA8) {
        cursor += 1;
    } else if (op == 0xA9) {
        cursor += 4;
    } else if (op == 0xEB) {
        out.branch_disp = cursor;
        out.rel8 = true;
        cursor += 1;
        out.terminal = true;
    } else if (op >= 0x70 && op <= 0x7F) {
        out.branch_disp = cursor;
        out.rel8 = true;
        cursor += 1;
    } else if (op == 0xE8) {
        out.branch_disp = cursor;
        cursor += 4;
    } else if (op == 0xE9) {
        out.branch_disp = cursor;
        cursor += 4;
        out.terminal = true;
    } else if (op == 0xC3 || op == 0xCC) {
        out.terminal = true;
    } else if (op == 0xF6 || op == 0xF7) {
        auto const start = cursor;
        if (!modRm()) { return 0; }
        if (((code[start] >> 3) & 0x07) < 2) { cursor += op == 0xF6 ? 1 : 4; }
    } else {
        switch (op) {
        case 0x01: case 0x03: case 0x09: case 0x0B: case 0x21: case 0x23:
        case 0x29: case 0x2B: case 0x31: case 0x33: case 0x38: case 0x39:
        case 0x3B: case 0x63: case 0x84: case 0x85: case 0x86: case 0x87:
        case 0x88: case 0x89: case 0x8A: case 0x8B: case 0x8C: case 0x8D:
        case 0x8E: case 0x8F: case 0xD1: case 0xD3: case 0xFE:
            if (!modRm()) { return 0; }
            break;
        case 0xFF: {
            auto const start = cursor;
            if (!modRm()) { return 0; }
            auto const reg = static_cast<std::uint8_t>((code[start] >> 3) & 0x07);
            if (reg == 4 || reg == 5) { out.terminal = true; }
            break;
        }
        case 0x69:
            if (!modRm()) { return 0; }
            cursor += 4;
            break;
        case 0x6B:
            if (!modRm()) { return 0; }
            cursor += 1;
            break;
        case 0x80: case 0x83: case 0xC6:
            if (!modRm()) { return 0; }
            cursor += 1;
            break;
        case 0x81: case 0xC7:
            if (!modRm()) { return 0; }
            cursor += 4;
            break;
        default:
            return 0;
        }
    }

    if (cursor > 15) { return 0; }
    out.length = cursor;
    return cursor;
}

bool plan_prologue(
    std::uint8_t const*    target,
    std::size_t            saved,
    decoded_instruction*   plan,
    std::size_t&           count,
    std::size_t&           covered
)
{
    count = 0;
    covered = 0;
    while (covered < saved) {
        if (count == 8) { return false; }
        auto const length = decode_instruction(target + covered, plan[count]);
        if (length == 0) { return false; }
        covered += length;
        ++count;
        if (plan[count - 1].terminal) { break; }
    }
    return count > 0 && covered <= 32;
}

void* unwrap_jump(void* fn)
{
    auto* bytes = static_cast<std::uint8_t*>(fn);
    if (bytes[0] == 0xE9) {
        std::int32_t rel;
        std::memcpy(&rel, bytes + 1, sizeof(rel));
        return bytes + 5 + rel;
    }
    if (bytes[0] == 0xFF && bytes[1] == 0x25) {
        std::int32_t rel;
        std::memcpy(&rel, bytes + 2, sizeof(rel));
        void* target;
        std::memcpy(&target, bytes + 6 + rel, sizeof(target));
        return target;
    }
    return fn;
}

void* allocate_executable(std::size_t size)
{
#if defined(_WIN32)
    return ::VirtualAlloc(nullptr, size, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE);
#else
    return ::mmap(nullptr, size, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
#endif
}

bool protect_executable(void* code, std::size_t size)
{
#if defined(_WIN32)
    DWORD previous;
    if (::VirtualProtect(code, size, PAGE_EXECUTE_READ, &previous) == 0) {
        return false;
    }
    ::FlushInstructionCache(::GetCurrentProcess(), code, size);
    return true;
#else
    return ::mprotect(code, size, PROT_READ | PROT_EXEC) == 0;
#endif
}

bool protect_executable_writable(void* code, std::size_t size)
{
#if defined(_WIN32)
    DWORD previous;
    if (::VirtualProtect(code, size, PAGE_EXECUTE_READWRITE, &previous) == 0) {
        return false;
    }
    ::FlushInstructionCache(::GetCurrentProcess(), code, size);
    return true;
#else
    return ::mprotect(code, size, PROT_READ | PROT_WRITE | PROT_EXEC) == 0;
#endif
}

bool write_code(void* address, void const* bytes, std::size_t size, bool suspend)
{
    if (size == 0) {
        return true;
    }
#if defined(_WIN32)
    if (suspend && !pause_other_threads(address, size)) {
        return false;
    }
    auto* first = reinterpret_cast<std::uint8_t*>(address);
    auto* const last = first + size;
    std::vector<DWORD> previous;
    for (auto* page = first; page < last;
         page = reinterpret_cast<std::uint8_t*>(reinterpret_cast<std::uintptr_t>(page)
                                                | 0xFFF)
                + 1) {
        DWORD old;
        if (::VirtualProtect(page, 1, PAGE_EXECUTE_READWRITE, &old) == 0) {
            for (std::size_t index = 0; index < previous.size(); ++index) {
                auto* undo = first + index * 0x1000;
                ::VirtualProtect(undo, 1, previous[index], &old);
            }
            return false;
        }
        previous.push_back(old);
    }
    std::memcpy(first, bytes, size);
    auto* restore = first;
    for (std::size_t index = 0; index < previous.size(); ++index) {
        DWORD old;
        ::VirtualProtect(restore, 1, previous[index], &old);
        restore = reinterpret_cast<std::uint8_t*>(reinterpret_cast<std::uintptr_t>(restore)
                                                  | 0xFFF)
            + 1;
    }
    ::FlushInstructionCache(::GetCurrentProcess(), first, size);
    return true;
#else
    (void)suspend;
    auto* first = static_cast<std::uint8_t*>(address);
    auto const pageSize = static_cast<std::uintptr_t>(::sysconf(_SC_PAGESIZE));
    auto const firstPage = reinterpret_cast<std::uintptr_t>(first) & ~(pageSize - 1);
    auto const lastPage =
        (reinterpret_cast<std::uintptr_t>(first) + size - 1) & ~(pageSize - 1);
    if (::mprotect(
            reinterpret_cast<void*>(firstPage),
            lastPage - firstPage + pageSize,
            PROT_READ | PROT_WRITE | PROT_EXEC
        )
        != 0) {
        return false;
    }
    std::memcpy(first, bytes, size);
    ::mprotect(
        reinterpret_cast<void*>(firstPage),
        lastPage - firstPage + pageSize,
        PROT_READ | PROT_EXEC
    );
    return true;
#endif
}

bool is_executable(void const* address)
{
#if defined(_WIN32)
    MEMORY_BASIC_INFORMATION info;
    if (::VirtualQuery(address, &info, sizeof(info)) == 0) {
        return false;
    }
    if (info.State != MEM_COMMIT) {
        return false;
    }
    constexpr DWORD executable =
        PAGE_EXECUTE | PAGE_EXECUTE_READ | PAGE_EXECUTE_READWRITE | PAGE_EXECUTE_WRITECOPY;
    return (info.Protect & executable) != 0;
#else
    auto const value = reinterpret_cast<std::uintptr_t>(address);
    struct query {
        std::uintptr_t address;
        bool*          result;
    };
    bool found = false;
    query lookup{value, &found};
    ::dl_iterate_phdr(
        [](struct dl_phdr_info* info, std::size_t, void* data) {
            auto* q = static_cast<query*>(data);
            for (int index = 0; index < info->dlpi_phnum; ++index) {
                auto const& header = info->dlpi_phdr[index];
                if (header.p_type != PT_LOAD) {
                    continue;
                }
                if ((header.p_flags & PF_X) == 0) {
                    continue;
                }
                auto const begin = static_cast<std::uintptr_t>(info->dlpi_addr)
                    + static_cast<std::uintptr_t>(header.p_vaddr);
                auto const end = begin + static_cast<std::uintptr_t>(header.p_memsz);
                if (q->address >= begin && q->address < end) {
                    *q->result = true;
                    return 1;
                }
            }
            return 0;
        },
        &lookup
    );
    return found;
#endif
}

std::uintptr_t module_base() { return resolve_module_base(); }

namespace {

bool relocate_disp32(
    std::uint8_t*  stub,
    std::size_t    fieldOffset,
    std::size_t    targetInstructionEnd,
    std::size_t    stubInstructionEnd,
    std::uintptr_t targetAddress,
    std::uintptr_t stubAddress
)
{
    std::int32_t displacement;
    std::memcpy(&displacement, stub + fieldOffset, sizeof(displacement));
    auto const destination =
        static_cast<std::int64_t>(targetAddress + targetInstructionEnd + displacement);
    auto const patched = destination - static_cast<std::int64_t>(stubAddress + stubInstructionEnd);
    if (patched < INT32_MIN || patched > INT32_MAX) {
        return false;
    }
    auto const narrowed = static_cast<std::int32_t>(patched);
    std::memcpy(stub + fieldOffset, &narrowed, sizeof(narrowed));
    return true;
}

constexpr std::size_t resume_size = 14;

// The trampoline replays the prologue with its RIP-relative and rel32 fields rewritten for the
// new location, so it has to sit within signed 32-bit displacement of the target. A plain
// VirtualAlloc may land anywhere in the process; allocate near the target instead.
void* allocate_executable_near(std::uintptr_t anchor, std::size_t size)
{
#if defined(_WIN32)
    SYSTEM_INFO info{};
    ::GetSystemInfo(&info);
    auto const granularity = info.dwAllocationGranularity != 0
        ? static_cast<std::uintptr_t>(info.dwAllocationGranularity)
        : 0x10000ULL;
    constexpr std::uintptr_t reach = 0x70000000ULL;
    auto const anchorPage = anchor & ~(granularity - 1);

    auto try_span = [&](std::uintptr_t begin, std::uintptr_t end) -> void* {
        auto cursor = begin;
        while (cursor < end) {
            MEMORY_BASIC_INFORMATION region{};
            if (::VirtualQuery(reinterpret_cast<void*>(cursor), &region, sizeof(region)) == 0) {
                break;
            }
            auto const regionBase = reinterpret_cast<std::uintptr_t>(region.BaseAddress);
            auto const regionEnd = regionBase + region.RegionSize;
            if (region.State == MEM_FREE) {
                auto candidate = cursor > regionBase ? cursor : regionBase;
                candidate = (candidate + granularity - 1) & ~(granularity - 1);
                if (candidate < end && candidate + size <= regionEnd) {
                    void* allocated = ::VirtualAlloc(
                        reinterpret_cast<void*>(candidate), size, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE);
                    if (allocated != nullptr) {
                        return allocated;
                    }
                }
            }
            if (regionEnd <= cursor) {
                break;
            }
            cursor = regionEnd;
        }
        return nullptr;
    };

    auto const low = anchor > reach ? anchor - reach : 0;
    auto const high = anchor + reach < anchor ? ~static_cast<std::uintptr_t>(0) : anchor + reach;
    if (void* allocated = try_span(anchorPage, high)) {
        return allocated;
    }
    return try_span(low, anchorPage);
#else
    constexpr std::uintptr_t reach = 0x70000000ULL;
    constexpr std::uintptr_t granularity = 0x10000ULL;
    auto const pageSize = static_cast<std::uintptr_t>(::sysconf(_SC_PAGESIZE));
    auto const aligned = (size + pageSize - 1) & ~(pageSize - 1);
    auto const minimum = anchor > reach ? anchor - reach : granularity;
    auto const maximum = anchor + reach;
    for (std::uintptr_t delta = granularity; delta <= reach; delta += granularity) {
        for (std::uintptr_t candidate : {anchor + delta, anchor - delta}) {
            if (candidate < minimum || candidate >= maximum) {
                continue;
            }
            candidate &= ~(granularity - 1);
            void* memory = ::mmap(
                reinterpret_cast<void*>(candidate),
                aligned,
                PROT_READ | PROT_WRITE,
                MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED_NOREPLACE,
                -1,
                0
            );
            if (memory != MAP_FAILED) {
                return memory;
            }
        }
    }
    return allocate_executable(size);
#endif
}

}  // namespace

bool prepare_installation(
    void*          address,
    void const*    detour,
    installation&  out,
    char const*    label,
    std::string&   error
)
{
    auto* target = static_cast<std::uint8_t*>(address);
    if (target == nullptr || !is_executable(target)) {
        error = "target of ";
        error += label;
        error += " is not executable";
        return false;
    }
    target = static_cast<std::uint8_t*>(unwrap_jump(target));

    constexpr std::size_t saved = 12;
    decoded_instruction plan[8];
    std::size_t count = 0;
    std::size_t covered = 0;
    if (!plan_prologue(target, saved, plan, count, covered)) {
        error = "prologue of ";
        error += label;
        error += " is not relocatable";
        return false;
    }

    // Short branches cannot be re-based to the stub: VirtualAlloc may place the stub more than
    // +-127 bytes (often more than 2 GiB) away from the target. Rewrite them as an absolute
    // indirect jump, with an inverted short branch skipping it for conditional jumps.
    std::size_t expandedSize = covered;
    for (std::size_t index = 0; index < count; ++index) {
        if (!plan[index].rel8) {
            continue;
        }
        auto targetOffset = std::size_t{0};
        for (std::size_t earlier = 0; earlier < index; ++earlier) {
            targetOffset += plan[earlier].length;
        }
        auto const opcode = target[targetOffset + plan[index].branch_disp - 1];
        expandedSize += opcode == 0xEB ? 12 : 14;
    }

    auto const targetAddress = reinterpret_cast<std::uintptr_t>(target);
    auto* const stub =
        static_cast<std::uint8_t*>(allocate_executable_near(targetAddress, expandedSize + resume_size));
    if (stub == nullptr) {
        error = "execute memory allocation failed";
        return false;
    }
    auto const stubAddress = reinterpret_cast<std::uintptr_t>(stub);

    std::size_t targetOffset = 0;
    std::size_t stubOffset = 0;
    for (std::size_t index = 0; index < count; ++index) {
        auto const& instruction = plan[index];
        auto const targetInstructionEnd = targetOffset + instruction.length;
        if (instruction.rel8) {
            std::int8_t displacement;
            std::memcpy(&displacement, target + targetOffset + instruction.branch_disp, 1);
            auto const opcode = target[targetOffset + instruction.branch_disp - 1];
            auto const destination =
                static_cast<std::uintptr_t>(targetAddress + targetInstructionEnd) + displacement;
            if (opcode == 0xEB) {
                stub[stubOffset] = 0xFF;
                stub[stubOffset + 1] = 0x25;
                stub[stubOffset + 2] = 0;
                stub[stubOffset + 3] = 0;
                stub[stubOffset + 4] = 0;
                stub[stubOffset + 5] = 0;
                std::memcpy(stub + stubOffset + 6, &destination, sizeof(destination));
                stubOffset += 14;
            } else {
                std::uintptr_t const absolute = destination;
                stub[stubOffset] = static_cast<std::uint8_t>(opcode ^ 0x01);
                stub[stubOffset + 1] = 14;
                stub[stubOffset + 2] = 0xFF;
                stub[stubOffset + 3] = 0x25;
                stub[stubOffset + 4] = 0;
                stub[stubOffset + 5] = 0;
                stub[stubOffset + 6] = 0;
                stub[stubOffset + 7] = 0;
                std::memcpy(stub + stubOffset + 8, &absolute, sizeof(absolute));
                stubOffset += 16;
            }
        } else {
            std::memcpy(stub + stubOffset, target + targetOffset, instruction.length);
            auto const stubInstructionEnd = stubOffset + instruction.length;
            if (instruction.rip_disp != no_offset
                && !relocate_disp32(
                    stub,
                    stubOffset + instruction.rip_disp,
                    targetInstructionEnd,
                    stubInstructionEnd,
                    targetAddress,
                    stubAddress
                )) {
                error = "rip displacement of ";
                error += label;
                error += " does not fit the stub";
                return false;
            }
            if (instruction.branch_disp != no_offset && !instruction.rel8
                && !relocate_disp32(
                    stub,
                    stubOffset + instruction.branch_disp,
                    targetInstructionEnd,
                    stubInstructionEnd,
                    targetAddress,
                    stubAddress
                )) {
                error = "branch displacement of ";
                error += label;
                error += " does not fit the stub";
                return false;
            }
            stubOffset = stubInstructionEnd;
        }
        targetOffset = targetInstructionEnd;
    }

    auto const resume = targetAddress + covered;
    std::size_t cursor = stubOffset;
    stub[cursor++] = 0xFF;
    stub[cursor++] = 0x25;
    stub[cursor++] = 0;
    stub[cursor++] = 0;
    stub[cursor++] = 0;
    stub[cursor++] = 0;
    std::memcpy(stub + cursor, &resume, sizeof(resume));
    cursor += sizeof(resume);
    if (!protect_executable(stub, expandedSize + resume_size)) {
        error = "stub protection failed";
        return false;
    }

    out.target = target;
    out.detour = const_cast<void*>(detour);
    out.trampoline = stub;
    out.covered = covered;
    std::memcpy(out.saved, target, covered);

    if (detour == nullptr) {
        error = "detour is null";
        return false;
    }
    return true;
}

bool commit_patch(installation const& state, bool suspend)
{
    std::uint8_t patch[12];
    make_entry_patch(state.detour, patch);
    return write_code(state.target, patch, sizeof(patch), suspend);
}

}  // namespace inline_hook
}  // namespace hosihikari
