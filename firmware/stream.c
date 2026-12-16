// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2022, Alex Taradov <alex@taradov.com>. All rights reserved.

/*- Includes ----------------------------------------------------------------*/
#include <stdint.h>
#include <stdbool.h>
#include "hardware/structs/sio.h"
#include "stream.h"
#include "capture.h"
#include "globals.h"

/*- Variables ---------------------------------------------------------------*/
static uint32_t g_stream_prev_time;

/*- Implementations ---------------------------------------------------------*/

//-----------------------------------------------------------------------------
void stream_putc(uint8_t c)
{
  while (0 == (sio_hw->fifo_st & SIO_FIFO_ST_RDY_BITS));
  sio_hw->fifo_wr = c;
}

//-----------------------------------------------------------------------------
void stream_write(const void *data, int size)
{
  const uint8_t *p = (const uint8_t *)data;

  for (int i = 0; i < size; i++)
    stream_putc(p[i]);
}

//-----------------------------------------------------------------------------
static void stream_put_uleb128(uint32_t v)
{
  do
  {
    uint8_t b = v & 0x7f;
    v >>= 7;
    if (v)
      b |= 0x80;
    stream_putc(b);
  } while (v);
}

//-----------------------------------------------------------------------------
void stream_response_begin(int speed)
{
  g_stream_prev_time = 0;

  stream_putc(STREAM_SYNC0);
  stream_putc(STREAM_SYNC1);
  stream_putc(STREAM_PROTOCOL_VERSION);
  stream_putc(speed);
}

//-----------------------------------------------------------------------------
static void stream_put_time(uint32_t time)
{
  stream_put_uleb128(time - g_stream_prev_time);
  g_stream_prev_time = time;
}

//-----------------------------------------------------------------------------
void stream_event(int event)
{
  stream_putc(StreamTag_Event);
  stream_putc(event);
}

//-----------------------------------------------------------------------------
void stream_send_info(void)
{
  stream_info_t info;

  info.protocol_version = STREAM_PROTOCOL_VERSION;
  info.speed            = g_capture_speed;
  info.trigger          = g_capture_trigger;
  info.limit            = g_capture_limit;
  info.limit_packets    = capture_limit_value();
  info.buffer_size      = BUFFER_SIZE * sizeof(uint32_t);
  info.fold             = g_stream_fold;

  stream_putc(StreamTag_Info);
  stream_write(&info, sizeof(info));
}

//-----------------------------------------------------------------------------
void stream_send_summary(void)
{
  stream_summary_t summary;

  summary.records = g_buffer_info.count;
  summary.errors  = g_buffer_info.errors;
  summary.resets  = g_buffer_info.resets;
  summary.frames  = g_buffer_info.frames;
  summary.folded  = g_buffer_info.folded;
  summary.speed   = g_buffer_info.fs ? CaptureSpeed_Full : CaptureSpeed_Low;

  stream_putc(StreamTag_Summary);
  stream_write(&summary, sizeof(summary));
}

//-----------------------------------------------------------------------------
static uint8_t stream_error_mask(uint32_t flags)
{
  uint8_t error = 0;

  if (flags & CAPTURE_ERROR_STUFF)
    error |= StreamFlag_Stuff;
  if (flags & CAPTURE_ERROR_CRC)
    error |= StreamFlag_CRC;
  if (flags & CAPTURE_ERROR_PID)
    error |= StreamFlag_PID;
  if (flags & CAPTURE_ERROR_SYNC)
    error |= StreamFlag_SYNC;
  if (flags & CAPTURE_ERROR_NBIT)
    error |= StreamFlag_NBIT;
  if (flags & CAPTURE_ERROR_SIZE)
    error |= StreamFlag_SIZE;

  return error;
}

//-----------------------------------------------------------------------------
static bool stream_is_data_pid(int pid)
{
  return pid == Pid_Data0 || pid == Pid_Data1 || pid == Pid_Data2 || pid == Pid_MData;
}

//-----------------------------------------------------------------------------
static void stream_packet(uint32_t flags, uint32_t time, uint8_t *data, uint32_t size)
{
  int pid = (size >= 2) ? (data[1] & 0x0f) : 0;
  bool error = (flags & CAPTURE_ERROR_MASK) != 0;
  uint8_t tag = StreamTag_Packet | pid;

  if (error)
    tag |= StreamTag_Error;

  stream_putc(tag);
  stream_put_time(time);

  if (error)
  {
    // Error packet payload is the complete raw packet, including SYNC and PID.
    stream_putc(stream_error_mask(flags));
    stream_put_uleb128(size);
    stream_write(data, size);
  }
  else
  {
    // Normal payload omits SYNC (from response speed), PID (from tag), and
    // for DATA packets the redundant CRC16 (recomputed by the receiver).
    if (stream_is_data_pid(pid))
    {
      uint32_t data_size = size >= 4 ? size - 4 : 0;

      stream_put_uleb128(data_size);
      stream_write(data + 2, data_size);
    }
    else if (size > 2)
    {
      stream_write(data + 2, size - 2);
    }
  }
}

//-----------------------------------------------------------------------------
static bool stream_record_is_sof(uint32_t flags, uint8_t *data, uint32_t size)
{
  if (flags & CAPTURE_LS_SOF)
    return true;

  return size >= 2 && (data[1] & 0x0f) == Pid_Sof;
}

//-----------------------------------------------------------------------------
static void stream_emit_record(uint32_t flags, uint32_t time, uint8_t *data, uint32_t size)
{
  if (flags & CAPTURE_RESET)
  {
    stream_putc(StreamTag_Reset);
    stream_put_time(time);
  }
  else if (flags & CAPTURE_LS_SOF)
  {
    stream_putc(StreamTag_LsSof);
    stream_put_time(time);
  }
  else
  {
    stream_packet(flags, time, data, size);
  }
}

//-----------------------------------------------------------------------------
void stream_buffer(void)
{
  int ptr = 0;
  bool folding = false;
  int fold_count = 0;

  for (int i = 0; i < g_buffer_info.count; i++)
  {
    uint32_t flags = g_buffer[ptr];
    uint32_t time  = g_buffer[ptr+1];
    uint32_t size  = flags & CAPTURE_SIZE_MASK;
    uint8_t *data  = (uint8_t *)&g_buffer[ptr+2];
    bool sof = stream_record_is_sof(flags, data, size);

    ptr += 2 + ((size + 3) / 4);

    if (g_stream_fold == StreamFold_Enabled)
    {
      if (folding)
      {
        if (!sof)
          continue;

        if (flags & CAPTURE_MAY_FOLD)
        {
          fold_count++;
          continue;
        }

        stream_putc(StreamTag_Folded);
        stream_put_uleb128(fold_count);
        fold_count = 0;
        folding = false;
      }

      if (sof && (flags & CAPTURE_MAY_FOLD))
      {
        folding = true;
        fold_count = 1;
        continue;
      }
    }

    stream_emit_record(flags, time, data, size);
  }

  if (folding && fold_count)
  {
    stream_putc(StreamTag_Folded);
    stream_put_uleb128(fold_count);
  }

  stream_send_summary();
}
