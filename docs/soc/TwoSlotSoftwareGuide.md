# Two-slot builds: software developer's guide

This guide is for people writing host software (`riscq.run` callers, the quOS backend, board
tools) against a build with two program slots per core. It covers what changes for programs and the
host, how to start and switch cores, and the rules that keep timeslices from interfering.

The hardware design is described in [CoreSwitch.md](CoreSwitch.md). Everything here is
backward compatible: on a two-slot build, the old flow (`riscq.run.setup` / `rerun` / `run`) still
works unchanged. You only need this guide to overlap loading with execution.

## 1. What you get

A two-slot build gives every core two program slots, A and B, and a **switch unit**. While a
timeslice runs from one slot, you load the next timeslice into the other slot. The host's accesses
never change the running core's timing. Then one of two things happens:

- you **switch now** with one register write; or
- you **arm** the switch, and the hardware performs it by itself as soon as the running timeslice
  has finished, including its last queued pulses.

A switch restarts a chosen set of cores together. Each core starts from its chosen slot, and all of
them leave reset on the same dspClk cycle. Cores not in the set stay in reset.

| | One-slot build | Two-slot build |
|---|---|---|
| Programs per core | 1 | 2 (slots A, B) |
| Start | global reset, all cores | any subset, each from its own slot, same cycle |
| Host access to a running core's RAM | may delay instruction fetch | never changes the core's timing |
| Gap between timeslices | host poll + reload (~ms) | 50 dspClk cycles after the last core is idle (+ optional delay) |

## 2. Builds and configs

A build is two-slot when its config has `"mem_slots": 2`:

| Config | Use |
|---|---|
| `software/configs/zcu216-16q-430-q32-m8k-s2.json` | 16-qubit ZCU216 bitstream, 430 MHz, `queue_depth` 32, two slots of 8,192 words |
| `software/configs/sim-2q-s2.json` | 2-core co-sim (`cosim_s2` pytest fixture) |

- `mem_depth` is the size of **one slot**. Programs are compiled and linked for one slot, and
  `SocMap.mem_bytes` is the slot size in bytes.
- Both slots must fit the core's 64 KB host window, so `mem_depth` ≤ 8,192 with two slots.
- `mem_slots` defaults to 1. A config without it builds the same hardware as before.
- **On the board:** install the updated `riscq` package before loading a two-slot bundle. Older
  versions reject `mem_slots` as an unknown config field. Programs must be compiled against the
  `-s2` config, because the board refuses job files built for another config.

## 3. Memory model

### What a program sees

A program sees its slot at `0x80000000`, `mem_bytes` long, exactly as on a one-slot build. The
linker script, `start.S`, the stack at the top of RAM and `riscq_map.h` are all unchanged. The same
image runs unmodified from either slot, so you compile once and load it into whichever slot is free.
A program cannot see or address the other slot.

### What the host sees

The host addresses both slots physically, whichever one is running:

| | Host address |
|---|---|
| Slot A of core `c` | `m.imem(c, 0)` = `m.imem(c)` (as before) |
| Slot B of core `c` | `m.imem(c, 1)` = `m.imem(c) + m.mem_bytes` |
| A program variable in slot `s` | `m.to_host_addr(c, prog.var_addr(name), s)` |

### What is shared between the slots

Only the program RAM is duplicated. Everything else belongs to the core, not to the slot:

| Resource | Shared by both slots | Consequence |
|---|---|---|
| Envelope RAMs (per core and channel) | yes | **Do not load envelopes into a core while it runs** a timeslice that uses them. Stop it first (§8). |
| Host window (`host=True` arrays, 16 MB of DDR per core) | yes | Both slots write the same DDR offsets: timeslice N+1 can overwrite N's results before you read them. Keep results that must survive a switch in **core RAM** (plain `Array`, which lives in the slot). |
| Timed queues, generators, decoder | yes | Handled by the hardware: an armed switch waits until they are empty (§5). |
| Mailboxes, hub, `done` | reset at every switch | Nothing carries over between timeslices. |

## 4. Core states and the run mask

Three things decide whether a core runs:

```
core runs  ⇔  HOST_RESET = 0  and  no switch in progress  and  core's bit in the active run mask = 1
```

- **`HOST_RESET`** (offset 0x0, `rq.reset()`) is the old global reset. It still holds every core
  when set. It powers up set.
- **The active run mask** (`ACTIVE_MASK`) powers up as all cores, with the active slot word
  (`ACTIVE_SLOT`) at all slot A. With these defaults, the old protocol of writing `HOST_RESET` 1
  then 0 behaves exactly as on a one-slot build.
- **A switch** (§5) replaces the active mask and slot word, resets every core for 48 cycles, then
  releases the cores in the new mask together.

**To use switches, release `HOST_RESET` once and leave it released.** Empty the run mask first, so
that releasing it starts nothing:

```python
rq.wait_switch_ack(drv, m, rq.switch_now(drv, m, {}))   # active mask = no cores
rq.reset(drv, m, on=False)                               # legacy level off; the switch unit owns the cores
```

Do not mix the two protocols while a timeslice runs. `rq.load`, `rq.setup`, `rq.rerun` and
`rq.run` assert `HOST_RESET`, which stops every core and cancels nothing in the switch unit.

Cores outside the active mask are held in reset, so the `park_core` self-loop is not needed in the
switch flow.

## 5. Switch operations

All three operations take a `{core: slot}` dict. The cores in the dict form the new run mask.

### Switch now

```python
seq = rq.switch_now(drv, m, {0: 1, 3: 0})   # cores 0 (slot B) and 3 (slot A) run; all others held
rq.wait_switch_ack(drv, m, seq)
```

This resets every core immediately and releases the listed ones together, 50 dspClk cycles after
the command reaches the hardware. It also cancels any armed switch. If a timeslice was still
running, it is cut short.

### Arm

```python
seq = rq.arm_switch(drv, m, {0: 0, 3: 1}, delay=0)
rq.wait_switch_ack(drv, m, seq)
```

This stores the next timeslice's mask and slot word in registers separate from the active ones, so
arming does not disturb the running timeslice. The hardware fires the switch on the first cycle at
which **every core of the active run mask** is both:

- **done:** the program has returned from `main`, and `start.S` has set the core's `done`
  register; and
- **idle:** none of the core's channels holds a queued (not yet played) pulse or parameter entry,
  no pulse window is open, nothing is entering its posted link, and all of this has held for 64
  cycles. The 64 cycles cover the last readout result.

The switch then starts `delay` dspClk cycles later. The new cores run from 50 + `delay` cycles after
that first cycle. Points to note:

- **Arming after the timeslice has already finished is fine:** the condition is a level, so the
  switch fires as soon as the arm lands.
- **A job that leaves pulses queued far ahead is switched out only after they have played.** That
  is the point of the idle condition: its pulses can never leak into the next job's timeslice.
- **A core that never finishes blocks the armed switch indefinitely.** Use disarm or switch now.
- **With an empty active mask, an armed switch fires immediately.**
- **The switch fires once.** Arm again for the next timeslice.
- **Freeze the target slots once you arm.** The switch can fire at any moment after arming, so
  finish loading the target slots before you arm, and do not touch them until the switch has
  happened.

### Disarm

```python
st = rq.wait_switch_ack(drv, m, rq.disarm_switch(drv, m))
fired = st["count"] != count_before_arm
```

Disarm cancels an armed switch, including one already waiting out its delay. Once the disarm is
acknowledged, `count` tells you whether the switch had already started. If it had not, it never
will. The running timeslice is not touched; let it finish, or stop it with
`switch_now(drv, m, {})`.

### Commands are processed one at a time

Each command crosses into the DSP clock domain with a handshake. While one is in flight
(`cmd_busy`), a further command write is **dropped**. `rq.switch_now` / `arm_switch` /
`disarm_switch` check this and raise `RuntimeError` instead of writing. Call `wait_switch_ack`
after each command and this never happens.

## 6. Status and accounting

```python
st = rq.switch_status(drv, m)
```

| Key | Meaning |
|---|---|
| `count` | switches started so far (monotonic, wraps at 2³²) |
| `release_time` | `refTime` on the first cycle the latest switch's cores ran |
| `done_time` | `refTime` when the timeslice that the latest switch ended was all done; **0** if a switch-now cut it short |
| `armed` | a switch is armed and waiting |
| `switching` | a switch is in its delay or reset phase |
| `acked_seq` / `issued_seq` | sequence number of the last processed / last issued command |
| `cmd_busy` | a command is still crossing; further command writes are dropped |
| `active_mask`, `active_slot` | run mask and slot word in effect (bit *i* = core *i*) |

- **Consistent reads:** `switch_status` reads `SWITCH_COUNT` first. That read latches the two
  64-bit times, so `release_time` and `done_time` always belong to the switch `count` describes,
  even if a switch happens during the read.
- **Units:** both times are `refTime`, the free-running 64-bit dspClk counter (2.326 ns per count at
  430 MHz). A program's `now()` is the low 32 bits of `refTime + TIME_OFFSET`, a few cycles later.
  Compare differences, not absolute values.
- **The idle gap** of a switch is `release_time - done_time`: 50 cycles plus `delay` when the
  switch was armed before the timeslice finished and its last pulse ended well before its `done`.
  It is longer when the switch had to wait for queued pulses, or when the arm arrived after the
  timeslice had already finished. The gap then includes the host's lateness, which is exactly what
  you want to account.
- **`HOST_DONE`** (`rq.poll_done`) works as before, for the timeslice now running. Every switch
  clears all its bits, and cores outside the run mask never set theirs.

## 7. Python API (`riscq.run`)

Slot-aware helpers. `slot` defaults to 0 everywhere, so one-slot code is unchanged.

| Function | |
|---|---|
| `load_program(drv, m, core, image, slot=0)` | write the flat image into a slot |
| `write_var(drv, m, core, prog, name, value, slot=0)` | write an int32 global |
| `read_var(drv, m, core, prog, name, slot=0)` | read an int32 global |
| `read_array(drv, m, core, prog, name, n=None, slot=0)` | read an int32 array |
| `park_core(drv, m, core, slot=0)` | write the `j .` park word (not needed in the switch flow) |
| `switch_now(drv, m, {core: slot})` → seq | switch now |
| `arm_switch(drv, m, {core: slot}, delay=0)` → seq | arm a switch for completion |
| `disarm_switch(drv, m)` → seq | cancel an armed switch |
| `wait_switch_ack(drv, m, seq, timeout=1_000_000)` → status | wait until `seq` is processed and no switch is in progress. Timeout is in dspClk cycles on the co-sim, 1 s of wall time on hardware |
| `switch_status(drv, m)` → dict | §6 |

`SocMap` additions: `mem_slots`, `imem(core, slot=0)`,
`to_host_addr(core, cpu_addr, slot=0)`, and the `HOST_*` register offsets in §10.

**Not yet slot-aware.** These still address slot A only: `load_tables`, `write_params`,
`write_array`, `check_magic`, `setup`, `load`, `rerun` and `run`, as do the board server's batch
RPCs (`remote_load`, `remote_rerun`). Until they gain a `slot` argument, do the equivalent with
`m.to_host_addr(core, prog.var_addr(name), slot)` and `drv.write32` / `drv.write_block`, for example
to check the magic word:

```python
assert rq.read_var(drv, m, core, prog, "__rq_magic", slot=s) == rq.MAGIC
```

On hardware through `RemoteDriver`, every call above is one network round trip per register
access. That is correct, but slow compared with the server-side batch RPCs the one-slot flow uses.

## 8. Recipes

### Run one program from slot B

```python
prog = Program.from_image(compile_c(SRC, m))
rq.wait_switch_ack(drv, m, rq.switch_now(drv, m, {}))
rq.reset(drv, m, on=False)
rq.load_program(drv, m, 0, prog.image, slot=1)
rq.write_var(drv, m, 0, prog, "seed", 7, slot=1)
rq.wait_switch_ack(drv, m, rq.switch_now(drv, m, {0: 1}))
rq.poll_done(drv, m, [0])
out = rq.read_array(drv, m, 0, prog, "out", slot=1)
```

### Pipelined timeslices

Timeslice *k* uses slot `k % 2` on every core it runs on. Load the next timeslice while the current
one runs, arm, wait for the switch, then read the finished timeslice's results from its slot while
the next one runs.

```python
import time

def wait_switch(drv, m, count):
    """Wait until the switch counter passes `count`; returns the status."""
    while True:
        st = rq.switch_status(drv, m)
        if st["count"] != count and not st["switching"]:
            return st
        drv.sim.advance(500) if hasattr(drv, "sim") else time.sleep(20e-6)

def load_slice(drv, m, ts, slot):
    """ts: {core: (prog, params)} — image + params into `slot` (envelopes: see the rules)."""
    for core, (prog, params) in ts.items():
        rq.load_program(drv, m, core, prog.image, slot=slot)
        for name, v in params.items():
            rq.write_var(drv, m, core, prog, name, v, slot=slot)

rq.wait_switch_ack(drv, m, rq.switch_now(drv, m, {}))
rq.reset(drv, m, on=False)

load_slice(drv, m, slices[0], 0)
st = rq.wait_switch_ack(drv, m, rq.switch_now(drv, m, {c: 0 for c in slices[0]}))
for k in range(1, len(slices) + 1):
    cur, slot = slices[k - 1], (k - 1) % 2
    if k < len(slices):
        load_slice(drv, m, slices[k], k % 2)        # into the free slot, while `cur` runs
        rq.wait_switch_ack(drv, m, rq.arm_switch(drv, m, {c: k % 2 for c in slices[k]}))
        st = wait_switch(drv, m, st["count"])
        gap = st["release_time"] - st["done_time"]   # idle cycles between the two timeslices
    else:
        rq.poll_done(drv, m, list(cur))              # the last one: no switch follows
    for core, (prog, _) in cur.items():              # `cur` has ended; its results are in `slot`
        results[k - 1][core] = rq.read_array(drv, m, core, prog, "ts", slot=slot)
```

Notes on the loop:

- Reading timeslice *k−1*'s results while *k* runs is safe: host reads never change a running
  core's timing.
- Results of *k−1* sit in slot `(k−1) % 2` until timeslice *k+1* is loaded there, so read them
  before the next `load_slice`. The loop above does.
- Loading takes the time it takes (about 160 ns per word on the ZCU216). If timeslice *k* finishes
  before the load and arm of *k+1* complete, the cores simply wait finished, and the switch fires
  when the arm lands. `gap` then shows the host's lateness.
- This loop, with these exact helpers, is checked on the `sim-2q-s2` co-sim over four timeslices
  with changing core sets.

### Stop everything

```python
rq.wait_switch_ack(drv, m, rq.disarm_switch(drv, m))      # nothing armed any more
rq.wait_switch_ack(drv, m, rq.switch_now(drv, m, {}))     # all cores held
```

### Change envelopes

Envelope RAM is per core and channel, shared by both slots. Load new envelopes only into cores that
are **not** running. The simplest safe pattern:

1. Leave such a core out of the next timeslice, or let the current timeslice finish.
2. Once `poll_done` shows it finished and the switch to a timeslice without it has happened, write
   the envelopes (`rq.load_envelopes`).
3. Include it again from the following timeslice.

Alternatively, `switch_now(drv, m, {})` stops all cores at once.

### Go back to the one-slot protocol

```python
rq.wait_switch_ack(drv, m, rq.disarm_switch(drv, m))
rq.wait_switch_ack(drv, m, rq.switch_now(drv, m, {c: 0 for c in range(m.params.qubit_num)}))
rq.reset(drv, m, on=True)
# now rq.setup / rq.rerun / rq.run work exactly as on a one-slot build (slot A, all cores)
```

## 9. Rules

1. Release `HOST_RESET` once, after emptying the run mask. Do not call `rq.load` / `setup` /
   `rerun` / `run` while using switches (§4).
2. Never write the slot a core is running from, except the program's own variables (the mid-run
   input path, as on one-slot builds).
3. Finish loading the target slots before arming. After arming, do not touch them until the switch
   has fired or been disarmed.
4. Read a timeslice's results before loading the slice after next into the same slot.
5. Do not load envelopes into a running core (§8).
6. Keep results that must survive a switch in core RAM, not the host window (§3).
7. Issue one switch command at a time: call `wait_switch_ack` after each.
8. Compare `refTime` values as differences.
9. A host-written program input must live in `.data`: mark it `RQ_PARAM` or give it a nonzero
   initialiser. `start.S` zeroes `.bss` at boot, so a value the host wrote into a zero-initialised
   global (`volatile int32_t seed = 0;`) is wiped before `main` runs. This is not specific to
   two-slot builds, but it is easy to hit when writing parameters into a slot ahead of time.

## 10. Register reference

Offsets from `m.host_ctrl`. The names are `SocMap.HOST_*` constants. These registers exist only on
two-slot builds.

| Offset | Name | Access | Reset | Meaning |
|---|---|---|---|---|
| 0x58 | `HOST_RUN_MASK` | r/w | all cores | run mask the next command carries |
| 0x5C | `HOST_RUN_SLOT` | r/w | 0 | slot word the next command carries (bit *i*: core *i* runs from slot B) |
| 0x60 | `HOST_SWITCH_DELAY` | r/w | 0 | armed switch: dspClk cycles between completion and the switch |
| 0x64 | `HOST_SWITCH_CMD` | w | — | `SWITCH_NOW` 1, `SWITCH_ARM` 2, `SWITCH_DISARM` 3. Latches 0x58–0x60. Dropped while `cmd_busy` |
| 0x68 | `HOST_SWITCH_COUNT` | r | 0 | switches started; **reading it latches 0x6C–0x78** |
| 0x6C / 0x70 | `HOST_SWITCH_TIME_LO/HI` | r | 0 | `release_time` |
| 0x74 / 0x78 | `HOST_DONE_TIME_LO/HI` | r | 0 | `done_time` |
| 0x7C | `HOST_SWITCH_STATUS` | r | — | [0] armed, [1] switching, [15:8] acked seq, [23:16] issued seq, [31] cmd busy |
| 0x80 | `HOST_ACTIVE_MASK` | r | all cores | run mask in effect |
| 0x84 | `HOST_ACTIVE_SLOT` | r | 0 | slot word in effect |

The `rq.*` helpers write 0x58–0x60 then 0x64 for every command. If you drive the registers
directly, do the same, and check bit 31 of 0x7C first.

## 11. Testing

`software/tests/test_switch.py` runs on the `cosim_s2` fixture (`pytest --cosim
tests/test_switch.py`, about 3 minutes including the model build). It is the executable
specification of everything in this guide:

- both slots are host-readable and writable;
- the same image runs from either slot;
- host traffic does not move a single instruction timestamp;
- a masked start releases its cores on the same cycle;
- an armed switch's delay is exact;
- an armed switch waits for queued pulses;
- disarm is unambiguous;
- the old reset protocol still works.

New host code for the switch flow should get a co-sim test there first. The co-sim is cycle-exact,
and `drv.sim.advance(n)` lets a test wait in dspClk cycles.

## 12. Status

| | |
|---|---|
| RTL and co-sim | implemented; 8/8 switch tests and the existing suite pass |
| `zcu216-16q-430-q32-m8k-s2` bitstream | built, timing met at 430 MHz (WNS +0.032 ns); not yet run on hardware |
| Python run layer | slot-aware basics and switch helpers (§7); batch functions and board-server RPCs not yet slot-aware |
| quOS backend (`riscq_backend/qpu.py`) | still uses the one-slot `rq.load` / `rq.rerun` flow |
