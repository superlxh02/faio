#!/usr/bin/env python3
"""Run a persistent echo server and its ten-message example client."""

import argparse
from pathlib import Path
import re
import socket
import subprocess
import tempfile
import time


def reserve_endpoint(protocol):
    kind = socket.SOCK_DGRAM if protocol == "udp" else socket.SOCK_STREAM
    with socket.socket(socket.AF_INET, kind) as probe:
        probe.bind(("127.0.0.1", 0))
        port = probe.getsockname()[1]
    return f"127.0.0.1:{port}", ("127.0.0.1", port)


def wait_for_server(process, protocol, address, log_path):
    deadline = time.monotonic() + 8
    family = socket.AF_UNIX if protocol == "unix" else socket.AF_INET
    kind = socket.SOCK_DGRAM if protocol == "udp" else socket.SOCK_STREAM
    while time.monotonic() < deadline:
        if process.poll() is not None:
            raise RuntimeError("echo server exited before becoming ready")
        if protocol == "unix":
            # The readiness message follows listen(); no probe connection is needed.
            log = log_path.read_text(encoding="utf-8", errors="replace")
            if Path(address).is_socket() and "Unix 回显服务监听 " in log:
                return
            time.sleep(0.03)
            continue
        try:
            with socket.socket(family, kind) as probe:
                probe.settimeout(0.2)
                probe.connect(address)
                if protocol == "udp":
                    probe.send(b"faio-ready")
                    if probe.recv(64) != b"faio-ready":
                        raise RuntimeError("readiness probe received an incorrect echo")
            return
        except (ConnectionError, FileNotFoundError, TimeoutError):
            time.sleep(0.03)
    raise TimeoutError("echo server did not become ready")


def run_pair(protocol, server, client):
    with tempfile.TemporaryDirectory(prefix="faio-echo-", dir="/tmp" if protocol == "unix" else None) as temporary:
        if protocol == "unix":
            endpoint = str(Path(temporary) / "echo.sock")
            address = endpoint
        else:
            endpoint, address = reserve_endpoint(protocol)
        log_path = Path(temporary) / "server.log"
        with log_path.open("wb") as server_log:
            process = subprocess.Popen([server, endpoint], stdout=server_log, stderr=server_log)
            try:
                wait_for_server(process, protocol, address, log_path)
                result = subprocess.run([client, endpoint], capture_output=True, text=True, encoding="utf-8", errors="replace", timeout=12)
                output = result.stdout + result.stderr
                if result.returncode:
                    raise RuntimeError(f"client exited with {result.returncode}:\n{output}")
                prefix = {"tcp": "hello tcp : ", "udp": "hello udp:", "unix": "hello unix:"}[protocol]
                expected = [str(number) for number in range(1, 11)]
                for label in ("发送：", "收到："):
                    messages = re.findall(re.escape(label + prefix) + r"(\d+)(?=\r?\n|$)", output)
                    if messages != expected:
                        raise RuntimeError(f"client did not report ten ordered {label} messages: {messages}\n{output}")
                if process.poll() is not None:
                    raise RuntimeError("echo server exited after the client disconnected")
                print(f"{protocol}: all ten messages echoed; server remains listening")
            except Exception:
                server_log.flush()
                print(log_path.read_text(encoding="utf-8", errors="replace"))
                raise
            finally:
                if process.poll() is None:
                    process.terminate()
                    try:
                        process.wait(timeout=3)
                    except subprocess.TimeoutExpired:
                        process.kill()
                        process.wait(timeout=3)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--protocol", choices=("tcp", "udp", "unix"), required=True)
    parser.add_argument("--server", required=True)
    parser.add_argument("--client", required=True)
    args = parser.parse_args()
    run_pair(args.protocol, str(Path(args.server).resolve()), str(Path(args.client).resolve()))


if __name__ == "__main__":
    main()
