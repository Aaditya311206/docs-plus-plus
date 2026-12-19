"""Linux EXEC checks using a dedicated, initially empty pids.max=8 leaf."""
from contextlib import contextmanager
import errno
import os
from pathlib import Path
import re
import resource
import select
import subprocess
import sys
import tempfile
import threading

from integration import SystemTests, receive, wait_for


def limits(pid):
    return resource.prlimit(pid, resource.RLIMIT_NPROC)


def counter(path):
    return int(dict(row.split() for row in path.read_text().splitlines())["max"])


def snapshot(group, phase):
    current = int((group / "pids.current").read_text())
    cap = int((group / "pids.max").read_text())
    events = counter(group / "pids.events")
    local = group / "pids.events.local"
    local_max = counter(local) if local.exists() else None
    processes = set(map(int, (group / "cgroup.procs").read_text().split()))
    tasks = set(map(int, (group / "cgroup.threads").read_text().split()))
    print(phase, f"pids.max={cap} current={current} processes={sorted(processes)}",
          f"threads={sorted(tasks)} events.max={events} local.max={local_max}", flush=True)
    assert cap == 8 and current == len(tasks) <= cap, (phase, cap, current, tasks)
    return processes, tasks, events, local_max


def hold_tasks(group):
    # Join the empty test leaf once. Seven new threads inherit membership and
    # are charged by the kernel. The main thread is the eighth task.
    (group / "cgroup.procs").write_text("0")
    ready = threading.Barrier(8, timeout=5)
    release = threading.Event()

    def hold():
        ready.wait()
        release.wait(15)

    threads = [threading.Thread(target=hold) for _ in range(7)]
    try:
        for thread in threads:
            thread.start()
        ready.wait()
        print(threading.get_native_id(), *(t.native_id for t in threads), flush=True)
        if select.select([sys.stdin], [], [], 12)[0]:
            sys.stdin.readline()
    finally:
        release.set()
        for thread in threads:
            if thread.ident is not None:
                thread.join()


@contextmanager
def capacity(group):
    helper = subprocess.Popen([sys.executable, "-B", __file__, "--hold", str(group)],
                              stdin=subprocess.PIPE, stdout=subprocess.PIPE, text=True)
    try:
        assert select.select([helper.stdout], [], [], 7)[0], "helper readiness timed out"
        tids = set(map(int, helper.stdout.readline().split()))
        assert len(tids) == 8 and helper.pid in tids, (helper.pid, tids)
        yield helper.pid, tids
    finally:
        helper.stdin.close()  # EOF releases the barrier participants.
        try:
            status = helper.wait(timeout=3)
        except subprocess.TimeoutExpired:
            helper.kill()
            helper.wait()
            raise
        finally:
            helper.stdout.close()
        print("helper_exit", status, flush=True)
        assert status == 0, status


def drain(sock, expected):
    output = bytearray()
    while True:
        frame = receive(sock)
        if frame[0] == "STOP":
            assert frame[1:] == ["0", "EXITED"], frame
            assert output == expected, (output, expected)
            return
        assert frame[0] == "STDOUT", frame[0]
        output.extend(bytes.fromhex(frame[1]))


def check_budget(group, case, cluster):
    assert group.is_relative_to(Path("/sys/fs/cgroup")), group
    assert not any(p.is_dir() for p in group.iterdir()), "expected a leaf cgroup"
    idle = snapshot(group, "initial")
    assert not idle[0] and not idle[1], idle
    owner = cluster.owner
    # The foreground child itself signals readiness. Its parent waits for it.
    case.create("child", "sh -c 'echo started; exec sleep 2'\necho finished\n")
    case.create("probe", "echo permitted\n")
    case.ok(owner.command("EXEC", "child"))
    frame = receive(owner.sock)
    assert frame == ["STDOUT", b"started\n".hex()], frame
    members, tasks, events, local = snapshot(group, "permitted")
    assert (events, local) == idle[2:]
    assert members.isdisjoint({os.getpid(), cluster.ss.pid, cluster.nm.pid}), members
    parents = {}
    for pid in members:
        status = Path(f"/proc/{pid}/status").read_text().splitlines()
        parents[pid] = int(next(line.split()[1] for line in status if line.startswith("PPid:")))
    print("worker parent links", parents, "NM", cluster.nm.pid, flush=True)
    assert cluster.nm.pid in parents.values(), parents
    assert any(parents.get(parents.get(pid)) in members for pid in members), parents
    drain(owner.sock, b"finished\n")
    wait_for(lambda: (group / "pids.current").read_text().strip() == "0", timeout=4)
    assert snapshot(group, "after permitted") == idle

    # Keep the production NM outside the leaf. Its single clone3 attempt must
    # fail at placement, before bubblewrap starts or any document can run.
    log = cluster.data / "nameserver-0.log"
    with capacity(group) as (pid, tids):
        full = snapshot(group, "full")
        assert full == ({pid}, tids, *idle[2:]), (full, pid, tids)
        offset = log.stat().st_size
        reply = owner.command("EXEC", "probe")
        errors = re.findall(rb"EXEC task containment failed \(errno (\d+)\)",
                            log.read_bytes()[offset:])
        after = snapshot(group, "after one launch")
        delta = after[2] - full[2]
        local_delta = None if full[3] is None else after[3] - full[3]
        print("expected errno", errno.EAGAIN, "observed", list(map(int, errors)),
              "reply", reply[:2], "max_delta", delta, "local_delta", local_delta, flush=True)
        case.error(reply, "EXEC_UNAVAILABLE")
        assert list(map(int, errors)) == [errno.EAGAIN], errors
        assert after[:2] == full[:2] and delta == 1, (full, after)
        if local_delta is not None:
            assert local_delta == 1, local_delta

    wait_for(lambda: (group / "pids.current").read_text().strip() == "0", timeout=4)
    case.ok(owner.command("EXEC", "probe"))
    drain(owner.sock, b"permitted\n")
    wait_for(lambda: (group / "pids.current").read_text().strip() == "0", timeout=4)
    restored = snapshot(group, "restored")
    assert restored[:2] == idle[:2] and restored[2:] == after[2:], restored


def run(group, enforce):
    original = limits(0)
    os.environ["DOCSPP_EXEC_CGROUP"] = str(group)
    cluster = SystemTests
    try:
        cluster.setUpClass()
        case = cluster("test_13_exec_runs_on_name_server")
        before = [limits(p.pid) for p in (cluster.nm, cluster.ss)]
        try:
            if enforce:
                check_budget(group, case, cluster)
            else:
                case.create("child", "echo started\n")
                reply = cluster.owner.command("EXEC", "child")
                case.error(reply, "EXEC_UNAVAILABLE")
                assert "DOCSPP_EXEC_CGROUP" in reply[2]
                print("invalid cgroup rejected before readiness")
        finally:
            actual = [limits(p.pid) for p in (cluster.nm, cluster.ss)]
            print("NPROC test parent, NM, storage", original, before, "after", limits(0), actual)
            assert before == actual and limits(0) == original
    finally:
        cluster.doClassCleanups()
        if enforce:
            wait_for(lambda: (group / "pids.current").read_text().strip() == "0", timeout=7)
            assert snapshot(group, "cleanup")[:2] == (set(), set())


if __name__ == "__main__":
    if len(sys.argv) == 3 and sys.argv[1] == "--hold":
        hold_tasks(Path(sys.argv[2]))
    elif len(sys.argv) == 2:
        run(Path(sys.argv[1]).resolve(), enforce=True)
    else:
        with tempfile.TemporaryDirectory() as tmp:
            fake = Path(tmp)
            (fake / "pids.max").write_text("256\n")
            run(fake, enforce=False)
