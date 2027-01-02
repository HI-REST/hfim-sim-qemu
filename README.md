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

## 9.2.6

For multi-hart PC-hit stops, the plugin briefly holds competing harts
near the requested hit. This reduces late stops. Clients that check the
stop witness still reject any detected overshoot. Single-hart execution
is unchanged.

## 9.2.5

The package builds upstream QEMU 9.2.4 and keeps the hfim >=1.1,<2 requirement. We compared RISC-V mmult runs on hfim 1.15.5, 1.20.0, 1.25.0, 1.26.0 and 1.27.0.
For Docker `auto_registers`, 1.15.5 needs a matching host `objdump`. The manifest keeps the single RISC-V `objdump` path for older clients.
From 1.27.0, hfim checks `objdump_by_arch` first for RISC-V or AArch64.
List `target_registers` explicitly when no matching tool is available.
The plugin records where execution stopped and counts PC hits inside
the measurement window.
