#!/usr/bin/env python3
"""Strip an arm64 EFI zboot container (Alpine's vmlinuz-virt) into the plain
arm64 Image the machine boots directly.

The zboot layout (drivers/firmware/efi/libstub/zboot-header.S): an MZ stub,
the magic 'zimg', a u32 payload offset, a u32 payload size, then the 16-byte
type string ('gzip' for these images). The payload is a gzip stream that may
be followed by more data, so decompression must stop at the stream end, not
at EOF.
"""
import struct
import sys
import zlib


def main() -> int:
    if len(sys.argv) != 3:
        print("usage: extract_arm64_zboot.py <vmlinuz> <Image-out>", file=sys.stderr)
        return 2
    data = open(sys.argv[1], "rb").read()
    if data[4:8] != b"zimg":
        # Not a zboot container: maybe already a plain Image.
        if data[0x38:0x3C] == b"ARM\x64":
            open(sys.argv[2], "wb").write(data)
            print(f"not a zboot container; plain Image copied ({len(data)} bytes)")
            return 0
        print("no zimg magic and no ARMd Image header", file=sys.stderr)
        return 1
    off = struct.unpack("<I", data[8:12])[0]
    size = struct.unpack("<I", data[12:16])[0]
    payload = data[off : off + size] if size else data[off:]
    img = zlib.decompressobj(wbits=31).decompress(payload)
    if img[0x38:0x3C] != b"ARM\x64":
        print("decompressed payload has no arm64 Image magic", file=sys.stderr)
        return 1
    open(sys.argv[2], "wb").write(img)
    print(f"extracted Image: {len(img)} bytes "
          f"(image_size 0x{struct.unpack('<Q', img[16:24])[0]:x})")
    return 0


if __name__ == "__main__":
    sys.exit(main())
