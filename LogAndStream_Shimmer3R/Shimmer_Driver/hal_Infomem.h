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
/*
Infomem: using flash memory as the InfoMem (EEPROM) of Shimmer4
must do mass erase before each write, thus need to update the whole flash
sector whenever any byte needs to be changed.
Normally leave FLASH_SECTOR_0 (start from 0x8000000) for boot straps and
use FLASH_SECTOR_1 as InfoMem, main() starts from FLASH_SECTOR_2.

1MByte flash for stm32f746IGK6 : 8 sectors:
name              size        size
FLASH_SECTOR_0    0x008000    32kB
FLASH_SECTOR_1    0x008000    32kB
FLASH_SECTOR_2    0x008000    32kB
FLASH_SECTOR_3    0x008000    32kB
FLASH_SECTOR_4    0x010000    128kB
FLASH_SECTOR_5    0x020000    256kB
FLASH_SECTOR_6    0x020000    256kB
FLASH_SECTOR_7    0x020000    256kB
To use FLASH_SECTOR_1 as InfoMem (EEPROM) for example,
need to setup Flash as InfoMem in Keil:
Options for Target-> Target tab -> ROM area:
default  on-chip start       size     startup
yes      IROM1    0x8000000   0x08000   yes
yes      IROM1    0x8010000   0xf0000

or

1MByte flash for stm32f746NGH6U : 12 sectors:
name              size        size
FLASH_SECTOR_0    0x004000    16kB
FLASH_SECTOR_1    0x004000    16kB
FLASH_SECTOR_2    0x004000    16kB
FLASH_SECTOR_3    0x004000    16kB
FLASH_SECTOR_4    0x010000    64kB
FLASH_SECTOR_5    0x020000    128kB
FLASH_SECTOR_6    0x020000    128kB
FLASH_SECTOR_7    0x020000    128kB
FLASH_SECTOR_8    0x020000    128kB
FLASH_SECTOR_9    0x020000    128kB
FLASH_SECTOR_10   0x020000    128kB
FLASH_SECTOR_11   0x020000    128kB
To use FLASH_SECTOR_1 as InfoMem (EEPROM) for example,
need to setup Flash as InfoMem in Keil:
Options for Target-> Target tab -> ROM area:
default  on-chip start       size     startup
yes      IROM1    0x8000000   0x04000   yes
yes      IROM1    0x8008000   0xf8000

*/

#include "stm32u5xx_hal.h"
#include <shimmer_include.h>
#include <stdint.h>
#include <string.h>

#ifndef HAL_INFOMEM_H
#define HAL_INFOMEM_H

#if defined(SHIMMER3R)
#define INFOMEM_OFFSET      0x083F8000

#define INFOMEM_FLASH_BANK  FLASH_BANK_2
#define FLASH_BANK_2_OFFSET 0x8200000
#define INFOMEM_PAGE_OFFSET \
  ((INFOMEM_OFFSET - FLASH_BANK_2_OFFSET) / FLASH_PAGE_SIZE) /* 252 */
#define INFOMEM_NUM_OF_PAGES \
  (INFOMEM_SIZE_MAX / FLASH_PAGE_SIZE) /* 32 KB / 8 KB = 4 */

#elif defined(SHIMMER4_SDK)
#define INFOMEM_SECTOR FLASH_SECTOR_1
#define INFOMEM_OFFSET 0x08008000
#endif
#define INFOMEM_SIZE_MAX      0x8000 /* 32 KB */

#define INFOMEM_MASK_RAM      0x0001
#define INFOMEM_MASK_CALIB    0x0002
#define INFOMEM_MASK_ALL      0xFFFF

#define INFOMEM_CONFIG_OFFSET INFOMEM_OFFSET
#define INFOMEM_CONFIG_SIZE   0x200 /* 512 B */
#define INFOMEM_CALIB_OFFSET  INFOMEM_CONFIG_OFFSET + INFOMEM_CONFIG_SIZE
#define INFOMEM_CALIB_SIZE    0x400 /* 1024 B */
#define INFOMEM_TEST_OFFSET   INFOMEM_CALIB_OFFSET + INFOMEM_CALIB_SIZE
#define INFOMEM_TEST_SIZE     0x200 /* 512 B */

#define INFOMEM_SIZE_TOTAL \
  INFOMEM_CONFIG_SIZE + INFOMEM_CALIB_SIZE + INFOMEM_TEST_SIZE

#define WORD_BYTE_SIZE                    4
#define QUAD_WORD_BYTE_SIZE               16

/* Definitions used within the Shimmer3 comms protocol */
#define INFOMEM_OFFSET_MSP430             0x1800
#define INFOMEM_SEG_A_ADDR_MSP430         0x1980
#define INFOMEM_SEG_B_ADDR_MSP430         0x1900
#define INFOMEM_SEG_C_ADDR_MSP430         0x1880
#define INFOMEM_SEG_D_ADDR_MSP430         0x1800

#define FLASH_WRITE_PAGE_ERROR_INIT_VALUE 0xFFFFFFFFU

//returns 0 if successful, 1 if failure

void InfoMem_update(uint8_t *configBytePtr, uint8_t *calibDumpPtr);

/* InfoMem_read() and InfoMem_readCalib(): 0 read, 1 out of range,
 * INFOMEM_READ_ERROR a word failed the flash error check (DEV-699); the buffer
 * then reads as blank (0xFF) */
#define INFOMEM_READ_ERROR 2U
uint8_t InfoMem_read(uint16_t addr, uint8_t *buf, uint16_t size);

uint8_t InfoMem_readCalib(uint8_t *buf, uint16_t addr, uint16_t size);

//returns 0 if successful, 1 if failure
extern uint8_t InfoMem_test(void);

uint8_t InfoMem_write(uint16_t addr, uint8_t *buf, uint16_t size);

#endif
