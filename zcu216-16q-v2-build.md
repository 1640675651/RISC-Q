# Build request: 16-core 430 MHz bitstreams with the faster pulse launch

This asks for a rebuild of the 16-core ZCU216 bitstream from a branch that merges RISC-Q `main`
(commit 9708380, "faster pulse launch") into `16qubit`. The build flow, floorplan and clocking are
the same as for the earlier 16-core builds ([zcu216-16q.md](zcu216-16q.md)); only the source and the
config names differ.

The merged design has been checked in simulation on a 3-core build only. A simulation of the
two-slot build is running in parallel with this request. If it finds a problem in the hardware, the
build below will have to be repeated from a fixed source; that is accepted.

## 1. Get the source

The merge is delivered as a patch on top of `origin/16qubit` at commit `7e62d1e`.

```bash
git fetch origin
git checkout -b v2-build 7e62d1e
git apply --index RISC-Q-main-merge.patch
```

`git apply` prints three "new blank line at EOF" whitespace warnings; they are expected.

Check that it applied:

```bash
grep -c hold_puts_until software/fw/riscq.h          # prints 3
ls software/configs/zcu216-16q-430-q32-m8k*-v2.json  # two files
git status --short | grep -c '\.rej'                 # prints 0
```

The submodules are unchanged (`ext/SpinalHDL` stays at v1.15.0), so no submodule update is needed.

## 2. Build

Two builds, in this order of priority. Run both at once if the workstation has the memory (32 GB
each); otherwise run the first and start the second when it finishes.

**First: two program slots per core.** This one bitstream serves both the one-slot and the
pipelined mode of the software.

```bash
mkdir -p build/zcu216-16q-430-q32-m8k-s2-v2
vivado-scripts/riscvsoc-bd/build-riscvsoc-bd.sh \
    RISCQ_CONFIG=software/configs/zcu216-16q-430-q32-m8k-s2-v2.json \
    RISCQ_PROJ_NAME=zcu216-16q-430-q32-m8k-s2-v2 \
    RISCQ_SPAN=5 \
    2>&1 | tee build/zcu216-16q-430-q32-m8k-s2-v2/build.out
```

**Second: one program slot per core.** A fallback in case the two-slot build misses timing or the
two-slot simulation finds a problem.

```bash
mkdir -p build/zcu216-16q-430-q32-m8k-v2
vivado-scripts/riscvsoc-bd/build-riscvsoc-bd.sh \
    RISCQ_CONFIG=software/configs/zcu216-16q-430-q32-m8k-v2.json \
    RISCQ_PROJ_NAME=zcu216-16q-430-q32-m8k-v2 \
    RISCQ_SPAN=5 \
    2>&1 | tee build/zcu216-16q-430-q32-m8k-v2/build.out
```

Notes:

- `RISCQ_SPAN=5` is required, as for every 16-core build.
- Do not use `RISCQ_SKIP_GEN=1` and do not reuse an earlier build folder: the generated design
  differs from every earlier build. Generation of both configs was checked on another machine and
  takes about half a minute each once `mill` has compiled the sources.
- The two `-v2` configs are the existing `zcu216-16q-430-q32-m8k-s2` and `zcu216-16q-430-q32-m8k`
  configs with a new `name`. The name is what keeps the board from loading programs compiled for
  the old hardware, so please do not build under the old names.
- Do not set `RISCQ_RFB`. It is a new option from `main` for a different RF board.

## 3. What changed in the hardware

For judging the timing result. All of it is in the cores' data path, between each CPU and its
pulse channels:

- The CPU completes a store when the store buffer accepts it, and buffered stores leave one per
  cycle without waiting for each other's acknowledgement (`RiscqParam.storeNoRsp`,
  `PostedStoreShim`).
- The pipeline stages in front of the put window and the control block were removed
  (`RiscvSoc.scala`: the two `setUpConnection(a = StreamPipe.FULL, d = StreamPipe.FULL)` lines).
  This shortens latency but puts more logic in one cycle on the core's data bus.
- The put bridge gained a time compare that holds the put stream until a given time
  (`PutBridge`), and the pulse parameter buffer gained a one-store "play at" address and one
  register stage on the phase offset (`PulseParamBuffer`).
- `fetchLatency` went from 4 to 5.

The floorplan (`pblocks-bd.tcl`), the converter setup and the clocking are unchanged.

## 4. What to expect

**Timing is the uncertain part.** The earlier builds closed with little margin: WNS +0.016 ns for
the first 430 MHz build and +0.032 ns for the two-slot build. The upstream author reports their own
6-qubit layout meeting 500 MHz with these changes, but not this 16-core layout.

If timing misses, in this order:

1. Run the incremental pass with the same project name:
   ```bash
   vivado-scripts/riscvsoc-bd/close-incremental.sh RISCQ_PROJ_NAME=zcu216-16q-430-q32-m8k-s2-v2 RISCQ_SPAN=5
   ```
   If it closes, write the bitstream and XSA from `routed_incr.dcp`.
2. Report the miss rather than changing the source or lowering `dsp_freq_hz`: WNS, the number of
   failing endpoints, and the modules on the worst few paths. If the worst paths are on the core's
   data bus (`riscqFiber`, `posted_bridge`, `memMapFiber`), the fix is to put back the two pipeline
   stages named above. That changes the measured store timing, so it will be done on our side and
   sent as a new patch.

The board can only be clocked at 430 MHz or 500 MHz with this clock tree, so a frequency in between
is of no use.

**Area** should be within a percent of the earlier builds; the additions are a few registers and a
comparator per core.

The expected critical warnings are the same as before: `BD 41-1348` and `IP_Flow 19-4751` (three
times).

## 5. What to send back

For each build:

- `PulseTableSoc.xsa` and `PulseTableSoc.bit`;
- `timing_impl.rpt`, `cones_impl.rpt` and `util_impl.rpt` (and `timing_incr.rpt` if the incremental
  pass was run);
- post-route WNS and WHS, the number of failing endpoints, LUT and FF utilisation, the build time,
  and which fallback steps were needed, if any.
