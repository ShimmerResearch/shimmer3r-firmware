/* USER CODE BEGIN Header */
/**
 ******************************************************************************
 * @file    ux_device_cdc_acm.c
 * @author  MCD Application Team
 * @brief   USBX Device applicative file
 ******************************************************************************
 * @attention
 *
 * Copyright (c) 2026 STMicroelectronics.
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
#include "ux_device_cdc_acm.h"

/* Private includes ----------------------------------------------------------*/
/* USER CODE BEGIN Includes */

/* USER CODE END Includes */

/* Private typedef -----------------------------------------------------------*/
/* USER CODE BEGIN PTD */
usbx_cdc_acm_t usbx_cdc_tx_rx = { NULL, cdc_rx_buffer, 0, APP_RX_DATA_SIZE, 0, 0, UX_STATE_RESET,
  UX_STATE_RESET, usbx_success, usbx_success, 0, 1, 0, 1, 0, 0, NULL, 0 };
/* USER CODE END PTD */

/* Private define ------------------------------------------------------------*/
/* USER CODE BEGIN PD */

/* USER CODE END PD */

/* Private macro -------------------------------------------------------------*/
/* USER CODE BEGIN PM */

/* USER CODE END PM */

/* Private variables ---------------------------------------------------------*/
/* USER CODE BEGIN PV */
UX_SLAVE_CLASS_CDC_ACM *cdc_acm = NULL;
uint8_t cdc_tx_buffer[APP_TX_DATA_SIZE];
uint8_t cdc_rx_buffer[APP_RX_DATA_SIZE];
uint8_t cdc_command_buffer[RX_COMMAND_BUFFER_SIZE];

static volatile bool cdc_port_open = false;

/* USER CODE END PV */

/* Private function prototypes -----------------------------------------------*/
/* USER CODE BEGIN PFP */

/* USER CODE END PFP */

/* Private user code ---------------------------------------------------------*/
/* USER CODE BEGIN 0 */

/* USER CODE END 0 */

/**
 * @brief  USBD_CDC_ACM_Activate
 *         This function is called when insertion of a CDC ACM device.
 * @param  cdc_acm_instance: Pointer to the cdc acm class instance.
 * @retval none
 */
VOID USBD_CDC_ACM_Activate(VOID *cdc_acm_instance)
{
  /* USER CODE BEGIN USBD_CDC_ACM_Activate */
  UX_PARAMETER_NOT_USED(cdc_acm_instance);
  cdc_acm = (UX_SLAVE_CLASS_CDC_ACM *) cdc_acm_instance;
  cdc_port_open = false; /* host hasn't opened the serial port yet */
  /* USER CODE END USBD_CDC_ACM_Activate */

  return;
}

/**
 * @brief  USBD_CDC_ACM_Deactivate
 *         This function is called when extraction of a CDC ACM device.
 * @param  cdc_acm_instance: Pointer to the cdc acm class instance.
 * @retval none
 */
VOID USBD_CDC_ACM_Deactivate(VOID *cdc_acm_instance)
{
  /* USER CODE BEGIN USBD_CDC_ACM_Deactivate */
  UX_PARAMETER_NOT_USED(cdc_acm_instance);
  cdc_acm = UX_NULL;
  cdc_port_open = false;
  /* DEV-699: a send left pending by USBX_CDC_ACM_Transmit()'s time limit
   * points at a reply buffer that is reused; a replug starts clean */
  usbx_cdc_tx_rx.tx_active = 0;
  usbx_cdc_tx_rx.tx_pending = 0;
  usbx_cdc_tx_rx.tx_scheduled = 0;
  usbx_cdc_tx_rx.tx_count = 0;
  usbx_cdc_tx_rx.tx_length = 0;
  usbx_cdc_tx_rx.tx_buffer = NULL;
  usbx_cdc_tx_rx.tx_engine_state = UX_STATE_RESET;
  /* USER CODE END USBD_CDC_ACM_Deactivate */

  return;
}

/**
 * @brief  USBD_CDC_ACM_ParameterChange
 *         This function is invoked to manage the CDC ACM class requests.
 * @param  cdc_acm_instance: Pointer to the cdc acm class instance.
 * @retval none
 */
VOID USBD_CDC_ACM_ParameterChange(VOID *cdc_acm_instance)
{
  /* USER CODE BEGIN USBD_CDC_ACM_ParameterChange */
  UX_PARAMETER_NOT_USED(cdc_acm_instance);

  if (cdc_acm != UX_NULL)
  {
    ULONG status;
    ULONG line_state = 0U;

    /* Query the CDC ACM line state using the official USBX API
     * instead of accessing internal struct members directly. */
    status = ux_device_class_cdc_acm_ioctl(
        cdc_acm, UX_SLAVE_CLASS_CDC_ACM_IOCTL_GET_LINE_STATE, &line_state);

    if (status == UX_SUCCESS)
    {
      /* DTR line state is indicated by the DTR bit in the line_state. */
      cdc_port_open = ((line_state & UX_SLAVE_CLASS_CDC_ACM_LINE_STATE_DTR) != 0U);
    }
  }
  /* USER CODE END USBD_CDC_ACM_ParameterChange */

  return;
}

/* USER CODE BEGIN 1 */
/* How long a send waits for the host to take it. A host that stays configured
 * but stops reading would otherwise hold the main loop here until the 10 s
 * watchdog reset the unit (DEV-699): the send is left to the main loop's
 * polling of cdc_acm_write_task(), and this reply is reported busy. */
#define CDC_TX_WAIT_MS 2000U

usbx_cdc_acm_result_t USBX_CDC_ACM_Transmit(uint8_t *buffer, uint16_t size)
{
  if (!cdc_acm || _ux_system_slave->ux_system_slave_device.ux_slave_device_state != UX_DEVICE_CONFIGURED)
  {
    usbx_cdc_tx_rx.tx_result = usbx_error;
    return usbx_error;
  }
  if (usbx_cdc_tx_rx.tx_active)
  {
    /* an earlier send the host has not taken yet: this reply is dropped */
    return usbx_busy;
  }

  if (buffer == NULL || size == 0)
  {
    usbx_cdc_tx_rx.tx_result = usbx_error;
    return usbx_error;
  }
  usbx_cdc_tx_rx.tx_buffer = buffer;
  usbx_cdc_tx_rx.tx_length = size;
  usbx_cdc_tx_rx.tx_count = 0;
  usbx_cdc_tx_rx.tx_engine_state = UX_STATE_RESET;
  usbx_cdc_tx_rx.tx_scheduled = 1;
  usbx_cdc_tx_rx.tx_active = 1;
  usbx_cdc_tx_rx.tx_pending = 0;
  usbx_cdc_tx_rx.tx_result = usbx_success;
  //Immediately call the middleware engine to progress if possible
  uint32_t startMs = HAL_GetTick();
  while (usbx_cdc_tx_rx.tx_active)
  {
    cdc_acm_write_task();
    if (usbx_cdc_tx_rx.tx_active && (HAL_GetTick() - startMs) >= CDC_TX_WAIT_MS)
    {
      return usbx_busy;
    }
  }
  return usbx_cdc_tx_rx.tx_result;
}

VOID cdc_acm_write_task(VOID)
{
  if (!usbx_cdc_tx_rx.tx_active)
  {
    return; //nothing to do
  }
  ULONG actual_length = 0;
  UINT retVal;
  switch (usbx_cdc_tx_rx.tx_engine_state)
  {
  case UX_STATE_RESET:
    if (usbx_cdc_tx_rx.tx_scheduled || usbx_cdc_tx_rx.tx_pending)
    {
      usbx_cdc_tx_rx.tx_engine_state = UX_STATE_WAIT;
    }
    else
    {
      usbx_cdc_tx_rx.tx_active = 0;
    }
    break;
  case UX_STATE_WAIT:
    if (usbx_cdc_tx_rx.tx_scheduled || usbx_cdc_tx_rx.tx_pending)
    {
      //Call USBX to transmit remaining bytes
      retVal = ux_device_class_cdc_acm_write_run(cdc_acm,
          usbx_cdc_tx_rx.tx_buffer + usbx_cdc_tx_rx.tx_count,
          usbx_cdc_tx_rx.tx_length - usbx_cdc_tx_rx.tx_count, &actual_length);
      /* Use "< UX_STATE_NEXT" (== 4) rather than "< UX_STATE_IDLE"
       * (== 2) so that UX_STATE_ERROR (3) and UX_STATE_IDLE (2) also
       * enter the fatal-error recovery branch.  USBX itself uses this
       * same criterion internally to decide whether a transfer has
       * failed; "< UX_STATE_IDLE" would let UX_STATE_ERROR fall
       * through silently and leave the TX state machine stuck. */
      if (retVal < UX_STATE_NEXT)
      {
        //Fatal error: stop everything
        usbx_cdc_tx_rx.tx_result = usbx_error;
        usbx_cdc_tx_rx.tx_active = 0;
        usbx_cdc_tx_rx.tx_engine_state = UX_STATE_RESET;
        usbx_cdc_tx_rx.tx_count = 0;
        usbx_cdc_tx_rx.tx_pending = 0;
        usbx_cdc_tx_rx.tx_scheduled = 0;
      }
      //Handle successful completion
      else if (retVal == UX_STATE_NEXT)
      {
        //Transmission fully completed
        usbx_cdc_tx_rx.tx_result = usbx_success;
        usbx_cdc_tx_rx.tx_active = 0;
        usbx_cdc_tx_rx.tx_engine_state = UX_STATE_RESET;
        usbx_cdc_tx_rx.tx_count = 0;
        usbx_cdc_tx_rx.tx_pending = 0;
        usbx_cdc_tx_rx.tx_scheduled = 0;
      }
      else if (retVal == UX_STATE_WAIT)
      { //Partial transmission: update count and mark pending
        usbx_cdc_tx_rx.tx_count += actual_length;
        usbx_cdc_tx_rx.tx_pending = 1;
      }
      else
      {
        //Nothing to send, go idle
        usbx_cdc_tx_rx.tx_active = 0;
        usbx_cdc_tx_rx.tx_engine_state = UX_STATE_RESET;
      }
    }
    break;
  default: //Unknown state; reset
    usbx_cdc_tx_rx.tx_engine_state = UX_STATE_RESET;
    break;
  }
}

VOID cdc_acm_read_task(VOID)
{
  if (!cdc_acm || _ux_system_slave->ux_system_slave_device.ux_slave_device_state != UX_DEVICE_CONFIGURED)
  {
    usbx_cdc_tx_rx.rx_result = usbx_error;
    return;
  }
  ULONG actual_length = 0;
  UINT status;
  switch (usbx_cdc_tx_rx.rx_engine_state)
  {
  case UX_STATE_RESET:
    if (usbx_cdc_tx_rx.rx_scheduled || usbx_cdc_tx_rx.rx_pending)
    {
      usbx_cdc_tx_rx.rx_engine_state = UX_STATE_WAIT;
    }
    break;
  case UX_STATE_WAIT:
    /* IMPORTANT: ux_device_class_cdc_acm_read_run() reads ONE
     * wMaxPacketSize chunk per invocation and reports *actual_length as
     * the CUMULATIVE total received so far for the current logical
     * transfer, NOT a per-call delta. Termination (UX_STATE_NEXT)
     * happens only when the requested length is reached or a short
     * packet (< MPS) is received.
     *
     * At HS the bulk-OUT MPS is 512 B, so any command shorter than
     * that is a single short packet and the function returns NEXT on
     * the first call -- a (broken) "rx_count += actual_length" on every
     * call accidentally produces the right answer.
     *
     * At FS the MPS is only 64 B, so a >64 B command is split across
     * multiple chunks and read_run() returns WAIT between them, each
     * time setting *actual_length to the running total. Adding the
     * cumulative value to rx_count on every call double/triple-counts
     * and corrupts the forwarded command length. That is why packets
     * "just over 128 bytes" (i.e. 64+64+short) fail at FS while HS is
     * fine.
     *
     * Also note that on continuation calls USBX ignores the buffer and
     * requested_length arguments -- it uses the values captured on the
     * very first (UX_STATE_RESET) call. So always pass the original
     * full-buffer pointer/size; do NOT advance them by rx_count. */
    status = ux_device_class_cdc_acm_read_run(cdc_acm, usbx_cdc_tx_rx.rx_buffer,
        usbx_cdc_tx_rx.rx_length, &actual_length);
    /* Treat anything that is not "in progress" (UX_STATE_WAIT == 5) or
     * "completed OK" (UX_STATE_NEXT == 4) as an error.  USBX returns
     * UX_STATE_ERROR (3) and UX_STATE_EXIT (1) on different failure
     * paths inside _ux_device_class_cdc_acm_read_run(); using
     * "status < UX_STATE_IDLE" (< 2) would miss UX_STATE_ERROR and
     * UX_STATE_IDLE and leave the RX state machine stuck in WAIT with
     * no transfer rearmed.  Match USBX's own internal convention of
     * "status < UX_STATE_NEXT" so RESET/EXIT/IDLE/ERROR all enter the
     * fatal-error recovery branch. */
    if (status < UX_STATE_NEXT)
    {
      //Fatal error: stop everything
      usbx_cdc_tx_rx.rx_result = usbx_error;
      usbx_cdc_tx_rx.rx_count = 0;                     //discard current buffer
      usbx_cdc_tx_rx.rx_engine_state = UX_STATE_RESET; //reset RX state machine
      usbx_cdc_tx_rx.rx_pending = 0;
      usbx_cdc_tx_rx.rx_scheduled = 1; //keep engine active
    }
    else if (status == UX_STATE_NEXT)
    {
      /* Logical transfer complete. actual_length is the TOTAL number
       * of bytes USBX wrote into rx_buffer for this transfer; assign
       * (do not add) it to rx_count. */
      usbx_cdc_tx_rx.rx_count = actual_length;
      usbx_cdc_tx_rx.rx_result = usbx_success;
      usbx_cdc_tx_rx.rx_engine_state = UX_STATE_RESET;
      usbx_cdc_tx_rx.rx_pending = 0;
      usbx_cdc_tx_rx.rx_command_buffer = cdc_command_buffer;
      usbx_cdc_tx_rx.rx_command_length += usbx_cdc_tx_rx.rx_count;
      memcpy(usbx_cdc_tx_rx.rx_command_buffer, usbx_cdc_tx_rx.rx_buffer,
          usbx_cdc_tx_rx.rx_command_length);
      memset(usbx_cdc_tx_rx.rx_buffer, 0, usbx_cdc_tx_rx.rx_count);
      usbx_cdc_tx_rx.rx_count = 0;
      ShimTask_set(TASK_USB_PROCESS_CMD);
    }
    else if (status == UX_STATE_WAIT)
    {
      /* Partial reception: mark pending. Do NOT update rx_count here --
       * USBX is still accumulating chunks internally and *actual_length
       * is cumulative, not a delta (see comment above). */
      usbx_cdc_tx_rx.rx_pending = 1;
    }
    //else still waiting, do nothing
    break;
  default: //Unknown state; reset
    usbx_cdc_tx_rx.rx_engine_state = UX_STATE_RESET;
    break;
  }
}

usbx_cdc_acm_result_t USBX_CDC_ACM_Receive_To_RxBuf(VOID)
{
  return USBX_CDC_ACM_Receive(usbx_cdc_tx_rx.rx_command_buffer, usbx_cdc_tx_rx.rx_command_length);
}

VOID USBX_CDC_ACM_RxBuf_Reset(VOID)
{
  memset(usbx_cdc_tx_rx.rx_command_buffer, 0, usbx_cdc_tx_rx.rx_command_length);
  usbx_cdc_tx_rx.rx_command_length = 0;
}

usbx_cdc_acm_result_t USBX_CDC_ACM_Receive(uint8_t *buffer, uint16_t size)
{
  for (uint32_t i = 0; i < size; i++)
  {
    ShimDock_rxCallback(buffer[i]);
  }
  return usbx_success;
}

bool USBX_CDC_ACM_IsPortConfigured(void)
{
  return cdc_acm != UX_NULL
      && _ux_system_slave->ux_system_slave_device.ux_slave_device_state == UX_DEVICE_CONFIGURED;
}

/* Reports the COM port open state (configured + class active + DTR set) */
bool USBX_CDC_ACM_IsPortOpen(void)
{
  return cdc_port_open;
}

/* USER CODE END 1 */
