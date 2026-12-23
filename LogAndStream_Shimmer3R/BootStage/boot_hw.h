/*
 * boot_hw.h
 *
 * DEV-699 boot stage: the hardware it touches, at register level (no HAL).
 * Everything here is put back to its reset state before the jump.
 */

#ifndef BOOT_HW_H
#define BOOT_HW_H

#include <stdbool.h>
#include <stdint.h>

#include "FwUpdate/shimmer_fwu_boot.h"
#include "FwUpdate/shimmer_fwu_records.h"

/* Clocks for GPIOA and CRC, access to the RTC backup registers (hand-off
 * block); the three pins as inputs; a 1 ms tick */
void BootHw_init(void);
/* Undoes BootHw_init(): pins, tick, CRC, NVIC back to their reset state; the
 * flash locked and the voltage range back to its reset value */
void BootHw_deinit(void);

void BootHw_delayMs(uint32_t ms);
bool BootHw_isDocked(void);        /* PA1 high */
bool BootHw_isUsbPowered(void);    /* PA9 high */
bool BootHw_isButtonPressed(void); /* PA6 high */
bool BootHw_buttonHeldMs(uint32_t ms);
/* Docked, read before BootHw_init(): turns on GPIOA for the one pin */
bool BootHw_isDockedAtEntry(void);

/* Reloads the watchdog if it runs (a hardware watchdog started at reset by
 * the option bytes); nothing otherwise */
void BootHw_feedWatchdog(void);

/* CRC-32 of an image in flash, with its header's CRC field counted as
 * 0xFFFFFFFF (shimmer_fwu_image.h). Uses the CRC peripheral if its self-test
 * at BootHw_init() matched the software CRC, else the software CRC.
 * Returns false if a flash read error was raised while reading. */
bool BootHw_imageCrc(uint32_t addr, uint32_t length, uint32_t *crc);

/* Flash, for the update records and for the copies into the app slot. Only
 * the app slot and the status pages may be written or erased. Every read is a
 * flagged read: a flash error during it fails it (BootHw_flashReadError). */
extern const fwu_flash_ops_t BootHw_flashOps;
/* The image at addr reads back whole with this length and CRC */
bool BootHw_areaIntact(uint32_t addr, uint32_t length, uint32_t crc);
/* Copies an image from a holding area into the app slot: the source checked
 * first (FWU_COPY_SOURCE_BAD, nothing erased), then the app slot erased,
 * written and checked (FWU_COPY_FAILED on any failure there) */
fwu_copy_result_t BootHw_copyToApp(uint32_t from, uint32_t length, uint32_t expectCrc);

/* The flash read error handlers set BootHw_flashReadError; BootHw_flashReading
 * is set while a flagged read runs, so they take an error then as that read's */
extern volatile bool BootHw_flashReadError;
extern volatile bool BootHw_flashReading;
/* Clears the flash error flags (ECCD, ECCC) and waits for the clear */
void BootHw_clearFlashEcc(void);
/* The double error in ECCR is in the boot stage's own code or constants (bank
 * 1 below the app slot), or in ST's system flash: not one of its reads */
bool BootHw_eccErrorInBootStage(void);

/* Starts the watchdog with a long first timeout (about 65 s) that covers the
 * firmware's start-up; the firmware sets its own 10 s once started. Frozen
 * while a debugger has the core halted. */
void BootHw_startWatchdog(void);
/* The boot stage started the watchdog at this reset (a copy does, before it
 * touches the app slot) */
bool BootHw_watchdogStarted(void);
/* Puts the clocks back as they are at reset (MSIS at 4 MHz, prescalers at 1,
 * no voltage boost): for an entry that was not a reset and cannot be made one
 * (docked, with BOOT0 perhaps still high) */
void BootHw_restoreResetClock(void);

/* Stop mode until USB power, the dock or the button, then a reset. Does not
 * return. */
void BootHw_waitForPowerThenReset(void) __attribute__((noreturn));

#endif /* BOOT_HW_H */
