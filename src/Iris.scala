package edu.berkeley.cs.iris

import org.chipsalliance.cde.config.Config
import freechips.rocketchip.amba.axi4.{AXI4Bundle}
import testchipip.util.{ClockedIO}
import testchipip.soc._
import chisel3._
import chisel3.util._
import chisel3.reflect.DataMirror
import org.chipsalliance.cde.config.{Config, Parameters}
import freechips.rocketchip.diplomacy._
import freechips.rocketchip.rocket._
import freechips.rocketchip.subsystem._
import sifive.blocks.devices.uart._
import testchipip._
import testchipip.serdes._
import testchipip.boot._
import scala.collection.immutable.ListMap
import constellation.channel._
import constellation.routing._
import constellation.router._
import constellation.topology._
import constellation.noc._
import constellation.soc.{GlobalNoCParams}
import shuttle.common._
import saturn.common.{VectorParams, VectorIssueStructure}
import freechips.rocketchip.util.{AsyncQueueParams}
import freechips.rocketchip.subsystem._
import freechips.rocketchip.prci._
import freechips.rocketchip.devices.debug._
import freechips.rocketchip.devices.tilelink.BootROMLocated
import freechips.rocketchip.interrupts._
import freechips.rocketchip.tilelink.{TLBuffer, TLFragmenter, TLWidthWidget}
import edu.berkeley.cs.uciedigital.tilelink.{UcieChipletLink, UcieDmaProtocol, UcieTLProtocol}
import freechips.rocketchip.util._
import sifive.blocks.inclusivecache.{InclusiveCachePortParameters}

// Rocketchip's JTAGIO exposes the oe signal, which doesn't go off-chip
class JTAGChipIO(hasReset: Boolean) extends Bundle {
  val TCK = Input(Clock())
  val TMS = Input(Bool())
  val TDI = Input(Bool())
  val TDO = Output(Bool())
  val reset = Option.when(hasReset)(Input(Bool()))
}

class IrisSystem(implicit p: Parameters)
    extends edu.berkeley.cs.chippy.ChippySystem
    with CanHaveClockTap
    with testchipip.soc.CanHaveChipletRouting
    with testchipip.soc.CanHaveSubsystemInjectors // Enables the subsystem injector API
    with testchipip.soc.CanHaveSwitchableOffchipBus // Enables optional off-chip-bus with interface-switch
    with testchipip.serdes.CanHavePeripheryTLSerial
    with sifive.blocks.devices.uart.HasPeripheryUART
    with edu.berkeley.cs.chippy.clocking.HasChippyPRCI
    with constellation.soc.CanHaveGlobalNoC {
  Espresso.requireOnPath()

  // Connects the interrupts of each UCIe link to the PLIC. A register on the
  // sideband clock removes glitches before the interrupts are synchronized to
  // the interrupt bus clock. Its reset is asynchronous and works without the
  // sideband clock.
  for {
    ports <- d2d_ports.toSeq
    link <- ports.collect { case link: UcieChipletLink => link }
    ucie <- link.ucieTL
    irqs <- ucie.intNode
  } {
    val xing = ucie.controller.crossOut(irqs)(ValName(s"${link.name}_irq"))
    ibus { ibus.fromSync := xing(AsynchronousCrossing()) }
  }
}

/** Constellation's route computers minimize their routing tables with Chisel's
  * `decoder`, which quietly falls back to Quine-McCluskey when it cannot launch
  * espresso. On the Iris NoC that fallback runs for a long time and then dies
  * inside RouteComputer with "Vector cannot have negative size -2147483648", so
  * fail before elaboration instead.
  */
object Espresso {
  private lazy val check: Unit =
    try os.proc("espresso").call(stdin = ".i 1\n.o 1\n.type fr\n1 1\n.e\n")
    catch {
      // The same failure that makes Chisel's decoder fall back to QMC.
      case e: java.io.IOException =>
        throw new IllegalStateException(
          s"""Cannot run espresso (${e.getMessage}).
             |Iris needs espresso on PATH to generate its NoC: without it,
             |Chisel's decoder falls back to Quine-McCluskey, which blows up on
             |the route computers. Install it from
             |https://github.com/chipsalliance/espresso (see README.md).""".stripMargin
        )
    }

  def requireOnPath(): Unit = check
}

class IrisTop(implicit p: Parameters) extends LazyModule with BindingScope {
  val system = LazyModule(new IrisSystem)

  val tlbus = system.asInstanceOf[BaseSubsystem].locateTLBusWrapper(system.prciParams.slaveWhere)
  val baseAddress = system.prciParams.baseAddress
  val clockDivider = system.prci_ctrl_domain { LazyModule(new TLClockDivider (baseAddress + 0x20000, tlbus.beatBytes, enable=true)) }

  val clockGroupsSourceNode = ClockGroupSourceNode(
    Seq(ClockGroupSourceParameters())
  )
  tlbus.coupleTo("clock-div-ctrl")    { clockDivider.tlNode := TLFragmenter(tlbus.beatBytes, tlbus.blockBytes) := TLBuffer() := _ }  // Off-chip clock divider

  // The tile clock gates, at chippy's gater's address and instance name, but
  // ahead of its tile reset setter (see IrisTileClockGater).
  require(
    !system.prciParams.enableTileClockGating,
    "IrisTop adds its own tile clock gater; leave chippy's out (WithIrisTileClockGater)"
  )
  val clock_gater = system.prci_ctrl_domain {
    val clock_gater = LazyModule(new IrisTileClockGater(baseAddress, tlbus.beatBytes))
    clock_gater.tlNode := TLFragmenter(
      tlbus.beatBytes,
      tlbus.blockBytes,
      nameSuffix = Some("TileClockGater")
    ) := system.prci_ctrl_bus.get
    clock_gater
  }
  system.chiptopClockGroupsNode := clock_gater.clockNode := clockDivider.clockNode := clockGroupsSourceNode

  val debugClockSinkNode = ClockSinkNode(Seq(ClockSinkParameters()))
  debugClockSinkNode := system
    .locateTLBusWrapper(p(ExportDebug).slaveWhere)
    .fixedClockNode
  def debugClockBundle = debugClockSinkNode.in.head._1

  // Each UCIe link's register port, on the chiplet router's control bus. The
  // router cannot attach these itself: each is a crossbar in front of UcieTL's
  // register blocks, not the bare register node it takes.
  //
  // The buffer is the last thing before the port, so the register port, like
  // the links' manager ports (`managerBuffer` in their `UcieTLParams`, inside
  // the block), meets registers at UcieComplex's boundary. Until 2026-11-06 the width widget sat
  // between them, and two of IrisTop's signoff violators ran from this
  // buffer's queues through it into the block (-0.040) and back (-0.0002).
  system.d2d_ports.foreach { ports =>
    val cbus = system.locateTLBusWrapper(p(ChipletRoutingKey).get.controlBusWhere)
    val links = ports.collect { case link: UcieChipletLink => link }
    links.foreach { link =>
      cbus.coupleTo(s"${link.name}_control") {
        link.regNode := TLBuffer() := TLWidthWidget(cbus.beatBytes) :=
          TLFragmenter(cbus) := _
      }
    }
  }

  override lazy val module = new IrisTopImpl
  class IrisTopImpl extends LazyRawModuleImp(this) with DontTouch {
    val io = IO(new Bundle {
      val clock = Input(Clock())
      val reset = Input(AsyncReset())
    })

    clockGroupsSourceNode.out.foreach { case (bundle, edge) =>
      bundle.member.data.foreach { b =>
        b.clock := io.clock
        b.reset := io.reset
      }
    }

    // Connect debug pins
    val debug_io = system.debug.get
    Debug.connectDebugClockAndReset(Some(debug_io), debugClockBundle.clock)

    // We never use the PSDIO, so tie it off on-chip
    system.psd.psd.foreach { _ <> 0.U.asTypeOf(new PSDTestMode) }
    system.resetctrl.map { rcio =>
      rcio.hartIsInReset.map { _ := debugClockBundle.reset.asBool }
    }
    debug_io.extTrigger.foreach { t =>
      { t.in.req := false.B; t.out.ack := t.out.req; }
    } // Tie off extTrigger
    debug_io.disableDebug.foreach { d => d := false.B } // Tie off disableDebug
    // Drive JTAG on-chip IOs
    debug_io.systemjtag.map { j =>
      j.reset := ResetCatchAndSync(j.jtag.TCK, debugClockBundle.reset.asBool)
      j.mfr_id := p(JtagDTMKey).idcodeManufId.U(11.W)
      j.part_number := p(JtagDTMKey).idcodePartNum.U(16.W)
      j.version := p(JtagDTMKey).idcodeVersion.U(4.W)
    }

    val jtag = IO(new JTAGChipIO(false))
    debug_io.systemjtag.get.jtag.TCK := jtag.TCK
    debug_io.systemjtag.get.jtag.TMS := jtag.TMS
    debug_io.systemjtag.get.jtag.TDI := jtag.TDI
    jtag.TDO := debug_io.systemjtag.get.jtag.TDO.data

    // Tie off interupts and chip ID
    system.module.interrupts := DontCare

    val clock_tap = IO(Output(Clock()))
    clock_tap := system.clockTapIO.get.getWrappedValue

    val serial_tl = IO(
      new CreditedSourceSyncPhitIO(p(SerialTLKey)(0).phyParams.phitWidth)
    )
    serial_tl <> system.serial_tls(0)
    val uart = IO(chiselTypeOf(system.uart(0)))
    uart <> system.uart(0)

    // Connect D2D UCIe
    val uciePorts = UciePort.all(p)
    val c2c_ucie0 = IO(new edu.berkeley.cs.uciedigital.tilelink.UcieBumpsIO(uciePorts(0).numLanes, uciePorts(0).hasTxDebugLane, uciePorts(0).hasZqCal))
    val c2c_ucie1 = IO(new edu.berkeley.cs.uciedigital.tilelink.UcieBumpsIO(uciePorts(1).numLanes, uciePorts(1).hasTxDebugLane, uciePorts(1).hasZqCal))
    c2c_ucie0 <> system.d2d_port_ios.get(0)
    c2c_ucie1 <> system.d2d_port_ios.get(1)
  }
}


// ============================================================================
// Shared configuration
//
// IrisConfig and IrisDryRunConfig differ only in
//   * the SBUS NoC node mapping, and
//   * which optional blocks are present: the Rocket Saturn DMA vector unit, the
//     Shuttle tile with its Saturn OPU, and the UCIe chiplet router.
// Everything else is identical and lives in the fragments below.
//
// These are several fragments rather than one block because CDE composition is
// order-sensitive and the chip-specific fragments interleave with the shared
// ones:
//   * WithRocketVectorUnit rewrites the tiles WithNBigCores creates, so it must
//     sit to the LEFT of WithIrisRocketCore.
//   * The Shuttle fragments must sit to the RIGHT of WithIrisRocketCore. Tile
//     ids are handed out from `up(NumTiles)`, so this ordering is what makes the
//     Shuttle tile hart 0 and Rocket hart 1 -- which the NoC mapping keys
//     off by name ("Core 0 ICache", "Core 1 DCache").
// ============================================================================

/** SBUS NoC parameters. Only the node mapping differs between the two chips;
  * topology, channel/router params, routing and the B/E width division are
  * shared.
  */
object IrisNoCParams {
  def apply(
      nodeMapping: constellation.protocol.DiplomaticNetworkNodeMapping
  ): constellation.protocol.SplitACDxBETLNoCParams =
    constellation.protocol.SplitACDxBETLNoCParams(
      nodeMapping,
      acdNoCParams = NoCParams(
        topology = BidirectionalTorus1D(7),
        channelParamGen = (a, b) =>
          UserChannelParams(
            Seq.fill(6) { UserVirtualChannelParams(5) },
            unifiedBuffer = false
          ),
        routerParams =
          (i) => UserRouterParams(combineRCVA = true, combineSAST = true),
        routingRelation = BlockingVirtualSubnetworksRouting(
          BidirectionalTorus1DShortestRouting(),
          3,
          2
        )
      ),
      beNoCParams = NoCParams(
        topology = UnidirectionalTorus1D(7),
        channelParamGen = (a, b) =>
          UserChannelParams(
            Seq.fill(4) { UserVirtualChannelParams(5) },
            unifiedBuffer = false
          ),
        routerParams =
          (i) => UserRouterParams(combineRCVA = true, combineSAST = true),
        routingRelation = BlockingVirtualSubnetworksRouting(
          UnidirectionalTorus1DDatelineRouting(),
          2,
          2
        )
      ),
      beDivision = 8
    )
}

/** Tacit trace encoder and trace sinks.
  *
  * The trace arbiter monitor (a `TraceSinkMonitor` blackbox per tile, dumping
  * the encoded trace to a file) is simulation-only, so it is left out unless
  * `sim`. Its whole body is `ifndef SYNTHESIS`, so the netlist does not change,
  * but its `FILE_NAME` parameter is the tile's unique name: with it, two
  * otherwise identical tiles elaborate as two modules (`ShuttleTile` and
  * `ShuttleTile_1`), which PD would have to harden separately.
  */
class WithIrisTacitTrace(sim: Boolean = false)
    extends Config(
      // One DMA sink per tile with a port on each bus, chosen by its bus_select
      // register (soft-reset the DMA before changing it):
      //   0 (reset): FBUS -> SBUS, reaches the SBUS scratchpad, or DRAM through the L2
      //   1:         MBUS -> DRAM below the L2 (bypasses it)
      new tacit.WithTraceSinkDMA(1, buses = Some(Seq(FBUS, MBUS))) ++
        new tacit.WithTraceSinkAlways(0) ++
        (if (sim) new WithTacitTraceArbiterMonitor else Parameters.empty) ++
        new WithTacitParallelEncoder
    )

/** Widens the SBUS to 256b and drops the per-bus error devices. Sits on top of
  * the chip-specific WithSbusNoC.
  */
class WithIrisBusTweaks
    extends Config(
      new Config((site, here, up) => { case SystemBusKey =>
        up(SystemBusKey, site).copy(beatBytes = 256 / 8)
      }) ++
        new Config((site, here, up) => {
          case SystemBusKey    => up(SystemBusKey).copy(errorDevice = None)
          case ControlBusKey   => up(ControlBusKey).copy(errorDevice = None)
          case PeripheryBusKey => up(PeripheryBusKey).copy(errorDevice = None)
          case MemoryBusKey    => up(MemoryBusKey).copy(errorDevice = None)
          case FrontBusKey     => up(FrontBusKey).copy(errorDevice = None)
        })
    )

/** The Rocket tile and its L1 caches.
  *
  * NOTE: the DCache fragments sit to the RIGHT of WithNBigCores, so they apply
  * to `up(TilesLocated)` -- i.e. to tiles created below them -- and never reach
  * the Rocket tile WithNBigCores itself creates. The elaborated dcache tag array
  * is 64 sets (the DCacheParams default), not the 128 requested here; the ICache
  * fragments are to the LEFT and do take effect (128-set icache tag array).
  * Ordering preserved as-is -- moving WithNBigCores below the DCache fragments
  * would change the cache size and hence the SRAM count.
  */
class WithIrisRocketCore
    extends Config(
      // Decouple Rocket Core from uncore freq
      new freechips.rocketchip.rocket.WithAsynchronousCDCs(4, 3) ++
      // ICache
      new freechips.rocketchip.rocket.WithL1ICacheWays(2) ++
        new freechips.rocketchip.rocket.WithL1ICacheSets(128) ++
        new freechips.rocketchip.rocket.WithL1ICacheBlockBytes(64) ++
        new freechips.rocketchip.rocket.WithNBigCores(1) ++
        // DCache
        new freechips.rocketchip.rocket.WithL1DCacheBlockBytes(64) ++
        new freechips.rocketchip.rocket.WithL1DCacheSets(128) ++
        new freechips.rocketchip.rocket.WithL1DCacheWays(4)
    )

/** Everything downstream of the tiles: off-chip address range, serial TL, L2,
  * SBUS scratchpad, clocking, peripherals, debug and boot.
  *
  * @param sim
  *   expands the serial-TL phit/flit to 32b so simulation can load binaries
  *   faster, and keeps the TileLink monitors.
  */
class WithIrisUncore(sim: Boolean = false, busMHz: Double = 500.0)
    extends Config(
      // TileLink monitors are simulation-only assertion logic; keep them out of
      // anything headed for synthesis.
      (if (sim) Parameters.empty
       else new freechips.rocketchip.subsystem.WithoutTLMonitors) ++
        new testchipip.soc.WithOffchipAddressRange(AddressSet.misaligned(0x800000000L, 0x2000000000L)) ++
        // 1 serial tilelink port
        new testchipip.serdes.WithSerialTL(
          Seq(
            testchipip.serdes.SerialTLParams(
              // port acts as a manager of offchip memory
              manager = Some(
                testchipip.serdes.SerialTLManagerParams(
                  memParams = Seq(
                    testchipip.serdes.ManagerRAMParams(
                      address = BigInt("80000000", 16),
                      size = BigInt("100000000", 16)
                    )
                  ),
                  isMemoryDevice = true,
                  slaveWhere = MBUS
                )
              ),
              // Allow an external manager to probe this chip
              client = Some(testchipip.serdes.SerialTLClientParams()),
              // 16-bit bidir interface, synced to an external clock
              phyParams = {
                val (phitWidth, flitWidth) = if (sim) {
                  (32, 32)
                } else {
                  (16, 96)
                }
                testchipip.serdes.CreditedSourceSyncSerialPhyParams(
                  phitWidth = phitWidth,
                  flitWidth = flitWidth,
                  genClock = false
                )
              }
            )
          )
        ) ++
        // Remove axi4 mem port
        new freechips.rocketchip.subsystem.WithNoMemPort ++

        // ==================================
        // Set up memory
        // ==================================
        // Adds buffers on the inclusive LLC, to improve PD
        new Config((site, here, up) => { case InclusiveCacheKey =>
          up(InclusiveCacheKey).copy(
            bufInnerInterior = InclusiveCachePortParameters.full,
            bufOuterInterior = InclusiveCachePortParameters.full,
            bufInnerExterior = InclusiveCachePortParameters.full,
            bufOuterExterior = InclusiveCachePortParameters.full
          )
        }) ++

        new freechips.rocketchip.subsystem.WithInclusiveCache(
          nWays = 4,
          capacityKB = 512,
          outerLatencyCycles = 4
        ) ++
        new freechips.rocketchip.subsystem.WithNBanks(4) ++
        new testchipip.soc.WithNoScratchpadMonitors ++
        new testchipip.soc.WithScratchpad(
          base = 0x580000000L,
          size = (1L << 17), // 128KB
          banks = 2,
          partitions = 1,
          buffer = BufferParams.default,
          outerBuffer = BufferParams.default
        ) ++

        // ==================================
        // Set up clock./reset
        // ==================================
        // Create the uncore clock group
        new edu.berkeley.cs.chippy.clocking.WithClockGroupsCombinedByName(
          (
            "uncore",
            Seq(
              "implicit",
              "sbus",
              "mbus",
              "cbus",
              "system_bus",
              "fbus",
              "pbus",
              "d2d"
            ),
            Nil
          )
        ) ++
        new freechips.rocketchip.subsystem.WithNoMMIOPort ++
        new freechips.rocketchip.subsystem.WithNoSlavePort ++
        /** add a UART */
        new Config((site, here, up) => { case PeripheryUARTKey =>
          Seq(UARTParams(address = 0x10020000))
        }) ++

        /** enable the SBA (system-bus-access) feature of the debug module */
        new freechips.rocketchip.subsystem.WithDebugSBA ++
        new Config((site, here, up) => { case DebugModuleKey =>
          up(DebugModuleKey).map(_.copy(nAbstractDataWords = 8))
        }) ++

        /** increase debug module data word capacity */
        new freechips.rocketchip.subsystem.WithJtagDTM ++
        /** set the debug module to expose a JTAG port */

        new testchipip.boot.WithBootAddrReg ++
        /** add a boot-addr-reg for configurable boot address */
        // CLINT and PLIC related settings goes here
        new freechips.rocketchip.subsystem.WithNExtTopInterrupts(0) ++
        /** no external interrupts */

        new freechips.rocketchip.subsystem.WithDTS("ucb-bar,chipyard", Nil) ++
        /** custom device name for DTS (embedded in BootROM) */
        new Config((site, here, up) => { case BootROMLocated(x) =>
          up(BootROMLocated(x), site)
            .map(
              _.copy(
                address = 0x10000,
                size = 0x10000,
                hang = 0x10000,
                contentFileName = ResourceFileName(
                  s"/testchipip/bootrom/bootrom.rv${site(MaxXLen)}.img"
                )
              )
            )
        }) ++

        // Bus/interconnect settings
        /** hierarchical buses including sbus/mbus/pbus/fbus/cbus/l2 */
        new freechips.rocketchip.subsystem.WithCoherentBusTopology ++
        /** leave the bus clocks undriven by sbus */
        new freechips.rocketchip.subsystem.WithDontDriveBusClocksFromSBus ++
        /** add default EICG_wrapper clock gate model */
        new freechips.rocketchip.subsystem.WithClockGateModel ++
        new edu.berkeley.cs.chippy.clocking.WithPeripheryBusFrequency(busMHz) ++
        new edu.berkeley.cs.chippy.clocking.WithMemoryBusFrequency(busMHz) ++
        new edu.berkeley.cs.chippy.clocking.WithControlBusFrequency(busMHz) ++
        new edu.berkeley.cs.chippy.clocking.WithSystemBusFrequency(busMHz) ++
        new edu.berkeley.cs.chippy.clocking.WithFrontBusFrequency(busMHz) ++
        new Config((site, here, up) => { case OffchipBusKey =>
          up(OffchipBusKey, site)
            .copy(dtsFrequency = Some(BigInt((busMHz * 1e6).toLong)))
        }) ++

        /** Unspecified clocks within a bus will receive the bus frequency if
          * set
          */
        new edu.berkeley.cs.chippy.clocking.WithInheritBusFrequencyAssignments ++
        /** drive the subsystem diplomatic clocks from ChipTop instead of using
          * implicit clocks
          */
        new edu.berkeley.cs.chippy.clocking.WithNoSubsystemClockIO ++

        new freechips.rocketchip.system.BaseConfig
    )


/** Digital chip configuration.
  *
  * Simulation flag expands tilelink bus to allow faster binary loading.
  *
  * @param noc
  *   the SBUS is the Constellation NoC below; without it, rocket-chip's default
  *   SBUS crossbar.
  * @param busMHz
  *   the uncore bus frequencies (`WithIrisUncore`).
  */
class IrisConfig(sim: Boolean = false, noc: Boolean = true, busMHz: Double = 500.0)
    extends Config(
      new WithIrisTileClockGater ++
      new WithIrisTacitTrace(sim) ++

        // ==================================
        // Set up buses
        // ==================================
        (if (!noc) Parameters.empty else
        new constellation.soc.WithSbusNoC(
          IrisNoCParams(
            constellation.protocol.DiplomaticNetworkNodeMapping(
              // Numbered in the order the ring runs round IrisTop's NoC channel
              // (`iris_hierarchy` in vlsi/src/iris.rs), so each link joins
              // physical neighbours: Shuttle tile 0 at its top, the
              // scratchpads, the L2, Shuttle tile 1 at its bottom, PBUS/debug
              // (no block), Rocket at the top of the east column, UCIe.
              inNodeMapping = ListMap(
                "Core 0 ICache" -> 0, // Shuttle tile 0 (top)
                "debug[0]" -> 4, // Front BUS
                "Core 1 ICache" -> 3, // Shuttle tile 1 (bottom)
                "Core 2 DCache" -> 5, // RocketTile
                "ucie-client" -> 6
              ),
              outNodeMapping = ListMap(
                "Core 0 TCM" -> 0, // Shuttle tile 0 TCM (top)
                "Core 1 TCM" -> 3, // Shuttle tile 1 TCM (bottom)
                "ctrls[0]" -> 4, // PBUS
                "serdesser[2]|" -> 2, // L2
                "serdesser[3]|" -> 2, // L2
                "serdesser[1]|" -> 2, // L2
                "serdesser[0]|" -> 2, // L2
                "ucie[0]" -> 6, // UCie 0
                "ram[0]|" -> 1, // SBUS SPAD (?)
                "ram[1]|" -> 1 // Also SBUS SPAD?
              )
            )
          ),
          inlineNoC = true
        )) ++
        new WithIrisBusTweaks ++

        // ==================================
        // Rocket
        // ==================================
        // Saturn DMA
        new saturn.rocket.WithRocketVectorUnit(256, 256, VectorParams.dmaParams) ++
        new WithIrisRocketCore ++

        // ==================================
        // Shuttle Tile + Saturn Cores
        // ==================================
        new shuttle.common.WithAsynchronousShuttleTiles(4, 3) ++ // Add async crossings between RocketTile and uncore
        // The vector configuration that ran the XNNPACK int8 VME GEMMs fastest
        // (saturn chipyard/OPUConfigs.scala's VME default): a second, FMA-only
        // FP sequencer with integer vmul/vmacc on the integer path, so GEMM
        // epilogues don't serialize on one FP sequencer; deeper dispatch and
        // issue queues, since dispatch is in order and a full queue stops the
        // next tile's loads and sf.mm; the OPU readout on its own issue queue;
        // and Shuttle issuing vector instructions from lane 1 and vconfig
        // instructions in pairs.
        new saturn.shuttle.WithShuttleVectorUnit(
          256,
          128,
          VectorParams.opuMxParams.copy(
            issStructure = VectorIssueStructure.MultiFMAIntMAC,
            vsiqEntries = 16, vdqEntries = 8, vxissqEntries = 8, vsissqEntries = 8,
            opuReadoutIssqEntries = 8)
        ) ++
        new shuttle.common.WithShuttleVectorIssueLane1 ++
        new shuttle.common.WithShuttleVConfigPairs ++
        new shuttle.common.WithShuttleTileBeatBytes(16) ++
        new shuttle.common.WithTCM(size = 128L << 10, banks = 2) ++
        // ICache
        new shuttle.common.WithL1ICacheWays(2) ++
        new shuttle.common.WithL1ICacheSets(64) ++
        // DCache
        new shuttle.common.WithL1DCacheWays(2) ++
        // new shuttle.common.WithL1DCacheSets(256) ++
        new shuttle.common.WithL1DCacheBanks(1) ++
        new shuttle.common.WithL1DCacheTagBanks(1) ++
        // Two Shuttle tiles, harts 0 and 1, so Rocket is "Core 2" in the NoC
        // mapping above. Each carries a 4x4 OuterProductCluster array. They
        // must elaborate as ONE module for PD to harden a single ShuttleTile:
        // `WithIrisTacitTrace` keeps the per-tile trace monitor, the only
        // thing that differed between them, out of non-sim builds.
        new shuttle.common.WithNShuttleCores(2) ++

        // Chiplet Router with two D2D SerialTL ports and two D2D UCIe ports
        new testchipip.soc.WithChipletRouting(testchipip.soc.ChipletRoutingParams(
          routerParams = testchipip.soc.OffchipRouterParams(tableEntries = 4),
          ports = Seq(
            // PD hardens the two UCIe links together, so UcieComplexPort puts
            // both instances inside one UcieComplex module. Each link is still
            // its own module, `moduleId` 0 and 1, so that a physical design can
            // give each the lane clock distribution network laid out for its
            // own bump field (see `ClkDistLayout`). Each link also has its own
            // high-speed and digital bypass clock bumps.
            //
            // Each link's eight datapath async queues are 16 deep, not the
            // default 32: at 32 their storage was 258k of UcieComplex's 544k
            // flops. 16 still covers the ~8-cycle pointer round trip of a
            // 3-stage synchronizer pair, so the queues that stream every cycle
            // keep streaming; 8 would sit right at it.
            //
            // Each link's manager port is registered inside UcieComplex
            // (`managerBuffer`, two entries on A and D). Without it the port
            // meets the router's D-channel round-robin arbiter directly, which
            // turns a link's `d.valid` into every link's `d.ready` in the same
            // cycle. IrisTop's signoff of 2026-11-05 failed on exactly that:
            // from d2d0's response buffer, out of UcieComplex, through the
            // arbiter and back in to its credit counter (or d2d1's clock gates)
            // in one 2 ns cycle, -0.391 at worst. The block's own timing saw
            // each half alone, inside the 0.2 ns I/O budget its SDC gives the
            // outside. A cycle of latency each way.
            //
            // Neither link has a TX data debug lane (`hasTxDebugLane`): the
            // lane's TX tile is a die-to-die driver, not made to drive a bump
            // off the package. Both keep its registers' slots, which read 0,
            // so they still share one register layout.
            // TODO: decide what to do with the bump link 1's lane had,
            // `c2c_ucie1_debug_txData` at (31, 16), which is left as a
            // floating pad.
            //
            // The PSIJ tracker drives RX data lane 4 of link 0, whose tile
            // sits beside the RX clock lane with room under it for the
            // tracker. The PSIJ trainer PLL is in link 1. It was there to
            // clock the TX data debug lane; with no lane, it is observed only
            // through its divide-by-16 on the debug muxes, and
            // `txDebugClkFromPsijPll` switches nothing. Each link keeps the
            // other's registers, which read 0.
            //
            // The ZQ calibration macro and its controller are in link 0, with
            // the chip's one ZQ bump (`c2c_ucie0_zq_cal_50ohm`) for the
            // external 50 ohm resistor. Software copies its codes into both
            // links' lanes; link 1 keeps its registers, which read 0.
            //
            // Both links carry TL and the raw-packet DMA mode; `protocolSel`
            // picks one at run time, TL out of reset. DMA mode has no credits,
            // so its RX buffer is 64 deep: at 8 it drops part of an 8-beat
            // AXI4 read burst.
            UcieComplexPort(edu.berkeley.cs.uciedigital.tilelink.UcieTLParams(
              address = 0x200000,
              managerWhere = SBUS,
              numLanes = 16,
              queueParams = AsyncQueueParams(depth = 16),
              includeDefaultModels = true,
              includeInterrupts = true,
              sim = sim,
              managerBuffer = BufferParams.default,
              hasTxDebugLane = false,
              psijTrackerLane = Some(4),
              hasZqCal = true,
              protocols = Seq(UcieTLProtocol, UcieDmaProtocol(rxBufferDepth = 64))
            )),
            UcieComplexPort(edu.berkeley.cs.uciedigital.tilelink.UcieTLParams(
              address = 0x220000,
              managerWhere = SBUS,
              numLanes = 16,
              queueParams = AsyncQueueParams(depth = 16),
              includeDefaultModels = true,
              includeInterrupts = true,
              sim = sim,
              moduleId = 1,
              managerBuffer = BufferParams.default,
              hasTxDebugLane = false,
              hasPsijPll = true,
              protocols = Seq(UcieTLProtocol, UcieDmaProtocol(rxBufferDepth = 64))
            ))
        ))) ++
        new WithIrisUncore(sim, busMHz)
    )


class IrisDryRunTop(implicit p: Parameters) extends LazyModule with BindingScope {
  val system = LazyModule(new IrisSystem)
  val clockGroupsSourceNode = ClockGroupSourceNode(
    Seq(ClockGroupSourceParameters())
  )
  system.chiptopClockGroupsNode := clockGroupsSourceNode
  val debugClockSinkNode = ClockSinkNode(Seq(ClockSinkParameters()))
  debugClockSinkNode := system
    .locateTLBusWrapper(p(ExportDebug).slaveWhere)
    .fixedClockNode
  def debugClockBundle = debugClockSinkNode.in.head._1

  override lazy val module = new IrisTopImpl
  class IrisTopImpl extends LazyRawModuleImp(this) with DontTouch {
    val io = IO(new Bundle {
      val clock = Input(Clock())
      val reset = Input(AsyncReset())
    })

    clockGroupsSourceNode.out.foreach { case (bundle, edge) =>
      bundle.member.data.foreach { b =>
        b.clock := io.clock
        b.reset := io.reset
      }
    }

    // Connect debug pins
    val debug_io = system.debug.get
    Debug.connectDebugClockAndReset(Some(debug_io), debugClockBundle.clock)

    // We never use the PSDIO, so tie it off on-chip
    system.psd.psd.foreach { _ <> 0.U.asTypeOf(new PSDTestMode) }
    system.resetctrl.map { rcio =>
      rcio.hartIsInReset.map { _ := debugClockBundle.reset.asBool }
    }
    debug_io.extTrigger.foreach { t =>
      { t.in.req := false.B; t.out.ack := t.out.req; }
    } // Tie off extTrigger
    debug_io.disableDebug.foreach { d => d := false.B } // Tie off disableDebug
    // Drive JTAG on-chip IOs
    debug_io.systemjtag.map { j =>
      j.reset := ResetCatchAndSync(j.jtag.TCK, debugClockBundle.reset.asBool)
      j.mfr_id := p(JtagDTMKey).idcodeManufId.U(11.W)
      j.part_number := p(JtagDTMKey).idcodePartNum.U(16.W)
      j.version := p(JtagDTMKey).idcodeVersion.U(4.W)
    }

    val jtag = IO(new JTAGChipIO(false))
    debug_io.systemjtag.get.jtag.TCK := jtag.TCK
    debug_io.systemjtag.get.jtag.TMS := jtag.TMS
    debug_io.systemjtag.get.jtag.TDI := jtag.TDI
    jtag.TDO := debug_io.systemjtag.get.jtag.TDO.data

    // Tie off interupts and chip ID
    system.module.interrupts := DontCare

    val serial_tl = IO(
      new CreditedSourceSyncPhitIO(p(SerialTLKey)(0).phyParams.phitWidth)
    )
    serial_tl <> system.serial_tls(0)
    val uart = IO(chiselTypeOf(system.uart(0)))
    uart <> system.uart(0)

    // No D2D UCIe ports in the dry-run config (ChipletRoutingKey is unset)
  }
}

/** Digital chip configuration for dry run.
  *
  * Pared-down Iris: Rocket only -- no Shuttle tiles, no Saturn vector units and
  * no UCIe chiplet router. Shares everything else with [[IrisConfig]].
  *
  * Simulation flag expands tilelink bus to allow faster binary loading.
  */
class IrisDryRunConfig(sim: Boolean = false)
    extends Config(
      new WithIrisTacitTrace(sim) ++

        // ==================================
        // Set up buses
        // ==================================
        new constellation.soc.WithSbusNoC(
          IrisNoCParams(
            constellation.protocol.DiplomaticNetworkNodeMapping(
              inNodeMapping = ListMap(
                "debug[0]" -> 6, // Front BUS
                "Core 0 DCache" -> 4 // RocketTile
              ),
              outNodeMapping = ListMap(
                "ctrls[0]" -> 6, // PBUS
                "serdesser[2]|" -> 3, // L2   (top)
                "serdesser[3]|" -> 3, // L2   (top)
                "serdesser[1]|" -> 3, // L2   (bottom)
                "serdesser[0]|" -> 3, // L2   (bottom)
                "ram[0]|" -> 1, // SBUS SPAD (?)
                "ram[1]|" -> 1 // Also SBUS SPAD?
              )
            )
          ),
          inlineNoC = true
        ) ++
        new WithIrisBusTweaks ++
        new WithIrisRocketCore ++
        new WithIrisUncore(sim)
    )
