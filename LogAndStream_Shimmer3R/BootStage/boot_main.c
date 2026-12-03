/*
 * boot_main.c
 *
 * DEV-699: the Shimmer3R boot stage. It runs first at every reset, from the
 * first 32 KB of flash, and is never updated in the field.
 *
 * At each reset it reads the update records, asks ShimFwu_decide() what to do
 * (log-and-stream-common/FwUpdate/shimmer_fwu_boot.c), does it, writes the
 * records the action calls for, and asks again until the answer is to start
 * the firmware, to enter ST's system bootloader, or to wait for power.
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
 * an NMI. Note it and carry on: the reader treats what it read as invalid.
 * Any other NMI resets the chip. RM0456: the NMI routing for a double error. */
void NMI_Handler(void)
{
  if ((FLASH->ECCR & FLASH_ECCR_ECCD) != 0U)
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

/* ---- the image in the app slot ------------------------------------------- */

static bool appImage(uint32_t *crc, uint32_t *length)
{
  fwu_image_header_t hdr;
  uint32_t computed;

  if (!BootHw_flashOps.read(FWU_APP_ADDR + FWU_IMAGE_HEADER_OFFSET, &hdr, sizeof(hdr))
      || ShimFwu_checkHeader(&hdr, FWU_IMAGE_MAX_BYTES, FWU_APP_ADDR) != FWU_HDR_OK)
  {
    return false;
  }
  /* the stack pointer and reset vector must at least point somewhere sane */
  uint32_t sp = *(volatile const uint32_t *) FWU_APP_ADDR;
  uint32_t pc = *(volatile const uint32_t *) (FWU_APP_ADDR + 4U);
  if ((sp & 0xFF000000UL) != 0x20000000UL || pc < FWU_APP_ADDR
      || pc >= FWU_APP_ADDR + hdr.imageLength)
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

static uint32_t areaAddr(fwu_loc_t loc)
{
  return (loc == FWU_LOC_AREA2) ? FWU_AREA2_ADDR : FWU_AREA1_ADDR;
}

static const fwu_area_state_t *areaState(fwu_loc_t loc)
{
  return &state.area[(loc == FWU_LOC_AREA2) ? 1 : 0];
}

static bool record(fwu_rec_type_t type, fwu_loc_t loc, uint8_t count, uint32_t crc, uint32_t len)
{
  return ShimFwu_append(&BootHw_flashOps, &store, type, loc, count, crc, len);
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

static void startApp(void) __attribute__((noreturn));

static void startApp(void)
{
  volatile fwu_handoff_t *h = FWU_HANDOFF;

  h->failedStarts++;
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
  bool stRequested;
  bool trialBlocked = false;

  BootHw_init();

  if (!ShimFwu_handoffValid(h))
  {
    h->bootloaderRequest = 0U;
    h->failedStarts = 0U;
  }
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

  for (uint32_t step = 0U; step < MAX_STEPS_PER_RESET; step++)
  {
    fwu_boot_inputs_t in;

    ShimFwu_scan(&BootHw_flashOps, &store, &state);
    if (store.page != 0U && store.nextSlot > FWU_SLOTS_PER_PAGE - FWU_COMPACT_BELOW_FREE)
    {
      (void) ShimFwu_compact(&BootHw_flashOps, &store, &state);
    }

    memset(&in, 0, sizeof(in));
    in.stBootloaderRequested = stRequested;
    in.externalPower = externalPower();
    in.appValid = appImage(&in.appCrc, &in.appLength);
    in.failedStarts = h->failedStarts;
    in.trialBlocked = trialBlocked;

    fwu_boot_decision_t d = ShimFwu_decide(&state, &in);

    switch (d.action)
    {
    case FWU_BOOT_ENTER_ST_BOOTLOADER:
      enterStBootloader();

    case FWU_BOOT_WAIT_FOR_POWER:
      BootHw_waitForPowerThenReset();

    case FWU_BOOT_INSTALL:
    {
      const fwu_area_state_t *a = areaState(d.location);
      uint32_t crc = a->crc;
      uint32_t len = a->length;

      if (BootHw_copyToApp(areaAddr(d.location), len, crc))
      {
        record(FWU_REC_TRIAL, d.location, 0U, crc, len);
      }
      else
      {
        record(FWU_REC_INVALIDATE, d.location, 0U, 0U, 0U);
        record(FWU_REC_RESULT, FWU_LOC_NONE, FWU_RESULT_INCOMPLETE, 0U, 0U);
      }
      break;
    }

    case FWU_BOOT_REFUSE_INSTALL:
      record(FWU_REC_INVALIDATE, d.location, 0U, 0U, 0U);
      record(FWU_REC_RESULT, FWU_LOC_NONE, FWU_RESULT_INCOMPLETE, 0U, 0U);
      break;

    case FWU_BOOT_FAIL_TRIAL:
      record(FWU_REC_TRIAL_FAILED, FWU_LOC_APP, 0U, state.trialCrc, 0U);
      break;

    case FWU_BOOT_RESTORE:
      if (!BootHw_copyToApp(areaAddr(d.location), state.confirmedLength, state.confirmedCrc))
      {
        record(FWU_REC_INVALIDATE, d.location, 0U, 0U, 0U);
      }
      break;

    case FWU_BOOT_START_TRIAL:
      /* every start of a trial is counted before it runs; if the record will
       * not write, the previous firmware is restored instead */
      if (!record(FWU_REC_ATTEMPT, FWU_LOC_APP, d.count, state.trialCrc, 0U))
      {
        trialBlocked = true;
        break;
      }
      h->failedStarts = 0U; /* the trial has its own count, in the records */
      startApp();

    case FWU_BOOT_ADOPT_AND_START:
      record(FWU_REC_ADOPT, FWU_LOC_APP, 0U, in.appCrc, in.appLength);
      startApp();

    case FWU_BOOT_START:
    default:
      startApp();
    }
  }

  /* the steps did not settle: should not happen */
  if (externalPower())
  {
    enterStBootloader();
  }
  BootHw_waitForPowerThenReset();
}
