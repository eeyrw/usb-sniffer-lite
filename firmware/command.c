// SPDX-License-Identifier: BSD-3-Clause
// Shared command ring between core 0 (USB producer) and core 1 (capture consumer).

/*- Includes ----------------------------------------------------------------*/
#include <stddef.h>
#include <stdint.h>
#include <stdbool.h>
#include "command.h"

/*- Variables ---------------------------------------------------------------*/
static volatile uint32_t g_cmd_ring[COMMAND_RING_CAPACITY][2];
static volatile uint32_t g_cmd_head = 0;
static volatile uint32_t g_cmd_tail = 0;

static uint8_t g_rx_frame[STREAM_CMD_FRAME_SIZE];
static int g_rx_len = 0;

/*- Implementations ---------------------------------------------------------*/

//-----------------------------------------------------------------------------
static void command_dmb(void)
{
  __asm volatile("dmb" ::: "memory");
}

//-----------------------------------------------------------------------------
void command_ring_init(void)
{
  g_cmd_head = 0;
  g_cmd_tail = 0;
  command_rx_reset();
}

//-----------------------------------------------------------------------------
int command_ring_free_frames(void)
{
  uint32_t used = g_cmd_head - g_cmd_tail;
  return (int)(COMMAND_RING_CAPACITY - used);
}

//-----------------------------------------------------------------------------
bool command_ring_push_frame(const uint8_t frame[STREAM_CMD_FRAME_SIZE])
{
  if (!command_ring_free_frames())
    return false;

  uint32_t head = g_cmd_head;
  uint32_t idx = head % COMMAND_RING_CAPACITY;
  uint32_t w0 = (uint32_t)frame[0] |
      ((uint32_t)frame[1] << 8) |
      ((uint32_t)frame[2] << 16) |
      ((uint32_t)frame[3] << 24);
  uint32_t w1 = (uint32_t)frame[4] |
      ((uint32_t)frame[5] << 8) |
      ((uint32_t)frame[6] << 16) |
      ((uint32_t)frame[7] << 24);

  g_cmd_ring[idx][0] = w0;
  g_cmd_ring[idx][1] = w1;
  command_dmb();
  g_cmd_head = head + 1;
  command_dmb();
  return true;
}

//-----------------------------------------------------------------------------
void command_rx_reset(void)
{
  g_rx_len = 0;
}

//-----------------------------------------------------------------------------
static void command_rx_resync(uint8_t b)
{
  if (b == STREAM_CMD_SYNC0)
  {
    g_rx_frame[0] = b;
    g_rx_len = 1;
  }
  else
  {
    g_rx_len = 0;
  }
}

//-----------------------------------------------------------------------------
void command_rx_feed(const uint8_t *data, int size)
{
  for (int i = 0; i < size; i++)
  {
    uint8_t b = data[i];

    if (g_rx_len == 0)
    {
      if (b == STREAM_CMD_SYNC0)
        g_rx_frame[g_rx_len++] = b;
      continue;
    }

    if (g_rx_len == 1)
    {
      if (b == STREAM_CMD_SYNC1)
        g_rx_frame[g_rx_len++] = b;
      else
        command_rx_resync(b);
      continue;
    }

    if (g_rx_len == 2)
    {
      if (b == STREAM_PROTOCOL_VERSION)
        g_rx_frame[g_rx_len++] = b;
      else if (b == STREAM_CMD_SYNC0)
        g_rx_len = 1;
      else if (b == STREAM_CMD_SYNC1 && g_rx_frame[0] == STREAM_CMD_SYNC0)
      {
        g_rx_frame[1] = b;
        g_rx_len = 2;
      }
      else
        g_rx_len = 0;
      continue;
    }

    g_rx_frame[g_rx_len++] = b;

    if (g_rx_len == STREAM_CMD_FRAME_SIZE)
    {
      command_ring_push_frame(g_rx_frame);
      g_rx_len = 0;
    }
  }
}

//-----------------------------------------------------------------------------
bool command_ring_peek(stream_cmd_t *cmd)
{
  uint32_t tail = g_cmd_tail;
  if (tail == g_cmd_head)
    return false;

  command_dmb();
  uint32_t idx = tail % COMMAND_RING_CAPACITY;
  uint32_t w0 = g_cmd_ring[idx][0];
  uint32_t w1 = g_cmd_ring[idx][1];

  cmd->req_id = (uint8_t)(w0 >> 24);
  cmd->opcode = (uint8_t)(w1 & 0xff);
  cmd->arg    = (w1 >> 8) & 0xffffff;
  return true;
}

//-----------------------------------------------------------------------------
void command_ring_consume(void)
{
  command_dmb();
  g_cmd_tail++;
  command_dmb();
}
