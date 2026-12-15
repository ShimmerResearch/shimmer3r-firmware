/*
 * hal_FwUpdate.h
 *
 * DEV-699: the firmware's side of the boot stage and of an update
 * (log-and-stream-common docs/SHIMMER3R_FIRMWARE_UPDATE.md). It gives the
 * shared update session (FwUpdate/shimmer_fwu_session.c) its flash, battery
 * and reset, and tells the boot stage when the firmware has proved healthy.
 */

#ifndef HAL_FWUPDATE_H
#define HAL_FWUPDATE_H

#include <stdbool.h>
#include <stdint.h>

#include "FwUpdate/shimmer_fwu_handoff.h"
#include "FwUpdate/shimmer_fwu_layout.h"

/* Seconds of main-loop running after which the firmware counts as healthy */
#define FWU_HEALTHY_AFTER_S 10U

/* The slot this build runs in (FWU_SLOT_A or FWU_SLOT_B), from the address
 * it was linked for */
fwu_slot_t FwUpdate_runningSlot(void);

/* First thing in start-up: points the HardFault and BusFault vectors at a
 * handler that turns a bus error in a flagged flash read into a failed read
 * (a RAM copy of the vector table). */
void FwUpdate_installFaultHandlers(void);

/* Once, early in start-up, before any command can arrive */
void FwUpdate_init(void);

/* A flash read that a torn word cannot turn into a fault or a hang: false if
 * the flash error check failed on it. For the update's own reads and infomem. */
bool FwUpdate_readFlash(uint32_t addr, void *dst, uint32_t len);

/* Call on every pass of the main loop */
void FwUpdate_onMainLoopPass(void);

/* Ask the boot stage for ST's system bootloader and reset (command 0x09, the
 * button hold). Only with USB power or docked, as the boot stage enters it only
 * then: on battery the request is ignored, and the firmware carries on. */
void FwUpdate_requestStBootloader(void);

/* The hand-off block shared with the boot stage, in the RTC backup registers,
 * with access to them turned on. Safe to call before the HAL is up. */
volatile fwu_handoff_t *FwUpdate_handoff(void);

/* Around a backup-domain reset (the LSE recovery, and the RTC clock change that
 * forces one, DEV-866): the hand-off block is saved first and put back after,
 * so the boot stage's start count and requests survive it */
#define FWU_HANDOFF_WORDS 8U
void FwUpdate_saveHandoff(uint32_t saved[FWU_HANDOFF_WORDS]);
void FwUpdate_restoreHandoff(const uint32_t saved[FWU_HANDOFF_WORDS]);

/* The NMI handler calls this; true if it was a flash read error, now noted */
bool FwUpdate_handleFlashEccNmi(void);

#endif /* HAL_FWUPDATE_H */
