/*
 * boot_main.c
 *
 * DEV-699: the Shimmer3R boot stage. It runs first at every reset, from the
 * first 32 KB of flash, and is never updated in the field.
 *
 * At each reset it checks the images in slot A and slot B, reads the update
 * records, asks ShimFwu_decide() what to do
 * (log-and-stream-common/FwUpdate/shimmer_fwu_boot.c), writes the records the
 * action calls for, and asks again until the answer is to start a slot, to
 * enter ST's system bootloader, or to wait for power. It writes the update
 * records and nothing else: switching firmware is a choice of slot.
 * docs/SHIMMER3R_FIRMWARE_UPDATE.md (in log-and-stream-common) describes it.
 *
 * Built by the firmware project's own build: ../makefile.targets.
 * Not bench-tested yet.
 */

#include <string.h>

#include "FwUpdate/shimmer_fwu_boot.h"
#include "FwUpdate/shimmer_fwu_handoff.h"
#include "FwUpdate/shimmer_fwu_image.h"
#include "FwUpdate/shimmer_fwu_layout.h"
#include "FwUpdate/shimmer_fwu_records.h"
#include "FwUpdate/shimmer_fwu_session.h"
#include "boot_hw.h"
#include "stm32u5xx.h"

#define ST_BOOTLOADER_ADDR  0x0BF90000UL
#define BUTTON_HOLD_MS      3000U
#define MAX_STEPS_PER_RESET 8U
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
 * an NMI. If it came from one of the boot stage's own reads of the records or
 * an image, note it and carry on: the reader treats what it read as invalid.
 * A double error anywhere else (the boot stage's own code), or any other NMI,
 * resets the chip. RM0456: the NMI routing for a double error. */
void NMI_Handler(void)
{
  if ((FLASH->ECCR & FLASH_ECCR_ECCD) != 0U && BootHw_flashReading)
  {
    FLASH->ECCR = FLASH_ECCR_ECCD; /* write 1 to clear */
    BootHw_flashReadError = true;
    return;
  }
  NVIC_SystemReset();
}

void Fault_Handler(void)
{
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

static bool record(fwu_rec_type_t type, fwu_slot_t slot, uint8_t count, uint32_t crc, uint32_t len)
{
  return ShimFwu_append(&BootHw_flashOps, &store, type, slot, count, crc, len);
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

static void startSlot(fwu_slot_t slot) __attribute__((noreturn));

static void startSlot(fwu_slot_t slot)
{
  volatile fwu_handoff_t *h = FWU_HANDOFF;

  h->failedStarts++;
  ShimFwu_handoffSeal(h);
  BootHw_startWatchdog();
  jumpTo(ShimFwu_slotAddr(slot));
}

static void enterStBootloader(void) __attribute__((noreturn));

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
  bool stRequested;
  bool trialBlocked = false;
  bool recordsBlocked = false;
  bool compacted = false;
  bool compactRequested;
  uint8_t outsideRoute;
  fwu_slot_image_t images[2];

  /* The boot stage counts on the reset state: the 4 MHz MSIS clock, its own
   * vectors, nothing else running. Entered any other way (ST's bootloader
   * leaving by Go or DFU leave), start again from a reset. Every reset sets a
   * flag in RCC_CSR and the boot stage clears them below, so none set means
   * this start was a jump. */
  if ((RCC->CSR & RESET_CAUSE_FLAGS) == 0U || (RCC->CFGR1 & RCC_CFGR1_SWS) != 0U)
  {
    NVIC_SystemReset();
  }

  BootHw_init();

  if (!ShimFwu_handoffValid(h))
  {
    h->bootloaderRequest = 0U;
    h->failedStarts = 0U;
    h->stBootloaderEntered = 0U;
    h->compactRequest = 0U;
  }
  /* the firmware asks for a compaction when a record would not write */
  compactRequested = (h->compactRequest == FWU_REQUEST_COMPACT);
  h->compactRequest = 0U;
  /* a new image found at this start came through ST's bootloader if the boot
   * stage entered it before this reset, otherwise through the dock (which
   * forces ST's bootloader with BOOT0 and NRST, so the boot stage never runs
   * first). The marker is used once. */
  outsideRoute = (h->stBootloaderEntered == FWU_ENTERED_ST_BOOTLOADER) ?
      FWU_ROUTE_ST_BOOTLOADER :
      FWU_ROUTE_DOCK;
  h->stBootloaderEntered = 0U;
  h->resetCause = RCC->CSR & RESET_CAUSE_FLAGS;
  RCC->CSR |= RCC_CSR_RMVF;
  stRequested = (h->bootloaderRequest == FWU_REQUEST_ST_BOOTLOADER);
  h->bootloaderRequest = 0U;
  ShimFwu_handoffSeal(h);

  /* the button hold, with external power (ST's bootloader never sleeps) */
  if (!stRequested && externalPower() && BootHw_isButtonPressed())
  {
    stRequested = BootHw_buttonHeldMs(BUTTON_HOLD_MS);
  }

  /* the boot stage never writes a slot, so the images do not change while it
   * runs: check each once */
  slotImage(FWU_SLOT_A, &images[0]);
  slotImage(FWU_SLOT_B, &images[1]);

  for (uint32_t step = 0U; step < MAX_STEPS_PER_RESET; step++)
  {
    fwu_boot_inputs_t in;

    ShimFwu_scan(&BootHw_flashOps, &store, &state);
    if (compactRequested && store.page != 0U)
    {
      /* once: a failure shows up as a record that will not write */
      compactRequested = false;
      compacted = true;
      (void) ShimFwu_compact(&BootHw_flashOps, &store, &state);
    }
    /* a nearly full page. Not in a start loop (the firmware has failed to
     * get healthy twice): if the other page is bad, every try erases it */
    else if (store.page != 0U && store.nextEntry > FWU_ENTRIES_PER_PAGE - FWU_COMPACT_BELOW_FREE
        && h->failedStarts < 2U)
    {
      (void) ShimFwu_compact(&BootHw_flashOps, &store, &state);
    }

    memset(&in, 0, sizeof(in));
    in.stBootloaderRequested = stRequested;
    in.externalPower = externalPower();
    in.image[0] = images[0];
    in.image[1] = images[1];
    in.failedStarts = h->failedStarts;
    in.trialBlocked = trialBlocked;
    in.recordsBlocked = recordsBlocked;

    fwu_boot_decision_t d = ShimFwu_decide(&state, &in);
    bool recordFailed = false;
    const fwu_slot_state_t *s = ShimFwu_slotState(&state, d.slot);
    const fwu_slot_image_t *img = &images[(d.slot == FWU_SLOT_B) ? 1 : 0];

    switch (d.action)
    {
    case FWU_BOOT_ENTER_ST_BOOTLOADER:
      enterStBootloader();

    case FWU_BOOT_WAIT_FOR_POWER:
      BootHw_waitForPowerThenReset();

    case FWU_BOOT_BEGIN_TRIAL:
      recordFailed = !record(FWU_REC_TRIAL, d.slot, state.pendingRoute, s->crc, s->length);
      break;

    case FWU_BOOT_REFUSE_INSTALL:
      recordFailed = !record(FWU_REC_REJECT, d.slot, 0U, s->crc, s->length)
          || !record(FWU_REC_RESULT, FWU_SLOT_NONE, FWU_RESULT_INCOMPLETE, 0U, 0U);
      break;

    case FWU_BOOT_FAIL_TRIAL:
      recordFailed = !record(FWU_REC_TRIAL_FAILED, d.slot, 0U, s->crc, 0U);
      break;

    case FWU_BOOT_KEEP_AS_FALLBACK:
      recordFailed = !record(FWU_REC_KNOWN, d.slot, 0U, img->crc, img->length);
      break;

    case FWU_BOOT_START_TRIAL:
      /* a trial whose start is not on record could never be rolled back:
       * if the record will not write, the confirmed firmware runs instead */
      if (!record(FWU_REC_ATTEMPT, d.slot, d.count, s->crc, 0U))
      {
        if (compacted)
        {
          trialBlocked = true;
        }
        recordFailed = true;
        break;
      }
      h->failedStarts = 0U; /* the trial has its own count, in the records */
      startSlot(d.slot);

    case FWU_BOOT_ADOPT_AND_START:
      /* a new image from outside carries its route; the fallback none. If the
       * record will not write, compact and try again like any other record;
       * if it still will not write after a compaction, the image is started
       * anyway, and adopted again at the next reset */
      if (!record(FWU_REC_ADOPT, d.slot, (d.count != 0U) ? outsideRoute : 0U,
              img->crc, img->length)
          && !compacted)
      {
        recordFailed = true;
        break;
      }
      startSlot(d.slot);

    case FWU_BOOT_START:
    default:
      startSlot(d.slot);
    }

    /* a record that will not write (a flash error, or an entry a power cut
     * left unwritable): compact once onto the other page and try again; if
     * that fails too, write nothing more at this reset and start the best
     * valid image (ShimFwu_decide with recordsBlocked) */
    if (recordFailed)
    {
      if (!compacted)
      {
        compacted = true;
        ShimFwu_scan(&BootHw_flashOps, &store, &state);
        if (!ShimFwu_compact(&BootHw_flashOps, &store, &state))
        {
          recordsBlocked = true;
        }
      }
      else
      {
        recordsBlocked = true;
      }
    }
  }

  /* the steps did not settle: should not happen */
  if (externalPower())
  {
    enterStBootloader();
  }
  BootHw_waitForPowerThenReset();
}
