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

#include "hal_Infomem.h"
#include "shimmer_definitions.h"

#include <string.h>

#if defined(SHIMMER3R)
#include "hal_FwUpdate.h"
#endif

#if HAL_TEST_INFOMEM
uint8_t test_infomem_wr[INFOMEM_CONFIG_SIZE];
uint8_t test_infomem_rd[INFOMEM_CONFIG_SIZE];
#endif

#if defined(SHIMMER3R)
FLASH_EraseInitTypeDef pEraseInit = { .TypeErase = FLASH_TYPEERASE_PAGES,
  .Banks = INFOMEM_FLASH_BANK,
  .Page = INFOMEM_PAGE_OFFSET,
  .NbPages = INFOMEM_NUM_OF_PAGES };
#endif

void InfoMem_update(uint8_t *configBytePtr, uint8_t *calibDumpPtr)
{
  uint16_t j;

  uint32_t primask = __get_PRIMASK();
  //Disable interrupts
  __disable_irq();

#if defined(SHIMMER3R)
  /* Disable instruction cache prior to internal cacheable memory update */
  if (HAL_ICACHE_Disable() != HAL_OK)
  {
    Error_Handler();
  }
#endif

  //Unlock the flash memory for writing
  HAL_StatusTypeDef status = HAL_FLASH_Unlock();
  if (status != HAL_OK)
  {
    Error_Handler();
  }

  /*TODO STM32 flash has to be erased per 8KB page size even if we only want to update a small number of bytes.
   * Revisit if we move Infomem to being stored on EEPROM where we can erase/write 16 byte pages. */
  //Erase the flash memory
#if defined(SHIMMER3R)
  uint32_t PageError = FLASH_WRITE_PAGE_ERROR_INIT_VALUE;
  status |= HAL_FLASHEx_Erase(&pEraseInit, &PageError);
#elif defined(SHIMMER4_SDK)
  status |= FLASH_Erase_Sector(INFOMEM_SECTOR, FLASH_VOLTAGE_RANGE_3);
  status |= FLASH_WaitForLastOperation((uint32_t) 500);
#endif
  if (status != HAL_OK || PageError != 0xFFFFFFFFU)
  {
    Error_Handler();
  }

  //Program the configuration bytes to the flash memory
  if (configBytePtr != 0)
  {
#if defined(SHIMMER3R)
    /* DEV-699: the first block last (below). It holds sensors1 and the
     * sampling rate, which ShimConfig_readRam() takes as "this page holds a
     * configuration": a power cut part-way through the save then leaves it
     * blank, and the page loads the defaults rather than a half-blank
     * configuration (the blocks not yet written read 0xFF with no error) */
    for (j = QUAD_WORD_BYTE_SIZE; j < INFOMEM_CONFIG_SIZE; j += QUAD_WORD_BYTE_SIZE)
    {
      status |= HAL_FLASH_Program(FLASH_TYPEPROGRAM_QUADWORD,
          INFOMEM_CONFIG_OFFSET + j, (uint32_t) (configBytePtr + j));
    }
#elif defined(SHIMMER4_SDK)
    for (j = 0; j < INFOMEM_CONFIG_SIZE; j += 4)
    {
      //FLASH_TYPEPROGRAM_BYTE requires around 0x10000 clk cycles
      status |= HAL_FLASH_Program(FLASH_TYPEPROGRAM_WORD,
          INFOMEM_CONFIG_OFFSET + j, *(uint32_t *) (configBytePtr + j));
    }
//for(j = 0; j < INFOMEM_RAM_SIZE; j++){
//   status |= HAL_FLASH_Program(FLASH_TYPEPROGRAM_BYTE, INFOMEM_RAM_OFFSET+j, infoMem_p_storedConfig[j]);
//}
#endif
  }

  //Program the calibration dump bytes to the flash memory
  if (calibDumpPtr != 0)
  {
#if defined(SHIMMER3R)
    for (j = 0; j < INFOMEM_CALIB_SIZE; j += QUAD_WORD_BYTE_SIZE)
    {
      status |= HAL_FLASH_Program(FLASH_TYPEPROGRAM_QUADWORD,
          INFOMEM_CALIB_OFFSET + j, (uint32_t) (calibDumpPtr + j));
    }
#elif defined(SHIMMER4_SDK)
    for (j = 0; j < INFOMEM_CALIB_SIZE; j += 4)
    {
      //FLASH_TYPEPROGRAM_BYTE requires around 0x10000 clk cycles
      status |= HAL_FLASH_Program(FLASH_TYPEPROGRAM_WORD,
          INFOMEM_CALIB_OFFSET + j, *(uint32_t *) (calibDumpPtr + j));
    }
#endif
  }

#if HAL_TEST_INFOMEM
#if defined(SHIMMER3R)
  for (j = 0; j < INFOMEM_TEST_SIZE; j += QUAD_WORD_BYTE_SIZE)
  {
    status |= HAL_FLASH_Program(FLASH_TYPEPROGRAM_QUADWORD,
        INFOMEM_TEST_OFFSET + j, (uint32_t) (test_infomem_wr + j));
  }
#elif defined(SHIMMER4_SDK)
  for (j = 0; j < INFOMEM_TEST_SIZE; j += 4)
  {
    //FLASH_TYPEPROGRAM_BYTE requires around 0x10000 clk cycles
    status |= HAL_FLASH_Program(FLASH_TYPEPROGRAM_WORD, INFOMEM_TEST_OFFSET + j,
        *(uint32_t *) (test_infomem_wr + j));
  }
#endif
#endif

#if defined(SHIMMER3R)
  /* DEV-699: the configuration's first block, last of all (above) */
  if (configBytePtr != 0)
  {
    status |= HAL_FLASH_Program(FLASH_TYPEPROGRAM_QUADWORD,
        INFOMEM_CONFIG_OFFSET, (uint32_t) configBytePtr);
  }
#endif

  //Lock the flash memory after writing
  status |= HAL_FLASH_Lock();
#if defined(SHIMMER3R)
  /* Enable instruction cache after the internal cacheable memory update */
  HAL_ICACHE_Enable();
#endif

  //Restore interrupt state
  if (!primask)
  {
    __enable_irq();
  }

  if (status != HAL_OK)
  {
    Error_Handler();
  }
}

/* DEV-699: infomem is erased and rewritten on every settings save, so a power
 * cut there can leave words that fail the flash error check. Read through the
 * update's flagged read, an error there reads as blank (all 0xFF) and is
 * reported (InfoMem_readFailed), so the configuration falls back to its
 * defaults and the next save rewrites the page, instead of a fault at every
 * start.
 * (reading 512 bytes takes 0x4ed clk cpu cycles) */
#if defined(SHIMMER3R)
static bool infomemReadFailed;

/* Was any infomem read since the last call torn? Clears the flag. */
bool InfoMem_readFailed(void)
{
  bool failed = infomemReadFailed;

  infomemReadFailed = false;
  return failed;
}
#endif

static void readInfomem(uint8_t *buf, uint32_t addr, uint16_t size)
{
#if defined(SHIMMER3R)
  if (!FwUpdate_readFlash(addr, buf, size))
  {
    memset(buf, 0xFF, size);
    infomemReadFailed = true;
  }
#else
  memcpy(buf, (uint8_t *) addr, size);
#endif
}

uint8_t InfoMem_read(uint16_t addr, uint8_t *buf, uint16_t size)
{
  if (addr + size > INFOMEM_CONFIG_SIZE)
  {
    return 1;
  }
  readInfomem(buf, INFOMEM_CONFIG_OFFSET + addr, size);

  return 0;
}

uint8_t InfoMem_readCalib(uint8_t *buf, uint16_t addr, uint16_t size)
{
  if (addr + size > INFOMEM_CALIB_SIZE)
  {
    return 1;
  }
  readInfomem(buf, INFOMEM_CALIB_OFFSET + addr, size);

  return 0;
}

#if HAL_TEST_INFOMEM
#include <stdlib.h>

uint8_t InfoMem_readTest(uint8_t *buf, uint16_t addr, uint16_t size)
{
  if (addr + size > INFOMEM_TEST_SIZE)
  {
    return 1;
  }
  readInfomem(buf, INFOMEM_TEST_OFFSET + addr, size);

  return 0;
}

//returns 0 if successful, 1 if failure
uint8_t InfoMem_test(void)
{
  uint16_t i, j = 0;
  uint8_t ret_val = 0;

  while (j++ < 3)
  {
    srand((unsigned) SysTick->VAL);
    for (i = 0; i < INFOMEM_TEST_SIZE; i++)
    {
      test_infomem_wr[i] = rand();
      test_infomem_rd[i] = 0;
    }
    InfoMem_update();
    InfoMem_readTest(test_infomem_rd, 0, INFOMEM_TEST_SIZE);

    ret_val = memcmp(test_infomem_wr, test_infomem_rd, INFOMEM_TEST_SIZE);
    if (ret_val)
    {
      __NOP();
      break;
    }
  }
  return ret_val;
}
#else
uint8_t InfoMem_test(void)
{
  //always return success
  return 0;
}
#endif //HAL_TEST_INFOMEM

uint8_t InfoMem_write(uint16_t addr, uint8_t *buf, uint16_t size)
{
  /*TODO STM32 flash has to be erased per 8KB page size even if we only want to update a small number of bytes.
   * Revisit if we move Infomem to being stored on EEPROM where we can erase/write 16 byte pages. */
  InfoMem_update(ShimConfig_getStoredConfig()->rawBytes, ShimCalib_getBytesPtr());
  return 0;
}
