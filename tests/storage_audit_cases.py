"""Storage transaction, process failure and on-disk regression coverage."""
from concurrent.futures import ThreadPoolExecutor
from contextlib import ExitStack
import os
from pathlib import Path
import re
import secrets
import struct
import subprocess
import tempfile
import threading


class StorageAuditCases:
    def test_08d_many_editors_and_reader_on_one_document(self):
        from integration import Client, receive, send

        count = 12
        name = "many-editors.txt"
        original = " ".join(f"S{i}." for i in range(count))
        self.create(name, original)
        with ExitStack() as stack:
            edits = []
            for i in range(count):
                editor = Client(self.nm_port, f"concurrent{i}")
                stack.callback(editor.close)
                self.ok(self.owner.command("ADDACCESS", name, editor.user, "W"))
                sock, result = editor.open_direct("WRITE", name, i)
                self.ok(result)
                stack.enter_context(sock)
                edits.append(sock)
                send(sock, ["INSERT", "0", f"New{i}."])
                self.ok(receive(sock))
            self.assertEqual(self.owner.read(name), original)
            barrier = threading.Barrier(count + 1)

            def commit(sock):
                barrier.wait(timeout=10)
                send(sock, ["ETIRW"])
                self.ok(receive(sock))

            def committed_indices(text):
                # Every read must be a complete snapshot of some prefix of
                # the commits, with no duplicate, lost or torn sentences.
                parts = re.fullmatch(" ".join(f"(New{i}\\. )?S{i}\\." for i in range(count)), text)
                self.assertIsNotNone(parts, text)
                return {i for i, value in enumerate(parts.groups()) if value is not None}

            with ThreadPoolExecutor(max_workers=count) as pool:
                futures = [pool.submit(commit, sock) for sock in edits]
                barrier.wait(timeout=10)
                previous = set()
                while True:
                    current = committed_indices(self.owner.read(name))
                    self.assertTrue(previous <= current)
                    previous = current
                    if all(future.done() for future in futures):
                        break
                for future in futures:
                    future.result()
            self.assertEqual(committed_indices(self.owner.read(name)), set(range(count)))
            self.ok(self.owner.command("UNDO", name))
            self.assertEqual(len(committed_indices(self.owner.read(name))), count - 1)

    def test_08e_primary_killed_with_uncommitted_draft(self):
        from integration import receive, send, wait_for

        cls = type(self)
        name = "interrupted-primary-draft.txt"
        self.create(name, "Original.")
        self.ok(self.owner.write(name, 0, (0, "Saved")))
        sock, result = self.owner.open_direct("WRITE", name, 0)
        self.ok(result)
        with sock:
            send(sock, ["INSERT", "0", "Tentative"])
            self.ok(receive(sock))
            cls.ss.kill()
            cls.ss.wait(timeout=5)
            cls.ss = self.start_storage("ss1", self.ctrl1, self.client1)
        wait_for(lambda: self.owner.read(name) == "Saved Original.")
        self.ok(self.owner.command("UNDO", name))
        self.assertEqual(self.owner.read(name), "Original.")
        self.ok(self.owner.write(name, 0, (0, "Recovered")))

    def test_08f_failed_snapshot_preserves_data_acl_and_undo(self):
        from integration import receive, send

        name = "failed-snapshot.txt"
        self.create(name, "Original.")
        self.ok(self.owner.write(name, 0, (0, "Saved")))
        sock, result = self.owner.open_direct("WRITE", name, 0)
        self.ok(result)
        with sock:
            send(sock, ["INSERT", "0", "Unpublished"])
            self.ok(receive(sock))
            snapshot, = [p for p in (self.data / "ss1").glob("*.doc") if name.encode() in p.read_bytes()]
            # An occupied staging path forces a real fopen failure even when
            # the test user has privileges that would bypass file mode bits.
            staging_path = snapshot.with_suffix(".doc.tmp")
            staging_path.mkdir()
            try:
                send(sock, ["ETIRW"])
                self.error(receive(sock), "IO_ERROR")
                self.ok(self.owner.command("ADDACCESS", name, "bob", "W"))
                self.assertIn("bob:W\n", self.owner.command("INFO", name)[1])
                self.ok(self.owner.command("REMACCESS", name, "bob"))
            finally:
                staging_path.rmdir()
        self.error(self.bob.command("READ", name), "ACCESS_DENIED")
        self.assertEqual(self.owner.read(name), "Saved Original.")
        self.ok(self.owner.command("UNDO", name))
        self.assertEqual(self.owner.read(name), "Original.")

    def test_08g_corrupt_persistence_refuses_startup(self):
        from integration import EXT, ROOT, ports

        def record(fields):
            return struct.pack("!Q", len(fields)) + b"".join(
                struct.pack("!Q", len(field)) + field for field in fields
            )

        # These are valid frame sequences with impossible document metadata
        # or an incomplete ledger record. Never overwrite them at startup.
        document = record([b"DOCSPP1", b"bad", b"alice", b"", b"isolated", b"999", b"1",
                           b"1", b"1", b"1", b"1", b"alice", b"word", b"0", b""])
        ledger = record([b"REPLICAS1", b"unfinished"])
        env = {**os.environ, "DOCSPP_CLUSTER_SECRET": secrets.token_hex(32)}
        with tempfile.TemporaryDirectory() as directory:
            folder = Path(directory)
            nm, control, client = ports(3)
            for program, filename, data, args, expected in [
                ("storage", "0" * 32 + ".doc", document,
                 ["127.0.0.1", nm, "isolated", control, client, directory, "127.0.0.1"], b"Corrupt document"),
                ("nameserver", "replicas.db", ledger, [nm, directory], b"Corrupt replica ledger"),
            ]:
                with self.subTest(program=program):
                    path = folder / filename
                    path.write_bytes(data)
                    result = subprocess.run([str(ROOT / "bin" / (program + EXT)), *map(str, args)],
                                            env=env, capture_output=True, timeout=6)
                    self.assertEqual(result.returncode, 2, result.stderr)
                    self.assertIn(expected, result.stderr)
                    self.assertEqual(path.read_bytes(), data)

    def test_21_replica_reader_survives_primary_return(self):
        from integration import wait_for

        cls = type(self)
        if not hasattr(cls, "ss2"):
            cls.ss2 = self.start_storage("ss2", self.ctrl2, self.client2)
        name = "replica-last-reader.txt"
        self.create(name, "Original.")
        self.ok(self.owner.command("ADDACCESS", name, "bob", "R"))
        self.assertEqual(self.owner.read(name), "Original.")
        info = self.owner.command("INFO", name)[1]
        primary, backup = ("ss1", "ss2") if "Storage: ss1" in info else ("ss2", "ss1")
        wait_for(lambda: any(line.startswith(f"Replica: {backup} ") and line.endswith("(current)")
                             for line in self.owner.command("INFO", name)[1].splitlines()))
        proc = cls.ss if primary == "ss1" else cls.ss2
        proc.terminate()
        proc.wait(timeout=5)
        try:
            self.assertEqual(self.bob.read(name), "Original.")
            self.assertIn("by bob", self.owner.command("INFO", name)[1])
        finally:
            if primary == "ss1":
                cls.ss = self.start_storage(primary, self.ctrl1, self.client1)
            else:
                cls.ss2 = self.start_storage(primary, self.ctrl2, self.client2)
        wait_for(lambda: self.owner.command("WRITE", name, 0)[0] == "ROUTE")
        self.assertIn("by bob", self.owner.command("INFO", name)[1])
        self.ok(self.owner.command("CHECKPOINT", name, "before"))
        self.ok(self.owner.command("ADDACCESS", name, "eve", "R"))
        self.ok(self.owner.write(name, 0, (0, "Updated")))
        self.assertIn("by bob", self.owner.command("INFO", name)[1])
        self.assertEqual(self.eve.read(name), "Updated Original.")
        self.assertIn("by eve", self.owner.command("INFO", name)[1])
