/* A permit spans one physical ETIRW write. NM stores it before granting it
 * and refuses ACL changes on that file until the write can no longer run. */
typedef struct {
    char *name, *server, *host, *port;
    time_t retry_at;
} CommitPermit;
static Map permits;

static int permit_id(const char *s) {
    return strlen(s) == 32 && strspn(s, "0123456789abcdef") == 32;
}

static CommitPermit *new_permit(const char *name, const char *server, const char *host,
                                const char *port) {
    CommitPermit *permit = xmalloc(sizeof(*permit));
    permit->name = dupstr(name);
    permit->server = dupstr(server);
    permit->host = dupstr(host);
    permit->port = dupstr(port);
    permit->retry_at = time(NULL) + 2;
    return permit;
}

static void free_permit(CommitPermit *permit) {
    free(permit->name);
    free(permit->server);
    free(permit->host);
    free(permit->port);
    free(permit);
}

static int file_has_permit(const char *name) {
    for (size_t b = 0; b < permits.capacity; ++b)
        for (Entry *e = permits.bucket[b]; e; e = e->next)
            if (!strcmp(((CommitPermit *)e->value)->name, name))
                return 1;
    return 0;
}

/* A deleted file has nothing left to protect, and a saved permit without its
 * file would be refused at startup. */
static void forget_permits(const char *name) {
    for (size_t b = 0; b < permits.capacity; ++b)
        for (Entry *e = permits.bucket[b], *next; e; e = next) {
            next = e->next;
            if (!strcmp(((CommitPermit *)e->value)->name, name))
                free_permit(map_remove(&permits, e->key));
        }
}

static void permits_save(Msg *m) {
    for (size_t b = 0; b < permits.capacity; ++b)
        for (Entry *e = permits.bucket[b]; e; e = e->next) {
            CommitPermit *permit = e->value;
            msg_add(m, "COMMIT_PERMIT");
            msg_add(m, e->key);
            msg_add(m, permit->name);
            msg_add(m, permit->server);
            msg_add(m, permit->host);
            msg_add(m, permit->port);
        }
}

static int permit_restore(const Msg *m, size_t *offset) {
    size_t i = *offset;
    if (m->n - i < 6 || strcmp(m->v[i], "COMMIT_PERMIT"))
        return 0;
    char **fields = m->v + i;
    Meta *file = map_get(&files, fields[2]);
    if (!permit_id(fields[1]) || !file || strcmp(file->server, fields[3]) ||
        !*fields[4] || !*fields[5] || map_get(&permits, fields[1]))
        return 0;
    map_put(&permits, fields[1], new_permit(fields[2], fields[3], fields[4], fields[5]));
    *offset += 6;
    return 1;
}

static int remove_permit(const char *id) {
    CommitPermit *permit = map_remove(&permits, id);
    if (!permit)
        return 1;
    if (!save_catalog()) {
        map_put(&permits, id, permit);
        return 0;
    }
    free_permit(permit);
    return 1;
}

/* This worker only clears on a positive answer from the original endpoint.
 * An offline or unresponsive storage server cannot prove the write stopped. */
static void *reconcile_permits(void *unused) {
    (void)unused;
    for (;;) {
        char *host = NULL, *port = NULL, *id = NULL;
        Msg query = {0}, reply = {0};
        pthread_mutex_lock(&mu);
        time_t now = time(NULL);
        for (size_t b = 0; b < permits.capacity && !id; ++b)
            for (Entry *e = permits.bucket[b]; e; e = e->next) {
                CommitPermit *permit = e->value;
                if (permit->retry_at > now)
                    continue;
                permit->retry_at = now + 15;
                host = dupstr(permit->host);
                port = dupstr(permit->port);
                id = dupstr(e->key);
                query = message(5, "CONTROL", secret, "COMMIT_STATUS", permit->server, id);
                break;
            }
        pthread_mutex_unlock(&mu);
        if (id) {
            if (rpc(host, port, &query, &reply) && is_ok(&reply) && reply.n == 2 &&
                !strcmp(reply.v[1], "FINISHED")) {
                pthread_mutex_lock(&mu);
                remove_permit(id);
                pthread_mutex_unlock(&mu);
            }
            free(host);
            free(port);
            free(id);
            msg_free(&query);
            msg_free(&reply);
        } else
            pause_ms(250);
    }
    return NULL;
}

static Msg authorize_primary(Server *server, const Msg *q, int commit) {
    if (q->n != 8 || !valid_user(q->v[4]) ||
        (commit ? !permit_id(q->v[5]) : (strcmp(q->v[5], "R") && strcmp(q->v[5], "W"))))
        return failure(E_PROTOCOL, "Invalid storage authorization request");
    wait_for_inventory(server);
    Meta *file = map_get(&files, q->v[3]);
    if (!file || strcmp(file->server, q->v[2]))
        return failure(E_ACCESS, "File is no longer assigned to this storage server");
    if (!server || strcmp(server->host, q->v[6]) || strcmp(server->control, q->v[7]) ||
        map_get(&stale_primaries, file->name))
        return failure(E_OFFLINE, "Primary registration or recovery is incomplete");
    if (!permission(file, q->v[4], commit || !strcmp(q->v[5], "W")))
        return failure(E_ACCESS, "Current permission does not allow the operation");
    if (commit) {
        if (map_get(&permits, q->v[5]))
            return failure(E_PROTOCOL, "Commit identifier already in use");
        CommitPermit *permit = new_permit(file->name, server->id, server->host, server->control);
        map_put(&permits, q->v[5], permit);
        if (!save_catalog()) {
            free_permit(map_remove(&permits, q->v[5]));
            return failure(E_IO, "Could not persist commit permit");
        }
    }
    return message(1, "OK");
}

static Msg finish_commit(const Msg *q) {
    if (q->n != 4 || !permit_id(q->v[3]))
        return failure(E_PROTOCOL, "Invalid commit completion");
    CommitPermit *permit = map_get(&permits, q->v[3]);
    if (permit && strcmp(permit->server, q->v[2]))
        return failure(E_ACCESS, "Commit permit belongs to another server");
    if (!remove_permit(q->v[3]))
        return failure(E_IO, "Could not persist commit completion");
    return message(1, "OK");
}

static Msg change_acl(Meta *file, const Msg *q, const char *user) {
    int grant = !strcmp(q->v[0], "ADDACCESS");
    if (q->n != (grant ? 4u : 3u))
        return failure(E_PROTOCOL, "Invalid access command arguments");
    if (strcmp(file->owner, user))
        return failure(E_ACCESS, "Only the owner may change permissions");
    const char *target = q->v[2], *right = grant ? q->v[3] : "";
    if (!valid_user(target) || !map_get(&users, target))
        return failure("UNKNOWN_USER", "The target user must register by connecting once");
    if (!strcmp(target, file->owner))
        return failure(E_ACCESS, "Owner permissions cannot be changed");
    if (grant && strcmp(right, "R") && strcmp(right, "W"))
        return failure(E_PROTOCOL, "Access must be R or W");
    if (file_has_permit(file->name))
        return failure(E_LOCKED, "A commit is finishing on this file; retry the access change");
    char *previous = file->acl;
    file->acl = acl_set(previous, target, right);
    if (!save_catalog()) {
        free(file->acl);
        file->acl = previous;
        return failure(E_IO, "Could not persist permissions at the name server");
    }
    free(previous);
    return message(2, "OK", "Access updated");
}
