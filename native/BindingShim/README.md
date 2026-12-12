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

