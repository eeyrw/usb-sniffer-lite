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
#include "command.h"
#include "globals.h"
#include "utils.h"
#include "usb.h"
#include "usb_descriptors.h"
#include "stream.h"

/*- Definitions -------------------------------------------------------------*/
// PIO capture timing is tuned for exactly 120 MHz (10 PIO cycles per USB bit)
#define F_CPU      120000000

#define USB_BUFFER_SIZE    64
#define TX_QUEUE_SIZE      256
#define SEND_TIMEOUT       2000 // us
#define STATUS_TIMEOUT     500000 // us

HAL_GPIO_PIN(LED_O, 0, 25, GPIO_FUNC_SIO)
HAL_GPIO_PIN(LED_R, 0, 26, GPIO_FUNC_SIO)

/*- Variables ---------------------------------------------------------------*/
static uint8_t app_recv_buffer[USB_BUFFER_SIZE];

static uint8_t tx_queue[TX_QUEUE_SIZE];
static int tx_head = 0;
static int tx_tail = 0;
static int tx_count = 0;

static bool app_send_zlp = false;
static bool send_flush_due = false;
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
static void send_timer_task(void)
{
  if (timer_hw->intr & TIMER_INTR_ALARM_1_BITS)
  {
    timer_hw->intr = TIMER_INTR_ALARM_1_BITS;
    send_flush_due = true;
  }
}

//-----------------------------------------------------------------------------
static int tx_free(void)
{
  return TX_QUEUE_SIZE - tx_count;
}

//-----------------------------------------------------------------------------
static void tx_push_byte(uint8_t b)
{
  tx_queue[tx_head] = b;
  tx_head = (tx_head + 1) % TX_QUEUE_SIZE;
  tx_count++;
}

//-----------------------------------------------------------------------------
static int tx_peek(int offset, uint8_t *dst, int size)
{
  int avail = tx_count - offset;
  if (size > avail)
    size = avail;
  if (size < 0)
    size = 0;

  for (int i = 0; i < size; i++)
    dst[i] = tx_queue[(tx_tail + offset + i) % TX_QUEUE_SIZE];

  return size;
}

//-----------------------------------------------------------------------------
static void tx_consume(int size)
{
  tx_tail = (tx_tail + size) % TX_QUEUE_SIZE;
  tx_count -= size;
}

//-----------------------------------------------------------------------------
static void tx_pump(void)
{
  uint8_t pkt0[USB_BUFFER_SIZE];
  uint8_t pkt1[USB_BUFFER_SIZE];

  if (!app_configured)
    return;

  if (send_flush_due && !tx_count && !app_send_zlp)
    send_flush_due = false;

  if (usb_in_idle(USB_VENDOR_EP_SEND))
  {
    if (tx_count >= 2 * USB_BUFFER_SIZE)
    {
      tx_peek(0, pkt0, USB_BUFFER_SIZE);
      tx_peek(USB_BUFFER_SIZE, pkt1, USB_BUFFER_SIZE);

      if (usb_in_start_double(USB_VENDOR_EP_SEND, pkt0, USB_BUFFER_SIZE,
            pkt1, USB_BUFFER_SIZE))
      {
        tx_consume(2 * USB_BUFFER_SIZE);
        app_send_zlp = true;
      }
    }
    else if (send_flush_due && tx_count)
    {
      int size = tx_peek(0, pkt0, USB_BUFFER_SIZE);

      if (usb_in_start_single(USB_VENDOR_EP_SEND, pkt0, size))
      {
        tx_consume(size);
        app_send_zlp = (size == USB_BUFFER_SIZE);
        if (!tx_count)
          send_flush_due = false;
      }
    }
    else if (send_flush_due && app_send_zlp)
    {
      if (usb_in_start_single(USB_VENDOR_EP_SEND, pkt0, 0))
      {
        app_send_zlp = false;
        send_flush_due = false;
      }
    }
    else if (send_flush_due)
    {
      send_flush_due = false;
    }
    return;
  }

  int buf_id;

  if (usb_in_can_rearm(USB_VENDOR_EP_SEND, &buf_id))
  {
    if (tx_count >= USB_BUFFER_SIZE)
    {
      tx_peek(0, pkt0, USB_BUFFER_SIZE);

      if (usb_in_rearm(USB_VENDOR_EP_SEND, buf_id, pkt0, USB_BUFFER_SIZE))
      {
        tx_consume(USB_BUFFER_SIZE);
        app_send_zlp = true;
      }
    }
    else if (send_flush_due && tx_count)
    {
      int size = tx_peek(0, pkt0, USB_BUFFER_SIZE);

      if (usb_in_rearm(USB_VENDOR_EP_SEND, buf_id, pkt0, size))
      {
        tx_consume(size);
        app_send_zlp = (size == USB_BUFFER_SIZE);
        if (!tx_count)
          send_flush_due = false;
      }
    }
    else if (send_flush_due && app_send_zlp)
    {
      if (usb_in_rearm(USB_VENDOR_EP_SEND, buf_id, pkt0, 0))
      {
        app_send_zlp = false;
        send_flush_due = false;
      }
    }
    else if (send_flush_due)
    {
      send_flush_due = false;
    }
  }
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

  while ((sio_hw->fifo_st & SIO_FIFO_ST_VLD_BITS) && tx_free() >= 3)
  {
    uint32_t word = sio_hw->fifo_rd;
    int count = word >> 24;

    if (count < 1 || count > 3)
      continue;

    for (int i = 0; i < count; i++)
      tx_push_byte((uint8_t)(word >> (i * 8)));

    reset_send_timeout();
    send_flush_due = false;
  }
}

//-----------------------------------------------------------------------------
void usb_configuration_callback(int config)
{
  app_configured = (config != 0);
  app_send_zlp = false;
  send_flush_due = false;
  tx_head = 0;
  tx_tail = 0;
  tx_count = 0;

  if (!app_configured)
  {
    app_recv_pending = false;
    command_rx_reset();
    return;
  }

  if (command_ring_free_frames() >= COMMAND_USB_MAX_FRAMES)
  {
    app_recv_pending = true;
    usb_recv(USB_VENDOR_EP_RECV, app_recv_buffer, sizeof(app_recv_buffer));
  }
  else
  {
    app_recv_pending = false;
  }
}

//-----------------------------------------------------------------------------
static void vendor_recv_callback(int size)
{
  app_recv_pending = false;

  if (!app_configured)
    return;

  command_rx_feed(app_recv_buffer, size);

  if (command_ring_free_frames() >= COMMAND_USB_MAX_FRAMES)
  {
    app_recv_pending = true;
    usb_recv(USB_VENDOR_EP_RECV, app_recv_buffer, sizeof(app_recv_buffer));
  }
}

//-----------------------------------------------------------------------------
static void rx_rearm_task(void)
{
  if (!app_configured || app_recv_pending)
    return;

  if (command_ring_free_frames() >= COMMAND_USB_MAX_FRAMES)
  {
    app_recv_pending = true;
    usb_recv(USB_VENDOR_EP_RECV, app_recv_buffer, sizeof(app_recv_buffer));
  }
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
  command_ring_init();
  usb_init();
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
    tx_pump();
    rx_rearm_task();
    status_timer_task();
  }

  return 0;
}
