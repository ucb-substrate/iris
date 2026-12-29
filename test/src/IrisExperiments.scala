package edu.berkeley.cs.iris

import chisel3._
import org.chipsalliance.cde.config.{Config, Parameters}
import org.scalatest.funspec.AnyFunSpec
import freechips.rocketchip.subsystem._
import testchipip.soc.ChipletRoutingKey
import edu.berkeley.cs.uciedigital.tilelink.UcieTLParams

// ============================================================================
// EXPERIMENTS ONLY. Nothing in this file is part of the tapeout configuration.
//
// The tapeout configuration is whatever IrisConfig (src/Iris.scala) builds; the
// IrisSpec tests elaborate it. Everything below layers sim-only overrides on top
// of IrisConfig(sim = false) to answer a performance question, and every
// experiment builds into a build/Experiment_* directory so its RTL and results
// cannot be mistaken for the tapeout ones.
// ============================================================================

/** Trace DMA sinks get `n` TileLink source IDs (outstanding writes) instead of 16. */
class WithExperimentTraceDMASources(n: Int) extends Config((site, here, up) => {
  case tacit.TraceSinkDMASourcesKey => n
})

/** Shrinks the L2 by `divisor` (fewer sets; ways and banks unchanged) so a trace
  * outgrows it in a short simulation. */
class WithExperimentSmallL2(divisor: Int) extends Config((site, here, up) => {
  case InclusiveCacheKey => up(InclusiveCacheKey).copy(sets = up(InclusiveCacheKey).sets / divisor)
})

/** Sizes the L2's outer MSHRs for an `cycles`-cycle memory round trip instead of
  * the tapeout value. */
class WithExperimentL2OuterLatency(cycles: Int) extends Config((site, here, up) => {
  case InclusiveCacheKey => up(InclusiveCacheKey).copy(memCycles = cycles)
})

/** Turns on every UCIe link's latency monitor (ucie/docs/streaming-protocol.md). */
class WithExperimentUcieLatencyMonitor extends Config((site, here, up) => {
  case ChipletRoutingKey => up(ChipletRoutingKey).map(r => r.copy(ports = r.ports.map {
    case UcieComplexPort(u) => UcieComplexPort(u.copy(latencyMonitor = true))
    case u: UcieTLParams    => u.copy(latencyMonitor = true)
    case other              => other
  }))
})

/** Sim-only probes on each UCIe link's mainband async queues, bound into the
  * UcieTL modules. Each keeps the enqueue time of every queued word and prints,
  * per window, the words in and out, the occupancy range and the min/mean/max
  * time a word spent in the queue (`ucie-q`); the low-rate chip-side queues
  * also print every word (`ucie-qe`). Times are in ns. `slips` counts dequeues
  * the probe had no enqueue for, e.g. around a reset. */
object UcieQueueProbe {
  // queue, prints every word, enqueue fire, dequeue fire
  private val queues = Seq(
    ("txAQ", true, "txAQ.io_enq_valid & txAQ.io_enq_ready", "txAQ.io_deq_valid & txAQ.io_deq_ready"),
    ("txUcieFifo", false, "txUcieFifo.io_enq_valid & txUcieFifo.io_enq_ready", "txUcieFifo.io_deq_valid & txUcieFifo.io_deq_ready"),
    // The PHY's RX queues are fed every cycle and always drained.
    ("rxUcieFifo", false, "rxUcieFifo.io_enq_ready", "rxUcieFifo.io_deq_valid"),
    ("rxAQ", true, "rxAQ.io_enq_valid & rxAQ.io_enq_ready", "rxAQ.io_deq_valid & rxAQ.io_deq_ready"),
    ("txTlFifo", true, "txTlFifo.io_enq_valid & txTlFifo.io_enq_ready", "txTlFifo.io_deq_valid & txTlFifo.io_deq_ready"),
    ("rxTlFifo", false, "rxTlFifo.io_enq_valid & rxTlFifo.io_enq_ready", "rxTlFifo.io_deq_valid")
  )
  private def binds(module: String): String = queues.map { case (q, each, enq, deq) =>
    s"""bind $module UcieQueueProbe #(.EACH(${if (each) 1 else 0})) probe_$q (
       |  .enq_clock($q.io_enq_clock), .enq_fire($enq),
       |  .deq_clock($q.io_deq_clock), .deq_fire($deq),
       |  .rst($q.io_enq_reset | $q.io_deq_reset));
       |""".stripMargin
  }.mkString

  /** The probe and its binds into the links with the given module names. */
  def sources(modules: Seq[String]): Map[String, String] = Map(
    "UcieQueueProbe.sv" -> (
      """module UcieQueueProbe #(parameter bit EACH = 0, parameter realtime WINDOW = 2000.0) (
        |  input enq_clock, input enq_fire, input deq_clock, input deq_fire, input rst);
        |  realtime q[$];
        |  realtime t_enq, res, res_min = 0, res_max = 0, res_sum = 0, win_start = 0;
        |  int unsigned n_enq = 0, n_deq = 0, occ_min = 0, occ_max = 0, slips = 0;
        |  always @(posedge enq_clock) begin
        |    if (rst) q.delete();
        |    else if (enq_fire) begin
        |      q.push_back($realtime);
        |      n_enq++;
        |      if (q.size() > occ_max) occ_max = q.size();
        |    end
        |  end
        |  always @(posedge deq_clock) begin
        |    if (rst) q.delete();
        |    else if (deq_fire) begin
        |      if (q.size() == 0) slips++;
        |      else begin
        |        t_enq = q.pop_front();
        |        res = $realtime - t_enq;
        |        if (n_deq == 0 || res < res_min) res_min = res;
        |        if (n_deq == 0 || res > res_max) res_max = res;
        |        res_sum += res;
        |        n_deq++;
        |        if (EACH) $display("ucie-qe %m %0.2f %0.2f", t_enq, $realtime);
        |      end
        |      if (q.size() < occ_min) occ_min = q.size();
        |    end
        |    if ($realtime - win_start >= WINDOW) begin
        |      if (n_enq != 0 || n_deq != 0 || slips != 0)
        |        $display("ucie-q %m t=%0.2f enq=%0d deq=%0d occ=%0d..%0d res=%0.2f/%0.2f/%0.2f slips=%0d",
        |          $realtime, n_enq, n_deq, occ_min, occ_max,
        |          res_min, n_deq == 0 ? 0.0 : res_sum / n_deq, res_max, slips);
        |      win_start = $realtime;
        |      n_enq = 0; n_deq = 0; slips = 0; res_sum = 0; res_min = 0; res_max = 0;
        |      occ_min = q.size(); occ_max = q.size();
        |    end
        |  end
        |endmodule
        |""".stripMargin + modules.map(binds).mkString
    )
  )
}

/** Sim-only probe of the harness memory (FastRAM's TL->AXI4 port, i.e. below
  * serial TL): counts AXI read/write requests and data beats and prints them at
  * the end of simulation. Uses hierarchical references, so it only works in the
  * single-chip fast harness. */
class MemTrafficMonitor extends chisel3.experimental.ExtModule {
  setInline(
    "MemTrafficMonitor.sv",
    """module MemTrafficMonitor;
      |`ifndef SYNTHESIS
      |  `define MTM_P SimTop.harness.chips_success_ram.tl2axi4
      |  longint unsigned ar = 0, aw = 0, r_beats = 0, w_beats = 0;
      |  always @(posedge `MTM_P.clock) begin
      |    if (`MTM_P.auto_out_ar_valid && `MTM_P.auto_out_ar_ready) ar <= ar + 1;
      |    if (`MTM_P.auto_out_aw_valid && `MTM_P.auto_out_aw_ready) aw <= aw + 1;
      |    if (`MTM_P.auto_out_r_valid  && `MTM_P.auto_out_r_ready)  r_beats <= r_beats + 1;
      |    if (`MTM_P.auto_out_w_valid  && `MTM_P.auto_out_w_ready)  w_beats <= w_beats + 1;
      |  end
      |  final $display("MEMTRAFFIC reads=%0d read_beats=%0d writes=%0d write_beats=%0d", ar, r_beats, aw, w_beats);
      |  `undef MTM_P
      |`endif
      |endmodule
      |""".stripMargin
  )
}

class IrisExperimentsSpec extends AnyFunSpec {
  // Tapeout RTL (16b serial TL, no TL monitors) with the link at 100 MHz, plus the
  // given experimental overrides.
  def tapeoutWith(overrides: Config*): Parameters =
    overrides.foldRight(new IrisConfig(sim = false): Config)((o, acc) => new Config(o ++ acc))

  def run(name: String, p: Parameters): Unit = {
    implicit val params: Parameters = p
    Utils.simulateTopWithBinaries(
      Utils.buildRoot / s"Experiment_$name",
      nChips = 1,
      binaryPaths = Seq(Utils.root / "software/tacit-dma.riscv"),
      fast = true,
      serialTLFreqMHz = Some(100),
      memTrafficMonitor = true
    )
  }

  describe("Experiment (not tapeout)") {
    it("tapeout config, memory traffic monitor only") {
      run("tapeout_memmon", tapeoutWith())
    }
    it("64 trace DMA sources") {
      run("dma_src64_memmon", tapeoutWith(new WithExperimentTraceDMASources(64)))
    }
    it("32KB L2") {
      run("l2_32k_memmon", tapeoutWith(new WithExperimentSmallL2(16)))
    }
    it("32KB L2 and 64 trace DMA sources") {
      run("l2_32k_dma_src64_memmon", tapeoutWith(new WithExperimentSmallL2(16), new WithExperimentTraceDMASources(64)))
    }
    // Informational only: the L2 is frozen for tapeout. Sizes the L2's outer MSHRs
    // for a 64-cycle memory round trip instead of the configured 4 (128 needs more outer source IDs than the 8-bit serial-TL source field allows).
    it("L2 sized for a 64-cycle memory") {
      run("l2_mem64_memmon", tapeoutWith(new WithExperimentL2OuterLatency(64)))
    }
    it("32KB L2 sized for a 64-cycle memory") {
      run("l2_32k_mem64_memmon", tapeoutWith(new WithExperimentSmallL2(16), new WithExperimentL2OuterLatency(64)))
    }
  }
  // UCIe link latency profiling: IrisConfig(sim = true), as the IrisSpec UCIe
  // tests use, plus the latency monitor. Its lines land in sim/simulation.out.
  describe("Experiment (not tapeout): UCIe latency") {
    def ucieRun(
        name: String,
        nChips: Int,
        binary: String,
        digitalFreqMHz: Int = 500,
        ucieBypassFreqMHz: Double = 8000
    ): Unit = {
      implicit val p: Parameters =
        new Config(new WithExperimentUcieLatencyMonitor ++ new IrisConfig(sim = true))
      val routing = p(ChipletRoutingKey).get.routerParams
      val chipIdReg = routing.tableAddress + routing.tableEntries * 32
      Utils.simulateTopWithBinaries(
        Utils.buildRoot / s"Experiment_$name",
        nChips = nChips,
        binaryPaths = Seq(Utils.root / "software" / binary),
        plusArgs = (1 to nChips).map(id => Seq(f"+init_write=0x$chipIdReg%08x:0x$id%08x")),
        fast = true,
        // Iris's two links, `moduleId` 0 and 1.
        extraSources = UcieQueueProbe.sources(Seq("UcieTL", "UcieTL_1")),
        digitalFreqMHz = digitalFreqMHz,
        ucieBypassFreqMHz = ucieBypassFreqMHz
      )
    }
    // The UCIe controller owns the lanes.
    it("controller loopback with latency monitor") {
      ucieRun("ucie_latmon_digital_loopback", 1, "ucie-digital-loopback.riscv")
    }
    // The same with the chip at 1 GHz, at 16 GT/s and at 32 GT/s.
    it("controller loopback at 1 GHz, 16 GT/s") {
      ucieRun("ucie_latmon_digital_loopback_1g_16gt", 1, "ucie-digital-loopback.riscv",
        digitalFreqMHz = 1000)
    }
    it("controller loopback at 1 GHz, 32 GT/s") {
      ucieRun("ucie_latmon_digital_loopback_1g_32gt", 1, "ucie-digital-loopback.riscv",
        digitalFreqMHz = 1000, ucieBypassFreqMHz = 16000)
    }
    // The raw TileLink mainband mode, for comparison.
    it("tl loopback with latency monitor") {
      ucieRun("ucie_latmon_loopback", 1, "ucie-loopback.riscv")
    }
    it("tl two-chip vec memcpy with latency monitor") {
      ucieRun("ucie_latmon_vec_memcpy", 2, "ucie-vec-memcpy.riscv")
    }
  }
}
