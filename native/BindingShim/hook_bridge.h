// General hook bridge over the shim: priority-ordered detour chains and the server tick hook
// that backs the async adapter. The entry patch always targets a head stub; chain links are
// 8-byte slots so a later hook is reachable and removal never rewrites the target while the
// chain is non-empty.
#pragma once

#include <cstdint>

#include "hosihikari_abi.h"

typedef void (*HosihikariTickCallback)(void* user_data);

extern "C" {

HOSIHIKARI_SHIM_EXPORT int hosihikari_bedrock_hook_prepare(
    void*  target,
    void*  detour,
    int    priority,
    int    suspend_threads,
    void** handle,
    void** original
) noexcept;

HOSIHIKARI_SHIM_EXPORT int hosihikari_bedrock_hook_commit(void* handle) noexcept;

HOSIHIKARI_SHIM_EXPORT int hosihikari_bedrock_hook_unhook(void* handle, int suspend_threads) noexcept;

HOSIHIKARI_SHIM_EXPORT const char* hosihikari_bedrock_hook_last_error() noexcept;

HOSIHIKARI_SHIM_EXPORT void* hosihikari_bedrock_module_base() noexcept;

HOSIHIKARI_SHIM_EXPORT int
hosihikari_bedrock_tick_attach(HosihikariTickCallback callback, void* user_data) noexcept;

HOSIHIKARI_SHIM_EXPORT void hosihikari_bedrock_tick_detach() noexcept;

HOSIHIKARI_SHIM_EXPORT void* hosihikari_bedrock_tick_address() noexcept;

}  // extern "C"
