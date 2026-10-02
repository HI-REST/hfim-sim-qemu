# QEMU patches

Applied, in name order, to the QEMU source before it is built (by the
Dockerfile and by install.sh). Each is against the QEMU version in
manifest.yaml; a patch that no longer applies fails the build.

- `0001-sdhci-sdma-64bit-destination.patch`: SDHCI SDMA wrote to the low
  32 bits of the destination only. A driver that programs a 64-bit
  destination (the PolarFire SoC HSS's Cadence-style `mss_mmc` driver, into
  DDR above 4 GiB) had its data land in the wrong place, so the PolarFire
  HSS could not boot from an SD card. Not PolarFire-specific: it is the
  generic SDHCI model. Background and evidence in
  hfim-template-polarfire-zephyr's `qemu-patch/README.md`.
