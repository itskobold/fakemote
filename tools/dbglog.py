#!/usr/bin/env python3
"""Decode fakemote's diagnostic log (sd:/ds4wiibt.log, copied there by ds4pair).

Usage: tools/dbglog.py [path to ds4wiibt.log]
"""
import struct, sys

N = 96
HCI_EVENTS = {0x03: "Connection_Complete", 0x04: "Connection_Request", 0x05: "Disconnection_Complete",
              0x06: "Authentication_Complete", 0x08: "Encryption_Change", 0x0E: "Command_Complete",
              0x0F: "Command_Status", 0x12: "Role_Change", 0x14: "Mode_Change", 0x15: "Return_Link_Keys",
              0x16: "PIN_Code_Request", 0x17: "Link_Key_Request", 0x18: "Link_Key_Notification",
              0x1B: "Max_Slots_Change", 0x1D: "Packet_Type_Changed", 0xFF: "Vendor"}
OPCODES = {0x0401: "Inquiry", 0x0402: "Inquiry_Cancel", 0x0405: "Create_Connection", 0x0406: "Disconnect",
           0x0409: "Accept_Connection", 0x040A: "Reject_Connection", 0x040B: "Link_Key_Reply",
           0x040C: "Link_Key_Negative_Reply", 0x040D: "PIN_Code_Reply", 0x040E: "PIN_Code_Negative_Reply",
           0x040F: "Change_Packet_Type", 0x0411: "Authentication_Requested", 0x0413: "Set_Encryption",
           0x0419: "Remote_Name_Request", 0x041B: "Read_Remote_Features", 0x041D: "Read_Remote_Version",
           0x041F: "Read_Clock_Offset", 0x0803: "Sniff_Mode", 0x0804: "Exit_Sniff_Mode",
           0x080D: "Write_Link_Policy", 0x0C01: "Set_Event_Mask", 0x0C03: "Reset", 0x0C05: "Set_Event_Filter",
           0x0C0D: "Read_Stored_Link_Key", 0x0C11: "Write_Stored_Link_Key", 0x0C12: "Delete_Stored_Link_Key",
           0x0C13: "Write_Local_Name", 0x0C16: "Write_Connection_Accept_Timeout", 0x0C18: "Write_Page_Timeout",
           0x0C1A: "Write_Scan_Enable", 0x0C24: "Write_Class_Of_Device", 0x0C37: "Write_Link_Supervision_Timeout",
           0x0C43: "Write_Inquiry_Scan_Type", 0x0C45: "Write_Inquiry_Mode", 0x0C47: "Write_Page_Scan_Type",
           0x1001: "Read_Local_Version", 0x1005: "Read_Buffer_Size", 0x1009: "Read_BD_ADDR",
           0xFC4F: "Vendor_FC4F"}

def op(o):
    return f"{OPCODES.get(o, 'opcode')} 0x{o:04X}"

def describe(code, a, b, c):
    if code == 1:
        how = {0: "fake Wiimote's (answered by fakemote)", 1: "HELD", 2: "to the dongle", 3: "held+down?"}[a & 3]
        return f"stack command  {op(b)}  [{how}]  params {c & 0xff:02x} {c >> 8:02x}"
    if code in (2, 3):
        who = "DS4's, swallowed" if code == 3 else "to the stack"
        name = HCI_EVENTS.get(a, "event")
        if a == 0x0E:
            return f"dongle event   {name} for {op(b)} status 0x{c:02X}  [{who}]"
        if a == 0x0F:
            return f"dongle event   {name} for {op(b)} status 0x{c:02X}  [{who}]"
        return f"dongle event   {name} 0x{a:02X}  bytes {b & 0xff:02x} {b >> 8:02x} {c & 0xff:02x} {c >> 8:02x}  [{who}]"
    if code == 4:
        return f"injected       {HCI_EVENTS.get(a, 'event')} 0x{a:02X} for the stack"
    if code == 5:
        return f"INJECT FAILED  out of memory ({b} bytes)"
    if code == 6:
        return f"page scan      Write_Scan_Enable {a} ({'page scan on' if a & 2 else 'page scan OFF'})"
    if code == 7:
        return f"DS4 command    {op(b)}"
    if code == 8:
        return f"DS4 up         slot {a} (HID channels open, input device added)"
    if code == 9:
        return f"DS4 down       slot {a} (had input device: {b})"
    if code == 10:
        return f"DS4 TIMEOUT    slot {a} HID setup"
    if code == 11:
        return f"input added    slot {a} ({ {1: 'USB', 2: 'Bluetooth'}.get(b, f'connection {b}') })"
    if code == 12:
        return f"input removed  slot {a} (had fake Wiimote: {b})"
    if code == 13:
        return f"fake assigned  fake Wiimote {a}" + (" (discoverable: the stack is looking for devices)" if b else "")
    if code == 14:
        return f"fake con req   fake Wiimote {a} offered to the stack"
    if code == 15:
        return f"fake accepted  fake Wiimote {a} (handle 0x{b:03X})"
    if code == 16:
        return f"fake REJECTED  fake Wiimote {a} (reason 0x{b:02X})"
    if code == 17:
        return f"fake disconn   fake Wiimote {a} (baseband state {b})"
    if code == 18:
        return f"fake up        fake Wiimote {a} (HID channels to the stack open)"
    if code == 19:
        return f"fake LEDs      fake Wiimote {a} LEDs 0x{b:X}"
    if code == 20:
        if b:
            return f"fake TIMEOUT   fake Wiimote {a}: discoverable, but the stack never connected to it"
        return f"fake TIMEOUT   fake Wiimote {a}: the stack never answered the connection request"
    if code == 21:
        return f"log saved      result {b}"
    if code == 22:
        return f"STALE link     handle 0x{b:03X} from before this IOS: disconnecting it"
    if code == 23:
        return f"reset held     until the DS4s are disconnected"
    if code == 24:
        why = "no description from EGC" if a else "no free slot"
        return f"INPUT NOT ADDED {why} ({ {1: 'USB', 2: 'Bluetooth'}.get(b, f'connection {b}') })"
    if code == 25:
        return f"DS4 REJECTED   slot {a}: no free input slot, disconnecting it"
    if code == 26:
        return f"USB DS4 idle   input slot {a} gave up its fake Wiimote (a Bluetooth DS4 is connected)"
    if code == 27:
        return f"fake TIMEOUT   fake Wiimote {a}: accepted, but the stack never opened its HID channels"
    if code == 28:
        return f"ACL dropped    stack's data for handle 0x{b:03X}, a connection that is gone"
    if code == 29:
        state = {0: "inactive", 1: "connection request not sent yet", 2: "connected", 3: "discoverable"}.get(b, b)
        return f"LATE ANSWER    to fake Wiimote {a} ({state}): passed to the dongle"
    if code == 30:
        return f"ACL held       data for handle 0x{b:03X} before its Connection Complete"
    if code == 31:
        return f"late reply     to our timed-out {op(b)}, swallowed"
    if code == 32:
        return f"ACL buffers    stack gets {b}, the DS4s keep {c}"
    if code == 33:
        return f"inquiry        {'STARTED: the stack is looking for devices' if a else 'ended'}"
    if code == 34:
        return f"fake found     fake Wiimote {a} reported to the stack's inquiry"
    if code == 35:
        return f"fake host con  the stack connected to fake Wiimote {a} (handle 0x{b:03X})"
    if code == 36:
        psm = {1: "SDP", 0x11: "HID control", 0x13: "HID interrupt"}.get(b, f"PSM 0x{b:X}")
        res = {0: "accepted", 2: "PSM not supported", 4: "refused: already open"}.get(c, f"result {c}")
        return f"fake channel   the stack opened {psm} on fake Wiimote {a}: {res}"
    if code == 37:
        what = {2: "service search", 4: f"attributes from 0x{c:X}"}.get(b, f"PDU {b}")
        return f"fake SDP       fake Wiimote {a}: {what}"
    if code == 38:
        return f"page rejected  a connection request while the stack had page scan off"
    return f"code {code} a={a} b=0x{b:04X} c=0x{c:04X}"

data = open(sys.argv[1] if len(sys.argv) > 1 else "/Volumes/WII/ds4wiibt.log", "rb").read()
magic, nxt, now, saves = struct.unpack(">4sIII", data[:16])
assert magic == b"DS4L", magic
print(f"{nxt} events logged, saved {saves} time(s), at {now * 5 / 1000:.2f} s")
first = max(0, nxt - N)
# Times are 16-bit, in 20 ms units: they wrap every 21.8 minutes. Count back
# from when the log was saved (now, 32-bit, 5 ms ticks).
now_t = now // 4
for k in range(first, nxt):
    t, code, a, b, c = struct.unpack(">HBBHH", data[32 + (k % N) * 8: 32 + (k % N) * 8 + 8])
    t = now_t - ((now_t - t) & 0xFFFF)
    print(f"{t * 0.02:9.2f} s  {describe(code, a, b, c)}")
