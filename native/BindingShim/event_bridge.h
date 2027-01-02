// Player event bridge for the Bedrock surface.
//
// The self-hosted carrier has no event source of its own, so inline hooks through the shared hook
// bridge feed the managed event capability. This header carries the callback layout shared with
// the managed adapter (Hosihikari.Extension.Event.Bedrock). It is deliberately local to the shim
// rather than part of the shared binding ABI.
//
// Version 1 covered player join, leave and chat (ServerNetworkHandler hooks). Version 2 appends a
// fixed field block after the original 96-byte record for the block, interaction, command, death
// and item events; the join/leave/chat fields keep their meaning, and kinds that do not use an
// appended field leave it zeroed (or an empty string view). Version 3 appends the interaction
// face and block-local click position; earlier fields keep their offsets and meaning. Version 4
// appends the block-place replaced and against block snapshots after the version 3 record;
// earlier fields keep their offsets and meaning. Version 5 appends the entity-death killer
// entity id/type and the player death message (text and parameter JSON array) after the
// version 4 record; earlier fields keep their offsets and meaning. Version 6 appends drop/pickup
// item metadata and the pickup slot hint after the version 5 record; earlier fields keep their
// offsets and meaning. Version 7 appends the entity id used by the entity/block events (kinds
// 10-13) after the version 6 record; earlier fields keep their offsets and meaning. Version 8
// appends the knockback source/vector and teleport from/to fields for kinds 14-15 after the
// version 7 record. Version 9 appends the cook item snapshots and piston direction after the
// version 8 record for kinds 16-19. Version 10 appends the world-event state after the version 9
// record for kinds 20-25. Kinds 0-9 keep reporting version 6 and the 488-byte legacy size; kinds
// 10-13 report version 7 and 496 bytes; kinds 14-15 report version 8 and 576 bytes; kinds 16-19
// report version 9 and 624 bytes; kinds 20-25 report version 10 and 632 bytes. The size field
// tells the adapter how much of the record the shim filled.
#pragma once

#include <cstddef>
#include <cstdint>

#include "hosihikari_abi.h"

extern "C" {

enum HosihikariEventKind : std::int32_t {
    hs_event_join              = 0,
    hs_event_leave             = 1,
    hs_event_chat              = 2,
    hs_event_block_break       = 3, // cancel: suppress the block destruction
    hs_event_block_place       = 4, // cancel: suppress the placement
    hs_event_player_interact   = 5, // cancel: suppress the interaction
    hs_event_player_command    = 6, // cancel: skip execution; rewrite: run the rewritten line
    hs_event_entity_death      = 7, // allow only
    hs_event_player_drop_item  = 8, // cancel: suppress the drop
    hs_event_player_pickup_item = 9, // cancel: suppress the pickup
    hs_event_entity_spawn      = 10, // mob spawn path (Spawner::spawnMob); cancel: return null, no spawn
    hs_event_entity_remove     = 11, // allow only; non-player actor remove
    hs_event_entity_explode    = 12, // cancel: suppress the explosion
    hs_event_block_explode     = 13, // cancel: suppress the explosion
    hs_event_entity_knockback  = 14, // knockback applied; cancel: restore the position delta
    hs_event_entity_teleport   = 15, // cancel: skip the teleport; rewrite: use `to_*`
    hs_event_block_cook        = 16, // cancel: skip finishing the campfire cook
    hs_event_block_piston_extend = 17, // cancel: leave the piston unextended
    hs_event_block_piston_retract = 18, // cancel: leave the piston unretracted
    hs_event_leaves_decay      = 19, // cancel: keep the leaves block and its drops
    hs_event_chunk_load        = 20, // allow only; chunk coordinates in x/z
    hs_event_chunk_unload      = 21, // allow only; chunk coordinates in x/z
    hs_event_weather_change    = 22, // cancel: keep the current rain state
    hs_event_thunder_change    = 23, // cancel: keep the current lightning state
    hs_event_server_command    = 24, // console commands; cancel skips, rewrite runs the new line
    hs_event_server_load       = 25, // allow only; fired once after server startup completes
};

enum HosihikariEventAction : std::int32_t {
    hs_event_allow   = 0,
    hs_event_cancel  = 1, // chat: suppress the vanilla broadcast; command: skip execution; others: cancel
    hs_event_rewrite = 2, // chat/command: use the bytes written to `rewrite`
};

// Interaction action values match the player interact contract's enum.
enum HosihikariInteractAction : std::int32_t {
    hs_interact_left_click_block  = 0,
    hs_interact_right_click_block = 1,
    hs_interact_left_click_air    = 2,
    hs_interact_right_click_air   = 3,
};

constexpr std::uint32_t hs_event_version      = 10;
constexpr std::uint32_t hs_event_version_v9   = 9;
constexpr std::uint32_t hs_event_version_v8   = 8;
constexpr std::uint32_t hs_event_version_v7   = 7;
constexpr std::uint32_t hs_event_version_v6   = 6;
constexpr std::size_t   hs_event_size_v6      = 488;
constexpr std::size_t   hs_event_size_v7      = 496;
constexpr std::size_t   hs_event_size_v8      = 576;
constexpr std::size_t   hs_event_size_v9      = 624;

// Version 1 prefix (96 bytes). Fields keep their version-1 offsets and meaning.
struct HosihikariEvent {
    std::uint32_t         size;    // sizeof(HosihikariEvent)
    std::uint32_t         version; // hs_event_version
    std::int32_t          kind;    // HosihikariEventKind
    std::int32_t          action;  // out: HosihikariEventAction
    void*                 player;  // Player*, borrowed for the callback only; may be null (non-player death)
    HosihikariStringView  name;    // UTF-8, borrowed
    HosihikariStringView  xuid;    // UTF-8, borrowed; may be empty
    HosihikariStringView  message; // chat only, UTF-8, borrowed
    char*                 rewrite; // chat/command: out buffer owned by the shim
    std::size_t           rewrite_capacity;
    std::size_t           rewrite_size; // out: bytes written; 0 = no rewrite

    // Version 2 additions, in declaration order at the tail of the version-1 record.
    void*                 killer;          // entity_death: killer Player* when attributed to an online player, else null
    HosihikariStringView  killer_name;     // entity_death: killer player name, borrowed; may be empty
    HosihikariStringView  killer_xuid;     // entity_death: killer player xuid, borrowed; may be empty
    HosihikariStringView  world;           // Overworld / Nether / TheEnd (dimension id otherwise)
    std::int32_t          x;               // block coordinates (block/interact target, or entity position)
    std::int32_t          y;
    std::int32_t          z;
    HosihikariStringView  block_type;      // e.g. minecraft:stone; empty when no block
    HosihikariStringView  block_states;    // UTF-8 JSON object (bool/string/int values); "{}" when empty
    HosihikariStringView  item_type;       // drop/pickup/block_break/block_place/player_interact: item type name (empty hand: empty)
    std::int32_t          amount;          // drop/pickup: item count
    std::int32_t          has_block;       // player_interact: 1 when the interaction targeted a block
    std::int32_t          interact_action; // player_interact: HosihikariInteractAction
    std::int32_t          is_player;       // entity_death: 1 when the dead entity is a player
    HosihikariStringView  entity_type;     // entity_death: canonical entity type name
    HosihikariStringView  damage_type;     // entity_death: snake_case damage cause
    HosihikariStringView  command;         // player_command: original command line, UTF-8, borrowed

    // Version 3 additions, in declaration order at the tail of the version-2 record.
    std::int32_t          face;                 // player_interact/block_place: FacingID (-1 Unknown, 0 Down..5 East); air/other -1
    std::int32_t          has_clicked_position; // player_interact right-click block: 1 when clicked_* is valid
    float                 clicked_x;            // right-click block: block-local hit point, 0..1 per axis
    float                 clicked_y;
    float                 clicked_z;

    // Version 4 additions, in declaration order at the tail of the version-3 record.
    std::int32_t          replaced_x; // block_place: replaced (placed-at) block coordinates; other kinds 0
    std::int32_t          replaced_y;
    std::int32_t          replaced_z;
    HosihikariStringView  replaced_block_type;   // block_place: block at replaced_* before placement (air included); else empty
    HosihikariStringView  replaced_block_states; // UTF-8 JSON object for the replaced block; empty when unknown
    std::int32_t          against_x; // block_place: block the new block is placed against; other kinds 0
    std::int32_t          against_y;
    std::int32_t          against_z;
    HosihikariStringView  against_block_type;   // block_place: block at against_* (air included); else empty
    HosihikariStringView  against_block_states; // UTF-8 JSON object for the against block; empty when unknown

    // Version 5 additions, in declaration order at the tail of the version-4 record.
    std::int64_t          killer_entity_id;           // entity_death: killer entity unique id (attributed, else direct); 0 when absent
    HosihikariStringView  killer_entity_type;         // entity_death: canonical killer entity type (e.g. minecraft:zombie); empty when unknown
    HosihikariStringView  death_message;              // player entity_death: death message key or literal text; empty on mob death
    HosihikariStringView  death_message_parameters;   // player entity_death: UTF-8 JSON array of parameter strings; empty on mob death

    // Version 6 additions, in declaration order at the tail of the version-5 record.
    std::int32_t          item_data;          // drop/pickup: moved stack aux/data value; other kinds 0
    std::int32_t          item_slot;          // pickup: favoredSlot argument; drop and other kinds -1
    HosihikariStringView  item_display_name;  // drop/pickup: display.Name raw UTF-8; may be empty
    HosihikariStringView  item_lore;          // drop/pickup: display.Lore as UTF-8 JSON string array; empty when absent

    // Version 7 addition, in declaration order at the tail of the version-6 record.
    std::int64_t          entity_id; // entity_spawn: 0 (mob not created yet); entity_remove/entity_explode: actor unique id; block_explode: 0

    // Version 8 additions, in declaration order at the tail of the version-7 record.
    std::int64_t          source_entity_id;   // entity_knockback: source actor unique id; 0 when absent
    HosihikariStringView  source_entity_type; // entity_knockback: canonical source entity type; empty when absent
    float                 knockback_x;        // entity_knockback: change in the actor's position delta
    float                 knockback_y;
    float                 knockback_z;
    float                 from_x;             // entity_teleport: actor position before the teleport
    float                 from_y;
    float                 from_z;
    float                 from_yaw;
    float                 from_pitch;
    float                 to_x;               // entity_teleport: target position (write back to rewrite)
    float                 to_y;
    float                 to_z;
    float                 to_yaw;
    float                 to_pitch;

    // Version 9 additions, in declaration order at the tail of the version-8 record.
    HosihikariStringView  source_item_type;   // block_cook: cooking item type; other kinds empty
    HosihikariStringView  result_item_type;   // block_cook: furnace recipe result type; empty when none
    std::int32_t          direction;          // block_piston_extend/retract: FacingID; other kinds -1
    std::int32_t          source_amount;      // block_cook: cooking item count; other kinds 0
    std::int32_t          result_amount;      // block_cook: recipe result count; other kinds 0

    // Version 10 additions, in declaration order at the tail of the version 9 record.
    std::int32_t          padding;            // padding between the version 9 tail and state; keep 0
    std::int32_t          state;              // weather/thunder: target state (0/1); other kinds 0
};

typedef void (*HosihikariEventCallback)(void* user_data, HosihikariEvent* event);

// Installs the hooks and registers the single owner callback. Re-attaching with the same
// callback and user data is a no-op; a different owner fails. Returns 0 on success.
HOSIHIKARI_SHIM_EXPORT int hosihikari_bedrock_event_attach(void* callback, void* user_data) noexcept;

// Removes the hooks and waits (bounded) for in-flight callbacks to drain.
HOSIHIKARI_SHIM_EXPORT void hosihikari_bedrock_event_detach() noexcept;

HOSIHIKARI_SHIM_EXPORT const char* hosihikari_bedrock_event_last_error() noexcept;

}  // extern "C"
