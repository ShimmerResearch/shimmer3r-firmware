/*
 * boot_hw.c
 *
 * DEV-699 boot stage: pins, tick, CRC peripheral, flash, watchdog and the
 * low-power wait, at register level. The core runs on the reset clock (MSIS
 * 4 MHz) throughout.
 *
 * Not bench-tested yet. Points to confirm against RM0456 are marked RM0456.
 */

#include "boot_hw.h"

#include <stddef.h>
#include <string.h>

#include "FwUpdate/shimmer_fwu_flashread.h"
#include "FwUpdate/shimmer_fwu_handoff.h"
#include "FwUpdate/shimmer_fwu_image.h"
#include "FwUpdate/shimmer_fwu_layout.h"
#include "stm32u5xx.h"

#define BOOT_CORE_HZ    4000000UL /* MSIS at reset */

#define PIN_DOCK_DETECT 1U /* PA1, high when docked (Board_isDocked()) */
#define PIN_USER_BTN    6U /* PA6, high when pressed, needs a pull-down */
#define PIN_USB_VBUS    9U /* PA9, high with USB power */

#define FLASH_KEY1      0x45670123UL
#define FLASH_KEY2      0xCDEF89ABUL
#define FLASH_ERRORS                                         \
  (FLASH_NSSR_OPERR | FLASH_NSSR_PROGERR | FLASH_NSSR_WRPERR \
      | FLASH_NSSR_PGAERR | FLASH_NSSR_SIZERR | FLASH_NSSR_PGSERR)
#define FLASH_BANK2_ADDR 0x08200000UL

/* Every wait on the hardware is bounded, so a fault costs a failed operation,
 * never a hang with the battery draining. Each limit is many times the
 * datasheet's longest (DS13543: a page erase 3.4 ms, a quad-word write 118 us;
 * the regulator and the watchdog's register updates take a few LSI or MSI
 * cycles). */
#define WAIT_ERASE_MS    100U
#define WAIT_WRITE_MS    10U
#define WAIT_VOS_MS      20U
#define WAIT_IWDG_MS     100U
#define IWDG_KEY_RELOAD  0xAAAAU

_Static_assert(FWU_HANDOFF_ADDR == TAMP_BASE + offsetof(TAMP_TypeDef, BKP24R),
    "hand-off block must start at TAMP_BKP24R");
_Static_assert(sizeof(fwu_handoff_t) == FWU_HANDOFF_WORDS * 4U, "hand-off block size");
_Static_assert(FWU_HANDOFF_ADDR + sizeof(fwu_handoff_t)
        == TAMP_BASE + offsetof(TAMP_TypeDef, BKP31R) + 4U,
    "hand-off block must end at TAMP_BKP31R");

volatile bool BootHw_flashReadError;
volatile bool BootHw_flashReading;
static bool crcPeripheralOk;
static bool flashVoltageSet;
static bool watchdogStarted;

/* ---- pins, tick and the watchdog feed -------------------------------------- */

static void pinInput(uint32_t pin, uint32_t pull)
{
  GPIOA->PUPDR = (GPIOA->PUPDR & ~(3UL << (pin * 2U))) | (pull << (pin * 2U));
  GPIOA->MODER &= ~(3UL << (pin * 2U)); /* 00 = input */
}

static void pinReset(uint32_t pin)
{
  GPIOA->MODER |= (3UL << (pin * 2U)); /* 11 = analog, the reset state */
  GPIOA->PUPDR &= ~(3UL << (pin * 2U));
}

/* Reloads the watchdog if it runs. The boot stage starts its own only just
 * before the jump, but a unit whose option bytes start the hardware watchdog
 * at reset (IWDG_SW = 0) has one running from the first instruction, with its
 * reset timeout of about 0.5 s: the long steps (the CRC checks, the copy)
 * feed it as they go. A reload of a watchdog that is not running does
 * nothing. */
void BootHw_feedWatchdog(void)
{
  IWDG->KR = IWDG_KEY_RELOAD;
}

/* true once a whole millisecond has passed since the last call (the SysTick
 * wraps every 1 ms; reading CTRL clears the flag) */
static bool tickElapsed(void)
{
  return (SysTick->CTRL & SysTick_CTRL_COUNTFLAG_Msk) != 0U;
}

void BootHw_delayMs(uint32_t ms)
{
  while (ms-- != 0U)
  {
    while (!tickElapsed())
    {
    }
    BootHw_feedWatchdog();
  }
}

bool BootHw_isDocked(void)
{
  return (GPIOA->IDR & (1UL << PIN_DOCK_DETECT)) != 0U;
}

bool BootHw_isUsbPowered(void)
{
  return (GPIOA->IDR & (1UL << PIN_USB_VBUS)) != 0U;
}

bool BootHw_isButtonPressed(void)
{
  return (GPIOA->IDR & (1UL << PIN_USER_BTN)) != 0U;
}

bool BootHw_isDockedAtEntry(void)
{
  RCC->AHB2ENR1 |= RCC_AHB2ENR1_GPIOAEN;
  (void) RCC->AHB2ENR1;
  pinInput(PIN_DOCK_DETECT, 0U);
  for (volatile uint32_t i = 0U; i < 200U; i++)
  {
    /* the input settles; the dock drives the line hard */
  }
  return BootHw_isDocked();
}

bool BootHw_buttonHeldMs(uint32_t ms)
{
  for (uint32_t t = 0U; t < ms; t += 100U)
  {
    if (!BootHw_isButtonPressed())
    {
      return false;
    }
    BootHw_delayMs(100U);
  }
  return BootHw_isButtonPressed();
}

/* ---- CRC ------------------------------------------------------------------ */

static void crcStart(void)
{
  CRC->INIT = 0xFFFFFFFFUL;
  CRC->POL = 0x04C11DB7UL;
  /* reflected in by word (REV_IN = 11) and out: the zlib CRC-32 over a
   * little-endian byte stream fed a word at a time */
  CRC->CR = CRC_CR_REV_IN_Msk | CRC_CR_REV_OUT_Msk | CRC_CR_RESET_Msk;
}

static uint32_t crcFinish(void)
{
  return ~CRC->DR;
}

/* Around every flagged read: clear any error flag left from before, so a
 * latched correction (ECCC) cannot hide the double error (ECCD) of this read;
 * after it, wait for the loads and let a pending NMI be taken while the flag
 * is still set */
static void readBegin(void)
{
  BootHw_clearFlashEcc();
  BootHw_flashReadError = false;
  BootHw_flashReading = true;
}

/* A latched correction (ECCC) may stop a later double error (ECCD) from being
 * recorded, so a long read clears a correction as it goes, and notes a double
 * error it finds before its NMI */
static void checkFlashEcc(void)
{
  uint32_t eccr = FLASH->ECCR;

  if ((eccr & (FLASH_ECCR_ECCC_Msk | FLASH_ECCR_ECCD_Msk)) != 0U)
  {
    if ((eccr & FLASH_ECCR_ECCD_Msk) != 0U)
    {
      BootHw_flashReadError = true;
    }
    BootHw_clearFlashEcc();
  }
}

/* The NMI of the last load's error may come a few cycles after the load: the
 * flag stays set while the loads are waited for and some cycles more, and a
 * double error the NMI has not reported yet is read from ECCD itself */
static bool readEnd(void)
{
  __DSB();
  __ISB();
  for (volatile uint32_t i = 0U; i < 8U; i++)
  {
  }
  checkFlashEcc();
  BootHw_flashReading = false;
  return !BootHw_flashReadError;
}

void BootHw_clearFlashEcc(void)
{
  FLASH->ECCR |= FLASH_ECCR_ECCD | FLASH_ECCR_ECCC; /* write 1 to clear */
  (void) FLASH->ECCR;                               /* and wait for it */
  __DSB();
}

bool BootHw_eccErrorInBootStage(void)
{
  uint32_t eccr = FLASH->ECCR;

  /* the system flash (ST's ROM), or bank 1 below the app slot: the boot stage's
   * own code and constants */
  return (eccr & FLASH_ECCR_SYSF_ECC_Msk) != 0U
      || ((eccr & FLASH_ECCR_BK_ECC_Msk) == 0U
          && (eccr & FLASH_ECCR_ADDR_ECC_Msk) < (FWU_APP_ADDR - FLASH_BASE));
}

static bool hwImageCrc(uint32_t addr, uint32_t length, uint32_t *crc)
{
  const uint32_t field = addr + FWU_IMAGE_HEADER_OFFSET + 16U; /* offset of imageCrc32 */

  readBegin();
  crcStart();
  for (uint32_t a = addr; a < addr + length; a += 4U)
  {
    /* every word loaded, the CRC field included, so no load is conditional */
    uint32_t w = ShimFwu_loadFlashWord(a);

    if (a == field)
    {
      w = 0xFFFFFFFFUL;
    }
    CRC->DR = w;
    if ((a & 0xFFUL) == 0U)
    {
      checkFlashEcc();
    }
    if ((a & 0x3FFUL) == 0U)
    {
      BootHw_feedWatchdog();
    }
  }
  *crc = crcFinish();
  return readEnd();
}

static void crcSelfTest(void)
{
  static const uint8_t vector[8] = { '1', '2', '3', '4', '5', '6', '7', '8' };
  uint32_t w0;
  uint32_t w1;

  memcpy(&w0, &vector[0], 4U);
  memcpy(&w1, &vector[4], 4U);
  crcStart();
  CRC->DR = w0;
  CRC->DR = w1;
  crcPeripheralOk = (crcFinish() == ShimFwu_crc32(0U, vector, sizeof(vector)));
}

bool BootHw_imageCrc(uint32_t addr, uint32_t length, uint32_t *crc)
{
  if (crcPeripheralOk)
  {
    return hwImageCrc(addr, length, crc);
  }
  /* the software CRC over copies, so every flash load is one that can be
   * stepped over (shimmer_fwu_flashread.h) */
  const uint32_t field = FWU_IMAGE_HEADER_OFFSET + 16U; /* offset of imageCrc32 */
  uint8_t buf[64];
  uint32_t c = 0U;

  readBegin();
  for (uint32_t off = 0U; off < length; off += sizeof(buf))
  {
    uint32_t n = (length - off < sizeof(buf)) ? length - off : sizeof(buf);

    ShimFwu_copyFlash(buf, addr + off, n);
    if (field >= off && field < off + n)
    {
      memset(&buf[field - off], 0xFF, 4U); /* the field never straddles a chunk */
    }
    c = ShimFwu_crc32(c, buf, n);
    checkFlashEcc();
    BootHw_feedWatchdog();
  }
  *crc = c;
  return readEnd();
}

/* ---- init ----------------------------------------------------------------- */

void BootHw_init(void)
{
  RCC->AHB2ENR1 |= RCC_AHB2ENR1_GPIOAEN;
  RCC->AHB1ENR |= RCC_AHB1ENR_CRCEN;
  RCC->AHB3ENR |= RCC_AHB3ENR_PWREN;
  RCC->APB3ENR |= RCC_APB3ENR_RTCAPBEN; /* the hand-off block's backup registers */
  (void) RCC->APB3ENR;                  /* let the enables land */
  PWR->DBPR |= PWR_DBPR_DBP;            /* and leave them writable */

  pinInput(PIN_DOCK_DETECT, 0U);
  pinInput(PIN_USB_VBUS, 0U);
  pinInput(PIN_USER_BTN, 2U); /* pull-down */

  SysTick->LOAD = (BOOT_CORE_HZ / 1000UL) - 1UL;
  SysTick->VAL = 0U;
  SysTick->CTRL = SysTick_CTRL_CLKSOURCE_Msk | SysTick_CTRL_ENABLE_Msk;

  BootHw_delayMs(2U); /* pins settle */
  crcSelfTest();
}

void BootHw_deinit(void)
{
  SysTick->CTRL = 0U;
  SysTick->VAL = 0U;
  pinReset(PIN_DOCK_DETECT);
  pinReset(PIN_USB_VBUS);
  pinReset(PIN_USER_BTN);
  CRC->CR = CRC_CR_RESET_Msk;
  RCC->AHB1ENR &= ~RCC_AHB1ENR_CRCEN;
  for (uint32_t i = 0U; i < 8U; i++)
  {
    NVIC->ICER[i] = 0xFFFFFFFFUL;
    NVIC->ICPR[i] = 0xFFFFFFFFUL;
  }
  /* the flash locked again, and the voltage range back to its reset value
   * (range 4) if a write raised it: both as the chip comes out of reset, for
   * the firmware and for ST's bootloader */
  FLASH->NSCR |= FLASH_NSCR_LOCK;
  if (flashVoltageSet)
  {
    PWR->VOSR &= ~PWR_VOSR_VOS_Msk;
    flashVoltageSet = false;
  }
  /* the backup registers back to their reset state; the firmware turns
   * access on again to read the hand-off block */
  PWR->DBPR &= ~PWR_DBPR_DBP;
  RCC->APB3ENR &= ~RCC_APB3ENR_RTCAPBEN;
}

/* ---- flash ---------------------------------------------------------------- */

/* RM0456: whether program and erase are allowed in voltage range 4, the reset
 * range, is to be confirmed. Range 3 is set before the first write either way,
 * and waited for as the HAL does: the regulator ready (VOSRDY), then the range
 * in use (ACTVOSRDY). The boost (BOOSTEN), which only ranges 1 and 2 use, is
 * off from reset and never turned on here. */
static bool flashVoltage(void)
{
  uint32_t ms = 0U;

  if (flashVoltageSet)
  {
    return true;
  }
  PWR->VOSR = (PWR->VOSR & ~PWR_VOSR_VOS_Msk) | PWR_VOSR_VOS_0; /* range 3 */
  while ((PWR->VOSR & PWR_VOSR_VOSRDY) == 0U || (PWR->SVMSR & PWR_SVMSR_ACTVOSRDY) == 0U)
  {
    if (tickElapsed() && ++ms > WAIT_VOS_MS)
    {
      return false;
    }
  }
  flashVoltageSet = true;
  return true;
}

/* The boot stage writes the app slot (a copy in) and the update records */
static bool writable(uint32_t addr, uint32_t len)
{
  uint32_t end = addr + len;

  return (addr >= FWU_APP_ADDR && end <= FWU_APP_ADDR + FWU_APP_SLOT_SIZE)
      || (addr >= FWU_STATUS_PAGE1_ADDR && end <= FWU_STATUS_PAGE2_ADDR + FWU_FLASH_PAGE_SIZE);
}

static bool flashUnlock(void)
{
  if (!flashVoltage())
  {
    return false;
  }
  if ((FLASH->NSCR & FLASH_NSCR_LOCK) != 0U)
  {
    FLASH->NSKEYR = FLASH_KEY1;
    FLASH->NSKEYR = FLASH_KEY2;
  }
  return (FLASH->NSCR & FLASH_NSCR_LOCK) == 0U;
}

/* Errors left from before (a write cut by a reset, or ST's bootloader) would
 * fail the next operation, so they are cleared before each one */
static void flashClearErrors(void)
{
  FLASH->NSSR = FLASH_ERRORS | FLASH_NSSR_EOP; /* write 1 to clear */
}

static bool flashIdle(uint32_t limitMs)
{
  uint32_t ms = 0U;

  while ((FLASH->NSSR & (FLASH_NSSR_BSY | FLASH_NSSR_WDW)) != 0U)
  {
    if (tickElapsed() && ++ms > limitMs)
    {
      return false;
    }
  }
  return true;
}

/* Before an operation: unlocked, nothing running, and the error flags left
 * from before cleared, not counted against this operation */
static bool flashPrepare(void)
{
  if (!flashUnlock() || !flashIdle(WAIT_ERASE_MS))
  {
    return false;
  }
  flashClearErrors();
  return true;
}

/* After an operation: done, and no error flag raised by it */
static bool flashWait(uint32_t limitMs)
{
  if (!flashIdle(limitMs))
  {
    return false;
  }
  uint32_t errors = FLASH->NSSR & FLASH_ERRORS;
  FLASH->NSSR = errors | FLASH_NSSR_EOP; /* write 1 to clear */
  return errors == 0U;
}

static bool flashRead(uint32_t addr, void *dst, uint32_t len)
{
  readBegin();
  ShimFwu_copyFlash((uint8_t *) dst, addr, len);
  return readEnd();
}

static bool flashWrite16(uint32_t addr, const void *src)
{
  uint32_t words[4];

  if (!writable(addr, 16U) || (addr % 16U) != 0U)
  {
    return false;
  }
  memcpy(words, src, sizeof(words));
  if (!flashPrepare())
  {
    return false;
  }
  FLASH->NSCR = FLASH_NSCR_PG;
  for (uint32_t i = 0U; i < 4U; i++)
  {
    ((volatile uint32_t *) addr)[i] = words[i];
  }
  bool ok = flashWait(WAIT_WRITE_MS);
  FLASH->NSCR &= ~FLASH_NSCR_PG;
  return ok;
}

static bool flashErasePage(uint32_t addr)
{
  if (!writable(addr, FWU_FLASH_PAGE_SIZE) || (addr % FWU_FLASH_PAGE_SIZE) != 0U)
  {
    return false;
  }
  bool bank2 = addr >= FLASH_BANK2_ADDR;
  uint32_t page = (addr - (bank2 ? FLASH_BANK2_ADDR : FLASH_BASE)) / FWU_FLASH_PAGE_SIZE;

  if (!flashPrepare())
  {
    return false;
  }
  FLASH->NSCR = FLASH_NSCR_PER | (page << FLASH_NSCR_PNB_Pos)
      | (bank2 ? FLASH_NSCR_BKER : 0U);
  FLASH->NSCR |= FLASH_NSCR_STRT;
  bool ok = flashWait(WAIT_ERASE_MS);
  FLASH->NSCR &= ~(FLASH_NSCR_PER | FLASH_NSCR_PNB_Msk | FLASH_NSCR_BKER);
  BootHw_feedWatchdog();
  return ok;
}

const fwu_flash_ops_t BootHw_flashOps = { flashRead, flashWrite16, flashErasePage };

bool BootHw_areaIntact(uint32_t addr, uint32_t length, uint32_t crc)
{
  uint32_t computed;

  return length != 0U && length <= FWU_IMAGE_MAX_BYTES
      && BootHw_imageCrc(addr, length, &computed) && computed == crc;
}

fwu_copy_result_t BootHw_copyToApp(uint32_t from, uint32_t length, uint32_t expectCrc)
{
  uint8_t quad[16];
  uint32_t crc;

  if (length == 0U || length > FWU_IMAGE_MAX_BYTES || (length % 16U) != 0U)
  {
    return FWU_COPY_SOURCE_BAD;
  }
  /* The code and the app slot are both in bank 1, so while the app slot is
   * erased or written the CPU waits for the flash, and the time limits on
   * those waits cannot run: an operation that never ends would hang the boot
   * stage, with the battery draining. The watchdog ends that hang. It cannot
   * be stopped again, so a boot stage that started it and then has nothing to
   * start leaves through a reset (boot_main.c, FWU_REQUEST_NO_COPY). */
  BootHw_startWatchdog();

  /* the source first, before anything in the app slot is erased: a source
   * that does not read back whole is no use, and the app slot keeps what it
   * has */
  if (!BootHw_areaIntact(from, length, expectCrc))
  {
    return FWU_COPY_SOURCE_BAD;
  }
  for (uint32_t off = 0U; off < length; off += FWU_FLASH_PAGE_SIZE)
  {
    if (!flashErasePage(FWU_APP_ADDR + off))
    {
      return FWU_COPY_FAILED;
    }
  }
  for (uint32_t off = 0U; off < length; off += 16U)
  {
    if (!flashRead(from + off, quad, sizeof(quad)) || !flashWrite16(FWU_APP_ADDR + off, quad))
    {
      return FWU_COPY_FAILED;
    }
    if ((off & 0x3FFUL) == 0U)
    {
      BootHw_feedWatchdog();
    }
  }
  return (BootHw_imageCrc(FWU_APP_ADDR, length, &crc) && crc == expectCrc) ?
      FWU_COPY_OK :
      FWU_COPY_FAILED;
}

/* ---- watchdog and the low-power wait -------------------------------------- */

void BootHw_startWatchdog(void)
{
  uint32_t ms = 0U;

  if ((DCB->DHCSR & DCB_DHCSR_C_DEBUGEN_Msk) != 0U)
  {
    DBGMCU->APB1FZR1 |= DBGMCU_APB1FZR1_DBG_IWDG_STOP;
  }
  IWDG->KR = 0xCCCCU; /* start */
  IWDG->KR = 0x5555U; /* unlock PR and RLR */
  IWDG->PR = 7U;      /* /512: 32 kHz / 512 x 4096 = about 65 s */
  IWDG->RLR = 4095U;
  /* the register updates only: SR also carries the early-wakeup flag. Bounded:
   * if the update never lands, the reload below still restarts the count */
  while ((IWDG->SR & (IWDG_SR_PVU | IWDG_SR_RVU | IWDG_SR_WVU | IWDG_SR_EWU)) != 0U)
  {
    if (tickElapsed() && ++ms > WAIT_IWDG_MS)
    {
      break;
    }
  }
  IWDG->KR = IWDG_KEY_RELOAD;
  watchdogStarted = true;
}

bool BootHw_watchdogStarted(void)
{
  return watchdogStarted;
}

/* The option bytes start the watchdog at reset (IWDG_SW = 0) and keep it
 * counting in Stop (IWDG_STOP = 1) */
static bool hardwareWatchdogInStop(void)
{
  uint32_t optr = FLASH->OPTR;

  return (optr & FLASH_OPTR_IWDG_SW_Msk) == 0U && (optr & FLASH_OPTR_IWDG_STOP_Msk) != 0U;
}

void BootHw_restoreResetClock(void)
{
  /* MSIS on and the system clock, at 4 MHz, as at reset, with the AHB and APB
   * prescalers at 1 and the voltage boost off. Each wait is bounded by a count,
   * since the clock it is counted in is not known yet. */
  RCC->CR |= RCC_CR_MSISON_Msk;
  for (uint32_t i = 0U; i < 100000U && (RCC->CR & RCC_CR_MSISRDY_Msk) == 0U; i++)
  {
  }
  RCC->CFGR1 &= ~RCC_CFGR1_SW_Msk;
  for (uint32_t i = 0U; i < 100000U && (RCC->CFGR1 & RCC_CFGR1_SWS) != 0U; i++)
  {
  }
  RCC->ICSCR1 = (RCC->ICSCR1 & ~(0xFUL << RCC_ICSCR1_MSISRANGE_Pos))
      | (4UL << RCC_ICSCR1_MSISRANGE_Pos) | RCC_ICSCR1_MSIRGSEL_Msk;
  RCC->CFGR2 &= ~(RCC_CFGR2_HPRE_Msk | RCC_CFGR2_PPRE1_Msk | RCC_CFGR2_PPRE2_Msk);
  RCC->CFGR3 &= ~RCC_CFGR3_PPRE3_Msk;
  RCC->AHB3ENR |= RCC_AHB3ENR_PWREN;
  (void) RCC->AHB3ENR;
  PWR->VOSR &= ~PWR_VOSR_BOOSTEN_Msk;
}

void BootHw_waitForPowerThenReset(void)
{
  const uint32_t lines
      = (1UL << PIN_DOCK_DETECT) | (1UL << PIN_USER_BTN) | (1UL << PIN_USB_VBUS);

  /* EXTICR selects port A (0) for lines 1, 6 and 9 */
  EXTI->EXTICR[0] &= ~(0xFFUL << 8U);
  EXTI->EXTICR[1] &= ~(0xFFUL << 16U);
  EXTI->EXTICR[2] &= ~(0xFFUL << 8U);
  EXTI->RTSR1 |= lines;
  EXTI->RPR1 = lines;
  EXTI->IMR1 |= lines;
  NVIC_EnableIRQ(EXTI1_IRQn);
  NVIC_EnableIRQ(EXTI6_IRQn);
  NVIC_EnableIRQ(EXTI9_IRQn);

  /* A watchdog the option bytes keep counting in Stop would reset the chip
   * out of the wait, and the boot stage would run again and again: on such a
   * unit the wait is a loop that feeds it instead, at a higher current. */
  if (hardwareWatchdogInStop())
  {
    while (!BootHw_isDocked() && !BootHw_isUsbPowered() && !BootHw_isButtonPressed())
    {
      BootHw_delayMs(10U);
    }
    NVIC_SystemReset();
  }

  /* interrupts stay masked: a pending one still ends WFI, and nothing runs */
  if (!BootHw_isDocked() && !BootHw_isUsbPowered() && !BootHw_isButtonPressed())
  {
    SysTick->CTRL = 0U;
    PWR->CR1 &= ~PWR_CR1_LPMS_Msk; /* Stop 0, kept by decision: any of these lines wakes it */
    SCB->SCR |= SCB_SCR_SLEEPDEEP_Msk;
    __DSB();
    __WFI();
  }
  NVIC_SystemReset();
}
