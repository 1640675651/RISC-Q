# RISC-Q RTL requirements: pipelined execution and loading

2026-11-24

## Summary

We ask for RTL support that lets the host write the next program into a core while the core is still
running the current one, and then switch every core to its next program within a bounded, small number of
clock cycles.

Today a core has one program, at a fixed address, and one global reset starts every core. The next program
can therefore only be written over the current one, after it has finished, and all cores sit idle while that
happens. That idle time is the largest hardware-bound part of a quOS context switch: about 0.75 ms per
switch for 19 KB across 14 cores, out of about 2 ms in total. On devices with a short repetition delay a
timeslice of 100 shots is only about 1.4 ms of pulses, so the switch dominates.

The change has three parts: a second program slot per core that the host can write during execution, a
start mechanism that selects the slot per core, and a way to chain the switch to the end of the running
timeslice without a host round trip. Timing alignment between cores must stay exactly as it is today.

## Background: a switch today

quOS runs jobs in timeslices of a fixed number of shots. Between two timeslices it changes the program on
most cores (14 of 16 on average under load). On the current RTL one switch is this sequence, issued by one
native call on the ARM:

1. Poll `DONE` (host control block, 0x50) until every core of the running timeslice has finished.
2. Write 1 to `riscqReset` (0x0). This is one global bit; every core stops.
3. Write the changed words of each core's next image into its RAM, one 32-bit beat at a time. Envelope RAMs
   are written only when the gate library changes, in practice once.
4. Write the run parameters (shot count, timings) into each core's RAM.
5. Write 0 to `riscqReset`. All cores leave reset on the same dspClk edge and start at the fixed reset
   vector 0x80000000.
6. After the timeslice, read each core's results (counters and shot timestamps) back from its RAM.

Steps 3 and 4 take 0.75 ms on average and happen with every core in reset. The properties of the RTL that
force this, from reading `PulseTableSoc.scala`, `RiscvSoc.scala` and `docs/soc/SOC_TIPS.md` on branch
`16qubit`:

| Property today | Consequence |
| --- | --- |
| One program per core, linked at 0x80000000, reset vector fixed at the RAM base | The next image overwrites the current one |
| A core's results live in the same RAM as its image | Results must be read before the next load |
| `riscqReset` is one bit for all cores | No way to start a subset, or to start cores on different images |
| `DONE` is sticky and cleared only by `riscqReset`; the host polls it | The end of a timeslice costs a host round trip before anything else starts |
| Host access to a core's RAM shares port 1 with instruction fetch through a round-robin arbiter | Host access during execution is legal, but may delay a fetch |
| At most 4 host transactions in flight, single 32-bit beats (the `slotsCount` ≤ d-channel buffering rule) | About 26 MB/s, or 160 ns per word |

The build is `zcu216-16q-430-q32-m8k`: 16 cores, dspClk 430 MHz, 8,192-word (32 KB) unified RAM per core on
one `HalfUram`, 1,024-line envelope RAMs. Images in our workload are 1.2 to 6.5 KB per core, with one of
23 KB.

## Goal and target numbers

The goal is that the QPU is idle between two timeslices only for the switch itself, not for loading.

| Quantity | Today (measured) | Target |
| --- | --- | --- |
| Cores idle between timeslices, bus part | 0.75 ms (19 KB, 14 cores) | under 10 µs |
| Host writes while cores run | not used; cores are in reset during a load | allowed, with no effect on pulse timing |
| Start alignment across cores | same clock cycle, verified on every timeslice | unchanged |
| Shortest timeslice the load can hide behind | not applicable | 1 ms of pulses for a 19 KB load |

The measurements are from the 16-core, 430 MHz ZCU216 build (`zcu216-16q-430-q32-m8k`), round robin with
100-shot timeslices, 5,289 timeslices over ten traces. The software around the switch (about 1.2 ms today)
is being reduced separately and is not part of this request.

## Intended operation

Each core's RAM holds two program slots, A and B. One is active (the core fetches and stores there); the
other is free for the host. While timeslice N runs from slot A, the host does the following, in this order:

1. Reads the results of timeslice N−1 out of slot B, where that timeslice ran.
2. Writes the image and run parameters of timeslice N+1 into slot B.
3. Tells the hardware which cores take part in timeslice N+1 and which slot each of them starts from, and
   arms the switch.
4. The hardware waits until every core of timeslice N has raised `done`, then restarts the cores of
   timeslice N+1 from their selected slots, all on the same dspClk edge. Cores that are not part of N+1 are
   held in reset.
5. The host sees that the switch happened (a counter and a timestamp) and continues with step 1 for the
   next timeslice, with A and B exchanged.

A core alternates slots even when it keeps the same program, because the results of the timeslice that just
ended are still in the slot it ran from. Once both slots hold the image, such a repeat writes only the run
parameters. If the host has not armed a switch when a timeslice ends, the cores stay finished and idle
exactly as today, and the host can start the next timeslice with an immediate switch.

## Requirements

Each requirement is marked must, should or could. The musts are enough to hide the load behind execution
with one short host action at the switch; the shoulds remove that host action from the gap.

### Program slots

**R1 (must). Two program slots per core.** Each core's unified RAM provides two slots of equal size, and a
per-core slot-select input decides which one the core's fetch port and data port address. A program linked
at 0x80000000 runs unchanged from either slot: the selection is invisible to the core. Why: programs are
compiled once and are relocatable across cores today; they must not be compiled per slot.

**R2 (must). Slot size no smaller than today's RAM.** Each slot holds at least 8,192 words (32 KB), so the
RAM doubles to 16,384 words per core. Why: our largest image is 23 KB, and a slot also holds the program's
data, stack and results. The host map already gives each core a 64 KB stride, so no remapping is needed. If
doubling is not feasible, see the open questions.

**R3 (must). Host addressing is physical.** The host addresses both slots at fixed offsets within the
core's window (slot A at 0, slot B at half the RAM), independent of which slot is active.

**R4 (must). Slot selection changes only at a switch.** A core's slot select takes effect only at the
moment defined in R8, never while the core is out of reset.

### Host access during execution

**R5 (must). Host reads and writes to a core's RAM do not change the core's timing.** While a core runs,
any sequence of host single-beat reads and writes to that core's RAM, in either slot, leaves the cycle on
which each of the core's instructions executes unchanged. If that cannot be met, the alternative is a
documented upper bound on added fetch delay per host beat, which we would then absorb in the programs'
pacing margins. Why: fetch and the host share RAM port 1 through a round-robin arbiter today, and our
programs issue back-to-back gates with little slack.

**R6 (must). The existing host flow-control rule keeps holding.** Host transactions in flight stay within
the d-channel buffering (4 against 14 today), with cores running.

**R7 (could). Faster host writes.** Burst or multi-beat writes into core RAM, respecting R5 and R6. Why: at
160 ns per word a 19 KB load takes 0.75 ms, which sets the shortest timeslice the load can hide behind. Not
needed for the first version.

### The switch

**R8 (must). Masked, slot-selecting start.** New host registers hold a run mask (one bit per core) and a
slot word (one bit per core). A switch does, for all cores at once: asserts reset on every core; applies the
slot word; releases reset on the cores in the run mask only. Cores outside the mask stay in reset. All
released cores leave reset on the same dspClk edge, as they do today.

**R9 (must). Fixed switch length.** The number of dspClk cycles from the switch trigger to the release of
reset is a constant of the build, the same for every core and every switch, and no longer than today's
reset pulse needs. Target: under 64 cycles.

**R10 (must). A switch is equivalent to today's reset for the cores it starts.** Everything `riscqReset`
clears today (pulse queues, the posted-store adapter, `done`, hub state) is cleared the same way. RAM
contents of both slots and the envelope RAMs are untouched. `refTime` keeps running.

**R11 (must). Immediate trigger.** One host write performs the switch at once. With the reset-default
register values (all cores in the mask, slot A everywhere) this behaves exactly like the present write of 1
then 0 to `riscqReset`.

**R12 (should). Armed trigger on completion.** The host can arm a switch that the hardware performs by
itself on the first dspClk edge at which every core of the current run mask has `done` set. The registers
for the next mask and slot word are separate from the ones in effect, so arming does not disturb the
running timeslice. Why: this removes the host's poll and write, about 0.1 ms with jitter, from the idle gap.

**R13 (should). Programmable delay before an armed switch.** An armed switch can be delayed by a
host-written number of dspClk cycles after completion, 32 bits. Why: a platform may need a pause between
timeslices, and the delay must not depend on host scheduling.

**R14 (should). Disarm.** The host can cancel an armed switch. The result is unambiguous: after the disarm
write, the status of R15 tells whether the switch had already fired. Why: a user may end a job whose next
timeslice is already loaded.

### Status

**R15 (must). Switch counter and time.** The host can read a counter that increments at every switch, and
the `refTime` value at the release of reset of the latest switch. Both are consistent when read while
switches occur.

**R16 (must). `DONE` remains readable as today.** It reflects the cores of the timeslice now running and
clears at each switch.

**R17 (should). Completion snapshot.** At an armed switch the hardware latches the `refTime` at which the
last core of the outgoing timeslice set `done`, readable until the next switch. Why: the host accounts
execution time per timeslice and no longer observes its end directly.

### Build

**R18 (must). Parameter.** The number of slots is a build parameter. With one slot the generated RTL and
the host map are the same as today's.

**R19 (must). Timing and resources.** The 16-core ZCU216 build still closes at dspClk 430 MHz. The reference
build reports LUT 52%, FF 53%, BRAM 9%, URAM 20% and a dspClk slack of +0.016 ns, so the slot select must
not lengthen the fetch or data address paths.

## Non-goals and what must not change

- **Envelope RAMs.** No change. The host can already write them while pulses play; quOS writes them only
  when the gate library changes and will keep stopping the cores for that.
- **The core and its instruction set.** No new instructions, no change to `start.S` conventions, the timer
  registers, the pulse queues or the PutHub barrier.
- **Pulse and readout paths.** Nothing between the cores and the converters changes.
- **More than two slots.** Not requested.
- **Per-core independent switching.** All cores of a timeslice start together; a switch is always global
  with a mask.
- **Interrupts to the host.** Polling the new status registers is enough.
- **Existing software.** With reset-default register values, the current drivers and tests run unmodified
  (R11, R18).

## Verification and acceptance

| Requirements | Check | Where |
| --- | --- | --- |
| R1, R3, R4 | The same image, written to slot A and to slot B, produces the same DAC samples and the same per-shot timestamps from either | Co-simulation |
| R5 | A program runs twice, once alone and once with the host writing and reading the other slot and its own slot's unused words continuously; every per-shot timestamp and every DAC sample is identical | Co-simulation, then board (timestamps) |
| R6 | The existing d-channel assertion never fires under the R5 traffic | Co-simulation |
| R8, R9 | Sixteen cores started with mixed slot words and masks report the same first-shot time; masked-out cores never raise `done`; the trigger-to-release length is the same over 1,000 switches | Co-simulation and board |
| R10 | The existing reset-dependent tests pass when the reset is issued as a switch | Co-simulation |
| R11, R18 | The current contract tests and `PulseTableSocCpuSim` pass unmodified on a two-slot build with default registers, and on a one-slot build | Co-simulation |
| R12 to R14, R17 | Armed switches fire on the edge after the last `done`; a programmed delay is exact; a disarm racing with completion is always reported correctly | Co-simulation with randomized timing |
| R15, R16 | Counter and time are read consistently during back-to-back switches | Co-simulation and board |
| R19 | Timing closure and a utilization report for the 16-core 430 MHz build | Vivado |

Acceptance on the board is one quOS run: round robin on the saturated trace, with the next timeslice loaded
during the current one, every timeslice aligned to the cycle across its cores, and the cores idle for less
than 10 µs between the last `done` of one timeslice and the release of reset of the next. We will provide
that test and the co-simulation traffic generator for R5.

## Open questions for the RTL owner

- [ ] **R5: can host access be made free of fetch delay?** Options we see: give fetch strict priority and
  let host beats wait for a free slot; serve the host on port 0 when the data bus is idle; or accept a
  bounded delay. Which is feasible at 430 MHz?
- [ ] **R2: is a 16,384-word RAM per core affordable?** It needs a second URAM per core and one more address
  bit on a path with +0.016 ns of slack. Fallbacks, in our order of preference: two 4,096-word slots in
  today's RAM, with programs over 16 KB run the old way; or slots of unequal size.
- [ ] **R1: how should the slot select be applied?** A registered high address bit seems cheapest, since
  slots are powers of two; is there a reason to prefer a base register?
- [ ] **R10: what exactly does `riscqReset` clear today?** We need the list to confirm that results in the
  inactive slot and `refTime` survive a switch.
- [ ] **R12: where should completion be combined?** `done` is per core in dspCd; the mask comes from hostCd.
  Is a registered AND across 16 cores acceptable for the same-edge release?
- [ ] **Resource figures.** The utilization and slack quoted in R19 come from `zcu216-16q.md`; are they
  current for the `q32-m8k` configuration?
- [ ] **Effort and order.** Would R1 to R11 with R15 and R16 make a sensible first delivery, with the armed
  trigger second?
