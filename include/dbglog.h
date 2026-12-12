#ifndef DBGLOG_H
#define DBGLOG_H

#include "types.h"

/* A small ring of events, to diagnose Bluetooth DS4 and fake Wiimote problems
 * on the console. Holding Share + Options on a Bluetooth DS4 saves it to the
 * NAND (the light bar flashes green), and ds4pair copies it to the SD card.
 * .tools/dbglog.py decodes it. */
#define DBGLOG_PATH "/shared2/sys/ds4wiibt.log"

enum {
    DL_HOST_CMD = 1,  /* a: 1 held, 2 handed down; b: opcode; c: first parameter bytes */
    DL_EVENT,         /* a: event code; b, c: see dbglog.py */
    DL_EVENT_DS4,     /* the same, swallowed as the Bluetooth DS4's */
    DL_INJECT,        /* event injected for the software stack: a: event code */
    DL_INJECT_FAIL,   /* out of memory for an injected message: b: size */
    DL_PAGE_SCAN,     /* a: Write_Scan_Enable value */
    DL_DS4_CMD,       /* our HCI command sent: b: opcode */
    DL_DS4_UP,        /* HID channels open, input device added: a: connection slot */
    DL_DS4_DOWN,      /* connection gone: a: slot, b: 1 if it had an input device */
    DL_DS4_SETUP_TO,  /* HID setup timed out: a: slot */
    DL_INPUT_ADD,     /* a: input device slot */
    DL_INPUT_REMOVE,  /* a: input device slot, b: 1 if it had a fake Wiimote */
    DL_FAKE_ASSIGN,   /* a: fake Wiimote, b: input device slot */
    DL_FAKE_CONREQ,   /* connection request injected: a: fake Wiimote */
    DL_FAKE_ACCEPT,   /* a: fake Wiimote, b: virtual handle */
    DL_FAKE_REJECT,   /* a: fake Wiimote */
    DL_FAKE_DISC,     /* a: fake Wiimote, b: baseband state */
    DL_FAKE_UP,       /* HID channels to the stack open: a: fake Wiimote */
    DL_FAKE_LEDS,     /* a: fake Wiimote, b: LEDs */
    DL_FAKE_TIMEOUT,  /* the stack didn't answer the connection request: a: fake Wiimote */
    DL_SAVED,         /* the log was saved: b: result */
    DL_STALE,         /* data on a connection from before this IOS: b: handle */
    DL_RESET_HOLD,    /* the stack's reset held while the DS4s disconnect */
};

void dbglog(u8 code, u8 a, u16 b, u16 c);
void dbglog_tick(void);
/* Called once by main() at start: creates the file if it doesn't exist */
void dbglog_create_file(void);
/* Saves the log to the NAND: returns the os_write() result */
int dbglog_save(void);

#endif
