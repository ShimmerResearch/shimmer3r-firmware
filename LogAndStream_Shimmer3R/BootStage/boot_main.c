/*
 * boot_main.c
 *
 * DEV-699: the Shimmer3R boot stage. It runs first at every reset, from the
 * first 32 KB of flash, and is never updated in the field.
 *
 * At each reset it checks the images in slot A and slot B and the hand-off
 * block, then runs ShimFwu_bootRun()
 * (log-and-stream-common/FwUpdate/shimmer_fwu_boot.c, where the host tests run
 * it too): that reads the update records, asks ShimFwu_decide() what to do,
 * writes the records the action calls for, and asks again until the answer is
 * to start a slot, to enter ST's system bootloader, or to wait for power. The
 * boot stage then does that. It writes the update records and nothing else:
 * switching firmware is a choice of slot.
 * docs/SHIMMER3R_FIRMWARE_UPDATE.md (in log-and-stream-common) describes it.
 *
 * Built by the firmware project's own build: ../makefile.targets.
 * Run on units on the DEV-1667 bench from 10 December 2026.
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
 * capability reply. Change it whenever the boot stage changes. */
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
/* set just before the boot stage resets because VTOR was not the boot
 * address, and checked after: if a real reset ever left VTOR elsewhere, the
 * boot stage would otherwise reset for ever. Survives the reset in SRAM. */
static uint32_t vtorResetMarker __attribute__((section(".noinit")));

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
  /* outside a flagged read with ECCD clear: the second NMI for an error a
   * read has already dealt with (the boot stage has no other NMI source),
   * not an error in its own code */
  if ((FLASH->ECCR & FLASH_ECCR_ECCD) == 0U)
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

/* ---- the images in the slots --------------------------------------------- */

/* Header, link address, stack pointer, reset vector and CRC of the image in a
 * slot. A slot's image must be the build linked for that slot. */
static void slotImage(fwu_slot_t slot, fwu_slot_image_t *img)
{
  uint32_t base = ShimFwu_slotAddr(slot);
  fwu_image_header_t hdr;
  uint32_t computed;

  memset(img, 0, sizeof(*img));
  if (!BootHw_flashOps.read(base + FWU_IMAGE_HEADER_OFFSET, &hdr, sizeof(hdr))
      || ShimFwu_checkHeader(&hdr, FWU_IMAGE_MAX_BYTES, base) != FWU_HDR_OK)
  {
    return;
  }
  /* the stack pointer and reset vector must at least point somewhere sane */
  uint32_t vec[2];
  if (!BootHw_flashOps.read(base, vec, sizeof(vec)) || (vec[0] & 0xFF000000UL) != 0x20000000UL
      || vec[1] < base || vec[1] >= base + hdr.imageLength)
  {
    return;
  }
  if (!BootHw_imageCrc(base, hdr.imageLength, &computed) || computed != hdr.imageCrc32)
  {
    return;
  }
  img->valid = true;
  img->crc = hdr.imageCrc32;
  img->length = hdr.imageLength;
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

static void startSlot(fwu_slot_t slot, uint32_t lastStarted) __attribute__((noreturn));

/* lastStarted goes in the word that tells the next start what this one was
 * (FWU_STARTED_TRIAL | slot for a trial). Written after the count is raised
 * and before the seal: a reset between any two of these writes then leaves
 * either a count above 0 or a block that fails its check, never a trial
 * marker with a count of 0, which would confirm an image that never ran. */
static void startSlot(fwu_slot_t slot, uint32_t lastStarted)
{
  volatile fwu_handoff_t *h = FWU_HANDOFF;

  h->failedStarts++;
  h->stBootloaderEntered = lastStarted;
  ShimFwu_handoffSeal(h);
  BootHw_startWatchdog();
  jumpTo(ShimFwu_slotAddr(slot));
}

static void enterStBootloader(void) __attribute__((noreturn));

/* The hand-off writes here and the reads at the top of boot_main() are copied
 * step for step by log-and-stream-common's Test/host/test_fwu_model.c, the
 * fault simulator: change them together. */

static void enterStBootloader(void)
{
  volatile fwu_handoff_t *h = FWU_HANDOFF;

  h->failedStarts = 0U;
  /* so the next start knows a new image came through ST's bootloader */
  h->stBootloaderEntered = FWU_ENTERED_ST_BOOTLOADER;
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

  memset(&run, 0, sizeof(run));

  /* The boot stage counts on the reset state: the 4 MHz MSIS clock, its own
   * vectors, nothing else running. Entered any other way (ST's bootloader
   * leaving by Go or DFU leave), start again from a reset. Every reset sets a
   * flag in RCC_CSR and the boot stage clears them below, so none set means
   * this start was a jump. A clock other than MSIS means the same. */
  if ((RCC->CSR & RESET_CAUSE_FLAGS) == 0U || (RCC->CFGR1 & RCC_CFGR1_SWS) != 0U)
  {
    NVIC_SystemReset();
  }
  /* So does VTOR away from the boot address, which catches a Go whose reset
   * flags are still set (a release from before the boot stage never clears
   * them, and its jump to ST's bootloader runs on MSIS). Not while docked: the
   * dock may still hold BOOT0 high, and a reset would go back into ST's
   * bootloader. And only once: after that reset VTOR is the boot address. */
  if (SCB->VTOR != BOOT_ADDRESS && vtorResetMarker != VTOR_RESET_MARKER
      && !BootHw_isDockedAtEntry())
  {
    vtorResetMarker = VTOR_RESET_MARKER;
    __DSB();
    NVIC_SystemReset();
  }
  vtorResetMarker = 0U;

  BootHw_init();

  /* these hand-off reads, and enterStBootloader()'s writes, are copied by
   * Test/host/test_fwu_model.c in log-and-stream-common: change them
   * together */
  if (!ShimFwu_handoffValid(h))
  {
    h->bootloaderRequest = 0U;
    h->failedStarts = 0U;
    h->stBootloaderEntered = 0U;
    h->compactRequest = 0U;
    h->pendingRecord = 0U;
  }
  /* the trial the boot stage started last reached the healthy point if the
   * firmware has cleared the count since (a block reset above reads as no) */
  else if (h->failedStarts == 0U && (h->stBootloaderEntered & FWU_PENDING_TAG_MASK) == FWU_STARTED_TRIAL)
  {
    run.healthyTrialSlot = (fwu_slot_t) (h->stBootloaderEntered & 0xFFU);
  }
  /* a new image found at this start came through ST's bootloader if the boot
   * stage entered it before this reset, otherwise through the dock (which
   * forces ST's bootloader with BOOT0 and NRST, so the boot stage never runs
   * first). The marker is used once. */
  run.outsideRoute = (h->stBootloaderEntered == FWU_ENTERED_ST_BOOTLOADER) ?
      FWU_ROUTE_ST_BOOTLOADER :
      FWU_ROUTE_DOCK;
  h->stBootloaderEntered = 0U;
  h->resetCause = RCC->CSR & RESET_CAUSE_FLAGS;
  RCC->CSR |= RCC_CSR_RMVF;
  run.stBootloaderRequested = (h->bootloaderRequest == FWU_REQUEST_ST_BOOTLOADER);
  h->bootloaderRequest = 0U;
  ShimFwu_handoffSeal(h);

  /* the button hold, with external power (ST's bootloader never sleeps) */
  if (!run.stBootloaderRequested && externalPower() && BootHw_isButtonPressed())
  {
    run.stBootloaderRequested = BootHw_buttonHeldMs(BUTTON_HOLD_MS);
  }

  /* the boot stage never writes a slot, so the images do not change while it
   * runs: check each once */
  slotImage(FWU_SLOT_A, &run.image[0]);
  slotImage(FWU_SLOT_B, &run.image[1]);

  /* the firmware asks for a compaction when a record would not write, and
   * hands over a CONFIRM or RESULT that would not write. Both are cleared
   * once served, not before: a compaction cut short is tried again. */
  run.externalPower = externalPower;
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
  switch (d.action)
  {
  case FWU_BOOT_ENTER_ST_BOOTLOADER:
    enterStBootloader();

  case FWU_BOOT_WAIT_FOR_POWER:
    BootHw_waitForPowerThenReset();

  default:
    /* a trial start, and a new image from outside, start their own count */
    if (run.zeroFailedStarts)
    {
      h->failedStarts = 0U;
    }
    /* and the next start learns whether a trial start reached the healthy
     * point (the marker is written inside startSlot, after the count) */
    startSlot(d.slot,
        (d.action == FWU_BOOT_START_TRIAL) ? (FWU_STARTED_TRIAL | d.slot) : 0U);
  }
}
