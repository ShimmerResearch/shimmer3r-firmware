/*
 * hal_FwUpdate.c
 *
 * See hal_FwUpdate.h. Run on units on the DEV-1667 bench from 10 December
 * 2026.
 */

#include "hal_FwUpdate.h"

#include <stddef.h>
#include <stdint.h>
#include <string.h>

#include "FwUpdate/shimmer_fwu_flashread.h"
#include "FwUpdate/shimmer_fwu_handoff.h"
#include "FwUpdate/shimmer_fwu_layout.h"
#include "FwUpdate/shimmer_fwu_session.h"
#include "app_usbx_device.h"
#include "iwdg.h"
#include "log_and_stream_externs.h"
#include "log_and_stream_includes.h"
#include "stm32u5xx_hal.h"
#include "stm32u5xx_it.h"
#include "ux_device_msc.h"

#define FLASH_BANK2_ADDR 0x08200000UL
#define VECTOR_WORDS     148U /* g_pfnVectors in startup_stm32u5a5vjtxq.s */
#define VECTOR_HARDFAULT 3U
#define VECTOR_BUSFAULT  5U

_Static_assert(FWU_HANDOFF_ADDR == TAMP_BASE + offsetof(TAMP_TypeDef, BKP24R),
    "hand-off block must start at TAMP_BKP24R");
_Static_assert(sizeof(fwu_handoff_t) == FWU_HANDOFF_WORDS * 4U, "hand-off block size");
_Static_assert(FWU_HANDOFF_ADDR + sizeof(fwu_handoff_t)
        == TAMP_BASE + offsetof(TAMP_TypeDef, BKP31R) + 4U,
    "hand-off block must end at TAMP_BKP31R");

static volatile bool flashReadError;
static volatile bool flashReading; /* set around the update's own reads */
static volatile uint32_t flashReadEndTick; /* HAL_GetTick() when the last one ended */
static volatile bool flashReadDone;        /* at least one has ended */
static bool icacheStale;
/* the boot stage did not serve a compaction request made before this start:
 * a restart would not help, so the firmware does not restart again for it */
static bool compactionOutstanding;
static uint32_t ramVectors[VECTOR_WORDS] __attribute__((aligned(1024)));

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

static void clearFlashEcc(void)
{
  FLASH->ECCR |= FLASH_ECCR_ECCD | FLASH_ECCR_ECCC; /* write 1 to clear */
  (void) FLASH->ECCR;                               /* and wait for it */
  __DSB();
}

/* A read the flash error check may fail (a write torn by a power cut): any
 * flag left from before is cleared first, so a latched correction (ECCC)
 * cannot hide this read's double error (ECCD); after it, the loads are waited
 * for and a pending NMI taken while the read is still flagged */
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
  clearFlashEcc();
  flashReadError = false;
  flashReading = true;
  ShimFwu_copyFlash((uint8_t *) dst, addr, len); /* loads that can be stepped over */
  __DSB();
  __ISB();
  /* an error the NMI has not reached yet: noted here, and a little time for
   * a pending NMI to be taken while the read is still flagged */
  if ((FLASH->ECCR & FLASH_ECCR_ECCD) != 0U)
  {
    clearFlashEcc();
    flashReadError = true;
  }
  for (volatile uint32_t i = 0U; i < 16U; i++)
  {
  }
  __DSB();
  __ISB();
  flashReadEndTick = HAL_GetTick();
  flashReadDone = true;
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

/* Only an error in one of the flagged reads (the records, the other slot's
 * image, infomem) is skipped: the read then fails and its reader treats the
 * data as invalid. While such a read runs, any NMI is taken as its error,
 * whatever ECCD says by then: the U5 may raise the NMI twice for one error,
 * the second time with ECCD already cleared. An error anywhere else - the
 * running firmware's own code or constants - is not swallowed here, so the
 * NMI handler falls through to its usual handling and the watchdog resets the
 * chip. */
bool FwUpdate_handleFlashEccNmi(void)
{
  if (flashReading)
  {
    clearFlashEcc();
    flashReadError = true;
    return true;
  }
  /* the second NMI the U5 may raise for an error a flagged read has just
   * dealt with: ECCD already clear, within a couple of ms of that read, and
   * not the clock security system's */
  if (flashReadDone && (FLASH->ECCR & FLASH_ECCR_ECCD) == 0U
      && (RCC->CIFR & RCC_CIFR_CSSF) == 0U && HAL_GetTick() - flashReadEndTick <= 2U)
  {
    return true;
  }
  return false;
}

bool FwUpdate_readFlash(uint32_t addr, void *dst, uint32_t len)
{
  return flashRead(addr, dst, len);
}

/* ---- a bus error on a flagged read ----------------------------------------- */

void FwUpdate_faultC(uint32_t *frame);

/* The double error of a data read may also raise a bus error: a BusFault, or a
 * HardFault where it escalates. The firmware's own handlers (stm32u5xx_it.c)
 * stop for good, so these two vectors point here, from a copy of the vector
 * table in RAM. The stacked frame is on whichever stack was in use. */
__attribute__((naked)) static void faultEntry(void)
{
  __asm volatile("tst lr, #4      \n"
                 "ite eq          \n"
                 "mrseq r0, msp   \n"
                 "mrsne r0, psp   \n"
                 "b FwUpdate_faultC\n");
}

/* During a flagged read, a precise bus error at a flash address is that read's
 * error: noted, and the read resumed after the faulting load, whose data is
 * discarded (the reads are built for that: FwUpdate/shimmer_fwu_flashread.h).
 * Anything else goes to the firmware's own handler for that fault. */
void FwUpdate_faultC(uint32_t *frame)
{
  uint32_t cfsr = SCB->CFSR;
  uint32_t bfar = SCB->BFAR;

  if (flashReading && ShimFwu_isFlashReadBusError(cfsr, bfar))
  {
    SCB->CFSR = cfsr & SCB_CFSR_BUSFAULTSR_Msk; /* write 1 to clear */
    SCB->HFSR = SCB_HFSR_FORCED_Msk;
    clearFlashEcc();
    flashReadError = true;
    ShimFwu_stepOverLoad(frame); /* the stacked PC is the faulting load */
    return;
  }
  if ((__get_IPSR() & 0x1FFU) == VECTOR_BUSFAULT)
  {
    BusFault_Handler();
  }
  HardFault_Handler();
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

/* a CONFIRM or RESULT that would not write: the boot stage writes it after
 * its compaction */
static void keepRecord(uint32_t pendingRecord)
{
  volatile fwu_handoff_t *h = FwUpdate_handoff();

  if (!ShimFwu_handoffValid(h))
  {
    h->resetCause = 0U;
    h->bootloaderRequest = 0U;
    h->failedStarts = 0U;
  }
  h->pendingRecord = pendingRecord;
  ShimFwu_handoffSeal(h);
}

/* After a record would not write, with no session open, nothing sensing and
 * the USB drive idle (the session checks all three): restart, so the boot stage
 * compacts the records without a power cycle, which may clear the hand-off
 * block. Not if a compaction asked for before this start was not done: the boot
 * stage could not, and restarting again would only loop. */
static void restartForRecords(void)
{
  /* nor while the dock has the card: start-up would take it back from a PC
   * writing it through the dock. A Bluetooth SD file transfer is not waited
   * for: the restart ends it, as a disconnect does */
  if (shimmerStatus.sdOwner == SD_OWNER_DOCK)
  {
    return;
  }
  if (!compactionOutstanding)
  {
    NVIC_SystemReset();
  }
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

/* No USB, or the host has left the drive alone for 10 s */
static bool usbDriveIdle(void)
{
  return !USBX_IsInitialised() || UsbMsc_msSinceLastAccess() >= 10000U;
}

static bool dockHasCard(void)
{
  return shimmerStatus.sdOwner == SD_OWNER_DOCK;
}

static const fwu_session_platform_t platform = {
  &flashOps,
  isSensing,
  externalPower,
  batteryMv,
  resetChip,
  FwUpdate_runningSlot,
  requestCompaction,
  keepRecord,
  restartForRecords,
  usbDriveIdle,
  dockHasCard,
};

/* ---- public ------------------------------------------------------------------ */

fwu_slot_t FwUpdate_runningSlot(void)
{
  return ShimFwu_slotAt((uint32_t) g_pfnVectors);
}

void FwUpdate_installFaultHandlers(void)
{
  uint32_t primask = __get_PRIMASK();

  memcpy(ramVectors, g_pfnVectors, sizeof(ramVectors));
  ramVectors[VECTOR_HARDFAULT] = (uint32_t) faultEntry;
  ramVectors[VECTOR_BUSFAULT] = (uint32_t) faultEntry;
  __disable_irq();
  SCB->VTOR = (uint32_t) ramVectors;
  __DSB();
  __ISB();
  __set_PRIMASK(primask);
}

void FwUpdate_init(void)
{
  volatile fwu_handoff_t *h = FwUpdate_handoff();

  compactionOutstanding = ShimFwu_handoffValid(h) && h->compactRequest == FWU_REQUEST_COMPACT;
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

void FwUpdate_saveHandoff(uint32_t saved[FWU_HANDOFF_WORDS])
{
  const volatile uint32_t *w = (const volatile uint32_t *) FwUpdate_handoff();

  for (uint32_t i = 0U; i < FWU_HANDOFF_WORDS; i++)
  {
    saved[i] = w[i];
  }
}

void FwUpdate_restoreHandoff(const uint32_t saved[FWU_HANDOFF_WORDS])
{
  volatile fwu_handoff_t *h = FwUpdate_handoff();
  fwu_handoff_t before;

  memcpy(&before, saved, sizeof(before));
  /* only a block that was valid, and only if the reset cleared it */
  if (ShimFwu_handoffValid(&before) && !ShimFwu_handoffValid(h))
  {
    volatile uint32_t *w = (volatile uint32_t *) h;

    for (uint32_t i = 0U; i < FWU_HANDOFF_WORDS; i++)
    {
      w[i] = saved[i];
    }
  }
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
