"""Catalog ACL durability and authorization across a storage outage."""
from contextlib import closing
import struct


class AclAuthorityCases:
    def test_08h_acl_catalog_persistence_failure_rolls_back(self):
        name = "catalog-acl-failure.txt"
        self.create(name, "Before.")
        self.ok(self.owner.command("ADDACCESS", name, "bob", "W"))
        staging = self.data / "nm" / "catalog.db.tmp"
        staging.mkdir()
        try:
            self.error(self.owner.command("REMACCESS", name, "bob"), "IO_ERROR")
            self.error(self.owner.command("ADDACCESS", name, "eve", "R"), "IO_ERROR")
            self.assertIn("bob:W\n", self.owner.command("INFO", name)[1])
            self.assertNotIn("eve:R\n", self.owner.command("INFO", name)[1])
        finally:
            staging.rmdir()
        self.assertEqual(self.bob.read(name), "Before.")
        self.error(self.eve.command("READ", name), "ACCESS_DENIED")

    def test_18b_acl_changes_with_primary_offline_and_catalog_restart(self):
        from integration import Client, receive, wait_for

        cls = type(self)
        name = "acl-authority.txt"
        self.create(name, "Committed.")
        self.ok(self.owner.command("ADDACCESS", name, "bob", "W"))
        with closing(Client(self.nm_port, "retained-reader")):
            self.ok(self.owner.command("ADDACCESS", name, "retained-reader", "R"))

        info = self.owner.command("INFO", name)[1]
        primary = "ss1" if "Storage: ss1" in info else "ss2"
        backup = "ss2" if primary == "ss1" else "ss1"
        control, client = ((self.ctrl1, self.client1) if primary == "ss1"
                           else (self.ctrl2, self.client2))
        wait_for(lambda: f"Replica: {backup} " in self.owner.command("INFO", name)[1]
                 and "(current)" in self.owner.command("INFO", name)[1])
        proc = cls.ss if primary == "ss1" else cls.ss2
        proc.terminate()
        proc.wait(timeout=5)

        self.error(self.bob.command("ADDACCESS", name, "eve", "W"), "ACCESS_DENIED")
        self.error(self.bob.command("REMACCESS", name, "eve"), "ACCESS_DENIED")
        self.ok(self.owner.command("REMACCESS", name, "bob"))
        self.ok(self.owner.command("ADDACCESS", name, "eve", "R"))
        self.assertNotIn("bob:W\n", self.owner.command("INFO", name)[1])
        self.assertIn("eve:R\n", self.owner.command("INFO", name)[1])
        self.assertIn(name, self.eve.command("VIEW"))
        self.assertNotIn(name, self.bob.command("VIEW"))
        self.error(self.bob.command("READ", name), "ACCESS_DENIED")
        self.error(self.bob.command("WRITE", name, 0), "ACCESS_DENIED")
        self.error(self.eve.command("WRITE", name, 0), "ACCESS_DENIED")
        self.assertEqual(self.eve.read(name), "Committed.")
        stream, reply = self.eve.open_direct("STREAM", name)
        self.ok(reply)
        with stream:
            self.assertEqual(receive(stream), ["WORD", "Committed."])
            self.assertEqual(receive(stream), ["STOP"])

        for connection in (cls.owner, cls.bob, cls.eve):
            connection.close()
        cls.nm.terminate()
        cls.nm.wait(timeout=5)
        cls.nm = cls.start("nameserver", cls.nm_port, cls.data / "nm")
        wait_for(lambda: cls.connectable(cls.nm_port))
        cls.owner = Client(cls.nm_port, "alice")
        cls.bob = Client(cls.nm_port, "bob")
        cls.eve = Client(cls.nm_port, "eve")
        self.assertIn(f"Storage: {primary} (offline)", self.owner.command("INFO", name)[1])
        self.assertIn("eve:R\n", self.owner.command("INFO", name)[1])
        self.error(self.bob.command("READ", name), "ACCESS_DENIED")
        wait_for(lambda: self.eve.read(name) == "Committed.")

        # Give the returning primary a legacy on-disk ACL with the revoked grant.
        # Leave content, physical identity, revision and undo fields untouched.
        snapshot, = [p for p in (self.data / primary).glob("*.doc")
                     if name.encode() in p.read_bytes()]
        raw = snapshot.read_bytes()
        offset = 8
        for _ in range(3):
            offset += 8 + struct.unpack_from("!Q", raw, offset)[0]
        acl_size, = struct.unpack_from("!Q", raw, offset)
        legacy = b"bob:W\nretained-reader:R\n"
        snapshot.write_bytes(raw[:offset] + struct.pack("!Q", len(legacy)) +
                             legacy + raw[offset + 8 + acl_size:])

        restarted = cls.start_storage(primary, control, client)
        if primary == "ss1":
            cls.ss = restarted
        else:
            cls.ss2 = restarted
        wait_for(lambda: self.eve.command("READ", name)[:3] == ["ROUTE", "127.0.0.1", str(client)])
        self.assertEqual(self.eve.read(name), "Committed.")
        with closing(Client(self.nm_port, "retained-reader")) as reader:
            self.assertEqual(reader.read(name), "Committed.")
            self.error(reader.command("WRITE", name, 0), "ACCESS_DENIED")
        self.error(self.bob.command("READ", name), "ACCESS_DENIED")
        self.error(self.bob.command("WRITE", name, 0), "ACCESS_DENIED")
        self.error(self.eve.command("WRITE", name, 0), "ACCESS_DENIED")
        self.error(self.owner.command("REMACCESS", name, "alice"), "ACCESS_DENIED")
        self.ok(self.owner.write(name, 0, (0, "Owner")))
        self.assertNotIn("bob:W\n", self.owner.command("INFO", name)[1])
        self.assertEqual(self.eve.read(name), "Owner Committed.")
        self.ok(self.owner.command("UNDO", name))
        self.assertEqual(self.eve.read(name), "Committed.")

    def test_18c_unresolved_permit_survives_restart_and_is_reconciled(self):
        from integration import Client, receive, send, wait_for
        import secrets
        import socket

        cls = type(self)
        name = "pending-permit.txt"
        self.create(name, "Before.")
        self.ok(self.owner.command("ADDACCESS", name, "bob", "W"))
        info = self.owner.command("INFO", name)[1]
        primary = "ss1" if "Storage: ss1" in info else "ss2"
        control, client = ((self.ctrl1, self.client1) if primary == "ss1"
                           else (self.ctrl2, self.client2))
        proc = cls.ss if primary == "ss1" else cls.ss2

        # Act as the trusted SS control peer and simulate a permit whose
        # completion was lost. The real process on that endpoint is stopped.
        proc.terminate()
        proc.wait(timeout=5)
        commit_id = secrets.token_hex(16)
        with socket.create_connection(("127.0.0.1", self.nm_port), timeout=5) as store:
            send(store, ["COMMIT_BEGIN", self.server_env["DOCSPP_CLUSTER_SECRET"], primary,
                         name, "bob", commit_id, "127.0.0.1", control])
            self.ok(receive(store))
        self.error(self.owner.command("REMACCESS", name, "bob"), "LOCKED")

        for connection in (cls.owner, cls.bob, cls.eve):
            connection.close()
        cls.nm.terminate()
        cls.nm.wait(timeout=5)
        cls.nm = cls.start("nameserver", cls.nm_port, cls.data / "nm")
        wait_for(lambda: cls.connectable(cls.nm_port))
        cls.owner = Client(cls.nm_port, "alice")
        cls.bob = Client(cls.nm_port, "bob")
        cls.eve = Client(cls.nm_port, "eve")
        self.error(self.owner.command("REMACCESS", name, "bob"), "LOCKED")
        self.assertIn("bob:W\n", self.owner.command("INFO", name)[1])
        self.assertIn("alice", self.owner.command("LIST"))

        restarted = cls.start_storage(primary, control, client)
        if primary == "ss1":
            cls.ss = restarted
        else:
            cls.ss2 = restarted
        wait_for(lambda: self.owner.command("REMACCESS", name, "bob")[0] == "OK", timeout=30)
        self.error(self.bob.command("READ", name), "ACCESS_DENIED")
        self.assertEqual(self.owner.read(name), "Before.")
        self.assertNotIn(commit_id, (self.data / primary / "storage.log").read_text())
