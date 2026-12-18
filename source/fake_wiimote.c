#include "dbglog.h"

/* 5 s of 5 ms ticks: the default Connection Accept Timeout */
#define CONREQ_TIMEOUT (5 * 200)
/* From the stack's accept to open HID channels: it takes well under a second */
#define LINK_TIMEOUT (10 * 200)
/* How long a fake Wiimote stays discoverable, as a Wii Remote after 1 + 2 */
#define DISCOVERABLE_TIMEOUT (20 * 200)

#include "button_map.h"
#include "fake_wiimote.h"
#include "hci.h"
#include "hci_state.h"
#include "injmessage.h"
#include "l2cap.h"
#include "syscalls.h"
#include "utils.h"
#include "wiimote.h"

/* Channel bookkeeping */

static inline u16 generate_l2cap_channel_id(void)
{
    /* "Identifiers from 0x0001 to 0x003F are reserved" */
    static u16 starting_id = 0x40;
    return starting_id++;
}

static inline bool l2cap_channel_is_accepted(const l2cap_channel_info_t *info)
{
    return info->valid && (info->remote_cid != L2CAP_NULL_CID);
}

static inline bool l2cap_channel_is_is_remote_configured(const l2cap_channel_info_t *info)
{
    return info->valid && (info->remote_mtu != 0);
}

static inline bool l2cap_channel_is_complete(const l2cap_channel_info_t *info)
{
    return info->valid && l2cap_channel_is_accepted(info) &&
           l2cap_channel_is_is_remote_configured(info) &&
           (info->state == L2CAP_CHANNEL_STATE_COMPLETE);
}

static l2cap_channel_info_t *get_channel_info(fake_wiimote_t *dev, u16 local_cid)
{
    if (dev->psm_sdp_chn.valid && (local_cid == dev->psm_sdp_chn.local_cid)) {
        return &dev->psm_sdp_chn;
    } else if (dev->psm_hid_cntl_chn.valid && (local_cid == dev->psm_hid_cntl_chn.local_cid)) {
        return &dev->psm_hid_cntl_chn;
    } else if (dev->psm_hid_intr_chn.valid && (local_cid == dev->psm_hid_intr_chn.local_cid)) {
        return &dev->psm_hid_intr_chn;
    }
    return NULL;
}

static void l2cap_channel_info_setup(l2cap_channel_info_t *info, u16 psm, u16 local_cid)
{
    info->psm = psm;
    info->state = L2CAP_CHANNEL_STATE_INACTIVE;
    info->local_cid = local_cid;
    info->remote_cid = L2CAP_NULL_CID;
    info->remote_mtu = 0;
    info->valid = true;
}

/* HID reports */

static int send_hid_data(u16 hci_con_handle, u16 dcid, u8 hid_type, const void *data, u32 size)
{
    u8 buf[WIIMOTE_MAX_PAYLOAD];
    assert(size <= (WIIMOTE_MAX_PAYLOAD - 1));
    buf[0] = hid_type;
    memcpy(&buf[1], data, size);
    return inject_l2cap_packet(hci_con_handle, dcid, buf, size + 1);
}

static inline int send_hid_input_report(u16 hci_con_handle, u16 dcid, u8 report_id,
                                        const void *data, u32 size)
{
    u8 buf[WIIMOTE_MAX_PAYLOAD - 1];
    assert(size <= (WIIMOTE_MAX_PAYLOAD - 2));
    buf[0] = report_id;
    memcpy(&buf[1], data, size);
    return send_hid_data(hci_con_handle, dcid, (HID_TYPE_DATA << 4) | HID_PARAM_INPUT, buf,
                         size + 1);
}

static int wiimote_send_ack(const fake_wiimote_t *wiimote, u8 rpt_id, u8 error_code)
{
    struct wiimote_input_report_ack_t ack;
    ack.buttons = wiimote->buttons;
    ack.rpt_id = rpt_id;
    ack.error_code = error_code;
    return send_hid_input_report(wiimote->hci_con_handle, wiimote->psm_hid_intr_chn.remote_cid,
                                 INPUT_REPORT_ID_ACK, &ack, sizeof(ack));
}

static int wiimote_send_input_report_status(const fake_wiimote_t *wiimote)
{
    struct wiimote_input_report_status_t status;
    status.buttons = wiimote->buttons;
    status.leds = wiimote->status.leds;
    status.ir = wiimote->status.ir;
    status.speaker = wiimote->status.speaker;
    status.extension = wiimote->cur_extension != WIIMOTE_EXT_NONE;
    status.battery_low = 0;
    status.battery = 0xFF;
    return send_hid_input_report(wiimote->hci_con_handle, wiimote->psm_hid_intr_chn.remote_cid,
                                 INPUT_REPORT_ID_STATUS, &status, sizeof(status));
}

/* Disconnection helper functions */

static inline int disconnect_l2cap_channel(u16 hci_con_handle, l2cap_channel_info_t *info)
{
    int ret;
    ret = inject_l2cap_disconnect_req(hci_con_handle, info->remote_cid, info->local_cid);
    info->valid = false;
    return ret;
}

/* Init state */

static inline u8 calculate_calibration_data_checksum(const u8 *data, u8 size)
{
    u8 sum = 0x55;

    for (u8 i = 0; i < size; i++)
        sum += data[i];

    return sum;
}

static void eeprom_init(union wiimote_usable_eeprom_data_t *eeprom)
{
    u8 ir_checksum, accel_checksum;
    memset(eeprom->data, 0, sizeof(eeprom->data));

    static const u8 ir_calibration[10] = {
        /* Point 1 */
        IR_LOW_X & 0xFF,
        IR_LOW_Y & 0xFF,
        /* Mix */
        ((IR_LOW_Y & 0x300) >> 2) | ((IR_LOW_X & 0x300) >> 4) | ((IR_LOW_Y & 0x300) >> 6) |
            ((IR_HIGH_X & 0x300) >> 8),
        /* Point 2 */
        IR_HIGH_X & 0xFF,
        IR_LOW_Y & 0xFF,
        /* Point 3 */
        IR_HIGH_X & 0xFF,
        IR_HIGH_Y & 0xFF,
        /* Mix */
        ((IR_HIGH_Y & 0x300) >> 2) | ((IR_HIGH_X & 0x300) >> 4) | ((IR_HIGH_Y & 0x300) >> 6) |
            ((IR_LOW_X & 0x300) >> 8),
        /* Point 4 */
        IR_LOW_X & 0xFF,
        IR_HIGH_Y & 0xFF,
    };

    ir_checksum = calculate_calibration_data_checksum(ir_calibration, sizeof(ir_calibration));
    /* Copy to IR calibration data 1 */
    memcpy(eeprom->ir_calibration_1, ir_calibration, sizeof(ir_calibration));
    eeprom->ir_calibration_1[sizeof(eeprom->ir_calibration_1) - 1] = ir_checksum;
    /* Copy to IR calibration data 2 */
    memcpy(eeprom->ir_calibration_2, ir_calibration, sizeof(ir_calibration));
    eeprom->ir_calibration_2[sizeof(eeprom->ir_calibration_2) - 1] = ir_checksum;

    static const u8 accel_calibration[9] = {
        ACCEL_ZERO_G >> 2,
        ACCEL_ZERO_G >> 2,
        ACCEL_ZERO_G >> 2,
        ((ACCEL_ZERO_G & 3) << 4) | ((ACCEL_ZERO_G & 3) << 2) | (ACCEL_ZERO_G & 3),
        ACCEL_ONE_G >> 2,
        ACCEL_ONE_G >> 2,
        ACCEL_ONE_G >> 2,
        ((ACCEL_ONE_G & 3) << 4) | ((ACCEL_ONE_G & 3) << 2) | (ACCEL_ONE_G & 3),
        0, /* Motor + volume */
    };

    accel_checksum =
        calculate_calibration_data_checksum(accel_calibration, sizeof(accel_calibration));
    /* Copy to accelerometer calibration data 1 */
    memcpy(eeprom->accel_calibration_1, accel_calibration, sizeof(accel_calibration));
    eeprom->accel_calibration_1[sizeof(eeprom->accel_calibration_1) - 1] = accel_checksum;
    /* Copy to accelerometer calibration data 2 */
    memcpy(eeprom->accel_calibration_2, accel_calibration, sizeof(accel_calibration));
    eeprom->accel_calibration_2[sizeof(eeprom->accel_calibration_2) - 1] = accel_checksum;
}

void fake_wiimote_init(fake_wiimote_t *wiimote, const bdaddr_t *bdaddr)
{
    wiimote->active = false;
    /* We can set it now, since it's permanent */
    bacpy(&wiimote->bdaddr, bdaddr);
}

static inline void fake_wiimote_reset_extension_state(fake_wiimote_t *wiimote)
{
    union wiimote_extension_data_t ext;
    u8 *ext_controller_data = wiimote->extension_regs.controller_data;
    const u8 *id_code = NULL;

    memset(&wiimote->extension_regs, 0, sizeof(wiimote->extension_regs));
    memset(&wiimote->extension_key, 0, sizeof(wiimote->extension_key));
    wiimote->extension_key_dirty = true;

    switch (wiimote->cur_extension) {
    case WIIMOTE_EXT_NUNCHUK:
        id_code = EXT_ID_CODE_NUNCHUNK;
        break;
    case WIIMOTE_EXT_CLASSIC:
        id_code = EXP_ID_CODE_CLASSIC_CONTROLLER;
        break;
    case WIIMOTE_EXT_CLASSIC_WIIU_PRO:
        id_code = EXP_ID_CODE_CLASSIC_WIIU_PRO;
        break;
    case WIIMOTE_EXT_GUITAR:
        id_code = EXP_ID_CODE_GUITAR;
        break;
    case WIIMOTE_EXT_MOTION_PLUS:
        id_code = EXP_ID_CODE_MOTION_PLUS;
        break;
    default:
        break;
    }

    if (id_code) {
        memcpy(wiimote->extension_regs.identifier, id_code,
               sizeof(wiimote->extension_regs.identifier));
    }

    /* Reset extension controller state to defaults */
    if (wiimote->cur_extension == WIIMOTE_EXT_NUNCHUK) {
        u8 analog_axis[BM_NUNCHUK_ANALOG_AXIS__NUM];

        for (int i = 0; i < ARRAY_SIZE(analog_axis); i++)
            analog_axis[i] = 0x80;

        bm_nunchuk_format(&ext.nunchuk, 0, analog_axis, 0, 0, 0);
        memcpy(ext_controller_data, &ext.nunchuk, sizeof(ext.nunchuk));
    } else if (wiimote->cur_extension == WIIMOTE_EXT_CLASSIC) {
        u8 analog_axis[BM_CLASSIC_ANALOG_AXIS__NUM];

        for (int i = 0; i < ARRAY_SIZE(analog_axis); i++)
            analog_axis[i] = 0x80;

        bm_classic_format(&ext.classic, 0, analog_axis);
        memcpy(ext_controller_data, &ext.classic, sizeof(ext.classic));
    }
}

void fake_wiimote_init_state(fake_wiimote_t *wiimote, input_device_t *input_device)
{
    wiimote->baseband_state = BASEBAND_STATE_REQUEST_CONNECTION;
    wiimote->host_initiated = false;
    wiimote->setup_ticks = 0;
    wiimote->acl_state = L2CAP_CHANNEL_STATE_INACTIVE;
    wiimote->psm_sdp_chn.valid = false;
    wiimote->psm_hid_cntl_chn.valid = false;
    wiimote->psm_hid_intr_chn.valid = false;
    wiimote->num_completed_acl_data_packets = 0;
    wiimote->input_device = input_device;
    wiimote->status.leds = 0;
    wiimote->status.ir = 0;
    wiimote->status.speaker = 0;
    wiimote->buttons = 0;
    wiimote->input_dirty = false;
    wiimote->acc_x = ACCEL_ZERO_G;
    wiimote->acc_y = ACCEL_ZERO_G;
    wiimote->acc_z = ACCEL_ONE_G;
    wiimote->rumble_on = false;
    memset(wiimote->speaker_regs, 0, sizeof(wiimote->speaker_regs));
    wiimote->speaker_muted = false;
    wiimote->speaker_playing = false;
    memset(&wiimote->ir_regs, 0, sizeof(wiimote->ir_regs));
    wiimote->ir_valid_dots = 0;
    wiimote->cur_extension = WIIMOTE_EXT_NONE;
    wiimote->new_extension = WIIMOTE_EXT_NONE;
    /* (After cur_extension: not the previous connection's extension) */
    fake_wiimote_reset_extension_state(wiimote);
    eeprom_init(&wiimote->eeprom);
    wiimote->read_request.size = 0;
    wiimote->reporting_mode = INPUT_REPORT_ID_BTN;
    wiimote->reporting_continuous = false;
}

void fake_wiimote_handle_hci_cmd_accept_con(fake_wiimote_t *wiimote, u8 role)
{
    int ret;

    /* Connection accepted to our fake wiimote */
    LOG_DEBUG("Connection accepted to a Fake Wiimote!\n");

    /* The Accept_Connection_Request command will cause the Command Status
       event to be sent from the Host Controller when the Host Controller
       begins setting up the connection */
    ret = inject_hci_event_command_status(HCI_CMD_ACCEPT_CON);
    /* (A failed injection is logged as one: going on beats stopping Bluetooth) */
    (void)ret;

    wiimote->baseband_state = BASEBAND_STATE_COMPLETE;
    wiimote->hci_con_handle = hci_con_handle_virt_alloc();
    wiimote->setup_ticks = 0;
    LOG_DEBUG("Fake Wiimote got HCI con_handle: 0x%x\n", wiimote->hci_con_handle);
    dbglog(DL_FAKE_ACCEPT, wiimote->bdaddr.b[5] - 0xD0, wiimote->hci_con_handle, 0);

    /* We can start the ACL (L2CAP) linking now */
    wiimote->acl_state = ACL_STATE_LINKING;

    if (role == HCI_ROLE_MASTER) {
        ret = inject_hci_event_role_change(&wiimote->bdaddr, HCI_ROLE_MASTER);
        (void)ret;
    }

    /* In addition, when the Link Manager determines the connection is established,
     * the Host Controllers on both Bluetooth devices that form the connection
     * will send a Connection Complete event to each Host */
    ret = inject_hci_event_con_compl(&wiimote->bdaddr, wiimote->hci_con_handle, 0);
    (void)ret;

    LOG_DEBUG("Connection complete sent, starting ACL linking!\n");
}

void fake_wiimote_release_input_device(fake_wiimote_t *wiimote)
{
    wiimote->input_device = NULL;
}

void fake_wiimote_handle_hci_cmd_create_con(fake_wiimote_t *wiimote)
{
    /* As a controller does: Command Status, then Connection Complete. The
     * stack opens the channels (SDP, then HID control and interrupt). */
    inject_hci_event_command_status(HCI_CMD_CREATE_CON);
    wiimote->baseband_state = BASEBAND_STATE_COMPLETE;
    wiimote->hci_con_handle = hci_con_handle_virt_alloc();
    wiimote->host_initiated = true;
    wiimote->acl_state = ACL_STATE_LINKING;
    wiimote->setup_ticks = 0;
    dbglog(DL_FAKE_HOST_CON, wiimote->bdaddr.b[5] - 0xD0, wiimote->hci_con_handle, 0);
    inject_hci_event_con_compl(&wiimote->bdaddr, wiimote->hci_con_handle, 0);
}

int fake_wiimote_disconnect(fake_wiimote_t *wiimote)
{
    int ret = 0;

    wiimote->active = false;
    dbglog(DL_FAKE_DISC, wiimote->bdaddr.b[5] - 0xD0, wiimote->baseband_state, 0);

    /* Unassign the currently assigned input device (if any) */
    if (wiimote->input_device)
        input_device_release_wiimote(wiimote->input_device);

    /* Does a real Wiimote gracefully disconnect l2cap channels first?
       Not doing that doesn't seem to break anything. */
    if (wiimote->baseband_state == BASEBAND_STATE_COMPLETE) {
        ret = inject_hci_event_discon_compl(wiimote->hci_con_handle, 0,
                                            0x13 /* User Ended Connection */);
    }

    return ret;
}

void fake_wiimote_set_extension(fake_wiimote_t *wiimote, enum wiimote_ext_e ext)
{
    wiimote->new_extension = ext;
}

void fake_wiimote_report_input(fake_wiimote_t *wiimote, u16 buttons)
{
    bool btn_changed = (wiimote->buttons ^ buttons) != 0;

    if (btn_changed) {
        wiimote->buttons = buttons;
        wiimote->input_dirty = true;
    }
}

void fake_wiimote_report_accelerometer(fake_wiimote_t *wiimote, u16 acc_x, u16 acc_y, u16 acc_z)
{
    acc_x &= 0x3FF;
    acc_y &= 0x3FF;
    acc_z &= 0x3FF;
    if (acc_x == wiimote->acc_x && acc_y == wiimote->acc_y && acc_z == wiimote->acc_z)
        return;
    wiimote->acc_x = acc_x;
    wiimote->acc_y = acc_y;
    wiimote->acc_z = acc_z;
    /* Motion is new data, as a button press is: a game that asked for reports
     * only on change (not continuous) must get it too, or a shake with no
     * button pressed never reaches it. A real Wiimote's accelerometer changes
     * all the time, so it reports all the time in that mode as well. */
    if (input_report_acc_size(wiimote->reporting_mode))
        wiimote->input_dirty = true;
}

bool fake_wiimote_wants_ir(const fake_wiimote_t *wiimote)
{
    return wiimote->status.ir && input_report_ir_size(wiimote->reporting_mode) > 0;
}

bool fake_wiimote_reporting(const fake_wiimote_t *wiimote)
{
    return wiimote->reporting_mode != INPUT_REPORT_ID_REPORT_DISABLED;
}

void fake_wiimote_report_ir_dots(fake_wiimote_t *wiimote,
                                 struct ir_dot_t ir_dots[static IR_MAX_DOTS])
{
    u8 *ir_data = wiimote->ir_regs.camera_data;

    switch (wiimote->ir_regs.mode) {
    case IR_MODE_BASIC:
        ir_data[0] = ir_dots[0].x & 0xFF;
        ir_data[1] = ir_dots[0].y & 0xFF;
        ir_data[2] = (((ir_dots[0].y >> 8) & 3) << 6) | (((ir_dots[0].x >> 8) & 3) << 4) |
                     (((ir_dots[1].y >> 8) & 3) << 2) | ((ir_dots[1].x >> 8) & 3);
        ir_data[3] = ir_dots[1].x & 0xFF;
        ir_data[4] = ir_dots[1].y & 0xFF;
        ir_data[5] = 0xFF;
        ir_data[6] = 0xFF;
        ir_data[7] = 0xFF;
        ir_data[8] = 0xFF;
        ir_data[9] = 0xFF;
        break;
    case IR_MODE_EXTENDED:
        ir_data[0] = ir_dots[0].x & 0xFF;
        ir_data[1] = ir_dots[0].y & 0xFF;
        ir_data[2] = ((ir_dots[0].y & 0x300) >> 2) | ((ir_dots[0].x & 0x300) >> 4) | IR_DOT_SIZE;
        ir_data[3] = ir_dots[1].x & 0xFF;
        ir_data[4] = ir_dots[1].y & 0xFF;
        ir_data[5] = ((ir_dots[1].y & 0x300) >> 2) | ((ir_dots[1].x & 0x300) >> 4) | IR_DOT_SIZE;
        ir_data[6] = 0xFF;
        ir_data[7] = 0xFF;
        ir_data[8] = 0xF0;
        ir_data[9] = 0xFF;
        ir_data[10] = 0xFF;
        ir_data[11] = 0xF0;
        break;
    case IR_MODE_FULL:
        ir_data[0] = ir_dots[0].x & 0xFF;
        ir_data[1] = ir_dots[0].y & 0xFF;
        ir_data[2] = ((ir_dots[0].y & 0x300) >> 2) | ((ir_dots[0].x & 0x300) >> 4) | IR_DOT_SIZE;
        ir_data[3] = 0;
        ir_data[4] = 0x7F;
        ir_data[5] = 0;
        ir_data[6] = 0x7F;
        ir_data[7] = 0;
        ir_data[8] = 0xFF;
        ir_data[9] = ir_dots[1].x & 0xFF;
        ir_data[10] = ir_dots[1].y & 0xFF;
        ir_data[11] = ((ir_dots[1].y & 0x300) >> 2) | ((ir_dots[1].x & 0x300) >> 4) | IR_DOT_SIZE;
        ir_data[12] = 0;
        ir_data[13] = 0x7F;
        ir_data[14] = 0;
        ir_data[15] = 0x7F;
        ir_data[16] = 0;
        ir_data[17] = 0xFF;
        memset(&ir_data[18], 0xFF, 2 * 9);
        break;
    default:
        /* This seems to be fairly common, 0xff data is sent in this case */
        memset(ir_data, 0xFF, sizeof(wiimote->ir_regs.camera_data));
        break;
    }
}

void fake_wiimote_report_input_ext(fake_wiimote_t *wiimote, u16 buttons, const void *ext_data,
                                   u8 ext_size)
{
    u8 *ext_controller_data = wiimote->extension_regs.controller_data;
    bool btn_changed = (wiimote->buttons ^ buttons) != 0;
    int ext_cmp = memmismatch(ext_controller_data, ext_data, ext_size);

    if (btn_changed || (ext_cmp != ext_size)) {
        wiimote->buttons = buttons;
        /* If there are changes to the extension bytes, copy them */
        if (ext_cmp != ext_size)
            memcpy(ext_controller_data + ext_cmp, ext_data + ext_cmp, ext_size - ext_cmp);
        wiimote->input_dirty = true;
    }
}

static inline bool ir_camera_read_data(fake_wiimote_t *wiimote, void *dst, u16 address, u16 size)
{
    if (address + size > sizeof(wiimote->ir_regs))
        return false;

    /* Copy the requested data from the IR camera registers */
    memcpy(dst, (u8 *)&wiimote->ir_regs + address, size);

    return true;
}

static inline bool ir_camera_write_data(fake_wiimote_t *wiimote, const void *src, u16 address,
                                        u16 size)
{
    if (address + size > sizeof(wiimote->ir_regs))
        return false;

    /* Copy the requested data to the IR camera registers */
    memcpy((u8 *)&wiimote->ir_regs + address, src, size);

    return true;
}

/* Speaker */

static void speaker_reset_decoder(fake_wiimote_t *wiimote)
{
    wiimote->adpcm_predictor = 0;
    wiimote->adpcm_step = 127;
}

/* Tell the input device when the speaker starts or stops playing */
static void speaker_update(fake_wiimote_t *wiimote)
{
    bool playing = wiimote->status.speaker && !wiimote->speaker_muted;

    if (playing != wiimote->speaker_playing && wiimote->input_device) {
        wiimote->speaker_playing = playing;
        input_device_set_speaker(wiimote->input_device, playing);
    }
}

static void speaker_log(const fake_wiimote_t *wiimote)
{
    dbglog(DL_FAKE_SPEAKER, wiimote->bdaddr.b[5] - 0xD0,
           wiimote->status.speaker | (wiimote->speaker_muted << 1),
           wiimote->speaker_regs[SPEAKER_REG_FORMAT] << 8 | wiimote->speaker_regs[SPEAKER_REG_VOLUME]);
}

static bool speaker_access(fake_wiimote_t *wiimote, void *dst, const void *src, u16 address,
                           u16 size)
{
    if (address + size > sizeof(wiimote->speaker_regs))
        return false;
    if (dst) {
        memcpy(dst, wiimote->speaker_regs + address, size);
        return true;
    }
    memcpy(wiimote->speaker_regs + address, src, size);
    /* Starting to play (after its configuration) */
    if (address <= SPEAKER_REG_PLAY && address + size > SPEAKER_REG_PLAY)
        speaker_reset_decoder(wiimote);
    return true;
}

static s32 clamp_s16(s32 v)
{
    return v > 32767 ? 32767 : v < -32768 ? -32768 : v;
}

/* Report 0x18: up to 20 bytes of samples, 4-bit Yamaha ADPCM (decoded as
 * Dolphin and FFmpeg do) or 8-bit PCM, at the configured rate and volume */
static void speaker_data(fake_wiimote_t *wiimote, const u8 *data, u16 size)
{
    static const u16 adpcm_scale[8] = { 230, 230, 230, 230, 307, 409, 512, 614 };
    s16 samples[2 * SPEAKER_DATA_MAX];
    const u8 *regs = wiimote->speaker_regs;
    u32 divider = regs[SPEAKER_REG_RATE] | (regs[SPEAKER_REG_RATE + 1] << 8);
    s32 volume = regs[SPEAKER_REG_VOLUME];
    bool pcm = regs[SPEAKER_REG_FORMAT] == SPEAKER_FORMAT_PCM;
    int len = MIN2(data[0] >> 3, MIN2(SPEAKER_DATA_MAX, size - 1)), n = 0;

    if (!wiimote->speaker_playing || !divider)
        return;
    for (int i = 0; i < len; i++) {
        u8 b = data[1 + i];
        if (pcm) {
            /* (As a fraction of SPEAKER_PCM_MAX_VOLUME, of 256 times the sample) */
            samples[n++] = (s8)b * volume;
            continue;
        }
        for (int k = 0; k < 2; k++) {
            u8 nibble = k ? b & 0xF : b >> 4;
            s32 diff = 2 * (nibble & 7) + 1;
            s32 step = wiimote->adpcm_step;
            wiimote->adpcm_predictor =
                clamp_s16(wiimote->adpcm_predictor + (step * (nibble & 8 ? -diff : diff)) / 8);
            step = (step * adpcm_scale[nibble & 7]) >> 8;
            wiimote->adpcm_step = step < 127 ? 127 : step > 24576 ? 24576 : step;
            /* (As a fraction of SPEAKER_ADPCM_MAX_VOLUME) */
            samples[n++] = clamp_s16((wiimote->adpcm_predictor * volume) >> 7);
        }
    }
    input_device_speaker_data(wiimote->input_device, samples, n,
                              (pcm ? SPEAKER_PCM_DIVIDEND : SPEAKER_ADPCM_DIVIDEND) / divider);
}

static bool extension_read_data(fake_wiimote_t *wiimote, void *dst, u16 address, u16 size)
{
    if (address + size > sizeof(wiimote->extension_regs))
        return false;

    /* Copy the requested data from the extension registers */
    memcpy(dst, (u8 *)&wiimote->extension_regs + address, size);

    /* Encrypt data read from extension registers (if necessary) */
    if (wiimote->extension_regs.encryption == ENCRYPTION_ENABLED) {
        if (wiimote->extension_key_dirty) {
            wiimote_crypto_generate_key_from_extension_key_data(
                &wiimote->extension_key, wiimote->extension_regs.encryption_key_data);
            wiimote->extension_key_dirty = false;
        }
        wiimote_crypto_encrypt(dst, &wiimote->extension_key, address, size);
    }

    return true;
}

static bool extension_write_data(fake_wiimote_t *wiimote, const void *src, u16 address, u16 size)
{
    if (address + size > sizeof(wiimote->extension_regs))
        return false;

    if ((address + size > ENCRYPTION_KEY_DATA_BEGIN) && (address < ENCRYPTION_KEY_DATA_END)) {
        /* We just run the key generation on all writes to the key area */
        wiimote->extension_key_dirty = true;
    }

    /* Copy the requested data to the extension registers */
    memcpy((u8 *)&wiimote->extension_regs + address, src, size);
    return true;
}

static bool fake_wiimote_process_read_request(fake_wiimote_t *wiimote)
{
    struct wiimote_input_report_read_data_t reply;
    u8 error = ERROR_CODE_SUCCESS;
    u16 address, read_size = MIN2(16, wiimote->read_request.size);

    if (read_size == 0)
        return false;

    address = wiimote->read_request.address;
    memset(&reply.data, 0, sizeof(reply.data));

    switch (wiimote->read_request.space) {
    case ADDRESS_SPACE_EEPROM:
        if (address + wiimote->read_request.size > EEPROM_FREE_SIZE)
            error = ERROR_CODE_INVALID_ADDRESS;
        else
            memcpy(reply.data, &wiimote->eeprom.data[address], read_size);
        break;
    case ADDRESS_SPACE_I2C_BUS:
    case ADDRESS_SPACE_I2C_BUS_ALT:
        /* Attempting to access the EEPROM directly over i2c results in error 8 */
        if (wiimote->read_request.slave_address == EEPROM_I2C_ADDR) {
            error = ERROR_CODE_INVALID_ADDRESS;
        } else if (wiimote->read_request.slave_address == EXTENSION_I2C_ADDR) {
            if (!extension_read_data(wiimote, reply.data, address, read_size))
                error = ERROR_CODE_NACK;
        } else if (wiimote->read_request.slave_address == CAMERA_I2C_ADDR) {
            if (!ir_camera_read_data(wiimote, reply.data, address, read_size))
                error = ERROR_CODE_NACK;
        } else if (wiimote->read_request.slave_address == SPEAKER_I2C_ADDR) {
            if (!speaker_access(wiimote, reply.data, NULL, address, read_size))
                error = ERROR_CODE_NACK;
        }
        break;
    default:
        error = ERROR_CODE_INVALID_SPACE;
        break;
    }

    /* Stop processing request on read error */
    if (error != ERROR_CODE_SUCCESS) {
        wiimote->read_request.size = 0;
        /* Real wiimote seems to set size to max value on read errors */
        read_size = 16;
    } else {
        wiimote->read_request.address += read_size;
        wiimote->read_request.size -= read_size;
    }

    reply.buttons = wiimote->buttons;
    reply.size_minus_one = read_size - 1;
    reply.error = error;
    reply.address = address;
    send_hid_input_report(wiimote->hci_con_handle, wiimote->psm_hid_intr_chn.remote_cid,
                          INPUT_REPORT_ID_READ_DATA_REPLY, &reply, sizeof(reply));
    return true;
}

static void fake_wiimote_process_write_request(fake_wiimote_t *wiimote,
                                               struct wiimote_output_report_write_data_t *write)
{
    u8 error = ERROR_CODE_SUCCESS;

    if (write->size == 0 || write->size > 16) {
        /* A real wiimote silently ignores such a request */
        return;
    }

    switch (write->space) {
    case ADDRESS_SPACE_EEPROM:
        if (write->address + write->size > EEPROM_FREE_SIZE)
            error = ERROR_CODE_INVALID_ADDRESS;
        else
            memcpy(&wiimote->eeprom.data[write->address], write->data, write->size);
        break;
    case ADDRESS_SPACE_I2C_BUS:
    case ADDRESS_SPACE_I2C_BUS_ALT:
        /* Attempting to access the EEPROM directly over i2c results in error 8 */
        if (write->slave_address == EEPROM_I2C_ADDR) {
            error = ERROR_CODE_INVALID_ADDRESS;
        } else if (write->slave_address == EXTENSION_I2C_ADDR) {
            if (!extension_write_data(wiimote, write->data, write->address, write->size))
                error = ERROR_CODE_NACK;
        } else if (write->slave_address == CAMERA_I2C_ADDR) {
            if (!ir_camera_write_data(wiimote, write->data, write->address, write->size))
                error = ERROR_CODE_NACK;
        } else if (write->slave_address == SPEAKER_I2C_ADDR) {
            if (!speaker_access(wiimote, NULL, write->data, write->address, write->size))
                error = ERROR_CODE_NACK;
        }
        break;
    default:
        error = ERROR_CODE_INVALID_SPACE;
        break;
    }

    /* Real wiimotes seem to always ACK data writes */
    wiimote_send_ack(wiimote, OUTPUT_REPORT_ID_WRITE_DATA, error);
}

static inline bool fake_wiimote_process_extension_change(fake_wiimote_t *wiimote)
{
    if (wiimote->new_extension == wiimote->cur_extension)
        return false;

    /* Following a connection or disconnection event on the Extension Port, data reporting
     * is disabled and the Data Reporting Mode must be reset before new data can arrive */
    wiimote->reporting_mode = INPUT_REPORT_ID_REPORT_DISABLED;

    if (wiimote->cur_extension == WIIMOTE_EXT_NONE) {
        /* Extension connect */
        wiimote->cur_extension = wiimote->new_extension;
    } else {
        /* First we must detach the current extension.
           The next call will change to the new extension if needed. */
        wiimote->cur_extension = WIIMOTE_EXT_NONE;
    }

    fake_wiimote_reset_extension_state(wiimote);
    wiimote_send_input_report_status(wiimote);

    return true;
}

static void fake_wiimote_send_data_report(fake_wiimote_t *wiimote)
{
    u8 report_data[CONTROLLER_DATA_BYTES] ATTRIBUTE_ALIGN(4);
    u16 buttons;
    bool has_btn;
    u8 acc_size, acc_offset;
    u8 ext_size, ext_offset;
    u8 ir_size, ir_offset;
    u8 report_size;

    if (wiimote->reporting_mode == INPUT_REPORT_ID_REPORT_DISABLED) {
        /* The wiimote is in this disabled state after an extension change.
           Input reports are not sent, even on button change. */
        return;
    }

    if (wiimote->reporting_continuous || wiimote->input_dirty) {
        buttons = wiimote->buttons;
        has_btn = input_report_has_btn(wiimote->reporting_mode);
        acc_size = input_report_acc_size(wiimote->reporting_mode);
        acc_offset = input_report_acc_offset(wiimote->reporting_mode);
        ext_size = input_report_ext_size(wiimote->reporting_mode);
        ext_offset = input_report_ext_offset(wiimote->reporting_mode);
        ir_size = input_report_ir_size(wiimote->reporting_mode);
        ir_offset = input_report_ir_offset(wiimote->reporting_mode);
        report_size = (has_btn ? 2 : 0) + acc_size + ext_size + ir_size;

        if (acc_size) {
            report_data[acc_offset + 0] = (wiimote->acc_x >> 2) & 0xFF;
            report_data[acc_offset + 1] = (wiimote->acc_y >> 2) & 0xFF;
            report_data[acc_offset + 2] = (wiimote->acc_z >> 2) & 0xFF;
            buttons |= ((wiimote->acc_x & 3) << 13) | ((wiimote->acc_y & 2) << 4) |
                       ((wiimote->acc_z & 2) << 5);
        }

        if (ir_size)
            memcpy(&report_data[ir_offset], wiimote->ir_regs.camera_data, ir_size);

        if (ext_size) {
            /* Takes care of encrypting the extension data if necessary */
            extension_read_data(wiimote, report_data + ext_offset, 0, ext_size);
        }

        if (has_btn)
            memcpy(report_data, &buttons, sizeof(buttons));

        send_hid_input_report(wiimote->hci_con_handle, wiimote->psm_hid_intr_chn.remote_cid,
                              wiimote->reporting_mode, report_data, report_size);

        wiimote->input_dirty = false;
    }
}

static inline void fake_wiimote_update_rumble(fake_wiimote_t *wiimote, bool rumble_on)
{
    if (rumble_on != wiimote->rumble_on) {
        wiimote->rumble_on = rumble_on;
        input_device_set_rumble(wiimote->input_device, rumble_on);
    }
}

static void check_send_config_for_new_channel(u16 hci_con_handle, l2cap_channel_info_t *info)
{
    int ret;

    if (l2cap_channel_is_accepted(info) && (info->state == L2CAP_CHANNEL_STATE_INACTIVE)) {
        ret = inject_l2cap_config_req(hci_con_handle, info->remote_cid, WII_REQUEST_MTU,
                                      L2CAP_FLUSH_TIMO_DEFAULT);
        if (ret == IOS_OK) {
            info->state = L2CAP_CHANNEL_STATE_CONFIG_PEND;
        }
    }
}

void fake_wiimote_tick(fake_wiimote_t *wiimote)
{
    int ret;

    if (wiimote->baseband_state == BASEBAND_STATE_REQUEST_CONNECTION) {
        if (hci_can_request_connection()) {
            ret = inject_hci_event_con_req(&wiimote->bdaddr, WIIMOTE_HCI_CLASS_0,
                                           WIIMOTE_HCI_CLASS_1, WIIMOTE_HCI_CLASS_2, HCI_LINK_ACL);
            /* After a connection request is visible to the controller switch to inactive */
            if (ret == IOS_OK) {
                wiimote->baseband_state = BASEBAND_STATE_INACTIVE;
                wiimote->setup_ticks = 0;
                dbglog(DL_FAKE_CONREQ, wiimote->bdaddr.b[5] - 0xD0, 0, 0);
            }
        }
    } else if (wiimote->baseband_state == BASEBAND_STATE_INACTIVE) {
        /* Nothing will happen if the stack never answers the connection request
         * (one that wasn't ready for it, say), and the input device would stay
         * stuck with this fake Wiimote. Time out as a real controller would
         * ("Connection Accept Timeout Exceeded"), and the manager tries again. */
        if (++wiimote->setup_ticks > CONREQ_TIMEOUT) {
            dbglog(DL_FAKE_TIMEOUT, wiimote->bdaddr.b[5] - 0xD0, 0, 0);
            inject_hci_event_con_compl(&wiimote->bdaddr, 0, 0x10);
            fake_wiimote_disconnect(wiimote);
        }
    } else if (wiimote->baseband_state == BASEBAND_STATE_DISCOVERABLE) {
        /* Not found, or not connected to: no longer discoverable */
        if (++wiimote->setup_ticks > DISCOVERABLE_TIMEOUT) {
            dbglog(DL_FAKE_TIMEOUT, wiimote->bdaddr.b[5] - 0xD0, 1, 0);
            fake_wiimote_disconnect(wiimote);
        }
    } else if (wiimote->baseband_state == BASEBAND_STATE_COMPLETE) {
        /* The stack may query its services (SDP) whenever it likes */
        check_send_config_for_new_channel(wiimote->hci_con_handle, &wiimote->psm_sdp_chn);

        /* "If the connection originated from the device (Wiimote) it will create
         * HID control and interrupt channels (in that order)." If it originated
         * from the host, the host does. */
        if (wiimote->acl_state == ACL_STATE_LINKING) {
            bool hid_cntl_chn_complete;

            /* The stack accepted the connection but never opened the HID
             * channels: without a timeout the input device would stay stuck
             * with this fake Wiimote (a Bluetooth DS4 lit, doing nothing).
             * Disconnect, and the manager tries again. */
            if (++wiimote->setup_ticks > LINK_TIMEOUT) {
                dbglog(DL_FAKE_LINK_TO, wiimote->bdaddr.b[5] - 0xD0, 0, 0);
                fake_wiimote_disconnect(wiimote);
                return;
            }
            hid_cntl_chn_complete = l2cap_channel_is_complete(&wiimote->psm_hid_cntl_chn);

            /* If-else-if cascade to avoid sending too many packets on the same "tick" */
            if (!wiimote->psm_hid_cntl_chn.valid) {
                if (wiimote->host_initiated)
                    return;
                u16 local_cid = generate_l2cap_channel_id();
                ret = inject_l2cap_connect_req(wiimote->hci_con_handle, L2CAP_PSM_HID_CNTL,
                                               local_cid);
                /* Not sent (logged): asked again on the next tick */
                if (ret != IOS_OK)
                    return;
                l2cap_channel_info_setup(&wiimote->psm_hid_cntl_chn, L2CAP_PSM_HID_CNTL, local_cid);
                LOG_DEBUG("Generated local CID for HID CNTL: 0x%x\n", local_cid);
            } else if (hid_cntl_chn_complete && !wiimote->psm_hid_intr_chn.valid) {
                if (wiimote->host_initiated)
                    goto send_config;
                u16 local_cid = generate_l2cap_channel_id();
                ret = inject_l2cap_connect_req(wiimote->hci_con_handle, L2CAP_PSM_HID_INTR,
                                               local_cid);
                /* Not sent (logged): asked again on the next tick */
                if (ret != IOS_OK)
                    return;
                l2cap_channel_info_setup(&wiimote->psm_hid_intr_chn, L2CAP_PSM_HID_INTR, local_cid);
                LOG_DEBUG("Generated local CID for HID INTR: 0x%x\n", local_cid);
            } else if (hid_cntl_chn_complete &&
                       l2cap_channel_is_complete(&wiimote->psm_hid_intr_chn)) {
                wiimote->acl_state = ACL_STATE_INACTIVE;
                dbglog(DL_FAKE_UP, wiimote->bdaddr.b[5] - 0xD0, 0, 0);
                /* Call resume() input device callback */
                input_device_resume(wiimote->input_device);
                return;
            }
        send_config:
            /* Send configuration for any newly connected channels. */
            check_send_config_for_new_channel(wiimote->hci_con_handle, &wiimote->psm_hid_cntl_chn);
            check_send_config_for_new_channel(wiimote->hci_con_handle, &wiimote->psm_hid_intr_chn);
        } else {
            /* Both HID ctrl and intr channels are connected (we only need intr though) */
            if (fake_wiimote_process_read_request(wiimote)) {
                /* Read requests suppress normal input reports.
                 * Don't send any other reports */
                return;
            }

            if (fake_wiimote_process_extension_change(wiimote)) {
                /* Extension port event occurred. Don't send any other reports. */
                return;
            }

            if (input_device_report_input(wiimote->input_device))
                fake_wiimote_send_data_report(wiimote);
        }
    }
}

static void handle_l2cap_config_req(fake_wiimote_t *wiimote, u8 ident, u16 dcid, u16 flags,
                                    const u8 *options, u16 options_size)
{
    l2cap_channel_info_t *info;
    l2cap_cfg_opt_t *opt;
    l2cap_cfg_opt_val_t *val;
    u32 offset = 0;
    /* If the option is not provided, configure the default. */
    u16 remote_mtu = L2CAP_MTU_DEFAULT;

    assert(flags == 0x00);

    info = get_channel_info(wiimote, dcid);
    assert(info);

    /* Read configuration options. */
    while (offset < options_size) {
        opt = (l2cap_cfg_opt_t *)&options[offset];
        offset += sizeof(l2cap_cfg_opt_t);
        val = (l2cap_cfg_opt_val_t *)&options[offset];

        switch (opt->type) {
        case L2CAP_OPT_MTU:
            assert(opt->length == L2CAP_OPT_MTU_SIZE);
            remote_mtu = le16toh(val->mtu);
            LOG_DEBUG("      MTU configured to: 0x%x\n", remote_mtu);
            break;
        /* We don't care what the flush timeout is. Our packets are not dropped. */
        case L2CAP_OPT_FLUSH_TIMO:
            assert(opt->length == L2CAP_OPT_FLUSH_TIMO_SIZE);
            LOG_DEBUG("      Flush timeout configured to 0x%x\n", val->flush_timo);
            break;
        default:
            LOG_DEBUG("      Unknown Option: 0x%02x", opt->type);
            break;
        }

        offset += opt->length;
    }

    /* Set the configured MTU */
    info->remote_mtu = remote_mtu;

    /* Send Respone (with the same options as received) */
    inject_l2cap_config_rsp(wiimote->hci_con_handle, info->remote_cid, ident, options,
                            options_size);
}

static void handle_l2cap_signal_channel(fake_wiimote_t *wiimote, u8 code, u8 ident,
                                        const void *payload, u16 size)
{
    l2cap_channel_info_t *info;

    LOG_DEBUG("  signal channel: code: 0x%x, ident: 0x%x\n", code, ident);

    switch (code) {
    case L2CAP_CONNECT_REQ: {
        const l2cap_con_req_cp *req = payload;
        u16 psm = le16toh(req->psm);
        u16 scid = le16toh(req->scid);
        u16 result = L2CAP_SUCCESS;
        LOG_DEBUG("  L2CAP_CONNECT_REQ: psm: 0x%x, scid: 0x%x\n", psm, scid);

        /* The host opens a channel (it connected to us) */
        if (psm == L2CAP_PSM_SDP)
            info = &wiimote->psm_sdp_chn;
        else if (psm == L2CAP_PSM_HID_CNTL)
            info = &wiimote->psm_hid_cntl_chn;
        else if (psm == L2CAP_PSM_HID_INTR)
            info = &wiimote->psm_hid_intr_chn;
        else
            info = NULL;

        if (!info) {
            result = L2CAP_PSM_NOT_SUPPORTED;
        } else if (info->valid) {
            /* A real Wii Remote refuses a second channel with the same PSM */
            result = L2CAP_NO_RESOURCES;
            info = NULL;
        } else {
            l2cap_channel_info_setup(info, psm, generate_l2cap_channel_id());
            info->remote_cid = scid;
        }
        dbglog(DL_FAKE_L2CAP_IN, wiimote->bdaddr.b[5] - 0xD0, psm, result);
        /* Our Configuration Request follows, from the tick */
        inject_l2cap_connect_rsp(wiimote->hci_con_handle, ident, info ? info->local_cid : 0, scid,
                                 result);
        break;
    }
    case L2CAP_CONNECT_RSP: {
        const l2cap_con_rsp_cp *rsp = payload;
        u16 dcid = le16toh(rsp->dcid);
        u16 scid = le16toh(rsp->scid);
        u16 result = le16toh(rsp->result);
        u16 status = le16toh(rsp->status);
        LOG_DEBUG("  L2CAP_CONNECT_RSP: dcid: 0x%x, scid: 0x%x, result: 0x%x, status: 0x%x\n", dcid,
                  scid, result, status);

        /* libogc/master/lwbt/l2cap.c#L318 sets it to the "dcid" and not to
         * the "result" field (and scid to 0)... */
        if ((result != L2CAP_SUCCESS) || ((dcid == L2CAP_PSM_NOT_SUPPORTED) && (scid == 0))) {
            fake_wiimote_disconnect(wiimote);
            break;
        }

        assert(status == L2CAP_NO_INFO);
        info = get_channel_info(wiimote, scid);
        assert(info);

        /* Save endpoint's Destination CID  */
        info->remote_cid = dcid;
        break;
    }
    case L2CAP_CONFIG_REQ: {
        const l2cap_cfg_req_cp *rsp = payload;
        u16 dcid = le16toh(rsp->dcid);
        u16 flags = le16toh(rsp->flags);
        const void *options = (const void *)((u8 *)rsp + sizeof(l2cap_cfg_req_cp));
        UNUSED(flags);

        LOG_DEBUG("  L2CAP_CONFIG_REQ: dcid: 0x%x, flags: 0x%x\n", dcid, flags);
        handle_l2cap_config_req(wiimote, ident, dcid, flags, options,
                                size - sizeof(l2cap_cfg_req_cp));
        break;
    }
    case L2CAP_CONFIG_RSP: {
        const l2cap_cfg_rsp_cp *rsp = payload;
        u16 scid = le16toh(rsp->scid);
        u16 flags = le16toh(rsp->flags);
        u16 result = le16toh(rsp->result);
        UNUSED(flags);
        LOG_DEBUG("  L2CAP_CONFIG_RSP: scid: 0x%x, flags: 0x%x, result: 0x%x\n", scid, flags,
                  result);

        assert(result == L2CAP_SUCCESS);
        info = get_channel_info(wiimote, scid);
        assert(info);

        /* Mark channel as complete!  */
        info->state = L2CAP_CHANNEL_STATE_COMPLETE;
        break;
    }
    case L2CAP_DISCONNECT_REQ: {
        const l2cap_discon_req_cp *req = payload;
        u16 dcid = le16toh(req->dcid);
        u16 scid = le16toh(req->scid);
        LOG_DEBUG("  L2CAP_DISCONNECT_REQ: dcid: 0x%x, scid: 0x%x\n", dcid, scid);

        info = get_channel_info(wiimote, dcid);
        if (info)
            info->valid = false;

        /* Send disconnect response */
        inject_l2cap_disconnect_rsp(wiimote->hci_con_handle, ident, dcid, scid);
        break;
    }
    }
}

static void handle_l2cap_signal_channel_request(fake_wiimote_t *wiimote, const void *data,
                                                u16 length)
{
    const l2cap_cmd_hdr_t *cmd_hdr;
    const void *cmd_payload;
    u16 cmd_len;

    while (length >= sizeof(l2cap_cmd_hdr_t)) {
        cmd_hdr = (const void *)data;
        cmd_len = le16toh(cmd_hdr->length);
        cmd_payload = (const void *)((u8 *)data + sizeof(*cmd_hdr));

        handle_l2cap_signal_channel(wiimote, cmd_hdr->code, cmd_hdr->ident, cmd_payload, cmd_len);

        data += sizeof(l2cap_cmd_hdr_t) + cmd_len;
        length -= sizeof(l2cap_cmd_hdr_t) + cmd_len;
    }
}

static void handle_hid_intr_data_output(fake_wiimote_t *wiimote, const u8 *data, u16 size)
{
    LOG_DEBUG("handle_hid_intr_data_output: size: 0x%" PRIx16 "\n", size);

    /* Every output report has its ID and at least one byte (with the rumble bit) */
    if (size < 2)
        return;

    /* Setting the LSB (bit 0) of the first byte of any output report
     * will activate the rumble motor, and unsetting it will deactivate it */
    fake_wiimote_update_rumble(wiimote, data[1] & 1);

    switch (data[0]) {
    case OUTPUT_REPORT_ID_RUMBLE:
        /* No need to do anything, just containg the rumble bit */
        break;
    case OUTPUT_REPORT_ID_LED: {
        struct wiimote_output_report_led_t *led = (void *)&data[1];
        wiimote->status.leds = led->leds;
        dbglog(DL_FAKE_LEDS, wiimote->bdaddr.b[5] - 0xD0, led->leds, 0);
        /* Call set_leds() input device callback */
        input_device_set_leds(wiimote->input_device, led->leds);
        if (led->ack)
            wiimote_send_ack(wiimote, OUTPUT_REPORT_ID_LED, ERROR_CODE_SUCCESS);
        break;
    }
    case OUTPUT_REPORT_ID_REPORT_MODE: {
        struct wiimote_output_report_mode_t *mode = (void *)&data[1];
        LOG_DEBUG("  Report mode: 0x%02x, cont: %d, rumble: %d, ack: %d\n", mode->mode,
                  mode->continuous, mode->rumble, mode->ack);
        wiimote->reporting_mode = mode->mode;
        wiimote->reporting_continuous = mode->continuous;
        if (mode->ack)
            wiimote_send_ack(wiimote, OUTPUT_REPORT_ID_REPORT_MODE, ERROR_CODE_SUCCESS);
        break;
    }
    case OUTPUT_REPORT_ID_IR_ENABLE: {
        struct wiimote_output_report_enable_feature_t *feature = (void *)&data[1];
        wiimote->status.ir = feature->enable;
        /* TODO: Enable/disable "camera" logic */
        if (feature->ack)
            wiimote_send_ack(wiimote, OUTPUT_REPORT_ID_IR_ENABLE, ERROR_CODE_SUCCESS);
        break;
    }
    case OUTPUT_REPORT_ID_SPEAKER_ENABLE: {
        struct wiimote_output_report_enable_feature_t *feature = (void *)&data[1];
        if (feature->enable && !wiimote->status.speaker)
            speaker_reset_decoder(wiimote);
        wiimote->status.speaker = feature->enable;
        speaker_log(wiimote);
        speaker_update(wiimote);
        if (feature->ack)
            wiimote_send_ack(wiimote, OUTPUT_REPORT_ID_SPEAKER_ENABLE, ERROR_CODE_SUCCESS);
        break;
    }
    case OUTPUT_REPORT_ID_STATUS:
        wiimote_send_input_report_status(wiimote);
        break;
    case OUTPUT_REPORT_ID_WRITE_DATA: {
        struct wiimote_output_report_write_data_t *write = (void *)&data[1];
        LOG_DEBUG("  Write data to slave 0x%02x, address: 0x%x, size: 0x%x 0x%x\n",
                  write->slave_address, write->address, write->size, write->data[0]);

        fake_wiimote_process_write_request(wiimote, write);
        break;
    }
    case OUTPUT_REPORT_ID_READ_DATA: {
        struct wiimote_output_report_read_data_t *read = (void *)&data[1];
        LOG_DEBUG("  Read data from slave 0x%02x, addrspace: %d, address: 0x%x, size: 0x%x\n",
                  read->slave_address, read->space, read->address, read->size);

        /* There is already an active read being processed */
        if (wiimote->read_request.size) {
            wiimote_send_ack(wiimote, OUTPUT_REPORT_ID_READ_DATA, ERROR_CODE_BUSY);
            break;
        }

        /* Save the request and process it on the next "tick()" call(s) */
        wiimote->read_request.space = read->space;
        wiimote->read_request.slave_address = read->slave_address;
        wiimote->read_request.address = read->address;
        /* A zero size request is just ignored, like on the real wiimote */
        wiimote->read_request.size = read->size;

        /* Send first "read-data reply". If more data needs to be sent,
         * it will happen on the next "tick()" */
        fake_wiimote_process_read_request(wiimote);
        break;
    }
    case OUTPUT_REPORT_ID_SPEAKER_DATA:
        speaker_data(wiimote, &data[1], size - 1);
        break;
    case OUTPUT_REPORT_ID_SPEAKER_MUTE: {
        struct wiimote_output_report_enable_feature_t *feature = (void *)&data[1];
        wiimote->speaker_muted = feature->enable;
        speaker_log(wiimote);
        speaker_update(wiimote);
        if (feature->ack)
            wiimote_send_ack(wiimote, OUTPUT_REPORT_ID_SPEAKER_MUTE, ERROR_CODE_SUCCESS);
        break;
    }
    case OUTPUT_REPORT_ID_IR_ENABLE2: {
        struct wiimote_output_report_enable_feature_t *feature = (void *)&data[1];
        if (feature->ack)
            wiimote_send_ack(wiimote, OUTPUT_REPORT_ID_IR_ENABLE2, ERROR_CODE_SUCCESS);
        break;
    }
    default:
        LOG_DEBUG("Unhandled output report: 0x%x\n", data[0]);
        assert(0);
        break;
    }
}

/* SDP: what a Wii Remote answers when the host looks for its HID service.
 * The service record of a real Wii Remote, in the pieces the Wii's stack asks
 * for (by continuation offset), as captured by the Dolphin Emulator Project
 * (Source/Core/Core/IOS/USB/Bluetooth/WiimoteHIDAttr.cpp, GPL-2.0-or-later).
 * Each piece: parameter length, attribute list byte count, attributes,
 * continuation state (the offset of the next piece, or 0 for the last). */
static const u8 sdp_record_0[] = {
    0x00, 0x7b, 0x00, 0x76, 0x36, 0x01, 0xcc, 0x09, 0x00, 0x00, 0x0a, 0x00, 0x01, 0x00, 0x00, 0x09,
    0x00, 0x01, 0x35, 0x03, 0x19, 0x11, 0x24, 0x09, 0x00, 0x04, 0x35, 0x0d, 0x35, 0x06, 0x19, 0x01,
    0x00, 0x09, 0x00, 0x11, 0x35, 0x03, 0x19, 0x00, 0x11, 0x09, 0x00, 0x05, 0x35, 0x03, 0x19, 0x10,
    0x02, 0x09, 0x00, 0x06, 0x35, 0x09, 0x09, 0x65, 0x6e, 0x09, 0x00, 0x6a, 0x09, 0x01, 0x00, 0x09,
    0x00, 0x09, 0x35, 0x08, 0x35, 0x06, 0x19, 0x11, 0x24, 0x09, 0x01, 0x00, 0x09, 0x00, 0x0d, 0x35,
    0x0f, 0x35, 0x0d, 0x35, 0x06, 0x19, 0x01, 0x00, 0x09, 0x00, 0x13, 0x35, 0x03, 0x19, 0x00, 0x11,
    0x09, 0x01, 0x00, 0x25, 0x13, 0x4e, 0x69, 0x6e, 0x74, 0x65, 0x6e, 0x64, 0x6f, 0x20, 0x52, 0x56,
    0x4c, 0x2d, 0x43, 0x4e, 0x54, 0x2d, 0x30, 0x31, 0x09, 0x01, 0x02, 0x00, 0x76,
};
static const u8 sdp_record_76[] = {
    0x00, 0x7b, 0x00, 0x76, 0x01, 0x25, 0x13, 0x4e, 0x69, 0x6e, 0x74, 0x65, 0x6e, 0x64, 0x6f, 0x20,
    0x52, 0x56, 0x4c, 0x2d, 0x43, 0x4e, 0x54, 0x2d, 0x30, 0x31, 0x09, 0x01, 0x02, 0x25, 0x08, 0x4e,
    0x69, 0x6e, 0x74, 0x65, 0x6e, 0x64, 0x6f, 0x09, 0x02, 0x00, 0x09, 0x01, 0x00, 0x09, 0x02, 0x01,
    0x09, 0x01, 0x11, 0x09, 0x02, 0x02, 0x08, 0x04, 0x09, 0x02, 0x03, 0x08, 0x33, 0x09, 0x02, 0x04,
    0x28, 0x00, 0x09, 0x02, 0x05, 0x28, 0x01, 0x09, 0x02, 0x06, 0x35, 0xdf, 0x35, 0xdd, 0x08, 0x22,
    0x25, 0xd9, 0x05, 0x01, 0x09, 0x05, 0xa1, 0x01, 0x85, 0x10, 0x15, 0x00, 0x26, 0xff, 0x00, 0x75,
    0x08, 0x95, 0x01, 0x06, 0x00, 0xff, 0x09, 0x01, 0x91, 0x00, 0x85, 0x11, 0x95, 0x01, 0x09, 0x01,
    0x91, 0x00, 0x85, 0x12, 0x95, 0x02, 0x09, 0x01, 0x91, 0x00, 0x02, 0x00, 0xec,
};
static const u8 sdp_record_ec[] = {
    0x00, 0x7b, 0x00, 0x76, 0x85, 0x13, 0x95, 0x01, 0x09, 0x01, 0x91, 0x00, 0x85, 0x14, 0x95, 0x01,
    0x09, 0x01, 0x91, 0x00, 0x85, 0x15, 0x95, 0x01, 0x09, 0x01, 0x91, 0x00, 0x85, 0x16, 0x95, 0x15,
    0x09, 0x01, 0x91, 0x00, 0x85, 0x17, 0x95, 0x06, 0x09, 0x01, 0x91, 0x00, 0x85, 0x18, 0x95, 0x15,
    0x09, 0x01, 0x91, 0x00, 0x85, 0x19, 0x95, 0x01, 0x09, 0x01, 0x91, 0x00, 0x85, 0x1a, 0x95, 0x01,
    0x09, 0x01, 0x91, 0x00, 0x85, 0x20, 0x95, 0x06, 0x09, 0x01, 0x81, 0x00, 0x85, 0x21, 0x95, 0x15,
    0x09, 0x01, 0x81, 0x00, 0x85, 0x22, 0x95, 0x04, 0x09, 0x01, 0x81, 0x00, 0x85, 0x30, 0x95, 0x02,
    0x09, 0x01, 0x81, 0x00, 0x85, 0x31, 0x95, 0x05, 0x09, 0x01, 0x81, 0x00, 0x85, 0x32, 0x95, 0x0a,
    0x09, 0x01, 0x81, 0x00, 0x85, 0x33, 0x95, 0x11, 0x09, 0x01, 0x02, 0x01, 0x62,
};
static const u8 sdp_record_162[] = {
    0x00, 0x70, 0x00, 0x6d, 0x81, 0x00, 0x85, 0x34, 0x95, 0x15, 0x09, 0x01, 0x81, 0x00, 0x85,
    0x35, 0x95, 0x15, 0x09, 0x01, 0x81, 0x00, 0x85, 0x36, 0x95, 0x15, 0x09, 0x01, 0x81, 0x00,
    0x85, 0x37, 0x95, 0x15, 0x09, 0x01, 0x81, 0x00, 0x85, 0x3d, 0x95, 0x15, 0x09, 0x01, 0x81,
    0x00, 0x85, 0x3e, 0x95, 0x15, 0x09, 0x01, 0x81, 0x00, 0x85, 0x3f, 0x95, 0x15, 0x09, 0x01,
    0x81, 0x00, 0xc0, 0x09, 0x02, 0x07, 0x35, 0x08, 0x35, 0x06, 0x09, 0x04, 0x09, 0x09, 0x01,
    0x00, 0x09, 0x02, 0x08, 0x28, 0x00, 0x09, 0x02, 0x09, 0x28, 0x01, 0x09, 0x02, 0x0a, 0x28,
    0x01, 0x09, 0x02, 0x0b, 0x09, 0x01, 0x00, 0x09, 0x02, 0x0c, 0x09, 0x0c, 0x80, 0x09, 0x02,
    0x0d, 0x28, 0x00, 0x09, 0x02, 0x0e, 0x28, 0x00, 0x00,
};
/* Service Search Response: one record, handle 0x00010000, no continuation */
static const u8 sdp_search_rsp[] = { 0x00, 0x09, 0x00, 0x01, 0x00, 0x01,
                                     0x00, 0x01, 0x00, 0x00, 0x00 };

#define SDP_SERVICE_SEARCH_REQ 0x02
#define SDP_SERVICE_ATTR_REQ   0x04

static void handle_sdp(fake_wiimote_t *wiimote, const l2cap_channel_info_t *info, const u8 *req,
                       u16 len)
{
    u8 rsp[3 + sizeof(sdp_record_0)];
    const u8 *piece;
    u16 size, cont = 0;

    if (len < 5)
        return;

    if (req[0] == SDP_SERVICE_SEARCH_REQ) {
        piece = sdp_search_rsp;
        size = sizeof(sdp_search_rsp);
    } else if (req[0] == SDP_SERVICE_ATTR_REQ) {
        /* PDU, transaction, parameter length, record handle (4), maximum byte
         * count (2), attribute ID list (a sequence: 0x35, length, IDs), then
         * the continuation state: 0, or 2 and the offset to go on from */
        u16 at = 11;
        if (len < at + 2)
            return;
        at += 2 + req[at + 1];
        if (at < len && req[at] == 2 && at + 2 < len)
            cont = req[at + 1] << 8 | req[at + 2];
        switch (cont) {
        case 0x000:
            piece = sdp_record_0;
            size = sizeof(sdp_record_0);
            break;
        case 0x076:
            piece = sdp_record_76;
            size = sizeof(sdp_record_76);
            break;
        case 0x0ec:
            piece = sdp_record_ec;
            size = sizeof(sdp_record_ec);
            break;
        case 0x162:
            piece = sdp_record_162;
            size = sizeof(sdp_record_162);
            break;
        default:
            return;
        }
    } else {
        return;
    }

    dbglog(DL_FAKE_SDP, wiimote->bdaddr.b[5] - 0xD0, req[0], cont);
    /* The response's PDU ID follows the request's; same transaction ID */
    rsp[0] = req[0] + 1;
    rsp[1] = req[1];
    rsp[2] = req[2];
    memcpy(&rsp[3], piece, size);
    inject_l2cap_packet(wiimote->hci_con_handle, info->remote_cid, rsp, 3 + size);
}

void fake_wiimote_handle_acl_data_out_request_from_host(fake_wiimote_t *wiimote,
                                                        const hci_acldata_hdr_t *acl)
{
    const l2cap_hdr_t *header;
    u16 dcid, length;
    const u8 *payload;

    /* Increase the number of completed HCI ACL Data packets */
    wiimote->num_completed_acl_data_packets++;

    /* L2CAP header */
    header = (const void *)((u8 *)acl + sizeof(hci_acldata_hdr_t));
    length = le16toh(header->length);
    dcid = le16toh(header->dcid);
    payload = (u8 *)header + sizeof(l2cap_hdr_t);

    LOG_DEBUG(" Fake Wiimote ACL OUT: dcid: 0x%x, len: 0x%x\n", dcid, length);

    if (dcid == L2CAP_SIGNAL_CID) {
        handle_l2cap_signal_channel_request(wiimote, payload, length);
    } else {
        l2cap_channel_info_t *info = get_channel_info(wiimote, dcid);
        if (info) {
            switch (info->psm) {
            case L2CAP_PSM_SDP:
                handle_sdp(wiimote, info, payload, length);
                break;
            case L2CAP_PSM_HID_CNTL:
                /* TODO */
                LOG_DEBUG("  PSM HID CNTL\n");
                break;
            case L2CAP_PSM_HID_INTR:
                if (payload[0] == ((HID_TYPE_DATA << 4) | HID_PARAM_OUTPUT))
                    handle_hid_intr_data_output(wiimote, &payload[1], length - 1);
                break;
            }
        } else {
            LOG_DEBUG("Received L2CAP packet to unknown channel: 0x%x\n", dcid);
        }
    }
}
