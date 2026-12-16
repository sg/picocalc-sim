#!/usr/bin/env python3
# Drives tests/uart through picocalc-sim's UART TCP servers, as a terminal program on each UART's
# far end would: answers each READY line on that UART, wants UART PASS back over UART0, and checks
# that a second client is turned away and that a client can connect again after one leaves.
#   ci/uart-tcp-client.py PORT0 PORT1
import socket
import sys
import time


def connect(port, deadline):
    while True:
        try:
            return socket.create_connection(("127.0.0.1", port), timeout=1)
        except OSError:
            if time.time() > deadline:
                raise
            time.sleep(0.005)


def read_until(sock, got, wants, deadline):
    while not any(w in got for w in wants):
        if time.time() > deadline:
            sys.exit("no %s within the time; got %r" % (" or ".join(w.decode() for w in wants), got))
        try:
            data = sock.recv(4096)
        except socket.timeout:
            continue
        if not data:
            sys.exit("the server closed the connection; got %r" % got)
        got += data
    return got


def closed_within(sock, seconds):
    sock.settimeout(seconds)
    try:
        return sock.recv(1) == b""
    except socket.timeout:
        return False
    except ConnectionResetError:
        return True


port0, port1 = int(sys.argv[1]), int(sys.argv[2])
deadline = time.time() + 60
uart0 = connect(port0, deadline)
uart1 = connect(port1, deadline)

second = connect(port0, deadline)
if not closed_within(second, 2):
    sys.exit("a second client on UART0 was let in")
print("a second client is turned away")

# The firmware is still sending the line until its newline arrives, so answering sooner, as a fast
# far end on the chip could, finds it busy.
got = read_until(uart0, b"", [b"UART0 READY\r\n"], deadline)
uart0.sendall(b"hello uart\r")
got = read_until(uart0, got, [b"UART1 READY\r\n"], deadline)
uart1.sendall(b"abc")
got = read_until(uart0, got, [b"UART PASS", b"UART FAIL"], deadline)
start = max(got.find(b"UART PASS"), got.find(b"UART FAIL"))
line = read_until(uart0, got[start:], [b"\n"], deadline)
result = line.split(b"\n")[0].strip().decode()
if not result.startswith("UART PASS"):
    sys.exit(result)
print("input over TCP " + result.split(": ", 1)[1])

uart1.close()
again = connect(port1, deadline)
if closed_within(again, 0.5):
    sys.exit("UART1 turned away a client after the last one left")
print("a client can connect again")
