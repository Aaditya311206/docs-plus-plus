"""Random namespace operations while servers are killed and replies are lost.

Clients compete for a few names. Afterwards the name server must still start,
no internal key may be visible, and every listed file must be readable or be
the remains of an interrupted DELETE that its owner can finish.
"""
import argparse
import collections
import contextlib
import random
import threading
import time
from integration import wait_for
from reliability import Cluster, ReliabilityTests

NAMES = ["a", "b", "c", "f/a", "f/b", "g/a", "g/h"]
FOLDERS = ["b", "g/h", "h"]  # Folders are permanent, so most names stay out of reach.
COMMANDS = {
    "CREATE": (14, lambda rng: []),
    "DELETE": (10, lambda rng: []),
    "MOVE": (10, lambda rng: [rng.choice(["/", "f", "g"])]),
    "UNDO": (5, lambda rng: []),
    "INFO": (6, lambda rng: []),
    "ADDACCESS": (4, lambda rng: ["bob", "W"]),
    "REMACCESS": (2, lambda rng: ["bob"]),
    "CHECKPOINT": (4, lambda rng: [f"tag{rng.randrange(4)}"]),
    "CREATEFOLDER": (2, lambda rng: []),
    "WRITE": (14, None),
    "READ": (10, None),
}


def compete(cluster, seed, stop, outcomes, problems):
    rng = random.Random(seed)
    user, client = rng.choice(["alice", "bob"]), None
    while not stop.is_set():
        command, = rng.choices(list(COMMANDS), [weight for weight, _ in COMMANDS.values()])
        name = rng.choice(FOLDERS if command == "CREATEFOLDER" else NAMES)
        try:
            client = client or cluster.client(user)
            if command == "WRITE":
                reply = client.write(name, 0, (0, "word."))
            elif command == "READ":
                reply = client.read(name)
            else:
                reply = client.command(command, name, *COMMANDS[command][1](rng))
            outcomes["OK" if isinstance(reply, str) else reply[reply[0] == "ERR"]] += 1
        except AssertionError:
            outcomes["INSERT refused"] += 1
        except (OSError, EOFError) as error:
            client = None  # The name server or the routed storage was killed.
            outcomes["disconnected"] += 1
            if isinstance(error, TimeoutError):
                problems.append(f"{command} {name} received no answer")


def run(case, seed, seconds):
    rng = random.Random(seed)
    outcomes, problems, stop = collections.Counter(), [], threading.Event()
    cluster = Cluster(case, stores=3, relay_ss1=True)
    setup = cluster.client()
    for folder in ("f", "g"):
        case.ok(setup.command("CREATEFOLDER", folder))
    workers = [threading.Thread(target=compete, args=(cluster, seed * 100 + i, stop, outcomes, problems), daemon=True)
               for i in range(10)]
    for worker in workers:
        worker.start()
    cluster.relay.loss = 0.2
    deadline, kills = time.monotonic() + seconds, 0
    while time.monotonic() < deadline:
        time.sleep(rng.uniform(0.1, 0.5))
        name = rng.choice(["nm", "ss1", "ss2", "ss3"])
        cluster.stop(name)
        time.sleep(rng.uniform(0, 0.4))
        cluster.start(name)
        kills += 1
    stop.set()
    cluster.relay.loss = 0
    for worker in workers:
        worker.join(40)
        if worker.is_alive():
            problems.append("A client is still waiting for an answer")

    # A catalog that contradicts itself is refused here.
    for name in ("nm", "ss1", "ss2", "ss3"):
        cluster.restart(name)
    clients = {user: cluster.client(user) for user in ("alice", "bob")}
    interrupted = 0
    for row in clients["alice"].command("VIEW", "-al")[2:]:
        name, owner = row.split("\t")[0], clients[row.split("\t")[4]]
        if name.startswith("doc-"):
            problems.append(f"Internal key {name} is visible")
        with contextlib.suppress(AssertionError):
            wait_for(lambda: isinstance(owner.read(name), str), 15)
            case.ok(owner.write(name, 0, (0, "last.")))
            continue
        interrupted += 1
        replies = owner.command("DELETE", name), owner.command("CREATE", name)
        if any(reply[0] != "OK" for reply in replies):
            problems.append(f"{name} can be neither read nor deleted: {replies}")
    print(f"seed {seed}: {outcomes.total()} requests, {kills} servers killed, "
          f"{interrupted} interrupted deletes finished, {len(problems)} problems")
    print("  " + ", ".join(f"{name} {count}" for name, count in outcomes.most_common()))
    return problems


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("--seed", type=int, default=1)
    parser.add_argument("--seconds", type=float, default=30)
    options = parser.parse_args()
    host = ReliabilityTests("test_lost_delete_reply_can_be_retried")
    try:
        failures = run(host, options.seed, options.seconds)
    finally:
        host.doCleanups()
    raise SystemExit("\n".join(failures) or None)
