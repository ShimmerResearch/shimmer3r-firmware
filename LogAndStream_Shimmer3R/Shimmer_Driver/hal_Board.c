/*
 * Copyright (c) 2016, Shimmer Research, Ltd.
 * All rights reserved
 *
 * Redistribution and use in source and binary forms, with or without
 * modification, are permitted provided that the following conditions are
 * met:
 *
 *    * Redistributions of source code must retain the above copyright
 *      notice, this list of conditions and the following disclaimer.
 *    * Redistributions in binary form must reproduce the above
 *      copyright notice, this list of conditions and the following
 *      disclaimer in the documentation and/or other materials provided
 *      with the distribution.
 *    * Neither the name of Shimmer Research, Ltd. nor the names of its
 *      contributors may be used to endorse or promote products derived
 *      from this software without specific prior written permission.
 *    * You may not use or distribute this Software or any derivative works
 *      in any form for commercial purposes with the exception of commercial
 *      purposes when used in conjunction with Shimmer products purchased
 *      from Shimmer or their designated agent or with permission from
 *      Shimmer.
 *      Examples of commercial purposes would be running business
 *      operations, licensing, leasing, or selling the Software, or
 *      distributing the Software for use with commercial products.
 *
 * THIS SOFTWARE IS PROVIDED BY THE COPYRIGHT HOLDERS AND CONTRIBUTORS
 * "AS IS" AND ANY EXPRESS OR IMPLIED WARRANTIES, INCLUDING, BUT NOT
 * LIMITED TO, THE IMPLIED WARRANTIES OF MERCHANTABILITY AND FITNESS FOR
 * A PARTICULAR PURPOSE ARE DISCLAIMED. IN NO EVENT SHALL THE COPYRIGHT
 * OWNER OR CONTRIBUTORS BE LIABLE FOR ANY DIRECT, INDIRECT, INCIDENTAL,
 * SPECIAL, EXEMPLARY, OR CONSEQUENTIAL DAMAGES (INCLUDING, BUT NOT
 * LIMITED TO, PROCUREMENT OF SUBSTITUTE GOODS OR SERVICES; LOSS OF USE,
 * DATA, OR PROFITS; OR BUSINESS INTERRUPTION) HOWEVER CAUSED AND ON ANY
 * THEORY OF LIABILITY, WHETHER IN CONTRACT, STRICT LIABILITY, OR TORT
 * (INCLUDING NEGLIGENCE OR OTHERWISE) ARISING IN ANY WAY OUT OF THE USE
 * OF THIS SOFTWARE, EVEN IF ADVISED OF THE POSSIBILITY OF SUCH DAMAGE.
 *
 * @author Weibo Pan
 * @date May, 2016
 */

#include "hal_Board.h"
#include "iwdg.h"

#include "stm32u5xx_hal.h"

#if defined(SHIMMER3R)

static uint8_t ledStateLwrRed = 0, ledStateLwrGreen = 0, ledStateLwrBlue = 0;
static uint8_t ledStateUprRed = 0, ledStateUprGreen = 0, ledStateUprBlue = 0;

TIM_HandleTypeDef *htimLwrLedsPtr;
TIM_HandleTypeDef *htimUprLedsPtr;
TIM_HandleTypeDef *htimLedBlinkPtr;

volatile uint8_t sensePwrFlags = 0;

static void updateLedState(led_mode updateMode, uint8_t ledMask);

//https://www.youtube.com/watch?v=GBr6bQ-PzV8
void Board_ledTimersStart(TIM_HandleTypeDef *htimLwrLeds,
    TIM_HandleTypeDef *htimUprLeds,
    TIM_HandleTypeDef *htimLedBlink)
{
  htimLwrLedsPtr = htimLwrLeds;
  htimUprLedsPtr = htimUprLeds;
  htimLedBlinkPtr = htimLedBlink;

  HAL_TIM_PWM_Start(htimLwrLedsPtr, TIM_CHANNEL_1); //Lower Red LED
  HAL_TIM_PWM_Start(htimLwrLedsPtr, TIM_CHANNEL_2); //Lower Green LED
  HAL_TIM_PWM_Start(htimLwrLedsPtr, TIM_CHANNEL_3); //Lower Blue LED

  HAL_TIM_PWM_Start(htimUprLedsPtr, TIM_CHANNEL_1); //Upper Red LED
  HAL_TIM_PWM_Start(htimUprLedsPtr, TIM_CHANNEL_3); //Upper Green LED
  HAL_TIM_PWM_Start(htimUprLedsPtr, TIM_CHANNEL_4); //Upper Blue LED

  startLedBlinkTimer();
}

void Board_ledTimersStop(void)
{
  stopLedBlinkTimer();

  HAL_TIM_PWM_Stop(htimLwrLedsPtr, TIM_CHANNEL_1); //Lower Red LED
  HAL_TIM_PWM_Stop(htimLwrLedsPtr, TIM_CHANNEL_2); //Lower Green LED
  HAL_TIM_PWM_Stop(htimLwrLedsPtr, TIM_CHANNEL_3); //Lower Blue LED

  HAL_TIM_PWM_Stop(htimUprLedsPtr, TIM_CHANNEL_1); //Upper Red LED
  HAL_TIM_PWM_Stop(htimUprLedsPtr, TIM_CHANNEL_3); //Upper Green LED
  HAL_TIM_PWM_Stop(htimUprLedsPtr, TIM_CHANNEL_4); //Upper Blue LED
}

void startLedBlinkTimer(void)
{
  HAL_TIM_Base_Start_IT(htimLedBlinkPtr);
  shimmerStatus.timerBlinkEnabled = 1;
}

void stopLedBlinkTimer(void)
{
  HAL_TIM_Base_Stop(htimLedBlinkPtr);
  shimmerStatus.timerBlinkEnabled = 0;
}

void rgb_led_lwr_color(uint8_t red, uint8_t green, uint8_t blue)
{
  if (htimLwrLedsPtr)
  {
    htimLwrLedsPtr->Instance->CCR1 = red;
    htimLwrLedsPtr->Instance->CCR2 = green;
    htimLwrLedsPtr->Instance->CCR3 = blue;
  }
}

void rgb_led_upr_color(uint8_t red, uint8_t green, uint8_t blue)
{
  if (htimUprLedsPtr)
  {
    htimUprLedsPtr->Instance->CCR1 = red;
    htimUprLedsPtr->Instance->CCR3 = green;
    htimUprLedsPtr->Instance->CCR4 = blue;
  }
}

void Board_ledLwrSetColour(uint32_t ledMask)
{
  ledStateLwrRed = ledMask >> 16;
  ledStateLwrGreen = ledMask >> 8;
  ledStateLwrBlue = ledMask;
  rgb_led_lwr_color(ledStateLwrRed, ledStateLwrGreen, ledStateLwrBlue);
}

void Board_ledLwrSetColourRgb(int16_t red, int16_t green, int16_t blue)
{
  if (red != -1)
  {
    ledStateLwrRed = red;
  }
  if (green != -1)
  {
    ledStateLwrGreen = green;
  }
  if (blue != -1)
  {
    ledStateLwrBlue = blue;
  }
  rgb_led_lwr_color(ledStateLwrRed, ledStateLwrGreen, ledStateLwrBlue);
}

void Board_ledLwrToggleColourRgb(uint32_t ledMask)
{
  if (ledMask & LED_RGB_RED)
  {
    ledStateLwrRed = ledStateLwrRed ? LED_PWM_OFF : LED_PWM_ON;
  }
  if (ledMask & LED_RGB_GREEN)
  {
    ledStateLwrGreen = ledStateLwrGreen ? LED_PWM_OFF : LED_PWM_ON;
  }
  if (ledMask & LED_RGB_BLUE)
  {
    ledStateLwrBlue = ledStateLwrBlue ? LED_PWM_OFF : LED_PWM_ON;
  }
  rgb_led_lwr_color(ledStateLwrRed, ledStateLwrGreen, ledStateLwrBlue);
}

void Board_ledUprSetColour(uint32_t ledMask)
{
  ledStateUprRed = ledMask >> 16;
  ledStateUprGreen = ledMask >> 8;
  ledStateUprBlue = ledMask;
  rgb_led_upr_color(ledStateUprRed, ledStateUprGreen, ledStateUprBlue);
}

void Board_ledUprSetColourRgb(int16_t red, int16_t green, int16_t blue)
{
  if (red != -1)
  {
    ledStateUprRed = red;
  }
  if (green != -1)
  {
    ledStateUprGreen = green;
  }
  if (blue != -1)
  {
    ledStateUprBlue = blue;
  }
  rgb_led_upr_color(ledStateUprRed, ledStateUprGreen, ledStateUprBlue);
}

void Board_ledUprToggleColourRgb(uint32_t ledMask)
{
  if (ledMask & LED_RGB_RED)
  {
    ledStateUprRed = ledStateUprRed ? LED_PWM_OFF : LED_PWM_ON;
  }
  if (ledMask & LED_RGB_GREEN)
  {
    ledStateUprGreen = ledStateUprGreen ? LED_PWM_OFF : LED_PWM_ON;
  }
  if (ledMask & LED_RGB_BLUE)
  {
    ledStateUprBlue = ledStateUprBlue ? LED_PWM_OFF : LED_PWM_ON;
  }
  rgb_led_upr_color(ledStateUprRed, ledStateUprGreen, ledStateUprBlue);
}

static void updateLedState(led_mode updateMode, uint8_t ledMask)
{
  if (updateMode == LED_MODE_OFF || updateMode == LED_MODE_ON)
  {
    uint8_t valueToSet = updateMode == LED_MODE_ON ? LED_PWM_ON : LED_PWM_OFF;

    if (ledMask == LED_ALL)
    {
      ledStateLwrRed = valueToSet;
      ledStateLwrGreen = valueToSet;
      ledStateLwrBlue = valueToSet;
      ledStateUprRed = valueToSet;
      ledStateUprGreen = valueToSet;
      ledStateUprBlue = valueToSet;
    }
    else
    {
      if (ledMask & LED_LWR_RED)
      {
        ledStateLwrRed = valueToSet;
      }
      if (ledMask & LED_LWR_GREEN)
      {
        ledStateLwrGreen = valueToSet;
      }
      if (ledMask & LED_LWR_YELLOW)
      {
        ledStateLwrRed = valueToSet;
        ledStateLwrGreen = valueToSet;
      }
      if (ledMask & LED_UPR_GREEN)
      {
        ledStateUprGreen = valueToSet;
      }
      if (ledMask & LED_UPR_BLUE)
      {
        ledStateUprBlue = valueToSet;
      }
    }
  }
  else if (updateMode == LED_MODE_TOGGLE)
  {
    if (ledMask == LED_ALL)
    {
      ledStateLwrRed = ledStateLwrRed == LED_PWM_ON ? 0 : LED_PWM_ON;
      ledStateLwrGreen = ledStateLwrGreen == LED_PWM_ON ? 0 : LED_PWM_ON;
      ledStateLwrBlue = ledStateLwrBlue == LED_PWM_ON ? 0 : LED_PWM_ON;
      ledStateUprRed = ledStateUprRed == LED_PWM_ON ? 0 : LED_PWM_ON;
      ledStateUprGreen = ledStateUprGreen == LED_PWM_ON ? 0 : LED_PWM_ON;
      ledStateUprBlue = ledStateUprBlue == LED_PWM_ON ? 0 : LED_PWM_ON;
    }
    else
    {
      if (ledMask & LED_LWR_RED)
      {
        ledStateLwrRed = ledStateLwrRed == LED_PWM_ON ? 0 : LED_PWM_ON;
      }
      if (ledMask & LED_LWR_GREEN)
      {
        ledStateLwrGreen = ledStateLwrGreen == LED_PWM_ON ? 0 : LED_PWM_ON;
      }
      if (ledMask & LED_LWR_YELLOW)
      {
        ledStateLwrRed = ledStateLwrRed == LED_PWM_ON ? 0 : LED_PWM_ON;
        ledStateLwrGreen = ledStateLwrGreen == LED_PWM_ON ? 0 : LED_PWM_ON;
      }
      if (ledMask & LED_UPR_GREEN)
      {
        ledStateUprGreen = ledStateUprGreen == LED_PWM_ON ? 0 : LED_PWM_ON;
      }
      if (ledMask & LED_UPR_BLUE)
      {
        ledStateUprBlue = ledStateUprBlue == LED_PWM_ON ? 0 : LED_PWM_ON;
      }
    }
  }
}

uint8_t Board_isLedOnUprBlue(void)
{
  return ledStateUprBlue == LED_PWM_ON ? 1 : 0;
}

uint8_t Board_isLedOnUprGreen(void)
{
  return ledStateUprGreen == LED_PWM_ON ? 1 : 0;
}

#endif

#if defined(SHIMMER3R)
/**
 * @brief  Turn on LEDs.
 * @param  ledMask   Use values defined in HAL_board.h for the LEDs to turn on
 * @return none
 */
void Board_ledOn(uint8_t ledMask)
{
  updateLedState(LED_MODE_ON, ledMask);
  rgb_led_lwr_color(ledStateLwrRed, ledStateLwrGreen, ledStateLwrBlue);
  rgb_led_upr_color(ledStateUprRed, ledStateUprGreen, ledStateUprBlue);
}
#elif if defined(SHIMMER4_SDK)
void Board_ledOn(uint8_t ledMask)
{
  if (ledMask & LED_LWR_RED)
  {
    HAL_GPIO_WritePin(LED_RED_GPIO, LED_RED_PIN, GPIO_PIN_RESET); //red
  }
  if (ledMask & LED_LWR_GREEN)
  {
    HAL_GPIO_WritePin(LED_GR0_GPIO, LED_GR0_PIN, GPIO_PIN_RESET); //green0
  }
  if (ledMask & LED_LWR_YELLOW)
  {
    HAL_GPIO_WritePin(LED_YEL_GPIO, LED_YEL_PIN, GPIO_PIN_RESET); //orange
  }
  if (ledMask & LED_UPR_GREEN)
  {
    HAL_GPIO_WritePin(LED_GR1_GPIO, LED_GR1_PIN, GPIO_PIN_RESET); //green1
  }
  if (ledMask & LED_UPR_BLUE)
  {
    HAL_GPIO_WritePin(LED_BLU_GPIO, LED_BLU_PIN, GPIO_PIN_RESET); //blue
  }
}
#endif

/**
 * @brief  Turn off LEDs
 * @param  ledMask   Use values defined in HAL_board.h for the LEDs to turn off
 * @return none
 */
#if defined(SHIMMER3R)
void Board_ledOff(uint8_t ledMask)
{
  updateLedState(LED_MODE_OFF, ledMask);
  rgb_led_lwr_color(ledStateLwrRed, ledStateLwrGreen, ledStateLwrBlue);
  rgb_led_upr_color(ledStateUprRed, ledStateUprGreen, ledStateUprBlue);
}
#elif if defined(SHIMMER4_SDK)
void Board_ledOff(uint8_t ledMask)
{
  if (ledMask & LED_LWR_RED)
  {
    HAL_GPIO_WritePin(LED_RED_GPIO, LED_RED_PIN, GPIO_PIN_SET); //red
  }
  if (ledMask & LED_LWR_GREEN)
  {
    HAL_GPIO_WritePin(LED_GR0_GPIO, LED_GR0_PIN, GPIO_PIN_SET); //green0
  }
  if (ledMask & LED_LWR_YELLOW)
  {
    HAL_GPIO_WritePin(LED_YEL_GPIO, LED_YEL_PIN, GPIO_PIN_SET); //orange
  }
  if (ledMask & LED_UPR_GREEN)
  {
    HAL_GPIO_WritePin(LED_GR1_GPIO, LED_GR1_PIN, GPIO_PIN_SET); //green1
  }
  if (ledMask & LED_UPR_BLUE)
  {
    HAL_GPIO_WritePin(LED_BLU_GPIO, LED_BLU_PIN, GPIO_PIN_SET); //blue
  }
}
#endif

/**
 * @brief  Toggle LEDs
 * @param  ledMask   Use values defined in HAL_board.h for the LEDs to toggle
 * @return none
 */
#if defined(SHIMMER3R)
void Board_ledToggle(uint8_t ledMask)
{
  updateLedState(LED_MODE_TOGGLE, ledMask);
  rgb_led_lwr_color(ledStateLwrRed, ledStateLwrGreen, ledStateLwrBlue);
  rgb_led_upr_color(ledStateUprRed, ledStateUprGreen, ledStateUprBlue);
}
#elif if defined(SHIMMER4_SDK)
void Board_ledToggle(uint8_t ledMask)
{
  if (ledMask & LED_LWR_RED)
  {
    HAL_GPIO_TogglePin(LED_RED_GPIO, LED_RED_PIN); //red
  }
  if (ledMask & LED_LWR_GREEN)
  {
    HAL_GPIO_TogglePin(LED_GR0_GPIO, LED_GR0_PIN); //green0
  }
  if (ledMask & LED_LWR_YELLOW)
  {
    HAL_GPIO_TogglePin(LED_YEL_GPIO, LED_YEL_PIN); //orange
  }
  if (ledMask & LED_UPR_GREEN)
  {
    HAL_GPIO_TogglePin(LED_GR1_GPIO, LED_GR1_PIN); //green1
  }
  if (ledMask & LED_UPR_BLUE)
  {
    HAL_GPIO_TogglePin(LED_BLU_GPIO, LED_BLU_PIN); //blue
  }
}
#endif

/**
 * @brief  SD power cycle
 * @param  none
 * @return none
 */
void Board_sdPowerCycle(uint8_t dockAccessToSd)
{
  HAL_Delay(120);
  Board_setSdPower(0);
  Board_setDockAccessToSd(dockAccessToSd);
  HAL_Delay(120);
  Board_setSdPower(1);
}

/**
 * @brief  SD control to PC side
 * @param  none
 * @return none
 */
void Board_sd2Pc(void)
{
  /* Ensure the dock sees "no card" during the entire handover.
   *
   * This is critical for the USB→Dock transition: during USB ownership
   * the MCU was driving the SDMMC1 bus and the dock's USB-SD bridge
   * saw DETECT_N asserted LOW the whole time.  The bridge only probes
   * SD when CD goes LOW, so without a HIGH→LOW edge here it will keep
   * showing stale / no media to the host PC.  A physical undock→redock
   * works by accident today because the bridge loses its connection to
   * the shimmer-side CD signal at the dock connector during undock. */
  Board_dockDetectN(DOCK_CARD_NOT_PRESENT);

  /* Cleanly release SD from MCU side before power/route changes */
  ShimSd_mount(SD_UNMOUNT); /* Unmount FS while MCU still owns the bus */

  /* Only tear down SDMMC1 if it was actually in use (USBX MSC path or
   * MCU-side FATFS).  On a truly fresh dock-only boot hsd1.Instance is
   * still NULL and there is nothing to abort. */
  if (hsd1.Instance != NULL)
  {
    HAL_SD_Abort(&hsd1);
    mmc1DeInit();
    hsd1.Instance = NULL;
  }

  /* Power cycle the SD and hand bus control to the dock/PC side */
  Board_sdPowerCycle(1); /* setDockAccessToSd(1) inside power cycle */

  /* Give the USB-SD bridge time to see power on the card before we
   * assert CD so the bridge's enumeration starts from a stable bus. */
  HAL_Delay(SD_PC_STABILIZE_MS);

  /* Now generate the HIGH→LOW edge on DETECT_N the dock's USB-SD
   * bridge uses as its "card inserted" trigger.  On non-SR48_6_0 this
   * drives PC5 (DETECT_N); on SR48_6_0 it drives PB1 (re-purposed
   * DOCK_DETECT).  See Board_dockDetectN() for routing details. */
  Board_dockDetectN(DOCK_CARD_PRESENT);
}

/**
 * @brief  SD control to MCU side
 * @param  none
 * @return none
 */
void Board_sd2Mcu(void)
{
  /* Setup pin to indicate SD not ready for dock access */
  Board_dockDetectN(DOCK_CARD_NOT_PRESENT);

  /* Clears any lingering FatFs work area, BPB/cache, and “mounted” flags if a prior path failed to unmount. */
  ShimSd_mount(SD_UNMOUNT);

  if (hsd1.Instance != NULL)
  {
    HAL_SD_Abort(&hsd1);
    mmc1DeInit(); /* Reset HAL state and disable interrupts */
    hsd1.Instance = NULL;
  }

  /* 3. HARDWARE RESET (Force the SDMMC1 registers to default) */
  __HAL_RCC_SDMMC1_FORCE_RESET();
  HAL_Delay(2);
  __HAL_RCC_SDMMC1_RELEASE_RESET();

  /* Power cycle the SD card with access to MCU */
  Board_sdPowerCycle(0);

  /* Allow time for SD card to stabilize */
  HAL_Delay(SD_MCU_STABILIZE_MS);

  /* DEV-699: the HAL's card power-up (SD_PowerON) can retry for tens of
   * seconds with a card that never finishes it, longer than the watchdog's
   * 10 s, and during start-up close to the boot stage's 65 s. Bracketed, so
   * such a card costs a stall, as it did before the watchdog, not a reset
   * or a counted start; but for 90 s at most (about twice the HAL's worst
   * case), so a set-up that never returns is still reset. */
  Watchdog_longOperationBeginFor(90U);

  /* Initialize SD card peripheral */
  MX_SDMMC1_SD_Init();

#if USE_FATFS
  /* Initialize file system driver */
  MX_FATFS_Init();
#endif

  /* Mount SD card */
  ShimSd_mount(SD_MOUNT);

  Watchdog_longOperationEnd();

#if defined(SHIMMER3R)
  shimmerStatus.sdOwner = SD_OWNER_MCU;
#endif
}

/***************************************************************************/
/**
 * @brief  SD power on/off, toggling pin SW_FLASH
 * @param  power_on
 * @return none
 ******************************************************************************/
void Board_setSdPower(uint8_t state)
{
  Board_SW_FLASH(state);
  shimmerStatus.sdPowerOn = state;
}

void Board_setDockAccessToSd(uint8_t mcu0dock1)
{
  Board_sdMcu0Dock1(mcu0dock1);
  shimmerStatus.sdMcu0Pc1 = mcu0dock1;
}

/**
 * use while loop to do delay microseconds
 */
uint32_t multiplier;

void Board_delayMicrosInit(void)
{
  /* While loop takes 2 cycles */
  /* For 1 us delay, we need to divide with 2M */
  multiplier = HAL_RCC_GetSysClockFreq() / 2000000; //HAL_RCC_GetSysClockFreq? HAL_RCC_GetHCLKFreq?
}

void Board_delayMicros(uint32_t micros)
{
  /* Multiply micros with multipler */
  /* Substract 10 */
  micros = (micros * multiplier - 10);
  /* 4 cycles for one loop */
  while (micros--)
    ;
}

#if defined(SHIMMER3R)
void Board_enableSensingPower(sense_pwr_flg_t flag, uint8_t state)
{
  uint8_t originalState = sensePwrFlags;
  if (state)
  {
    sensePwrFlags |= flag;
  }
  else
  {
    sensePwrFlags &= ~flag;
  }

  /* take action if state has changed */
  if ((originalState == 0 && sensePwrFlags != 0)
      || (originalState != 0 && sensePwrFlags == 0))
  {
    Board_SW_PV_SENSE(state);
    Board_SW_PV_SENSE_IO(state);

    //delay to allow voltage to settle after turning on ADC & IMUs etc.
    if (state)
    {
      HAL_Delay(50); //Arbitrary delay to allow chips to power up
    }
    /* TODO can't call HAL_Delay from interrupt (i.e. battery voltage ADC callback) so commenting this out until we decide if it's needed */
    //else
    //{
    //  HAL_Delay(210); //ADXL371 needs 200ms to power down. No harm for other chips.
    //}
  }
}
#endif

void Board_setExpansionBrdPower(uint8_t state)
{
  //ExG is handled in SPI stop sensing.

  gConfigBytes *configBytes = ShimConfig_getStoredConfig();
  if (ShimBrd_isExpBrdId(EXP_BRD_GSR_UNIFIED) || ShimBrd_isExpBrdId(EXP_BRD_BR_AMP_UNIFIED)
      || ShimBrd_isExpBrdId(EXP_BRD_PROTO3_DELUXE))
  {
    if (ShimBrd_isExpBrdId(EXP_BRD_GSR_UNIFIED))
    {
#if SUPPORT_SR48_6_0
      if (configBytes->chEnGsr && ShimBrd_isBoardSr48_6_0())
      {
        Board_SR48_6_0_SW_GSR(0);
      }
#endif
      Board_SW_PPG_POWER(state);
    }
    else if (ShimBrd_isExpBrdId(EXP_BRD_BR_AMP_UNIFIED))
    {
      if (configBytes->chEnBridgeAmp)
      {
        Board_SW_BRIDGE_AMP_PWR(state);
      }
      if (configBytes->chEnIntADC3)
      {
        Board_SW_VOLTAGE_DIVIDER_PWR(state);
      }
    }
    else if (ShimBrd_isExpBrdId(EXP_BRD_PROTO3_DELUXE))
    {
      Board_SW_PROTO3_DELUXE_PWR(state);
    }
    shimmerStatus.pinPvExt = state;
  }
}

uint8_t Board_isBtnPressed(void)
{
  return USER_BTN_PRESSED;
}

uint8_t Board_isSdInserted(void)
{
  return BOARD_IS_SD_INSERTED;
}

uint8_t Board_isDocked(void)
{
#if SUPPORT_SR48_6_0
  if (ShimBrd_isBoardSr48_6_0())
  {
    /* SR48-6-0 patch for dock detection - start */
    /* Re-purposing SR48-6-0 BOOT0/USER button interrupt for dock detection*/
    return HAL_GPIO_ReadPin(SR48_6_0_BOOT0_USER_BTN_GPIO_Port, SR48_6_0_BOOT0_USER_BTN_Pin)
        == GPIO_PIN_SET;
    /* SR48-6-0 patch for dock detection - end */
  }
  else
  {
    return HAL_GPIO_ReadPin(DOCK_DETECT_GPIO_Port, DOCK_DETECT_Pin) == GPIO_PIN_SET;
  }
#else  //SUPPORT_SR48_6_0
  return HAL_GPIO_ReadPin(DOCK_DETECT_GPIO_Port, DOCK_DETECT_Pin) == GPIO_PIN_SET;
#endif //SUPPORT_SR48_6_0
}

bool Board_isUsbPluggedIn(void)
{
  return HAL_GPIO_ReadPin(USB_VBUS_GPIO_Port, USB_VBUS_Pin) == GPIO_PIN_SET;
}

/*
 * Drive the active-low card-detect line going to the dock's USB-SD bridge.
 *
 *   state = 0  →  line LOW  (card present, asserted)
 *   state = 1  →  line HIGH (card absent / dock sees "no media")
 *
 * Routing depends on board revision:
 *   - Standard Shimmer3R: DETECT_N_Pin (PC5, configured as output in gpio.c)
 *     is the dock's card-detect input.  DOCK_DETECT_Pin (PB1) is the
 *     shimmer's input for sensing whether it is docked and must NOT be
 *     driven.
 *   - SR48_6_0 prototype: no PC5 net is wired; gpio.c deinits DETECT_N_Pin
 *     and re-purposes DOCK_DETECT_Pin (PB1) as an output driving the
 *     dock's card-detect input.
 *
 * Historically a macro wrote to DOCK_DETECT_Pin unconditionally, which on
 * standard boards is a no-op (pin is input).  That meant the dock's USB-SD
 * bridge never saw a CD edge on a soft USB→Dock handover – it only saw the
 * pin as LOW from power-on.  Boot-docked and physical undock→redock work
 * because the bridge is either freshly powered-up or mechanically
 * disconnected from the CD net in those scenarios; software handovers
 * require a true HIGH→LOW edge on the dock-side CD signal.
 */
void Board_dockDetectN(uint8_t state)
{
  const GPIO_PinState level = state ? GPIO_PIN_SET : GPIO_PIN_RESET;

#if SUPPORT_SR48_6_0
  if (ShimBrd_isBoardSr48_6_0())
  {
    /* SR48_6_0 re-purposes PB1 as the dock CD output. */
    HAL_GPIO_WritePin(DOCK_DETECT_GPIO_Port, DOCK_DETECT_Pin, level);
    return;
  }
#endif

  /* Standard Shimmer3R: dock CD is PC5 (DETECT_N). */
  HAL_GPIO_WritePin(DETECT_N_GPIO_Port, DETECT_N_Pin, level);
}

void Board_setMicPower(uint8_t state)
{
  Board_SW_MIC(state);
  shimmerStatus.pinPvMic = state;
}
