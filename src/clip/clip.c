/*
 * Clipboard bridge over Raw HID (zzeneg/zmk-raw-hid).
 *
 * &clip_pull asks the clip agent on the active host for its clipboard (or a queued file); the
 * payload lands in a RAM buffer. After switching to another host, &clip_b64 / &clip_type type it
 * and &clip_send relays it to that host's agent. Protocol and limits: docs/clipboard.md.
 *
 * Security rules:
 *  - host data is accepted only while a pull started by a key press is pending (the BEGIN must
 *    come within CONFIG_ZMK_CLIP_PULL_WINDOW_MS of the pull, and every later message within the
 *    same window of the previous one); anything else is dropped, and a bad transfer is reset;
 *  - the buffer lives in RAM only and is wiped after typing/sending, after
 *    CONFIG_ZMK_CLIP_CLEAR_TIMEOUT_MS, when typing stalls for CONFIG_ZMK_CLIP_STALL_TIMEOUT_MS
 *    and when the keyboard goes to sleep;
 *  - nothing is typed without a key press on the keyboard, and typing pauses while a modifier is
 *    held on the keyboard (an armed sticky Cmd would turn every character into a shortcut).
 *
 * Threads: behaviors, the typing engine and the timeouts run on the system work queue (like the
 * rest of the keymap, so HID report state is only touched there). Raw HID messages arrive on the
 * Bluetooth RX thread or the USB thread. Reports to the host go out from a dedicated work queue,
 * because sending can block on Bluetooth buffers; the relay runs there too and waits on `relay_sem`
 * for the host's window acks (go-back-N, every wait with a timeout). `clip_lock` guards the shared
 * state.
 *
 * SPDX-License-Identifier: MIT
 */

#include <string.h>

#include <zephyr/kernel.h>
#include <zephyr/sys/atomic.h>
#include <zephyr/sys/byteorder.h>
#include <zephyr/sys/crc.h>
#include <zephyr/sys/util.h>
#include <zephyr/logging/log.h>

#include <dt-bindings/zmk/hid_usage.h>
#include <dt-bindings/zmk/hid_usage_pages.h>
#include <dt-bindings/zmk/modifiers.h>
#include <zmk/endpoints.h>
#include <zmk/event_manager.h>
#include <zmk/events/activity_state_changed.h>
#include <zmk/hid.h>

#include <raw_hid/events.h>

#include "clip.h"

LOG_MODULE_DECLARE(zmk, CONFIG_ZMK_LOG_LEVEL);

BUILD_ASSERT(CLIP_MSG_SIZE >= 32 && CLIP_MSG_SIZE <= 62,
             "CONFIG_RAW_HID_REPORT_SIZE must be 32 to 62 (one notification with ATT MTU 65)");
BUILD_ASSERT(DIV_ROUND_UP(CONFIG_ZMK_CLIP_BUFFER_SIZE, CLIP_CHUNK_DATA_MAX) <= UINT16_MAX,
             "chunk sequence numbers are 16 bits");

#define TYPE_DELAY K_MSEC(CONFIG_ZMK_CLIP_TYPE_DELAY_MS)
#define CHUNK_DELAY K_MSEC(CONFIG_ZMK_CLIP_RELAY_CHUNK_DELAY_MS)
#define PULL_WINDOW K_MSEC(CONFIG_ZMK_CLIP_PULL_WINDOW_MS)

enum clip_state {
    CLIP_IDLE,
    CLIP_PULL_PENDING, /* PULL_REQUEST sent, waiting for BEGIN */
    CLIP_RECEIVING,    /* BEGIN accepted, taking CHUNKs until END */
    CLIP_VERIFYING,    /* END received, CRC being checked on the send queue */
    CLIP_TYPING,
    CLIP_SENDING,
};

static K_MUTEX_DEFINE(clip_lock);
static enum clip_state state;

static uint8_t buf[CONFIG_ZMK_CLIP_BUFFER_SIZE];
static bool have_data;
static uint32_t data_len;
static uint8_t data_kind;
static uint8_t name_len;
static char name[CLIP_NAME_MAX];

/* Transfer from the host */
static uint8_t rx_tag;
static uint32_t rx_total;
static uint32_t rx_len;
static uint16_t rx_seq;
static uint32_t rx_crc;

/* Relay to the host: the relay (clip_tx_q) waits on relay_sem for what the RX handlers store */
static atomic_t relay_abort;
static uint8_t relay_tag;      /* transfer in progress; 0 = none, host messages ignored */
static bool relay_win_new;     /* a SEND_WINDOW arrived ... */
static uint16_t relay_win_seq; /* ... with the next seq the host expects */
static int8_t relay_reply;     /* 1 SEND_ACK, -1 SEND_NACK, 0 none yet */
static K_SEM_DEFINE(relay_sem, 0, 1);

static void window_expired(struct k_work *work);
static void clear_expired(struct k_work *work);
static void type_step(struct k_work *work);
static void ctrl_send(struct k_work *work);
static void verify_transfer(struct k_work *work);
static void relay_send(struct k_work *work);

static K_WORK_DELAYABLE_DEFINE(window_work, window_expired);
static K_WORK_DELAYABLE_DEFINE(clear_work, clear_expired);
static K_WORK_DELAYABLE_DEFINE(type_work, type_step);

static K_THREAD_STACK_DEFINE(clip_tx_stack, CONFIG_ZMK_CLIP_TX_STACK_SIZE);
static struct k_work_q clip_tx_q;
static K_WORK_DEFINE(ctrl_work, ctrl_send);
static K_WORK_DEFINE(verify_work, verify_transfer);
static K_WORK_DEFINE(relay_work, relay_send);

K_MSGQ_DEFINE(clip_ctrl_msgq, CLIP_MSG_SIZE, 8, 4);

/* ---------- sending reports to the host ---------- */

/*
 * zmk-raw-hid sends a raised raw_hid_sent_event over USB (if connected) and to the active
 * Bluetooth profile. Runs on clip_tx_q only.
 */
static void send_msg(const uint8_t *msg) {
    uint8_t report[CLIP_MSG_SIZE];
    memcpy(report, msg, CLIP_MSG_SIZE);
    raise_raw_hid_sent_event((struct raw_hid_sent_event){.data = report, .length = CLIP_MSG_SIZE});
}

static void ctrl_send(struct k_work *work) {
    uint8_t msg[CLIP_MSG_SIZE];
    while (k_msgq_get(&clip_ctrl_msgq, msg, K_NO_WAIT) == 0) {
        send_msg(msg);
        k_sleep(CHUNK_DELAY);
    }
}

static void queue_msg(const uint8_t *msg) {
    if (k_msgq_put(&clip_ctrl_msgq, msg, K_NO_WAIT) != 0) {
        LOG_WRN("clip: control queue full, message dropped");
    }
    k_work_submit_to_queue(&clip_tx_q, &ctrl_work);
}

static void queue_nack(uint8_t tag, uint8_t reason, uint16_t expected_seq) {
    uint8_t msg[CLIP_MSG_SIZE] = {CLIP_KB_NACK, tag, reason};
    sys_put_le16(expected_seq, &msg[3]);
    queue_msg(msg);
}

static void queue_ack(uint8_t tag, uint32_t total) {
    uint8_t msg[CLIP_MSG_SIZE] = {CLIP_KB_ACK, tag};
    sys_put_le32(total, &msg[2]);
    queue_msg(msg);
}

static uint8_t new_tag(void) {
    uint32_t c = k_cycle_get_32();
    uint8_t tag = (uint8_t)(c ^ (c >> 8) ^ (c >> 16));
    return tag ? tag : 1;
}

/* ---------- buffer ---------- */

/* Caller holds clip_lock; not while typing or sending (they read the buffer). */
static void wipe_locked(void) {
    memset(buf, 0, sizeof(buf));
    have_data = false;
    data_len = 0;
    data_kind = CLIP_KIND_TEXT;
    name_len = 0;
    memset(name, 0, sizeof(name));
    rx_total = rx_len = rx_crc = 0;
    rx_seq = 0;
    k_work_cancel_delayable(&clear_work);
}

/* Drops a transfer from the host. Caller holds clip_lock. */
static void reset_rx_locked(void) {
    k_work_cancel_delayable(&window_work);
    wipe_locked();
    state = CLIP_IDLE;
}

static void window_expired(struct k_work *work) {
    bool nack = false;
    uint8_t tag = 0;

    k_mutex_lock(&clip_lock, K_FOREVER);
    if (state == CLIP_PULL_PENDING || state == CLIP_RECEIVING) {
        LOG_WRN("clip: no data from the host in time, transfer dropped");
        nack = state == CLIP_RECEIVING;
        tag = rx_tag;
        reset_rx_locked();
    }
    k_mutex_unlock(&clip_lock);

    if (nack) {
        queue_nack(tag, CLIP_NACK_TIMEOUT, 0);
    }
}

/* ---------- receiving from the host ---------- */

/* Each handler runs with clip_lock held; returns true when `reply` must be queued. */

static bool on_begin(const uint8_t *d, uint8_t len, uint8_t *reply) {
    if (state != CLIP_PULL_PENDING) {
        /* No pull pending (or a second host answering the same pull): ignore. */
        return false;
    }

    uint8_t tag = len > 1 ? d[1] : 0;
    uint8_t reason = 0;
    uint32_t total = 0;
    uint8_t nl = 0;

    if (len < 8) {
        reason = CLIP_NACK_BAD_MSG;
    } else {
        total = sys_get_le32(&d[3]);
        nl = d[7];
        if (d[2] > CLIP_KIND_FILE || nl > CLIP_NAME_MAX || 8 + nl > len) {
            reason = CLIP_NACK_BAD_MSG;
        } else if (total == 0) {
            reason = CLIP_NACK_EMPTY;
        } else if (total > sizeof(buf)) {
            reason = CLIP_NACK_TOO_BIG;
        }
    }

    if (reason) {
        reset_rx_locked();
        reply[0] = CLIP_KB_NACK;
        reply[1] = tag;
        reply[2] = reason;
        return true;
    }

    state = CLIP_RECEIVING;
    rx_tag = tag;
    rx_total = total;
    rx_len = 0;
    rx_seq = 0;
    data_kind = d[2];
    name_len = nl;
    memcpy(name, &d[8], nl);
    k_work_reschedule(&window_work, PULL_WINDOW);
    LOG_INF("clip: receiving %u bytes", total);
    return false;
}

static bool on_chunk(const uint8_t *d, uint8_t len, uint8_t *reply) {
    if (state != CLIP_RECEIVING || len < 5 || d[1] != rx_tag) {
        return false;
    }

    uint16_t seq = sys_get_le16(&d[2]);
    uint8_t n = d[4];
    uint8_t reason = 0;

    if (seq != rx_seq) {
        reason = CLIP_NACK_SEQ;
    } else if (n == 0 || n > CLIP_CHUNK_DATA_MAX || 5 + n > len || rx_len + n > rx_total) {
        reason = CLIP_NACK_LENGTH;
    }

    if (reason) {
        uint16_t expected = rx_seq;
        reset_rx_locked();
        reply[0] = CLIP_KB_NACK;
        reply[1] = d[1];
        reply[2] = reason;
        sys_put_le16(expected, &reply[3]);
        return true;
    }

    memcpy(&buf[rx_len], &d[5], n);
    rx_len += n;
    rx_seq++;
    k_work_reschedule(&window_work, PULL_WINDOW);
    return false;
}

static bool on_end(const uint8_t *d, uint8_t len, uint8_t *reply) {
    if (state != CLIP_RECEIVING || len < 6 || d[1] != rx_tag) {
        return false;
    }

    if (rx_len != rx_total) {
        uint16_t expected = rx_seq;
        reset_rx_locked();
        reply[0] = CLIP_KB_NACK;
        reply[1] = d[1];
        reply[2] = CLIP_NACK_LENGTH;
        sys_put_le16(expected, &reply[3]);
        return true;
    }

    /* CRC over up to 32 KB takes a while: do it off the Bluetooth/USB thread. */
    rx_crc = sys_get_le32(&d[2]);
    state = CLIP_VERIFYING;
    k_work_cancel_delayable(&window_work);
    k_work_submit_to_queue(&clip_tx_q, &verify_work);
    return false;
}

static void on_send_reply(const uint8_t *d, uint8_t len, bool ack) {
    if (state != CLIP_SENDING || relay_tag == 0 || len < 2 || d[1] != relay_tag) {
        return;
    }
    relay_reply = ack ? 1 : -1;
    k_sem_give(&relay_sem);
}

static void on_send_window(const uint8_t *d, uint8_t len) {
    if (state != CLIP_SENDING || relay_tag == 0 || len < 4 || d[1] != relay_tag) {
        return;
    }
    relay_win_seq = sys_get_le16(&d[2]);
    relay_win_new = true;
    k_sem_give(&relay_sem);
}

static int on_raw_hid_received(const zmk_event_t *eh) {
    const struct raw_hid_received_event *ev = as_raw_hid_received_event(eh);
    if (ev == NULL || ev->data == NULL || ev->length < 1) {
        return ZMK_EV_EVENT_BUBBLE;
    }

    const uint8_t *d = ev->data;
    uint8_t len = ev->length;
    uint8_t reply[CLIP_MSG_SIZE] = {0};
    bool do_reply = false;

    switch (d[0]) {
    case CLIP_HOST_BEGIN:
    case CLIP_HOST_CHUNK:
    case CLIP_HOST_END:
    case CLIP_HOST_SEND_ACK:
    case CLIP_HOST_SEND_NACK:
    case CLIP_HOST_SEND_WINDOW:
        break;
    default:
        return ZMK_EV_EVENT_BUBBLE; /* not ours */
    }

    k_mutex_lock(&clip_lock, K_FOREVER);
    switch (d[0]) {
    case CLIP_HOST_BEGIN:
        do_reply = on_begin(d, len, reply);
        break;
    case CLIP_HOST_CHUNK:
        do_reply = on_chunk(d, len, reply);
        break;
    case CLIP_HOST_END:
        do_reply = on_end(d, len, reply);
        break;
    case CLIP_HOST_SEND_ACK:
        on_send_reply(d, len, true);
        break;
    case CLIP_HOST_SEND_NACK:
        on_send_reply(d, len, false);
        break;
    case CLIP_HOST_SEND_WINDOW:
        on_send_window(d, len);
        break;
    }
    k_mutex_unlock(&clip_lock);

    if (do_reply) {
        queue_msg(reply);
    }
    return ZMK_EV_EVENT_BUBBLE;
}

ZMK_LISTENER(zmk_clip_raw_hid, on_raw_hid_received);
ZMK_SUBSCRIPTION(zmk_clip_raw_hid, raw_hid_received_event);

static void verify_transfer(struct k_work *work) {
    k_mutex_lock(&clip_lock, K_FOREVER);
    if (state != CLIP_VERIFYING) {
        k_mutex_unlock(&clip_lock);
        return;
    }
    uint32_t len = rx_len;
    uint32_t want = rx_crc;
    uint8_t tag = rx_tag;
    k_mutex_unlock(&clip_lock);

    /* Only a new pull or a wipe leaves VERIFYING; both are checked again below. */
    uint32_t got = crc32_ieee(buf, len);

    bool ok = false;
    k_mutex_lock(&clip_lock, K_FOREVER);
    if (state != CLIP_VERIFYING || rx_tag != tag) {
        k_mutex_unlock(&clip_lock);
        return;
    }
    if (got == want) {
        ok = true;
        have_data = true;
        data_len = len;
        state = CLIP_IDLE;
        k_work_reschedule(&clear_work, K_MSEC(CONFIG_ZMK_CLIP_CLEAR_TIMEOUT_MS));
        LOG_INF("clip: %u bytes in the buffer", len);
    } else {
        LOG_WRN("clip: CRC mismatch, transfer dropped");
        reset_rx_locked();
    }
    k_mutex_unlock(&clip_lock);

    if (ok) {
        queue_ack(tag, len);
    } else {
        queue_nack(tag, CLIP_NACK_CRC, 0);
    }
}

/* ---------- typing ---------- */

#define KEY_ENTER 0x100
#define KEY_TAB 0x101
#define KEY_CTRL_D 0x102
#define KEY_END (-1)

struct keystroke {
    uint8_t usage;
    zmk_mod_flags_t mods;
};

enum type_phase { PH_PREFIX, PH_BODY, PH_TAIL, PH_CTRL_D, PH_DONE };

static struct {
    bool b64;
    enum type_phase phase;
    uint32_t pos; /* index into the prefix (PH_PREFIX) or the buffer */
    char quad[4];
    uint8_t qpos, qlen;
    uint8_t col;
    uint8_t tail_enters;
    bool pending_space;
    bool key_down;
    struct keystroke down;
    bool have_next; /* `next` was taken from the stream but not typed yet */
    struct keystroke next;
    int64_t last_report; /* uptime of the last report sent (stall watchdog) */
    bool paused_logged;
} ty;

static const char b64_alphabet[] =
    "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";

static const char b64_prefix[] = CONFIG_ZMK_CLIP_B64_PREFIX;

#define B64_LINE 76

/* US layout: printable ASCII to HID usage + shift. */
static bool ascii_key(char c, struct keystroke *k) {
    static const struct {
        char c;
        uint8_t usage;
        bool shift;
    } punct[] = {
        {' ', HID_USAGE_KEY_KEYBOARD_SPACEBAR, false},
        {'!', HID_USAGE_KEY_KEYBOARD_1_AND_EXCLAMATION, true},
        {'"', HID_USAGE_KEY_KEYBOARD_APOSTROPHE_AND_QUOTE, true},
        {'#', HID_USAGE_KEY_KEYBOARD_3_AND_HASH, true},
        {'$', HID_USAGE_KEY_KEYBOARD_4_AND_DOLLAR, true},
        {'%', HID_USAGE_KEY_KEYBOARD_5_AND_PERCENT, true},
        {'&', HID_USAGE_KEY_KEYBOARD_7_AND_AMPERSAND, true},
        {'\'', HID_USAGE_KEY_KEYBOARD_APOSTROPHE_AND_QUOTE, false},
        {'(', HID_USAGE_KEY_KEYBOARD_9_AND_LEFT_PARENTHESIS, true},
        {')', HID_USAGE_KEY_KEYBOARD_0_AND_RIGHT_PARENTHESIS, true},
        {'*', HID_USAGE_KEY_KEYBOARD_8_AND_ASTERISK, true},
        {'+', HID_USAGE_KEY_KEYBOARD_EQUAL_AND_PLUS, true},
        {',', HID_USAGE_KEY_KEYBOARD_COMMA_AND_LESS_THAN, false},
        {'-', HID_USAGE_KEY_KEYBOARD_MINUS_AND_UNDERSCORE, false},
        {'.', HID_USAGE_KEY_KEYBOARD_PERIOD_AND_GREATER_THAN, false},
        {'/', HID_USAGE_KEY_KEYBOARD_SLASH_AND_QUESTION_MARK, false},
        {':', HID_USAGE_KEY_KEYBOARD_SEMICOLON_AND_COLON, true},
        {';', HID_USAGE_KEY_KEYBOARD_SEMICOLON_AND_COLON, false},
        {'<', HID_USAGE_KEY_KEYBOARD_COMMA_AND_LESS_THAN, true},
        {'=', HID_USAGE_KEY_KEYBOARD_EQUAL_AND_PLUS, false},
        {'>', HID_USAGE_KEY_KEYBOARD_PERIOD_AND_GREATER_THAN, true},
        {'?', HID_USAGE_KEY_KEYBOARD_SLASH_AND_QUESTION_MARK, true},
        {'@', HID_USAGE_KEY_KEYBOARD_2_AND_AT, true},
        {'[', HID_USAGE_KEY_KEYBOARD_LEFT_BRACKET_AND_LEFT_BRACE, false},
        {'\\', HID_USAGE_KEY_KEYBOARD_BACKSLASH_AND_PIPE, false},
        {']', HID_USAGE_KEY_KEYBOARD_RIGHT_BRACKET_AND_RIGHT_BRACE, false},
        {'^', HID_USAGE_KEY_KEYBOARD_6_AND_CARET, true},
        {'_', HID_USAGE_KEY_KEYBOARD_MINUS_AND_UNDERSCORE, true},
        {'`', HID_USAGE_KEY_KEYBOARD_GRAVE_ACCENT_AND_TILDE, false},
        {'{', HID_USAGE_KEY_KEYBOARD_LEFT_BRACKET_AND_LEFT_BRACE, true},
        {'|', HID_USAGE_KEY_KEYBOARD_BACKSLASH_AND_PIPE, true},
        {'}', HID_USAGE_KEY_KEYBOARD_RIGHT_BRACKET_AND_RIGHT_BRACE, true},
        {'~', HID_USAGE_KEY_KEYBOARD_GRAVE_ACCENT_AND_TILDE, true},
    };

    k->mods = 0;
    if (c >= 'a' && c <= 'z') {
        k->usage = HID_USAGE_KEY_KEYBOARD_A + (c - 'a');
        return true;
    }
    if (c >= 'A' && c <= 'Z') {
        k->usage = HID_USAGE_KEY_KEYBOARD_A + (c - 'A');
        k->mods = MOD_LSFT;
        return true;
    }
    if (c >= '1' && c <= '9') {
        k->usage = HID_USAGE_KEY_KEYBOARD_1_AND_EXCLAMATION + (c - '1');
        return true;
    }
    if (c == '0') {
        k->usage = HID_USAGE_KEY_KEYBOARD_0_AND_RIGHT_PARENTHESIS;
        return true;
    }
    for (size_t i = 0; i < ARRAY_SIZE(punct); i++) {
        if (punct[i].c == c) {
            k->usage = punct[i].usage;
            k->mods = punct[i].shift ? MOD_LSFT : 0;
            return true;
        }
    }
    return false;
}

static bool is_dead_key(int c) {
    return IS_ENABLED(CONFIG_ZMK_CLIP_US_INTL_DEAD_KEYS) &&
           (c == '\'' || c == '"' || c == '`' || c == '~' || c == '^');
}

/* Plain text: ASCII as is, CRLF/CR/LF as Enter, tab, anything non-ASCII as '?'. */
static int next_text_char(void) {
    while (ty.pos < data_len) {
        uint8_t b = buf[ty.pos++];
        if (b == '\r') {
            if (ty.pos < data_len && buf[ty.pos] == '\n') {
                continue;
            }
            return KEY_ENTER;
        }
        if (b == '\n') {
            return KEY_ENTER;
        }
        if (b == '\t') {
            return KEY_TAB;
        }
        if (b >= 0x80) {
            if ((b & 0xC0) == 0x80) {
                continue; /* UTF-8 continuation byte: one '?' per code point */
            }
            return '?';
        }
        if (b < 0x20 || b == 0x7F) {
            continue;
        }
        return b;
    }
    return KEY_END;
}

/* `<prefix>` Enter, base64 in 76-column lines each ending in Enter, Enter, Ctrl+D. */
static int next_b64_char(void) {
    for (;;) {
        switch (ty.phase) {
        case PH_PREFIX:
            if (b64_prefix[ty.pos] != '\0') {
                return b64_prefix[ty.pos++];
            }
            ty.phase = PH_BODY;
            ty.pos = 0;
            return KEY_ENTER;

        case PH_BODY:
            if (ty.col == B64_LINE) {
                ty.col = 0;
                return KEY_ENTER;
            }
            if (ty.qpos == ty.qlen) {
                if (ty.pos >= data_len) {
                    ty.phase = PH_TAIL;
                    ty.tail_enters = ty.col > 0 ? 2 : 1;
                    continue;
                }
                uint32_t n = MIN(data_len - ty.pos, 3);
                uint8_t b0 = buf[ty.pos];
                uint8_t b1 = n > 1 ? buf[ty.pos + 1] : 0;
                uint8_t b2 = n > 2 ? buf[ty.pos + 2] : 0;
                ty.quad[0] = b64_alphabet[b0 >> 2];
                ty.quad[1] = b64_alphabet[((b0 & 0x03) << 4) | (b1 >> 4)];
                ty.quad[2] = n > 1 ? b64_alphabet[((b1 & 0x0F) << 2) | (b2 >> 6)] : '=';
                ty.quad[3] = n > 2 ? b64_alphabet[b2 & 0x3F] : '=';
                ty.qpos = 0;
                ty.qlen = 4;
                ty.pos += n;
            }
            ty.col++;
            return ty.quad[ty.qpos++];

        case PH_TAIL:
            if (ty.tail_enters > 0) {
                ty.tail_enters--;
                return KEY_ENTER;
            }
            ty.phase = PH_CTRL_D;
            continue;

        case PH_CTRL_D:
            ty.phase = PH_DONE;
            return KEY_CTRL_D;

        default:
            return KEY_END;
        }
    }
}

static bool next_key(struct keystroke *k) {
    for (;;) {
        if (ty.pending_space) {
            ty.pending_space = false;
            k->usage = HID_USAGE_KEY_KEYBOARD_SPACEBAR;
            k->mods = 0;
            return true;
        }

        int c = ty.b64 ? next_b64_char() : next_text_char();
        switch (c) {
        case KEY_END:
            return false;
        case KEY_ENTER:
            k->usage = HID_USAGE_KEY_KEYBOARD_RETURN_ENTER;
            k->mods = 0;
            return true;
        case KEY_TAB:
            k->usage = HID_USAGE_KEY_KEYBOARD_TAB;
            k->mods = 0;
            return true;
        case KEY_CTRL_D:
            k->usage = HID_USAGE_KEY_KEYBOARD_D;
            k->mods = MOD_LCTL;
            return true;
        default:
            if (!ascii_key((char)c, k)) {
                continue;
            }
            ty.pending_space = is_dead_key(c);
            return true;
        }
    }
}

#if IS_ENABLED(CONFIG_ZMK_BLE)
/* app/src/hog.c (ZMK v0.3): reports waiting to go out over Bluetooth. When it fills up, ZMK drops
 * the oldest report, which would lose a character, so typing waits while it holds a few. */
extern struct k_msgq zmk_hog_keyboard_msgq;

static bool ble_backlog(void) {
    return zmk_endpoints_selected().transport == ZMK_TRANSPORT_BLE &&
           k_msgq_num_used_get(&zmk_hog_keyboard_msgq) >= 4;
}
#else
static bool ble_backlog(void) { return false; }
#endif

static void send_key_report(void) {
    zmk_endpoints_send_report(HID_USAGE_KEY);
    ty.last_report = k_uptime_get();
}

static void release_down_key(void) {
    if (!ty.key_down) {
        return;
    }
    zmk_hid_keyboard_release(ty.down.usage);
    if (ty.down.mods) {
        zmk_hid_unregister_mods(ty.down.mods);
    }
    send_key_report();
    ty.key_down = false;
}

/*
 * Typing can't go on (Bluetooth backlog, or a modifier held on the keyboard): try again after
 * `retry`. If no report went out for CONFIG_ZMK_CLIP_STALL_TIMEOUT_MS (connection lost, modifier
 * stuck), give up: release the keys, wipe the buffer and go idle, so the buffer never outlives a
 * typing that can't finish. System work queue only.
 */
static void type_wait(k_timeout_t retry) {
    if (k_uptime_get() - ty.last_report < CONFIG_ZMK_CLIP_STALL_TIMEOUT_MS) {
        k_work_reschedule(&type_work, retry);
        return;
    }

    k_mutex_lock(&clip_lock, K_FOREVER);
    if (state == CLIP_TYPING) {
        release_down_key();
        wipe_locked();
        state = CLIP_IDLE;
    }
    k_mutex_unlock(&clip_lock);
    LOG_WRN("clip: typing stalled for %d ms, aborted and buffer wiped",
            CONFIG_ZMK_CLIP_STALL_TIMEOUT_MS);
}

/*
 * CONFIG_ZMK_CLIP_MERGE_REPORTS: release the key that is down and press the next one in the same
 * report, when both use the same modifiers (Shift or none) and are different keys. Returns false
 * when the release needs a report of its own.
 */
static bool type_merged(void) {
    if (!ty.have_next) {
        ty.have_next = next_key(&ty.next);
        if (!ty.have_next) {
            return false; /* end of the text (next_key keeps returning false) */
        }
    }

    const struct keystroke *n = &ty.next;
    if (n->mods != ty.down.mods || n->usage == ty.down.usage || (n->mods & ~MOD_LSFT)) {
        return false;
    }
    /* Our own modifiers are registered while the key is down; anything else is the user's. */
    if (zmk_hid_get_explicit_mods() & ~ty.down.mods) {
        return false;
    }

    zmk_hid_keyboard_release(ty.down.usage);
    zmk_hid_keyboard_press(n->usage);
    send_key_report();
    ty.down = *n;
    ty.have_next = false;
    return true;
}

/* System work queue only. */
static void type_step(struct k_work *work) {
    k_mutex_lock(&clip_lock, K_FOREVER);
    bool typing = state == CLIP_TYPING;
    k_mutex_unlock(&clip_lock);
    if (!typing) {
        return;
    }

    if (ble_backlog()) {
        type_wait(K_MSEC(1));
        return;
    }

    if (ty.key_down) {
        if (!IS_ENABLED(CONFIG_ZMK_CLIP_MERGE_REPORTS) || !type_merged()) {
            release_down_key();
        }
        k_work_reschedule(&type_work, TYPE_DELAY);
        return;
    }

    /*
     * The reports carry the keyboard's explicit modifiers: with a sticky Cmd still armed, or Shift
     * held, every character would go out modified. Wait for them to be released before the next
     * key (no key of ours is down here, so these are all the user's).
     */
    zmk_mod_flags_t held = zmk_hid_get_explicit_mods();
    if (held) {
        if (!ty.paused_logged) {
            LOG_INF("clip: modifiers 0x%02x held, typing paused", held);
            ty.paused_logged = true;
        }
        type_wait(K_MSEC(10));
        return;
    }
    ty.paused_logged = false;

    struct keystroke k;
    if (ty.have_next) {
        k = ty.next;
        ty.have_next = false;
    } else if (!next_key(&k)) {
        k_mutex_lock(&clip_lock, K_FOREVER);
        wipe_locked();
        state = CLIP_IDLE;
        k_mutex_unlock(&clip_lock);
        LOG_INF("clip: typing done, buffer wiped");
        return;
    }

    if (k.mods) {
        zmk_hid_register_mods(k.mods);
    }
    zmk_hid_keyboard_press(k.usage);
    send_key_report();
    ty.down = k;
    ty.key_down = true;
    k_work_reschedule(&type_work, TYPE_DELAY);
}

/* Caller holds clip_lock, on the system work queue. Keeps the buffer. */
static void abort_typing_locked(void) {
    k_work_cancel_delayable(&type_work);
    release_down_key();
    state = CLIP_IDLE;
    LOG_INF("clip: typing aborted");
}

static void start_typing_locked(bool b64) {
    memset(&ty, 0, sizeof(ty));
    ty.b64 = b64;
    ty.phase = b64 ? PH_PREFIX : PH_BODY;
    ty.last_report = k_uptime_get();
    state = CLIP_TYPING;
    k_work_reschedule(&type_work, K_NO_WAIT);
}

/* ---------- relay to the host's agent ---------- */

/*
 * Go-back-N: up to CONFIG_ZMK_CLIP_RELAY_WINDOW chunks go out past the last seq the host confirmed;
 * the host's SEND_WINDOW carries the next seq it expects, after every window received in order, at
 * the end, and as soon as it sees a gap (then the relay rewinds to that seq). Without an answer the
 * relay resends from the last confirmed seq, and gives up after RELAY_MAX_TIMEOUTS waits in a row.
 */
#define RELAY_WINDOW CONFIG_ZMK_CLIP_RELAY_WINDOW
#define RELAY_ACK_TIMEOUT_MS 1500
#define RELAY_MAX_TIMEOUTS 3

enum relay_event { RELAY_EV_NONE, RELAY_EV_WINDOW, RELAY_EV_REPLY, RELAY_EV_ABORT };
enum relay_result { RELAY_DELIVERED, RELAY_REFUSED, RELAY_FAILED, RELAY_ABORTED };

/* What the host sent since the last call, without waiting. clip_tx_q only. */
static enum relay_event relay_poll(uint16_t *seq, bool *acked) {
    if (atomic_get(&relay_abort)) {
        return RELAY_EV_ABORT;
    }

    enum relay_event ev = RELAY_EV_NONE;
    k_mutex_lock(&clip_lock, K_FOREVER);
    if (relay_reply != 0) {
        *acked = relay_reply > 0;
        relay_reply = 0;
        ev = RELAY_EV_REPLY;
    } else if (relay_win_new) {
        *seq = relay_win_seq;
        relay_win_new = false;
        ev = RELAY_EV_WINDOW;
    }
    k_mutex_unlock(&clip_lock);
    return ev;
}

/* Like relay_poll, waiting up to timeout_ms; RELAY_EV_NONE on timeout. */
static enum relay_event relay_wait(int64_t timeout_ms, uint16_t *seq, bool *acked) {
    int64_t deadline = k_uptime_get() + timeout_ms;

    for (;;) {
        enum relay_event ev = relay_poll(seq, acked);
        if (ev != RELAY_EV_NONE) {
            return ev;
        }
        int64_t left = deadline - k_uptime_get();
        if (left <= 0) {
            return RELAY_EV_NONE;
        }
        /* A give consumed by an earlier poll may wake this early: the loop just polls again. */
        k_sem_take(&relay_sem, K_MSEC(left));
    }
}

static void relay_send_begin(uint8_t tag, uint32_t len) {
    uint8_t msg[CLIP_MSG_SIZE] = {CLIP_KB_SEND_BEGIN, tag, data_kind};
    sys_put_le32(len, &msg[3]);
    msg[7] = name_len;
    memcpy(&msg[8], name, name_len);
    msg[31] = RELAY_WINDOW;
    send_msg(msg);
    k_sleep(CHUNK_DELAY);
}

static void relay_send_chunk(uint8_t tag, uint16_t seq, uint32_t len) {
    uint8_t msg[CLIP_MSG_SIZE] = {CLIP_KB_SEND_CHUNK, tag};
    uint32_t off = (uint32_t)seq * CLIP_CHUNK_DATA_MAX;
    uint8_t n = MIN(len - off, CLIP_CHUNK_DATA_MAX);

    sys_put_le16(seq, &msg[2]);
    msg[4] = n;
    memcpy(&msg[5], &buf[off], n);
    send_msg(msg);
    k_sleep(CHUNK_DELAY);
}

/* One transfer: BEGIN, the chunks, END and the host's answer. clip_tx_q only. */
static enum relay_result relay_attempt(uint32_t len, uint32_t crc) {
    uint8_t tag = new_tag();
    uint16_t total = DIV_ROUND_UP(len, CLIP_CHUNK_DATA_MAX);
    uint16_t acked = 0; /* the host has every chunk before this one */
    uint16_t next = 0;  /* next chunk to send */
    int timeouts = 0;
    /* A host that keeps rewinding can't keep the relay going forever. */
    uint32_t budget = 4 * (uint32_t)total + 4 * RELAY_WINDOW;
    uint16_t seq = 0;
    bool ok = false;

    k_mutex_lock(&clip_lock, K_FOREVER);
    relay_tag = tag;
    relay_win_new = false;
    relay_reply = 0;
    k_mutex_unlock(&clip_lock);

    relay_send_begin(tag, len);

    while (acked < total) {
        enum relay_event ev;

        if (next < total && next < acked + RELAY_WINDOW) {
            if (budget-- == 0) {
                LOG_WRN("clip: relay makes no progress, giving up");
                return RELAY_FAILED;
            }
            relay_send_chunk(tag, next++, len);
            ev = relay_poll(&seq, &ok);
        } else {
            ev = relay_wait(RELAY_ACK_TIMEOUT_MS, &seq, &ok);
            if (ev == RELAY_EV_NONE) {
                if (++timeouts >= RELAY_MAX_TIMEOUTS) {
                    LOG_WRN("clip: no window ack from the host's agent");
                    return RELAY_FAILED;
                }
                if (acked == 0) {
                    relay_send_begin(tag, len); /* the BEGIN itself may be what got lost */
                }
                next = acked;
                continue;
            }
        }

        switch (ev) {
        case RELAY_EV_ABORT:
            return RELAY_ABORTED;
        case RELAY_EV_REPLY:
            if (!ok) {
                return RELAY_REFUSED; /* e.g. too big for the agent */
            }
            break;
        case RELAY_EV_WINDOW:
            /* The host's next expected seq never goes back: an older one is stale. The same one
             * again, below what was sent, is a gap at that seq. */
            if (seq <= total && (seq > acked || (seq == acked && seq < next))) {
                if (seq > acked) {
                    timeouts = 0;
                }
                acked = seq;
                next = seq;
            }
            break;
        default:
            break;
        }
    }

    uint8_t msg[CLIP_MSG_SIZE] = {CLIP_KB_SEND_END, tag};
    sys_put_le32(crc, &msg[2]);
    send_msg(msg);

    int64_t deadline = k_uptime_get() + CONFIG_ZMK_CLIP_PULL_WINDOW_MS;
    for (;;) {
        int64_t left = deadline - k_uptime_get();
        enum relay_event ev = left > 0 ? relay_wait(left, &seq, &ok) : RELAY_EV_NONE;
        switch (ev) {
        case RELAY_EV_WINDOW:
            continue; /* a late window ack */
        case RELAY_EV_ABORT:
            return RELAY_ABORTED;
        case RELAY_EV_REPLY:
            return ok ? RELAY_DELIVERED : RELAY_REFUSED;
        default:
            LOG_WRN("clip: no answer from the host's agent");
            return RELAY_FAILED;
        }
    }
}

static void relay_send(struct k_work *work) {
    /* Only &clip_clear/sleep (which wait for SENDING to end) change the buffer meanwhile. */
    uint32_t len = data_len;
    uint32_t crc = crc32_ieee(buf, len);

    enum relay_result res = relay_attempt(len, crc);
    if (res == RELAY_REFUSED) {
        /* Data that arrived broken (CRC) gets one more full transfer. */
        LOG_WRN("clip: host's agent refused the relay, trying once more");
        res = relay_attempt(len, crc);
    }

    k_mutex_lock(&clip_lock, K_FOREVER);
    relay_tag = 0;
    state = CLIP_IDLE;
    if (res == RELAY_DELIVERED) {
        wipe_locked();
        LOG_INF("clip: relay delivered, buffer wiped");
    } else if (res == RELAY_REFUSED) {
        LOG_WRN("clip: host's agent refused the relay");
    }
    k_mutex_unlock(&clip_lock);
}

/* ---------- actions, timeouts, sleep ---------- */

/* Stops typing/sending. Returns true if something was running. Caller holds clip_lock. */
static bool stop_running_locked(void) {
    if (state == CLIP_TYPING) {
        abort_typing_locked();
        return true;
    }
    if (state == CLIP_SENDING) {
        atomic_set(&relay_abort, 1);
        k_sem_give(&relay_sem); /* wakes a relay waiting for the host */
        return true;
    }
    return false;
}

void zmk_clip_action(enum zmk_clip_action action) {
    uint8_t msg[CLIP_MSG_SIZE] = {0};
    bool send = false;

    k_mutex_lock(&clip_lock, K_FOREVER);

    /* Any clip key while typing or sending only aborts it. */
    if (stop_running_locked()) {
        k_mutex_unlock(&clip_lock);
        return;
    }

    switch (action) {
    case ZMK_CLIP_PULL:
        reset_rx_locked();
        state = CLIP_PULL_PENDING;
        rx_tag = 0;
        k_work_reschedule(&window_work, PULL_WINDOW);
        msg[0] = CLIP_KB_PULL_REQUEST;
        msg[1] = CLIP_PROTOCOL_VERSION;
        sys_put_le32(sizeof(buf), &msg[2]);
        msg[6] = CLIP_MSG_SIZE;
        send = true;
        LOG_INF("clip: pull requested");
        break;

    case ZMK_CLIP_B64:
    case ZMK_CLIP_TYPE:
        if (state == CLIP_IDLE && have_data) {
            start_typing_locked(action == ZMK_CLIP_B64);
        }
        break;

    case ZMK_CLIP_SEND:
        if (state == CLIP_IDLE && have_data) {
            state = CLIP_SENDING;
            atomic_clear(&relay_abort);
            k_work_submit_to_queue(&clip_tx_q, &relay_work);
        }
        break;

    case ZMK_CLIP_CLEAR:
        reset_rx_locked();
        LOG_INF("clip: buffer wiped");
        break;
    }

    k_mutex_unlock(&clip_lock);

    if (send) {
        queue_msg(msg);
    }
}

/* Wipes everything; a relay in progress is aborted first and the wipe retried shortly. */
static void wipe_all(void) {
    k_mutex_lock(&clip_lock, K_FOREVER);
    stop_running_locked();
    if (state == CLIP_SENDING) {
        k_work_reschedule(&clear_work, K_MSEC(100));
    } else {
        reset_rx_locked();
    }
    k_mutex_unlock(&clip_lock);
}

static void clear_expired(struct k_work *work) {
    k_mutex_lock(&clip_lock, K_FOREVER);
    /* A long paste must not be cut by the timeout: typing and sending wipe the buffer themselves
     * when they finish, and both end on their own (stall watchdog, relay timeouts), so just check
     * again later. */
    bool busy = state == CLIP_TYPING || state == CLIP_SENDING;
    if (busy) {
        k_work_reschedule(&clear_work, K_SECONDS(10));
    }
    k_mutex_unlock(&clip_lock);
    if (busy) {
        return;
    }
    LOG_INF("clip: clear timeout");
    wipe_all();
}

static int on_activity_state_changed(const zmk_event_t *eh) {
    const struct zmk_activity_state_changed *ev = as_zmk_activity_state_changed(eh);
    if (ev != NULL && ev->state == ZMK_ACTIVITY_SLEEP) {
        wipe_all();
    }
    return ZMK_EV_EVENT_BUBBLE;
}

ZMK_LISTENER(zmk_clip_activity, on_activity_state_changed);
ZMK_SUBSCRIPTION(zmk_clip_activity, zmk_activity_state_changed);

static int clip_init(void) {
    static const struct k_work_queue_config cfg = {.name = "clip_tx"};
    k_work_queue_start(&clip_tx_q, clip_tx_stack, K_THREAD_STACK_SIZEOF(clip_tx_stack),
                       K_LOWEST_APPLICATION_THREAD_PRIO, &cfg);
    return 0;
}

SYS_INIT(clip_init, APPLICATION, CONFIG_APPLICATION_INIT_PRIORITY);
