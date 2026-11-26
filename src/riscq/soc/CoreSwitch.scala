package riscq.soc

import spinal.core._
import spinal.lib._

/** A host command to the switch unit, crossed into dspCd (docs/soc/CoreSwitch.md). */
case class CoreSwitchCmd(cores: Int) extends Bundle {
  val op    = UInt(2 bits)          // CoreSwitch.OP_*
  val mask  = Bits(cores bits)      // run mask of the timeslice the switch starts
  val slot  = Bits(cores bits)      // slot each core of it runs from
  val delay = UInt(32 bits)         // armed switch: dspClk cycles from completion to the switch
  val seq   = UInt(8 bits)          // echoed in the status once processed
}

/** The switch unit's state the host reads, published as one consistent snapshot. */
case class CoreSwitchStatus(cores: Int) extends Bundle {
  val count       = UInt(32 bits)   // switches so far (incremented when a switch starts)
  val releaseTime = UInt(64 bits)   // refTime on the first cycle the cores of the latest switch run
  val doneTime    = UInt(64 bits)   // refTime when the last core of the outgoing timeslice had `done`
  val armed       = Bool()          // a switch is armed and waiting for completion
  val busy        = Bool()          // a switch is in its delay or hold phase
  val ackSeq      = UInt(8 bits)    // `seq` of the last processed command
  val runMask     = Bits(cores bits)
  val slot        = Bits(cores bits)
}

/**
 * The **program switch unit** (docs/soc/CoreSwitch.md): restarts every core of a timeslice on the same
 * dspClk edge, each from its selected program slot, either at once (a host command) or by itself when
 * the running timeslice completes (an armed switch). Lives in `dspCd`.
 *
 * A switch: `hold` rises (the SoC turns that into a reset on EVERY core, one register later); the new
 * run mask and slot word take effect on the same edge; after exactly `holdCycles` cycles `hold` falls
 * and the SoC releases the cores in the run mask, all on one edge. Cores outside the mask stay in reset.
 * The hold also flushes what the core reset does not clear: the link pipes and the hub queue.
 *
 * Completion (armed switch): every core of the current run mask has `done` (delayed `donePipe` cycles,
 * so a play the program pushed just before `done` has already reached its core's `idle`) AND `idle`.
 * The first such cycle is the trigger `t0`; with delay `d` the hold starts at `t0 + 1 + d`, and the
 * cores of the new timeslice run from `t0 + 2 + d + holdCycles`.
 *
 * Command precedence in one cycle: a command beats a completion trigger (so a disarm that races the
 * trigger wins and the switch never happens); a NOW command also disarms. `count` increments when a
 * switch STARTS, so "did the armed switch fire" is answered by `count` once the disarm's `seq` is acked.
 */
case class CoreSwitch(cores: Int, holdCycles: Int = 48, donePipe: Int = 4) extends Component {
  require(holdCycles >= 2)
  val io = new Bundle {
    val cmd     = slave port Flow(CoreSwitchCmd(cores))
    val done    = in port Bits(cores bits)
    val idle    = in port Bits(cores bits)
    val refTime = in port UInt(64 bits)
    val hold    = out port Bool()
    val runMask = out port Bits(cores bits)
    val slot    = out port Bits(cores bits)
    val status  = out port CoreSwitchStatus(cores)
    val changed = out port Bool()       // pulse: `status` holds new values this cycle
  }

  val runMask  = Reg(Bits(cores bits)) init B(cores bits, default -> True)
  val slot     = Reg(Bits(cores bits)) init 0
  val nextMask = Reg(Bits(cores bits)) init B(cores bits, default -> True)
  val nextSlot = Reg(Bits(cores bits)) init 0
  val delay    = Reg(UInt(32 bits)) init 0
  val armed    = Reg(Bool()) init False
  val delaying = Reg(Bool()) init False
  val delayCnt = Reg(UInt(32 bits)) init 0
  val hold     = Reg(Bool()) init False
  val holdCnt  = Reg(UInt(log2Up(holdCycles) bits)) init 0
  val count    = Reg(UInt(32 bits)) init 0
  val release  = Reg(UInt(64 bits)) init 0
  val doneTime = Reg(UInt(64 bits)) init 0       // the OUTGOING timeslice's completion, set at a switch
  val doneNow  = Reg(UInt(64 bits)) init 0       // the running timeslice's completion, once seen
  val doneSeen = Reg(Bool()) init False
  val ackSeq   = Reg(UInt(8 bits)) init 0

  // ── completion, pipelined (constant latency): per-core terms registered, then one AND ──
  val running  = !hold && !delaying
  val doneD    = Delay(io.done, donePipe, init = B(0, cores bits))
  val allDone  = RegNext(RegNext(doneD | ~runMask).andR) init False
  val allQuiet = RegNext(RegNext((doneD & io.idle) | ~runMask).andR) init False

  // completion of the running timeslice: the first cycle it is all done (R17). A switch hands it to
  // the status as `doneTime` — the outgoing timeslice's completion, readable until the next switch
  // (0 if a NOW switch cut the timeslice short).
  val doneEvent = running && allDone && !doneSeen
  when(doneEvent) {
    doneSeen := True
    doneNow  := io.refTime
  }
  val doneAt = Mux(doneSeen, doneNow, Mux(doneEvent, io.refTime, U(0, 64 bits)))

  def startSwitch(mask: Bits, sl: Bits): Unit = {
    hold     := True
    holdCnt  := holdCycles - 1
    runMask  := mask
    slot     := sl
    count    := count + 1
    doneSeen := False
    doneTime := doneAt
    delaying := False
  }

  // hold countdown (a new switch below restarts it)
  val holdEnd = hold && holdCnt === 0
  when(hold) {
    holdCnt := holdCnt - 1
    when(holdEnd) {
      hold    := False
      // the SoC's core reset is one register behind `hold`: the cores run from refTime + 2
      release := io.refTime + 2
    }
  }

  val trigger  = armed && allQuiet && running
  val delayEnd = delaying && delayCnt === 0
  when(io.cmd.valid) {
    ackSeq := io.cmd.payload.seq
    switch(io.cmd.payload.op) {
      is(U(CoreSwitch.OP_NOW, 2 bits)) {
        armed := False
        startSwitch(io.cmd.payload.mask, io.cmd.payload.slot)
      }
      is(U(CoreSwitch.OP_ARM, 2 bits)) {
        nextMask := io.cmd.payload.mask
        nextSlot := io.cmd.payload.slot
        delay    := io.cmd.payload.delay
        armed    := True
      }
      is(U(CoreSwitch.OP_DISARM, 2 bits)) {
        armed    := False
        delaying := False
      }
    }
  } elsewhen (trigger) {
    armed := False
    when(delay === 0) {
      startSwitch(nextMask, nextSlot)
    } otherwise {
      delaying := True
      delayCnt := delay - 1
    }
  } elsewhen (delaying) {
    delayCnt := delayCnt - 1
    when(delayEnd)(startSwitch(nextMask, nextSlot))
  }

  // any status change this cycle; the `changed` pulse follows one cycle later, with the new values
  val update = io.cmd.valid || trigger || delayEnd || holdEnd
  io.changed := RegNext(update) init False

  io.hold    := hold
  io.runMask := runMask
  io.slot    := slot
  io.status.count       := count
  io.status.releaseTime := release
  io.status.doneTime    := doneTime
  io.status.armed       := armed
  io.status.busy        := hold || delaying
  io.status.ackSeq      := ackSeq
  io.status.runMask     := runMask
  io.status.slot        := slot
}

object CoreSwitch {
  val OP_NOW    = 1   // switch now to {mask, slot}; also disarms
  val OP_ARM    = 2   // arm a switch to {mask, slot} on completion, after `delay` cycles
  val OP_DISARM = 3   // cancel an armed (or delaying) switch
}
