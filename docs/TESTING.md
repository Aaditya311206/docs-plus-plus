# Verification on Ubuntu

Start from a fresh directory containing the Makefile, source, tests and demo. Use `make -j4 all`, then `make demo` and `make test`. The integration harness starts real servers and clients on loopback with temporary storage. Its 64 tests include the compiled C common-code checks and the 14 fault-injection tests in `tests/reliability.py`. Each of those starts its own cluster. A relay on 127.0.0.2 holds a request or loses a reply at an exact point, so no test waits for a network timeout. The [demo guide](../README.md#run-the-demo-on-ubuntu) describes the editing results.

On Ubuntu 24.04 the fresh ordinary run passed 64/64 with the verified fallback. The regular suite accepts a checked EXEC_UNAVAILABLE response. With the [worker prerequisites](EXEC.md#linux-task-budget) and a dedicated delegated leaf, `DOCSPP_REQUIRE_EXEC=1 make test` fails if isolation is unavailable. The native strict and strict UBSan builds each passed 64 tests with socket creation denied. The separate eight-task check observed EAGAIN and a single kernel denial at capacity, followed by an empty group. The normal shared worker ceiling was 256.

For UBSan use a second fresh directory so Make cannot reuse optimized binaries.

```sh
make -j4 all CFLAGS='-std=c17 -Wall -Wextra -Wpedantic -Werror -O1 -g -pthread -fsanitize=undefined -fno-sanitize-recover=all'
DOCSPP_REQUIRE_EXEC=1 make test
```

The complete suite also passes under AddressSanitizer and under ThreadSanitizer, without a report. Leak detection covers the client and the unit binary, which exit normally. The tests stop the servers with signals, so their leaks are not checked. Use a fresh directory for each. ThreadSanitizer needs `setarch -R` on kernels with a large address randomization range.

```sh
make -j4 all CFLAGS='-std=c17 -Wall -Wextra -Wpedantic -Werror -O1 -g -pthread -fsanitize=address,undefined -fno-sanitize-recover=all'
make test
make -j4 all CFLAGS='-std=c17 -Wall -Wextra -Wpedantic -Werror -O1 -g -pthread -fsanitize=thread'
TSAN_OPTIONS=halt_on_error=1 setarch -R make test
```

## Continuous integration

The [GitHub workflow](../.github/workflows/ci.yml) runs independent ordinary, UBSan, AddressSanitizer and ThreadSanitizer builds on fresh Ubuntu runners for pushes and pull requests. All of them run `make test`, whose first test executes the compiled C unit binary. The ordinary job also runs the real CLI demo and both replica checks below. No task controller is delegated to these jobs. A green run with EXEC_UNAVAILABLE covers refusal only. Use the separate [strict procedure](EXEC.md#linux-task-budget) on a suitable host.

The suite includes 12 simultaneous sentence drafts in `test_08d_many_editors_and_reader_on_one_document`. The demo shows two real editors and checks both the merged text and another writer’s undo. A separate historical loopback check recovered 2,097,156 bytes exactly after a storage restart. The larger fixture is outside the standard target.

## Standalone checks

Run from the project root after building. The selection test uses a temporary catalog and checks that repeated stable scheduling performs zero redundant filename comparisons at 64 and 128 files. The history test compiles its own instrumented copy. Each of two destinations must apply all 16 acknowledged revisions from 3 through 18 in order. Count actual installs separately from transfer attempts. It gates both replicas, compares all 16 edits by revision and bytes, interrupts a reply and tests replay through revision 87. One replica stays blocked until the 64-revision window is full and must then resume from the newest snapshot. No test gates are present in the normal binaries.

The chaos check runs for 30 seconds by default. Ten clients create, delete, move, edit and share a few names while servers are killed and a fifth of one store's control replies are lost. It fails if a request gets no answer, if the restarted Name Server refuses its catalog, if an internal key is visible, or if a listed file can be neither read nor deleted. Thread timing differs between runs, so a seed repeats the workload and not the exact order.

```sh
gcc -std=c17 -Wall -Wextra -Wpedantic -Werror -O2 -pthread src/common.c src/isolated_exec.c tests/replica_selection_test.c -o bin/replica_selection_test
python3 -B -c 'import tempfile,subprocess; t=tempfile.TemporaryDirectory(); subprocess.run(["bin/replica_selection_test",t.name+"/catalog.db"],check=True,timeout=10); t.cleanup()'
python3 -B tests/replica_history.py
python3 -B tests/chaos.py --seed 1
```

The [worker guide](EXEC.md) covers the standalone launcher and budget checks. Keep test data outside the checkout. Custom storage directories contain sensitive snapshots, including .doc.cursors and .doc.pending.* files, which may appear as untracked files outside the default ignored data directory.

## Benchmark

`python3 -B tests/benchmark.py` measures throughput and median latency on a fresh cluster. It uses 960 files, three stores, and four clients that rotate through three files each for twelve rounds of one write and three exact reads. It produced the first two rows of the README table. Results vary with background load and fsync speed. Compare builds on the same disk, alternate between them, and use several trials of each.

The earlier rows used separate local drivers. Their design was to create 960 files with eight setup clients and put 1,024 bytes in each of twelve active files. Restart the coordinator, issue 24 distinct INFO queries and 24 repeats of one key, wait for all stores to register and read each active file once. Start four clients together, each rotating through three distinct files for twelve rounds. Prepend one word and perform three exact reads each round. Run twice on the same cluster with normal asynchronous copying. Count primary requests separately from background transfers.

Across the ordered-replay comparison, all 1,536 timed operations succeeded. Three-store p95 write latency moved from 144–145 to 148–149 ms. Single-store p95 moved from 137–141 to 132–140 ms. Two short runs cannot establish steady-state capacity. Storage loads whole primary snapshots on startup. At 240 files, increasing the data from empty to roughly 15 MiB current plus 3 MiB undo raised pre-read resident memory from 2,536 to 22,628 KiB. Catalog saves still rewrite metadata.

## Earlier diagnostic work

These diagnostics cover earlier builds. They do not certify the current tree or establish race freedom.

- **Memory diagnostics.** Valgrind Memcheck on the Linux common-code tests observed 50,084 allocations and 50,084 frees, with zero errors. A second Memcheck run drove CREATE, WRITE, CHECKPOINT, READ, UNDO, DELETE and QUIT through all three compiled applications. All three processes reported zero Memcheck errors. The server reports recorded zero definitely or indirectly lost bytes when the harness terminated them. These measurements cover these workloads.
- **Static analysis.** GCC's Windows `-fanalyzer` run completed with nine diagnostics: two allocation-ownership warnings and seven socket or descriptor warnings. Review followed ownership into `msg_free`, the fatal allocation path, Winsock close functions and detached connection handlers. No unclosed resource was confirmed on those reported paths. The regular builds passed `-Wall -Wextra -Wpedantic -Werror`. The audit includes the targeted race diagnostics below. It did not include a long-duration soak or full-suite ThreadSanitizer run.
- **Race diagnostics.** Two real clients simultaneously committed independent sentences while the name and storage servers ran under Helgrind 3.25.1 on Alpine. The visible result was correct. Helgrind reported 1,347 events in 128 contexts for the name server and 39 events in 30 contexts for storage. The reports include accesses in musl's stdio and thread runtime as well as lock-state complaints. A repeat on musl was also noisy, and a separate synchronized calibration process reported accesses in musl BSS and exited unsuccessfully. Some application contexts were inside sections guarded by the coordinator mutex. These results give no basis for suppressing all warnings. An independent run rebuilt the final sources with GCC 14.2 ThreadSanitizer instrumentation, Debian glibc 2.36 and libtsan2 12.2. Two real clients issued ETIRW concurrently against different sentences. The saved document was correct, both servers stayed live and their logs contained zero TSan reports with halt-on-error enabled. This is a clean targeted TSan result. It does not clear every Helgrind context or establish race freedom across the service.
