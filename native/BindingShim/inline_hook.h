// Inline patching: prologue decoding and relocation, executable stubs, protection changes and
// (on Windows) thread suspension around a patch. Shared by the command capture, the UI response
// hook and the general hook bridge.
#pragma once

#include <cstddef>
#include <cstdint>
#include <string>

namespace hosihikari {
namespace inline_hook {

// One instruction's shape, for prologue planning. `rip_disp`/`branch_disp` are byte offsets of
// the displacement field inside the instruction; `rel8` marks a one-byte branch displacement.
struct decoded_instruction {
    std::size_t length;
    std::size_t rip_disp;
    std::size_t branch_disp;
    bool        rel8;
    bool        terminal;
};

constexpr std::size_t no_offset = static_cast<std::size_t>(-1);

// One instruction's length, or 0 when the shape is unknown.
std::size_t decode_instruction(std::uint8_t const* code, decoded_instruction& out);

// Decodes until `saved` bytes are covered or a terminal instruction ends the prefix.
bool plan_prologue(
    std::uint8_t const*    target,
    std::size_t            saved,
    decoded_instruction*   plan,
    std::size_t&           count,
    std::size_t&           covered
);

// Follows a plain jmp thunk (`E9 rel32`, `FF 25`) to its destination.
void* unwrap_jump(void* fn);

// Fresh executable allocation (RW while written, then protected by protect_executable).
void* allocate_executable(std::size_t size);

// Switches a written stub to read/execute. Returns false on failure.
bool protect_executable(void* code, std::size_t size);

// Switches a stub to read/write/execute: its pointer slot is rewritten at runtime.
bool protect_executable_writable(void* code, std::size_t size);

// Writes machine code at `address`, changing page protection for exactly the touched pages and
// restoring it afterwards. `suspend` pauses the other threads (Windows only) for the write.
bool write_code(void* address, void const* bytes, std::size_t size, bool suspend);

// Whether `address` lies in a mapped, executable region of a loaded image.
bool is_executable(void const* address);

std::uintptr_t module_base();

// A finished installation: the resolved (unwrapped) target, the prologue bytes captured before
// patching, and a trampoline that replays them and jumps to `target + covered`.
struct installation {
    void*        target;
    void*        detour;
    void*        trampoline;
    std::size_t  covered;
    std::uint8_t saved[32];
};

// Plans and writes no target bytes yet: decodes the prologue, builds the trampoline and captures
// the prologue. The caller patches the target through `commit_patch` when ready.
bool prepare_installation(
    void*                address,
    void const*          detour,
    installation&        out,
    char const*          label,
    std::string&         error
);

// Writes the 12-byte absolute jump to the (already planned) target.
bool commit_patch(installation const& state, bool suspend);

}  // namespace inline_hook
}  // namespace hosihikari
