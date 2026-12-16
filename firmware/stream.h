// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2022, Alex Taradov <alex@taradov.com>. All rights reserved.

#ifndef _STREAM_H_
#define _STREAM_H_

/*- Includes ----------------------------------------------------------------*/
#include <stdint.h>
#include "utils.h"

/*- Definitions -------------------------------------------------------------*/
#define STREAM_SYNC0              0xa5
#define STREAM_SYNC1              0x5a
#define STREAM_PROTOCOL_VERSION   2

enum
{
  StreamTag_Reset   = 0x00,
  StreamTag_LsSof   = 0x01,
  StreamTag_Event   = 0x02,
  StreamTag_Summary = 0x03,
  StreamTag_Info    = 0x04,
  StreamTag_Folded  = 0x05,

  StreamTag_Packet  = 0x80,
  StreamTag_Error   = 0x40,
};

enum
{
  StreamEvent_WaitingTrigger = 1,
  StreamEvent_CaptureStarted = 2,
  StreamEvent_CaptureStopped = 3,
  StreamEvent_SyncError      = 4,
};

enum
{
  StreamFlag_Stuff = (1 << 0),
  StreamFlag_CRC   = (1 << 1),
  StreamFlag_PID   = (1 << 2),
  StreamFlag_SYNC  = (1 << 3),
  StreamFlag_NBIT  = (1 << 4),
  StreamFlag_SIZE  = (1 << 5),
};

// Single-byte bulk OUT commands.
enum
{
  StreamCmd_GetInfo          = 0x01,
  StreamCmd_StartCapture     = 0x02,
  StreamCmd_StopCapture      = 0x03,
  StreamCmd_DumpBuffer       = 0x04,

  StreamCmd_SetSpeedLow      = 0x81,
  StreamCmd_SetSpeedFull     = 0x82,
  StreamCmd_SetTriggerOn     = 0x83,
  StreamCmd_SetTriggerOff    = 0x84,
  StreamCmd_SetFoldOn        = 0x85,
  StreamCmd_SetFoldOff       = 0x86,
  StreamCmd_SetLimitBase     = 0x90, // 0x90..0x97 -> CaptureLimit enum
};

/*- Types -------------------------------------------------------------------*/
typedef struct PACK
{
  uint32_t protocol_version;
  uint32_t speed;
  uint32_t trigger;
  uint32_t limit;
  uint32_t limit_packets;
  uint32_t buffer_size;
  uint32_t fold;
} stream_info_t;

typedef struct PACK
{
  uint32_t records;
  uint32_t errors;
  uint32_t resets;
  uint32_t frames;
  uint32_t folded;
  uint32_t speed;
} stream_summary_t;

/*- Prototypes --------------------------------------------------------------*/
void stream_putc(uint8_t c);
void stream_write(const void *data, int size);
void stream_response_begin(int speed);
void stream_event(int event);
void stream_send_info(void);
void stream_send_summary(void);
void stream_buffer(void);

#endif // _STREAM_H_
