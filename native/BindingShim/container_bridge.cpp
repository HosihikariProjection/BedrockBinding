// Container transaction bridge for the Bedrock surface (1.21.3.01).
//
// The 1.21.3 server has no public container transaction event. A detour over the server's
// InventoryTransaction::executeFull (pinned RVA from the generated 1.21.3 table) reports the
// container-side actions before the transaction runs (version 4, one transaction record) and,
// after a successful execution, one version 3 record per net stack change. The version 4
// callback may cancel the whole transaction (the detour then returns
// InventoryTransactionError::ApiDenied without running the original function) or rewrite
// individual change quantities before the original function runs.
//
// The record layouts and semantics mirror the Endstone container bridge. Two 1.21.3 layout
// differences are handled here:
//   - InventoryTransaction::actions is the first member (offset 0x0) and InventoryAction exposes
//     mSource/mSlot/mFromItem/mToItem publicly instead of accessors.
//   - The open container manager fields are at different offsets than 26.60.14. They were read
//     from the 1.21.3 image: Player::getContainerManager reads the shared_ptr at Player+0x750;
//     ContainerManagerModel::getPlayer returns [this+0x8]; getContainerId returns the signed
//     byte at +0x28; getContainerType returns the signed byte at +0x29; ContainerManagerModel::
//     postInit calls the virtual _postInit (vtable slot 17) and copies its 40-byte
//     ContainerScreenContext result into manager+0x70. ContainerScreenContext is {Player* at
//     +0x0, screen container type int8 at +0x8, variant storage at +0x10, variant index int8 at
//     +0x20}; index 2 is BlockPos (tryGetBlockActorPos checks it) and the BlockPos x/y/z are the
//     first 12 bytes of the variant storage.
//
// Coordinates and container type come from the player's open container manager. Both the
// manager's player back-pointer and the screen context's player pointer must match the
// transaction's player before the layout is trusted; otherwise the event still fires with
// has_block = 0 and 0,0,0.
//
// Single owner: attach fails while another callback owns the hook. Detach closes an admission
// gate, removes the hook, then waits (bounded) for in-flight callbacks to drain before clearing
// the callback slot.

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <limits>
#include <mutex>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>
#include <vector>

#include "container_bridge.h"
#include "hook_bridge.h"

#include "mc/nbt/CompoundTag.h"
#include "mc/nbt/CompoundTagVariant.h"
#include "mc/nbt/ListTag.h"
#include "mc/nbt/StringTag.h"
#include "mc/world/actor/player/Player.h"
#include "mc/world/inventory/transaction/InventoryTransaction.h"
#include "mc/world/item/ItemStackBase.h"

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

#if defined(_WIN32)
constexpr std::uintptr_t hs_executeFullRva = 29169776; // ?executeFull@InventoryTransaction@@QEBA?AW4InventoryTransactionError@@AEAVPlayer@@_N@Z
constexpr std::uintptr_t hs_itemStackGetItemRva = 28709744; // ?getItem@ItemStackBase@@QEBAPEBVItem@@XZ
constexpr std::uintptr_t hs_itemStackIsNullRva = 28725216; // ?isNull@ItemStackBase@@QEBA_NXZ
constexpr std::uintptr_t hs_itemSerializedNameRva = 30074032; // ?getSerializedName@Item@@QEBA?AV?$basic_string@...@@XZ
constexpr std::uintptr_t hs_stringDtorRva = 753360; // ??1?$basic_string@DU?$char_traits@D@std@@V?$allocator@D@2@@std@@QEAA@XZ
constexpr std::uintptr_t hs_getXuidRva = 27131264; // ?getXuid@Player@@UEBA?AV?$basic_string@...@@XZ
constexpr std::uintptr_t hs_actorDimensionIdRva = 26943312; // ?getDimensionId@Actor@@QEBA?AV?$AutomaticID@VDimension@@H@@XZ
#else
constexpr std::uintptr_t hs_executeFullRva = 120373216; // _ZNK20InventoryTransaction11executeFullER6Playerb
constexpr std::uintptr_t hs_itemStackGetItemRva = 120102288;
constexpr std::uintptr_t hs_itemStackIsNullRva = 120127824;
constexpr std::uintptr_t hs_itemSerializedNameRva = 119355968;
constexpr std::uintptr_t hs_stringDtorRva = 48289152;
constexpr std::uintptr_t hs_getXuidRva = 109759584;
constexpr std::uintptr_t hs_actorDimensionIdRva = 110234624;
#endif

// The 1.21.3 layouts recovered from the shipped image (see the header comment).
constexpr std::size_t hs_playerContainerManagerOffset = 0x750;
constexpr std::size_t hs_managerPlayerOffset = 0x8;
constexpr std::size_t hs_managerContainerIdOffset = 0x28;
constexpr std::size_t hs_managerContainerTypeOffset = 0x29;
constexpr std::size_t hs_managerScreenOffset = 0x70;

struct HsContainerScreenContext {
    ::Player*    player;
    std::int8_t  screenContainerType;
    std::uint8_t padding0[7];
    std::uint8_t ownerStorage[16];
    std::uint8_t ownerIndex;
    std::uint8_t padding1[7];
};

struct HsContainerManagerModel {
    void*                     vptr;
    ::Player*                 player;
    std::uint8_t              padding0[0x18];
    std::int8_t               containerId;
    std::int8_t               containerType;
    std::uint8_t              padding1[0x46];
    HsContainerScreenContext  screen;
};

static_assert(sizeof(HsContainerScreenContext) == 40, "ContainerScreenContext layout changed");
static_assert(offsetof(HsContainerScreenContext, player) == 0x0, "screen player offset");
static_assert(offsetof(HsContainerScreenContext, screenContainerType) == 0x8, "screen type offset");
static_assert(offsetof(HsContainerScreenContext, ownerStorage) == 0x10, "screen owner offset");
static_assert(offsetof(HsContainerScreenContext, ownerIndex) == 0x20, "screen owner index offset");
static_assert(offsetof(HsContainerManagerModel, player) == hs_managerPlayerOffset, "manager player offset");
static_assert(offsetof(HsContainerManagerModel, containerId) == hs_managerContainerIdOffset, "manager id offset");
static_assert(offsetof(HsContainerManagerModel, containerType) == hs_managerContainerTypeOffset, "manager type offset");
static_assert(offsetof(HsContainerManagerModel, screen) == hs_managerScreenOffset, "manager screen offset");

static_assert(sizeof(HosihikariContainerEvent) == 160, "HosihikariContainerEvent layout changed");
static_assert(offsetof(HosihikariContainerEvent, player) == 8, "player offset");
static_assert(offsetof(HosihikariContainerEvent, player_name) == 16, "player_name offset");
static_assert(offsetof(HosihikariContainerEvent, player_xuid) == 32, "player_xuid offset");
static_assert(offsetof(HosihikariContainerEvent, world) == 48, "world offset");
static_assert(offsetof(HosihikariContainerEvent, item_type) == 64, "item_type offset");
static_assert(offsetof(HosihikariContainerEvent, container_id) == 80, "container_id offset");
static_assert(offsetof(HosihikariContainerEvent, container_type) == 84, "container_type offset");
static_assert(offsetof(HosihikariContainerEvent, x) == 88, "x offset");
static_assert(offsetof(HosihikariContainerEvent, has_block) == 100, "has_block offset");
static_assert(offsetof(HosihikariContainerEvent, amount) == 104, "amount offset");
static_assert(offsetof(HosihikariContainerEvent, action) == 108, "action offset");
static_assert(offsetof(HosihikariContainerEvent, slot) == 112, "slot offset");
static_assert(offsetof(HosihikariContainerEvent, player_slot) == 116, "player_slot offset");
static_assert(offsetof(HosihikariContainerEvent, item_data) == 120, "item_data offset");
static_assert(offsetof(HosihikariContainerEvent, item_display_name) == 128, "item_display_name offset");
static_assert(offsetof(HosihikariContainerEvent, item_lore) == 144, "item_lore offset");

static_assert(sizeof(HosihikariContainerTransactionChange) == 80, "HosihikariContainerTransactionChange layout changed");
static_assert(offsetof(HosihikariContainerTransactionChange, slot) == 0, "change slot offset");
static_assert(offsetof(HosihikariContainerTransactionChange, player_slot) == 4, "change player_slot offset");
static_assert(offsetof(HosihikariContainerTransactionChange, amount) == 8, "change amount offset");
static_assert(offsetof(HosihikariContainerTransactionChange, action) == 12, "change action offset");
static_assert(offsetof(HosihikariContainerTransactionChange, item_data) == 16, "change item_data offset");
static_assert(offsetof(HosihikariContainerTransactionChange, write_amount) == 20, "change write_amount offset");
static_assert(offsetof(HosihikariContainerTransactionChange, reserved) == 24, "change reserved offset");
static_assert(offsetof(HosihikariContainerTransactionChange, pad) == 28, "change pad offset");
static_assert(offsetof(HosihikariContainerTransactionChange, item_type) == 32, "change item_type offset");
static_assert(offsetof(HosihikariContainerTransactionChange, item_display_name) == 48, "change display offset");
static_assert(offsetof(HosihikariContainerTransactionChange, item_lore) == 64, "change lore offset");
static_assert(sizeof(HosihikariContainerTransactionEvent) == 104, "HosihikariContainerTransactionEvent layout changed");
static_assert(offsetof(HosihikariContainerTransactionEvent, size) == 0, "transaction size offset");
static_assert(offsetof(HosihikariContainerTransactionEvent, version) == 4, "transaction version offset");
static_assert(offsetof(HosihikariContainerTransactionEvent, player) == 8, "transaction player offset");
static_assert(offsetof(HosihikariContainerTransactionEvent, player_name) == 16, "transaction player_name offset");
static_assert(offsetof(HosihikariContainerTransactionEvent, player_xuid) == 32, "transaction player_xuid offset");
static_assert(offsetof(HosihikariContainerTransactionEvent, world) == 48, "transaction world offset");
static_assert(offsetof(HosihikariContainerTransactionEvent, x) == 64, "transaction x offset");
static_assert(offsetof(HosihikariContainerTransactionEvent, has_block) == 76, "transaction has_block offset");
static_assert(offsetof(HosihikariContainerTransactionEvent, container_id) == 80, "transaction container_id offset");
static_assert(offsetof(HosihikariContainerTransactionEvent, container_type) == 84, "transaction container_type offset");
static_assert(offsetof(HosihikariContainerTransactionEvent, change_count) == 88, "transaction change_count offset");
static_assert(offsetof(HosihikariContainerTransactionEvent, cancel) == 92, "transaction cancel offset");
static_assert(offsetof(HosihikariContainerTransactionEvent, changes) == 96, "transaction changes offset");

// ---------------------------------------------------------------------------- callback gate

std::mutex                 g_stateMutex;
std::condition_variable    g_stateCv;
std::atomic<bool>          g_accepting{false};
std::atomic<std::uint32_t> g_inflight{0};
HosihikariContainerCallback g_callback = nullptr;
void*                      g_userData = nullptr;
std::atomic<void*>         g_original{nullptr};
void*                      g_hook = nullptr;

struct hs_admission {
    HosihikariContainerCallback callback{nullptr};
    void*                        user_data{nullptr};
    bool                         active{false};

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
                std::lock_guard lock{g_stateMutex};
                g_stateCv.notify_all();
            }
        }
    }
    explicit operator bool() const noexcept { return active; }
};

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

bool hs_traceEnabled()
{
    char const* value = std::getenv("HOSIHIKARI_CONTAINER_TRACE");
    return value != nullptr && *value != '\0';
}

void hs_trace(std::string const& line)
{
    if (!hs_traceEnabled()) {
        return;
    }
    std::ofstream out("container_trace.log", std::ios::app);
    if (out) {
        out << line << '\n';
    }
}

std::string hs_hex(std::uintptr_t value)
{
    char buffer[32]{};
    std::snprintf(buffer, sizeof(buffer), "0x%llx", static_cast<unsigned long long>(value));
    return buffer;
}

template <class Fn>
Fn hs_at(std::uintptr_t rva)
{
    void* const base = hosihikari_bedrock_module_base();
    if (base == nullptr) {
        return nullptr;
    }
    return reinterpret_cast<Fn>(static_cast<char*>(base) + rva);
}

HosihikariStringView hs_view(std::string const& text)
{
    return HosihikariStringView{text.data(), text.size()};
}

// ---------------------------------------------------------------------------- game readers

bool hs_stackPresent(::ItemStackBase const& stack)
{
    using IsNullFn = bool (*)(::ItemStackBase const*);
    if (auto const isNull = hs_at<IsNullFn>(hs_itemStackIsNullRva); isNull != nullptr) {
        try {
            if (isNull(&stack)) {
                return false;
            }
        } catch (...) {
            return false;
        }
    }
    return stack.mCount > 0;
}

int hs_itemData(::ItemStackBase const& stack)
{
    return static_cast<int>(stack.mAuxValue);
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
    char* const base = static_cast<char*>(hosihikari_bedrock_module_base());
    if (base == nullptr) {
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
    std::string const result{value->data(), value->size()};
    using DestroyFn = void (*)(std::string*);
    reinterpret_cast<DestroyFn>(base + hs_stringDtorRva)(value);
    return result;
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
                char buffer[7]{};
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

// Reads the moved stack's aux value and display NBT directly (display.Name StringTag,
// display.Lore ListTag of strings) so the bridge calls no out-of-line name/lore accessors.
hs_itemMeta hs_readItemMeta(::ItemStackBase const& stack)
{
    hs_itemMeta meta;
    meta.data = hs_itemData(stack);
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

std::string hs_playerName(::Player const& player)
{
    try {
        return player.getName();
    } catch (...) {
        return {};
    }
}

std::string hs_playerXuid(void* player)
{
    if (player == nullptr) {
        return {};
    }
    char* const base = static_cast<char*>(hosihikari_bedrock_module_base());
    if (base == nullptr) {
        return {};
    }
#if defined(_WIN32)
    using GetXuidFn = void (*)(void*, std::string*);
#else
    using GetXuidFn = void (*)(std::string*, void*);
#endif
    auto const getXuid = reinterpret_cast<GetXuidFn>(base + hs_getXuidRva);
    alignas(std::string) unsigned char storage[sizeof(std::string)];
    try {
#if defined(_WIN32)
        getXuid(player, reinterpret_cast<std::string*>(storage));
#else
        getXuid(reinterpret_cast<std::string*>(storage), player);
#endif
    } catch (...) {
        return {};
    }
    auto* const value = reinterpret_cast<std::string*>(storage);
    std::string const result{value->data(), value->size()};
    using DestroyStringFn = void (*)(std::string*);
    reinterpret_cast<DestroyStringFn>(base + hs_stringDtorRva)(value);
    return result;
}

std::string hs_worldName(void const* actor)
{
    if (actor == nullptr) {
        return {};
    }
    using Fn = ::DimensionType (*)(void const*);
    auto const fn = hs_at<Fn>(hs_actorDimensionIdRva);
    if (fn == nullptr) {
        return {};
    }
    try {
        int const id = static_cast<int>(fn(actor));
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
    } catch (...) {
        return {};
    }
}

using HsActionMap = std::unordered_map<::InventorySource, std::vector<::InventoryAction>>;

HsActionMap const& hs_actionsOf(::InventoryTransaction const& transaction)
{
    // 1.21.3: InventoryTransaction::actions is public and the first member (offset 0x0).
    return transaction.actions;
}

void hs_traceTransaction(::InventoryTransaction const& transaction)
{
    auto const& entries = hs_actionsOf(transaction);
    hs_trace("txn sources=" + std::to_string(entries.size()));
    for (auto const& entry : entries) {
        auto const& source  = entry.first;
        auto const& actions = entry.second;
        hs_trace("txn source cid=" + std::to_string(static_cast<int>(source.mContainerId)) +
            " type=" + std::to_string(static_cast<int>(source.mType)) +
            " flags=" + std::to_string(static_cast<int>(source.mFlags)) +
            " actions=" + std::to_string(actions.size()));
        for (auto const& action : actions) {
            auto const& from    = action.mFromItem;
            auto const& to      = action.mToItem;
            bool const  hasFrom = hs_stackPresent(from);
            bool const  hasTo   = hs_stackPresent(to);
            hs_trace("txn action slot=" + std::to_string(action.mSlot) +
                " from='" + (hasFrom ? hs_itemTypeName(from) : std::string{}) +
                "' x" + std::to_string(hasFrom ? static_cast<int>(from.mCount) : 0) +
                " to='" + (hasTo ? hs_itemTypeName(to) : std::string{}) +
                "' x" + std::to_string(hasTo ? static_cast<int>(to.mCount) : 0));
        }
    }
}

bool hs_isPlayerOnlyContainer(int id)
{
    switch (id) {
    case -1:  // CONTAINER_ID_NONE
    case 0:   // CONTAINER_ID_INVENTORY
    case 119: // CONTAINER_ID_OFFHAND
    case 120: // CONTAINER_ID_ARMOR
    case 122: // CONTAINER_ID_SELECTION_SLOTS
    case 124: // CONTAINER_ID_PLAYER_ONLY_UI
    case 125: // CONTAINER_ID_REGISTRY
        return true;
    default:
        return false;
    }
}

struct hs_open_container {
    bool valid          = false;
    int  containerId    = -1;
    int  containerType  = -1;
    int  x              = 0;
    int  y              = 0;
    int  z              = 0;
    bool hasBlock       = false;
};

hs_open_container hs_readOpenContainer(::Player const& player)
{
    hs_open_container result;
    auto const* const playerBytes = reinterpret_cast<std::uint8_t const*>(&player);
    void*             raw         = nullptr;
    void*             control     = nullptr;
    std::memcpy(&raw, playerBytes + hs_playerContainerManagerOffset, sizeof(raw));
    std::memcpy(&control, playerBytes + hs_playerContainerManagerOffset + 8, sizeof(control));
    if (hs_traceEnabled()) {
        hs_trace("open raw=" + hs_hex(reinterpret_cast<std::uintptr_t>(raw)) +
            " control=" + hs_hex(reinterpret_cast<std::uintptr_t>(control)) +
            " player=" + hs_hex(reinterpret_cast<std::uintptr_t>(&player)));
    }
    if (raw == nullptr) {
        return result;
    }
    auto const* const manager = reinterpret_cast<HsContainerManagerModel const*>(raw);
    if (hs_traceEnabled()) {
        hs_trace("manager player=" + hs_hex(reinterpret_cast<std::uintptr_t>(manager->player)) +
            " match=" + (manager->player == &player ? "1" : "0") +
            " id=" + std::to_string(static_cast<int>(manager->containerId)) +
            " type=" + std::to_string(static_cast<int>(manager->containerType)) +
            " screen_player=" + hs_hex(reinterpret_cast<std::uintptr_t>(manager->screen.player)) +
            " screen_match=" + (manager->screen.player == &player ? "1" : "0") +
            " screen_type=" + std::to_string(static_cast<int>(manager->screen.screenContainerType)) +
            " owner_index=" + std::to_string(static_cast<int>(manager->screen.ownerIndex)));
    }
    if (manager->player != &player) {
        return result;
    }
    result.valid         = true;
    result.containerId   = static_cast<int>(manager->containerId);
    result.containerType = static_cast<int>(manager->containerType);
    if (manager->screen.player == &player && manager->screen.ownerIndex == 2) {
        std::int32_t xyz[3]{};
        std::memcpy(xyz, manager->screen.ownerStorage, sizeof(xyz));
        result.hasBlock = true;
        result.x        = xyz[0];
        result.y        = xyz[1];
        result.z        = xyz[2];
    }
    return result;
}

// ---------------------------------------------------------------------------- publishing

void hs_emit(
    HosihikariContainerEvent& event,
    std::string const&        itemType,
    int                       amount,
    int                       action,
    int                       data,
    int                       playerSlot,
    std::string const&        displayName,
    std::string const&        loreJson
)
{
    event.item_type         = hs_view(itemType);
    event.amount            = amount;
    event.action            = action;
    event.player_slot       = playerSlot;
    event.item_data         = data;
    event.item_display_name = hs_view(displayName);
    event.item_lore         = hs_view(loreJson);
    auto ticket             = hs_admit();
    if (hs_traceEnabled()) {
        hs_trace("emit item=" + itemType + " amount=" + std::to_string(amount) +
            " action=" + std::to_string(action) + " slot=" + std::to_string(event.slot) +
            " player_slot=" + std::to_string(playerSlot) + " data=" + std::to_string(data) +
            " admitted=" + (ticket ? "1" : "0"));
    }
    if (!ticket) {
        return;
    }
    try {
        ticket.callback(ticket.user_data, &event);
    } catch (...) {
    }
}

int hs_actionSlot(::InventoryAction const& action)
{
    std::uint32_t const rawSlot = action.mSlot;
    return rawSlot <= static_cast<std::uint32_t>((std::numeric_limits<std::int32_t>::max)())
               ? static_cast<int>(rawSlot)
               : -1;
}

int hs_oppositeAction(int action)
{
    return action == hs_container_added ? hs_container_removed : hs_container_added;
}

template <typename Fn>
void hs_visitActionChanges(::InventoryAction const& action, Fn&& visit)
{
    ::ItemStackBase const& from      = action.mFromItem;
    ::ItemStackBase const& to        = action.mToItem;
    bool const             hasFrom   = hs_stackPresent(from);
    bool const             hasTo     = hs_stackPresent(to);
    std::string const      fromType  = hasFrom ? hs_itemTypeName(from) : std::string{};
    std::string const      toType    = hasTo ? hs_itemTypeName(to) : std::string{};
    int const              fromCount = hasFrom ? static_cast<int>(from.mCount) : 0;
    int const              toCount   = hasTo ? static_cast<int>(to.mCount) : 0;

    if (hasFrom && hasTo) {
        if (fromType == toType) {
            int const delta = toCount - fromCount;
            if (delta > 0) {
                visit(hs_container_added, to, delta);
            } else if (delta < 0) {
                visit(hs_container_removed, from, -delta);
            }
        } else {
            visit(hs_container_removed, from, fromCount);
            visit(hs_container_added, to, toCount);
        }
    } else if (hasTo) {
        visit(hs_container_added, to, toCount);
    } else if (hasFrom) {
        visit(hs_container_removed, from, fromCount);
    }
}

struct hs_player_change {
    int                action;
    std::string        type;
    int                data;
    int                amount;
    int                slot;
    ::InventoryAction* source_action;
    int                source_kind;
};

struct hs_pair_result {
    int slot;
    int index;
};

hs_pair_result hs_pairPlayer(
    std::vector<hs_player_change> const& changes,
    std::string const&                   type,
    int                                  data,
    int                                  action,
    int                                  amount
)
{
    std::vector<int> exactIndices;
    std::vector<int> allIndices;
    for (std::size_t i = 0; i < changes.size(); ++i) {
        auto const& change = changes[i];
        if (change.action != action || change.data != data || change.type != type) {
            continue;
        }
        allIndices.push_back(static_cast<int>(i));
        if (change.amount == amount) {
            exactIndices.push_back(static_cast<int>(i));
        }
    }
    auto const uniqueSlot = [&](std::vector<int> const& indices) -> int {
        if (indices.empty()) {
            return -1;
        }
        int const first = changes[static_cast<std::size_t>(indices.front())].slot;
        for (int const index : indices) {
            if (changes[static_cast<std::size_t>(index)].slot != first) {
                return -1;
            }
        }
        return first;
    };
    if (!exactIndices.empty()) {
        return {uniqueSlot(exactIndices), exactIndices.size() == 1 ? exactIndices.front() : -1};
    }
    return {uniqueSlot(allIndices), allIndices.size() == 1 ? allIndices.front() : -1};
}

struct hs_change_entry {
    int                action;
    std::string        type;
    int                data;
    int                amount;
    int                slot;
    int                player_slot;
    int                container_id;
    std::string        display_name;
    std::string        lore_json;
    ::InventoryAction* container_action;
    ::InventoryAction* paired_player_action;
    int                paired_player_kind;
};

struct hs_collected_transaction {
    std::string                  name;
    std::string                  xuid;
    std::string                  world;
    hs_open_container            open;
    std::vector<hs_change_entry> changes;
};

hs_collected_transaction hs_collect(::InventoryTransaction const& transaction, ::Player const& player)
{
    hs_collected_transaction collected;
    collected.open  = hs_readOpenContainer(player);
    collected.name  = hs_playerName(player);
    collected.xuid  = hs_playerXuid(const_cast<::Player*>(&player));
    collected.world = hs_worldName(&player);
    if (hs_traceEnabled()) {
        hs_trace("publish player=" + collected.name + " xuid=" + collected.xuid +
            " world=" + collected.world + " open_valid=" + (collected.open.valid ? "1" : "0") +
            " open_id=" + std::to_string(collected.open.containerId) +
            " open_type=" + std::to_string(collected.open.containerType) +
            " has_block=" + (collected.open.hasBlock ? "1" : "0") +
            " pos=" + std::to_string(collected.open.x) + "," + std::to_string(collected.open.y) + "," +
            std::to_string(collected.open.z) +
            " sources=" + std::to_string(hs_actionsOf(transaction).size()));
    }

    std::vector<hs_player_change> playerChanges;
    for (auto const& entry : hs_actionsOf(transaction)) {
        int const cid = static_cast<int>(entry.first.mContainerId);
        if (cid == -1 || !hs_isPlayerOnlyContainer(cid)) {
            continue;
        }
        for (auto const& action : entry.second) {
            int const          playerSlot = hs_actionSlot(action);
            ::InventoryAction* actionPtr  = const_cast<::InventoryAction*>(&action);
            hs_visitActionChanges(action, [&](int kind, ::ItemStackBase const& stack, int amount) {
                if (amount <= 0) {
                    return;
                }
                playerChanges.push_back(hs_player_change{
                    hs_oppositeAction(kind),
                    hs_itemTypeName(stack),
                    hs_itemData(stack),
                    amount,
                    playerSlot,
                    actionPtr,
                    kind,
                });
            });
        }
    }
    if (hs_traceEnabled()) {
        for (auto const& change : playerChanges) {
            hs_trace("player_change action=" + std::to_string(change.action) +
                " slot=" + std::to_string(change.slot) + " item=" + change.type +
                " data=" + std::to_string(change.data) + " amount=" + std::to_string(change.amount));
        }
    }

    for (auto const& entry : hs_actionsOf(transaction)) {
        auto const& source  = entry.first;
        auto const& actions = entry.second;
        int const   cid     = static_cast<int>(source.mContainerId);
        bool const  trace   = hs_traceEnabled();
        if (trace) {
            hs_trace("source cid=" + std::to_string(cid) +
                " type=" + std::to_string(static_cast<int>(source.mType)) +
                " actions=" + std::to_string(actions.size()) +
                " player_only=" + (hs_isPlayerOnlyContainer(cid) ? "1" : "0"));
        }
        if (hs_isPlayerOnlyContainer(cid)) {
            continue;
        }
        if (collected.open.valid) {
            if (cid != collected.open.containerId) {
                if (trace) {
                    hs_trace("source skipped cid=" + std::to_string(cid) +
                        " != open_id=" + std::to_string(collected.open.containerId));
                }
                continue;
            }
        } else if (source.mType != ::InventorySourceType::ContainerInventory) {
            if (trace) {
                hs_trace("source skipped non-container-inventory");
            }
            continue;
        }

        for (auto const& action : actions) {
            ::ItemStackBase const& from    = action.mFromItem;
            ::ItemStackBase const& to      = action.mToItem;
            int const              slot    = hs_actionSlot(action);
            bool const             hasFrom = hs_stackPresent(from);
            bool const             hasTo   = hs_stackPresent(to);

            std::string const fromType  = hasFrom ? hs_itemTypeName(from) : std::string{};
            std::string const toType    = hasTo ? hs_itemTypeName(to) : std::string{};
            int const         fromCount = hasFrom ? static_cast<int>(from.mCount) : 0;
            int const         toCount   = hasTo ? static_cast<int>(to.mCount) : 0;
            if (trace) {
                hs_trace("action from='" + fromType + "' x" + std::to_string(fromCount) +
                    " to='" + toType + "' x" + std::to_string(toCount));
            }

            ::InventoryAction* actionPtr = const_cast<::InventoryAction*>(&action);
            hs_visitActionChanges(action, [&](int kind, ::ItemStackBase const& moved, int movedAmount) {
                if (movedAmount <= 0) {
                    return;
                }
                std::string const type = hs_itemTypeName(moved);
                if (type.empty()) {
                    return;
                }
                auto const meta = hs_readItemMeta(moved);
                auto const pair = hs_pairPlayer(playerChanges, type, meta.data, kind, movedAmount);
                hs_change_entry change;
                change.action               = kind;
                change.type                 = type;
                change.data                 = meta.data;
                change.amount               = movedAmount;
                change.slot                 = slot;
                change.player_slot          = pair.slot;
                change.container_id         = cid;
                change.display_name         = meta.displayName;
                change.lore_json            = meta.loreJson;
                change.container_action     = actionPtr;
                change.paired_player_action =
                    pair.index >= 0 ? playerChanges[static_cast<std::size_t>(pair.index)].source_action : nullptr;
                change.paired_player_kind =
                    pair.index >= 0 ? playerChanges[static_cast<std::size_t>(pair.index)].source_kind : -1;
                collected.changes.push_back(std::move(change));
            });
        }
    }
    return collected;
}

void hs_publishTransaction(::InventoryTransaction const& transaction, ::Player const& player)
{
    thread_local int s_depth = 0;
    struct gate_guard {
        gate_guard() { ++s_depth; }
        ~gate_guard() { --s_depth; }
    };
    if (s_depth > 0) {
        return;
    }
    gate_guard const guard;

    auto collected = hs_collect(transaction, player);
    HosihikariContainerEvent base{};
    base.size           = sizeof(HosihikariContainerEvent);
    base.version        = hs_container_event_version;
    base.player         = const_cast<::Player*>(&player);
    base.player_name    = hs_view(collected.name);
    base.player_xuid    = hs_view(collected.xuid);
    base.world          = hs_view(collected.world);
    base.container_type = collected.open.containerType;

    for (auto const& change : collected.changes) {
        HosihikariContainerEvent event = base;
        event.container_id             = change.container_id;
        event.has_block                = collected.open.hasBlock ? 1 : 0;
        event.x                        = collected.open.hasBlock ? collected.open.x : 0;
        event.y                        = collected.open.hasBlock ? collected.open.y : 0;
        event.z                        = collected.open.hasBlock ? collected.open.z : 0;
        event.slot                     = change.slot;
        event.player_slot              = change.player_slot;
        hs_emit(event, change.type, change.amount, change.action, change.data, change.player_slot,
            change.display_name, change.lore_json);
    }
}

// ---------------------------------------------------------------------------- version 4 write-back

enum class hs_rewrite_mode {
    set_to_count,
    clear_to,
    rebuild_to,
};

struct hs_action_rewrite_plan {
    ::InventoryAction* action    = nullptr;
    hs_rewrite_mode    mode      = hs_rewrite_mode::set_to_count;
    int                new_count = 0;
    std::string        type;
    int                aux       = 0;
};

std::optional<hs_action_rewrite_plan> hs_planRewrite(
    ::InventoryAction* action,
    int                expectedKind,
    std::string const& expectedType,
    int                expectedData,
    int                expectedAmount,
    int                writeAmount,
    std::string&       reason
)
{
    if (action == nullptr) {
        reason = "action missing";
        return std::nullopt;
    }
    ::ItemStackBase const& from    = action->mFromItem;
    ::ItemStackBase const& to      = action->mToItem;
    bool const             hasFrom = hs_stackPresent(from);
    bool const             hasTo   = hs_stackPresent(to);
    int const              fCount  = hasFrom ? static_cast<int>(from.mCount) : 0;
    int const              tCount  = hasTo ? static_cast<int>(to.mCount) : 0;
    std::string const      fType   = hasFrom ? hs_itemTypeName(from) : std::string{};
    std::string const      tType   = hasTo ? hs_itemTypeName(to) : std::string{};

    if (!hasFrom && !hasTo) {
        reason = "action empty";
        return std::nullopt;
    }

    int             movedKind   = -1;
    int             movedAmount = 0;
    std::string     movedType;
    int             movedData = 0;
    hs_rewrite_mode mode       = hs_rewrite_mode::set_to_count;
    int             newCount   = 0;

    if (hasFrom && hasTo && fType == tType) {
        if (tCount > fCount) {
            movedKind   = 0;
            movedAmount = tCount - fCount;
            movedType   = tType;
            movedData   = hs_itemData(to);
            if (writeAmount < 1 || writeAmount > 255 - fCount) {
                reason = "write amount overflows stack";
                return std::nullopt;
            }
            mode     = hs_rewrite_mode::set_to_count;
            newCount = fCount + writeAmount;
        } else if (fCount > tCount) {
            movedKind   = 1;
            movedAmount = fCount - tCount;
            movedType   = fType;
            movedData   = hs_itemData(from);
            if (writeAmount < 1 || writeAmount > fCount) {
                reason = "write amount exceeds available";
                return std::nullopt;
            }
            newCount = fCount - writeAmount;
            mode     = newCount == 0 ? hs_rewrite_mode::clear_to : hs_rewrite_mode::set_to_count;
        } else {
            reason = "action has no net change";
            return std::nullopt;
        }
    } else if (hasFrom && hasTo) {
        reason = "replace action unsupported";
        return std::nullopt;
    } else if (hasTo) {
        movedKind   = 0;
        movedAmount = tCount;
        movedType   = tType;
        movedData   = hs_itemData(to);
        if (writeAmount < 1 || writeAmount > 255) {
            reason = "write amount overflows stack";
            return std::nullopt;
        }
        mode     = hs_rewrite_mode::set_to_count;
        newCount = writeAmount;
    } else {
        movedKind   = 1;
        movedAmount = fCount;
        movedType   = fType;
        movedData   = hs_itemData(from);
        if (writeAmount < 1 || writeAmount > fCount) {
            reason = "write amount exceeds available";
            return std::nullopt;
        }
        newCount = fCount - writeAmount;
        if (newCount == 0) {
            mode = hs_rewrite_mode::clear_to;
        } else {
            mode = hs_rewrite_mode::rebuild_to;
        }
    }

    if (expectedKind != movedKind || expectedType != movedType || expectedData != movedData ||
        expectedAmount != movedAmount) {
        reason = "action change mismatch";
        return std::nullopt;
    }

    hs_action_rewrite_plan plan;
    plan.action    = action;
    plan.mode      = mode;
    plan.new_count = newCount;
    plan.type      = movedType;
    plan.aux       = movedData;
    return plan;
}

void hs_commitRewrite(hs_action_rewrite_plan const& plan)
{
    auto& to   = plan.action->mToItem;
    auto& from = plan.action->mFromItem;
    if (plan.mode == hs_rewrite_mode::set_to_count) {
        to.mCount = static_cast<uchar>(plan.new_count);
        return;
    }
    if (plan.mode == hs_rewrite_mode::clear_to) {
        to.setNull(std::nullopt);
        return;
    }
    to.reinit(std::string_view{plan.type}, plan.new_count, plan.aux);
    to.mUserData.reset();
    if (from.mUserData) {
        auto copy = from.mUserData->copy();
        if (copy) {
            to.mUserData.reset(static_cast<::CompoundTag*>(copy.release()));
        }
    }
}

void hs_applyWrite(
    hs_change_entry const&              change,
    std::size_t                         index,
    int                                 writeAmount,
    std::set<::InventoryAction const*>& touched
)
{
    bool const trace = hs_traceEnabled();
    if (change.container_action == nullptr || change.paired_player_action == nullptr) {
        if (trace) {
            hs_trace("v4 rewrite ignored index=" + std::to_string(index) + " reason=player pair not unique");
        }
        return;
    }
    if (change.container_action == change.paired_player_action) {
        if (trace) {
            hs_trace("v4 rewrite ignored index=" + std::to_string(index) +
                " reason=container and player action are the same");
        }
        return;
    }
    if (touched.contains(change.container_action) || touched.contains(change.paired_player_action)) {
        if (trace) {
            hs_trace("v4 rewrite ignored index=" + std::to_string(index) + " reason=action already rewritten");
        }
        return;
    }

    std::string containerReason;
    auto const containerPlan = hs_planRewrite(change.container_action, change.action, change.type, change.data,
        change.amount, writeAmount, containerReason);
    if (!containerPlan) {
        if (trace) {
            hs_trace("v4 rewrite ignored index=" + std::to_string(index) + " slot=" + std::to_string(change.slot) +
                " reason=container " + containerReason);
        }
        return;
    }
    std::string playerReason;
    auto const playerPlan = hs_planRewrite(change.paired_player_action, change.paired_player_kind, change.type,
        change.data, change.amount, writeAmount, playerReason);
    if (!playerPlan) {
        if (trace) {
            hs_trace("v4 rewrite ignored index=" + std::to_string(index) + " slot=" + std::to_string(change.slot) +
                " player_slot=" + std::to_string(change.player_slot) + " reason=player " + playerReason);
        }
        return;
    }
    hs_commitRewrite(*containerPlan);
    hs_commitRewrite(*playerPlan);
    touched.insert(change.container_action);
    touched.insert(change.paired_player_action);
    if (trace) {
        hs_trace("v4 rewrite index=" + std::to_string(index) + " slot=" + std::to_string(change.slot) +
            " player_slot=" + std::to_string(change.player_slot) + " action=" + std::to_string(change.action) +
            " amount=" + std::to_string(change.amount) + " -> " + std::to_string(writeAmount));
    }
}

bool hs_preTransaction(::InventoryTransaction& transaction, ::Player& player)
{
    auto collected = hs_collect(transaction, player);
    if (collected.changes.empty()) {
        return false;
    }

    std::vector<HosihikariContainerTransactionChange> native;
    native.reserve(collected.changes.size());
    for (auto const& change : collected.changes) {
        HosihikariContainerTransactionChange item{};
        item.slot              = change.slot;
        item.player_slot       = change.player_slot;
        item.amount            = change.amount;
        item.action            = change.action;
        item.item_data         = change.data;
        item.write_amount      = change.amount;
        item.reserved          = 0;
        item.pad               = 0;
        item.item_type         = hs_view(change.type);
        item.item_display_name = hs_view(change.display_name);
        item.item_lore         = hs_view(change.lore_json);
        native.push_back(item);
    }

    HosihikariContainerTransactionEvent event{};
    event.size           = sizeof(HosihikariContainerTransactionEvent);
    event.version        = hs_container_transaction_event_version;
    event.player         = &player;
    event.player_name    = hs_view(collected.name);
    event.player_xuid    = hs_view(collected.xuid);
    event.world          = hs_view(collected.world);
    event.x              = collected.open.hasBlock ? collected.open.x : 0;
    event.y              = collected.open.hasBlock ? collected.open.y : 0;
    event.z              = collected.open.hasBlock ? collected.open.z : 0;
    event.has_block      = collected.open.hasBlock ? 1 : 0;
    event.container_id   = collected.changes.front().container_id;
    event.container_type = collected.open.containerType;
    event.change_count   = static_cast<std::uint32_t>(native.size());
    event.cancel         = 0;
    event.changes        = native.data();

    if (hs_traceEnabled()) {
        hs_trace("v4 pre player=" + collected.name + " changes=" + std::to_string(native.size()) +
            " container_id=" + std::to_string(event.container_id) +
            " container_type=" + std::to_string(event.container_type) +
            " has_block=" + std::to_string(event.has_block) +
            " pos=" + std::to_string(event.x) + "," + std::to_string(event.y) + "," + std::to_string(event.z));
        for (std::size_t i = 0; i < native.size(); ++i) {
            auto const& item = native[i];
            hs_trace("v4 change index=" + std::to_string(i) + " slot=" + std::to_string(item.slot) +
                " player_slot=" + std::to_string(item.player_slot) +
                " action=" + std::to_string(item.action) + " amount=" + std::to_string(item.amount) +
                " item=" + collected.changes[i].type + " data=" + std::to_string(item.item_data));
        }
    }

    {
        auto ticket = hs_admit();
        if (ticket) {
            try {
                ticket.callback(ticket.user_data, reinterpret_cast<HosihikariContainerEvent*>(&event));
            } catch (...) {
                if (hs_traceEnabled()) {
                    hs_trace("v4 callback threw");
                }
                event.cancel = 0;
                for (auto& item : native) {
                    item.write_amount = item.amount;
                }
            }
        }
    }

    if (event.cancel != 0) {
        if (hs_traceEnabled()) {
            hs_trace("v4 cancel player=" + collected.name + " changes=" + std::to_string(native.size()));
        }
        return true;
    }

    std::set<::InventoryAction const*> touched;
    for (std::size_t i = 0; i < native.size(); ++i) {
        int const writeAmount = native[i].write_amount;
        if (writeAmount >= 1 && writeAmount != collected.changes[i].amount) {
            hs_applyWrite(collected.changes[i], i, writeAmount, touched);
        }
    }
    return false;
}

// ---------------------------------------------------------------------------- detour

std::int32_t hs_executeFullDetour(void const* self, ::Player* player, bool isSenderAuthority) noexcept
{
    using Fn = std::int32_t (*)(void const*, ::Player*, bool);
    auto const original = g_original.load(std::memory_order_acquire);
    if (original == nullptr) {
        return 0;
    }
    if (self != nullptr && player != nullptr) {
        try {
            if (hs_preTransaction(*static_cast<::InventoryTransaction*>(const_cast<void*>(self)), *player)) {
                return static_cast<std::int32_t>(::InventoryTransactionError::ApiDenied);
            }
        } catch (...) {
            if (hs_traceEnabled()) {
                hs_trace("pre threw");
            }
        }
    }
    std::int32_t result = 0;
    try {
        result = reinterpret_cast<Fn>(original)(self, player, isSenderAuthority);
    } catch (...) {
        return 0;
    }
    if (result == static_cast<std::int32_t>(::InventoryTransactionError::NoError) && self != nullptr &&
        player != nullptr) {
        try {
            hs_publishTransaction(*static_cast<::InventoryTransaction const*>(self), *player);
        } catch (...) {
            if (hs_traceEnabled()) {
                hs_trace("publish threw");
            }
        }
    } else if (hs_traceEnabled()) {
        hs_trace("executeFull result=" + std::to_string(result) + " self=" + hs_hex(
            reinterpret_cast<std::uintptr_t>(self)) + " player=" + hs_hex(reinterpret_cast<std::uintptr_t>(player)));
        if (self != nullptr && player != nullptr) {
            try {
                auto const open = hs_readOpenContainer(*player);
                hs_trace("failed open_valid=" + std::to_string(open.valid ? 1 : 0) +
                    " open_id=" + std::to_string(open.containerId) +
                    " open_type=" + std::to_string(open.containerType) +
                    " has_block=" + std::to_string(open.hasBlock ? 1 : 0) +
                    " pos=" + std::to_string(open.x) + "," + std::to_string(open.y) + "," +
                    std::to_string(open.z));
                hs_traceTransaction(*static_cast<::InventoryTransaction const*>(self));
            } catch (...) {
                hs_trace("failed txn trace threw");
            }
        }
    }
    return result;
}

}  // namespace

extern "C" {

int hosihikari_bedrock_container_attach(void* callback, void* user_data) noexcept
{
    setLastError("");
    if (callback == nullptr) {
        setLastError("the callback is null");
        return -1;
    }
    try {
        std::lock_guard lock{g_stateMutex};
        if (g_accepting.load(std::memory_order_acquire)) {
            if (g_callback == reinterpret_cast<HosihikariContainerCallback>(callback) &&
                g_userData == user_data) {
                return 0;
            }
            setLastError("another callback already owns the container bridge");
            return -2;
        }
        if (g_hook != nullptr) {
            setLastError("a previous container hook is still installed");
            return -2;
        }
        void* base = hosihikari_bedrock_module_base();
        if (base == nullptr) {
            setLastError("the module base is unavailable");
            return -3;
        }
        void* target   = static_cast<char*>(base) + hs_executeFullRva;
        void* handle   = nullptr;
        void* original = nullptr;
        int const status = hosihikari_bedrock_hook_prepare(
            target,
            reinterpret_cast<void*>(&hs_executeFullDetour),
            100,
            1,
            &handle,
            &original
        );
        if (status != 0) {
            setLastError(hosihikari_bedrock_hook_last_error());
            return -4;
        }
        g_original.store(original, std::memory_order_release);
        int const commit = hosihikari_bedrock_hook_commit(handle);
        if (commit != 0) {
            setLastError(hosihikari_bedrock_hook_last_error());
            g_original.store(nullptr, std::memory_order_release);
            hosihikari_bedrock_hook_unhook(handle, 0);
            return -5;
        }
        g_hook      = handle;
        g_callback  = reinterpret_cast<HosihikariContainerCallback>(callback);
        g_userData  = user_data;
        g_accepting.store(true, std::memory_order_release);
        if (hs_traceEnabled()) {
            hs_trace("attach raw_target=" + hs_hex(reinterpret_cast<std::uintptr_t>(target)) +
                " original=" + hs_hex(reinterpret_cast<std::uintptr_t>(original)));
        }
        return 0;
    } catch (...) {
        setLastError("unknown native exception");
        return -1;
    }
}

void hosihikari_bedrock_container_detach() noexcept
{
    try {
        void* handle = nullptr;
        {
            std::lock_guard lock{g_stateMutex};
            g_accepting.store(false, std::memory_order_release);
            handle = g_hook;
            g_hook = nullptr;
        }
        if (handle != nullptr) {
            hosihikari_bedrock_hook_unhook(handle, 1);
        }
        std::unique_lock lock{g_stateMutex};
        g_stateCv.wait_for(lock, std::chrono::seconds(2), [] {
            return g_inflight.load(std::memory_order_acquire) == 0;
        });
        g_callback = nullptr;
        g_userData = nullptr;
        g_original.store(nullptr, std::memory_order_release);
    } catch (...) {
    }
}

const char* hosihikari_bedrock_container_last_error() noexcept
{
    return lastError();
}

}  // extern "C"
