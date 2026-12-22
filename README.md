# Shimmer3R Firmware — LogAndStream

Firmware for the **Shimmer3R** wearable sensing platform. The main application (`LogAndStream_Shimmer3R`) implements the **LogAndStream** protocol, enabling simultaneous data logging to a microSD card and wireless streaming over Bluetooth (Classic Bluetooth and BLE).

---

## Hardware

| Item | Detail |
|---|---|
| MCU | STM32U5A5QJI6Q (UFBGA132, ARM Cortex-M33, 160 MHz) |
| Bluetooth | Infineon CYW20820 (Classic Bluetooth & BLE, CYSPP protocol) |
| Storage | microSD via SDMMC |
| USB | USB-C (CDC-ACM virtual COM port) |

### On-board sensors

| Sensor | Type |
|---|---|
| LSM6DSV | IMU — accelerometer + gyroscope |
| LIS2MDL | Magnetometer |
| LIS3MDL | Magnetometer |
| LIS2DW12 | Low-power accelerometer |
| ADXL371 | High-g accelerometer |
| BMP390 (BMP3) or BMP581 (BMP5) | Barometric pressure + temperature. The BMP581 is a drop-in replacement for the BMP390; the firmware reads the chip ID at boot to tell which is fitted |
| ADS7028/38 | 8-channel ADC (expansion connector) |

### Supported expansion boards (daughter cards)

| Board | Sensors / Function |
|---|---|
| SR47 (ExG) | ADS1292 — ECG / biopotential |
| SR48 (GSR+) | Galvanic skin response + PPG connector |
| SR49 (Bridge Amp) | Bridge amplifier for strain gauges |
| SR38 (Proto3 Deluxe) | General-purpose prototyping |

---

## Repository layout

```
shimmer3r-firmware/
├── LogAndStream_Shimmer3R/          # Main LogAndStream firmware project (STM32CubeIDE)
│   ├── Core/                # STM32 HAL-generated peripheral init code
│   ├── Shimmer_Driver/      # Sensor and board support drivers
│   │   ├── LSM6DSV/         # IMU driver + STMicroelectronics PID submodule
│   │   ├── LIS2MDL/         # Magnetometer driver + PID submodule
│   │   ├── LIS3MDL/         # Magnetometer driver + PID submodule
│   │   ├── LIS2DW12/        # Accelerometer driver + PID submodule
│   │   ├── ADXL371/         # High-g accelerometer driver
│   │   ├── BMP3/            # BMP390 pressure sensor driver + BMP3_SensorAPI submodule
│   │   ├── BMP5/            # BMP581 pressure sensor driver + BMP5_SensorAPI submodule
│   │   ├── ADS7028_38/      # Expansion ADC driver
│   │   ├── EXG/             # ADS1292 ExG driver
│   │   ├── CYW20820/        # Bluetooth driver
│   │   ├── CAT24C16/        # EEPROM driver
│   │   ├── GSRTestRig/      # GSR test-rig support
│   │   ├── hal_Board.*      # Board-level GPIO and power macros
│   │   ├── hal_Power.*      # Power management
│   │   ├── hal_Infomem.*    # Info-memory (device config) read/write
│   │   └── version.h        # Auto-generated firmware version header
│   ├── log-and-stream-common/   # Shared LogAndStream protocol code (submodule)
│   ├── Middlewares/         # USB, FATFS, ThreadX/USBX middleware; the audio fingerprint and CMSIS-DSP's FFT
│   └── LogAndStream_Shimmer3R_UBGA132_SMPS.ioc  # STM32CubeMX project file
├── Extras/
│   └── WsOtaUpgrade/        # Wireless (BLE) OTA firmware upgrade tool
└── .github/workflows/
    ├── build-check.yml              # CI: Release build + shared host tests, every PR
    ├── build-release-firmware.yml   # release candidate: build, tag, pre-release, Jira version
    ├── clang-format-check.yml       # CI: code style check
    ├── cubemx-guards.yml            # CI: hand-written code in CubeMX regions survives
    ├── jira-check.yml               # by hand: check the Jira secrets the release uses
    └── promote-release.yml          # release gate: tested candidate -> public release
```

---

## Getting started

### Prerequisites

- [STM32CubeIDE](https://www.st.com/en/development-tools/stm32cubeide.html) (used for building and flashing)
- Git with submodule support

### Clone with submodules

```bash
git clone --recurse-submodules https://github.com/ShimmerResearch/shimmer3r-firmware.git
```

If you already cloned without submodules:

```bash
git submodule update --init --recursive
```

### Build in STM32CubeIDE

1. Open STM32CubeIDE.
2. **File → Open Projects from File System…** and select the `LogAndStream_Shimmer3R` directory.
3. Choose the desired build configuration (**Debug** or **Release**).
4. Click **Build** (hammer icon) or press `Ctrl+B`.

The build writes to `LogAndStream_Shimmer3R/Debug/` or `LogAndStream_Shimmer3R/Release/`. On the DEV-699
branches it also builds the boot stage and writes `LogAndStream_Shimmer3R_combined.hex` (boot stage and
firmware: what a unit is flashed with) and `LogAndStream_Shimmer3R_update.hex` (the firmware alone, for the
update commands only); the plain `LogAndStream_Shimmer3R.hex` is not stamped, and the boot stage will not
start it.

### Flash the device

Use STM32CubeIDE's built-in debug/flash runner, the **STM32CubeProgrammer**, or any ST-LINK-compatible tool:

```bash
STM32_Programmer_CLI -c port=SWD -w LogAndStream_Shimmer3R/Debug/LogAndStream_Shimmer3R_combined.hex -rst
```

Flash the combined image by SWD, ST's DFU or the dock, never `_update.hex`: those routes may erase the chip,
and the update image has nothing at `0x08000000`. See log-and-stream-common
`docs/SHIMMER3_BUILD_AND_PROGRAMMING.md` and `docs/SHIMMER3R_FIRMWARE_UPDATE.md`.

---

## Firmware versioning

The version is stored in `LogAndStream_Shimmer3R/build/version.txt` and reflected in `LogAndStream_Shimmer3R/Shimmer_Driver/version.h`.
The current version follows the `vMAJOR.MINOR.PATCH` scheme (e.g. `v1.00.058`).

A release takes two GitHub Actions workflows, each run by hand, with testing in
between. The procedure is in `log-and-stream-common`'s
`docs/SHIMMER3_RELEASE_AND_VERSIONING.md` §7 and `docs/SHIMMER3_TEST_PROCEDURE.md` §10.

1. **LogAndStream_Shimmer3R Build & Release** (`build-release-firmware.yml`), run
   from a branch:
   - increments the chosen version component and runs the shared library's host
     tests;
   - builds the Release configuration with STM32CubeIDE;
   - commits the version bump, and tags this repository and the
     `log-and-stream-common` submodule;
   - publishes a release **candidate**: a GitHub pre-release with the `.hex` and
     `build-info.json`, which customers are not offered;
   - creates the Jira version, unreleased.

   With `dry_run` it only builds, and uploads the image as a workflow artifact.
2. The candidate is tested. Each test session attaches a `hil-report*.json` to the
   pre-release: `Test/hil/hil_signoff.py` for a manual sign-off, or
   `Test/hil/run_rc.py` on a bench (both in `log-and-stream-common`).
3. **Promote release candidate** (`promote-release.yml`), given the tag, runs the
   release gate over those reports. If every required item is covered on that
   commit and nothing fails, it:
   - makes the `log-and-stream-common` release public;
   - marks the Jira version released;
   - makes this release public, with the gate's summary added to its notes.

   Otherwise nothing changes, and the job summary says why.

---

## Code style

The project uses **clang-format 18.1.8** for consistent C code formatting.  
The style profile is defined in `LogAndStream_Shimmer3R/.clang-format` and `STM32CubeIDE_Format_Profile.xml`.

To format each commit as you make it, run once per clone (see `.githooks/README.md`):

```batch
.githooks\install.bat
```

To format all files locally (Windows):

```batch
Extras\clang-format-all-win64\LogAndStream-Shimmer3R.bat
```

A GitHub Actions workflow formats every push and commits the result back, catching anything
committed without the hook.

---

## Submodules

| Submodule path | Upstream repository |
|---|---|
| `LogAndStream_Shimmer3R/Shimmer_Driver/LSM6DSV/lsm6dsv-pid` | [STMicroelectronics/lsm6dsv-pid](https://github.com/STMicroelectronics/lsm6dsv-pid) |
| `LogAndStream_Shimmer3R/Shimmer_Driver/LIS3MDL/lis3mdl-pid` | [STMicroelectronics/lis3mdl-pid](https://github.com/STMicroelectronics/lis3mdl-pid) |
| `LogAndStream_Shimmer3R/Shimmer_Driver/LIS2MDL/lis2mdl-pid` | [STMicroelectronics/lis2mdl-pid](https://github.com/STMicroelectronics/lis2mdl-pid) |
| `LogAndStream_Shimmer3R/Shimmer_Driver/LIS2DW12/lis2dw12-pid` | [STMicroelectronics/lis2dw12-pid](https://github.com/STMicroelectronics/lis2dw12-pid) |
| `LogAndStream_Shimmer3R/Shimmer_Driver/BMP3/BMP3_SensorAPI` | [ShimmerResearch/BMP3_SensorAPI](https://github.com/ShimmerResearch/BMP3_SensorAPI) |
| `LogAndStream_Shimmer3R/Shimmer_Driver/BMP5/BMP5_SensorAPI` | [boschsensortec/BMP5_SensorAPI](https://github.com/boschsensortec/BMP5_SensorAPI) |
| `LogAndStream_Shimmer3R/log-and-stream-common` | [ShimmerResearch/log-and-stream-common](https://github.com/ShimmerResearch/log-and-stream-common) |

---

## Contributing

1. Fork the repository and create a feature branch.
2. Follow the existing code style (run clang-format before committing).
3. Open a pull request — the CI checks (format + build) run automatically.

---

## License

Copyright © Shimmer Research, Ltd. All rights reserved.  
Redistribution and use are governed by the BSD-style license found in each source file header.

Third-party code keeps its own licence, in its folder. Two need naming wherever the firmware's
notices are listed:
- the audio fingerprint, a port of audfprint (Dan Ellis, Columbia University and Google, MIT):
  `LogAndStream_Shimmer3R/Middlewares/Third_Party/AudioFingerprint/reference/LICENSE`;
- CMSIS-DSP (Arm, Apache-2.0): `LogAndStream_Shimmer3R/Middlewares/Third_Party/CMSIS-DSP/LICENSE`.
