# Isolated document execution

On native Ubuntu the worker needs static BusyBox at `/bin/busybox`, bubblewrap, unprivileged namespaces and the task delegation described below. The native verification used bubblewrap 0.11.1 and busybox-static 1.37. The interpreter is BusyBox sh. Avoid Bash-only features such as arrays and process substitution. Use bubblewrap 0.8 or later in unprivileged user-namespace mode. Its setuid mode cannot apply the required nested-namespace restriction. Run the name server under your normal user account. Execution needs unprivileged user namespaces, including permission to create the private mount, network and PID namespaces. If those prerequisites are unavailable, the client receives `EXEC_UNAVAILABLE`. Native Windows uses this response for every otherwise authorized EXEC.

Enter a multiline document at the client prompt as follows. In edit mode, the word index followed by `<<TAG` starts a block. Each input line, including blank lines, contributes one line feed to the document. A line exactly matching the tag ends the block. Choose a tag that differs from every line in the script.

```text
CREATE run.txt
WRITE run.txt 0
0 <<LINES
echo hello > note
ls
cat note
echo diagnostics >&2
exit 7
LINES
ETIRW
READ run.txt
EXEC run.txt
```

An available worker prints `note` and `hello` to stdout, `diagnostics` to stderr, and returns exit status 7. The CLI displays the status on stderr. Each invocation starts in its own empty, writable 8 MiB tmpfs at `/work`. The root filesystem is read-only. The only host file mounted into the worker is the static BusyBox executable. A syscall filter denies socket creation, socket pairs and io_uring. The worker drops capabilities and uses UID/GID 65534 in its user namespace. The name server accepts an execution stream only after the isolated shell starts successfully.

The name server allows four simultaneous isolated shell invocations. Further EXEC requests receive `SERVER_BUSY` and can be retried when a worker finishes. Normal document operations remain available during execution. Each worker inherits limits on address space (128 MiB per process), CPU (four seconds per process), file size (8 MiB) and open descriptors (128). These limits do not provide a cgroup-wide memory quota across processes.

The server caps the combined output at 65,536 bytes and allows five seconds of wall time. It forwards chunks with separate stdout and stderr tags. A final STOP carries the process exit status and completion reason. Expiry returns 124 with `TIME_LIMIT`. Excess output returns 125 with `OUTPUT_LIMIT`. On a configured Linux system, `DOCSPP_REQUIRE_EXEC=1 make test` requires the successful shell path and exercises isolated temporary files, the identity check, the output boundary across stdout and stderr, the timeout, and worker admission and release. If static BusyBox supplies its nc applet, the suite also verifies that the kernel refuses an ordinary socket request.

The worker design uses bubblewrap's documented namespace, mount and seccomp options. [Version 0.8 option reference](https://github.com/containers/bubblewrap/blob/v0.8.0/bwrap.xml) [Bubblewrap manual](https://github.com/containers/bubblewrap/blob/main/bwrap.xml)

## Linux task budget

For strict verification from a fresh build, set `DOCSPP_EXEC_CGROUP` to the preconfigured worker leaf described below, then run `DOCSPP_REQUIRE_EXEC=1 make test` in that environment. The Name Server inherits this setting. Look for the isolated socket check, 50 tests and OK. The normal suite can instead report verified EXEC_UNAVAILABLE. A machine without the required delegation can still run the editing demo.

Set `DOCSPP_EXEC_CGROUP` on the Name Server to the absolute path of a dedicated cgroup v2 leaf under an existing user delegation. Keep the server in a separate sibling leaf. The common delegated parent must allow placement and have the pids controller enabled for its children. The worker leaf must have a fixed numeric `pids.max` from 1 through 256. Use 256 for normal operation and share the same leaf across all concurrent workers. Keep it in place for the lifetime of the server.

The server checks the filesystem and reads the ceiling before each launch. Linux clone3 with CLONE_INTO_CGROUP creates the bubblewrap monitor directly in that group. Namespace setup, the shell and its descendants consume the same task budget. The shell has no cgroup filesystem or group descriptor. The inherited real-UID process limit still applies. A missing or unsuitable leaf, insufficient placement rights or a blocked clone3 fails closed with EXEC_UNAVAILABLE. The server reports the containment error number on stderr.

No delegation is needed to run `python3 -B tests/exec_budget.py` for the invalid-directory check. For the live task check, pass the absolute path of a separate empty, delegated test leaf capped at eight as the sole argument. Keep it separate from the normal worker group. The permitted invocation must clean up. At capacity the test expects EAGAIN, one increment of the kernel max counter and no tasks left after cleanup. Only the live check requires a working isolated shell. It verifies pids.events and cleanup. The launcher regression builds with `gcc -std=c17 -pthread src/common.c tests/exec_launcher_test.c -o bin/exec_launcher_test` and runs as `bin/exec_launcher_test`.

### Example with an existing systemd user delegation

Run from a clean build as a regular user. This example creates a temporary scope on a Linux host that already permits delegation. The shell moves itself to a sibling group before enabling the task controller in the new scope. The worker limit is shared across the test server's concurrent invocations. If placement or delegation is denied, leave strict verification unavailable and use the normal editing demo.

```bash
systemd-run --user --scope --property=Delegate=pids -- bash -eu -c '
  read -r line < /proc/self/cgroup
  scope=/sys/fs/cgroup${line#0::}
  [[ "$scope" == */run-*.scope && -O "$scope" ]]
  mapfile -t members < "$scope/cgroup.procs"
  [[ ${#members[@]} == 1 && ${members[0]} == "$$" ]]
  mkdir "$scope/host"
  echo "$$" > "$scope/host/cgroup.procs"
  echo +pids > "$scope/cgroup.subtree_control"
  mkdir "$scope/workers"
  echo 256 > "$scope/workers/pids.max"
  read -r limit < "$scope/workers/pids.max"
  [[ "$limit" == 256 ]]
  export DOCSPP_EXEC_CGROUP="$scope/workers"
  DOCSPP_REQUIRE_EXEC=1 make test
  read -r left < "$scope/workers/pids.current"
  [[ "$left" == 0 ]]
  rmdir "$scope/workers"
'
```

Systemd reclaims the temporary scope when it empties. This command requires a functioning user manager, cgroup v2 and user-level pids delegation. It does not install packages or adjust global policy. The same worker environment can run `make demo` in place of the test command to exercise the final script example.
