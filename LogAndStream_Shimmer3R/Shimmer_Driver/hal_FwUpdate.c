/*
 * hal_FwUpdate.c
 *
 * See hal_FwUpdate.h.
 */

#include "hal_FwUpdate.h"

#include <stdbool.h>
#include <stdint.h>

#include "FwUpdate/shimmer_fwu_handoff.h"
#include "iwdg.h"

void FwUpdate_onMainLoopPass(void)
{
  static bool started = false;
  static bool healthy = false;
  static uint32_t firstPassS = 0U;

  if (healthy)
  {
    return;
  }
  if (!started)
  {
    started = true;
    firstPassS = Watchdog_secondsSinceStart();
    return;
  }
  if (Watchdog_secondsSinceStart() - firstPassS < FWU_HEALTHY_AFTER_S)
  {
    return;
  }

  healthy = true;
  /* The boot stage counts starts in a row that never got this far; reaching
   * here clears it. A trial image will also be confirmed here. */
  volatile fwu_handoff_t *h = FWU_HANDOFF;
  if (ShimFwu_handoffValid(h))
  {
    h->failedStarts = 0U;
    ShimFwu_handoffSeal(h);
  }
}
