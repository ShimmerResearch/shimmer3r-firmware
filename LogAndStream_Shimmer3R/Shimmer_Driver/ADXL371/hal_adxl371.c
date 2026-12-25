/*
 * adxl371.c
 *
 *  Created on: Apr 17, 2024
 *      Author: MarkNolan
 */

#define SENSOR_BUS hspi1

#define CS_PORT    CS_HIGH_G_GPIO_Port
#define CS_PIN     CS_HIGH_G_Pin

#include "hal_adxl371.h"
#include "adxl371.h"

#include "gpio.h"
#include "spi.h"
#include "stm32u5xx.h"
#include <stdio.h>

/* The self-test takes about 200 ms (ADXL371 datasheet Rev. A, "Self Test",
 * p.26); 264 ms was measured at the 320 Hz ODR used here. */
#define SELF_TEST_TIMEOUT_MS  1000U
/* Longest wait for one sample. One is due every 3.1 ms at 320 Hz. */
#define DATA_READY_TIMEOUT_MS 50U
/* Samples averaged at each end of the self-test: 50 ms at 320 Hz */
#define SELF_TEST_AVG_SAMPLES 16U
/* The self-test passes if the z-axis moves by more than this */
#define SELF_TEST_MIN_LSB     5

struct adxl371_dev adxl371;

/* Why the last self-test failed, NULL if there is nothing to add to the result */
static const char *selfTestFailReason = NULL;

/* Private functions ---------------------------------------------------------*/

/*
 *   WARNING:
 *   Functions declare in this section are defined at the end of this file
 *   and are strictly related to the hardware platform used.
 *
 */
static int32_t
platform_read_raw_data_dma(void *handle, uint8_t *txBufp, uint8_t *rxBufp, uint8_t len);
static void platform_delay(uint32_t ms);
static self_test_result_t adxl371_self_test_measure(void);

void adxl371_driver_init(void)
{
  //adxl371_init((struct adxl371_dev **)&adxl371, init_param);

  adxl371.comm_type = SPI;
  adxl371.reg_read = adxl371_spi_reg_read;
  adxl371.reg_write = adxl371_spi_reg_write;
  adxl371.reg_read_multiple = adxl371_spi_reg_read_multiple;
}

void adxl371_selectDevice(void)
{
  HAL_GPIO_WritePin(CS_PORT, CS_PIN, GPIO_PIN_RESET);
}

void adxl371_unselectDevice(void)
{
  HAL_GPIO_WritePin(CS_PORT, CS_PIN, GPIO_PIN_SET);
}

/* Procedure from the ADXL371 datasheet Rev. A, "Self Test Procedure", p.26-27 */
self_test_result_t adxl371_self_test(void)
{
  self_test_result_t self_test_result;

  selfTestFailReason = NULL;

  if (!isAdxl371Detected())
  {
    return SELF_TEST_FAIL_CHIP_DETECTION;
  }

  /*1. Ensure that the low-pass activity filter is enabled. */
  /* Low-pass filter enabled by default. High-pass is too, and the chip disables
   * it when the self-test starts. A sensor that didn't move would then step from
   * 0 to its true offset, and a large offset could pass as movement. Disable it
   * here instead, so that the step is over before the first sample (DEV-1870). */
  adxl371_reset(&adxl371);
  adxl371_set_filter_hpf_mode(&adxl371, ADXL371_HPF_DISABLE);

  /*2. Place the device in measurement mode. */
  adxl371_set_odr(&adxl371, ADXL371_ODR_320HZ);
  adxl371_set_bandwidth(&adxl371, ADXL371_BW_640HZ);
  adxl371_set_op_mode(&adxl371, ADXL371_FULL_BW_MEASUREMENT);

  /*3. Wait until the filter settling time passes. */
  /*462.5ms according to datasheet if FILTER_SETTLE = 0 */
  platform_delay(500);

  self_test_result = adxl371_self_test_measure();

  adxl371_set_op_mode(&adxl371, ADXL371_STANDBY);

  return self_test_result;
}

/* Steps 4 to 8 of the self-test: start it, then compare the z-axis over its
 * first and last 50 ms. Every wait here has a limit, so it can't use
 * adxl371_get_accel_data(), which waits for DATA_RDY for ever. */
static self_test_result_t adxl371_self_test_measure(void)
{
  uint8_t buf[6];
  int16_t z;
  int16_t lastSamples[SELF_TEST_AVG_SAMPLES] = { 0 };
  uint32_t numSamples = 0;
  int32_t firstSetSum = 0;
  int32_t lastSetSum = 0;
  uint8_t selfTestReg = 0;
  uint8_t isRunning = 0;
  uint32_t startTick;
  uint32_t lastSampleTick;
  uint32_t i;

  /*4. Start the self test by setting the ST bit in the SELF_TEST register
   * (Register 0x40). */
  adxl371_write_mask(&adxl371, ADXL371_SELF_TEST, ADXL371_SELF_TEST_START_MSK,
      ADXL371_SELF_TEST_START(1));

  /*5. Read the acceleration data from the z-axis (Register 0x0C and Register
   * 0x0D) and store the data until the self test completes (ST_DONE goes high). */
  startTick = HAL_GetTick();
  lastSampleTick = startTick;
  while (1)
  {
    if ((HAL_GetTick() - startTick) >= SELF_TEST_TIMEOUT_MS)
    {
      selfTestFailReason = isRunning ? "started but did not finish" : "did not start";
      return SELF_TEST_FAIL_SIGNAL_ISSUE;
    }

    if (adxl371_is_data_rdy() <= 0)
    {
      if ((HAL_GetTick() - lastSampleTick) >= DATA_READY_TIMEOUT_MS)
      {
        selfTestFailReason = "no new sample (DATA_RDY stayed low)";
        return SELF_TEST_FAIL_DRDY_ISSUE;
      }
      continue;
    }
    lastSampleTick = HAL_GetTick();

    adxl371_spi_reg_read_multiple(&adxl371, ADXL371_X_DATA_H, buf, sizeof(buf));
    /* Signed 12-bit reading, left-justified in two bytes. Read as unsigned, a
     * small negative one counts as about 4095, and a sensor that didn't move
     * can pass (DEV-1870). */
    z = (int16_t) ((buf[4] << 8) | buf[5]) >> 4;
    if (numSamples < SELF_TEST_AVG_SAMPLES)
    {
      firstSetSum += z;
    }
    lastSamples[numSamples % SELF_TEST_AVG_SAMPLES] = z;
    numSamples++;

    /* ST_DONE can still read 1 from an earlier self-test, even after a reset,
     * and took up to 77 us to clear once ST was written (both measured). The
     * test has finished only when ST_DONE goes from 0 to 1 (DEV-1869). */
    adxl371_spi_reg_read(&adxl371, ADXL371_SELF_TEST, &selfTestReg);
    if (!(selfTestReg & ADXL371_ST_DONE))
    {
      isRunning = 1;
    }
    else if (isRunning)
    {
      break;
    }
  }

  /* The two sets must not overlap */
  if (numSamples < 2 * SELF_TEST_AVG_SAMPLES)
  {
    selfTestFailReason = "finished too early";
    return SELF_TEST_FAIL_SIGNAL_ISSUE;
  }

  /*6. Average the first 50 ms of data right after ST is set.
   *7. Average the last 50 ms of data right before ST_DONE goes high.
   * Both are kept as sums, so that neither average is rounded. */
  for (i = 0; i < SELF_TEST_AVG_SAMPLES; i++)
  {
    lastSetSum += lastSamples[i];
  }

  /*8. If the absolute value of the difference between the two averaged values
   * is greater than 5 LSB, the self test passes. */
  return abs(lastSetSum - firstSetSum) > (int32_t) (SELF_TEST_MIN_LSB * SELF_TEST_AVG_SAMPLES) ?
      SELF_TEST_PASS :
      SELF_TEST_FAIL_SIGNAL_ISSUE;
}

const char *adxl371_get_self_test_fail_reason(void)
{
  return selfTestFailReason;
}

void adxl371_configure(uint8_t rate)
{
  adxl371_set_op_mode(&adxl371, ADXL371_STANDBY);

  adxl371_reset(&adxl371);

  //adxl371_set_autosleep(&adxl371, false);
  //
  //adxl371_set_bandwidth(adxl371, ADXL371_BW_3200HZ);
  //
  //adxl371_set_odr(adxl371, ADXL371_ODR_6400HZ);
  //
  //adxl371_set_wakeup_rate(adxl371, ADXL371_WUR_52ms);
  //
  //adxl371_set_act_proc_mode(adxl371, ADXL371_LOOPED);
  //
  ///* Set Instant On threshold */
  //adxl371_set_instant_on_th(adxl371, ADXL371_INSTANT_ON_LOW_TH);
  //
  ///*Put fifo in Peak Detect and Stream Mode */
  //adxl371_configure_fifo(adxl371, ADXL371_FIFO_STREAMED, ADXL371_XYZ_PEAK_FIFO, 512);
  //
  ///* Set activity/inactivity threshold */
  //adxl371_set_activity_threshold(adxl371, ADXL371_ACTIVITY, ADXL371_ACT_VALUE, true, true);
  //adxl371_set_activity_threshold(adxl371, ADXL371_INACTIVITY, ADXL371_INACT_VALUE, true, true);
  //
  ///* Set activity/inactivity time settings */
  //adxl371_set_activity_time(adxl371, ADXL371_ACT_TIMER);
  //adxl371_set_inactivity_time(adxl371, ADXL371_INACT_TIMER);
  //
  ///* Set instant-on interrupts and activity interrupts */
  //adxl371_interrupt_config(adxl371);
  //
  ///* Set filter settle time */
  //adxl371_set_filter_settle(adxl371, ADXL371_FILTER_SETTLE_16);
  //
  ///* Set operation mode to Instant-On */
  //adxl371_set_op_mode(adxl371, ADXL371_INSTANT_ON);

  adxl371_set_odr(&adxl371, rate);
  adxl371_set_bandwidth(&adxl371, rate);

  /* Set filter settle time */
  adxl371_set_filter_settle(&adxl371, ADXL371_FILTER_SETTLE_4_ODR);

  adxl371_set_filter_lpf_mode(&adxl371, ADXL371_LPF_DISABLE);
  adxl371_set_filter_hpf_mode(&adxl371, ADXL371_HPF_DISABLE);

  /* Set operation mode to Full bandwidth measurement mode */
  adxl371_set_op_mode(&adxl371, ADXL371_FULL_BW_MEASUREMENT);
}

HAL_StatusTypeDef adxl371_accel_get(uint8_t *buf)
{
  HAL_StatusTypeDef ret;
  static uint8_t txBuff[] = { (ADXL371_X_DATA_H << 1) | 0x01, 0, 0, 0, 0, 0, 0 };
  ret = platform_read_raw_data_dma(&SENSOR_BUS, &txBuff[0], buf, sizeof(txBuff));
  return ret;
}

int32_t adxl371_is_data_rdy(void)
{
  uint8_t status1;
  int32_t ret;

  ret = adxl371_spi_reg_read(&adxl371, ADXL371_STATUS_1, &status1);
  if (ret < 0)
  {
    return ret;
  }

  return ADXL371_STATUS_1_DATA_RDY(status1);
}

void adxl371_reset_chip(void)
{
  int32_t ret = 0;
  ret |= adxl371_reset(&adxl371);
}

uint8_t isAdxl371Detected(void)
{
  uint8_t buf[4];
  adxl371_spi_reg_read_multiple(&adxl371, ADXL371_DEVID, &buf[0], 4);

  if (buf[0] == ADXL371_DEVID_VAL && buf[1] == ADXL371_MST_DEVID_VAL
      && buf[2] == ADXL371_PARTID_VAL && buf[3] == 0xFB)
  {
    return 1;
  }
  else
  {
    return 0;
  }
}

int32_t adxl371_spi_reg_write(struct adxl371_dev *dev, uint8_t reg_addr, uint8_t reg_data)
{
  reg_addr = reg_addr << 1;
  adxl371_selectDevice();
  HAL_SPI_Transmit(&SENSOR_BUS, &reg_addr, 1, 1000);
  HAL_SPI_Transmit(&SENSOR_BUS, &reg_data, 1, 1000);
  adxl371_unselectDevice();
  return 0;
}

int32_t adxl371_spi_reg_read(struct adxl371_dev *dev, uint8_t reg_addr, uint8_t *reg_data)
{
  adxl371_spi_reg_read_multiple(dev, reg_addr, reg_data, 1);
  return 0;
}

int32_t adxl371_spi_reg_read_multiple(struct adxl371_dev *dev,
    uint8_t reg_addr,
    uint8_t *reg_data,
    uint16_t count)
{
  reg_addr = (reg_addr << 1) | 0x01;
  adxl371_selectDevice();
  HAL_SPI_Transmit(&SENSOR_BUS, &reg_addr, 1, 1000);
  HAL_SPI_Receive(&SENSOR_BUS, reg_data, count, 1000);
  adxl371_unselectDevice();
  return 0;
}

static int32_t
platform_read_raw_data_dma(void *handle, uint8_t *txBufp, uint8_t *rxBufp, uint8_t len)
{
  HAL_StatusTypeDef ret;
  adxl371_selectDevice();
  ret = HAL_SPI_TransmitReceive_DMA(handle, txBufp, rxBufp, len);
  if (ret != HAL_OK)
  {
    adxl371_unselectDevice();
  }
  return ret;
}

/*
 * @brief  platform specific delay (platform dependent)
 *
 * @param  ms        delay in ms
 *
 */
static void platform_delay(uint32_t ms)
{
  HAL_Delay(ms);
}
