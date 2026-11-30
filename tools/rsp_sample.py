#!/usr/bin/env python3
"""Sample the outer QEMU's (VMM's) CPU state through the gdbstub.

Repeatedly reads the LataMachine struct out of VMM memory, locates the
guest env (by the known dtb/x0 value and the pinned pc value), and prints
the guest register window around it - what a stalled head.S loop is
actually holding in its registers.
"""
import socket
import struct
import sys
import time


def connect(port):
    s = socket.create_connection(("localhost", port), timeout=10)
    s.settimeout(5)
    return s


def recvpkt(s):
    buf = b""
    while True:
        buf += s.recv(4096)
        while buf[:1] in (b"+", b"-"):
            buf = buf[1:]
        if b"$" in buf:
            i = buf.index(b"$")
            j = buf.index(b"#", i)
            if len(buf) >= j + 3:
                return buf[i + 1 : j]


def cmd(s, c):
    s.sendall(b"$" + c.encode() + b"#" + format(sum(c.encode()) & 0xFF, "02x").encode())
    return recvpkt(s)


def mem(s, addr, n):
    out = b""
    while len(out) < n:
        r = cmd(s, "m%016x,%x" % (addr + len(out), n - len(out)))
        if r.startswith(b"E"):
            return None
        out += bytes.fromhex(r.decode())
    return out


def main():
    port = int(sys.argv[1]) if len(sys.argv) > 1 else 1234
    rounds = int(sys.argv[2]) if len(sys.argv) > 2 else 6
    machine_addr = int(sys.argv[3], 0) if len(sys.argv) > 3 else 0xAA9D000
    s = connect(port)
    cmd(s, "?")
    for it in range(rounds):
        m = mem(s, machine_addr, 16384)
        if m is None:
            print("mem read failed at", hex(machine_addr))
            return
        dtb = struct.pack("<Q", 0x80100000)
        w = m.find(dtb)
        if w < 0:
            print(f"round {it}: env not found (dtb value absent)")
            time.sleep(1)
            continue
        # env.xregs[0] found; env.pc is at some offset after the 32 GPRs.
        x0 = machine_addr + w
        gprs = [struct.unpack_from("<Q", m, w + 8 * i)[0] for i in range(32)]
        # print the interesting ones
        print(f"round {it}: x0={gprs[0]:#x} x1={gprs[1]:#x} x2={gprs[2]:#x} "
              f"x8={gprs[8]:#x} x19={gprs[19]:#x} x23={gprs[23]:#x} "
              f"x30={gprs[30]:#x}")
        time.sleep(1)


if __name__ == "__main__":
    main()
