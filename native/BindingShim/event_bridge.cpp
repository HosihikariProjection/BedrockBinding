// Player event bridge for the Bedrock surface.
//
// The self-hosted carrier has no event source of its own. Inline hooks through the shared hook
// bridge feed the managed event capability: ServerNetworkHandler for join, leave, chat and the
// raw input swing; Block / BlockSource / GameMode for block and interaction events; the command
// dispatcher, Mob/Player death entry points and Player item transfers for the rest.
//
// Single owner: attach fails while another callback owns the hooks. Detach closes an admission
// gate first, then removes the hooks, then waits (bounded) for in-flight callbacks to leave
// before clearing the callback slot. Decisions:
//   - join fires after the vanilla handler ran, once per connected NetworkIdentifier;
//   - leave fires before onDisconnect runs, using the identity cached at join time, once per
//     connection that actually joined;
//   - chat covers player TextPacket(Chat) only. Cancel skips the vanilla handler (so vanilla
//     broadcast is suppressed); rewrite swaps the message around the synchronous vanilla call
//     and restores the original text afterwards;
//   - block_break cancels by returning nullptr from Block::playerWillDestroy; block_place
//     cancels by returning false from BlockSource::checkBlockPermissions and only fires while a
//     GameMode::useItemOn call (the placing interaction) is on the stack. Both fill item_type
//     with the held stack's serialized item name (empty view when the hand is empty). block_place
//     also fills the clicked face and, as of version 4, the replaced and against block snapshots
//     (position, type and states), with x/y/z at the placed position;
//   - player_interact fires LeftClickBlock from GameMode::startDestroyBlock, RightClickBlock
//     from GameMode::useItemOn (survival overrides share a depth guard so one click fires once),
//     RightClickAir from GameMode::baseUseItem outside a block interaction, and LeftClickAir
//     from the MissedSwing input of PlayerAuthInputPacket (cancel clears the input bit).
//     Each action fills item_type with the interaction stack's item serialized name, or an
//     empty view when the hand is empty (right-click uses the stack argument; left-click reads
//     the player's carried item);
//   - player_command covers engine commands whose CommandOrigin is a player; cancel skips the
//     vanilla execution and rewrite swaps CommandContext::mCommand around the call;
//   - entity_death fires before Mob::die / Player::die runs (Player::die is not double-reported
//     through Mob::die). As of version 5 it also carries the killer entity id/type (attributed
//     source, else direct damaging source) and, on player death, the death message text and
//     parameter JSON array;
//   - player_drop_item cancels Player::drop by returning false; player_pickup_item cancels
//     Player::take by returning false for item actors only. As of version 6 both carry the moved
//     stack's data value and display name/lore read from mUserData; pickup also carries favoredSlot.
//   - entity_spawn fires from Spawner::spawnMob before creation; cancel returns null so no mob
//     spawns. entity_remove fires from Actor::remove for non-player actors (allow only).
//     entity_explode / block_explode fire from Level::explode for non-null / null source actors;
//     cancel returns false, suppressing the explosion. Kinds 10-13 report version 7 and the
//     496-byte record with entity_id at +488; kinds 0-9 keep version 6 and 488 bytes.
//   - entity_knockback (14) fires from Mob::knockback after the vanilla call, with the change in
//     the actor's position delta as the knockback vector; cancel restores the captured delta.
//     entity_teleport (15) fires from Actor::teleportTo for non-player actors before the call;
//     cancel skips the vanilla call and a rewrite feeds the callback's to_* position to it. Kinds
//     14-15 report version 8 and the 576-byte record.
//   - block_cook (16) fires from CampfireBlockActor::_finishCooking before the vanilla call with
//     the cooking item and furnace recipe result; cancel skips the vanilla call. block_piston_
//     extend / block_piston_retract (17/18) fire from PistonBlockActor::tick before the vanilla
//     call; cancel writes the sentinel state Endstone uses into mNewState. leaves_decay (19) fires
//     from LeavesBlock::randomTick only when the vanilla decay pre-check says the leaves would
//     decay; cancel skips the vanilla call so the block and drops stay. Kinds 16-19 report version
//     9 and the 624-byte record.
//   - chunk_load / chunk_unload (20/21) fire from LevelChunkEventManager::onChunkLoaded /
//     onChunkDiscarded with the dimension name and chunk coordinates in x/z; chunk_load only
//     reports chunks whose state is Loaded. weather_change / thunder_change (22/23) fire from
//     LevelEventCoordinator::sendEvent for the LevelWeatherChangedEvent payload (both the command
//     path and the natural weather cycle reach it), with the target state in state (0/1); cancel
//     resets will_be_raining / will_be_lightning to the current is_raining / is_lightning.
//     server_command (24) covers DedicatedServer-origin commands with sender name "Server";
//     cancel skips execution and rewrite swaps CommandContext::mCommand. server_load (25) fires
//     once from ServerInstanceEventCoordinator::sendServerThreadStarted. Kinds 20-25 report
//     version 10 and the 632-byte record with state at +624.
//   - MinecraftCommands::executeCommand returns MCRESULT through a hidden result slot in RDX
//     after `this` in RCX in the 1.21.3 image, so the detour passes that slot explicitly.
//
// RVAs are the pinned 1.21.3.01 ones, recovered from the shipped public PDB as offset + 0x1000
// and cross-checked against the generated table.

#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <mutex>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "event_bridge.h"
#include "hook_bridge.h"
#include "inline_hook.h"

#include "ll/api/memory/Memory.h"

#include "mc/codebuilder/MCRESULT.h"
#include "mc/common/wrapper/InteractionResult.h"
#include "mc/deps/core/string/HashedString.h"
#include "mc/enums/SubClientId.h"
#include "mc/enums/TextPacketType.h"
#include "mc/enums/connection/DisconnectFailReason.h"
#include "mc/entity/utilities/ActorDamageCause.h"
#include "mc/math/Vec2.h"
#include "mc/math/Vec3.h"
#include "mc/nbt/ByteTag.h"
#include "mc/nbt/CompoundTag.h"
#include "mc/nbt/CompoundTagVariant.h"
#include "mc/nbt/Int64Tag.h"
#include "mc/nbt/IntTag.h"
#include "mc/nbt/ListTag.h"
#include "mc/nbt/ShortTag.h"
#include "mc/nbt/StringTag.h"
#include "mc/network/NetworkIdentifier.h"
#include "mc/network/ServerNetworkHandler.h"
#include "mc/network/packet/Packet.h"
#include "mc/network/packet/PlayerAuthInputPacket.h"
#include "mc/network/packet/SetLocalPlayerAsInitializedPacket.h"
#include "mc/network/packet/TextPacket.h"
#include "mc/server/commands/CommandContext.h"
#include "mc/server/commands/CommandOrigin.h"
#include "mc/server/commands/CommandOriginType.h"
#include "mc/server/commands/MinecraftCommands.h"
#include "mc/world/ActorUniqueID.h"
#include "mc/world/actor/Actor.h"
#include "mc/world/actor/ActorDamageSource.h"
#include "mc/world/actor/ActorDefinitionIdentifier.h"
#include "mc/world/actor/Mob.h"
#include "mc/world/actor/item/ItemActor.h"
#include "mc/world/actor/player/Player.h"
#include "mc/world/gamemode/GameMode.h"
#include "mc/world/item/ItemInstance.h"
#include "mc/world/item/ItemStackBase.h"
#include "mc/world/item/registry/ItemStack.h"
#include "mc/world/level/BlockPos.h"
#include "mc/world/level/BlockSource.h"
#include "mc/world/level/block/Block.h"
#include "mc/world/phys/AABB.h"

// Included last: the carrier headers expect winsock/windows not to have defined min/max yet.
#if defined(_WIN32)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <winsock2.h>
#include <ws2tcpip.h>
#else
#include <netinet/in.h>
#endif

using hosihikari::abi::lastError;
using hosihikari::abi::setLastError;

namespace {

constexpr std::size_t hs_rewriteCapacity = 4096;

#if defined(_WIN32)
constexpr std::uintptr_t hs_chatRva    = 8989008;  // ?handle@ServerNetworkHandler@@UEAAXAEBVNetworkIdentifier@@AEBVTextPacket@@@Z
constexpr std::uintptr_t hs_joinRva    = 8981248;  // ?handle@ServerNetworkHandler@@UEAAXAEBVNetworkIdentifier@@AEBVSetLocalPlayerAsInitializedPacket@@@Z
constexpr std::uintptr_t hs_leaveRva   = 8991872;  // ?onDisconnect@ServerNetworkHandler@@UEAAXAEBVNetworkIdentifier@@W4DisconnectFailReason@Connection@@AEBV...@@_N2@Z
constexpr std::uintptr_t hs_authInputRva = 8974160; // ?handle@ServerNetworkHandler@@UEAAXAEBVNetworkIdentifier@@AEBVPlayerAuthInputPacket@@@Z
constexpr std::uintptr_t hs_getXuidRva = 27131264; // ?getXuid@Player@@UEBA?AV?$basic_string@...@@XZ
constexpr std::uintptr_t hs_stringDtorRva = 753360; // ??1?$basic_string@DU?$char_traits@D@std@@V?$allocator@D@2@@std@@QEAA@XZ

constexpr std::uintptr_t hs_playerWillDestroyRva = 29063696; // ?playerWillDestroy@Block@@QEBAPEBV1@AEAVPlayer@@AEBVBlockPos@@@Z
constexpr std::uintptr_t hs_checkBlockPermissionsRva = 28337056; // ?checkBlockPermissions@BlockSource@@UEAA_NAEAVActor@@AEBVBlockPos@@EAEBVItemStackBase@@_N@Z
constexpr std::uintptr_t hs_useItemOnRva = 26526144; // ?useItemOn@GameMode@@UEAA?AVInteractionResult@@AEAVItemStack@@AEBVBlockPos@@EAEBVVec3@@PEBVBlock@@@Z
constexpr std::uintptr_t hs_survivalUseItemOnRva = 26528464; // ?useItemOn@SurvivalMode@@UEAA?AVInteractionResult@@AEAVItemStack@@AEBVBlockPos@@EAEBVVec3@@PEBVBlock@@@Z
constexpr std::uintptr_t hs_startDestroyBlockRva = 26519104; // ?startDestroyBlock@GameMode@@UEAA_NAEBVBlockPos@@EAEA_N@Z
constexpr std::uintptr_t hs_survivalStartDestroyBlockRva = 26519968; // ?startDestroyBlock@SurvivalMode@@UEAA_NAEBVBlockPos@@EAEA_N@Z
constexpr std::uintptr_t hs_baseUseItemRva = 26477360; // ?baseUseItem@GameMode@@QEAA_NAEAVItemStack@@@Z
constexpr std::uintptr_t hs_executeCommandRva = 13659360; // ?executeCommand@MinecraftCommands@@QEBA?AUMCRESULT@@AEAVCommandContext@@_N@Z
constexpr std::uintptr_t hs_playerDieRva = 27116688; // ?die@Player@@UEAAXAEBVActorDamageSource@@@Z
constexpr std::uintptr_t hs_mobDieRva = 26271296; // ?die@Mob@@UEAAXAEBVActorDamageSource@@@Z
constexpr std::uintptr_t hs_playerDropRva = 27118064; // ?drop@Player@@UEAA_NAEBVItemStack@@_N@Z
constexpr std::uintptr_t hs_playerTakeRva = 27179184; // ?take@Player@@QEAA_NAEAVActor@@HH@Z

constexpr std::uintptr_t hs_blockSerializationIdRva = 26496592; // ?getSerializationId@Block@@QEBAAEBVCompoundTag@@XZ
constexpr std::uintptr_t hs_itemStackGetItemRva = 28709744; // ?getItem@ItemStackBase@@QEBAPEBVItem@@XZ
constexpr std::uintptr_t hs_itemStackIsNullRva = 28725216; // ?isNull@ItemStackBase@@QEBA_NXZ
constexpr std::uintptr_t hs_playerGetCarriedItemRva = 27124032; // ?getCarriedItem@Player@@UEBAAEBVItemStack@@XZ
constexpr std::uintptr_t hs_itemSerializedNameRva = 30074032; // ?getSerializedName@Item@@QEBA?AV?$basic_string@...@@XZ
constexpr std::uintptr_t hs_itemStackGetBlockRva = 5663840; // ?getBlock@ItemStackBase@@QEBAPEBVBlock@@XZ
constexpr std::uintptr_t hs_actorIdentifierRva = 26936048; // ?getActorIdentifier@Actor@@QEBAAEBUActorDefinitionIdentifier@@XZ
constexpr std::uintptr_t hs_actorCanonicalNameRva = 25099536; // ?getCanonicalName@ActorDefinitionIdentifier@@QEBAAEBV?$basic_string@...@@XZ
constexpr std::uintptr_t hs_actorPositionRva = 26953664; // ?getPosition@Actor@@QEBAAEBVVec3@@XZ
constexpr std::uintptr_t hs_actorDimensionIdRva = 26943312; // ?getDimensionId@Actor@@QEBA?AV?$AutomaticID@VDimension@@H@@XZ
constexpr std::uintptr_t hs_actorBlockSourceRva = 26943280; // ?getDimensionBlockSource@Actor@@QEBAAEAVBlockSource@@XZ
constexpr std::uintptr_t hs_actorIsPlayerRva = 26976672; // ?isPlayer@Actor@@QEBA_NXZ
constexpr std::uintptr_t hs_blockSourceGetBlockRva = 28375344; // ?getBlock@BlockSource@@UEBAAEBVBlock@@AEBVBlockPos@@@Z
constexpr std::uintptr_t hs_actorUniqueIdRva = 26952640; // ?getOrCreateUniqueID@Actor@@QEBAAEBUActorUniqueID@@XZ
constexpr std::uintptr_t hs_blockIsAirRva = 29037952; // ?isAir@Block@@QEBA_NXZ
constexpr std::uintptr_t hs_blockCanBeBuiltOverRva = 28994496; // ?canBeBuiltOver@Block@@QEBA_NAEAVBlockSource@@AEBVBlockPos@@@Z
constexpr std::uintptr_t hs_authInputGetInputRva = 10649200; // ?getInput@PlayerAuthInputPacket@@QEBA_NW4InputData@1@@Z
constexpr std::uintptr_t hs_spawnerSpawnMobRva = 28571040; // ?spawnMob@Spawner@@QEAAPEAVMob@@AEAVBlockSource@@AEBUActorDefinitionIdentifier@@PEAVActor@@AEBVVec3@@_N44@Z
constexpr std::uintptr_t hs_actorRemoveRva = 27009744; // ?remove@Actor@@UEAAXXZ
constexpr std::uintptr_t hs_levelExplodeRva = 28035056; // ?explode@Level@@UEAA_NAEAVBlockSource@@PEAVActor@@AEBVVec3@@M_N3M3@Z
constexpr std::uintptr_t hs_blockSourceDimensionIdRva = 28378176; // ?getDimensionId@BlockSource@@UEBA?AV?$AutomaticID@VDimension@@H@@XZ
constexpr std::uintptr_t hs_knockbackRva = 26313072; // ?knockback@Mob@@UEAAXPEAVActor@@HMMMMM@Z
constexpr std::uintptr_t hs_teleportToRva = 27040096; // ?teleportTo@Actor@@UEAAXAEBVVec3@@_NHH1@Z
constexpr std::uintptr_t hs_finishCookingRva = 34495856; // ?_finishCooking@CampfireBlockActor@@AEAAXAEAVBlockSource@@H@Z
constexpr std::uintptr_t hs_pistonTickRva = 36437952; // ?tick@PistonBlockActor@@UEAAXAEAVBlockSource@@@Z
constexpr std::uintptr_t hs_leavesRandomTickRva = 28868896; // ?randomTick@LeavesBlock@@UEBAXAEAVBlockSource@@AEBVBlockPos@@AEAVRandom@@@Z
constexpr std::uintptr_t hs_actorGetPosDeltaRva = 26953600; // ?getPosDelta@Actor@@QEBAAEBVVec3@@XZ
constexpr std::uintptr_t hs_actorSetPosDeltaRva = 26981008; // ?setPosDelta@Actor@@QEAAXAEBVVec3@@@Z
constexpr std::uintptr_t hs_actorGetRotationRva = 26954512; // ?getRotation@Actor@@QEBAAEBVVec2@@XZ
constexpr std::uintptr_t hs_blockActorPositionRva = 34538784; // ?getPosition@BlockActor@@QEBAAEBVBlockPos@@XZ
constexpr std::uintptr_t hs_blockSourceGetDimensionRva = 13404624; // ?getDimension@BlockSource@@UEAAAEAVDimension@@XZ
constexpr std::uintptr_t hs_dimensionIsRedstoneTickRva = 32816528; // ?isRedstoneTick@Dimension@@QEAA_NXZ
constexpr std::uintptr_t hs_dimensionCircuitSystemRva = 32812064; // ?getCircuitSystem@Dimension@@QEAAAEAVCircuitSystem@@XZ
constexpr std::uintptr_t hs_circuitGetStrengthRva = 34429264; // ?getStrength@CircuitSystem@@QEAAHAEBVBlockPos@@@Z
constexpr std::uintptr_t hs_blockSourceGetLevelRva = 7219520; // ?getLevel@BlockSource@@QEBAAEAVLevel@@XZ
constexpr std::uintptr_t hs_levelGetRecipesRva = 28048576; // ?getRecipes@Level@@UEBAAEAVRecipes@@XZ
constexpr std::uintptr_t hs_campfireCookingItemRva = 34530256; // ?getCookingItem@CampfireBlockActor@@QEAAAEBVItemInstance@@H@Z
constexpr std::uintptr_t hs_campfireTagRva = 34529472; // ?getCampfireTag@CampfireBlockActor@@QEBAAEBVHashedString@@AEBVBlockSource@@@Z
constexpr std::uintptr_t hs_furnaceRecipeResultRva = 29912352; // ?getFurnaceRecipeResult@Recipes@@QEBA?AVItemInstance@@AEBVItemStackBase@@AEBVHashedString@@@Z
constexpr std::uintptr_t hs_itemInstanceDtorRva = 2164880; // ??1ItemInstance@@UEAA@XZ
constexpr std::uintptr_t hs_blockGetNameRva = 3091712; // ?getName@Block@@QEBAAEBVHashedString@@XZ
constexpr std::uintptr_t hs_blockHasPropertyRva = 29035776; // ?hasProperty@Block@@QEBA_NW4BlockProperty@@@Z
constexpr std::uintptr_t hs_blockGetStateBoolRva = 12158416; // ??$getState@_N@Block@@QEBA_NAEBVBlockState@@@Z
constexpr std::uintptr_t hs_blockGetStateFacingRva = 28783968; // ??$getState@W4Name@Facing@@@Block@@QEBA?AW4Name@Facing@@AEBVBlockState@@@Z
constexpr std::uintptr_t hs_blockSourceHasChunksAtRva = 28387744; // ?hasChunksAt@BlockSource@@UEBA_NAEBVAABB@@_N@Z
constexpr std::uintptr_t hs_stateUpdateBitRva = 54688736; // ?UpdateBit@VanillaStates@@3V?$BlockStateVariant@_N@@B
constexpr std::uintptr_t hs_statePersistentBitRva = 54687776; // ?PersistentBit@VanillaStates@@3V?$BlockStateVariant@_N@@B
constexpr std::uintptr_t hs_stateFacingDirectionRva = 54686336; // ?FacingDirection@VanillaStates@@3V?$BlockStateVariant@H@@B
constexpr std::uintptr_t hs_levelSendEventRva = 25919568; // ?sendEvent@LevelEventCoordinator@@QEAA?AW4CoordinatorResult@@V?$EventRef@U?$MutableLevelGameplayEvent@W4CoordinatorResult@@@@@@@Z
constexpr std::uintptr_t hs_chunkLoadedRva = 32434624; // ?onChunkLoaded@LevelChunkEventManager@@QEAAXAEAVChunkSource@@AEAVLevelChunk@@@Z
constexpr std::uintptr_t hs_chunkDiscardedRva = 32434160; // ?onChunkDiscarded@LevelChunkEventManager@@QEAAXAEAVLevelChunk@@@Z
constexpr std::uintptr_t hs_serverThreadStartedRva = 25925840; // ?sendServerThreadStarted@ServerInstanceEventCoordinator@@QEAAXAEAVServerInstance@@@Z
constexpr std::uintptr_t hs_levelChunkGetDimensionRva = 6488240; // ?getDimension@LevelChunk@@QEBAAEAVDimension@@XZ
constexpr std::uintptr_t hs_levelChunkGetPositionRva = 25135648; // ?getPosition@LevelChunk@@QEBAAEBVChunkPos@@XZ
constexpr std::uintptr_t hs_levelChunkGetStateRva = 27437200; // ?getState@LevelChunk@@QEBAAEBU?$atomic@W4ChunkState@@@std@@XZ
constexpr std::uintptr_t hs_dimensionGetIdRva = 32812304; // ?getDimensionId@Dimension@@UEBA?AV?$AutomaticID@VDimension@@H@@XZ
#else
constexpr std::uintptr_t hs_chatRva    = 79097792;
constexpr std::uintptr_t hs_joinRva    = 79115040;
constexpr std::uintptr_t hs_leaveRva   = 79119488;
constexpr std::uintptr_t hs_authInputRva = 79177280;
constexpr std::uintptr_t hs_getXuidRva = 109759584;
constexpr std::uintptr_t hs_stringDtorRva = 48289152;

constexpr std::uintptr_t hs_playerWillDestroyRva = 121185392;
constexpr std::uintptr_t hs_checkBlockPermissionsRva = 114728288;
constexpr std::uintptr_t hs_useItemOnRva = 110533408;
constexpr std::uintptr_t hs_survivalUseItemOnRva = 110541040;
constexpr std::uintptr_t hs_startDestroyBlockRva = 110523616;
constexpr std::uintptr_t hs_survivalStartDestroyBlockRva = 110540480;
constexpr std::uintptr_t hs_baseUseItemRva = 110535488;
constexpr std::uintptr_t hs_executeCommandRva = 81673040;
constexpr std::uintptr_t hs_playerDieRva = 109681424;
constexpr std::uintptr_t hs_mobDieRva = 109002848;
constexpr std::uintptr_t hs_playerDropRva = 109728624;
constexpr std::uintptr_t hs_playerTakeRva = 109697232;

constexpr std::uintptr_t hs_blockSerializationIdRva = 121191440;
constexpr std::uintptr_t hs_itemStackGetItemRva = 120102288;
constexpr std::uintptr_t hs_itemStackIsNullRva = 120127824;
constexpr std::uintptr_t hs_playerGetCarriedItemRva = 109730000;
constexpr std::uintptr_t hs_itemSerializedNameRva = 119355968;
constexpr std::uintptr_t hs_itemStackGetBlockRva = 120144640;
constexpr std::uintptr_t hs_actorIdentifierRva = 110248912;
constexpr std::uintptr_t hs_actorCanonicalNameRva = 104216912;
constexpr std::uintptr_t hs_actorPositionRva = 110243392;
constexpr std::uintptr_t hs_actorDimensionIdRva = 110234624;
constexpr std::uintptr_t hs_actorBlockSourceRva = 110230736;
constexpr std::uintptr_t hs_actorIsPlayerRva = 110269264;
constexpr std::uintptr_t hs_blockSourceGetBlockRva = 114738336;
constexpr std::uintptr_t hs_actorUniqueIdRva = 110251504;
constexpr std::uintptr_t hs_blockIsAirRva = 121090304;
constexpr std::uintptr_t hs_blockCanBeBuiltOverRva = 121190592;
constexpr std::uintptr_t hs_authInputGetInputRva = 78558000;
constexpr std::uintptr_t hs_spawnerSpawnMobRva = 119103504;
constexpr std::uintptr_t hs_actorRemoveRva = 110272352;
constexpr std::uintptr_t hs_levelExplodeRva = 119564144;
constexpr std::uintptr_t hs_blockSourceDimensionIdRva = 114729424;
constexpr std::uintptr_t hs_knockbackRva = 109002080;
constexpr std::uintptr_t hs_teleportToRva = 110298864;
// Private targets not in the Linux address table; skipped when zero.
constexpr std::uintptr_t hs_finishCookingRva = 0;
constexpr std::uintptr_t hs_pistonTickRva = 129242864;
constexpr std::uintptr_t hs_leavesRandomTickRva = 0;
constexpr std::uintptr_t hs_actorGetPosDeltaRva = 110267840;
constexpr std::uintptr_t hs_actorSetPosDeltaRva = 110267600;
constexpr std::uintptr_t hs_actorGetRotationRva = 110243456;
constexpr std::uintptr_t hs_blockActorPositionRva = 127138896;
constexpr std::uintptr_t hs_blockSourceGetDimensionRva = 114729408;
constexpr std::uintptr_t hs_dimensionIsRedstoneTickRva = 122853616;
constexpr std::uintptr_t hs_dimensionCircuitSystemRva = 122866432;
constexpr std::uintptr_t hs_circuitGetStrengthRva = 129684896;
constexpr std::uintptr_t hs_blockSourceGetLevelRva = 114727136;
constexpr std::uintptr_t hs_levelGetRecipesRva = 119581328;
constexpr std::uintptr_t hs_campfireCookingItemRva = 127200896;
constexpr std::uintptr_t hs_campfireTagRva = 127202208;
constexpr std::uintptr_t hs_furnaceRecipeResultRva = 117830640;
constexpr std::uintptr_t hs_itemInstanceDtorRva = 0;
constexpr std::uintptr_t hs_blockGetNameRva = 0;
constexpr std::uintptr_t hs_blockHasPropertyRva = 121150096;
constexpr std::uintptr_t hs_blockGetStateBoolRva = 0;
constexpr std::uintptr_t hs_blockGetStateFacingRva = 0;
constexpr std::uintptr_t hs_blockSourceHasChunksAtRva = 114736880;
constexpr std::uintptr_t hs_stateUpdateBitRva = 0;
constexpr std::uintptr_t hs_statePersistentBitRva = 0;
constexpr std::uintptr_t hs_stateFacingDirectionRva = 0;
constexpr std::uintptr_t hs_levelSendEventRva = 0;
constexpr std::uintptr_t hs_chunkLoadedRva = 122164736;
constexpr std::uintptr_t hs_chunkDiscardedRva = 122164944;
constexpr std::uintptr_t hs_serverThreadStartedRva = 112191632;
constexpr std::uintptr_t hs_levelChunkGetDimensionRva = 124601696;
constexpr std::uintptr_t hs_levelChunkGetPositionRva = 124546960;
constexpr std::uintptr_t hs_levelChunkGetStateRva = 124619440;
constexpr std::uintptr_t hs_dimensionGetIdRva = 122866336;
#endif

static_assert(sizeof(HosihikariEvent) == 632, "HosihikariEvent v10 layout changed");
static_assert(offsetof(HosihikariEvent, killer) == 96, "HosihikariEvent::killer offset changed");
static_assert(offsetof(HosihikariEvent, world) == 136, "HosihikariEvent::world offset changed");
static_assert(offsetof(HosihikariEvent, block_type) == 168, "HosihikariEvent::block_type offset changed");
static_assert(offsetof(HosihikariEvent, block_states) == 184, "HosihikariEvent::block_states offset changed");
static_assert(offsetof(HosihikariEvent, item_type) == 200, "HosihikariEvent::item_type offset changed");
static_assert(offsetof(HosihikariEvent, has_block) == 220, "HosihikariEvent::has_block offset changed");
static_assert(offsetof(HosihikariEvent, entity_type) == 232, "HosihikariEvent::entity_type offset changed");
static_assert(offsetof(HosihikariEvent, command) == 264, "HosihikariEvent::command offset changed");
static_assert(offsetof(HosihikariEvent, face) == 280, "HosihikariEvent::face offset changed");
static_assert(
    offsetof(HosihikariEvent, has_clicked_position) == 284,
    "HosihikariEvent::has_clicked_position offset changed"
);
static_assert(offsetof(HosihikariEvent, clicked_x) == 288, "HosihikariEvent::clicked_x offset changed");
static_assert(offsetof(HosihikariEvent, clicked_y) == 292, "HosihikariEvent::clicked_y offset changed");
static_assert(offsetof(HosihikariEvent, clicked_z) == 296, "HosihikariEvent::clicked_z offset changed");
static_assert(offsetof(HosihikariEvent, replaced_x) == 300, "HosihikariEvent::replaced_x offset changed");
static_assert(offsetof(HosihikariEvent, replaced_y) == 304, "HosihikariEvent::replaced_y offset changed");
static_assert(offsetof(HosihikariEvent, replaced_z) == 308, "HosihikariEvent::replaced_z offset changed");
static_assert(
    offsetof(HosihikariEvent, replaced_block_type) == 312,
    "HosihikariEvent::replaced_block_type offset changed"
);
static_assert(
    offsetof(HosihikariEvent, replaced_block_states) == 328,
    "HosihikariEvent::replaced_block_states offset changed"
);
static_assert(offsetof(HosihikariEvent, against_x) == 344, "HosihikariEvent::against_x offset changed");
static_assert(offsetof(HosihikariEvent, against_y) == 348, "HosihikariEvent::against_y offset changed");
static_assert(offsetof(HosihikariEvent, against_z) == 352, "HosihikariEvent::against_z offset changed");
static_assert(
    offsetof(HosihikariEvent, against_block_type) == 360,
    "HosihikariEvent::against_block_type offset changed"
);
static_assert(
    offsetof(HosihikariEvent, against_block_states) == 376,
    "HosihikariEvent::against_block_states offset changed"
);
static_assert(offsetof(HosihikariEvent, killer_entity_id) == 392, "HosihikariEvent::killer_entity_id offset changed");
static_assert(
    offsetof(HosihikariEvent, killer_entity_type) == 400,
    "HosihikariEvent::killer_entity_type offset changed"
);
static_assert(offsetof(HosihikariEvent, death_message) == 416, "HosihikariEvent::death_message offset changed");
static_assert(
    offsetof(HosihikariEvent, death_message_parameters) == 432,
    "HosihikariEvent::death_message_parameters offset changed"
);
static_assert(offsetof(HosihikariEvent, item_data) == 448, "HosihikariEvent::item_data offset changed");
static_assert(offsetof(HosihikariEvent, item_slot) == 452, "HosihikariEvent::item_slot offset changed");
static_assert(
    offsetof(HosihikariEvent, item_display_name) == 456,
    "HosihikariEvent::item_display_name offset changed"
);
static_assert(offsetof(HosihikariEvent, item_lore) == 472, "HosihikariEvent::item_lore offset changed");
static_assert(offsetof(HosihikariEvent, entity_id) == 488, "HosihikariEvent::entity_id offset changed");
static_assert(offsetof(HosihikariEvent, entity_id) == hs_event_size_v6, "legacy event size changed");
static_assert(
    offsetof(HosihikariEvent, source_entity_id) == 496,
    "HosihikariEvent::source_entity_id offset changed"
);
static_assert(
    offsetof(HosihikariEvent, source_entity_type) == 504,
    "HosihikariEvent::source_entity_type offset changed"
);
static_assert(offsetof(HosihikariEvent, knockback_x) == 520, "HosihikariEvent::knockback_x offset changed");
static_assert(offsetof(HosihikariEvent, knockback_y) == 524, "HosihikariEvent::knockback_y offset changed");
static_assert(offsetof(HosihikariEvent, knockback_z) == 528, "HosihikariEvent::knockback_z offset changed");
static_assert(offsetof(HosihikariEvent, from_x) == 532, "HosihikariEvent::from_x offset changed");
static_assert(offsetof(HosihikariEvent, from_y) == 536, "HosihikariEvent::from_y offset changed");
static_assert(offsetof(HosihikariEvent, from_z) == 540, "HosihikariEvent::from_z offset changed");
static_assert(offsetof(HosihikariEvent, from_yaw) == 544, "HosihikariEvent::from_yaw offset changed");
static_assert(offsetof(HosihikariEvent, from_pitch) == 548, "HosihikariEvent::from_pitch offset changed");
static_assert(offsetof(HosihikariEvent, to_x) == 552, "HosihikariEvent::to_x offset changed");
static_assert(offsetof(HosihikariEvent, to_y) == 556, "HosihikariEvent::to_y offset changed");
static_assert(offsetof(HosihikariEvent, to_z) == 560, "HosihikariEvent::to_z offset changed");
static_assert(offsetof(HosihikariEvent, to_yaw) == 564, "HosihikariEvent::to_yaw offset changed");
static_assert(offsetof(HosihikariEvent, to_pitch) == 568, "HosihikariEvent::to_pitch offset changed");
static_assert(
    offsetof(HosihikariEvent, source_item_type) == 576,
    "HosihikariEvent::source_item_type offset changed"
);
static_assert(
    offsetof(HosihikariEvent, result_item_type) == 592,
    "HosihikariEvent::result_item_type offset changed"
);
static_assert(offsetof(HosihikariEvent, direction) == 608, "HosihikariEvent::direction offset changed");
static_assert(offsetof(HosihikariEvent, source_amount) == 612, "HosihikariEvent::source_amount offset changed");
static_assert(offsetof(HosihikariEvent, result_amount) == 616, "HosihikariEvent::result_amount offset changed");
static_assert(offsetof(HosihikariEvent, padding) == 620, "HosihikariEvent::padding offset changed");
static_assert(offsetof(HosihikariEvent, state) == hs_event_size_v9, "HosihikariEvent::state offset changed");
static_assert(sizeof(::MCRESULT) == 4, "MCRESULT must be register-returned (no sret)");
// InteractionResult is 4 bytes but 1.21.3 returns it through the hidden sret pointer in RDX;
// the useItemOn detours model that slot explicitly.
static_assert(sizeof(::InteractionResult) == 4, "InteractionResult layout changed");

template <class Fn>
Fn hs_at(std::uintptr_t rva)
{
    auto const base = hosihikari::inline_hook::module_base();
    if (base == 0 || rva == 0) {
        return nullptr;
    }
    return reinterpret_cast<Fn>(base + rva);
}

// ---------------------------------------------------------------------------- callback gate

std::mutex              g_stateMutex;
std::condition_variable g_stateCv;
std::atomic<bool>       g_accepting{false};
std::atomic<std::uint32_t> g_inflight{0};
HosihikariEventCallback g_callback  = nullptr;
void*                   g_userData  = nullptr;
thread_local int        g_callbackDepth = 0;

struct hs_admission {
    HosihikariEventCallback callback{nullptr};
    void*                   user_data{nullptr};
    bool                    active{false};

    hs_admission() = default;
    hs_admission(hs_admission const&)            = delete;
    hs_admission& operator=(hs_admission const&) = delete;
    hs_admission(hs_admission&& other) noexcept
        : callback(other.callback), user_data(other.user_data), active(other.active) {
        other.active = false;
    }
    hs_admission& operator=(hs_admission&&) = delete;
    ~hs_admission() {
        if (active) {
            if (g_inflight.fetch_sub(1, std::memory_order_acq_rel) == 1) {
                // Take the state lock around the notification so a drain waiter cannot miss it
                // between its predicate check and entering the wait.
                std::lock_guard lock{g_stateMutex};
                g_stateCv.notify_all();
            }
        }
    }
    explicit operator bool() const noexcept { return active; }
};

// Registers the caller as in-flight only while the bridge accepts callbacks; the returned ticket
// snapshots the callback pair, so detach may clear the globals after draining without racing a
// callback that was already admitted.
hs_admission hs_admit()
{
    hs_admission ticket;
    std::lock_guard lock{g_stateMutex};
    if (!g_accepting.load(std::memory_order_acquire) || g_callback == nullptr) {
        return ticket;
    }
    ticket.callback  = g_callback;
    ticket.user_data = g_userData;
    ticket.active    = true;
    g_inflight.fetch_add(1, std::memory_order_acq_rel);
    return ticket;
}

void hs_invoke(HosihikariEventCallback callback, void* user_data, HosihikariEvent& event)
{
    struct depth_guard {
        depth_guard() { ++g_callbackDepth; }
        ~depth_guard() { --g_callbackDepth; }
    } guard;
    try {
        callback(user_data, &event);
    } catch (...) {
    }
}

struct hs_depthGuard {
    int& depth;
    explicit hs_depthGuard(int& value) : depth(value) { ++depth; }
    ~hs_depthGuard() { --depth; }
    hs_depthGuard(hs_depthGuard const&)            = delete;
    hs_depthGuard& operator=(hs_depthGuard const&) = delete;
};

HosihikariStringView hs_view(std::string const& text)
{
    return HosihikariStringView{text.data(), text.size()};
}

HosihikariStringView hs_emptyView()
{
    return HosihikariStringView{nullptr, 0};
}

// Literal for the empty block-state JSON object; the callback may only borrow it.
char const hs_emptyStates[] = "{}";
HosihikariStringView hs_emptyStatesView()
{
    return HosihikariStringView{hs_emptyStates, sizeof(hs_emptyStates) - 1};
}

void hs_begin(HosihikariEvent& event, std::int32_t kind, void* player)
{
    // Kinds 0-9 keep the version-6 record shape; 10-13 carry entity_id (v7); 14-15 carry the
    // knockback/teleport fields (v8); 16-19 carry the cook/piston fields (v9); 20-25 carry the
    // world-event state (v10).
    std::size_t size    = hs_event_size_v6;
    std::uint32_t vers  = hs_event_version_v6;
    if (kind >= hs_event_chunk_load) {
        size = sizeof(HosihikariEvent);
        vers = hs_event_version;
    } else if (kind >= hs_event_block_cook) {
        size = hs_event_size_v9;
        vers = hs_event_version_v9;
    } else if (kind >= hs_event_entity_knockback) {
        size = hs_event_size_v8;
        vers = hs_event_version_v8;
    } else if (kind >= hs_event_entity_spawn) {
        size = hs_event_size_v7;
        vers = hs_event_version_v7;
    }
    event         = HosihikariEvent{};
    event.size      = size;
    event.version   = vers;
    event.kind      = kind;
    event.action    = hs_event_allow;
    event.player    = player;
    event.face      = -1; // Unknown unless the interaction path supplies a block face
    event.item_slot = -1; // Unknown unless the pickup path supplies the favored slot
    event.direction = -1; // Unknown unless the piston path supplies a direction
}

// FacingID: Unknown = -1, Down = 0 .. East = 5.
std::int32_t hs_faceId(uchar face)
{
    return face <= 5 ? static_cast<std::int32_t>(face) : -1;
}

// FacingID offsets: Down 0, Up 1, North 2, South 3, West 4, East 5.
bool hs_faceOffset(uchar face, int& dx, int& dy, int& dz)
{
    dx = 0;
    dy = 0;
    dz = 0;
    switch (face) {
    case 0:
        dy = -1;
        return true;
    case 1:
        dy = 1;
        return true;
    case 2:
        dz = -1;
        return true;
    case 3:
        dz = 1;
        return true;
    case 4:
        dx = -1;
        return true;
    case 5:
        dx = 1;
        return true;
    default:
        return false;
    }
}

// Sets the block-local click point (0..1 per axis) for a right-click block interaction. BDS hands
// useItemOn a hit point that is normally already block-local; if a build passes world
// coordinates instead, subtract the integer block position.
void hs_setClickedPosition(HosihikariEvent& event, ::BlockPos const& at, ::Vec3 const& hit)
{
    auto const inUnit = [](float value) { return value >= -0.001f && value <= 1.001f; };
    float      x      = hit.x;
    float      y      = hit.y;
    float      z      = hit.z;
    if (!(inUnit(x) && inUnit(y) && inUnit(z))) {
        float const localX = x - static_cast<float>(at.x);
        float const localY = y - static_cast<float>(at.y);
        float const localZ = z - static_cast<float>(at.z);
        if (inUnit(localX) && inUnit(localY) && inUnit(localZ)) {
            x = localX;
            y = localY;
            z = localZ;
        }
    }
    event.has_clicked_position = 1;
    event.clicked_x            = x;
    event.clicked_y            = y;
    event.clicked_z            = z;
}

void hs_setIdentity(HosihikariEvent& event, std::string const& name, std::string const& xuid)
{
    event.name = hs_view(name);
    event.xuid = hs_view(xuid);
}

void hs_setMessage(HosihikariEvent& event, std::string const* message)
{
    event.message = message != nullptr ? hs_view(*message) : hs_emptyView();
}

void hs_setRewrite(HosihikariEvent& event, char* rewrite, std::size_t rewrite_capacity)
{
    event.rewrite          = rewrite;
    event.rewrite_capacity = rewrite != nullptr ? rewrite_capacity : 0;
    event.rewrite_size     = 0;
}

// ---------------------------------------------------------------------------- game accessors

::ActorDefinitionIdentifier const& hs_actorIdentifier(void const* actor)
{
    using Fn = ::ActorDefinitionIdentifier const& (*)(void const*);
    auto const fn = hs_at<Fn>(hs_actorIdentifierRva);
    return fn(actor);
}

std::string hs_actorIdentifierTypeName(void const* identifier)
{
    if (identifier == nullptr) {
        return {};
    }
    using GetNameFn = std::string const& (*)(::ActorDefinitionIdentifier const*);
    auto const getCanonical = hs_at<GetNameFn>(hs_actorCanonicalNameRva);
    if (getCanonical == nullptr) {
        return {};
    }
    try {
        auto const& name = getCanonical(static_cast<::ActorDefinitionIdentifier const*>(identifier));
        return std::string{name};
    } catch (...) {
        return {};
    }
}

std::string hs_actorTypeName(void const* actor)
{
    if (actor == nullptr) {
        return {};
    }
    try {
        auto const& identifier = hs_actorIdentifier(actor);
        return hs_actorIdentifierTypeName(&identifier);
    } catch (...) {
        return {};
    }
}

bool hs_isPlayer(void const* actor)
{
    if (actor == nullptr) {
        return false;
    }
    using Fn = bool (*)(void const*);
    auto const fn = hs_at<Fn>(hs_actorIsPlayerRva);
    if (fn == nullptr) {
        return false;
    }
    try {
        return fn(actor);
    } catch (...) {
        return false;
    }
}

void hs_actorBlockPos(void const* actor, std::int32_t& x, std::int32_t& y, std::int32_t& z)
{
    x = 0;
    y = 0;
    z = 0;
    if (actor == nullptr) {
        return;
    }
    using Fn = ::Vec3 const& (*)(void const*);
    auto const fn = hs_at<Fn>(hs_actorPositionRva);
    if (fn == nullptr) {
        return;
    }
    try {
        auto const& pos = fn(actor);
        x = static_cast<std::int32_t>(std::floor(pos.x));
        y = static_cast<std::int32_t>(std::floor(pos.y));
        z = static_cast<std::int32_t>(std::floor(pos.z));
    } catch (...) {
    }
}

std::string hs_dimensionName(int id)
{
    switch (id) {
    case 0:
        return "Overworld";
    case 1:
        return "Nether";
    case 2:
        return "TheEnd";
    default:
        return std::to_string(id);
    }
}

std::string hs_worldName(void const* actor)
{
    if (actor == nullptr) {
        return {};
    }
    // MSVC: a member returning an AutomaticID takes `this` in RCX and return storage in RDX.
    using Fn = void (*)(void const*, std::int32_t*);
    auto const fn = hs_at<Fn>(hs_actorDimensionIdRva);
    if (fn == nullptr) {
        return {};
    }
    try {
        std::int32_t id = 0;
        fn(actor, &id);
        return hs_dimensionName(id);
    } catch (...) {
        return {};
    }
}

std::string hs_blockSourceWorldName(::BlockSource const* source)
{
    if (source == nullptr) {
        return {};
    }
    using Fn = void (*)(void const*, std::int32_t*);
    auto const fn = hs_at<Fn>(hs_blockSourceDimensionIdRva);
    if (fn == nullptr) {
        return {};
    }
    try {
        std::int32_t id = 0;
        fn(source, &id);
        return hs_dimensionName(id);
    } catch (...) {
        return {};
    }
}

std::string hs_levelChunkWorldName(void const* chunk)
{
    if (chunk == nullptr) {
        return {};
    }
    using GetDimensionFn = void const* (*)(void const*);
    using GetIdFn         = void (*)(void const*, std::int32_t*);
    auto const getDimension = hs_at<GetDimensionFn>(hs_levelChunkGetDimensionRva);
    auto const getId        = hs_at<GetIdFn>(hs_dimensionGetIdRva);
    if (getDimension == nullptr || getId == nullptr) {
        return {};
    }
    try {
        void const* dimension = getDimension(chunk);
        if (dimension == nullptr) {
            return {};
        }
        std::int32_t id = 0;
        getId(dimension, &id);
        return hs_dimensionName(id);
    } catch (...) {
        return {};
    }
}

void hs_levelChunkCoords(void const* chunk, std::int32_t& x, std::int32_t& z)
{
    x = 0;
    z = 0;
    if (chunk == nullptr) {
        return;
    }
    using GetPositionFn = void const* (*)(void const*);
    auto const getPosition = hs_at<GetPositionFn>(hs_levelChunkGetPositionRva);
    if (getPosition == nullptr) {
        return;
    }
    try {
        auto const* pos = static_cast<std::int32_t const*>(getPosition(chunk));
        if (pos != nullptr) {
            x = pos[0];
            z = pos[1];
        }
    } catch (...) {
    }
}

std::uint8_t hs_levelChunkState(void const* chunk)
{
    if (chunk == nullptr) {
        return 0;
    }
    using GetStateFn = void const* (*)(void const*);
    auto const getState = hs_at<GetStateFn>(hs_levelChunkGetStateRva);
    if (getState == nullptr) {
        return 0;
    }
    try {
        auto const* state = static_cast<std::uint8_t const*>(getState(chunk));
        return state != nullptr ? *state : 0;
    } catch (...) {
        return 0;
    }
}

::BlockSource* hs_blockSourceFor(void const* actor)
{
    if (actor == nullptr) {
        return nullptr;
    }
    using Fn = ::BlockSource& (*)(void const*);
    auto const fn = hs_at<Fn>(hs_actorBlockSourceRva);
    if (fn == nullptr) {
        return nullptr;
    }
    try {
        return &fn(actor);
    } catch (...) {
        return nullptr;
    }
}

::Block const* hs_blockAt(::BlockSource* source, ::BlockPos const& pos)
{
    if (source == nullptr) {
        return nullptr;
    }
    using Fn = ::Block const& (*)(::BlockSource*, ::BlockPos const&);
    auto const fn = hs_at<Fn>(hs_blockSourceGetBlockRva);
    if (fn == nullptr) {
        return nullptr;
    }
    try {
        return &fn(source, pos);
    } catch (...) {
        return nullptr;
    }
}

::Vec3 hs_actorPosition(void const* actor)
{
    if (actor == nullptr) {
        return {};
    }
    using Fn = ::Vec3 const& (*)(void const*);
    auto const fn = hs_at<Fn>(hs_actorPositionRva);
    if (fn == nullptr) {
        return {};
    }
    try {
        return fn(actor);
    } catch (...) {
        return {};
    }
}

::Vec2 hs_actorRotation(void const* actor)
{
    if (actor == nullptr) {
        return {};
    }
    using Fn = ::Vec2 const& (*)(void const*);
    auto const fn = hs_at<Fn>(hs_actorGetRotationRva);
    if (fn == nullptr) {
        return {};
    }
    try {
        return fn(actor);
    } catch (...) {
        return {};
    }
}

::Vec3 hs_actorPosDelta(void const* actor)
{
    if (actor == nullptr) {
        return {};
    }
    using Fn = ::Vec3 const& (*)(void const*);
    auto const fn = hs_at<Fn>(hs_actorGetPosDeltaRva);
    if (fn == nullptr) {
        return {};
    }
    try {
        return fn(actor);
    } catch (...) {
        return {};
    }
}

void hs_actorSetPosDelta(void* actor, ::Vec3 const& delta)
{
    if (actor == nullptr) {
        return;
    }
    using Fn = void (*)(void*, ::Vec3 const*);
    auto const fn = hs_at<Fn>(hs_actorSetPosDeltaRva);
    if (fn == nullptr) {
        return;
    }
    try {
        fn(actor, &delta);
    } catch (...) {
    }
}

std::string const& hs_blockTypeName(::Block const& block)
{
    static std::string const empty;
    using Fn = ::HashedString const* (*)(::Block const*);
    auto const fn = hs_at<Fn>(hs_blockGetNameRva);
    if (fn == nullptr) {
        return empty;
    }
    try {
        auto const* const name = fn(&block);
        return name != nullptr ? name->getString() : empty;
    } catch (...) {
        return empty;
    }
}

bool hs_blockHasLeafProperty(::Block const& block)
{
    using Fn = bool (*)(::Block const*, std::uint64_t);
    auto const fn = hs_at<Fn>(hs_blockHasPropertyRva);
    if (fn == nullptr) {
        return false;
    }
    try {
        return fn(&block, std::uint64_t{1} << 5); // BlockProperty::Leaf
    } catch (...) {
        return false;
    }
}

bool hs_blockStateBool(::Block const& block, std::uintptr_t stateRva)
{
    if (stateRva == 0) {
        return false;
    }
    auto const base = hosihikari::inline_hook::module_base();
    using Fn = bool (*)(void const*, void const*);
    auto const fn = hs_at<Fn>(hs_blockGetStateBoolRva);
    if (base == 0 || fn == nullptr) {
        return false;
    }
    try {
        return fn(&block, reinterpret_cast<void const*>(base + stateRva));
    } catch (...) {
        return false;
    }
}

int hs_blockFacingDirection(::Block const& block)
{
    if (hs_stateFacingDirectionRva == 0) {
        return -1;
    }
    auto const base = hosihikari::inline_hook::module_base();
    using Fn = std::uint8_t (*)(void const*, void const*);
    auto const fn = hs_at<Fn>(hs_blockGetStateFacingRva);
    if (base == 0 || fn == nullptr) {
        return -1;
    }
    try {
        return static_cast<int>(fn(&block, reinterpret_cast<void const*>(base + hs_stateFacingDirectionRva)));
    } catch (...) {
        return -1;
    }
}

::BlockPos const* hs_blockActorPosition(void const* actor)
{
    if (actor == nullptr) {
        return nullptr;
    }
    using Fn = ::BlockPos const* (*)(void const*);
    auto const fn = hs_at<Fn>(hs_blockActorPositionRva);
    if (fn == nullptr) {
        return nullptr;
    }
    try {
        return fn(actor);
    } catch (...) {
        return nullptr;
    }
}

void* hs_blockSourceDimension(::BlockSource* source)
{
    if (source == nullptr) {
        return nullptr;
    }
    using Fn = void* (*)(::BlockSource*);
    auto const fn = hs_at<Fn>(hs_blockSourceGetDimensionRva);
    if (fn == nullptr) {
        return nullptr;
    }
    try {
        return fn(source);
    } catch (...) {
        return nullptr;
    }
}

bool hs_dimensionIsRedstoneTick(void* dimension)
{
    if (dimension == nullptr) {
        return false;
    }
    using Fn = bool (*)(void*);
    auto const fn = hs_at<Fn>(hs_dimensionIsRedstoneTickRva);
    if (fn == nullptr) {
        return false;
    }
    try {
        return fn(dimension);
    } catch (...) {
        return false;
    }
}

void* hs_dimensionCircuitSystem(void* dimension)
{
    if (dimension == nullptr) {
        return nullptr;
    }
    using Fn = void* (*)(void*);
    auto const fn = hs_at<Fn>(hs_dimensionCircuitSystemRva);
    if (fn == nullptr) {
        return nullptr;
    }
    try {
        return fn(dimension);
    } catch (...) {
        return nullptr;
    }
}

int hs_circuitStrength(void* circuit, ::BlockPos const* pos)
{
    if (circuit == nullptr || pos == nullptr) {
        return -1;
    }
    using Fn = int (*)(void*, ::BlockPos const*);
    auto const fn = hs_at<Fn>(hs_circuitGetStrengthRva);
    if (fn == nullptr) {
        return -1;
    }
    try {
        return fn(circuit, pos);
    } catch (...) {
        return -1;
    }
}

void* hs_blockSourceLevel(::BlockSource const* source)
{
    if (source == nullptr) {
        return nullptr;
    }
    using Fn = void* (*)(::BlockSource const*);
    auto const fn = hs_at<Fn>(hs_blockSourceGetLevelRva);
    if (fn == nullptr) {
        return nullptr;
    }
    try {
        return fn(source);
    } catch (...) {
        return nullptr;
    }
}

void const* hs_levelRecipes(void const* level)
{
    if (level == nullptr) {
        return nullptr;
    }
    using Fn = void const* (*)(void const*);
    auto const fn = hs_at<Fn>(hs_levelGetRecipesRva);
    if (fn == nullptr) {
        return nullptr;
    }
    try {
        return fn(level);
    } catch (...) {
        return nullptr;
    }
}

void const* hs_campfireCookingItem(void* campfire, int slot)
{
    if (campfire == nullptr) {
        return nullptr;
    }
    using Fn = void const* (*)(void*, int);
    auto const fn = hs_at<Fn>(hs_campfireCookingItemRva);
    if (fn == nullptr) {
        return nullptr;
    }
    try {
        return fn(campfire, slot);
    } catch (...) {
        return nullptr;
    }
}

void const* hs_campfireTag(void const* campfire, ::BlockSource const* region)
{
    if (campfire == nullptr || region == nullptr) {
        return nullptr;
    }
    using Fn = void const* (*)(void const*, ::BlockSource const*);
    auto const fn = hs_at<Fn>(hs_campfireTagRva);
    if (fn == nullptr) {
        return nullptr;
    }
    try {
        return fn(campfire, region);
    } catch (...) {
        return nullptr;
    }
}

bool hs_blockSourceHasChunksAt(::BlockSource* source, ::AABB const& box, bool loadChunks)
{
    if (source == nullptr) {
        return false;
    }
    using Fn = bool (*)(::BlockSource*, ::AABB const*, bool);
    auto const fn = hs_at<Fn>(hs_blockSourceHasChunksAtRva);
    if (fn == nullptr) {
        return false;
    }
    try {
        return fn(source, &box, loadChunks);
    } catch (...) {
        return false;
    }
}

bool hs_blockIsAir(::Block const& block)
{
    using Fn = bool (*)(::Block const*);
    auto const fn = hs_at<Fn>(hs_blockIsAirRva);
    if (fn == nullptr) {
        return true;
    }
    try {
        return fn(&block);
    } catch (...) {
        return true;
    }
}

// canBeBuiltOver(BlockSource&, BlockPos const&) const: true when the clicked block is replaceable.
bool hs_canBeBuiltOver(::Block const* block, ::BlockSource* source, ::BlockPos const& pos)
{
    if (block == nullptr || source == nullptr) {
        return false;
    }
    using Fn = bool (*)(::Block const*, ::BlockSource*, ::BlockPos const*);
    auto const fn = hs_at<Fn>(hs_blockCanBeBuiltOverRva);
    if (fn == nullptr) {
        return false;
    }
    try {
        return fn(block, source, &pos);
    } catch (...) {
        return false;
    }
}

void hs_readBlockInfo(::Block const& block, std::string& type, std::string& statesJson);

// Reads the block at `pos` into the snapshot strings. Missing blocks leave both views empty;
// air blocks are reported with their serialization name and "{}" states like any other block.
void hs_readBlockSnapshot(::BlockSource* source, ::BlockPos const& pos, std::string& type, std::string& statesJson)
{
    type.clear();
    statesJson.clear();
    if (auto const* const block = hs_blockAt(source, pos); block != nullptr) {
        hs_readBlockInfo(*block, type, statesJson);
    }
}

std::string hs_jsonEscape(std::string_view input)
{
    std::string out;
    out.reserve(input.size() + 2);
    for (char const ch : input) {
        auto const c = static_cast<unsigned char>(ch);
        switch (c) {
        case '"':
            out += "\\\"";
            break;
        case '\\':
            out += "\\\\";
            break;
        case '\b':
            out += "\\b";
            break;
        case '\f':
            out += "\\f";
            break;
        case '\n':
            out += "\\n";
            break;
        case '\r':
            out += "\\r";
            break;
        case '\t':
            out += "\\t";
            break;
        default:
            if (c < 0x20) {
                char buffer[7];
                std::snprintf(buffer, sizeof(buffer), "\\u%04x", static_cast<unsigned>(c));
                out += buffer;
            } else {
                out += static_cast<char>(c);
            }
            break;
        }
    }
    return out;
}

std::string hs_jsonStringArray(std::vector<std::string> const& items)
{
    std::string out = "[";
    bool        first = true;
    for (auto const& item : items) {
        if (!first) {
            out += ',';
        }
        first = false;
        out += '"';
        out += hs_jsonEscape(item);
        out += '"';
    }
    out += ']';
    return out;
}

struct hs_itemMeta {
    std::int32_t data{0};
    std::string  displayName;
    std::string  loreJson;
};

// Reads the moved stack's aux value and display NBT directly (display.Name StringTag, display.Lore
// ListTag of strings) so the bridge calls no out-of-line getCustomName/getCustomLore symbols.
hs_itemMeta hs_readItemMeta(::ItemStackBase const& stack)
{
    hs_itemMeta meta;
    meta.data = static_cast<std::int32_t>(stack.mAuxValue);
    ::CompoundTag const* root = stack.mUserData.get();
    if (root == nullptr) {
        return meta;
    }
    auto const displayIt = root->mTags.find(std::string{"display"});
    if (displayIt == root->mTags.end() || !displayIt->second.hold(::Tag::Type::Compound)) {
        return meta;
    }
    ::CompoundTag const& display = displayIt->second.get<::CompoundTag>();
    auto const           nameIt  = display.mTags.find(std::string{"Name"});
    if (nameIt != display.mTags.end() && nameIt->second.hold(::Tag::Type::String)) {
        auto const& name = nameIt->second.get<::StringTag>();
        meta.displayName.assign(name.data(), name.size());
    }
    auto const loreIt = display.mTags.find(std::string{"Lore"});
    if (loreIt != display.mTags.end() && loreIt->second.hold(::Tag::Type::List)) {
        auto const&              list = loreIt->second.get<::ListTag>();
        std::vector<std::string> lines;
        for (auto const& entry : list) {
            if (!entry || entry->getId() != ::Tag::Type::String) {
                continue;
            }
            auto const& line = static_cast<::StringTag const&>(*entry);
            lines.emplace_back(line.data(), line.size());
        }
        meta.loreJson = hs_jsonStringArray(lines);
    }
    return meta;
}

std::string hs_statesJson(::CompoundTag const& states)
{
    std::string out = "{";
    bool        first = true;
    for (auto const& entry : states.mTags) {
        if (!first) {
            out += ',';
        }
        first = false;
        out += '"';
        out += hs_jsonEscape(entry.first);
        out += "\":";
        ::Tag const& tag = entry.second.get();
        switch (tag.getId()) {
        case ::Tag::Type::Byte:
            out += static_cast<::ByteTag const&>(tag).data != 0 ? "true" : "false";
            break;
        case ::Tag::Type::Short:
            out += std::to_string(static_cast<int>(static_cast<::ShortTag const&>(tag).data));
            break;
        case ::Tag::Type::Int:
            out += std::to_string(static_cast<::IntTag const&>(tag).data);
            break;
        case ::Tag::Type::Int64:
            out += std::to_string(static_cast<::Int64Tag const&>(tag).data);
            break;
        case ::Tag::Type::String: {
            std::string const& text = static_cast<::StringTag const&>(tag);
            out += '"';
            out += hs_jsonEscape(text);
            out += '"';
            break;
        }
        default:
            out += "null";
            break;
        }
    }
    out += '}';
    return out;
}

// Reads the block's serialization id (the palette entry: "name" plus "states") and returns the
// block type name and a compact JSON object of the states. Falls back to empty type / "{}" when
// the id is unavailable.
void hs_readBlockInfo(::Block const& block, std::string& type, std::string& statesJson)
{
    type.clear();
    statesJson = hs_emptyStates;
    using Fn = ::CompoundTag const& (*)(::Block const*);
    auto const fn = hs_at<Fn>(hs_blockSerializationIdRva);
    if (fn == nullptr) {
        return;
    }
    try {
        ::CompoundTag const& id = fn(&block);
        auto const&          tags = id.mTags;
        auto const           nameIt = tags.find(std::string{"name"});
        if (nameIt != tags.end()) {
            ::Tag const& nameTag = nameIt->second.get();
            if (nameTag.getId() == ::Tag::Type::String) {
                std::string const& name = static_cast<::StringTag const&>(nameTag);
                type.assign(name.data(), name.size());
            }
        }
        auto const statesIt = tags.find(std::string{"states"});
        if (statesIt != tags.end()) {
            ::Tag const& statesTag = statesIt->second.get();
            if (statesTag.getId() == ::Tag::Type::Compound) {
                statesJson = hs_statesJson(static_cast<::CompoundTag const&>(statesTag));
            }
        }
    } catch (...) {
    }
}

std::string hs_itemTypeName(::ItemStackBase const& stack)
{
    using IsNullFn = bool (*)(::ItemStackBase const*);
    if (auto const isNull = hs_at<IsNullFn>(hs_itemStackIsNullRva); isNull != nullptr) {
        try {
            if (isNull(&stack)) {
                return {};
            }
        } catch (...) {
            return {};
        }
    }
    if (stack.mCount == 0) {
        return {};
    }
    using GetItemFn = ::Item const* (*)(::ItemStackBase const*);
    auto const getItem = hs_at<GetItemFn>(hs_itemStackGetItemRva);
    if (getItem == nullptr) {
        return {};
    }
    ::Item const* item = nullptr;
    try {
        item = getItem(&stack);
    } catch (...) {
        return {};
    }
    if (item == nullptr) {
        return {};
    }
    auto const base = hosihikari::inline_hook::module_base();
    if (base == 0) {
        return {};
    }
    alignas(std::string) unsigned char storage[sizeof(std::string)]{};
#if defined(_WIN32)
    // MSVC: a member returning a class by value takes `this` in RCX and the return storage in RDX.
    using GetNameFn = void (*)(::Item const*, std::string*);
    auto const fn = reinterpret_cast<GetNameFn>(base + hs_itemSerializedNameRva);
    fn(item, reinterpret_cast<std::string*>(storage));
#else
    using GetNameFn = void (*)(std::string*, ::Item const*);
    auto const fn = reinterpret_cast<GetNameFn>(base + hs_itemSerializedNameRva);
    fn(reinterpret_cast<std::string*>(storage), item);
#endif
    auto* const value = reinterpret_cast<std::string*>(storage);
    std::string result{value->data(), value->size()};
    using DestroyFn = void (*)(std::string*);
    reinterpret_cast<DestroyFn>(base + hs_stringDtorRva)(value);
    return result;
}

void hs_cookItemInfo(void const* itemPtr, std::string& type, std::int32_t& amount)
{
    type.clear();
    amount = 0;
    if (itemPtr == nullptr) {
        return;
    }
    auto const& stack = *static_cast<::ItemStackBase const*>(itemPtr);
    type              = hs_itemTypeName(stack);
    if (!type.empty()) {
        amount = static_cast<std::int32_t>(stack.mCount);
    }
}

void hs_cookResultInfo(
    ::BlockSource& region,
    void*          campfire,
    void const*    item,
    std::string&   type,
    std::int32_t&  amount
)
{
    type.clear();
    amount = 0;
    if (campfire == nullptr || item == nullptr) {
        return;
    }
    void const* const recipes = hs_levelRecipes(hs_blockSourceLevel(&region));
    void const* const tag     = hs_campfireTag(campfire, &region);
    using RecipeFn            = void (*)(void const*, void*, void const*, void const*);
    auto const fn             = hs_at<RecipeFn>(hs_furnaceRecipeResultRva);
    if (recipes == nullptr || tag == nullptr || fn == nullptr) {
        return;
    }
    alignas(16) unsigned char storage[sizeof(::ItemInstance)]{};
    fn(recipes, storage, item, tag);
    hs_cookItemInfo(storage, type, amount);
    using DtorFn = void (*)(void*);
    if (auto const dtor = hs_at<DtorFn>(hs_itemInstanceDtorRva); dtor != nullptr) {
        dtor(storage);
    }
}

std::string hs_carriedItemTypeName(::Player const* player)
{
    if (player == nullptr) {
        return {};
    }    using GetCarriedFn = ::ItemStackBase const* (*)(::Player const*);
    auto const getCarried = hs_at<GetCarriedFn>(hs_playerGetCarriedItemRva);
    if (getCarried == nullptr) {
        return {};
    }
    try {
        auto const* const stack = getCarried(player);
        if (stack == nullptr) {
            return {};
        }
        return hs_itemTypeName(*stack);
    } catch (...) {
        return {};
    }
}

::Block const* hs_itemBlock(::ItemStackBase const& stack)
{
    using Fn = ::Block const* (*)(::ItemStackBase const*);
    auto const fn = hs_at<Fn>(hs_itemStackGetBlockRva);
    if (fn == nullptr) {
        return nullptr;
    }
    try {
        return fn(&stack);
    } catch (...) {
        return nullptr;
    }
}

// ItemActor keeps its item stack right after the Actor subobject; the carrier header carries the
// layout, so expose the protected member through a derived accessor.
struct hs_itemActorAccess : ::ItemActor {
    static ::ItemStack const& stackOf(::ItemActor const& actor)
    {
        return static_cast<hs_itemActorAccess const&>(actor).mItem;
    }
};

std::string hs_damageCauseName(::ActorDamageCause cause)
{
    switch (cause) {
    case ::ActorDamageCause::None:
        return "none";
    case ::ActorDamageCause::Override:
        return "override";
    case ::ActorDamageCause::Contact:
        return "contact";
    case ::ActorDamageCause::EntityAttack:
        return "entity_attack";
    case ::ActorDamageCause::Projectile:
        return "projectile";
    case ::ActorDamageCause::Suffocation:
        return "suffocation";
    case ::ActorDamageCause::Fall:
        return "fall";
    case ::ActorDamageCause::Fire:
        return "fire";
    case ::ActorDamageCause::FireTick:
        return "fire_tick";
    case ::ActorDamageCause::Lava:
        return "lava";
    case ::ActorDamageCause::Drowning:
        return "drowning";
    case ::ActorDamageCause::BlockExplosion:
        return "block_explosion";
    case ::ActorDamageCause::EntityExplosion:
        return "entity_explosion";
    case ::ActorDamageCause::Void:
        return "void";
    case ::ActorDamageCause::SelfDestruct:
        return "self_destruct";
    case ::ActorDamageCause::Magic:
        return "magic";
    case ::ActorDamageCause::Wither:
        return "wither";
    case ::ActorDamageCause::Starve:
        return "starve";
    case ::ActorDamageCause::Anvil:
        return "anvil";
    case ::ActorDamageCause::Thorns:
        return "thorns";
    case ::ActorDamageCause::FallingBlock:
        return "falling_block";
    case ::ActorDamageCause::Piston:
        return "piston";
    case ::ActorDamageCause::FlyIntoWall:
        return "fly_into_wall";
    case ::ActorDamageCause::Magma:
        return "magma";
    case ::ActorDamageCause::Fireworks:
        return "fireworks";
    case ::ActorDamageCause::Lightning:
        return "lightning";
    case ::ActorDamageCause::Charging:
        return "charging";
    case ::ActorDamageCause::Temperature:
        return "temperature";
    case ::ActorDamageCause::Freezing:
        return "freezing";
    case ::ActorDamageCause::Stalactite:
        return "stalactite";
    case ::ActorDamageCause::Stalagmite:
        return "stalagmite";
    case ::ActorDamageCause::RamAttack:
        return "ram_attack";
    case ::ActorDamageCause::SonicBoom:
        return "sonic_boom";
    case ::ActorDamageCause::Campfire:
        return "campfire";
    case ::ActorDamageCause::SoulCampfire:
        return "soul_campfire";
    case ::ActorDamageCause::All:
        return "all";
    default:
        return {};
    }
}

std::string hs_actorTypeName(::ActorType type)
{
    switch (type) {
    case ::ActorType::Chicken:
        return "minecraft:chicken";
    case ::ActorType::Cow:
        return "minecraft:cow";
    case ::ActorType::Pig:
        return "minecraft:pig";
    case ::ActorType::Sheep:
        return "minecraft:sheep";
    case ::ActorType::Wolf:
        return "minecraft:wolf";
    case ::ActorType::Villager:
        return "minecraft:villager";
    case ::ActorType::MushroomCow:
        return "minecraft:mooshroom";
    case ::ActorType::Squid:
        return "minecraft:squid";
    case ::ActorType::Rabbit:
        return "minecraft:rabbit";
    case ::ActorType::Bat:
        return "minecraft:bat";
    case ::ActorType::IronGolem:
        return "minecraft:iron_golem";
    case ::ActorType::SnowGolem:
        return "minecraft:snow_golem";
    case ::ActorType::Ocelot:
        return "minecraft:ocelot";
    case ::ActorType::Horse:
        return "minecraft:horse";
    case ::ActorType::Donkey:
        return "minecraft:donkey";
    case ::ActorType::Mule:
        return "minecraft:mule";
    case ::ActorType::SkeletonHorse:
        return "minecraft:skeleton_horse";
    case ::ActorType::ZombieHorse:
        return "minecraft:zombie_horse";
    case ::ActorType::PolarBear:
        return "minecraft:polar_bear";
    case ::ActorType::Llama:
        return "minecraft:llama";
    case ::ActorType::Parrot:
        return "minecraft:parrot";
    case ::ActorType::Dolphin:
        return "minecraft:dolphin";
    case ::ActorType::Zombie:
        return "minecraft:zombie";
    case ::ActorType::Creeper:
        return "minecraft:creeper";
    case ::ActorType::Skeleton:
        return "minecraft:skeleton";
    case ::ActorType::Spider:
        return "minecraft:spider";
    case ::ActorType::PigZombie:
        return "minecraft:zombie_pigman";
    case ::ActorType::Slime:
        return "minecraft:slime";
    case ::ActorType::EnderMan:
        return "minecraft:enderman";
    case ::ActorType::Silverfish:
        return "minecraft:silverfish";
    case ::ActorType::CaveSpider:
        return "minecraft:cave_spider";
    case ::ActorType::Ghast:
        return "minecraft:ghast";
    case ::ActorType::LavaSlime:
        return "minecraft:magma_cube";
    case ::ActorType::Blaze:
        return "minecraft:blaze";
    case ::ActorType::ZombieVillager:
        return "minecraft:zombie_villager";
    case ::ActorType::Witch:
        return "minecraft:witch";
    case ::ActorType::Stray:
        return "minecraft:stray";
    case ::ActorType::Husk:
        return "minecraft:husk";
    case ::ActorType::WitherSkeleton:
        return "minecraft:wither_skeleton";
    case ::ActorType::Guardian:
        return "minecraft:guardian";
    case ::ActorType::ElderGuardian:
        return "minecraft:elder_guardian";
    case ::ActorType::Npc:
        return "minecraft:npc";
    case ::ActorType::WitherBoss:
        return "minecraft:wither";
    case ::ActorType::Dragon:
        return "minecraft:ender_dragon";
    case ::ActorType::Shulker:
        return "minecraft:shulker";
    case ::ActorType::Endermite:
        return "minecraft:endermite";
    case ::ActorType::Agent:
        return "minecraft:agent";
    case ::ActorType::Vindicator:
        return "minecraft:vindicator";
    case ::ActorType::Phantom:
        return "minecraft:phantom";
    case ::ActorType::IllagerBeast:
        return "minecraft:ravager";
    case ::ActorType::ArmorStand:
        return "minecraft:armor_stand";
    case ::ActorType::TripodCamera:
        return "minecraft:tripod_camera";
    case ::ActorType::Player:
        return "minecraft:player";
    case ::ActorType::ItemEntity:
        return "minecraft:item";
    case ::ActorType::PrimedTnt:
        return "minecraft:tnt";
    case ::ActorType::FallingBlock:
        return "minecraft:falling_block";
    case ::ActorType::MovingBlock:
        return "minecraft:moving_block";
    case ::ActorType::ExperiencePotion:
        return "minecraft:xp_bottle";
    case ::ActorType::Experience:
        return "minecraft:xp_orb";
    case ::ActorType::EyeOfEnder:
        return "minecraft:eye_of_ender_signal";
    case ::ActorType::EnderCrystal:
        return "minecraft:ender_crystal";
    case ::ActorType::FireworksRocket:
        return "minecraft:fireworks_rocket";
    case ::ActorType::Trident:
        return "minecraft:thrown_trident";
    case ::ActorType::Turtle:
        return "minecraft:turtle";
    case ::ActorType::Cat:
        return "minecraft:cat";
    case ::ActorType::ShulkerBullet:
        return "minecraft:shulker_bullet";
    case ::ActorType::FishingHook:
        return "minecraft:fishing_hook";
    case ::ActorType::Chalkboard:
        return "minecraft:chalkboard";
    case ::ActorType::DragonFireball:
        return "minecraft:dragon_fireball";
    case ::ActorType::Arrow:
        return "minecraft:arrow";
    case ::ActorType::Snowball:
        return "minecraft:snowball";
    case ::ActorType::ThrownEgg:
        return "minecraft:egg";
    case ::ActorType::Painting:
        return "minecraft:painting";
    case ::ActorType::MinecartRideable:
        return "minecraft:minecart";
    case ::ActorType::LargeFireball:
        return "minecraft:fireball";
    case ::ActorType::ThrownPotion:
        return "minecraft:splash_potion";
    case ::ActorType::Enderpearl:
        return "minecraft:ender_pearl";
    case ::ActorType::LeashKnot:
        return "minecraft:leash_knot";
    case ::ActorType::WitherSkull:
        return "minecraft:wither_skull";
    case ::ActorType::BoatRideable:
        return "minecraft:boat";
    case ::ActorType::WitherSkullDangerous:
        return "minecraft:wither_skull_dangerous";
    case ::ActorType::LightningBolt:
        return "minecraft:lightning_bolt";
    case ::ActorType::SmallFireball:
        return "minecraft:small_fireball";
    case ::ActorType::AreaEffectCloud:
        return "minecraft:area_effect_cloud";
    case ::ActorType::MinecartHopper:
        return "minecraft:hopper_minecart";
    case ::ActorType::MinecartTNT:
        return "minecraft:tnt_minecart";
    case ::ActorType::MinecartChest:
        return "minecraft:chest_minecart";
    case ::ActorType::MinecartFurnace:
        return "minecraft:furnace_minecart";
    case ::ActorType::MinecartCommandBlock:
        return "minecraft:command_block_minecart";
    case ::ActorType::LingeringPotion:
        return "minecraft:lingering_potion";
    case ::ActorType::LlamaSpit:
        return "minecraft:llama_spit";
    case ::ActorType::EvocationFang:
        return "minecraft:evocation_fang";
    case ::ActorType::EvocationIllager:
        return "minecraft:evocation_illager";
    case ::ActorType::Vex:
        return "minecraft:vex";
    case ::ActorType::IceBomb:
        return "minecraft:ice_bomb";
    case ::ActorType::Balloon:
        return "minecraft:balloon";
    case ::ActorType::Pufferfish:
        return "minecraft:pufferfish";
    case ::ActorType::Salmon:
        return "minecraft:salmon";
    case ::ActorType::Drowned:
        return "minecraft:drowned";
    case ::ActorType::Tropicalfish:
        return "minecraft:tropicalfish";
    case ::ActorType::Fish:
        return "minecraft:fish";
    case ::ActorType::Panda:
        return "minecraft:panda";
    case ::ActorType::Pillager:
        return "minecraft:pillager";
    case ::ActorType::VillagerV2:
        return "minecraft:villager_v2";
    case ::ActorType::ZombieVillagerV2:
        return "minecraft:zombie_villager_v2";
    case ::ActorType::Shield:
        return "minecraft:shield";
    case ::ActorType::WanderingTrader:
        return "minecraft:wandering_trader";
    case ::ActorType::Lectern:
        return "minecraft:lectern";
    case ::ActorType::ElderGuardianGhost:
        return "minecraft:elder_guardian";
    case ::ActorType::Fox:
        return "minecraft:fox";
    case ::ActorType::Bee:
        return "minecraft:bee";
    case ::ActorType::Piglin:
        return "minecraft:piglin";
    case ::ActorType::Hoglin:
        return "minecraft:hoglin";
    case ::ActorType::Strider:
        return "minecraft:strider";
    case ::ActorType::Zoglin:
        return "minecraft:zoglin";
    case ::ActorType::PiglinBrute:
        return "minecraft:piglin_brute";
    case ::ActorType::Goat:
        return "minecraft:goat";
    case ::ActorType::GlowSquid:
        return "minecraft:glow_squid";
    case ::ActorType::Axolotl:
        return "minecraft:axolotl";
    case ::ActorType::Warden:
        return "minecraft:warden";
    case ::ActorType::Frog:
        return "minecraft:frog";
    case ::ActorType::Tadpole:
        return "minecraft:tadpole";
    case ::ActorType::Allay:
        return "minecraft:allay";
    case ::ActorType::ChestBoatRideable:
        return "minecraft:chest_boat";
    case ::ActorType::TraderLlama:
        return "minecraft:trader_llama";
    case ::ActorType::Camel:
        return "minecraft:camel";
    case ::ActorType::Sniffer:
        return "minecraft:sniffer";
    case ::ActorType::Breeze:
        return "minecraft:breeze";
    case ::ActorType::BreezeWindChargeProjectile:
        return "minecraft:breeze_wind_charge_projectile";
    case ::ActorType::Armadillo:
        return "minecraft:armadillo";
    case ::ActorType::WindChargeProjectile:
        return "minecraft:wind_charge_projectile";
    case ::ActorType::Bogged:
        return "minecraft:bogged";
    case ::ActorType::OminousItemSpawner:
        return "minecraft:ominous_item_spawner";
    default:
        return {};
    }
}

// ---------------------------------------------------------------------------- player helpers

::ServerPlayer* hs_playerFor(void* self, ::NetworkIdentifier const& source, ::SubClientId subId)
{
    // The dispatcher hands the handlers the object 0x10 bytes into ServerNetworkHandler;
    // _getServerPlayer is reached through its vtable slot (index 2), the same route the UI hook
    // takes and the one the engine's own join handler uses.
    auto& handler = ll::memory::dAccess<::ServerNetworkHandler>(self, -16);
    using GetPlayerFn = ::ServerPlayer* (*)(::ServerNetworkHandler&, ::NetworkIdentifier const&, ::SubClientId);
    auto* const getPlayer = reinterpret_cast<GetPlayerFn>((*reinterpret_cast<void***>(&handler))[2]);
    return getPlayer(handler, source, subId);
}

std::string hs_playerName(::Player* player)
{
    try {
        return player->getName();
    } catch (...) {
        return {};
    }
}

// Player::getXuid is virtual in the header supplement, whose vtable layout the shim does not
// trust; the generated table pins the same function address. The ABI is the MSVC one for a
// member returning a class by value (this in RCX, return storage in RDX) on Windows and Itanium
// (return storage first, this second) elsewhere.
std::string hs_playerXuid(void* player)
{
    if (player == nullptr) {
        return {};
    }
    auto const base = hosihikari::inline_hook::module_base();
    if (base == 0) {
        return {};
    }
#if defined(_WIN32)
    using GetXuidFn = void (*)(void*, std::string*);
#else
    using GetXuidFn = void (*)(std::string*, void*);
#endif
    auto const getXuid = reinterpret_cast<GetXuidFn>(base + hs_getXuidRva);
    alignas(std::string) unsigned char storage[sizeof(std::string)];
#if defined(_WIN32)
    getXuid(player, reinterpret_cast<std::string*>(storage));
#else
    getXuid(reinterpret_cast<std::string*>(storage), player);
#endif
    auto* const value = reinterpret_cast<std::string*>(storage);
    std::string result{value->data(), value->size()};
    using DestroyStringFn = void (*)(std::string*);
    auto const destroy = reinterpret_cast<DestroyStringFn>(base + hs_stringDtorRva);
    destroy(value);
    return result;
}

// ---------------------------------------------------------------------------- join tracking

struct hs_joinRecord {
    alignas(::NetworkIdentifier) unsigned char identifier[sizeof(::NetworkIdentifier)];
    void*       player;
    std::int64_t uniqueId;
    std::string name;
    std::string xuid;
};

std::mutex                  g_joinMutex;
std::vector<hs_joinRecord>  g_joined;

::NetworkIdentifier const& hs_recordIdentifier(hs_joinRecord const& record)
{
    return *reinterpret_cast<::NetworkIdentifier const*>(record.identifier);
}

// NetworkIdentifier has no heap members; compare the identifying fields per connection kind.
bool hs_sameIdentifier(::NetworkIdentifier const& left, ::NetworkIdentifier const& right)
{
    if (left.mType != right.mType || left.mNetherNetIdValue != right.mNetherNetIdValue
        || left.mGuid.g != right.mGuid.g || left.mGuid.systemIndex != right.mGuid.systemIndex) {
        return false;
    }
    switch (left.mType) {
    case ::NetworkIdentifier::Type::Address:
        return std::memcmp(left.mSock, right.mSock, sizeof(sockaddr_in)) == 0;
    case ::NetworkIdentifier::Type::Address6:
        return std::memcmp(left.mSock, right.mSock, sizeof(sockaddr_in6)) == 0;
    default:
        return true;
    }
}

std::int64_t hs_actorUniqueId(void const* actor)
{
    if (actor == nullptr) {
        return 0;
    }
    using Fn = ::ActorUniqueID const& (*)(void const*);
    auto const fn = hs_at<Fn>(hs_actorUniqueIdRva);
    if (fn == nullptr) {
        return 0;
    }
    try {
        return fn(actor).id;
    } catch (...) {
        return 0;
    }
}

bool hs_findJoinedByUniqueId(std::int64_t id, void*& player, std::string& name, std::string& xuid)
{
    if (id == 0) {
        return false;
    }
    std::lock_guard lock{g_joinMutex};
    for (auto const& record : g_joined) {
        if (record.uniqueId == id && record.player != nullptr) {
            player = record.player;
            name   = record.name;
            xuid   = record.xuid;
            return true;
        }
    }
    return false;
}

struct hs_deathFields {
    void*        killer{nullptr};
    std::string  killerName;
    std::string  killerXuid;
    std::string  world;
    std::string  entityType;
    std::string  damageType;
    std::int32_t x{0};
    std::int32_t y{0};
    std::int32_t z{0};
    std::int64_t killerEntityId{0};
    std::string  killerEntityType;
    std::string  deathMessage;
    std::string  deathMessageParameters;
};

void hs_readDeathFields(void* actor, ::ActorDamageSource const& source, hs_deathFields& fields)
{
    fields.world      = hs_worldName(actor);
    fields.entityType = hs_actorTypeName(actor);
    hs_actorBlockPos(actor, fields.x, fields.y, fields.z);
    fields.damageType = hs_damageCauseName(source.mCause);
    try {
        // Prefer the attributed actor (a projectile's shooter) and fall back to the direct
        // damaging actor, matching the other carriers' DamageSource.Actor / DamagingActor order.
        auto const attributed = source.getEntityUniqueID();
        if (!hs_findJoinedByUniqueId(attributed.id, fields.killer, fields.killerName, fields.killerXuid)) {
            auto const direct = source.getDamagingEntityUniqueID();
            hs_findJoinedByUniqueId(direct.id, fields.killer, fields.killerName, fields.killerXuid);
        }
    } catch (...) {
        fields.killer = nullptr;
        fields.killerName.clear();
        fields.killerXuid.clear();
    }
    try {
        auto const attributedId   = source.getEntityUniqueID();
        auto const attributedType = source.getEntityType();
        if (attributedId.id != 0 || attributedType != ::ActorType::Undefined) {
            fields.killerEntityId   = attributedId.id;
            fields.killerEntityType = hs_actorTypeName(attributedType);
        } else {
            auto const directId   = source.getDamagingEntityUniqueID();
            auto const directType = source.getDamagingEntityType();
            if (directId.id != 0 || directType != ::ActorType::Undefined) {
                fields.killerEntityId   = directId.id;
                fields.killerEntityType = hs_actorTypeName(directType);
            }
        }
    } catch (...) {
        fields.killerEntityId = 0;
        fields.killerEntityType.clear();
    }
}

void hs_fillDeathEvent(
    HosihikariEvent&      event,
    void*                 player,
    std::string const*    identityName,
    std::string const*    identityXuid,
    hs_deathFields const& fields
)
{
    event.is_player   = player != nullptr ? 1 : 0;
    event.world       = hs_view(fields.world);
    event.x           = fields.x;
    event.y           = fields.y;
    event.z           = fields.z;
    event.entity_type = hs_view(fields.entityType);
    event.damage_type = hs_view(fields.damageType);
    event.killer      = fields.killer;
    if (fields.killer != nullptr) {
        event.killer_name = hs_view(fields.killerName);
        event.killer_xuid = hs_view(fields.killerXuid);
    }
    if (identityName != nullptr) {
        hs_setIdentity(event, *identityName, identityXuid != nullptr ? *identityXuid : std::string{});
    }
    event.killer_entity_id         = fields.killerEntityId;
    event.killer_entity_type       = hs_view(fields.killerEntityType);
    event.death_message            = hs_view(fields.deathMessage);
    event.death_message_parameters = hs_view(fields.deathMessageParameters);
}

// ---------------------------------------------------------------------------- hook trampolines

using hs_joinFn = void (*)(void*, ::NetworkIdentifier const&, ::SetLocalPlayerAsInitializedPacket const&);
using hs_leaveFn = void (*)(
    void*,
    ::NetworkIdentifier const&,
    ::Connection::DisconnectFailReason,
    std::string const&,
    bool,
    std::string const&
);
using hs_chatFn = void (*)(void*, ::NetworkIdentifier const&, ::TextPacket const&);
using hs_authInputFn = void (*)(void*, ::NetworkIdentifier const&, ::PlayerAuthInputPacket const&);
using hs_playerWillDestroyFn = ::Block const* (*)(::Block const*, ::Player&, ::BlockPos const&);
using hs_checkBlockPermissionsFn =
    bool (*)(::BlockSource*, ::Actor&, ::BlockPos const&, uchar, ::ItemStackBase const&, bool);
// The 1.21.3 build returns InteractionResult through the hidden result pointer in RDX (the
// member-function sret slot) even though the wrapper type is 4 bytes, so the bridge passes the
// slot explicitly.
using hs_useItemOnFn = ::InteractionResult* (*)(
    ::GameMode*,
    ::InteractionResult*,
    ::ItemStack&,
    ::BlockPos const&,
    uchar,
    ::Vec3 const&,
    ::Block const*
);
using hs_startDestroyBlockFn = bool (*)(::GameMode*, ::BlockPos const&, uchar, bool&);
using hs_baseUseItemFn = bool (*)(::GameMode*, ::ItemStack&);
// The 1.21.3 build returns MCRESULT (4 bytes) through a hidden result pointer in RDX, after
// `this` in RCX (the member-function sret slot), so the bridge passes the slot explicitly.
using hs_executeCommandFn = void (*)(::MinecraftCommands const*, void*, ::CommandContext&, bool);
using hs_dieFn = void (*)(void*, ::ActorDamageSource const&);
using hs_dropFn = bool (*)(::Player*, ::ItemStack const&, bool);
using hs_takeFn = bool (*)(::Player*, ::Actor&, int, int);
using hs_spawnMobFn =
    void* (*)(void*, ::BlockSource&, ::ActorDefinitionIdentifier const&, ::Actor*, ::Vec3 const&, bool, bool, bool);
using hs_actorRemoveFn = void (*)(void*);
using hs_levelExplodeFn = bool (*)(void*, ::BlockSource&, ::Actor*, ::Vec3 const&, float, bool, bool, float, bool);
using hs_knockbackFn = void (*)(void*, ::Actor*, int, float, float, float, float, float);
using hs_teleportFn = void (*)(void*, ::Vec3 const&, bool, int, int, bool);
using hs_finishCookingFn = void (*)(void*, ::BlockSource&, int);
using hs_pistonTickFn = void (*)(void*, ::BlockSource&);
using hs_leavesRandomTickFn = void (*)(void const*, ::BlockSource&, ::BlockPos const&, void*);
using hs_levelSendEventFn = std::int32_t (*)(void*, void*);
using hs_chunkLoadedFn = void (*)(void*, void*, void*);
using hs_chunkDiscardedFn = void (*)(void*, void*);
using hs_serverThreadStartedFn = void (*)(void*, void*);

// The trampoline slot is a bridge stub pointing at the rest of the chain; stubs live for the
// process, so the pointer is never cleared on detach (a detour already in flight may still use
// it).
std::atomic<hs_joinFn>                g_joinOriginal{nullptr};
std::atomic<hs_leaveFn>               g_leaveOriginal{nullptr};
std::atomic<hs_chatFn>                g_chatOriginal{nullptr};
std::atomic<hs_authInputFn>           g_authInputOriginal{nullptr};
std::atomic<hs_playerWillDestroyFn>   g_playerWillDestroyOriginal{nullptr};
std::atomic<hs_checkBlockPermissionsFn> g_checkBlockPermissionsOriginal{nullptr};
std::atomic<hs_useItemOnFn>           g_useItemOnOriginal{nullptr};
std::atomic<hs_useItemOnFn>           g_survivalUseItemOnOriginal{nullptr};
std::atomic<hs_startDestroyBlockFn>   g_startDestroyOriginal{nullptr};
std::atomic<hs_startDestroyBlockFn>   g_survivalStartDestroyOriginal{nullptr};
std::atomic<hs_baseUseItemFn>         g_baseUseItemOriginal{nullptr};
std::atomic<hs_executeCommandFn>      g_executeCommandOriginal{nullptr};
std::atomic<hs_dieFn>                 g_mobDieOriginal{nullptr};
std::atomic<hs_dieFn>                 g_playerDieOriginal{nullptr};
std::atomic<hs_dropFn>                g_dropOriginal{nullptr};
std::atomic<hs_takeFn>                g_takeOriginal{nullptr};
std::atomic<hs_spawnMobFn>            g_spawnMobOriginal{nullptr};
std::atomic<hs_actorRemoveFn>         g_actorRemoveOriginal{nullptr};
std::atomic<hs_levelExplodeFn>        g_levelExplodeOriginal{nullptr};
std::atomic<hs_knockbackFn>           g_knockbackOriginal{nullptr};
std::atomic<hs_teleportFn>            g_teleportOriginal{nullptr};
std::atomic<hs_finishCookingFn>       g_finishCookingOriginal{nullptr};
std::atomic<hs_pistonTickFn>          g_pistonTickOriginal{nullptr};
std::atomic<hs_leavesRandomTickFn>    g_leavesRandomTickOriginal{nullptr};
std::atomic<hs_levelSendEventFn>      g_levelSendEventOriginal{nullptr};
std::atomic<hs_chunkLoadedFn>         g_chunkLoadedOriginal{nullptr};
std::atomic<hs_chunkDiscardedFn>      g_chunkDiscardedOriginal{nullptr};
std::atomic<hs_serverThreadStartedFn> g_serverThreadStartedOriginal{nullptr};

// Depth guards deduplicate the base/override pair (game mode and survival mode both expose
// virtual entry points; the override may forward into the base).
thread_local int g_useItemOnDepth    = 0;
thread_local int g_startDestroyDepth = 0;

// Swaps the packet message for the rewritten text for the duration of the synchronous vanilla
// handler, then swaps the original back.
class hs_messageScope {
    ::TextPacket& packet;
    std::string   original;

public:
    hs_messageScope(::TextPacket const& target, std::string replacement)
        : packet(const_cast<::TextPacket&>(target)), original(std::move(replacement)) {
        std::swap(packet.mMessage, original);
    }
    hs_messageScope(hs_messageScope const&)            = delete;
    hs_messageScope& operator=(hs_messageScope const&) = delete;
    ~hs_messageScope() { std::swap(packet.mMessage, original); }
};

class hs_commandScope {
    ::CommandContext& context;
    std::string       original;

public:
    hs_commandScope(::CommandContext& target, std::string replacement)
        : context(target), original(std::move(replacement)) {
        std::swap(context.mCommand, original);
    }
    hs_commandScope(hs_commandScope const&)            = delete;
    hs_commandScope& operator=(hs_commandScope const&) = delete;
    ~hs_commandScope() { std::swap(context.mCommand, original); }
};

void hs_joinDetour(
    void*                                          self,
    ::NetworkIdentifier const&                     source,
    ::SetLocalPlayerAsInitializedPacket const&     packet
)
{
    auto const original = g_joinOriginal.load(std::memory_order_acquire);
    if (original == nullptr) {
        return;
    }
    // Let vanilla finish wiring the player first; a throwing participant is isolated above.
    original(self, source, packet);
    try {
        auto ticket = hs_admit();
        if (!ticket) {
            return;
        }
        auto* const player = hs_playerFor(self, source, packet.mClientSubId);
        if (player == nullptr) {
            return;
        }
        std::string name = hs_playerName(player);
        std::string xuid = hs_playerXuid(player);
        {
            std::lock_guard lock{g_joinMutex};
            for (auto const& record : g_joined) {
                if (hs_sameIdentifier(hs_recordIdentifier(record), source)) {
                    return; // duplicate initialization packet for a connection already joined
                }
            }
            hs_joinRecord record;
            std::memcpy(record.identifier, &source, sizeof(::NetworkIdentifier));
            record.player   = player;
            record.uniqueId = hs_actorUniqueId(player);
            record.name     = name;
            record.xuid     = xuid;
            g_joined.push_back(std::move(record));
        }
        HosihikariEvent event{};
        hs_begin(event, hs_event_join, player);
        hs_setIdentity(event, name, xuid);
        hs_invoke(ticket.callback, ticket.user_data, event);
    } catch (...) {
    }
}

void hs_leaveDetour(
    void*                                      self,
    ::NetworkIdentifier const&                 source,
    ::Connection::DisconnectFailReason         reason,
    std::string const&                         first,
    bool                                       second,
    std::string const&                         third
)
{
    auto const original = g_leaveOriginal.load(std::memory_order_acquire);
    try {
        bool found = false;
        hs_joinRecord record{};
        {
            std::lock_guard lock{g_joinMutex};
            for (auto it = g_joined.begin(); it != g_joined.end(); ++it) {
                if (hs_sameIdentifier(hs_recordIdentifier(*it), source)) {
                    record = std::move(*it);
                    g_joined.erase(it);
                    found = true;
                    break;
                }
            }
        }
        if (found) {
            if (auto ticket = hs_admit()) {
                // The player is still alive at onDisconnect entry; the cached identity stays
                // valid even if the player pointer were about to be cleared.
                HosihikariEvent event{};
                hs_begin(event, hs_event_leave, record.player);
                hs_setIdentity(event, record.name, record.xuid);
                hs_invoke(ticket.callback, ticket.user_data, event);
            }
        }
    } catch (...) {
    }
    if (original != nullptr) {
        original(self, source, reason, first, second, third);
    }
}

void hs_chatDetour(void* self, ::NetworkIdentifier const& source, ::TextPacket const& packet)
{
    auto const original = g_chatOriginal.load(std::memory_order_acquire);
    if (original == nullptr) {
        return;
    }
    bool forwarded = false;
    try {
        if (packet.mType != ::TextPacketType::Chat) {
            forwarded = true;
            original(self, source, packet);
            return;
        }
        auto ticket = hs_admit();
        if (!ticket) {
            forwarded = true;
            original(self, source, packet);
            return;
        }
        auto* const player = hs_playerFor(self, source, packet.mClientSubId);
        if (player == nullptr) {
            forwarded = true;
            original(self, source, packet);
            return;
        }
        std::string name = hs_playerName(player);
        std::string xuid = hs_playerXuid(player);
        std::string const& message = const_cast<::TextPacket&>(packet).mMessage;
        std::array<char, hs_rewriteCapacity> rewrite{};
        HosihikariEvent event{};
        hs_begin(event, hs_event_chat, player);
        hs_setIdentity(event, name, xuid);
        hs_setMessage(event, &message);
        hs_setRewrite(event, rewrite.data(), rewrite.size());
        hs_invoke(ticket.callback, ticket.user_data, event);

        if (event.action == hs_event_cancel) {
            return; // suppress the vanilla handler and its broadcast
        }
        if (event.action == hs_event_rewrite && event.rewrite_size > 0 && event.rewrite_size <= rewrite.size()) {
            std::string replacement{rewrite.data(), event.rewrite_size};
            hs_messageScope scope(packet, std::move(replacement));
            forwarded = true;
            original(self, source, packet);
            return;
        }
        forwarded = true;
        original(self, source, packet);
    } catch (...) {
        if (!forwarded) {
            try {
                original(self, source, packet);
            } catch (...) {
            }
        }
    }
}

// ---------------------------------------------------------------------------- block events

::Block const* hs_playerWillDestroyDetour(::Block const* self, ::Player& player, ::BlockPos const& pos)
{
    auto const original = g_playerWillDestroyOriginal.load(std::memory_order_acquire);
    if (original == nullptr) {
        return nullptr;
    }
    bool cancelled = false;
    try {
        if (auto ticket = hs_admit()) {
            std::string const name  = hs_playerName(&player);
            std::string const xuid  = hs_playerXuid(&player);
            std::string       world = hs_worldName(&player);
            std::string       type;
            std::string       states;
            if (self != nullptr) {
                hs_readBlockInfo(*self, type, states);
            } else {
                states = hs_emptyStates;
            }
            HosihikariEvent event{};
            hs_begin(event, hs_event_block_break, &player);
            hs_setIdentity(event, name, xuid);
            event.world        = hs_view(world);
            event.x            = pos.x;
            event.y            = pos.y;
            event.z            = pos.z;
            event.block_type   = hs_view(type);
            event.block_states = hs_view(states);
            std::string const itemType = hs_carriedItemTypeName(&player);
            event.item_type = hs_view(itemType);
            hs_invoke(ticket.callback, ticket.user_data, event);
            cancelled = event.action == hs_event_cancel;
        }
    } catch (...) {
    }
    if (cancelled) {
        return nullptr;
    }
    return original(self, player, pos);
}

bool hs_checkBlockPermissionsDetour(
    ::BlockSource*          self,
    ::Actor&                actor,
    ::BlockPos const&       pos,
    uchar                   face,
    ::ItemStackBase const&  item,
    bool                    genParticle
)
{
    auto const original = g_checkBlockPermissionsOriginal.load(std::memory_order_acquire);
    if (original == nullptr) {
        return false;
    }
    bool cancelled = false;
    try {
        // Placement is reached through GameMode::useItemOn; the depth guard keeps stray permission
        // checks from surfacing as placements.
        if (g_useItemOnDepth > 0 && hs_isPlayer(&actor)) {
            if (auto ticket = hs_admit()) {
                auto* const       player = static_cast<::Player*>(&actor);
                std::string const name   = hs_playerName(player);
                std::string const xuid   = hs_playerXuid(player);
                std::string       world  = hs_worldName(&actor);
                std::string       type;
                std::string       states;
                if (auto const* const placed = hs_itemBlock(item); placed != nullptr) {
                    hs_readBlockInfo(*placed, type, states);
                } else {
                    states = hs_emptyStates;
                    type   = hs_itemTypeName(item);
                }
                // checkBlockPermissions receives the clicked (against) block position and the
                // clicked face. The placed position is the clicked position unless the clicked
                // block is replaceable; otherwise it is one step along the face. The against
                // block is one step opposite the face from the placed position (which is the
                // clicked block in the normal case).
                ::BlockPos placedPos  = pos;
                ::BlockPos againstPos = pos;
                int        dx         = 0;
                int        dy         = 0;
                int        dz         = 0;
                if (hs_faceOffset(face, dx, dy, dz)) {
                    auto const* const clicked = hs_blockAt(self, pos);
                    bool const        replacesClicked =
                        clicked != nullptr && !hs_blockIsAir(*clicked)
                        && hs_canBeBuiltOver(clicked, self, pos);
                    if (!replacesClicked) {
                        placedPos.x += dx;
                        placedPos.y += dy;
                        placedPos.z += dz;
                    }
                    againstPos = placedPos;
                    againstPos.x -= dx;
                    againstPos.y -= dy;
                    againstPos.z -= dz;
                }
                std::string replacedType;
                std::string replacedStates;
                std::string againstType;
                std::string againstStates;
                hs_readBlockSnapshot(self, placedPos, replacedType, replacedStates);
                hs_readBlockSnapshot(self, againstPos, againstType, againstStates);
                HosihikariEvent event{};
                hs_begin(event, hs_event_block_place, player);
                hs_setIdentity(event, name, xuid);
                event.world                 = hs_view(world);
                event.x                     = placedPos.x;
                event.y                     = placedPos.y;
                event.z                     = placedPos.z;
                event.block_type            = hs_view(type);
                event.block_states          = hs_view(states);
                event.face                  = hs_faceId(face);
                event.replaced_x            = placedPos.x;
                event.replaced_y            = placedPos.y;
                event.replaced_z            = placedPos.z;
                event.replaced_block_type   = hs_view(replacedType);
                event.replaced_block_states = hs_view(replacedStates);
                event.against_x             = againstPos.x;
                event.against_y             = againstPos.y;
                event.against_z             = againstPos.z;
                event.against_block_type    = hs_view(againstType);
                event.against_block_states  = hs_view(againstStates);
                std::string const itemType = hs_itemTypeName(item);
                event.item_type = hs_view(itemType);
                hs_invoke(ticket.callback, ticket.user_data, event);
                cancelled = event.action == hs_event_cancel;
            }
        }
    } catch (...) {
    }
    if (cancelled) {
        return false;
    }
    return original(self, actor, pos, face, item, genParticle);
}

// ---------------------------------------------------------------------------- interaction events

::InteractionResult* hs_runUseItemOn(
    ::GameMode*          self,
    ::InteractionResult* result,
    ::ItemStack&         item,
    ::BlockPos const&    at,
    uchar                face,
    ::Vec3 const&        hit,
    ::Block const*       targetBlock,
    hs_useItemOnFn       original
)
{
    if (original == nullptr) {
        if (result != nullptr) {
            *result = ::InteractionResult{::InteractionResult::Result::Fail};
        }
        return result;
    }
    bool const owner = g_useItemOnDepth == 0;
    hs_depthGuard depth{g_useItemOnDepth};
    bool cancelled = false;
    try {
        if (owner) {
            if (auto* const player = ll::memory::dAccess<::Player*>(self, 0x8); player != nullptr) {
                if (auto ticket = hs_admit()) {
                    std::string const name     = hs_playerName(player);
                    std::string const xuid     = hs_playerXuid(player);
                    std::string const world    = hs_worldName(player);
                    ::Block const*    block    = targetBlock;
                    if (block == nullptr || hs_blockIsAir(*block)) {
                        if (auto* const source = hs_blockSourceFor(player); source != nullptr) {
                            if (auto const* const atBlock = hs_blockAt(source, at);
                                atBlock != nullptr && !hs_blockIsAir(*atBlock)) {
                                block = atBlock;
                            }
                        }
                    }
                    bool const  hasBlock = block != nullptr && !hs_blockIsAir(*block);
                    std::string type;
                    std::string states;
                    if (hasBlock) {
                        hs_readBlockInfo(*block, type, states);
                    } else {
                        states = hs_emptyStates;
                    }
                    HosihikariEvent event{};
                    hs_begin(event, hs_event_player_interact, player);
                    hs_setIdentity(event, name, xuid);
                    event.world           = hs_view(world);
                    event.has_block       = hasBlock ? 1 : 0;
                    event.interact_action = hs_interact_right_click_block;
                    event.face            = hs_faceId(face);
                    hs_setClickedPosition(event, at, hit);
                    event.block_states    = hs_view(states);
                    if (hasBlock) {
                        event.x          = at.x;
                        event.y          = at.y;
                        event.z          = at.z;
                        event.block_type = hs_view(type);
                    }
                    std::string const itemType = hs_itemTypeName(item);
                    event.item_type = hs_view(itemType);
                    hs_invoke(ticket.callback, ticket.user_data, event);
                    cancelled = event.action == hs_event_cancel;
                }
            }
        }
    } catch (...) {
    }
    if (cancelled) {
        if (result != nullptr) {
            *result = ::InteractionResult{::InteractionResult::Result::Fail};
        }
        return result;
    }
    return original(self, result, item, at, face, hit, targetBlock);
}

::InteractionResult* hs_useItemOnDetour(
    ::GameMode*          self,
    ::InteractionResult* result,
    ::ItemStack&         item,
    ::BlockPos const&    at,
    uchar                face,
    ::Vec3 const&        hit,
    ::Block const*       targetBlock
)
{
    return hs_runUseItemOn(
        self,
        result,
        item,
        at,
        face,
        hit,
        targetBlock,
        g_useItemOnOriginal.load(std::memory_order_acquire)
    );
}

::InteractionResult* hs_survivalUseItemOnDetour(
    ::GameMode*          self,
    ::InteractionResult* result,
    ::ItemStack&         item,
    ::BlockPos const&    at,
    uchar                face,
    ::Vec3 const&        hit,
    ::Block const*       targetBlock
)
{
    return hs_runUseItemOn(
        self,
        result,
        item,
        at,
        face,
        hit,
        targetBlock,
        g_survivalUseItemOnOriginal.load(std::memory_order_acquire)
    );
}

bool hs_runStartDestroyBlock(
    ::GameMode*             self,
    ::BlockPos const&       pos,
    uchar                   face,
    bool&                   hasDestroyedBlock,
    hs_startDestroyBlockFn original
)
{
    if (original == nullptr) {
        return false;
    }
    bool const owner = g_startDestroyDepth == 0;
    hs_depthGuard depth{g_startDestroyDepth};
    bool cancelled = false;
    try {
        if (owner) {
            if (auto* const player = ll::memory::dAccess<::Player*>(self, 0x8); player != nullptr) {
                if (auto ticket = hs_admit()) {
                    std::string const name  = hs_playerName(player);
                    std::string const xuid  = hs_playerXuid(player);
                    std::string const world = hs_worldName(player);
                    ::Block const*    block = nullptr;
                    if (auto* const source = hs_blockSourceFor(player); source != nullptr) {
                        block = hs_blockAt(source, pos);
                    }
                    bool const  hasBlock = block != nullptr && !hs_blockIsAir(*block);
                    std::string type;
                    std::string states;
                    if (hasBlock) {
                        hs_readBlockInfo(*block, type, states);
                    } else {
                        states = hs_emptyStates;
                    }
                    HosihikariEvent event{};
                    hs_begin(event, hs_event_player_interact, player);
                    hs_setIdentity(event, name, xuid);
                    event.world           = hs_view(world);
                    event.has_block       = hasBlock ? 1 : 0;
                    event.interact_action = hs_interact_left_click_block;
                    event.face            = hs_faceId(face);
                    event.block_states    = hs_view(states);
                    if (hasBlock) {
                        event.x          = pos.x;
                        event.y          = pos.y;
                        event.z          = pos.z;
                        event.block_type = hs_view(type);
                    }
                    std::string const itemType = hs_carriedItemTypeName(player);
                    event.item_type = hs_view(itemType);
                    hs_invoke(ticket.callback, ticket.user_data, event);
                    cancelled = event.action == hs_event_cancel;
                }
            }
        }
    } catch (...) {
    }
    if (cancelled) {
        return false;
    }
    return original(self, pos, face, hasDestroyedBlock);
}

bool hs_startDestroyBlockDetour(::GameMode* self, ::BlockPos const& pos, uchar face, bool& hasDestroyedBlock)
{
    return hs_runStartDestroyBlock(
        self,
        pos,
        face,
        hasDestroyedBlock,
        g_startDestroyOriginal.load(std::memory_order_acquire)
    );
}

bool hs_survivalStartDestroyBlockDetour(
    ::GameMode*       self,
    ::BlockPos const& pos,
    uchar             face,
    bool&             hasDestroyedBlock
)
{
    return hs_runStartDestroyBlock(
        self,
        pos,
        face,
        hasDestroyedBlock,
        g_survivalStartDestroyOriginal.load(std::memory_order_acquire)
    );
}

bool hs_baseUseItemDetour(::GameMode* self, ::ItemStack& item)
{
    auto const original = g_baseUseItemOriginal.load(std::memory_order_acquire);
    if (original == nullptr) {
        return false;
    }
    bool cancelled = false;
    try {
        // Inside a block interaction the click is already reported as RightClickBlock.
        if (g_useItemOnDepth == 0) {
            if (auto* const player = ll::memory::dAccess<::Player*>(self, 0x8); player != nullptr) {
                if (auto ticket = hs_admit()) {
                    std::string const name  = hs_playerName(player);
                    std::string const xuid  = hs_playerXuid(player);
                    std::string const world = hs_worldName(player);
                    HosihikariEvent event{};
                    hs_begin(event, hs_event_player_interact, player);
                    hs_setIdentity(event, name, xuid);
                    event.world           = hs_view(world);
                    event.has_block       = 0;
                    event.interact_action = hs_interact_right_click_air;
                    event.block_states    = hs_emptyStatesView();
                    std::string const itemType = hs_itemTypeName(item);
                    event.item_type = hs_view(itemType);
                    hs_invoke(ticket.callback, ticket.user_data, event);
                    cancelled = event.action == hs_event_cancel;
                }
            }
        }
    } catch (...) {
    }
    if (cancelled) {
        return false;
    }
    return original(self, item);
}

void hs_authInputDetour(void* self, ::NetworkIdentifier const& source, ::PlayerAuthInputPacket const& packet)
{
    auto const original = g_authInputOriginal.load(std::memory_order_acquire);
    if (original == nullptr) {
        return;
    }
    bool forwarded = false;
    auto forward = [&]() {
        forwarded = true;
        original(self, source, packet);
    };
    try {
        using GetInputFn = bool (*)(::PlayerAuthInputPacket const*, ::PlayerAuthInputPacket::InputData);
        auto const getInput = hs_at<GetInputFn>(hs_authInputGetInputRva);
        if (getInput == nullptr
            || !getInput(&packet, ::PlayerAuthInputPacket::InputData::MissedSwing)) {
            forward();
            return;
        }
        if (auto ticket = hs_admit()) {
            auto* const player = hs_playerFor(self, source, packet.mClientSubId);
            if (player != nullptr) {
                std::string const name  = hs_playerName(player);
                std::string const xuid  = hs_playerXuid(player);
                std::string const world = hs_worldName(player);
                HosihikariEvent event{};
                hs_begin(event, hs_event_player_interact, player);
                hs_setIdentity(event, name, xuid);
                event.world           = hs_view(world);
                event.has_block       = 0;
                event.interact_action = hs_interact_left_click_air;
                event.block_states    = hs_emptyStatesView();
                std::string const itemType = hs_carriedItemTypeName(player);
                event.item_type = hs_view(itemType);
                hs_invoke(ticket.callback, ticket.user_data, event);
                if (event.action == hs_event_cancel) {
                    auto& mutablePacket = const_cast<::PlayerAuthInputPacket&>(packet);
                    static_assert(sizeof(mutablePacket.mInputData) == sizeof(std::uint64_t));
                    auto* const bits = reinterpret_cast<std::uint64_t*>(&mutablePacket.mInputData);
                    *bits &= ~(std::uint64_t{1}
                               << static_cast<unsigned>(::PlayerAuthInputPacket::InputData::MissedSwing));
                }
            }
        }
        forward();
    } catch (...) {
        if (!forwarded) {
            try {
                forward();
            } catch (...) {
            }
        }
    }
}

// ---------------------------------------------------------------------------- command event

void hs_executeCommandDetour(::MinecraftCommands const* self, void* result, ::CommandContext& context, bool suppressOutput)
{
    auto const original = g_executeCommandOriginal.load(std::memory_order_acquire);
    ::MCRESULT const cancelled{false, ::MCCATEGORY::Minecraft, 7};
    auto store = [&](::MCRESULT const& value) { std::memcpy(result, &value, sizeof(value)); };
    if (original == nullptr) {
        store(cancelled);
        return;
    }
    bool forwarded = false;
    auto forward = [&]() {
        forwarded = true;
        original(self, result, context, suppressOutput);
    };
    try {
        ::CommandOrigin* origin = context.mOrigin.get();
        if (origin == nullptr) {
            forward();
            return;
        }
        auto const originType = origin->getOriginType();
        if (originType == ::CommandOriginType::DedicatedServer) {
            if (auto ticket = hs_admit()) {
                std::string const name = "Server";
                std::string const sent = context.mCommand;
                std::array<char, hs_rewriteCapacity> rewrite{};
                HosihikariEvent event{};
                hs_begin(event, hs_event_server_command, nullptr);
                event.name    = hs_view(name);
                event.command = hs_view(sent);
                hs_setRewrite(event, rewrite.data(), rewrite.size());
                hs_invoke(ticket.callback, ticket.user_data, event);
                if (event.action == hs_event_cancel) {
                    store(cancelled);
                    return;
                }
                if (event.action == hs_event_rewrite && event.rewrite_size > 0 && event.rewrite_size <= rewrite.size()) {
                    std::string replacement{rewrite.data(), event.rewrite_size};
                    hs_commandScope scope(context, std::move(replacement));
                    forward();
                    return;
                }
            }
            forward();
            return;
        }
        if (originType != ::CommandOriginType::Player) {
            forward();
            return;
        }
        ::Actor* entity = origin->getEntity();
        if (entity == nullptr || !hs_isPlayer(entity)) {
            forward();
            return;
        }
        auto* const player = static_cast<::Player*>(entity);
        if (auto ticket = hs_admit()) {
            std::string const name = hs_playerName(player);
            std::string const xuid = hs_playerXuid(player);
            std::string const sent = context.mCommand;
            std::array<char, hs_rewriteCapacity> rewrite{};
            HosihikariEvent event{};
            hs_begin(event, hs_event_player_command, player);
            hs_setIdentity(event, name, xuid);
            event.command = hs_view(sent);
            hs_setRewrite(event, rewrite.data(), rewrite.size());
            hs_invoke(ticket.callback, ticket.user_data, event);
            if (event.action == hs_event_cancel) {
                store(cancelled);
                return;
            }
            if (event.action == hs_event_rewrite && event.rewrite_size > 0 && event.rewrite_size <= rewrite.size()) {
                std::string replacement{rewrite.data(), event.rewrite_size};
                hs_commandScope scope(context, std::move(replacement));
                forward();
                return;
            }
        }
        forward();
    } catch (...) {
        if (!forwarded) {
            try {
                forward();
                return;
            } catch (...) {
            }
        }
        store(cancelled);
    }
}

// ---------------------------------------------------------------------------- death events

void hs_mobDieDetour(void* self, ::ActorDamageSource const& source)
{
    auto const original = g_mobDieOriginal.load(std::memory_order_acquire);
    if (original == nullptr) {
        return;
    }
    try {
        // Player deaths are published from Player::die; a Mob::$die call on a player is skipped.
        if (!hs_isPlayer(self)) {
            if (auto ticket = hs_admit()) {
                hs_deathFields fields;
                hs_readDeathFields(self, source, fields);
                HosihikariEvent event{};
                hs_begin(event, hs_event_entity_death, nullptr);
                hs_fillDeathEvent(event, nullptr, nullptr, nullptr, fields);
                hs_invoke(ticket.callback, ticket.user_data, event);
            }
        }
    } catch (...) {
    }
    original(self, source);
}

void hs_playerDieDetour(void* self, ::ActorDamageSource const& source)
{
    auto const original = g_playerDieOriginal.load(std::memory_order_acquire);
    if (original == nullptr) {
        return;
    }
    try {
        if (auto ticket = hs_admit()) {
            auto* const       player = static_cast<::Player*>(self);
            std::string const name   = hs_playerName(player);
            std::string const xuid   = hs_playerXuid(player);
            hs_deathFields    fields;
            hs_readDeathFields(self, source, fields);
            if (fields.entityType.empty()) {
                fields.entityType = "minecraft:player";
            }
            try {
                auto const message                 = source.getDeathMessage(name, player);
                fields.deathMessage                = message.first;
                fields.deathMessageParameters      = hs_jsonStringArray(message.second);
            } catch (...) {
                fields.deathMessage.clear();
                fields.deathMessageParameters.clear();
            }
            HosihikariEvent event{};
            hs_begin(event, hs_event_entity_death, player);
            hs_fillDeathEvent(event, player, &name, &xuid, fields);
            hs_invoke(ticket.callback, ticket.user_data, event);
        }
    } catch (...) {
    }
    original(self, source);
}

// ---------------------------------------------------------------------------- item events

bool hs_dropDetour(::Player* self, ::ItemStack const& item, bool randomize)
{
    auto const original = g_dropOriginal.load(std::memory_order_acquire);
    if (original == nullptr) {
        return false;
    }
    bool cancelled = false;
    try {
        if (auto ticket = hs_admit()) {
            std::string const name     = hs_playerName(self);
            std::string const xuid     = hs_playerXuid(self);
            std::string const world    = hs_worldName(self);
            std::string const itemType = hs_itemTypeName(item);
            hs_itemMeta const meta     = hs_readItemMeta(item);
            std::int32_t      x        = 0;
            std::int32_t      y        = 0;
            std::int32_t      z        = 0;
            hs_actorBlockPos(self, x, y, z);
            HosihikariEvent event{};
            hs_begin(event, hs_event_player_drop_item, self);
            hs_setIdentity(event, name, xuid);
            event.world             = hs_view(world);
            event.x                 = x;
            event.y                 = y;
            event.z                 = z;
            event.item_type         = hs_view(itemType);
            event.amount            = static_cast<std::int32_t>(item.mCount);
            event.item_data         = meta.data;
            event.item_slot         = -1;
            event.item_display_name = hs_view(meta.displayName);
            event.item_lore         = hs_view(meta.loreJson);
            hs_invoke(ticket.callback, ticket.user_data, event);
            cancelled = event.action == hs_event_cancel;
        }
    } catch (...) {
    }
    if (cancelled) {
        return false;
    }
    return original(self, item, randomize);
}

bool hs_takeDetour(::Player* self, ::Actor& itemActor, int orgCount, int favoredSlot)
{
    auto const original = g_takeOriginal.load(std::memory_order_acquire);
    if (original == nullptr) {
        return false;
    }
    bool cancelled = false;
    try {
        if (hs_actorTypeName(&itemActor) == "minecraft:item") {
            if (auto ticket = hs_admit()) {
                auto const&       stack    = hs_itemActorAccess::stackOf(static_cast<::ItemActor&>(itemActor));
                std::string const name     = hs_playerName(self);
                std::string const xuid     = hs_playerXuid(self);
                std::string const world    = hs_worldName(self);
                std::string const itemType = hs_itemTypeName(stack);
                hs_itemMeta const meta     = hs_readItemMeta(stack);
                std::int32_t      x        = 0;
                std::int32_t      y        = 0;
                std::int32_t      z        = 0;
                hs_actorBlockPos(self, x, y, z);
                HosihikariEvent event{};
                hs_begin(event, hs_event_player_pickup_item, self);
                hs_setIdentity(event, name, xuid);
                event.world             = hs_view(world);
                event.x                 = x;
                event.y                 = y;
                event.z                 = z;
                event.item_type         = hs_view(itemType);
                event.amount            = orgCount > 0 ? orgCount : static_cast<std::int32_t>(stack.mCount);
                event.item_data         = meta.data;
                event.item_slot         = static_cast<std::int32_t>(favoredSlot);
                event.item_display_name = hs_view(meta.displayName);
                event.item_lore         = hs_view(meta.loreJson);
                hs_invoke(ticket.callback, ticket.user_data, event);
                cancelled = event.action == hs_event_cancel;
            }
        }
    } catch (...) {
    }
    if (cancelled) {
        return false;
    }
    return original(self, itemActor, orgCount, favoredSlot);
}

// ---------------------------------------------------------------------------- entity/explosion events

void* hs_spawnMobDetour(
    void*                              self,
    ::BlockSource&                     source,
    ::ActorDefinitionIdentifier const& identifier,
    ::Actor*                           spawner,
    ::Vec3 const&                      pos,
    bool                               naturalSpawn,
    bool                               surface,
    bool                               fromSpawner
)
{
    auto const original = g_spawnMobOriginal.load(std::memory_order_acquire);
    if (original == nullptr) {
        return nullptr;
    }
    bool cancelled = false;
    try {
        if (auto ticket = hs_admit()) {
            std::string const world      = hs_blockSourceWorldName(&source);
            std::string const entityType = hs_actorIdentifierTypeName(&identifier);
            HosihikariEvent event{};
            hs_begin(event, hs_event_entity_spawn, nullptr);
            event.world       = hs_view(world);
            event.x           = static_cast<std::int32_t>(std::floor(pos.x));
            event.y           = static_cast<std::int32_t>(std::floor(pos.y));
            event.z           = static_cast<std::int32_t>(std::floor(pos.z));
            event.entity_type = hs_view(entityType);
            event.entity_id   = 0; // the mob does not exist yet
            hs_invoke(ticket.callback, ticket.user_data, event);
            cancelled = event.action == hs_event_cancel;
        }
    } catch (...) {
    }
    if (cancelled) {
        return nullptr;
    }
    return original(self, source, identifier, spawner, pos, naturalSpawn, surface, fromSpawner);
}

void hs_actorRemoveDetour(void* self)
{
    auto const original = g_actorRemoveOriginal.load(std::memory_order_acquire);
    if (original == nullptr) {
        return;
    }
    try {
        if (self != nullptr && !hs_isPlayer(self)) {
            if (auto ticket = hs_admit()) {
                std::string const world      = hs_worldName(self);
                std::string const entityType = hs_actorTypeName(self);
                std::int32_t      x          = 0;
                std::int32_t      y          = 0;
                std::int32_t      z          = 0;
                hs_actorBlockPos(self, x, y, z);
                HosihikariEvent event{};
                hs_begin(event, hs_event_entity_remove, nullptr);
                event.world       = hs_view(world);
                event.x           = x;
                event.y           = y;
                event.z           = z;
                event.entity_type = hs_view(entityType);
                event.entity_id   = hs_actorUniqueId(self);
                hs_invoke(ticket.callback, ticket.user_data, event);
            }
        }
    } catch (...) {
    }
    original(self);
}

bool hs_levelExplodeDetour(
    void*             self,
    ::BlockSource&    region,
    ::Actor*          source,
    ::Vec3 const&     pos,
    float             explosionRadius,
    bool              fire,
    bool              breaksBlocks,
    float             maxResistance,
    bool              allowUnderwater
)
{
    auto const original = g_levelExplodeOriginal.load(std::memory_order_acquire);
    if (original == nullptr) {
        return false;
    }
    bool cancelled = false;
    try {
        if (auto ticket = hs_admit()) {
            std::string const world = hs_blockSourceWorldName(&region);
            std::int32_t const x    = static_cast<std::int32_t>(std::floor(pos.x));
            std::int32_t const y    = static_cast<std::int32_t>(std::floor(pos.y));
            std::int32_t const z    = static_cast<std::int32_t>(std::floor(pos.z));
            HosihikariEvent event{};
            std::string       entityType;
            std::string       blockType;
            std::string       blockStates;
            if (source != nullptr) {
                entityType = hs_actorTypeName(source);
                hs_begin(event, hs_event_entity_explode, nullptr);
                event.world       = hs_view(world);
                event.x           = x;
                event.y           = y;
                event.z           = z;
                event.entity_type = hs_view(entityType);
                event.entity_id   = hs_actorUniqueId(source);
            } else {
                ::BlockPos        at{};
                at.x = x;
                at.y = y;
                at.z = z;
                hs_readBlockSnapshot(&region, at, blockType, blockStates);
                if (blockStates.empty()) {
                    blockStates = hs_emptyStates;
                }
                hs_begin(event, hs_event_block_explode, nullptr);
                event.world        = hs_view(world);
                event.x            = x;
                event.y            = y;
                event.z            = z;
                event.block_type   = hs_view(blockType);
                event.block_states = hs_view(blockStates);
                event.entity_id    = 0;
            }
            hs_invoke(ticket.callback, ticket.user_data, event);
            cancelled = event.action == hs_event_cancel;
        }
    } catch (...) {
    }
    if (cancelled) {
        return false;
    }
    return original(
        self,
        region,
        source,
        pos,
        explosionRadius,
        fire,
        breaksBlocks,
        maxResistance,
        allowUnderwater
    );
}

// FacingID offsets: Down 0, Up 1, North 2, South 3, West 4, East 5. The block state stores
// North/South and West/East in the opposite order, so the raw value is mapped before publishing.
std::int32_t hs_mapFacing(std::int32_t raw)
{
    switch (raw) {
    case 0:
        return 0;
    case 1:
        return 1;
    case 2:
        return 3;
    case 3:
        return 2;
    case 4:
        return 5;
    case 5:
        return 4;
    default:
        return -1;
    }
}

std::int32_t hs_oppositeFacing(std::int32_t face)
{
    switch (face) {
    case 0:
        return 1;
    case 1:
        return 0;
    case 2:
        return 3;
    case 3:
        return 2;
    case 4:
        return 5;
    case 5:
        return 4;
    default:
        return -1;
    }
}

::BlockPos hs_offsetBlockPos(::BlockPos const& at, int dx, int dy, int dz)
{
    ::BlockPos pos{};
    pos.x = at.x + dx;
    pos.y = at.y + dy;
    pos.z = at.z + dz;
    return pos;
}

std::int32_t hs_blockDecayClass(::Block const& block)
{
    std::string const& name = hs_blockTypeName(block);
    if (hs_blockHasLeafProperty(block) || name.ends_with("_leaves")) {
        return -2;
    }
    if (name.ends_with("_log") || name.ends_with("_wood")) {
        return 0;
    }
    return -1;
}

// Mirrors the vanilla LeavesBlock::randomTick distance check: leaves with the update bit set and
// no persistent bit decay when no log/wood block sits within four steps; the check buffer stores
// logs as 0, leaves as -2 and everything else as -1, and spreads leaf distances 1..4 outward.
bool hs_shouldLeavesDecay(::BlockSource& region, ::BlockPos const& pos)
{
    ::Block const* const block = hs_blockAt(&region, pos);
    if (block == nullptr) {
        return false;
    }
    bool const updateBit  = hs_blockStateBool(*block, hs_stateUpdateBitRva);
    bool const persistent = hs_blockStateBool(*block, hs_statePersistentBitRva);
    if (!(updateBit && !persistent)) {
        return false;
    }
    constexpr int r  = 4;
    constexpr int r2 = r + 1;
    constexpr int W  = r2 * 2 + 1;
    constexpr int WW = W * W;
    constexpr int WO = W / 2;

    std::int8_t check[W * W * W]{};
    ::AABB const box{
        ::Vec3{
            static_cast<float>(pos.x - r2),
            static_cast<float>(pos.y - r2),
            static_cast<float>(pos.z - r2)
        },
        ::Vec3{
            static_cast<float>(pos.x + r2),
            static_cast<float>(pos.y + r2),
            static_cast<float>(pos.z + r2)
        }
    };
    if (hs_blockSourceHasChunksAt(&region, box, false)) {
        for (int xo = -r; xo <= r; ++xo) {
            for (int yo = -r; yo <= r; ++yo) {
                for (int zo = -r; zo <= r; ++zo) {
                    auto const* const nearby = hs_blockAt(&region, hs_offsetBlockPos(pos, xo, yo, zo));
                    check[(xo + WO) * WW + (yo + WO) * W + (zo + WO)] = static_cast<std::int8_t>(
                        nearby != nullptr ? hs_blockDecayClass(*nearby) : -1
                    );
                }
            }
        }
        for (int i = 1; i <= r; ++i) {
            for (int xo = -r; xo <= r; ++xo) {
                for (int yo = -r; yo <= r; ++yo) {
                    for (int zo = -r; zo <= r; ++zo) {
                        auto const index = (xo + WO) * WW + (yo + WO) * W + (zo + WO);
                        if (check[index] != i - 1) {
                            continue;
                        }
                        auto const grow = [&](int neighbour) {
                            if (check[neighbour] == -2) {
                                check[neighbour] = static_cast<std::int8_t>(i);
                            }
                        };
                        grow((xo + WO - 1) * WW + (yo + WO) * W + (zo + WO));
                        grow((xo + WO + 1) * WW + (yo + WO) * W + (zo + WO));
                        grow((xo + WO) * WW + (yo + WO - 1) * W + (zo + WO));
                        grow((xo + WO) * WW + (yo + WO + 1) * W + (zo + WO));
                        grow((xo + WO) * WW + (yo + WO) * W + (zo + WO - 1));
                        grow((xo + WO) * WW + (yo + WO) * W + (zo + WO + 1));
                    }
                }
            }
        }
    }
    return check[WO * WW + WO * W + WO] < 0;
}

void hs_knockbackDetour(
    void*  self,
    ::Actor* source,
    int    damage,
    float  xd,
    float  zd,
    float  a4,
    float  a5,
    float  a6
)
{
    auto const original = g_knockbackOriginal.load(std::memory_order_acquire);
    if (original == nullptr) {
        return;
    }
    bool called = false;
    try {
        if (self != nullptr) {
            if (auto ticket = hs_admit()) {
                ::Vec3 const before = hs_actorPosDelta(self);
                original(self, source, damage, xd, zd, a4, a5, a6);
                called = true;
                ::Vec3 const after = hs_actorPosDelta(self);

                std::string const world      = hs_worldName(self);
                std::string const entityType = hs_actorTypeName(self);
                std::int32_t      x          = 0;
                std::int32_t      y          = 0;
                std::int32_t      z          = 0;
                hs_actorBlockPos(self, x, y, z);
                std::string sourceType;
                if (source != nullptr) {
                    sourceType = hs_actorTypeName(source);
                }
                HosihikariEvent event{};
                hs_begin(event, hs_event_entity_knockback, nullptr);
                event.world              = hs_view(world);
                event.x                  = x;
                event.y                  = y;
                event.z                  = z;
                event.entity_type        = hs_view(entityType);
                event.entity_id          = hs_actorUniqueId(self);
                event.source_entity_id   = source != nullptr ? hs_actorUniqueId(source) : 0;
                event.source_entity_type = hs_view(sourceType);
                event.knockback_x        = after.x - before.x;
                event.knockback_y        = after.y - before.y;
                event.knockback_z        = after.z - before.z;
                hs_invoke(ticket.callback, ticket.user_data, event);
                if (event.action == hs_event_cancel) {
                    hs_actorSetPosDelta(self, before);
                }
                return;
            }
        }
    } catch (...) {
    }
    if (!called) {
        try {
            original(self, source, damage, xd, zd, a4, a5, a6);
        } catch (...) {
        }
    }
}

void hs_teleportDetour(
    void*           self,
    ::Vec3 const&   pos,
    bool            shouldStopRiding,
    int             cause,
    int             entityType,
    bool            keepVelocity
)
{
    auto const original = g_teleportOriginal.load(std::memory_order_acquire);
    if (original == nullptr) {
        return;
    }
    bool called = false;
    try {
        if (self != nullptr && !hs_isPlayer(self)) {
            if (auto ticket = hs_admit()) {
                std::string const world      = hs_worldName(self);
                std::string const actorType  = hs_actorTypeName(self);
                ::Vec3 const      position   = hs_actorPosition(self);
                ::Vec2 const      rotation   = hs_actorRotation(self);
                std::int32_t      x          = 0;
                std::int32_t      y          = 0;
                std::int32_t      z          = 0;
                hs_actorBlockPos(self, x, y, z);
                HosihikariEvent event{};
                hs_begin(event, hs_event_entity_teleport, nullptr);
                event.world       = hs_view(world);
                event.x           = x;
                event.y           = y;
                event.z           = z;
                event.entity_type = hs_view(actorType);
                event.entity_id   = hs_actorUniqueId(self);
                event.from_x      = position.x;
                event.from_y      = position.y;
                event.from_z      = position.z;
                event.from_yaw    = rotation.y;
                event.from_pitch  = rotation.x;
                event.to_x        = pos.x;
                event.to_y        = pos.y;
                event.to_z        = pos.z;
                event.to_yaw      = rotation.y;
                event.to_pitch    = rotation.x;
                hs_invoke(ticket.callback, ticket.user_data, event);
                if (event.action == hs_event_cancel) {
                    return;
                }
                ::Vec3 const target{event.to_x, event.to_y, event.to_z};
                called = true;
                original(self, target, shouldStopRiding, cause, entityType, keepVelocity);
                return;
            }
        }
    } catch (...) {
    }
    if (!called) {
        try {
            original(self, pos, shouldStopRiding, cause, entityType, keepVelocity);
        } catch (...) {
        }
    }
}

void hs_finishCookingDetour(void* self, ::BlockSource& region, int slot)
{
    auto const original = g_finishCookingOriginal.load(std::memory_order_acquire);
    if (original == nullptr) {
        return;
    }
    bool cancelled = false;
    try {
        if (self != nullptr) {
            if (auto ticket = hs_admit()) {
                ::BlockPos at{};
                if (auto const* const position = hs_blockActorPosition(self); position != nullptr) {
                    at = *position;
                }
                std::string const world = hs_blockSourceWorldName(&region);
                std::string       blockType;
                std::string       blockStates;
                hs_readBlockSnapshot(&region, at, blockType, blockStates);
                if (blockStates.empty()) {
                    blockStates = hs_emptyStates;
                }
                std::string  sourceType;
                std::string  resultType;
                std::int32_t sourceAmount = 0;
                std::int32_t resultAmount = 0;
                void const* const item = hs_campfireCookingItem(self, slot);
                hs_cookItemInfo(item, sourceType, sourceAmount);
                hs_cookResultInfo(region, self, item, resultType, resultAmount);

                HosihikariEvent event{};
                hs_begin(event, hs_event_block_cook, nullptr);
                event.world            = hs_view(world);
                event.x                = at.x;
                event.y                = at.y;
                event.z                = at.z;
                event.block_type       = hs_view(blockType);
                event.block_states     = hs_view(blockStates);
                event.source_item_type = hs_view(sourceType);
                event.result_item_type = hs_view(resultType);
                event.source_amount    = sourceAmount;
                event.result_amount    = resultAmount;
                hs_invoke(ticket.callback, ticket.user_data, event);
                cancelled = event.action == hs_event_cancel;
            }
        }
    } catch (...) {
    }
    if (cancelled) {
        return;
    }
    try {
        original(self, region, slot);
    } catch (...) {
    }
}

// PistonBlockActor field offsets in 1.21.3 (from PistonBlockActor::tick): mProgress +0xcc,
// mLastProgress +0xd0, mOldState +0xd6, mState +0xd7, mNewState +0xd8. The cancellable sentinels
// 4 (extend cancelled) and 5 (retract cancelled) are the ones Endstone uses; the reset branches
// above restore mNewState once the redstone input flips back.
constexpr std::size_t   hs_pistonStateOffset    = 0xd7;
constexpr std::size_t   hs_pistonNewStateOffset = 0xd8;
constexpr unsigned char hs_pistonStateRetracted = 0;
constexpr unsigned char hs_pistonStateExpanded  = 2;
constexpr unsigned char hs_pistonExtendCancelled = 4;
constexpr unsigned char hs_pistonRetractCancelled = 5;

void hs_pistonTickDetour(void* self, ::BlockSource& region)
{
    auto const original = g_pistonTickOriginal.load(std::memory_order_acquire);
    if (original == nullptr) {
        return;
    }
    try {
        if (self != nullptr) {
            auto* const bytes = static_cast<unsigned char*>(self);
            bool extending  = false;
            bool retracting = false;
            try {
                void* const dimension = hs_blockSourceDimension(&region);
                if (dimension != nullptr && hs_dimensionIsRedstoneTick(dimension)) {
                    void* const circuit = hs_dimensionCircuitSystem(dimension);
                    int const   strength =
                        hs_circuitStrength(circuit, hs_blockActorPosition(self));
                    if (strength != -1) {
                        unsigned char const state    = bytes[hs_pistonStateOffset];
                        unsigned char const newState = bytes[hs_pistonNewStateOffset];
                        if (strength <= 0) {
                            if (state == hs_pistonStateExpanded && newState == hs_pistonStateExpanded) {
                                retracting = true;
                            } else if (
                                state == hs_pistonStateRetracted && newState == hs_pistonExtendCancelled
                            ) {
                                bytes[hs_pistonNewStateOffset] = hs_pistonStateRetracted;
                            }
                        } else {
                            if (state == hs_pistonStateRetracted && newState == hs_pistonStateRetracted) {
                                extending = true;
                            } else if (
                                state == hs_pistonStateExpanded && newState == hs_pistonRetractCancelled
                            ) {
                                bytes[hs_pistonNewStateOffset] = hs_pistonStateExpanded;
                            }
                        }
                    }
                }
            } catch (...) {
            }
            if (extending || retracting) {
                if (auto ticket = hs_admit()) {
                    ::BlockPos at{};
                    if (auto const* const position = hs_blockActorPosition(self); position != nullptr) {
                        at = *position;
                    }
                    std::string const world = hs_blockSourceWorldName(&region);
                    std::string       blockType;
                    std::string       blockStates;
                    hs_readBlockSnapshot(&region, at, blockType, blockStates);
                    if (blockStates.empty()) {
                        blockStates = hs_emptyStates;
                    }
                    std::int32_t direction = -1;
                    if (auto const* const block = hs_blockAt(&region, at); block != nullptr) {
                        direction = hs_mapFacing(hs_blockFacingDirection(*block));
                    }
                    if (retracting) {
                        direction = hs_oppositeFacing(direction);
                    }
                    HosihikariEvent event{};
                    hs_begin(
                        event,
                        extending ? hs_event_block_piston_extend : hs_event_block_piston_retract,
                        nullptr
                    );
                    event.world        = hs_view(world);
                    event.x            = at.x;
                    event.y            = at.y;
                    event.z            = at.z;
                    event.block_type   = hs_view(blockType);
                    event.block_states = hs_view(blockStates);
                    event.direction    = direction;
                    hs_invoke(ticket.callback, ticket.user_data, event);
                    if (event.action == hs_event_cancel) {
                        bytes[hs_pistonNewStateOffset] =
                            extending ? hs_pistonExtendCancelled : hs_pistonRetractCancelled;
                    }
                }
            }
        }
    } catch (...) {
    }
    try {
        original(self, region);
    } catch (...) {
    }
}

void hs_leavesRandomTickDetour(
    void const*      self,
    ::BlockSource&   region,
    ::BlockPos const& pos,
    void*            random
)
{
    auto const original = g_leavesRandomTickOriginal.load(std::memory_order_acquire);
    if (original == nullptr) {
        return;
    }
    bool cancelled = false;
    try {
        if (auto ticket = hs_admit()) {
            if (hs_shouldLeavesDecay(region, pos)) {
                std::string const world = hs_blockSourceWorldName(&region);
                std::string       blockType;
                std::string       blockStates;
                hs_readBlockSnapshot(&region, pos, blockType, blockStates);
                if (blockStates.empty()) {
                    blockStates = hs_emptyStates;
                }
                HosihikariEvent event{};
                hs_begin(event, hs_event_leaves_decay, nullptr);
                event.world        = hs_view(world);
                event.x            = pos.x;
                event.y            = pos.y;
                event.z            = pos.z;
                event.block_type   = hs_view(blockType);
                event.block_states = hs_view(blockStates);
                hs_invoke(ticket.callback, ticket.user_data, event);
                cancelled = event.action == hs_event_cancel;
            }
        }
    } catch (...) {
    }
    if (cancelled) {
        return;
    }
    try {
        original(self, region, pos, random);
    } catch (...) {
    }
}

// ---------------------------------------------------------------------------- world events

struct hs_weatherChangedEvent {
    std::uint8_t is_raining;
    std::uint8_t is_lightning;
    std::uint8_t will_be_raining;
    std::uint8_t will_be_lightning;
    std::int32_t rain_time;
    std::int32_t lightning_time;
};
static_assert(sizeof(hs_weatherChangedEvent) == 12, "LevelWeatherChangedEvent layout changed");
static_assert(offsetof(hs_weatherChangedEvent, will_be_raining) == 2, "will_be_raining offset changed");
static_assert(offsetof(hs_weatherChangedEvent, will_be_lightning) == 3, "will_be_lightning offset changed");

// EventRef<MutableLevelGameplayEvent<CoordinatorResult>>: offset 0 holds the payload pointer
// unless byte 0x10 marks an inline payload; the two weather callers use the pointer form.
hs_weatherChangedEvent* hs_weatherEventPayload(void const* eventRef)
{
    if (eventRef == nullptr) {
        return nullptr;
    }
    auto const* raw = static_cast<std::uint8_t const*>(eventRef);
    if (raw[0x10] != 0) {
        return reinterpret_cast<hs_weatherChangedEvent*>(const_cast<std::uint8_t*>(raw));
    }
    return reinterpret_cast<hs_weatherChangedEvent*>(*reinterpret_cast<void* const*>(raw));
}

void hs_fireWeatherChange(
    std::int32_t   kind,
    std::uint8_t   current,
    std::uint8_t&  target,
    std::string const& world
)
{
    if (current == target) {
        return;
    }
    if (auto ticket = hs_admit()) {
        HosihikariEvent event{};
        hs_begin(event, kind, nullptr);
        event.world = hs_view(world);
        event.state = target != 0 ? 1 : 0;
        hs_invoke(ticket.callback, ticket.user_data, event);
        if (event.action == hs_event_cancel) {
            target = current;
        }
    }
}

std::int32_t hs_levelSendEventDetour(void* self, void* eventRef)
{
    auto const original = g_levelSendEventOriginal.load(std::memory_order_acquire);
    if (original == nullptr) {
        return 0;
    }
    try {
        if (auto* const payload = hs_weatherEventPayload(eventRef); payload != nullptr) {
            std::string const world = hs_dimensionName(0);
            hs_fireWeatherChange(
                hs_event_weather_change,
                payload->is_raining,
                payload->will_be_raining,
                world
            );
            hs_fireWeatherChange(
                hs_event_thunder_change,
                payload->is_lightning,
                payload->will_be_lightning,
                world
            );
        }
    } catch (...) {
    }
    return original(self, eventRef);
}

constexpr std::uint8_t hs_chunkStateLoaded = 9;

void hs_chunkLoadedDetour(void* self, void* source, void* chunk)
{
    auto const original = g_chunkLoadedOriginal.load(std::memory_order_acquire);
    if (original == nullptr) {
        return;
    }
    try {
        if (hs_levelChunkState(chunk) >= hs_chunkStateLoaded) {
            if (auto ticket = hs_admit()) {
                std::string const world = hs_levelChunkWorldName(chunk);
                std::int32_t      x     = 0;
                std::int32_t      z     = 0;
                hs_levelChunkCoords(chunk, x, z);
                HosihikariEvent event{};
                hs_begin(event, hs_event_chunk_load, nullptr);
                event.world = hs_view(world);
                event.x     = x;
                event.z     = z;
                hs_invoke(ticket.callback, ticket.user_data, event);
            }
        }
    } catch (...) {
    }
    try {
        original(self, source, chunk);
    } catch (...) {
    }
}

void hs_chunkDiscardedDetour(void* self, void* chunk)
{
    auto const original = g_chunkDiscardedOriginal.load(std::memory_order_acquire);
    if (original == nullptr) {
        return;
    }
    try {
        if (auto ticket = hs_admit()) {
            std::string const world = hs_levelChunkWorldName(chunk);
            std::int32_t      x     = 0;
            std::int32_t      z     = 0;
            hs_levelChunkCoords(chunk, x, z);
            HosihikariEvent event{};
            hs_begin(event, hs_event_chunk_unload, nullptr);
            event.world = hs_view(world);
            event.x     = x;
            event.z     = z;
            hs_invoke(ticket.callback, ticket.user_data, event);
        }
    } catch (...) {
    }
    try {
        original(self, chunk);
    } catch (...) {
    }
}

void hs_serverThreadStartedDetour(void* self, void* instance)
{
    auto const original = g_serverThreadStartedOriginal.load(std::memory_order_acquire);
    if (original == nullptr) {
        return;
    }
    try {
        if (auto ticket = hs_admit()) {
            HosihikariEvent event{};
            hs_begin(event, hs_event_server_load, nullptr);
            hs_invoke(ticket.callback, ticket.user_data, event);
        }
    } catch (...) {
    }
    try {
        original(self, instance);
    } catch (...) {
    }
}

// ---------------------------------------------------------------------------- install state

enum hs_hookIndex : int {
    hs_hook_join = 0,
    hs_hook_leave,
    hs_hook_chat,
    hs_hook_authInput,
    hs_hook_playerWillDestroy,
    hs_hook_checkBlockPermissions,
    hs_hook_useItemOn,
    hs_hook_survivalUseItemOn,
    hs_hook_startDestroyBlock,
    hs_hook_survivalStartDestroyBlock,
    hs_hook_baseUseItem,
    hs_hook_executeCommand,
    hs_hook_mobDie,
    hs_hook_playerDie,
    hs_hook_playerDrop,
    hs_hook_playerTake,
    hs_hook_spawnMob,
    hs_hook_actorRemove,
    hs_hook_levelExplode,
    hs_hook_knockback,
    hs_hook_teleport,
    hs_hook_finishCooking,
    hs_hook_pistonTick,
    hs_hook_leavesRandomTick,
    hs_hook_levelSendEvent,
    hs_hook_chunkLoaded,
    hs_hook_chunkDiscarded,
    hs_hook_serverThreadStarted,
    hs_hook_count
};

struct hs_hookTarget {
    std::uintptr_t rva;
    void*          detour;
};

hs_hookTarget const g_hookTargets[hs_hook_count] = {
    {hs_joinRva, reinterpret_cast<void*>(&hs_joinDetour)},
    {hs_leaveRva, reinterpret_cast<void*>(&hs_leaveDetour)},
    {hs_chatRva, reinterpret_cast<void*>(&hs_chatDetour)},
    {hs_authInputRva, reinterpret_cast<void*>(&hs_authInputDetour)},
    {hs_playerWillDestroyRva, reinterpret_cast<void*>(&hs_playerWillDestroyDetour)},
    {hs_checkBlockPermissionsRva, reinterpret_cast<void*>(&hs_checkBlockPermissionsDetour)},
    {hs_useItemOnRva, reinterpret_cast<void*>(&hs_useItemOnDetour)},
    {hs_survivalUseItemOnRva, reinterpret_cast<void*>(&hs_survivalUseItemOnDetour)},
    {hs_startDestroyBlockRva, reinterpret_cast<void*>(&hs_startDestroyBlockDetour)},
    {hs_survivalStartDestroyBlockRva, reinterpret_cast<void*>(&hs_survivalStartDestroyBlockDetour)},
    {hs_baseUseItemRva, reinterpret_cast<void*>(&hs_baseUseItemDetour)},
    {hs_executeCommandRva, reinterpret_cast<void*>(&hs_executeCommandDetour)},
    {hs_mobDieRva, reinterpret_cast<void*>(&hs_mobDieDetour)},
    {hs_playerDieRva, reinterpret_cast<void*>(&hs_playerDieDetour)},
    {hs_playerDropRva, reinterpret_cast<void*>(&hs_dropDetour)},
    {hs_playerTakeRva, reinterpret_cast<void*>(&hs_takeDetour)},
    {hs_spawnerSpawnMobRva, reinterpret_cast<void*>(&hs_spawnMobDetour)},
    {hs_actorRemoveRva, reinterpret_cast<void*>(&hs_actorRemoveDetour)},
    {hs_levelExplodeRva, reinterpret_cast<void*>(&hs_levelExplodeDetour)},
    {hs_knockbackRva, reinterpret_cast<void*>(&hs_knockbackDetour)},
    {hs_teleportToRva, reinterpret_cast<void*>(&hs_teleportDetour)},
    {hs_finishCookingRva, reinterpret_cast<void*>(&hs_finishCookingDetour)},
    {hs_pistonTickRva, reinterpret_cast<void*>(&hs_pistonTickDetour)},
    {hs_leavesRandomTickRva, reinterpret_cast<void*>(&hs_leavesRandomTickDetour)},
    {hs_levelSendEventRva, reinterpret_cast<void*>(&hs_levelSendEventDetour)},
    {hs_chunkLoadedRva, reinterpret_cast<void*>(&hs_chunkLoadedDetour)},
    {hs_chunkDiscardedRva, reinterpret_cast<void*>(&hs_chunkDiscardedDetour)},
    {hs_serverThreadStartedRva, reinterpret_cast<void*>(&hs_serverThreadStartedDetour)},
};

std::mutex g_installMutex;
void*      g_hookHandles[hs_hook_count] = {};

void hs_storeOriginal(int index, void* original)
{
    switch (index) {
    case hs_hook_join:
        g_joinOriginal.store(reinterpret_cast<hs_joinFn>(original), std::memory_order_release);
        break;
    case hs_hook_leave:
        g_leaveOriginal.store(reinterpret_cast<hs_leaveFn>(original), std::memory_order_release);
        break;
    case hs_hook_chat:
        g_chatOriginal.store(reinterpret_cast<hs_chatFn>(original), std::memory_order_release);
        break;
    case hs_hook_authInput:
        g_authInputOriginal.store(reinterpret_cast<hs_authInputFn>(original), std::memory_order_release);
        break;
    case hs_hook_playerWillDestroy:
        g_playerWillDestroyOriginal.store(
            reinterpret_cast<hs_playerWillDestroyFn>(original),
            std::memory_order_release
        );
        break;
    case hs_hook_checkBlockPermissions:
        g_checkBlockPermissionsOriginal.store(
            reinterpret_cast<hs_checkBlockPermissionsFn>(original),
            std::memory_order_release
        );
        break;
    case hs_hook_useItemOn:
        g_useItemOnOriginal.store(reinterpret_cast<hs_useItemOnFn>(original), std::memory_order_release);
        break;
    case hs_hook_survivalUseItemOn:
        g_survivalUseItemOnOriginal.store(reinterpret_cast<hs_useItemOnFn>(original), std::memory_order_release);
        break;
    case hs_hook_startDestroyBlock:
        g_startDestroyOriginal.store(
            reinterpret_cast<hs_startDestroyBlockFn>(original),
            std::memory_order_release
        );
        break;
    case hs_hook_survivalStartDestroyBlock:
        g_survivalStartDestroyOriginal.store(
            reinterpret_cast<hs_startDestroyBlockFn>(original),
            std::memory_order_release
        );
        break;
    case hs_hook_baseUseItem:
        g_baseUseItemOriginal.store(reinterpret_cast<hs_baseUseItemFn>(original), std::memory_order_release);
        break;
    case hs_hook_executeCommand:
        g_executeCommandOriginal.store(reinterpret_cast<hs_executeCommandFn>(original), std::memory_order_release);
        break;
    case hs_hook_mobDie:
        g_mobDieOriginal.store(reinterpret_cast<hs_dieFn>(original), std::memory_order_release);
        break;
    case hs_hook_playerDie:
        g_playerDieOriginal.store(reinterpret_cast<hs_dieFn>(original), std::memory_order_release);
        break;
    case hs_hook_playerDrop:
        g_dropOriginal.store(reinterpret_cast<hs_dropFn>(original), std::memory_order_release);
        break;
    case hs_hook_playerTake:
        g_takeOriginal.store(reinterpret_cast<hs_takeFn>(original), std::memory_order_release);
        break;
    case hs_hook_spawnMob:
        g_spawnMobOriginal.store(reinterpret_cast<hs_spawnMobFn>(original), std::memory_order_release);
        break;
    case hs_hook_actorRemove:
        g_actorRemoveOriginal.store(reinterpret_cast<hs_actorRemoveFn>(original), std::memory_order_release);
        break;
    case hs_hook_levelExplode:
        g_levelExplodeOriginal.store(reinterpret_cast<hs_levelExplodeFn>(original), std::memory_order_release);
        break;
    case hs_hook_knockback:
        g_knockbackOriginal.store(reinterpret_cast<hs_knockbackFn>(original), std::memory_order_release);
        break;
    case hs_hook_teleport:
        g_teleportOriginal.store(reinterpret_cast<hs_teleportFn>(original), std::memory_order_release);
        break;
    case hs_hook_finishCooking:
        g_finishCookingOriginal.store(
            reinterpret_cast<hs_finishCookingFn>(original),
            std::memory_order_release
        );
        break;
    case hs_hook_pistonTick:
        g_pistonTickOriginal.store(reinterpret_cast<hs_pistonTickFn>(original), std::memory_order_release);
        break;
    case hs_hook_leavesRandomTick:
        g_leavesRandomTickOriginal.store(
            reinterpret_cast<hs_leavesRandomTickFn>(original),
            std::memory_order_release
        );
        break;
    case hs_hook_levelSendEvent:
        g_levelSendEventOriginal.store(
            reinterpret_cast<hs_levelSendEventFn>(original),
            std::memory_order_release
        );
        break;
    case hs_hook_chunkLoaded:
        g_chunkLoadedOriginal.store(reinterpret_cast<hs_chunkLoadedFn>(original), std::memory_order_release);
        break;
    case hs_hook_chunkDiscarded:
        g_chunkDiscardedOriginal.store(reinterpret_cast<hs_chunkDiscardedFn>(original), std::memory_order_release);
        break;
    case hs_hook_serverThreadStarted:
        g_serverThreadStartedOriginal.store(
            reinterpret_cast<hs_serverThreadStartedFn>(original),
            std::memory_order_release
        );
        break;
    default:
        break;
    }
}

}  // namespace

extern "C" {

HOSIHIKARI_SHIM_EXPORT int hosihikari_bedrock_event_attach(void* callback, void* user_data) noexcept
{
    try {
        if (callback == nullptr) {
            setLastError("event callback is null");
            return -1;
        }
        std::lock_guard installLock{g_installMutex};
        {
            std::lock_guard stateLock{g_stateMutex};
            if (g_accepting.load(std::memory_order_acquire)) {
                if (reinterpret_cast<void*>(g_callback) == callback && g_userData == user_data) {
                    return 0;
                }
                setLastError("event hooks are already attached to another owner");
                return -2;
            }
        }
        auto const base = hosihikari::inline_hook::module_base();
        if (base == 0) {
            setLastError("bedrock_server is not loaded");
            return -3;
        }

        auto rollback = [&](int count) {
            for (int index = 0; index < count; ++index) {
                if (g_hookHandles[index] != nullptr) {
                    hosihikari_bedrock_hook_unhook(g_hookHandles[index], 0);
                    g_hookHandles[index] = nullptr;
                }
            }
        };

        void* originals[hs_hook_count] = {};
        for (int index = 0; index < hs_hook_count; ++index) {
            // Some targets are Windows-only in the address table; a zero RVA leaves the slot empty.
            if (g_hookTargets[index].rva == 0) {
                g_hookHandles[index] = nullptr;
                continue;
            }
            if (hosihikari_bedrock_hook_prepare(
                    reinterpret_cast<void*>(base + g_hookTargets[index].rva),
                    g_hookTargets[index].detour,
                    0,
                    1,
                    &g_hookHandles[index],
                    &originals[index]
                )
                != 0) {
                rollback(index);
                return -4;
            }
        }

        // The detours may run as soon as their target is patched, so the trampoline slots are
        // published before the first commit.
        for (int index = 0; index < hs_hook_count; ++index) {
            hs_storeOriginal(index, originals[index]);
        }

        for (int index = 0; index < hs_hook_count; ++index) {
            if (g_hookHandles[index] == nullptr) {
                continue;
            }
            if (hosihikari_bedrock_hook_commit(g_hookHandles[index]) != 0) {
                rollback(hs_hook_count);
                return -5;
            }
        }

        {
            std::lock_guard stateLock{g_stateMutex};
            g_callback  = reinterpret_cast<HosihikariEventCallback>(callback);
            g_userData  = user_data;
            g_accepting.store(true, std::memory_order_release);
        }
        return 0;
    } catch (std::exception const& error) {
        setLastError(error.what());
        return -1;
    } catch (...) {
        setLastError("unknown native exception");
        return -1;
    }
}

HOSIHIKARI_SHIM_EXPORT void hosihikari_bedrock_event_detach() noexcept
{
    try {
        std::lock_guard installLock{g_installMutex};
        bool active = false;
        {
            std::lock_guard stateLock{g_stateMutex};
            active = g_accepting.exchange(false, std::memory_order_acq_rel);
        }
        if (!active) {
            return;
        }
        for (int index = hs_hook_count - 1; index >= 0; --index) {
            if (g_hookHandles[index] != nullptr) {
                hosihikari_bedrock_hook_unhook(g_hookHandles[index], 1);
                g_hookHandles[index] = nullptr;
            }
        }
        // A detach requested from inside a callback cannot wait for itself; the gate is closed,
        // so no further admission happens and the callback finishes normally.
        if (g_callbackDepth == 0) {
            std::unique_lock stateLock{g_stateMutex};
            if (!g_stateCv.wait_for(
                    stateLock,
                    std::chrono::seconds(2),
                    [] { return g_inflight.load(std::memory_order_acquire) == 0; }
                )) {
                setLastError("event callbacks did not drain");
            }
        }
        {
            std::lock_guard stateLock{g_stateMutex};
            g_callback = nullptr;
            g_userData = nullptr;
        }
        {
            std::lock_guard joinLock{g_joinMutex};
            g_joined.clear();
        }
    } catch (std::exception const& error) {
        setLastError(error.what());
    } catch (...) {
        setLastError("unknown native exception");
    }
}

HOSIHIKARI_SHIM_EXPORT const char* hosihikari_bedrock_event_last_error() noexcept
{
    return lastError();
}

}  // extern "C"
