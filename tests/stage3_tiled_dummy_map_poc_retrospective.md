# Stage 3 TiledDummyMap POC retrospective: where the hypothesis failed

Date: 2026-12-29

Status: the step 3 `TiledDummyMap` proxy POC was aborted and reverted; the
experiment record is in `tests/stage0_tiled_trace_findings.md`
(`47f4672`). This note keeps the follow-up analysis of why the initial POC
hypothesis did not survive contact with the proxy constraints and DeathLoop
runs.

## Short version

The initial hypothesis was not cleanly falsified -- it was never actually
implemented. The POC failed first at the translation from the probe fixture to
the proxy, and that failure changed the DeathLoop outcome enough that it
cannot be read as a test of the zero-dummy-tile hypothesis.

## What the probes had actually proven

The controlled BC probes established a narrow, read-only data path:

- On K6000, sampling/loading a **never-mapped** or **explicit-NULL**
  high-resolution BC mip TDRs.
- Intel Tier 3 returns zero for the same access.
- The fixture `tiled_t2_bc_dummy_mapped_mip` used a heap with **4 zero-filled
  dummy tiles + 1 real packed-tail tile**, mapped standard tiles to shared
  dummy tile 0, and preserved the tail mapping. That passed on Intel, K6000,
  and K6000+E2 overlay: high-res reads returned zero and the packed tail still
  loaded `0.251`.

So the validated hypothesis was specifically:

> Map never-mapped standard mip tiles to **zero-filled dummy tile(s)** while
> preserving the game's packed-tail mappings.

## Where the POC broke

To keep the POC small, the prototype did **not** create or zero a dummy tile
pool. Instead it re-issued `UpdateTileMappings` with `REUSE_SINGLE_TILE`,
aliasing every standard tile to the packed-tail heap offset from the game's
original call.

That relied on an assumption that turned out to be wrong: that there would be a
spare mapped tile we could safely reuse. There wasn't. The game's heaps
(offsets `0..602` across three heaps in the DeathLoop runs) are entirely
consumed by real packed-tail data.

The probe exposed this immediately:

- `tiled_t2_bc_nevermapped_mip` with the POC active did not TDR, but its
  high-resolution mip 0 sample/load returned the packed-tail color
  `r=0.2510` instead of zero.
- Detail was `sample_zero_ok=0 load_zero_ok=0 tail_mode=packed`,
  classification `OK_INCORRECT`.

So the "dummy" mapping was actually an **alias to real packed-tail data**, not
a zero dummy tile. That also introduces a second semantic break: on real
Tier 2, writes to unmapped tiles are dropped; under this alias, any
write/render/clear to a standard mip now hits the shared packed-tail tile and
can corrupt content the game actually uses. The probe only tested reads, so it
did not validate that side effect.

## What happened in DeathLoop

The shape coverage matched the trace exactly:

- 1,813 reserved resources/mappings were packed-tail-only or fully packed.
- The 1,799 resources with packed-tail-only mappings matched the **1,799
  `[tiled_dummy]` substitutions** in each run.
- The other 14 resources had fully packed chains and were correctly left
  alone.

But the three POC-active launches did not get past the second-loading point.
Each reached 1,799 substitutions, logged up to roughly sequence 7271, and then
the process vanished abruptly ~58-60 s after launch:

- No `rollup` or `DLL_PROCESS_DETACH` lines.
- No Display 4101 TDR event.
- No WER crash report or Application Error recorded.
- Run4 (with `PsoTrace=1`) also showed `GetDeviceRemovedReason` returning
  `S_OK` up to near the end.

The clean control (`TiledDummyMap=0`) reproduced the expected failure: Display
4101 TDR at `23:47:34.584` with `D3DDRED2` and
`DeviceRemovedReason=0x887A0006`.

So the POC did not demonstrate mitigation. It seems to have changed the failure
mode -- possibly alias-induced corruption/crash, possibly a GPU fault that
terminated the process without a logged TDR -- but without a crash dump the
exact termination cause is unresolved. What we can say is that the absence of a
TDR event is not a pass.

## Why the real version was not a small POC

Implementing the validated mechanism requires more than adjusting the mapping
arrays:

- `UpdateTileMappings` takes a single `pHeap` per call, so game-packed-tail
  ranges and proxy-dummy ranges must be decomposed into separate calls.
- The proxy must own a compatible tiled-texture `ID3D12Heap`.
- At least one tile must be zero-filled; D3D12 has no direct heap memset, so
  that requires creating a resource on the heap and zeroing through GPU
  commands (queue/command list/fence).
- That brings device/queue/resource lifetime, cleanup on detach, multi-device
  and threading handling, plus preserving later game mappings to standard
  tiles.
- Even then, a single shared dummy tile does not emulate Tier 2 dropped writes
  if the game ever renders/copies into those tiles.

That crosses the agreed "significant surface" threshold.

## Is the core hypothesis dead?

No. The evidence still supports the leading hypothesis: unmapped/NULL
high-resolution BC reads TDR on K6000, and zero-filled dummy mapping removes
that TDR in the controlled probe. What failed was the assumption that a cheap
`REUSE_SINGLE_TILE` alias could stand in for a proxy-owned zero tile pool, and
therefore the POC's ability to test the hypothesis in DeathLoop.

If this is ever revisited, it would need a separate, larger design for a
proxy-owned zero tile pool -- and it would still only address the read path,
leaving other Tier 2 gaps (`CheckAccessFullyMapped`, clamp/status, Min/Max,
write-drop semantics) outside a mapping-only mitigation.

## Evidence paths

- Prototype diff: `build/stage3_tiled_dummy_map_poc.diff`
- Probe log/results: `build/step3_dummy_map_probe_k6000.log`,
  `build/step3_dummy_map_probe_k6000_results/`
- DeathLoop POC runs: `build/stage3_deathloop_dummy_map_k6000_run{1,4,5}*`
- DeathLoop control: `build/stage3_deathloop_control_k6000*`
- Screenshot at 45 s: `build/stage3_poc_run5_45s.png`
- Step 3 abort record: `tests/stage0_tiled_trace_findings.md`
