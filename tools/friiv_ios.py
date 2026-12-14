#!/usr/bin/env python3
"""Build the IOS Friivolution builds its own from: a clean IOS58 with fakemote.

    tools/friiv_ios.py IOS58-64-v6175.wad build/Release/FAKEMOTE-friiv.app \\
        --slot 200 --out IOS200-friivolution-fakemote.wad

Friivolution's IOS58 route boots its own patched kernel around whatever the
slot holds, then loads its modules through the kernel. d2x's mload breaks that
module loading, and fakemote normally needs mload to hook OH1 at run time. So
this IOS has no mload: it's the clean IOS58 (stock kernel, version 6176 for
Friivolution's stock profile), plus
  - fakemote's Friivolution build (FAKEMOTE_STATIC_HOOKS) as one more module,
    at content index 2 so it is loaded before OH1 (index 3) starts,
  - OH1 patched in the WAD itself. Each of OH1's syscall wrappers
    IOS_ReceiveMessage and IOS_ResourceReply is `bx pc; nop; b <syscall>`: the
    `b` (one ARM word) goes to fakemote's jumps instead ("FKMV", main.c). They
    are in place before OH1 ever runs; fakemote passes calls through until it's
    ready.
Every byte patched is checked first. The WAD itself comes from cios_wad.py (a
generated map), fakesigned like the others.
"""
import argparse
import os
import struct
import subprocess
import sys
import tempfile

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import cios_wad  # noqa: E402

# OH1 in IOS58: the wrappers fakemote hooks (main.c's OH1_*_ADDR1)
OH1_RECV = 0x138B365C
OH1_REPLY = 0x138B36F4
THUMB_TO_ARM = b"\x47\x78\x46\xc0"  # bx pc; nop
FAKEMOTE_INDEX = 2  # before OH1 (index 3)


def loads(elf):
    """(file offset, vaddr, file size) of each PT_LOAD"""
    h = struct.unpack_from(">HHIIIIIHHHHHH", elf, 16)
    out = []
    for k in range(h[9]):
        kind, off, va, pa, fl, ml, flags, al = struct.unpack_from(">8I", elf, h[4] + k * h[8])
        if kind == 1 and fl:
            out.append((off, va, fl))
    return out


def offset_of(elf, va):
    for off, base, size in loads(elf):
        if base <= va < base + size:
            return off + va - base
    raise SystemExit(f"0x{va:08x} isn't in the module's file")


def branch(at, target):
    """ARM `b target` at address `at`"""
    delta = target - (at + 8)
    assert -(1 << 25) <= delta < (1 << 25) and delta % 4 == 0
    return 0xEA000000 | ((delta >> 2) & 0xFFFFFF)


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("base", help="clean IOS58 WAD (v6175)")
    ap.add_argument("fakemote", help="FAKEMOTE-friiv.app")
    ap.add_argument("--slot", type=int, default=200)
    ap.add_argument("--version", type=int, default=6176)
    ap.add_argument("--out", required=True)
    ap.add_argument("--common-key")
    a = ap.parse_args()

    key_path = a.common_key or os.path.join(os.path.dirname(__file__), "..", ".tools", "common-key.bin")
    common_key = open(key_path, "rb").read()
    contents = cios_wad.parse(a.base, common_key)[3]
    if len(contents) != 19:
        raise SystemExit("not a clean IOS58: %d contents" % len(contents))

    # fakemote's jumps
    fm = open(a.fakemote, "rb").read()
    i = fm.find(b"FKMV")
    if i < 16 or fm[i - 16:i - 12] != b"\xe5\x1f\xf0\x04" or fm[i - 8:i - 4] != b"\xe5\x1f\xf0\x04":
        raise SystemExit("no FKMV jumps: not fakemote's Friivolution build (FAKEMOTE_STATIC_HOOKS)")
    veneers = next(va + i - 16 - off for off, va, size in loads(fm) if off <= i - 16 < off + size)
    recv_hook, reply_hook = struct.unpack_from(">I", fm, i - 12)[0], struct.unpack_from(">I", fm, i - 4)[0]

    # OH1: the content whose code holds the wrappers
    oh1 = None
    for cid, index, ctype, data in ((c[0], c[1], c[2], c[3]) for c in contents):
        if data[:4] == b"\x7fELF" and any(va <= OH1_RECV < va + size for _, va, size in loads(data)):
            oh1 = (cid, index, data)
    if not oh1:
        raise SystemExit("OH1 not found")
    cid, index, data = oh1
    if index <= FAKEMOTE_INDEX:
        raise SystemExit(f"OH1 is content index {index}: fakemote wouldn't start before it")
    patches = []
    for wrapper, target in ((OH1_RECV, veneers), (OH1_REPLY, veneers + 8)):
        o = offset_of(data, wrapper)
        if data[o:o + 4] != THUMB_TO_ARM or data[o + 4] != 0xEA:
            raise SystemExit(f"OH1 at 0x{wrapper:08x} isn't `bx pc; nop; b`: another IOS58?")
        old = data[o + 4:o + 8]
        new = struct.pack(">I", branch(wrapper + 4, target))
        patches.append((o + 4, old, new))
        print(f"OH1 0x{wrapper + 4:08x}: {old.hex()} -> {new.hex()} (b 0x{target:08x})")
    print(f"fakemote jumps at 0x{veneers:08x}: hooks 0x{recv_hook:08x}, 0x{reply_hook:08x}")

    # The map: IOS58's contents in order, OH1 patched, FAKEMOTE added
    def hexbytes(b):
        return ",".join("0x%02x" % x for x in b)
    lines = []
    for c in contents:
        if c[1] == index:
            lines.append('\t\t\t<content id="0x%x" patchscount="%d">' % (c[0], len(patches)))
            for o, old, new in patches:
                lines.append('\t\t\t\t<patch offset="0x%x" size="4" originalbytes="%s" newbytes="%s"/>'
                             % (o, hexbytes(old), hexbytes(new)))
            lines.append("\t\t\t</content>")
        else:
            lines.append('\t\t\t<content id="0x%x" />' % c[0])
    # IOS starts the modules in content order, and OH1 (index 3) calls its
    # wrappers as soon as it starts: fakemote must be loaded by then. It takes
    # index 2 (DI, which then starts last, as d2x's added modules do).
    new_cid = max(c[0] for c in contents) + 1
    lines.append('\t\t\t<content id="0x%x" module="FAKEMOTE" tmdmoduleid="%d"/>' % (new_cid, FAKEMOTE_INDEX))
    xml = ('<?xml version="1.0" encoding="UTF-8"?>\n<ciosmaps>\n'
           '\t<ciosgroup name="friivolution-fakemote" version="%d" basescount="1">\n'
           '\t\t<base ios="58" version="6175" contentscount="20" modulescount="1">\n%s\n'
           '\t\t</base>\n\t</ciosgroup>\n</ciosmaps>\n') % (a.version, "\n".join(lines))

    with tempfile.TemporaryDirectory() as tmp:
        open(os.path.join(tmp, "map.xml"), "w").write(xml)
        open(os.path.join(tmp, "FAKEMOTE.app"), "wb").write(fm)
        cmd = [sys.executable, os.path.join(os.path.dirname(__file__), "cios_wad.py"), a.base,
               os.path.join(tmp, "map.xml"), "friivolution-fakemote", "--modules", tmp,
               "--slot", str(a.slot), "--version", str(a.version), "--out", a.out]
        if a.common_key:
            cmd += ["--common-key", a.common_key]
        subprocess.run(cmd, check=True)


if __name__ == "__main__":
    main()
