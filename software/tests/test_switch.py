"""The program switch on a two-slot build (sim-2q-s2, docs/soc/CoreSwitch.md): two program slots per
core, host access to a running core's RAM that never changes its timing, a masked slot-selecting
start on one edge, and the armed switch that fires on completion — after the outgoing job's queued
pulses have played.

Every test starts from `_quiesce`: legacy reset released, run mask empty (all cores held by the switch
unit), so each test owns the switch from a known state."""

import numpy as np
import pytest

from riscq import run as rq
from riscq.build import Program, compile_c
from riscq.lang import Array, ParamTable, comptime, compile_kernel, export, kernel
from riscq.map import HOLD_LEAD, LEAD
from riscq.pulses import Pulse, envelopes

pytestmark = pytest.mark.cosim

FILL_SRC = """
#include "riscq.h"
volatile int32_t seed = 1;      /* host-written param */
volatile int32_t out[8];        /* result array, in the slot the program runs from */
int main(void) {
    for (int i = 0; i < 8; i++) out[i] = seed * 3 + i;
    return 7;
}
"""

# A program whose timing is sensitive to its data-port traffic: every iteration loads and stores RAM
# and stamps now(). The stamps relative to the first one are the program's instruction timing.
STAMP_SRC = """
#include "riscq.h"
volatile int32_t iters = 64;
volatile int32_t buf[64];
volatile int32_t ts[64];
int main(void) {
    int32_t acc = 0;
    for (int i = 0; i < iters; i++) {
        buf[i & 63] = acc;
        acc += buf[(i * 7) & 63] + i;
        ts[i] = (int32_t)now();
    }
    return 0;
}
"""

KNOB_SRC = """
#include "riscq.h"
volatile int32_t knob = 0;      /* host-written MID-RUN */
int main(void) {
    while (knob == 0) { }
    return 0;
}
"""

_ENV = envelopes.square(64)
_FREQ_HZ = 50e6


def _gate_table():
    return ParamTable(0, _FREQ_HZ, {"p": Pulse(_ENV, freq_hz=_FREQ_HZ, amp=0.5)})


@kernel
def k_tail(gate: comptime[ParamTable], out: export[Array], n: export[int], step: export[int],
           span: export[int]):
    """Queue n gate pulses far in the future and return at once: the job is `done` while its
    pulses are still waiting in the timed queues."""
    init_pulse_params(gate.pulses)  # noqa: F821
    set_freq(gate.ch, gate.freq)  # noqa: F821
    t = now() + LEAD + span  # noqa: F821
    out[0] = t
    for i in range(n):
        play(gate.ch, gate["p"], t)  # noqa: F821
        t = t + step
    out[1] = t


def _quiesce(drv, m):
    """Known state: run mask empty (switch unit holds every core), legacy reset released."""
    rq.wait_switch_ack(drv, m, rq.switch_now(drv, m, {}))
    rq.reset(drv, m, on=False)
    st = rq.switch_status(drv, m)
    assert st["active_mask"] == 0 and not st["armed"]
    return st


def _load(drv, m, core, prog, slot, params=None):
    rq.load_program(drv, m, core, prog.image, slot=slot)
    for name, v in (params or {}).items():
        rq.write_var(drv, m, core, prog, name, v, slot=slot)


def _wait_done(drv, m, cores, timeout=2_000_000):
    return rq.poll_done(drv, m, cores, timeout=timeout)


def test_both_slots_host_rw(cosim_s2):
    """R3: the host addresses both slots physically, first and last words of each."""
    drv, m = cosim_s2
    _quiesce(drv, m)
    for core in range(m.params.qubit_num):
        for slot in range(2):
            for off in (0, m.mem_bytes - 16):
                addr = m.imem(core, slot) + off
                pat = bytes(((0x1000 * (core + 1) + 0x100 * slot + i) & 0xFF) for i in range(16))
                drv.write_block(addr, pat)
                assert drv.read_block(addr, 16) == pat, f"core {core} slot {slot} off {off:#x}"


def test_same_image_runs_from_either_slot(cosim_s2):
    """R1: one image, linked at 0x80000000, runs unchanged from slot A and from slot B; each run's
    data lands in its own slot, the other slot is untouched."""
    drv, m = cosim_s2
    _quiesce(drv, m)
    prog = Program.from_image(compile_c(FILL_SRC, m))
    _load(drv, m, 0, prog, 0, {"seed": 5})
    _load(drv, m, 0, prog, 1, {"seed": 11})

    rq.wait_switch_ack(drv, m, rq.switch_now(drv, m, {0: 0}))
    assert _wait_done(drv, m, [0]) & 1
    assert list(rq.read_array(drv, m, 0, prog, "out", slot=0)) == [5 * 3 + i for i in range(8)]
    assert list(rq.read_array(drv, m, 0, prog, "out", slot=1)) == [0] * 8      # slot B untouched

    rq.wait_switch_ack(drv, m, rq.switch_now(drv, m, {0: 1}))
    assert _wait_done(drv, m, [0]) & 1
    assert list(rq.read_array(drv, m, 0, prog, "out", slot=1)) == [11 * 3 + i for i in range(8)]
    assert list(rq.read_array(drv, m, 0, prog, "out", slot=0)) == [5 * 3 + i for i in range(8)]
    st = rq.switch_status(drv, m)
    assert st["active_mask"] == 0b01 and st["active_slot"] == 0b01


def _stamp_run(drv, m, prog, slot, traffic=None):
    """Run STAMP on core 0 from `slot`; with `traffic`, hammer the host port with it during the run.
    Returns the stamps relative to the first."""
    rq.write_var(drv, m, 0, prog, "iters", 64, slot=slot)
    rq.wait_switch_ack(drv, m, rq.switch_now(drv, m, {0: slot}))
    if traffic is not None:
        traffic()
    assert _wait_done(drv, m, [0]) & 1
    ts = rq.read_array(drv, m, 0, prog, "ts", slot=slot).astype(np.int64)
    return ts - ts[0]


def test_host_traffic_leaves_core_timing_unchanged(cosim_s2):
    """R5: the same program's instruction timing is identical with and without the host reading and
    writing the other slot AND unused words of the running slot throughout the run. Also R1: the
    timing is the same from either slot."""
    drv, m = cosim_s2
    _quiesce(drv, m)
    prog = Program.from_image(compile_c(STAMP_SRC, m))
    _load(drv, m, 0, prog, 0)
    _load(drv, m, 0, prog, 1)
    junk = bytes(range(256)) * 2

    def traffic():
        for k in range(6):
            drv.write_block(m.imem(0, 1) + 0x2000 + 512 * k, junk)          # the other slot
            drv.read_block(m.imem(0, 0) + m.mem_bytes - 1024, 256)       # unused top of the running slot

    _stamp_run(drv, m, prog, 0)                     # warm-up: the predictor's state from this program
    quiet1 = _stamp_run(drv, m, prog, 0)
    busy = _stamp_run(drv, m, prog, 0, traffic)
    quiet2 = _stamp_run(drv, m, prog, 0)
    from_b = _stamp_run(drv, m, prog, 1)
    assert quiet1[-1] > 0
    np.testing.assert_array_equal(quiet1, quiet2)   # the run is deterministic on its own
    np.testing.assert_array_equal(busy, quiet1)     # ... and host traffic does not move it
    np.testing.assert_array_equal(from_b, quiet1)   # ... nor does the slot it runs from


def test_masked_start_releases_together(cosim_s2):
    """R8: cores started with mixed slots leave reset on the same edge (identical first stamp);
    a core outside the run mask never runs."""
    drv, m = cosim_s2
    _quiesce(drv, m)
    prog = Program.from_image(compile_c(STAMP_SRC, m))
    _load(drv, m, 0, prog, 0, {"iters": 4})
    _load(drv, m, 1, prog, 1, {"iters": 4})
    rq.wait_switch_ack(drv, m, rq.switch_now(drv, m, {0: 0, 1: 1}))
    assert _wait_done(drv, m, [0, 1]) & 0b11 == 0b11
    t0 = rq.read_array(drv, m, 0, prog, "ts", slot=0)[0]
    t1 = rq.read_array(drv, m, 1, prog, "ts", slot=1)[0]
    assert t0 == t1 != 0

    # only core 1 this time: core 0 stays in reset, its DONE never rises
    rq.write_var(drv, m, 0, prog, "iters", 4, slot=1)
    _load(drv, m, 0, prog, 1, {"iters": 4})
    rq.wait_switch_ack(drv, m, rq.switch_now(drv, m, {1: 1}))
    assert _wait_done(drv, m, [1]) & 0b10
    drv.sim.advance(5_000)
    assert drv.read32(m.host_ctrl + m.HOST_DONE) & 0b01 == 0


def test_armed_switch_fires_on_completion_with_exact_delay(cosim_s2):
    """R12/R13/R15/R17: an armed switch fires by itself once the running timeslice is done, the
    new timeslice runs from its slot, and a programmed delay adds exactly that many cycles between
    completion and release. The outgoing job waits on a host knob, so the switch is armed while it
    still runs and the gap is pure hardware."""
    drv, m = cosim_s2
    _quiesce(drv, m)
    knob = Program.from_image(compile_c(KNOB_SRC, m))
    fill = Program.from_image(compile_c(FILL_SRC, m))
    gaps = {}
    for delay in (0, 500):
        _load(drv, m, 0, knob, 0, {"knob": 0})
        _load(drv, m, 0, fill, 1, {"seed": 2 + delay})
        rq.wait_switch_ack(drv, m, rq.switch_now(drv, m, {0: 0}))
        before = rq.switch_status(drv, m)["count"]
        rq.wait_switch_ack(drv, m, rq.arm_switch(drv, m, {0: 1}, delay=delay))
        assert rq.switch_status(drv, m)["count"] == before          # armed, job still running
        rq.write_var(drv, m, 0, knob, "knob", 1, slot=0)             # the job ends → the switch fires
        for _ in range(200):
            st = rq.switch_status(drv, m)
            if st["count"] == before + 1 and not st["switching"]:
                break
            drv.sim.advance(500)
        assert st["count"] == before + 1, st
        assert not st["armed"] and st["active_slot"] == 0b01
        assert _wait_done(drv, m, [0]) & 1                            # timeslice N+1 ran from slot B
        assert list(rq.read_array(drv, m, 0, fill, "out", slot=1)) == [(2 + delay) * 3 + i for i in range(8)]
        gaps[delay] = st["release_time"] - st["done_time"]
    assert gaps[500] - gaps[0] == 500, gaps
    assert gaps[0] < 200, gaps      # idle quiet window + done pipe + hold: well under 1 µs


def test_switch_waits_for_queued_pulses(cosim_s2):
    """The outgoing job's queued pulses play before the switch: a job that returns with pulses still
    queued far ahead is switched out only after they have drained (the idle condition)."""
    drv, m = cosim_s2
    _quiesce(drv, m)
    span, n, step = 3000, 4, 300
    tail = compile_kernel(k_tail, m, tables=dict(gate=_gate_table()), out=Array(2),
                          n=n, step=step, span=span)
    fill = Program.from_image(compile_c(FILL_SRC, m))
    rq.load_program(drv, m, 0, tail.image, slot=0)
    rq.load_envelopes(drv, m, 0, tail)
    rq.load_tables(drv, m, 0, tail)
    _load(drv, m, 0, fill, 1, {"seed": 3})
    before = rq.switch_status(drv, m)["count"]
    rq.wait_switch_ack(drv, m, rq.switch_now(drv, m, {0: 0}))
    rq.wait_switch_ack(drv, m, rq.arm_switch(drv, m, {0: 1}))
    for _ in range(400):
        st = rq.switch_status(drv, m)
        if st["count"] == before + 2 and not st["switching"]:
            break
        drv.sim.advance(500)
    assert st["count"] == before + 2, st
    t_first, t_end = (int(x) for x in rq.read_array(drv, m, 0, tail, "out", slot=0))
    queued = span + (n - 2) * step             # last pulse starts ≥ this long after `done` (one step of margin for the pushes)
    gap = st["release_time"] - st["done_time"]
    assert gap >= queued, f"switched {gap} cycles after done, but pulses were queued {queued} ahead"


def test_disarm_is_unambiguous(cosim_s2):
    """R14: a disarm before completion cancels the switch; the counter says it never fired."""
    drv, m = cosim_s2
    _quiesce(drv, m)
    knob = Program.from_image(compile_c(KNOB_SRC, m))
    fill = Program.from_image(compile_c(FILL_SRC, m))
    _load(drv, m, 0, knob, 0, {"knob": 0})
    _load(drv, m, 0, fill, 1)
    rq.wait_switch_ack(drv, m, rq.switch_now(drv, m, {0: 0}))
    before = rq.switch_status(drv, m)["count"]
    rq.wait_switch_ack(drv, m, rq.arm_switch(drv, m, {0: 1}))
    assert rq.switch_status(drv, m)["armed"]
    st = rq.wait_switch_ack(drv, m, rq.disarm_switch(drv, m))
    assert not st["armed"] and st["count"] == before
    rq.write_var(drv, m, 0, knob, "knob", 1, slot=0)       # now let the running job finish
    assert _wait_done(drv, m, [0]) & 1
    drv.sim.advance(5_000)
    st = rq.switch_status(drv, m)
    assert st["count"] == before and st["active_slot"] == 0 and st["active_mask"] == 0b01


def test_legacy_reset_still_works(cosim_s2):
    """R11/R18: with the default run mask (all cores, slot A) the old write-1-then-0 protocol runs a
    program exactly as on a one-slot build."""
    drv, m = cosim_s2
    _quiesce(drv, m)
    rq.wait_switch_ack(drv, m, rq.switch_now(drv, m, {c: 0 for c in range(m.params.qubit_num)}))
    prog = Program.from_image(compile_c(FILL_SRC, m))
    res = rq.run(drv, m, {0: prog}, params={0: {"seed": 9}}, results=["out"])
    assert list(res[0]["out"]) == [9 * 3 + i for i in range(8)]


# ── the in-stream hold (PutBridge) with the switch unit ──────────────────────────────────────────

@kernel
def k_held(gate: comptime[ParamTable], out: export[Array], n: export[int], step: export[int],
           span: export[int]):
    """As k_tail, but the plays sit behind an in-stream hold: they leave the core HOLD_LEAD before
    the first pulse. The program's RAM stores and its exit wait for the held puts."""
    init_pulse_params(gate.pulses)  # noqa: F821
    set_freq(gate.ch, gate.freq)  # noqa: F821
    t = now() + LEAD + span  # noqa: F821
    out[0] = t
    hold_puts_until(t - HOLD_LEAD)  # noqa: F821
    for i in range(n):
        play(gate.ch, gate["p"], t)  # noqa: F821
        t = t + step
    out[1] = t


@kernel
def k_stuck(gate: comptime[ParamTable], out: export[Array], far: export[int]):
    """Holds the put stream for `far` batches with a play behind it, then never ends."""
    init_pulse_params(gate.pulses)  # noqa: F821
    set_freq(gate.ch, gate.freq)  # noqa: F821
    t = now() + far  # noqa: F821
    hold_puts_until(t)  # noqa: F821
    play(gate.ch, gate["p"], t + HOLD_LEAD)  # noqa: F821
    while far != 0:
        pass


def test_switch_waits_for_held_puts(cosim_s2):
    """A job whose plays sit behind an in-stream hold is switched out only after the hold has
    released and the held pulses have started: `done` follows the last held put, and the idle
    condition covers the queued pulses."""
    drv, m = cosim_s2
    _quiesce(drv, m)
    span, n, step = 3000, 4, 300
    held = compile_kernel(k_held, m, tables=dict(gate=_gate_table()), out=Array(2),
                          n=n, step=step, span=span)
    fill = Program.from_image(compile_c(FILL_SRC, m))
    rq.load_program(drv, m, 0, held.image, slot=0)
    rq.load_envelopes(drv, m, 0, held)
    rq.load_tables(drv, m, 0, held)
    _load(drv, m, 0, fill, 1, {"seed": 5})
    before = rq.switch_status(drv, m)["count"]
    rq.wait_switch_ack(drv, m, rq.switch_now(drv, m, {0: 0}))
    rq.wait_switch_ack(drv, m, rq.arm_switch(drv, m, {0: 1}))
    for _ in range(400):
        st = rq.switch_status(drv, m)
        if st["count"] == before + 2 and not st["switching"]:
            break
        drv.sim.advance(500)
    assert st["count"] == before + 2, st
    t_first, t_end = (int(x) for x in rq.read_array(drv, m, 0, held, "out", slot=0))
    assert t_end == t_first + n * step
    # the job is done only once its held puts have left the core
    assert st["done_time"] >= t_first - HOLD_LEAD, (st, t_first)
    # ... and the switch waits for the last of them to start
    assert st["release_time"] >= t_first + (n - 1) * step, (st, t_first)
    assert _wait_done(drv, m, [0]) & 1
    assert list(rq.read_array(drv, m, 0, fill, "out", slot=1)) == [5 * 3 + i for i in range(8)]


def test_forced_switch_clears_a_pending_hold(cosim_s2):
    """A core switched out by force while its put stream is held starts the next program with
    nothing held: the hold lives in the core's reset domain. The next program's plays leave at
    once and it finishes long before the old hold would have released."""
    drv, m = cosim_s2
    _quiesce(drv, m)
    far = 2_000_000
    stuck = compile_kernel(k_stuck, m, tables=dict(gate=_gate_table()), out=Array(2), far=far)
    span, n, step = 500, 4, 300
    tail = compile_kernel(k_tail, m, tables=dict(gate=_gate_table()), out=Array(2),
                          n=n, step=step, span=span)
    rq.load_program(drv, m, 0, stuck.image, slot=0)
    rq.load_envelopes(drv, m, 0, stuck)
    rq.load_tables(drv, m, 0, stuck)
    rq.load_program(drv, m, 0, tail.image, slot=1)
    rq.wait_switch_ack(drv, m, rq.switch_now(drv, m, {0: 0}))
    drv.sim.advance(2000)                                    # the hold is in place, the play behind it
    t_sw = rq.switch_status(drv, m)["release_time"]
    rq.wait_switch_ack(drv, m, rq.switch_now(drv, m, {0: 1}))
    assert _wait_done(drv, m, [0], timeout=200_000) & 1      # far sooner than `far`
    st = rq.switch_status(drv, m)
    t_first, t_end = (int(x) for x in rq.read_array(drv, m, 0, tail, "out", slot=1))
    assert t_end == t_first + n * step
    assert t_first < t_sw + far // 2, (t_first, t_sw)       # it ran now, not when the old hold ended
