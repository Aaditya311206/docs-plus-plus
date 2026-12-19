"""Real TCP/process tests. Uses only the Python standard library."""
import concurrent.futures
import os
from pathlib import Path
import secrets
import socket
import struct
import subprocess
import tempfile
import time
import unittest
from cli_harness import Terminal
from editing_cases import EditingCases
from catalog_audit_cases import CatalogAuditCases
from storage_audit_cases import StorageAuditCases
from folder_cases import FolderCases
from access_cases import AccessCases
from checkpoint_cases import CheckpointCases
from operation_cases import OperationCases
from acl_authority_cases import AclAuthorityCases

ROOT = Path(__file__).resolve().parents[1]
EXT = ".exe" if os.name == "nt" else ""

def send(sock, fields):
    encoded = [str(field).encode("ascii") for field in fields]
    sock.sendall(struct.pack("!Q", len(encoded)) + b"".join(struct.pack("!Q", len(field)) + field for field in encoded))

def exact(sock, n):
    result = bytearray()
    while len(result) < n:
        piece = sock.recv(n - len(result))
        if not piece:
            raise EOFError("Connection closed before a complete message")
        result.extend(piece)
    return bytes(result)

def receive(sock):
    count, = struct.unpack("!Q", exact(sock, 8))
    return [exact(sock, struct.unpack("!Q", exact(sock, 8))[0]).decode("ascii") for _ in range(count)]

def ports(n):
    listeners = []
    try:
        for _ in range(n):
            s = socket.socket()
            s.bind(("127.0.0.1", 0))
            listeners.append(s)
        return [s.getsockname()[1] for s in listeners]
    finally:
        for s in listeners:
            s.close()

def wait_for(predicate, timeout=12):
    deadline = time.monotonic() + timeout
    last = None
    while time.monotonic() < deadline:
        try:
            if predicate():
                return
        except (OSError, EOFError) as exc:
            last = exc
        time.sleep(0.1)
    raise AssertionError(f"Condition did not become true; last connection error: {last}")

def hello_fields(sock, user):
    return ("HELLO", user, sock.getsockname()[0], str(sock.getpeername()[1]), "DEFERRED")


class Client:
    def __init__(self, port, user):
        self.sock = socket.create_connection(("127.0.0.1", port), timeout=12)
        self.user = user
        assert self.command(*hello_fields(self.sock, user))[0] == "OK"

    def command(self, *fields):
        send(self.sock, fields)
        return receive(self.sock)

    def close(self):
        self.sock.close()

    def open_direct(self, op, name, *args):
        route = self.command(op, name, *args)
        if route[0] != "ROUTE":
            return None, route
        sock = socket.create_connection((route[1], int(route[2])), timeout=12)
        send(sock, ["DIRECT", route[3], *args])
        return sock, receive(sock)

    def read(self, name):
        sock, reply = self.open_direct("READ", name)
        if reply[0] != "OK":
            if sock:
                sock.close()
            return reply
        with sock:
            parts = []
            while True:
                frame = receive(sock)
                if frame[0] == "STOP":
                    return "".join(parts)
                assert frame[0] == "DATA", frame
                parts.append(frame[1])

    def write(self, name, sentence, *edits):
        sock, reply = self.open_direct("WRITE", name, sentence)
        if reply[0] != "OK":
            if sock:
                sock.close()
            return reply
        with sock:
            for index, content in edits:
                send(sock, ["INSERT", index, content])
                result = receive(sock)
                assert result[0] == "OK", result
            send(sock, ["ETIRW"])
            return receive(sock)

class SystemTests(CatalogAuditCases, StorageAuditCases, FolderCases, AccessCases, CheckpointCases, EditingCases, OperationCases, AclAuthorityCases, unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.temp = tempfile.TemporaryDirectory(prefix="docspp-test-")
        cls.data = Path(cls.temp.name)
        cls.nm_port, cls.ctrl1, cls.client1, cls.ctrl2, cls.client2 = ports(5)
        cls.server_env = {**os.environ, "DOCSPP_CLUSTER_SECRET": secrets.token_hex(32)}
        cls.processes = []
        cls.logs = []
        cls.addClassCleanup(cls.cleanup)
        cls.nm = cls.start("nameserver", cls.nm_port, cls.data / "nm")
        wait_for(lambda: cls.connectable(cls.nm_port))
        cls.ss = cls.start_storage("ss1", cls.ctrl1, cls.client1)
        cls.owner = Client(cls.nm_port, "alice")
        cls.bob = Client(cls.nm_port, "bob")
        cls.eve = Client(cls.nm_port, "eve")
        wait_for(lambda: cls.owner.command("CREATE", "ready.txt")[0] == "OK")
        assert cls.owner.command("DELETE", "ready.txt")[0] == "OK"

    @classmethod
    def start(cls, program, *args):
        log = open(cls.data / f"{program}-{len(cls.processes)}.log", "wb")
        cls.logs.append(log)
        proc = subprocess.Popen([str(ROOT / "bin" / (program + EXT)), *map(str, args)], stdout=log, stderr=subprocess.STDOUT, cwd=ROOT, env=cls.server_env)
        cls.processes.append(proc)
        return proc

    @classmethod
    def start_storage(cls, name, ctrl, client):
        return cls.start("storage", "127.0.0.1", cls.nm_port, name, ctrl, client, cls.data / name, "127.0.0.1")

    @staticmethod
    def connectable(port):
        with socket.create_connection(("127.0.0.1", port), timeout=0.2):
            return True

    @classmethod
    def cleanup(cls):
        for name in ("owner", "bob", "eve"):
            if hasattr(cls, name):
                getattr(cls, name).close()
        for proc in reversed(cls.processes):
            if proc.poll() is None:
                proc.terminate()
                proc.wait(timeout=5)
        for f in cls.logs:
            f.close()
        cls.temp.cleanup()

    def ok(self, response):
        self.assertEqual(response[0], "OK", response)

    def error(self, response, code):
        self.assertEqual(response[:2], ["ERR", code], response)

    def create(self, name, content=""):
        self.ok(self.owner.command("CREATE", name))
        if content:
            self.ok(self.owner.write(name, 0, (0, content)))

    def test_00_common_code(self):
        result = subprocess.run([str(ROOT / "bin" / ("common_tests" + EXT)), str(self.data / "unit.snapshot")], text=True, capture_output=True, timeout=10)
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)

    def test_01_create_list_permissions_and_metadata(self):
        self.create("private.txt", "Hello world. Another sentence!")
        change_info = self.owner.command("INFO", "private.txt")[1]
        self.assertIn("Words: 4", change_info)
        self.assertIn("Characters: 30", change_info)
        detail = self.owner.command("VIEW", "-l")
        self.assertTrue(any(line.startswith("private.txt\t4\t30\t") for line in detail), detail)
        self.assertFalse(any("private.txt" in line for line in self.eve.command("VIEW", "-l")))
        all_details = self.eve.command("VIEW", "-al")
        self.assertTrue(any(line.startswith("private.txt\t4\t30\t") for line in all_details), all_details)
        self.assertEqual(self.owner.read("private.txt"), "Hello world. Another sentence!")
        self.error(self.eve.command("READ", "private.txt"), "ACCESS_DENIED")
        self.assertNotIn("private.txt", self.eve.command("VIEW"))
        self.assertIn("private.txt", self.eve.command("VIEW", "-a"))
        self.assertIn("bob", self.owner.command("LIST"))
        info = self.owner.command("INFO", "private.txt")[1]
        self.assertIn("Words: 4", info)
        self.assertIn("Owner: alice", info)
        self.assertIn("Last Accessed:", info)
        self.assertIn("by alice", info)
        self.error(self.owner.command("CREATE", "private.txt"), "ALREADY_EXISTS")

    def test_02_access_read_write_owner_only_and_revoke(self):
        self.create("access.txt", "Alpha.")
        self.ok(self.owner.command("ADDACCESS", "access.txt", "bob", "R"))
        self.assertEqual(self.bob.read("access.txt"), "Alpha.")
        self.error(self.bob.command("WRITE", "access.txt", "0"), "ACCESS_DENIED")
        self.error(self.bob.command("DELETE", "access.txt"), "ACCESS_DENIED")
        self.error(self.bob.command("ADDACCESS", "access.txt", "eve", "W"), "ACCESS_DENIED")
        self.ok(self.owner.command("ADDACCESS", "access.txt", "bob", "W"))
        self.ok(self.bob.write("access.txt", 0, (0, "Beta")))
        self.assertEqual(self.owner.read("access.txt"), "Beta Alpha.")
        self.ok(self.owner.command("REMACCESS", "access.txt", "bob"))
        self.error(self.bob.command("READ", "access.txt"), "ACCESS_DENIED")
        self.error(self.owner.command("REMACCESS", "access.txt", "alice"), "ACCESS_DENIED")

    def test_03_same_sentence_contention_and_isolation(self):
        self.create("lock.txt", "First. Second.")
        self.ok(self.owner.command("ADDACCESS", "lock.txt", "bob", "W"))
        sock, reply = self.owner.open_direct("WRITE", "lock.txt", 0)
        self.ok(reply)
        with sock:
            send(sock, ["INSERT", "0", "Draft"])
            self.ok(receive(sock))
            self.assertEqual(self.bob.read("lock.txt"), "First. Second.")
            other, reply = self.bob.open_direct("WRITE", "lock.txt", 0)
            self.error(reply, "LOCKED")
            other.close()
            self.error(self.owner.command("UNDO", "lock.txt"), "LOCKED")
            self.error(self.owner.command("DELETE", "lock.txt"), "LOCKED")
            send(sock, ["ETIRW"])
            self.ok(receive(sock))
        self.assertEqual(self.owner.read("lock.txt"), "Draft First. Second.")

    def test_04_stable_ids_when_sentence_indices_shift(self):
        self.create("stable.txt", "One. Two.")
        self.ok(self.owner.command("ADDACCESS", "stable.txt", "bob", "W"))
        alice, reply = self.owner.open_direct("WRITE", "stable.txt", 0)
        self.ok(reply)
        bob, reply = self.bob.open_direct("WRITE", "stable.txt", 1)
        self.ok(reply)
        with alice, bob:
            send(alice, ["INSERT", "0", "Zero."])
            self.ok(receive(alice))
            send(alice, ["ETIRW"])
            self.ok(receive(alice))
            send(bob, ["INSERT", "0", "Blue"])
            self.ok(receive(bob))
            send(bob, ["ETIRW"])
            self.ok(receive(bob))
        self.assertEqual(self.owner.read("stable.txt"), "Zero. One. Blue Two.")
        self.ok(self.owner.command("UNDO", "stable.txt"))
        self.assertEqual(self.owner.read("stable.txt"), "Zero. One. Two.")
        self.error(self.owner.command("UNDO", "stable.txt"), "NO_UNDO")

    def test_05_multiple_insertions_are_one_undo(self):
        self.create("undo.txt", "Original.")
        self.ok(self.owner.command("ADDACCESS", "undo.txt", "bob", "W"))
        self.ok(self.owner.write("undo.txt", 0, (0, "One"), (1, "Two")))
        self.assertEqual(self.owner.read("undo.txt"), "One Two Original.")
        self.ok(self.bob.command("UNDO", "undo.txt"))
        self.assertEqual(self.owner.read("undo.txt"), "Original.")

    def test_06_disconnect_rolls_back_and_releases_lock(self):
        self.create("disconnect.txt", "Committed.")
        sock, reply = self.owner.open_direct("WRITE", "disconnect.txt", 0)
        self.ok(reply)
        send(sock, ["INSERT", "0", "Uncommitted"])
        self.ok(receive(sock))
        sock.close()
        self.assertEqual(self.owner.read("disconnect.txt"), "Committed.")
        time.sleep(0.1)
        self.ok(self.owner.write("disconnect.txt", 0, (0, "Next")))
        self.assertEqual(self.owner.read("disconnect.txt"), "Next Committed.")

    def test_07_revocation_during_edit_and_ticket_replay(self):
        self.create("revoked.txt", "Safe.")
        self.ok(self.owner.command("ADDACCESS", "revoked.txt", "bob", "W"))
        sock, reply = self.bob.open_direct("WRITE", "revoked.txt", 0)
        self.ok(reply)
        send(sock, ["INSERT", 0, "Discard"])
        self.ok(receive(sock))
        route = self.bob.command("READ", "revoked.txt")
        self.ok(self.owner.command("REMACCESS", "revoked.txt", "bob"))
        with sock:
            send(sock, ["ETIRW"])
            self.error(receive(sock), "ACCESS_DENIED")
        for _ in range(2):
            with socket.create_connection((route[1], int(route[2]))) as s:
                send(s, ["DIRECT", route[3]])
                self.error(receive(s), "ACCESS_DENIED")
        self.assertEqual(self.owner.read("revoked.txt"), "Safe.")
        self.ok(self.owner.write("revoked.txt", 0, (0, "Recovered")))
        self.assertEqual(self.owner.read("revoked.txt"), "Recovered Safe.")

    def test_08_indices_and_delimiters(self):
        self.create("indices.txt")
        self.ok(self.owner.write("indices.txt", 0, (1, "Im just a mouse.")))
        self.ok(self.owner.write("indices.txt", 1, (1, "I dont like PNS")))
        self.error(self.owner.write("indices.txt", 2), "INVALID_INDEX")
        self.ok(self.owner.write("indices.txt", 1, (3, "T-T")))
        self.assertEqual(self.owner.read("indices.txt"), "Im just a mouse. I dont like T-T PNS")
        self.error(self.owner.command("WRITE", "indices.txt", "-1"), "INVALID_INDEX")
        s, reply = self.owner.open_direct("WRITE", "indices.txt", 0)
        self.ok(reply)
        with s:
            for idx in ("-1", "99999", "xyz"):
                send(s, ["INSERT", idx, "invalid"])
                self.error(receive(s), "INVALID_INDEX")
            send(s, ["ABORT"])
            self.ok(receive(s))
        self.create("periods.txt", "e.g. Yes?! Tail")
        self.ok(self.owner.write("periods.txt", 4, (0, "Changed")))
        self.assertEqual(self.owner.read("periods.txt"), "e.g. Yes?! Changed Tail")

    def test_09_stream_word_delay_and_stop(self):
        self.create("stream.txt", "One two three.")
        sock, reply = self.owner.open_direct("STREAM", "stream.txt")
        self.ok(reply)
        with sock:
            times, words = [], []
            while True:
                frame = receive(sock)
                if frame[0] == "STOP":
                    break
                self.assertEqual(frame[0], "WORD")
                words.append(frame[1])
                times.append(time.monotonic())
        self.assertEqual(words, ["One", "two", "three."])
        self.assertGreaterEqual(times[-1] - times[0], 0.15)

    def test_09b_literal_space_words(self):
        cases = [
            ("", []),
            ("   ", []),
            ("left right", ["left", "right"]),
            ("  left  right  ", ["left", "right"]),
            ("left\tright", ["left\tright"]),
            ("left\nright", ["left\nright"]),
            ("left\r\nright", ["left\r\nright"]),
        ]
        for index, (text, words) in enumerate(cases):
            with self.subTest(text=text):
                name = f"literal-{index}.txt"
                self.create(name, text)
                self.assertIn(f"Words: {len(words)}\n", self.owner.command("INFO", name)[1])
                self.assertTrue(any(row.startswith(f"{name}\t{len(words)}\t{len(text)}\t")
                                    for row in self.owner.command("VIEW", "-l")))
                stream, reply = self.owner.open_direct("STREAM", name)
                self.ok(reply)
                with stream:
                    for word in words:
                        self.assertEqual(receive(stream), ["WORD", word])
                    self.assertEqual(receive(stream), ["STOP"])
                self.assertEqual(self.owner.read(name), text)

        name, original = "literal-6.txt", "left\r\nright"
        draft, reply = self.owner.open_direct("WRITE", name, 0)
        self.ok(reply)
        with draft:
            send(draft, ["INSERT", 3, "invalid"])
            self.error(receive(draft), "INVALID_INDEX")
            send(draft, ["INSERT", 1, "end"])
            self.ok(receive(draft))
            send(draft, ["ETIRW"])
            self.ok(receive(draft))
        expected = original + " end"
        self.assertEqual(self.owner.read(name), expected)
        self.assertIn("Words: 2\n", self.owner.command("INFO", name)[1])
        cls = type(self)
        cls.ss.terminate()
        cls.ss.wait(timeout=5)
        cls.ss = self.start_storage("ss1", self.ctrl1, self.client1)
        wait_for(lambda: self.owner.read(name) == expected)
        cls.ss.terminate()
        cls.ss.wait(timeout=5)
        # Simulate the older DOCSPP1 stored count without changing text or undo.
        with next(p for p in (self.data / "ss1").glob("*.doc")
                  if expected.encode("ascii") in p.read_bytes()).open("r+b") as snapshot:
            self.assertEqual(struct.unpack("!Q", snapshot.read(8))[0], 15)
            for _ in range(6):
                size = struct.unpack("!Q", snapshot.read(8))[0]
                snapshot.seek(size, os.SEEK_CUR)
            self.assertEqual(snapshot.read(9), struct.pack("!Q", 1) + b"2")
            snapshot.seek(-1, os.SEEK_CUR)
            snapshot.write(b"3")
        cls.ss = self.start_storage("ss1", self.ctrl1, self.client1)
        wait_for(lambda: self.owner.read(name) == expected)
        self.assertIn("Words: 2\n", self.owner.command("INFO", name)[1])
        self.ok(self.owner.command("UNDO", name))
        self.assertEqual(self.owner.read(name), original)
        self.assertIn("Words: 1\n", self.owner.command("INFO", name)[1])

    def test_10_large_read_is_chunked(self):
        text = "word " * 30000 + "end."
        self.create("large.txt", text)
        self.assertEqual(self.owner.read("large.txt"), text)

    def test_11_parallel_clients(self):
        self.create("parallel.txt", "Hello.")
        def read_as_alice(_):
            c = Client(self.nm_port, "alice")
            try:
                return c.read("parallel.txt")
            finally:
                c.close()
        with concurrent.futures.ThreadPoolExecutor(max_workers=8) as pool:
            self.assertEqual(list(pool.map(read_as_alice, range(16))), ["Hello."] * 16)

    def test_12_cache_and_errors(self):
        self.create("cached.txt")
        self.ok(self.owner.command("INFO", "cached.txt"))
        self.ok(self.owner.command("INFO", "cached.txt"))
        stats = self.owner.command("STATS")[1]
        hits = int(stats.split("Cache hits: ")[1].splitlines()[0])
        self.assertGreater(hits, 0)
        self.error(self.owner.command("READ", "missing.txt"), "NOT_FOUND")
        self.error(self.owner.command("CREATE", "../bad"), "BAD_REQUEST")
        self.error(self.owner.command("VIEW", "-z"), "BAD_REQUEST")
        self.error(self.owner.command("UNKNOWN", "cached.txt"), "BAD_REQUEST")

    def test_12a_fragmented_frames_and_interrupted_session(self):
        with socket.create_connection(("127.0.0.1", self.nm_port), timeout=10) as sock:
            fields = [field.encode("ascii") for field in hello_fields(sock, "frame-reader")]
            login = struct.pack("!Q", len(fields)) + b"".join(
                struct.pack("!Q", len(field)) + field for field in fields)
            for byte in login:
                sock.sendall(bytes([byte]))
            self.ok(receive(sock))
            # Simulate an ordinary connection dropping partway through the next header.
            sock.sendall(struct.pack("!Q", 2)[:4])
        self.assertIn("frame-reader", self.owner.command("LIST"))

    def test_12b_real_cli_bonus_commands_and_prompt(self):
        cli = [str(ROOT / "bin" / ("client" + EXT)), "127.0.0.1", str(self.nm_port)]
        def run(user, commands):
            result = subprocess.run([*cli, user, "--batch"], input=commands.encode(),
                                    capture_output=True, timeout=12)
            self.assertEqual(result.returncode, 0, result.stderr)
            return result.stdout.decode("ascii")

        owner_script = ("HELP\nCREATE cli-audit.txt\nWRITE cli-audit.txt 0\n0 First.\nETIRW\n"
                        "CHECKPOINT cli-audit.txt one\nCREATEFOLDER cli-folder\n"
                        "MOVE cli-audit.txt cli-folder\nVIEWFOLDER cli-folder\n")
        name = "cli-folder/cli-audit.txt"
        self.assertIn(name, run("alice", owner_script))
        run("bob", f"REQUESTACCESS {name} W\n")
        run("eve", f"REQUESTACCESS {name} R\n")
        self.assertIn("bob", run("alice", f"REQUESTS {name}\nAPPROVE {name} bob\nDENY {name} eve\n"))
        result = run("bob", f"WRITE {name} 0\n0 Partial\nABORT\nLISTCHECKPOINTS {name}\n"
                     f"VIEWCHECKPOINT {name} one\nWRITE {name} 0\n0 Next\nETIRW\n"
                     f"REVERT {name} one\nREAD {name}\n")
        self.assertTrue(result.endswith("First."), result)
        self.assertIn("one", result)
        run("alice", f"REMACCESS {name} bob\nDELETE {name}\n")
        prompt = subprocess.run(cli, input=b"prompt-auditor\nLIST\nQUIT\n",
                                capture_output=True, timeout=12)
        self.assertEqual(prompt.returncode, 0, prompt.stderr)
        self.assertIn(b"Username:", prompt.stdout)
        self.assertIn(b"prompt-auditor", prompt.stdout)

    def test_12c_control_configuration_and_log_redaction(self):
        # The two standalone servers require an explicit shared credential.
        env = os.environ.copy()
        env.pop("DOCSPP_CLUSTER_SECRET", None)
        with tempfile.TemporaryDirectory() as tmp:
            for exe, args in (("nameserver", ["0", tmp]),
                              ("storage", ["127.0.0.1", "0", "check", "0", "0", tmp, "127.0.0.1"])):
                with self.subTest(exe=exe):
                    proc = subprocess.run([str(ROOT / "bin" / (exe + EXT)), *args],
                                          env=env, timeout=4, capture_output=True)
                    self.assertNotEqual(proc.returncode, 0)
                    self.assertIn(b"DOCSPP_CLUSTER_SECRET", proc.stderr)
        for log in self.data.rglob("*.log"):
            self.assertNotIn(self.server_env["DOCSPP_CLUSTER_SECRET"].encode(),
                             log.read_bytes(), log.name)

    def test_13_exec_runs_on_name_server(self):
        script = "echo docspp-execution-ok\necho docspp-stderr >&2\nls\nexit 7"
        self.create("script.txt", script)
        self.error(self.eve.command("EXEC", "script.txt"), "ACCESS_DENIED")
        reply = self.owner.command("EXEC", "script.txt")
        if reply[:2] == ["ERR", "EXEC_UNAVAILABLE"]:
            self.assertTrue(reply[2], "Explain which execution prerequisite is missing")
            if os.environ.get("DOCSPP_REQUIRE_EXEC") == "1":
                self.fail(f"Isolated EXEC required for this run: {reply[2]}")
            print(f" [verified EXEC_UNAVAILABLE: {reply[2]}]", flush=True)
            return
        self.ok(reply)
        streams = {"STDOUT": bytearray(), "STDERR": bytearray()}
        while True:
            frame = receive(self.owner.sock)
            if frame[0] == "STOP":
                self.assertEqual(frame[1:], ["7", "EXITED"])
                break
            self.assertIn(frame[0], streams)
            streams[frame[0]].extend(bytes.fromhex(frame[1]))
        self.assertIn(b"docspp-execution-ok", streams["STDOUT"])
        self.assertIn(b"docspp-stderr", streams["STDERR"])
        self.assertNotIn(b"docspp-stderr", streams["STDOUT"])
        from exec_checks import verify_worker
        verify_worker(self.owner, self.create, receive)

    def test_14_cli_commands_and_quoted_filename(self):
        commands = '\n'.join(['CREATE "cli file.txt"', 'WRITE "cli file.txt" 0', '1 Hello from CLI.', 'ETIRW', 'READ "cli file.txt"', 'ADDACCESS -R "cli file.txt" bob', 'INFO "cli file.txt"', 'QUIT', ''])
        result = subprocess.run([str(ROOT / "bin" / ("client" + EXT)), "127.0.0.1", str(self.nm_port), "alice", "--batch"], input=commands, text=True, capture_output=True, timeout=15)
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertFalse(result.stderr, result.stderr)
        self.assertIn("Hello from CLI.", result.stdout)
        self.assertIn("bob:R", result.stdout)

    def test_14a_batch_reads_are_exact_and_report_command_errors(self):
        cli = [str(ROOT / "bin" / ("client" + EXT)), "127.0.0.1",
               str(self.nm_port), "alice", "--batch"]
        for i, content in enumerate(["", "No final newline.", "One.\n\tTwo.\r\n"]):
            name = f"batch-exact-{i}.txt"
            self.create(name, content)
            result = subprocess.run(cli, input=f"READ {name}\n".encode(), capture_output=True,
                                    timeout=10)
            self.assertEqual(result.returncode, 0, result.stderr)
            self.assertEqual(result.stdout, content.encode("ascii"))
        failed = subprocess.run(cli, input=b"READ no-such-batch-file\nQUIT\n",
                                capture_output=True, timeout=10)
        self.assertNotEqual(failed.returncode, 0)
        self.assertIn(b"NOT_FOUND", failed.stderr)
        incomplete = subprocess.run(cli, input=b"WRITE batch-exact-0.txt 0\n0 tentative\n",
                                    capture_output=True, timeout=10)
        self.assertNotEqual(incomplete.returncode, 0)
        self.assertEqual(self.owner.read("batch-exact-0.txt"), "")

    def test_15_storage_restart_preserves_acl_content_undo(self):
        self.create("persistent.txt", "Before.")
        self.ok(self.owner.command("ADDACCESS", "persistent.txt", "bob", "W"))
        self.ok(self.bob.write("persistent.txt", 0, (0, "After")))
        self.ss.terminate()
        self.ss.wait(timeout=5)
        self.error(self.owner.command("READ", "persistent.txt"), "SERVER_UNAVAILABLE")
        type(self).ss = self.start_storage("ss1", self.ctrl1, self.client1)
        wait_for(lambda: self.owner.command("READ", "persistent.txt")[0] == "ROUTE")
        self.assertEqual(self.bob.read("persistent.txt"), "After Before.")
        self.ok(self.bob.command("UNDO", "persistent.txt"))
        self.assertEqual(self.owner.read("persistent.txt"), "Before.")

    def test_16_dynamic_second_server_and_delete(self):
        type(self).ss2 = self.start_storage("ss2", self.ctrl2, self.client2)
        wait_for(lambda: self.connectable(self.client2))
        time.sleep(0.3)
        self.create("second-server.txt", "Another storage node.")
        self.assertIn("Storage: ss2", self.owner.command("INFO", "second-server.txt")[1])
        self.assertEqual(self.owner.read("second-server.txt"), "Another storage node.")
        self.ok(self.owner.command("DELETE", "second-server.txt"))
        self.error(self.owner.command("READ", "second-server.txt"), "NOT_FOUND")

    def restart_after_stream_failure(self, name, ctrl, client, timeout=12):
        # The old process has exited. A fresh ACK means NM accepted this
        # inventory and the replacement enabled storage operations.
        log = self.data / name / "storage.log"
        offset = log.stat().st_size
        proc = self.start_storage(name, ctrl, client)
        deadline = time.monotonic() + timeout
        last = "no new storage events"
        with log.open("rb") as events:
            while True:
                events.seek(offset)
                for line in events.read().splitlines(keepends=True):
                    if line.endswith(b"\n"):
                        offset += len(line)
                        last = line.decode("ascii", errors="replace").strip()
                        if last.endswith(" op=REGISTER status=ACK") and proc.poll() is None:
                            return proc
                if proc.poll() is not None:
                    self.fail(f"{name} exited with status {proc.returncode} before registration: {last}")
                remaining = deadline - time.monotonic()
                if remaining <= 0:
                    self.fail(f"{name} registration timed out after {timeout}s: {last}")
                try:
                    proc.wait(timeout=min(0.05, remaining))
                except subprocess.TimeoutExpired:
                    continue

    def test_17_stream_failure_is_detectable(self):
        self.create("interrupted.txt", "one two three four five six seven eight.")
        route = self.owner.command("STREAM", "interrupted.txt")
        self.assertEqual(route[0], "ROUTE")
        proc = type(self).ss2 if int(route[2]) == self.client2 else type(self).ss
        with Terminal(self.nm_port, "alice") as terminal:
            terminal.send("STREAM interrupted.txt")
            terminal.until("one ")
            proc.terminate()
            proc.wait(timeout=5)
            output = terminal.until("docs++> ")
            self.assertIn("CONNECTION_LOST", output)
            self.assertIn("transfer incomplete", output)
        if proc is type(self).ss2:
            type(self).ss2 = self.restart_after_stream_failure("ss2", self.ctrl2, self.client2)
        else:
            type(self).ss = self.restart_after_stream_failure("ss1", self.ctrl1, self.client1)

    def test_18_name_server_restart_and_reregistration(self):
        self.ok(self.eve.command("REQUESTACCESS", "persistent.txt", "R"))
        self.owner.close()
        self.bob.close()
        self.eve.close()
        self.nm.terminate()
        self.nm.wait(timeout=5)
        type(self).nm = self.start("nameserver", self.nm_port, self.data / "nm")
        wait_for(lambda: self.connectable(self.nm_port))
        type(self).owner = Client(self.nm_port, "alice")
        type(self).bob = Client(self.nm_port, "bob")
        type(self).eve = Client(self.nm_port, "eve")
        wait_for(lambda: self.owner.command("READ", "persistent.txt")[0] == "ROUTE")
        self.assertEqual(self.bob.read("persistent.txt"), "Before.")
        self.assertEqual(self.bob.read("team/drafts/folder-note"), "Moved Original.")
        self.assertIn("persistent.txt\teve\tR", self.owner.command("REQUESTS", "persistent.txt"))
        self.ok(self.owner.command("DENY", "persistent.txt", "eve"))
        self.assertIn("eve", self.owner.command("LIST"))
        self.error(self.owner.command("READ", "second-server.txt"), "NOT_FOUND")

    def test_18a_commit_fails_closed_during_name_server_outage(self):
        cls = type(self)
        name = "interrupted-catalog-update.txt"
        self.create(name, "Before.")
        edit, reply = self.owner.open_direct("WRITE", name, 0)
        self.ok(reply)
        with edit:
            send(edit, ["INSERT", "0", "After"])
            self.ok(receive(edit))
            for client in (cls.owner, cls.bob, cls.eve):
                client.close()
            cls.nm.terminate()
            cls.nm.wait(timeout=5)
            try:
                send(edit, ["ETIRW"])
                self.error(receive(edit), "SERVER_UNAVAILABLE")
            finally:
                cls.nm = cls.start("nameserver", cls.nm_port, cls.data / "nm")
                wait_for(lambda: cls.connectable(cls.nm_port))
                cls.owner = Client(cls.nm_port, "alice")
                cls.bob = Client(cls.nm_port, "bob")
                cls.eve = Client(cls.nm_port, "eve")
        wait_for(lambda: self.owner.command("WRITE", name, 0)[0] == "ROUTE")
        self.assertEqual(self.owner.read(name), "Before.")
        self.assertIn("Words: 1\n", self.owner.command("INFO", name)[1])
        self.ok(self.owner.write(name, 0, (0, "After")))
        self.assertEqual(self.owner.read(name), "After Before.")
        self.ok(self.owner.command("UNDO", name))
        self.assertEqual(self.owner.read(name), "Before.")

    def test_19_replica_failover_and_stale_server_recovery(self):
        name = "replica-recovery.txt"
        self.create(name, "Original.")
        folder = self.data
        info = self.owner.command("INFO", name)[1]
        primary = "ss1" if "Storage: ss1" in info else "ss2"
        backup = "ss2" if primary == "ss1" else "ss1"
        def current_copy():
            details = self.owner.command("INFO", name)[1]
            return any(line.startswith("Replica: " + backup + " ") and line.endswith("(current)")
                       for line in details.splitlines())
        def stop_server(which):
            proc = type(self).ss if which == "ss1" else type(self).ss2
            proc.terminate()
            proc.wait(timeout=5)
        def restart_server(which):
            if which == "ss1":
                type(self).ss = self.start_storage(which, self.ctrl1, self.client1)
            else:
                type(self).ss2 = self.start_storage(which, self.ctrl2, self.client2)
        wait_for(current_copy)
        old_path, = [p for p in (folder / primary).glob("*.doc") if name.encode() in p.read_bytes()]
        old_snapshot = old_path.read_bytes()
        copy_path = folder / backup / (old_path.stem + ".rep")
        self.assertTrue(copy_path.exists())
        stop_server(backup)
        self.ok(self.owner.command("ADDACCESS", name, "bob", "R"))
        self.ok(self.owner.write(name, 0, (0, "Current")))
        self.ok(self.owner.command("CHECKPOINT", name, "latest"))
        self.assertFalse(current_copy())
        restart_server(backup)
        wait_for(current_copy)
        stop_server(primary)
        self.assertEqual(self.bob.read(name), "Current Original.")
        self.assertIn("by bob", self.owner.command("INFO", name)[1])
        self.error(self.eve.command("READ", name), "ACCESS_DENIED")
        self.error(self.owner.command("WRITE", name, 0), "SERVER_UNAVAILABLE")
        stream, opened = self.bob.open_direct("STREAM", name)
        self.ok(opened)
        with stream:
            self.assertEqual(receive(stream), ["WORD", "Current"])
            self.assertEqual(receive(stream), ["WORD", "Original."])
            self.assertEqual(receive(stream), ["STOP"])

        # Simulate a primary restored from an older disk image. Its inventory
        # must never overwrite a newer backup or expose its older ACL/content.
        old_path.write_bytes(old_snapshot)
        restart_server(primary)
        wait_for(lambda: self.owner.command("WRITE", name, 0)[0] == "ROUTE")
        self.assertEqual(self.bob.read(name), "Current Original.")
        self.ok(self.owner.command("VIEWCHECKPOINT", name, "latest"))
        self.ok(self.owner.command("UNDO", name))
        self.assertEqual(self.owner.read(name), "Original.")
        self.ok(self.owner.command("DELETE", name))
        wait_for(lambda: not copy_path.exists())

        # Retired storage keys survive restoration of a pre-delete disk.
        self.create(name, "Replacement.")
        stop_server(primary)
        log = folder / primary / "storage.log"
        offset = log.stat().st_size
        old_path.write_bytes(old_snapshot)
        restart_server(primary)
        wait_for(lambda: b"op=REGISTER status=ACK" in log.read_bytes()[offset:])
        self.assertEqual(self.owner.read(name), "Replacement.")
        self.error(self.bob.command("READ", name), "ACCESS_DENIED")

    def test_20_rebuild_missing_primary_from_current_replica(self):
        # A disk image taken before creation has no .doc entry to advertise.
        # Exercise recovery with the backup initially unavailable, then online.
        cls = type(self)
        if not hasattr(cls, "ss2"):
            cls.ss2 = self.start_storage("ss2", self.ctrl2, self.client2)
        name = "missing-primary-snapshot.txt"
        self.create(name, "First.")
        self.ok(self.owner.command("ADDACCESS", name, "bob", "W"))
        self.ok(self.owner.write(name, 0, (0, "Current")))
        self.ok(self.owner.command("CHECKPOINT", name, "saved"))
        info = self.owner.command("INFO", name)[1]
        primary, backup = ("ss1", "ss2") if "Storage: ss1" in info else ("ss2", "ss1")

        def current_copy():
            info = self.owner.command("INFO", name)[1]
            return any(line.startswith(f"Replica: {backup} ") and line.endswith("(current)")
                       for line in info.splitlines())

        def restart(which):
            if which == "ss1":
                cls.ss = self.start_storage(which, self.ctrl1, self.client1)
            else:
                cls.ss2 = self.start_storage(which, self.ctrl2, self.client2)

        wait_for(current_copy)
        for proc in (cls.ss, cls.ss2):
            proc.terminate()
            proc.wait(timeout=5)
        try:
            snapshot, = [p for p in (self.data / primary).glob("*.doc") if name.encode() in p.read_bytes()]
            snapshot.rename(snapshot.with_suffix(".before-recovery"))
            log = self.data / primary / "storage.log"
            position = log.stat().st_size
            restart(primary)
            wait_for(lambda: b"op=REGISTER status=ACK" in log.read_bytes()[position:])
            self.error(self.owner.command("WRITE", name, 0), "SERVER_UNAVAILABLE")
            restart(backup)
            wait_for(lambda: self.owner.command("WRITE", name, 0)[0] == "ROUTE")
            self.assertTrue(snapshot.is_file(), "Repair must persist the same physical document ID")
            self.assertEqual(self.bob.read(name), "Current First.")
            self.assertEqual(self.owner.command("VIEWCHECKPOINT", name, "saved"), ["OK", "Current First."])
            self.ok(self.bob.command("UNDO", name))
            self.assertEqual(self.owner.read(name), "First.")
        finally:
            if cls.ss.poll() is not None:
                restart("ss1")
            if cls.ss2.poll() is not None:
                restart("ss2")

if __name__ == "__main__":
    unittest.main(verbosity=2)
