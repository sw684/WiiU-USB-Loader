#!/usr/bin/env python3
"""Copy .wua files to a FAT32 USB drive for WiiU USB Loader, splitting the ones too big for FAT32.

    python3 split-wua.py "D:/Games/Game One.wua" "D:/Games/Game Two.wua" E:/
    python3 split-wua.py ~/games/*.wua /media/usb

The destination is the USB drive (or any folder): files go to <destination>/wiiu/games/, unless the destination
already is a folder wiiu/games.

A file of up to 4 GiB - 64 KiB is copied as it is: wiiu/games/Game.wua (FAT32 can't hold 4 GiB or more).
A bigger one becomes a folder wiiu/games/Game.wua/ holding chunks 00, 01, 02, ... of 4 GiB - 64 KiB each (the last one
smaller). The loader joins them back in name order.

Python 3.6 or newer, no extra packages. Works on Windows, Linux and macOS.
"""
import argparse
import os
import shutil
import struct
import sys
import time

FAT32_LIMIT = 4 * 1024**3          # a FAT32 file must be smaller than this
CHUNK_SIZE = 0xFFFF0000            # largest 64 KiB multiple below that
BUF_SIZE = 8 * 1024 * 1024
ZARCHIVE_MAGIC = 0x169F52D6
ZARCHIVE_VERSION = 0x61BF3A01
GiB = 1024**3


def check_wua(path, size):
    """Returns None if path looks like a ZArchive (.wua), else the reason it doesn't."""
    if size < 144:
        return "too small to be a .wua"
    with open(path, "rb") as f:
        f.seek(size - 8)
        version, magic = struct.unpack(">II", f.read(8))
    if magic != ZARCHIVE_MAGIC:
        return "not a .wua (no ZArchive footer)"
    if version != ZARCHIVE_VERSION:
        return "unknown ZArchive version %08X" % version
    return None


def parts_for(target, size, chunk_size):
    if size <= chunk_size:
        return [(target, size)]
    count = (size + chunk_size - 1) // chunk_size
    return [(os.path.join(target, "%02d" % i), min(chunk_size, size - i * chunk_size)) for i in range(count)]


def copy_parts(src, parts, total, name):
    done = 0
    start = last = time.monotonic()
    with open(src, "rb") as fin:
        for path, size in parts:
            with open(path, "wb") as fout:
                left = size
                while left:
                    buf = fin.read(min(BUF_SIZE, left))
                    if not buf:
                        raise IOError("unexpected end of " + src)
                    fout.write(buf)
                    left -= len(buf)
                    done += len(buf)
                    now = time.monotonic()
                    if now - last >= 0.5 or done == total:
                        last = now
                        rate = done / max(now - start, 1e-6) / 1024**2
                        sys.stdout.write("\r  %s: %5.1f%%  %.2f / %.2f GiB  %.0f MiB/s   "
                                         % (name, 100.0 * done / total, done / GiB, total / GiB, rate))
                        sys.stdout.flush()
                fout.flush()
                os.fsync(fout.fileno())  # so a pulled drive doesn't lose the tail
    sys.stdout.write("\n")


def main():
    ap = argparse.ArgumentParser(description="Copy .wua files to a FAT32 USB drive for WiiU USB Loader, "
                                             "splitting the ones of 4 GiB or more into chunks.")
    ap.add_argument("wua", nargs="+", help=".wua file(s) to copy")
    ap.add_argument("destination", help="the USB drive (files go to wiiu/games/ on it), or its wiiu/games folder")
    ap.add_argument("--chunk-size", type=int, default=CHUNK_SIZE,
                    help="chunk size in bytes (default %d = 4 GiB - 64 KiB)" % CHUNK_SIZE)
    ap.add_argument("--dry-run", action="store_true", help="only show what would be written")
    args = ap.parse_args()

    if not 0 < args.chunk_size < FAT32_LIMIT:
        ap.error("--chunk-size must be 1 .. %d" % (FAT32_LIMIT - 1))
    dest = os.path.abspath(os.path.expanduser(args.destination))
    if not os.path.normpath(dest).lower().replace(os.sep, "/").endswith("/wiiu/games"):
        dest = os.path.join(dest, "wiiu", "games")

    # check everything before writing anything
    jobs, problems = [], []
    for src in args.wua:
        src = os.path.expanduser(src)
        name = os.path.basename(src)
        if not os.path.isfile(src):
            problems.append("%s: not a file" % src)
            continue
        size = os.path.getsize(src)
        why = check_wua(src, size)
        if why:
            problems.append("%s: %s" % (src, why))
            continue
        if not name.lower().endswith(".wua"):
            name += ".wua"  # the loader lists only names ending in .wua
        target = os.path.join(dest, name)
        if os.path.exists(target):
            problems.append("%s already exists; delete it first" % target)
            continue
        jobs.append((src, name, target, size))
    if problems:
        for p in problems:
            print("error: " + p, file=sys.stderr)
        return 1

    need = sum(j[3] for j in jobs)
    probe = dest
    while not os.path.exists(probe):
        probe = os.path.dirname(probe)
    free = shutil.disk_usage(probe).free
    print("%d file(s), %.2f GiB -> %s (%.2f GiB free)" % (len(jobs), need / GiB, dest, free / GiB))
    if need > free:
        print("error: not enough free space", file=sys.stderr)
        return 1

    for src, name, target, size in jobs:
        parts = parts_for(target, size, args.chunk_size)
        if len(parts) == 1:
            print("%s: %.2f GiB, fits FAT32 -> one file" % (name, size / GiB))
        else:
            print("%s: %.2f GiB -> %d chunks in %s%s" % (name, size / GiB, len(parts), target, os.sep))
        if args.dry_run:
            for path, n in parts:
                print("  %s  %d bytes" % (path, n))
            continue
        os.makedirs(target if len(parts) > 1 else dest, exist_ok=True)
        try:
            copy_parts(src, parts, size, name)
        except BaseException:
            # don't leave half a game behind for the loader to trip over
            for path, _ in parts:
                if os.path.exists(path):
                    os.remove(path)
            if len(parts) > 1 and os.path.isdir(target) and not os.listdir(target):
                os.rmdir(target)
            raise
    print("Done." if not args.dry_run else "Dry run: nothing written.")
    return 0


if __name__ == "__main__":
    try:
        sys.exit(main())
    except KeyboardInterrupt:
        print("\ncancelled (partial copy removed)", file=sys.stderr)
        sys.exit(130)
