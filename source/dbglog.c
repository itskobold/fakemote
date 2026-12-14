#include "dbglog.h"
#include "syscalls.h"
#include "utils.h"

/* As many as PairMyDS4 copies (1024 bytes, the header included) */
#define DBGLOG_ENTRIES 124
#define DBGLOG_MAGIC   0x4453344C /* "DS4L" */

static struct {
    u32 magic;
    u32 next;  /* total events logged: the oldest is at next % DBGLOG_ENTRIES once full */
    u32 now;   /* ticks (5 ms) when saved */
    u32 saves;
    u16 notes[8]; /* DLN_* */
    struct {
        u16 t; /* 20 ms units */
        u8 code;
        u8 a;
        u16 b;
        u16 c;
    } e[DBGLOG_ENTRIES];
} dlog ATTRIBUTE_ALIGN(32);

static u32 ticks;
/* An event the same as one of the last few isn't logged again (a retry loop
 * would fill the log): how many weren't, logged before the next new one */
#define DBGLOG_REPEAT_WINDOW 12
static u16 repeats;

static void put(u8 code, u8 a, u16 b, u16 c)
{
    int i = dlog.next % DBGLOG_ENTRIES;

    dlog.e[i].t = ticks / 4;
    dlog.e[i].code = code;
    dlog.e[i].a = a;
    dlog.e[i].b = b;
    dlog.e[i].c = c;
    dlog.next++;
}

void dbglog(u8 code, u8 a, u16 b, u16 c)
{
    if (code != DL_SAVED) {
        u32 n = dlog.next < DBGLOG_REPEAT_WINDOW ? dlog.next : DBGLOG_REPEAT_WINDOW;
        for (u32 k = 1; k <= n; k++) {
            int i = (dlog.next - k) % DBGLOG_ENTRIES;
            if (dlog.e[i].code == code && dlog.e[i].a == a && dlog.e[i].b == b &&
                dlog.e[i].c == c) {
                if (repeats < 0xFFFF)
                    repeats++;
                return;
            }
        }
    }
    if (repeats) {
        put(DL_REPEATS, 0, repeats, 0);
        repeats = 0;
    }
    put(code, a, b, c);
}

void dbglog_note(u8 idx, u16 val)
{
    if (idx < ARRAY_SIZE(dlog.notes))
        dlog.notes[idx] = val;
}

u32 dbglog_tick(void)
{
    return ++ticks;
}

void dbglog_create_file(void)
{
    /* ISFS CreateFile: owner, group, path, permissions (read+write for all) */
    static struct {
        u32 owner;
        u16 group;
        char path[64];
        u8 perm[3];
        u8 attributes;
        u8 pad[2];
    } attr ATTRIBUTE_ALIGN(32) = { .path = DBGLOG_PATH, .perm = { 3, 3, 3 } };
    int fd = os_open("/dev/fs", 0);

    if (fd < 0)
        return;
    os_ioctl(fd, 9, &attr, sizeof(attr), NULL, 0); /* fails harmlessly if it exists */
    os_close(fd);
}

int dbglog_save(void)
{
    int fd, ret;

    if (repeats) {
        put(DL_REPEATS, 0, repeats, 0);
        repeats = 0;
    }
    dlog.magic = DBGLOG_MAGIC;
    dlog.now = ticks;
    dlog.saves++;
    os_sync_after_write(&dlog, sizeof(dlog));
    fd = os_open(DBGLOG_PATH, IOS_OPEN_WRITE);
    if (fd < 0)
        ret = fd;
    else {
        ret = os_write(fd, &dlog, sizeof(dlog));
        os_close(fd);
    }
    dbglog(DL_SAVED, 0, ret, 0);
    return ret;
}
