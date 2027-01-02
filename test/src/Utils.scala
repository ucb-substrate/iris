package edu.berkeley.cs.iris

import os.Path
import circt.stage.ChiselStage
import java.nio.file.Paths
import testchipip.dram.SimDRAM
import org.chipsalliance.cde.config.Parameters

object Utils {
  val root = Path(
    Paths.get(sys.env("MILL_TEST_RESOURCE_DIR")).toAbsolutePath
  ) / os.up / os.up
  val buildRoot = root / "build"

  def writeSourceFilesList(path: Path, sourceFiles: Seq[Path]) = {
    os.makeDir.all(path / os.up)
    os.write.over(path, sourceFiles.map(_.toString).mkString("\n"))
  }

  def writeVerilatorSimScript(
      path: Path,
      topModule: String,
      sourceFilesList: Path,
      incDirs: Seq[Path] = Seq.empty,
      optLevel: Option[String] = None
  ) = {
    os.makeDir.all(path / os.up)
    os.write.over(
      path,
      s"""#!/bin/bash
set -ex -o pipefail
verilator \\
  --cc \\
  --exe \\
  --build \\
  --main \\
  -o ../simulation \\
  --top-module ${topModule} \\
  --Mdir verilated-sources \\
  --assert \\
  --timing \\
  --max-num-width 1048576 \\${optLevel match {
          case Some(v) => s"\n  $v \\"
          case None    => ""
        }}${incDirs.map(dir => s"\n  +incdir+$dir \\").mkString("")}
  --vpi \\
  +define+layer$$Verification$$Assert$$Temporal \\
  +define+layer$$Verification$$Assume$$Temporal \\
  +define+layer$$Verification$$Cover$$Temporal \\
  +define+VERILATOR \\
  -Wno-fatal \\
  -CFLAGS "$$CXXFLAGS -O3 -std=c++17 -DVERILATOR -I$$RISCV/include" \\
  -LDFLAGS "$$LDFLAGS -L$$RISCV/lib -Wl,-rpath,$$RISCV/lib -lriscv -lfesvr" \\
  -F ${sourceFilesList.toString}
script -e -f -c "./simulation </dev/null 2> >(spike-dasm > simulation.out)" simulation.log
"""
    )
    path.toIO.setExecutable(true)
  }

  def writeVcsSimScript(
      path: Path,
      topModule: String,
      sourceFilesList: Path,
      incDirs: Seq[Path] = Seq.empty,
      loadmem: Option[Path] = None,
      debug: Boolean = false,
      xprop: Boolean = false,
      defines: Seq[String] = Seq.empty
  ) = {
    val dramsim_ini = root / "testchipip" / "src" / "main" / "resources" / "dramsim2_ini"
    val debugCompileFlags = if (debug) " +define+DEBUG -debug_access+all -kdb -lca" else ""
    // X-propagation: `if`/`case` on an X condition merges both branches
    // (T-merge) instead of taking the else/default branch.
    // An assertion on a clock with an edge at time 0 sees its reset before the
    // harness sets it, so under X-propagation assertions neither print nor stop
    // at time 0, only. The defines go in a file compiled first: VCS's wrapper
    // script re-evaluates its arguments, which breaks a `$` or a parenthesis.
    val xpropDefines = path / os.up / "xprop_defines.sv"
    if (xprop) {
      os.makeDir.all(path / os.up)
      os.write.over(
        xpropDefines,
        "`define STOP_COND ($time > 0)\n`define ASSERT_VERBOSE_COND ($time > 0)\n"
      )
    }
    val xpropCompileFlags = if (xprop) " -xprop=tmerge" else ""
    val xpropSources = if (xprop) s"$xpropDefines " else ""
    val debugRuntimeFlag = if (debug) " +fsdbfile=waveform.fsdb" else ""
    os.makeDir.all(path / os.up)
    os.write.over(
      path,
      s"""#!/bin/bash
set -ex -o pipefail
vcs \\
  -full64 -j16 -fgp \\
  -CFLAGS "$$CXXFLAGS -O3 -std=c++17 -I$$RISCV/include -I${root.toString}/DRAMSim2" \\
  -LDFLAGS "$$LDFLAGS -L$$RISCV/lib -Wl,-rpath,$$RISCV/lib" \\
  -lriscv -lfesvr -ldramsim \\
  -notice -line +lint=all,noVCDE,noONGS,noUI -error=PCWM-L -error=noZMMCM \\
  -timescale=1ns/10ps -quiet -q +rad +vcs+lic+wait +vc+list \\
  $xpropSources-f ${sourceFilesList.toString} -sverilog +systemverilogext+.sv+.svi+.svh+.svt -assert svaext +libext+.sv +v2k +verilog2001ext+.v95+.vt+.vp +libext+.v \\
  -debug_pp \\
  -top $topModule \\${incDirs.map(dir => s"\n  +incdir+$dir \\").mkString("")}
  +define+layer$$Verification$$Assert$$Temporal \\
  +define+layer$$Verification$$Assume$$Temporal \\
  +define+layer$$Verification$$Cover$$Temporal \\
  +define+VCS +define+FSDB +define+RANDOMIZE_MEM_INIT +define+RANDOMIZE_REG_INIT +define+RANDOMIZE_GARBAGE_ASSIGN +define+RANDOMIZE_INVALID_ASSIGN${defines.map(d => s" +define+$d").mkString}$debugCompileFlags$xpropCompileFlags \\
  -o simulation -Mdir=vcs-sources
script -e -f -c "./simulation +permissive +vcs+thread+16 +dramsim +dramsim_ini_dir=${dramsim_ini.toString}${loadmem.map(p => s" +loadmem=${p.toString}").getOrElse("")}$debugRuntimeFlag +permissive-off placeholder-binary </dev/null 2> >(spike-dasm > simulation.out)" simulation.log
"""
    )
    path.toIO.setExecutable(true)
  }

  /** Finds source files within a given source directory with the given file
    * extensions.
    */
  def getSourceFiles(
      sourceDir: Path,
      fileExtensions: Seq[String] = Seq(".v", ".sv", ".cc", ".vams")
  ): Seq[Path] = {
    os
      .walk(sourceDir)
      .filter(os.isFile)
      .filter(path => fileExtensions.exists(ext => path.last.endsWith(ext)))
  }

  /** @param timeoutUs
    *   simulated time after which the test fails. The default, 1 s, would take
    *   weeks to reach. Tests that wait on a UCIe link set two to three times
    *   what they take, so a dead link fails instead of hanging.
    * @param bumpClocks
    *   when the board drives each UCIe link's clock bumps, by (chip, link)
    *   ([[TestHarness]]).
    * @param chipResetReleaseUs
    *   per chip, how long after the host the chip leaves reset ([[TestHarness]]).
    * @param joinPorts
    *   connects the two UCIe ports of a single chip to each other
    *   ([[TestHarness]]).
    */
  def simulateTopWithBinaries(
      workDir: Path,
      nChips: Int,
      binaryPaths: Seq[Path],
      plusArgs: Seq[Seq[String]] = Seq.empty,
      fast: Boolean = false,
      debug: Boolean = false,
      serialTLFreqMHz: Option[Double] = None,
      memTrafficMonitor: Boolean = false,
      clockTapMonitor: Boolean = false,
      xprop: Boolean = false,
      // Extra simulation-only sources, file name -> contents.
      extraSources: Map[String, String] = Map.empty,
      digitalFreqMHz: Int = 500,
      ucieBypassFreqMHz: Double = 8000,
      timeoutUs: Long = 1000000,
      // Each chip's config, for chips built differently. Empty: all from `p`.
      chipParams: Seq[Parameters] = Seq.empty,
      ltsmMonitor: Boolean = false,
      defines: Seq[String] = Seq.empty,
      bumpClocks: (Int, Int) => UcieBumpClocks = (_, _) => UcieBumpClocks(),
      chipResetReleaseUs: Seq[Double] = Seq.empty,
      joinPorts: Boolean = false
  )(implicit p: Parameters): Path = {
    binaryPaths.zipWithIndex.foreach { case (path, i) =>
      assert(
        os.exists(path),
        s"The provided chip $i binary ($path) does not exist. You may have to run `make` in the `software/` directory to make the binary first"
      )
    }

    os.makeDir.all(workDir)

    val sourceDir = workDir / "src"
    val simDir = workDir / "sim"
    val artifactsDir = workDir / "artifacts"
    os.remove.all(sourceDir)
    os.makeDir.all(simDir)
    os.makeDir.all(artifactsDir)

    ChiselStage.emitSystemVerilogFile(
      new SimTop(
        nChips,
        binaryPaths,
        plusArgs,
        fast,
        serialTLFreqMHz,
        memTrafficMonitor,
        clockTapMonitor,
        digitalFreqMHz,
        ucieBypassFreqMHz,
        timeoutUs,
        chipParams,
        ltsmMonitor,
        bumpClocks,
        chipResetReleaseUs,
        joinPorts
      ),
      args = Array(
        "--target-dir",
        sourceDir.toString
      )
    )
    freechips.rocketchip.util.ElaborationArtefacts.files.foreach { case (extension, contents) =>
      os.write.over(artifactsDir / s"Iris.${extension}", contents ())
    }
    extraSources.foreach { case (name, contents) =>
      os.write.over(sourceDir / name, contents)
    }
    val sourceFiles = getSourceFiles(sourceDir)

    val sourceFilesList = simDir / "sourceFiles.F"
    val simScript = simDir / "simulate.sh"

    writeSourceFilesList(sourceFilesList, sourceFiles)

    writeVcsSimScript(
      simScript,
      "SimTop",
      sourceFilesList,
      incDirs = os.walk(sourceDir).filter(os.isDir) ++ Seq(sourceDir),
      loadmem = if (fast) Some(binaryPaths(0)) else None,
      debug = debug,
      xprop = xprop,
      defines = defines
    )

    os.proc(
      "/bin/bash",
      simScript
    ).call(stdout = os.Inherit, stderr = os.Inherit, cwd = simDir)

    // The simulator's exit status does not show a pass: VCS exits 0 after a
    // `$fatal`, from SimTop's timeout or a failed assertion. SimTop prints its
    // success line only when the chips report success, so check the log.
    val simLog = os.read(simDir / "simulation.log")
    val failure =
      Seq("Assertion failed", "Fatal:", "Test timed out!").find(simLog.contains)
    assert(
      failure.isEmpty && simLog.contains("Test completed successfully."),
      failure.fold("simulation ended without reporting success")(f =>
        s"simulation log reports \"$f\""
      ) + s"; see ${simDir / "simulation.log"}"
    )
    simDir / "simulation.log"
  }

  /** Asserts that a passing simulation's log contains each of `lines`, e.g. a
    * program's own pass message, so a test cannot pass by a path that skips it.
    */
  def assertLogContains(simLog: Path, lines: String*): Unit = {
    val log = os.read(simLog)
    lines.foreach { l =>
      assert(log.contains(l), s"simulation log does not contain \"$l\"; see $simLog")
    }
  }

  /** The transition counts `DebugBumpMonitor` reported for one link, by bump
    * name.
    */
  def debugBumpCounts(simLog: Path, link: String): Map[String, BigInt] = {
    // `os.read`, like the log check above, and not `os.read.lines`: the
    // console can put a stray non-UTF-8 byte in the log, which `os.read`
    // replaces and `os.read.lines` throws on.
    val line = os.read(simLog).linesIterator
      .find(_.startsWith(s"Debug bumps $link:"))
      .getOrElse(throw new AssertionError(s"no debug bump report for $link; see $simLog"))
    "(\\w+) (\\d+)".r
      .findAllMatchIn(line.stripPrefix(s"Debug bumps $link:"))
      .map(m => m.group(1) -> BigInt(m.group(2)))
      .toMap
  }
}
