/*
 * ds3.h - Portable DualShock 3 protocol logic (no libnx).
 *
 * Ported from GuillaumeMCK/droidshock3 (MIT), ffsds3 + protocol packages.
 * Copyright (c) GuillaumeMCK. See LICENSE.
 *
 * Everything in here is pure C99 and is unit tested on the host
 * (test/test_host.c). main.c only moves bytes between this module and usb:ds.
 */
#pragma once
#include <stdbool.h>
#include <stdint.h>

/* ---- Sizes ---------------------------------------------------------------- */
#define DS3_INPUT_LEN       48  /* input report body, without report ID     */
#define DS3_INPUT_WIRE_LEN  49  /* 0x01 + 48 bytes                          */
#define DS3_FEATURE_LEN     64  /* every feature GET_REPORT answer          */
#define DS3_OUTPUT_LEN      48
#define DS3_CTRL_BUF_LEN    256 /* big enough for any reply we build        */

/* ---- HID report types (high byte of wValue in GET/SET_REPORT) -------------- */
#define DS3_RT_INPUT   1
#define DS3_RT_OUTPUT  2
#define DS3_RT_FEATURE 3

/* ---- Button bit positions in the 24-bit bitfield ---------------------------
 * Button mapping and bit layout from droidshock3 (protocol/lib/src/inputs.dart,
 * protocol/lib/src/reports/input_report.dart) by GuillaumeMCK, MIT. */
enum {
    DS3_BTN_SELECT = 0, DS3_BTN_L3, DS3_BTN_R3, DS3_BTN_START,
    DS3_BTN_UP, DS3_BTN_RIGHT, DS3_BTN_DOWN, DS3_BTN_LEFT,
    DS3_BTN_L2, DS3_BTN_R2, DS3_BTN_L1, DS3_BTN_R1,
    DS3_BTN_TRIANGLE, DS3_BTN_CIRCLE, DS3_BTN_CROSS, DS3_BTN_SQUARE,
    DS3_BTN_PS,
    DS3_BTN_COUNT
};
#define DS3_MASK(bit) (1u << (bit))

/* ---- Device state ---------------------------------------------------------- */
typedef struct {
    uint8_t  eeprom[2][256];   /* bank 0 = "A", bank 1 = "B"                 */
    uint8_t  ptr_bank;         /* F1 EEPROM pointer                          */
    uint8_t  ptr_addr;
    uint8_t  state[4];         /* [1] = streaming mode, [2] = sensor offset  */

    uint8_t  device_addr[6];
    uint8_t  paired_addr[6];
    uint8_t  revision;
    uint32_t serial;

    uint8_t  input[DS3_INPUT_LEN];
    uint32_t buttons;          /* shadow of input[1..3]                      */

    uint8_t  output[DS3_OUTPUT_LEN]; /* last rumble/LED output report        */
    uint32_t output_count;

    /* Statistics for the UI. */
    uint32_t f4_count;
    uint8_t  last_f4_cmd;
} ds3_t;

void ds3_init(ds3_t *d);

/* True when state[1] == 0x01 (the PS3 sent F4 42 02 / 42 0C). */
bool ds3_streaming(const ds3_t *d);

/* ---- Reports ----------------------------------------------------------------
 * ds3_get_report: writes the full reply into out (>= DS3_CTRL_BUF_LEN bytes)
 * and returns its length, or -1 when the report is not handled (=> stall).
 * The caller truncates to wLength.
 *
 * ds3_set_report: returns one of the DS3_SET_* codes below.
 */
int ds3_get_report(ds3_t *d, uint8_t type, uint8_t id, uint8_t *out);

enum {
    DS3_SET_OK        = 0,
    DS3_SET_UNHANDLED = -1, /* unknown type/id: the reference stalls        */
    DS3_SET_BAD       = -2, /* known report but bad/short payload: logged   */
};
int ds3_set_report(ds3_t *d, uint8_t type, uint8_t id, const uint8_t *data, int len);

/* ---- Input report ------------------------------------------------------------ */
/* Replaces the whole button set (bit i of mask = DS3 button i). Updates the
 * bitfield bytes and the analog pressure bytes (255 pressed, 0 released). */
void ds3_set_buttons(ds3_t *d, uint32_t mask);
void ds3_set_sticks(ds3_t *d, uint8_t lx, uint8_t ly, uint8_t rx, uint8_t ry);
/* Writes 0x01 + 48 bytes, returns 49. */
int  ds3_build_input(const ds3_t *d, uint8_t *out);

/* Pressure byte index (in the 48-byte body) for a button, or -1 if none. */
int ds3_pressure_index(int bit);

/* Switch stick axis (-32768..32767) to DS3 byte (0..255, centre 128).
 * invert = true for Y axes (Switch: up is positive, DS3: up is 0). */
uint8_t ds3_axis(int32_t v, bool invert);

/* ---- Control request dispatch ---------------------------------------------- */
typedef struct {
    uint8_t  bmRequestType;
    uint8_t  bRequest;
    uint16_t wValue;
    uint16_t wIndex;
    uint16_t wLength;
} ds3_setup_t;

typedef enum {
    DS3_CTRL_STALL = 0, /* we do not handle it                                  */
    DS3_CTRL_IN,        /* device->host data: send reply[0..len)                */
    DS3_CTRL_OUT,       /* host->device data: read wLength bytes, then call
                           ds3_ctrl_out_data()                                  */
    DS3_CTRL_ACK,       /* no data stage: just complete the status stage        */
} ds3_ctrl_kind;

/* Classifies a setup packet. For DS3_CTRL_IN fills reply/reply_len (already
 * truncated to wLength). `what` (optional) receives a short label for logs. */
ds3_ctrl_kind ds3_ctrl_setup(ds3_t *d, const ds3_setup_t *s,
                             uint8_t *reply, int *reply_len, const char **what);

/* Delivers the data stage of a host->device request (SET_REPORT).
 * Returns a DS3_SET_* code. */
int ds3_ctrl_out_data(ds3_t *d, const ds3_setup_t *s, const uint8_t *data, int len);
