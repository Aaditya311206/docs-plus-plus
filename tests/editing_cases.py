"""Additional regression cases for interacting edit boundaries."""
import socket


class EditingCases:
    def test_08a_merge_with_concurrently_locked_suffix(self):
        from integration import send, receive

        name = "merge.txt"
        self.create(name, "One.\n\tTwo.")
        self.ok(self.owner.command("ADDACCESS", name, "bob", "W"))
        later, result = self.bob.open_direct("WRITE", name, 1)
        self.ok(result)
        with later:
            self.ok(self.owner.write(name, 0, (1, "Red")))
            self.assertEqual(self.owner.read(name), "One. Red \n\tTwo.")
            self.error(self.owner.write(name, 1), "LOCKED")
            send(later, ["INSERT", "0", "Blue"])
            self.ok(receive(later))
            send(later, ["ETIRW"])
            self.ok(receive(later))
        self.assertEqual(self.owner.read(name), "One. Red Blue \n\tTwo.")
        self.ok(self.owner.command("UNDO", name))
        self.assertEqual(self.owner.read(name), "One. Red \n\tTwo.")

    def test_08b_append_slot_offsets_and_noop_undo(self):
        from integration import send, receive

        name = "append-slot.txt"
        self.create(name, "One.")
        append, result = self.owner.open_direct("WRITE", name, 1)
        self.ok(result)
        with append:
            self.ok(self.owner.write(name, 0, (0, "Zero."), (0, "Before")))
            send(append, ["INSERT", "1", "Two."])
            self.ok(receive(append))
            send(append, ["ETIRW"])
            self.ok(receive(append))
        self.assertEqual(self.owner.read(name), "Before Zero. One. Two.")
        self.ok(self.owner.write(name, 1))
        self.ok(self.owner.command("UNDO", name))
        self.assertEqual(self.owner.read(name), "Before Zero. One.")

    def test_08c_ticket_after_recreation(self):
        from integration import send, receive

        name = "recreated.txt"
        self.create(name, "Old.")
        route = self.owner.command("READ", name)
        self.assertEqual(route[0], "ROUTE")
        self.ok(self.owner.command("DELETE", name))
        self.create(name, "New.")
        with socket.create_connection((route[1], int(route[2]))) as conn:
            send(conn, ["DIRECT", route[3]])
            self.error(receive(conn), "ACCESS_DENIED")
