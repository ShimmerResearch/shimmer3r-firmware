/*
 * boot_main.c
 *
 * DEV-699: the Shimmer3R boot stage. It runs first at every reset, from the
 * first 32 KB of flash, and is never updated in the field.
 *
 * At each reset it reads the hand-off block, then runs ShimFwu_bootRun()
 * (log-and-stream-common/FwUpdate/shimmer_fwu_boot.c, where the host tests run
 * it too): that reads the update records, asks ShimFwu_decide() what to do,
 * copies a holding area into the app slot when the answer calls for it, writes
 * the records the action calls for, and asks again until the answer is to start
 * the firmware, to enter ST's system bootloader, or to wait for power. The
 * boot stage then does that. docs/SHIMMER3R_FIRMWARE_UPDATE.md (in
 * log-and-stream-common) describes it.
 *
 * Built by the firmware project's own build: ../makefile.targets.
 * Not bench-tested yet.
 */

#include <string.h>

#include "FwUpdate/shimmer_fwu_boot.h"
#include "FwUpdate/shimmer_fwu_flashread.h"
#include "FwUpdate/shimmer_fwu_handoff.h"
#include "FwUpdate/shimmer_fwu_image.h"
#include "FwUpdate/shimmer_fwu_layout.h"
#include "FwUpdate/shimmer_fwu_records.h"
#include "FwUpdate/shimmer_fwu_session.h"
#include "boot_hw.h"
#include "stm32u5xx.h"

#define ST_BOOTLOADER_ADDR 0x0BF90000UL
#define BUTTON_HOLD_MS     3000U
/* SCB->VTOR at a real reset: the boot address, NSBOOTADD0 (0x08000000) */
#define BOOT_ADDRESS       0x08000000UL
#define VTOR_RESET_MARKER  0x7E5E7A9BUL
#define RESET_CAUSE_FLAGS                                                \
  (RCC_CSR_OBLRSTF | RCC_CSR_PINRSTF | RCC_CSR_BORRSTF | RCC_CSR_SFTRSTF \
      | RCC_CSR_IWDGRSTF | RCC_CSR_WWDGRSTF | RCC_CSR_LPWRRSTF)

extern uint32_t _estack;
extern uint32_t _sidata;
extern uint32_t _sdata;
extern uint32_t _edata;
extern uint32_t _sbss;
extern uint32_t _ebss;

void Reset_Handler(void);
void NMI_Handler(void);
void Fault_Handler(void);
static void boot_main(void) __attribute__((noreturn));

/* The boot stage's own version, reported to hosts by the firmware's
 * capability reply. Change it whenever the boot stage changes, and add its
 * hash to boot_stage_hashes.txt. */
#define BOOT_STAGE_VERSION 1U

/* The vector table, then the version marker at FWU_BOOT_VERSION_ADDR
 * (0x08000040), in one object so the linker cannot separate them. Core
 * exceptions only: interrupts stay masked for the whole boot stage. */
typedef struct
{
  void (*vectors[16])(void);
  uint32_t versionMagic;
  uint32_t version;
} boot_vector_block_t;

__attribute__((section(".isr_vector"), used)) static const boot_vector_block_t bootVectors = {
  .vectors = {
      (void (*)(void)) & _estack,
      Reset_Handler,
      NMI_Handler,
      Fault_Handler, /* HardFault */
      Fault_Handler, /* MemManage */
      Fault_Handler, /* BusFault */
      Fault_Handler, /* UsageFault */
      Fault_Handler, /* SecureFault */
      0,
      0,
      0,
      Fault_Handler, /* SVCall */
      Fault_Handler, /* DebugMonitor */
      0,
      Fault_Handler, /* PendSV */
      Fault_Handler, /* SysTick */
  },
  .versionMagic = FWU_BOOT_VERSION_MAGIC,
  .version = BOOT_STAGE_VERSION,
};

static fwu_store_t store;
static fwu_state_t state;
/* set just before the boot stage resets because it was not entered from a
 * reset, and checked after: if a real reset ever left the state looking
 * otherwise, the boot stage would reset for ever. Survives the reset in
 * SRAM. */
static uint32_t entryResetMarker __attribute__((section(".noinit")));

void Reset_Handler(void)
{
  __disable_irq();
  for (uint32_t *src = &_sidata, *dst = &_sdata; dst < &_edata;)
  {
    *dst++ = *src++;
  }
  for (uint32_t *dst = &_sbss; dst < &_ebss;)
  {
    *dst++ = 0U;
  }
  boot_main();
}

/* A flash read that fails the error check (a write torn by a power cut) raises
 * an NMI. While the boot stage reads the records or an image, any NMI is taken
 * as that read's error, whatever ECCD says by then: the boot stage has no other
 * NMI source, and the U5 may raise the NMI twice for one error, the second
 * time with ECCD already cleared. The reader then treats what it read as
 * invalid. The flags are cleared and the clear is waited for before the
 * return, so the same error does not raise it again. Any NMI outside those
 * reads (a double error in the boot stage's own code) resets the chip.
 * RM0456: the NMI routing for a double error. */
void NMI_Handler(void)
{
  if (BootHw_flashReading)
  {
    BootHw_clearFlashEcc();
    BootHw_flashReadError = true;
    return;
  }
  /* The NMI of a read's last load may come after the read is over. An error
   * outside the boot stage's own code is one of its reads (records, a holding
   * area, the app slot), whose checks (the record CRC, the image CRC) reject
   * what it read: cleared, and the boot stage goes on. A reset here would
   * meet the same error at every start. An error in the boot stage itself,
   * or an NMI with no flash error, resets. */
  if ((FLASH->ECCR & FLASH_ECCR_ECCD_Msk) != 0U && !BootHw_eccErrorInBootStage())
  {
    BootHw_clearFlashEcc();
    BootHw_flashReadError = true;
    return;
  }
  /* ECCD already clear: the late or second NMI for an error a read has dealt
   * with (readEnd() clears ECCD). The boot stage has no other NMI source (it
   * runs on MSIS, with no clock security system), so a reset here would only
   * meet the same torn word at every start. */
  if ((FLASH->ECCR & FLASH_ECCR_ECCD_Msk) == 0U)
  {
    return;
  }
  NVIC_SystemReset();
}

void Fault_HandlerC(uint32_t *frame);

/* A double error on a data read may also raise a bus error. With interrupts
 * masked, as they are for the whole boot stage, it arrives as a HardFault
 * (escalated) rather than a BusFault; both run this. While the boot stage
 * reads flash, a precise bus error at a flash address is that read's error:
 * noted, and the read resumed after the faulting load, whose data is
 * discarded. The reads are built for that (FwUpdate/shimmer_fwu_flashread.h:
 * plain loads, no write-back). Anything else resets the chip. */
__attribute__((naked)) void Fault_Handler(void)
{
  __asm volatile("tst lr, #4      \n"
                 "ite eq          \n"
                 "mrseq r0, msp   \n"
                 "mrsne r0, psp   \n"
                 "b Fault_HandlerC\n");
}

void Fault_HandlerC(uint32_t *frame)
{
  uint32_t cfsr = SCB->CFSR;
  uint32_t bfar = SCB->BFAR;

  if (BootHw_flashReading && ShimFwu_isFlashReadBusError(cfsr, bfar))
  {
    SCB->CFSR = cfsr & SCB_CFSR_BUSFAULTSR_Msk; /* write 1 to clear */
    SCB->HFSR = SCB_HFSR_FORCED_Msk;
    BootHw_clearFlashEcc();
    BootHw_flashReadError = true;
    ShimFwu_stepOverLoad(frame); /* the stacked PC is the faulting load */
    return;
  }
  NVIC_SystemReset();
}

/* ---- the image in the app slot ------------------------------------------- */

/* Header, link address, stack pointer, reset vector and CRC, every read a
 * flagged one: a slot torn by a power cut during a copy reads as no image,
 * never as a fault, so the decision runs and 0x09 and the button still work */
static bool appImage(uint32_t *crc, uint32_t *length)
{
  fwu_image_header_t hdr;
  uint32_t computed;
  uint32_t vec[2];

  if (!BootHw_flashOps.read(FWU_APP_ADDR + FWU_IMAGE_HEADER_OFFSET, &hdr, sizeof(hdr))
      || ShimFwu_checkHeader(&hdr, FWU_IMAGE_MAX_BYTES, FWU_APP_ADDR) != FWU_HDR_OK)
  {
    return false;
  }
  /* the stack pointer and reset vector must at least point somewhere sane */
  if (!BootHw_flashOps.read(FWU_APP_ADDR, vec, sizeof(vec)) || (vec[0] & 0xFF000000UL) != 0x20000000UL
      || vec[1] < FWU_APP_ADDR || vec[1] >= FWU_APP_ADDR + hdr.imageLength)
  {
    return false;
  }
  if (!BootHw_imageCrc(FWU_APP_ADDR, hdr.imageLength, &computed) || computed != hdr.imageCrc32)
  {
    return false;
  }
  *crc = hdr.imageCrc32;
  *length = hdr.imageLength;
  return true;
}

/* ---- leaving the boot stage ---------------------------------------------- */

static void jumpTo(uint32_t vectorTable) __attribute__((noreturn));

static void jumpTo(uint32_t vectorTable)
{
  uint32_t sp = ((volatile const uint32_t *) vectorTable)[0];
  uint32_t pc = ((volatile const uint32_t *) vectorTable)[1];

  BootHw_deinit();
  SCB->VTOR = vectorTable;
  __DSB();
  __ISB();
  __set_MSP(sp);
  __enable_irq();
  ((void (*)(void)) pc)();
  for (;;)
  {
  }
}

static void startApp(bool countThisStart) __attribute__((noreturn));

static void startApp(bool countThisStart)
{
  volatile fwu_handoff_t *h = FWU_HANDOFF;

  if (countThisStart)
  {
    h->failedStarts++;
  }
  ShimFwu_handoffSeal(h);
  BootHw_startWatchdog();
  jumpTo(FWU_APP_ADDR);
}

static void enterStBootloader(void) __attribute__((noreturn));

static void enterStBootloader(void)
{
  volatile fwu_handoff_t *h = FWU_HANDOFF;

  h->failedStarts = 0U;
  ShimFwu_handoffSeal(h);
  /* no watchdog: ST's bootloader always runs without one started by us */
  jumpTo(ST_BOOTLOADER_ADDR);
}

static bool externalPower(void)
{
  return BootHw_isUsbPowered() || BootHw_isDocked();
}

/* ---- the boot stage -------------------------------------------------------- */

static void boot_main(void)
{
  volatile fwu_handoff_t *h = FWU_HANDOFF;
  fwu_boot_run_t run;
  bool countThisStart;

  memset(&run, 0, sizeof(run));

  /* The boot stage counts on the reset state: the 4 MHz MSIS clock, its own
   * vectors, nothing else running. Entered any other way (ST's bootloader
   * leaving by Go or DFU leave, DEV-1316), it starts again from a reset. Every
   * reset sets a flag in RCC_CSR and the boot stage clears them below, so none
   * set means this start was a jump; so does a clock other than MSIS, or VTOR
   * away from the boot address (a Go whose reset flags are still set: a
   * release from before the boot stage never clears them).
   *
   * Not while docked: the dock may still hold BOOT0 high, and a reset would go
   * back into ST's bootloader. And only once, in case a real reset ever left
   * the state looking otherwise. Then the boot stage puts the reset state back
   * itself: the clocks, and VTOR at its own vectors, so its fault handlers are
   * the ones that run. */
  bool fromReset = (RCC->CSR & RESET_CAUSE_FLAGS) != 0U
      && (RCC->CFGR1 & RCC_CFGR1_SWS) == 0U && SCB->VTOR == BOOT_ADDRESS;

  if (!fromReset)
  {
    if (entryResetMarker != VTOR_RESET_MARKER && !BootHw_isDockedAtEntry())
    {
      entryResetMarker = VTOR_RESET_MARKER;
      __DSB();
      NVIC_SystemReset();
    }
    BootHw_restoreResetClock();
  }
  entryResetMarker = 0U;
  SCB->VTOR = BOOT_ADDRESS;
  __DSB();
  __ISB();

  BootHw_init();

  if (!ShimFwu_handoffValid(h))
  {
    h->bootloaderRequest = 0U;
    h->failedStarts = 0U;
    h->reserved = 0U;
    h->compactRequest = 0U;
    h->pendingRecord = 0U;
  }
  h->resetCause = RCC->CSR & RESET_CAUSE_FLAGS;
  RCC->CSR |= RCC_CSR_RMVF;
  run.stBootloaderRequested = (h->bootloaderRequest == FWU_REQUEST_ST_BOOTLOADER);
  /* the reset after a copy, only to leave the watchdog behind: copy nothing */
  run.noCopy = (h->bootloaderRequest == FWU_REQUEST_NO_COPY);
  /* A reset the firmware chose, or the boot stage's own, is not a failed
   * start. A start under a debugger is counted (a debugger that left
   * C_DEBUGEN set would otherwise stop the count for good), but never sends
   * the unit to ST's bootloader (ShimFwu_decide), so relaunching a debug
   * session does not. */
  countThisStart = (h->bootloaderRequest != FWU_REQUEST_PLAIN_RESET) && !run.noCopy;
  run.debuggerAttached = (DCB->DHCSR & DCB_DHCSR_C_DEBUGEN_Msk) != 0U;
  h->bootloaderRequest = 0U;
  ShimFwu_handoffSeal(h);

  /* the button hold, with external power (ST's bootloader never sleeps) */
  if (!run.stBootloaderRequested && externalPower() && BootHw_isButtonPressed())
  {
    run.stBootloaderRequested = BootHw_buttonHeldMs(BUTTON_HOLD_MS);
  }

  /* the firmware asks for a compaction when a record would not write, and
   * hands over a CONFIRM or RESULT that would not write. Both are cleared
   * once served, not before: a compaction cut short is tried again. */
  run.externalPower = externalPower;
  run.appImage = appImage;
  run.areaIntact = BootHw_areaIntact;
  run.copyToApp = BootHw_copyToApp;
  run.failedStarts = h->failedStarts;
  run.compactRequested = (h->compactRequest == FWU_REQUEST_COMPACT);
  run.pendingRecord = h->pendingRecord;

  fwu_boot_decision_t d = ShimFwu_bootRun(&BootHw_flashOps, &store, &state, &run);

  if (run.compactRequestServed)
  {
    h->compactRequest = 0U;
  }
  if (run.pendingRecordServed)
  {
    h->pendingRecord = 0U;
  }
  /* A copy started the watchdog, which cannot be stopped: ST's bootloader and
   * the wait would be reset out of. The boot stage leaves through a reset,
   * which stops it, and the next start copies nothing and goes there. */
  if ((d.action == FWU_BOOT_ENTER_ST_BOOTLOADER || d.action == FWU_BOOT_WAIT_FOR_POWER)
      && BootHw_watchdogStarted())
  {
    h->bootloaderRequest = FWU_REQUEST_NO_COPY;
    ShimFwu_handoffSeal(h);
    NVIC_SystemReset();
  }
  switch (d.action)
  {
  case FWU_BOOT_ENTER_ST_BOOTLOADER:
    enterStBootloader();

  case FWU_BOOT_WAIT_FOR_POWER:
    ShimFwu_handoffSeal(h);
    BootHw_waitForPowerThenReset();

  default:
    /* a trial start, and a new image from outside, start their own count */
    if (run.zeroFailedStarts)
    {
      h->failedStarts = 0U;
    }
    startApp(countThisStart);
  }
}
