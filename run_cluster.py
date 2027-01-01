"""Run a local NM + two storage servers; Ctrl+C or SIGTERM stops this cluster."""
import argparse
import os
from pathlib import Path
import secrets
import shlex
import signal
import socket
import subprocess
import sys
import time

ROOT = Path(__file__).resolve().parent
STOP_SIGNALS = [getattr(signal, name) for name in ("SIGINT", "SIGTERM", "SIGHUP") if hasattr(signal, name)]

def stop(signum, frame):
    raise KeyboardInterrupt

def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--port", type=int, default=7000)
    parser.add_argument("--data", type=Path, default=ROOT / "data")
    parser.add_argument("--secret", help="Override DOCSPP_CLUSTER_SECRET for the server processes")
    args = parser.parse_args()
    if not 1024 <= args.port <= 65531:
        parser.error("Choose a base port between 1024 and 65531")
    shared = args.secret if args.secret is not None else os.environ.get("DOCSPP_CLUSTER_SECRET")
    if shared == "":
        parser.error("The cluster secret cannot be empty")
    server_env = {**os.environ, "DOCSPP_CLUSTER_SECRET": shared or secrets.token_hex(32)}
    data = args.data.resolve()
    data.mkdir(parents=True, exist_ok=True)
    extension = ".exe" if os.name == "nt" else ""
    required = [name + extension for name in ("nameserver", "storage", "client")]
    if os.name == "nt":
        required.append("libwinpthread-1.dll")
    if not all((ROOT / "bin" / name).is_file() for name in required):
        subprocess.run([sys.executable, str(ROOT / "build.py")], check=True)
    processes, logs = [], []

    def start(program, arguments, label, port, registration_log=None):
        # Refuse to connect new storage to somebody else's existing coordinator.
        with socket.socket() as probe:
            if os.name != "nt":
                probe.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
            probe.bind(("127.0.0.1", port))
        offset = registration_log.stat().st_size if registration_log and registration_log.exists() else 0
        log = open(data / f"{label}-console.log", "ab")
        logs.append(log)
        process = subprocess.Popen([str(ROOT / "bin" / (program + extension)), *map(str, arguments)], stdout=log, stderr=subprocess.STDOUT, cwd=ROOT, env=server_env, creationflags=subprocess.CREATE_NO_WINDOW if os.name == "nt" else 0)
        processes.append(process)
        deadline = time.monotonic() + (30 if registration_log else 5)
        while time.monotonic() < deadline:
            if process.poll() is not None:
                raise RuntimeError(f"{label} exited; see {data / (label + '-console.log')}")
            if registration_log:
                # The SS opens its listeners before NM accepts its inventory. Read
                # only records written by this startup, including after a restart.
                try:
                    with registration_log.open("rb") as records:
                        records.seek(offset)
                        if any(line.rstrip().endswith(b" op=REGISTER status=ACK") for line in records):
                            return
                except FileNotFoundError:
                    pass
            else:
                try:
                    with socket.create_connection(("127.0.0.1", port), timeout=0.2):
                        return
                except OSError:
                    pass
            time.sleep(0.05)
        raise RuntimeError(f"{label} did not become ready; see {data / (label + '-console.log')}")

    # Closing the terminal or a plain kill must not leave servers holding the ports.
    for number in STOP_SIGNALS:
        signal.signal(number, stop)
    try:
        start("nameserver", [args.port, data / "nm"], "nm", args.port)
        for index in (1, 2):
            control = args.port + index * 2 - 1
            client = control + 1
            start("storage", ["127.0.0.1", args.port, f"ss{index}", control, client, data / f"ss{index}", "127.0.0.1"], f"ss{index}", client, data / f"ss{index}" / "storage.log")
        print(f"Docs++ is running. Persistent data: {data}", flush=True)
        executable = ROOT / "bin" / ("client" + extension)
        command = (
            "& '" + str(executable).replace("'", "''") + "'"
            if os.name == "nt" else shlex.quote(str(executable))
        )
        print(f"Open another terminal and run:\n  {command} 127.0.0.1 {args.port} alice\nThen a second client with username bob.\nPress Ctrl+C here to stop all three servers.", flush=True)
        while True:
            for process in processes:
                if process.poll() is not None:
                    raise RuntimeError("A server exited; inspect the console logs")
            time.sleep(0.5)
    except KeyboardInterrupt:
        print("\nStopping Docs++.")
    finally:
        for number in STOP_SIGNALS:
            signal.signal(number, signal.SIG_IGN)  # Finish stopping the servers first.
        for process in reversed(processes):
            if process.poll() is None:
                process.terminate()
                try:
                    process.wait(timeout=5)
                except subprocess.TimeoutExpired:
                    process.kill()
                    process.wait()
        for log in logs:
            log.close()

if __name__ == "__main__":
    main()
