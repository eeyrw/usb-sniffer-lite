// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2022, Alex Taradov <alex@taradov.com>. All rights reserved.

/*- Includes ----------------------------------------------------------------*/
#include <stddef.h>
#include <stdint.h>
#include <stdbool.h>
#include "hardware/structs/sio.h"
#include "stream.h"
#include "capture.h"
#include "globals.h"

/*- Definitions -------------------------------------------------------------*/
// SIO FIFO words carry up to three stream bytes in bits 0..23. Bits 24..31
// hold the valid byte count (1..3), which makes partial words self-describing.
#define STREAM_FIFO_PAYLOAD     3

// Dump chunk encoding sink. The chunk payload is generated into RAM first so
// its length can be prefixed as a Chunk record. The extra margin lets the last
// record cross the requested budget without splitting a record.
#define STREAM_CHUNK_LIMIT_MAX  STREAM_DUMP_MAX_CHUNK
#define STREAM_CHUNK_BUF_TOTAL  (STREAM_DUMP_MAX_CHUNK + 2048)

/*- Types -------------------------------------------------------------------*/
typedef struct
{
  bool active;
  bool paused;
  bool done;
  int  index;
  int  ptr;
  bool folding;
  int  fold_count;
} stream_dump_state_t;

/*- Variables ---------------------------------------------------------------*/
static uint32_t g_stream_prev_time;
static stream_dump_state_t g_dump;

static uint8_t g_fifo_bytes[STREAM_FIFO_PAYLOAD];
static int g_fifo_len = 0;

static uint8_t g_chunk_buf[STREAM_CHUNK_BUF_TOTAL];
static uint8_t *g_sink_buf = NULL;
static int g_sink_cap = 0;
static int g_sink_len = 0;

/*- Implementations ---------------------------------------------------------*/

//-----------------------------------------------------------------------------
static void stream_fifo_putc(uint8_t c)
{
  g_fifo_bytes[g_fifo_len++] = c;

  if (g_fifo_len == STREAM_FIFO_PAYLOAD)
    stream_flush();
}

//-----------------------------------------------------------------------------
void stream_flush(void)
{
  if (!g_fifo_len)
    return;

  while (0 == (sio_hw->fifo_st & SIO_FIFO_ST_RDY_BITS));

  uint32_t word = (uint32_t)g_fifo_bytes[0] |
      ((uint32_t)g_fifo_bytes[1] << 8) |
      ((uint32_t)g_fifo_bytes[2] << 16) |
      ((uint32_t)g_fifo_len << 24);

  sio_hw->fifo_wr = word;
  g_fifo_len = 0;
}

//-----------------------------------------------------------------------------
void stream_putc(uint8_t c)
{
  if (g_sink_buf)
  {
    if (g_sink_len < g_sink_cap)
      g_sink_buf[g_sink_len++] = c;
    return;
  }

  stream_fifo_putc(c);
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
static void stream_response_begin_internal(uint8_t req_id, int speed, bool reset_time)
{
  if (reset_time)
    g_stream_prev_time = 0;

  stream_putc(STREAM_SYNC0);
  stream_putc(STREAM_SYNC1);
  stream_putc(STREAM_PROTOCOL_VERSION);
  stream_putc(req_id);
  stream_putc(speed);
}

//-----------------------------------------------------------------------------
void stream_response_begin(uint8_t req_id, int speed)
{
  stream_response_begin_internal(req_id, speed, true);
}

//-----------------------------------------------------------------------------
void stream_response_end(int status)
{
  stream_putc(StreamTag_End);
  stream_putc((uint8_t)status);
  stream_flush();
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
  stream_flush();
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
static void stream_emit_folded(int fold_count)
{
  stream_putc(StreamTag_Folded);
  stream_put_uleb128(fold_count);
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

        stream_emit_folded(fold_count);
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
    stream_emit_folded(fold_count);
}

//-----------------------------------------------------------------------------
static void stream_sink_begin(void)
{
  g_sink_buf = g_chunk_buf;
  g_sink_cap = (int)sizeof(g_chunk_buf);
  g_sink_len = 0;
}

//-----------------------------------------------------------------------------
static int stream_sink_end(void)
{
  int len = g_sink_len;

  g_sink_buf = NULL;
  g_sink_cap = 0;
  g_sink_len = 0;
  return len;
}

//-----------------------------------------------------------------------------
void stream_dump_begin(void)
{
  g_dump.active = true;
  g_dump.paused = false;
  g_dump.done = false;
  g_dump.index = 0;
  g_dump.ptr = 0;
  g_dump.folding = false;
  g_dump.fold_count = 0;
  g_stream_prev_time = 0;
}

//-----------------------------------------------------------------------------
void stream_dump_abort(void)
{
  g_dump.active = false;
  g_dump.paused = false;
  g_dump.done = false;
  g_dump.index = 0;
  g_dump.ptr = 0;
  g_dump.folding = false;
  g_dump.fold_count = 0;
}

//-----------------------------------------------------------------------------
bool stream_dump_set_paused(bool paused)
{
  if (!g_dump.active)
    return false;

  g_dump.paused = paused;
  return true;
}

//-----------------------------------------------------------------------------
bool stream_dump_is_active(void)
{
  return g_dump.active;
}

//-----------------------------------------------------------------------------
void stream_send_dump_chunk(uint8_t req_id, uint32_t max_bytes)
{
  int speed = g_buffer_info.fs ? CaptureSpeed_Full : CaptureSpeed_Low;

  stream_response_begin_internal(req_id, speed, false);

  if (!g_dump.active)
  {
    stream_response_end(StreamStatus_NoDump);
    return;
  }

  if (g_dump.paused)
  {
    stream_response_end(StreamStatus_Paused);
    return;
  }

  if (g_dump.done)
  {
    stream_response_end(StreamStatus_Eof);
    return;
  }

  int limit = max_bytes ? (int)max_bytes : STREAM_DUMP_DEFAULT_CHUNK;
  if (limit > STREAM_CHUNK_LIMIT_MAX)
    limit = STREAM_CHUNK_LIMIT_MAX;
  if (limit < 1)
    limit = 1;

  stream_sink_begin();

  while (g_dump.index < g_buffer_info.count)
  {
    uint32_t flags = g_buffer[g_dump.ptr];
    uint32_t time  = g_buffer[g_dump.ptr+1];
    uint32_t size  = flags & CAPTURE_SIZE_MASK;
    uint8_t *data  = (uint8_t *)&g_buffer[g_dump.ptr+2];
    bool sof = stream_record_is_sof(flags, data, size);
    int next_ptr = g_dump.ptr + 2 + ((int)(size + 3) / 4);

    if (g_sink_len >= limit)
      break;

    // Leave enough margin for one worst-case record unless the sink is empty.
    if (g_sink_len > 0 && g_sink_len + (int)size + 24 > g_sink_cap)
      break;

    bool emit = true;
    if (g_stream_fold == StreamFold_Enabled)
    {
      if (g_dump.folding)
      {
        if (!sof)
        {
          emit = false;
        }
        else if (flags & CAPTURE_MAY_FOLD)
        {
          g_dump.fold_count++;
          emit = false;
        }
        else
        {
          stream_emit_folded(g_dump.fold_count);
          g_dump.fold_count = 0;
          g_dump.folding = false;
        }
      }

      if (emit && sof && (flags & CAPTURE_MAY_FOLD))
      {
        g_dump.folding = true;
        g_dump.fold_count = 1;
        emit = false;
      }
    }

    if (emit)
      stream_emit_record(flags, time, data, size);

    g_dump.ptr = next_ptr;
    g_dump.index++;
  }

  if (g_dump.index >= g_buffer_info.count)
  {
    if (g_dump.folding && g_dump.fold_count)
      stream_emit_folded(g_dump.fold_count);

    g_dump.folding = false;
    g_dump.fold_count = 0;
    stream_send_summary();
    g_dump.done = true;
  }

  int len = stream_sink_end();

  if (len > 0)
  {
    stream_putc(StreamTag_Chunk);
    stream_put_uleb128((uint32_t)len);
    stream_write(g_chunk_buf, len);
  }

  stream_response_end(StreamStatus_Ok);
}
