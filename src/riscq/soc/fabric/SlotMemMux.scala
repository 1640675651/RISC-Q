package riscq.soc.fabric

import spinal.core._
import spinal.lib._

/**
 * The port steering of a **two-slot** core RAM (docs/soc/CoreSwitch.md). The RAM is
 * `slots × slotDepth` words; the core sees one slot at a time, selected by `slot`, which becomes the
 * RAM's top address bit — a wire from a register, no logic on the CPU address paths.
 *
 *   - `cpuI` (instruction fetch) → `mem1`, alone. Fetch no longer shares its port with the host, so
 *     the round-robin arbiter that used to sit on the fetch path is gone.
 *   - `cpuD` (CPU loads/stores) and `host` (the host image load / readback) → `mem0`, the CPU with
 *     **strict priority**: the host is granted (`hostGrant`) only on a cycle the CPU leaves the port
 *     idle. The RAM accepts a beat every cycle at a fixed latency, so the CPU never waits and its
 *     instruction timing is identical with or without host traffic. The data side is
 *     single-outstanding, so at least `latency` of every `latency + 1` cycles are free for the host.
 *
 * `host` addresses the whole RAM physically (slot A at 0, slot B at `slotDepth`), independent of
 * `slot`. Each master's bus logic times its own response off its own accepted beat, so the shared
 * `rdata` needs no owner tracking: at most one beat enters `mem0` per cycle.
 *
 * `slot` must change only while the core is held in reset (the switch unit guarantees it).
 */
case class SlotMemMux(dataWidth: Int, slotAddressWidth: Int, slots: Int, maskWidth: Int) extends Component {
  require(slots == 2, s"SlotMemMux steers two slots, got $slots")
  val totalAddressWidth = slotAddressWidth + log2Up(slots)
  val io = new Bundle {
    val slot      = in   port UInt(log2Up(slots) bits)
    val cpuI      = slave  port MemReadWritePort(Bits(dataWidth bits), slotAddressWidth, maskWidth)
    val cpuD      = slave  port MemReadWritePort(Bits(dataWidth bits), slotAddressWidth, maskWidth)
    val host      = slave  port MemReadWritePort(Bits(dataWidth bits), totalAddressWidth, maskWidth)
    val hostGrant = out  port Bool()
    val mem0      = master port MemReadWritePort(Bits(dataWidth bits), totalAddressWidth, maskWidth)
    val mem1      = master port MemReadWritePort(Bits(dataWidth bits), totalAddressWidth, maskWidth)
  }

  // fetch: straight through, the slot bit on top
  io.mem1.enable  := io.cpuI.enable
  io.mem1.write   := io.cpuI.write
  io.mem1.address := io.slot @@ io.cpuI.address
  io.mem1.wdata   := io.cpuI.wdata
  io.mem1.mask    := io.cpuI.mask
  io.cpuI.rdata   := io.mem1.rdata

  // data port: CPU first, the host on the cycles the CPU leaves free
  io.hostGrant    := !io.cpuD.enable
  io.mem0.enable  := io.cpuD.enable || io.host.enable
  io.mem0.write   := Mux(io.cpuD.enable, io.cpuD.write, io.host.write)
  io.mem0.address := Mux(io.cpuD.enable, io.slot @@ io.cpuD.address, io.host.address)
  io.mem0.wdata   := Mux(io.cpuD.enable, io.cpuD.wdata, io.host.wdata)
  io.mem0.mask    := Mux(io.cpuD.enable, io.cpuD.mask, io.host.mask)
  io.cpuD.rdata   := io.mem0.rdata
  io.host.rdata   := io.mem0.rdata
}
