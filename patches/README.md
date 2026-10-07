# QEMU patches

Applied, in name order, to the QEMU source before it is built (by the
Dockerfile and by install.sh). Each is against the QEMU version in
manifest.yaml; a patch that no longer applies fails the build.

Each fix has a name, listed under `qemu_patches` in manifest.yaml. A board
that needs one names it under `emulation.requires_qemu_patches` in its
board.yaml, and hfim-core will not run that board on a build without it.
A new patch adds its name there in the same commit.

- `0001-sdhci-sdma-64bit-destination.patch` (`sdhci-v4-sdma`): SDHCI SDMA wrote to the low
  32 bits of the destination only. A driver that programs a 64-bit
  destination (the PolarFire SoC HSS's Cadence-style `mss_mmc` driver, into
  DDR above 4 GiB) had its data land in the wrong place, so the PolarFire
  HSS could not boot from an SD card. Not PolarFire-specific: it is the
  generic SDHCI model. Background and evidence in
  hfim-template-polarfire-zephyr's `qemu-patch/README.md`.
  QEMU master fixed the same thing in commit 48ed74d1ac (due in QEMU
  11.2, in no release yet). Drop this patch, and keep the name in
  `qemu_patches`, once the package builds a QEMU that includes it.
