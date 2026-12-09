/*
 * ds3switch - make a Switch (Lite) pretend to be a DualShock 3 over USB-C.
 *
 * libnx glue: usb:ds device setup, control requests, interrupt endpoints,
 * pad mapping, console UI and log file. All protocol logic lives in ds3.c.
 *
 * Protocol ported from GuillaumeMCK/droidshock3 (MIT). See LICENSE.
 */
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>

#include <switch.h>

#include "ds3.h"
#include "ds3_tables.h"

/* Start-screen defaults (both can still be toggled at runtime).
 * USE_HS: 1 = Full + High + Super, exactly like libnx usbComms (confirmed
 *         working with a PS3); 0 = Full speed only (like a real DS3).
 * EXPLICIT_STATUS: 1 = also post a zero-length status stage after every
 *         control data stage (confirmed working with a PS3); 0 = auto. */
#ifndef USE_HS
#define USE_HS 1
#endif
#ifndef EXPLICIT_STATUS
#define EXPLICIT_STATUS 1
#endif

#define APP_DIR   "sdmc:/switch/ds3switch"
#define LOG_PATH  APP_DIR "/log.txt"

#define REPORT_INTERVAL_NS   8000000ULL   /* 8 ms                               */
#define CTRL_TIMEOUT_NS      1000000000ULL/* data/status stage timeout          */
#define USB_WAIT_IDLE_NS     50000000ULL  /* USB thread wake-up when idle       */

/* =========================================================================
 * Input mapping (Switch -> DS3). Edit here.
 * DS3 button definitions (DS3_BTN_*) come from droidshock3 by GuillaumeMCK
 * (MIT), see ds3.h.
 * ========================================================================= */
typedef struct { u64 npad; int ds3_bit; } ButtonMap;

static const ButtonMap BUTTON_MAP[] = {
    { HidNpadButton_Up,     DS3_BTN_UP       },
    { HidNpadButton_Down,   DS3_BTN_DOWN     },
    { HidNpadButton_Left,   DS3_BTN_LEFT     },
    { HidNpadButton_Right,  DS3_BTN_RIGHT    },
    { HidNpadButton_B,      DS3_BTN_CROSS    },
    { HidNpadButton_A,      DS3_BTN_CIRCLE   },
    { HidNpadButton_Y,      DS3_BTN_SQUARE   },
    { HidNpadButton_X,      DS3_BTN_TRIANGLE },
    { HidNpadButton_L,      DS3_BTN_L1       },
    { HidNpadButton_R,      DS3_BTN_R1       },
    { HidNpadButton_ZL,     DS3_BTN_L2       },
    { HidNpadButton_ZR,     DS3_BTN_R2       },
    { HidNpadButton_Minus,  DS3_BTN_SELECT   },
    { HidNpadButton_Plus,   DS3_BTN_START    },
    { HidNpadButton_StickL, DS3_BTN_L3       },
    { HidNpadButton_StickR, DS3_BTN_R3       },
};
/* PS button = both stick clicks together (L3 and R3 are not sent then). */
#define PS_COMBO     (HidNpadButton_StickL | HidNpadButton_StickR)
/* App shortcuts. While one is held, its buttons are not sent to the PS3. */
#define EXIT_COMBO   (HidNpadButton_ZL | HidNpadButton_ZR | HidNpadButton_Plus)
#define SCREEN_COMBO (HidNpadButton_ZL | HidNpadButton_ZR | HidNpadButton_Minus)

/* =========================================================================
 * Options (start screen)
 * ========================================================================= */
typedef struct {
    bool all_speeds;       /* false: Full only. true: Full+High+Super          */
    bool explicit_status;  /* also post a ZLP status stage after data stages   */
    bool force_stream;     /* stream input reports even before F4              */
} Options;

static Options g_opt = { USE_HS ? true : false, EXPLICIT_STATUS ? true : false, false };

/* =========================================================================
 * Shared state
 * ========================================================================= */
static Mutex g_lock;          /* protects g_ds3 */
static ds3_t g_ds3;

static volatile bool g_running = true;

typedef struct {
    UsbState state;
    UsbDeviceSpeed speed;
    bool configured;
    bool streaming;
    u32 reports_sent, reports_failed;
    u32 ctrl_count, unhandled, ack_timeouts;
    u32 out_reports;
    u32 f4_count;
    u8  last_f4;
    bool usb_ok;
} Stats;
static Stats g_stats;          /* written by the USB thread, read by the UI */

/* ---- Logging: UI ring + pending file buffer ----------------------------- */
#define LOG_LINES     14
#define LOG_LINE_LEN  100
#define HIST_LINES    12
#define FILEBUF_LEN   (32 * 1024)

static Mutex g_log_lock;
static char  g_log_ring[LOG_LINES][LOG_LINE_LEN];
static int   g_log_head;
static char  g_hist_ring[HIST_LINES][LOG_LINE_LEN];
static int   g_hist_head;
static char  g_filebuf[FILEBUF_LEN];
static size_t g_filebuf_len;
static u32   g_file_dropped;
static FILE *g_logfile;
static u64   g_t0;

static double now_s(void) { return (double)armTicksToNs(armGetSystemTick() - g_t0) / 1e9; }
static u64 now_ns(void) { return armTicksToNs(armGetSystemTick()); }

/* Copy with truncation (screen lines are intentionally cut). */
static void copy_trunc(char *dst, size_t dstsz, const char *src)
{
    size_t n = strlen(src);
    if (n >= dstsz) n = dstsz - 1;
    memcpy(dst, src, n);
    dst[n] = 0;
}

static void file_append_locked(const char *line)
{
    size_t n = strlen(line);
    if (g_filebuf_len + n + 1 >= FILEBUF_LEN) { g_file_dropped++; return; }
    memcpy(g_filebuf + g_filebuf_len, line, n);
    g_filebuf_len += n;
    g_filebuf[g_filebuf_len++] = '\n';
}

/* Log to screen ring + file. */
static void logmsg(const char *fmt, ...)
{
    char msg[LOG_LINE_LEN * 2], line[LOG_LINE_LEN * 2 + 16];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(msg, sizeof(msg), fmt, ap);
    va_end(ap);
    snprintf(line, sizeof(line), "[%8.3f] %s", now_s(), msg);

    mutexLock(&g_log_lock);
    copy_trunc(g_log_ring[g_log_head], LOG_LINE_LEN, line);
    g_log_head = (g_log_head + 1) % LOG_LINES;
    file_append_locked(line);
    mutexUnlock(&g_log_lock);
}

/* Control request history (screen) + file. */
static void histmsg(const char *fmt, ...)
{
    char msg[LOG_LINE_LEN * 2], line[LOG_LINE_LEN * 2 + 16];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(msg, sizeof(msg), fmt, ap);
    va_end(ap);
    snprintf(line, sizeof(line), "[%8.3f] CTRL %s", now_s(), msg);

    mutexLock(&g_log_lock);
    copy_trunc(g_hist_ring[g_hist_head], LOG_LINE_LEN, msg);
    g_hist_head = (g_hist_head + 1) % HIST_LINES;
    file_append_locked(line);
    mutexUnlock(&g_log_lock);
}

/* File-only detail line (hex dumps). */
static void filemsg(const char *fmt, ...)
{
    char msg[512], line[540];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(msg, sizeof(msg), fmt, ap);
    va_end(ap);
    snprintf(line, sizeof(line), "[%8.3f]      %s", now_s(), msg);
    mutexLock(&g_log_lock);
    file_append_locked(line);
    mutexUnlock(&g_log_lock);
}

static void log_flush_file(void)
{
    static char local[FILEBUF_LEN];
    size_t n;
    u32 dropped;
    mutexLock(&g_log_lock);
    n = g_filebuf_len;
    memcpy(local, g_filebuf, n);
    g_filebuf_len = 0;
    dropped = g_file_dropped;
    g_file_dropped = 0;
    mutexUnlock(&g_log_lock);

    if (!g_logfile) return;
    if (n) fwrite(local, 1, n, g_logfile);
    if (dropped) fprintf(g_logfile, "(%u log lines dropped, buffer full)\n", dropped);
    if (n || dropped) fflush(g_logfile);
}

static void hexstr(char *out, size_t outsz, const u8 *p, int n)
{
    size_t o = 0;
    out[0] = 0;
    for (int i = 0; i < n && o + 4 < outsz; i++)
        o += snprintf(out + o, outsz - o, "%02X ", p[i]);
    if (o) out[o - 1] = 0;
}

static const char *rcstr(Result rc)
{
    static char buf[4][24];
    static int idx;
    char *b = buf[idx++ & 3];
    if (R_SUCCEEDED(rc)) snprintf(b, 24, "ok");
    else snprintf(b, 24, "%04u-%04u (0x%X)", 2000 + R_MODULE(rc), R_DESCRIPTION(rc), rc);
    return b;
}

static const char *state_name(UsbState s)
{
    switch (s) {
        case UsbState_Detached:   return "Detached";
        case UsbState_Attached:   return "Attached";
        case UsbState_Powered:    return "Powered";
        case UsbState_Default:    return "Default";
        case UsbState_Address:    return "Address";
        case UsbState_Configured: return "Configured";
        case UsbState_Suspended:  return "Suspended";
        default:                  return "?";
    }
}

static const char *speed_name(UsbDeviceSpeed s)
{
    switch (s) {
        case UsbDeviceSpeed_None:  return "None";
        case UsbDeviceSpeed_Low:   return "Low";
        case UsbDeviceSpeed_Full:  return "Full";
        case UsbDeviceSpeed_High:  return "High";
        case UsbDeviceSpeed_Super: return "Super";
        default:                   return "?";
    }
}

/* =========================================================================
 * usb:ds setup
 * ========================================================================= */
static UsbDsInterface *g_iface;
static UsbDsEndpoint  *g_ep_in, *g_ep_out;
static u8 *g_ctrl_in_buf, *g_ctrl_out_buf, *g_in_buf, *g_out_buf;

#define TRY(step, expr) do { rc = (expr); logmsg("%-28s %s", step, rcstr(rc)); \
                             if (R_FAILED(rc)) return rc; } while (0)

static Result append_cfg(UsbDeviceSpeed speed, const void *p, size_t n)
{
    return usbDsInterface_AppendConfigurationData(g_iface, speed, p, n);
}

static Result usb_setup(void)
{
    Result rc;

    if (hosversionBefore(5, 0, 0)) {
        logmsg("HOS < 5.0.0 is not supported");
        return MAKERESULT(Module_Libnx, LibnxError_IncompatSysVer);
    }

    g_ctrl_in_buf  = aligned_alloc(0x1000, 0x1000);
    g_ctrl_out_buf = aligned_alloc(0x1000, 0x1000);
    g_in_buf       = aligned_alloc(0x1000, 0x1000);
    g_out_buf      = aligned_alloc(0x1000, 0x1000);
    if (!g_ctrl_in_buf || !g_ctrl_out_buf || !g_in_buf || !g_out_buf)
        return MAKERESULT(Module_Libnx, LibnxError_OutOfMemory);
    memset(g_ctrl_in_buf, 0, 0x1000);
    memset(g_ctrl_out_buf, 0, 0x1000);
    memset(g_in_buf, 0, 0x1000);
    memset(g_out_buf, 0, 0x1000);

    TRY("usbDsInitialize", usbDsInitialize());

    static const u16 langs[1] = { 0x0409 };
    u8 i_mfg = 0, i_prod = 0, i_serial = 0;
    TRY("AddLanguageStringDescriptor", usbDsAddUsbLanguageStringDescriptor(NULL, langs, 1));
    TRY("AddString(manufacturer)", usbDsAddUsbStringDescriptor(&i_mfg, "Sony Computer Entertainment Inc."));
    TRY("AddString(product)", usbDsAddUsbStringDescriptor(&i_prod, "PLAYSTATION(R)3 Controller"));
    TRY("AddString(serial)", usbDsAddUsbStringDescriptor(&i_serial, "SN00000000"));

    struct usb_device_descriptor dev = {
        .bLength            = USB_DT_DEVICE_SIZE,
        .bDescriptorType    = USB_DT_DEVICE,
        .bcdUSB             = 0x0200,
        .bDeviceClass       = 0x00,
        .bDeviceSubClass    = 0x00,
        .bDeviceProtocol    = 0x00,
        .bMaxPacketSize0    = 0x40,
        .idVendor           = 0x054C,
        .idProduct          = 0x0268,
        .bcdDevice          = 0x0100,
        .iManufacturer      = i_mfg,
        .iProduct           = i_prod,
        .iSerialNumber      = i_serial,
        .bNumConfigurations = 0x01,
    };
    TRY("SetDeviceDescriptor(Full)", usbDsSetUsbDeviceDescriptor(UsbDeviceSpeed_Full, &dev));

    if (g_opt.all_speeds) {
        TRY("SetDeviceDescriptor(High)", usbDsSetUsbDeviceDescriptor(UsbDeviceSpeed_High, &dev));
        struct usb_device_descriptor dev_ss = dev;
        dev_ss.bcdUSB = 0x0300;
        dev_ss.bMaxPacketSize0 = 0x09;
        TRY("SetDeviceDescriptor(Super)", usbDsSetUsbDeviceDescriptor(UsbDeviceSpeed_Super, &dev_ss));
        /* Same BOS as libnx usb_comms.c. */
        static const u8 bos[0x16] = {
            0x05, USB_DT_BOS, 0x16, 0x00, 0x02,
            0x07, USB_DT_DEVICE_CAPABILITY, 0x02, 0x02, 0x00, 0x00, 0x00,
            0x0A, USB_DT_DEVICE_CAPABILITY, 0x03, 0x00, 0x0E, 0x00, 0x03, 0x00, 0x00, 0x00,
        };
        TRY("SetBinaryObjectStore", usbDsSetBinaryObjectStore(bos, sizeof(bos)));
    }

    TRY("RegisterInterface", usbDsRegisterInterface(&g_iface));
    logmsg("interface_index = %u", g_iface->interface_index);

    struct usb_interface_descriptor intf = {
        .bLength            = USB_DT_INTERFACE_SIZE,
        .bDescriptorType    = USB_DT_INTERFACE,
        .bInterfaceNumber   = g_iface->interface_index,
        .bAlternateSetting  = 0,
        .bNumEndpoints      = 2,
        .bInterfaceClass    = USB_CLASS_HID,
        .bInterfaceSubClass = 0,
        .bInterfaceProtocol = 0,
        .iInterface         = 0,
    };
    struct usb_hid_descriptor hid = {
        .bLength                = USB_DT_HID_SIZE,
        .bDescriptorType        = USB_DT_HID,
        .bcdHID                 = 0x0111,
        .bCountryCode           = 0,
        .bNumDescriptors        = 1,
        .bClassDescriptorType   = USB_DT_REPORT,
        .wClassDescriptorLength = DS3_REPORT_DESC_LEN,
    };
    struct usb_endpoint_descriptor ep_in = {
        .bLength          = USB_DT_ENDPOINT_SIZE,
        .bDescriptorType  = USB_DT_ENDPOINT,
        .bEndpointAddress = USB_ENDPOINT_IN + g_iface->interface_index + 1,
        .bmAttributes     = USB_TRANSFER_TYPE_INTERRUPT,
        .wMaxPacketSize   = 64,
        .bInterval        = 8,  /* FS: 8 ms */
    };
    struct usb_endpoint_descriptor ep_out = ep_in;
    ep_out.bEndpointAddress = USB_ENDPOINT_OUT + g_iface->interface_index + 1;

    TRY("Append FS interface", append_cfg(UsbDeviceSpeed_Full, &intf, USB_DT_INTERFACE_SIZE));
    TRY("Append FS HID", append_cfg(UsbDeviceSpeed_Full, &hid, USB_DT_HID_SIZE));
    TRY("Append FS EP IN", append_cfg(UsbDeviceSpeed_Full, &ep_in, USB_DT_ENDPOINT_SIZE));
    TRY("Append FS EP OUT", append_cfg(UsbDeviceSpeed_Full, &ep_out, USB_DT_ENDPOINT_SIZE));

    if (g_opt.all_speeds) {
        struct usb_endpoint_descriptor hs_in = ep_in, hs_out = ep_out;
        hs_in.bInterval = hs_out.bInterval = 4; /* HS/SS: 2^(4-1) * 125 us = 1 ms */
        TRY("Append HS interface", append_cfg(UsbDeviceSpeed_High, &intf, USB_DT_INTERFACE_SIZE));
        TRY("Append HS HID", append_cfg(UsbDeviceSpeed_High, &hid, USB_DT_HID_SIZE));
        TRY("Append HS EP IN", append_cfg(UsbDeviceSpeed_High, &hs_in, USB_DT_ENDPOINT_SIZE));
        TRY("Append HS EP OUT", append_cfg(UsbDeviceSpeed_High, &hs_out, USB_DT_ENDPOINT_SIZE));

        struct usb_ss_endpoint_companion_descriptor comp = {
            .bLength           = USB_DT_SS_ENDPOINT_COMPANION_SIZE,
            .bDescriptorType   = USB_DT_SS_ENDPOINT_COMPANION,
            .bMaxBurst         = 0,
            .bmAttributes      = 0,
            .wBytesPerInterval = 64,
        };
        TRY("Append SS interface", append_cfg(UsbDeviceSpeed_Super, &intf, USB_DT_INTERFACE_SIZE));
        TRY("Append SS HID", append_cfg(UsbDeviceSpeed_Super, &hid, USB_DT_HID_SIZE));
        TRY("Append SS EP IN", append_cfg(UsbDeviceSpeed_Super, &hs_in, USB_DT_ENDPOINT_SIZE));
        TRY("Append SS companion IN", append_cfg(UsbDeviceSpeed_Super, &comp, USB_DT_SS_ENDPOINT_COMPANION_SIZE));
        TRY("Append SS EP OUT", append_cfg(UsbDeviceSpeed_Super, &hs_out, USB_DT_ENDPOINT_SIZE));
        TRY("Append SS companion OUT", append_cfg(UsbDeviceSpeed_Super, &comp, USB_DT_SS_ENDPOINT_COMPANION_SIZE));
    }

    TRY("RegisterEndpoint IN", usbDsInterface_RegisterEndpoint(g_iface, &g_ep_in, ep_in.bEndpointAddress));
    TRY("RegisterEndpoint OUT", usbDsInterface_RegisterEndpoint(g_iface, &g_ep_out, ep_out.bEndpointAddress));
    logmsg("endpoints: IN 0x%02X, OUT 0x%02X", ep_in.bEndpointAddress, ep_out.bEndpointAddress);
    TRY("EnableInterface", usbDsInterface_EnableInterface(g_iface));
    TRY("usbDsEnable", usbDsEnable());
    return 0;
}

/* =========================================================================
 * Control transfers
 * ========================================================================= */

/* Device->host on EP0 (data stage of an IN request, or a ZLP status stage). */
static Result ctrl_in(u32 len, u32 *xfer)
{
    u32 urb = 0, t = 0;
    UsbDsReportData rd;
    Result rc = usbDsInterface_CtrlInPostBufferAsync(g_iface, g_ctrl_in_buf, len, &urb);
    if (R_FAILED(rc)) return rc;
    rc = eventWait(&g_iface->CtrlInCompletionEvent, CTRL_TIMEOUT_NS);
    if (R_FAILED(rc)) { g_stats.ack_timeouts++; return rc; }
    eventClear(&g_iface->CtrlInCompletionEvent);
    rc = usbDsInterface_GetCtrlInReportData(g_iface, &rd);
    if (R_SUCCEEDED(rc)) rc = usbDsParseReportData(&rd, urb, NULL, &t);
    if (xfer) *xfer = t;
    return rc;
}

/* Host->device on EP0 (data stage of an OUT request, or a ZLP status stage). */
static Result ctrl_out(u32 len, u32 *xfer)
{
    u32 urb = 0, t = 0;
    UsbDsReportData rd;
    Result rc = usbDsInterface_CtrlOutPostBufferAsync(g_iface, g_ctrl_out_buf, len, &urb);
    if (R_FAILED(rc)) return rc;
    rc = eventWait(&g_iface->CtrlOutCompletionEvent, CTRL_TIMEOUT_NS);
    if (R_FAILED(rc)) { g_stats.ack_timeouts++; return rc; }
    eventClear(&g_iface->CtrlOutCompletionEvent);
    rc = usbDsInterface_GetCtrlOutReportData(g_iface, &rd);
    if (R_SUCCEEDED(rc)) rc = usbDsParseReportData(&rd, urb, NULL, &t);
    if (xfer) *xfer = t;
    return rc;
}

static void announce_streaming(bool was, bool now)
{
    if (!was && now)
        logmsg("*** PS3 ACCEPTED US: input streaming ON (F4 0x%02X) ***", g_stats.last_f4);
    else if (was && !now)
        logmsg("streaming OFF (F4 0x%02X)", g_stats.last_f4);
}

static void handle_setup(void)
{
    struct usb_control_setup raw;
    Result rc = usbDsInterface_GetSetupPacket(g_iface, &raw, sizeof(raw));
    if (R_FAILED(rc)) { logmsg("GetSetupPacket failed: %s", rcstr(rc)); return; }

    ds3_setup_t s = { raw.bmRequestType, raw.bRequest, raw.wValue, raw.wIndex, raw.wLength };
    u8 reply[DS3_CTRL_BUF_LEN];
    int reply_len = 0;
    const char *what = "?";
    char hex[3 * 12];

    g_stats.ctrl_count++;

    mutexLock(&g_lock);
    bool was_streaming = ds3_streaming(&g_ds3);
    ds3_ctrl_kind kind = ds3_ctrl_setup(&g_ds3, &s, reply, &reply_len, &what);
    mutexUnlock(&g_lock);

    char head[48];
    snprintf(head, sizeof(head), "%02X %02X %04X %04X %04X", s.bmRequestType, s.bRequest,
             s.wValue, s.wIndex, s.wLength);

    switch (kind) {
    case DS3_CTRL_STALL:
        rc = usbDsInterface_StallCtrl(g_iface);
        g_stats.unhandled++;
        histmsg("%s %-13s STALL", head, what);
        logmsg("UNHANDLED %s (%s) -> STALL %s", head, what, rcstr(rc));
        break;

    case DS3_CTRL_IN: {
        u32 t = 0;
        memcpy(g_ctrl_in_buf, reply, (size_t)reply_len);
        rc = ctrl_in((u32)reply_len, &t);
        Result rc2 = 0;
        if (R_SUCCEEDED(rc) && g_opt.explicit_status) rc2 = ctrl_out(0, NULL);
        histmsg("%s %-13s IN %d %s%s%s", head, what, reply_len, rcstr(rc),
                g_opt.explicit_status ? " st:" : "", g_opt.explicit_status ? rcstr(rc2) : "");
        hexstr(hex, sizeof(hex), reply, reply_len < 11 ? reply_len : 11);
        filemsg("reply (%d, sent %u): %s ...", reply_len, t, hex);
        if (R_FAILED(rc)) logmsg("ctrl IN failed for %s: %s", what, rcstr(rc));
        break;
    }

    case DS3_CTRL_OUT: {
        u32 t = 0;
        rc = ctrl_out(s.wLength, &t);
        if (R_FAILED(rc)) {
            histmsg("%s %-13s OUT data %s", head, what, rcstr(rc));
            logmsg("ctrl OUT data stage failed: %s", rcstr(rc));
            break;
        }
        if (t > s.wLength) t = s.wLength;
        mutexLock(&g_lock);
        int res = ds3_ctrl_out_data(&g_ds3, &s, g_ctrl_out_buf, (int)t);
        bool now_streaming = ds3_streaming(&g_ds3);
        g_stats.f4_count = g_ds3.f4_count;
        g_stats.last_f4 = g_ds3.last_f4_cmd;
        mutexUnlock(&g_lock);

        hexstr(hex, sizeof(hex), g_ctrl_out_buf, t < 8 ? (int)t : 8);
        Result rc2 = 0;
        const char *res_s = res == DS3_SET_OK ? "OK" : res == DS3_SET_BAD ? "BAD" : "UNH";
        if (res == DS3_SET_UNHANDLED) {
            rc2 = usbDsInterface_StallCtrl(g_iface);
            g_stats.unhandled++;
            logmsg("UNHANDLED SET_REPORT %s data %s -> STALL", head, hex);
        } else {
            if (res == DS3_SET_BAD) logmsg("SET_REPORT %s bad payload: %s (acked)", head, hex);
            if (g_opt.explicit_status) rc2 = ctrl_in(0, NULL);
        }
        histmsg("%s %-13s OUT %u %s [%s]%s%s", head, what, t, res_s, hex,
                rc2 ? " st:" : "", rc2 ? rcstr(rc2) : "");
        if (was_streaming != now_streaming) announce_streaming(was_streaming, now_streaming);
        break;
    }

    case DS3_CTRL_ACK:
        rc = ctrl_in(0, NULL);
        histmsg("%s %-13s ACK %s", head, what, rcstr(rc));
        break;
    }
    g_stats.streaming = ds3_streaming(&g_ds3);
}

/* =========================================================================
 * USB thread
 * ========================================================================= */
static void usb_thread(void *arg)
{
    (void)arg;
    Event *state_ev = usbDsGetStateChangeEvent();
    bool in_busy = false, out_busy = false;
    u32 in_urb = 0, out_urb = 0;
    u64 next_report = 0;
    u32 post_fail_logged = 0;
    UsbState st = UsbState_Detached;

    usbDsGetState(&st);
    g_stats.state = st;
    logmsg("USB state: %s", state_name(st));

    while (g_running) {
        bool configured = (st == UsbState_Configured);
        bool want_stream;
        mutexLock(&g_lock);
        want_stream = ds3_streaming(&g_ds3) || g_opt.force_stream;
        mutexUnlock(&g_lock);

        /* Keep one OUT transfer posted. */
        if (configured && !out_busy) {
            Result rc = usbDsEndpoint_PostBufferAsync(g_ep_out, g_out_buf, 64, &out_urb);
            if (R_SUCCEEDED(rc)) out_busy = true;
            else if (post_fail_logged++ < 5) logmsg("post OUT failed: %s", rcstr(rc));
        }

        /* Send an input report every 8 ms while streaming. */
        u64 now = now_ns();
        if (configured && want_stream && !in_busy && now >= next_report) {
            mutexLock(&g_lock);
            ds3_build_input(&g_ds3, g_in_buf);
            mutexUnlock(&g_lock);
            Result rc = usbDsEndpoint_PostBufferAsync(g_ep_in, g_in_buf, DS3_INPUT_WIRE_LEN, &in_urb);
            if (R_SUCCEEDED(rc)) {
                in_busy = true;
                next_report = now + REPORT_INTERVAL_NS;
            } else {
                g_stats.reports_failed++;
                if (post_fail_logged++ < 5) logmsg("post IN failed: %s", rcstr(rc));
                next_report = now + 100000000ULL;
            }
        }

        u64 timeout = USB_WAIT_IDLE_NS;
        if (configured && want_stream && !in_busy) {
            now = now_ns();
            timeout = next_report > now ? next_report - now : 0;
        }

        s32 idx = -1;
        Result rc = waitMulti(&idx, timeout,
                              waiterForEvent(&g_iface->SetupEvent),
                              waiterForEvent(state_ev),
                              waiterForEvent(&g_ep_in->CompletionEvent),
                              waiterForEvent(&g_ep_out->CompletionEvent));
        if (R_FAILED(rc)) continue; /* timeout */

        switch (idx) {
        case 0: /* control request */
            eventClear(&g_iface->SetupEvent);
            handle_setup();
            break;

        case 1: { /* USB state change */
            eventClear(state_ev);
            UsbState ns = st;
            usbDsGetState(&ns);
            if (ns != st) {
                logmsg("USB state: %s -> %s", state_name(st), state_name(ns));
                if (st == UsbState_Configured || ns == UsbState_Configured) {
                    /* Drop in-flight transfers across (re)configuration. */
                    if (in_busy)  usbDsEndpoint_Cancel(g_ep_in);
                    if (out_busy) usbDsEndpoint_Cancel(g_ep_out);
                    in_busy = out_busy = false;
                    post_fail_logged = 0;
                }
                if (ns == UsbState_Detached || ns == UsbState_Default) {
                    /* New session: a real pad would power-cycle. */
                    mutexLock(&g_lock);
                    bool was = ds3_streaming(&g_ds3);
                    uint32_t btn = g_ds3.buttons;
                    u8 sticks[4] = { g_ds3.input[5], g_ds3.input[6], g_ds3.input[7], g_ds3.input[8] };
                    ds3_init(&g_ds3);
                    ds3_set_buttons(&g_ds3, btn);
                    ds3_set_sticks(&g_ds3, sticks[0], sticks[1], sticks[2], sticks[3]);
                    mutexUnlock(&g_lock);
                    if (was) logmsg("streaming reset (bus reset/detach)");
                    g_stats.streaming = false;
                }
                if (ns == UsbState_Configured && hosversionAtLeast(8, 0, 0)) {
                    UsbDeviceSpeed sp = UsbDeviceSpeed_None;
                    if (R_SUCCEEDED(usbDsGetSpeed(&sp))) g_stats.speed = sp;
                    logmsg("configured at %s speed", speed_name(g_stats.speed));
                }
                st = ns;
                g_stats.state = st;
                g_stats.configured = (st == UsbState_Configured);
            }
            break;
        }

        case 2: { /* IN report completed */
            eventClear(&g_ep_in->CompletionEvent);
            if (!in_busy) break; /* stale (cancelled) */
            in_busy = false;
            UsbDsReportData rd;
            u32 t = 0;
            Result r = usbDsEndpoint_GetReportData(g_ep_in, &rd);
            if (R_SUCCEEDED(r)) r = usbDsParseReportData(&rd, in_urb, NULL, &t);
            if (R_SUCCEEDED(r)) {
                if (g_stats.reports_sent++ == 0) logmsg("first input report delivered (%u bytes)", t);
            } else {
                g_stats.reports_failed++;
                if (g_stats.reports_failed <= 5) logmsg("IN report failed: %s", rcstr(r));
            }
            break;
        }

        case 3: { /* OUT report received */
            eventClear(&g_ep_out->CompletionEvent);
            if (!out_busy) break;
            out_busy = false;
            UsbDsReportData rd;
            u32 t = 0;
            Result r = usbDsEndpoint_GetReportData(g_ep_out, &rd);
            if (R_SUCCEEDED(r)) r = usbDsParseReportData(&rd, out_urb, NULL, &t);
            if (R_FAILED(r)) { logmsg("OUT transfer failed: %s", rcstr(r)); break; }
            if (t > 64) t = 64;
            u32 n = ++g_stats.out_reports;
            if (t > 0 && g_out_buf[0] == 0x01) {
                mutexLock(&g_lock);
                ds3_set_report(&g_ds3, DS3_RT_OUTPUT, 0x01, g_out_buf, (int)t);
                mutexUnlock(&g_lock);
            }
            if (n <= 3 || n % 500 == 0) {
                char hex[3 * 12];
                hexstr(hex, sizeof(hex), g_out_buf, t < 11 ? (int)t : 11);
                logmsg("OUT report #%u (%u B): %s", n, t, hex);
            }
            break;
        }
        }
    }

    if (in_busy)  usbDsEndpoint_Cancel(g_ep_in);
    if (out_busy) usbDsEndpoint_Cancel(g_ep_out);
}

/* =========================================================================
 * Input (main thread)
 * ========================================================================= */
typedef struct {
    u64 npad;
    bool ps;
    u32 mask;
} InputView;

static InputView update_input(PadState *pad)
{
    InputView v = {0};
    u64 b = padGetButtons(pad);
    v.npad = b;

    /* App shortcuts are not forwarded to the PS3 while fully held. */
    if ((b & SCREEN_COMBO) == SCREEN_COMBO) b &= ~SCREEN_COMBO;
    if ((b & EXIT_COMBO) == EXIT_COMBO) b &= ~EXIT_COMBO;

    u32 mask = 0;
    for (size_t i = 0; i < sizeof(BUTTON_MAP) / sizeof(BUTTON_MAP[0]); i++)
        if (b & BUTTON_MAP[i].npad) mask |= DS3_MASK(BUTTON_MAP[i].ds3_bit);

    v.ps = (b & PS_COMBO) == PS_COMBO;
    if (v.ps) {
        mask &= ~(DS3_MASK(DS3_BTN_L3) | DS3_MASK(DS3_BTN_R3));
        mask |= DS3_MASK(DS3_BTN_PS);
    }
    v.mask = mask;

    HidAnalogStickState l = padGetStickPos(pad, 0), r = padGetStickPos(pad, 1);
    mutexLock(&g_lock);
    ds3_set_buttons(&g_ds3, mask);
    ds3_set_sticks(&g_ds3, ds3_axis(l.x, false), ds3_axis(l.y, true),
                   ds3_axis(r.x, false), ds3_axis(r.y, true));
    mutexUnlock(&g_lock);
    return v;
}

/* =========================================================================
 * Screen off (backlight only: the console stays awake, USB keeps working)
 * ========================================================================= */
typedef enum { SCREEN_ON = 0, SCREEN_OFF_LBL, SCREEN_OFF_APPLET } ScreenState;
static ScreenState g_screen = SCREEN_ON;
static bool g_lbl_ok;

static void screen_set_off(bool off)
{
    Result rc;
    if (off && g_screen == SCREEN_ON) {
        /* Preferred: the lbl (backlight) service. */
        if (!g_lbl_ok) {
            rc = lblInitialize();
            g_lbl_ok = R_SUCCEEDED(rc);
            if (!g_lbl_ok) logmsg("lblInitialize: %s", rcstr(rc));
        }
        if (g_lbl_ok) {
            rc = lblSwitchBacklightOff(0);
            logmsg("screen off (lbl): %s", rcstr(rc));
            if (R_SUCCEEDED(rc)) { g_screen = SCREEN_OFF_LBL; return; }
        }
        /* Fallback: the applet API (the system undoes it when the app ends). */
        rc = appletSetLcdBacklightOffEnabled(true);
        logmsg("screen off (applet): %s", rcstr(rc));
        if (R_SUCCEEDED(rc)) g_screen = SCREEN_OFF_APPLET;
    } else if (!off && g_screen != SCREEN_ON) {
        if (g_screen == SCREEN_OFF_LBL) rc = lblSwitchBacklightOn(0);
        else rc = appletSetLcdBacklightOffEnabled(false);
        logmsg("screen on: %s", rcstr(rc));
        g_screen = SCREEN_ON;
    }
}

/* =========================================================================
 * UI
 * ========================================================================= */
#define EOL "\x1b[K\n"

static void render(const InputView *v, Result setup_rc)
{
    static bool last_ps;
    printf("\x1b[1;1H");
    printf("\x1b[1mds3switch\x1b[0m - DualShock 3   exit: ZL+ZR+Plus   screen off/on: ZL+ZR+Minus" EOL);
    printf("Speeds: %s | status stage: %s | force stream: %s" EOL,
           g_opt.all_speeds ? "Full+High+Super" : "Full only",
           g_opt.explicit_status ? "explicit" : "auto",
           g_opt.force_stream ? "yes" : "no");
    if (R_FAILED(setup_rc))
        printf("\x1b[31mUSB SETUP FAILED: %s (see log below)\x1b[0m" EOL, rcstr(setup_rc));
    else
        printf("USB state : %s%-10s\x1b[0m  speed: %s" EOL,
               g_stats.configured ? "\x1b[32m" : "\x1b[33m",
               state_name(g_stats.state), speed_name(g_stats.speed));
    printf("Streaming : %s\x1b[0m   F4 cmds: %u (last 0x%02X)   reports sent: %u  failed: %u" EOL,
           g_stats.streaming ? "\x1b[32mON " : "\x1b[33mOFF",
           g_stats.f4_count, g_stats.last_f4, g_stats.reports_sent, g_stats.reports_failed);
    printf("Unhandled : %s%u\x1b[0m   ctrl reqs: %u   status timeouts: %u   OUT reports: %u" EOL,
           g_stats.unhandled ? "\x1b[31m" : "", g_stats.unhandled, g_stats.ctrl_count,
           g_stats.ack_timeouts, g_stats.out_reports);
    printf("PS button : %s\x1b[0m  (click both sticks together)" EOL,
           v->ps ? "\x1b[42;30m PRESSED \x1b[0m" : "released ");
    printf("DS3 bits  : %05X" EOL, v->mask);

    if (v->ps != last_ps) {
        logmsg("PS %s", v->ps ? "pressed" : "released");
        last_ps = v->ps;
    }

    printf(EOL "\x1b[36m-- last control requests: bmRT bReq wValue wIndex wLen -> answer --\x1b[0m" EOL);
    mutexLock(&g_log_lock);
    for (int i = 0; i < HIST_LINES; i++)
        printf("%.79s" EOL, g_hist_ring[(g_hist_head + i) % HIST_LINES]);
    printf(EOL "\x1b[36m-- log (" LOG_PATH ") --\x1b[0m" EOL);
    for (int i = 0; i < LOG_LINES; i++)
        printf("%.79s" EOL, g_log_ring[(g_log_head + i) % LOG_LINES]);
    mutexUnlock(&g_log_lock);
}

/* Start screen. Returns false if the user quit. */
static bool start_menu(PadState *pad)
{
    while (appletMainLoop()) {
        padUpdate(pad);
        u64 down = padGetButtonsDown(pad);
        if (down & HidNpadButton_Plus) return false;
        if (down & HidNpadButton_A) return true;
        if (down & HidNpadButton_X) g_opt.all_speeds = !g_opt.all_speeds;
        if (down & HidNpadButton_Y) g_opt.explicit_status = !g_opt.explicit_status;
        if (down & HidNpadButton_R) g_opt.force_stream = !g_opt.force_stream;

        printf("\x1b[1;1H");
        printf("\x1b[1mds3switch\x1b[0m - DualShock 3 emulator for PS3 (USB)" EOL EOL);
        printf("Plug the Switch into the PS3 AFTER pressing A." EOL);
        printf("Mapping: both stick clicks = PS, B = Cross, A = Circle," EOL);
        printf("Y = Square, X = Triangle, Minus = Select, Plus = Start." EOL);
        printf("Shortcuts: ZL+ZR+Minus = screen off/on, ZL+ZR+Plus = exit." EOL EOL);
        printf("  [X] Speeds            : %-16s (default: Full+High+Super)" EOL,
               g_opt.all_speeds ? "Full+High+Super" : "Full only");
        printf("  [Y] Status stage      : %-16s (default: explicit)" EOL,
               g_opt.explicit_status ? "explicit" : "auto");
        printf("  [R] Stream before F4  : %-16s" EOL, g_opt.force_stream ? "yes" : "no");
        printf(EOL "  [A] Start      [+] Quit" EOL EOL);
        printf("The defaults are the settings confirmed working with a PS3." EOL);
        consoleUpdate(NULL);
    }
    return false;
}

/* =========================================================================
 * main
 * ========================================================================= */
int main(int argc, char **argv)
{
    (void)argc; (void)argv;
    g_t0 = armGetSystemTick();
    mutexInit(&g_lock);
    mutexInit(&g_log_lock);
    ds3_init(&g_ds3);

    consoleInit(NULL);
    padConfigureInput(1, HidNpadStyleSet_NpadStandard);
    PadState pad;
    padInitializeDefault(&pad);

    mkdir("sdmc:/switch", 0777);
    mkdir(APP_DIR, 0777);
    g_logfile = fopen(LOG_PATH, "a");

    if (!start_menu(&pad)) {
        if (g_logfile) fclose(g_logfile);
        consoleExit(NULL);
        return 0;
    }
    printf("\x1b[2J");

    {
        time_t t = time(NULL);
        struct tm *tm = localtime(&t);
        char ts[32] = "?";
        if (tm) strftime(ts, sizeof(ts), "%Y-%m-%d %H:%M:%S", tm);
        logmsg("==== ds3switch session %s ====", ts);
        logmsg("options: speeds=%s status=%s force_stream=%d",
               g_opt.all_speeds ? "all" : "full", g_opt.explicit_status ? "explicit" : "auto",
               g_opt.force_stream);
    }

    /* Keep the screen (and so USB) awake, keep running when HOME is pressed. */
    appletSetMediaPlaybackState(true);
    if (appletGetAppletType() == AppletType_Application) {
        appletSetAutoSleepDisabled(true);
        appletSetFocusHandlingMode(AppletFocusHandlingMode_NoSuspend);
    }

    Result setup_rc = usb_setup();
    g_stats.usb_ok = R_SUCCEEDED(setup_rc);
    if (R_FAILED(setup_rc)) logmsg("USB setup failed: %s", rcstr(setup_rc));
    else logmsg("USB ready: plug into the PS3 now");

    Thread thr;
    bool thr_started = false;
    if (g_stats.usb_ok) {
        Result trc = threadCreate(&thr, usb_thread, NULL, NULL, 0x8000, 0x2B, -2);
        if (R_SUCCEEDED(trc)) trc = threadStart(&thr);
        if (R_SUCCEEDED(trc)) thr_started = true;
        else logmsg("threadCreate/Start failed: %s", rcstr(trc));
    }

    bool screen_combo_was_held = false;
    while (appletMainLoop()) {
        padUpdate(&pad);
        u64 held = padGetButtons(&pad);
        if ((held & EXIT_COMBO) == EXIT_COMBO) break;
        if (!g_stats.usb_ok && (padGetButtonsDown(&pad) & HidNpadButton_Plus)) break;

        /* Toggle the screen when the combo becomes fully held. */
        bool screen_combo = (held & SCREEN_COMBO) == SCREEN_COMBO;
        if (screen_combo && !screen_combo_was_held) screen_set_off(g_screen == SCREEN_ON);
        screen_combo_was_held = screen_combo;

        InputView v = update_input(&pad);
        render(&v, setup_rc);
        log_flush_file();
        consoleUpdate(NULL);
    }

    logmsg("exiting");
    screen_set_off(false);
    if (g_lbl_ok) lblExit();
    g_running = false;
    if (thr_started) {
        threadWaitForExit(&thr);
        threadClose(&thr);
    }
    usbDsExit();   /* also closes the interface and endpoints */
    free(g_ctrl_in_buf); free(g_ctrl_out_buf); free(g_in_buf); free(g_out_buf);

    appletSetMediaPlaybackState(false);

    log_flush_file();
    if (g_logfile) fclose(g_logfile);
    consoleExit(NULL);
    return 0;
}
