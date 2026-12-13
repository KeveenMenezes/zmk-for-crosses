/*
 * Clipboard bridge: actions triggered by the &clip_* behaviors (behavior_clip.c).
 *
 * SPDX-License-Identifier: MIT
 */

#pragma once

enum zmk_clip_action {
    ZMK_CLIP_PULL,
    ZMK_CLIP_B64,
    ZMK_CLIP_TYPE,
    ZMK_CLIP_SEND,
    ZMK_CLIP_CLEAR,
};

/* Called from the behavior press handler (system work queue). */
void zmk_clip_action(enum zmk_clip_action action);

/*
 * Wire protocol v2 (docs/clipboard.md). Every message is one Raw HID report of CLIP_MSG_SIZE bytes
 * (CONFIG_RAW_HID_REPORT_SIZE, 32 to 62); byte 0 is the command, multi-byte integers are little
 * endian, unused bytes are zero.
 */

/* keyboard -> host */
#define CLIP_KB_PULL_REQUEST 0xC1 /* [1] version, [2..5] max length, [6] report size */
#define CLIP_KB_ACK 0xC2          /* [1] tag, [2..5] total length */
#define CLIP_KB_NACK 0xC3         /* [1] tag, [2] reason, [3..4] expected seq */
#define CLIP_KB_SEND_BEGIN 0xC4   /* as CLIP_HOST_BEGIN, plus [31] relay window (chunks) */
#define CLIP_KB_SEND_CHUNK 0xC5   /* same layout as CLIP_HOST_CHUNK */
#define CLIP_KB_SEND_END 0xC6     /* same layout as CLIP_HOST_END */

/* host -> keyboard */
#define CLIP_HOST_BEGIN 0xD1       /* [1] tag, [2] kind, [3..6] total, [7] name len, [8..30] name */
#define CLIP_HOST_CHUNK 0xD2       /* [1] tag, [2..3] seq, [4] length, [5..] data */
#define CLIP_HOST_END 0xD3         /* [1] tag, [2..5] CRC-32 (IEEE, as zlib.crc32) of the payload */
#define CLIP_HOST_SEND_ACK 0xD4    /* [1] tag */
#define CLIP_HOST_SEND_NACK 0xD5   /* [1] tag, [2] reason */
#define CLIP_HOST_SEND_WINDOW 0xD6 /* [1] tag, [2..3] next relay seq expected (window ack) */

#define CLIP_PROTOCOL_VERSION 2
/* 62 = ATT MTU 65 - 3: a report must fit one notification (no long writes either). */
#define CLIP_MSG_SIZE CONFIG_RAW_HID_REPORT_SIZE
#define CLIP_CHUNK_DATA_MAX (CLIP_MSG_SIZE - 5)
#define CLIP_NAME_MAX 23 /* BEGIN [8..30]: fits the smallest report (32) */

#define CLIP_KIND_TEXT 0
#define CLIP_KIND_FILE 1

#define CLIP_NACK_TIMEOUT 1
#define CLIP_NACK_TOO_BIG 2
#define CLIP_NACK_SEQ 3
#define CLIP_NACK_LENGTH 4
#define CLIP_NACK_CRC 5
#define CLIP_NACK_EMPTY 6
#define CLIP_NACK_BAD_MSG 7
