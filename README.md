# Docs++

Docs++ is a C17 distributed text editor that lets multiple terminal clients edit different sentences of the same document at once.

Alice inserts a new sentence while Bob is editing the next one. Bob's sentence shifts position before he commits. Docs++ tracks the original sentence and adjusts its byte range so both edits survive.

![Two real Docs++ clients lock different sentences, commit both edits, read the merged document and undo Bob’s edit](docs/assets/docspp-demo.gif)

The recording uses the real `make demo` transcript, with lock prompts shortened and pauses added for readability. Starting from `One. Two.`, the clients read **Zero. One. Blue Two.** Alice undoes Bob’s commit and Bob reads **Zero. One. Two.**

## Run the demo on Ubuntu

From a clean clone, use GCC with C17 and pthreads, GNU Make, Python 3 with its standard library, loopback TCP and a temporary filesystem supporting hard links. Tested on native Ubuntu 26.04 with GCC 15.2, Make 4.4 and Python 3.14.

```sh
make -j4 all
make demo
make test
```

The demo starts one Name Server, two storage servers and two compiled clients. It checks the merged text and undo, then tries a separate multiline EXEC example. The editing demo works even if that last command reports `EXEC_UNAVAILABLE`. The ordinary suite runs 50 tests and permits a checked refusal. Demo and test processes clean up their temporary data. Run `make clean` to remove the Makefile build products.

## Try both clients

Use three terminals in the repository root with ports 7000–7004 free. The launcher keeps state in `data/`. Start with an empty data directory so the example name is available.

| Terminal | Command |
| --- | --- |
| Servers | `python3 run_cluster.py` |
| Alice | `./bin/client 127.0.0.1 7000 alice` |
| Bob | `./bin/client 127.0.0.1 7000 bob` |

Once both clients are connected, follow the rows in order. Enter each command on its own line.

| Alice | Bob |
| --- | --- |
| `CREATE notes` | |
| `WRITE notes 0` → `0 One. Two.` → `ETIRW` | |
| `ADDACCESS -W notes bob` | |
| `WRITE notes 0` | |
| | `WRITE notes 1` |
| `0 Zero.` → `ETIRW` | |
| | `0 Blue` → `ETIRW` |
| `READ notes` → `UNDO notes` | |
| | `READ notes` |

Use `QUIT` in each client, then Ctrl+C in the launcher. Keep local documents, logs and credentials private.

## How a write works

```mermaid
flowchart LR
    C["CLI clients"] -->|"Login and authorization"| N["Name Server"]
    N -->|"Route and one-use grant"| C
    C <-->|"Direct READ, WRITE, STREAM"| P["Primary storage"]
    P -->|"Commit permit and metadata"| N
    N -->|"Ordered async replay"| R["Replicas"]
    C <-->|"Authorized failover reads"| R
```

- **Concurrency.** The primary locks one sentence per draft. Readers see committed bytes. A conflicting writer gets `LOCKED`. A successful `ETIRW` publishes the edit atomically and saves one file-wide undo point for any writer.
- **Permissions.** The Name Server persists grants and revocations even when storage is offline. Storage needs a commit permit under the current policy. A prior revocation prevents publication. An outstanding permit fences conflicting ACL changes.
- **Recovery.** Stores reload snapshots and register their inventory after restart. A current replica can serve reads or repair a stale primary. Writes require the primary. The demo uses processes on one machine and cannot protect against loss of that machine.
- **Replication.** A write waits for local persistence and metadata confirmation. Replicas catch up independently in revision order. Hard links retain a 64-revision window per document, including the live state. An offline replica can fill it and cause `IO_ERROR`. Losing the primary volume before delivery can lose acknowledged edits.

The coordinator is a single point of failure. Clients self-identify by username and TCP is unencrypted. Use a trusted loopback environment.

## Strict EXEC on Linux

The Name Server runs authorized text under isolated BusyBox `sh`, with limited shell compatibility compared with Bash. It requires bubblewrap, static BusyBox, unprivileged namespaces, permitted clone3 placement and an existing delegated cgroup v2 task controller. Concurrent workers share a 256-task ceiling. Missing containment fails closed.

Follow the [worker setup](docs/EXEC.md#linux-task-budget) before running `DOCSPP_REQUIRE_EXEC=1 make test`. Native strict and strict UBSan runs each passed 50/50 on matching inputs. The ordinary CI jobs allow fallback and do not establish strict isolation.

## Historical measurements

Each comparison used 960 files, three stores and four clients. Two trials per build each ran 48 writes and 144 exact reads. The numbers are mean operations per second on one Ubuntu laptop.

| Independent change | Before | After | Change |
| --- | ---: | ---: | ---: |
| Skip redundant replica discovery | 29.81 | 51.03 | +71.2% |
| Retain and replay each revision | 58.69 | 57.32 | −2.3% |

These experiments used different baselines. Short runs with twelve active files leave sustained capacity open. Full metadata rewrites, eager document loading and coordinator lock contention remain limitations.

[Client and platform guide](docs/GUIDE.md) · [Protocol](docs/PROTOCOL.md) · [Testing and measurements](docs/TESTING.md) · [Requirements](docs/REQUIREMENTS.md)

## Project origins

The [Docs++ course brief](https://karthikv1392.github.io/cs3301_osn/course_project/) supplied the requirements. This implementation builds on the earlier local Docs++ codebase. OpenAI Codex assisted with implementation, testing, release preparation and documentation. The [MinGW-w64](docs/licenses/MinGW-w64-runtime.txt) and [winpthreads](docs/licenses/winpthreads-COPYING.txt) notices cover third-party runtime components.
