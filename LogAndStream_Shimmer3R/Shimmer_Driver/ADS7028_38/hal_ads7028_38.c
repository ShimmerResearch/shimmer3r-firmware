/**
 * \copyright Copyright (C) 2019-2021 Texas Instruments Incorporated - http://www.ti.com/
 *
 *  Redistribution and use in source and binary forms, with or without
 *  modification, are permitted provided that the following conditions
 *  are met:
 *
 *    Redistributions of source code must retain the above copyright
 *    notice, this list of conditions and the following disclaimer.
 *
 *    Redistributions in binary form must reproduce the above copyright
 *    notice, this list of conditions and the following disclaimer in the
 *    documentation and/or other materials provided with the
 *    distribution.
 *
 *    Neither the name of Texas Instruments Incorporated nor the names of
 *    its contributors may be used to endorse or promote products derived
 *    from this software without specific prior written permission.
 *
 *  THIS SOFTWARE IS PROVIDED BY THE COPYRIGHT HOLDERS AND CONTRIBUTORS
 *  "AS IS" AND ANY EXPRESS OR IMPLIED WARRANTIES, INCLUDING, BUT NOT
 *  LIMITED TO, THE IMPLIED WARRANTIES OF MERCHANTABILITY AND FITNESS FOR
 *  A PARTICULAR PURPOSE ARE DISCLAIMED. IN NO EVENT SHALL THE COPYRIGHT
 *  OWNER OR CONTRIBUTORS BE LIABLE FOR ANY DIRECT, INDIRECT, INCIDENTAL,
 *  SPECIAL, EXEMPLARY, OR CONSEQUENTIAL DAMAGES (INCLUDING, BUT NOT
 *  LIMITED TO, PROCUREMENT OF SUBSTITUTE GOODS OR SERVICES; LOSS OF USE,
 *  DATA, OR PROFITS; OR BUSINESS INTERRUPTION) HOWEVER CAUSED AND ON ANY
 *  THEORY OF LIABILITY, WHETHER IN CONTRACT, STRICT LIABILITY, OR TORT
 *  (INCLUDING NEGLIGENCE OR OTHERWISE) ARISING IN ANY WAY OUT OF THE USE
 *  OF THIS SOFTWARE, EVEN IF ADVISED OF THE POSSIBILITY OF SUCH DAMAGE.
 *
 *  Source:
 *  "https://github.com/TexasInstruments/precision-adc-examples/tree/main
 *  /devices/ads7038"
 *
 *  modified by: Ramesh Chhetri
 */

#include <ADS7028_38/hal_ads7028_38.h>

//****************************************************************************
//
// Internal function prototypes
//
//****************************************************************************

#if defined(MSP432E401Y)
static void initGPIO(void);
static void initSPI(void);
static void initTIMER(void);
void TIMER0IntHandler(void);
#else
#include "gpio.h"
#include "hal_adc.h"
#include "stm32u5xx_hal.h"

//TODO try to get manual mode working
#define USE_MANUAL_MODE_FOR_FACTORY_TEST 0

#define nCS_PORT                         (CS_ADS7028_GPIO_Port)
#define nCS_PIN                          (CS_ADS7028_Pin)
#define SENSOR_BUS                       hspi1
#endif

uint8_t *dataADC = 0;

HAL_StatusTypeDef status = HAL_OK;

//****************************************************************************
//
// Function Definitions
//
//****************************************************************************
#if defined(MSP432E401Y)
//*****************************************************************************
//
//!\brief  Initializes MCU peripherals for interfacing with the ADC.
//!
//!\fn void InitADC(void)
//!
//!\return None.
//
//*****************************************************************************
void initAdcPeripherals(void)
{
  //Initialize GPIOs pins used by ADC
  initGPIO();

  //Initialize SPI peripheral used by ADC
  initSPI();

  //Initialize timer peripheral used by ADC
  initTIMER();
}

//*****************************************************************************
//
//!\brief  Configures the MCU's GPIO pins that interface with the ADC.
//!
//!\fn static void InitGPIO(void)
//!
//!\return None.
//
//*****************************************************************************
static void initGPIO(void)
{
  /* --- INSERT YOUR CODE HERE --- */
  //NOTE: Not all hardware implementations may control each of these pins...

  //Enable the clock to the GPIO Port M and wait for it to be ready
  MAP_SysCtlPeripheralEnable(SYSCTL_PERIPH_GPIOM);
  while (!(SysCtlPeripheralReady(SYSCTL_PERIPH_GPIOM)))
    ;

  //Configure the GPIO for 'nCS' as output and set high
  MAP_GPIOPinTypeGPIOOutput(nCS_PORT, nCS_PIN);
  MAP_GPIOPinWrite(nCS_PORT, nCS_PIN, nCS_PIN);
}

//*****************************************************************************
//
//!\brief  Configures the MCU's SPI peripheral, for interfacing with the ADC.
//!
//!\fn static void InitSPI(void)
//!
//!\return None.
//
//*****************************************************************************
static void initSPI(void)
{
  /* --- INSERT YOUR CODE HERE ---
   * NOTE: The ADS7038 by default operates in SPI mode 0 (CPOL = 0, CPHA = 0).
   */

  //Enable the clock to SSI3 module
  MAP_SysCtlPeripheralEnable(SYSCTL_PERIPH_SSI3);
  while (!(MAP_SysCtlPeripheralReady(SYSCTL_PERIPH_SSI3)))
  {
  }

  //Enable clocks to GPIO Port Q
  MAP_SysCtlPeripheralEnable(SYSCTL_PERIPH_GPIOQ);
  while (!(MAP_SysCtlPeripheralReady(SYSCTL_PERIPH_GPIOQ)))
  {
  }

  //Configure the SSI3 peripheral pins PQ0, PQ2 & PQ3. For nCS, the default FSS
  //pin PQ1 is not used, instead PM7 is used.
  MAP_GPIOPinConfigure(GPIO_PQ0_SSI3CLK);
  MAP_GPIOPinConfigure(GPIO_PQ2_SSI3XDAT0);
  MAP_GPIOPinConfigure(GPIO_PQ3_SSI3XDAT1);
  MAP_GPIOPinTypeSSI(GPIO_PORTQ_BASE, (GPIO_PIN_0 | GPIO_PIN_2 | GPIO_PIN_3));

  //Increasing the drive strength to support higher-frequencies on SCLK
  MAP_GPIOPadConfigSet(GPIO_PORTQ_BASE, (GPIO_PIN_0 | GPIO_PIN_2 | GPIO_PIN_3),
      GPIO_STRENGTH_4MA, GPIO_PIN_TYPE_STD);

  //Configure: SPI MODE 1, 5 MHz SCLK, 8-bits per frame
  MAP_SSIConfigSetExpClk(SSI_BASE_ADDR, SYSTEM_CLOCK_HZ, SSI_FRF_MOTO_MODE_0,
      SSI_MODE_MASTER, 5000000, 8);

  //Enable the SSI3 module
  MAP_SSIEnable(SSI_BASE_ADDR);

  //Remove residual data from the SSI3 FIFO (if any).
  //NOTE: The SSIDataGetNonBlocking() function returns "true" when data
  //is returned, and "false" when no there is no more data to read.
  uint32_t junk;
  while (MAP_SSIDataGetNonBlocking(SSI_BASE_ADDR, &junk))
    ;
}

//*****************************************************************************
//
//!Enables the MCU's TIMER to control ADC conversions.
//!
//!\fn static void initTIMER(void)
//!
//!\return None.
//
//*****************************************************************************
static void initTIMER(void)
{
  /* --- INSERT YOUR CODE HERE --- */

  //Enable timer peripheral
  SysCtlPeripheralEnable(SYSCTL_PERIPH_TIMER0);
  while (!SysCtlPeripheralReady(SYSCTL_PERIPH_TIMER0))
  {
  }

  //Enable interrupts
  IntMasterEnable();
  IntRegister(INT_TIMER0A, TIMER0IntHandler);
  IntEnable(INT_TIMER0A);
}
#endif

//*****************************************************************************
//
//!\brief  Sends SPI byte array on MOSI pin and captures MISO data to a byte array.
//!
//!\fn void spiSendReceiveArray(const uint8_t dataTx[], uint8_t dataRx[], const uint8_t byteLength)
//!
//!\param dataTx[] byte array of SPI data to send on MOSI.
//!
//!\param dataRx[] byte array of SPI data captured on MISO.
//!
//!\param byteLength number of bytes to send & receive.
//!
//!NOTE: Make sure 'dataTx[]' and 'dataRx[]' contain at least as many bytes of data,
//!as indicated by 'byteLength'.
//!
//!\return None.
//
//*****************************************************************************
//void spiSendReceiveArray(const uint8_t dataTx[], uint8_t dataRx[], const uint8_t byteLength)
HAL_StatusTypeDef spiSendReceiveArray(const uint8_t *dataTx, uint8_t *dataRx, const uint8_t byteLength)
{
  /*  --- INSERT YOUR CODE HERE ---
   *
   *  This function should send and receive multiple bytes over the SPI.
   *
   *  A typical SPI send/receive sequence may look like the following:
   *  1) Make sure SPI receive buffer is empty
   *  2) Set the /CS pin low (if controlled by GPIO)
   *  3) Send command bytes to SPI transmit buffer
   *  4) Wait for SPI receive interrupt
   *  5) Retrieve data from SPI receive buffer
   *  6) Set the /CS pin high (if controlled by GPIO)
   */

  //Require that dataTx and dataRx are not NULL pointers
  assert(dataTx && dataRx);

  //Set the nCS pin LOW
  ads7028_setCS(LOW);

#if defined(MSP432E401Y)
  //Send all dataTx[] bytes on MOSI, and capture all MISO bytes in dataRx[]
  int i;
  for (i = 0; i < byteLength; i++)
  {
    dataRx[i] = spiSendReceiveByte(dataTx[i]);
  }
#else
  status = HAL_SPI_TransmitReceive(&SENSOR_BUS, dataTx, dataRx, byteLength, 1000);
#endif

  //Set the nCS pin HIGH
  ads7028_setCS(HIGH);

  return status;
}

#if defined(MSP432E401Y)
//*****************************************************************************
//
//!\brief  Sends SPI byte on MOSI pin and captures MISO return byte value.
//!
//!\fn uint8_t spiSendReceiveByte(const uint8_t dataTx)
//!
//!\param dataTx data byte to send on MOSI pin.
//!
//!NOTE: This function is called by spiSendReceiveArray(). If it is called
//!directly, then the /CS pin must also be directly controlled.
//!
//!\return Captured MISO response byte.
//
//*****************************************************************************
uint8_t spiSendReceiveByte(const uint8_t dataTx)
{
  /*  --- INSERT YOUR CODE HERE ---
   *  This function should send and receive single bytes over the SPI.
   *  NOTE: This function does not control the /CS pin to allow for
   *  more programming flexibility.
   */

  //
  // Remove any residual or old data from the receive FIFO
  //
  uint32_t junk;
  while (SSIDataGetNonBlocking(SSI_BASE_ADDR, &junk))
    ;

  //
  // SSI TX & RX
  //
  uint8_t dataRx;
  MAP_SSIDataPut(SSI_BASE_ADDR, (uint32_t) dataTx);
  MAP_SSIDataGet(SSI_BASE_ADDR, (uint32_t *) &dataRx);

  return dataRx;
}
#endif

//*****************************************************************************
//
//!Initializes timer to interrupt at specified frequency
//!
//!\fn void startTimer(uint32_t timerFreqHz)
//!\param timerFreqHz interrupt frequency in units of Hz (or SPS)
//!
//!\return None.
//
//*****************************************************************************
void startTimer(uint32_t timerFreqHz)
{
#if defined(MSP432E401Y)
  //Configure full-width periodic timer and count time
  TimerConfigure(TIMER0_BASE, TIMER_CFG_PERIODIC);
  TimerLoadSet(TIMER0_BASE, TIMER_A, SYSTEM_CLOCK_HZ / timerFreqHz);

  //Enable timer interrupt
  TimerIntEnable(TIMER0_BASE, TIMER_TIMA_TIMEOUT);

  //Enable the timer
  TimerEnable(TIMER0_BASE, TIMER_A);
#else
  //TODO decide how to handle timer configuration for STM32 if needed
  //HAL_Delay(1);
  //TIMER0IntHandler();
#endif
}

//*****************************************************************************
//
//!Disables the timer
//!
//!\fn void stopTimer(void)
//!
//!\return None.
//
//*****************************************************************************
void stopTimer(void)
{
#if defined(MSP432E401Y)
  //Disable and clear timer interrupts
  TimerIntDisable(TIMER0_BASE, TIMER_TIMA_TIMEOUT);
  TimerIntClear(TIMER0_BASE, TIMER_TIMA_TIMEOUT);

  //Disable the timer
  TimerDisable(TIMER0_BASE, TIMER_A);
#else
  //TODO decide how to handle timer configuration for STM32 if needed
#endif
}

//*****************************************************************************
//
// The interrupt handler for the timer interrupt.
//
//*****************************************************************************
void TIMER0IntHandler(void)
{
#if defined(MSP432E401Y)
  //Clear the timer interrupt
  MAP_TimerIntClear(TIMER0_BASE, TIMER_TIMA_TIMEOUT);
#else
  //TODO decide how to handle timer configuration for STM32 if needed
#endif

  //Array to store ADC conversion results
  uint8_t data[4] = { 0 };

  //Start conversion
  ads7028_setCS(HIGH);

  //Wait for conversion to complete
  //IMPORTANT: This delay will need to be modified if averaging is enabled!
  delay_us(3);

  //Read data
  readData(data);
}

//****************************************************************************
//
// GPIO helper functions
//
//****************************************************************************

//*****************************************************************************
//
//!\brief  Reads that current state of the /CS GPIO pin.
//!
//!\fn bool getCS(void)
//!
//!\return boolean ('true' if /CS is high, 'false' if /CS is low).
//
//*****************************************************************************
bool getCS(void)
{
  /* --- INSERT YOUR CODE HERE --- */
#if defined(MSP432E401Y)
  return (bool) GPIOPinRead(nCS_PORT, nCS_PIN);
#else
  return (bool) HAL_GPIO_ReadPin(nCS_PORT, nCS_PIN);
#endif
}

//*****************************************************************************
//
//!\brief  Controls the state of the /CS GPIO pin.
//!
//!\fn void setCS(const bool state)
//!
//!\param state boolean indicating which state to set the /CS pin (0=low, 1=high)
//!
//!NOTE: The 'HIGH' and 'LOW' macros defined in hal.h can be passed to this
//!function for the 'state' parameter value.
//!
//!\return None.
//
//*****************************************************************************
void ads7028_setCS(const bool state)
{
  /* --- INSERT YOUR CODE HERE --- */

#if defined(MSP432E401Y)
  //t(QUIET) delay
  if (state)
  {
    SysCtlDelay(2);
  }

  uint8_t value = (uint8_t) (state ? nCS_PIN : 0);
  MAP_GPIOPinWrite(nCS_PORT, nCS_PIN, value);

  //delay
  if (!state)
  {
    SysCtlDelay(2);
  }
#else
  //TODO decide delay time based on example above
  //HAL_Delay(1); //Arbitrary delay
  GPIO_PinState value = (state ? GPIO_PIN_SET : GPIO_PIN_RESET);
  HAL_GPIO_WritePin(nCS_PORT, nCS_PIN, value);
  //TODO decide delay time based on example above
  //HAL_Delay(1); //Arbitrary delay
#endif
}

//****************************************************************************
//
// Timing functions
//
//****************************************************************************

//*****************************************************************************
//
//!\brief  Provides a timing delay with 'ms' resolution.
//!
//!\fn void delay_ms(const uint32_t delay_time_ms)
//!
//!\param delay_time_ms is the number of milliseconds to delay.
//!
//!\return None.
//
//*****************************************************************************
void delay_ms(const uint32_t delay_time_ms)
{
  /* --- INSERT YOUR CODE HERE --- */

#if defined(MSP432E401Y)
  const uint32_t cycles_per_loop = 3;
  MAP_SysCtlDelay(delay_time_ms * SYSTEM_CLOCK_HZ / (cycles_per_loop * 1000u));
#else
  HAL_Delay(delay_time_ms);
#endif
}

//*****************************************************************************
//
//!\brief  Provides a timing delay with 'us' resolution.
//!
//!\fn void delay_us(const uint32_t delay_time_us)
//!
//!\param delay_time_us is the number of microseconds to delay.
//!
//!\return None.
//
//*****************************************************************************
/*void delay_us(const uint32_t delay_time_us)
{
   --- INSERT YOUR CODE HERE ---

#if defined(MSP432E401Y)
  const uint32_t cycles_per_loop = 3;
  MAP_SysCtlDelay(delay_time_us * SYSTEM_CLOCK_HZ / (cycles_per_loop * 1000u));
#else
  //TODO currently limited to millisecond timer
  HAL_Delay(1);
#endif
}*/

//*****************************************************************************
// Shimmer code start
// TODO decide where to put this
//*****************************************************************************

//*****************************************************************************
//
//!\brief  Factory test of the ADS7028 (S3R_TEST_0015, DEV-1867).
//!
//!Reading a register only proves the digital side works. A chip whose AVDD pin
//!is open still answers, powered through its other pins, and its readings are
//!wrong because AVDD is also the ADC's reference. So after detecting the chip,
//!convert the battery channel, which the MCU measures too, and compare them.
//!The chip must also hold its power and settings while that runs.
//!
//!The caller must already have the sensing power on and SPI1 initialised.
//!
//!\param details receives the measurements, all zero if the chip isn't detected.
//!
//!\return SELF_TEST_PASS, SELF_TEST_FAIL_CHIP_DETECTION or
//!SELF_TEST_FAIL_SIGNAL_ISSUE.
//
//*****************************************************************************
self_test_result_t ads7028_factoryTest(ads7028_test_details_t *details)
{
  uint8_t retVal = 0, sysStatus = 0, chSel = 0;
  uint32_t adcSum = 0, mcuSum = 0, numPairs = 0;

  memset(details, 0, sizeof(*details));

  /* BOR (bit 0) is set by a power-up and is cleared below, so it only reads 1 if
   * the chip was powered off since the last test. Leave it out of the check. */
  retVal = readSingleRegister(SYSTEM_STATUS_ADDRESS, &sysStatus);
  if (retVal != HAL_OK
      || (sysStatus | SYSTEM_STATUS_BOR_MASK) != (SYSTEM_STATUS_DEFAULT | SYSTEM_STATUS_BOR_MASK))
  {
    return SELF_TEST_FAIL_CHIP_DETECTION;
  }

  //Write 1 to clear BOR. It comes back on its own if the supply drops out.
  writeSingleRegister(SYSTEM_STATUS_ADDRESS, SYSTEM_STATUS_BOR_MASK);

  configureAutoSequenceChannel(1 << ADS7028_VBATT);
  writeSingleRegister(SEQUENCE_CFG_ADDRESS,
      SEQUENCE_CFG_SEQ_MODE_AUTO_SEQ | SEQUENCE_CFG_SEQ_START_ENABLED);

  /* Take the two ADCs' readings in pairs, so that a battery voltage that moves
   * (charging, or no battery fitted) moves both. A pair is left out if the MCU
   * can't take its half, which happens when a routine battery read is underway. */
  for (uint8_t i = 0; i < TEST_ADS7028_VBATT_NUM_READINGS; i++)
  {
    uint8_t data[2] = { 0 };
    uint16_t mcuCounts = 0;

    delay_ms(TEST_ADS7028_VBATT_READING_INTERVAL_MS);

    if (readBattCountsBlocking(&mcuCounts) != HAL_OK)
    {
      continue;
    }

    /* The end of each read starts the next conversion, so what is waiting was
     * converted an interval ago. Discard it and read the one that triggers. */
    (void) readDataAutoSeq(data);
    delay_us(3); //wait for conversion to complete
    adcSum += ((uint16_t) readDataAutoSeq(data)) & 0x0FFF;
    mcuSum += mcuCounts;
    numPairs++;
  }

  stopAds7028Conversions();

  retVal = readSingleRegister(SYSTEM_STATUS_ADDRESS, &sysStatus);
  retVal |= readSingleRegister(AUTO_SEQ_CHSEL_ADDRESS, &chSel);
  details->powerLost = (retVal != HAL_OK || (sysStatus & SYSTEM_STATUS_BOR_MASK)
      || chSel != (1 << ADS7028_VBATT));

  configureAutoSequenceChannel(AUTO_SEQ_CHSEL_DEFAULT);

  if (numPairs > 0)
  {
    //Both are 12-bit readings of half the battery voltage, against the same rail
    details->adcBattMv = (adcSum * VREF_EXTERNAL_SUPPLY_MV * 2) / (4095 * numPairs);
    details->mcuBattMv = (mcuSum * VREF_EXTERNAL_SUPPLY_MV * 2) / (4095 * numPairs);
  }

  uint32_t difference = adcSum > mcuSum ? adcSum - mcuSum : mcuSum - adcSum;
  if (details->powerLost || mcuSum == 0 || difference * 100 > mcuSum * TEST_TOLERANCE_ADS7028_VBATT_PERCENT)
  {
    return SELF_TEST_FAIL_SIGNAL_ISSUE;
  }
  return SELF_TEST_PASS;
}

//*****************************************************************************
//
//!\brief  To enable/diasble GPIO_ADC_INT_EXP2/GPIO2 in ADS7028
//!
//!\fn void swI2C4PpgOnAds7028(uint8_t state)
//!
//!\param state: 1/0 to enable/disable
//!
//!\return None.
//
//*****************************************************************************
void ads7028_swI2C4PpgOn(uint8_t state)
{
  if (state)
  {
    setRegisterBits(PIN_CFG_ADDRESS, PIN_CFG_PIN_CFG_CH2_GPIO);
    setRegisterBits(GPIO_CFG_ADDRESS, GPIO_CFG_GPIO_CFG_CH2_DIGITAL_OUTPUT);
    setRegisterBits(GPO_OUTPUT_VALUE_ADDRESS, GPO_OUTPUT_VALUE_GPO_OUTPUT_VALUE_CH2_LOW);
  }
  else
  {
    setRegisterBits(GPO_OUTPUT_VALUE_ADDRESS, GPO_OUTPUT_VALUE_GPO_OUTPUT_VALUE_CH2_HIGH);
    setRegisterBits(PIN_CFG_ADDRESS, PIN_CFG_PIN_CFG_CH2_ANALOG_INPUT);
  }
}

HAL_StatusTypeDef ads7028_dataGetDma(uint8_t *dataRx)
{
  HAL_StatusTypeDef returnedStatus = HAL_OK;
  returnedStatus = readDataDmaAutoSeq(dataRx, &SENSOR_BUS);

  return returnedStatus;
}

void configureAutoSequenceChannel(uint8_t ChannelIDs)
{
  writeSingleRegister(AUTO_SEQ_CHSEL_ADDRESS, ChannelIDs); //select channels for auto-sequencing
}

bool ads7028_areAnyChannelsEnabled(void)
{
  return spiAdc.sensorLen > 0;
}

void ads7028_factoryTestGsrInit(void)
{
  /* If PPG is not controlling the ADS7028 via I2C, we need to initialize SPI1 here */
  if (!ShimBrd_isI2cOnPPGControlledByAdcChip())
  {
    MX_SPI1_Init();
  }

#if USE_MANUAL_MODE_FOR_FACTORY_TEST
  //GSR channel
  uint8_t channelID = CHANNEL_SEL_MANUAL_CHID_3;

  //Select manual mode
  writeSingleRegister(SEQUENCE_CFG_ADDRESS, SEQUENCE_CFG_SEQ_MODE_MANUAL);

  //Configure pin as analog input
  setChannelAsAnalogInput(channelID);

  //Select channel as MUX input
  writeSingleRegister(CHANNEL_SEL_ADDRESS, channelID);

  //Set nCS pin LOW, next rising edge will trigger start of conversion
  ads7028_setCS(LOW);
#else
  //GSR channel
  uint8_t channelID = AUTO_SEQ_CHSEL_AUTO_SEQ_CHSEL_CH3_ENABLED;
  writeSingleRegister(AUTO_SEQ_CHSEL_ADDRESS, channelID);

  //Select auto-sequence mode
  writeSingleRegister(SEQUENCE_CFG_ADDRESS,
      SEQUENCE_CFG_SEQ_MODE_AUTO_SEQ | SEQUENCE_CFG_SEQ_START_ENABLED);
#endif
}

HAL_StatusTypeDef ads7028_factoryTestGetGsrResistance(uint32_t *gsrResistance)
{
  int16_t adcValueSigned = 0;

  //Array to store ADC conversion results
  uint8_t data[4] = { 0 };

  //Start conversion
  ads7028_setCS(HIGH);

  //Wait for conversion to complete
  //IMPORTANT: This delay will need to be modified if averaging is enabled!
  //TODO investigate what delay is needed
  //delay_us(3);
  delay_ms(1);

  //Read data
  adcValueSigned = readData(data);

  uint16_t adcValue = ((uint16_t) adcValueSigned) & 0x0FFF;

  float gsrMv = (((float) adcValue) * 3000) / 4095; //convert to mV
  *gsrResistance = GSR_calcResistance(gsrMv);
  GSR_controlRange(adcValue);

  ads7028_setCS(LOW);

  return status;
}

void enableAds7028AutoSequenceMode(void)
{
  //Array to store ADC conversion results
  uint8_t discardBytes[2] = { 0 };

  writeSingleRegister(SEQUENCE_CFG_ADDRESS,
      SEQUENCE_CFG_SEQ_MODE_AUTO_SEQ | SEQUENCE_CFG_SEQ_START_ENABLED);

  delay_us(3); //wait for conversion to complete

  //Read initial data and discard it.
  for (uint8_t i = 0; i < (spiAdc.sensorLen - 1); i++)
  {
    (void) readDataAutoSeq(discardBytes);
  }
}

//*****************************************************************************
