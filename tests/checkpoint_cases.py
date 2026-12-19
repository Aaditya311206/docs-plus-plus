"""End-to-end checkpoint storage, permissions, undo, and restart tests."""


class CheckpointCases:
    def test_14b_checkpoints(self):
        from integration import send, receive

        name = "checkpoints.txt"
        first = "One.\n  Two."
        self.create(name, first)
        self.ok(self.owner.command("ADDACCESS", name, "bob", "W"))
        self.ok(self.owner.command("ADDACCESS", name, "eve", "R"))
        edit, result = self.bob.open_direct("WRITE", name, 1)
        self.ok(result)
        with edit:
            # The line break is a word here, followed by two ASCII spaces.
            send(edit, ["INSERT", "1", "Late"])
            self.ok(receive(edit))
            self.ok(self.owner.command("CHECKPOINT", name, "first"))
            self.error(self.owner.command("REVERT", name, "first"), "LOCKED")
            send(edit, ["ETIRW"])
            self.ok(receive(edit))
        current = "One.\n  Late Two."
        self.assertEqual(self.owner.read(name), current)
        self.assertEqual(self.eve.command("VIEWCHECKPOINT", name, "first"), ["OK", first])
        self.assertEqual(self.eve.command("LISTCHECKPOINTS", name), ["OK", "first"])
        self.error(self.eve.command("REVERT", name, "first"), "ACCESS_DENIED")
        self.error(self.eve.command("CHECKPOINT", name, "denied"), "ACCESS_DENIED")
        self.error(self.bob.command("CHECKPOINT", name, "first"), "ALREADY_EXISTS")
        self.error(self.bob.command("VIEWCHECKPOINT", name, "missing"), "NOT_FOUND")
        self.ok(self.bob.command("CHECKPOINT", name, "second"))
        self.ok(self.bob.command("REVERT", name, "first"))
        self.assertEqual(self.owner.read(name), first)
        self.ok(self.owner.command("UNDO", name))
        self.assertEqual(self.owner.read(name), current)

    def test_14c_checkpoint_survives_restart(self):
        from integration import wait_for

        name = "tag-restart.txt"
        self.create(name, "Committed.")
        self.ok(self.owner.command("CHECKPOINT", name, "v1"))
        self.ss.terminate()
        self.ss.wait(timeout=5)
        type(self).ss = self.start_storage("ss1", self.ctrl1, self.client1)
        wait_for(lambda: self.owner.command("LISTCHECKPOINTS", name) == ["OK", "v1"])
        self.assertEqual(self.owner.command("VIEWCHECKPOINT", name, "v1"), ["OK", "Committed."])
        self.ok(self.owner.command("DELETE", name))
        self.create(name)
        self.assertEqual(self.owner.command("LISTCHECKPOINTS", name), ["OK"])
