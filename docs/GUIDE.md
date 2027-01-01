# Client and server reference

[Ubuntu quick start](../README.md) · [Protocol](PROTOCOL.md) · [Isolated execution](EXEC.md)

## Try it by hand

In a fresh cluster, once both users have connected, Alice can enter the following:

```text
CREATE notes
WRITE notes 0
0 One. Two.
ETIRW
ADDACCESS -W notes bob
WRITE notes 0
```

Bob enters `WRITE notes 1` and leaves his edit open. Alice enters `0 Zero.` and `ETIRW`. Bob then enters `0 Blue` and `ETIRW`. Alice enters `READ notes`, `UNDO notes`, and `READ notes` to reproduce the two results from the automated timeline.

| Operation | CLI commands |
| --- | --- |
| Discover files and users | `VIEW`, `VIEW -a`, `VIEW -l`, `VIEW -al`, `INFO file`, `LIST` |
| Create, read or remove | `CREATE file`, `READ file`, `STREAM file`, `DELETE file` |
| Edit | `WRITE file sentence`, then `index text`, then `ETIRW` or `ABORT` |
| Undo | `UNDO file` restores the state before the most recent committed change |
| Grant or revoke | `ADDACCESS -R file user`, `ADDACCESS -W file user`, `REMACCESS file user` |
| Organize | `CREATEFOLDER team`, `CREATEFOLDER team/drafts`, `MOVE file team/drafts`, `VIEWFOLDER team/drafts`, `VIEWFOLDER /` |
| Save versions | `CHECKPOINT file tag`, `VIEWCHECKPOINT file tag`, `LISTCHECKPOINTS file`, `REVERT file tag` |
| Request access | `REQUESTACCESS file R` or `W`, `REQUESTS [file]`, `APPROVE file user`, `DENY file user` |
| Run a script | `EXEC file` fetches committed text and invokes the isolated worker on the name server |
| Inspect or exit | `STATS`, `HELP`, `QUIT` |

Paths are case-sensitive, relative to the shared root. Quote names containing spaces. Folder parents must exist. Moving a file retains its storage identity, active grants, ACL, outstanding requests and checkpoints. Folder listings show subfolders and accessible files. Checkpoint tags are immutable. Readers can inspect them and writers can create and revert them. A revert can be undone. An owner can grant access to any username that has connected at least once. Registered usernames persist after disconnect, while online session counts are tracked separately.

For scripts, pass the username and `--batch` as the final two arguments. In batch mode, `READ` writes the exact document bytes to stdout, including any original line endings. Errors go to stderr. A failed command, an unsuccessful shell exit, or an edit left open at end of input makes the client exit with a nonzero status. If a WRITE is refused, batch mode skips the lines that belong to its edit, up to ETIRW or ABORT, so document text never runs as commands.

## Sentence transactions

Sentence and word positions start at zero. Every period, question mark and exclamation mark ends a sentence, including either period in `e.g.`. Empty files accept sentence 0. A terminated final sentence has an additional append slot. An unterminated final sentence remains editable. Only ASCII space (0x20) separates document words. Tabs and line breaks stay inside a word unless a space separates them. INFO, VIEW, WRITE and STREAM use this rule. Word index k inserts after k words. Zero prepends and both N and N+1 append to N words. On an empty sentence both 0 and 1 work. Negative and larger indices return `INVALID_INDEX`.

A writer holds a stable sentence ID with a byte range that is adjusted if an earlier commit changes its offset. A competing writer receives `LOCKED`. Reads snapshot the committed bytes. When a draft splits, subsequent inserts target its first fragment. Existing whitespace and line breaks survive insertions. A successful ETIRW publishes the transaction atomically and creates one undo point. A no-op commit preserves existing undo. A disconnected or idle writer's draft is discarded. ETIRW needs a durable commit permit from the name server. If the current policy cannot be confirmed, the edit is discarded. An ACL change returns `LOCKED` if a permit for that file is still active.

## Multiline entry and EXEC

Enter this in Alice's client:

```text
CREATE commands
WRITE commands 0
0 <<END
echo hello > note
ls
cat note
echo diagnostic >&2
exit 7
END
ETIRW
EXEC commands
```

With the Linux worker available, stdout contains `note` and `hello`, stderr contains `diagnostic`, and the separate exit status is 7. Each invocation has an empty temporary workspace, no host-directory mounts, no network, a five-second wall-time limit, and a combined 64 KiB output limit. The name server returns `EXEC_UNAVAILABLE` when the isolation prerequisites fail. [Worker setup and boundaries](EXEC.md)

## Persistence and availability

The name server uses a resizing filename hash index and a bounded 64-entry LRU cache. The local catalog serves INFO and VIEW. Storage acknowledges a direct edit once it has saved the revision and the coordinator has confirmed its metadata. If storage saves the edit but loses that confirmation, the client receives `COMMIT_UNCONFIRMED`. Storage re-registers automatically. Check `READ` or `INFO` after reconnecting before repeating the edit. Logs in each data directory include timestamps, request IDs, peers, users and operations. Forwarded control RPCs carry the originating request ID.

Each storage snapshot atomically saves the text, timestamps, revision, undo state and checkpoints. The name server saves ACLs in its catalog.

 The coordinator replays revisions in order for each enrolled destination. A new replica starts at its first pinned snapshot. Storage retains previous snapshots using hard links until every destination advances. The 64-revision window per document includes the current state. Read metadata and checkpoints also consume slots. A replica that is absent for longer leaves the window and resumes from the newest snapshot. The primary stays available. Keep the entire storage directory when backing up. [Replication and recovery](PROTOCOL.md#ordered-asynchronous-replication) `INFO` shows the revision held by each replica. During a primary outage, `READ` and `STREAM` can use a replica at the catalog revision. Edits still need the primary. A replica checks the current catalog policy before serving data. Preserve the name-server catalog during backups and upgrade the name server and storage servers together. [Commit ordering and recovery](PROTOCOL.md#acl-authority-and-commit-ordering)

When a primary returns, the coordinator checks its inventory against the catalog. If a snapshot is missing or older than the catalog revision, a current replica can restore it under its original storage ID. Retired storage keys prevent an old disk image from resurrecting a deleted file after its name has been reused. Storage servers also mirror the folder namespace. Heartbeats run approximately every two seconds and expire after seven seconds.

## Scope and trade-offs

Clients identify themselves by username. Anyone who can connect can claim a known username. ACLs protect documents within that trusted-user model. The server credential authenticates server control messages, and short-lived bearer grants authorize direct storage operations. TCP traffic is unencrypted. Use the default loopback listeners for a personal demonstration.

Each file has a fixed primary. Failover can serve a current read replica, and changes resume when the primary recovers. Replication is asynchronous, so simultaneous loss of a primary and its latest uncopied state can lose data. The name server is a single point of failure. There is no distributed transaction across catalog and storage. A crash before the client receives acknowledgment can leave an uncertain outcome. Repeat an unconfirmed CREATE or DELETE to finish it. Process-restart tests cover saved snapshots. Power-loss behavior also depends on the filesystem and its flush guarantees.

Storage loads primary documents, undo and checkpoints eagerly at startup. Ordinary READ transfers use 64 KiB chunks, and STREAM sends a word every 100 ms. Capacity depends on RAM and disk. The coordinator serializes catalog updates, and each update rewrites the whole catalog. It never holds its mutex during a storage RPC. A slow storage server delays requests for the files it holds, and new files placed on it before its heartbeat expires. General client connections and aggregate input memory have no service-wide quota. Isolated EXEC has separate admission, time and output limits.

## Windows reference (previously tested builds)

All interaction uses the Docs++ terminal client. Open one terminal for the launcher and a separate terminal for each user.

These Windows instructions describe earlier builds. The release verification used Ubuntu. Start in the repository root. Install Python 3.9 or later and MSYS2 with its UCRT64 toolchain. In the MSYS2 UCRT64 shell install GCC and GNU Make using `pacman -S --needed mingw-w64-ucrt-x86_64-gcc make`. The following PowerShell commands assume MSYS2 is installed in `C:\msys64`. Adjust that path for other installations. [MSYS2 installation](https://www.msys2.org/) · [GCC package](https://packages.msys2.org/packages/mingw-w64-ucrt-x86_64-gcc) · [Make package](https://packages.msys2.org/packages/make)

```powershell
$env:Path = 'C:\msys64\ucrt64\bin;C:\msys64\usr\bin;' + $env:Path
make -j4 all
make test
make demo
python run_cluster.py
```

The build creates the executables and copies the winpthreads runtime to `bin/`. The launcher waits for both storage servers to register and uses `data/` for persistence. Open two more PowerShell windows in the repository root and run one client in each.

```powershell
.\bin\client.exe 127.0.0.1 7000 alice
.\bin\client.exe 127.0.0.1 7000 bob
```

Clients report their TCP address and the connected Name Server port at login. The Name Server supplies the Storage Server port in each file route. Ctrl+C stops the launcher and its servers. The demo uses temporary data and shows both edits to the same document, undo and multiline content. On native Windows, EXEC reports `EXEC_UNAVAILABLE`.

## Manual Linux launch

On WSL2 use the Linux build steps above on a filesystem supporting hard links. The Ubuntu checks here ran on native Linux. WSL2 namespace and task delegation support depends on the host.

To start the servers individually, stop the launcher and run the following in **one** shell. This shares a fresh credential among the three server processes. Keep this shell open while using the clients, then run `kill "$ss2" "$ss1" "$nm"` and `wait` here to stop the cluster.

```sh
mkdir -p "$HOME/docspp-data"
export DOCSPP_CLUSTER_SECRET="$(python3 -c 'import secrets; print(secrets.token_hex(32))')"
./bin/nameserver 7000 "$HOME/docspp-data/nm" & nm=$!
./bin/storage 127.0.0.1 7000 ss1 7001 7002 "$HOME/docspp-data/ss1" 127.0.0.1 & ss1=$!
./bin/storage 127.0.0.1 7000 ss2 7003 7004 "$HOME/docspp-data/ss2" 127.0.0.1 & ss2=$!
unset DOCSPP_CLUSTER_SECRET
```

The launcher generates a random credential for its child servers unless `DOCSPP_CLUSTER_SECRET` or `--secret` supplies one. Use the environment variable when starting servers individually to avoid writing credentials into command history. After a restart the servers need to share the same credential with each other. Stored documents do not depend on that credential.

Omit the last client argument to get a username prompt. The storage argument order is NM address, NM port, server ID, control port, client port, data directory, advertised address, optional shared secret, optional bind address. The name server accepts an optional secret and bind address after the data directory. Listeners default to loopback. Keep each storage ID paired with its own data directory.
