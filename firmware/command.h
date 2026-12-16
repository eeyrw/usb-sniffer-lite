// SPDX-License-Identifier: BSD-3-Clause
// Shared command ring between core 0 (USB producer) and core 1 (capture consumer).

#ifndef _COMMAND_H_
#define _COMMAND_H_

/*- Includes ----------------------------------------------------------------*/
#include <stdbool.h>
#include <stdint.h>
#include "stream.h"

/*- Definitions -------------------------------------------------------------*/
#define COMMAND_RING_CAPACITY     32
#define COMMAND_USB_MAX_FRAMES    (64 / STREAM_CMD_FRAME_SIZE)

/*- Prototypes --------------------------------------------------------------*/
void command_ring_init(void);

// Core 0 side
int command_ring_free_frames(void);
bool command_ring_push_frame(const uint8_t frame[STREAM_CMD_FRAME_SIZE]);
void command_rx_reset(void);
void command_rx_feed(const uint8_t *data, int size);

// Core 1 side
bool command_ring_peek(stream_cmd_t *cmd);
void command_ring_consume(void);

#endif // _COMMAND_H_
