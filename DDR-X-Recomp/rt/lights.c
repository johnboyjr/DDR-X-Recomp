/* DDR X recomp - pad lights on an Ultimarc light board (I-PAC Ultimate I/O, PacLED64, NanoLED,
 * PacDrive, U-HID).  When an arrow is stepped on, the light mapped to it comes on; it goes
 * off when the arrow is released.  Which board pin belongs to which arrow is set in the Tab
 * menu ("Lights") and saved in ddrx_settings.ini.
 *
 * How the boards are driven (taken from Ultimarc's published PacDrive SDK source, dll/PacDrive.cpp
 * and PacDrive.h; nothing here was measured on a real board yet):
 *   - all boards are USB HID devices with vendor id 0xD209
 *   - I-PAC Ultimate I/O (product 0x0410-0x0413), 96 pins: output report id 3, bytes
 *     { pin-1, brightness 0-255, 0, 0 } on the HID collection with usage page 1, usage 0.
 *     Newer firmware also has a collection with usage page 6 and a 97-byte report: report id 4
 *     followed by all 96 brightness values.  That one is only used when the first is missing.
 *   - PacLED64 (0x1401-0x1408), 64 pins and NanoLED (0x1481-0x1484), 60 pins: the same 4 bytes
 *     with report id 0
 *   - PacDrive (0x1500) and U-HID (0x1501-0x1508), 16 pins, on/off only: report id 0, bytes
 *     { 0, 0xDD, high byte, low byte } of a 16-bit word, pin 1 = bit 0
 * The SDK counts pins from 0; the menu counts from 1 like the labels on the boards (assumed
 * to line up: menu pin N = SDK port N-1 - the menu's test light shows it straight away).
 *
 * The board is written to from its own thread, so a slow USB transfer can never hold up a
 * game frame.  On the I-PAC Ultimate I/O, PacLED64 and NanoLED only mapped pins are ever
 * written; other pins are left as they are. The PacDrive / U-HID can only be set all 16
 * outputs at once (there is no way to read them back), so there every output not mapped to
 * an arrow is switched off by the first write. Off is the safe choice: a PacDrive can also
 * drive solenoids, which shouldn't be switched on unasked. (Ultimarc: a PacDrive set to a
 * normal ID has its outputs on at power-up; ID "#1 Special" starts with them off.) */
#include <string.h>
#include <stdio.h>

#define NLIGHT 8                                         /* P1 left, down, up, right, then P2 the same */
int rt_light_pin[NLIGHT];                                /* board pin 1-96 for each light, 0 = not connected */
int rt_lights_on = 1;                                    /* the Tab menu's Lights On/Off */
int rt_light_test = -1;                                  /* menu: this light (0-7) is held on so its pin can be found; -1 = normal */
static volatile unsigned lt_buttons[2];                  /* PS2 pad bits per player, from plat_buttons */
/* PS2 pad bits: left 0x80, down 0x40, up 0x10, right 0x20 */
static const unsigned lt_mask[4] = { 0x80, 0x40, 0x10, 0x20 };
/* called by the platform layer with each player's held buttons; the light thread reads them */
void rt_lights_buttons(int port, unsigned buttons) { lt_buttons[port & 1] = buttons; }

#ifdef _WIN32
#include <windows.h>
#include <setupapi.h>
#include <hidsdi.h>
#pragma comment(lib, "setupapi.lib")
#pragma comment(lib, "hid.lib")

enum { BT_NONE, BT_ULTIMATE, BT_ULTIMATE_NEW, BT_PAC64, BT_NANO, BT_PACDRIVE };
static HANDLE lt_dev = INVALID_HANDLE_VALUE; static int lt_type, lt_outlen, lt_pins;
/* autoplay's steps light the arrows too (rt.c, rt_br_ap_press): each light it presses stays on
 * until this GetTickCount() time */
static volatile DWORD lt_flash_until[NLIGHT];
void rt_lights_flash(unsigned lights, int ms) {          /* bit l = light l (0-3 player 1 left/down/up/right, 4-7 player 2) */
    DWORD until = GetTickCount() + (DWORD)ms;
    for (int l = 0; l < NLIGHT; l++) if (lights >> l & 1) lt_flash_until[l] = until ? until : 1;
}
static char lt_name[96] = "looking for a light board...";
static volatile int lt_rescan;                           /* menu: look for the board again now */
static int lt_sent[97];                                  /* brightness last written per pin, -1 = unknown */
static unsigned char lt_driven[97];                      /* pins this run has written to (switched off again when unmapped / at exit) */
const char *rt_lights_board(void) { return lt_name; }
/* menu: look for the board again now */
void rt_lights_rescan(void) { lt_rescan = 1; }

/* which kind of light output a HID collection is (BT_NONE if it isn't one), from the board's product id and the collection's usage and report length; also gives the number of pins */
static int board_type(unsigned pid, unsigned page, unsigned usage, unsigned outlen, int *pins) {
    int old_style = page == 1 && usage == 0 && outlen != 0;          /* the SDK's IS_OLDDRIVER */
    if (pid >= 0x0410 && pid <= 0x0413) { *pins = 96;
        if (old_style) return BT_ULTIMATE;
        if (page == 6 && usage == 0 && outlen == 97) return BT_ULTIMATE_NEW;   /* the SDK's IS_NEWDRIVER */
        return BT_NONE; }
    if (pid >= 0x1401 && pid <= 0x1408) { *pins = 64; return outlen ? BT_PAC64 : BT_NONE; }
    if (pid >= 0x1481 && pid <= 0x1484) { *pins = 60; return old_style ? BT_NANO : BT_NONE; }
    if (pid == 0x1500) { *pins = 16; return outlen ? BT_PACDRIVE : BT_NONE; }
    if (pid >= 0x1501 && pid <= 0x1508) { *pins = 16; return old_style ? BT_PACDRIVE : BT_NONE; }
    return BT_NONE;
}
/* the board's name for the menu and the log */
static const char *type_name(int t) {
    return t == BT_ULTIMATE || t == BT_ULTIMATE_NEW ? "I-PAC Ultimate I/O" : t == BT_PAC64 ? "PacLED64" : t == BT_NANO ? "NanoLED" : t == BT_PACDRIVE ? "PacDrive / U-HID" : "?";
}
/* look through every HID device for an Ultimarc light board; the first one found is used
 * (for the Ultimate I/O the single-pin collection is preferred over the 97-byte one) */
static void lt_open(void) {
    GUID g; HidD_GetHidGuid(&g);
    HDEVINFO di = SetupDiGetClassDevsA(&g, 0, 0, DIGCF_PRESENT | DIGCF_DEVICEINTERFACE);
    if (di == INVALID_HANDLE_VALUE) { snprintf(lt_name, sizeof lt_name, "can't list USB devices"); return; }
    HANDLE best = INVALID_HANDLE_VALUE; int best_type = BT_NONE, best_len = 0, best_pins = 0, seen_ultimarc = 0; unsigned best_pid = 0;
    SP_DEVICE_INTERFACE_DATA ifd;
    for (DWORD i = 0; ; i++) {
        memset(&ifd, 0, sizeof ifd); ifd.cbSize = sizeof ifd;
        if (!SetupDiEnumDeviceInterfaces(di, 0, &g, i, &ifd)) break;
        union { SP_DEVICE_INTERFACE_DETAIL_DATA_A d; char room[1024]; } det; DWORD need = 0;
        memset(&det, 0, sizeof det); det.d.cbSize = sizeof(SP_DEVICE_INTERFACE_DETAIL_DATA_A);
        if (!SetupDiGetDeviceInterfaceDetailA(di, &ifd, &det.d, sizeof det, &need, 0)) continue;
        HANDLE h = CreateFileA(det.d.DevicePath, GENERIC_READ | GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE, 0, OPEN_EXISTING, 0, 0);
        if (h == INVALID_HANDLE_VALUE) continue;                     /* keyboards and mice can't be opened; they aren't what we want */
        HIDD_ATTRIBUTES at; memset(&at, 0, sizeof at); at.Size = sizeof at;
        PHIDP_PREPARSED_DATA pp = 0; HIDP_CAPS caps; int type = BT_NONE, pins = 0;
        if (HidD_GetAttributes(h, &at) && at.VendorID == 0xD209) {
            seen_ultimarc = 1;
            if (HidD_GetPreparsedData(h, &pp)) {
                memset(&caps, 0, sizeof caps);
                if (HidP_GetCaps(pp, &caps) == HIDP_STATUS_SUCCESS) {
                    type = board_type(at.ProductID, caps.UsagePage, caps.Usage, caps.OutputReportByteLength, &pins);
                    fprintf(stderr, "[lights] Ultimarc device %04X: usage page %u usage %u, output report %u bytes%s\n", (unsigned)at.ProductID,
                            (unsigned)caps.UsagePage, (unsigned)caps.Usage, (unsigned)caps.OutputReportByteLength, type ? " - a light output" : "");
                }
                HidD_FreePreparsedData(pp);
            }
        }
        /* keep the first board; on that same board swap the 97-byte collection for the single-pin one if both exist */
        int take = type != BT_NONE && (best_type == BT_NONE || (best_type == BT_ULTIMATE_NEW && type == BT_ULTIMATE && at.ProductID == best_pid));
        if (take) { if (best != INVALID_HANDLE_VALUE) CloseHandle(best);
            best = h; best_type = type; best_len = caps.OutputReportByteLength; best_pins = pins; best_pid = at.ProductID; }
        else CloseHandle(h);
    }
    SetupDiDestroyDeviceInfoList(di);
    if (best == INVALID_HANDLE_VALUE) {
        snprintf(lt_name, sizeof lt_name, seen_ultimarc ? "Ultimarc board found, but no light output on it" : "no Ultimarc light board found");
        return;
    }
    lt_dev = best; lt_type = best_type; lt_outlen = best_len; lt_pins = best_pins;
    for (int p = 0; p < 97; p++) lt_sent[p] = -1;
    snprintf(lt_name, sizeof lt_name, "%s (%d pins)", type_name(lt_type), lt_pins);
    fprintf(stderr, "[lights] using %s, product %04X\n", lt_name, best_pid);
}
/* one output report: id, then the bytes; padded to the length the board asks for */
static int lt_write(int id, const unsigned char *bytes, int n) {
    unsigned char buf[128]; DWORD done = 0; int len = lt_outlen;
    if (len < n + 1) len = n + 1;
    if (len > (int)sizeof buf) len = sizeof buf;
    memset(buf, 0, sizeof buf); buf[0] = (unsigned char)id; memcpy(buf + 1, bytes, n);
    if (WriteFile(lt_dev, buf, (DWORD)len, &done, 0)) return 1;
    if (HidD_SetOutputReport(lt_dev, buf, (ULONG)len)) return 1;       /* some boards only take it as a control request */
    fprintf(stderr, "[lights] write failed (error %lu) - board unplugged? Looking again in 2 s.\n", (unsigned long)GetLastError());
    CloseHandle(lt_dev); lt_dev = INVALID_HANDLE_VALUE; snprintf(lt_name, sizeof lt_name, "light board lost - looking again");
    return 0;
}
/* bring the board in line with want[1..96] (0 or 255); mapped[] marks pins we own */
static void lt_sync(const int *want, const unsigned char *mapped) {
    int changed = 0;
    for (int p = 1; p <= lt_pins; p++) if ((mapped[p] || lt_driven[p]) && lt_sent[p] != want[p]) changed = 1;
    if (!changed) return;
    if (lt_type == BT_PACDRIVE) {                                      /* all 16 at once, on/off */
        unsigned w = 0; unsigned char b[4];
        for (int p = 1; p <= 16; p++) if (want[p]) w |= 1u << (p - 1);
        b[0] = 0; b[1] = 0xDD; b[2] = (unsigned char)(w >> 8); b[3] = (unsigned char)w;
        if (!lt_write(0, b, 4)) return;
        for (int p = 1; p <= 16; p++) { lt_sent[p] = want[p]; if (mapped[p]) lt_driven[p] = 1; }
    } else if (lt_type == BT_ULTIMATE_NEW) {                           /* all 96 at once */
        unsigned char b[96];
        for (int p = 1; p <= 96; p++) b[p - 1] = (unsigned char)want[p];
        if (!lt_write(4, b, 96)) return;
        for (int p = 1; p <= 96; p++) { lt_sent[p] = want[p]; if (mapped[p]) lt_driven[p] = 1; }
    } else {                                                           /* one pin per report */
        int id = lt_type == BT_ULTIMATE ? 3 : 0, pmask = lt_type == BT_PAC64 ? 0x3F : 0x7F;
        for (int p = 1; p <= lt_pins; p++) {
            if (!(mapped[p] || lt_driven[p]) || lt_sent[p] == want[p]) continue;
            unsigned char b[4] = { (unsigned char)((p - 1) & pmask), (unsigned char)want[p], 0, 0 };
            if (!lt_write(id, b, 4)) return;
            lt_sent[p] = want[p]; lt_driven[p] = 1;
        }
    }
}
static volatile int lt_quit; static HANDLE lt_thread;
/* the light thread: finds the board, then every 2 ms works out which mapped pins should be lit (held arrows, or the menu's test light) and sends what changed. On exit it switches our pins off. */
static DWORD WINAPI lt_main(LPVOID a) {
    DWORD last_scan = 0; (void)a;
    while (!lt_quit) {
        int any = 0; for (int l = 0; l < NLIGHT; l++) if (rt_light_pin[l] > 0) any = 1;
        if (lt_dev == INVALID_HANDLE_VALUE) {
            DWORD now = GetTickCount();
            /* nothing mapped and the menu isn't asking: look only once, so a PC without a board is left alone */
            if (lt_rescan || !last_scan || (any && now - last_scan > 2000)) { lt_rescan = 0; last_scan = now ? now : 1; lt_open(); }
            if (lt_dev == INVALID_HANDLE_VALUE) { Sleep(50); continue; }
        }
        lt_rescan = 0;
        int want[97]; unsigned char mapped[97]; memset(want, 0, sizeof want); memset(mapped, 0, sizeof mapped);
        int test = rt_light_test;
        for (int l = 0; l < NLIGHT; l++) {
            int pin = rt_light_pin[l]; if (pin < 1 || pin > lt_pins) continue;
            mapped[pin] = 1;
            DWORD fu = lt_flash_until[l];
            int flash = fu && (int)(fu - GetTickCount()) > 0;  /* autoplay pressed it */
            int on = test >= 0 ? l == test : (rt_lights_on && ((lt_buttons[l / 4] & lt_mask[l % 4]) || flash));
            if (on) want[pin] = 255;
        }
        lt_sync(want, mapped);
        Sleep(2);
    }
    if (lt_dev != INVALID_HANDLE_VALUE) {                              /* leaving: our lights off */
        int want[97]; unsigned char mapped[97]; memset(want, 0, sizeof want); memset(mapped, 0, sizeof mapped);
        lt_sync(want, mapped);
        if (lt_dev != INVALID_HANDLE_VALUE) CloseHandle(lt_dev);
        lt_dev = INVALID_HANDLE_VALUE;
    }
    return 0;
}
/* start the light thread (once, from plat_init) */
void rt_lights_init(void) { if (!lt_thread) lt_thread = CreateThread(0, 0, lt_main, 0, 0, 0); }
/* stop the light thread, waiting up to half a second for it to switch our lights off */
void rt_lights_shutdown(void) {
    if (!lt_thread) return;
    lt_quit = 1; WaitForSingleObject(lt_thread, 500); CloseHandle(lt_thread); lt_thread = 0;
}
/* highest pin number the menu offers: the found board's, or 96 while none is found */
int rt_lights_pins(void) { return lt_dev != INVALID_HANDLE_VALUE ? lt_pins : 96; }
#else
/* other systems: no light boards yet */
void rt_lights_flash(unsigned lights, int ms) { (void)lights; (void)ms; }
/* stand-ins so the rest of the code links on Linux/Mac - there are no boards to talk to here */
const char *rt_lights_board(void) { return "not supported on this system"; }
/* (the same functions, doing nothing) */
void rt_lights_rescan(void) {}
void rt_lights_init(void) {}
void rt_lights_shutdown(void) {}
int rt_lights_pins(void) { return 96; }
#endif
