#ifndef INPUT_DEVICE_H
#define INPUT_DEVICE_H

#include <stdbool.h>

#include "types.h"

typedef struct fake_wiimote_t fake_wiimote_t;
typedef struct input_device_t input_device_t;
typedef struct egc_input_device_t egc_input_device_t;

typedef struct input_device_ops_t {
    int (*resume)(void *usrdata, fake_wiimote_t *wiimote);
    int (*suspend)(void *usrdata);
    int (*set_leds)(void *usrdata, int leds);
    int (*set_rumble)(void *usrdata, bool rumble_on);
    bool (*report_input)(void *usrdata);
} input_device_ops_t;

void input_devices_init(void);

/* The title the PPC runs (from ES; main.c), 0 if unknown */
u64 current_title_id(void);

/* Nintendont boots slot 200's IOS (fakemote's Friivolution build) with this
 * revision (Nintendont's common/include/IOSBase.h); current_title_id() then
 * says NINTENDONT_TITLE, which starts with a Classic Controller */
#define NINTENDONT_IOS_REVISION 0x4E44
#define NINTENDONT_TITLE        0x000100004E494E54ULL /* "NINT" */

/* The launch hint: how the next title's controllers start, written by the
 * loader (WiiFlow) before it reloads the IOS, and read once by main() at boot.
 * fakemote never writes it. No file (or one that doesn't match the title)
 * means fakemote behaves as it always has. 16 bytes:
 *   0  'F' 'M' 'H' 'T'
 *   4  version: 1, or 2 or 3 with button maps after these 16 bytes (below)
 *   5  start: HINT_START_*
 *   6  hold of a Wii Remote without an extension: HINT_HOLD_*
 *   7  the IOS it is for (its slot, as IOS_GetVersion() says: 58 for the
 *      emulators WiiFlow starts), 0 for any
 *   8  the title ID it is for (big-endian); with the upper half 0, any
 *      title whose lower half (the game's ID) matches; all 0: any title,
 *      even none (byte 7 should then name the IOS)
 * Version 2 goes on with the game's own buttons for a controller shown as a
 * Classic Controller (WiiFlow's per-game mappings), in place of fakemote's:
 *   16 n, the number of buttons
 *   17 n times: the controller's button (EGC_GAMEPAD_BUTTON_*), then the
 *      Classic Controller buttons it presses (CLASSIC_CTRL_BUTTON_*, a
 *      big-endian u16)
 * A button it doesn't list presses nothing, but HOME stays where it is (PS,
 * or L3 on a controller without one, unless L3 is listed). The sticks are the Classic
 * Controller's as always. With n 0 the Classic Controller keeps fakemote's map.
 * Version 3 goes on after version 2's list with the game's own buttons for a
 * controller shown as a Wii Remote: HINT_WIIMOTE_MAPS maps, in the order of
 * HINT_MAP_*, of HINT_MAP_BUTTONS bytes, one for each EGC_GAMEPAD_BUTTON_*. Each
 * says what it presses: 0 nothing, else 1 + the bit of the WIIMOTE_BUTTON_* (the
 * Remote's own, however it's held), or HINT_PRESS_Z or HINT_PRESS_C. */
#define HINT_PATH "/shared2/sys/ds4wiibt.hnt"
#define HINT_MAP_BUTTONS  21 /* up to EGC_GAMEPAD_BUTTON_TOUCHPAD */
#define HINT_WIIMOTE_MAPS 3
#define HINT_LIST_MAX     32
#define HINT_MAX_SIZE     (17 + 3 * HINT_LIST_MAX + HINT_WIIMOTE_MAPS * HINT_MAP_BUTTONS)
enum {
    HINT_MAP_UPRIGHT,  /* a Wii Remote alone */
    HINT_MAP_SIDEWAYS, /* the same, held sideways */
    HINT_MAP_NUNCHUK,  /* with a Nunchuk */
};
/* Two bits WIIMOTE_BUTTON_ALL leaves out stand for the Nunchuk's buttons */
#define HINT_PRESS_Z 6
#define HINT_PRESS_C 7
enum {
    HINT_START_STOCK,       /* fakemote's own choice (default_extension()) */
    HINT_START_WIIMOTE,     /* a Wii Remote alone */
    HINT_START_NUNCHUK,     /* with a Nunchuk */
    HINT_START_CLASSIC,     /* a Classic Controller */
    HINT_START_CLASSIC_N64, /* a Classic Controller, the DS4 laid out as an N64 pad */
};
enum {
    HINT_HOLD_AUTO,     /* from what the game asks for: IR data means upright */
    HINT_HOLD_UPRIGHT,
    HINT_HOLD_SIDEWAYS,
};
/* main() hands over what it read (len < 0: no file). The maps are used where
 * they are: data must stay as it is */
void input_devices_load_hint(const u8 *data, int len);
void input_devices_tick(void);

/** Used by input devices **/

void input_device_handle_added(egc_input_device_t *device, void *userdata);
/* The same, for bt_ds4.c: false if there is no room for it (or no description) */
bool input_device_add(egc_input_device_t *device);
void input_device_handle_removed(egc_input_device_t *device, void *userdata);
void input_device_handle_updated(egc_input_device_t *device, void *userdata);

/** Used by fake Wiimotes and fake Wiimote manager **/

input_device_t *input_device_get_unassigned(void);
/* One without a fake Wiimote that asked to be found (PS, or 1 + 2), or NULL */
input_device_t *input_device_get_discoverable(void);

void input_device_assign_wiimote(input_device_t *input_device, fake_wiimote_t *wiimote);
void input_device_release_wiimote(input_device_t *input_device);

/* The software stack disconnected the fake Wiimote of this input device */
void input_device_host_disconnected(input_device_t *input_device);
int input_device_resume(input_device_t *input_device);
int input_device_suspend(input_device_t *input_device);
int input_device_set_leds(input_device_t *input_device, int leds);
int input_device_set_rumble(input_device_t *input_device, bool rumble_on);
/* The fake Wiimote's speaker, for the controllers that have one (the Bluetooth
 * DS4): on or off, and its samples at rate Hz */
void input_device_set_speaker(input_device_t *input_device, bool on);
void input_device_speaker_data(input_device_t *input_device, const s16 *samples, int n, u32 rate);
bool input_device_report_input(input_device_t *input_device);

#endif
