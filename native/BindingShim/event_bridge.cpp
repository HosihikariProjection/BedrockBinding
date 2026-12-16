// Player event bridge for the Bedrock surface.
//
// The self-hosted carrier has no event source of its own. Three hooks on ServerNetworkHandler
// feed the managed event capability: handle(TextPacket) for player chat,
// handle(SetLocalPlayerAsInitializedPacket) for a player entering the world, and onDisconnect for
// leaves. The hooks install through the shared hook bridge (hook_bridge.cpp), so other hooks on
// the same targets chain cleanly and a detach empties the chain again.
//
// Single owner: attach fails while another callback owns the hooks. Detach closes an admission
// gate first, then removes the hooks, then waits (bounded) for in-flight callbacks to leave
// before clearing the callback slot. Decisions:
//   - join fires after the vanilla handler ran, once per connected NetworkIdentifier;
//   - leave fires before onDisconnect runs, using the identity cached at join time, once per
//     connection that actually joined;
//   - chat covers player TextPacket(Chat) only. Cancel skips the vanilla handler (so vanilla
//     broadcast is suppressed); rewrite swaps the message around the synchronous vanilla call
//     and restores the original text afterwards.
//
// RVAs are the pinned 1.21.3.01 ones, recovered from the shipped public PDB as offset + 0x1000
// and cross-checked against the generated table.

#include <array>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <mutex>
#include <string>
#include <utility>
#include <vector>

#include "event_bridge.h"
#include "hook_bridge.h"
#include "inline_hook.h"

#include "ll/api/memory/Memory.h"

#include "mc/enums/SubClientId.h"
#include "mc/enums/TextPacketType.h"
#include "mc/enums/connection/DisconnectFailReason.h"
#include "mc/network/NetworkIdentifier.h"
#include "mc/network/ServerNetworkHandler.h"
#include "mc/network/packet/Packet.h"
#include "mc/network/packet/SetLocalPlayerAsInitializedPacket.h"
#include "mc/network/packet/TextPacket.h"
#include "mc/world/actor/player/Player.h"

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
constexpr std::uintptr_t hs_getXuidRva = 27131264; // ?getXuid@Player@@UEBA?AV?$basic_string@...@@XZ
constexpr std::uintptr_t hs_stringDtorRva = 753360; // ??1?$basic_string@DU?$char_traits@D@std@@V?$allocator@D@2@@std@@QEAA@XZ
#else
constexpr std::uintptr_t hs_chatRva    = 79097792;
constexpr std::uintptr_t hs_joinRva    = 79115040;
constexpr std::uintptr_t hs_leaveRva   = 79119488;
constexpr std::uintptr_t hs_getXuidRva = 109759584;
constexpr std::uintptr_t hs_stringDtorRva = 48289152;
#endif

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

void hs_fill(
    HosihikariEvent&     event,
    std::int32_t         kind,
    void*                player,
    std::string const&   name,
    std::string const&   xuid,
    std::string const*   message,
    char*                rewrite,
    std::size_t          rewrite_capacity
)
{
    event.size             = sizeof(HosihikariEvent);
    event.version          = hs_event_version;
    event.kind             = kind;
    event.action           = hs_event_allow;
    event.player           = player;
    event.name             = HosihikariStringView{name.data(), name.size()};
    event.xuid             = HosihikariStringView{xuid.data(), xuid.size()};
    event.message          = message != nullptr ? HosihikariStringView{message->data(), message->size()}
                                                : HosihikariStringView{nullptr, 0};
    event.rewrite          = rewrite;
    event.rewrite_capacity = rewrite != nullptr ? rewrite_capacity : 0;
    event.rewrite_size     = 0;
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

// The trampoline slot is a bridge stub pointing at the rest of the chain; stubs live for the
// process, so the pointer is never cleared on detach (a detour already in flight may still use
// it).
std::atomic<hs_joinFn>  g_joinOriginal{nullptr};
std::atomic<hs_leaveFn> g_leaveOriginal{nullptr};
std::atomic<hs_chatFn>  g_chatOriginal{nullptr};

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
            record.player = player;
            record.name   = name;
            record.xuid   = xuid;
            g_joined.push_back(std::move(record));
        }
        HosihikariEvent event{};
        hs_fill(event, hs_event_join, player, name, xuid, nullptr, nullptr, 0);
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
        hs_joinRecord record;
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
                hs_fill(event, hs_event_leave, record.player, record.name, record.xuid, nullptr, nullptr, 0);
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
        hs_fill(event, hs_event_chat, player, name, xuid, &message, rewrite.data(), rewrite.size());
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

// ---------------------------------------------------------------------------- install state

std::mutex g_installMutex;
void*      g_joinHandle  = nullptr;
void*      g_leaveHandle = nullptr;
void*      g_chatHandle  = nullptr;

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

        void* joinHandle    = nullptr;
        void* joinOriginal  = nullptr;
        void* leaveHandle   = nullptr;
        void* leaveOriginal = nullptr;
        void* chatHandle    = nullptr;
        void* chatOriginal  = nullptr;
        auto rollback = [&]() {
            if (chatHandle != nullptr) {
                hosihikari_bedrock_hook_unhook(chatHandle, 0);
                chatHandle = nullptr;
            }
            if (leaveHandle != nullptr) {
                hosihikari_bedrock_hook_unhook(leaveHandle, 0);
                leaveHandle = nullptr;
            }
            if (joinHandle != nullptr) {
                hosihikari_bedrock_hook_unhook(joinHandle, 0);
                joinHandle = nullptr;
            }
        };

        if (hosihikari_bedrock_hook_prepare(
                reinterpret_cast<void*>(base + hs_joinRva),
                reinterpret_cast<void*>(&hs_joinDetour),
                0,
                1,
                &joinHandle,
                &joinOriginal
            )
            != 0) {
            return -4;
        }
        if (hosihikari_bedrock_hook_prepare(
                reinterpret_cast<void*>(base + hs_leaveRva),
                reinterpret_cast<void*>(&hs_leaveDetour),
                0,
                1,
                &leaveHandle,
                &leaveOriginal
            )
            != 0) {
            rollback();
            return -4;
        }
        if (hosihikari_bedrock_hook_prepare(
                reinterpret_cast<void*>(base + hs_chatRva),
                reinterpret_cast<void*>(&hs_chatDetour),
                0,
                1,
                &chatHandle,
                &chatOriginal
            )
            != 0) {
            rollback();
            return -4;
        }

        // The detours may run as soon as their target is patched, so the trampoline slots are
        // published before the first commit.
        g_joinOriginal.store(reinterpret_cast<hs_joinFn>(joinOriginal), std::memory_order_release);
        g_leaveOriginal.store(reinterpret_cast<hs_leaveFn>(leaveOriginal), std::memory_order_release);
        g_chatOriginal.store(reinterpret_cast<hs_chatFn>(chatOriginal), std::memory_order_release);

        if (hosihikari_bedrock_hook_commit(joinHandle) != 0
            || hosihikari_bedrock_hook_commit(leaveHandle) != 0
            || hosihikari_bedrock_hook_commit(chatHandle) != 0) {
            rollback();
            return -5;
        }

        {
            std::lock_guard stateLock{g_stateMutex};
            g_callback  = reinterpret_cast<HosihikariEventCallback>(callback);
            g_userData  = user_data;
            g_accepting.store(true, std::memory_order_release);
        }
        g_joinHandle  = joinHandle;
        g_leaveHandle = leaveHandle;
        g_chatHandle  = chatHandle;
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
        if (g_chatHandle != nullptr) {
            hosihikari_bedrock_hook_unhook(g_chatHandle, 1);
            g_chatHandle = nullptr;
        }
        if (g_leaveHandle != nullptr) {
            hosihikari_bedrock_hook_unhook(g_leaveHandle, 1);
            g_leaveHandle = nullptr;
        }
        if (g_joinHandle != nullptr) {
            hosihikari_bedrock_hook_unhook(g_joinHandle, 1);
            g_joinHandle = nullptr;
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
