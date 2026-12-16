// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2022, Alex Taradov <alex@taradov.com>. All rights reserved.

/*- Includes ----------------------------------------------------------------*/
#include <string.h>
#include <stdbool.h>
#include <stdalign.h>
#include "hardware/address_mapped.h"
#include "hardware/resets.h"
#include "hardware/structs/usb.h"
#include "hardware/structs/timer.h"
#include "pico/platform.h"
#include "utils.h"
#include "usb.h"
#include "usb_std.h"
#include "usb_descriptors.h"

/*- Definitions -------------------------------------------------------------*/
#define USB_DPRAM_FIXED_SIZE   0x100
#define USB_DPRAM_BUF_OFFSET   (USB_DPRAM_FIXED_SIZE + USB_CTRL_EP_SIZE*2)

/*- Types -------------------------------------------------------------------*/
typedef struct
{
  int      in_pid;
  volatile uint8_t *in_buf;
  volatile uint8_t *in_buf1;
  int      in_buf_count;
  uint32_t in_armed;
  bool     in_double_active;
  int      out_pid;
  volatile uint8_t *out_buf;
  uint8_t  *out_data;
  int      out_max;
} usb_ep_t;

/*- Variables ---------------------------------------------------------------*/
static int usb_ep_buf_ptr = 0;
static usb_ep_t usb_ep[USB_EP_NUM];
static void (*usb_control_recv_callback)(uint8_t *data, int size);

/*- Prototypes --------------------------------------------------------------*/


/*- Implementations ---------------------------------------------------------*/

//-----------------------------------------------------------------------------
void usb_hw_init(void)
{
  reset_block_mask(RESETS_RESET_USBCTRL_BITS);
  unreset_block_mask_wait_blocking(RESETS_RESET_USBCTRL_BITS);

  memset((void *)usb_dpram, 0, USB_DPRAM_SIZE);

  usb_hw->muxing = USB_USB_MUXING_TO_PHY_BITS | USB_USB_MUXING_SOFTCON_BITS;
  usb_hw->pwr = USB_USB_PWR_VBUS_DETECT_BITS | USB_USB_PWR_VBUS_DETECT_OVERRIDE_EN_BITS;
  usb_hw->main_ctrl = USB_MAIN_CTRL_CONTROLLER_EN_BITS;
  usb_hw->sie_ctrl = USB_SIE_CTRL_EP0_INT_1BUF_BITS;
  usb_hw->dev_addr_ctrl = 0;
  usb_hw->inte = USB_INTE_BUFF_STATUS_BITS | USB_INTE_SETUP_REQ_BITS | USB_INTE_BUS_RESET_BITS;

  usb_reset_endpoints();

  usb_attach();
}

//-----------------------------------------------------------------------------
void usb_attach(void)
{
  hw_set_bits(&usb_hw->sie_ctrl, USB_SIE_CTRL_PULLUP_EN_BITS);
}

//-----------------------------------------------------------------------------
void usb_detach(void)
{
  hw_clear_bits(&usb_hw->sie_ctrl, USB_SIE_CTRL_PULLUP_EN_BITS);
}

//-----------------------------------------------------------------------------
void usb_reset_endpoints(void)
{
  for (int i = 0; i < USB_EP_NUM-1; i++)
  {
    usb_dpram->ep_ctrl[i].in  = 0;
    usb_dpram->ep_ctrl[i].out = 0;
  }

  for (int i = 0; i < USB_EP_NUM; i++)
  {
    usb_dpram->ep_buf_ctrl[i].in  = 0;
    usb_dpram->ep_buf_ctrl[i].out = 0;
  }

  memset(&usb_ep, 0, sizeof(usb_ep));

  usb_ep_buf_ptr = USB_DPRAM_BUF_OFFSET;

  usb_ep[0].in_buf       = (volatile uint8_t *)(USBCTRL_DPRAM_BASE + USB_DPRAM_FIXED_SIZE);
  usb_ep[0].in_buf_count = 1;
  usb_ep[0].out_buf      = (volatile uint8_t *)(USBCTRL_DPRAM_BASE + USB_DPRAM_FIXED_SIZE);
}

//-----------------------------------------------------------------------------
void usb_configure_endpoint(usb_endpoint_descriptor_t *desc)
{
  int ep, dir, type, size;

  ep = desc->bEndpointAddress & USB_INDEX_MASK;
  dir = desc->bEndpointAddress & USB_DIRECTION_MASK;
  type = desc->bmAttributes & 0x03;
  size = desc->wMaxPacketSize & 0x3ff;

  if (ep < 1 || ep >= USB_EP_NUM)
    return;

  if (size <= 64)
    size = 64;
  else if (size <= 128)
    size = 128;
  else if (size <= 256)
    size = 256;
  else if (size <= 512)
    size = 512;
  else
    size = 1024;

  if (USB_IN_ENDPOINT == dir)
  {
    bool dbl = (ep != 0 && type == USB_BULK_ENDPOINT && size == 64);

    usb_ep[ep].in_buf       = (volatile uint8_t *)(USBCTRL_DPRAM_BASE + usb_ep_buf_ptr);
    usb_ep[ep].in_buf1      = dbl ? usb_ep[ep].in_buf + size : NULL;
    usb_ep[ep].in_buf_count = dbl ? 2 : 1;
    usb_ep[ep].in_armed     = 0;
    usb_ep[ep].in_double_active = false;

    usb_dpram->ep_ctrl[ep-1].in = EP_CTRL_ENABLE_BITS |
        EP_CTRL_INTERRUPT_PER_BUFFER |
        (type << EP_CTRL_BUFFER_TYPE_LSB) |
        usb_ep_buf_ptr;

    usb_ep_buf_ptr += dbl ? size * 2 : size;
  }
  else
  {
    usb_ep[ep].out_buf = (volatile uint8_t *)(USBCTRL_DPRAM_BASE + usb_ep_buf_ptr);

    usb_dpram->ep_ctrl[ep-1].out = EP_CTRL_ENABLE_BITS |
        EP_CTRL_INTERRUPT_PER_BUFFER |
        (type << EP_CTRL_BUFFER_TYPE_LSB) |
        usb_ep_buf_ptr;

    usb_ep_buf_ptr += size;
  }
}

//-----------------------------------------------------------------------------
bool usb_endpoint_configured(int ep, int dir)
{
  if (ep <= 0 || ep >= USB_EP_NUM)
    return false;

  if (USB_IN_ENDPOINT == dir)
    return (usb_dpram->ep_ctrl[ep-1].in & EP_CTRL_ENABLE_BITS) != 0;
  else
    return (usb_dpram->ep_ctrl[ep-1].out & EP_CTRL_ENABLE_BITS) != 0;
}

//-----------------------------------------------------------------------------
int usb_endpoint_get_status(int ep, int dir)
{
  if (ep <= 0 || ep >= USB_EP_NUM)
    return 0;

  if (USB_IN_ENDPOINT == dir)
    return (usb_dpram->ep_buf_ctrl[ep].in & USB_BUF_CTRL_STALL) != 0;
  else
    return (usb_dpram->ep_buf_ctrl[ep].out & USB_BUF_CTRL_STALL) != 0;
}

//-----------------------------------------------------------------------------
void usb_endpoint_set_feature(int ep, int dir)
{
  if (ep <= 0 || ep >= USB_EP_NUM)
    return;

  if (USB_IN_ENDPOINT == dir)
    usb_dpram->ep_buf_ctrl[ep].in = USB_BUF_CTRL_STALL;
  else
    usb_dpram->ep_buf_ctrl[ep].out = USB_BUF_CTRL_STALL;
}

//-----------------------------------------------------------------------------
void usb_endpoint_clear_feature(int ep, int dir)
{
  if (ep <= 0 || ep >= USB_EP_NUM)
    return;

  if (USB_IN_ENDPOINT == dir)
  {
    usb_ep[ep].in_pid = 0;
    usb_ep[ep].in_armed = 0;
    usb_ep[ep].in_double_active = false;
    usb_dpram->ep_buf_ctrl[ep].in &= ~USB_BUF_CTRL_STALL;
  }
  else
  {
    usb_ep[ep].out_pid = 0;
    usb_dpram->ep_buf_ctrl[ep].out &= ~USB_BUF_CTRL_STALL;
  }
}

//-----------------------------------------------------------------------------
void usb_set_address(int address)
{
  usb_hw->dev_addr_ctrl = address;
}

//-----------------------------------------------------------------------------
static void usb_start_in_transfer(int ep, int size)
{
  uint32_t v = size | USB_BUF_CTRL_FULL |
      (usb_ep[ep].in_pid ? USB_BUF_CTRL_DATA1_PID : 0);
  usb_ep[ep].in_pid ^= 1;

  usb_dpram->ep_buf_ctrl[ep].in = v;
  busy_wait_at_least_cycles(12);
  usb_dpram->ep_buf_ctrl[ep].in = v | USB_BUF_CTRL_AVAIL;
}

//-----------------------------------------------------------------------------
static void usb_start_out_transfer(int ep, int size)
{
  uint32_t v = size | (usb_ep[ep].out_pid ? USB_BUF_CTRL_DATA1_PID : 0);
  usb_ep[ep].out_pid ^= 1;

  usb_dpram->ep_buf_ctrl[ep].out = v;
  busy_wait_at_least_cycles(12);
  usb_dpram->ep_buf_ctrl[ep].out = v | USB_BUF_CTRL_AVAIL;
}

//-----------------------------------------------------------------------------
static void usb_in_copy(int ep, int buf_id, const uint8_t *data, int size)
{
  volatile uint8_t *buf = buf_id ? usb_ep[ep].in_buf1 : usb_ep[ep].in_buf;

  for (int i = 0; i < size; i++)
    buf[i] = data[i];
}

//-----------------------------------------------------------------------------
static void usb_in_write_control32(int ep, uint16_t ctrl0, uint16_t ctrl1)
{
  uint32_t value = (uint32_t)ctrl0 | ((uint32_t)ctrl1 << 16);

  usb_dpram->ep_buf_ctrl[ep].in = value &
      ~(USB_BUF_CTRL_AVAIL | (USB_BUF_CTRL_AVAIL << 16));
  busy_wait_at_least_cycles(12);
  usb_dpram->ep_buf_ctrl[ep].in = value;
}

//-----------------------------------------------------------------------------
static void usb_in_write_control16(int ep, int buf_id, uint16_t ctrl)
{
  volatile uint16_t *reg = (volatile uint16_t *)&usb_dpram->ep_buf_ctrl[ep].in;

  reg[buf_id] = ctrl & ~USB_BUF_CTRL_AVAIL;
  busy_wait_at_least_cycles(12);
  reg[buf_id] = ctrl;
}

//-----------------------------------------------------------------------------
static uint16_t usb_in_make_control(int ep, int size, bool reset_sel)
{
  uint16_t ctrl = (uint16_t)size | USB_BUF_CTRL_FULL | USB_BUF_CTRL_AVAIL;

  if (usb_ep[ep].in_pid)
    ctrl |= USB_BUF_CTRL_DATA1_PID;

  usb_ep[ep].in_pid ^= 1;

  if (reset_sel)
    ctrl |= USB_BUF_CTRL_SEL; // reset buffer selector to buffer 0 (bit 12)

  return ctrl;
}

//-----------------------------------------------------------------------------
bool usb_in_idle(int ep)
{
  if (ep <= 0 || ep >= USB_EP_NUM)
    return false;
  return usb_ep[ep].in_armed == 0;
}

//-----------------------------------------------------------------------------
bool usb_in_can_rearm(int ep, int *buf_id)
{
  if (ep <= 0 || ep >= USB_EP_NUM || !usb_ep[ep].in_double_active)
    return false;

  if (usb_ep[ep].in_armed == 1)
  {
    if (buf_id)
      *buf_id = 1;
    return true;
  }

  if (usb_ep[ep].in_armed == 2)
  {
    if (buf_id)
      *buf_id = 0;
    return true;
  }

  return false;
}

//-----------------------------------------------------------------------------
bool usb_in_start_single(int ep, const uint8_t *data, int size)
{
  if (ep <= 0 || ep >= USB_EP_NUM || size < 0 || size > 64)
    return false;
  if (usb_ep[ep].in_armed != 0)
    return false;

  // Single-buffer mode: clear the double-buffer bit so the controller always
  // uses buffer 0.
  usb_dpram->ep_ctrl[ep-1].in &= ~EP_CTRL_DOUBLE_BUFFERED_BITS;
  usb_ep[ep].in_double_active = false;

  usb_in_copy(ep, 0, data, size);
  uint16_t ctrl0 = usb_in_make_control(ep, size, true);

  usb_in_write_control32(ep, ctrl0, 0);
  usb_ep[ep].in_armed = 1;
  return true;
}

//-----------------------------------------------------------------------------
bool usb_in_start_double(int ep, const uint8_t *data0, int size0,
    const uint8_t *data1, int size1)
{
  if (ep <= 0 || ep >= USB_EP_NUM || usb_ep[ep].in_buf_count != 2)
    return false;
  if (usb_ep[ep].in_armed != 0)
    return false;
  if (size0 < 0 || size0 > 64 || size1 < 0 || size1 > 64)
    return false;

  usb_dpram->ep_ctrl[ep-1].in |= EP_CTRL_DOUBLE_BUFFERED_BITS;
  usb_ep[ep].in_double_active = true;

  usb_in_copy(ep, 0, data0, size0);
  usb_in_copy(ep, 1, data1, size1);

  uint16_t ctrl0 = usb_in_make_control(ep, size0, true);
  uint16_t ctrl1 = usb_in_make_control(ep, size1, false);

  usb_in_write_control32(ep, ctrl0, ctrl1);
  usb_ep[ep].in_armed = 3;
  return true;
}

//-----------------------------------------------------------------------------
bool usb_in_rearm(int ep, int buf_id, const uint8_t *data, int size)
{
  if (ep <= 0 || ep >= USB_EP_NUM || buf_id < 0 || buf_id > 1)
    return false;
  if (!usb_ep[ep].in_double_active || size < 0 || size > 64)
    return false;
  if (usb_ep[ep].in_armed & (1u << buf_id))
    return false;

  usb_in_copy(ep, buf_id, data, size);
  uint16_t ctrl = usb_in_make_control(ep, size, false);

  usb_in_write_control16(ep, buf_id, ctrl);
  usb_ep[ep].in_armed |= (1u << buf_id);
  return true;
}

//-----------------------------------------------------------------------------
void usb_send(int ep, uint8_t *data, int size)
{
  if (ep == 0)
  {
    for (int i = 0; i < size; i++)
      usb_ep[0].in_buf[i] = data[i];

    usb_start_in_transfer(0, size);
    return;
  }

  if (usb_in_idle(ep))
    usb_in_start_single(ep, data, size);
}

//-----------------------------------------------------------------------------
void usb_recv(int ep, uint8_t *data, int size)
{
  usb_ep[ep].out_data = data;
  usb_ep[ep].out_max  = size;
  usb_start_out_transfer(ep, size);
}

//-----------------------------------------------------------------------------
static bool usb_wait_ep0_in(void)
{
  uint32_t start = timer_hw->timelr;

  while (0 == (usb_hw->buf_status & USB_BUFF_STATUS_EP0_IN_BITS))
  {
    if (usb_hw->sie_status & USB_SIE_STATUS_BUS_RESET_BITS)
      return false;

    if ((uint32_t)(timer_hw->timelr - start) > 500000)
      return false;
  }

  usb_hw->buf_status = USB_BUFF_STATUS_EP0_IN_BITS;
  return true;
}

//-----------------------------------------------------------------------------
void usb_control_send_zlp(void)
{
  usb_start_in_transfer(0, 0);
  usb_wait_ep0_in();
}

//-----------------------------------------------------------------------------
void usb_control_stall(void)
{
  usb_hw->ep_stall_arm = USB_EP_STALL_ARM_EP0_IN_BITS | USB_EP_STALL_ARM_EP0_OUT_BITS;
  usb_dpram->ep_buf_ctrl[0].in = USB_BUF_CTRL_STALL;
  usb_dpram->ep_buf_ctrl[0].out = USB_BUF_CTRL_STALL;
}

//-----------------------------------------------------------------------------
void usb_control_send(uint8_t *data, int size)
{
  while (size)
  {
    int transfer_size = LIMIT(size, usb_device_descriptor.bMaxPacketSize0);

    for (int i = 0; i < transfer_size; i++)
      usb_ep[0].in_buf[i] = data[i];

    usb_start_in_transfer(0, transfer_size);

    if (!usb_wait_ep0_in())
      return;

    size -= transfer_size;
    data += transfer_size;
  }

  usb_start_out_transfer(0, USB_CTRL_EP_SIZE);
}

//-----------------------------------------------------------------------------
void usb_control_recv(void (*callback)(uint8_t *data, int size))
{
  usb_control_recv_callback = callback;

  usb_start_out_transfer(0, USB_CTRL_EP_SIZE);
}

//-----------------------------------------------------------------------------
void usb_task(void)
{
  uint32_t status = usb_hw->ints;
  uint32_t flags;

  if (status & USB_INTS_BUS_RESET_BITS)
  {
    usb_hw->sie_status = USB_SIE_STATUS_BUS_RESET_BITS;
    usb_hw->dev_addr_ctrl = 0;

    usb_reset_endpoints();
    usb_std_bus_reset();
    usb_configuration_callback(0);
  }

  if (status & USB_INTS_SETUP_REQ_BITS)
  {
    usb_request_t *request = (usb_request_t *)usb_dpram->setup_packet;

    usb_ep[0].in_pid  = 1;
    usb_ep[0].out_pid = 1;

    usb_hw->sie_status = USB_SIE_STATUS_SETUP_REC_BITS;

    if (!usb_handle_standard_request(request))
      usb_control_stall();
  }

  if (status & USB_INTS_BUFF_STATUS_BITS)
  {
    uint32_t buf_status = usb_hw->buf_status;

    if (buf_status & USB_BUFF_STATUS_EP0_OUT_BITS)
    {
      int size = usb_dpram->ep_buf_ctrl[0].out & USB_BUF_CTRL_LEN_MASK;

      usb_hw->buf_status = USB_BUFF_STATUS_EP0_OUT_BITS;

      if (usb_control_recv_callback)
      {
        usb_control_recv_callback((uint8_t *)usb_ep[0].out_buf, size);
        usb_control_recv_callback = NULL;
        usb_control_send_zlp();
      }
    }

    flags = buf_status >> 2;

    for (int ep = 1; ep < USB_EP_NUM && flags > 0; ep++)
    {
      uint32_t in_bit = 1u << (ep * 2);

      if (buf_status & in_bit)
      {
        if (usb_ep[ep].in_buf_count > 1)
        {
          // Double buffering can complete both buffers before the status bit is
          // cleared; clearing it re-sets immediately, so loop until drained.
          while (usb_hw->buf_status & in_bit)
          {
            int buf_id = (usb_hw->buf_cpu_should_handle & in_bit) ? 1 : 0;

            usb_hw->buf_status = in_bit;

            if (usb_ep[ep].in_double_active)
              usb_ep[ep].in_armed &= ~(1u << buf_id);
            else
            {
              usb_ep[ep].in_armed = 0;
              usb_ep[ep].in_double_active = false;
            }

            usb_send_callback(ep);
          }
        }
        else
        {
          usb_hw->buf_status = in_bit;
          usb_ep[ep].in_armed = 0;
          usb_send_callback(ep);
        }
      }

      if (flags & 2) // OUT
      {
        uint32_t out_bit = in_bit << 1;
        int size = usb_dpram->ep_buf_ctrl[ep].out & USB_BUF_CTRL_LEN_MASK;
        int copy = size;

        usb_hw->buf_status = out_bit;

        if (usb_ep[ep].out_data && copy > usb_ep[ep].out_max)
          copy = usb_ep[ep].out_max;

        if (usb_ep[ep].out_data)
        {
          for (int i = 0; i < copy; i++)
            usb_ep[ep].out_data[i] = usb_ep[ep].out_buf[i];
        }

        usb_recv_callback(ep, copy);
      }

      flags >>= 2;
    }
  }
}
