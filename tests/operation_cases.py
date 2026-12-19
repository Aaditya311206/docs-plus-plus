"""Wire startup, error classification and operation log regressions."""
from concurrent.futures import ThreadPoolExecutor
from contextlib import closing
import os
import socket
import struct
import subprocess


class OperationCases:
    def test_12d_cli_startup_endpoints_and_deferred_storage(self):
        from integration import EXT, ROOT, hello_fields, receive, send

        with socket.socket() as listener:
            listener.bind(("127.0.0.1", 0))
            listener.listen()
            listener.settimeout(5)
            host, port = listener.getsockname()
            with subprocess.Popen([str(ROOT / "bin" / ("client" + EXT)), "localhost",
                                   str(port), "wire-user", "--batch"],
                                  stdin=subprocess.DEVNULL, stdout=subprocess.PIPE,
                                  stderr=subprocess.PIPE) as cli:
                try:
                    conn, peer = listener.accept()
                    with conn:
                        conn.settimeout(5)
                        self.assertEqual(receive(conn),
                                         ["HELLO", "wire-user", peer[0], str(port), "DEFERRED"])
                        send(conn, ["OK", "Registered"])
                    _, stderr = cli.communicate(timeout=5)
                    self.assertEqual(cli.returncode, 0, stderr)
                finally:
                    if cli.poll() is None:
                        cli.kill()

        for index, bad in [(2, "localhost"), (3, "0"), (3, "65536"), (4, "12345")]:
            with self.subTest(field=index, value=bad):
                with socket.create_connection((host, self.nm_port), timeout=5) as conn:
                    frame = list(hello_fields(conn, "wire-invalid"))
                    frame[index] = bad
                    send(conn, frame)
                    self.error(receive(conn), "BAD_REQUEST")
        name = "wire-route.txt"
        self.create(name)
        route = self.owner.command("READ", name)
        self.assertEqual(route[:3], ["ROUTE", host, str(self.client1)])

    def test_12e_unsupported_commands_and_valid_errors(self):
        from integration import receive, send

        name = "error-dispatch.txt"
        self.create(name, "Original.")
        for client in (self.owner, self.bob):
            responses = [client.command("BOGUS", target) for target in (name, "absent-error.txt")]
            self.assertEqual(responses[0], responses[1])
            self.error(responses[0], "BAD_REQUEST")
        self.error(self.owner.command("READ", "absent-error.txt"), "NOT_FOUND")
        self.error(self.bob.command("READ", name), "ACCESS_DENIED")
        self.error(self.owner.command("WRITE", name, "-1"), "INVALID_INDEX")
        edit, reply = self.owner.open_direct("WRITE", name, 0)
        self.ok(reply)
        with edit:
            other, reply = self.owner.open_direct("WRITE", name, 0)
            with other:
                self.error(reply, "LOCKED")
            send(edit, ["INSERT", 99, "text"])
            self.error(receive(edit), "INVALID_INDEX")
            fields = [b"INSERT", b"0", b"\xff"]
            edit.sendall(struct.pack("!Q", len(fields)) + b"".join(
                struct.pack("!Q", len(field)) + field for field in fields))
            self.error(receive(edit), "BAD_REQUEST")
            send(edit, ["ABORT"])
            self.ok(receive(edit))

        for verb in ("BOGUS", "REP_BOGUS"):
            replies = []
            for target in (name, "absent-error.txt"):
                with socket.create_connection(("127.0.0.1", self.ctrl1), timeout=5) as conn:
                    send(conn, ["CONTROL", self.server_env["DOCSPP_CLUSTER_SECRET"], verb, target])
                    replies.append(receive(conn))
            self.assertEqual(replies[0], replies[1])
            self.error(replies[0], "BAD_REQUEST")

    def test_12f_operation_log_outcomes(self):
        from integration import Client, receive, send, wait_for

        def peer_rows(path, port, op):
            return [dict(field.split("=", 1) for field in line.split()[1:] if "=" in field)
                    for line in path.read_text().splitlines()
                    if f"peer=127.0.0.1:{port} " in line and f"op={op} " in line]

        nm_log = self.data / "nm" / "nameserver.log"
        ss_log = self.data / "ss1" / "storage.log"
        with socket.create_connection(("127.0.0.1", self.nm_port), timeout=5) as conn:
            rejected = conn.getsockname()[1]
            send(conn, ["HELLO", "secret-rejected-name contents"])
            self.error(receive(conn), "BAD_REQUEST")
        wait_for(lambda: len(peer_rows(nm_log, rejected, "HELLO")) == 2)
        request, outcome = peer_rows(nm_log, rejected, "HELLO")
        self.assertEqual(request["status"], "REQUEST")
        self.assertEqual(outcome["request_id"], request["request_id"])
        self.assertEqual((outcome["status"], outcome["result"]), ("RESPONSE", "BAD_REQUEST"))

        name = "logged-operation.txt"
        text = "private-content-marker second third fourth fifth"
        self.create(name, text)
        owner_port = self.owner.sock.getsockname()[1]
        wait_for(lambda: any(row["status"] == "RESPONSE" for row in
                             peer_rows(nm_log, owner_port, "CREATE")))
        created = peer_rows(nm_log, owner_port, "CREATE")[-1]
        self.assertEqual(created["result"], "OK")
        control_rows = [line for line in ss_log.read_text().splitlines()
                        if f"request_id={created['request_id']} " in line and "op=CREATE " in line]
        self.assertEqual(len(control_rows), 2)
        self.assertIn("status=REQUEST", control_rows[0])
        self.assertIn("status=RESPONSE result=OK", control_rows[1])

        def command(user):
            with closing(Client(self.nm_port, user)) as client:
                port = client.sock.getsockname()[1]
                reply = client.command("READ", name)
                self.error(reply, "ACCESS_DENIED")
                wait_for(lambda: len(peer_rows(nm_log, port, "READ")) == 2)
                rows = peer_rows(nm_log, port, "READ")
                self.assertEqual([r["user"] for r in rows], [user, user])
                self.assertEqual([r["status"] for r in rows], ["REQUEST", "RESPONSE"])
                self.assertEqual(rows[-1]["result"], "ACCESS_DENIED")
                self.assertEqual(rows[0]["request_id"], rows[1]["request_id"])
                return rows[0]["request_id"]

        with ThreadPoolExecutor(max_workers=2) as pool:
            ids = list(pool.map(command, ["log-denied-a", "log-denied-b"]))
        self.assertNotEqual(ids[0], ids[1])

        self.ok(self.owner.command("ADDACCESS", name, "bob", "R"))
        revoked = self.bob.command("READ", name)
        self.assertEqual(revoked[0], "ROUTE")
        self.ok(self.owner.command("REMACCESS", name, "bob"))
        with socket.create_connection((revoked[1], int(revoked[2])), timeout=5) as conn:
            denied_port = conn.getsockname()[1]
            send(conn, ["DIRECT", revoked[3]])
            self.error(receive(conn), "ACCESS_DENIED")
        wait_for(lambda: len(peer_rows(ss_log, denied_port, "READ")) == 2)
        request, outcome = peer_rows(ss_log, denied_port, "READ")
        self.assertEqual(request["request_id"], outcome["request_id"])
        self.assertEqual((outcome["status"], outcome["result"]), ("RESPONSE", "ACCESS_DENIED"))

        route = self.owner.command("STREAM", name)
        self.assertEqual(route[0], "ROUTE")
        with socket.create_connection((route[1], int(route[2])), timeout=5) as stream:
            port = stream.getsockname()[1]
            send(stream, ["DIRECT", route[3]])
            self.ok(receive(stream))
            self.assertEqual(receive(stream), ["WORD", "private-content-marker"])
            linger_format = "HH" if os.name == "nt" else "ii"
            stream.setsockopt(socket.SOL_SOCKET, socket.SO_LINGER, struct.pack(linger_format, 1, 0))
        wait_for(lambda: any(r["status"] == "SEND_FAILED" for r in peer_rows(ss_log, port, "STREAM")))
        rows = peer_rows(ss_log, port, "STREAM")
        self.assertEqual(len({row["request_id"] for row in rows}), 1)
        self.assertEqual([row["status"] for row in rows[:2]], ["REQUEST", "ACK"])
        self.assertIn("FRAME", [row["status"] for row in rows[2:-1]])
        self.assertEqual((rows[-1]["status"], rows[-1]["result"]), ("SEND_FAILED", "WORD"))
        self.assertTrue(all(row["status"] == "FRAME" for row in rows[2:-1]))

        self.assertEqual(self.owner.read(name), text)
        for path in (nm_log, ss_log):
            logs = path.read_text()
            for sensitive in (route[3], revoked[3], "private-content-marker", "secret-rejected-name",
                              self.server_env["DOCSPP_CLUSTER_SECRET"]):
                self.assertNotIn(sensitive, logs)
