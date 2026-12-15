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

#include "FwUpdate/shimmer_fwu_records.h"

/* Clocks for GPIOA and CRC, access to the RTC backup registers (hand-off
 * block); the three pins as inputs; a 1 ms tick */
void BootHw_init(void);
/* Undoes BootHw_init(): pins, tick, CRC, NVIC back to their reset state */
void BootHw_deinit(void);

void BootHw_delayMs(uint32_t ms);
bool BootHw_isDocked(void);        /* PA1 high */
bool BootHw_isUsbPowered(void);    /* PA9 high */
bool BootHw_isButtonPressed(void); /* PA6 high */
bool BootHw_buttonHeldMs(uint32_t ms);
/* PA1 read before BootHw_init(), whatever state a jump left the pin in */
bool BootHw_isDockedAtEntry(void);
/* Clears the flash error-check flags (ECCD and ECCC) and waits for the clear */
void BootHw_clearFlashEcc(void);

/* CRC-32 of an image in flash, with its header's CRC field counted as
 * 0xFFFFFFFF (shimmer_fwu_image.h). Uses the CRC peripheral if its self-test
 * at BootHw_init() matched the software CRC, else the software CRC.
 * Returns false if a flash read error was raised while reading. */
bool BootHw_imageCrc(uint32_t addr, uint32_t length, uint32_t *crc);

/* Flash, for the update records. Only the status pages may be written or
 * erased; reads go anywhere. */
extern const fwu_flash_ops_t BootHw_flashOps;

/* The flash read error handler sets this */
extern volatile bool BootHw_flashReadError;
/* true only while the boot stage reads flash through its own read functions
 * (the records, and every read of a slot's image): the NMI and fault handlers
 * treat an error as that read's only then */
extern volatile bool BootHw_flashReading;

/* Starts the watchdog with a long first timeout (about 65 s) that covers the
 * firmware's start-up; the firmware sets its own 10 s once started. Frozen
 * while a debugger has the core halted. */
void BootHw_startWatchdog(void);

/* Stop mode until USB power, the dock or the button, then a reset. Does not
 * return. */
void BootHw_waitForPowerThenReset(void) __attribute__((noreturn));

#endif /* BOOT_HW_H */
