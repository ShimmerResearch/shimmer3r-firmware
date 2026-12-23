/*
 * hal_FactoryTest.h
 *
 *  Created on: Aug 14, 2024
 *      Author: MarkNolan
 */

#ifndef HAL_FACTORYTEST_H_
#define HAL_FACTORYTEST_H_

#include <math.h>
#include <stdint.h>

#include <stm32u5xx.h>

#include "Test/shimmer_test.h"

#define DELAY_BETWEEN_LED_CHANGES_MS               2000
#define TEST_THRESHOLD_VREF_LOWER                  (VREF_EXTERNAL_SUPPLY_MV - 80)
#define TEST_THRESHOLD_VREF_UPPER                  (VREF_EXTERNAL_SUPPLY_MV + 80)
/*
 * Range 1 (VCORE = 1.2 V) with CPU and peripherals running at up to 160 MHz
 * Range 2 (VCORE = 1.1 V) with CPU and peripherals running at up to 110 MHz
 * Range 3 (VCORE = 1.0 V) with CPU and peripherals running at up to 55 MHz
 * Range 4 (VCORE = 0.9 V) with CPU and peripherals running at up to 25 MHz
 * */
/* TODO values we're measuring (1376mV at time of writing) don't match values
given above */
#define TEST_THRESHOLD_MV_VCORE_LOWER              900
#define TEST_THRESHOLD_MV_VCORE_UPPER              1800

/* 1.8V backup regulator (ADP1713, fed from PV_BAT), DEV-1113. The band is
 * asymmetric because healthy boards drift upward only. One board read 1776 mV
 * unplugged at 25 degC and 1924 mV after 24 h on USB at 36 degC, with the
 * battery at ~4150 mV and VRef within 0.5% both times. The regulator's only
 * load is the VBAT pin, which draws almost nothing while VDD is up, so its
 * output can rise but not fall. The /4 VBAT bridge adds up to +/-5% (rated in
 * getherMcuDebugInfo(), hal_adc.c). The earlier 1750-1850 band failed healthy
 * boards. These limits still catch the faults this test exists for: regulator
 * missing or open (~0 V), VBAT tied to the 3.0V rail (~3000 mV), or regulator
 * shorted through to the battery (~4.2 V). */
#define TEST_THRESHOLD_MV_VBATT_PIN_LOWER          1710
#define TEST_THRESHOLD_MV_VBATT_PIN_UPPER          2200
/* 1.9V regulator */
#define TEST_THRESHOLD_MV_VBATT_PIN_LOWER_SR48_6_0 1850
#define TEST_THRESHOLD_MV_VBATT_PIN_UPPER_SR48_6_0 1950

#define TEST_THRESHOLD_MV_MCU_TEMPERATURE_LOWER    10
#define TEST_THRESHOLD_MV_MCU_TEMPERATURE_UPPER    40
#define TEST_THRESHOLD_MV_VBATT_LOWER              2980
#define TEST_THRESHOLD_MV_VBATT_UPPER              4750
#define TEST_THRESHOLD_DEG_IMU_TEMPERATURE_LOWER   10.0
#define TEST_THRESHOLD_DEG_IMU_TEMPERATURE_UPPER   40.0

#define TEST_THRESHOLD_DEG_IMU_TEMPERATURE_INVALID -1.0

/* LSE (32.768 kHz) crystal error acceptance in tenths of a ppm (DEV-866).
 * The measurement is DIFFERENTIAL (ppm_LSE - ppm_HSE), so the limit budgets
 * BOTH crystals. Hardware-measured population (2026-08-11, overnight
 * RTC-vs-host drift runs paired with this test on three boards):
 *   - LSE with the production 12 pF caps: -7 +/- 2 ppm (near-spec; the
 *     STM32 pin strays complete the CM315D's load - unlike the Verisense
 *     nRF52840 fleet, whose identical BOM ran +40..+65 fast; DEV-844).
 *     22 pF was tried and OVER-loads it: -54 / -113 ppm with a ~60 ppm
 *     unit-to-unit spread - the LSE caps stay 12 pF on all revisions.
 *   - HSE (NX2016SA variant EXS00A-CS07826, C_L = 8 pF, +/-20 ppm at
 *     25 degC) with the ".2"-respin 15 pF caps: +14 +/- 1 ppm measured.
 * Healthy HSE-fixed boards therefore centre at ~ -21 ppm (57F4 -21.8,
 * F9BC -21.2). Budget: centre -21, HSE crystal tolerance +/-20, LSE
 * spread/tolerance ~+/-7, temperature a few - so +/-25.0 left healthy
 * boards only ~3 ppm of margin; +/-35.0 covers the population while real
 * faults stay unambiguous far outside (open load-cap joint ~+/-650..1200
 * ppm, added capacitance/contamination pulls low, dead crystal reads
 * "not measurable"). Allow ~24 h settle after any crystal-adjacent rework
 * before trusting a reading (post-solder retrace measured at tens of ppm
 * on day one). */
#define TEST_THRESHOLD_LSE_ERROR_HSE_FIXED_PPM_X10 350

/* Deployed-fleet limit (DEV-866): boards BELOW the HSE-cap-fix SR revisions
 * (see hseCapFixRevs in hal_FactoryTest.c) run in the thousands with the
 * stock 6.8 pF HSE caps, whose under-loaded reference (+40..+55 ppm fast)
 * dominates the reading: healthy stock boards measure ~ -18..-68 ppm
 * (5AA4 -17.7, 2678 -49.8, 4C80 -68.2) while their LSEs are fine - failing
 * them all against the tight limit tells nobody anything. The looser limit
 * passes that population (plus cold-temperature headroom) while still
 * catching real faults, which sit far outside it (open cap joint
 * ~+/-650..1200 ppm, dead crystal = "not measurable"). */
#define TEST_THRESHOLD_LSE_ERROR_DEPLOYED_PPM_X10  1000

/* Accepted BT module firmware versions, matched against the version string
 * BT_generateCyw20820FirmwareVersionStr() builds ("CYW20820 app=vXX.XX.XX.XX,
 * ..."). BOTH are shipping: one MCU image supports v1.4.16.16 (fielded units,
 * whose module firmware is not field-upgradeable) and v1.4.18.18 (current
 * production), choosing its BT data path from the version at boot. A single
 * expected version would fail the whole population on one side or the other.
 * Add new entries here - and to the || chain in bt_module_test() - as Ezurio
 * releases module firmware we qualify. */
#define TEST_BT_MODULE_FW_LEGACY                   "v01.04.16.16"
#define TEST_BT_MODULE_FW                          "v01.04.18.18"

/* ADS7028 analog supply check (S3R_TEST_0015, DEV-1867). The chip measures the
 * same buffered half-battery signal as the MCU, against the same 3.0V sense
 * rail, so the divider and the rail cancel and only the two ADCs' own errors
 * are left: a good board agreed to 0.1%. With AVDD open and the chip fed
 * through its digital supply and pins, it read 18% high. */
#define TEST_TOLERANCE_ADS7028_VBATT_PERCENT       5
#define TEST_ADS7028_VBATT_NUM_READINGS            10
#define TEST_ADS7028_VBATT_READING_INTERVAL_MS     10

#define GSR_TEST_TOLERANCE_7_PERCENT               0.07
#define GSR_TEST_TOLERANCE_8_PERCENT               0.08

typedef enum
{
  SELF_TEST_PASS = 0,
  SELF_TEST_FAIL_CHIP_DETECTION,
  SELF_TEST_FAIL_SIGNAL_ISSUE,
  SELF_TEST_FAIL_TEMPERATURE_ISSUE,
  SELF_TEST_FAIL_DRDY_ISSUE,
  SELF_TEST_FAIL_COUNT,
} self_test_result_t;

enum
{
  //Test index starts at 1
  S3R_TEST_0003 = (1 << (3 - 1)),  //Shimmer model set in EEPROM
  S3R_TEST_0007 = (1 << (7 - 1)),  //MCU Vref
  S3R_TEST_0008 = (1 << (8 - 1)),  //MCU Vcore
  S3R_TEST_0009 = (1 << (9 - 1)),  //MCU VBatt
  S3R_TEST_0010 = (1 << (10 - 1)), //MCU Temperature
  S3R_TEST_0011 = (1 << (11 - 1)), //Battery voltage
  S3R_TEST_0012 = (1 << (12 - 1)), //Battery charger chip
  S3R_TEST_0013 = (1 << (13 - 1)), //SD test
  S3R_TEST_0014 = (1 << (14 - 1)), //BT Module
  S3R_TEST_0015 = (1 << (15 - 1)), //SPI1 - ADS7028
  S3R_TEST_0016 = (1 << (16 - 1)), //SPI1 - LSM6DSV
  S3R_TEST_0017 = (1 << (17 - 1)), //SPI1 - BMP390
  S3R_TEST_0018 = (1 << (18 - 1)), //SPI1 - ADXL371
  S3R_TEST_0019 = (1 << (19 - 1)), //SPI2 - LIS3MDL
  S3R_TEST_0020 = (1 << (20 - 1)), //SPI2 - LIS2DW12
  S3R_TEST_0021 = (1 << (21 - 1)), //SPI3 - ADS1292R (ExG)
  S3R_TEST_0022 = (1 << (22 - 1)), //I2C1 - LIS2MDL
  S3R_TEST_0023 = (1 << (23 - 1)), //I2C1 - CAT24C16
  S3R_TEST_0024 = (1 << (24 - 1)), //I2C4 - CAT24C16 or GSR rig (S3R GSR+ unit)
  S3R_TEST_0025 = (1 << (25 - 1)), //GSR signal test
  S3R_TEST_0026 = (1 << (26 - 1)), //Microphone
  /* 27 is skipped: the LED test heading in shipped reports already reads
   * "LED test (S3R_TEST_0027)" (visual check, no pass/fail bit) - renumbering
   * it would break comparison against old reports. */
  S3R_TEST_0028 = (1 << (28 - 1)), //MCU LSE crystal (32.768 kHz) frequency error
};

typedef struct
{
  const char *message;
  uint8_t selfTestResult;
} micTestResult_t;

/* Result codes for measureLseErrorPpmX10() (DEV-866). */
typedef enum
{
  LSE_MEAS_OK = 0,
  LSE_MEAS_ERR_LSE_NOT_READY, /* LSE oscillator not running */
  LSE_MEAS_ERR_HSE_NOT_READY, /* 16 MHz HSE reference not running */
  LSE_MEAS_ERR_TIMEOUT,       /* capture stream never delivered */
  LSE_MEAS_ERR_GAP,           /* capture gap too long to reconstruct */
  LSE_MEAS_ERR_RANGE,         /* implausible result (beyond +/-10,000 ppm) */
  LSE_MEAS_ERR_PARAM,         /* NULL output pointer */
} lse_meas_result_t;

/* Measurements behind the ADS7028 result (S3R_TEST_0015). */
typedef struct
{
  uint16_t adcBattMv; /* battery voltage from ADS7028 channel 7 */
  uint16_t mcuBattMv; /* battery voltage from the MCU's ADC */
  uint8_t powerLost;  /* the chip lost power or its settings during the test */
} ads7028_test_details_t;

void hal_run_factory_test(factory_test_t factoryTestToRun, char *bufPtr);
lse_meas_result_t measureLseErrorPpmX10(int32_t *lseErrorPpmX10);
void print_date_and_time(void);
void print_shimmer_model(void);
void print_mcu_details(void);
void print_battery_details(void);
void led_test(void);
void sd_card_test(void);
void bt_module_test(void);
void I2C_test(void);
void SPI_test(void);
uint8_t is_temperature_outside_of_range(float_t temperature);
void print_chip_test_result(const char *testId,
    const char *chipId,
    self_test_result_t self_test_result,
    float_t tempCal);
void print_ads7028_test_result(self_test_result_t self_test_result,
    const ads7028_test_details_t *details);
uint8_t gsrFactoryTest_run(void);
void gsrFactoryTest_printResults(void);
HAL_StatusTypeDef gsrFactoryTest_getAvgGsr(uint32_t *gsrResistance);
uint8_t runMicrophoneTest(void);
const micTestResult_t *getMicTestResult(uint8_t micResult);

#endif /* HAL_FACTORYTEST_H_ */
