// Form bridge for the Bedrock surface.
//
// The response side only exists behind the packet dispatcher, so command_director.cpp installs
// a second inline hook on ServerNetworkHandler::handle(NetworkIdentifier const&,
// ModalFormResponsePacket const&). The request side builds its packet through the generated
// surface (ModalFormRequestPacket.Create, Packet.Borrow), but the projected
// Player::sendNetworkPacket is an empty stub on this server, so the flow back into the engine
// goes through this export and the player's virtual slot. This header carries the callback
// layout shared with the managed adapter (Hosihikari.Extension.UI.Bedrock). It is deliberately
// local to the shim rather than part of the shared binding ABI.
#pragma once

#include "hosihikari_abi.h"

extern "C" {

enum HosihikariFormResultKind : std::int32_t {
    hs_form_close  = 0, // dialog dismissed; choice and index are unset
    hs_form_choice = 1, // two-button form; 1 is the upper (true) button, 0 the lower
    hs_form_index  = 2, // action form; index is the clicked element ordinal
};

struct HosihikariFormResponse {
    void*         player;  // ServerPlayer the response came from, or null
    std::uint32_t form_id;
    std::int32_t  kind;    // HosihikariFormResultKind
    std::int32_t  choice;
    std::uint64_t index;
};

typedef void (*HosihikariFormCallback)(void* user_data, HosihikariFormResponse const* response);

// Installs the response hook and registers the callback (idempotent; re-attaching only swaps
// the callback). Returns 0 on success. The callback runs on the server thread; every
// response is delivered, so the managed side owns the id map.
HOSIHIKARI_SHIM_EXPORT int hosihikari_bedrock_ui_attach(void* callback, void* user_data) noexcept;

HOSIHIKARI_SHIM_EXPORT const char* hosihikari_bedrock_ui_last_error() noexcept;

// Sends a borrowed Packet through the borrowed player, via the player's virtual slot; the
// projected Player::sendNetworkPacket is an empty stub on this surface.
HOSIHIKARI_SHIM_EXPORT void hosihikari_bedrock_player_send_packet(void* player, void* packet) noexcept;

}  // extern "C"
