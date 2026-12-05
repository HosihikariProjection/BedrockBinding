# Runtime smoke

Loads the generated BindingShim inside a real BDS **1.26.60.6** process and exercises the name-resolved surface.

## Requirements

- Windows x64.
- BDS 1.26.60.6 with a LeviLamina built from the pinned carrier (its PreLoader provides `pl_resolve_symbol`) and the carrier's pinned `bedrockdata` as `bedrock_runtime_data`.
- The Hosihikari host (`hosihikari`) and the C# provider (`hosihikari-csharp`) in `mods/`.
- PreLoader only scans `modsPath`, so everything the host consumes is delivered as a mod — this package included.

## Run

```shell
powershell -File scripts/run-runtime-smoke.ps1 -ServerRoot C:\path\to\bedrock-server
```

The script builds the solution and native shim, copies the package sources and DLLs (including the required `hosihikari.json` descriptor) into `mods/bedrock-smoke`, starts the server, waits for `data/hosihikari/bedrock-smoke/bedrock-smoke.txt`, stops the server, and requires `result=OK`.

## Coverage

- `NativeMethods.Load` validates the chunked function table inside BDS.
- Static accessor `Block.BLOCK_DESCRIPTION_PREFIX()` returns `tile.` (resolved by decorated name).
- `ItemStackBase.TAG_ENCHANTS()` returns `ench`.
- `LevelStorage.LOCAL_PLAYER_TAG()` and `LEGACY_CONSOLE_PLAYER_PREFIX()` — members promoted from `MCNAPI` to `MCAPI` in `v26.60.8`; they resolve only against a snapshot that release's data provides.
- `TextPacket` construction (instance method `isValid()`).
- `TextPacketPayload.createSystemMessage("projection-smoke")` — a `std::string` argument and a by-value `TextPacket` result, owned and disposed by the wrapper.
- `BlockPos(IntPtr.Zero).center()` maps an unresolved symbol to a null wrapper instead of a dangling handle.
- Members whose symbol the running server does not export report `symbol was not resolved`.

Expected result:

```text
load=ok
block.prefix=tile.
item.enchants=ench
levelstorage.player_tag=~local_player
levelstorage.console_prefix=legacy_console_player_
textpacket.isvalid=True
systemmessage.isvalid=True
blockpos.center.isnull=True
result=OK
```

The smoke is not part of CI; it requires a local BDS 1.26.60.6 runtime.
