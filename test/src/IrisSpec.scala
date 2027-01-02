package edu.berkeley.cs.iris

import chisel3._
import chisel3.util._
import chisel3.experimental.BundleLiterals._

import org.chipsalliance.cde.config.Config
import org.scalatest.funspec.AnyFunSpec
import org.chipsalliance.diplomacy.lazymodule._
import org.chipsalliance.diplomacy._
import org.chipsalliance.cde.config.Parameters
import freechips.rocketchip.subsystem._
import freechips.rocketchip.prci._
import _root_.circt.stage.ChiselStage
import testchipip.uart.UARTAdapter
import freechips.rocketchip.jtag.JTAGIO
import freechips.rocketchip.util._
import freechips.rocketchip.devices.debug.SimJTAG
import edu.berkeley.cs.chippy.{SimTSI, TSIIO}
import testchipip.dram._
import testchipip.tsi.SerialRAM
import testchipip.dram.FastRAM
import edu.berkeley.cs.chippy.{SimTSI, TSIIO => ChippyTSIIO}
import testchipip.serdes.{SerialTLKey, CreditedSourceSyncPhitIO}
import testchipip.soc.{ChipletIO, ChipletRoutingKey}
import chisel3.simulator.stimulus.RunUntilSuccess
import chisel3.testing.HasTestingDirectory
import java.nio.file.Paths
import os.RelPath
import os.Path
import chisel3.experimental.dataview._
import edu.berkeley.cs.uciedigital.tilelink.{UcieAXI4Protocol, UcieBumpsIO, UcieProtocolFactory}

class ClockSourceIO extends Bundle {
  val power = Input(Bool())
  val gate = Input(Bool())
  val clk = Output(Clock())
}

class ClockSourceAtFreqMHz(val freqMHz: Double)
    extends BlackBox(
      Map(
        "PERIOD" -> DoubleParam(1000 / freqMHz)
      )
    )
    with HasBlackBoxInline {
  val io = IO(new ClockSourceIO)
  val moduleName = this.getClass.getSimpleName

  setInline(
    s"$moduleName.v",
    s"""
      |module $moduleName #(parameter PERIOD="") (
      |    input power,
      |    input gate,
      |    output clk);
      |  // 1 fs precision: at 1 ps the 8 GHz bypass clock's 62.5 ps half
      |  // period rounds to 63 ps, a 7.94 GHz clock. The UCIe link's centred
      |  // forwarded clock delay is sized for 8 GHz, and at 7.94 GHz each
      |  // MBINIT burst loses its first two UI and REPAIRMB fails.
      |  timeunit 1ns/1fs;
      |  reg clk_i = 1'b0;
      |  always #(PERIOD/2.0) clk_i = ~clk_i & (power & ~gate);
      |  assign clk = clk_i;
      |endmodule
      |""".stripMargin
  )
}

/** Low until `delayNs` of simulated time, then high: a board signal that comes
  * on late, such as a bench clock source turned on after power-up or a reset
  * line released late.
  */
class DelayedHigh(delayNs: Double)
    extends BlackBox(Map("DELAY_NS" -> DoubleParam(delayNs)))
    with HasBlackBoxInline {
  val io = IO(new Bundle { val out = Output(Bool()) })
  setInline(
    "DelayedHigh.v",
    """module DelayedHigh #(parameter real DELAY_NS = 0.0) (output reg out);
      |  timeunit 1ns/1ps;
      |  initial begin
      |    out = 1'b0;
      |    #(DELAY_NS) out = 1'b1;
      |  end
      |endmodule
      |""".stripMargin
  )
}

/** When the board drives each clock bump of one UCIe link, in us from
  * power-up: `Some(0)` from the start (the default), `Some(t)` from `t` on,
  * `None` never (the bump is left undriven).
  */
case class UcieBumpClocks(
    bypass: Option[Double] = Some(0),
    digitalBypass: Option[Double] = Some(0),
    sidebandBypass: Option[Double] = Some(0),
    ref: Option[Double] = Some(0)
)

/** Counts transitions on a UCIe link's observation bumps and reports them at
  * the end of simulation. A test uses this to check that the bumps bring-up
  * probes with a scope are driven at the chip's pins. `txData` is reported
  * only with `HAS_TX_DATA`, since a link built without the TX data debug lane
  * has no such bump.
  */
class DebugBumpMonitor(name: String, hasTxData: Boolean)
    extends BlackBox(
      Map(
        "NAME" -> StringParam(name),
        "HAS_TX_DATA" -> IntParam(if (hasTxData) 1 else 0)
      )
    )
    with HasBlackBoxInline {
  val io = IO(new Bundle {
    val mux0 = Input(Bool())
    val mux1 = Input(Bool())
    val txData = Input(Bool())
  })
  setInline(
    "DebugBumpMonitor.sv",
    """module DebugBumpMonitor #(parameter NAME = "", parameter HAS_TX_DATA = 1) (
      |    input mux0, input mux1, input txData);
      |  longint unsigned n_mux0 = 0, n_mux1 = 0, n_txData = 0;
      |  always @(mux0) n_mux0++;
      |  always @(mux1) n_mux1++;
      |  always @(txData) n_txData++;
      |  final begin
      |    if (HAS_TX_DATA)
      |      $display("Debug bumps %s: mux0 %0d mux1 %0d txData %0d",
      |          NAME, n_mux0, n_mux1, n_txData);
      |    else
      |      $display("Debug bumps %s: mux0 %0d mux1 %0d", NAME, n_mux0, n_mux1);
      |  end
      |endmodule
      |""".stripMargin
  )
}

/** Prints each UCIe controller's LTSM state as it changes, with the time, for
  * the two-chip harness (both chips, both links). Debug aid for bring-ups that
  * run from the chips' own cores, whose prints carry no time.
  */
class LtsmMonitor extends chisel3.experimental.ExtModule {
  setInline(
    "LtsmMonitor.sv",
    """module LtsmMonitor;
      |`ifndef SYNTHESIS
      |  timeunit 1ns/1ps;
      |  `define LTSM_M(c, l) SimTop.harness.c.system.router_domain.d2d_ports.l.ucie.controller.ucieDigital_logicalPhy.ltsm.io_currentState
      |  always @(`LTSM_M(chips_chiptop_lazy, d2d0_port))
      |    $display("[%0.3f us] chip1.ucie0 LTSM -> 0x%0h", $realtime / 1000.0, `LTSM_M(chips_chiptop_lazy, d2d0_port));
      |  always @(`LTSM_M(chips_chiptop_lazy, d2d1_port))
      |    $display("[%0.3f us] chip1.ucie1 LTSM -> 0x%0h", $realtime / 1000.0, `LTSM_M(chips_chiptop_lazy, d2d1_port));
      |  always @(`LTSM_M(chips_chiptop_lazy_1, d2d0_port))
      |    $display("[%0.3f us] chip2.ucie0 LTSM -> 0x%0h", $realtime / 1000.0, `LTSM_M(chips_chiptop_lazy_1, d2d0_port));
      |  always @(`LTSM_M(chips_chiptop_lazy_1, d2d1_port))
      |    $display("[%0.3f us] chip2.ucie1 LTSM -> 0x%0h", $realtime / 1000.0, `LTSM_M(chips_chiptop_lazy_1, d2d1_port));
      |  `undef LTSM_M
      |`endif
      |endmodule
      |""".stripMargin
  )
}

/** Prints a clock's period whenever it settles on a new value: after three
  * consecutive posedge-to-posedge intervals of the same length, and only if
  * that length differs from the last one printed. Tests grep the log for the
  * `<name> period <ns> ns` lines.
  */
class ClockPeriodMonitor(name: String)
    extends BlackBox(Map("NAME" -> StringParam(name)))
    with HasBlackBoxInline {
  val io = IO(new Bundle { val clk = Input(Clock()) })
  setInline(
    "ClockPeriodMonitor.sv",
    """module ClockPeriodMonitor #(parameter string NAME = "clock") (input clk);
      |  timeunit 1ns/1ps;
      |  realtime last = 0.0, period = 0.0, reported = 0.0;
      |  integer stable = 0;
      |  always @(posedge clk) begin
      |    if (last > 0.0) begin
      |      if ($realtime - last == period) stable = stable + 1;
      |      else stable = 0;
      |      period = $realtime - last;
      |      if (stable >= 3 && period != reported) begin
      |        $display("[ClockPeriodMonitor] %s period %0.3f ns (at %0.3f ns)", NAME, period, $realtime);
      |        reported = period;
      |      end
      |    end
      |    last = $realtime;
      |  end
      |endmodule
      |""".stripMargin
  )
}

class SimTop(
    nChips: Int,
    binaryPaths: Seq[Path],
    plusArgs: Seq[Seq[String]] = Seq.empty,
    fast: Boolean = false,
    serialTLFreqMHz: Option[Double] = None,
    memTrafficMonitor: Boolean = false, // experiments only, see IrisExperiments.scala
    clockTapMonitor: Boolean = false,
    digitalFreqMHz: Int = 500,
    ucieBypassFreqMHz: Double = 8000,
    timeoutUs: Long = 1000000,
    chipParams: Seq[Parameters] = Seq.empty,
    ltsmMonitor: Boolean = false,
    bumpClocks: (Int, Int) => UcieBumpClocks = (_, _) => UcieBumpClocks(),
    chipResetReleaseUs: Seq[Double] = Seq.empty,
    joinPorts: Boolean = false
)(implicit
    p: Parameters
) extends RawModule {
  val driver = Module(new TestDriver(timeoutUs))
  val harness = Module(
    new TestHarness(
      nChips,
      binaryPaths,
      plusArgs,
      fast,
      serialTLFreqMHz,
      clockTapMonitor,
      digitalFreqMHz,
      ucieBypassFreqMHz,
      chipParams,
      bumpClocks,
      chipResetReleaseUs,
      joinPorts
    )
  )
  if (memTrafficMonitor) Module(new MemTrafficMonitor)
  if (ltsmMonitor) {
    require(nChips == 2, "LtsmMonitor names the two-chip harness's links")
    Module(new LtsmMonitor)
  }
  harness.io.reset := driver.reset
  driver.success := harness.io.success
}

/** Fails the test after `timeoutUs` of simulated time. */
class TestDriver(timeoutUs: Long)
    extends ExtModule(Map("TIMEOUT_US" -> IntParam(timeoutUs))) {
  val success = IO(Input(Bool()))
  val reset = IO(Output(Bool()))
  setInline(
    "TestDriver.v",
    """module TestDriver #(parameter longint TIMEOUT_US = 1000000) (
      | input success,
      | output reg reset
      |);
      | // Own time unit: the UCIe behavioral clock models set `timescale 1ps,
      | // which otherwise carries over and turns the 10 ns reset into 10 ps.
      | timeunit 1ns/1ps;
      |`ifdef DEBUG
      | reg [2047:0] fsdbfile = 0;
      |`endif
      | initial begin
      |`ifdef DEBUG
      |   if ($value$plusargs("fsdbfile=%s", fsdbfile)) begin
      |`ifdef FSDB
      |     $fsdbDumpfile(fsdbfile);
      |     $fsdbDumpvars(0, SimTop, "+all");
      |`else
      |     $fdisplay(32'h80000002, "Error: +fsdbfile passed but compile did not enable +define+FSDB");
      |     $fatal;
      |`endif
      |   end
      |`endif
      |   $display("Resetting chip for 10 ns");
      |   reset = 1'b1;
      |   #10;
      |   reset = 1'b0;
      |   $display("Running test for up to %0d us", TIMEOUT_US);
      |   #(TIMEOUT_US * 1000);
      |   $display("Test timed out!");
      |   $fatal;
      | end
      | always @(posedge success) begin
      |   if (!reset) begin
      |     $display("Test completed successfully.");
      |`ifdef DEBUG
      |`ifdef FSDB
      |     $fsdbDumpoff;
      |`endif
      |`endif
      |     $finish;
      |   end
      | end
      |endmodule
    """.stripMargin
  )
}

/** Inverts its input for one UI at 16 GT/s after each falling edge of
  * `trigger`. An undriven input stays undriven.
  */
class ValidGlitch extends BlackBox with HasBlackBoxInline {
  val io = IO(new Bundle {
    val trigger = Input(Bool())
    val in = Input(Bool())
    val out = Output(Bool())
  })
  setInline(
    "ValidGlitch.sv",
    """module ValidGlitch(input trigger, input in, output out);
      |  timeunit 1ns/1fs;
      |  localparam real UI_NS = 0.0625; // 16 GT/s
      |  bit flip = 0;
      |  always @(negedge trigger) begin
      |    flip = 1;
      |    #UI_NS flip = 0;
      |  end
      |  assign out = flip ? ~in : in;
      |endmodule
      |""".stripMargin
  )
}

/** @param serialTLFreqMHz
  *   clock for the serial-TL link and the off-chip memory model behind it. None
  *   keeps the link on the 500 MHz chip clock; on silicon it is an external
  *   clock, typically much slower than the core.
  * @param clockTapMonitor
  *   attach a [[ClockPeriodMonitor]] to each chip's `clock_tap` output, which
  *   is otherwise left unconnected.
  * @param chipParams
  *   each chip's config, for chips built differently. Empty builds every chip
  *   from the implicit one.
  * @param bumpClocks
  *   when the board drives each UCIe link's clock bumps, by (chip, link).
  * @param chipResetReleaseUs
  *   per chip, how long after the harness reset the chip's `reset` pin is
  *   released, in us. The host side (TSI, memory, JTAG, UART) leaves reset at
  *   the harness reset, as a bench host that is up before the chip. Empty or
  *   0 releases the chip with the host.
  * @param joinPorts
  *   connects the two UCIe ports of a single chip to each other, so one
  *   program controls both ends of the link. To test framing errors, the
  *   program writes to the UART, and [[ValidGlitch]] then inverts the Valid
  *   Lane at both ends for one UI.
  */
class TestHarness(
    nChips: Int,
    binaryPaths: Seq[Path],
    plusArgs: Seq[Seq[String]] = Seq.empty,
    fast: Boolean = false,
    serialTLFreqMHz: Option[Double] = None,
    clockTapMonitor: Boolean = false,
    digitalFreqMHz: Int = 500,
    // The mainband bypass clock: half the lane rate (8 GHz for 16 GT/s).
    ucieBypassFreqMHz: Double = 8000,
    chipParams: Seq[Parameters] = Seq.empty,
    bumpClocks: (Int, Int) => UcieBumpClocks = (_, _) => UcieBumpClocks(),
    chipResetReleaseUs: Seq[Double] = Seq.empty,
    joinPorts: Boolean = false
)(implicit
    p: Parameters
) extends RawModule {
  require(!joinPorts || nChips == 1, "joinPorts wires the two ports of a single chip")
  require(nChips >= 1, s"nChips must be at least 1, got $nChips")
  if (fast) {
    require(binaryPaths.length == 1,
      s"When fast is enabled only 1 binary is needed (loaded into all chips via FastRAM +loadmem), got ${binaryPaths.length}")
  } else {
    require(binaryPaths.length == nChips,
      s"Number of binaries (${binaryPaths.length}) must match nChips ($nChips)")
  }
  val perChipPlusArgs =
    if (plusArgs.isEmpty) Seq.fill(nChips)(Seq.empty[String]) else plusArgs
  require(perChipPlusArgs.length == nChips,
    s"Number of plusArgs entries (${perChipPlusArgs.length}) must match nChips ($nChips)")
  val perChipParams = if (chipParams.isEmpty) Seq.fill(nChips)(p) else chipParams
  require(perChipParams.length == nChips,
    s"Number of chipParams entries (${perChipParams.length}) must match nChips ($nChips)")

  val io = IO(new Bundle {
    val success = Output(Bool())
    val reset = Input(Bool())
  })

  // A free-running clock from a simulation clock source.
  def freeRunningClock(freqMHz: Double): Clock = {
    val source = Module(new ClockSourceAtFreqMHz(freqMHz))
    source.io.power := true.B
    source.io.gate := false.B
    source.io.clk
  }

  val digitalClock = freeRunningClock(digitalFreqMHz)
  val ucieBypassMHz = ucieBypassFreqMHz
  val ucieDigitalBypassMHz = 500 // previously was 800
  val ucieSidebandBypassMHz = 800
  // The clocking tile's PLL reference, as in the UCIe repo's own harness.
  val ucieRefMHz = 100
  val ucieBypassClock = freeRunningClock(ucieBypassMHz)
  val ucieDigitalBypassClock = freeRunningClock(ucieDigitalBypassMHz)
  val ucieSidebandBypassClock = freeRunningClock(ucieSidebandBypassMHz)
  val ucieRefClock = freeRunningClock(ucieRefMHz)
  val serialTLClock = serialTLFreqMHz.map(freeRunningClock).getOrElse(digitalClock)

  implicit def view[A <: Data, B <: Data]
      : DataView[testchipip.tsi.TSIIO, TSIIO] =
    DataView(
      _ => new TSIIO,
      _.in -> _.in,
      _.out -> _.out
    )

  val chipSuccesses = WireInit(VecInit(Seq.fill(nChips)(false.B)))
  val uartTxd = WireDefault(true.B)

  def connectChip(binaryPath: Path, plusArgs: Seq[String], chipId: Int)(implicit p: Parameters): Seq[ChipletIO] = {
    val allPlusArgs = if (fast) plusArgs :+ s"+loadmem=${binaryPath.toString}" else plusArgs

    val chiptop_lazy = LazyModule(new IrisTop)
    val chiptop = Module(chiptop_lazy.module)
    chiptop.io.clock := digitalClock
    val chipReset = chipResetReleaseUs.lift(chipId).filter(_ > 0) match {
      case Some(us) =>
        val released = Module(new DelayedHigh(us * 1000)).io.out
        io.reset || !released
      case None => io.reset
    }
    chiptop.io.reset := chipReset.asAsyncReset

    val div =
      (digitalFreqMHz.toDouble * 1000000 / chiptop.uart.c.initBaudRate.toDouble).toInt
    UARTAdapter.connect(Seq(chiptop.uart), div, false)
    if (joinPorts) uartTxd := chiptop.uart.txd

    val dtm_success = WireInit(false.B)
    val jtag_wire = Wire(new JTAGIO)
    jtag_wire.TDO.data := chiptop.jtag.TDO
    jtag_wire.TDO.driven := true.B
    chiptop.jtag.TCK := jtag_wire.TCK
    chiptop.jtag.TMS := jtag_wire.TMS
    chiptop.jtag.TDI := jtag_wire.TDI
    val jtag = Module(new SimJTAG(tickDelay = 3))
    jtag.connect(
      jtag_wire,
      digitalClock,
      io.reset,
      ~(io.reset),
      dtm_success
    )

    chiptop.serial_tl.clock_in := serialTLClock

    // The memory model and TSI bridge sit on the far side of the link, so they
    // run on the link clock.
    val success = withClockAndReset(serialTLClock, io.reset) {
      if (fast) {
        val ram = Module(LazyModule(new FastRAM(chiptop_lazy.system.serdessers(0), p(SerialTLKey)(0), chipId = chipId)(
          chiptop_lazy.system.serdessers(0).p
        )).module)
        val ram_ser_io = ram.io.ser.asInstanceOf[CreditedSourceSyncPhitIO]

        ram_ser_io.in <> chiptop.serial_tl.out
        ram_ser_io.clock_in := chiptop.serial_tl.clock_out
        ram_ser_io.reset_in := chiptop.serial_tl.reset_out
        chiptop.serial_tl.in <> ram_ser_io.out
        chiptop.serial_tl.clock_in := ram_ser_io.clock_out
        chiptop.serial_tl.reset_in := ram_ser_io.reset_out
        SimTSI.connect(ram.io.tsi.map(_.viewAs[TSIIO]), serialTLClock, io.reset, binaryPath, allPlusArgs)
      } else {
        val ram = Module(LazyModule(new SerialRAM(chiptop_lazy.system.serdessers(0), p(SerialTLKey)(0))(
          chiptop_lazy.system.serdessers(0).p
        )).module)
        val ram_ser_io = ram.io.ser.asInstanceOf[CreditedSourceSyncPhitIO]

        ram_ser_io.in <> chiptop.serial_tl.out
        ram_ser_io.clock_in := chiptop.serial_tl.clock_out
        ram_ser_io.reset_in := chiptop.serial_tl.reset_out
        chiptop.serial_tl.in <> ram_ser_io.out
        chiptop.serial_tl.clock_in := ram_ser_io.clock_out
        chiptop.serial_tl.reset_in := ram_ser_io.reset_out
        SimTSI.connect(ram.io.tsi.map(_.viewAs[TSIIO]), serialTLClock, io.reset, binaryPath, allPlusArgs)
      }
    }
    if (clockTapMonitor) {
      Module(new ClockPeriodMonitor(s"chip$chipId clock_tap")).io.clk := chiptop.clock_tap
    }

    val chipSuccessReg = withReset(io.reset.asAsyncReset)(RegInit(false.B))
    when(dtm_success || success) { chipSuccessReg := true.B }
    chipSuccesses(chipId) := chipSuccessReg

    // The PHY bumps carry a single-ended mainband bypass clock; the PLL
    // reference pair and its RDAC bias are no longer bumps.
    Seq(chiptop.c2c_ucie0, chiptop.c2c_ucie1).zipWithIndex.foreach { case (ucie, i) =>
      // A bump the board drives from power-up shares the harness's source;
      // one that starts late gets its own, and an undriven one stays low.
      def bumpClock(shared: Clock, freqMHz: Double, startUs: Option[Double]): Clock =
        startUs match {
          case Some(us) if us <= 0 => shared
          case Some(us) =>
            val source = Module(new ClockSourceAtFreqMHz(freqMHz))
            source.io.power := Module(new DelayedHigh(us * 1000)).io.out
            source.io.gate := false.B
            source.io.clk
          case None => false.B.asClock
        }
      val clocks = bumpClocks(chipId, i)
      ucie.phy.bypassClk := bumpClock(ucieBypassClock, ucieBypassMHz, clocks.bypass)
      ucie.phy.digitalBypassClk :=
        bumpClock(ucieDigitalBypassClock, ucieDigitalBypassMHz, clocks.digitalBypass)
      ucie.phy.sidebandBypassClk :=
        bumpClock(ucieSidebandBypassClock, ucieSidebandBypassMHz, clocks.sidebandBypass)
      ucie.phy.refClk := bumpClock(ucieRefClock, ucieRefMHz, clocks.ref)
      // The board's resistor on the ZQ bump, on the link with one. Not part
      // of the die-to-die wiring below.
      ucie.zq_cal_50ohm.foreach(_ := true.B)
      val monitor = Module(
        new DebugBumpMonitor(s"chip$chipId.ucie$i", ucie.debug.txData.isDefined)
      )
      monitor.io.mux0 := ucie.debug.mux0
      monitor.io.mux1 := ucie.debug.mux1
      // Absent on a link built without the TX data debug lane.
      monitor.io.txData := ucie.debug.txData.getOrElse(false.B)
    }

    Seq(chiptop.c2c_ucie0, chiptop.c2c_ucie1)
  }

  withClockAndReset(digitalClock, io.reset) {
    val chips = (0 until nChips).map { i =>
      val binaryIdx = if (fast) 0 else i
      connectChip(binaryPaths(binaryIdx), perChipPlusArgs(i), chipId = i)(perChipParams(i))
    }
    // Each chip has 2 ports: [ucie0, ucie1]
    // Ring link from chip i to chip i+1 connects side 1 of chip i to side 0 of chip i+1:
    // ucie1(i) <-> ucie0(i+1)
    def connectRingLink(a: Seq[ChipletIO], b: Seq[ChipletIO]): Unit = {
      a(1).connect(b(0))  // ucie1  <-> ucie0
    }
    if (joinPorts) {
      val Seq(ucie0: UcieBumpsIO, ucie1: UcieBumpsIO) = chips(0)
      ucie0.connect(ucie1)
      Seq(ucie0 -> ucie1, ucie1 -> ucie0).foreach { case (receiver, sender) =>
        val glitch = Module(new ValidGlitch)
        glitch.io.trigger := uartTxd
        glitch.io.in := sender.phy.txValid
        receiver.phy.rxValid := glitch.io.out
      }
    } else if (nChips == 1) {
      chips(0).foreach(_.loopback)
    } else {
      for (i <- 0 until nChips) {
        connectRingLink(chips(i), chips((i + 1) % nChips))
      }
    }
    io.success := chipSuccesses.reduce(_ && _)
  }
}

// Builds every UCIe port with these protocols
class WithUcieProtocols(protocols: Seq[UcieProtocolFactory])
    extends Config((site, here, up) => {
      case ChipletRoutingKey =>
        up(ChipletRoutingKey).map(r =>
          r.copy(ports = r.ports.map {
            case port: UcieComplexPort => port.copy(ucie = port.ucie.copy(protocols = protocols))
            case port => port
          })
        )
    })

class IrisSpec extends AnyFunSpec {
  describe("Iris") {
    it("should generate valid System Verilog") {
      val targetDir = Utils.buildRoot / "Iris_should_generate_valid_System_Verilog"
      implicit val p = new IrisConfig
      ChiselStage.emitSystemVerilogFile(
        LazyModule(new IrisTop).module,
        args = Array(
          "--target-dir",
          targetDir.toString()
        )
      )

      freechips.rocketchip.util.ElaborationArtefacts.files.foreach { case (extension, contents) =>
        os.write.over(targetDir / s"Iris.${extension}", contents ())
      }
    }

    it("should run hello.riscv") {
      implicit val p = new IrisConfig(sim = true)
      val workDir = Utils.buildRoot / "Iris_should_run_hello_riscv"

      Utils.simulateTopWithBinaries(
        workDir,
        nChips = 2,
        binaryPaths = Seq(
          Utils.root / "software/hello0.riscv",
          Utils.root / "software/hello1.riscv",
        )
      )
    }

    // A router-table miss: one denied response and nothing sent out. Run on both
    // SBUS builds; the crossbar is the one taped out.
    for ((noc, tag) <- Seq(true -> "", false -> "_tapeout_sbus")) {
      it(s"should answer a router-table miss with one error and send nothing${if (noc) "" else " on the tapeout SBUS"}") {
        implicit val p: Parameters = new IrisConfig(sim = true, noc = noc)
        val chipidReg = p(ChipletRoutingKey).get.routerParams.tableAddress +
          p(ChipletRoutingKey).get.routerParams.tableEntries * 32
        val workDir = Utils.buildRoot / s"Iris_should_answer_a_router_miss$tag"
        val simLog = Utils.simulateTopWithBinaries(
          workDir,
          nChips = 1,
          binaryPaths = Seq(Utils.root / "software/router-miss.riscv"),
          plusArgs = Seq(Seq(f"+init_write=0x${chipidReg}%08x:0x1")),
          fast = true,
          timeoutUs = 800
        )
        Utils.assertLogContains(simLog, "router-miss: all checks passed")
      }
    }

    it("should run router tests") {
      implicit val p = new IrisConfig(sim = true)
      val workDir = Utils.buildRoot / "Iris_should_run_router_test"

      val chipid0 = 1
      val chipid1 = 2
      val chipidReg = p(ChipletRoutingKey).get.routerParams.tableAddress + p(ChipletRoutingKey).get.routerParams.tableEntries * 32
      val chip0PlusArgs = Seq(
        f"+init_write=0x${chipidReg}%08x:0x${chipid0}%08x",
      )
      val chip1PlusArgs = Seq(
        f"+init_write=0x${chipidReg}%08x:0x${chipid1}%08x"
      )

      Utils.simulateTopWithBinaries(
        workDir,
        nChips = 2,
        binaryPaths = Seq(
          Utils.root / "software/router.riscv"
        ),
        plusArgs = Seq(chip0PlusArgs, chip1PlusArgs),
        fast = true
      )
    }

    it("should run vme- benchmark binaries") {
      implicit val p = new IrisConfig(sim = true)
      val benchmarkDir = Utils.root / "saturn-vectors" / "benchmarks"
      val benchmarkBinaries =
        os.walk(benchmarkDir)
          .filter(os.isFile)
          .filter(path => path.last.startsWith("vme-") && path.last.endsWith(".riscv"))
          .sortBy(_.last)

      require(benchmarkBinaries.nonEmpty, s"No vme-* .riscv binaries found under $benchmarkDir")

      benchmarkBinaries.foreach { binaryPath =>
        val workDir = Utils.buildRoot / s"Iris_should_run_${binaryPath.last.stripSuffix(".riscv")}"
        Utils.simulateTopWithBinaries(
          workDir,
          nChips = 1,
          binaryPaths = Seq(binaryPath),
          fast = true
        )
      }
    }

    it("should run fast saturn vector test") {
      implicit val p = new IrisConfig(sim = true)
      val workDir = Utils.buildRoot / "Iris_should_run_fast_saturn_vector_test"

      Utils.simulateTopWithBinaries(
        workDir,
        nChips = 1,
        binaryPaths = Seq(Utils.root / "saturn-vectors" / "benchmarks" / "vec-sgemm.riscv"),
        fast = true
      )
    }

    // XNNPACK's int8 VME GEMM microkernels (qs8_qc8w gemm/igemm and qd8_f32_qc8w
    // gemm 16x4v__vme, as ExecuTorch runs them) against a scalar reference:
    // tile pairs, the strided activation packer and the pipelined
    // requantization epilogues on the Shuttle tile's OPU. Built by
    // `make conformance-smoke-vme.riscv` in zephyr-chipyard-sw/tests/xnn-vme-ukernel,
    // outside this repo: set IRIS_XNN_VME_BINARY to the built program. Without
    // it the test is canceled, not failed.
    it("should run XNNPACK qs8 and qd8 VME kernels") {
      implicit val p = new IrisConfig(sim = true)
      val workDir = Utils.buildRoot / "Iris_should_run_xnnpack_vme_kernels"
      val binary = sys.env.get("IRIS_XNN_VME_BINARY").map(os.Path(_, os.pwd))
      assume(
        binary.exists(os.exists(_)),
        "set IRIS_XNN_VME_BINARY to the path of conformance-smoke-vme.riscv to run this test"
      )

      Utils.simulateTopWithBinaries(
        workDir,
        nChips = 1,
        binaryPaths = Seq(binary.get),
        fast = true
      )
    }
    
    it("should run hello.riscv with FastRAM") {
      implicit val p = new IrisConfig(sim = true)
      val workDir = Utils.buildRoot / "Iris_should_run_hello_riscv_fast"

      Utils.simulateTopWithBinaries(
        workDir,
        nChips = 2,
        binaryPaths = Seq(Utils.root / "software/hello0.riscv"),
        fast = true
      )
    }

    it("should run four chip test") {
      implicit val p = new IrisConfig(sim = true)
      val workDir = Utils.buildRoot / "Iris_should_run_four_chip_test"

      val nChips = 4
      val chipidReg = p(ChipletRoutingKey).get.routerParams.tableAddress + p(ChipletRoutingKey).get.routerParams.tableEntries * 32
      val plusArgs = (1 to nChips).map { chipId =>
        Seq(f"+init_write=0x${chipidReg}%08x:0x${chipId}%08x")
      }

      Utils.simulateTopWithBinaries(
        workDir,
        nChips = nChips,
        binaryPaths = Seq(Utils.root / "software/hello.riscv"),
        plusArgs = plusArgs,
        fast = true
      )
    }

    it("should run ring test") {
      implicit val p = new IrisConfig(sim = true)
      val workDir = Utils.buildRoot / "Iris_should_run_ring_test"

      val nChips = 4
      val chipidReg = p(ChipletRoutingKey).get.routerParams.tableAddress + p(ChipletRoutingKey).get.routerParams.tableEntries * 32
      val plusArgs = (1 to nChips).map { chipId =>
        Seq(f"+init_write=0x${chipidReg}%08x:0x${chipId}%08x")
      }

      Utils.simulateTopWithBinaries(
        workDir,
        nChips = nChips,
        binaryPaths = Seq(Utils.root / "software/ring-hello.riscv"),
        plusArgs = plusArgs,
        fast = true
      )
    }

    it("should run ucie vec memcpy test") {
      implicit val p = new IrisConfig(sim = true)
      val workDir = Utils.buildRoot / "Iris_should_run_ucie_vec_memcpy_test"

      val chipid0 = 1
      val chipid1 = 2
      val chipidReg = p(ChipletRoutingKey).get.routerParams.tableAddress + p(ChipletRoutingKey).get.routerParams.tableEntries * 32
      val chip0PlusArgs = Seq(
        f"+init_write=0x${chipidReg}%08x:0x${chipid0}%08x",
      )
      val chip1PlusArgs = Seq(
        f"+init_write=0x${chipidReg}%08x:0x${chipid1}%08x"
      )

      Utils.simulateTopWithBinaries(
        workDir,
        nChips = 2,
        binaryPaths = Seq(
          Utils.root / "software/ucie-vec-memcpy.riscv"
        ),
        plusArgs = Seq(chip0PlusArgs, chip1PlusArgs),
        fast = true,
        timeoutUs = 300
      )
    }

    // The lab's bring-up: two chips, both UCIe links wired between them, and
    // the host only loading the program over each chip's serial TL. Each
    // chip's Rocket hart sets its clocks with software PLL lock detection,
    // trains both links with the generated software-trained bring-up at
    // 16 GT/s, then checks traffic both ways through each router port. The
    // Shuttle harts park. On the core a register access takes tens of cycles,
    // far inside what the controller's training timers allow while it waits
    // on software; an off-chip host's per-access latency is not.
    def twoChipRocketBringup(workDir: Path)(implicit p: Parameters): Unit = {
      val chipidReg = p(ChipletRoutingKey).get.routerParams.tableAddress + p(ChipletRoutingKey).get.routerParams.tableEntries * 32
      val binary = Utils.root / "software/ucie-two-chip-bringup.riscv"
      Utils.simulateTopWithBinaries(
        workDir,
        nChips = 2,
        binaryPaths = Seq(binary, binary),
        plusArgs = Seq(1, 2).map(id => Seq(f"+init_write=0x${chipidReg}%08x:0x${id}%08x")),
        timeoutUs = 6000,
        ltsmMonitor = true,
        // The software trainer's sweep samples on the data edges on purpose.
        // There the RX model gives x, which would reach the partner's point
        // test results over the sideband and hang training; resolve such
        // samples to random bits instead, as silicon's comparators do (as
        // ucie's two-die bench does for its software-trainer runs). The
        // traffic the program checks afterwards holds the phase it settles on.
        defines = Seq("RX_APERTURE_RANDOM")
      )
    }

    it("should take each UCIe interrupt of both links") {
      implicit val p = new IrisConfig(sim = true)
      val simLog = Utils.simulateTopWithBinaries(
        Utils.buildRoot / "Iris_should_take_each_UCIe_interrupt",
        nChips = 1,
        binaryPaths = Seq(Utils.root / "software/ucie-irq.riscv"),
        fast = true,
        timeoutUs = 6000,
        joinPorts = true,
        defines = Seq("RX_APERTURE_RANDOM")
      )
      Utils.assertLogContains(simLog, "UCIe interrupts passed")
    }

    it("should bring up both UCIe links between two chips from the Rocket cores") {
      implicit val p: Parameters = new IrisConfig(sim = true)
      twoChipRocketBringup(Utils.buildRoot / "Iris_should_bring_up_two_chips_from_the_Rocket_cores")
    }

    // The same bring-up on the SBUS that is taped out: rocket-chip's crossbar
    // (`noc = false`), as the top level's flow elaboration builds it, rather
    // than the Constellation NoC every other test here uses. TileLink monitors
    // stay on (`sim`), so the crossbar, the chiplet router and both links'
    // manager and client ports are checked as the traffic runs.
    it("should bring up two chips' UCIe links from the Rocket cores on the tapeout SBUS") {
      implicit val p: Parameters = new IrisConfig(sim = true, noc = false)
      twoChipRocketBringup(Utils.buildRoot / "Iris_should_bring_up_two_chips_from_the_Rocket_cores_tapeout_sbus")
    }

    it("should run ucie loopback test") {
            implicit val p = new IrisConfig(sim = true)
      val workDir = Utils.buildRoot / "Iris_should_run_ucie_loopback_test"

      val chipid0 = 1
      val chipidReg = p(ChipletRoutingKey).get.routerParams.tableAddress + p(ChipletRoutingKey).get.routerParams.tableEntries * 32
      val chip0PlusArgs = Seq(
        f"+init_write=0x${chipidReg}%08x:0x${chipid0}%08x",
      )

      Utils.simulateTopWithBinaries(
        workDir,
        nChips = 1,
        binaryPaths = Seq(Utils.root / "software/ucie-loopback.riscv"),
        plusArgs = Seq(chip0PlusArgs),
        fast = true,
        timeoutUs = 400
      )
    }

    it("should read and write an AXI4-mode chip from a DMA-mode chip") {
      // Chip 1 is the default Iris; chip 2's links carry only AXI4
      implicit val p = new IrisConfig(sim = true)
      val axiChip = new WithUcieProtocols(Seq(UcieAXI4Protocol)) ++ p
      val chipidReg = p(ChipletRoutingKey).get.routerParams.tableAddress + p(ChipletRoutingKey).get.routerParams.tableEntries * 32
      val plusArgs = Seq(1, 2).map(id => Seq(f"+init_write=0x${chipidReg}%08x:0x${id}%08x"))

      val simLog = Utils.simulateTopWithBinaries(
        Utils.buildRoot / "Iris_should_read_and_write_an_AXI4_chip_from_a_DMA_chip",
        nChips = 2,
        binaryPaths = Seq(Utils.root / "software/ucie-dma-axi.riscv"),
        plusArgs = plusArgs,
        fast = true,
        debug = true,
        chipParams = Seq(p, axiChip)
      )
      Utils.assertLogContains(simLog, "Chip 1: passed", "Chip 2: passed")
    }

    it("should run ucie digital loopback test") {
            implicit val p = new IrisConfig(sim = true)
      val workDir = Utils.buildRoot / "Iris_should_run_ucie_digital_loopback_test"

      val chipid0 = 1
      val chipidReg = p(ChipletRoutingKey).get.routerParams.tableAddress + p(ChipletRoutingKey).get.routerParams.tableEntries * 32
      val chip0PlusArgs = Seq(
        f"+init_write=0x${chipidReg}%08x:0x${chipid0}%08x",
      )

      Utils.simulateTopWithBinaries(
        workDir,
        nChips = 1,
        binaryPaths = Seq(Utils.root / "software/ucie-digital-loopback.riscv"),
        plusArgs = Seq(chip0PlusArgs),
        fast = true,
        debug = true,
        timeoutUs = 600
      )
    }

    // The PhyTest programs bring-up runs on the chip (docs/ucie_bringup.md),
    // run by the core through the SoC bus and UCIe register map, over the
    // behavioral lanes and clocking tile.
    // The loopback program turns every observation driver on for one LFSR run,
    // with `mux0` on the TX divided clock and `mux1` on an RX data lane. So
    // every debug bump of both links must toggle, which shows the scope points
    // reach the pins. Iris has no TX data debug lane, so no link reports one.
    def checkDebugBumps(simLog: Path): Unit = {
      val counts = Seq("chip0.ucie0", "chip0.ucie1").map { link =>
        link -> Utils.debugBumpCounts(simLog, link)
      }
      // `mux1` follows bit 0 of each received word, so it moves at most once
      // a word and idle words are zero: about 32 times in the program's
      // 64-word LFSR run. 16 is clear of that and of a bump that never moves.
      for ((link, bumps) <- counts) {
        assert(Set("mux0", "mux1").subsetOf(bumps.keySet))
        for ((bump, n) <- bumps) {
          assert(n > 16, s"$link debug bump $bump only moved $n times")
        }
      }
      assert(
        !counts.exists(_._2.contains("txData")),
        "a link reported a TX data debug lane, which Iris no longer has"
      )
    }

    it("should run phytest loopback test") {
      implicit val p = new IrisConfig(sim = true)
      checkDebugBumps(
        Utils.simulateTopWithBinaries(
          Utils.buildRoot / "Iris_should_run_phytest_loopback_test",
          nChips = 1,
          binaryPaths = Seq(Utils.root / "software/phytest-loopback.riscv"),
          fast = true,
          timeoutUs = 3000
        )
      )
    }

    it("should run phytest loopback test on the tapeout config") {
      // The configuration that is taped out (16b serial TL, no TL monitors),
      // with the serial TL on a 100 MHz external clock.
      implicit val p = new IrisConfig(sim = false)
      checkDebugBumps(
        Utils.simulateTopWithBinaries(
          Utils.buildRoot / "Iris_should_run_phytest_loopback_test_on_the_tapeout_config",
          nChips = 1,
          binaryPaths = Seq(Utils.root / "software/phytest-loopback.riscv"),
          fast = true,
          serialTLFreqMHz = Some(100),
          timeoutUs = 5000
        )
      )
    }

    it("should run phytest clocks test") {
      implicit val p = new IrisConfig(sim = true)
      Utils.simulateTopWithBinaries(
        Utils.buildRoot / "Iris_should_run_phytest_clocks_test",
        nChips = 1,
        binaryPaths = Seq(Utils.root / "software/phytest-clocks.riscv"),
        fast = true,
        timeoutUs = 1200
      )
    }

    it("should run phytest two-chip test") {
      implicit val p = new IrisConfig(sim = true)
      // Both chips run the one binary; the ring wires UCIe1 of each to UCIe0
      // of the other.
      Utils.simulateTopWithBinaries(
        Utils.buildRoot / "Iris_should_run_phytest_two_chip_test",
        nChips = 2,
        binaryPaths = Seq(Utils.root / "software/phytest-two-chip.riscv"),
        fast = true,
        timeoutUs = 500
      )
    }

    it("should run tacit always trace workload") {
      implicit val p = new IrisConfig(sim = true)
      val workDir = Utils.buildRoot / "Iris_should_run_tacit_always_trace"

      Utils.simulateTopWithBinaries(
        workDir,
        nChips = 1,
        binaryPaths = Seq(Utils.root / "software/tacit-always.riscv"),
        fast = true
      )
    }

    it("should run tacit always trace workload with parallel encoder") {
      implicit val p = new IrisConfig(sim = true)
      val workDir = Utils.buildRoot / "Iris_should_run_tacit_always_parallel_trace"

      Utils.simulateTopWithBinaries(
        workDir,
        nChips = 1,
        binaryPaths = Seq(Utils.root / "software/tacit-always.riscv"),
        fast = true
      )
    }

    it("should run tacit dma trace workload") {
      implicit val p = new IrisConfig(sim = true)
      val workDir = Utils.buildRoot / "Iris_should_run_tacit_dma_trace"

      Utils.simulateTopWithBinaries(
        workDir,
        nChips = 1,
        binaryPaths = Seq(Utils.root / "software/tacit-dma.riscv"),
        fast = true
      )
    }

    it("should run tacit dma trace workload with parallel encoder") {
      implicit val p = new IrisConfig(sim = true)
      val workDir = Utils.buildRoot / "Iris_should_run_tacit_dma_parallel_trace"

      Utils.simulateTopWithBinaries(
        workDir,
        nChips = 1,
        binaryPaths = Seq(Utils.root / "software/tacit-dma.riscv"),
        fast = true
      )
    }

    it("should run tacit dma trace workload on the tapeout serial TL") {
      // Tapeout config (16b serial TL, no TL monitors) with the link at 100 MHz.
      implicit val p = new IrisConfig(sim = false)
      val workDir = Utils.buildRoot / "Iris_should_run_tacit_dma_trace_tapeout_serial_tl"

      Utils.simulateTopWithBinaries(
        workDir,
        nChips = 1,
        binaryPaths = Seq(Utils.root / "software/tacit-dma.riscv"),
        fast = true,
        serialTLFreqMHz = Some(100)
      )
    }

    it("should boot hello.riscv over TSI on the tapeout serial TL") {
      // The tethered boot path as built: tapeout config (16b serial TL, no TL
      // monitors), link at 100 MHz, and no +loadmem -- SimTSI writes the
      // program into memory over the link, then raises hart 0's MSIP.
      implicit val p = new IrisConfig(sim = false)
      val workDir = Utils.buildRoot / "Iris_should_boot_hello_riscv_over_tsi_tapeout_serial_tl"

      val simLog = Utils.simulateTopWithBinaries(
        workDir,
        nChips = 1,
        binaryPaths = Seq(Utils.root / "software/hello.riscv"),
        serialTLFreqMHz = Some(100)
      )
      assert(!os.read(workDir / "sim" / "simulate.sh").contains("+loadmem"))
      Utils.assertLogContains(simLog, "Hello world chip")
    }

    it("should run a vector kernel on every hart and contend with AMOs and LR/SC") {
      // Harts 0 and 1 are the ShuttleTiles, hart 2 is Rocket (the program checks
      // marchid). Each runs a self-checking RVV kernel, then all three hammer
      // shared DRAM lines with AMOs and LR/SC; hart 0 checks the final values.
      implicit val p = new IrisConfig(sim = true)
      val workDir = Utils.buildRoot / "Iris_should_run_multihart_vec_amo"

      val simLog = Utils.simulateTopWithBinaries(
        workDir,
        nChips = 1,
        binaryPaths = Seq(Utils.root / "software/multihart-vec-amo.riscv"),
        fast = true
      )
      Utils.assertLogContains(simLog, "multihart-vec-amo: all checks passed")
    }

    it("should run vector and scalar FP on Rocket's vector unit") {
      // rocket-vfp.riscv: harts 2 (Rocket) and 0 (Shuttle) each run vector
      // FMA-class ops (.vf and .vv), FP ops outside the FMA, and scalar
      // fmadd/fmul/fadd at SEW 16, 32 and 64 on exact small integers; hart 0
      // checks both. Rocket's .vf ops at SEW 16 and 32 once read their scalar
      // as NaN: its FPU handed the vector unit the operand without its NaN box.
      implicit val p = new IrisConfig(sim = true)
      val workDir = Utils.buildRoot / "Iris_should_run_rocket_vfp"

      val simLog = Utils.simulateTopWithBinaries(
        workDir,
        nChips = 1,
        binaryPaths = Seq(Utils.root / "software/rocket-vfp.riscv"),
        fast = true
      )
      Utils.assertLogContains(simLog, "rocket-vfp: all checks passed")
    }

    it("should run the multihart vector and AMO kernel on the tapeout SBUS") {
      // The test above, on the SBUS crossbar that is taped out (`noc = false`).
      // The program ends at about 400 us. The timeout makes an LR/SC livelock
      // between the Shuttle harts fail the test instead of hanging it.
      implicit val p = new IrisConfig(sim = true, noc = false)
      val workDir = Utils.buildRoot / "Iris_should_run_multihart_vec_amo_tapeout_sbus"

      val simLog = Utils.simulateTopWithBinaries(
        workDir,
        nChips = 1,
        binaryPaths = Seq(Utils.root / "software/multihart-vec-amo.riscv"),
        fast = true,
        timeoutUs = 1500
      )
      Utils.assertLogContains(simLog, "multihart-vec-amo: all checks passed")
    }

    it("should not lose a store when another hart reads its line, on the tapeout SBUS") {
      // Hart 0 stores to a line it holds clean and writable, with loads queued
      // behind the store, while hart 1 loads the line: the L2's probe reaches
      // hart 0's data cache around the store's dirty-bit write, at a delay the
      // program sweeps a cycle at a time. Shuttle's MSHR once let the probe in
      // before that write, answered it as clean and dropped the store.
      implicit val p = new IrisConfig(sim = true, noc = false)
      val workDir = Utils.buildRoot / "Iris_should_not_lose_a_probed_store_tapeout_sbus"

      val simLog = Utils.simulateTopWithBinaries(
        workDir,
        nChips = 1,
        binaryPaths = Seq(Utils.root / "software/shuttle-store-probe.riscv"),
        fast = true,
        timeoutUs = 4000
      )
      Utils.assertLogContains(simLog, "shuttle-store-probe: all checks passed")
    }

    it("should keep running with the clock dividers programmed") {
      // clock-div.riscv steps the uncore and per-tile dividers through /2, /3
      // and /7, one at a time and mixed; each hart measures its clock against
      // mtime and runs a memory self-check after every change. It also sets
      // the clock_tap divider, whose output period the harness measures.
      implicit val p = new IrisConfig(sim = true)
      val workDir = Utils.buildRoot / "Iris_should_run_clock_div"

      val simLog = Utils.simulateTopWithBinaries(
        workDir,
        nChips = 1,
        binaryPaths = Seq(Utils.root / "software/clock-div.riscv"),
        fast = true,
        clockTapMonitor = true
      )
      Utils.assertLogContains(
        simLog,
        "clock-div: all checks passed",
        // 500 MHz chip clock: undivided, then /2, /3, /7.
        "chip0 clock_tap period 2.000 ns",
        "chip0 clock_tap period 4.000 ns",
        "chip0 clock_tap period 6.000 ns",
        "chip0 clock_tap period 14.000 ns"
      )
    }

    // Board-level clocking faults, on the SBUS that is taped out (`noc =
    // false`), since what a stuck access blocks depends on the bus.

    it("should report a UCIe access with no clock and finish it when the clock starts") {
      // Link 0's clock bumps are undriven, except its PHY test bypass clock,
      // which the board starts at 600 us, well after the program has seen
      // the stuck reads (about 260 us in). ucie-dead-clock.riscv sees the
      // stopped clock on the meters, then reads link 0's PhyTest window
      // anyway. It checks which control-bus devices still answer and that
      // link 0's chip-clock registers do not, then that everything completes
      // once the clock starts: no chip reset needed.
      implicit val p: Parameters = new IrisConfig(sim = true, noc = false)
      val simLog = Utils.simulateTopWithBinaries(
        Utils.buildRoot / "Iris_should_report_a_ucie_access_with_no_clock",
        nChips = 1,
        binaryPaths = Seq(Utils.root / "software/ucie-dead-clock.riscv"),
        fast = true,
        timeoutUs = 1200,
        bumpClocks = {
          case (0, 0) => UcieBumpClocks(None, Some(600), None, None)
          case _      => UcieBumpClocks()
        }
      )
      Utils.assertLogContains(
        simLog,
        "dead-clock: hart 2's read of link 0's PhyTest window is stuck",
        "dead-clock: all checks passed"
      )
    }

    it("should hold a host read of a UCIe window with no clock until the clock starts") {
      // The taped-out configuration, serial TL at 100 MHz. Before it starts
      // the program, the host releases link 0's UCIE_RST and reads link 0's
      // PhyTest window over TSI (`+init_read`). Run twice: with every clock
      // bump driven, then with none driven but link 0's PHY test bypass
      // clock, which the board starts at 400 us. Nothing times the read out:
      // the second run waits for the clock, then carries on.
      implicit val p: Parameters = new IrisConfig(sim = false, noc = false)
      val startUs = 400
      def run(tag: String, clocks: (Int, Int) => UcieBumpClocks): BigInt = {
        val simLog = Utils.simulateTopWithBinaries(
          Utils.buildRoot / s"Iris_should_hold_a_host_read_of_a_ucie_window$tag",
          nChips = 1,
          binaryPaths = Seq(Utils.root / "software/hello.riscv"),
          plusArgs = Seq(Seq("+init_write=0x002100a0:0x0", "+init_read=0x00200128")),
          fast = true,
          serialTLFreqMHz = Some(100),
          timeoutUs = 1500,
          bumpClocks = clocks
        )
        Utils.assertLogContains(simLog, "Hello world chip")
        // The host's report of its read; the cores' trace can come in between.
        assert(
          "(?s)Reading 200128 \\.\\.\\..*? got 0\\b".r
            .findFirstIn(os.read(simLog / os.up / "simulation.out"))
            .isDefined,
          s"the host's read of link 0's PhyTest window did not return 0; see $simLog"
        )
        "finish at simulation time\\s+(\\d+)".r
          .findFirstMatchIn(os.read(simLog))
          .map(m => BigInt(m.group(1)))
          .getOrElse(throw new AssertionError(s"no end time in $simLog"))
      }
      val startFs = BigInt(startUs) * 1000000000L
      val clocked = run("_clocked", (_, _) => UcieBumpClocks())
      val late = run(
        "",
        {
          case (0, 0) => UcieBumpClocks(None, Some(startUs), None, None)
          case _      => UcieBumpClocks(None, None, None, None)
        }
      )
      assert(clocked < startFs, s"with every clock the run ended at $clocked fs, not before $startFs")
      assert(late > startFs, s"with the clock late the run ended at $late fs, before it started")
    }

    it("should run PhyTest with no PLL reference clock") {
      // phytest-norefclk.riscv. Link 0 has no refClk: one round of
      // set_main_clk_locked's lock check must refuse PLL8, then PhyTest runs
      // on the bypass clocks.
      implicit val p: Parameters = new IrisConfig(sim = true, noc = false)
      val simLog = Utils.simulateTopWithBinaries(
        Utils.buildRoot / "Iris_should_run_phytest_with_no_pll_reference",
        nChips = 1,
        binaryPaths = Seq(Utils.root / "software/phytest-norefclk.riscv"),
        fast = true,
        timeoutUs = 3000,
        bumpClocks = {
          case (0, 0) => UcieBumpClocks(ref = None)
          case _      => UcieBumpClocks()
        }
      )
      Utils.assertLogContains(
        simLog,
        "pll_lock unlocked: PLL8 code never moved (no reference clock?)",
        "phytest-norefclk: all checks passed"
      )
    }

    it("should recover tiles gated or divided to /256 without a reset") {
      // clock-gate.riscv gates each tile, has Rocket gate itself, divides a
      // tile and then the uncore by 256, and reads a gated tile's TCM, undoing
      // each from another hart (a stand-in for the host). It also sets the
      // clock tap divider to /256, which the harness measures.
      implicit val p: Parameters = new IrisConfig(sim = true, noc = false)
      val simLog = Utils.simulateTopWithBinaries(
        Utils.buildRoot / "Iris_should_recover_tiles_gated_or_divided",
        nChips = 1,
        binaryPaths = Seq(Utils.root / "software/clock-gate.riscv"),
        fast = true,
        clockTapMonitor = true,
        timeoutUs = 1500
      )
      Utils.assertLogContains(
        simLog,
        "clock-gate: all checks passed",
        "chip0 clock_tap period 512.000 ns",
        "chip0 clock_tap period 2.000 ns"
      )
    }

    it("should bring up two chips' UCIe links with one chip leaving reset 200 us late") {
      // The two-chip Rocket bring-up on the tapeout SBUS, with chip 2's reset
      // pin released 200 us after chip 1's and after both hosts: chip 2's
      // host writes to it over serial TL before it is out of reset. Chip 1
      // then starts training its link to chip 2 about 200 us before chip 2's
      // program releases that link's UCIE_RST, so chip 1 waits in SBINIT on a
      // partner whose link is held in reset.
      implicit val p: Parameters = new IrisConfig(sim = true, noc = false)
      val chipidReg = p(ChipletRoutingKey).get.routerParams.tableAddress + p(ChipletRoutingKey).get.routerParams.tableEntries * 32
      val binary = Utils.root / "software/ucie-two-chip-bringup.riscv"
      val simLog = Utils.simulateTopWithBinaries(
        Utils.buildRoot / "Iris_should_bring_up_two_chips_with_one_reset_late",
        nChips = 2,
        binaryPaths = Seq(binary, binary),
        plusArgs = Seq(1, 2).map(id => Seq(f"+init_write=0x${chipidReg}%08x:0x${id}%08x")),
        timeoutUs = 6000,
        ltsmMonitor = true,
        defines = Seq("RX_APERTURE_RANDOM"),
        chipResetReleaseUs = Seq(0, 200)
      )
      Utils.assertLogContains(
        simLog,
        "chip 1: both links up, traffic clean through both ports",
        "chip 2: both links up, traffic clean through both ports"
      )
    }

    it("should bring up two chips' UCIe links with one chip in reset while the other trains") {
      // As above, with chip 2's reset pin released at 1 ms, after chip 1 has
      // entered SBINIT on its link to chip 2 (about 720 us): chip 1 sends
      // SBINIT patterns to a chip in reset for about 300 us, then waits for
      // it to come up, set its clocks and start training.
      implicit val p: Parameters = new IrisConfig(sim = true, noc = false)
      val chipidReg = p(ChipletRoutingKey).get.routerParams.tableAddress + p(ChipletRoutingKey).get.routerParams.tableEntries * 32
      val binary = Utils.root / "software/ucie-two-chip-bringup.riscv"
      val simLog = Utils.simulateTopWithBinaries(
        Utils.buildRoot / "Iris_should_bring_up_two_chips_with_one_in_reset",
        nChips = 2,
        binaryPaths = Seq(binary, binary),
        plusArgs = Seq(1, 2).map(id => Seq(f"+init_write=0x${chipidReg}%08x:0x${id}%08x")),
        timeoutUs = 6000,
        ltsmMonitor = true,
        defines = Seq("RX_APERTURE_RANDOM"),
        chipResetReleaseUs = Seq(0, 1000)
      )
      Utils.assertLogContains(
        simLog,
        "chip 1: both links up, traffic clean through both ports",
        "chip 2: both links up, traffic clean through both ports"
      )
    }

    it("should run MX and fp8 vector benchmarks") {
      // saturn-vectors' MX vector benchmarks as software/Makefile builds them,
      // with a fixed copy of vec-mx-matmul, whose check cannot fail upstream
      // (see software/saturn-benchmarks/). The fp8 GEMM, vme-fp8-gemm, checks
      // itself and runs under "should run vme- benchmark binaries".
      // Runs every benchmark, then fails with the list of those that failed.
      //
      // vec-fp8 is left out: at LMUL=8 its `vfmul.vv v3, v2, v1` and
      // `vmsne.vv v24, v3, v2` name register groups that are not multiples of
      // 8 (reserved encodings), it never uses b (v8) or c (v16), and it reads
      // its verdict from v24 rather than the vredor result, so its
      // "Correct"/"Incorrect" says nothing about the hardware (on Iris it
      // prints "Incorrect" and exits 1). Add it back once it is fixed.
      implicit val p = new IrisConfig(sim = true)
      val benchmarkDir = Utils.root / "software"
      val failures =
        Seq("vec-mx-binary", "vec-mx-unary", "vec-mx-matmul").flatMap {
          name =>
            val workDir = Utils.buildRoot / s"Iris_should_run_$name"
            scala.util
              .Try(
                Utils.simulateTopWithBinaries(
                  workDir,
                  nChips = 1,
                  binaryPaths = Seq(benchmarkDir / s"$name.riscv"),
                  fast = true
                )
              )
              .failed
              .toOption
              .map(e => s"$name: ${e.getMessage}")
        }
      assert(failures.isEmpty, failures.mkString("\n"))
    }

    it("should run hello.riscv with X-propagation") {
      // VCS -xprop=tmerge. The RANDOMIZE_* defines still apply, so registers
      // and memories start from random values rather than X; what xprop adds is
      // that an X reaching an if/case condition (e.g. from an undriven or
      // invalid signal) propagates instead of silently taking one branch.
      // Without RANDOMIZE_REG_INIT/MEM_INIT it stops at 21 ns: the chip's UART
      // txd is X while the chip is still in reset, and testchipip's
      // UARTAdapter, out of reset sooner, asserts on the X it samples.
      implicit val p = new IrisConfig(sim = true)
      val workDir = Utils.buildRoot / "Iris_should_run_hello_riscv_xprop"

      val simLog = Utils.simulateTopWithBinaries(
        workDir,
        nChips = 1,
        binaryPaths = Seq(Utils.root / "software/hello.riscv"),
        fast = true,
        xprop = true
      )
      Utils.assertLogContains(simLog, "Hello world chip")
    }

    it("should run phytest clocks test with X-propagation") {
      // As above: X-propagation over random initial values. The UCIe block
      // comes up through the stretched and synchronized uncore reset, then the
      // bring-up steps, so an X on that path fails the run.
      implicit val p = new IrisConfig(sim = true)
      val simLog = Utils.simulateTopWithBinaries(
        Utils.buildRoot / "Iris_should_run_phytest_clocks_test_xprop",
        nChips = 1,
        binaryPaths = Seq(Utils.root / "software/phytest-clocks.riscv"),
        fast = true,
        xprop = true,
        timeoutUs = 1200
      )
      Utils.assertLogContains(simLog, "phytest-clocks: all checks passed")
    }
  }

  describe("IrisDryRun") {
    it("should generate valid System Verilog") {
      val targetDir = Utils.buildRoot / "IrisDryRun_should_generate_valid_System_Verilog"
      implicit val p = new IrisDryRunConfig
      ChiselStage.emitSystemVerilogFile(
        LazyModule(new IrisDryRunTop).module,
        args = Array(
          "--target-dir",
          targetDir.toString()
        )
      )

      freechips.rocketchip.util.ElaborationArtefacts.files.foreach { case (extension, contents) =>
        os.write.over(targetDir / s"Iris.${extension}", contents ())
      }
    }
  }

  describe("TinyIris") {
    it("should generate valid System Verilog for TinyIris") {
      val targetDir = Utils.buildRoot / "TinyIris_should_generate_valid_System_Verilog"
      implicit val p = new TinyIrisConfig
      ChiselStage.emitSystemVerilogFile(
        LazyModule(new TinyIrisTop).module,
        args = Array(
          "--target-dir",
          targetDir.toString()
        )
      )

      freechips.rocketchip.util.ElaborationArtefacts.files.foreach { case (extension, contents) =>
        os.write.over(targetDir / s"Iris.${extension}", contents ())
      }
    }
  }
}
