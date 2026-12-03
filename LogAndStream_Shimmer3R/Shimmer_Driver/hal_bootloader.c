/*
 * hal_bootloader.c
 *
 *  Created on: Jun 23, 2025
 *      Author: Ramesh Chhetri
 *      Author: Mark Nolan
 */

#include "hal_bootloader.h"

#include "hal_FwUpdate.h"
#include "stm32u5xx.h"

void JumpToBootloader(void)
{
  /* DEV-699: the firmware no longer jumps to ST's bootloader itself. It asks
   * the boot stage, which enters it from a clean reset, before it starts the
   * watchdog, and only with USB power or docked. */
  FwUpdate_requestStBootloader();
}
