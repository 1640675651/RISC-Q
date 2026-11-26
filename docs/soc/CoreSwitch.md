# Program slots and the core switch

A build with `"mem_slots": 2` gives every core two program slots and a **switch unit** that restarts
any subset of cores, each from its chosen slot, on the same dspClk edge. The host loads timeslice
N+1 into the idle slot while timeslice N runs, then switches with one write, or arms the switch so
the hardware performs it by itself when N completes. Builds with `mem_slots` 1 (the default)
generate the same RTL as before this feature.

Host-software usage (protocol, recipes, rules) is in [TwoSlotSoftwareGuide.md](TwoSlotSoftwareGuide.md).
This implements the requirements in `PIPELINED_LOAD_REQUIREMENTS.md` (R1–R19). The register
offsets are in `riscq.map.SocMap.HOST_*`, and the host helpers in `riscq.run` are `switch_now`,
`arm_switch`, `disarm_switch`, `switch_status` and `wait_switch_ack`. The tests are in
`software/tests/test_switch.py` (config `sim-2q-s2`).

## Memory

- Each core's RAM is `2 × mem_depth` words. `mem_depth` stays the size of **one** slot, and it is
  what programs link against: the stack sits at the top of the slot and `fetchPcWidth` covers one
  slot.
- The host addresses the RAM physically: slot A at offset 0 of the core's window, slot B at
  `mem_depth × 4` (`SocMap.imem(core, slot)`). Both slots fit the core's 64 KB window. At
  `mem_depth` 8192 that is two cascaded UltraRAMs per core.
- The core sees its slot at `0x80000000`: the slot select is the RAM's top address bit, driven by a
  core-local register (`RiscvSoc.slotReg`). There is no logic on the CPU's address paths.

## Host access during a run (R5, R6)

`SlotMemMux` (in `RiscvSoc`) steers the two RAM ports:

- **Port 1 is instruction fetch alone.** The round-robin arbiter that used to share it with the host
  is gone from the fetch path.
- **Port 0 is CPU data plus the host, CPU first.** The host's slave (`hostMemFiber`, a
  `TileLinkCpuMemLogic` with `withGrant`) accepts a beat only on a cycle the CPU's data side leaves
  free. The RAM takes a beat every cycle at a fixed latency, so the CPU never waits, and a core's
  instruction timing is identical with or without host traffic, in either slot. The data side is
  single-outstanding, so at least 3 of every 4 cycles are free for the host.
- The host still enters through the same `iMemLoad` node, so the d-channel rule (4 in flight ≤ 14
  buffered) is unchanged.

## Per-core reset (R8, R10)

Each core gets its own reset, `coreResets(i) = RegNext(legacy | hold | !runMask(i))`. Here `legacy`
is the old `HOST_RESET` level and `hold` is the switch unit's hold. The reset enters every
`RiscvSoc` as a port named `coreReset`, so the cores stay one shared module. `riscqReset` stays the
hub's reset (`legacy | hold`).

A switch resets exactly what `riscqReset` resets today: the CPU, the control block and `done`, the
posted-store adapter, the put/host-window bridges, the result sinks and mailboxes, and the hub.

**It does not clear the timed queues, generators, decoder, link pipes, `hubQ`, `refTime` or either
slot's RAM**, and neither did `riscqReset`. That is why the armed switch waits for `idle` (below).
The hold is 48 cycles, which flushes the link pipes and `hubQ` into cores that are still held.

## The switch unit (`CoreSwitch`, dspCd)

- **Now** (`SWITCH_CMD` = 1): `hold` rises on the next cycle, with the new run mask and slot word.
  48 cycles later `hold` falls, and the masked cores leave reset one register later, all on one
  edge. With the default registers (all cores, slot A) this is the old write-1-then-0 reset pulse.
- **Arm** (`SWITCH_CMD` = 2): stores {mask, slot word, delay} in registers separate from the active
  ones. The switch fires on the first cycle `t0` at which every core of the current run mask is
  both:
  - `done`, delayed 4 cycles so that a play pushed just before `done` has already reached `idle`;
  - `idle`: none of the core's channels holds an unplayed queue entry or an open window, nothing
    has entered its posted down-link, and both have stayed true for 64 cycles (which covers the
    decoder's last result and the up-link).

  `hold` rises at `t0 + 1 + delay`. Trigger to release is therefore a constant `delay + 50` cycles
  (R9 measured from the trigger; with delay 0 it is under 64).
- **Disarm** (`SWITCH_CMD` = 3): cancels an armed or delaying switch. A command beats a same-cycle
  trigger. `count` increments when a switch *starts*, so once the disarm's sequence number is acked,
  `count` says whether the switch fired.

### Why the idle condition

The firmware's last store sets `done` while its last plays may still be queued: up to
`queue_depth` entries ahead, about 1 µs at depth 32. Before this feature, the 0.75 ms load hid that
tail. A sub-µs switch without the idle wait would let the outgoing job's pulses play inside the next
job's timeslice, and a late readout result land in the next job's freshly reset sink. The test
`test_switch_waits_for_queued_pulses` pins this.

## Host registers (offsets from `host_ctrl`)

| Offset | Name | Access | |
|---|---|---|---|
| 0x58 | RUN_MASK | r/w | run mask the next command carries (reset: all cores) |
| 0x5C | RUN_SLOT | r/w | slot word the next command carries (bit i = core i's slot; reset 0) |
| 0x60 | SWITCH_DELAY | r/w | armed switch: dspClk cycles from completion to the switch |
| 0x64 | SWITCH_CMD | w | 1 now, 2 arm, 3 disarm; latches RUN_MASK/RUN_SLOT/SWITCH_DELAY. Dropped while CMD_BUSY |
| 0x68 | SWITCH_COUNT | r | switches so far; **reading it latches** the four time words |
| 0x6C/0x70 | SWITCH_TIME | r | refTime on the first cycle the latest switch's cores ran |
| 0x74/0x78 | DONE_TIME | r | refTime when the timeslice the latest switch ended was all done (R17); 0 if a NOW switch cut it short |
| 0x7C | SWITCH_STATUS | r | [0] armed, [1] switching, [15:8] acked seq, [23:16] issued seq, [31] CMD_BUSY |
| 0x80 | ACTIVE_MASK | r | run mask in effect |
| 0x84 | ACTIVE_SLOT | r | slot word in effect |

### Clock crossings

- **Host to dsp:** the command is held in a register while its toggle crosses. The toggle uses a
  deeper synchroniser than the data, and the dsp side echoes it back as the ack (CMD_BUSY until
  then).
- **Dsp to host:** after every change, the whole status is republished as one snapshot once the
  host has taken the previous one. Every field the host reads therefore comes from the same instant
  (R15).

## Typical timeslice loop

```
while timeslice N runs from slot s on cores M:
    read results of N-1 from slot 1-s
    load N+1's image / params into slot 1-s
    arm_switch({c: 1-s for c in M_next}, delay)
    poll switch_status() until count increments; DONE_TIME / SWITCH_TIME account the gap
```
