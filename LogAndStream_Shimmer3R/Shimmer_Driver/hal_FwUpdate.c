/*
 * hal_FwUpdate.c
 *
 * See hal_FwUpdate.h. Not run on hardware yet.
 */

#include "hal_FwUpdate.h"

#include <stddef.h>
#include <stdint.h>
#include <string.h>

#include "FwUpdate/shimmer_fwu_handoff.h"
#include "FwUpdate/shimmer_fwu_layout.h"
#include "FwUpdate/shimmer_fwu_session.h"
#include "iwdg.h"
#include "log_and_stream_externs.h"
#include "log_and_stream_includes.h"
#include "stm32u5xx_hal.h"

#define FLASH_BANK2_ADDR 0x08200000UL

_Static_assert(FWU_HANDOFF_ADDR == TAMP_BASE + offsetof(TAMP_TypeDef, BKP24R),
    "hand-off block must start at TAMP_BKP24R");
_Static_assert(FWU_HANDOFF_ADDR + sizeof(fwu_handoff_t)
        == TAMP_BASE + offsetof(TAMP_TypeDef, BKP31R) + 4U,
    "hand-off block must end at TAMP_BKP31R");

static volatile bool flashReadError;
static volatile bool flashReading; /* set around the update's own reads */
static bool icacheStale;

/* ---- flash, for the shared session --------------------------------------- */

extern uint32_t g_pfnVectors[]; /* at the start of the slot this build runs in */

/* The firmware writes only the slot it is not running from, and the status
 * pages. Its own slot, the boot stage and infomem are never reachable from
 * here.
 * - Running from slot A (bank 1), everything it writes is in bank 2, so the
 *   code carries on while the flash is busy (read-while-write).
 * - Running from slot B (bank 2), slot A is in the other bank, but the status
 *   pages share bank 2 with the code: each 16-byte record write stalls the
 *   core for the length of the write. Interrupts stay on either way. */
static bool writable(uint32_t addr, uint32_t len)
{
  uint32_t end = addr + len;
  fwu_slot_t other = ShimFwu_otherSlot(FwUpdate_runningSlot());
  uint32_t base = ShimFwu_slotAddr(other);
  uint32_t size = (other == FWU_SLOT_B) ? FWU_SLOT_B_SIZE : FWU_SLOT_A_SIZE;

  if (FwUpdate_runningSlot() == FWU_SLOT_NONE)
  {
    return false;
  }
  return (addr >= base && end <= base + size)
      || (addr >= FWU_STATUS_PAGE1_ADDR && end <= FWU_STATUS_PAGE2_ADDR + FWU_FLASH_PAGE_SIZE);
}

static bool flashRead(uint32_t addr, void *dst, uint32_t len)
{
  if (icacheStale)
  {
    /* the instruction cache also serves data reads of flash: drop lines
     * filled before the last erase or write, so the CRC check reads what is
     * really in bank 2. Kept by decision (30 November 2026) rather than
     * looked up in RM0456: it costs one invalidate per read after a write. */
    (void) HAL_ICACHE_Invalidate();
    icacheStale = false;
  }
  flashReadError = false;
  flashReading = true;
  memcpy(dst, (const void *) addr, len);
  __DSB();
  flashReading = false;
  return !flashReadError;
}

static bool flashWrite16(uint32_t addr, const void *src)
{
  uint32_t words[4];

  if (!writable(addr, 16U) || (addr % 16U) != 0U)
  {
    return false;
  }
  memcpy(words, src, sizeof(words));
  HAL_FLASH_Unlock();
  HAL_StatusTypeDef st
      = HAL_FLASH_Program(FLASH_TYPEPROGRAM_QUADWORD, addr, (uint32_t) words);
  HAL_FLASH_Lock();
  icacheStale = true;
  return st == HAL_OK;
}

static bool flashErasePage(uint32_t addr)
{
  FLASH_EraseInitTypeDef erase;
  uint32_t pageError = 0U;

  if (!writable(addr, FWU_FLASH_PAGE_SIZE) || (addr % FWU_FLASH_PAGE_SIZE) != 0U)
  {
    return false;
  }
  erase.TypeErase = FLASH_TYPEERASE_PAGES;
  if (addr >= FLASH_BANK2_ADDR)
  {
    erase.Banks = FLASH_BANK_2;
    erase.Page = (addr - FLASH_BANK2_ADDR) / FWU_FLASH_PAGE_SIZE;
  }
  else
  {
    erase.Banks = FLASH_BANK_1;
    erase.Page = (addr - FLASH_BASE) / FWU_FLASH_PAGE_SIZE;
  }
  erase.NbPages = 1U;
  HAL_FLASH_Unlock();
  HAL_StatusTypeDef st = HAL_FLASHEx_Erase(&erase, &pageError);
  HAL_FLASH_Lock();
  icacheStale = true;
  return st == HAL_OK;
}

static const fwu_flash_ops_t flashOps = { flashRead, flashWrite16, flashErasePage };

/* Only a double error in one of the update's own reads (the records, or the
 * other slot's image) is skipped: the read then fails and the update treats
 * the data as invalid. A double error anywhere else - the running firmware's
 * own code or constants - is not swallowed here, so the NMI handler falls
 * through to its usual handling and the watchdog resets the chip. */
bool FwUpdate_handleFlashEccNmi(void)
{
  if ((FLASH->ECCR & FLASH_ECCR_ECCD) != 0U && flashReading)
  {
    FLASH->ECCR = FLASH_ECCR_ECCD; /* write 1 to clear */
    flashReadError = true;
    return true;
  }
  return false;
}

/* ---- the rest of the platform ---------------------------------------------- */

static bool isSensing(void)
{
  return shimmerStatus.sensing;
}

static bool externalPower(void)
{
  return Board_isUsbPluggedIn() || Board_isDocked();
}

static uint16_t batteryMv(void)
{
  return batteryStatus.battValMV;
}

static void resetChip(void)
{
  NVIC_SystemReset();
}

/* the boot stage compacts the records at the next reset */
static void requestCompaction(void)
{
  volatile fwu_handoff_t *h = FwUpdate_handoff();

  if (!ShimFwu_handoffValid(h))
  {
    h->resetCause = 0U;
    h->bootloaderRequest = 0U;
    h->failedStarts = 0U;
  }
  h->compactRequest = FWU_REQUEST_COMPACT;
  ShimFwu_handoffSeal(h);
}

static const fwu_session_platform_t platform = {
  &flashOps,
  isSensing,
  externalPower,
  batteryMv,
  resetChip,
  FwUpdate_runningSlot,
  requestCompaction,
};

/* ---- public ------------------------------------------------------------------ */

fwu_slot_t FwUpdate_runningSlot(void)
{
  return ShimFwu_slotAt((uint32_t) g_pfnVectors);
}

void FwUpdate_init(void)
{
  ShimFwu_sessionInit(&platform);
}

volatile fwu_handoff_t *FwUpdate_handoff(void)
{
  /* SystemClock_Config() turns the write access on too (HAL_PWR_EnableBkUpAccess)
   * and leaves it on; this covers the reads before it and any later change */
  SET_BIT(RCC->AHB3ENR, RCC_AHB3ENR_PWREN);
  SET_BIT(RCC->APB3ENR, RCC_APB3ENR_RTCAPBEN);
  (void) RCC->APB3ENR;
  SET_BIT(PWR->DBPR, PWR_DBPR_DBP);
  return FWU_HANDOFF;
}

void FwUpdate_requestStBootloader(void)
{
  volatile fwu_handoff_t *h;

  /* the boot stage enters ST's bootloader only with external power: on
   * battery the request would be a silent reboot, so it is ignored here */
  if (!externalPower())
  {
    return;
  }
  h = FwUpdate_handoff();

  if (!ShimFwu_handoffValid(h))
  {
    h->resetCause = 0U;
    h->failedStarts = 0U;
  }
  h->bootloaderRequest = FWU_REQUEST_ST_BOOTLOADER;
  ShimFwu_handoffSeal(h);
  NVIC_SystemReset();
}

void FwUpdate_onMainLoopPass(void)
{
  static bool started = false;
  static bool healthy = false;
  static uint32_t firstPassS = 0U;
  static uint32_t lastTickS = 0U;
  uint32_t now = Watchdog_secondsSinceStart();

  if (now != lastTickS)
  {
    lastTickS = now;
    ShimFwu_sessionTick1s();
  }

  if (healthy)
  {
    return;
  }
  if (!started)
  {
    started = true;
    firstPassS = now;
    return;
  }
  if (now - firstPassS < FWU_HEALTHY_AFTER_S)
  {
    return;
  }

  healthy = true;
  /* the boot stage counts starts in a row that never got this far */
  volatile fwu_handoff_t *h = FwUpdate_handoff();
  if (ShimFwu_handoffValid(h))
  {
    h->failedStarts = 0U;
    ShimFwu_handoffSeal(h);
  }
  /* and a trial of this image is confirmed */
  ShimFwu_sessionHealthy();
}
