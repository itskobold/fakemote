#include <string.h>

#include "conf.h"

static u8 *conf_find(u8 *conf, const char *name)
{
    u16 count;
    u16 *offset;
    int nlen = strlen(name);
    count = *((u16 *)(&conf[4]));
    offset = (u16 *)&conf[6];

    while (count--) {
        if ((nlen == ((conf[*offset] & 0x0F) + 1)) && !memcmp(name, &conf[*offset + 1], nlen))
            return &conf[*offset];
        offset++;
    }
    return NULL;
}

static s32 conf_get_length(u8 *conf, const char *name)
{
    u8 *entry;
    int len;

    entry = conf_find(conf, name);
    if (!entry)
        return CONF_ENOENT;

    switch (*entry >> 5) {
    case CONF_BIGARRAY:
        len = strlen(name);
        return (((s32)entry[len + 1] << 8) | entry[len + 2]) + 1;
    case CONF_SMALLARRAY:
        return (s32)entry[strlen(name) + 1] + 1;
    case CONF_BYTE:
        return 1;
    case CONF_SHORT:
        return 2;
    case CONF_LONG:
        return 4;
    case CONF_BOOL:
        return 1;
    default:
        return CONF_ENOTIMPL;
    }
}

int conf_get(u8 *conf, const char *name, void *buffer, u32 length)
{
    u8 *entry;
    s32 len;

    entry = conf_find(conf, name);
    if (!entry)
        return CONF_ENOENT;

    len = conf_get_length(conf, name);
    if (len < 0)
        return len;
    else if (len > length)
        return CONF_ETOOBIG;

    switch (*entry >> 5) {
    case CONF_BIGARRAY:
        memcpy(buffer, &entry[strlen(name) + 3], len);
        break;
    case CONF_SMALLARRAY:
        memcpy(buffer, &entry[strlen(name) + 2], len);
        break;
    case CONF_BYTE:
    case CONF_SHORT:
    case CONF_LONG:
    case CONF_BOOL:
        memset(buffer, 0, length);
        memcpy(buffer, &entry[strlen(name) + 1], len);
        break;
    default:
        return CONF_ENOTIMPL;
    }
    return len;
}

int conf_set(u8 *conf, const char *name, const void *buffer, u32 length)
{
    u8 *entry;
    s32 len;

    entry = conf_find(conf, name);
    if (!entry)
        return CONF_ENOENT;

    len = conf_get_length(conf, name);
    if (len < 0)
        return len;
    else if (len < length)
        return CONF_ETOOBIG;

    switch (*entry >> 5) {
    case CONF_BIGARRAY:
        memcpy(&entry[strlen(name) + 3], buffer, len);
        break;
    case CONF_SMALLARRAY:
        memcpy(&entry[strlen(name) + 2], buffer, len);
        break;
    case CONF_BYTE:
    case CONF_SHORT:
    case CONF_LONG:
    case CONF_BOOL:
        memcpy(&entry[strlen(name) + 1], buffer, len);
        break;
    default:
        return CONF_ENOTIMPL;
    }
    return len;
}

/* Is a paired controller's address (as SYSCONF stores it: byte-swapped) one of
 * the fake Wiimotes? Their index, or -1 */
static int conf_fake_index(const bdaddr_t *stored, const bdaddr_t *fakes, int num_fakes)
{
    bdaddr_t bdaddr;

    baswap(&bdaddr, (bdaddr_t *)stored);
    for (int i = 0; i < num_fakes; i++)
        if (bacmp(&bdaddr, &fakes[i]) == 0)
            return i;
    return -1;
}

int conf_pads_place_fakes(struct conf_pads_setting *pads, const bdaddr_t *fakes, int num_fakes,
                          int *changed)
{
    int num = pads->num_registered, kept = 0, missing = 0;
    u32 seen = 0;

    if (num > CONF_PAD_MAX_REGISTERED)
        num = CONF_PAD_MAX_REGISTERED;
    *changed = num != pads->num_registered;

    /* Keep every real controller, and each fake Wiimote once, where they are */
    for (int i = 0; i < num; i++) {
        int f = conf_fake_index(&pads->registered[i].bdaddr, fakes, num_fakes);
        if (f >= 0) {
            if (seen & (1u << f)) {
                *changed = 1;
                continue;
            }
            seen |= 1u << f;
        }
        if (kept != i)
            pads->registered[kept] = pads->registered[i];
        kept++;
    }
    for (int i = kept; i < num; i++)
        memset(&pads->registered[i], 0, sizeof(pads->registered[i]));

    /* Add the missing ones in free places only: never in a real controller's */
    for (int f = 0; f < num_fakes; f++) {
        /* Wii memcmps the name with "Nintendo RVL-CNT-01" and size 19 */
        static const char name[] = "Nintendo RVL-CNT-01 (Fake Wiimote 0)";
        struct conf_pad_device *dev;

        if (seen & (1u << f))
            continue;
        if (kept == CONF_PAD_MAX_REGISTERED) {
            missing++;
            continue;
        }
        dev = &pads->registered[kept++];
        baswap(&dev->bdaddr, (bdaddr_t *)&fakes[f]);
        memset(dev->name, 0, sizeof(dev->name));
        memcpy(dev->name, name, sizeof(name));
        dev->name[sizeof(name) - 3] += f;
        *changed = 1;
    }
    pads->num_registered = kept;
    return missing;
}
