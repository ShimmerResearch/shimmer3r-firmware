# Boot stage (DEV-699)

The Shimmer3R boot stage: the first 32 KB of flash, run first at every reset,
never updated in the field. It checks the firmware in slot A (`0x08008000`) and
slot B (`0x08200000`), starts the confirmed one, puts a new one on trial or
falls back to the previous one, and otherwise starts ST's system bootloader or
a low-power wait that USB power, the dock or the button ends. It writes the update records and nothing else:
it never erases or copies a firmware image.

| File | What it does |
|---|---|
| `boot_main.c` | Vector table, start-up, the NMI and fault handlers, the hand-off block, the jump. The loop itself is `ShimFwu_bootRun()` in common, where the host tests run it |
| `boot_hw.c`, `boot_hw.h` | Pins, tick, CRC peripheral, flash (status pages only), watchdog, the low-power wait, at register level |
| `bootstage.ld` | Linker script: 32 KB of flash at `0x08000000`, 32 KB of SRAM1 |

The rules it follows are in log-and-stream-common: `FwUpdate/` (the records and
`ShimFwu_decide()`) and `docs/SHIMMER3R_FIRMWARE_UPDATE.md`.

## Building

There is no separate project. `../makefile.targets` is a section of the
firmware project's own build, so building `LogAndStream_Shimmer3R` in the IDE,
headless or in CI also builds:

- this folder, into `BootStage/` under the configuration's output folder
  (`Debug/` or `Release/`). The firmware build never compiles this folder
  itself: it is not one of the project's source folders.
- the slot B build, into `SlotB/`: the firmware's objects linked again with
  `../STM32U5A5VJTXQ_FLASH_SLOT_B.ld`. CubeIDE's own link is the slot A build.
  The firmware takes its vector table address and its header's link address
  from the link, so one set of objects serves both slots.

The same build then writes `LogAndStream_Shimmer3R_combined.hex`: this boot
stage and both builds, each with its header stamped. It is the one release
file. It needs Python 3 (`../../scripts/fwu_make_images.py`).

## Flashing

Flash `LogAndStream_Shimmer3R_combined.hex` with ST's tools, the dock or the
factory programmer. After a flash of a new combined image the boot stage
adopts slot A and keeps slot B as the fallback.

To debug, use the launch for the slot: `Debug slot A`, `Debug slot B`,
`Release slot A` or `Release slot B`. Each flashes `_debug_slotA.hex` or
`_debug_slotB.hex`, the boot stage and that slot's build with 16 bytes of
zeros over the other slot's vector table, and loads that slot's symbols. The
boot stage then starts the slot being debugged. The one exception: a build
whose identical bytes failed their trial (or were refused) in that slot stays
rejected, and the unit goes to ST's bootloader instead; change the build, or
erase the chip, to start it (log-and-stream-common
`docs/SHIMMER3R_FIRMWARE_UPDATE.md` section 4.3).

The plain `LogAndStream_Shimmer3R.hex` is not stamped, and the boot stage will
not start it.

## Status

Built, not yet run on hardware.
