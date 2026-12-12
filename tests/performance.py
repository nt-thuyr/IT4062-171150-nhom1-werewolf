"""Bounded login/PING load test using only the Python standard library."""

import argparse
import math
import os
from pathlib import Path
import selectors
import socket
import statistics
import struct
import subprocess
import sys
import threading
import time


ROOT = Path(__file__).resolve().parents[1]
ADDRESS = ("127.0.0.1", 5555)
TIMEOUT = 5
# include/protocol.h and src/common/protocol.c: type, length, request_id, status.
HEADER = struct.Struct("!BHIB")
HEARTBEAT = struct.Struct("!QQ")
MAX_BODY = 4096
MSG_LOGIN_REQ = 0x01
MSG_PING = 0xF0
MSG_PONG = 0xF1
MSG_RESPONSE = 0xFF


def frame(kind, request_id, body):
    return HEADER.pack(kind, len(body), request_id, 0) + body


def recv_exact(sock, size, deadline):
    data = bytearray()
    while len(data) < size:
        remaining = deadline - time.monotonic()
        if remaining <= 0:
            raise TimeoutError("frame receive timed out")
        sock.settimeout(remaining)
        chunk = sock.recv(size - len(data))
        if not chunk:
            raise ConnectionError("connection closed before full frame")
        data.extend(chunk)
    return bytes(data)


def recv_frame(sock):
    deadline = time.monotonic() + TIMEOUT
    kind, length, request_id, status = HEADER.unpack(
        recv_exact(sock, HEADER.size, deadline))
    if length > MAX_BODY:
        raise ValueError(f"invalid frame body length: {length}")
    return kind, request_id, status, recv_exact(sock, length, deadline)


def wait_ready(server):
    """Wait for this child process, without consuming a client slot as a probe."""
    output = bytearray()
    deadline = time.monotonic() + TIMEOUT
    with selectors.DefaultSelector() as selector:
        selector.register(server.stdout, selectors.EVENT_READ)
        while b"Listening on 127.0.0.1:5555\n" not in output:
            remaining = deadline - time.monotonic()
            if remaining <= 0 or not selector.select(remaining):
                raise TimeoutError("server startup timed out")
            chunk = os.read(server.stdout.fileno(), 4096)
            if not chunk:
                raise RuntimeError("server failed to start; check that port 5555 is free")
            output.extend(chunk)
            if len(output) > 8192:
                raise RuntimeError("unexpected server startup output")
    if server.poll() is not None:
        raise RuntimeError("server exited during startup")


def stop_server(server):
    # Same terminate / wait / kill fallback as tests/lobby.py.
    if server.poll() is None:
        server.terminate()
        try:
            server.wait(timeout=2)
        except subprocess.TimeoutExpired:
            server.kill()
            server.wait()
    server.stdout.close()


def run_client(index, requests, start, logged_in, stopping, result):
    try:
        start.wait(timeout=TIMEOUT)
        with socket.create_connection(ADDRESS, timeout=TIMEOUT) as sock:
            # LOGIN uses raw username bytes, not the length-prefixed Name format.
            username = f"perf_{index:02d}".encode("ascii")
            sock.sendall(frame(MSG_LOGIN_REQ, 1, username))
            if recv_frame(sock) != (MSG_RESPONSE, 1, 0, b""):
                raise ValueError("invalid LOGIN response or request_id")
            result["connected"] = True
            # Keep every connection open until all clients have logged in.
            logged_in.wait(timeout=TIMEOUT)
            for number in range(requests):
                if stopping.is_set():
                    raise RuntimeError("test interrupted")
                request_id = number + 2
                sent_ms = time.monotonic_ns() // 1_000_000
                body = HEARTBEAT.pack(sent_ms, 0)
                sock.settimeout(TIMEOUT)
                before = time.perf_counter_ns()
                sock.sendall(frame(MSG_PING, request_id, body))
                kind, reply_id, status, reply = recv_frame(sock)
                if (kind, reply_id, status, len(reply)) != (MSG_PONG, request_id, 0, 16):
                    raise ValueError("invalid PONG frame, status or request_id")
                echoed, server_now = HEARTBEAT.unpack(reply)
                if echoed != sent_ms or server_now == 0:
                    raise ValueError("invalid PONG heartbeat data")
                result["latencies"].append((time.perf_counter_ns() - before) / 1_000_000)
    except threading.BrokenBarrierError:
        result["error"] = "client synchronization failed"
        logged_in.abort()
    except Exception as error:
        result["error"] = f"{type(error).__name__}: {error}"
        logged_in.abort()


def parse_args():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--clients", type=int, default=50, help="concurrent clients, 1-64 (default: 50)")
    parser.add_argument("--requests", type=int, default=100, help="PINGs per client (default: 100)")
    args = parser.parse_args()
    if not 1 <= args.clients <= 64:
        parser.error("--clients must be between 1 and 64")
    if not 1 <= args.requests <= 0xFFFFFFFE:
        parser.error("--requests must be between 1 and 4294967294 (u32 request IDs)")
    return args


def main():
    args = parse_args()
    executable = ROOT / "build" / "server"
    if not executable.is_file():
        print("ERROR: build/server is missing; run make first.", file=sys.stderr)
        return 1

    results = [{"connected": False, "latencies": [], "error": None}
               for _ in range(args.clients)]
    start = threading.Barrier(args.clients + 1)
    logged_in = threading.Barrier(args.clients)
    stopping = threading.Event()
    threads = []
    server = None
    failure = None
    interrupted = False
    started = None
    elapsed = 0.0
    try:
        server = subprocess.Popen([str(executable), ADDRESS[0]], cwd=ROOT,
                                  stdin=subprocess.DEVNULL, stdout=subprocess.PIPE,
                                  stderr=subprocess.DEVNULL)
        wait_ready(server)
        for index, result in enumerate(results):
            thread = threading.Thread(target=run_client,
                                      args=(index, args.requests, start, logged_in, stopping, result))
            thread.start()
            threads.append(thread)
        started = time.perf_counter()
        start.wait(timeout=TIMEOUT)
        for thread in threads:
            thread.join()
        elapsed = time.perf_counter() - started
        if server.poll() is not None:
            raise RuntimeError(f"server exited during test (code {server.returncode})")
    except KeyboardInterrupt:
        interrupted = True
        failure = "interrupted by Ctrl+C"
    except Exception as error:
        failure = f"{type(error).__name__}: {error}"
    finally:
        stopping.set()
        start.abort()
        logged_in.abort()
        if server is not None:
            stop_server(server)
        for thread in threads:
            thread.join()
        if started is not None and elapsed == 0:
            elapsed = time.perf_counter() - started

    latencies = sorted(value for result in results for value in result["latencies"])
    completed = len(latencies)
    requested = args.clients * args.requests
    connected = sum(result["connected"] for result in results)
    errors = [f"client {index}: {result['error']}" for index, result in enumerate(results)
              if result["error"] is not None]
    if failure is not None:
        errors.insert(0, failure)
    if (connected != args.clients or completed != requested) and not errors:
        errors.append("incomplete client logins or PING requests")
    average = statistics.mean(latencies) if latencies else 0.0
    p95 = latencies[math.ceil(0.95 * completed) - 1] if latencies else 0.0
    maximum = latencies[-1] if latencies else 0.0
    print(f"clients={args.clients}\nconnected={connected}\nrequests={requested}")
    print(f"completed={completed}\nerrors={len(errors)}\ntime={elapsed:.3f} s")
    print(f"throughput={completed / elapsed if elapsed else 0:.2f} req/s")
    print(f"average_latency={average:.3f} ms\np95_latency={p95:.3f} ms\nmax_latency={maximum:.3f} ms")
    for error in errors[:5]:
        print(f"ERROR: {error}", file=sys.stderr)
    if len(errors) > 5:
        print(f"ERROR: {len(errors) - 5} further client errors omitted", file=sys.stderr)
    return 130 if interrupted else (1 if errors else 0)


if __name__ == "__main__":
    sys.exit(main())
