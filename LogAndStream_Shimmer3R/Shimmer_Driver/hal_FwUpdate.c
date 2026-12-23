/*
 * hal_FwUpdate.c
 *
 * See hal_FwUpdate.h. Not run on hardware yet.
 */

#include "hal_FwUpdate.h"

#include <stddef.h>
#include <stdint.h>
#include <string.h>

#include "Comms/shimmer_sd_file_transfer.h"
#include "FwUpdate/shimmer_fwu_flashread.h"
#include "FwUpdate/shimmer_fwu_handoff.h"
#include "FwUpdate/shimmer_fwu_layout.h"
#include "FwUpdate/shimmer_fwu_session.h"
#include "iwdg.h"
#include "log_and_stream_externs.h"
#include "log_and_stream_includes.h"
#include "stm32u5xx_hal.h"
#include "stm32u5xx_it.h"

#define FLASH_BANK2_ADDR  0x08200000UL
#define VECTOR_WORDS      148U /* g_pfnVectors in startup_stm32u5a5vjtxq.s */
#define VECTOR_HARDFAULT  3U
#define VECTOR_BUSFAULT   5U
/* the USB drive counts as in use for this long after its last read or write */
#define HOST_CARD_QUIET_S 10U

_Static_assert(FWU_HANDOFF_ADDR == TAMP_BASE + offsetof(TAMP_TypeDef, BKP24R),
    "hand-off block must start at TAMP_BKP24R");
_Static_assert(sizeof(fwu_handoff_t) == FWU_HANDOFF_WORDS * 4U, "hand-off block size");
_Static_assert(FWU_HANDOFF_ADDR + sizeof(fwu_handoff_t)
        == TAMP_BASE + offsetof(TAMP_TypeDef, BKP31R) + 4U,
    "hand-off block must end at TAMP_BKP31R");

extern uint32_t g_pfnVectors[];

static volatile bool flashReadError;
static volatile bool flashReading;  /* set around the update's own reads */
static volatile bool flashReadDone; /* a flagged read has ended */
static volatile uint32_t flashReadEndTick; /* when, by HAL_GetTick() */
static bool icacheStale;
/* the boot stage did not serve a compaction request made before this start:
 * a restart would not help, so the firmware does not restart again for it */
static bool compactionOutstanding;
static uint32_t ramVectors[VECTOR_WORDS] __attribute__((aligned(1024)));
/* in Watchdog_secondsSinceStart() seconds (TIM6, which runs through the idle
 * sleep; HAL_GetTick() stops in it once USB is unplugged) */
static volatile uint32_t lastHostCardAccessS;
static volatile bool hostCardAccessed;
/* a planned reset asked for while ShimFwu_resetMustWait(): 0 none, 1 dropped
 * if sensing has started by the time it may run, 2 run whatever */
static volatile uint8_t deferredReset;

/* ---- flash, for the shared session --------------------------------------- */

/* The firmware writes only the holding areas and the status pages, all in bank
 * 2. It runs from bank 1, so interrupts stay on while bank 2 is written
 * (read-while-write). The app slot, the boot stage and infomem are never
 * reachable from here. */
static bool writable(uint32_t addr, uint32_t len)
{
  return addr >= FWU_AREA1_ADDR && addr + len <= FWU_STATUS_PAGE2_ADDR + FWU_FLASH_PAGE_SIZE;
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
  /* the NMI of the last load's error may come a few cycles late: the read
   * stays flagged a little longer, and a double error not reported yet is
   * read from ECCD itself */
  __DSB();
  __ISB();
  for (volatile uint32_t i = 0U; i < 8U; i++)
  {
  }
  if ((FLASH->ECCR & FLASH_ECCR_ECCD) != 0U)
  {
    clearFlashEcc();
    flashReadError = true;
  }
  flashReading = false;
  flashReadEndTick = HAL_GetTick();
  flashReadDone = true;
  if (flashReadError)
  {
    /* a line filled with what the failed read returned is not kept */
    icacheStale = true;
  }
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
  erase.Banks = FLASH_BANK_2;
  erase.Page = (addr - FLASH_BANK2_ADDR) / FWU_FLASH_PAGE_SIZE;
  erase.NbPages = 1U;
  HAL_FLASH_Unlock();
  HAL_StatusTypeDef st = HAL_FLASHEx_Erase(&erase, &pageError);
  HAL_FLASH_Lock();
  icacheStale = true;
  return st == HAL_OK;
}

static const fwu_flash_ops_t flashOps = { flashRead, flashWrite16, flashErasePage };

/* Only an error in one of the flagged reads (the records, a holding area, the
 * running image's header, infomem) is skipped: the read then fails and its
 * reader treats the data as invalid. While such a read runs, any NMI is taken
 * as its error, whatever ECCD says by then: the U5 may raise the NMI twice for
 * one error, the second time with ECCD already cleared. An error anywhere else
 * - the running firmware's own code or constants - is not swallowed here, so
 * the NMI handler falls through to its usual handling and the watchdog resets
 * the chip. */
bool FwUpdate_handleFlashEccNmi(void)
{
  if (flashReading)
  {
    clearFlashEcc();
    flashReadError = true;
    icacheStale = true;
    return true;
  }
  /* The NMI of a flagged read's last load may come after the read is over.
   * Bank 2 holds no code: only the holding areas, the update records and
   * infomem, all read with flagged reads whose readers check what they read
   * (the record CRC, the image CRC, infomem's own checks). An error there is
   * cleared and the firmware goes on; a reset would meet it at every start. */
  uint32_t eccr = FLASH->ECCR;
  if ((eccr & FLASH_ECCR_ECCD) != 0U && (eccr & FLASH_ECCR_BK_ECC) != 0U
      && (eccr & FLASH_ECCR_SYSF_ECC) == 0U)
  {
    clearFlashEcc();
    icacheStale = true;
    return true;
  }
  /* the late or second NMI the U5 may raise for an error a flagged read has
   * just dealt with: ECCD already clear, within a couple of ms of that read,
   * and not the clock security system's (as option 1 does) */
  if (flashReadDone && (eccr & FLASH_ECCR_ECCD) == 0U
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

static void queueRun(void)
{
  ShimTask_set(TASK_FW_UPDATE);
}

/* fills in a block the boot stage has not set up since the backup registers
 * were last cleared */
static volatile fwu_handoff_t *handoffForWrite(void)
{
  volatile fwu_handoff_t *h = FwUpdate_handoff();

  if (!ShimFwu_handoffValid(h))
  {
    h->resetCause = 0U;
    h->bootloaderRequest = 0U;
    h->failedStarts = 0U;
    h->reserved = 0U;
    h->compactRequest = 0U;
    h->pendingRecord = 0U;
  }
  return h;
}

/* a CONFIRM or RESULT that would not write: the boot stage writes it after
 * its compaction */
static void keepRecord(uint32_t pendingRecord)
{
  volatile fwu_handoff_t *h = handoffForWrite();

  h->pendingRecord = pendingRecord;
  ShimFwu_handoffSeal(h);
}

/* The boot stage did not serve a compaction asked for before this start: it
 * could not, and restarting for it again would only loop */
static bool compactionFailed(void)
{
  return compactionOutstanding;
}

/* The USB drive was read or written in the last HOST_CARD_QUIET_S, a
 * Bluetooth file transfer is running, or the dock owns the card (its PC may be
 * writing it, which the MCU cannot see) */
static bool hostUsingCard(void)
{
  if (ShimSdFileTransfer_isActive() || shimmerStatus.sdOwner == SD_OWNER_DOCK)
  {
    return true;
  }
  return hostCardAccessed
      && (Watchdog_secondsSinceStart() - lastHostCardAccessS) <= HOST_CARD_QUIET_S;
}

/* the boot stage compacts the records at the next reset */
static void requestCompaction(void)
{
  volatile fwu_handoff_t *h = handoffForWrite();

  h->compactRequest = FWU_REQUEST_COMPACT;
  ShimFwu_handoffSeal(h);
}

static const fwu_session_platform_t platform = {
  &flashOps,
  isSensing,
  externalPower,
  batteryMv,
  queueRun,
  FwUpdate_plannedReset, /* the reset after End */
  requestCompaction,
  keepRecord,
  hostUsingCard,
  compactionFailed,
};

/* ---- public ------------------------------------------------------------------ */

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
  h = handoffForWrite();
  h->bootloaderRequest = FWU_REQUEST_ST_BOOTLOADER;
  ShimFwu_handoffSeal(h);
  NVIC_SystemReset();
}

void FwUpdate_plannedReset(void)
{
  volatile fwu_handoff_t *h = handoffForWrite();

  h->bootloaderRequest = FWU_REQUEST_PLAIN_RESET;
  ShimFwu_handoffSeal(h);
  NVIC_SystemReset();
}

/* the shared code's planned resets (log-and-stream-common platform_api.h) */
void platform_resetPlanned(void)
{
  FwUpdate_plannedReset();
}

void platform_resetPlannedWhenAllowed(bool dropIfSensing)
{
  if (!ShimFwu_resetMustWait() && !hostUsingCard())
  {
    /* not within FWU_RESTART_QUIET_S of an update command: its reply may not
     * have gone yet (the main loop sends it), so the reset waits below */
    if (!shimmerStatus.sensing && !ShimFwu_updateCommandRecent())
    {
      FwUpdate_plannedReset();
    }
    if (dropIfSensing)
    {
      return; /* never cuts a recording: dropped */
    }
    /* a reset that must still run, asked for while sensing: it waits for the
     * recording to end, as below, never cuts it */
  }
  /* an update session is open, a trial is not yet healthy, a host is using
   * the card, an update command's reply may still be going out, or (a reset
   * that must still run) a recording is on: the reset
   * waits, and FwUpdate_onMainLoopPass() runs it once it may. One that is
   * dropped while sensing keeps that condition. */
  if (deferredReset != 2U)
  {
    deferredReset = dropIfSensing ? 1U : 2U;
  }
  printf("Planned reset deferred: firmware update, trial, reply or card in "
         "use\r\n");
}

void FwUpdate_noteHostCardAccess(void)
{
  lastHostCardAccessS = Watchdog_secondsSinceStart();
  hostCardAccessed = true;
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

  /* a planned reset that had to wait (platform_resetPlannedWhenAllowed). It
   * also waits while a Bluetooth host is connected: a host that reconnected
   * while the reboot was held (after a reboot on disconnect, say) would
   * otherwise lose its new link to it. It waits FWU_RESTART_QUIET_S after an
   * update command too, so that command's reply (an Abort's, say) goes out
   * before it, from this main loop. One that must still run (kind 2, the
   * reboot when advertising will not start) waits while a recording is on and
   * runs when it ends; one that must not cut a recording (kind 1) is dropped
   * if one has started. */
  if (deferredReset != 0U && !ShimFwu_resetMustWait()
      && !ShimFwu_updateCommandRecent() && !hostUsingCard() && !shimmerStatus.btConnected
      && !(deferredReset == 2U && shimmerStatus.sensing))
  {
    uint8_t how = deferredReset;

    deferredReset = 0U;
    if (how == 1U && shimmerStatus.sensing)
    {
      printf("Deferred reset dropped: sensing\r\n");
    }
    else
    {
      FwUpdate_plannedReset();
    }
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
  /* and a trial of this image is confirmed: if the CONFIRM will not write, it
   * goes to the boot stage, which writes it after a compaction */
  ShimFwu_sessionHealthy();
}
