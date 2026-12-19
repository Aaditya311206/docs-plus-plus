"""Owner-managed request inbox over the live client protocol."""


class AccessCases:
    def test_access_request_lifecycle(self):
        name = "review-board.txt"
        self.create(name, "Draft.")
        self.ok(self.bob.command("REQUESTACCESS", name, "R"))
        self.ok(self.bob.command("REQUESTACCESS", name, "R"))
        self.ok(self.eve.command("REQUESTACCESS", name, "W"))
        self.assertEqual(self.bob.command("REQUESTS"), ["OK"])
        self.error(self.bob.command("REQUESTS", name), "ACCESS_DENIED")
        self.error(self.bob.command("APPROVE", name, "bob"), "ACCESS_DENIED")
        self.error(self.eve.command("DENY", name, "bob"), "ACCESS_DENIED")
        requests = self.owner.command("REQUESTS", name)
        self.assertCountEqual(requests[1:], [f"{name}\tbob\tR", f"{name}\teve\tW"])
        self.ok(self.owner.command("APPROVE", name, "bob"))
        self.assertEqual(self.bob.read(name), "Draft.")
        self.error(self.bob.command("WRITE", name, "0"), "ACCESS_DENIED")
        self.ok(self.owner.command("DENY", name, "eve"))
        self.error(self.eve.command("READ", name), "ACCESS_DENIED")
        self.assertEqual(self.owner.command("REQUESTS", name), ["OK"])
        self.error(self.bob.command("REQUESTACCESS", name, "R"), "ALREADY_GRANTED")
        self.ok(self.bob.command("REQUESTACCESS", name, "W"))
        self.ok(self.owner.command("APPROVE", name, "bob"))
        self.ok(self.bob.write(name, 0, (0, "Revised")))
        self.assertEqual(self.owner.read(name), "Revised Draft.")

    def test_access_requests_follow_move_and_clear_on_delete(self):
        self.create("moving-inbox.txt")
        self.ok(self.owner.command("CREATEFOLDER", "request-archive"))
        self.ok(self.eve.command("REQUESTACCESS", "moving-inbox.txt", "W"))
        self.ok(self.owner.command("MOVE", "moving-inbox.txt", "request-archive"))
        moved = "request-archive/moving-inbox.txt"
        self.assertIn(f"{moved}\teve\tW", self.owner.command("REQUESTS"))
        self.ok(self.owner.command("APPROVE", moved, "eve"))
        self.ok(self.eve.write(moved, 0, (0, "Granted.")))
        self.ok(self.bob.command("REQUESTACCESS", moved, "R"))
        self.ok(self.owner.command("DELETE", moved))
        self.create(moved)
        self.assertEqual(self.owner.command("REQUESTS", moved), ["OK"])
        self.error(self.owner.command("APPROVE", moved, "bob"), "NO_REQUEST")
