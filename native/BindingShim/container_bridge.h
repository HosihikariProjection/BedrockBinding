// Container transaction bridge for the Bedrock surface.
//
// The self-hosted 1.21.3 shim has no container event of its own, so detours over the Bedrock
// server's legacy InventoryTransaction::executeFull and modern
// ItemStackRequestActionHandler::handleRequestAction feed the managed event capability. Before
// the action or transaction runs, the bridge reports one version 4 transaction record so the
// callback can cancel it or rewrite change quantities; after a successful execution it reports
// one version 3 record per net container-side stack change, with the open block container's
// coordinates and container type when the player's open container manager can be read. The
// record layouts and callback semantics match the Endstone container bridge. This header is
// deliberately local to the shim rather than part of the shared binding ABI.
#pragma once

#include <cstddef>
#include <cstdint>

#include "hosihikari_abi.h"

extern "C" {

enum HosihikariContainerAction : std::int32_t {
    hs_container_added   = 0, // the stack went into the container
    hs_container_removed = 1, // the stack came out of the container
};

constexpr std::uint32_t hs_container_event_version = 3;
constexpr std::uint32_t hs_container_transaction_event_version = 4;

struct HosihikariContainerEvent {
    std::uint32_t        size;           // sizeof(HosihikariContainerEvent)
    std::uint32_t        version;        // hs_container_event_version
    void*                player;         // Bedrock Player*, borrowed for the callback only
    HosihikariStringView player_name;    // UTF-8, borrowed
    HosihikariStringView player_xuid;    // UTF-8, borrowed; may be empty
    HosihikariStringView world;          // dimension name, borrowed; may be empty
    HosihikariStringView item_type;      // e.g. minecraft:stone, borrowed
    std::int32_t         container_id;   // Bedrock ContainerID of the container source
    std::int32_t         container_type; // legacy ContainerType value, or -1 when unreadable
    std::int32_t         x;              // container block coordinates when has_block is 1
    std::int32_t         y;
    std::int32_t         z;
    std::int32_t         has_block;      // 1 when x/y/z came from the open block container
    std::int32_t         amount;         // changed stack count
    std::int32_t         action;         // HosihikariContainerAction
    std::int32_t         slot;           // InventoryAction slot, or -1 when unknown

    // Version 3 additions, in declaration order after the version-2 record.
    std::int32_t         player_slot;         // uniquely paired player inventory slot, or -1
    std::int32_t         item_data;           // moved stack aux/data value
    HosihikariStringView item_display_name;   // display.Name raw UTF-8, borrowed; may be empty
    HosihikariStringView item_lore;           // display.Lore as a UTF-8 JSON string array, borrowed
};

// Version 4 pre-execution record. The callback is invoked with a pointer to this object cast to
// HosihikariContainerEvent*; size and version identify the record before the common header ends.
// changes is borrowed for the callback only and is ordered like the version 3 success records.
struct HosihikariContainerTransactionChange {
    std::int32_t         slot;                 // InventoryAction slot, or -1 when unknown
    std::int32_t         player_slot;          // paired player inventory slot, or -1
    std::int32_t         amount;               // net changed stack count before write-back
    std::int32_t         action;               // HosihikariContainerAction
    std::int32_t         item_data;            // moved stack aux/data value
    std::int32_t         write_amount;         // in: amount; out: >= 1 to rewrite the change
    std::int32_t         reserved;             // 0
    std::int32_t         pad;                  // 0
    HosihikariStringView item_type;            // e.g. minecraft:stone, borrowed
    HosihikariStringView item_display_name;    // display.Name raw UTF-8, borrowed; may be empty
    HosihikariStringView item_lore;            // display.Lore as a UTF-8 JSON array, borrowed
};

// Short alias for adapters that use the shorter name from the capability contract.
using HosihikariContainerChange = HosihikariContainerTransactionChange;

struct HosihikariContainerTransactionEvent {
    std::uint32_t                         size;           // sizeof(HosihikariContainerTransactionEvent)
    std::uint32_t                         version;        // hs_container_transaction_event_version
    void*                                 player;         // Bedrock Player*, borrowed for the callback only
    HosihikariStringView                  player_name;    // UTF-8, borrowed
    HosihikariStringView                  player_xuid;    // UTF-8, borrowed; may be empty
    HosihikariStringView                  world;          // dimension name, borrowed; may be empty
    std::int32_t                          x;              // container block coordinates when has_block is 1
    std::int32_t                          y;
    std::int32_t                          z;
    std::int32_t                          has_block;      // 1 when x/y/z came from the open block container
    std::int32_t                          container_id;   // Bedrock ContainerID of the container source
    std::int32_t                          container_type; // legacy ContainerType value, or -1 when unreadable
    std::uint32_t                         change_count;   // number of entries in changes
    std::int32_t                          cancel;         // in: 0; out: 1 to cancel the whole transaction
    HosihikariContainerTransactionChange* changes;        // borrowed for the callback only
};

typedef void (*HosihikariContainerCallback)(void* user_data, HosihikariContainerEvent* event);

// Installs the detour and registers the single owner callback. Re-attaching with the same
// callback and user data is a no-op; a different owner fails. Returns 0 on success.
HOSIHIKARI_SHIM_EXPORT int hosihikari_bedrock_container_attach(void* callback, void* user_data) noexcept;

// Removes the detour and waits (bounded) for in-flight callbacks to drain.
HOSIHIKARI_SHIM_EXPORT void hosihikari_bedrock_container_detach() noexcept;

HOSIHIKARI_SHIM_EXPORT const char* hosihikari_bedrock_container_last_error() noexcept;

}  // extern "C"
