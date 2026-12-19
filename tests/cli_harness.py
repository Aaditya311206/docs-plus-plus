"""Drive the real terminal client and wait for the prompts it actually prints."""
import os
from pathlib import Path
import queue
import subprocess
import threading
import time


ROOT = Path(__file__).resolve().parents[1]
EXT = ".exe" if os.name == "nt" else ""


class Terminal:
    def __init__(self, port, username):
        self.process = subprocess.Popen(
            [str(ROOT / "bin" / ("client" + EXT)), "127.0.0.1", str(port), username],
            stdin=subprocess.PIPE, stdout=subprocess.PIPE, stderr=subprocess.STDOUT,
            bufsize=0, cwd=ROOT,
        )
        self.output = queue.Queue()
        self.reader = threading.Thread(target=self._read_output, daemon=True)
        self.reader.start()
        try:
            self.until("docs++> ")
        except Exception:
            self.close()
            raise

    def _read_output(self):
        try:
            while True:
                byte = self.process.stdout.read(1)
                if not byte:
                    break
                self.output.put(byte)
        finally:
            self.output.put(None)

    def send(self, command):
        self.process.stdin.write((command + "\n").encode("ascii"))
        self.process.stdin.flush()

    def until(self, marker, timeout=12):
        deadline = time.monotonic() + timeout
        expected = marker.encode("ascii")
        seen = bytearray()
        while not seen.endswith(expected):
            try:
                piece = self.output.get(timeout=max(0, deadline - time.monotonic()))
            except queue.Empty:
                raise TimeoutError(f"Waiting for {marker!r}, received {bytes(seen)!r}") from None
            if piece is None:
                raise EOFError(f"Client exited waiting for {marker!r}, received {bytes(seen)!r}")
            seen.extend(piece)
        return seen[:-len(expected)].decode("ascii", errors="replace").replace("\r\n", "\n")

    def command(self, command, prompt="docs++> "):
        self.send(command)
        return self.until(prompt)

    def close(self):
        self.process.stdin.close()
        try:
            self.process.wait(timeout=2)
        except subprocess.TimeoutExpired:
            self.process.terminate()
            self.process.wait(timeout=5)
        self.reader.join(timeout=2)
        self.process.stdout.close()

    def __enter__(self):
        return self

    def __exit__(self, *exc):
        self.close()
