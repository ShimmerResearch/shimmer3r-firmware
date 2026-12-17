# Boot stage (DEV-699)

The Shimmer3R boot stage: the first 32 KB of flash, run first at every reset,
never updated in the field. It checks the firmware in the app slot
(`0x08008000`), installs or rolls back an update, and starts the firmware,
ST's system bootloader, or a low-power wait for USB power.

| File | What it does |
|---|---|
| `boot_main.c` | Vector table, start-up, the decision loop, the jump |
| `boot_hw.c`, `boot_hw.h` | Pins, tick, CRC peripheral, flash, watchdog, the low-power wait, at register level |
| `bootstage.ld` | Linker script: 32 KB of flash at `0x08000000`, 32 KB of SRAM1 |

The rules it follows are in log-and-stream-common: `FwUpdate/` (the records and
`ShimFwu_decide()`) and `docs/SHIMMER3R_FIRMWARE_UPDATE.md`.

## Building

There is no separate project. `../makefile.targets` is a section of the
firmware project's own build, so building `LogAndStream_Shimmer3R` in the IDE,
headless or in CI also builds this folder into `BootStage/` under the
configuration's output folder (`Debug/` or `Release/`). The firmware build never
compiles this folder itself: it is not one of the project's source folders.

The same build then writes `LogAndStream_Shimmer3R_combined.hex` (this boot
stage and the stamped firmware) and `LogAndStream_Shimmer3R_update.hex` (the
stamped firmware alone), with `../../scripts/fwu_make_images.py`. That needs
Python 3.

## Flashing

Flash `LogAndStream_Shimmer3R_combined.hex`. The Debug and Release launch
configurations do: they download the combined image and load the symbols from
the firmware's `.elf`. The plain `LogAndStream_Shimmer3R.hex` is not stamped,
and the boot stage will not start it.

Flashing does not touch the update records in bank 2. A build the records show
as a failed trial is not started even when it is flashed again: the boot stage
restores the previous firmware over it. To run that build again, change it, or
erase the status pages (`0x083F4000`-`0x083F7FFF`) as well.

## Status

Built, not yet run on hardware.
