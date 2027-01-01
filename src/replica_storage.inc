/* Called under the SS mutex. A .rep file is never advertised as a primary.
 * Its ID is the primary's randomly generated physical document identifier. */
static int valid_copy_id(const char *key) {
    return strlen(key) == 32 && strspn(key, "0123456789abcdef") == 32;
}

static char *copy_path(const char *key) { return format("%s/%s.rep", data_dir, key); }

/* The coordinator checks the incarnation and revision against its catalog
 * before sending a repair. Persist first so a failed repair remains retryable. */
static Msg repair_primary(const char *key, const Msg *snap) {
    if (strcmp(snap->v[4], server_id))
        return failure(E_PROTOCOL, "Snapshot does not describe a primary on this server");
    const char *name = snap->v[1];
    Document *old = map_get(&documents, name);
    char *path = format("%s/%s.doc", data_dir, key);
    uint64_t revision = strtoull(snap->v[10], NULL, 10);
    if (old && (strcmp(old->path, path) || old->locks || old->meta.revision > revision)) {
        free(path);
        return failure("STALE_REPLICA", "Repair conflicts with the existing primary");
    }
    if (old && old->meta.revision == revision) {
        Msg current = snapshot(old);
        int equal = current.n == snap->n;
        for (size_t i = 0; equal && i < current.n; i++)
            /* Both counts were validated against the text. Older snapshots
             * may encode the same document with the legacy word count. */
            equal = i == SNAPSHOT_WORD_COUNT || !strcmp(current.v[i], snap->v[i]);
        msg_free(&current);
        free(path);
        return equal ? message(1, "OK") : failure("STALE_REPLICA", "Conflicting equal revision");
    }
    if (!old) {
        FILE *existing = fopen(path, "rb");
        if (existing || errno != ENOENT) {
            if (existing) fclose(existing);
            free(path);
            return failure(E_IO, "Recovery path is occupied or inaccessible");
        }
    }
    if (!disk_save(path, snap)) {
        free(path);
        return failure(E_IO, "Could not persist recovered primary");
    }
    Document *restored = document_from_snapshot(path, snap);
    free(path);
    map_put(&documents, name, restored);
    if (old) free_document(old);
    return message(1, "OK");
}

/* The revision a destination is offered next, or 0 before it is enrolled. */
static size_t cursor_of(Document *d, const char *destination) {
    uint64_t floor;
    size_t next = 0;
    Msg state = load_cursors(d, &floor);
    for (size_t i = 0; i < state.n; i += 2)
        if (!strcmp(state.v[i], destination))
            parse_index(state.v[i + 1], &next);
    msg_free(&state);
    return next;
}

static int move_cursor(Document *d, const char *destination, size_t next) {
    uint64_t floor;
    Msg state = load_cursors(d, &floor);
    size_t i = 0;
    while (i < state.n && strcmp(state.v[i], destination))
        i += 2;
    if (i == state.n) {
        msg_add(&state, destination);
        msg_add(&state, "");
    }
    int ok = 1;
    char *value = format("%zu", next);
    if (strcmp(state.v[i + 1], value)) {
        free(state.v[i + 1]);
        state.v[i + 1] = value;
        uint64_t keep = next;
        for (size_t j = 1; j < state.n; j += 2) {
            size_t pinned = 0;
            parse_index(state.v[j], &pinned);
            if (pinned < keep)
                keep = pinned;
        }
        /* Never reclaim a slot until all cursor advances are durable. */
        ok = save_cursors(d, &state);
        if (ok)
            drop_history(d, floor, keep);
    } else {
        free(value);
    }
    msg_free(&state);
    return ok;
}

static int enroll(Document *d, const char *destination) {
    return cursor_of(d, destination) || move_cursor(d, destination, d->meta.revision);
}

static int load_retained(Document *d, size_t revision, Msg *snap) {
    char *path = history_path(d, revision);
    int ok = disk_load(path, snap) && valid_snapshot_shape(snap) &&
             !strcmp(snap->v[1], d->meta.name) && strtoull(snap->v[10], NULL, 10) == revision;
    free(path);
    if (!ok)
        msg_free(snap);
    return ok;
}

/* The first export pins a starting snapshot even if its response is lost.
 * Further exports advance only on evidence of a destination ACK. */
static int export_next(Document *d, const char *destination, size_t ack, Msg *snap) {
    if (ack > d->meta.revision)
        return 0;
    size_t next = cursor_of(d, destination);
    if (next && ack == next && next < d->meta.revision)
        ++next;
    /* Replay needs every snapshot since the last ACK. Without them, resume from
     * the current one: for a new destination, after a backlog, and when this
     * primary was itself repaired and its history belongs to an older copy. */
    if (!next || ack > next || (next < d->meta.revision && !load_retained(d, next, snap)))
        next = d->meta.revision;
    if (!move_cursor(d, destination, next)) {
        msg_free(snap);
        return 0;
    }
    if (next == d->meta.revision)
        *snap = snapshot(d);
    return 1;
}

static Msg replica_control(const Msg *q) {
    const char *op = q->v[2];
    if (q->n < 4)
        return failure(E_PROTOCOL, "Missing replica arguments");
    if (!strcmp(op, "REP_PROBE")) {
        Msg reply = message(1, "OK");
        for (size_t i = 3; i < q->n; i++) {
            Document *doc = map_get(&documents, q->v[i]);
            if (doc) meta_add(&reply, &doc->meta);
        }
        return reply;
    }
    if (!strcmp(op, "REP_EXPORT")) {
        Document *d = map_get(&documents, q->v[3]);
        if (!d)
            return failure(E_NOT_FOUND, "No primary document");
        const char *leaf = strrchr(d->path, '/');
        char key[33] = {0};
        if (!leaf || strlen(leaf + 1) != 36)
            return failure(E_IO, "Invalid physical document ID");
        memcpy(key, leaf + 1, 32);
        size_t ack;
        if (q->n != 7 || !valid_user(q->v[4]) || !parse_index(q->v[5], &ack) ||
            (*q->v[6] && strcmp(key, q->v[6])))
            return failure(E_PROTOCOL, "Invalid export cursor or incarnation");
        Msg snap = {0};
        if (!export_next(d, q->v[4], ack, &snap)) {
            msg_free(&snap);
            return failure(E_IO, "Pending revision unavailable");
        }
        Msg reply = message(2, "OK", key);
        for (size_t i = 0; i < snap.n; ++i)
            msg_add(&reply, snap.v[i]);
        msg_free(&snap);
        return reply;
    }
    const char *key = q->v[3];
    if (!valid_copy_id(key))
        return failure(E_PROTOCOL, "Invalid replica ID");
    char *path = copy_path(key);
    Msg reply = {0}, old = {0};
    if (!strcmp(op, "REP_DROP")) {
        reply = (!remove(path) || errno == ENOENT) ? message(1, "OK")
                                                   : failure(E_IO, "Cannot remove replica");
    } else if (!strcmp(op, "REP_STORE") || !strcmp(op, "REP_REPAIR")) {
        /* Snapshots are passed through as opaque fields, including undo and checkpoints. */
        Msg snap = {.n = q->n - 4, .v = q->v + 4};
        if (!valid_snapshot_shape(&snap)) {
            reply = failure(E_PROTOCOL, "Invalid replica snapshot");
        } else if (!strcmp(op, "REP_STORE")) {
            uint64_t rev = strtoull(snap.v[10], NULL, 10);
            FILE *existing = fopen(path, "rb");
            int missing = !existing && errno == ENOENT;
            if (existing)
                fclose(existing);
            if (!missing && (!disk_load(path, &old) || !valid_snapshot_shape(&old))) {
                reply = failure(E_IO, "Cannot verify existing replica");
            } else if (!missing && strtoull(old.v[10], NULL, 10) >= rev) {
                int equal = old.n == snap.n;
                for (size_t i = 0; equal && i < old.n; ++i)
                    equal = i == SNAPSHOT_WORD_COUNT || !strcmp(old.v[i], snap.v[i]);
                reply = equal ? message(1, "OK")
                              : failure("STALE_REPLICA", "Older or conflicting snapshot");
            } else {
                reply = disk_save_catalog(path, &snap) ? message(1, "OK")
                                                       : failure(E_IO, "Cannot persist replica");
            }
        } else {
            reply = repair_primary(key, &snap);
        }
    } else if (!strcmp(op, "REP_LOAD") || !strcmp(op, "REP_PREPARE")) {
        if (!disk_load(path, &old) || !valid_snapshot_shape(&old))
            reply = failure(E_OFFLINE, "Replica unavailable");
        else if (q->n < 6 || strcmp(old.v[1], q->v[4]) || strcmp(old.v[10], q->v[5]))
            reply = failure("STALE_REPLICA", "Replica has a different name or revision");
        else if (!strcmp(op, "REP_LOAD")) {
            reply = message(1, "OK");
            for (size_t i = 0; i < old.n; ++i)
                msg_add(&reply, old.v[i]);
        } else if (q->n != 8 || (strcmp(q->v[7], "READ") && strcmp(q->v[7], "STREAM")))
            reply = failure(E_PROTOCOL, "Replicas serve READ and STREAM");
        else {
            /* NM selected this replica under its current policy. The direct
             * ticket is checked again against NM when used and during STREAM. */
            expire_tickets();
            Ticket *t = xmalloc(sizeof(*t));
            random_hex(t->token);
            t->name = dupstr(q->v[4]);
            t->user = dupstr(q->v[6]);
            t->op = dupstr(q->v[7]);
            t->generation = dupstr(key);
            t->replica_revision = strtoull(old.v[10], NULL, 10);
            t->expires = time(NULL) + 30;
            t->next = tickets;
            tickets = t;
            reply = message(2, "OK", t->token);
        }
    } else
        reply = failure(E_PROTOCOL, "Unknown replication command");
    free(path);
    msg_free(&old);
    return reply;
}

/* Check NM authorization again when consuming a grant and on each streamed
 * word. A revocation at the primary must not wait for background copying. */
static int authorize_copy(const Ticket *t, int opening) {
    char *revision = format("%llu", (unsigned long long)t->replica_revision);
    Msg q = message(8, "REP_VERIFY", secret, server_id, t->name, t->user, t->generation, revision,
                    opening ? "OPEN" : "CONTINUE"),
        r = {0};
    int allowed = rpc(nm_host, nm_port, &q, &r) && is_ok(&r);
    msg_free(&q);
    msg_free(&r);
    free(revision);
    return allowed;
}

static void read_copy(sock_t s, const char *peer, Ticket *t) {
    char *path = copy_path(t->generation);
    Msg snap = {0}, reply = {0};
    if (!disk_load(path, &snap) || !valid_snapshot_shape(&snap) || strcmp(snap.v[1], t->name) ||
        strtoull(snap.v[10], NULL, 10) != t->replica_revision || !authorize_copy(t, 1)) {
        reply = failure(E_ACCESS, "Replica grant is no longer current");
        log_send(s, peer, t->user, t->op, "RESPONSE", &reply);
        msg_free(&reply);
    } else {
        reply = message(2, "OK", t->op);
        int active = log_send(s, peer, t->user, t->op, "ACK", &reply);
        msg_free(&reply);
        char *data = snap.v[META_FIELDS + 1];
        if (!strcmp(t->op, "STREAM")) {
            char *cursor = data;
            while (active && *cursor) {
                while (word_separator(*cursor))
                    cursor++;
                if (!*cursor)
                    break;
                char *word = cursor;
                while (*cursor && !word_separator(*cursor))
                    cursor++;
                if (*cursor)
                    *cursor++ = 0;
                if (!authorize_copy(t, 0)) {
                    reply = failure(E_ACCESS, "Replica stream permission changed");
                    log_send(s, peer, t->user, t->op, "RESPONSE", &reply);
                    msg_free(&reply);
                    active = 0;
                    break;
                }
                reply = message(2, "WORD", word);
                active = log_send(s, peer, t->user, t->op, "FRAME", &reply);
                msg_free(&reply);
                pause_ms(100);
            }
        } else {
            size_t len = strlen(data);
            for (size_t i = 0; i < len && active; i += 65536) {
                size_t n = len - i > 65536 ? 65536 : len - i;
                char saved = data[i + n];
                data[i + n] = 0;
                reply = message(2, "DATA", data + i);
                active = log_send(s, peer, t->user, t->op, "FRAME", &reply);
                msg_free(&reply);
                data[i + n] = saved;
            }
        }
        if (active) {
            reply = message(1, "STOP");
            log_send(s, peer, t->user, t->op, "RESPONSE", &reply);
            msg_free(&reply);
        }
    }
    msg_free(&snap);
    free(path);
    free_ticket(t);
}
