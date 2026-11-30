#!/usr/bin/env python3
"""Minimal RSP client: attach to QEMU gdbstub, sample CPU state."""
import socket, sys, time

def connect(port=1234):
    s = socket.create_connection(("localhost", port), timeout=10)
    s.settimeout(10)
    return s

def readpkt(s):
    buf = b""
    while True:
        try:
            buf += s.recv(4096)
        except socket.timeout:
            raise TimeoutError(f"timeout, partial={buf!r}")
        # strip leading acks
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

def reg(s, n):
    r = cmd(s, f"p{n:x}")
    # reply is little-endian hex bytes; parse to int
    if r.startswith("E") or r == "":
        return r
    b = bytes.fromhex(r)
    return int.from_bytes(b, "little")

def main():
    port = int(sys.argv[1]) if len(sys.argv) > 1 else 1234
    samples = int(sys.argv[2]) if len(sys.argv) > 2 else 3
    s = connect(port)
    print("thread:", cmd(s, "qfThreadInfo"))
    cmd(s, "c")  # discard; will block... instead do resume manually
if __name__ == "__main__":
    pass
