package edu.berkeley.cs.iris

import edu.berkeley.cs.uciedigital.tilelink.UcieTLParams

/** Writes the bringup software's `ucie.h` from the UCIe parameters IrisConfig
  * actually uses.
  *
  * The register layout depends on those parameters -- the per-lane arrays are
  * sized from `numLanes`, for one -- so generating from the ucie defaults would
  * silently describe a different chip the moment IrisConfig moves off them.
  *
  * Run as:
  * {{{
  * ./mill runMain edu.berkeley.cs.iris.GenUcieHeader software/ucie.h
  * }}}
  * or `make ucie.h` from `software/`.
  */
object GenUcieHeader {
  val regenCommand =
    "./mill runMain edu.berkeley.cs.iris.GenUcieHeader software/ucie.h"

  /** The UCIe ports of IrisConfig, in chiplet-router port order. */
  def uciePorts: Seq[UcieTLParams] = {
    val ports = UciePort.all(new IrisConfig)
    require(ports.nonEmpty, "IrisConfig has no UCIe chiplet-router ports")
    ports
  }

  def render(): String = {
    val ports = uciePorts
    // The header holds one register layout, so every port has to agree on
    // everything that layout depends on. Address, moduleId, the clock
    // distribution netlist and the DCC controller's source do not reach it:
    // the offsets are relative to each port's own MMIO base, the moduleId only
    // names modules, and the other two are physical design. Nor do
    // `hasTxDebugLane`, the PSIJ macros and the ZQ calibration: a port without
    // one keeps its registers' slots, holding nothing. The interrupts
    // are off because no PLIC is connected here, and they add no registers.
    val canonical = ports.map(
      _.copy(
        address = ports.head.address,
        moduleId = ports.head.moduleId,
        clkDistLayout = ports.head.clkDistLayout,
        dccCalImpl = ports.head.dccCalImpl,
        hasTxDebugLane = true,
        psijTrackerLane = ports.flatMap(_.psijTrackerLane).headOption,
        hasPsijPll = ports.exists(_.hasPsijPll),
        hasZqCal = ports.exists(_.hasZqCal),
        includeInterrupts = false
      )
    )
    require(
      canonical.forall(_ == canonical.head),
      "UCIe ports must share a register layout, but their parameters differ " +
        s"beyond address, moduleId, clock distribution, DCC controller, TX debug lane, PSIJ macros, ZQ calibration and interrupts: ${canonical.distinct.mkString("\n")}"
    )
    // Rendered with the lane, the PSIJ macros and the ZQ calibration, so their
    // registers come out as real ones; on a port without one they read 0 and
    // drop writes.
    edu.berkeley.cs.uciedigital.tilelink.GenUcieHeader
      .render(canonical.head, regenCommand)
  }

  def main(args: Array[String]): Unit = {
    require(
      args.length == 1,
      s"Usage: GenUcieHeader <output-path>; got ${args.mkString(" ")}"
    )
    val out = os.Path(args(0), os.pwd)
    os.makeDir.all(out / os.up)
    os.write.over(out, render())
    println(s"Wrote $out")
  }
}
