#!/usr/bin/env python3
"""Read files from a Kryzen OS disk image on the host, without changing it.

The image is opened read-only: this never writes a byte, so it is safe on
the image the VM uses (storage/disk.img), even while the VM is shut down.

  python3 tools/kfs_read.py storage/disk.img ls [prefix]
  python3 tools/kfs_read.py storage/disk.img cat /kryzen/system/users.conf

Layout: kernel/diskfs.c (superblock at block 0, 512-byte file entries in the
table blocks and in extension chunks, up to 14 extents of 4 KB blocks each).
A whole-disk volume starts at sector 0; for an installed disk give the data
partition's first sector with --offset-sectors.
"""
import argparse, struct, sys

BLOCK = 4096
FS_PRIMARY = 512
FS_CHUNK = 512


def open_fs(path, offset_sectors):
    f = open(path, "rb")                       # read-only, always
    base = offset_sectors * 512
    f.seek(base)
    sb = f.read(BLOCK)
    if sb[:8] != b"JARVISFS":
        sys.exit(f"{path}: no Kryzen file system at sector {offset_sectors} (magic {sb[:8]!r})")
    version, bsize, total = struct.unpack_from("<IIQ", sb, 8)
    (bitmap_start, bitmap_blocks, table_start, table_blocks,
     data_start, chunk_count) = struct.unpack_from("<6I", sb, 24)
    chunks = struct.unpack_from("<31I", sb, 48)[:chunk_count]
    return f, base, dict(version=version, total=total, table_start=table_start, chunks=chunks)


def entries(f, base, sb):
    def table_at(block, count):
        f.seek(base + block * BLOCK)
        raw = f.read(count * 512)
        for i in range(count):
            e = raw[i * 512:(i + 1) * 512]
            used, is_dir, size, n_ext = struct.unpack_from("<IIQI", e, 0)
            if not used:
                continue
            ext = [struct.unpack_from("<II", e, 24 + 8 * k) for k in range(min(n_ext, 14))]
            path = e[136:392].split(b"\0", 1)[0].decode("utf-8", "replace")
            yield path, bool(is_dir), size, ext
    yield from table_at(sb["table_start"], FS_PRIMARY)
    for c in sb["chunks"]:
        yield from table_at(c, FS_CHUNK)


def read_file(f, base, size, ext):
    out = bytearray()
    for start, count in ext:
        f.seek(base + start * BLOCK)
        out += f.read(count * BLOCK)
    return bytes(out[:size])


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("image")
    ap.add_argument("cmd", choices=["ls", "cat"])
    ap.add_argument("path", nargs="?", default="/")
    ap.add_argument("--offset-sectors", type=int, default=0)
    a = ap.parse_args()
    f, base, sb = open_fs(a.image, a.offset_sectors)
    if a.cmd == "ls":
        for path, is_dir, size, _ in sorted(entries(f, base, sb)):
            if path.startswith(a.path):
                print(f"{'d' if is_dir else '-'} {size:>12}  {path}")
        return
    for path, is_dir, size, ext in entries(f, base, sb):
        if path == a.path and not is_dir:
            sys.stdout.buffer.write(read_file(f, base, size, ext))
            return
    sys.exit(f"no file {a.path}")


if __name__ == "__main__":
    main()
