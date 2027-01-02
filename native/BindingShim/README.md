# BindingShim

Generated C ABI projection for the Bedrock (MCAPI) surface.

`generated/<configuration>/bedrock/` contains `binding_table.cpp`, `binding_table.h`, and the copied `hosihikari_abi.h`. The shim does not include game headers and does not link an import library. Direct members resolve the host module base plus the recorded RVA (Windows) or link-time address (Linux); virtual members index the per-configuration vtable slot. Missing addresses fall back to `GetProcAddress`/`dlsym` with the recorded symbol, and a missing named module falls back to the process main module.

## Command director

`command_director.cpp` is one of the hand-written translation units: the command registry has no public accessor, so it includes the carrier headers and calls a handful of registry members. On split builds those are ordinary `bedrock_runtime.dll` delay imports. The monolithic 1.21.3 server exports nothing and ships no runtime dll, so `DllMain` fills the delay slots directly from `command_resolver.inc` (import name to RVA, recovered from the server's public PDB as offset plus `0x1000` and cross-checked against the generated table). The same map backs a delay-load hook for any slot the prefill leaves behind.

## Build

Windows x64 with MSVC:

```powershell
./build.ps1 -Configuration win-x64-server
```

Linux x64 with g++:

```shell
./build.sh --configuration linux-x64-server
```

Both scripts produce a shared library in `artifacts/native/` by default. The generated directory is self-contained, so no additional include paths are required.

## Table

The shared table is one versioned `HosihikariBindingTableV1`. Field names are stable hashes of the member identity (`hs_method_<hash>`), so adding a function does not rename existing call sites; the ordinal remains the physical array position. `NativeMethods.Load(path)` validates the exported table version and size before use.

## Command director and form responses

`command_director.cpp` and `event_bridge.cpp` are the header-bound translation units; both compile only when a carrier header root is supplied and call game members through the delay imports mapped by `command_resolver.inc`. `command_director.cpp` installs two inline hooks at first use: `CommandRegistry::registerCommand` (to capture the registry) and `ServerNetworkHandler::handle(NetworkIdentifier const&, ModalFormResponsePacket const&)` (to surface form responses to the managed UI adapter, declared in `ui_bridge.h`).

The same header declares `hosihikari_bedrock_player_send_packet`: the projected `Player::sendNetworkPacket` is an empty stub on this server, so the shim makes that call through the player's virtual slot. The response decoder reaches `Json::Value` through delay imports, so those accessors sit in `command_resolver.inc` too.

A hook is a 12-byte absolute jump. The displaced prologue is decoded first and the install is refused unless a whole-instruction boundary falls within the patch and every displaced instruction is a shape the decoder knows; relative branches and rip-relative operands are re-based onto the trampoline. Short (rel8) conditional jumps and `jmp rel8` are widened to an inverted-Jcc / absolute `jmp [rip]` pair in the trampoline, so they do not depend on the stub landing within ±127 bytes (or ±2 GiB) of the target; rel32 branches and rip-relative operands still require the stub to be within ±2 GiB, so the trampoline is allocated near the target (a plain `VirtualAlloc` may land far from the image). Adding a hook means adding its RVA below and, on Windows, its imported symbol to `command_resolver.inc` when the body calls it directly.


## General hook bridge and server tick

`inline_hook.{h,cpp}` carries the shared patcher (decoder, prologue relocation, executable
stubs, page-scoped protection changes, Windows thread suspension). `command_director.cpp` keeps
its two historical hooks on top of it.

`hook_bridge.cpp` exports a general detour service under `hosihikari_bedrock_hook_*` and a single
server-tick hook under `hosihikari_bedrock_tick_*` (backing the managed async adapter). Detours on
one target form a chain ordered by priority; the entry patch targets a head stub and every
head/next stub is `jmp [rip+2]` plus an atomic pointer slot, so a later hook is reachable, removal
rewrites only slots, and the target bytes are restored when the chain empties. `prepare` builds
the node without activating it (the caller stores `Original` first) and `commit` links it;
`unhook` takes the handle. Trampolines and stubs are process-lifetime allocations.

The tick target is `Level::tick`. `ServerInstance::onTick` (RVA 775120 win / 91311952 linux)
resolves to the shared empty `ret` stub — ICF-folded with `Player::sendNetworkPacket` and
referenced from thousands of vtables — so a hook there also fires off the server thread;
`Level::tick` (28080944 / 119555392) is a real function called once per tick on the server thread.
Its prologue was disassembled from the shipped 1.21.3.01 PDB before pinning.

`-TestHookBridge` builds and runs `hook_tests.cpp`, a standalone harness over the bridge (order,
tail and middle inserts, out-of-order and duplicate unhook, restore, prepare rollback, foreign
jump thunk, endbr64/short-Jcc shapes, refusals).

## Container transactions

`container_bridge.{h,cpp}` exports `hosihikari_bedrock_container_attach`,
`hosihikari_bedrock_container_detach` and `hosihikari_bedrock_container_last_error` (backing the
managed container transaction capability). The record layouts mirror the Endstone container
bridge: the pre-execution version 4 `HosihikariContainerTransactionEvent` (104 bytes) carries a
borrowed array of version 4 `HosihikariContainerTransactionChange` records (80 bytes each), and
the post-success version 3 `HosihikariContainerEvent` is 160 bytes per changed stack. The
callback is `void (*)(void*, HosihikariContainerEvent*)` for both forms; `size` and `version`
identify the record. A cancel on the pre-execution record suppresses the transaction, and a
non-zero `write_amount` rewrites the moved amount when the paired actions can be rewritten.

The shipped 1.21.3 server routes legacy transactions through
`InventoryTransaction::executeFull` (RVA 29169776 win / 120373216 linux), which the bridge
detours through `hook_bridge`. Real chest deposits and withdrawals use the modern
`ItemStackRequest` path, which never calls `executeFull`; the bridge therefore also detours
`ItemStackRequestActionHandler::handleRequestAction` (RVA 26498048 win / 110600624 linux). For
transfer actions (take 0, place 1, swap 2) it reads `ItemStackRequestActionTransferBase` fields
from the action object (`mAmount` at `+0x12`, source slot type/slot at `+0x18`/`+0x19`, net id
at `+0x20`, destination slot type/slot at `+0x38`/`+0x39`, net id at `+0x40`), identifies the
container side against player slot types, reads the moved stack from the player inventory
(`Player::getInventory` RVA 27126640 win / 109733856 linux plus Container vtable slot 7) or the
open container manager (vtable slot 8), emits the version 4 record, and cancels by returning
`ItemStackNetResult::Error` (1) without calling the original handler. A `write_amount` rewrite
changes the action's amount byte before the original runs; amounts above the available source
count (or above 255) are ignored and the original amount executes. After the handler returns
success, one version 3 record is emitted per applied container-side change using the effective
action amount. Action types outside take/place/swap (and cursor-only transfers whose player slot
cannot be read) fall through to the original handler without a record.

Open container coordinates come from the player's `ContainerManagerModel` (`Player+0x750`
shared_ptr, manager `+0x8` player, `+0x28` container id, `+0x29` container type, `+0x70`
40-byte `ContainerScreenContext`); both the manager back-pointer and the screen player pointer
must match the transaction player before the coordinates are trusted.

Live 1.21.3 probes (self-hosted Windows server plus a bedrock-protocol bot, chest at 0,100,0)
verified the modern path end to end: deposit (inventory to container) and withdraw (container to
inventory) each emit v4 with slot 0, player slot 0, item `minecraft:diamond`, amount 5,
`has_block=1` at 0,100,0, container id 2, and a matching v3 after the `ok` response; cancel
returns an error response with no v3 while the server keeps the original stack (a follow-up
request with the same stack id then deposits it intact); `write_amount=2` on a 5-item deposit or
withdraw moves 2 and reports 2 in both the response and v3; `write_amount=9` is ignored and
moves 5. The legacy `executeFull` hook remains installed for legacy transactions but is not
exercised by the modern chest flow.

## Player events

`event_bridge.{h,cpp}` exports `hosihikari_bedrock_event_attach`, `hosihikari_bedrock_event_detach`
and `hosihikari_bedrock_event_last_error` (backing the managed event adapter). Twenty-eight detours
installed through `hook_bridge` feed it. Every target is called by a pinned raw address (win /
linux RVA, extracted from the shipped 1.21.3.01 image through the carrier's generated address
table), because the monolithic server exports nothing to the header-called delay imports.

| Event | Hook target | RVAs (win / linux) |
| --- | --- | --- |
| join (0) | `ServerNetworkHandler::handle(NetworkIdentifier const&, SetLocalPlayerAsInitializedPacket const&)` | 8981248 / 79115040 |
| leave (1) | `ServerNetworkHandler::onDisconnect(NetworkIdentifier const&)` | 8991872 / 79119488 |
| chat (2) | `ServerNetworkHandler::handle(NetworkIdentifier const&, TextPacket const&)` | 8989008 / 79097792 |
| block_break (3) | `Block::playerWillDestroy(Player&, BlockPos const&)` | 29063696 / 121185392 |
| block_place (4) | `BlockSource::checkBlockPermissions(Actor&, BlockPos const&, uchar, ItemStackBase const&, bool)` | 28337056 / 114728288 |
| player_interact (5), right-click block | `GameMode::useItemOn` and `SurvivalMode::useItemOn` | 26526144 / 110533408, 26528464 / 110541040 |
| player_interact (5), left-click block | `GameMode::startDestroyBlock` and `SurvivalMode::startDestroyBlock` | 26519104 / 110523616, 26519968 / 110540480 |
| player_interact (5), right-click air | `GameMode::baseUseItem` (only outside a `useItemOn` call) | 26477360 / 110535488 |
| player_interact (5), left-click air | `ServerNetworkHandler::handle(NetworkIdentifier const&, PlayerAuthInputPacket const&)` | 8974160 / 79177280 |
| player_command (6) | `MinecraftCommands::executeCommand(CommandContext&, bool)` | 13659360 / 81673040 |
| entity_death (7) | `Mob::die` and `Player::die` | 26271296 / 109002848, 27116688 / 109681424 |
| player_drop_item (8) | `Player::drop(ItemStack const&, bool)` | 27118064 / 109728624 |
| player_pickup_item (9) | `Player::take(Actor&, int, int)` | 27179184 / 109697232 |
| entity_spawn (10) | `Spawner::spawnMob(BlockSource&, ActorDefinitionIdentifier const&, Actor*, Vec3 const&, bool, bool, bool)` | 28571040 / 119103504 |
| entity_remove (11) | `Actor::remove()` | 27009744 / 110272352 |
| entity_explode (12), block_explode (13) | `Level::explode(BlockSource&, Actor*, Vec3 const&, float, bool, bool, float, bool)` | 28035056 / 119564144 |
| entity_knockback (14) | `Mob::knockback(Actor*, int, float, float, float, float, float)` | 26313072 / 109002080 |
| entity_teleport (15) | `Actor::teleportTo(Vec3 const&, bool, int, int, bool)` | 27040096 / 110298864 |
| block_cook (16) | `CampfireBlockActor::_finishCooking(BlockSource&, int)` | 34495856 / 0 (private, Windows only) |
| block_piston_extend (17), block_piston_retract (18) | `PistonBlockActor::tick(BlockSource&)` | 36437952 / 129242864 |
| leaves_decay (19) | `LeavesBlock::randomTick(BlockSource&, BlockPos const&, Random&)` | 28868896 / 0 (private, Windows only) |
| chunk_load (20) | `LevelChunkEventManager::onChunkLoaded(ChunkSource&, LevelChunk&)` (state >= Loaded only) | 32434624 / 122164736 |
| chunk_unload (21) | `LevelChunkEventManager::onChunkDiscarded(LevelChunk&)` | 32434160 / 122164944 |
| weather_change (22), thunder_change (23) | `LevelEventCoordinator::sendEvent(EventRef<MutableLevelGameplayEvent<CoordinatorResult>>)` | 25919568 / 0 (overload absent from the Linux table) |
| server_command (24) | `MinecraftCommands::executeCommand(CommandContext&, bool)` (same hook as player_command, DedicatedServer origin only) | 13659360 / 81673040 |
| server_load (25) | `ServerInstanceEventCoordinator::sendServerThreadStarted(ServerInstance&)` | 25925840 / 112191632 |

Targets whose Linux RVA is zero are skipped during attach (their slot stays empty); the remaining
hooks still install. The same skip applies to any helper that is only available on Windows.

The reading helpers (block serialization NBT, item type name, actor type name, position,
dimension, block source, unique id, auth-input bits, damage cause) are likewise called by pinned
addresses. `Player::getName()` stays a delay import (`?getName@Player@@QEBAAEBV?$basic_string@...
@@XZ`, RVA 0x19DF2A0 in `command_resolver.inc`); `Player::getXuid()` is called by its pinned
address (27131264 / 109759584) with the generated table's ABI, because the header supplement's
virtual layout is not trusted here. The v1 prologues were disassembled from the shipped image;
the v2 targets are pinned from the generated address table and await a live smoke (the
`useItemOn` detours have been exercised live on 1.21.3.01 with managed PlayerInteract events;
1.21.3 returns `InteractionResult` through the hidden sret pointer in RDX, modeled explicitly).

Attach is single-owner and transactional: all twenty-eight targets are prepared before any commit, a
failure rolls the chain back, and the same callback/user pair re-attaching is a no-op. Detach
closes an admission gate, removes the hooks (reverse order), then waits (bounded) for in-flight
callbacks to drain before forgetting the callback. The event record (`HosihikariEvent`, version
10, 632 bytes; kinds 0-9 report version 6 and the 488-byte legacy size, kinds 10-13 version 7 and
496 bytes, kinds 14-15 version 8 and 576 bytes, kinds 16-19 version 9 and 624 bytes, kinds 20-25
version 10 and 632 bytes) starts with the unchanged 96-byte version-1 prefix (`size`/`version`, kind/action,
player pointer borrowed for the callback, UTF-8 name/xuid/message views, a 4096-byte rewrite
buffer and `rewrite_size`) and appends, in order: killer pointer and killer name/xuid views,
`world` view (Overworld / Nether / TheEnd, else the decimal dimension id), block coordinates
`x`/`y`/`z`, `block_type`/`block_states` views, `item_type` view and `amount`, `has_block`,
`interact_action`, `is_player`, `entity_type`/`damage_type`/`command` views, the interaction
`face`, `has_clicked_position` and the `clicked_x`/`clicked_y`/`clicked_z` block-local hit point,
then the block-place replaced and against block snapshots: `replaced_x`/`replaced_y`/`replaced_z`,
`replaced_block_type`/`replaced_block_states`, `against_x`/`against_y`/`against_z`,
`against_block_type`/`against_block_states`, then the entity-death additions:
`killer_entity_id` (int64), `killer_entity_type`, `death_message` and
`death_message_parameters`, then the drop/pickup additions: `item_data` (`+448`),
`item_slot` (`+452`), `item_display_name` (`+456`) and `item_lore` (`+472`), then the version 7
addition `entity_id` (`+488`, int64), then the version 8 additions: `source_entity_id` (`+496`,
int64), `source_entity_type` (`+504`), `knockback_x`/`knockback_y`/`knockback_z` (`+520`/`+524`/`+528`),
`from_x`/`from_y`/`from_z`/`from_yaw`/`from_pitch` (`+532`..`+548`) and
`to_x`/`to_y`/`to_z`/`to_yaw`/`to_pitch` (`+552`..`+568`), then the version 9 additions:
`source_item_type` (`+576`), `result_item_type` (`+592`), `direction` (`+608`, int32),
`source_amount` (`+612`, int32) and `result_amount` (`+616`, int32), then the version 10
additions: `padding` (`+620`, int32, kept 0) and `state` (`+624`, int32; target 0/1 for
weather/thunder, 0 for every other kind). Offsets are fixed by
`static_assert`s in `event_bridge.cpp`; kinds that do not use an appended field leave it zeroed
(or an empty string view, `block_states` reads `"{}"`, `face`, `item_slot` and `direction` read
`-1`).

Join fires after the vanilla handler ran and only once per tracked `NetworkIdentifier` (a
duplicate initialization packet is ignored). Leave fires before `onDisconnect` using the identity
cached at join time, once per connection that joined; connections that never sent the
initialization packet do not produce a leave. Chat covers player `TextPacket(Chat)` only; a
cancel skips the vanilla handler and its broadcast, and a rewrite swaps `mMessage` around the
synchronous vanilla call and restores the original text afterwards.

Block break fires from `playerWillDestroy` for the destroying player; a cancel makes the hook
return null (the vanilla result for "not destroyed"). Block place fires from
`checkBlockPermissions` only while a `useItemOn` call is active (mirroring LeviLamina's gate) and
only for players; the block info is read from the carried item's block when it has one, else the
item type name with empty states; a cancel makes the hook return false. `checkBlockPermissions`
receives the clicked block position and face; block place reports `x`/`y`/`z` (and `replaced_*`)
at the placed position and `against_*` at the block placed against. The placed position is one
step from the clicked position along `face` unless the clicked block is replaceable
(`Block::canBeBuiltOver`, RVAs 28994496 / 121190592), in which case it is the clicked position;
the against position is one step opposite `face` from the placed position. `replaced_*` snapshots
the block at the placed position before placement (air included) and `against_*` the block at the
against position; a missing block leaves the views empty. `face` is filled for block place too
(`-1` when the face parameter is not 0..5). Both block events fill
`item_type` with the held stack's serialized item name (block break reads the player's carried
item, block place reads the `checkBlockPermissions` stack argument); an empty hand leaves the
view empty. Player interact maps
`useItemOn` and `SurvivalMode::useItemOn` to right-click block (the nested call fires once; both
take the `InteractionResult` sret pointer as their second argument on 1.21.3),
`startDestroyBlock` and its survival override to left-click block, `baseUseItem` outside a
`useItemOn` call to right-click air, and the auth input packet's MissedSwing input to left-click
air; air interactions carry `has_block = 0`, zero coordinates and an empty block type. Block
interactions carry `face` as `FacingID` (`-1` Unknown, `0..5` Down/Up/North/South/West/East) from
the `useItemOn` / `startDestroyBlock` face parameter; right-click block also carries
`has_clicked_position = 1` and the `clicked_x`/`clicked_y`/`clicked_z` block-local hit point
(0..1 per axis, normalized inside the shim if BDS hands over world coordinates); air interactions
leave `face = -1`, `has_clicked_position = 0` and the clicked coordinates zero. All four
interaction actions fill `item_type` with the serialized item name of the interaction stack
(right-click block reads the `useItemOn` stack argument, right-click air reads the `baseUseItem`
stack argument, left-click block and left-click air read the player's carried item); an empty
hand leaves the view empty. A cancel returns the vanilla "no interaction" value
(`InteractionResult{Fail}` / false) and, for left-click air, clears the MissedSwing bit before
the vanilla handler runs. Player command fires
only for player-origin commands (origin type Player and an entity that is a player); rewrite
swaps `context.mCommand` around the vanilla call, and cancel returns the commands-disabled
result. Entity death fires from `Mob::die` (non-player mobs skip the player hook) and
`Player::die` before the vanilla death handling; the killer is attributed through the damage
source's entity unique ids matched against the registry of joined players, so only an online
player who joined under the attached callback appears as `killer`. Entity death also fills the
version 5 killer entity fields: `killer_entity_id` and `killer_entity_type` come from the
attributed damage source (`getEntityUniqueID` / `getEntityType`) when its id is non-zero or its
type is not `Undefined`, otherwise from the direct damaging source
(`getDamagingEntityUniqueID` / `getDamagingEntityType`); the `ActorType` enum is mapped to the
canonical entity identifier (`minecraft:...`), leaving the type empty for categories, unknown
values and missing killer data. Player death additionally calls
`ActorDamageSource::getDeathMessage` with the player name and actor before the vanilla hook and
fills `death_message` with the returned text key/literal and `death_message_parameters` with a
UTF-8 JSON array of the parameter strings (`[]` when there are none); a throwing call leaves
both views empty, and mob death leaves both empty. Drop fires from `Player::drop`
with the stack's item type name and count; pickup fires from `Player::take` when the taken actor
is an item entity, with the item's type name and count (the requested count when positive). Both
honour cancel by returning false. As of version 6 both also fill `item_data` from the stack's
`mAuxValue`, `item_display_name` from `mUserData`'s `display.Name` (raw UTF-8) and `item_lore`
from `display.Lore` as a UTF-8 JSON string array (empty when absent); these are read directly
from the stack's NBT rather than through out-of-line `getCustomName`/`getCustomLore` calls.
Pickup stores the `take` argument `favoredSlot` in `item_slot` as the destination hint; drop
leaves `item_slot` at `-1`. Windows is the verified surface; Linux still ships no managed
carrier payload.

Version 7 adds four entity/block events. `entity_spawn` (kind 10) fires from
`Spawner::spawnMob` before the mob is created, with `world`, floor coordinates,
`entity_type` from the `ActorDefinitionIdentifier` passed to `spawnMob` and `entity_id = 0`
(the actor does not exist yet); cancel returns null without calling the original, so no mob is
spawned. `entity_remove` (kind 11) is observation-only and fires from `Actor::remove()` for
non-player actors with `world`, position, `entity_type` and `entity_id` (the actor's
`ActorUniqueID`); the original always runs. `Level::explode` emits `entity_explode` (kind 12)
when the `source` actor is non-null, carrying the source actor's type and id, and
`block_explode` (kind 13) when `source` is null, carrying `entity_id = 0`, the block at the
floored explosion position (`block_type`/`block_states`, `"{}"` when the serialization tag has
no states) and the block coordinates; cancelling either returns false without calling the
original, suppressing the explosion. For kinds 10-13 `size = 496` and `version = 7`; all older
kinds still write the version 6, 488-byte record.

Live 1.21.3.01 Windows probe results (self-hosted server, console commands, raw P/Invoke probe
plugin): `/summon zombie` and `/kill @e[type=zombie]` produced kind 7 and kind 11 (zombie
`entity_id` from `getOrCreateUniqueID`), `/summon tnt` produced kind 12 with
`entity_type=minecraft:tnt`, `entity_id` set, then kind 11 when the TNT actor was removed;
cancelling kind 12 left a nearby zombie alive (control run killed it) and the TNT actor was
still removed; summoning a wither and an ender crystal also produced kind 12 with their actor
types; cancelling kind 13 left a stone block intact while the uncancelled path destroyed it.
`Spawner::spawnMob` is not called by `/summon` or by a dispenser-fired spawn egg (those bypass
it in 1.21.3); `entity_spawn` was verified by invoking the patched `Spawner::spawnMob` through
`Level::getSpawner()` during a probe-only run, and cancelling kind 10 returned null with no new
zombie spawned. `block_explode` was exercised through a probe-only null-source call to the
patched `Level::explode`; no console-only vanilla trigger was found for the null-source path
(TNT, wither and ender crystal all pass an actor). Player-origin skip on kind 11 was not
exercised (no client was connected).

Version 8 adds `entity_knockback` (kind 14) and `entity_teleport` (kind 15). Knockback hooks the
7-argument virtual `Mob::knockback` (the 4-/5-argument overloads and `ServerPlayer::knockback`
reach the same body, so one application fires once): the original runs first and the event
reports the change in the actor's position delta (`getPosDelta` before/after) alongside the
actor and source type/id; cancelling restores the pre-call position delta (`setPosDelta`).
Teleport hooks `Actor::teleportTo` and skips player actors; it fires before the original with
`from_*` from the actor's current position and rotation (yaw/pitch are `rotation.y`/`rotation.x`)
and `to_*` from the target position plus the current yaw/pitch. Cancelling skips the original;
a rewrite applies the callback's `to_x`/`to_y`/`to_z` to the original target (the teleport
signature carries no rotation, so `to_yaw`/`to_pitch` are reported but not applied), and a
missing callback falls through to the unmodified arguments.

Version 9 adds `block_cook` (kind 16), `block_piston_extend`/`block_piston_retract` (kinds 17/18)
and `leaves_decay` (kind 19). Cook fires from `CampfireBlockActor::_finishCooking` before the
original, with the campfire block snapshot at the block actor's position, the cooking stack from
`getCookingItem(slot)` and the furnace recipe result from
`Recipes::getFurnaceRecipeResult(item, getCampfireTag(region))`; cancelling skips the original.
Piston hooks `PistonBlockActor::tick`; on a redstone tick with `CircuitSystem::getStrength(pos)`
not `-1`, a powered retracted idle piston reports extend (`direction` = mapped
`facing_direction`) and a powered-down expanded idle piston reports retract (opposite facing);
`Block::getState<Facing::Name>` maps raw 2/3 and 4/5 swaps to FacingID (`-1` when unknown).
Cancelling an extend or retract writes the same `mNewState` sentinels Endstone uses (4 / 5) before
the original runs, and the next opposite-strength tick resets the sentinel so later transitions
still fire. The 1.21.3 `PistonBlockActor` offsets used are `mState = +0xd7` and `mNewState = +0xd8`
(retracted 0, expanded 2, energy sentinels 4/5). Leaves hooks `LeavesBlock::randomTick` and
replicates the vanilla pre-check (`UpdateBit` set, `PersistentBit` clear, `hasChunksAt` over the
±5 box, then the 4-step log/wood-to-leaf distance flood) before firing; the event carries the
leaves block snapshot and cancelling skips the original, keeping the block and its drops. Cook and
leaves depend on Windows-only state data; their Linux targets are skipped as zero RVAs.

Live 1.21.3.01 Windows probe results (self-hosted server, console commands, raw P/Invoke probe
plugin): summon + `/teleport` produced kind 15 (`from`/`to` positions, pig entity type/id);
`/damage` with a zombie attacker produced kind 14 with the zombie as source and the pos-delta
knockback vector; a powered piston produced kind 17 then kind 18 with `direction = 5` then `4`
(and `facing_direction = 4` in `block_states`); `oak_leaves ["update_bit"=true,"persistent_bit"=false]`
produced kind 19 with the block snapshot; a campfire fed raw beef through a probe-only
`CampfireBlockActor::setItem` call produced kind 16 with `source_item_type = minecraft:beef`,
`result_item_type = minecraft:cooked_beef`, amounts 1/1 and the campfire block states. A cancel
run (`14,15,16,17,18,19`) confirmed the knockback cancel left the cow in place, the teleport cancel
left the pig at its source block, the extend cancel left the stone in front of the piston, the
leaves cancel kept the leaves block, and the cook cancel kept the raw beef in the campfire
(re-firing each tick once its cook time elapsed); a retract-only cancel left the piston extended
(`piston_arm_collision` at the head position after the redstone block was removed). With a probe
teleport rewrite to `10 103 10`, the pig landed at and occupied that block (confirmed with
`/execute at` + `/testforblock`), and the event logged `to_*` rewritten. No crash occurred across
the runs. The Linux cook/leaves targets remain unverified until their private RVAs are added to
the carrier's Linux address table.

Version 10 adds `chunk_load` (kind 20), `chunk_unload` (kind 21), `weather_change` (kind 22),
`thunder_change` (kind 23), `server_command` (kind 24) and `server_load` (kind 25). Chunk load
hooks `LevelChunkEventManager::onChunkLoaded` and reports only chunks whose `LevelChunk::getState`
is at least `Loaded` (9), matching Endstone's connector filter; chunk unload hooks
`onChunkDiscarded` and reports every discarded chunk. Both read `world` from
`LevelChunk::getDimension` / `Dimension::getDimensionId` (Overworld / Nether / TheEnd) and chunk
coordinates from `LevelChunk::getPosition` (`x`/`z`; `y` stays 0). Weather and thunder hook the
single `LevelEventCoordinator::sendEvent` funnel (1.21.3 has two callers: `Level::updateWeather`
and `Weather::serverTick`), decode the `EventRef<MutableLevelGameplayEvent<CoordinatorResult>>`
payload (`LevelWeatherChangedEvent`: `is_raining`/`is_lightning` current booleans and
`will_be_raining`/`will_be_lightning` target booleans), report `world = Overworld` and `state`
0/1 only when current differs from target, and honour cancel by rewriting the target boolean to
the current one before the original runs. Server command extends the existing `executeCommand`
detour: a `CommandOriginType::DedicatedServer` origin emits kind 24 with `name = Server`,
`command` from the raw `context.mCommand` (console input keeps its leading `/`), the shared
rewrite buffer (a non-empty replacement swaps `context.mCommand` around the vanilla call) and
cancel (returns the commands-disabled result without running the command); player origins keep
the player_command behaviour and other origins pass through. Server load hooks
`ServerInstanceEventCoordinator::sendServerThreadStarted`, fires once before the original and
carries no payload fields.

Live 1.21.3.01 Windows probe results (self-hosted server, console commands, raw P/Invoke probe
plugin): attach reported no error after the trampoline allocator was moved next to the target
(the chunk and server-load prologues touch rip-relative stack-cookie globals within the displaced
bytes); a run produced kind 25 once at startup, kind 24 for every console command (`name=Server`,
`command` with the leading slash) including a rewrite of `/say hello` to
`setblock 6 103 6 gold_block` confirmed with `/testforblock`, kinds 22/23 on
`weather rain`/`clear`/`thunder`/`clear` with `world=Overworld` and `state` 1/0 (thunder fires
kind 23 only when the lightning target differs), 35 kind 20 records with `state=9` for the spawn
chunks, and kind 21 records when chunks were discarded (165 on `tickingarea remove` and 165 at
shutdown; ticking-area chunk loads do not go through `onChunkLoaded` on 1.21.3, so only their
discards are reported). Cancel runs confirmed kind 22 cancel keeps clear weather (two
`weather rain` commands each reported state 1 and `weather clear` reported nothing), kind 23
cancel keeps clear thunder (two `weather thunder` commands each reported kind 23 state 1 and
`weather clear` only reported kind 22 state 0), and kind 24 cancel skipped a `setblock` while the
following uncancelled `setblock` applied.
