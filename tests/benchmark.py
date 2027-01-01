"""Time a small mixed workload on a fresh local cluster with real processes.

Each client rotates through its own files. A round is one committed WRITE and
three READs that are compared with the expected text. The result depends mostly
on how fast the disk completes fsync, so compare builds on the same machine.
"""
import argparse
from concurrent.futures import ThreadPoolExecutor
import statistics
import threading
import time
import unittest
from integration import wait_for
from reliability import Cluster


class Host(unittest.TestCase):
    def ok(self, reply):
        self.assertEqual(reply[0], "OK", reply)


def measure(host, options):
    cluster = Cluster(host, stores=options.stores)
    with ThreadPoolExecutor(8) as pool:
        local = threading.local()

        def create(i):
            if not hasattr(local, "client"):
                local.client = cluster.client()
            host.ok(local.client.command("CREATE", f"file{i}"))

        list(pool.map(create, range(options.files)))
    owner = cluster.client()
    text = ("word " * 205)[:1023] + "."
    active = range(options.clients * options.per_client)
    for i in active:
        host.ok(owner.write(f"file{i}", 0, (0, text)))
    replicas = options.stores - 1
    wait_for(lambda: all(owner.command("INFO", f"file{i}")[1].count("(current)") == replicas
                         for i in active), 120)
    writes, reads, start = [], [], threading.Barrier(options.clients + 1)

    def work(number):
        client = cluster.client()
        expected = {}
        start.wait()
        for turn in range(options.rounds):
            name = f"file{number * options.per_client + turn % options.per_client}"
            began = time.perf_counter()
            host.ok(client.write(name, 0, (0, f"edit{turn}")))
            writes.append(time.perf_counter() - began)
            expected[name] = f"edit{turn} " + expected.get(name, text)
            for _ in range(3):
                began = time.perf_counter()
                assert client.read(name) == expected[name]
                reads.append(time.perf_counter() - began)

    with ThreadPoolExecutor(options.clients) as pool:
        running = [pool.submit(work, i) for i in range(options.clients)]
        start.wait()
        began = time.perf_counter()
        for job in running:
            job.result()
        elapsed = time.perf_counter() - began
    return (len(writes) + len(reads)) / elapsed, writes, reads


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    for name, default in (("files", 960), ("stores", 3), ("clients", 4), ("per-client", 3), ("rounds", 12), ("trials", 2)):
        parser.add_argument(f"--{name}", type=int, default=default)
    options = parser.parse_args()
    for trial in range(options.trials):
        host = Host()
        try:
            rate, writes, reads = measure(host, options)
        finally:
            host.doCleanups()
        median = [statistics.median(values) * 1000 for values in (writes, reads)]
        print(f"trial {trial + 1}: {rate:.1f} operations/s, median WRITE {median[0]:.1f} ms, "
              f"median READ {median[1]:.1f} ms ({len(writes)} writes, {len(reads)} exact reads)", flush=True)
