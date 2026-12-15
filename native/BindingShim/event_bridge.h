// Player event bridge for the Bedrock surface.
//
// The self-hosted carrier has no event source of its own, so three inline hooks on
// ServerNetworkHandler feed the managed event capability: handle(TextPacket) for player chat,
// handle(SetLocalPlayerAsInitializedPacket) for a player entering the world, and onDisconnect
// for leaves. This header carries the callback layout shared with the managed adapter
// (Hosihikari.Extension.Event.Bedrock). It is deliberately local to the shim rather than part
// of the shared binding ABI.
#pragma once

#include <cstddef>
#include <cstdint>

#include "hosihikari_abi.h"

extern "C" {

enum HosihikariEventKind : std::int32_t {
    hs_event_join  = 0,
    hs_event_leave = 1,
    hs_event_chat  = 2,
};

enum HosihikariEventAction : std::int32_t {
    hs_event_allow   = 0,
    hs_event_cancel  = 1, // chat: suppress the vanilla broadcast
    hs_event_rewrite = 2, // chat: broadcast the bytes written to `rewrite`
};

constexpr std::uint32_t hs_event_version = 1;

struct HosihikariEvent {
    std::uint32_t         size;    // sizeof(HosihikariEvent)
    std::uint32_t         version; // hs_event_version
    std::int32_t          kind;    // HosihikariEventKind
    std::int32_t          action;  // out: HosihikariEventAction (chat only)
    void*                 player;  // ServerPlayer*, borrowed for the callback only
    HosihikariStringView  name;    // UTF-8, borrowed
    HosihikariStringView  xuid;    // UTF-8, borrowed; may be empty
    HosihikariStringView  message; // chat only, UTF-8, borrowed
    char*                 rewrite; // chat only, out buffer owned by the shim
    std::size_t           rewrite_capacity;
    std::size_t           rewrite_size; // out: bytes written; 0 = no rewrite
};

typedef void (*HosihikariEventCallback)(void* user_data, HosihikariEvent* event);

// Installs the three hooks and registers the single owner callback. Re-attaching with the same
// callback and user data is a no-op; a different owner fails. Returns 0 on success.
HOSIHIKARI_SHIM_EXPORT int hosihikari_bedrock_event_attach(void* callback, void* user_data) noexcept;

// Removes the hooks and waits (bounded) for in-flight callbacks to drain.
HOSIHIKARI_SHIM_EXPORT void hosihikari_bedrock_event_detach() noexcept;

HOSIHIKARI_SHIM_EXPORT const char* hosihikari_bedrock_event_last_error() noexcept;

}  // extern "C"
