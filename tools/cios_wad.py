#!/usr/bin/env python3
"""Build an installable cIOS WAD from a clean IOS WAD, a d2x ciosmaps.xml and its modules,
the way the d2x cIOS installer builds it on the console.

    tools/cios_wad.py IOS58-64-v6175.wad ciosmaps.xml d2x-v11-beta3-fakemote \\
        --modules MODULES_DIR --slot 58 --out cIOS58-fakemote.wad
    tools/cios_wad.py IOS57-64-v5918.wad ciosmaps.xml d2x-v11-beta3 --add-module FAKEMOTE \\
        --modules MODULES_DIR --slot 57 --out cIOS57-fakemote.wad
    tools/cios_wad.py IOS58-64-v6175.wad --copy --slot 158 --out IOS158-stock58.wad
    tools/cios_wad.py --show some.wad

For the base the map names (its IOS number and version must match the WAD's):
  - every <content> with <patch>es is patched (the original bytes must be at the offset),
  - every <content module="X"> appends X.app as a new content with that content ID
    (tmdmoduleid -1), or puts it at that index and moves what was there to the end,
  - the title ID's low byte becomes the slot, the version the group's (or --version),
  - every --add-module X appends X.app after them, with the next content ID,
  - TMD and ticket are fakesigned: install with a WAD manager running on a cIOS.

The TMD's fake signature is not zeros (--zero-sig for zeros): libogc's
IOS_GetPreferredVersion() skips any IOS whose TMD signature starts with zeros, so a
zero-signed IOS58 would make apps that reload "the preferred IOS" go to another IOS. The
signature is searched for so that, RSA-decrypted with the signer's public key, the hash
part starts with 00, as it does for a zero signature: what the fakesigning hole (a
strncmp of the hash) needs. Installers that skip the check take it anyway.

The Wii common key is read from .tools/common-key.bin (16 bytes; not in the repository) or
--common-key FILE. AES goes through the openssl command line.
"""
import argparse
import hashlib
import struct
import subprocess
import sys
import xml.etree.ElementTree as ET
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent

# Signed blobs: RSA-2048 signature, payload from 0x140
PAYLOAD = 0x140
TIK_TITLE_KEY = 0x1BF
TIK_TITLE_ID = 0x1DC
TIK_TITLE_VERSION = 0x1E6
TIK_JUNK = 0x262
TMD_TITLE_ID = 0x18C
TMD_TITLE_VERSION = 0x1DC
TMD_NUM_CONTENTS = 0x1DE
TMD_BOOT_INDEX = 0x1E0
TMD_JUNK = 0x1E2
TMD_CONTENTS = 0x1E4
CONTENT_RECORD = 0x24
TYPE_NORMAL = 0x0001


def align(n, a=0x40):
    return (n + a - 1) & ~(a - 1)


def pad(b, a=0x40):
    return b + b"\0" * (align(len(b), a) - len(b))


def aes_cbc(key, iv, data, encrypt):
    assert len(data) % 16 == 0
    return subprocess.run(["openssl", "enc", "-aes-128-cbc", "-e" if encrypt else "-d", "-nopad",
                           "-K", key.hex(), "-iv", iv.hex()],
                          input=data, stdout=subprocess.PIPE, check=True).stdout


def u32(b, o):
    return struct.unpack(">I", b[o:o + 4])[0]


def u16(b, o):
    return struct.unpack(">H", b[o:o + 2])[0]


def u64(b, o):
    return struct.unpack(">Q", b[o:o + 8])[0]


def content_iv(index):
    return struct.pack(">H", index) + b"\0" * 14


def title_key(common_key, tik):
    return aes_cbc(common_key, tik[TIK_TITLE_ID:TIK_TITLE_ID + 8] + b"\0" * 8,
                   tik[TIK_TITLE_KEY:TIK_TITLE_KEY + 16], False)


def signer_key(cert, issuer):
    """The RSA-2048 public key (modulus, exponent) of the last name in an issuer path."""
    name = issuer.rstrip(b"\0").split(b"-")[-1]
    i = cert.find(name + b"\0")
    if i < 0 or u32(cert, i - 4) != 1:  # key type 1: RSA-2048
        sys.exit(f"no RSA-2048 certificate for {name.decode()}")
    return int.from_bytes(cert[i + 0x44:i + 0x144], "big"), u32(cert, i + 0x144)


def nonzero_signature(cert, issuer):
    """A signature that isn't zeros and RSA-decrypts to a block whose hash (last 20 bytes)
    starts with 00: the same as a zero signature to a strncmp of the hash."""
    n, e = signer_key(cert, issuer)
    for i in range(1, 100000):
        s = int.from_bytes(b"".join(hashlib.sha256(b"fakemote %d %d" % (i, j)).digest() for j in range(8)), "big") % n
        if pow(s, e, n).to_bytes(256, "big")[-20] == 0 and s.to_bytes(256, "big")[:8] != bytes(8):
            return s.to_bytes(256, "big")
    sys.exit("no nonzero signature found")


def fakesign(blob, junk, sig=None):
    """Zero the signature (or put sig there), bump a 16-bit fill field till SHA-1(payload)
    starts with 00."""
    blob = bytearray(blob)
    blob[4:PAYLOAD] = b"\0" * (PAYLOAD - 4)
    if sig:
        blob[4:4 + len(sig)] = sig
    for i in range(0x10000):
        blob[junk:junk + 2] = struct.pack(">H", i)
        if hashlib.sha1(blob[PAYLOAD:]).digest()[0] == 0:
            return bytes(blob)
    sys.exit("fakesign: no collision found")


def parse(path, common_key):
    d = Path(path).read_bytes()
    hdr, wtype, cert_n, _, tik_n, tmd_n, data_n, footer_n = struct.unpack(">I2s2xIIIIII", d[:0x20])
    if wtype not in (b"Is", b"ib"):
        sys.exit(f"{path}: not an installable WAD")
    off = align(hdr)
    cert = d[off:off + cert_n]; off += align(cert_n)
    tik = d[off:off + tik_n]; off += align(tik_n)
    tmd = d[off:off + tmd_n]; off += align(tmd_n)
    key = title_key(common_key, tik)
    contents = []
    for i in range(u16(tmd, TMD_NUM_CONTENTS)):
        r = TMD_CONTENTS + i * CONTENT_RECORD
        cid, idx, typ, size = struct.unpack(">IHHQ", tmd[r:r + 16])
        enc = d[off:off + align(size, 16)]
        off += align(size)
        data = aes_cbc(key, content_iv(idx), enc, False)[:size]
        if hashlib.sha1(data).digest() != tmd[r + 16:r + 36]:
            sys.exit(f"{path}: content {cid:08x} doesn't match its hash (not a clean WAD?)")
        contents.append([cid, idx, typ, data])
    return cert, tik, tmd, contents, key


def build(cert, tik, tmd, contents, key, zero_sig=False):
    tmd = bytearray(tmd[:TMD_CONTENTS])
    tmd[TMD_NUM_CONTENTS:TMD_NUM_CONTENTS + 2] = struct.pack(">H", len(contents))
    for cid, idx, typ, data in contents:
        tmd += struct.pack(">IHHQ", cid, idx, typ, len(data)) + hashlib.sha1(data).digest()
    tmd = fakesign(bytes(tmd), TMD_JUNK, None if zero_sig else nonzero_signature(cert, tmd[PAYLOAD:PAYLOAD + 0x40]))
    tik = fakesign(tik, TIK_JUNK)
    body = b"".join(pad(aes_cbc(key, content_iv(idx), pad(data, 16), True)) for cid, idx, typ, data in contents)
    header = struct.pack(">I2s2xIIIIII", 0x20, b"Is", len(cert), 0, len(tik), len(tmd), len(body), 0)
    return pad(header) + pad(cert) + pad(tik) + pad(tmd) + body


def bytes_list(s):
    return bytes(int(x, 16) for x in s.replace(" ", "").replace("\n", "").replace("\t", "").split(","))


def build_cios(args, common_key):
    cert, tik, tmd, contents, key = parse(args.base, common_key)
    tid = u64(tmd, TMD_TITLE_ID)
    base_ios, base_ver = tid & 0xFF, u16(tmd, TMD_TITLE_VERSION)
    group = next((g for g in ET.parse(args.map).getroot() if g.get("name") == args.group), None)
    if group is None:
        sys.exit(f"{args.map}: no cIOS group {args.group!r}")
    base = next((b for b in group if int(b.get("ios")) == base_ios), None)
    if base is None:
        sys.exit(f"group {args.group!r} has no base IOS{base_ios}")
    if int(base.get("version")) != base_ver:
        sys.exit(f"the map wants IOS{base_ios} v{base.get('version')}, the WAD is v{base_ver}")
    by_cid = {c[0]: c for c in contents}
    listed = [int(c.get("id"), 16) for c in base.findall("content") if c.get("module") is None]
    if sorted(listed) != sorted(by_cid):
        sys.exit(f"the map's contents {sorted(map(hex, listed))} aren't the WAD's {sorted(map(hex, by_cid))}")

    for c in base.findall("content"):
        patches = c.findall("patch")
        if c.get("module") is not None or not patches:
            continue
        rec = by_cid[int(c.get("id"), 16)]
        data = bytearray(rec[3])
        for p in patches:
            off, size = int(p.get("offset"), 16), int(p.get("size"))
            orig, new = bytes_list(p.get("originalbytes")), bytes_list(p.get("newbytes"))
            if len(orig) != size or len(new) != size or data[off:off + size] != orig:
                sys.exit(f"content {rec[0]:08x}: the patch at 0x{off:x} doesn't fit this base")
            data[off:off + size] = new
        rec[3], rec[2] = bytes(data), TYPE_NORMAL
        print(f"  patched {rec[0]:08x} ({len(patches)} patches)")

    for c in base.findall("content"):
        name = c.get("module")
        if name is None:
            continue
        data = (Path(args.modules) / f"{name}.app").read_bytes()
        cid, at = int(c.get("id"), 16), int(c.get("tmdmoduleid"), 16)
        nxt = max(r[1] for r in contents) + 1
        if at == -1:
            contents.append([cid, nxt, TYPE_NORMAL, data])
        else:
            old = contents[at]
            contents.append([old[0], nxt, old[2], old[3]])
            contents[at] = [cid, old[1], TYPE_NORMAL, data]
        print(f"  module  {cid:08x} {name} ({len(data)} bytes)")

    for name in args.add_module:
        data = (Path(args.modules) / f"{name}.app").read_bytes()
        cid = max(r[0] for r in contents) + 1
        contents.append([cid, max(r[1] for r in contents) + 1, TYPE_NORMAL, data])
        print(f"  module  {cid:08x} {name} ({len(data)} bytes, added)")

    version = args.version if args.version is not None else int(group.get("version"))
    write_retitled(args, common_key, cert, tik, tmd, contents, key, version,
                   f"{args.group} on IOS{base_ios} v{base_ver}")


def copy_ios(args, common_key):
    """The IOS as it is, in another slot: same contents (the shared ones are already on a
    console that had it), same version unless --version."""
    cert, tik, tmd, contents, key = parse(args.base, common_key)
    version = args.version if args.version is not None else u16(tmd, TMD_TITLE_VERSION)
    write_retitled(args, common_key, cert, tik, tmd, contents, key, version,
                   f"unchanged copy of IOS{u64(tmd, TMD_TITLE_ID) & 0xFF} v{u16(tmd, TMD_TITLE_VERSION)}")


def write_retitled(args, common_key, cert, tik, tmd, contents, key, version, what):
    tid = u64(tmd, TMD_TITLE_ID)
    new_tid = (tid & ~0xFF) | args.slot
    tmd, tik = bytearray(tmd), bytearray(tik)
    tmd[TMD_TITLE_ID:TMD_TITLE_ID + 8] = struct.pack(">Q", new_tid)
    tmd[TMD_TITLE_VERSION:TMD_TITLE_VERSION + 2] = struct.pack(">H", version)
    # The title key is encrypted with the title ID as IV: again under the new one
    tik[TIK_TITLE_KEY:TIK_TITLE_KEY + 16] = aes_cbc(common_key, struct.pack(">Q", new_tid) + b"\0" * 8, key, True)
    tik[TIK_TITLE_ID:TIK_TITLE_ID + 8] = struct.pack(">Q", new_tid)
    tik[TIK_TITLE_VERSION:TIK_TITLE_VERSION + 2] = struct.pack(">H", version)
    wad = build(cert, bytes(tik), bytes(tmd), contents, key, args.zero_sig)
    Path(args.out).write_bytes(wad)
    print(f"{args.out}: {what}, slot {args.slot} (title {new_tid:016x}), "
          f"version {version}, {len(contents)} contents, {len(wad)} bytes")


def show(path, common_key):
    cert, tik, tmd, contents, key = parse(path, common_key)
    print(f"{path}\n  title {u64(tmd, TMD_TITLE_ID):016x}  version {u16(tmd, TMD_TITLE_VERSION)}  "
          f"boot index {u16(tmd, TMD_BOOT_INDEX)}  ticket title {u64(tik, TIK_TITLE_ID):016x} "
          f"version {u16(tik, TIK_TITLE_VERSION)}")
    def state(blob):
        n, e = signer_key(cert, blob[PAYLOAD:PAYLOAD + 0x40])
        h = hashlib.sha1(blob[PAYLOAD:]).digest()
        signed = pow(int.from_bytes(blob[4:0x104], "big"), e, n).to_bytes(256, "big")[-20:]
        if signed == h:
            return "genuinely signed"
        if h[0] == 0 and signed[0] == 0:
            return "fakesigned, " + ("zero signature (skipped by IOS_GetPreferredVersion)"
                                     if blob[4:12] == bytes(8) else "nonzero signature")
        return "BAD SIGNATURE"
    print(f"  tmd: {state(tmd)}\n  ticket: {state(tik)}")
    for cid, idx, typ, data in contents:
        kind = "ELF" if data[:4] == b"\x7fELF" else ""
        print(f"  content {cid:08x}  index {idx:2d}  type {typ:04x}  {len(data):7d} bytes  {kind}")


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("base", help="clean IOS WAD (or the WAD to show, with --show)")
    ap.add_argument("map", nargs="?", help="ciosmaps.xml")
    ap.add_argument("group", nargs="?", help="cIOS group name in the map")
    ap.add_argument("--modules", help="folder of the group's module .app files")
    ap.add_argument("--add-module", action="append", default=[], metavar="NAME",
                    help="append NAME.app from --modules as one more module")
    ap.add_argument("--slot", type=int, help="IOS slot to install to (3-255)")
    ap.add_argument("--version", type=int, help="title version (default: the group's)")
    ap.add_argument("--out", help="output WAD")
    ap.add_argument("--common-key", default=ROOT / ".tools" / "common-key.bin")
    ap.add_argument("--zero-sig", action="store_true", help="fakesign the TMD with a zero signature")
    ap.add_argument("--copy", action="store_true",
                    help="no cIOS: the base IOS unchanged, in --slot (Nintendont's stock IOS58 copy)")
    ap.add_argument("--show", action="store_true", help="list a WAD's title and contents")
    args = ap.parse_args()
    common_key = Path(args.common_key).read_bytes()
    if len(common_key) != 16:
        sys.exit("the common key must be 16 bytes")
    if args.show:
        show(args.base, common_key)
    elif args.copy:
        if not (args.slot and args.out) or not 3 <= args.slot <= 255 or args.map:
            ap.error("--copy needs --slot (3-255) and --out, and no map")
        copy_ios(args, common_key)
    elif not (args.map and args.group and args.modules and args.slot and args.out) or not 3 <= args.slot <= 255:
        ap.error("building needs map, group, --modules, --slot (3-255) and --out")
    else:
        build_cios(args, common_key)


if __name__ == "__main__":
    main()
