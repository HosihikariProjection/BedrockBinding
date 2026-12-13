// Command director for the Bedrock surface.
//
// The generated shim is header-free; this translation unit is the one exception. It compiles
// against the carrier header supplement because the command registry has no usable public
// path: a command instance comes from an overload factory, and only the registry's private
// rule builder can take one. Every game function it calls is an import against
// bedrock_runtime.dll. On a split build the runtime dll exists and the delay-load resolves by
// name; on the monolithic 1.21.3.01 exe there is no export table, so the delay-load hook below
// maps each import name to a pinned RVA recovered from the shipped public PDB.
//
// Layout of one registration:
//   hs_context  -- owned by the module, lives for the process; names one managed handler
//   factory     -- a closure stub BDS calls per parse; allocates one hs_command
//   hs_command  -- Command subclass with per-argument storage appended after the base
// The overload keeps the factory; a later dispatch with the same name and shape swaps the
// context fields instead of appending a second overload.

#include <atomic>
#include <charconv>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <memory>
#include <mutex>
#include <stdexcept>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>
#include <variant>
#include <vector>

#include <fmt/format.h>

#include "hosihikari_abi.h"
#include "ui_bridge.h"

#include "ll/api/memory/Memory.h"

#include "mc/network/ServerNetworkHandler.h"
#include "mc/network/packet/ModalFormResponsePacket.h"
#include "mc/network/packet/Packet.h"
#include "mc/server/commands/CommandOrigin.h"
#include "mc/server/commands/CommandOutput.h"
#include "mc/server/commands/CommandParameterData.h"
#include "mc/world/actor/player/Player.h"
#include "mc/world/level/Command.h"

#if defined(_WIN32)
#include <memoryapi.h>
#include <windows.h>
#include <delayimp.h>
#else
#include <link.h>
#include <sys/mman.h>
#include <unistd.h>
#endif

namespace {

using hosihikari::abi::lastError;
using hosihikari::abi::setLastError;

struct hs_arg_spec {
    std::int32_t kind;
    HosihikariStringView name;
};

struct hs_arg_view {
    HosihikariStringView text;
    std::uint8_t present;
};

enum HsArgKind : std::int32_t { hs_arg_int = 0, hs_arg_bool = 1, hs_arg_float = 2, hs_arg_string = 3 };

// ---------------------------------------------------------------------------- closure stubs
// A factory is a plain function pointer with no context argument, so the context travels in
// a per-registration machine-code stub. The stub is the emitted function prologue up to the
// instruction that loads the magic constant, with that load replaced by the context.

constexpr std::uintptr_t hs_closureMagic = 0x58ffffbffdffffafui64;

#pragma pack(push, 1)
struct hs_closureStub {
    std::uintptr_t data;
    std::uint8_t push_rax;
    std::uint8_t mov_rax[2];
    std::uintptr_t addr;
    std::uint8_t jmp_rax[2];
};
#pragma pack(pop)

void* hs_unwrapJump(void* fn)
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

std::size_t hs_volatileOffset(void* fn)
{
    auto* bytes = static_cast<std::uint8_t*>(hs_unwrapJump(fn));
    for (std::size_t offset = 0; offset < 4096; ++offset) {
        std::uintptr_t word;
        std::memcpy(&word, bytes + offset, sizeof(word));
        if (word == hs_closureMagic) {
            return offset;
        }
    }
    return 0;
}

void* hs_allocExecutable(std::size_t size)
{
#if defined(_WIN32)
    return ::VirtualAlloc(nullptr, size, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE);
#else
    return ::mmap(nullptr, size, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
#endif
}

void hs_protectExecutable(void* code, std::size_t size)
{
#if defined(_WIN32)
    ulong previous;
    ::VirtualProtect(code, size, PAGE_EXECUTE_READ, &previous);
#else
    ::mprotect(code, size, PROT_READ | PROT_EXEC);
#endif
}

// ---------------------------------------------------------------- inline hook installation
// A hook is a 12-byte absolute jump, so the displaced prologue is replayed from a stub. The
// prologue is decoded first: the install is refused unless a whole-instruction boundary is
// reached within the patch and every displaced instruction is one the decoder knows. A
// relative branch or rip-relative operand is re-based onto the stub because its displacement
// depends on where the instruction sits. A branch that ends the prefix (thunk jump, ret)
// stops the copy early; the resume jump after the stub is then dead but harmless.

std::uintptr_t hs_moduleBase();

struct hs_decodedInstruction {
    std::size_t length;
    std::size_t ripDisp;     // offset of a rip-relative disp32 within the instruction, or hs_noOffset
    std::size_t branchDisp;  // offset of a relative disp32 within the instruction, or hs_noOffset
    bool        terminal;    // does not fall through
};

constexpr std::size_t hs_noOffset = static_cast<std::size_t>(-1);

// One instruction's length, or 0 when the shape is unknown. Covers compiler prologues and
// prologue-adjacent forms; anything outside that set is refused rather than guessed.
std::size_t hs_decodeInstruction(std::uint8_t const* code, hs_decodedInstruction& out)
{
    out = {0, hs_noOffset, hs_noOffset, false};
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
            out.ripDisp = cursor;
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
            out.branchDisp = cursor;
            cursor += 4;
        } else {
            bool const hasModRm =
                (op2 >= 0x10 && op2 <= 0x17) || (op2 >= 0x28 && op2 <= 0x2F)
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
    } else if (op == 0xE8) {
        out.branchDisp = cursor;
        cursor += 4;
    } else if (op == 0xE9) {
        out.branchDisp = cursor;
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
        case 0x8E: case 0x8F: case 0xD1: case 0xD3: case 0xFE: case 0xFF:
            if (!modRm()) { return 0; }
            break;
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

// Decodes until `saved` bytes are covered or the prefix stops falling through.
bool hs_planPrologue(
    std::uint8_t const*         target,
    std::size_t                 saved,
    hs_decodedInstruction*      plan,
    std::size_t&                count,
    std::size_t&                covered
)
{
    count = 0;
    covered = 0;
    while (covered < saved) {
        if (count == 8) { return false; }
        auto const length = hs_decodeInstruction(target + covered, plan[count]);
        if (length == 0) { return false; }
        covered += length;
        ++count;
        if (plan[count - 1].terminal) { break; }
    }
    return count > 0 && covered <= 32;
}

bool hs_installInlineHook(std::uintptr_t rva, void const* detour, void** trampoline, char const* label)
{
    auto const base = hs_moduleBase();
    if (base == 0) {
        setLastError("bedrock_server is not loaded");
        return false;
    }

    constexpr std::size_t saved = 12;
    auto* target = reinterpret_cast<std::uint8_t*>(base + rva);
    if (target[0] == 0xE9 || (target[0] == 0xFF && target[1] == 0x25)) {
        target = static_cast<std::uint8_t*>(hs_unwrapJump(target));
    }

    hs_decodedInstruction plan[8];
    std::size_t count = 0;
    std::size_t covered = 0;
    if (!hs_planPrologue(target, saved, plan, count, covered)) {
        std::string message = "prologue of ";
        message += label;
        message += " is not relocatable";
        setLastError(message.c_str());
        return false;
    }

    constexpr std::size_t resumeSize = 12;
    auto* const stub = static_cast<std::uint8_t*>(hs_allocExecutable(covered + resumeSize));
    if (stub == nullptr) {
        setLastError("execute memory allocation failed");
        return false;
    }
    auto const targetAddress = reinterpret_cast<std::uintptr_t>(target);
    auto const stubAddress = reinterpret_cast<std::uintptr_t>(stub);
    std::memcpy(stub, target, covered);

    auto const relocate = [&](std::size_t fieldOffset, std::size_t instructionEnd) {
        std::int32_t displacement;
        std::memcpy(&displacement, stub + fieldOffset, sizeof(displacement));
        auto const destination = static_cast<std::int64_t>(targetAddress + instructionEnd + displacement);
        auto const patched = destination - static_cast<std::int64_t>(stubAddress + instructionEnd);
        if (patched < INT32_MIN || patched > INT32_MAX) { return false; }
        auto const narrowed = static_cast<std::int32_t>(patched);
        std::memcpy(stub + fieldOffset, &narrowed, sizeof(narrowed));
        return true;
    };

    std::size_t offset = 0;
    for (std::size_t index = 0; index < count; ++index) {
        auto const& instruction = plan[index];
        auto const instructionEnd = offset + instruction.length;
        if (instruction.ripDisp != hs_noOffset
            && !relocate(offset + instruction.ripDisp, instructionEnd)) {
            setLastError("rip displacement does not fit the stub");
            return false;
        }
        if (instruction.branchDisp != hs_noOffset
            && !relocate(offset + instruction.branchDisp, instructionEnd)) {
            setLastError("branch displacement does not fit the stub");
            return false;
        }
        offset = instructionEnd;
    }

    auto const resume = targetAddress + covered;
    std::size_t cursor = covered;
    stub[cursor++] = 0x48;
    stub[cursor++] = 0xB8;
    std::memcpy(stub + cursor, &resume, sizeof(resume));
    cursor += sizeof(resume);
    stub[cursor++] = 0xFF;
    stub[cursor++] = 0xE0;
    hs_protectExecutable(stub, covered + resumeSize);
    *trampoline = stub;

    std::uint8_t patch[saved];
    std::size_t patchCursor = 0;
    patch[patchCursor++] = 0x48;
    patch[patchCursor++] = 0xB8;
    auto entry = reinterpret_cast<std::uintptr_t>(detour);
    std::memcpy(patch + patchCursor, &entry, sizeof(entry));
    patchCursor += sizeof(entry);
    patch[patchCursor++] = 0xFF;
    patch[patchCursor++] = 0xE0;

#if defined(_WIN32)
    DWORD previous;
    if (::VirtualProtect(target, saved, PAGE_EXECUTE_READWRITE, &previous) == 0) {
        setLastError("VirtualProtect failed");
        return false;
    }
    std::memcpy(target, patch, patchCursor);
    ::VirtualProtect(target, saved, previous, &previous);
    ::FlushInstructionCache(::GetCurrentProcess(), target, saved);
#else
    auto const pageSize = static_cast<std::uintptr_t>(::sysconf(_SC_PAGESIZE));
    auto const first = reinterpret_cast<std::uintptr_t>(target) & ~(pageSize - 1);
    auto const last = (reinterpret_cast<std::uintptr_t>(target) + saved - 1) & ~(pageSize - 1);
    if (::mprotect(
            reinterpret_cast<void*>(first),
            last - first + pageSize,
            PROT_READ | PROT_WRITE | PROT_EXEC
        )
        != 0) {
        setLastError("mprotect failed");
        return false;
    }
    std::memcpy(target, patch, patchCursor);
    __builtin___clear_cache(
        reinterpret_cast<char*>(target),
        reinterpret_cast<char*>(target + saved)
    );
    ::mprotect(reinterpret_cast<void*>(first), last - first + pageSize, PROT_READ | PROT_EXEC);
#endif

    return true;
}

// Registry capture.
//
// The runtime exposes no accessor for the CommandRegistry instance, but every command setup
// funnels through CommandRegistry::registerCommand with the registry as `this`. A first-use
// inline hook records it once the server starts; the adapter polls the getter until it lands.
// The RVAs are the 1.21.3.01 ones the surface was generated from (the module the generated
// table treats as the RVA base on each platform).

#if defined(_WIN32)
constexpr std::uintptr_t hs_captureRva = 13961584;  // ?registerCommand@CommandRegistry@@QEAAX...
#else
constexpr std::uintptr_t hs_captureRva = 94774528;  // _ZN15CommandRegistry15registerCommand...
#endif

std::uintptr_t hs_moduleBase()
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
    struct hs_moduleContext {
        std::uintptr_t base;
    };
    static std::uintptr_t const base = [] {
        hs_moduleContext context{0};
        ::dl_iterate_phdr(
            [](struct dl_phdr_info* info, std::size_t, void* data) {
                char const* name = info->dlpi_name != nullptr ? info->dlpi_name : "";
                char const* slash = std::strrchr(name, '/');
                char const* baseName = slash != nullptr ? slash + 1 : name;
                if (*baseName == '\0' || std::strcmp(baseName, "bedrock_server") == 0) {
                    static_cast<hs_moduleContext*>(data)->base =
                        static_cast<std::uintptr_t>(info->dlpi_addr);
                    return 1;
                }
                return 0;
            },
            &context
        );
        return context.base;
    }();
    return base;
#endif
}

// bedrock_runtime.dll does not exist on the monolithic server build, and the exe exports
// nothing, so both halves of the delay-load are answered from here: the dll "handle" is the
// server image itself, and each import name is a pinned RVA relative to that image. The RVAs
// are the ones the generated surface was produced from; they are pinned exactly like the
// table's offsets.
#if defined(_WIN32)
struct hs_delaySymbol {
    char const*    name;
    std::uintptr_t rva;
};

constexpr hs_delaySymbol hs_delaySymbols[] = {
#include "command_resolver.inc"
};

void* hs_delayAddress(char const* name)
{
    auto const base = hs_moduleBase();
    if (name == nullptr || base == 0) { return nullptr; }
    for (auto const& entry : hs_delaySymbols) {
        if (std::strcmp(entry.name, name) == 0) {
            return reinterpret_cast<void*>(base + entry.rva);
        }
    }
    return nullptr;
}

FARPROC WINAPI hs_delayHook(unsigned notify, PDelayLoadInfo info)
{
    std::fprintf(
        stderr, "[shim] dli notify=%u dll=%s name=%s\n", notify,
        info != nullptr && info->szDll != nullptr ? info->szDll : "?",
        info != nullptr && info->dlp.szProcName != nullptr ? info->dlp.szProcName : "?"
    );
    switch (notify) {
    case dliNotePreLoadLibrary:
    case dliFailLoadLib:
        if (info != nullptr && info->szDll != nullptr
            && ::_stricmp(info->szDll, "bedrock_runtime.dll") == 0) {
            return reinterpret_cast<FARPROC>(hs_moduleBase());
        }
        return nullptr;
    case dliNotePreGetProcAddress:
    case dliFailGetProc:
        return info != nullptr ? reinterpret_cast<FARPROC>(hs_delayAddress(info->dlp.szProcName))
                               : nullptr;
    default:
        return nullptr;
    }
}

void hs_installDelayResolver()
{
    // The hook variable is declared const since VS2015 Update 3 and delayimp.lib also defines
    // it read-only, so it is flipped writable for the one assignment instead of redefining it.
    auto* const slot = const_cast<PfnDliHook*>(&::__pfnDliNotifyHook2);
    DWORD previous;
    if (::VirtualProtect(slot, sizeof(slot), PAGE_READWRITE, &previous) != 0) {
        *slot = &hs_delayHook;
        ::VirtualProtect(slot, sizeof(slot), previous, &previous);
        std::fprintf(stderr, "[shim] dli hook installed (%d)\n", *slot == &hs_delayHook ? 1 : 0);
    } else {
        std::fprintf(stderr, "[shim] dli hook VirtualProtect failed %lu\n", ::GetLastError());
    }
}

// Fills the delay-import slots from the map directly, so the first call to an imported game
// function never reaches the delay helper at all. The loader has applied relocations by the
// time DllMain runs. Unmapped names keep their slot and fall back to the helper and its hook.
void hs_prefillDelayedImports()
{
    HMODULE self = nullptr;
    if (::GetModuleHandleExW(
            GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
            reinterpret_cast<LPCWSTR>(&hs_prefillDelayedImports),
            &self
        )
        == 0
        || self == nullptr) {
        return;
    }
    auto* const bytes = reinterpret_cast<std::uint8_t*>(self);
    auto* const dos = reinterpret_cast<IMAGE_DOS_HEADER const*>(bytes);
    if (dos->e_magic != IMAGE_DOS_SIGNATURE) { return; }
    auto* const nt = reinterpret_cast<IMAGE_NT_HEADERS64 const*>(bytes + dos->e_lfanew);
    if (nt->Signature != IMAGE_NT_SIGNATURE) { return; }
    auto const& directory = nt->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_DELAY_IMPORT];
    if (directory.VirtualAddress == 0) { return; }

    auto const serverBase = hs_moduleBase();
    if (serverBase == 0) { return; }

    auto* descr = reinterpret_cast<ImgDelayDescr*>(bytes + directory.VirtualAddress);
    std::size_t filled = 0;
    for (; descr->rvaDLLName != 0; ++descr) {
        if ((descr->grAttrs & dlattrRva) == 0) { continue; }
        if (::_stricmp(reinterpret_cast<char const*>(bytes + descr->rvaDLLName), "bedrock_runtime.dll") != 0) {
            continue;
        }
        auto* const thunks = reinterpret_cast<IMAGE_THUNK_DATA64*>(bytes + descr->rvaINT);
        auto* const iat = reinterpret_cast<void**>(bytes + descr->rvaIAT);
        for (std::size_t index = 0; thunks[index].u1.AddressOfData != 0; ++index) {
            if ((thunks[index].u1.Ordinal & IMAGE_ORDINAL_FLAG64) != 0) { continue; }
            auto* const byName =
                reinterpret_cast<IMAGE_IMPORT_BY_NAME const*>(bytes + thunks[index].u1.AddressOfData);
            auto* const address = hs_delayAddress(reinterpret_cast<char const*>(byName->Name));
            if (address == nullptr) { continue; }
            DWORD previous;
            if (::VirtualProtect(&iat[index], sizeof(void*), PAGE_READWRITE, &previous) != 0) {
                iat[index] = address;
                ::VirtualProtect(&iat[index], sizeof(void*), previous, &previous);
                ++filled;
            }
        }
        // Record the server image as the loaded module in case the helper still runs.
        auto* const hmodSlot = reinterpret_cast<HMODULE*>(bytes + descr->rvaHmod);
        DWORD previous;
        if (::VirtualProtect(hmodSlot, sizeof(HMODULE), PAGE_READWRITE, &previous) != 0) {
            *hmodSlot = reinterpret_cast<HMODULE>(serverBase);
            ::VirtualProtect(hmodSlot, sizeof(HMODULE), previous, &previous);
        }
    }
    std::fprintf(stderr, "[shim] dli slots prefilled %zu\n", filled);
}

// extern "C" so the CRT finds it; an anonymous-namespace DllMain would be mangled and the CRT
// would silently fall back to its own stub.
extern "C" BOOL WINAPI DllMain(HINSTANCE, DWORD reason, LPVOID)
{
    if (reason == DLL_PROCESS_ATTACH) {
        hs_installDelayResolver();
        hs_prefillDelayedImports();
    }
    return TRUE;
}
#endif

using hs_registerCommandFn = void (*)(
    ::CommandRegistry&,
    std::string const&,
    char const*,
    ::CommandPermissionLevel,
    ::CommandFlag,
    ::CommandFlag
);

std::atomic<void*> g_registry{nullptr};
std::atomic<bool> g_captureInstalled{false};
std::mutex g_captureMutex;
hs_registerCommandFn g_captureTrampoline = nullptr;
using hs_captureCallbackFn = void (*)(void*, void*);
hs_captureCallbackFn g_captureCallback = nullptr;
void* g_captureUserData = nullptr;
std::atomic<bool> g_captureCallbackFired{false};

// Runs in place of the first bytes of registerCommand: records the instance, hands it to the
// managed capture callback once, then continues through the relocated prologue. Only
// caller-saved registers are touched.
void hs_captureRegisterCommand(
    ::CommandRegistry&   self,
    std::string const&   name,
    char const*          description,
    ::CommandPermissionLevel permission,
    ::CommandFlag        first,
    ::CommandFlag        second
)
{
    g_registry.store(&self, std::memory_order_release);
    if (!g_captureCallbackFired.exchange(true, std::memory_order_acq_rel)) {
        if (g_captureCallback != nullptr) {
            g_captureCallback(&self, g_captureUserData);
        }
    }
    g_captureTrampoline(self, name, description, permission, first, second);
}

bool hs_installCapture()
{
    std::lock_guard lock{g_captureMutex};
#if defined(_WIN32)
    // Also done in DllMain; repeated here so an unreferenced DllMain cannot leave the delay
    // slots to the loader.
    hs_installDelayResolver();
    hs_prefillDelayedImports();
#endif
    if (g_captureInstalled.load(std::memory_order_acquire)) {
        return true;
    }

    void* trampoline = nullptr;
    if (!hs_installInlineHook(
            hs_captureRva,
            reinterpret_cast<void const*>(&hs_captureRegisterCommand),
            &trampoline,
            "CommandRegistry::registerCommand"
        )) {
        return false;
    }
    g_captureTrampoline = reinterpret_cast<hs_registerCommandFn>(trampoline);

    g_captureInstalled.store(true, std::memory_order_release);
    return true;
}

// Form responses.
//
// The server consumes ModalFormResponsePacket in ServerNetworkHandler::handle, a virtual
// override reached only through the packet dispatcher, so the response is surfaced from a
// second hook on that function. The request side needs no native code.
// The RVAs are the same pinned 1.21.3.01 recipe as the capture RVA.

#if defined(_WIN32)
constexpr std::uintptr_t hs_responseRva = 8964800;  // ?handle@ServerNetworkHandler@@UEAAX...ModalFormResponsePacket...
#else
constexpr std::uintptr_t hs_responseRva = 79112000; // _ZN20ServerNetworkHandler6handle...ModalFormResponsePacket
#endif

std::atomic<bool> g_uiInstalled{false};
std::mutex g_uiMutex;
using hs_uiResponseFn = void (*)(void*, ::NetworkIdentifier const&, ::ModalFormResponsePacket const&);
hs_uiResponseFn g_uiTrampoline = nullptr;
HosihikariFormCallback g_uiCallback = nullptr;
void* g_uiUserData = nullptr;

// Runs in place of the dispatch entry: decodes the response, hands it to the managed
// callback, then always continues through the relocated prologue so vanilla processing (which
// also closes the server-side form state) still runs. The packet is borrowed, never freed.
void hs_uiHandle(void* self, ::NetworkIdentifier const& source, ::ModalFormResponsePacket const& packet)
{
    if (g_uiCallback != nullptr) {
        try {
            HosihikariFormResponse response{};
            response.form_id = packet.mFormId;
            // The dispatcher hands this function the object 0x10 bytes into ServerNetworkHandler;
            // getServerPlayer() unbinds that the same way. _getServerPlayer is a private virtual,
            // so it is reached through its vtable slot (index 2, matching the engine's own
            // dispatch above) instead of a devirtualized import.
            auto& handler = ll::memory::dAccess<::ServerNetworkHandler>(self, -16);
            using hs_getServerPlayerFn = ::ServerPlayer* (*)(
                ::ServerNetworkHandler&,
                ::NetworkIdentifier const&,
                ::SubClientId
            );
            auto* const getPlayer = reinterpret_cast<hs_getServerPlayerFn>(
                (*reinterpret_cast<void***>(&handler))[2]
            );
            response.player = getPlayer(
                handler,
                source,
                static_cast<::SubClientId>(packet.mClientSubId)
            );
            if (packet.mFormCancelReason.has_value()) {
                response.kind = hs_form_close;
            } else if (packet.mJSONResponse.has_value()) {
                auto const& value = *packet.mJSONResponse;
                if (value.isBool()) {
                    response.kind = hs_form_choice;
                    response.choice = value.asBool(false) ? 1 : 0;
                } else if (value.isIntegral()) {
                    response.kind = hs_form_index;
                    response.index = value.asUInt64(0);
                }
            }
            g_uiCallback(g_uiUserData, &response);
        } catch (...) {
            setLastError("form response callback threw");
        }
    }
    g_uiTrampoline(self, source, packet);
}

bool hs_installUiHook()
{
    std::lock_guard lock{g_uiMutex};
#if defined(_WIN32)
    hs_installDelayResolver();
    hs_prefillDelayedImports();
#endif
    if (g_uiInstalled.load(std::memory_order_acquire)) {
        return true;
    }

    void* trampoline = nullptr;
    if (!hs_installInlineHook(
            hs_responseRva,
            reinterpret_cast<void const*>(&hs_uiHandle),
            &trampoline,
            "ServerNetworkHandler::handle(ModalFormResponsePacket)"
        )) {
        return false;
    }
    g_uiTrampoline = reinterpret_cast<hs_uiResponseFn>(trampoline);
    g_uiInstalled.store(true, std::memory_order_release);

    return true;
}

template <class Fn>
class hs_nativeClosure;

template <class Ret, class... Args>
class hs_nativeClosure<Ret(Args...)> {
    static inline Ret impl(uintptr_t data, Args... args)
    {
        volatile std::uintptr_t magic = hs_closureMagic;
        auto stored = reinterpret_cast<PackedData*>(magic);
        return stored->func(stored->data, std::forward<Args>(args)...);
    }
    static inline std::size_t offset = hs_volatileOffset(&impl);
    static inline std::size_t codeSize = offset + sizeof(hs_closureStub);

public:
    using origin_fn = Ret(uintptr_t, Args...);
    using closure_fn = Ret(Args...);

    struct PackedData {
        origin_fn* func;
        uintptr_t data;
    } stored;

    void* code;

    hs_nativeClosure(origin_fn* func, uintptr_t data) : stored{func, data}
    {
        auto* implBytes = static_cast<std::uint8_t*>(hs_unwrapJump(&impl));
        code = hs_allocExecutable(codeSize);
        std::memcpy(code, implBytes, offset);
        new (static_cast<std::uint8_t*>(code) + offset) hs_closureStub{
            reinterpret_cast<std::uintptr_t>(&stored),
            0x50,
            {0x48, 0xB8},
            reinterpret_cast<std::uintptr_t>(implBytes) + offset + sizeof(std::uintptr_t) - 1,
            {0xFF, 0xE0},
        };
        hs_protectExecutable(code, codeSize);
    }

    hs_nativeClosure(hs_nativeClosure const&) = delete;
    hs_nativeClosure& operator=(hs_nativeClosure const&) = delete;

    ~hs_nativeClosure()
    {
#if defined(_WIN32)
        if (code) {
            ::VirtualFree(code, 0, MEM_RELEASE);
        }
#else
        if (code) {
            ::munmap(code, codeSize);
        }
#endif
    }

    closure_fn* get() const { return reinterpret_cast<closure_fn*>(code); }
};

// ---------------------------------------------------------------------------- command object

struct hs_slot {
    std::variant<int, float, std::string> value;
    bool present;
};

struct hs_context;

class hs_command final : public ::Command {
public:
    using invoke_fn = void (*)(
        void*,
        ::CommandOrigin const*,
        ::CommandOutput*,
        ::Command const*,
        hs_arg_view const*,
        std::size_t
    );

    hs_context const* context;

    explicit hs_command(hs_context const* context);

    hs_slot* slot(std::size_t index) noexcept
    {
        return reinterpret_cast<hs_slot*>(this + 1) + index;
    }
    hs_slot const* slot(std::size_t index) const noexcept
    {
        return reinterpret_cast<hs_slot const*>(this + 1) + index;
    }

    void execute(::CommandOrigin const& origin, ::CommandOutput& output) const override;

    static void* operator new(std::size_t base, std::size_t count)
    {
        return ::operator new(base + count * sizeof(hs_slot));
    }
    static void operator delete(void* block) { ::operator delete(block); }
    static void operator delete(void* block, std::size_t) { ::operator delete(block); }
};

struct hs_context {
    using invoke_fn = hs_command::invoke_fn;

    invoke_fn invoke{nullptr};
    void* user_data{nullptr};
    std::vector<std::int32_t> kinds;
    std::vector<bool> optional;
    std::vector<std::string> arg_names;
    hs_nativeClosure<std::unique_ptr<::Command>()> factory;

    std::size_t arg_count() const noexcept { return kinds.size(); }

    hs_context() : factory(&hs_factory, reinterpret_cast<std::uintptr_t>(this)) {}

    static std::unique_ptr<::Command> hs_factory(std::uintptr_t data)
    {
        auto* context = reinterpret_cast<hs_context*>(data);
        return std::unique_ptr<::Command>(new (context->arg_count()) hs_command(context));
    }
};

hs_command::hs_command(hs_context const* context) : context(context)
{
    for (std::size_t index = 0; index < context->arg_count(); ++index) {
        auto* item = slot(index);
        switch (context->kinds[index]) {
        case hs_arg_float:
            item->value.emplace<float>(0.0F);
            break;
        case hs_arg_string:
            item->value.emplace<std::string>();
            break;
        default:
            item->value.emplace<int>(0);
            break;
        }
        item->present = false;
    }
}

void hs_command::execute(::CommandOrigin const& origin, ::CommandOutput& output) const
{
    auto const& registration = *context;
    try {
        std::vector<std::string> texts(registration.arg_count());
        std::vector<hs_arg_view> views(registration.arg_count());
        for (std::size_t index = 0; index < registration.arg_count(); ++index) {
            auto const* item = slot(index);
            auto& view = views[index];
            view.present = item->present ? 1 : 0;
            if (!item->present) {
                view.text = {nullptr, 0};
                continue;
            }
            auto& text = texts[index];
            switch (registration.kinds[index]) {
            case hs_arg_float:
                text.resize(64);
                text.resize(static_cast<std::size_t>(std::to_chars(
                                                         text.data(),
                                                         text.data() + text.size(),
                                                         std::get<float>(item->value)
                ).ptr
                                                       - text.data()));
                view.text = {text.data(), text.size()};
                break;
            case hs_arg_string: {
                auto const& source = std::get<std::string>(item->value);
                view.text = {source.data(), source.size()};
                break;
            }
            case hs_arg_bool:
                text = std::get<int>(item->value) != 0 ? "true" : "false";
                view.text = {text.data(), text.size()};
                break;
            default:
                text.resize(32);
                text.resize(static_cast<std::size_t>(std::to_chars(
                                                         text.data(),
                                                         text.data() + text.size(),
                                                         std::get<int>(item->value)
                ).ptr
                                                       - text.data()));
                view.text = {text.data(), text.size()};
                break;
            }
        }
        registration.invoke(registration.user_data, &origin, &output, this, views.data(), views.size());
    }
    catch (std::exception const& error) {
        output.error(std::string{error.what()});
    }
    catch (...) {
        output.error(std::string{"unknown native error"});
    }
}

// ---------------------------------------------------------------------------- registrations

std::mutex g_mutex;
std::unordered_map<std::string, hs_context*> g_registrations;

std::string hs_lower(std::string_view text)
{
    std::string result{text};
    for (auto& character : result) {
        if (character >= 'A' && character <= 'Z') {
            character = static_cast<char>(character - 'A' + 'a');
        }
    }
    return result;
}

// Fills the shape record from the spec list; the caller holds `g_mutex`.
void hs_applyShape(
    hs_context& context,
    hs_arg_spec const* args,
    std::size_t arg_count,
    void* invoke,
    void* user_data
)
{
    context.invoke = reinterpret_cast<hs_context::invoke_fn>(invoke);
    context.user_data = user_data;
    context.kinds.clear();
    context.optional.clear();
    context.arg_names.clear();
    for (std::size_t index = 0; index < arg_count; ++index) {
        context.kinds.push_back(args[index].kind);
        context.optional.push_back(false);
        context.arg_names.emplace_back(args[index].name.data, args[index].name.data ? args[index].name.size : 0);
    }
}

// Field-wise equality of two parameter lists. `CommandParameterData::operator==` has no public
// symbol in the server image, so the comparison is spelled out here.
bool hs_sameParameters(
    std::vector<::CommandParameterData> const& left,
    std::vector<::CommandParameterData> const& right
)
{
    if (left.size() != right.size()) { return false; }
    for (std::size_t index = 0; index < left.size(); ++index) {
        auto const& a = left[index];
        auto const& b = right[index];
        if (a.mTypeIndex.value != b.mTypeIndex.value || a.mParse != b.mParse || a.mParamType != b.mParamType
            || a.mName != b.mName || a.mEnumNameOrPostfix != b.mEnumNameOrPostfix || a.mSubChain != b.mSubChain
            || a.mOffset != b.mOffset || a.mSettedOffset != b.mSettedOffset || a.mIsOptional != b.mIsOptional) {
            return false;
        }
    }
    return true;
}

// Creates the signature (once) and the matching overload. `g_mutex` is held.
int hs_registerLocked(::CommandRegistry& registry, std::string const& name, std::string const& description, int permission, unsigned short flags)
{
    auto* signature = registry.findCommand(name);
    auto existing = g_registrations.find(name);
    if (signature != nullptr && existing == g_registrations.end()) {
        setLastError("the command name is already registered by another owner");
        return -2;
    }
    if (signature == nullptr) {
        registry.registerCommand(
            name,
            description.c_str(),
            static_cast<::CommandPermissionLevel>(permission),
            ::CommandFlag{static_cast<::CommandFlagValue>(flags)},
            ::CommandFlag{::CommandFlagValue::None}
        );
        signature = registry.findCommand(name);
        if (signature == nullptr) {
            setLastError("registering the command produced no signature");
            return -1;
        }
    }

    auto& context = *existing->second;
    std::vector<::CommandParameterData> params;
    params.reserve(context.arg_count());
    auto const slotBase = static_cast<int>(sizeof(hs_command));
    auto const stride = static_cast<int>(sizeof(hs_slot));
    for (std::size_t index = 0; index < context.arg_count(); ++index) {
        auto slotOffset = slotBase + static_cast<int>(index) * stride;
        auto presentOffset = slotOffset + static_cast<int>(offsetof(hs_slot, present));
        ::CommandParameterData::ParseFn parser = nullptr;
        auto type = ::Bedrock::type_id<::CommandRegistry, int>();
        switch (context.kinds[index]) {
        case hs_arg_float:
            parser = &::CommandRegistry::parse<float>;
            type = ::Bedrock::type_id<::CommandRegistry, float>();
            break;
        case hs_arg_string:
            parser = &::CommandRegistry::parse<std::string>;
            type = ::Bedrock::type_id<::CommandRegistry, std::string>();
            break;
        default:
            // Boolean arguments parse as int and are converted by the adapter: the runtime
            // exports no parse<bool> instantiation, so the inline template body always fails.
            parser = &::CommandRegistry::parse<int>;
            type = ::Bedrock::type_id<::CommandRegistry, int>();
            break;
        }
        // The 9-parameter constructor is the one the runtime actually exports; the 8-parameter
        // shorthand declaration in the header has no public symbol in the server image.
        params.emplace_back(
            type,
            parser,
            context.arg_names[index].c_str(),
            ::CommandParameterDataType::Basic,
            nullptr,
            nullptr,
            slotOffset,
            context.optional[index],
            presentOffset
        );
    }

    for (auto& overload : signature->overloads) {
        if (hs_sameParameters(overload.params, params)) {
            overload.alloc = context.factory.get();
            return 0;
        }
    }

    signature->overloads.emplace_back(::CommandVersion{}, context.factory.get());
    auto& overload = signature->overloads.back();
    overload.params = std::move(params);
    registry.registerOverloadInternal(*signature, overload);
    return 0;
}

}  // namespace

extern "C" {

HOSIHIKARI_SHIM_EXPORT const char* hosihikari_bedrock_command_last_error() noexcept
{
    return lastError();
}

// The live registry, or null while the server has not reached its command setup. Installs the
// capture hook on first use; a null return is retried by the caller.
HOSIHIKARI_SHIM_EXPORT void* hosihikari_bedrock_command_registry() noexcept
{
    try {
        if (g_registry.load(std::memory_order_acquire) == nullptr && !hs_installCapture()) {
            return nullptr;
        }
        return g_registry.load(std::memory_order_acquire);
    }
    catch (std::exception const& error) {
        setLastError(error.what());
        return nullptr;
    }
    catch (...) {
        setLastError("unknown native error");
        return nullptr;
    }
}

// Registers a one-shot callback that receives the registry in place, on the server thread, at the
// first registration. Queued commands are flushed in the callback, so they never race the
// engine's own setup. If the registry was already captured, the callback runs immediately.
HOSIHIKARI_SHIM_EXPORT int hosihikari_bedrock_command_capture(void* callback, void* user_data) noexcept
{
    try {
        if (callback == nullptr) {
            setLastError("capture callback is null");
            return -1;
        }
        {
            std::lock_guard lock{g_captureMutex};
            g_captureCallback = reinterpret_cast<hs_captureCallbackFn>(callback);
            g_captureUserData = user_data;
        }
        auto* const registry = g_registry.load(std::memory_order_acquire);
        if (registry != nullptr) {
            if (!g_captureCallbackFired.exchange(true, std::memory_order_acq_rel)) {
                g_captureCallback(registry, g_captureUserData);
            }
            return 0;
        }
        return hs_installCapture() ? 0 : -1;
    }
    catch (std::exception const& error) {
        setLastError(error.what());
        return -1;
    }
    catch (...) {
        setLastError("unknown native error");
        return -1;
    }
}

// 0 absent, 1 registered by this module, 2 registered by someone else.
HOSIHIKARI_SHIM_EXPORT int hosihikari_bedrock_command_probe(void* registry,
                                                           HosihikariStringView name) noexcept
{
    try {
        auto key = hs_lower(std::string_view{name.data, name.data ? name.size : 0});
        std::lock_guard lock{g_mutex};
        auto* signature = static_cast<::CommandRegistry*>(registry)->findCommand(key);
        if (signature == nullptr) {
            return 0;
        }
        return g_registrations.contains(key) ? 1 : 2;
    }
    catch (std::exception const& error) {
        setLastError(error.what());
        return -1;
    }
    catch (...) {
        setLastError("unknown native error");
        return -1;
    }
}

// Creates the registration on first use and refreshes the handler afterwards. `token` is the
// context pointer; it stays valid for the process. `optionalCount` trailing entries are
// optional, as the parser wants them.
HOSIHIKARI_SHIM_EXPORT int hosihikari_bedrock_command_register(void* registry,
                                                              HosihikariStringView name,
                                                              HosihikariStringView description,
                                                              int permission,
                                                              unsigned short flags,
                                                              hs_arg_spec const* args,
                                                              std::size_t arg_count,
                                                              std::size_t optionalCount,
                                                              void* invoke,
                                                              void* user_data,
                                                              void** token) noexcept
{
    try {
        if (registry == nullptr || invoke == nullptr) {
            setLastError("registry or invoke pointer is null");
            return -1;
        }
        if (arg_count > 32 || optionalCount > arg_count) {
            setLastError("invalid argument shape");
            return -1;
        }

        auto key = hs_lower(std::string_view{name.data, name.data ? name.size : 0});
        auto text = std::string{description.data, description.data ? description.size : 0};

        std::lock_guard lock{g_mutex};
        auto found = g_registrations.find(key);
        if (found == g_registrations.end()) {
            found = g_registrations.emplace(key, new hs_context()).first;
        }
        auto& context = *found->second;
        hs_applyShape(context, args, arg_count, invoke, user_data);
        // Optional arguments are the trailing ones.
        for (std::size_t index = 0; index < arg_count; ++index) {
            context.optional[index] = index >= arg_count - optionalCount;
        }
        if (token != nullptr) {
            *token = &context;
        }
        return hs_registerLocked(*static_cast<::CommandRegistry*>(registry), key, text, permission, flags);
    }
    catch (std::exception const& error) {
        setLastError(error.what());
        return -1;
    }
    catch (...) {
        setLastError("unknown native error");
        return -1;
    }
}

HOSIHIKARI_SHIM_EXPORT const char* hosihikari_bedrock_command_sender_name(::CommandOrigin const* origin) noexcept
{
    static thread_local std::string name;
    try {
        name = origin->getName();
        return name.c_str();
    }
    catch (...) {
        return "";
    }
}

HOSIHIKARI_SHIM_EXPORT void* hosihikari_bedrock_command_sender_player(::CommandOrigin const* origin) noexcept
{
    try {
        // The managed adapter borrows this as a Player, so filter here: only a player origin's
        // entity is one. Other origins keep the slot empty.
        if (origin->getOriginType() != ::CommandOriginType::Player) {
            return nullptr;
        }
        return origin->getEntity();
    }
    catch (...) {
        return nullptr;
    }
}

HOSIHIKARI_SHIM_EXPORT int hosihikari_bedrock_command_sender_permission(::CommandOrigin const* origin) noexcept
{
    try {
        // The numbering matches the managed contract one-to-one (Any = 0).
        return static_cast<int>(origin->getPermissionsLevel());
    }
    catch (...) {
        return 0;
    }
}

HOSIHIKARI_SHIM_EXPORT void hosihikari_bedrock_command_output_success(::CommandOutput* output,
                                                                     HosihikariStringView line) noexcept
{
    try {
        output->success(std::string{line.data, line.data ? line.size : 0});
    }
    catch (...) {
    }
}

HOSIHIKARI_SHIM_EXPORT void hosihikari_bedrock_command_output_error(::CommandOutput* output,
                                                                   HosihikariStringView line) noexcept
{
    try {
        output->error(std::string{line.data, line.data ? line.size : 0});
    }
    catch (...) {
    }
}

// Sends a borrowed packet through the player. The projected Player::sendNetworkPacket is an empty
// stub on this surface, so the send has to go through the object's virtual slot here.
HOSIHIKARI_SHIM_EXPORT void hosihikari_bedrock_player_send_packet(void* player_actor, void* packet) noexcept
{
    try {
        auto* const player = static_cast<::Player*>(reinterpret_cast<::Actor*>(player_actor));
        player->sendNetworkPacket(*static_cast<::Packet*>(packet));
    }
    catch (...) {
    }
}

HOSIHIKARI_SHIM_EXPORT const char* hosihikari_bedrock_ui_last_error() noexcept
{
    return lastError();
}

// Installs the response hook on first use and stores the callback either way; re-attaching
// only swaps it. Every form response is delivered, so the managed side owns the id map.
HOSIHIKARI_SHIM_EXPORT int hosihikari_bedrock_ui_attach(void* callback, void* user_data) noexcept
{
    try {
        if (callback == nullptr) {
            setLastError("form callback is null");
            return -1;
        }
        {
            std::lock_guard lock{g_uiMutex};
            g_uiCallback = reinterpret_cast<HosihikariFormCallback>(callback);
            g_uiUserData = user_data;
        }
        return hs_installUiHook() ? 0 : -1;
    }
    catch (std::exception const& error) {
        setLastError(error.what());
        return -1;
    }
    catch (...) {
        setLastError("unknown native error");
        return -1;
    }
}

}  // extern "C"
