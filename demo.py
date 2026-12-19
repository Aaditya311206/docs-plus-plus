"""Print the two-writer regression as a live timeline using two C CLI processes."""
from contextlib import ExitStack
import os
from pathlib import Path
import secrets
import socket
import subprocess
import sys
import tempfile
import time

ROOT = Path(__file__).resolve().parent
sys.path.insert(0, str(ROOT / "tests"))
from cli_harness import EXT, Terminal
from integration import ports, wait_for


def stop(process):
    if process.poll() is None:
        process.terminate()
    process.wait(timeout=5)


def ready(port):
    with socket.create_connection(("127.0.0.1", port), timeout=0.25):
        return True


def run():
    server_env = {**os.environ, "DOCSPP_CLUSTER_SECRET": secrets.token_hex(32)}
    nm, control1, client1, control2, client2 = ports(5)
    with ExitStack() as resources:
        data = Path(resources.enter_context(tempfile.TemporaryDirectory(prefix="docspp-demo-")))

        def launch(name, label, *args):
            log = resources.enter_context((data / f"{label}.log").open("wb"))
            process = subprocess.Popen(
                [str(ROOT / "bin" / (name + EXT)), *map(str, args)], cwd=ROOT,
                stdout=log, stderr=subprocess.STDOUT, env=server_env,
            )
            resources.callback(stop, process)

        launch("nameserver", "coordinator", nm, data / "nm")
        wait_for(lambda: ready(nm))
        for server_id, control, client in (("ss1", control1, client1), ("ss2", control2, client2)):
            launch("storage", server_id, "127.0.0.1", nm, server_id, control, client, data / server_id, "127.0.0.1")
            wait_for(lambda: ready(client))
        alice = resources.enter_context(Terminal(nm, "alice"))
        bob = resources.enter_context(Terminal(nm, "bob"))
        started = time.monotonic()

        def show(who, command, output):
            elapsed = time.monotonic() - started
            print(f"[{elapsed:6.2f}s] {who:<5} > {command}", flush=True)
            for line in output.strip("\n").splitlines():
                print(f"                  {line}", flush=True)

        def step(terminal, who, command, expected, prompt="docs++> "):
            output = terminal.command(command, prompt)
            show(who, command, output)
            if expected not in output or "ERROR [" in output:
                raise AssertionError(f"Expected {expected!r}, got {output!r}")
            return output

        def create_first():
            output = alice.command("CREATE notes")
            if "SERVER_UNAVAILABLE" in output:
                return False
            show("Alice", "CREATE notes", output)
            assert "File created" in output, output
            return True

        print("Two clients logged in to the name server. Storage is selected per file.",
              flush=True)
        wait_for(create_first)
        step(alice, "Alice", "WRITE notes 0", "Sentence locked", "edit> ")
        step(alice, "Alice", "0 One. Two.", "One. Two.", "edit> ")
        step(alice, "Alice", "ETIRW", "Write committed")
        step(alice, "Alice", "ADDACCESS -W notes bob", "Access updated")
        step(alice, "Alice", "WRITE notes 0", "Sentence locked", "edit> ")
        step(bob, "Bob", "WRITE notes 1", "Sentence locked", "edit> ")
        step(alice, "Alice", "0 Zero.", "Zero. One.", "edit> ")
        step(alice, "Alice", "ETIRW", "Write committed")
        step(bob, "Bob", "0 Blue", "Blue Two.", "edit> ")
        step(bob, "Bob", "ETIRW", "Write committed")
        assert step(alice, "Alice", "READ notes", "Zero. One. Blue Two.").strip() == "Zero. One. Blue Two."
        step(alice, "Alice", "UNDO notes", "Undo successful")
        assert step(bob, "Bob", "READ notes", "Zero. One. Two.").strip() == "Zero. One. Two."

        print("\nEntering a multiline script through the client", flush=True)
        step(alice, "Alice", "CREATE commands", "File created")
        step(alice, "Alice", "WRITE commands 0", "Sentence locked", "edit> ")
        script = "echo Hello-from-DocsPlusPlus\nls\necho Done"
        step(alice, "Alice", "0 <<LINES\n" + script + "\nLINES", "echo Hello-from-DocsPlusPlus", "edit> ")
        step(alice, "Alice", "ETIRW", "Write committed")
        assert script in step(alice, "Alice", "READ commands", script)
        response = alice.command("EXEC commands")
        show("Alice", "EXEC commands", response)
        if "EXEC_UNAVAILABLE" not in response:
            assert "ERROR [" not in response and "Hello-from-DocsPlusPlus" in response and "Done" in response, response


if __name__ == "__main__":
    run()
