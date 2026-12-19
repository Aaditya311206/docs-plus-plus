"""Runtime checks executed after the isolated Linux worker reports readiness."""
from concurrent.futures import ThreadPoolExecutor
from contextlib import ExitStack, closing
import time


def verify_worker(owner, create, receive):
    def run(name, script):
        create(name, script)
        started = time.monotonic()
        response = owner.command("EXEC", name)
        assert response[0] == "OK", response
        output = bytearray()
        errors = bytearray()
        while True:
            frame = receive(owner.sock)
            if frame[0] == "STOP":
                return bytes(output), bytes(errors), frame[1:], time.monotonic() - started
            assert frame[0] in ("STDOUT", "STDERR"), frame
            (output if frame[0] == "STDOUT" else errors).extend(bytes.fromhex(frame[1]))

    output, _, status, _ = run(
        "exec-workspace.txt",
        "test \"$(busybox id -u)\" = 65534 || exit 40\n"
        "test ! -e /etc/passwd && test ! -e /proc/self && test ! -e /mnt/c || exit 41\n"
        "test \"$PWD\" = /work || exit 42\n"
        "echo temporary > proof\nls\ncat proof\n",
    )
    assert status == ["0", "EXITED"] and output.splitlines() == [b"proof", b"temporary"], (status, output)
    _, _, status, _ = run("exec-clean.txt", "test ! -e /work/proof\n")
    assert status == ["0", "EXITED"], status
    _, _, status, elapsed = run("exec-time.txt", "sleep 20\n")
    assert status == ["124", "TIME_LIMIT"] and elapsed < 12, (status, elapsed)
    output, errors, status, _ = run("exec-output.txt", "busybox yes output\n")
    assert status == ["125", "OUTPUT_LIMIT"] and len(output) + len(errors) == 65536, status
    output, errors, status, _ = run(
        "exec-exact-limit.txt", "printf '%032768d' 0\nprintf '%032768d' 0 >&2\n"
    )
    assert status == ["0", "EXITED"] and output == errors == b"0" * 32768, status

    # Ask an ordinary network applet for a local socket. With no socket filter
    # an unused loopback port would report connection refused, even in a fresh
    # network namespace. Some minimal BusyBox builds omit this applet.
    output, errors, status, _ = run(
        "exec-socket-policy.txt",
        "if busybox --list | busybox grep -qx nc; then\n"
        "  : > empty\n"
        "  busybox nc 127.0.0.1 9 < empty > diagnostic 2>&1 && exit 50\n"
        "  busybox grep -qi 'operation not permitted' diagnostic || exit 51\n"
        "  echo socket-denied\n"
        "else echo applet-unavailable; fi\n",
    )
    assert status == ["0", "EXITED"] and output.strip() in (
        b"socket-denied", b"applet-unavailable"
    ), (output, errors, status)
    print(" [isolated socket check: " + output.decode().strip() + "]", flush=True)

    # Four independent sessions run concurrently. Ordinary document requests
    # stay available, and a waiting caller can run once worker slots free up.
    with ExitStack() as stack:
        workers = [
            stack.enter_context(closing(type(owner)(owner.sock.getpeername()[1], owner.user)))
            for _ in range(4)
        ]
        with ThreadPoolExecutor(max_workers=len(workers)) as pool:
            results = list(pool.map(lambda client: client.command("EXEC", "exec-time.txt"), workers))
        assert all(response[0] == "OK" for response in results), results
        response = owner.command("EXEC", "exec-clean.txt")
        assert response[:2] == ["ERR", "SERVER_BUSY"], response
        assert owner.command("INFO", "exec-time.txt")[0] == "OK"
        for client in workers:
            assert receive(client.sock) == ["STOP", "124", "TIME_LIMIT"]
    output, _, status, _ = run("exec-after-load.txt", "echo available\n")
    assert status == ["0", "EXITED"] and output == b"available\n", (status, output)
