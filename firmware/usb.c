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

  usb_ep[0].in_buf  = (volatile uint8_t *)(USBCTRL_DPRAM_BASE + USB_DPRAM_FIXED_SIZE);
  usb_ep[0].out_buf = (volatile uint8_t *)(USBCTRL_DPRAM_BASE + USB_DPRAM_FIXED_SIZE);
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
    usb_ep[ep].in_buf = (volatile uint8_t *)(USBCTRL_DPRAM_BASE + usb_ep_buf_ptr);

    usb_dpram->ep_ctrl[ep-1].in = EP_CTRL_ENABLE_BITS |
        EP_CTRL_INTERRUPT_PER_BUFFER |
        (type << EP_CTRL_BUFFER_TYPE_LSB) |
        usb_ep_buf_ptr;
  }
  else
  {
    usb_ep[ep].out_buf = (volatile uint8_t *)(USBCTRL_DPRAM_BASE + usb_ep_buf_ptr);

    usb_dpram->ep_ctrl[ep-1].out = EP_CTRL_ENABLE_BITS |
        EP_CTRL_INTERRUPT_PER_BUFFER |
        (type << EP_CTRL_BUFFER_TYPE_LSB) |
        usb_ep_buf_ptr;
  }

  usb_ep_buf_ptr += size;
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
void usb_send(int ep, uint8_t *data, int size)
{
  for (int i = 0; i < size; i++)
    usb_ep[ep].in_buf[i] = data[i];

  usb_start_in_transfer(ep, size);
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
    status = usb_hw->buf_status;

    if (status & USB_BUFF_STATUS_EP0_OUT_BITS)
    {
      int size = usb_dpram->ep_buf_ctrl[0].out & USB_BUF_CTRL_LEN_MASK;

      if (usb_control_recv_callback)
      {
        usb_control_recv_callback((uint8_t *)usb_ep[0].out_buf, size);
        usb_control_recv_callback = NULL;
        usb_control_send_zlp();
      }
    }

    flags = status >> 2;

    for (int ep = 1; ep < USB_EP_NUM && flags > 0; ep++)
    {
      if (flags & 1) // IN
      {
        usb_send_callback(ep);
      }

      if (flags & 2) // OUT
      {
        int size = usb_dpram->ep_buf_ctrl[ep].out & USB_BUF_CTRL_LEN_MASK;
        int copy = size;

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

    usb_hw->buf_status = status;
  }
}
