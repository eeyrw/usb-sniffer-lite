// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2022, Alex Taradov <alex@taradov.com>. All rights reserved.

/*- Includes ----------------------------------------------------------------*/
#include <stdlib.h>
#include <stdint.h>
#include <stdbool.h>
#include <string.h>
#include "hardware/clocks.h"
#include "hardware/structs/sio.h"
#include "hardware/structs/timer.h"
#include "pico/unique_id.h"
#include "hal_gpio.h"
#include "capture.h"
#include "globals.h"
#include "utils.h"
#include "usb.h"
#include "usb_descriptors.h"

/*- Definitions -------------------------------------------------------------*/
// PIO capture timing is tuned for exactly 120 MHz (10 PIO cycles per USB bit)
#define F_CPU      120000000

#define USB_BUFFER_SIZE    64
#define SEND_TIMEOUT       2000 // us
#define STATUS_TIMEOUT     500000 // us

HAL_GPIO_PIN(LED_O, 0, 25, GPIO_FUNC_SIO)
HAL_GPIO_PIN(LED_R, 0, 26, GPIO_FUNC_SIO)

/*- Variables ---------------------------------------------------------------*/
static uint8_t app_recv_buffer[USB_BUFFER_SIZE];
static uint8_t app_send_buffer[USB_BUFFER_SIZE];
static int app_send_buffer_ptr = 0;
static bool app_send_zlp = false;
static bool app_send_pending = false;
static bool app_recv_pending = false;
static bool app_configured = false;

/*- Implementations ---------------------------------------------------------*/

//-----------------------------------------------------------------------------
static void sys_init(void)
{
  // The PIO capture program is timed for 120 MHz clk_sys, so keep the system
  // clock exact instead of using the SDK default (or overclocked) frequency.
  if (!set_sys_clock_khz(F_CPU / 1000, false))
  {
    while (1);
  }

  clock_configure_undivided(clk_peri, 0, CLOCKS_CLK_PERI_CTRL_AUXSRC_VALUE_CLK_SYS, F_CPU);
}

//-----------------------------------------------------------------------------
static void serial_number_init(void)
{
  pico_unique_board_id_t id;
  uint32_t sn = 5381;

  pico_get_unique_board_id(&id);

  for (int i = 0; i < PICO_UNIQUE_BOARD_ID_SIZE_BYTES; i++)
    sn = ((sn << 5) + sn) ^ id.id[i];

  for (int i = 0; i < 8; i++)
    usb_serial_number[i] = "0123456789ABCDEF"[(sn >> (i * 4)) & 0xf];

  usb_serial_number[8] = 0;
}

//-----------------------------------------------------------------------------
static void timer_init(void)
{
  timer_hw->alarm[0] = timer_hw->timelr + STATUS_TIMEOUT;
}

//-----------------------------------------------------------------------------
static void status_timer_task(void)
{
  if (timer_hw->intr & TIMER_INTR_ALARM_0_BITS)
  {
    timer_hw->intr = TIMER_INTR_ALARM_0_BITS;
    timer_hw->alarm[0] = timer_hw->timelr + STATUS_TIMEOUT;
    HAL_GPIO_LED_O_toggle();
  }
}

//-----------------------------------------------------------------------------
static void reset_send_timeout(void)
{
  timer_hw->alarm[1] = timer_hw->timelr + SEND_TIMEOUT;
}

//-----------------------------------------------------------------------------
static bool send_timeout(void)
{
  if (timer_hw->intr & TIMER_INTR_ALARM_1_BITS)
  {
    timer_hw->intr = TIMER_INTR_ALARM_1_BITS;
    return true;
  }
  return false;
}

//-----------------------------------------------------------------------------
static void send_buffer(void)
{
  usb_send(USB_VENDOR_EP_SEND, app_send_buffer, app_send_buffer_ptr);

  app_send_zlp = (USB_BUFFER_SIZE == app_send_buffer_ptr);
  app_send_pending = true;
  app_send_buffer_ptr = 0;
}

//-----------------------------------------------------------------------------
static void vendor_send_callback(int size)
{
  (void)size;
  app_send_pending = false;
}

//-----------------------------------------------------------------------------
static void stream_task(void)
{
  if (!app_configured)
  {
    while (sio_hw->fifo_st & SIO_FIFO_ST_VLD_BITS)
      (void)sio_hw->fifo_rd;
    return;
  }

  if (app_send_pending)
    return;

  while (sio_hw->fifo_st & SIO_FIFO_ST_VLD_BITS)
  {
    app_send_buffer[app_send_buffer_ptr++] = sio_hw->fifo_rd;

    reset_send_timeout();

    if (USB_BUFFER_SIZE == app_send_buffer_ptr)
    {
      send_buffer();
      break;
    }
  }
}

//-----------------------------------------------------------------------------
static void send_timer_task(void)
{
  if (send_timeout())
  {
    if (app_send_pending)
    {
      // Retry after the outstanding IN transfer completes.
      reset_send_timeout();
    }
    else if (app_send_zlp || app_send_buffer_ptr)
    {
      send_buffer();
    }
  }
}

//-----------------------------------------------------------------------------
void usb_configuration_callback(int config)
{
  app_configured = (config != 0);
  app_send_pending = false;
  app_send_zlp = false;
  app_send_buffer_ptr = 0;
  app_recv_pending = false;

  if (!app_configured)
    return;

  app_recv_pending = true;
  usb_recv(USB_VENDOR_EP_RECV, app_recv_buffer, sizeof(app_recv_buffer));
}

//-----------------------------------------------------------------------------
static char lower(char c)
{
  if ('A' <= c && c <= 'Z')
    return c - ('A' - 'a');
  return c;
}

//-----------------------------------------------------------------------------
static void vendor_recv_callback(int size)
{
  app_recv_pending = false;

  if (!app_configured)
    return;

  for (int i = 0; i < size; i++)
    capture_command(lower(app_recv_buffer[i]));

  app_recv_pending = true;
  usb_recv(USB_VENDOR_EP_RECV, app_recv_buffer, sizeof(app_recv_buffer));
}

//-----------------------------------------------------------------------------
void set_error(bool error)
{
  HAL_GPIO_LED_R_write(error);
}

//-----------------------------------------------------------------------------
int main(void)
{
  sys_init();
  timer_init();
  usb_init();
  usb_set_callback(USB_VENDOR_EP_SEND, vendor_send_callback);
  usb_set_callback(USB_VENDOR_EP_RECV, vendor_recv_callback);
  serial_number_init();
  capture_init();

  HAL_GPIO_LED_O_out();
  HAL_GPIO_LED_O_clr();

  HAL_GPIO_LED_R_out();
  HAL_GPIO_LED_R_clr();

  while (1)
  {
    usb_task();
    stream_task();
    send_timer_task();
    status_timer_task();
  }

  return 0;
}
