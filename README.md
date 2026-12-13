# FastBatch

Proxy DLLs for **Direct3D 9, 11 and 12** that reduce the CPU cost of draw submission by merging contiguous draw calls and dropping redundant state calls. Each DLL sits next to a game's executable, requires no changes to the game, and is built for both x86 and x64.

> [!WARNING]
> FastBatch intercepts the graphics API by modifying vtables in memory. Anti-cheat systems may block the game or penalize your account for this. **Do not use it with online or anti-cheat-protected games.**

## Why this project exists

A draw call looks cheap in code, but before it reaches the GPU it goes through the Direct3D runtime and the graphics driver on the CPU:

```
Game -> Direct3D runtime -> GPU driver -> command buffer -> GPU
```

Every call makes the CPU do a fixed amount of work before anything reaches the GPU, whatever the call draws:

- **Validation.** The runtime checks the arguments and the combination of bound objects, such as a missing shader, an input layout that does not match the vertex shader, or a resource bound for reading and writing at once. D3D9 and D3D11 do this on every call. D3D12 does far less, because the application is responsible for correctness.
- **State tracking.** D3D9 and D3D11 keep a shadow copy of the device state to know what changed since the previous draw, and they resolve hazards on the application's behalf (for example, by unbinding a texture that is also a render target).
- **Resolving state at draw time.** Setting a shader or a render state is often cheap on its own, because the work is deferred. The driver combines everything that changed into hardware state when the next draw arrives, and may have to look up or patch the combination of shaders and states. D3D12 moves most of this to the application, but root arguments and descriptor bindings still have to be processed.
- **Translating to GPU commands.** The user-mode driver writes hardware packets into a command buffer and tracks the resources used, so that they stay resident and are synchronized correctly. D3D9 and D3D11 drivers also have to infer the barriers that D3D12 applications issue by hand.
- **Locks and memory traffic.** Runtimes and drivers take locks (such as the D3D11 immediate context's) and touch many separate data structures. With thousands of calls per frame these accesses often miss the CPU caches, so the real cost is higher than the instruction count suggests.

None of this depends much on how much geometry the call draws. A `DrawIndexed` over 300 indices and one over 900 cost the CPU about the same, so merging three calls into one removes roughly two thirds of that fixed cost. As a rough guide, a call costs from a few hundred nanoseconds to several microseconds, depending on the API, the driver and how much state changed since the previous draw, with D3D12 usually at the lower end. Measure instead of assuming.

**Driver submission pressure** happens when the CPU spends so long preparing and submitting commands that it cannot keep the GPU fed. The GPU sits idle and the frame rate drops. As a hypothetical example, 5,000 draws at 5 µs of CPU time each add up to 25 ms per frame, while 60 FPS allows about 16.7 ms for the whole frame.

Fixing this properly means changing how a game's renderer batches its work, which is not an option without the source code. FastBatch applies part of that work from the outside, at the API boundary.

## How it can be useful

- **Merging draws.** Three back-to-back calls such as `DrawIndexed(300, 0, 0)`, `DrawIndexed(300, 300, 0)` and `DrawIndexed(300, 600, 0)`, with no state change between them, can be submitted as a single `DrawIndexed(900, 0, 0)`.
- **Dropping redundant state.** Rebinding something that is already bound costs a call and can end a batch that could otherwise keep growing.
- **Batching user-pointer draws.** On D3D9, many small `*UP` draws can be collected into a ring buffer and submitted together.
- **Investigating a renderer.** The log and the D3D11/D3D12 diagnostics show how many draws a game issues and what breaks its batches.

It is most likely to help a **CPU-bound** game that issues many small, contiguous draws with the same state. It will make little difference when the GPU is the bottleneck, when state changes between most draws, or when the game already batches or instances well. Interception has its own CPU cost, so with nothing to merge the result can be neutral or slightly worse.

To measure the effect, compare frame times in the same scene with and without the DLL, using a tool such as PresentMon. A 40% reduction in draw calls does **not** mean 40% more FPS.

## What it does

| API | Draw merging | Redundant state removal |
|---|---|---|
| **D3D9** | `DrawPrimitiveUP` and `DrawIndexedPrimitiveUP` (through a ring buffer), and contiguous `DrawIndexedPrimitive` | Render states, texture stage states, sampler states and other bindings |
| **D3D11** | `Draw`, `DrawIndexed` and `DrawIndexedInstanced` (by index range or instance range), including deferred contexts | Shaders and pipeline state, constant buffers and shader resource views |
| **D3D12** | Single-instance `DrawIndexedInstanced` and `ExecuteIndirect` with contiguous arguments | PSO, root signatures, primitive topology, descriptor heaps, root descriptor tables and root CBV/SRV/UAV views |

Direct draws are merged only for list topologies, not strips. A pending batch is submitted before any call that could change its result.

## Requirements

- Windows
- Visual Studio 2026 (MSVC) with the C++ workload and the Windows SDK
- CMake 4.2 or later (needed for the `Visual Studio 18 2026` generator)
- A CPU with SSE2 (every x64 CPU has it). To build the x64 DLLs with AVX2 instead, configure with `-DFB_USE_AVX2=ON`

## Building

```bat
cmake --preset vs2026
cmake --build --preset release
```

This builds all three DLLs for x64 and x86.

| Configure preset | Build preset | Output |
|---|---|---|
| `vs2026` | `release` or `debug` | x64 and x86 |
| `vs2026-x64` | `release-x64` | x64 only |
| `vs2026-x86` | `release-x86` | x86 only |

Output path:

```
bin/<Release|Debug>/<x64|x86>/<d3d9|d3d11|d3d12>/<api>.dll
```

The `.def` files and forwarding thunks are generated at configure time from the system's own DLLs (using `dumpbin`). Every export keeps its name and ordinal, and those FastBatch does not implement are forwarded to the real DLL.

## Installation

1. Find out which API and architecture (32 or 64-bit) the game uses.
2. Copy the matching DLL into the folder of the game's **actual executable**, which is not always the launcher's folder.
3. Start the game. `FastBatch.ini` is created on first run if it does not exist.
4. Open `FastBatch_<exe-name>.log` in the same folder to check that the hooks were installed.

To uninstall, delete the DLL, the `.ini` and the log. If the folder already contains a wrapper with the same DLL name, back it up first (see [Chaining other wrappers](#chaining-other-wrappers)).

## Configuration

`FastBatch.ini` lives next to the executable. `1` is on and `0` is off. It is read only at startup. Options added by a newer version are appended to an existing file with their defaults.

| Section | Key | Default | Purpose |
|---|---|---|---|
| `[FastBatch]` | `D3D11_MergeDraws` | 1 | D3D11 draw merging, including instanced draws |
| `[FastBatch]` | `D3D9_MergeIndexedDraws` | 1 | Merge contiguous `DrawIndexedPrimitive` calls |
| `[FastBatch]` | `D3D9_BatchUP` | 1 | Master switch for batching *UP* draws |
| `[FastBatch]` | `D3D9_BatchUPVertex` | 1 | Batch `DrawPrimitiveUP` |
| `[FastBatch]` | `D3D9_BatchUPIndexed` | 1 | Batch `DrawIndexedPrimitiveUP` |
| `[D3D11]` | `InstancedBatching` | 1 | Merge `DrawIndexedInstanced` calls |
| `[D3D11]` | `InstanceRangeMerge` | 1 | Merge instance ranges when the vertex shader does not read `SV_InstanceID` |
| `[D3D11]` | `ConstantBufferDedup` | 1 | Drop identical constant buffer rebinds |
| `[D3D11]` | `ShaderResourceDedup` | 1 | Drop identical SRV rebinds |
| `[D3D11]` | `SkipUnchangedConstants` | 0 | **Experimental.** Skip constant buffer uploads identical to the previous one |
| `[D3D11]` | `UploadOnlyWhenUsed` | 0 | **Experimental.** Upload a constant buffer only when a draw or dispatch uses it |
| `[D3D11]` | `Diagnostics` | 0 | Log what breaks batches and suggest a configuration |
| `[D3D12]` | `DrawMerge` | 1 | Merge `DrawIndexedInstanced` calls |
| `[D3D12]` | `BindDedup` | 1 | Drop rebinds of descriptor heaps, the compute root signature, root descriptor tables and root CBV/SRV/UAV views that repeat what is already bound |
| `[D3D12]` | `Diagnostics` | 0 | Draw, binding, `ExecuteIndirect` and command queue statistics (see [Diagnostics](#diagnostics)) |
| `[Compat]` | `D3D11_ResyncAfterPresent` | 1 | Forget cached state after each `Present` (helps with overlays) |

### Chaining other wrappers

To use ReShade, Special K, dgVoodoo and similar tools alongside FastBatch, rename the other wrapper's DLL and point to it:

```ini
[Chain]
d3d11=d3d11_next.dll
```

The keys are `d3d9`, `d3d11` and `d3d12`. The value can be a file name relative to the game folder or an absolute path. Leave it empty to use the system DLL.

## Log

The log is recreated on every run and capped at 256 KB (when it reaches the limit, it is truncated and starts over). Every second or every 120 frames, a summary is written in this format:

```
[FastBatch] Frame N | Incoming: A | Submitted: B (-C%) | Redundant States Dropped: D | Flushes: E
```

`Incoming` counts the draws requested by the game, and `Submitted` counts those sent to the runtime.

## Diagnostics

`Diagnostics=1` (under `[D3D11]` and/or `[D3D12]`) adds extra lines to the log, written about every five seconds. It only **counts**: it never changes the data or draws that reach the runtime (on D3D11, constant buffer `Map` calls go through a CPU copy so uploads can be compared), but it costs a little CPU, so turn it off again after reading the numbers.

**D3D11** logs what ends batches and how redundant the binds are, counts constant buffer uploads and how many were unchanged, then ends with `suggest` lines proposing a configuration. The suggestion comes from activity counts, not from an FPS measurement.

**D3D12** logs, per window:

| Line | What it tells you |
|---|---|
| draw census, batch endings, redundant binds | How many draw-like calls the game makes, what ended each pending batch (draw, PSO, root arguments, barrier and so on), and how many index/vertex buffer, descriptor heap and root argument binds repeated what was already bound, and how many heap and root argument binds `BindDedup` dropped |
| `lists` | `Reset`, `Close` and `ExecuteBundle` counts (command list churn) |
| `ExecuteIndirect plain ...` | Plain `ExecuteIndirect` calls and how many merged. For the rest, the reason: no batch pending, another kind of batch pending, different command signature, different argument buffer, offset gap of up to 256 bytes or more, or offset going backwards. The reasons plus `merged` add up to `plain` |
| `ExecuteIndirect batch ended by ...` | What ended each pending `ExecuteIndirect` batch: the next `ExecuteIndirect` that could not merge, another draw, a PSO or root argument change, a barrier, and so on |
| `queue [type] ...` | Per command queue type: `ExecuteCommandLists` calls, lists per call (1, 2, 3-4, 5-8, 9+), CPU time spent inside the runtime call, calls issued within 200 µs of the previous one, `Signal` and `Wait` counts, and **calls with no Signal, Wait or Present since the previous call**, which is an upper bound on what coalescing submissions could remove |

Queue statistics are only collected for queues created after the device was hooked, and only when `[D3D12] Diagnostics=1`. FastBatch does not defer, merge or reorder queue submissions.

## Troubleshooting

| Symptom | What to try |
|---|---|
| No log is created | The DLL was not loaded. Check the folder, API, architecture and write permission |
| Graphical glitches in D3D9 | Turn off `D3D9_BatchUP` or `D3D9_MergeIndexedDraws`, one at a time |
| Graphical glitches in D3D11 | Turn off `InstanceRangeMerge`, `ShaderResourceDedup`, `ConstantBufferDedup` and `D3D11_MergeDraws`, one at a time |
| Problems in D3D12 | Try `BindDedup=0`, then `DrawMerge=0`. PSO, root signature and topology filtering have no switch, so remove the DLL to rule out FastBatch |
| Reduction close to 0% | Set `Diagnostics=1` to see what breaks the batches |
| Log says a D3D9 device was left unhooked because of `D3DCREATE_MULTITHREADED` | Expected: FastBatch does not touch those devices (see [Limitations](#limitations)) |
| Log says a pool is exhausted | The game created more objects than FastBatch tracks (see [Limitations](#limitations)); the extra ones simply run without optimization |

## Limitations

- `UploadOnlyWhenUsed` holds whole-buffer writes to constant buffers on the immediate context until a draw, dispatch, copy or command list may read them. It adds a memory copy per write and a check per draw, so it can cost more than it saves in a game that uses most of what it writes. It stops holding writes if `ID3D11Multithread` or an interface FastBatch does not intercept is requested.
- `SkipUnchangedConstants` covers whole-buffer `UpdateSubresource` and `Map(WRITE_DISCARD)` of constant buffers up to 64 KB on the immediate context. It stops itself if the context hands out an interface FastBatch does not intercept. It costs a copy and a comparison per upload, so measure before keeping it on.
- D3D9 devices created with `D3DCREATE_MULTITHREADED` are not hooked.
- D3D11 contexts with `ID3D11Multithread` protection enabled do not batch calls.
- D3D12 command lists successfully queried for newer interfaces (`ID3D12GraphicsCommandList1` and later) are passed through without optimization. This may cover many recent games.
- D3D12 `BindDedup` does not touch 32-bit root constants, index buffers or vertex buffers, and never drops anything on pass-through lists. Tools that record commands into a game's own command list behind FastBatch's back can make its view of the bound state stale; if an overlay misbehaves, try `BindDedup=0`.
- D3D12 queue statistics (`Diagnostics=1`) only cover queues created after the device was hooked, and observe submissions without changing them.
- There are fixed limits on tracked objects (for example, 2 D3D9 devices, 64 D3D11 contexts, 4 D3D12 devices, 128 D3D12 command lists and 16 D3D12 command queues). Objects beyond them are not optimized.

## C API (direct engine integration)

The DLLs also export functions for using FastBatch from your own code:

| Function | Description |
|---|---|
| `FB_WrapD3D9Device(device)` | Hooks a D3D9 device |
| `FB_WrapD3D11Context(context)` | Hooks a D3D11 device context |
| `FB_WrapD3D12CmdList(device, cmdList)` | Hooks a D3D12 command list |
| `FB_Flush(obj)` | Submits the pending batch |
| `FB_Destroy(obj)` | Submits the batch and restores the original vtable |
| `FB_GetD3D12CommandSignature(device, indexed)` | Returns the global draw or draw-indexed command signature |

The calling convention is `__fastcall` on x64 and `__stdcall` on x86. The returned "wrapper" is the original object with its vtable modified.

## Project layout

| File | Contents |
|---|---|
| `FastBatch.h` | Shared definitions, context pool and vtable cloning |
| `FastBatch.cpp` | `DllMain`, logging, configuration, `Present` hook and C API |
| `FB_D3D9.cpp` | D3D9 backend and proxy |
| `FB_D3D11.cpp` | D3D11 backend and proxy |
| `FB_D3D12.cpp` | D3D12 backend and proxy |
| `cmake/FBGenDef.cmake` | Export and thunk generator |
| `CMakeLists.txt`, `CMakePresets.json` | Build |
