/* USER CODE BEGIN Header */
/**
 ******************************************************************************
 * @file    iwdg.c
 * @brief   This file provides code for the configuration
 *          of the IWDG instances.
 ******************************************************************************
 * @attention
 *
 * Copyright (c) 2025 STMicroelectronics.
 * All rights reserved.
 *
 * This software is licensed under terms that can be found in the LICENSE file
 * in the root directory of this software component.
 * If no LICENSE file comes with this software, it is provided AS-IS.
 *
 ******************************************************************************
 */
/* USER CODE END Header */
/* Includes ------------------------------------------------------------------*/
#include "iwdg.h"

/* USER CODE BEGIN 0 */
#include "FwUpdate/shimmer_fwu_handoff.h"
#include "hal_FwUpdate.h"

/* DEV-699: how the watchdog is fed.
 *
 * The main loop feeds it on every pass, so the chip resets when the main loop
 * stops running: a task that never returns, or a loop stuck in a driver. An
 * interrupt-only feed (as before) could not see that.
 *
 * An idle unit sleeps with sleep-on-exit, and undocked nothing may run the main
 * loop for up to 60 s (the battery read). So every tenth tick of the 100 ms LED
 * blink timer (TIM6) clears sleep-on-exit once, and the core makes one pass of
 * the main loop before it sleeps again.
 *
 * A task step that legitimately blocks for longer than the timeout (the factory
 * test, the Bluetooth start-up retries) is bracketed by
 * Watchdog_longOperationBegin/End(). While one is open the blink timer feeds
 * the watchdog directly, which proves only that interrupts still run.
 *
 * History: the watchdog was added for DEV-303 with a 1 s timeout, fed only from
 * the blink timer, and turned off in June 2025 (b0359af2). The factory LED test
 * stops that timer for about 20 s (led_test(), ten 2000 ms steps), which reset
 * every unit part way through the factory test. */

#define WATCHDOG_MAIN_LOOP_WAKE_TICKS 10U  /* 10 x 100 ms blink ticks = 1 s */
#define WATCHDOG_DELAY_STEP_MS        100U /* longest wait between feeds */

static volatile uint8_t watchdogLongOpDepth = 0U;
/* when the outermost long operation stops being fed (watchdogSeconds), 0 for
 * no limit */
static volatile uint32_t watchdogLongOpDeadlineS = 0U;
static volatile uint32_t watchdogSeconds = 0U;
static uint32_t watchdogResetCause = 0U;

/* USER CODE END 0 */

IWDG_HandleTypeDef hiwdg;

/* IWDG init function */
void MX_IWDG_Init(void)
{

  /* USER CODE BEGIN IWDG_Init 0 */

  /* USER CODE END IWDG_Init 0 */

  /* USER CODE BEGIN IWDG_Init 1 */

  /* DEV-699: LSI 32 kHz / 128 = 250 Hz, and 2499 + 1 counts = 10.0 s. The
   * window equals the reload, so window mode is off. */

  /* USER CODE END IWDG_Init 1 */
  hiwdg.Instance = IWDG;
  hiwdg.Init.Prescaler = IWDG_PRESCALER_128;
  hiwdg.Init.Window = 4095;
  hiwdg.Init.Reload = 2499;
  hiwdg.Init.EWI = 0;
  if (HAL_IWDG_Init(&hiwdg) != HAL_OK)
  {
    Error_Handler();
  }
  /* USER CODE BEGIN IWDG_Init 2 */

  /* USER CODE END IWDG_Init 2 */
}

/* USER CODE BEGIN 1 */

/* Starts the watchdog. Once started it runs until the next reset. The firmware
 * never enters ST's system bootloader directly: 0x09 asks the boot stage,
 * which enters it after a reset and before any watchdog is started, so a
 * watchdog started here never runs into ST's bootloader. */
void Watchdog_start(void)
{
#if defined(DEBUG)
  /* Debug builds: hold the counter while a debugger has the core halted, so
   * a breakpoint does not reset the chip. No effect without a debugger. */
  __HAL_DBGMCU_FREEZE_IWDG();
#endif
  MX_IWDG_Init();
}

/* Feeds the watchdog. Before Watchdog_start() it still reloads a watchdog that
 * is already running: the boot stage starts one (about 65 s) before it jumps
 * here, and the long steps of start-up, such as the Bluetooth retries, must
 * feed it too. A reload of a watchdog that is not running does nothing. */
void petWatchdog(void)
{
  if (hiwdg.Instance == 0)
  {
    IWDG->KR = IWDG_KEY_RELOAD;
    return;
  }
  if (HAL_IWDG_Refresh(&hiwdg) != HAL_OK)
  {
    Error_Handler();
  }
}

/* Called from the LED blink timer interrupt (TIM6) every 100 ms. */
void Watchdog_onLedBlinkTick(void)
{
  static uint8_t ticks = 0U;
  bool second = false;

  if (++ticks >= WATCHDOG_MAIN_LOOP_WAKE_TICKS)
  {
    ticks = 0U;
    watchdogSeconds++;
    second = true;
  }

  if (watchdogLongOpDepth != 0U)
  {
    /* fed until the limit, if the operation has one: a step that never
     * returns is then still caught */
    if (watchdogLongOpDeadlineS == 0U || watchdogSeconds < watchdogLongOpDeadlineS)
    {
      petWatchdog();
    }
    return;
  }

  if (second)
  {
    /* Return to thread mode after this interrupt instead of sleeping again,
     * so the main loop makes one pass and feeds the watchdog. The idle
     * sleep sets sleep-on-exit again before it next sleeps. */
    HAL_PWR_DisableSleepOnExit();
  }
}

/* Brackets a task step that may block for longer than the timeout. Main
 * context only. They nest. */
void Watchdog_longOperationBegin(void)
{
  if (watchdogLongOpDepth == 0U)
  {
    watchdogLongOpDeadlineS = 0U;
  }
  watchdogLongOpDepth++;
  petWatchdog();
}

/* The same, for a step with a known worst case: fed for at most maxS seconds,
 * so one that never returns still resets the chip. Inside another long
 * operation it takes that one's limit. */
void Watchdog_longOperationBeginFor(uint32_t maxS)
{
  if (watchdogLongOpDepth == 0U)
  {
    watchdogLongOpDeadlineS = watchdogSeconds + maxS;
  }
  watchdogLongOpDepth++;
  petWatchdog();
}

void Watchdog_longOperationEnd(void)
{
  if (watchdogLongOpDepth != 0U)
  {
    watchdogLongOpDepth--;
  }
  if (watchdogLongOpDepth == 0U)
  {
    watchdogLongOpDeadlineS = 0U;
  }
  petWatchdog();
}

/* A delay that feeds the watchdog while it waits. For waits during which the
 * LED blink timer is stopped, such as the factory LED test. */
void Watchdog_delayMs(uint32_t delayMs)
{
  while (delayMs != 0U)
  {
    uint32_t step = (delayMs > WATCHDOG_DELAY_STEP_MS) ? WATCHDOG_DELAY_STEP_MS : delayMs;
    HAL_Delay(step);
    petWatchdog();
    delayMs -= step;
  }
}

/* Reads why the chip last reset, then clears the flags so the next reset is
 * reported on its own (DEV-320). Call once, first thing in main(). */
void Watchdog_captureResetCause(void)
{
  /* DEV-699: the boot stage reads and clears the flags before the firmware
   * runs, and passes them on in the RTC backup registers */
  volatile fwu_handoff_t *h = FwUpdate_handoff();

  if (ShimFwu_handoffValid(h))
  {
    watchdogResetCause = h->resetCause;
    return;
  }
  watchdogResetCause = RCC->CSR
      & (RCC_CSR_OBLRSTF | RCC_CSR_PINRSTF | RCC_CSR_BORRSTF | RCC_CSR_SFTRSTF
          | RCC_CSR_IWDGRSTF | RCC_CSR_WWDGRSTF | RCC_CSR_LPWRRSTF);
  SET_BIT(RCC->CSR, RCC_CSR_RMVF);
}

/* Whole seconds of LED blink ticks since the blink timer started */
uint32_t Watchdog_secondsSinceStart(void)
{
  return watchdogSeconds;
}

uint32_t Watchdog_getResetCause(void)
{
  return watchdogResetCause;
}

uint8_t Watchdog_wasResetByWatchdog(void)
{
  return (watchdogResetCause & RCC_CSR_IWDGRSTF) != 0U;
}

/* USER CODE END 1 */
