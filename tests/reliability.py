"""Fault-injection tests. Every test starts its own servers and breaks one thing."""
from concurrent.futures import ThreadPoolExecutor
import contextlib
import os
from pathlib import Path
import random
import secrets
import shutil
import signal
import socket
import statistics
import subprocess
import sys
import tempfile
import threading
import time
import unittest
from cli_harness import EXT, ROOT, Terminal
from integration import Client, ports, receive, send, wait_for

RELAY_HOST = "127.0.0.2"


class Relay:
    """Forward a server's port from a second loopback address.

    Servers send one request and read one reply per connection, so a test can
    hold a request or lose its reply at an exact point. Nothing has to sleep
    through the ten-second network timeout.
    """

    def __init__(self, port):
        self.target = ("127.0.0.1", port)
        self.held, self.lost = {}, set()
        self.loss = 0  # Share of other control replies to lose at random.
        self.listener = socket.create_server((RELAY_HOST, port))
        threading.Thread(target=self._accept, daemon=True).start()

    def hold(self, operation):
        """Delay this operation. Returns the (arrived, release) events."""
        self.held[operation] = threading.Event(), threading.Event()
        return self.held[operation]

    def lose_reply(self, operation):
        """Let the next such request take effect, then drop its reply."""
        self.lost.add(operation)

    def _accept(self):
        with contextlib.suppress(OSError):
            while True:
                peer, _ = self.listener.accept()
                threading.Thread(target=self._forward, args=(peer,), daemon=True).start()

    def _forward(self, peer):
        with contextlib.suppress(OSError, EOFError), peer:
            request = receive(peer)
            fields = request[2:] if request[0] == "TRACE" else request
            operation = fields[2] if fields[0] == "CONTROL" else fields[0]
            if operation in self.held:
                arrived, release = self.held[operation]
                arrived.set()
                release.wait(20)
            with socket.create_connection(self.target, timeout=20) as server:
                send(server, request)
                if operation in self.lost or fields[0] == "CONTROL" and random.random() < self.loss:
                    self.lost.discard(operation)
                    receive(server)
                    return
                threading.Thread(target=self._pump, args=(peer, server), daemon=True).start()
                self._pump(server, peer)

    @staticmethod
    def _pump(source, sink):
        with contextlib.suppress(OSError):
            while data := source.recv(65536):
                sink.sendall(data)
        # Closing alone sends nothing while the other thread still reads here.
        with contextlib.suppress(OSError):
            sink.shutdown(socket.SHUT_WR)


class Cluster:
    """A name server and storage servers with private data, stopped after the test."""

    def __init__(self, case, stores=2, relay_ss1=False, relay_nm=False):
        self.case = case
        temp = tempfile.TemporaryDirectory(prefix="docspp-fault-")
        case.addCleanup(temp.cleanup)
        self.data = Path(temp.name)
        self.nm_port, *endpoints = ports(1 + 2 * stores)
        self.stores = {f"ss{i + 1}": endpoints[2 * i:2 * i + 2] for i in range(stores)}
        self.env = {**os.environ, "DOCSPP_CLUSTER_SECRET": secrets.token_hex(32)}
        self.processes = {}
        case.addCleanup(lambda: [self.stop(name) for name in list(self.processes)])
        self.hosts = {name: "127.0.0.1" for name in ("nm", *self.stores)}
        if relay_ss1:
            self.hosts["ss1"] = RELAY_HOST
            self.relay, _ = (self.add_relay(port) for port in self.stores["ss1"])
        if relay_nm:
            self.hosts["nm"] = RELAY_HOST
            self.relay = self.add_relay(self.nm_port)
        for name in ("nm", *self.stores):
            self.start(name)

    def add_relay(self, port):
        relay = Relay(port)
        self.case.addCleanup(relay.listener.close)
        return relay

    def launch(self, name, program, *args):
        with open(self.data / f"{name}.out", "ab") as log:
            self.processes[name] = subprocess.Popen(
                [str(ROOT / "bin" / (program + EXT)), *map(str, args)],
                stdout=log, stderr=subprocess.STDOUT, cwd=ROOT, env=self.env)

    def start(self, name):
        if name == "nm":
            self.launch("nm", "nameserver", self.nm_port, self.data / "nm")
            wait_for(lambda: socket.create_connection(("127.0.0.1", self.nm_port), 1).close() is None)
            return
        log = self.data / name / "storage.log"
        seen = log.stat().st_size if log.exists() else 0
        self.launch(name, "storage", self.hosts["nm"], self.nm_port, name, *self.stores[name],
                    self.data / name, self.hosts[name])
        wait_for(lambda: log.exists() and b"op=REGISTER status=ACK" in log.read_bytes()[seen:])

    def stop(self, name):
        process = self.processes.pop(name)
        process.kill()
        process.wait(5)

    def restart(self, name):
        self.stop(name)
        self.start(name)

    def client(self, user="alice"):
        client = Client(self.nm_port, user)
        self.case.addCleanup(client.close)
        return client

    def file(self, client, name, text):
        self.case.ok(client.command("CREATE", name))
        self.case.ok(client.write(name, 0, (0, text)))

    def file_on(self, client, store, text):
        """Create files until one lands on the chosen store."""
        for i in range(8):
            name = f"{store}-{i}.txt"
            self.file(client, name, text)
            if f"Storage: {store} " in client.command("INFO", name)[1]:
                return name
        self.case.fail(f"No file was placed on {store}")

    def replicated(self, client, name):
        return "(current)" in client.command("INFO", name)[1]

    def lose_create(self, client, prefix):
        """Return a name that ss1 stored although its client saw a failure."""
        self.relay.lose_reply("CREATE")
        for i in range(8):
            reply = client.command("CREATE", f"{prefix}{i}")
            if reply[0] == "ERR":
                self.case.error(reply, "SERVER_UNAVAILABLE")
                return f"{prefix}{i}"
        self.case.fail("No file was sent to ss1")


class ReliabilityTests(unittest.TestCase):
    def ok(self, reply):
        self.assertEqual(reply[0], "OK", reply)

    def error(self, reply, code):
        self.assertEqual(reply[:2], ["ERR", code], reply)

    def pool(self):
        pool = ThreadPoolExecutor()
        self.addCleanup(pool.shutdown, wait=False)
        return pool

    def test_offline_replica_does_not_stop_the_primary(self):
        """After 64 revisions an absent replica used to fail even READ."""
        cluster = Cluster(self)
        alice = cluster.client()
        name = cluster.file_on(alice, "ss1", "Text.")
        wait_for(lambda: cluster.replicated(alice, name))
        cluster.stop("ss2")
        for _ in range(70):
            self.assertEqual(alice.read(name), "Text.")
        self.ok(alice.write(name, 0, (0, "New")))
        self.ok(alice.command("CHECKPOINT", name, "later"))
        cluster.start("ss2")
        wait_for(lambda: cluster.replicated(alice, name))
        self.assertEqual(list((cluster.data / "ss1").glob("*.pending.*")), [])
        cluster.stop("ss1")
        self.assertEqual(alice.read(name), "New Text.")

    def test_primary_restored_from_a_backup_replicates_again(self):
        """Old cursors used to block replication, then every write, for good."""
        cluster = Cluster(self)
        alice = cluster.client()
        name = cluster.file_on(alice, "ss1", "Text.")
        wait_for(lambda: cluster.replicated(alice, name))
        cluster.stop("ss1")
        store, backup = cluster.data / "ss1", cluster.data / "backup"
        shutil.copytree(store, backup)
        cluster.start("ss1")
        for word in ("one", "two", "three"):
            self.ok(alice.write(name, 0, (0, word)))
        wait_for(lambda: cluster.replicated(alice, name))
        cluster.stop("ss1")
        shutil.rmtree(store)
        shutil.copytree(backup, store)
        cluster.start("ss1")
        wait_for(lambda: alice.command("WRITE", name, 0)[0] == "ROUTE")
        self.assertEqual(alice.read(name), "three two one Text.")
        for _ in range(66):
            self.ok(alice.write(name, 0, (0, "w")))
        wait_for(lambda: cluster.replicated(alice, name))

    def test_stalled_storage_delays_only_its_own_files(self):
        """Storage calls used to hold the coordinator's only lock."""
        cluster = Cluster(self, relay_ss1=True)
        alice, other = cluster.client(), cluster.client()
        stalled = cluster.file_on(alice, "ss1", "Slow.")
        healthy = cluster.file_on(alice, "ss2", "Fast.")
        arrived, release = cluster.relay.hold("PREPARE")
        waiting = self.pool().submit(alice.command, "READ", stalled)
        self.assertTrue(arrived.wait(5))
        began = time.monotonic()
        self.ok(other.command("LIST"))
        self.ok(other.command("INFO", stalled))
        self.ok(other.command("CREATEFOLDER", "unrelated"))
        self.assertEqual(other.read(healthy), "Fast.")
        self.assertLess(time.monotonic() - began, 5)
        self.assertFalse(waiting.done())
        release.set()
        self.assertEqual(waiting.result(10)[0], "ROUTE")

    def test_requests_for_one_name_stay_in_order(self):
        """A revocation must not overtake the UNDO it would have refused."""
        cluster = Cluster(self, stores=1, relay_ss1=True)
        alice, bob, pool = cluster.client(), cluster.client("bob"), self.pool()
        cluster.file(alice, "shared", "Text.")
        self.ok(alice.command("ADDACCESS", "shared", "bob", "W"))
        for operation, first, second in (
            ("UNDO", (bob, "UNDO", "shared"), (alice, "REMACCESS", "shared", "bob")),
            ("CREATE", (alice, "CREATE", "plan"), (bob, "CREATEFOLDER", "plan")),
        ):
            arrived, release = cluster.relay.hold(operation)
            running = pool.submit(first[0].command, *first[1:])
            self.assertTrue(arrived.wait(5))
            waiting = pool.submit(second[0].command, *second[1:])
            time.sleep(0.3)
            self.assertFalse(waiting.done())
            release.set()
            self.ok(running.result(10))
            last = waiting.result(10)
        self.error(last, "ALREADY_EXISTS")
        self.error(bob.command("UNDO", "shared"), "ACCESS_DENIED")

    @unittest.skipIf(os.name == "nt", "POSIX signals")
    def test_name_server_crash_during_a_create(self):
        """The saved catalog must load, and the unfinished file must stay hidden."""
        cluster = Cluster(self, stores=1, relay_ss1=True)
        alice = cluster.client()
        cluster.file(alice, "kept", "Text.")
        self.ok(alice.command("CREATEFOLDER", "docs"))
        arrived, release = cluster.relay.hold("CREATE")
        running = self.pool().submit(alice.command, "CREATE", "docs/plan")
        self.assertTrue(arrived.wait(5))
        cluster.client("carol")  # A first login saves the whole catalog.
        cluster.processes["nm"].send_signal(signal.SIGSTOP)
        release.set()
        wait_for(lambda: len(list((cluster.data / "ss1").glob("*.doc"))) == 2)
        cluster.stop("nm")
        self.assertIsInstance(running.exception(10), (OSError, EOFError))
        cluster.start("nm")
        alice = cluster.client()
        wait_for(lambda: alice.read("kept") == "Text.")
        self.assertEqual(alice.command("VIEW"), ["OK", "kept"])
        cluster.file(alice, "docs/plan", "Plan.")

    def test_lost_create_reply_keeps_the_server_usable(self):
        """Two servers holding one name used to lock the first one out."""
        cluster = Cluster(self, relay_ss1=True)
        alice = cluster.client()
        own = cluster.file_on(alice, "ss1", "Mine.")
        plan = cluster.lose_create(alice, "plan")
        self.ok(alice.command("CREATE", plan))  # A retry may return to ss1.
        self.ok(alice.command("DELETE", plan))
        report = cluster.lose_create(alice, "report")
        for name in alice.command("VIEW")[1:]:  # Make ss2 the emptier server.
            if "Storage: ss2 " in alice.command("INFO", name)[1]:
                self.ok(alice.command("DELETE", name))
        self.ok(alice.command("CREATE", report))
        self.assertIn("Storage: ss2 ", alice.command("INFO", report)[1])
        cluster.restart("ss1")
        self.assertEqual(alice.read(own), "Mine.")
        self.ok(alice.write(report, 0, (0, "Done.")))

    def test_lost_create_reply_cannot_break_the_namespace(self):
        """Adopting the leftover file used to stop the next name server start."""
        cluster = Cluster(self, stores=1, relay_ss1=True)
        alice = cluster.client()
        cluster.file(alice, "kept", "Text.")
        folder = cluster.lose_create(alice, "folder")
        self.ok(alice.command("CREATEFOLDER", folder))
        cluster.lose_create(alice, folder + "/inner")
        cluster.restart("ss1")
        self.assertEqual(alice.command("VIEW"), ["OK", "kept"])
        cluster.restart("nm")
        alice = cluster.client()
        wait_for(lambda: alice.read("kept") == "Text.")
        self.assertEqual(alice.command("VIEW"), ["OK", "kept"])

    def test_lost_delete_reply_can_be_retried(self):
        """The name used to stay listed, unreadable and impossible to reuse."""
        cluster = Cluster(self, stores=1, relay_ss1=True)
        alice = cluster.client()
        cluster.file(alice, "draft", "Text.")
        cluster.relay.lose_reply("DELETE")
        self.error(alice.command("DELETE", "draft"), "SERVER_UNAVAILABLE")
        self.ok(alice.command("DELETE", "draft"))
        self.assertEqual(alice.command("VIEW"), ["OK"])
        cluster.file(alice, "draft", "Again.")
        self.assertEqual(alice.read("draft"), "Again.")

    def test_delete_during_a_read_keeps_the_server_registered(self):
        """A late access-time update used to take every document offline."""
        cluster = Cluster(self, stores=1, relay_nm=True)
        alice, other = cluster.client(), cluster.client()
        cluster.file(alice, "old", "Old text.")
        cluster.file(alice, "kept", "Kept text.")
        arrived, release = cluster.relay.hold("UPDATE")
        reading = self.pool().submit(alice.read, "old")
        self.assertTrue(arrived.wait(5))
        self.ok(other.command("DELETE", "old"))
        release.set()
        self.assertEqual(reading.result(10), "Old text.")
        self.assertEqual(other.read("kept"), "Kept text.")

    @unittest.skipIf(os.name == "nt" or os.geteuid() == 0, "needs enforced directory permissions")
    def test_full_disk_keeps_documents_readable(self):
        """Saving an access time used to decide whether READ worked."""
        cluster = Cluster(self, stores=1)
        alice = cluster.client()
        cluster.file(alice, "notes", "Text.")
        for server in ("ss1", "nm"):
            directory = cluster.data / server
            directory.chmod(0o500)
            try:
                for _ in range(3):
                    self.assertEqual(alice.read("notes"), "Text.")
                self.error(alice.write("notes", 0, (0, "Lost")), "IO_ERROR")
            finally:
                directory.chmod(0o700)
        self.ok(alice.write("notes", 0, (0, "Saved")))
        self.assertEqual(alice.read("notes"), "Saved Text.")

    def test_small_requests_do_not_wait_for_delayed_acks(self):
        """Split writes used to cost about 40 ms for every command."""
        alice = Cluster(self, stores=1).client()
        samples = []
        for _ in range(30):
            began = time.perf_counter()
            self.ok(alice.command("STATS"))
            samples.append(time.perf_counter() - began)
        self.assertLess(statistics.median(samples), 0.02)

    def test_refused_batch_write_does_not_run_its_text(self):
        """Text meant for a locked file used to run as commands."""
        cluster = Cluster(self, stores=1)
        alice = cluster.client()
        for name in ("plan", "important"):
            cluster.file(alice, name, "Keep me.")
        editor, reply = alice.open_direct("WRITE", "plan", 0)
        self.addCleanup(editor.close)
        self.ok(reply)
        text = "0 <<END\nDELETE important\nEND\n1 DELETE important\nETIRW\nREAD important\n"
        for refused in ("WRITE plan 0", "WRITE missing 0", "WRITE plan x", "WRITE", 'WRITE "plan 0'):
            with self.subTest(refused):
                result = subprocess.run(
                    [str(ROOT / "bin" / ("client" + EXT)), "127.0.0.1", str(cluster.nm_port), "alice", "--batch"],
                    input=refused + "\n" + text, text=True, capture_output=True, timeout=12)
                self.assertEqual(result.returncode, 1, result.stderr)
                self.assertEqual(result.stdout.strip(), "Keep me.", result.stderr)

    def test_client_leaves_edit_mode_when_storage_ends_the_edit(self):
        cluster = Cluster(self, stores=1)
        cluster.file(cluster.client(), "notes", "Text.")
        with Terminal(cluster.nm_port, "alice") as terminal:
            terminal.command("WRITE notes 0", "edit> ")
            cluster.stop("nm")
            self.assertIn("uncommitted changes were discarded", terminal.command("0 word"))

    @unittest.skipIf(os.name == "nt", "POSIX signals")
    def test_launcher_stops_its_servers(self):
        """`kill` or a closed terminal used to leave three servers running."""
        def free(port):
            with contextlib.suppress(OSError), socket.socket() as probe:
                probe.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
                probe.bind(("127.0.0.1", port))
                return True

        for number in (signal.SIGTERM, signal.SIGHUP):
            # Stay below the ephemeral range so no outgoing connection takes a port.
            base = next(port for port in iter(lambda: random.randrange(20000, 30000), None)
                        if all(free(port + i) for i in range(5)))
            with self.subTest(number.name), tempfile.TemporaryDirectory() as data, subprocess.Popen(
                    [sys.executable, "-B", str(ROOT / "run_cluster.py"), "--port", str(base), "--data", data],
                    stdout=subprocess.PIPE, text=True) as launcher:
                try:
                    self.assertTrue(any("Press Ctrl+C" in line for line in launcher.stdout))
                    launcher.send_signal(number)
                    self.assertEqual(launcher.wait(20), 0)
                finally:
                    launcher.kill()
                self.assertTrue(all(free(base + i) for i in range(5)))


if __name__ == "__main__":
    unittest.main(verbosity=2)
