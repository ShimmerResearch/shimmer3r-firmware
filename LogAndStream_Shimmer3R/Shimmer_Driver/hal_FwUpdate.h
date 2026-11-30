/*
 * hal_FwUpdate.h
 *
 * DEV-699: the firmware's side of the boot stage (log-and-stream-common
 * docs/SHIMMER3R_FIRMWARE_UPDATE.md). For now, telling the boot stage the
 * firmware got healthy; the update session joins it later.
 */

#ifndef HAL_FWUPDATE_H
#define HAL_FWUPDATE_H

/* Seconds of main-loop running after which the firmware counts as healthy */
#define FWU_HEALTHY_AFTER_S 10U

/* Call on every pass of the main loop */
void FwUpdate_onMainLoopPass(void);

#endif /* HAL_FWUPDATE_H */
