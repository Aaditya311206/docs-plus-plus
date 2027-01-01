/* All ledger access is protected by NM's mutex. RPCs in the background worker
 * use copied addresses and run outside that mutex and outside write ACKs. */
typedef struct CopyRecord {
    char *name, *destination, *key;
    uint64_t revision, serial;
    int refresh, deleted;
    time_t retry_at;
    struct CopyRecord *next;
} CopyRecord;
static CopyRecord *copies;
static uint64_t next_copy_serial;
static char *ledger_path;

static CopyRecord *copy_record(const char *name, const char *destination, int create) {
    for (CopyRecord *c = copies; c; c = c->next)
        if (!c->deleted && !strcmp(c->name, name) && !strcmp(c->destination, destination))
            return c;
    if (!create)
        return NULL;
    CopyRecord *c = xmalloc(sizeof(*c));
    c->name = dupstr(name);
    c->destination = dupstr(destination);
    c->key = dupstr("");
    c->serial = ++next_copy_serial;
    c->next = copies;
    copies = c;
    return c;
}

static void save_ledger(void) {
    Msg state = message(1, "REPLICAS1");
    for (CopyRecord *c = copies; c; c = c->next) {
        if (!*c->key)
            continue;
        char *rev = format("%llu", (unsigned long long)c->revision);
        msg_add(&state, c->name);
        msg_add(&state, c->destination);
        msg_add(&state, c->key);
        msg_add(&state, rev);
        msg_add(&state, c->deleted ? "1" : "0");
        free(rev);
    }
    if (!disk_save_catalog(ledger_path, &state))
        log_event("local", "-", "REPLICA_LEDGER", E_IO);
    msg_free(&state);
}

static void load_ledger(void) {
    ledger_path = format("%s/replicas.db", data_dir);
    Msg state = {0};
    FILE *file = fopen(ledger_path, "rb");
    if (!file && errno == ENOENT)
        return;
    if (!file) {
        perror(ledger_path);
        exit(2);
    }
    fclose(file);
    if (!disk_load(ledger_path, &state) || !state.n || strcmp(state.v[0], "REPLICAS1") ||
        (state.n - 1) % 5) {
        fprintf(stderr, "Corrupt replica ledger; refusing startup\n");
        exit(2);
    }
    for (size_t i = 1; i < state.n; i += 5) {
        size_t revision;
        const char *key = state.v[i + 2], *deleted = state.v[i + 4];
        if (!valid_name(state.v[i]) || !valid_user(state.v[i + 1]) || strlen(key) != 32 ||
            strspn(key, "0123456789abcdef") != 32 || !parse_index(state.v[i + 3], &revision) ||
            !revision || (strcmp(deleted, "0") && strcmp(deleted, "1"))) {
            fprintf(stderr, "Invalid replica ledger record; refusing startup\n");
            exit(2);
        }
        CopyRecord *c = copy_record(state.v[i], state.v[i + 1], 1);
        free(c->key);
        c->key = dupstr(key);
        c->revision = revision;
        c->deleted = !strcmp(deleted, "1") || !map_get(&files, c->name);
        c->refresh = 1;
    }
    msg_free(&state);
}

static void forget_copies(const char *name) {
    map_remove(&stale_primaries, name);
    for (CopyRecord *c = copies; c; c = c->next)
        if (!strcmp(c->name, name))
            c->deleted = 1;
    save_ledger();
}

static void returned_server(const char *id) {
    for (CopyRecord *c = copies; c; c = c->next)
        if (!strcmp(c->destination, id)) {
            c->refresh = 1;
            c->retry_at = 0;
        }
}

/* The replication worker may drop records while mu is released for an RPC, so
 * collect every current replica first. */
static Msg route_copy(const char *name, uint64_t revision, const char *user,
                      const char *operation) {
    Msg found = {0};
    for (CopyRecord *c = copies; c; c = c->next) {
        Server *ss = map_get(&servers, c->destination);
        if (c->deleted || !alive(ss) || c->revision != revision || strcmp(c->name, name))
            continue;
        msg_add(&found, c->key);
        msg_add(&found, ss->host);
        msg_add(&found, ss->control);
        msg_add(&found, ss->client);
    }
    pthread_mutex_unlock(&mu);
    char *rev = format("%llu", (unsigned long long)revision);
    Msg reply =
        failure(E_OFFLINE, "Primary is unavailable and no current replica can serve this read");
    int routed = 0;
    for (size_t i = 0; i < found.n && !routed; i += 4) {
        char **copy = found.v + i;
        Msg q = message(8, "CONTROL", secret, "REP_PREPARE", copy[0], name, rev, user, operation),
            r = {0};
        routed = rpc(copy[1], copy[2], &q, &r) && is_ok(&r) && r.n == 2;
        if (routed) {
            msg_free(&reply);
            reply = message(4, "ROUTE", copy[1], copy[3], r.v[1]);
        }
        msg_free(&q);
        msg_free(&r);
    }
    free(rev);
    msg_free(&found);
    pthread_mutex_lock(&mu);
    return reply;
}

static Msg verify_copy(const Msg *q) {
    if (q->n != 8)
        return failure(E_PROTOCOL, "Invalid replica authorization");
    Meta *m = map_get(&files, q->v[3]);
    CopyRecord *c = copy_record(q->v[3], q->v[2], 0);
    if (!m || !c || strcmp(c->key, q->v[5]) || m->revision != c->revision ||
        strtoull(q->v[6], NULL, 10) != c->revision || !permission(m, q->v[4], 0))
        return failure(E_ACCESS, "Replica grant expired");
    if (!strcmp(q->v[7], "OPEN")) {
        m->accessed = (uint64_t)time(NULL);
        free(m->last_user);
        m->last_user = dupstr(q->v[4]);
        save_access_time();
    }
    return message(1, "OK");
}

static char *replica_summary(const Meta *file) {
    char *lines = dupstr("");
    for (CopyRecord *c = copies; c; c = c->next) {
        if (c->deleted || !*c->key || strcmp(c->name, file->name))
            continue;
        char *next = format("%sReplica: %s revision %llu (%s)\n", lines, c->destination,
                            (unsigned long long)c->revision,
                            c->revision == file->revision ? "current" : "behind");
        free(lines);
        lines = next;
    }
    return lines;
}

typedef struct {
    uint64_t serial, revision, acknowledged;
    char destination[65];
    char *name, *key, *from_host, *from_port, *to_host, *to_port;
    int drop, repair;
} WorkItem;

static void remove_copy_record(CopyRecord **link) {
    CopyRecord *c = *link;
    *link = c->next;
    free(c->name);
    free(c->destination);
    free(c->key);
    free(c);
}

static void discover_copy_targets(void) {
    for (size_t b = 0; b < files.capacity; b++)
        for (Entry *entry = files.bucket[b]; entry; entry = entry->next) {
            Meta *m = entry->value;
            for (size_t j = 0; j < servers.capacity; j++)
                for (Entry *s = servers.bucket[j]; s; s = s->next)
                    if (strcmp(s->key, m->server))
                        copy_record(m->name, s->key, 1);
        }
}

static int select_copy(WorkItem *job) {
    time_t now = time(NULL);
    /* Only the single replication worker removes records. At selection time
     * no copy is in flight, so no key will arrive for these deleted entries. */
    for (CopyRecord **p = &copies; *p;) {
        if ((*p)->deleted && !*(*p)->key)
            remove_copy_record(p);
        else
            p = &(*p)->next;
    }
    if (replica_targets_dirty) {
        discover_copy_targets();
        replica_targets_dirty = 0;
    }
    for (CopyRecord *c = copies; c; c = c->next) {
        Server *dest = map_get(&servers, c->destination);
        Meta *file = map_get(&files, c->name);
        if (!alive(dest) || c->retry_at > now)
            continue;
        if (c->deleted) {
            if (!*c->key)
                continue;
            job->drop = 1;
        } else {
            if (!file)
                continue;
            Server *primary = map_get(&servers, file->server);
            if (!alive(primary))
                continue;
            job->repair = map_get(&stale_primaries, file->name) != NULL;
            if (job->repair && (c->revision != file->revision || !*c->key))
                continue;
            if (!job->repair && c->revision == file->revision && !c->refresh)
                continue;
            job->from_host = dupstr(primary->host);
            job->from_port = dupstr(primary->control);
            job->revision = file->revision;
        }
        job->acknowledged = c->revision;
        snprintf(job->destination, sizeof(job->destination), "%s", c->destination);
        job->to_host = dupstr(dest->host);
        job->to_port = dupstr(dest->control);
        job->name = dupstr(c->name);
        job->key = dupstr(c->key);
        job->serial = c->serial;
        c->retry_at = now + 1;
        return 1;
    }
    return 0;
}

static int transfer_copy(WorkItem *job) {
    Msg request = {0}, reply = {0};
    int ok = 0;
    if (job->drop) {
        request = message(4, "CONTROL", secret, "REP_DROP", job->key);
        ok = rpc(job->to_host, job->to_port, &request, &reply) && is_ok(&reply);
    } else {
        char *rev = format("%llu", (unsigned long long)job->revision);
        char *ack = format("%llu", (unsigned long long)job->acknowledged);
        request = job->repair ? message(6, "CONTROL", secret, "REP_LOAD", job->key, job->name, rev)
                              : message(7, "CONTROL", secret, "REP_EXPORT", job->name,
                                        job->destination, ack, job->key);
        free(ack);
        int loaded = rpc(job->repair ? job->to_host : job->from_host,
                         job->repair ? job->to_port : job->from_port, &request, &reply);
        msg_free(&request);
        size_t start = job->repair ? 1 : 2;
        size_t offered;
        if (loaded && is_ok(&reply) && reply.n >= start + META_FIELDS + 4 &&
            !strcmp(reply.v[start + 1], job->name) &&
            parse_index(reply.v[start + 10], &offered) && offered &&
            offered <= job->revision && offered >= job->acknowledged &&
            (!job->repair || offered == job->revision)) {
            job->revision = offered;
            if (!job->repair) {
                free(job->key);
                job->key = dupstr(reply.v[1]);
            }
            request =
                message(4, "CONTROL", secret, job->repair ? "REP_REPAIR" : "REP_STORE", job->key);
            for (size_t i = start; i < reply.n; i++)
                msg_add(&request, reply.v[i]);
            msg_free(&reply);
            ok = rpc(job->repair ? job->from_host : job->to_host,
                     job->repair ? job->from_port : job->to_port, &request, &reply) &&
                 is_ok(&reply);
        }
        free(rev);
    }
    msg_free(&request);
    msg_free(&reply);
    return ok;
}

static void finish_copy(WorkItem *job) {
    CopyRecord **link = &copies;
    while (*link && (*link)->serial != job->serial)
        link = &(*link)->next;
    CopyRecord *c = *link;
    if (!c)
        return;
    if (job->drop) {
        remove_copy_record(link);
    } else if (job->repair) {
        Meta *m = map_get(&files, job->name);
        if (m && m->revision == job->revision && !c->deleted)
            map_remove(&stale_primaries, job->name);
    } else {
        free(c->key);
        c->key = dupstr(job->key);
        c->revision = job->revision;
        c->refresh = 0;
        c->retry_at = 0; /* Only failures need backoff. */
    }
    save_ledger();
}

static void *replicate(void *arg) {
    (void)arg;
    for (;;) {
        WorkItem job = {0};
        pthread_mutex_lock(&mu);
        int found = select_copy(&job);
        pthread_mutex_unlock(&mu);
        if (!found) {
            pause_ms(150);
            continue;
        }
        if (transfer_copy(&job)) {
            pthread_mutex_lock(&mu);
            finish_copy(&job);
            pthread_mutex_unlock(&mu);
        }
        free(job.name);
        free(job.key);
        free(job.from_host);
        free(job.from_port);
        free(job.to_host);
        free(job.to_port);
    }
    return NULL;
}
