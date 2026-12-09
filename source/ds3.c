/*
 * ds3.c - Portable DualShock 3 protocol logic (no libnx).
 *
 * Ported from GuillaumeMCK/droidshock3 (MIT):
 *   ffsds3/lib/src/device.dart                   (routing, streaming rule)
 *   ffsds3/lib/src/reports/feature_reports.dart  (feature handlers)
 *   ffsds3/lib/src/board/eeprom.dart             (EEPROM + F1 pointer)
 *   protocol/lib/src/reports/input_report.dart   (input layout)
 *   protocol/lib/src/inputs.dart                 (button bits)
 */
#include "ds3.h"
#include "ds3_tables.h"

#include <string.h>

/* Reference constants (device.dart). */
static const uint8_t DEFAULT_DEVICE_ADDR[6] = {0x9E, 0xE8, 0x28, 0x31, 0xC7, 0x33};
#define DEFAULT_REVISION 0x8A
#define DEFAULT_SERIAL   0x01D88151u

/* HID class requests. */
#define HID_GET_REPORT   0x01
#define HID_GET_IDLE     0x02
#define HID_GET_PROTOCOL 0x03
#define HID_SET_REPORT   0x09
#define HID_SET_IDLE     0x0A
#define HID_SET_PROTOCOL 0x0B

/* Standard requests. */
#define STD_GET_DESCRIPTOR 0x06
#define STD_GET_INTERFACE  0x0A
#define STD_SET_INTERFACE  0x0B

/* ---------------------------------------------------------------------------- */

static void put_u16_be(uint8_t *p, uint16_t v) { p[0] = (uint8_t)(v >> 8); p[1] = (uint8_t)v; }

static void put_u32_le(uint8_t *p, uint32_t v)
{
    p[0] = (uint8_t)v; p[1] = (uint8_t)(v >> 8); p[2] = (uint8_t)(v >> 16); p[3] = (uint8_t)(v >> 24);
}

/* eeprom.read(bank, addr, len), wrapping inside the bank instead of throwing. */
static void eeprom_read(const ds3_t *d, int bank, int addr, int len, uint8_t *out)
{
    for (int i = 0; i < len; i++) out[i] = d->eeprom[bank & 1][(addr + i) & 0xFF];
}

void ds3_init(ds3_t *d)
{
    memset(d, 0, sizeof(*d));
    memcpy(d->eeprom[0], DS3_EEPROM_A_INIT, 256);
    memcpy(d->eeprom[1], DS3_EEPROM_B_INIT, 256);
    memcpy(d->device_addr, DEFAULT_DEVICE_ADDR, 6);
    /* paired_addr stays 00:00:00:00:00:00 */
    d->revision = DEFAULT_REVISION;
    d->serial   = DEFAULT_SERIAL;

    /* InputReport() constructor. */
    d->input[5] = d->input[6] = d->input[7] = d->input[8] = 128;
    d->input[30] = 0x05;
    for (int off = 40; off < 48; off += 2) put_u16_be(&d->input[off], 511);
}

bool ds3_streaming(const ds3_t *d) { return d->state[1] == 0x01; }

/* ---- Input report ------------------------------------------------------------ */

int ds3_pressure_index(int bit)
{
    /* UP..SQUARE have analog pressure at bit + 9 (UP=13 ... SQUARE=24). */
    if (bit >= DS3_BTN_UP && bit <= DS3_BTN_SQUARE) return bit + 9;
    return -1;
}

void ds3_set_buttons(ds3_t *d, uint32_t mask)
{
    mask &= (1u << DS3_BTN_COUNT) - 1;
    d->buttons = mask;
    d->input[1] = (uint8_t)(mask);
    d->input[2] = (uint8_t)(mask >> 8);
    d->input[3] = (uint8_t)(mask >> 16);
    for (int bit = DS3_BTN_UP; bit <= DS3_BTN_SQUARE; bit++)
        d->input[ds3_pressure_index(bit)] = (mask & DS3_MASK(bit)) ? 255 : 0;
}

void ds3_set_sticks(ds3_t *d, uint8_t lx, uint8_t ly, uint8_t rx, uint8_t ry)
{
    d->input[5] = lx; d->input[6] = ly; d->input[7] = rx; d->input[8] = ry;
}

int ds3_build_input(const ds3_t *d, uint8_t *out)
{
    out[0] = 0x01;
    memcpy(out + 1, d->input, DS3_INPUT_LEN);
    return DS3_INPUT_WIRE_LEN;
}

uint8_t ds3_axis(int32_t v, bool invert)
{
    if (v < -32768) v = -32768;
    if (v > 32767) v = 32767;
    int b = (v + 32768) >> 8;          /* 0..255, 0 -> 128 */
    if (invert) b = 256 - b;           /* 0 -> 128, max up -> 1, max down -> 256 */
    if (b > 255) b = 255;
    if (b < 0) b = 0;
    return (uint8_t)b;
}

/* ---- GET_REPORT feature handlers (feature_reports.dart) ---------------------- */

static int get_controller_info(const ds3_t *d, uint8_t *r)
{
    memset(r, 0, DS3_FEATURE_LEN);
    r[0] = 0x00;
    r[1] = 0x01;
    eeprom_read(d, 0, 0x01, 0x04, &r[2]);   /* [2..5]  (Dart: read(0x01, 0x04)) */
    eeprom_read(d, 0, 0x60, 0x2C, &r[5]);   /* [5..48] overwrites [5]            */
    return DS3_FEATURE_LEN;
}

static int get_eeprom_block(const ds3_t *d, uint8_t *r)
{
    static const uint8_t hdr[5] = {0x57, 0x01, 0xFF, 0xFF, 0x10};
    memset(r, 0, DS3_FEATURE_LEN);
    memcpy(r, hdr, 5);
    eeprom_read(d, d->ptr_bank, d->ptr_addr & 0xF0, 16, &r[5]);
    return DS3_FEATURE_LEN;
}

static int get_device_info(const ds3_t *d, uint8_t *r)
{
    memset(r, 0, DS3_FEATURE_LEN);
    r[0] = 0xF2; r[1] = 0xFF; r[2] = 0xFF; r[3] = 0x00;
    for (int i = 0; i < 6; i++) r[4 + i] = d->device_addr[5 - i];
    r[10] = 0x00; r[11] = 0x03;
    put_u32_le(&r[12], d->serial);
    r[16] = d->revision;
    eeprom_read(d, 0, 0x6C, 0x1F, &r[17]);
    return DS3_FEATURE_LEN;
}

static int get_pairing_info(const ds3_t *d, uint8_t *r)
{
    memset(r, 0, DS3_FEATURE_LEN);
    r[0] = 0x01; r[1] = 0x00;
    memcpy(&r[2], d->paired_addr, 6);
    r[8] = d->device_addr[1];   /* deviceAddr.sublist(0, 2).reversed */
    r[9] = d->device_addr[0];
    r[10] = 0x00; r[11] = 0x03;
    put_u32_le(&r[12], d->serial);
    r[16] = d->revision;
    eeprom_read(d, 0, 0x6C, 0x1F, &r[17]);
    return DS3_FEATURE_LEN;
}

static int get_sensor_config(const ds3_t *d, uint8_t *r)
{
    memset(r, 0, DS3_FEATURE_LEN);
    r[1] = 0xEF;
    eeprom_read(d, 0, 0x01, 4, &r[2]);       /* [2..5]                         */
    memcpy(&r[5], d->state, 4);              /* [5..8], overwrites [5] (Dart)  */
    eeprom_read(d, 1, d->state[2], 0x10, &r[0x11]);
    r[0x30] = 0x05;
    return DS3_FEATURE_LEN;
}

static int get_sensor_parameters(const ds3_t *d, uint8_t *r)
{
    memset(r, 0, DS3_FEATURE_LEN);
    r[7] = 0xFF;
    eeprom_read(d, 0, 0x8C, 20, &r[0x11]);
    r[0x30] = 0x05;
    return DS3_FEATURE_LEN;
}

static int get_sensor_status(const ds3_t *d, uint8_t *r)
{
    memset(r, 0, DS3_FEATURE_LEN);
    r[0] = 0x00; r[1] = 0x01; r[2] = 0x00; r[3] = 0x00;
    r[4] = d->eeprom[0][0x03];
    memcpy(&r[5], d->state, 4);
    eeprom_read(d, 1, d->state[2], 0x10, &r[0x11]);
    r[0x30] = 0x05;
    return DS3_FEATURE_LEN;
}

int ds3_get_report(ds3_t *d, uint8_t type, uint8_t id, uint8_t *out)
{
    if (type == DS3_RT_INPUT && id == 0x01) return ds3_build_input(d, out);
    if (type != DS3_RT_FEATURE) return -1;
    switch (id) {
        case 0x01: return get_controller_info(d, out);
        case 0xF1: return get_eeprom_block(d, out);
        case 0xF2: return get_device_info(d, out);
        case 0xF5: return get_pairing_info(d, out);
        case 0xEF: return get_sensor_config(d, out);
        case 0xF7: return get_sensor_parameters(d, out);
        case 0xF8: return get_sensor_status(d, out);
        default:   return -1;
    }
}

/* ---- SET_REPORT handlers ------------------------------------------------------ */

static int set_output(ds3_t *d, const uint8_t *data, int len)
{
    /* "Starts with the report ID, like reports on the OUT endpoint." */
    if (len > 0 && data[0] == 0x01) { data++; len--; }
    if (len <= 0 || len > DS3_OUTPUT_LEN) return DS3_SET_BAD;
    memset(d->output, 0, sizeof(d->output));
    memcpy(d->output, data, (size_t)len);
    d->output_count++;
    return DS3_SET_OK;
}

static int set_sensor_state(ds3_t *d, const uint8_t *data, int len)
{
    if (len < 8) return DS3_SET_BAD;
    memcpy(d->state, &data[4], 4);
    return DS3_SET_OK;
}

static int set_eeprom_access(ds3_t *d, const uint8_t *data, int len)
{
    if (len < 2) return DS3_SET_BAD;
    switch (data[1]) {
        case 0x0B: /* set pointer */
            if (len < 6 || data[4] > 1) return DS3_SET_BAD;
            d->ptr_bank = data[4];
            d->ptr_addr = data[5];
            return DS3_SET_OK;
        case 0x0A: { /* write a 16-byte block at the pointer */
            if (len < 7) return DS3_SET_BAD;
            int n = len - 7;
            if (n > 16) n = 16;
            if (d->ptr_addr + n > 256) n = 256 - d->ptr_addr;
            memcpy(&d->eeprom[d->ptr_bank][d->ptr_addr], &data[7], (size_t)n);
            return DS3_SET_OK;
        }
        default:
            return DS3_SET_BAD;
    }
}

static int handle_command(ds3_t *d, const uint8_t *data, int len)
{
    uint8_t cmd;
    if (len >= 2 && data[0] == 0x42) cmd = data[1];
    /* Tolerate a host that prefixes the report ID (F4 42 xx). */
    else if (len >= 3 && data[0] == 0xF4 && data[1] == 0x42) cmd = data[2];
    else return DS3_SET_BAD;

    switch (cmd) {
        case 0x02: /* enable input streaming */
        case 0x0C: /* startup */
            d->state[1] = 0x01; break;
        case 0x01: /* disable input streaming */
            d->state[1] = 0x00; break;
        case 0x03: /* enable motion sensors */
            d->state[1] = 0x03; break;
        case 0x04: /* restart  */
        case 0x0B: /* shutdown */
            memset(d->state, 0, 4);
            d->ptr_bank = 0; d->ptr_addr = 0;
            break;
        default:
            return DS3_SET_BAD;
    }
    d->f4_count++;
    d->last_f4_cmd = cmd;
    return DS3_SET_OK;
}

static int set_paired_host(ds3_t *d, const uint8_t *data, int len)
{
    if (len < 8) return DS3_SET_BAD;
    memcpy(d->paired_addr, &data[2], 6);
    return DS3_SET_OK;
}

int ds3_set_report(ds3_t *d, uint8_t type, uint8_t id, const uint8_t *data, int len)
{
    if (type == DS3_RT_OUTPUT && id == 0x01) return set_output(d, data, len);
    if (type != DS3_RT_FEATURE) return DS3_SET_UNHANDLED;
    switch (id) {
        case 0xEF: return set_sensor_state(d, data, len);
        case 0xF1: return set_eeprom_access(d, data, len);
        case 0xF4: return handle_command(d, data, len);
        case 0xF5: return set_paired_host(d, data, len);
        default:   return DS3_SET_UNHANDLED;
    }
}

/* ---- Control request dispatch -------------------------------------------------- */

static const uint8_t HID_DESCRIPTOR[9] = {
    0x09, 0x21, 0x11, 0x01, 0x00, 0x01, 0x22, DS3_REPORT_DESC_LEN & 0xFF, DS3_REPORT_DESC_LEN >> 8
};

static ds3_ctrl_kind reply_in(const ds3_setup_t *s, uint8_t *reply, int *reply_len,
                              const uint8_t *src, int n)
{
    if (n > s->wLength) n = s->wLength;
    if (src != reply) memcpy(reply, src, (size_t)n);
    *reply_len = n;
    return DS3_CTRL_IN;
}

ds3_ctrl_kind ds3_ctrl_setup(ds3_t *d, const ds3_setup_t *s,
                             uint8_t *reply, int *reply_len, const char **what)
{
    const char *dummy;
    if (!what) what = &dummy;
    *reply_len = 0;
    *what = "?";

    uint8_t hi = (uint8_t)(s->wValue >> 8), lo = (uint8_t)s->wValue;

    switch (s->bmRequestType) {
    case 0xA1: /* class, interface, device->host */
        switch (s->bRequest) {
        case HID_GET_REPORT: {
            *what = "GET_REPORT";
            uint8_t tmp[DS3_CTRL_BUF_LEN];
            int n = ds3_get_report(d, hi, lo, tmp);
            if (n < 0) return DS3_CTRL_STALL;
            return reply_in(s, reply, reply_len, tmp, n);
        }
        case HID_GET_IDLE: {
            *what = "GET_IDLE";
            static const uint8_t z = 0;
            return reply_in(s, reply, reply_len, &z, 1);
        }
        case HID_GET_PROTOCOL: {
            *what = "GET_PROTOCOL";
            static const uint8_t report_proto = 1;
            return reply_in(s, reply, reply_len, &report_proto, 1);
        }
        }
        break;

    case 0x21: /* class, interface, host->device */
        switch (s->bRequest) {
        case HID_SET_REPORT:
            *what = "SET_REPORT";
            if (s->wLength == 0) {
                ds3_set_report(d, hi, lo, NULL, 0);
                return DS3_CTRL_ACK;
            }
            return DS3_CTRL_OUT;
        case HID_SET_IDLE:     *what = "SET_IDLE";     return DS3_CTRL_ACK;
        case HID_SET_PROTOCOL: *what = "SET_PROTOCOL"; return DS3_CTRL_ACK;
        }
        break;

    case 0x81: /* standard, interface, device->host */
        if (s->bRequest == STD_GET_DESCRIPTOR) {
            if (hi == 0x22) { *what = "GET_DESC(REPORT)";
                return reply_in(s, reply, reply_len, DS3_REPORT_DESC, DS3_REPORT_DESC_LEN); }
            if (hi == 0x21) { *what = "GET_DESC(HID)";
                return reply_in(s, reply, reply_len, HID_DESCRIPTOR, sizeof(HID_DESCRIPTOR)); }
            *what = "GET_DESC(?)";
        } else if (s->bRequest == STD_GET_INTERFACE) {
            *what = "GET_INTERFACE";
            static const uint8_t alt0 = 0;
            return reply_in(s, reply, reply_len, &alt0, 1);
        }
        break;

    case 0x01: /* standard, interface, host->device */
        if (s->bRequest == STD_SET_INTERFACE && s->wValue == 0) {
            *what = "SET_INTERFACE";
            return DS3_CTRL_ACK;
        }
        break;
    }
    return DS3_CTRL_STALL;
}

int ds3_ctrl_out_data(ds3_t *d, const ds3_setup_t *s, const uint8_t *data, int len)
{
    if (s->bmRequestType == 0x21 && s->bRequest == HID_SET_REPORT)
        return ds3_set_report(d, (uint8_t)(s->wValue >> 8), (uint8_t)s->wValue, data, len);
    return DS3_SET_UNHANDLED;
}
