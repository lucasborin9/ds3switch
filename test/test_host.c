/*
 * Host-side unit tests for source/ds3.c (no libnx).
 *   gcc -std=c99 -Wall -Wextra -Isource source/ds3.c test/test_host.c -o test_host
 */
#include <stdio.h>
#include <string.h>

#include "ds3.h"
#include "ds3_tables.h"

static int g_fail, g_checks;

#define CHECK(cond) do { g_checks++; if (!(cond)) { g_fail++; \
    printf("  FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); } } while (0)
#define CHECK_EQ(a, b) do { long _a = (long)(a), _b = (long)(b); g_checks++; if (_a != _b) { g_fail++; \
    printf("  FAIL %s:%d: %s == %s (0x%lX != 0x%lX)\n", __FILE__, __LINE__, #a, #b, _a, _b); } } while (0)

static const uint8_t MAC[6] = {0x9E, 0xE8, 0x28, 0x31, 0xC7, 0x33};

static int set_feature(ds3_t *d, uint8_t id, const uint8_t *data, int len)
{
    return ds3_set_report(d, DS3_RT_FEATURE, id, data, len);
}

static void test_report_descriptor(void)
{
    puts("report descriptor");
    static const uint8_t head[6] = {0x05, 0x01, 0x09, 0x04, 0xA1, 0x01};
    CHECK_EQ(sizeof(DS3_REPORT_DESC), 148);
    CHECK_EQ(DS3_REPORT_DESC_LEN, 148);
    CHECK(memcmp(DS3_REPORT_DESC, head, 6) == 0);
    CHECK_EQ(DS3_REPORT_DESC[147], 0xC0);
    /* Tables sanity (firmware 0x0C08, controller type 0x04). */
    CHECK_EQ(DS3_EEPROM_A_INIT[0], 0x01);
    CHECK_EQ(DS3_EEPROM_A_INIT[1], 0x04);
    CHECK_EQ(DS3_EEPROM_A_INIT[3], 0x08);
    CHECK_EQ(DS3_EEPROM_A_INIT[0x60], 0x0C);
}

static void test_f2(void)
{
    puts("F2 device info");
    ds3_t d; ds3_init(&d);
    uint8_t r[DS3_CTRL_BUF_LEN];
    int n = ds3_get_report(&d, DS3_RT_FEATURE, 0xF2, r);
    CHECK_EQ(n, 64);
    CHECK_EQ(r[0], 0xF2); CHECK_EQ(r[1], 0xFF); CHECK_EQ(r[2], 0xFF); CHECK_EQ(r[3], 0x00);
    for (int i = 0; i < 6; i++) CHECK_EQ(r[4 + i], MAC[5 - i]);
    CHECK_EQ(r[10], 0x00); CHECK_EQ(r[11], 0x03);
    CHECK_EQ(r[12], 0x51); CHECK_EQ(r[13], 0x81); CHECK_EQ(r[14], 0xD8); CHECK_EQ(r[15], 0x01);
    CHECK_EQ(r[16], 0x8A);
    CHECK(memcmp(&r[17], &DS3_EEPROM_A_INIT[0x6C], 0x1F) == 0);
    for (int i = 48; i < 64; i++) CHECK_EQ(r[i], 0);
}

static void test_f5(void)
{
    puts("F5 pairing info (get/set)");
    ds3_t d; ds3_init(&d);
    uint8_t r[DS3_CTRL_BUF_LEN];
    CHECK_EQ(ds3_get_report(&d, DS3_RT_FEATURE, 0xF5, r), 64);
    CHECK_EQ(r[0], 0x01); CHECK_EQ(r[1], 0x00);
    for (int i = 2; i < 8; i++) CHECK_EQ(r[i], 0);
    CHECK_EQ(r[8], 0xE8); CHECK_EQ(r[9], 0x9E);
    CHECK_EQ(r[11], 0x03); CHECK_EQ(r[12], 0x51); CHECK_EQ(r[16], 0x8A);

    uint8_t set[8] = {0x01, 0x00, 0xAA, 0xBB, 0xCC, 0xDD, 0xEE, 0xFF};
    CHECK_EQ(set_feature(&d, 0xF5, set, 8), DS3_SET_OK);
    ds3_get_report(&d, DS3_RT_FEATURE, 0xF5, r);
    CHECK(memcmp(&r[2], &set[2], 6) == 0);
    CHECK_EQ(set_feature(&d, 0xF5, set, 7), DS3_SET_BAD);
}

static void test_f4_streaming(void)
{
    puts("F4 commands / streaming");
    ds3_t d; ds3_init(&d);
    CHECK(!ds3_streaming(&d));

    const uint8_t on[4]  = {0x42, 0x02, 0x00, 0x00};
    const uint8_t off[4] = {0x42, 0x01, 0x00, 0x00};
    const uint8_t boot[4] = {0x42, 0x0C, 0x00, 0x00};
    const uint8_t mot[4] = {0x42, 0x03, 0x00, 0x00};
    const uint8_t rst[4] = {0x42, 0x04, 0x00, 0x00};
    const uint8_t bad[4] = {0x43, 0x02, 0x00, 0x00};

    CHECK_EQ(set_feature(&d, 0xF4, on, 4), DS3_SET_OK);
    CHECK(ds3_streaming(&d));
    CHECK_EQ(d.f4_count, 1);
    CHECK_EQ(set_feature(&d, 0xF4, off, 4), DS3_SET_OK);
    CHECK(!ds3_streaming(&d));
    CHECK_EQ(set_feature(&d, 0xF4, boot, 4), DS3_SET_OK);
    CHECK(ds3_streaming(&d));
    CHECK_EQ(set_feature(&d, 0xF4, mot, 4), DS3_SET_OK);
    CHECK_EQ(d.state[1], 0x03);
    CHECK(!ds3_streaming(&d));

    /* 42 04 zeroes state[] and resets the EEPROM pointer. */
    const uint8_t ef[8] = {0, 0, 0, 0, 0x11, 0x01, 0x90, 0x22};
    CHECK_EQ(set_feature(&d, 0xEF, ef, 8), DS3_SET_OK);
    const uint8_t ptr[6] = {0x00, 0x0B, 0x00, 0x00, 0x01, 0x90};
    CHECK_EQ(set_feature(&d, 0xF1, ptr, 6), DS3_SET_OK);
    CHECK_EQ(set_feature(&d, 0xF4, rst, 4), DS3_SET_OK);
    for (int i = 0; i < 4; i++) CHECK_EQ(d.state[i], 0);
    CHECK_EQ(d.ptr_bank, 0); CHECK_EQ(d.ptr_addr, 0);

    CHECK_EQ(set_feature(&d, 0xF4, bad, 4), DS3_SET_BAD);
    const uint8_t unknown_cmd[2] = {0x42, 0x77};
    CHECK_EQ(set_feature(&d, 0xF4, unknown_cmd, 2), DS3_SET_BAD);
    /* Report-ID-prefixed variant is tolerated. */
    const uint8_t prefixed[5] = {0xF4, 0x42, 0x02, 0x00, 0x00};
    CHECK_EQ(set_feature(&d, 0xF4, prefixed, 5), DS3_SET_OK);
    CHECK(ds3_streaming(&d));
}

static void test_eeprom_pointer(void)
{
    puts("F1 EEPROM pointer protocol");
    ds3_t d; ds3_init(&d);
    uint8_t r[DS3_CTRL_BUF_LEN];
    static const uint8_t hdr[5] = {0x57, 0x01, 0xFF, 0xFF, 0x10};

    const uint8_t ptr[6] = {0x00, 0x0B, 0x00, 0x00, 0x01, 0x90};
    CHECK_EQ(set_feature(&d, 0xF1, ptr, 6), DS3_SET_OK);
    CHECK_EQ(ds3_get_report(&d, DS3_RT_FEATURE, 0xF1, r), 64);
    CHECK(memcmp(r, hdr, 5) == 0);
    CHECK(memcmp(&r[5], &DS3_EEPROM_B_INIT[0x90], 16) == 0);
    CHECK_EQ(r[21], 0);

    /* Unaligned pointer is rounded down to the 16-byte block. */
    const uint8_t ptr2[6] = {0x00, 0x0B, 0x00, 0x00, 0x00, 0x27};
    set_feature(&d, 0xF1, ptr2, 6);
    ds3_get_report(&d, DS3_RT_FEATURE, 0xF1, r);
    CHECK(memcmp(&r[5], &DS3_EEPROM_A_INIT[0x20], 16) == 0);

    /* Write a block, read it back. */
    set_feature(&d, 0xF1, ptr, 6);
    uint8_t wr[64] = {0x00, 0x0A};
    for (int i = 0; i < 16; i++) wr[7 + i] = (uint8_t)(0xA0 + i);
    wr[7 + 16] = 0x55; /* must NOT be written (block is 16 bytes) */
    CHECK_EQ(set_feature(&d, 0xF1, wr, 64), DS3_SET_OK);
    ds3_get_report(&d, DS3_RT_FEATURE, 0xF1, r);
    CHECK(memcmp(&r[5], &wr[7], 16) == 0);
    CHECK_EQ(d.eeprom[1][0xA0], DS3_EEPROM_B_INIT[0xA0]);

    /* Invalid bank / command. */
    const uint8_t badbank[6] = {0x00, 0x0B, 0x00, 0x00, 0x02, 0x00};
    CHECK_EQ(set_feature(&d, 0xF1, badbank, 6), DS3_SET_BAD);
    const uint8_t badcmd[6] = {0x00, 0x0C, 0x00, 0x00, 0x00, 0x00};
    CHECK_EQ(set_feature(&d, 0xF1, badcmd, 6), DS3_SET_BAD);
}

static void test_other_features(void)
{
    puts("01 / EF / F7 / F8 / input GET_REPORT");
    ds3_t d; ds3_init(&d);
    uint8_t r[DS3_CTRL_BUF_LEN];

    CHECK_EQ(ds3_get_report(&d, DS3_RT_FEATURE, 0x01, r), 64);
    CHECK_EQ(r[0], 0x00); CHECK_EQ(r[1], 0x01);
    CHECK_EQ(r[2], DS3_EEPROM_A_INIT[1]); CHECK_EQ(r[3], DS3_EEPROM_A_INIT[2]);
    CHECK_EQ(r[4], DS3_EEPROM_A_INIT[3]);
    CHECK(memcmp(&r[5], &DS3_EEPROM_A_INIT[0x60], 0x2C) == 0);

    const uint8_t ef[8] = {0, 0, 0, 0, 0x11, 0x01, 0x90, 0x22};
    set_feature(&d, 0xEF, ef, 8);
    CHECK_EQ(ds3_get_report(&d, DS3_RT_FEATURE, 0xEF, r), 64);
    CHECK_EQ(r[0], 0x00); CHECK_EQ(r[1], 0xEF);
    CHECK_EQ(r[2], DS3_EEPROM_A_INIT[1]); CHECK_EQ(r[3], DS3_EEPROM_A_INIT[2]);
    CHECK_EQ(r[4], DS3_EEPROM_A_INIT[3]);
    CHECK_EQ(r[5], 0x11); CHECK_EQ(r[6], 0x01); CHECK_EQ(r[7], 0x90); CHECK_EQ(r[8], 0x22);
    CHECK(memcmp(&r[0x11], &DS3_EEPROM_B_INIT[0x90], 16) == 0);
    CHECK_EQ(r[0x30], 0x05);

    CHECK_EQ(ds3_get_report(&d, DS3_RT_FEATURE, 0xF7, r), 64);
    CHECK_EQ(r[7], 0xFF);
    CHECK(memcmp(&r[0x11], &DS3_EEPROM_A_INIT[0x8C], 20) == 0);
    CHECK_EQ(r[0x30], 0x05);

    CHECK_EQ(ds3_get_report(&d, DS3_RT_FEATURE, 0xF8, r), 64);
    CHECK_EQ(r[1], 0x01); CHECK_EQ(r[4], DS3_EEPROM_A_INIT[3]);
    CHECK_EQ(r[5], 0x11); CHECK_EQ(r[7], 0x90);
    CHECK(memcmp(&r[0x11], &DS3_EEPROM_B_INIT[0x90], 16) == 0);
    CHECK_EQ(r[0x30], 0x05);

    CHECK_EQ(ds3_get_report(&d, DS3_RT_INPUT, 0x01, r), 49);
    CHECK_EQ(r[0], 0x01);
    CHECK_EQ(ds3_get_report(&d, DS3_RT_FEATURE, 0x42, r), -1);
    CHECK_EQ(ds3_get_report(&d, DS3_RT_OUTPUT, 0x01, r), -1);
    CHECK_EQ(set_feature(&d, 0x99, ef, 8), DS3_SET_UNHANDLED);
}

static void test_input_report(void)
{
    puts("input report");
    ds3_t d; ds3_init(&d);
    uint8_t w[DS3_INPUT_WIRE_LEN];

    CHECK_EQ(ds3_build_input(&d, w), 49);
    CHECK_EQ(w[0], 0x01);
    const uint8_t *in = w + 1;
    CHECK_EQ(in[5], 128); CHECK_EQ(in[6], 128); CHECK_EQ(in[7], 128); CHECK_EQ(in[8], 128);
    CHECK_EQ(in[30], 0x05);
    for (int off = 40; off < 48; off += 2) { CHECK_EQ(in[off], 0x01); CHECK_EQ(in[off + 1], 0xFF); }
    CHECK_EQ(in[1] | in[2] | in[3], 0);

    ds3_set_buttons(&d, DS3_MASK(DS3_BTN_PS));
    ds3_build_input(&d, w);
    CHECK_EQ(in[3], 0x01); CHECK_EQ(in[1], 0); CHECK_EQ(in[2], 0);

    ds3_set_buttons(&d, DS3_MASK(DS3_BTN_CROSS));
    ds3_build_input(&d, w);
    CHECK_EQ(in[2], 0x40);          /* bit 14 = byte 2 bit 6 */
    CHECK_EQ(in[3], 0x00);
    CHECK_EQ(in[23], 255);
    CHECK_EQ(ds3_pressure_index(DS3_BTN_UP), 13);
    CHECK_EQ(ds3_pressure_index(DS3_BTN_SQUARE), 24);
    CHECK_EQ(ds3_pressure_index(DS3_BTN_PS), -1);
    CHECK_EQ(ds3_pressure_index(DS3_BTN_START), -1);

    ds3_set_buttons(&d, DS3_MASK(DS3_BTN_SELECT) | DS3_MASK(DS3_BTN_UP) | DS3_MASK(DS3_BTN_SQUARE));
    ds3_build_input(&d, w);
    CHECK_EQ(in[1], 0x11); CHECK_EQ(in[2], 0x80);
    CHECK_EQ(in[13], 255); CHECK_EQ(in[24], 255); CHECK_EQ(in[23], 0);

    ds3_set_buttons(&d, 0);
    ds3_build_input(&d, w);
    for (int i = 13; i <= 24; i++) CHECK_EQ(in[i], 0);

    /* Stick conversion. */
    CHECK_EQ(ds3_axis(0, false), 128);
    CHECK_EQ(ds3_axis(0, true), 128);
    CHECK_EQ(ds3_axis(-32768, false), 0);
    CHECK_EQ(ds3_axis(32767, false), 255);
    CHECK_EQ(ds3_axis(32767, true), 1);     /* Switch up -> DS3 up (low) */
    CHECK_EQ(ds3_axis(-32768, true), 255);
    ds3_set_sticks(&d, 1, 2, 3, 4);
    ds3_build_input(&d, w);
    CHECK_EQ(in[5], 1); CHECK_EQ(in[8], 4);
}

static void test_output_report(void)
{
    puts("output report");
    ds3_t d; ds3_init(&d);
    uint8_t out[49] = {0x01, 0x00, 0xFE, 0x00, 0xFE};
    CHECK_EQ(ds3_set_report(&d, DS3_RT_OUTPUT, 0x01, out, 49), DS3_SET_OK);
    CHECK_EQ(d.output[1], 0xFE);          /* leading 0x01 skipped */
    CHECK_EQ(d.output_count, 1);
    CHECK_EQ(ds3_set_report(&d, DS3_RT_OUTPUT, 0x01, out + 1, 48), DS3_SET_OK);
    CHECK_EQ(d.output[1], 0xFE);
}

static ds3_setup_t setup(uint8_t rt, uint8_t req, uint16_t val, uint16_t idx, uint16_t len)
{
    ds3_setup_t s = {rt, req, val, idx, len};
    return s;
}

static void test_ctrl_dispatch(void)
{
    puts("control request dispatch");
    ds3_t d; ds3_init(&d);
    uint8_t reply[DS3_CTRL_BUF_LEN];
    int n; const char *what;
    ds3_setup_t s;

    /* HID report descriptor, truncated to wLength. */
    s = setup(0x81, 0x06, 0x2200, 0, 0x00FF);
    CHECK_EQ(ds3_ctrl_setup(&d, &s, reply, &n, &what), DS3_CTRL_IN);
    CHECK_EQ(n, 148);
    CHECK(memcmp(reply, DS3_REPORT_DESC, 148) == 0);
    s.wLength = 9;
    CHECK_EQ(ds3_ctrl_setup(&d, &s, reply, &n, &what), DS3_CTRL_IN);
    CHECK_EQ(n, 9);

    /* HID descriptor. */
    static const uint8_t hid[9] = {0x09, 0x21, 0x11, 0x01, 0x00, 0x01, 0x22, 0x94, 0x00};
    s = setup(0x81, 0x06, 0x2100, 0, 9);
    CHECK_EQ(ds3_ctrl_setup(&d, &s, reply, &n, &what), DS3_CTRL_IN);
    CHECK(n == 9 && memcmp(reply, hid, 9) == 0);

    /* GET_REPORT feature F2, wLength 64 and a shorter wLength. */
    s = setup(0xA1, 0x01, 0x03F2, 0, 64);
    CHECK_EQ(ds3_ctrl_setup(&d, &s, reply, &n, &what), DS3_CTRL_IN);
    CHECK_EQ(n, 64); CHECK_EQ(reply[0], 0xF2);
    s.wLength = 17;
    ds3_ctrl_setup(&d, &s, reply, &n, &what);
    CHECK_EQ(n, 17);

    /* Unknown GET_REPORT -> stall. */
    s = setup(0xA1, 0x01, 0x03AB, 0, 64);
    CHECK_EQ(ds3_ctrl_setup(&d, &s, reply, &n, &what), DS3_CTRL_STALL);

    /* SET_IDLE / SET_PROTOCOL -> ack. */
    s = setup(0x21, 0x0A, 0, 0, 0);
    CHECK_EQ(ds3_ctrl_setup(&d, &s, reply, &n, &what), DS3_CTRL_ACK);
    s = setup(0x21, 0x0B, 1, 0, 0);
    CHECK_EQ(ds3_ctrl_setup(&d, &s, reply, &n, &what), DS3_CTRL_ACK);

    /* SET_REPORT F4 42 0C via the OUT data path. */
    s = setup(0x21, 0x09, 0x03F4, 0, 4);
    CHECK_EQ(ds3_ctrl_setup(&d, &s, reply, &n, &what), DS3_CTRL_OUT);
    const uint8_t f4[4] = {0x42, 0x0C, 0x00, 0x00};
    CHECK_EQ(ds3_ctrl_out_data(&d, &s, f4, 4), DS3_SET_OK);
    CHECK(ds3_streaming(&d));

    /* Unknown vendor request -> stall. */
    s = setup(0xC0, 0x55, 0, 0, 8);
    CHECK_EQ(ds3_ctrl_setup(&d, &s, reply, &n, &what), DS3_CTRL_STALL);
}

int main(void)
{
    test_report_descriptor();
    test_f2();
    test_f5();
    test_f4_streaming();
    test_eeprom_pointer();
    test_other_features();
    test_input_report();
    test_output_report();
    test_ctrl_dispatch();
    printf("\n%d checks, %d failed\n", g_checks, g_fail);
    return g_fail ? 1 : 0;
}
