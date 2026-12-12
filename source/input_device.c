#include "input_device.h"
#include "bt_ds4.h"
#include "dbglog.h"
#include "button_map.h"
#include "egc.h"
#include "fake_wiimote.h"
#include "types.h"
#include "utils.h"
#include "wiimote.h"

#define MAX_INPUT_DEVS  2
#define RECONNECT_DELAY 200 /* 1s @ 200Hz */

static const struct {
    u16 wiimote_button_map[EGC_GAMEPAD_BUTTON_COUNT];
    u8 nunchuk_button_map[EGC_GAMEPAD_BUTTON_COUNT];
    u8 nunchuk_analog_axis_map[EGC_GAMEPAD_AXIS_COUNT];
    u16 classic_button_map[EGC_GAMEPAD_BUTTON_COUNT];
    u8 classic_analog_axis_map[EGC_GAMEPAD_AXIS_COUNT];
} input_mappings = {
	.wiimote_button_map = {
		[EGC_GAMEPAD_BUTTON_NORTH] = WIIMOTE_BUTTON_ONE,
		[EGC_GAMEPAD_BUTTON_EAST] = WIIMOTE_BUTTON_B,
		[EGC_GAMEPAD_BUTTON_SOUTH] = WIIMOTE_BUTTON_A,
		[EGC_GAMEPAD_BUTTON_WEST] = WIIMOTE_BUTTON_TWO,
		[EGC_GAMEPAD_BUTTON_DPAD_UP] = WIIMOTE_BUTTON_UP,
		[EGC_GAMEPAD_BUTTON_DPAD_DOWN] = WIIMOTE_BUTTON_DOWN,
		[EGC_GAMEPAD_BUTTON_DPAD_LEFT] = WIIMOTE_BUTTON_LEFT,
		[EGC_GAMEPAD_BUTTON_DPAD_RIGHT] = WIIMOTE_BUTTON_RIGHT,
		[EGC_GAMEPAD_BUTTON_START] = WIIMOTE_BUTTON_PLUS,
		[EGC_GAMEPAD_BUTTON_BACK] = WIIMOTE_BUTTON_MINUS,
		[EGC_GAMEPAD_BUTTON_LEFT_STICK] = WIIMOTE_BUTTON_HOME,
		[EGC_GAMEPAD_BUTTON_GUIDE] = WIIMOTE_BUTTON_HOME,
		[EGC_GAMEPAD_BUTTON_TOUCHPAD] = WIIMOTE_BUTTON_A,
	},
	.nunchuk_button_map = {
		[EGC_GAMEPAD_BUTTON_LEFT_SHOULDER] = NUNCHUK_BUTTON_C,
		[EGC_GAMEPAD_BUTTON_RIGHT_SHOULDER] = NUNCHUK_BUTTON_Z,
	},
	.nunchuk_analog_axis_map = {
		[EGC_GAMEPAD_AXIS_LEFTX] = BM_NUNCHUK_ANALOG_AXIS_X,
		[EGC_GAMEPAD_AXIS_LEFTY] = BM_NUNCHUK_ANALOG_AXIS_Y,
	},
	.classic_button_map = {
		[EGC_GAMEPAD_BUTTON_NORTH] = CLASSIC_CTRL_BUTTON_X,
		[EGC_GAMEPAD_BUTTON_EAST] = CLASSIC_CTRL_BUTTON_A,
		[EGC_GAMEPAD_BUTTON_SOUTH] = CLASSIC_CTRL_BUTTON_B,
		[EGC_GAMEPAD_BUTTON_WEST] = CLASSIC_CTRL_BUTTON_Y,
		[EGC_GAMEPAD_BUTTON_DPAD_UP] = CLASSIC_CTRL_BUTTON_UP,
		[EGC_GAMEPAD_BUTTON_DPAD_DOWN] = CLASSIC_CTRL_BUTTON_DOWN,
		[EGC_GAMEPAD_BUTTON_DPAD_LEFT] = CLASSIC_CTRL_BUTTON_LEFT,
		[EGC_GAMEPAD_BUTTON_DPAD_RIGHT] = CLASSIC_CTRL_BUTTON_RIGHT,
		[EGC_GAMEPAD_BUTTON_START] = CLASSIC_CTRL_BUTTON_PLUS,
		[EGC_GAMEPAD_BUTTON_BACK] = CLASSIC_CTRL_BUTTON_MINUS,
		[EGC_GAMEPAD_BUTTON_RIGHT_PADDLE1] = CLASSIC_CTRL_BUTTON_ZR,
		[EGC_GAMEPAD_BUTTON_LEFT_PADDLE1] = CLASSIC_CTRL_BUTTON_ZL,
		[EGC_GAMEPAD_BUTTON_RIGHT_SHOULDER] = CLASSIC_CTRL_BUTTON_FULL_R,
		[EGC_GAMEPAD_BUTTON_LEFT_SHOULDER] = CLASSIC_CTRL_BUTTON_FULL_L,
		[EGC_GAMEPAD_BUTTON_LEFT_STICK] = CLASSIC_CTRL_BUTTON_HOME,
		[EGC_GAMEPAD_BUTTON_GUIDE] = CLASSIC_CTRL_BUTTON_HOME,
		[EGC_GAMEPAD_BUTTON_TOUCHPAD] = CLASSIC_CTRL_BUTTON_A,
	},
	.classic_analog_axis_map = {
		[EGC_GAMEPAD_AXIS_LEFTX] = BM_CLASSIC_ANALOG_AXIS_LEFT_X,
		[EGC_GAMEPAD_AXIS_LEFTY] = BM_CLASSIC_ANALOG_AXIS_LEFT_Y,
		[EGC_GAMEPAD_AXIS_RIGHTX] = BM_CLASSIC_ANALOG_AXIS_RIGHT_X,
		[EGC_GAMEPAD_AXIS_RIGHTY] = BM_CLASSIC_ANALOG_AXIS_RIGHT_Y,
	},
};

static const u8 ir_analog_axis_map[EGC_GAMEPAD_AXIS_COUNT] = {
    [EGC_GAMEPAD_AXIS_RIGHTX] = BM_IR_AXIS_X,
    [EGC_GAMEPAD_AXIS_RIGHTY] = BM_IR_AXIS_Y,
};

static const enum bm_ir_emulation_mode_e ir_emu_modes[] = {
    BM_IR_EMULATION_MODE_DIRECT,
    BM_IR_EMULATION_MODE_RELATIVE_ANALOG_AXIS,
    BM_IR_EMULATION_MODE_ABSOLUTE_ANALOG_AXIS,
};

static struct input_device_t {
    egc_input_device_t *device;
    /* NULL if no assigned fake Wiimote */
    fake_wiimote_t *assigned_wiimote;
    u32 reconnect_delay;
    u32 switch_mapping_combo;
    u32 switch_ir_emu_mode_combo;
    enum bm_ir_emulation_mode_e ir_emu_mode;
    struct bm_ir_emulation_state_t ir_emu_state;
    bool switch_mapping;
    bool switch_ir_emu_mode;
    u8 extension;
    u8 ir_emu_mode_idx;
    /* Roll from the accelerometer, to rotate the IR dots: smoothed gravity
     * along the Wiimote's X and Z axes, and the last usable sin/cos (Q12) */
    s32 roll_x, roll_z;
    s16 roll_sin, roll_cos;
} input_devices[MAX_INPUT_DEVS];

/* EGC accelerometer units (EGC_ACCELEROMETER_RES_PER_G per g, signed) to the
 * Wiimote's 10-bit unsigned values, using the calibration its EEPROM reports */
static u16 accel_egc_to_wiimote(s16 v)
{
    int w = ACCEL_ZERO_G + (int)v * (ACCEL_ONE_G - ACCEL_ZERO_G) / EGC_ACCELEROMETER_RES_PER_G;
    if (w < 0)
        return 0;
    if (w > 0x3FF)
        return 0x3FF;
    return w;
}

static u32 isqrt(u32 v)
{
    u32 r = 0, bit = 1u << 30;

    while (bit > v)
        bit >>= 2;
    while (bit) {
        if (v >= r + bit) {
            v -= r + bit;
            r = (r >> 1) + bit;
        } else {
            r >>= 1;
        }
        bit >>= 2;
    }
    return r;
}

/* Turn the IR dots as a real Wiimote's camera would see them when the
 * controller is rolled, so the pointer turns with the controller. Gravity
 * along the Wiimote's X axis (positive to its left) and Z axis (up out of its
 * face) gives the roll; rolled clockwise as seen from behind, the camera's
 * picture turns anticlockwise around its centre. */
static void rotate_ir_dots(input_device_t *input_device, const egc_accelerometer_t *acc,
                           struct ir_dot_t ir_dots[static IR_MAX_DOTS])
{
    s32 r;

    /* Smooth out the accelerometer's noise */
    input_device->roll_x += (acc->x - input_device->roll_x) / 4;
    input_device->roll_z += (acc->z - input_device->roll_z) / 4;

    /* Pointing almost straight up or down there is no roll to measure: keep
     * the last one */
    r = isqrt((u32)(input_device->roll_x * input_device->roll_x) +
              (u32)(input_device->roll_z * input_device->roll_z));
    if (r >= EGC_ACCELEROMETER_RES_PER_G / 3) {
        input_device->roll_sin = input_device->roll_x * 4096 / r;
        input_device->roll_cos = input_device->roll_z * 4096 / r;
    }

    for (int i = 0; i < 2; i++) {
        s32 dx, dy, x, y;

        if (ir_dots[i].y >= 1023)
            continue;
        dx = (s32)ir_dots[i].x - IR_CENTER_X;
        dy = (s32)ir_dots[i].y - IR_CENTER_Y;
        x = IR_CENTER_X + (dx * input_device->roll_cos - dy * input_device->roll_sin) / 4096;
        y = IR_CENTER_Y + (dx * input_device->roll_sin + dy * input_device->roll_cos) / 4096;
        /* Out of the camera's view */
        if (x < 0 || x > 1023 || y < 0 || y > 767) {
            ir_dots[i].x = 1023;
            ir_dots[i].y = 1023;
        } else {
            ir_dots[i].x = x;
            ir_dots[i].y = y;
        }
    }
}

static inline bool has_button(egc_input_device_t *device, egc_gamepad_button_e button)
{
    return device->desc->available_buttons & BIT(button);
}

static input_device_t *input_device_from_egc(egc_input_device_t *device)
{
    for (int i = 0; i < ARRAY_SIZE(input_devices); i++)
        if (input_devices[i].device == device)
            return &input_devices[i];
    return NULL;
}

void input_devices_init(void)
{
    for (int i = 0; i < ARRAY_SIZE(input_devices); i++)
        input_devices[i].device = NULL;
}

void input_device_handle_added(egc_input_device_t *device, void *userdata)
{
    /* Find a free input device slot */
    for (int i = 0; i < ARRAY_SIZE(input_devices); i++) {
        if (!input_devices[i].device) {
            input_devices[i].device = device;
            dbglog(DL_INPUT_ADD, i, 0, 0);
            /* No assigned fake Wiimote yet */
            input_devices[i].assigned_wiimote = NULL;
            input_devices[i].reconnect_delay = 0;
            input_devices[i].extension = WIIMOTE_EXT_NUNCHUK;
            /* An index into ir_emu_modes[]: start with the touchpad if there is one */
            input_devices[i].ir_emu_mode_idx = 0;
            if (device->desc->num_touch_points == 0)
                input_devices[i].ir_emu_mode_idx = 1;
            bm_ir_emulation_state_reset(&input_devices[i].ir_emu_state);
            /* Level until the accelerometer says otherwise */
            input_devices[i].roll_x = 0;
            input_devices[i].roll_z = EGC_ACCELEROMETER_RES_PER_G;
            input_devices[i].roll_sin = 0;
            input_devices[i].roll_cos = 4096;

            if (has_button(device, EGC_GAMEPAD_BUTTON_LEFT_STICK) &&
                has_button(device, EGC_GAMEPAD_BUTTON_LEFT_SHOULDER)) {
                input_devices[i].switch_mapping_combo =
                    BIT(EGC_GAMEPAD_BUTTON_LEFT_STICK) | BIT(EGC_GAMEPAD_BUTTON_LEFT_SHOULDER);
            } else {
                /* TODO; figure out another combination */
                input_devices[i].switch_mapping_combo = 0;
            }

            if (has_button(device, EGC_GAMEPAD_BUTTON_RIGHT_STICK) &&
                has_button(device, EGC_GAMEPAD_BUTTON_RIGHT_SHOULDER)) {
                input_devices[i].switch_ir_emu_mode_combo =
                    BIT(EGC_GAMEPAD_BUTTON_RIGHT_STICK) | BIT(EGC_GAMEPAD_BUTTON_RIGHT_SHOULDER);
            } else {
                /* TODO; figure out another combination */
                input_devices[i].switch_ir_emu_mode_combo = 0;
            }
            break;
        }
    }
}

void input_device_handle_removed(egc_input_device_t *device, void *userdata)
{
    input_device_t *input_device = input_device_from_egc(device);
    if (!input_device)
        return;

    fake_wiimote_t *wiimote = input_device->assigned_wiimote;

    dbglog(DL_INPUT_REMOVE, input_device - input_devices, wiimote != NULL, 0);

    /* Check and disconnect if a fake wiimote is assigned to this input device */
    if (wiimote) {
        /* First unassign the input device so that disconnect() doesn't send USB requests */
        fake_wiimote_release_input_device(wiimote);
        fake_wiimote_disconnect(wiimote);
    }
    input_device->device = NULL;
}

void input_devices_tick(void)
{
    for (int i = 0; i < ARRAY_SIZE(input_devices); i++) {
        if (input_devices[i].device && !input_devices[i].assigned_wiimote) {
            if (input_devices[i].reconnect_delay > 0)
                input_devices[i].reconnect_delay--;
        }
    }
}

input_device_t *input_device_get_unassigned(void)
{
    for (int i = 0; i < ARRAY_SIZE(input_devices); i++) {
        if (input_devices[i].device && !input_devices[i].assigned_wiimote &&
            input_devices[i].reconnect_delay == 0) {
            return &input_devices[i];
        }
    }

    return NULL;
}

void input_device_assign_wiimote(input_device_t *input_device, fake_wiimote_t *wiimote)
{
    input_device->assigned_wiimote = wiimote;
}

void input_device_release_wiimote(input_device_t *input_device)
{
    input_device->assigned_wiimote = NULL;
    input_device->reconnect_delay = RECONNECT_DELAY;
    egc_input_device_suspend(input_device->device);
}

void input_device_host_disconnected(input_device_t *input_device)
{
    if (input_device->device->connection == EGC_CONNECTION_BT)
        bt_ds4_disconnect_device(input_device->device);
}

int input_device_resume(input_device_t *input_device)
{
    /* Connected with its extension (a Nunchuk unless switched) already attached,
     * as a Wiimote with one plugged in would be */
    if (input_device->assigned_wiimote)
        fake_wiimote_set_extension(input_device->assigned_wiimote, input_device->extension);
    /* egc_input_device_resume() asks the USB backend for the device descriptor */
    if (input_device->device->connection == EGC_CONNECTION_BT)
        return bt_ds4_resume(input_device->device);
    return egc_input_device_resume(input_device->device);
}

int input_device_suspend(input_device_t *input_device)
{
    return egc_input_device_suspend(input_device->device);
}

int input_device_set_leds(input_device_t *input_device, int leds)
{
    return egc_input_device_set_leds(input_device->device, leds);
}

int input_device_set_rumble(input_device_t *input_device, bool rumble_on)
{
    return egc_input_device_set_rumble(input_device->device,
                                       rumble_on ? EGC_RUMBLE_MAX : EGC_RUMBLE_OFF);
}

bool input_device_report_input(input_device_t *input_device)
{
    const egc_input_state_t *input = &input_device->device->state;
    fake_wiimote_t *wiimote = input_device->assigned_wiimote;
    u16 wiimote_buttons = 0;
    union wiimote_extension_data_t extension_data;
    struct ir_dot_t ir_dots[IR_MAX_DOTS];
    enum bm_ir_emulation_mode_e ir_emu_mode;

    if (bm_check_switch_mapping(input->gamepad.buttons, &input_device->switch_mapping,
                                input_device->switch_mapping_combo)) {
        input_device->extension = input_device->extension == WIIMOTE_EXT_NUNCHUK
                                      ? WIIMOTE_EXT_CLASSIC
                                      : WIIMOTE_EXT_NUNCHUK;
        fake_wiimote_set_extension(wiimote, input_device->extension);
        return false;
    } else if (bm_check_switch_mapping(input->gamepad.buttons, &input_device->switch_ir_emu_mode,
                                       input_device->switch_ir_emu_mode_combo)) {
        input_device->ir_emu_mode_idx =
            (input_device->ir_emu_mode_idx + 1) % ARRAY_SIZE(ir_emu_modes);
        /* Direct mode is only supported if we have a touchpad */
        if (ir_emu_modes[input_device->ir_emu_mode_idx] == BM_IR_EMULATION_MODE_DIRECT &&
            input_device->device->desc->num_touch_points == 0) {
            input_device->ir_emu_mode_idx =
                (input_device->ir_emu_mode_idx + 1) % ARRAY_SIZE(ir_emu_modes);
        }
        bm_ir_emulation_state_reset(&input_device->ir_emu_state);
    }

    if (input_device->extension == WIIMOTE_EXT_NUNCHUK) {
        bm_map_wiimote(EGC_GAMEPAD_BUTTON_COUNT, input->gamepad.buttons,
                       input_mappings.wiimote_button_map, &wiimote_buttons);
    }

    if (input_device->device->desc->num_accelerometers > 0) {
        fake_wiimote_report_accelerometer(wiimote,
                                          accel_egc_to_wiimote(input->gamepad.accelerometer[0].x),
                                          accel_egc_to_wiimote(input->gamepad.accelerometer[0].y),
                                          accel_egc_to_wiimote(input->gamepad.accelerometer[0].z));
    }

    ir_emu_mode = ir_emu_modes[input_device->ir_emu_mode_idx];
    if (ir_emu_mode == BM_IR_EMULATION_MODE_NONE) {
        bm_ir_dots_set_out_of_screen(ir_dots);
    } else {
        if (ir_emu_mode == BM_IR_EMULATION_MODE_DIRECT) {
            bm_map_ir_direct(input->gamepad.touch_points[0].x, input->gamepad.touch_points[0].y,
                             ir_dots);
        } else {
            bm_map_ir_analog_axis(ir_emu_mode, &input_device->ir_emu_state, EGC_GAMEPAD_AXIS_COUNT,
                                  input->gamepad.axes, ir_analog_axis_map, ir_dots);
        }
        if (input_device->device->desc->num_accelerometers > 0)
            rotate_ir_dots(input_device, &input->gamepad.accelerometer[0], ir_dots);
    }

    fake_wiimote_report_ir_dots(wiimote, ir_dots);

    if (input_device->extension == WIIMOTE_EXT_NONE) {
        fake_wiimote_report_input(wiimote, wiimote_buttons);
    } else if (input_device->extension == WIIMOTE_EXT_NUNCHUK) {
        bm_map_nunchuk(EGC_GAMEPAD_BUTTON_COUNT, input->gamepad.buttons, EGC_GAMEPAD_AXIS_COUNT,
                       input->gamepad.axes, 0, 0, 0, input_mappings.nunchuk_button_map,
                       input_mappings.nunchuk_analog_axis_map, &extension_data.nunchuk);
        fake_wiimote_report_input_ext(wiimote, wiimote_buttons, &extension_data,
                                      sizeof(extension_data.nunchuk));
    } else if (input_device->extension == WIIMOTE_EXT_CLASSIC) {
        bm_map_classic(EGC_GAMEPAD_BUTTON_COUNT, input->gamepad.buttons, EGC_GAMEPAD_AXIS_COUNT,
                       input->gamepad.axes, input_mappings.classic_button_map,
                       input_mappings.classic_analog_axis_map, &extension_data.classic);
        fake_wiimote_report_input_ext(wiimote, wiimote_buttons, &extension_data,
                                      sizeof(extension_data.classic));
    }
    return true;
}
