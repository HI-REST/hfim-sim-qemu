# hfim-sim-qemu

The QEMU simulator package for HFIM: QEMU 9.2 built with plugins for
riscv64, aarch64 and arm, the FIM icount breakpoint plugin (`plugins/`),
gdb-multiarch, the bare-metal cross toolchains the `qemu-bare` SDK target
needs, and a `manifest.yaml` that tells hfim how to use it.

- laptop: `./build.sh` produces `hfim-sim-qemu:<version>`; run campaigns
  with `HFIM_RUNTIME=docker`.
- server: `HFIM_SIM_QEMU=/opt/hfim-sim-qemu ./install.sh` builds into a
  prefix; run with `HFIM_RUNTIME=native`.

Platform packages (PolarFire U54 with HSS/OpenSBI/Zephyr) sit on top of
this simulator and add their boards and firmware.

QEMU is built with the fixes in `patches/` applied (see
`patches/README.md`); today one, the SDHCI SDMA 64-bit destination fix
the PolarFire SoC SD boot needs.

The plugin's commit history starts in HFIM's `fim/plugins` directory.

## 9.2.5

The package still builds upstream QEMU 9.2.4. Use hfim 1.27.0 or later
to select the Docker image's RISC-V or AArch64 objdump for `auto_registers`.
The plugin records where execution stopped and counts PC hits inside
the measurement window.
