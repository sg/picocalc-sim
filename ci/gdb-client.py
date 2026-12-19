#!/usr/bin/env python3
"""Debugs tests/gdb over picocalc-sim's GDB server as GDB would, and exits nonzero at the first
thing that goes wrong: halting on attach and on request, a breakpoint, a step, write and read
watchpoints, the names monitor uses, a breakpoint with a condition and fault, stack overflow and
null pointer stops set with monitor, the calls monitor backtrace finds, the profile monitor profile
takes, the instructions monitor history lists, memory and register access through each core,
stopping at the firmware's BKPT and stepping past it, programming flash, and a reset that halts at
the boot ROM's reset vector.

    ci/gdb-client.py PORT ELF
"""
import re
import socket
import struct
import sys
import time


def symbols(path):
    data = open(path, "rb").read()
    shoff, = struct.unpack_from("<I", data, 0x20)
    shentsize, shnum = struct.unpack_from("<HH", data, 0x2E)
    sections = [struct.unpack_from("<IIIIIIIIII", data, shoff + i * shentsize) for i in range(shnum)]
    found = {}
    for sh in sections:
        if sh[1] != 2:  # SHT_SYMTAB
            continue
        strtab = sections[sh[6]]
        for off in range(sh[4], sh[4] + sh[5], 16):
            name, value = struct.unpack_from("<II", data, off)
            end = data.index(b"\0", strtab[4] + name)
            found[data[strtab[4] + name:end].decode()] = value
    return found


class Fail(Exception):
    pass


def check(ok, what):
    if not ok:
        raise Fail(what)
    print("ok   " + what)


class Client:
    def __init__(self, port):
        deadline = time.time() + 20
        while True:
            try:
                self.sock = socket.create_connection(("127.0.0.1", port), timeout=5)
                break
            except OSError:
                if time.time() > deadline:
                    raise
                time.sleep(0.2)
        self.buf = b""
        self.ack = True
        self.console = ""

    def send(self, body):
        if isinstance(body, str):
            body = body.encode("latin-1")
        self.sock.sendall(b"$" + body + b"#%02x" % (sum(body) & 0xFF))

    def receive(self, timeout=10):
        deadline = time.time() + timeout
        while True:
            start = self.buf.find(b"$")
            end = self.buf.find(b"#", start)
            if start >= 0 and end >= 0 and len(self.buf) >= end + 3:
                body = self.buf[start + 1:end].decode("latin-1")
                self.buf = self.buf[end + 3:]
                if self.ack:
                    self.sock.sendall(b"+")
                # Console output, as a monitor command's answer comes.
                if body.startswith("O") and body != "OK":
                    self.console += bytes.fromhex(body[1:]).decode()
                    continue
                return body
            left = deadline - time.time()
            if left <= 0:
                raise Fail("no reply from the server")
            self.sock.settimeout(left)
            try:
                data = self.sock.recv(65536)
            except socket.timeout:
                continue
            if not data:
                raise Fail("the server closed the connection")
            self.buf += data

    def ask(self, body, timeout=10):
        self.send(body)
        return self.receive(timeout)

    def read(self, addr, n):
        reply = self.ask("m%x,%x" % (addr, n))
        if reply.startswith("E"):
            raise Fail("reading %d bytes at %08x: %s" % (n, addr, reply))
        return bytes.fromhex(reply)

    def read32(self, addr):
        return struct.unpack("<I", self.read(addr, 4))[0]

    def reg(self, n):
        return struct.unpack("<I", bytes.fromhex(self.ask("p%x" % n)))[0]

    def set_reg(self, n, v):
        return self.ask("P%x=%s" % (n, struct.pack("<I", v).hex()))


def escape(data):
    out = bytearray()
    for b in data:
        if b in b"#$}*":
            out += bytes([0x7D, b ^ 0x20])
        else:
            out.append(b)
    return bytes(out)


def main():
    port, elf = int(sys.argv[1]), sys.argv[2]
    sym = symbols(elf)
    count, counter, release = sym["count"] & ~1, sym["counter"], sym["release"]
    pc = 15
    g = Client(port)

    supported = g.ask("qSupported:multiprocess+;swbreak+;hwbreak+;vContSupported+")
    check("qXfer:features:read+" in supported and "QStartNoAckMode+" in supported, "qSupported: " + supported)
    check(g.ask("QStartNoAckMode") == "OK", "no-ack mode")
    g.ack = False

    xml = g.ask("qXfer:features:read:target.xml:0,3fff")
    check(xml.startswith("l") and "org.gnu.gdb.arm.m-profile" in xml, "target description")
    rp2350 = "org.gnu.gdb.arm.secext" in xml
    memory_map = g.ask("qXfer:memory-map:read::0,3fff")
    check('type="flash" start="0x10000000"' in memory_map, "memory map with flash")

    check(g.ask("?").startswith("T02"), "halted on attach")
    regs = g.ask("g")
    check(len(regs) == (480 if rp2350 else 168), "all registers read (%d hex digits)" % len(regs))
    threads = g.ask("qfThreadInfo")
    check(threads == "m1,2", "a thread for each core")

    # Emulated time stands still while halted.
    before = g.read32(counter)
    time.sleep(0.3)
    check(g.read32(counter) == before, "counter %d stays put while halted" % before)
    g.send("vCont;c")
    time.sleep(1)
    g.sock.sendall(b"\x03")
    check(g.receive().startswith("T02"), "halted again on request")
    after = g.read32(counter)
    check(after > before, "counter moved on from %d to %d while running" % (before, after))

    check(g.ask("Z1,%x,2" % count) == "OK", "breakpoint set at count (%08x)" % count)
    stop = g.ask("vCont;c")
    check(stop.startswith("T05") and g.reg(pc) == count, "stopped at the breakpoint: " + stop)
    first = struct.unpack("<H", g.read(count, 2))[0]
    length = 4 if first >> 11 in (0x1D, 0x1E, 0x1F) else 2
    check(g.ask("vCont;s:1;c").startswith("T05") and g.reg(pc) == count + length, "stepped one instruction")
    check(g.ask("z1,%x,2" % count) == "OK", "breakpoint removed")

    # A watchpoint stops after the instruction making the access, as the chip's DWT does.
    before = g.read32(counter)
    check(g.ask("Z2,%x,4" % counter) == "OK", "write watchpoint set on counter (%08x)" % counter)
    stop = g.ask("vCont;c")
    check(stop.startswith("T05") and ("watch:%x;" % counter) in stop and g.read32(counter) == before + 1,
          "stopped once counter went from %d to %d: %s" % (before, g.read32(counter), stop))
    check(g.ask("z2,%x,4" % counter) == "OK", "write watchpoint removed")
    check(g.ask("Z3,%x,4" % release) == "OK", "read watchpoint set on release (%08x)" % release)
    stop = g.ask("vCont;c")
    check(stop.startswith("T05") and ("rwatch:%x;" % release) in stop, "stopped once release was read: " + stop)
    check(g.ask("z3,%x,4" % release) == "OK", "read watchpoint removed")
    # The names monitor's commands use come from the ELF file the firmware was started from.
    g.console = ""
    check(g.ask("qRcmd," + b"symbols".hex()) == "OK" and "functions and" in g.console and ".elf" in g.console,
          "monitor symbols: " + g.console.strip())
    # The profiler samples from here to the breakpoint below, and history records what runs.
    g.console = ""
    check(g.ask("qRcmd," + b"profile start calls".hex()) == "OK" and "Sampling every 100 us" in g.console,
          "monitor profile start: " + g.console.strip())
    g.console = ""
    check(g.ask("qRcmd," + b"history on".hex()) == "OK" and "Recording what each core runs." in g.console,
          "monitor history on: " + g.console.strip())
    # A breakpoint set with monitor decides for itself whether to halt, which GDB sees as a SIGTRAP.
    target = g.read32(counter) + 3
    g.console = ""
    check(g.ask("qRcmd," + ("break count if counter == %d" % target).encode().hex()) == "OK" and
          "Added" in g.console, "monitor break with a condition: " + g.console.strip())
    stop = g.ask("vCont;c")
    check(stop.startswith("T05") and g.reg(pc) == count and g.read32(counter) == target,
          "stopped at count once counter was %d: %s" % (g.read32(counter), stop))
    g.console = ""
    check(g.ask("qRcmd," + b"backtrace".hex()) == "OK" and g.console.startswith("#0  %08x  count\n" % count) and
          "  main+0x" in g.console, "monitor backtrace: " + " / ".join(g.console.strip().splitlines()))
    g.console = ""
    check(g.ask("qRcmd," + b"profile 5".hex()) == "OK" and "with callers" in g.console and
          re.search(r"Core 0: [0-9.]+ s sampled", g.console) and
          re.search(r"\n +[0-9.]+% +[0-9.]+% +[0-9.]+  \w+\n", g.console),
          "monitor profile: " + " / ".join(g.console.strip().splitlines()[:4]))
    g.console = ""
    check(g.ask("qRcmd," + b"profile stop".hex()) == "OK" and "Sampling stopped." in g.console and
          g.ask("qRcmd," + b"profile clear".hex()) == "OK", "monitor profile stop: " + g.console.strip())
    # The last instruction core 0 ran before the breakpoint at count is the branch or call that led there.
    g.console = ""
    listed = g.ask("qRcmd," + b"history 6 core 0".hex()) == "OK" and g.console.strip().splitlines()
    check(listed and re.match(r"core 0, the newest last; \d+ instructions are kept:$", listed[0]) and
          len([l for l in listed if re.match(r"[| ]{5}[0-9a-f]{8}  \S", l)]) == 6 and
          re.match(r"[| ]{5}[0-9a-f]{8}  (bl?|b\w\w)(\.n|\.w)? 0x%x +\(" % count, listed[-1]),
          "monitor history: " + " / ".join(listed[-2:] if listed else []))
    g.console = ""
    check(g.ask("qRcmd," + b"history off".hex()) == "OK" and "Recording stopped" in g.console and
          g.ask("qRcmd," + b"history clear".hex()) == "OK", "monitor history off: " + g.console.strip())
    g.console = ""
    check(g.ask("qRcmd," + b"clear count".hex()) == "OK" and "Removed 1 breakpoint." in g.console,
          "monitor clear: " + g.console.strip())
    g.console = ""
    check(g.ask("qRcmd," + b"on fault".hex()) == "OK" and "Added" in g.console,
          "monitor on fault: " + g.console.strip())
    g.console = ""
    check(g.ask("qRcmd," + b"stops".hex()) == "OK" and "fault on any core; halts" in g.console,
          "monitor stops: " + g.console.strip())
    g.console = ""
    check(g.ask("qRcmd," + b"on stack-overflow core 0 log".hex()) == "OK" and "Added" in g.console,
          "monitor on stack-overflow: " + g.console.strip())
    g.console = ""
    check(g.ask("qRcmd," + b"on null-pointer once".hex()) == "OK" and "Added" in g.console,
          "monitor on null-pointer: " + g.console.strip())
    g.console = ""
    check(g.ask("qRcmd," + b"stops".hex()) == "OK" and "stack-overflow core 0 below" in g.console and
          "null-pointer on any core or DMA, once; halts" in g.console,
          "monitor stops with a stack overflow and a null pointer stop: " + " / ".join(g.console.strip().splitlines()))
    check(g.ask("qRcmd," + b"off all".hex()) == "OK", "monitor off all")

    # main keeps sleep_ms's argument in r0 across the call to count, so r0 goes back as it was.
    r0 = g.reg(0)
    check(g.set_reg(0, 0x12345678) == "OK" and g.reg(0) == 0x12345678, "r0 written and read back")
    g.set_reg(0, r0)
    check(g.read32(0xD0000000) == 0, "core 0 reads its SIO CPUID as 0")
    check(g.ask("Hg2") == "OK" and g.read32(0xD0000000) == 1, "core 1 reads its SIO CPUID as 1")
    check(g.ask("Hg1") == "OK", "back on core 0")

    value = struct.pack("<I", 0x2324245D)  # needs escaping: '#', '$', '}'
    check(g.ask(b"X%x,4:" % release + escape(value)) == "OK", "release written with X")
    check(g.read(release, 4) == value, "release reads back")
    stop = g.ask("vCont;c")
    at = g.reg(pc)
    check(stop.startswith("T05") and g.read(at, 2) == b"\x00\xbe", "stopped at the BKPT at %08x" % at)
    g.set_reg(pc, at + 2)
    g.send("vCont;c")
    time.sleep(0.5)
    g.sock.sendall(b"\x03")
    check(g.receive().startswith("T02"), "ran on past the BKPT")

    block = 0x10100000
    data = bytes((i * 7 + 3) & 0xFF for i in range(4096))
    check(g.ask("vFlashErase:%x,1000" % block) == "OK", "flash sector erased")
    for off in range(0, len(data), 1024):
        reply = g.ask(b"vFlashWrite:%x:" % (block + off) + escape(data[off:off + 1024]))
        if reply != "OK":
            raise Fail("vFlashWrite at %08x: %s" % (block + off, reply))
    check(g.ask("vFlashDone") == "OK", "flash written")
    check(g.read(block, 4096) == data, "flash reads back what was written")
    check(g.ask("M%x,4:00000000" % block).startswith("E"), "flash refuses a plain memory write")

    check(g.ask("qRcmd," + b"reset halt".hex()) == "OK", "monitor reset halt")
    vector = g.read32(4) & ~1
    check(g.reg(pc) == vector, "halted at the boot ROM's reset vector %08x" % vector)
    g.send("vCont;c")
    time.sleep(0.3)
    check(g.ask("D") == "OK", "detached")
    print("console: " + g.console.strip().replace("\n", "; "))


try:
    main()
except Fail as e:
    print("FAIL " + str(e))
    sys.exit(1)
