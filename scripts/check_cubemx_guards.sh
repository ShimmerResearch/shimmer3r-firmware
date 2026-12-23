#!/usr/bin/env bash
#
# Guards hand-written code against CubeMX regeneration.
#
# Regenerating from the .ioc rewrites everything CubeMX owns. This project keeps
# hand-written code inside those regions, so an ordinary Generate Code deletes
# it silently - DEV-1017 records one CRC deactivation that also removed 165
# lines from main.c and changed ten other files with no warning.
#
# Why this is a checker and not a refactor: almost none of the at-risk code can
# be moved into a USER CODE block, because it is not code sitting BESIDE
# generated lines - it IS a generated line, edited in place. rtc.c changes the
# RTCClockSelection assignment CubeMX emits; sdmmc.c replaces the Error_Handler()
# call inside a generated if; app_usbx_device.c changes the buffer declaration
# and an argument to ux_system_initialize(). A USER CODE block cannot protect a
# statement that has to differ from the one the template produces. So instead of
# pretending it can be made safe, this makes the loss loud.
#
# Loss is not always deletion. Regenerating app_usbx_device.h left the 640 KB
# pool define in place and ADDED the stock 128 KB one beside it - a redefinition
# where whichever comes last wins. That is why the pool-size check accepts either
# a single define or an explicit #undef before the override, and fails only on a
# duplicate with nothing neutralising it.
#
# Adding an entry: pick the shortest string unique to the hand-written version,
# not to the generated one, so the check fails when generation wins. Prefer an
# identifier or a define name over exact spacing, which a reformat can move.

set -uo pipefail

cd "$(dirname "$0")/.." || exit 2
B=LogAndStream_Shimmer3R
fail=0

report() { # status, file, what, [detail]
  printf '  %-12s %-38s %s\n' "$1" "$(basename "$2")" "$3"
  [ -n "${4:-}" ] && printf '               %s\n' "$4"
}

require() { # file, fixed string, what it protects
  [ -f "$1" ] || { report "MISSING FILE" "$1" "$3" "$1"; fail=1; return; }
  if grep -qF -- "$2" "$1"; then report ok "$1" "$3"
  else report LOST "$1" "$3" "$1 no longer contains: $2"; fail=1; fi
}

require_re() { # file, extended regex, what it protects
  [ -f "$1" ] || { report "MISSING FILE" "$1" "$3" "$1"; fail=1; return; }
  if grep -qE -- "$2" "$1"; then report ok "$1" "$3"
  else report LOST "$1" "$3" "$1 has no line matching: $2"; fail=1; fi
}

require_pool_override() { # the 640 KB pool must be in effect, however it is expressed
  [ -f "$1" ] || { report "MISSING FILE" "$1" "$2" "$1"; fail=1; return; }
  n=$(grep -cE '^#define UX_DEVICE_APP_MEM_POOL_SIZE[[:space:]]' "$1")
  if grep -qF "#undef UX_DEVICE_APP_MEM_POOL_SIZE" "$1"; then
    report ok "$1" "$2"            # the #undef neutralises any generated define above it
  elif [ "$n" -eq 1 ]; then
    report ok "$1" "$2"            # a lone define, nothing to collide with
  elif [ "$n" -eq 0 ]; then
    report LOST "$1" "$2" "$1 defines no pool size at all"; fail=1
  else
    report DUPLICATED "$1" "$2" "$1 has $n pool-size defines and no #undef - the winner depends on file order"
    fail=1
  fi
}

forbid() { # file, fixed string, why it must not be there
  if grep -qF -- "$2" "$1" 2>/dev/null; then report REAPPEARED "$1" "$3" "$1 contains: $2"; fail=1
  else report ok "$1" "$3"; fi
}

echo "Hand-written code that CubeMX regeneration is known to delete:"
require      "$B/Core/Src/main.c"    "LSE_START_TIMEOUT_MS"          "DEV-866 LSE start + recovery"
require      "$B/Core/Src/main.c"    "BT_serviceModuleRestart();"    "DEV-1164 arms the post-OTA MCU reboot in task context"
require      "$B/Core/Src/main.c"    "BT_serviceDeferredAdvStart();" "DEV-1824 starts BLE and Classic advertising (else no Bluetooth)"
require      "$B/Core/Src/tim.c"     "BT_advStartTick();"            "DEV-1824 counts down to the advertising start (else no Bluetooth)"
require      "$B/Core/Src/rtc.c"     "Boot_rtcIsOnLsiFallback"       "DEV-866 LSI limp-home (else a dead LSE hangs boot)"
require      "$B/Core/Src/rtc.c"     "RTC_shiftToTicks(data->ticks)" "DEV-1161 sub-second time-set (SSR is read-only)"
require      "$B/Core/Src/rtc.c"     "RTC_shiftAlarmsAfterSet((time_t)" "DEV-594 Alarm A re-armed after a clock set (else the battery read stops)"
require      "$B/Core/Src/rtc.c"     "HAL_RTCEx_BKUPRead(&hrtc, RTC_STATUS_REG) == RTC_STATUS_TIME_OK"                                                                      "DEV-1161 time-set marker (else a power loss reads as set)"
require      "$B/Core/Src/rtc.c"     "(now.subseconds & 0x8000U)"    "DEV-1162 no bare SSR read (it locked the shadow regs for 1 s)"
require      "$B/Core/Src/rtc.c"     "RTC_irqHold()"                 "DEV-1162 RTC IRQ held off around task-context RTC writes"
require      "$B/Core/Src/rtc.c"     "case RTC_ALARM_CONTEXT_REBOOT_AFTER_BT_MODULE_RESTART:" "DEV-1164 delayed MCU reboot after a BT module OTA restart"
require      "$B/Core/Src/i2c.c"     "i2cStaleCompletions++"         "DEV-1229 a late I2C completion is dropped, not taken as a step"
require      "$B/Core/Src/i2c.c"     "i2cSequenceErrors++"           "DEV-1229 no ISR-context trap past the end of the sensor list"
require      "$B/Core/Src/spi.c"     "SpiSens_holdLastSample(SPI2_LIS2DW12_ACCEL);" "DEV-1561 WR accel held on a no-DRDY tick (else zero/stale slots)"
require      "$B/Core/Src/spi.c"     "SpiSens_holdLastSample(spiSensingInfo->sensorList" "DEV-1561 a SPI read that failed to start holds its last sample"
require      "$B/Core/Inc/rtc.h"     "RTC_ALARM_CONTEXT_REBOOT_AFTER_BT_MODULE_RESTART,"     "DEV-1164 alarm context for the delayed reboot"
require      "$B/Core/Src/rtc.c"     "(data->subseconds & 0x7FFFU)"  "DEV-1162 ticks from SS[14:0] (SS[15] after a shift is not sub-seconds)"
require      "$B/Core/Src/rtc.c"     "RTC_SHIFTADD1S_RESET, (uint32_t) (32768 - delta)" \
                                                                     "DEV-1162 advance-only shift (ADD1S left clocks 1 s fast)"
require      "$B/Core/Src/main.c"    "Watchdog_captureResetCause();" "DEV-699 reset cause read before anything changes it"
require      "$B/Core/Src/main.c"    "Watchdog_start();"             "DEV-699 watchdog started after start-up"
require      "$B/Core/Src/main.c"    "    petWatchdog();"             "DEV-699 every main-loop pass feeds the watchdog"
require      "$B/Core/Src/iwdg.c"    "IWDG_PRESCALER_128"            "DEV-699 10 s watchdog timeout"
require      "$B/Core/Src/iwdg.c"    "IWDG->KR = IWDG_KEY_RELOAD;"   "DEV-699 Init feeds the boot stage's watchdog"
require      "$B/Core/Src/tim.c"     "Watchdog_onLedBlinkTick();"    "DEV-699 1 s main-loop wake; the blink ISR does not feed"
forbid       "$B/Core/Src/tim.c"     "petWatchdog();"                "DEV-699 an ISR feed cannot catch a main-loop hang"
require      "$B/FATFS/Target/sd_diskio.c" "petWatchdog(); /* DEV-699 */" "DEV-699 SD waits (30 s) feed the watchdog"
require      "$B/Core/Src/system_stm32u5xx.c" "0x00008000UL" "DEV-699 vector table behind the boot stage"
require      "$B/Core/Src/main.c"    "FwUpdate_onMainLoopPass();"   "DEV-699 tells the boot stage the firmware got healthy"
require      "$B/Core/Src/main.c"    "section(\".image_header\")"  "DEV-699 image header the boot stage checks"
require      "$B/Core/Src/stm32u5xx_it.c" "FwUpdate_handleFlashEccNmi()" "DEV-699 a torn flash write does not hang the firmware"
require      "$B/Core/Src/main.c"    "FwUpdate_init();"             "DEV-699 update session started before commands arrive"
require      "$B/Core/Src/main.c"    "FwUpdate_installFaultHandlers();" "DEV-699 a bus error in a flagged flash read is a failed read"
require      "$B/Core/Src/main.c"    "FwUpdate_saveHandoff(handoffSaved);" "DEV-699 the boot stage hand-off survives the LSE recovery's backup-domain reset"
require      "$B/Core/Src/rtc.c"     "FwUpdate_saveHandoff(handoffSaved);" "DEV-699 the boot stage hand-off survives the RTC clock change"
require      "$B/Core/Src/main.c"    "ShimBrd_isDaughterCardIdSet()" "DEV-699 nBOOT0 left alone on an unknown board (no counted option-byte resets)"
require      "$B/Core/Src/iwdg.c"    "WATCHDOG_LONG_OP_MAX_S"       "DEV-699 a hung long operation still ends in a watchdog reset"
require      "$B/Core/Src/main.c"    "btRebootsSaved = TAMP->BKP18R" "DEV-699 the BT reboot count survives the LSE recovery's backup-domain reset"
require      "$B/Core/Src/rtc.c"     "TAMP->BKP18R = btRebootsSaved" "DEV-699 the BT reboot count survives an RTC clock change"
require      "$B/USBX/App/ux_device_msc.c" "FwUpdate_noteHostCardAccess()" "DEV-699 the firmware's own restarts wait while a host uses the drive"
require      "$B/Core/Src/sdmmc.c"   "Watchdog_longOperationBegin();" "DEV-699 the card's second power-up (first file access) is bracketed for the watchdog"
require      "$B/USBX/App/ux_device_cdc_acm.c" "CDC_TX_WAIT_MS"   "DEV-699 a CDC send that the host never reads cannot hold the main loop past the watchdog"
require      "$B/Core/Src/sdmmc.c"   "hsd1.Instance = NULL"          "hot-swap tolerance, no Error_Handler() on SD init"
require      "$B/Core/Src/sdmmc.c"   "hsd1.Init.ClockDiv = 1;"       "DEV-1390 24 MHz while the card is in Default Speed (25 MHz max)"
require      "$B/Core/Src/sdmmc.c"   "(void) SD_enterHighSpeed();"   "DEV-1390 48 MHz only after the card switches to High Speed"
require      "$B/Core/Src/sdmmc.c"   "SDMMC_CLOCK_POWER_SAVE_ENABLE" "DEV-1404 SDMMC1_CK stops while the bus is idle (about 10 mA)"
require      "$B/FATFS/Target/sd_diskio.c" "hsd1.Instance == NULL"   "DEV-1390 FatFs fails fast on a card that did not initialise"
require_re   "$B/FATFS/Target/sd_diskio.c" "^#define SD_TIMEOUT[[:space:]]+\(5U" "DEV-1746 5 s SD wait (the generated 30 s held the task loop for minutes)"
require      "$B/FATFS/Target/sd_diskio.c" "SD_latchTimeout();"      "DEV-1746 a wait that runs out fails every later access fast"
require      "$B/Core/Src/sdmmc.c"   "SD_clearTimeoutLatch();"       "DEV-1746 each bring-up clears the SD timeout latch"
require      "$B/Core/Src/usb_otg.c" "Init.speed = USB_getPcdSpeed"  "PCD speed selection"
require      "$B/USBX/App/app_usbx_device.c" "ALIGN_32BYTES"         "32-byte D-cache line alignment of the USBX pool"
require      "$B/USBX/App/app_usbx_device.c" "UX_DEVICE_APP_MEM_POOL_SIZE, UX_NULL" \
                                                                     "correct pool size passed to ux_system_initialize()"
require_pool_override "$B/USBX/App/app_usbx_device.h" \
                                                                     "640 KB pool override survives regeneration"
require      "$B/USBX/App/app_usbx_device.h" "640U"                  "640 KB pool (else UX_MEMORY_INSUFFICIENT at 64 KB MSC)"
require      "$B/USBX/App/ux_device_descriptors.c" "ShimEeprom_getBrandUsbManufacturer" \
                                                                     "EEPROM brand string in the USB descriptor"
require      "$B/USBX/App/ux_device_descriptors.h" "USBD_CDCACM_EPINCMD_FS_BINTERVAL 0x10U" \
                                                                     "CDC int-IN bInterval FS (Mac xHCI MSC-drop fix)"
require      "$B/USBX/App/ux_device_descriptors.h" "USBD_CDCACM_EPINCMD_HS_BINTERVAL 0x09U" \
                                                                     "CDC int-IN bInterval HS (Mac xHCI MSC-drop fix)"
require      "$B/Core/Src/mdf.c"     "AdfFilterConfig0.Gain = -8"    "DEV-1154 mic gain headroom (+6 saturates at D=64)"
require      "$B/Core/Src/rtc.c"     "dr = READ_REG(RTC->DR)"        "DEV-338 register-level RTC_get64 (every sample stamp)"
require      "$B/Core/Src/stm32u5xx_it.c" "DEV-1464: sample timer first." \
                                                                     "DEV-1464 RTC_IRQHandler stamps the sample before running the alarms"
require      "$B/Core/Src/tim.c"     "platform_ledTickShift"         "DEV-338 LED blink phase-lock hooks"
require      "$B/Core/Src/tim.c"     "HAL_NVIC_SetPriority(TIM6_IRQn, 10, 0)" \
                                                                     "DEV-338 blink timer below the sample interrupt"
require      "$B/Core/Src/gpdma.c"   "HAL_NVIC_SetPriority(GPDMA1_Channel11_IRQn, 2, 0)" \
                                                                     "DEV-99 mic capture DMA below the sample interrupt"
require      "$B/Core/Src/mdf.c"     "HAL_NVIC_SetPriority(ADF1_IRQn, 7, 0)" \
                                                                     "DEV-99 mic error interrupt below the sample interrupt"
require      "$B/Core/Src/gpdma.c"   "micQueueBuilt"                 "DEV-99 mic DMA queue built once (else every mic test re-inserts its node)"
require      "$B/Core/Src/main.c"    "AudioRecorder_drainIfUrgent();" "DEV-99 audio ring escape hatch ahead of the task list"
require      "$B/Core/Src/main.c"    "AudioRecorder_init();"         "DEV-99 fingerprint tables built at boot, not mid-log"
require      "$B/FATFS/Target/ffconf.h" "#define _FS_LOCK    8"        "DEV-99 data, event and audio files open together"
require      "$B/Core/Src/main.c"    "PWR_SLEEPENTRY_WFI"            "DEV-1222 masked idle sleep (else the weak hook spins, never sleeps)"
require_re   "$B/USBX/App/ux_user.h" '^#define UX_SLAVE_REQUEST_DATA_MAX_LENGTH[[:space:]]' \
                                                                     "active 64 KB MSC transfer define (stock is commented out)"
require      "$B/Core/Src/main.c"    "if (!USBX_IsDeviceConfigured())" \
                                                                     "DEV-192 no idle sleep while a host has USB configured (else MSC ~6 MB/s)"
require      "$B/USBX/App/app_usbx_device.c" "bool USBX_IsDeviceConfigured(void)" \
                                                                     "DEV-192 configured-by-host check behind the idle sleep"

echo
echo "Code that must NOT come back:"
forbid       "$B/Core/Src/main.c"    "MX_USBX_Device_Init"           "duplicate init - usb_otg.c already calls it"
forbid       "$B/Core/Src/rtc.c"     "hrtc.Instance->SSR & 0x8000U"  "DEV-1162 bare SSR read locks the shadow regs (1 s RTC HAL lock)"
forbid       "$B/Core/Src/rtc.c"     "RTC_SHIFTADD1S_SET"            "DEV-1162 ADD1S shift leaves the clock 1 s fast with PREDIV_S = 0x7FFF"
forbid       "$B/Core/Src/rtc.c"     "mktime(&"                      "DEV-1464 libc time conversion in the alarm path (late sample stamps)"
forbid       "$B/Core/Src/rtc.c"     "gmtime_r(&"                    "DEV-1464 libc time conversion in the alarm path (late sample stamps)"
forbid       "$B/Core/Src/rtc.c"     "Small barrier to allow hardware to settle" \
                                                                     "DEV-1464 1000-NOP loop in the alarm path (7 ticks of sample latency)"

echo
if [ "$fail" -ne 0 ]; then
  cat <<'MSG'
FAILED. This almost always means someone regenerated from CubeMX and committed
the result without reading the diff. The lost code is in git - restore it from
the parent commit. See the CubeMX section of AGENTS.md, and DEV-1017.
MSG
  exit 1
fi
echo "All guards intact."
