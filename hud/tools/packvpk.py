#!/usr/bin/env python3
"""Packs a compiled addon folder into a VPK the way CS2's Workshop Manager does.

    python hud/tools/packvpk.py <addon folder> <output folder> <name> [--skip <relative path> ...]

Writes <name>_dir.vpk + <name>_000.vpk: VPK version 2, one archive, files in path order, the tree
grouped by extension and folder in the order they are first seen, an MD5 for each 1 MiB of the
archive, then the tree / archive-section / whole-file MD5s and no signature. Repacking the files of
Workshop item 3827905393 (published from Workshop Tools, 2026-11-27) gave both files byte for byte
(2026-12-03). The Workshop item stores the files under the item id, so <name> is the item id.
ServerConfig.vdf and the tool caches are left out unless they are not in the folder anyway.
"""
import argparse
import hashlib
import os
import struct
import sys
import zlib

# Never in an upload: the tools write these next to the compiled files.
ALWAYS_SKIP = {"ServerConfig.vdf", "tools_thumbnail_cache.sqlite3", "tools_thumbnail_cache.sqlite3-shm",
               "tools_thumbnail_cache.sqlite3-wal", "tools_asset_info.bin"}
SKIP_DIRS = {"_bakeresourcecache", "_iconcache"}
CHUNK = 1 << 20


def collect(src, skip):
    files = []
    for root, dirs, names in os.walk(src):
        dirs[:] = [d for d in dirs if d not in SKIP_DIRS]
        for n in names:
            rel = os.path.relpath(os.path.join(root, n), src).replace(os.sep, "/")
            if rel in skip or rel in ALWAYS_SKIP:
                continue
            if "." not in n:
                sys.exit(f"packvpk: {rel} has no extension")
            files.append(rel)
    return sorted(files)


def pack(src, out, name, skip):
    files = collect(src, skip)
    if not files:
        sys.exit(f"packvpk: nothing to pack in {src}")
    data = bytearray()
    tree = {}  # ext -> folder -> [(stem, crc, offset, length)], in first-seen order
    for rel in files:
        blob = open(os.path.join(src, rel), "rb").read()
        folder, base = rel.rsplit("/", 1) if "/" in rel else (" ", rel)
        stem, ext = base.rsplit(".", 1)
        tree.setdefault(ext, {}).setdefault(folder, []).append((stem, zlib.crc32(blob) & 0xFFFFFFFF, len(data), len(blob)))
        data += blob

    t = bytearray()
    for ext, folders in tree.items():
        t += ext.encode() + b"\0"
        for folder, entries in folders.items():
            t += folder.encode() + b"\0"
            for stem, crc, off, length in entries:
                # crc, preload bytes, archive index, offset, length, terminator
                t += stem.encode() + b"\0" + struct.pack("<IHHIIH", crc, 0, 0, off, length, 0xFFFF)
            t += b"\0"
        t += b"\0"
    t += b"\0"

    archive_md5 = bytearray()
    for start in range(0, len(data), CHUNK):
        chunk = bytes(data[start:start + CHUNK])
        archive_md5 += struct.pack("<III", 0, start, len(chunk)) + hashlib.md5(chunk).digest()

    header = struct.pack("<7I", 0x55AA1234, 2, len(t), 0, len(archive_md5), 48, 0)
    tree_md5 = hashlib.md5(bytes(t)).digest()
    archive_section_md5 = hashlib.md5(bytes(archive_md5)).digest()
    whole_md5 = hashlib.md5(header + bytes(t) + bytes(archive_md5) + tree_md5 + archive_section_md5).digest()

    os.makedirs(out, exist_ok=True)
    with open(os.path.join(out, name + "_dir.vpk"), "wb") as f:
        f.write(header + t + archive_md5 + tree_md5 + archive_section_md5 + whole_md5)
    with open(os.path.join(out, name + "_000.vpk"), "wb") as f:
        f.write(data)
    print(f"packvpk: {len(files)} files, {len(data)} bytes -> {os.path.join(out, name)}_dir.vpk / _000.vpk")


def main():
    p = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    p.add_argument("src")
    p.add_argument("out")
    p.add_argument("name")
    p.add_argument("--skip", action="append", default=[], help="a path relative to src to leave out")
    a = p.parse_args()
    pack(a.src, a.out, a.name, set(a.skip))


if __name__ == "__main__":
    main()
