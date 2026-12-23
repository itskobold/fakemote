/* Host test for source/input_device.c: input slots, the USB/Bluetooth DS4
 * policy, the accelerometer axes, the IR dots and the log save combo. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "bt_ds4.h"
#include "button_map.h"
#include "egc.h"
#include "fake_wiimote.h"
#include "input_device.h"
#include "utils.h"

static int fails = 0;
#define CHECK(c, ...)                                                                              \
    do {                                                                                           \
        if (c)                                                                                     \
            printf("  ok   ");                                                                     \
        else {                                                                                     \
            printf("  FAIL ");                                                                     \
            fails++;                                                                               \
        }                                                                                          \
        printf(__VA_ARGS__);                                                                       \
        printf("\n");                                                                              \
    } while (0)

/* ---- stubs ---- */
static int log_saves, last_leds = -1, n_leds;
static u16 acc_x, acc_y, acc_z;
static struct ir_dot_t last_dots[IR_MAX_DOTS];

void dbglog(u8 code, u8 a, u16 b, u16 c) { (void)code; (void)a; (void)b; (void)c; }
int dbglog_save(bool keep) { (void)keep; log_saves++; return 800; }
int egc_input_device_suspend(egc_input_device_t *d) { d->suspended = true; return 0; }
int egc_input_device_resume(egc_input_device_t *d) { d->suspended = false; return 0; }
int egc_input_device_set_leds(egc_input_device_t *d, u32 leds) { (void)d; last_leds = leds; n_leds++; return 0; }
int egc_input_device_set_rumble(egc_input_device_t *d, u32 i) { (void)d; (void)i; return 0; }
void bt_ds4_disconnect_device(egc_input_device_t *d) { (void)d; }
int bt_ds4_resume(egc_input_device_t *d) { d->suspended = false; return 0; }
void bt_ds4_speaker_enable(egc_input_device_t *d, bool on) { (void)d; (void)on; }
void bt_ds4_speaker_data(egc_input_device_t *d, const s16 *s, int n, u32 rate) { (void)d; (void)s; (void)n; (void)rate; }
void fake_wiimote_set_extension(fake_wiimote_t *w, enum wiimote_ext_e ext) { w->new_extension = ext; }
static u64 title_now;
u64 current_title_id(void) { return title_now; }
void fake_wiimote_report_input(fake_wiimote_t *w, u16 b) { w->buttons = b; }
void fake_wiimote_report_accelerometer(fake_wiimote_t *w, u16 x, u16 y, u16 z)
{
    (void)w; acc_x = x; acc_y = y; acc_z = z;
}
void fake_wiimote_report_ir_dots(fake_wiimote_t *w, struct ir_dot_t d[static IR_MAX_DOTS])
{
    (void)w; memcpy(last_dots, d, sizeof(last_dots));
}
static u8 last_ext[32];
void fake_wiimote_report_input_ext(fake_wiimote_t *w, u16 b, const void *e, u8 s)
{
    memset(last_ext, 0, sizeof(last_ext));
    memcpy(last_ext, e, s < sizeof(last_ext) ? s : sizeof(last_ext));
    w->buttons = b;
}
void fake_wiimote_release_input_device(fake_wiimote_t *w) { w->input_device = NULL; }
static bool game_wants_ir = true, game_reporting = true;
static s32 kernel_version = 249 << 16 | 21011; /* WiiFlow's cIOS 249 */
s32 os_kernel_get_version(void) { return kernel_version; }
bool fake_wiimote_wants_ir(const fake_wiimote_t *w) { (void)w; return game_wants_ir; }
bool fake_wiimote_reporting(const fake_wiimote_t *w) { (void)w; return game_reporting; }

static void load_hint(u8 start, u8 hold, u8 ios, u64 title)
{
    static u8 d[16]; memcpy(d, (u8[8]){ 'F', 'M', 'H', 'T', 1, start, hold, ios }, 8);
    for (int i = 0; i < 8; i++)
        d[8 + i] = title >> (56 - 8 * i);
    input_devices_load_hint(d, sizeof(d));
}
static int disconnects;
int fake_wiimote_disconnect(fake_wiimote_t *w)
{
    disconnects++;
    w->active = false;
    if (w->input_device)
        input_device_release_wiimote(w->input_device);
    w->input_device = NULL;
    return 0;
}

/* ---- devices ---- */
#define BUTTONS (BIT(EGC_GAMEPAD_BUTTON_LEFT_STICK) | BIT(EGC_GAMEPAD_BUTTON_LEFT_SHOULDER) | \
                 BIT(EGC_GAMEPAD_BUTTON_RIGHT_STICK) | BIT(EGC_GAMEPAD_BUTTON_RIGHT_SHOULDER) | \
                 BIT(EGC_GAMEPAD_BUTTON_BACK) | BIT(EGC_GAMEPAD_BUTTON_START))
static const egc_device_description_t ds4_desc = {
    .vendor_id = 0x054c, .product_id = 0x05c4, .available_buttons = BUTTONS,
    .num_touch_points = 2, .num_accelerometers = 1,
};
static const egc_device_description_t ds4_ps_desc = {
    .vendor_id = 0x054c, .product_id = 0x05c4,
    .available_buttons = BUTTONS | BIT(EGC_GAMEPAD_BUTTON_GUIDE),
    .num_touch_points = 2, .num_accelerometers = 1,
};
static const egc_device_description_t ds3_desc = {
    .vendor_id = 0x054c, .product_id = 0x0268, .available_buttons = BUTTONS,
    .num_touch_points = 0, .num_accelerometers = 1,
};

static void init_dev(egc_input_device_t *d, const egc_device_description_t *desc,
                     egc_connection_e c)
{
    memset(d, 0, sizeof(*d));
    d->desc = desc;
    d->connection = c;
    d->state.gamepad.touch_points[0].x = -1;
    d->state.gamepad.touch_points[1].x = -1;
}

static fake_wiimote_t fakes[2];

/* What the fake Wiimote manager does */
static input_device_t *assign(int fake)
{
    input_device_t *in = input_device_get_unassigned();
    if (!in)
        return NULL;
    memset(&fakes[fake], 0, sizeof(fakes[fake]));
    fakes[fake].active = true;
    fakes[fake].bdaddr.b[5] = 0xD0 + fake;
    fakes[fake].input_device = in;
    input_device_assign_wiimote(in, &fakes[fake]);
    input_device_resume(in);
    return in;
}

static void ticks(int n)
{
    for (int i = 0; i < n; i++)
        input_devices_tick();
}

int main(void)
{
    egc_input_device_t usb, usb2, bt, bt2, extra, nodesc;
    input_device_t *in;

    input_devices_init();

    printf("input slots\n");
    init_dev(&usb, &ds4_desc, EGC_CONNECTION_USB);
    init_dev(&usb2, &ds3_desc, EGC_CONNECTION_USB);
    init_dev(&bt, &ds4_desc, EGC_CONNECTION_BT);
    init_dev(&bt2, &ds4_desc, EGC_CONNECTION_BT);
    init_dev(&extra, &ds4_desc, EGC_CONNECTION_BT);
    init_dev(&nodesc, NULL, EGC_CONNECTION_USB);
    CHECK(!input_device_add(&nodesc), "a device without a description is refused (no crash)");
    CHECK(input_device_add(&usb) && input_device_add(&usb2) && input_device_add(&bt) &&
              input_device_add(&bt2),
          "two USB and two Bluetooth devices fit");
    CHECK(!input_device_add(&extra), "a fifth is refused, and says so");
    input_device_handle_removed(&usb2, NULL);
    input_device_handle_removed(&bt, NULL);
    input_device_handle_removed(&bt2, NULL);

    printf("USB DS4, then the same controller over Bluetooth\n");
    in = assign(0);
    CHECK(last_leds == 0x1, "fake Wiimote 0 up: player 1's LED (0x%x)", last_leds);
    CHECK(in && fakes[0].input_device == in, "the USB DS4 gets a fake Wiimote");
    CHECK(fakes[0].new_extension == WIIMOTE_EXT_NUNCHUK, "with its Nunchuk");
    input_device_add(&bt);
    ticks(1);
    CHECK(disconnects == 1 && !fakes[0].active && usb.suspended,
          "a Bluetooth DS4 connects: the USB DS4 gives up its fake Wiimote");
    ticks(300);
    in = assign(0);
    CHECK(in && fakes[0].input_device == in && in != NULL, "the Bluetooth DS4 gets one");
    CHECK(!input_device_get_unassigned(), "the USB DS4 waits, even with a fake Wiimote free");
    ticks(300);
    CHECK(disconnects == 1, "and the Bluetooth DS4 keeps its fake Wiimote");
    input_device_handle_removed(&bt, NULL);
    CHECK(disconnects == 2, "the Bluetooth DS4 goes away: its fake Wiimote too");
    ticks(1);
    in = assign(1);
    CHECK(in && !usb.suspended, "the USB DS4 is used again");

    printf("other USB controllers aren't affected\n");
    input_device_add(&usb2);
    input_device_add(&bt);
    ticks(300);
    in = input_device_get_unassigned();
    CHECK(in && fakes[1].input_device != in, "a USB DS3 still gets a fake Wiimote alongside a Bluetooth DS4");
    CHECK(disconnects == 3 && !fakes[1].active, "(the USB DS4 gave its up again)");
    input_device_handle_removed(&bt, NULL);
    input_device_handle_removed(&usb2, NULL);
    ticks(300);

    printf("accelerometer axes\n");
    in = assign(1);
    CHECK(in != NULL, "the USB DS4 reassigned");
    /* Lying flat: EGC's USB DS4 driver gives +1 g on the DS4's Y (up out of its face) */
    usb.state.gamepad.accelerometer[0].x = 0;
    usb.state.gamepad.accelerometer[0].y = 4096;
    usb.state.gamepad.accelerometer[0].z = 0;
    input_device_report_input(in);
    CHECK(acc_x == ACCEL_ZERO_G && acc_y == ACCEL_ZERO_G && acc_z == ACCEL_ONE_G,
          "USB DS4 flat: +1 g on the Wiimote's Z (%u %u %u)", acc_x, acc_y, acc_z);
    /* Pitched 45 degrees: the pointer must not turn */
    usb.state.gamepad.touch_points[0].x = 0x4000;
    usb.state.gamepad.touch_points[0].y = 0x4000;
    usb.state.gamepad.accelerometer[0].y = 2896;
    usb.state.gamepad.accelerometer[0].z = -2896;
    struct ir_dot_t level[IR_MAX_DOTS];
    bm_map_ir_direct(0x4000, 0x4000, level);
    for (int i = 0; i < 30; i++)
        input_device_report_input(in);
    CHECK(last_dots[0].x == level[0].x && last_dots[0].y == level[0].y &&
              last_dots[1].x == level[1].x && last_dots[1].y == level[1].y,
          "USB DS4 pitched: pointer not rotated ((%u,%u) vs (%u,%u))", last_dots[0].x, last_dots[0].y,
          level[0].x, level[0].y);
    /* Rolled 90 degrees to the right: X toward the ground */
    usb.state.gamepad.accelerometer[0].x = -4096;
    usb.state.gamepad.accelerometer[0].y = 0;
    usb.state.gamepad.accelerometer[0].z = 0;
    for (int i = 0; i < 30; i++)
        input_device_report_input(in);
    CHECK(abs(last_dots[0].x - last_dots[1].x) <= 1 && abs(last_dots[0].y - last_dots[1].y) > 100,
          "USB DS4 rolled 90 degrees: the dots turn upright");

    printf("IR dots off the screen\n");
    usb.state.gamepad.touch_points[0].x = -1;
    usb.state.gamepad.accelerometer[0].x = 0;
    usb.state.gamepad.accelerometer[0].y = 4096;
    input_device_report_input(in);
    CHECK(last_dots[0].x == 1023 && last_dots[0].y == 1023 && last_dots[1].x == 1023 &&
              last_dots[1].y == 1023,
          "no touch: dots all ones, as a real Wiimote reports them");

    printf("pointer: the touchpad only (but in the Classic layout)\n");
    {
        u32 rr = BIT(EGC_GAMEPAD_BUTTON_RIGHT_STICK) | BIT(EGC_GAMEPAD_BUTTON_RIGHT_SHOULDER);
        usb.state.gamepad.buttons = rr;
        input_device_report_input(in);
        usb.state.gamepad.buttons = 0;
        input_device_report_input(in);
        usb.state.gamepad.touch_points[0].x = EGC_GAMEPAD_TOUCH_RES / 4;
        usb.state.gamepad.touch_points[0].y = EGC_GAMEPAD_TOUCH_RES / 2;
        usb.state.gamepad.axes[EGC_GAMEPAD_AXIS_RIGHTX] = 32767;
        input_device_report_input(in);
        CHECK(last_dots[0].x < 1023 && last_dots[0].y < 1023,
              "after R3 + R1, a touch still points (%d,%d)", last_dots[0].x, last_dots[0].y);
        usb.state.gamepad.buttons = rr;
        input_device_report_input(in);
        CHECK(fakes[1].buttons != 0 || memcmp(last_ext, (u8[32]){0}, 32) != 0,
              "and R3 + R1 reach the game as buttons");
        usb.state.gamepad.buttons = 0;
        usb.state.gamepad.axes[EGC_GAMEPAD_AXIS_RIGHTX] = 0;
        usb.state.gamepad.touch_points[0].x = -1;
        input_device_report_input(in);
    }

    printf("touchpad: no margins\n");
    {
        struct ir_dot_t d[IR_MAX_DOTS];
        int lo_x = 1023, hi_x = 0, lo_y = 1023, hi_y = 0;
        for (int corner = 0; corner < 4; corner++) {
            bm_map_ir_direct(corner & 1 ? EGC_GAMEPAD_TOUCH_RES : 0,
                             corner & 2 ? EGC_GAMEPAD_TOUCH_RES : 0, d);
            for (int i = 0; i < 2; i++) {
                lo_x = d[i].x < lo_x ? d[i].x : lo_x;
                hi_x = d[i].x > hi_x ? d[i].x : hi_x;
                lo_y = d[i].y < lo_y ? d[i].y : lo_y;
                hi_y = d[i].y > hi_y ? d[i].y : hi_y;
            }
        }
        CHECK(lo_x == 0 && hi_x == 1023, "the touchpad's sides: the dots reach the camera's (%d..%d)",
              lo_x, hi_x);
        CHECK((lo_y == 0 || hi_y == 767) && lo_y >= 0 && hi_y <= 767,
              "top and bottom: the camera's edge on the sensor bar's side (%d..%d)", lo_y, hi_y);
        bm_map_ir_direct(EGC_GAMEPAD_TOUCH_RES / 2, EGC_GAMEPAD_TOUCH_RES / 2, d);
        CHECK(abs((d[0].x + d[1].x) / 2 - 511) <= 1 && d[1].x - d[0].x == 2 * IR_HORIZONTAL_OFFSET,
              "the centre still the centre (%d,%d %d,%d)", d[0].x, d[0].y, d[1].x, d[1].y);
    }

    printf("log save combo\n");
    fakes[1].status.leds = 0x1;
    n_leds = 0;
    usb.state.gamepad.buttons = BIT(EGC_GAMEPAD_BUTTON_BACK) | BIT(EGC_GAMEPAD_BUTTON_START);
    ticks(1);
    CHECK(log_saves == 1 && last_leds == 0x4, "Share + Options on a USB DS4 saves it (green)");
    ticks(10);
    CHECK(log_saves == 1, "once per press");
    usb.state.gamepad.buttons = 0;
    ticks(200);
    CHECK(last_leds == 0x1, "then the player LEDs are back (0x%x)", last_leds);
    usb.state.gamepad.buttons = BIT(EGC_GAMEPAD_BUTTON_BACK) | BIT(EGC_GAMEPAD_BUTTON_START);
    ticks(1);
    CHECK(log_saves == 2, "and again on the next press");

    printf("HOME\n");
    usb.state.gamepad.buttons = 0;
    ticks(300);
    usb.state.gamepad.buttons = BIT(EGC_GAMEPAD_BUTTON_LEFT_STICK);
    input_device_report_input(in);
    CHECK(fakes[1].buttons & WIIMOTE_BUTTON_HOME, "L3 is HOME on a controller without one");
    usb.desc = &ds4_ps_desc;
    input_device_report_input(in);
    CHECK(!(fakes[1].buttons & WIIMOTE_BUTTON_HOME), "not on one with a PS button");
    usb.state.gamepad.buttons = BIT(EGC_GAMEPAD_BUTTON_GUIDE);
    input_device_report_input(in);
    CHECK(fakes[1].buttons & WIIMOTE_BUTTON_HOME, "which is HOME");
    usb.desc = &ds4_desc;
    {
        u8 combo_ext[32], idle_ext[32];
        u16 combo_core;
        usb.state.gamepad.buttons = BIT(EGC_GAMEPAD_BUTTON_LEFT_STICK) | BIT(EGC_GAMEPAD_BUTTON_LEFT_SHOULDER);
        CHECK(!input_device_report_input(in), "L3 + L1 switches the extension (no L2/R2 on this one)");
        usb.state.gamepad.buttons = 0;
        input_device_report_input(in);
        usb.state.gamepad.buttons = BIT(EGC_GAMEPAD_BUTTON_LEFT_STICK) | BIT(EGC_GAMEPAD_BUTTON_LEFT_SHOULDER);
        input_device_report_input(in); /* none, then Classic Controller */
        CHECK(fakes[1].new_extension == WIIMOTE_EXT_CLASSIC, "twice: Classic Controller");
        input_device_report_input(in); /* still held */
        combo_core = fakes[1].buttons;
        memcpy(combo_ext, last_ext, 32);
        usb.state.gamepad.buttons = 0;
        input_device_report_input(in);
        memcpy(idle_ext, last_ext, 32);
        CHECK(combo_core == 0 && !memcmp(combo_ext, idle_ext, 32),
              "and, held, presses nothing (core 0x%x)", combo_core);
        usb.state.gamepad.buttons = BIT(EGC_GAMEPAD_BUTTON_RIGHT_STICK) | BIT(EGC_GAMEPAD_BUTTON_RIGHT_SHOULDER);
        input_device_report_input(in);
        CHECK(fakes[1].buttons == 0 && !memcmp(last_ext, idle_ext, 32), "nor does the IR mode combo");
        usb.state.gamepad.buttons = BIT(EGC_GAMEPAD_BUTTON_RIGHT_SHOULDER);
        input_device_report_input(in);
        CHECK(memcmp(last_ext, idle_ext, 32) != 0, "R1 alone is pressed");
    }

    printf("asking to be found (HOME menu Reconnect)\n");
    {
        input_device_add(&usb2);
        ticks(1);
        input_device_t *d = input_device_get_unassigned();
        CHECK(d && !input_device_get_discoverable(), "not without a press");
        usb2.state.gamepad.buttons = BIT(EGC_GAMEPAD_BUTTON_GUIDE);
        ticks(1);
        usb2.state.gamepad.buttons = 0;
        CHECK(input_device_get_discoverable() == d, "PS");
        ticks(20 * 200 + 1);
        CHECK(!input_device_get_discoverable(), "for 20 s");
        usb2.state.gamepad.buttons = BIT(EGC_GAMEPAD_BUTTON_NORTH);
        ticks(1);
        CHECK(!input_device_get_discoverable(), "not 1 alone");
        usb2.state.gamepad.buttons = BIT(EGC_GAMEPAD_BUTTON_NORTH) | BIT(EGC_GAMEPAD_BUTTON_WEST);
        ticks(1);
        usb2.state.gamepad.buttons = 0;
        CHECK(input_device_get_discoverable() == d, "1 + 2 (triangle + square)");
        ticks(100);
        init_dev(&bt2, &ds4_desc, EGC_CONNECTION_BT);
        input_device_add(&bt2);
        CHECK(input_device_get_discoverable() == d, "the one that asked first, first");
        fake_wiimote_t f = { 0 };
        input_device_assign_wiimote(d, &f);
        input_device_t *b = input_device_get_discoverable();
        CHECK(b && b != d, "a Bluetooth DS4 woken by PS asks too");
        input_device_release_wiimote(d);
        CHECK(input_device_get_discoverable() == b, "given a fake Wiimote, it no longer asks");
        input_device_handle_removed(&bt2, NULL);
        input_device_handle_removed(&usb2, NULL);
    }

    printf("extensions: L2 + R2 + L3 + R3, and the title's default\n");
    {
        static const egc_device_description_t full_desc = {
            .vendor_id = 0x054c, .product_id = 0x05c4,
            .available_buttons = BUTTONS | BIT(EGC_GAMEPAD_BUTTON_GUIDE) |
                                 BIT(EGC_GAMEPAD_BUTTON_LEFT_PADDLE1) | BIT(EGC_GAMEPAD_BUTTON_RIGHT_PADDLE1) |
                                 BIT(EGC_GAMEPAD_BUTTON_SOUTH),
            .num_touch_points = 2, .num_accelerometers = 1,
        };
        const u32 combo = BIT(EGC_GAMEPAD_BUTTON_LEFT_STICK) | BIT(EGC_GAMEPAD_BUTTON_RIGHT_STICK) |
                          BIT(EGC_GAMEPAD_BUTTON_LEFT_PADDLE1) | BIT(EGC_GAMEPAD_BUTTON_RIGHT_PADDLE1);
        egc_input_device_t pad;
        init_dev(&pad, &full_desc, EGC_CONNECTION_BT);
        input_device_handle_removed(&usb, NULL);
        input_device_add(&pad);
        title_now = 0x0001000052534245ull; /* a disc game */
        input_device_t *p = assign(1);
        CHECK(p && fakes[1].new_extension == WIIMOTE_EXT_NUNCHUK, "a game: Nunchuk");
        pad.state.gamepad.buttons = BIT(EGC_GAMEPAD_BUTTON_LEFT_STICK) | BIT(EGC_GAMEPAD_BUTTON_LEFT_SHOULDER);
        input_device_report_input(p);
        CHECK(fakes[1].new_extension == WIIMOTE_EXT_NUNCHUK, "L1 + L3 no longer switches");
        pad.state.gamepad.buttons = combo;
        CHECK(!input_device_report_input(p) && fakes[1].new_extension == WIIMOTE_EXT_NONE,
              "the combo: none");
        input_device_report_input(p);
        CHECK(fakes[1].new_extension == WIIMOTE_EXT_NONE, "once per press");
        pad.state.gamepad.buttons = BIT(EGC_GAMEPAD_BUTTON_SOUTH);
        input_device_report_input(p);
        CHECK(fakes[1].buttons != 0, "with none, the Wii Remote's buttons still work (0x%x)",
              fakes[1].buttons);
        pad.state.gamepad.buttons = combo;
        input_device_report_input(p);
        CHECK(fakes[1].new_extension == WIIMOTE_EXT_CLASSIC, "again: Classic Controller");
        pad.state.gamepad.buttons = 0;
        input_device_report_input(p);
        pad.state.gamepad.buttons = combo;
        input_device_report_input(p);
        CHECK(fakes[1].new_extension == WIIMOTE_EXT_NUNCHUK, "and back to the Nunchuk");
        pad.state.gamepad.buttons = 0;
        input_device_report_input(p);
        pad.state.gamepad.buttons = combo;
        input_device_report_input(p);
        pad.state.gamepad.buttons = 0;
        input_device_resume(p);
        CHECK(fakes[1].new_extension == WIIMOTE_EXT_NONE, "the same title reconnecting keeps the choice");
        title_now = 0x000100014e414345ull; /* NACE: Ocarina of Time, N64 VC */
        input_device_resume(p);
        CHECK(fakes[1].new_extension == WIIMOTE_EXT_CLASSIC, "a VC title: Classic Controller");
        title_now = 0x0001000157525545ull; /* WRUE: WiiWare */
        input_device_resume(p);
        CHECK(fakes[1].new_extension == WIIMOTE_EXT_NUNCHUK, "WiiWare: Nunchuk");
        title_now = 0;
        pad.state.gamepad.buttons = 0;
        input_device_report_input(p);
        pad.state.gamepad.buttons = combo;
        input_device_report_input(p);
        input_device_resume(p);
        CHECK(fakes[1].new_extension == WIIMOTE_EXT_NONE, "ES not saying keeps what there is");
        title_now = NINTENDONT_TITLE;
        input_device_resume(p);
        CHECK(fakes[1].new_extension == WIIMOTE_EXT_CLASSIC, "Nintendont (GameCube): Classic Controller");
        input_device_handle_removed(&pad, NULL);
    }

    printf("launch hint, hold (sideways) and the N64 layout\n");
    {
        static const egc_device_description_t full_desc = {
            .vendor_id = 0x054c, .product_id = 0x05c4,
            .available_buttons = BUTTONS | BIT(EGC_GAMEPAD_BUTTON_GUIDE) |
                                 BIT(EGC_GAMEPAD_BUTTON_LEFT_PADDLE1) | BIT(EGC_GAMEPAD_BUTTON_RIGHT_PADDLE1) |
                                 BIT(EGC_GAMEPAD_BUTTON_SOUTH),
            .num_touch_points = 2, .num_accelerometers = 1,
        };
        const u32 L3 = BIT(EGC_GAMEPAD_BUTTON_LEFT_STICK);
        egc_input_device_t pad;
        u8 ext_a[32], ext_b[32];
        init_dev(&pad, &full_desc, EGC_CONNECTION_BT);
        input_device_add(&pad);

        /* No file: as always */
        input_devices_load_hint(NULL, -1);
        title_now = 0x0000000100000002ull; /* the System Menu (WiiFlow from Priiloader) */
        input_device_t *p = assign(1);
        CHECK(p && fakes[1].new_extension == WIIMOTE_EXT_NUNCHUK, "no hint: Nunchuk, as today");
        u8 bad[16] = "FMHX";
        input_devices_load_hint(bad, 16);
        title_now = 0x0001000052534245ull;
        input_device_resume(p);
        CHECK(fakes[1].new_extension == WIIMOTE_EXT_NUNCHUK, "a file that isn't a hint is ignored");

        /* For IOS58 (the emulators): WiiFlow itself, on cIOS 249, isn't touched */
        load_hint(HINT_START_CLASSIC, HINT_HOLD_UPRIGHT, 58, 0x0000000100000002ull);
        title_now = 0x0000000100000002ull;
        input_device_resume(p);
        CHECK(fakes[1].new_extension == WIIMOTE_EXT_NUNCHUK, "WiiFlow on cIOS 249: an IOS58 hint is ignored");
        kernel_version = 58 << 16 | 21011;
        load_hint(HINT_START_CLASSIC, HINT_HOLD_UPRIGHT, 58, 0x0000000100000002ull);
        title_now = 0x0001000052534245ull;
        input_device_resume(p);
        CHECK(fakes[1].new_extension == WIIMOTE_EXT_NUNCHUK, "a hint for another title is ignored");
        title_now = 0x0000000100000002ull;
        input_device_resume(p);
        CHECK(fakes[1].new_extension == WIIMOTE_EXT_CLASSIC, "an emulator plugin: Classic Controller");
        pad.state.gamepad.buttons = L3;
        input_device_report_input(p);
        pad.state.gamepad.buttons = 0;
        input_device_report_input(p);
        CHECK(fakes[1].new_extension == WIIMOTE_EXT_CLASSIC, "L3 doesn't touch a Classic Controller");

        /* What WiiFlow writes for the emulators: any title on IOS58, even none (ES may
         * name no title after the loader's IOS reloads) */
        input_devices_load_hint(NULL, -1);
        title_now = 0x0001000052534245ull; /* no hint, another title: Nunchuk to start from */
        input_device_resume(p);
        CHECK(fakes[1].new_extension == WIIMOTE_EXT_NUNCHUK, "(setup) no hint: Nunchuk");
        load_hint(HINT_START_CLASSIC, HINT_HOLD_UPRIGHT, 58, 0);
        title_now = 0;
        input_device_resume(p);
        CHECK(fakes[1].new_extension == WIIMOTE_EXT_CLASSIC, "any-title hint, no title from ES: Classic Controller");
        title_now = 0x0000000100000002ull;
        input_device_resume(p);
        CHECK(fakes[1].new_extension == WIIMOTE_EXT_CLASSIC, "any-title hint, the System Menu's title: Classic Controller");
        kernel_version = 249 << 16 | 21011;
        title_now = 0x0001000052534245ull;
        input_device_resume(p);
        title_now = 0x0000000100000002ull;
        input_device_resume(p);
        CHECK(fakes[1].new_extension == WIIMOTE_EXT_NUNCHUK, "any-title hint on another IOS: ignored");
        kernel_version = 58 << 16 | 21011;

        /* A sideways game, by its ID alone (upper half 0) */
        load_hint(HINT_START_WIIMOTE, HINT_HOLD_SIDEWAYS, 0, 0x534d4e45ull); /* SMNE */
        title_now = 0x00010000534d4e45ull;
        input_device_resume(p);
        CHECK(fakes[1].new_extension == WIIMOTE_EXT_NONE, "NSMBW: a Wii Remote alone");
        pad.state.gamepad.buttons = BIT(EGC_GAMEPAD_BUTTON_SOUTH);
        input_device_report_input(p);
        CHECK(fakes[1].buttons == WIIMOTE_BUTTON_TWO, "sideways: cross is 2 (0x%x)", fakes[1].buttons);
        pad.state.gamepad.buttons = BIT(EGC_GAMEPAD_BUTTON_WEST);
        input_device_report_input(p);
        CHECK(fakes[1].buttons == WIIMOTE_BUTTON_ONE, "square is 1");
        pad.state.gamepad.buttons = BIT(EGC_GAMEPAD_BUTTON_DPAD_UP);
        input_device_report_input(p);
        CHECK(fakes[1].buttons == WIIMOTE_BUTTON_RIGHT, "the d-pad's up is the Remote's right");
        pad.state.gamepad.buttons = BIT(EGC_GAMEPAD_BUTTON_DPAD_LEFT);
        input_device_report_input(p);
        CHECK(fakes[1].buttons == WIIMOTE_BUTTON_UP, "and left its up");
        pad.state.gamepad.buttons = BIT(EGC_GAMEPAD_BUTTON_GUIDE);
        input_device_report_input(p);
        CHECK(fakes[1].buttons == WIIMOTE_BUTTON_HOME, "PS is still HOME");
        pad.state.gamepad.buttons = 0;
        pad.state.gamepad.accelerometer[0].x = EGC_ACCELEROMETER_RES_PER_G; /* 1 g to the player's left */
        pad.state.gamepad.accelerometer[0].y = 0;
        pad.state.gamepad.accelerometer[0].z = 0;
        input_device_report_input(p);
        CHECK(acc_y == ACCEL_ONE_G && acc_x == ACCEL_ZERO_G,
              "sideways motion: the player's left is the Remote's front (x %u y %u)", acc_x, acc_y);
        pad.state.gamepad.accelerometer[0].x = 0;
        pad.state.gamepad.accelerometer[0].y = EGC_ACCELEROMETER_RES_PER_G; /* towards the screen */
        input_device_report_input(p);
        CHECK(acc_x == (u16)(2 * ACCEL_ZERO_G - ACCEL_ONE_G) && acc_y == ACCEL_ZERO_G,
              "and towards the screen its right side (x %u y %u)", acc_x, acc_y);
        pad.state.gamepad.accelerometer[0].y = 0;

        /* L3 turns it, alone; not as part of the extension combo */
        pad.state.gamepad.buttons = L3;
        input_device_report_input(p);
        pad.state.gamepad.buttons = 0;
        input_device_report_input(p);
        pad.state.gamepad.buttons = BIT(EGC_GAMEPAD_BUTTON_SOUTH);
        input_device_report_input(p);
        CHECK(fakes[1].buttons == WIIMOTE_BUTTON_A, "L3: upright, cross is A again");
        pad.state.gamepad.buttons = L3;
        input_device_report_input(p);
        pad.state.gamepad.buttons = L3 | BIT(EGC_GAMEPAD_BUTTON_RIGHT_STICK);
        input_device_report_input(p);
        pad.state.gamepad.buttons = 0;
        input_device_report_input(p);
        pad.state.gamepad.buttons = BIT(EGC_GAMEPAD_BUTTON_SOUTH);
        input_device_report_input(p);
        CHECK(fakes[1].buttons == WIIMOTE_BUTTON_A, "L3 with R3 doesn't turn it");
        pad.state.gamepad.buttons = 0;

        /* Auto: upright while the game wants IR data, sideways after 0.5 s without */
        load_hint(HINT_START_WIIMOTE, HINT_HOLD_AUTO, 0, 0x52384045ull);
        title_now = 0x0001000052384045ull;
        input_device_resume(p);
        game_wants_ir = true;
        for (int i = 0; i < 300; i++)
            input_device_report_input(p);
        pad.state.gamepad.buttons = BIT(EGC_GAMEPAD_BUTTON_SOUTH);
        input_device_report_input(p);
        CHECK(fakes[1].buttons == WIIMOTE_BUTTON_A, "auto, IR wanted: upright");
        game_wants_ir = false;
        for (int i = 0; i < 98; i++)
            input_device_report_input(p);
        CHECK(fakes[1].buttons == WIIMOTE_BUTTON_A, "IR off for less than 0.5 s: still upright");
        for (int i = 0; i < 3; i++)
            input_device_report_input(p);
        CHECK(fakes[1].buttons == WIIMOTE_BUTTON_TWO, "then sideways");
        game_reporting = false;
        game_wants_ir = true;
        for (int i = 0; i < 300; i++)
            input_device_report_input(p);
        CHECK(fakes[1].buttons == WIIMOTE_BUTTON_TWO, "not while reports are off");
        game_reporting = true;
        for (int i = 0; i < 101; i++)
            input_device_report_input(p);
        CHECK(fakes[1].buttons == WIIMOTE_BUTTON_A, "IR wanted again: upright");
        pad.state.gamepad.buttons = 0;

        /* N64 VC: Classic Controller laid out by position */
        load_hint(HINT_START_CLASSIC_N64, HINT_HOLD_UPRIGHT, 0, 0x000100014e414345ull);
        title_now = 0x000100014e414345ull; /* NACE */
        input_device_resume(p);
        CHECK(fakes[1].new_extension == WIIMOTE_EXT_CLASSIC, "N64 VC: Classic Controller");
        pad.state.gamepad.buttons = BIT(EGC_GAMEPAD_BUTTON_SOUTH);
        input_device_report_input(p);
        memcpy(ext_a, last_ext, sizeof(ext_a));
        pad.state.gamepad.buttons = BIT(EGC_GAMEPAD_BUTTON_WEST);
        input_device_report_input(p);
        memcpy(ext_b, last_ext, sizeof(ext_b));
        u8 n64_l2[32], n64_r2[32];
        pad.state.gamepad.buttons = BIT(EGC_GAMEPAD_BUTTON_LEFT_PADDLE1);
        input_device_report_input(p);
        memcpy(n64_l2, last_ext, sizeof(n64_l2));
        pad.state.gamepad.buttons = BIT(EGC_GAMEPAD_BUTTON_RIGHT_PADDLE1);
        input_device_report_input(p);
        memcpy(n64_r2, last_ext, sizeof(n64_r2));
        /* The same buttons on the ordinary layout: circle is a, cross b, R1 R */
        title_now = 0x000100014e414245ull; /* NABE, no hint for it */
        input_device_resume(p);
        pad.state.gamepad.buttons = BIT(EGC_GAMEPAD_BUTTON_EAST);
        input_device_report_input(p);
        CHECK(!memcmp(ext_a, last_ext, sizeof(ext_a)), "N64 layout: cross is a");
        pad.state.gamepad.buttons = BIT(EGC_GAMEPAD_BUTTON_SOUTH);
        input_device_report_input(p);
        CHECK(!memcmp(ext_b, last_ext, sizeof(ext_b)), "square is b");
        pad.state.gamepad.buttons = BIT(EGC_GAMEPAD_BUTTON_LEFT_PADDLE1);
        input_device_report_input(p);
        CHECK(!memcmp(n64_l2, last_ext, sizeof(n64_l2)), "L2 is ZL (Z)");
        pad.state.gamepad.buttons = BIT(EGC_GAMEPAD_BUTTON_RIGHT_SHOULDER);
        input_device_report_input(p);
        CHECK(!memcmp(n64_r2, last_ext, sizeof(n64_r2)), "R2 is R");

        /* Version 2: the game's own Classic Controller buttons. The ordinary
         * layout's reports (no hint for NABE) to compare with first. */
        u8 ord_y[32], ord_none[32], ord_home[32], ord_ab[32];
        pad.state.gamepad.buttons = BIT(EGC_GAMEPAD_BUTTON_WEST); /* square: y */
        input_device_report_input(p);
        memcpy(ord_y, last_ext, sizeof(ord_y));
        pad.state.gamepad.buttons = 0;
        input_device_report_input(p);
        memcpy(ord_none, last_ext, sizeof(ord_none));
        pad.state.gamepad.buttons = BIT(EGC_GAMEPAD_BUTTON_GUIDE);
        input_device_report_input(p);
        memcpy(ord_home, last_ext, sizeof(ord_home));
        pad.state.gamepad.buttons = BIT(EGC_GAMEPAD_BUTTON_EAST) | BIT(EGC_GAMEPAD_BUTTON_SOUTH);
        input_device_report_input(p); /* circle + cross: a + b */
        memcpy(ord_ab, last_ext, sizeof(ord_ab));
        {
            static u8 d[17 + 3 * 3] = { 'F', 'M', 'H', 'T', 2, HINT_START_CLASSIC, HINT_HOLD_UPRIGHT, 0,
                                 0, 0, 0, 0, 0, 0, 0, 0, 3,
                                 EGC_GAMEPAD_BUTTON_SOUTH, 0, CLASSIC_CTRL_BUTTON_Y,
                                 EGC_GAMEPAD_BUTTON_TOUCHPAD, CLASSIC_CTRL_BUTTON_A >> 8, CLASSIC_CTRL_BUTTON_A & 0xff,
                                 EGC_GAMEPAD_BUTTON_TOUCHPAD, 0, CLASSIC_CTRL_BUTTON_B };
            input_devices_load_hint(d, sizeof(d));
        }
        title_now = 0x0001000146434e45ull; /* a new title: the hint read (as at boot) */
        input_device_resume(p);
        CHECK(fakes[1].new_extension == WIIMOTE_EXT_CLASSIC, "v2: Classic Controller");
        pad.state.gamepad.buttons = BIT(EGC_GAMEPAD_BUTTON_SOUTH);
        input_device_report_input(p);
        CHECK(!memcmp(ord_y, last_ext, sizeof(ord_y)), "v2: cross is y");
        pad.state.gamepad.buttons = BIT(EGC_GAMEPAD_BUTTON_WEST);
        input_device_report_input(p);
        CHECK(!memcmp(ord_none, last_ext, sizeof(ord_none)), "v2: square, not listed, presses nothing");
        pad.state.gamepad.buttons = BIT(EGC_GAMEPAD_BUTTON_GUIDE);
        input_device_report_input(p);
        CHECK(!memcmp(ord_home, last_ext, sizeof(ord_home)), "v2: PS is still HOME");
        pad.state.gamepad.buttons = BIT(EGC_GAMEPAD_BUTTON_TOUCHPAD);
        input_device_report_input(p);
        CHECK(!memcmp(ord_ab, last_ext, sizeof(ord_ab)), "v2: a button listed twice presses both");
        pad.state.gamepad.buttons = BIT(EGC_GAMEPAD_BUTTON_LEFT_STICK);
        input_device_report_input(p);
        CHECK(!memcmp(ord_none, last_ext, sizeof(ord_none)), "v2: L3 not listed, with a PS button: nothing");
        {
            static u8 d[17 + 3] = { 'F', 'M', 'H', 'T', 2, HINT_START_CLASSIC, HINT_HOLD_UPRIGHT, 0,
                             0, 0, 0, 0, 0, 0, 0, 0, 1,
                             EGC_GAMEPAD_BUTTON_LEFT_STICK, 0, CLASSIC_CTRL_BUTTON_Y };
            input_devices_load_hint(d, sizeof(d));
        }
        title_now = 0x0001000146435045ull;
        input_device_resume(p);
        pad.state.gamepad.buttons = BIT(EGC_GAMEPAD_BUTTON_LEFT_STICK);
        input_device_report_input(p);
        CHECK(!memcmp(ord_y, last_ext, sizeof(ord_y)), "v2: L3 listed is y, not HOME");
        {
            static u8 d[17 + 2] = { 'F', 'M', 'H', 'T', 2, HINT_START_CLASSIC, HINT_HOLD_UPRIGHT, 0,
                             0, 0, 0, 0, 0, 0, 0, 0, 5, EGC_GAMEPAD_BUTTON_SOUTH, 0 };
            input_devices_load_hint(d, sizeof(d)); /* cut short: no whole entry, nothing read past it */
        }
        title_now = 0x0001000146434f45ull;
        input_device_resume(p);
        pad.state.gamepad.buttons = BIT(EGC_GAMEPAD_BUTTON_SOUTH);
        input_device_report_input(p);
        CHECK(!memcmp(ord_none, last_ext, sizeof(ord_none)), "v2 cut short: cross presses nothing");
        /* Version 3: the Wii Remote's own maps too */
        {
            static u8 d[17 + 3 + 63] = { 'F', 'M', 'H', 'T', 3, HINT_START_NUNCHUK, HINT_HOLD_UPRIGHT, 0,
                                  0, 0, 0, 0, 0, 0, 0, 0, 1, EGC_GAMEPAD_BUTTON_SOUTH, 0, CLASSIC_CTRL_BUTTON_Y };
            u8 *m = d + 20;
            m[21 * HINT_MAP_NUNCHUK + EGC_GAMEPAD_BUTTON_LEFT_PADDLE1] = HINT_PRESS_Z;
            m[21 * HINT_MAP_NUNCHUK + EGC_GAMEPAD_BUTTON_SOUTH] = HINT_PRESS_C;
            m[21 * HINT_MAP_NUNCHUK + EGC_GAMEPAD_BUTTON_EAST] = 4;     /* A */
            m[21 * HINT_MAP_NUNCHUK + EGC_GAMEPAD_BUTTON_TOUCHPAD] = 13; /* + */
            m[21 * HINT_MAP_UPRIGHT + EGC_GAMEPAD_BUTTON_SOUTH] = 3;    /* B */
            m[21 * HINT_MAP_SIDEWAYS + EGC_GAMEPAD_BUTTON_SOUTH] = 2;   /* 1 */
            title_now = 0x0001000152535045ull; /* first what stock C and Z look like */
            input_devices_load_hint(NULL, -1);
            input_device_resume(p);
            CHECK(fakes[1].new_extension == WIIMOTE_EXT_NUNCHUK, "(setup) Nunchuk");
            u8 sz[32], sc[32], sn[32];
            pad.state.gamepad.buttons = 0; input_device_report_input(p); memcpy(sn, last_ext, 32);
            pad.state.gamepad.buttons = BIT(EGC_GAMEPAD_BUTTON_RIGHT_SHOULDER); input_device_report_input(p); memcpy(sz, last_ext, 32);
            pad.state.gamepad.buttons = BIT(EGC_GAMEPAD_BUTTON_LEFT_SHOULDER); input_device_report_input(p); memcpy(sc, last_ext, 32);
            CHECK(memcmp(sn, sz, 32) && memcmp(sn, sc, 32) && memcmp(sz, sc, 32), "stock: R1 and L1 press different Nunchuk buttons");
            input_devices_load_hint(d, sizeof(d));
            title_now = 0x0001000152535046ull;
            input_device_resume(p);
#define PRESS(b) (pad.state.gamepad.buttons = BIT(EGC_GAMEPAD_BUTTON_##b), input_device_report_input(p))
            PRESS(LEFT_PADDLE1);
            CHECK(!memcmp(sz, last_ext, 32) && !fakes[1].buttons, "v3 Nunchuk: L2 is Z, and no Remote button");
            PRESS(SOUTH);
            CHECK(!memcmp(sc, last_ext, 32) && !fakes[1].buttons, "v3 Nunchuk: cross is C");
            PRESS(EAST);
            CHECK(!memcmp(sn, last_ext, 32) && fakes[1].buttons == WIIMOTE_BUTTON_A, "v3 Nunchuk: circle is A");
            PRESS(TOUCHPAD);
            CHECK(fakes[1].buttons == WIIMOTE_BUTTON_PLUS, "v3: the last button of a map");
            PRESS(LEFT_SHOULDER);
            CHECK(!memcmp(sn, last_ext, 32) && !fakes[1].buttons, "v3 Nunchuk: L1, on nothing, presses nothing");
            pad.state.gamepad.buttons = 0; input_device_report_input(p);
            d[5] = HINT_START_WIIMOTE;
            input_devices_load_hint(d, sizeof(d)); title_now++; input_device_resume(p);
            PRESS(SOUTH);
            CHECK(fakes[1].buttons == WIIMOTE_BUTTON_B, "v3 upright: cross is B");
            d[6] = HINT_HOLD_SIDEWAYS;
            input_devices_load_hint(d, sizeof(d)); title_now++; input_device_resume(p);
            PRESS(SOUTH);
            CHECK(fakes[1].buttons == WIIMOTE_BUTTON_ONE, "v3 sideways: cross is 1");
            d[5] = HINT_START_CLASSIC;
            input_devices_load_hint(d, sizeof(d)); title_now++; input_device_resume(p);
            PRESS(SOUTH);
            CHECK(!memcmp(ord_y, last_ext, sizeof(ord_y)), "v3: the Classic list still works");
            input_devices_load_hint(d, sizeof(d) - 1); d[5] = HINT_START_WIIMOTE; d[6] = HINT_HOLD_UPRIGHT;
            input_devices_load_hint(d, sizeof(d) - 1); title_now++; input_device_resume(p);
            PRESS(SOUTH);
            CHECK(fakes[1].buttons == WIIMOTE_BUTTON_A, "v3 cut short: fakemote's own map");
            static u8 z[17 + 63] = { 'F', 'M', 'H', 'T', 3, HINT_START_CLASSIC, HINT_HOLD_UPRIGHT };
            input_devices_load_hint(z, sizeof(z)); title_now++; input_device_resume(p);
            PRESS(WEST);
            CHECK(!memcmp(ord_y, last_ext, sizeof(ord_y)), "v3 with an empty list: fakemote's Classic map");
        }
        pad.state.gamepad.buttons = 0;
        input_device_handle_removed(&pad, NULL);
    }

    printf("%s: %d failure(s)\n", fails ? "FAILED" : "PASSED", fails);
    return fails != 0;
}
