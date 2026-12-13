# Changelog

## v0.2

### Added

- **`[D3D11] SkipUnchangedConstants`** (experimental, default `0`): skips a constant buffer upload whose contents match the previous one. A skipped upload does not break a pending draw batch.
- **`[D3D11] UploadOnlyWhenUsed`** (experimental, default `0`): holds constant buffer writes until a draw, dispatch, copy or command list may read them. A write replaced before then is never uploaded.
- `[D3D11] Diagnostics=1` now reports constant buffer uploads, how many were unchanged and, with `UploadOnlyWhenUsed=1`, how many writes were held, replaced and uploaded.

Both options cover whole-buffer `UpdateSubresource` and `Map(WRITE_DISCARD)` writes to constant buffers up to 64 KB on the immediate context.

### Changed

- Keys missing from an existing `FastBatch.ini` are now appended with their default values. Existing settings are not changed.
- With `[D3D11] Diagnostics=1`, constant buffer `Map(WRITE_DISCARD)` calls go through a CPU copy so uploads can be compared.
- All DLLs and PDB files are now written directly to `bin/<Config>/<arch>/`, without per-API subfolders.

## v0.3

### Removed

- The Direct3D 12 backend (`d3d12.dll`), its `[D3D12]` settings and the `FB_WrapD3D12CmdList` and `FB_GetD3D12CommandSignature` exports. It merged next to nothing in the games it was tried on. Delete any FastBatch `d3d12.dll` left in a game folder. A `[D3D12]` section in an existing `FastBatch.ini` is ignored.

### Changed

- The x64 DLLs no longer require AVX2. Configure with `-DFB_USE_AVX2=ON` to build with them.
- The `config:` lines in the log now name every switch and the value that was read.

## v0.4

### Changed

- Less bookkeeping in `SkipUnchangedConstants` and `UploadOnlyWhenUsed`: buffers that are not constant buffers are rejected earlier, rebinding the same buffer skips its lookup, a stage is rescanned only after a write or a new binding, and orphaned held writes are swept every 60 frames instead of every frame.
