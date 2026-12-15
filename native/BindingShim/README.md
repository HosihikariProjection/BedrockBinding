# BindingShim

Generated C ABI projection for the Bedrock (MCAPI) surface.

`generated/<configuration>/bedrock/` contains `binding_table.cpp`, `binding_table.h`, and the copied `hosihikari_abi.h`. The shim does not include game headers and does not link an import library. Direct members resolve the host module base plus the recorded RVA (Windows) or link-time address (Linux); virtual members index the per-configuration vtable slot. Missing addresses fall back to `GetProcAddress`/`dlsym` with the recorded symbol, and a missing named module falls back to the process main module.

## Command director

`command_director.cpp` is the one hand-written translation unit: the command registry has no public accessor, so it includes the carrier headers and calls a handful of registry members. On split builds those are ordinary `bedrock_runtime.dll` delay imports. The monolithic 1.21.3 server exports nothing and ships no runtime dll, so `DllMain` fills the delay slots directly from `command_resolver.inc` (import name to RVA, recovered from the server's public PDB as offset plus `0x1000` and cross-checked against the generated table). The same map backs a delay-load hook for any slot the prefill leaves behind.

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

`command_director.cpp` is the only header-bound translation unit. It installs two inline hooks at first use: `CommandRegistry::registerCommand` (to capture the registry) and `ServerNetworkHandler::handle(NetworkIdentifier const&, ModalFormResponsePacket const&)` (to surface form responses to the managed UI adapter, declared in `ui_bridge.h`).

The same header declares `hosihikari_bedrock_player_send_packet`: the projected `Player::sendNetworkPacket` is an empty stub on this server, so the shim makes that call through the player's virtual slot. The response decoder reaches `Json::Value` through delay imports, so those accessors sit in `command_resolver.inc` too.

A hook is a 12-byte absolute jump. The displaced prologue is decoded first and the install is refused unless a whole-instruction boundary falls within the patch and every displaced instruction is a shape the decoder knows; relative branches and rip-relative operands are re-based onto the trampoline. Adding a hook means adding its RVA below and, on Windows, its imported symbol to `command_resolver.inc` when the body calls it directly.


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
