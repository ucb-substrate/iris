package edu.berkeley.cs.iris

import chisel3._

import org.chipsalliance.cde.config.{Config, Parameters}
import freechips.rocketchip.diplomacy._
import freechips.rocketchip.prci._
import freechips.rocketchip.regmapper._
import freechips.rocketchip.resources.SimpleDevice
import freechips.rocketchip.tilelink._
import freechips.rocketchip.util._

import edu.berkeley.cs.chippy.clocking.ChippyPRCIControlKey

/** One clock gate per tile clock group, with a control register each (1 =
  * running, the reset value) at chippy's `TileClockGater` addresses. IrisTop
  * places it between the clock divider and chippy's tile reset setter, in
  * place of chippy's gater ([[WithIrisTileClockGater]]).
  *
  * It differs from chippy 0.1.1's in two ways:
  *   - The enable crosses into the tile's ungated clock through a 3-flop
  *     synchronizer before the gate latch. Chippy's drove the latch straight
  *     from the register, on the bus clock.
  *   - The register is reset by the bus reset, and the synchronizer by the
  *     tile clock group's chip reset. Neither sees the software tile reset,
  *     so holding a tile in reset no longer opens its gate, and a tile can be
  *     gated while in reset. A gated tile's synchronous resets see no clock:
  *     open the gate before resetting a tile.
  */
class IrisTileClockGater(address: BigInt, beatBytes: Int)(implicit
    p: Parameters,
    valName: ValName
) extends LazyModule {
  val device = new SimpleDevice("clock-gater", Nil)
  val clockNode = ClockGroupIdentityNode()
  val tlNode = TLRegisterNode(
    Seq(AddressSet(address, 4096 - 1)),
    device,
    "reg/control",
    beatBytes = beatBytes
  )

  lazy val module = new LazyModuleImp(this) {
    val sources = clockNode.in.head._1.member.data.toSeq
    val sinks = clockNode.out.head._1.member.elements.toSeq
    require(sources.size == sinks.size)
    val regs = sources.zip(sinks).zipWithIndex.map {
      case ((source, (sinkName, sink)), i) =>
        val reg = Module(new AsyncResetRegVec(w = 1, init = 1))
        if (sinkName.contains("tile")) {
          println(s"${(address + i * 4).toString(16)}: Tile $sinkName clock gate")
          val en = withClockAndReset(source.clock, source.reset.asAsyncReset) {
            AsyncResetSynchronizerShiftReg(reg.io.q, sync = 3, init = 1, name = Some(s"${sinkName}_en_sync"))
          }
          sink.clock := ClockGate(source.clock, en.asBool)
          sink.reset := source.reset
        } else {
          sink := source
        }
        reg
    }
    tlNode.regmap(regs.zipWithIndex.map { case (reg, i) =>
      i * 4 -> Seq(RegField.rwReg(1, reg.io))
    }: _*)
  }
}

/** Leaves chippy's tile clock gater out, for a top that adds
  * [[IrisTileClockGater]] in its place.
  */
class WithIrisTileClockGater
    extends Config((site, here, up) => { case ChippyPRCIControlKey =>
      up(ChippyPRCIControlKey, site).copy(enableTileClockGating = false)
    })
