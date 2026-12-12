// Form response bridge for the Bedrock surface.
//
// The request side needs no native code: the generated surface projects
// ModalFormRequestPacket, Player::sendNetworkPacket and Packet::Borrow. The response side
// only exists behind the packet dispatcher, so command_director.cpp installs a second
// inline hook on ServerNetworkHandler::handle(NetworkIdentifier const&,
// ModalFormResponsePacket const&). This header carries the callback layout shared with the
// managed adapter (Hosihikari.Extension.UI.Bedrock). It is deliberately local to the shim
// rather than part of the shared binding ABI.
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

}  // extern "C"
