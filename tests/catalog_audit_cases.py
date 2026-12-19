"""Coordinator persistence and concurrency checks with real client sessions."""
from concurrent.futures import ThreadPoolExecutor
from contextlib import closing
import socket
import threading


class CatalogAuditCases:
    def test_catalog_concurrent_create_has_one_owner(self):
        from integration import Client

        filename = "single-winner.txt"
        users = [f"creator-{index}" for index in range(8)]
        barrier = threading.Barrier(len(users), timeout=15)

        def compete(user):
            with closing(Client(self.nm_port, user)) as client:
                barrier.wait()
                return client.command("CREATE", filename)

        with ThreadPoolExecutor(max_workers=len(users)) as pool:
            results = list(pool.map(compete, users))
        winners = [user for user, reply in zip(users, results) if reply[0] == "OK"]
        self.assertEqual(len(winners), 1, results)
        for user, reply in zip(users, results):
            if user != winners[0]:
                self.error(reply, "ALREADY_EXISTS")
        with closing(Client(self.nm_port, winners[0])) as winner:
            self.assertIn(f"Owner: {winners[0]}\n", winner.command("INFO", filename)[1])
            self.ok(winner.write(filename, 0, (0, "Winner.")))
            self.assertEqual(winner.read(filename), "Winner.")
        outsider = next(user for user in users if user != winners[0])
        with closing(Client(self.nm_port, outsider)) as loser:
            self.error(loser.command("INFO", filename), "ACCESS_DENIED")
            self.error(loser.command("DELETE", filename), "ACCESS_DENIED")

    def test_catalog_invalid_arguments_keep_session(self):
        from integration import Client

        with closing(Client(self.nm_port, "command-syntax")) as client:
            for fields in (("STATS", "extra"), ("VIEW", "-"), ("VIEW", "-aa"),
                           ("VIEW", "-ll"), ("QUIT", "extra")):
                with self.subTest(command=fields):
                    self.error(client.command(*fields), "BAD_REQUEST")
            self.ok(client.command("LIST"))
            self.ok(client.command("QUIT"))

    def test_catalog_registration_rollback_and_reconnect(self):
        from integration import Client, hello_fields, ports, receive, send, wait_for

        port, = ports(1)
        directory = self.data / "registration-rollback"
        process = self.start("nameserver", port, directory)
        try:
            wait_for(lambda: self.connectable(port))
            with closing(Client(port, "existing")) as existing:
                catalog = directory / "catalog.db"
                backup = directory / "saved-catalog"
                catalog.rename(backup)
                catalog.mkdir()
                try:
                    with socket.create_connection(("127.0.0.1", port), timeout=5) as joining:
                        send(joining, hello_fields(joining, "new-user"))
                        self.error(receive(joining), "IO_ERROR")
                    self.assertNotIn("new-user", existing.command("LIST"))
                    with closing(Client(port, "existing")) as reconnected:
                        self.assertEqual(reconnected.command("LIST"), ["OK", "existing"])
                finally:
                    catalog.rmdir()
                    backup.rename(catalog)
                with closing(Client(port, "new-user")) as retry:
                    self.assertCountEqual(retry.command("LIST")[1:], ["existing", "new-user"])
        finally:
            process.terminate()
            process.wait(timeout=5)

    def test_catalog_rejects_inconsistent_persisted_state(self):
        import struct
        from integration import ports

        meta = ["item", "alice", "", "ss1", "0", "0", "1", "1", "1", "1", "alice"]
        bad_meta = list(meta)
        bad_meta[9] = "invalid-revision"
        cases = {
            "metadata": ["CATALOG1", "1", *bad_meta, "alice", "@EXT1"],
            "duplicate-user": ["CATALOG1", "0", "alice", "alice", "@EXT1"],
            "missing-parent": ["CATALOG1", "0", "@EXT1", "FOLDER", "missing/child"],
            "dangling-alias": ["CATALOG1", "0", "@EXT1", "PATH", "absent", "visible"],
            "name-collision": ["CATALOG1", "1", *meta, "alice", "@EXT1", "FOLDER", "item"],
        }
        for label, fields in cases.items():
            with self.subTest(case=label):
                directory = self.data / ("invalid-catalog-" + label)
                directory.mkdir()
                catalog = directory / "catalog.db"
                encoded = [field.encode("ascii") for field in fields]
                snapshot = struct.pack("!Q", len(encoded)) + b"".join(
                    struct.pack("!Q", len(field)) + field for field in encoded
                )
                catalog.write_bytes(snapshot)
                port, = ports(1)
                process = self.start("nameserver", port, directory)
                try:
                    self.assertEqual(process.wait(timeout=5), 2)
                    self.assertEqual(catalog.read_bytes(), snapshot)
                finally:
                    if process.poll() is None:
                        process.terminate()
                        process.wait(timeout=5)
