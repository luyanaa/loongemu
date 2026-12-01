#!/usr/bin/env python3
"""Attach to QEMU gdbstub, interrupt the target, dump raw memory."""
import socket, sys, time

def connect(port):
    s = socket.create_connection(("localhost", port), timeout=10)
    s.settimeout(15)
    return s

def readpkt(s):
    buf = b""
    while True:
        try:
            buf += s.recv(4096)
        except socket.timeout:
            raise TimeoutError(f"timeout, partial={buf!r}")
        while buf[:1] in (b"+", b"-"):
            buf = buf[1:]
        if b"$" in buf:
            i = buf.index(b"$")
            body = buf[i+1:]
            if b"#" in body:
                j = body.index(b"#")
                if len(body) >= j + 3:
                    s.sendall(b"+")
                    return body[:j].decode(errors="replace")

def cmd(s, d):
    cks = sum(d.encode()) & 0xff
    s.sendall(f"${d}#{cks:02x}".encode())
    return readpkt(s)

def main():
    port = int(sys.argv[1])
    addr = int(sys.argv[2], 0)
    nbytes = int(sys.argv[3], 0)
    s = connect(port)
    # interrupt
    s.sendall(b"\x03")
    stop = ""
    try:
        stop = readpkt(s)
    except TimeoutError:
        pass
    print("stop:", stop)
    left = nbytes
    off = 0
    out = bytearray()
    while left > 0:
        n = min(left, 1024)
        r = cmd(s, f"m{addr+off:x},{n:x}")
        if r.startswith("E") or r == "":
            print("read error at", hex(addr+off), r)
            break
        out += bytes.fromhex(r)
        off += n
        left -= n
    sys.stdout.buffer.write(bytes(out))

if __name__ == "__main__":
    main()
