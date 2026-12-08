#!/usr/bin/env python3
"""Independently check every pattern in src/sdk/df_offsets.h against the exe.

Usage: python re/verify_patterns.py <game.exe> [df_offsets.h]

Parses the header, scans .text, and requires for each entry:
  - exactly one match;
  - function: the match is at the declared RVA;
  - global: the match is at matchRva and the RIP-relative operand resolves to rva.
Exits 1 on any failure. The exe is only read. Standard library only.
"""
import os
import re
import struct
import sys


def sections(data):
    pe = struct.unpack_from("<I", data, 0x3C)[0]
    nsec = struct.unpack_from("<H", data, pe + 6)[0]
    opt = struct.unpack_from("<H", data, pe + 20)[0]
    out = {}
    for i in range(nsec):
        o = pe + 24 + opt + i * 40
        vsize, va, rsize, raw = struct.unpack_from("<IIII", data, o + 8)
        out[data[o:o + 8].rstrip(b"\0")] = (va, vsize, raw, rsize)
    return out, struct.unpack_from("<I", data, pe + 8)[0]


def matches(ida, blob):
    parts = [b"." if t == "??" else re.escape(bytes([int(t, 16)])) for t in ida.split()]
    rx = re.compile(b"(?=" + b"".join(parts) + b")", re.S)
    return [m.start() for m in rx.finditer(blob)]


def main():
    root = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
    header = sys.argv[2] if len(sys.argv) > 2 else os.path.join(root, "src", "sdk", "df_offsets.h")
    data = open(sys.argv[1], "rb").read()
    secs, stamp = sections(data)
    va, vsize, raw, rsize = secs[b".text"]
    text = data[raw:raw + min(vsize, rsize)]
    src = open(header).read()

    want = int(re.search(r"kPeTimestamp = (0x[0-9A-Fa-f]+)", src)[1], 16)
    failures = [] if stamp == want else [f"PE timestamp {stamp:#x} != {want:#x}"]

    funcs = re.findall(r'\bPattern (\w+)\{"\w+",\s*"([0-9A-F? ]+)",\s*0x([0-9A-F]+)\}', src)
    for name, ida, rva in funcs:
        found = [va + m for m in matches(ida, text)]
        if found != [int(rva, 16)]:
            failures.append(f"{name}: matches {[hex(x) for x in found[:4]]}, expected 0x{rva}")

    datas = re.findall(
        r'\bDataPattern (\w+)\{"\w+",\s*"([0-9A-F? ]+)",\s*0x([0-9A-F]+), (\d+), (\d+), 0x([0-9A-F]+)\}', src)
    for name, ida, rva, off, ilen, mrva in datas:
        found = matches(ida, text)
        if len(found) != 1 or va + found[0] != int(mrva, 16):
            failures.append(f"{name}: {len(found)} matches")
            continue
        disp = struct.unpack_from("<i", text, found[0] + int(off))[0]
        got = va + found[0] + int(ilen) + disp
        if got != int(rva, 16):
            failures.append(f"{name}: resolves to {got:#x}, expected 0x{rva}")

    declared = len(re.findall(r"constexpr (?:Data)?Pattern \w+\{", src))
    if declared != len(funcs) + len(datas):
        failures.append(f"parsed {len(funcs) + len(datas)} of {declared} entries")

    print("\n".join(failures))
    print(f"checked {len(funcs)} function and {len(datas)} data patterns: "
          f"{'FAIL (%d)' % len(failures) if failures else 'ALL UNIQUE AND CORRECT'}")
    sys.exit(1 if failures else 0)


if __name__ == "__main__":
    main()
