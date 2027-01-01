#include "common.h"
#include "isolated_exec.h"

typedef struct {
    char *id, *host, *control, *client;
    time_t seen;
    unsigned creating, probing; /* RPCs waiting for this server's answer. */
} Server;
typedef struct {
    char *name;
    unsigned online;
} User;
typedef struct {
    char *key;
    Meta *value;
    uint64_t age;
} Cache;
static Map files, servers, users, stale_primaries;
/* Protected by mu. Startup and new files or servers can add replica targets.
 * Existing files keep their primary, and deletion retires copies directly. */
static int replica_targets_dirty = 1;
/* Retired physical keys keep an old SS disk image from resurrecting a deleted
 * file or taking ownership of a new document with the same visible name. */
static Map retired_keys;
static Cache cache[64];
static uint64_t cache_clock, cache_hits, cache_misses;
static pthread_mutex_t mu = PTHREAD_MUTEX_INITIALIZER;
static const char *secret, *data_dir;
static char *catalog_path;
/* RPCs run without mu, so a stalled storage server delays only requests that
 * need it or wait for the same name. A name stays here until its answer has been applied. That
 * keeps the operations on a file in order and its Meta alive in between. */
static Map busy_names;
static pthread_cond_t progress = PTHREAD_COND_INITIALIZER;

static void wait_for_name(const char *name) {
    while (map_get(&busy_names, name))
        pthread_cond_wait(&progress, &mu);
}
static void release_name(const char *name) {
    map_remove(&busy_names, name);
    pthread_cond_broadcast(&progress);
}
/* A returning server's files may look outdated until it confirms them. */
static void wait_for_inventory(const Server *s) {
    while (s && s->probing)
        pthread_cond_wait(&progress, &mu);
}
#include "folders.inc"
#include "access_requests.inc"
#include "acl_nm.inc"

static void cache_clear(void) {
    for (size_t i = 0; i < 64; i++) {
        free(cache[i].key);
        memset(&cache[i], 0, sizeof(Cache));
    }
}
static Meta *lookup(const char *name) {
    cache_clock++;
    for (size_t i = 0; i < 64; i++)
        if (cache[i].key && !strcmp(cache[i].key, name)) {
            cache[i].age = cache_clock;
            cache_hits++;
            return cache[i].value;
        }
    cache_misses++;
    Meta *f = map_get(&files, name);
    if (!f)
        return NULL;
    size_t slot = 0;
    for (size_t i = 0; i < 64; i++)
        if (!cache[i].key) {
            slot = i;
            break;
        } else if (cache[i].age < cache[slot].age)
            slot = i;
    free(cache[slot].key);
    cache[slot] = (Cache){dupstr(name), f, cache_clock};
    return f;
}
/* Reserve the file at a visible path and return its storage key. Each wait can
 * outlive a move or a delete, so the path is resolved again afterwards. */
static char *claim_file(const char *path) {
    const char *key;
    while ((key = storage_key(path)) && map_get(&busy_names, key))
        pthread_cond_wait(&progress, &mu);
    if (!key)
        return NULL;
    map_put(&busy_names, key, (void *)1);
    return dupstr(key);
}
static int save_catalog(void) {
    Msg m = message(1, "CATALOG1");
    size_t count = files.count;
    char *n = format("%zu", count);
    msg_add(&m, n);
    free(n);
    for (size_t b = 0; b < files.capacity; b++)
        for (Entry *e = files.bucket[b]; e; e = e->next)
            meta_add(&m, e->value);
    for (size_t b = 0; b < users.capacity; b++)
        for (Entry *e = users.bucket[b]; e; e = e->next)
            msg_add(&m, e->key);
    msg_add(&m, "@EXT1");
    folder_save(&m);
    access_requests_save(&m);
    for (size_t i = 0; i < retired_keys.capacity; ++i)
        for (Entry *e = retired_keys.bucket[i]; e; e = e->next) {
            msg_add(&m, "RETIRED");
            msg_add(&m, e->key);
        }
    permits_save(&m);
    int ok = disk_save_catalog(catalog_path, &m);
    msg_free(&m);
    return ok;
}
/* Access times are informational. A full disk must not make saved documents
 * unreadable, so a read only logs that its time could not be stored. */
static void save_access_time(void) {
    if (!save_catalog())
        log_event("local", "-", "ACCESS_TIME", E_IO);
}
/* Both the disk catalog and storage RPCs use the same metadata fields.
 * Validate their shape before interpreting counts or installing an ACL. */
static int read_file_meta(const Msg *message, size_t i, Meta *out) {
    if (i > message->n || message->n - i < META_FIELDS)
        return 0;
    char **v = message->v + i;
    if (!valid_name(v[0]) || !valid_user(v[1]) || !valid_user(v[3]) || !valid_user(v[10]))
        return 0;
    for (size_t k = 4; k <= 9; k++) {
        if (!*v[k] || v[k][strspn(v[k], "0123456789")])
            return 0;
        errno = 0;
        strtoull(v[k], NULL, 10);
        if (errno == ERANGE)
            return 0;
    }
    const char *acl = v[2];
    while (*acl) {
        const char *colon = strchr(acl, ':');
        if (!colon || colon == acl || colon - acl > 64)
            return 0;
        size_t n = (size_t)(colon - acl);
        char user[65];
        memcpy(user, acl, n);
        user[n] = 0;
        if (!valid_user(user) || (colon[1] != 'W' && colon[1] != 'R') || colon[2] != '\n')
            return 0;
        acl = colon + 3;
    }
    return meta_read(message, i, out);
}

static void load_catalog(void) {
    FILE *probe = fopen(catalog_path, "rb");
    if (!probe) {
        if (errno != ENOENT) {
            perror(catalog_path);
            exit(2);
        }
        return;
    }
    fclose(probe);
    Msg m = {0};
    size_t n;
    if (!disk_load(catalog_path, &m) || m.n < 2 || strcmp(m.v[0], "CATALOG1") ||
        !parse_index(m.v[1], &n) || n > (m.n - 2) / META_FIELDS) {
        fprintf(stderr, "Corrupt name-server catalog; refusing startup\n");
        exit(2);
    }
    size_t offset = 2;
    for (size_t i = 0; i < n; i++, offset += META_FIELDS) {
        Meta *f = xmalloc(sizeof(*f));
        if (!read_file_meta(&m, offset, f) || map_get(&files, f->name)) {
            fprintf(stderr, "Invalid or duplicate catalog file\n");
            exit(2);
        }
        map_put(&files, f->name, f);
    }
    for (; offset < m.n && strcmp(m.v[offset], "@EXT1"); offset++) {
        if (!valid_user(m.v[offset]) || map_get(&users, m.v[offset])) {
            fprintf(stderr, "Invalid catalog user\n");
            exit(2);
        }
        User *u = xmalloc(sizeof(*u));
        u->name = dupstr(m.v[offset]);
        map_put(&users, u->name, u);
    }
    if (offset < m.n)
        offset++;
    while (offset < m.n) {
        if (!strcmp(m.v[offset], "RETIRED") && m.n - offset >= 2 &&
            valid_name(m.v[offset + 1]) && !map_get(&files, m.v[offset + 1]) &&
            !map_get(&retired_keys, m.v[offset + 1])) {
            map_put(&retired_keys, m.v[offset + 1], (void *)1);
            offset += 2;
            continue;
        }
        if (!folder_restore(&m, &offset) && !access_requests_restore(&m, &offset) &&
            !permit_restore(&m, &offset)) {
            fprintf(stderr, "Corrupt catalog extension\n");
            exit(2);
        }
    }
    if (!catalog_paths_consistent()) {
        fprintf(stderr, "Inconsistent catalog namespace; refusing startup\n");
        exit(2);
    }
    msg_free(&m);
}
static void install_meta(Meta *fresh, int read_event) {
    Meta *old = map_get(&files, fresh->name);
    if (old && (strcmp(old->server, fresh->server) || old->revision > fresh->revision)) {
        meta_free(fresh);
        free(fresh);
        return;
    }
    /* The primary just reported a revision at least as new as the catalog's. */
    map_remove(&stale_primaries, fresh->name);
    /* Replica reads update last access only in the catalog. A registration,
     * checkpoint, ACL change or text mutation can still carry the primary's
     * older reader at the same one-second timestamp. Only a newer read wins
     * such a tie. */
    if (old && (old->accessed > fresh->accessed ||
                ((!read_event || old->revision == fresh->revision) && old->accessed == fresh->accessed))) {
        fresh->accessed = old->accessed;
        free(fresh->last_user);
        fresh->last_user = dupstr(old->last_user);
    }
    if (old) {
        /* A storage snapshot updates content metadata, never ownership or ACL. */
        free(fresh->acl);
        free(fresh->owner);
        fresh->acl = old->acl;
        fresh->owner = old->owner;
        old->acl = old->owner = NULL;
        meta_free(old);
        *old = *fresh;
        free(fresh);
    } else {
        map_put(&files, fresh->name, fresh);
        replica_targets_dirty = 1;
    }
}
static int alive(const Server *s) { return s && time(NULL) - s->seen <= 7; }
#include "replica_nm.inc"
/* Called with mu held and the file claimed. Other requests run during the RPC,
 * so read Server fields and the catalog again afterwards. */
static Msg ss_call(Server *s, const Msg *q) {
    wait_for_inventory(s);
    /* An outdated or missing primary is no reason to keep an unwanted file. */
    if (strcmp(q->v[2], "DELETE") && map_get(&stale_primaries, q->v[3]))
        return failure(E_OFFLINE, "Primary snapshot is recovering");
    Msg r = {0};
    int ok = alive(s);
    if (ok) {
        char *host = dupstr(s->host), *port = dupstr(s->control);
        pthread_mutex_unlock(&mu);
        ok = rpc(host, port, q, &r);
        pthread_mutex_lock(&mu);
        free(host);
        free(port);
    }
    if (!ok) {
        msg_free(&r);
        return failure(E_OFFLINE, "Storage server is unavailable; retry after it reconnects");
    }
    return r;
}
static Msg control_msg(const char *op, const char *name, const char *user) {
    return message(5, "CONTROL", secret, op, name, user);
}

/* REGISTER carries a point-in-time inventory. A CREATE or direct commit can
 * finish while that inventory is in flight. Ask the live store for all gaps
 * in one control request before leaving any primary quarantined. */
static int recheck_inventory(Server *server) {
    Msg request = message(3, "CONTROL", secret, "REP_PROBE");
    for (size_t b = 0; b < stale_primaries.capacity; ++b) {
        for (Entry *entry = stale_primaries.bucket[b]; entry; entry = entry->next) {
            Meta *known = map_get(&files, entry->key);
            if (known && !strcmp(known->server, server->id))
                msg_add(&request, entry->key);
        }
    }
    if (request.n == 3) {
        msg_free(&request);
        return 1;
    }
    Msg reply = {0};
    char *host = dupstr(server->host), *port = dupstr(server->control);
    server->probing++;
    pthread_mutex_unlock(&mu);
    int ok = rpc(host, port, &request, &reply) && is_ok(&reply) &&
             (reply.n - 1) % META_FIELDS == 0;
    pthread_mutex_lock(&mu);
    server->probing--;
    pthread_cond_broadcast(&progress);
    free(host);
    free(port);
    msg_free(&request);
    if (ok) {
        for (size_t i = 1; i < reply.n; i += META_FIELDS) {
            Meta *live = xmalloc(sizeof(*live));
            if (!read_file_meta(&reply, i, live)) {
                free(live);
                ok = 0;
                break;
            }
            if (!strcmp(live->server, server->id) && map_get(&files, live->name)) {
                install_meta(live, 0);
            } else {
                meta_free(live);
                free(live);
            }
        }
    }
    msg_free(&reply);
    return ok;
}
/* Whether a file that the catalog does not list may join it under its own name.
 * An untouched file with a generated key is left from a CREATE that the name
 * server never finished, and the path it was meant for is unknown. */
static int can_adopt(const Meta *m) {
    int leftover = m->revision == 1 && !m->bytes && strlen(m->name) == 36 &&
                   !strncmp(m->name, "doc-", 4) &&
                   strspn(m->name + 4, "0123456789abcdef") == 32;
    return !leftover && !map_get(&retired_keys, m->name) && !map_get(&busy_names, m->name) &&
           !map_get(&folders, m->name) && !map_get(&keys_by_path, m->name);
}
static Msg internal(const Msg *q) {
    if (q->n < 3 || strcmp(q->v[1], secret))
        return failure(E_ACCESS, "Invalid registration credentials");
    const char *op = q->v[0];
    Server *s = map_get(&servers, q->v[2]);
    if (!strcmp(op, "NAMESPACE")) {
        if (q->n != 4 || !s)
            return failure("REGISTER_REQUIRED", "Register storage server first");
        if (!*folder_generation)
            random_hex(folder_generation);
        if (!strcmp(q->v[3], folder_generation))
            return message(1, "OK");
        Msg manifest = message(2, "OK", folder_generation);
        folder_save(&manifest);
        return manifest;
    }
    if (!strcmp(op, "REP_VERIFY"))
        return verify_copy(q);
    if (!strcmp(op, "ACL_CHECK") || !strcmp(op, "COMMIT_BEGIN"))
        return authorize_primary(s, q, !strcmp(op, "COMMIT_BEGIN"));
    if (!strcmp(op, "COMMIT_END"))
        return finish_commit(q);
    if (!strcmp(op, "PING")) {
        if (q->n != 3 || !s)
            return failure("REGISTER_REQUIRED", "Register storage server first");
        s->seen = time(NULL);
        return message(1, "OK");
    }
    if (!strcmp(op, "UPDATE")) {
        int edit = q->n == 4 + META_FIELDS && !strcmp(q->v[3 + META_FIELDS], "EDIT");
        if (!s || (q->n != 3 + META_FIELDS && !edit))
            return failure("REGISTER_REQUIRED", "Register storage server first");
        Meta *m = xmalloc(sizeof(*m));
        if (!read_file_meta(q, 3, m)) {
            free(m);
            return failure(E_PROTOCOL, "Invalid storage metadata");
        }
        Meta *old = map_get(&files, m->name);
        if (strcmp(m->server, s->id) || !old || strcmp(old->server, s->id)) {
            meta_free(m);
            free(m);
            return failure(E_NOT_FOUND, "File is not assigned to this server");
        }
        install_meta(m, !edit);
        if (!edit)
            save_access_time();
        else if (!save_catalog())
            return failure(E_IO, "Could not persist catalog");
        return message(1, "OK");
    }
    if (!strcmp(op, "REGISTER")) {
        if (q->n < 7 || (q->n - 7) % META_FIELDS || !valid_user(q->v[2]) ||
            strcmp(q->v[6], "DOCSPP2"))
            return failure(E_PROTOCOL, "Malformed storage inventory");
        if (alive(s) &&
            (strcmp(s->host, q->v[3]) || strcmp(s->control, q->v[4]) || strcmp(s->client, q->v[5])))
            return failure("SERVER_ID_IN_USE", "Server ID already online at another endpoint");
        for (size_t i = 7; i < q->n; i += META_FIELDS) {
            Meta m;
            if (!read_file_meta(q, i, &m))
                return failure(E_PROTOCOL, "Invalid storage inventory metadata");
            int foreign = strcmp(m.server, q->v[2]);
            meta_free(&m);
            if (foreign)
                return failure(E_PROTOCOL, "Inventory describes another storage server");
        }
        if (!s) {
            s = xmalloc(sizeof(*s));
            s->id = dupstr(q->v[2]);
            map_put(&servers, s->id, s);
            replica_targets_dirty = 1;
        }
        free(s->host);
        free(s->control);
        free(s->client);
        s->host = dupstr(q->v[3]);
        s->control = dupstr(q->v[4]);
        s->client = dupstr(q->v[5]);
        s->seen = time(NULL);
        returned_server(s->id);
        for (size_t b = 0; b < files.capacity; ++b)
            for (Entry *entry = files.bucket[b]; entry; entry = entry->next) {
                Meta *known = entry->value;
                if (!strcmp(known->server, s->id))
                    map_put(&stale_primaries, known->name, (void *)1);
            }
        for (size_t i = 7; i < q->n; i += META_FIELDS) {
            Meta *m = xmalloc(sizeof(*m));
            /* Validated in the first pass before changing the server record. */
            meta_read(q, i, m);
            Meta *known = map_get(&files, m->name);
            /* An unfinished CREATE or an old disk image can leave a file whose
             * name now belongs to something else. Leave it on that disk. It
             * must not keep the server's other documents offline. */
            if (known ? strcmp(known->server, s->id) : !can_adopt(m)) {
                if (!map_get(&retired_keys, m->name)) {
                    char *note = format("Ignored %s: unfinished CREATE or name in use", m->name);
                    log_event(s->id, "-", "REGISTER", note);
                    free(note);
                }
                meta_free(m);
                free(m);
                continue;
            }
            install_meta(m, 0);
        }
        if (!recheck_inventory(s))
            return failure(E_OFFLINE, "Could not verify returning server inventory; retry registration");
        if (!save_catalog())
            return failure(E_IO, "Could not persist registration");
        /* Seed legacy replicas before this primary accepts new edits, even
         * if a destination has not yet returned after the upgrade. */
        Msg reply = message(2, "OK", "Storage server registered");
        for (CopyRecord *c = copies; c; c = c->next) {
            Meta *file = map_get(&files, c->name);
            if (!c->deleted && *c->key && file && !strcmp(file->server, s->id) &&
                !map_get(&stale_primaries, file->name)) {
                msg_add(&reply, c->name);
                msg_add(&reply, c->destination);
            }
        }
        return reply;
    }
    return failure(E_PROTOCOL, "Unknown server operation");
}
static char *info_text(const Meta *m) {
    Server *s = map_get(&servers, m->server);
    return format("File: %s\nOwner: %s\nSize: %llu bytes\nWords: %llu\nCharacters: %llu\nCreated: "
                  "%llu\nLast Modified: %llu\nLast Accessed: %llu by %s\nAccess: %s "
                  "(RW)\n%sStorage: %s (%s)\nRevision: %llu\n",
                  folder_display_name(m->name), m->owner, (unsigned long long)m->bytes,
                  (unsigned long long)m->words, (unsigned long long)m->bytes,
                  (unsigned long long)m->created, (unsigned long long)m->modified,
                  (unsigned long long)m->accessed, m->last_user, m->owner, m->acl, m->server,
                  alive(s) ? "online" : "offline", (unsigned long long)m->revision);
}
static Server *least_loaded_server(void) {
    Server *best = NULL;
    size_t min = SIZE_MAX;
    for (size_t b = 0; b < servers.capacity; b++)
        for (Entry *e = servers.bucket[b]; e; e = e->next) {
            Server *s = e->value;
            if (!alive(s))
                continue;
            size_t count = s->creating;
            for (size_t k = 0; k < files.capacity; k++)
                for (Entry *f = files.bucket[k]; f; f = f->next)
                    if (!strcmp(((Meta *)f->value)->server, s->id))
                        count++;
            if (count < min) {
                min = count;
                best = s;
            }
        }
    return best;
}
static Msg create_file(const char *path, const char *user) {
    wait_for_name(path);
    if (storage_key(path) || map_get(&folders, path))
        return failure("ALREADY_EXISTS", "Name already in use");
    if (!parent_exists(path))
        return failure(E_NOT_FOUND, "Parent folder does not exist");
    Server *best = least_loaded_server();
    if (!best)
        return failure(E_OFFLINE, "No storage server is online");
    /* Storage knows a file by one permanent key. A file in a folder, or one
     * that reuses an old name, cannot use its visible name for that. */
    char key[256];
    int generated = strchr(path, '/') || map_get(&files, path) || map_get(&retired_keys, path);
    snprintf(key, sizeof(key), "%s", path);
    while (generated) {
        char id[33];
        random_hex(id);
        snprintf(key, sizeof(key), "doc-%s", id);
        if (!map_get(&files, key) && !storage_key(key) && !map_get(&retired_keys, key))
            break;
    }
    map_put(&busy_names, path, (void *)1);
    map_put(&busy_names, key, (void *)1);
    best->creating++;
    Msg request = control_msg("CREATE", key, user);
    Msg reply = ss_call(best, &request);
    msg_free(&request);
    best->creating--;
    release_name(key);
    release_name(path);
    Meta *fresh = xmalloc(sizeof(*fresh));
    if (!is_ok(&reply) || !read_file_meta(&reply, 1, fresh)) {
        free(fresh);
        if (!is_ok(&reply))
            return reply;
        msg_free(&reply);
        return failure(E_PROTOCOL, "Invalid storage metadata");
    }
    msg_free(&reply);
    /* Publish both together. A catalog that names a path without its file,
     * saved by another request in between, would be refused at startup. */
    install_meta(fresh, 0);
    set_alias(key, path);
    if (!save_catalog())
        return failure(E_IO, "Storage succeeded but name-server catalog could not be "
                             "saved; retry registration");
    return message(2, "OK", "File created");
}
static Msg client_request(const Msg *q, const char *user) {
    if (!q->n)
        return failure(E_PROTOCOL, "Empty command");
    const char *op = q->v[0];
    if (is_inbox_command(op))
        return inbox_command(q, user, client_request);
    if (!strcmp(op, "VIEW")) {
        if (q->n > 2)
            return failure(E_PROTOCOL, "Usage: VIEW [-al]");
        int all = 0, details = 0;
        if (q->n == 2) {
            const char *p = q->v[1];
            if (*p++ != '-' || !*p)
                return failure(E_PROTOCOL, "Expected -a, -l, or -al");
            for (; *p; p++)
                if (*p == 'a' && !all)
                    all = 1;
                else if (*p == 'l' && !details)
                    details = 1;
                else
                    return failure(E_PROTOCOL, "Unknown VIEW flag");
        }
        Msg r = message(1, "OK");
        if (details)
            msg_add(&r,
                    "Filename\tWords\tCharacters\tLast access (Unix time)\tOwner\tStorage status"
                    "\tYour access\tBytes\tCreated\tModified\tLast accessed by");
        for (size_t b = 0; b < files.capacity; b++)
            for (Entry *e = files.bucket[b]; e; e = e->next) {
                Meta *m = e->value;
                if (all || permission(m, user, 0)) {
                    char *line =
                        details
                            ? format("%s\t%llu\t%llu\t%llu\t%s\t%s\t%s\t%llu\t%llu\t%llu\t%s",
                                     folder_display_name(m->name), (unsigned long long)m->words,
                                     (unsigned long long)m->bytes, (unsigned long long)m->accessed,
                                     m->owner,
                                     alive(map_get(&servers, m->server)) ? "online" : "offline",
                                     permission(m, user, 1)   ? "RW"
                                     : permission(m, user, 0) ? "R"
                                                              : "-",
                                     (unsigned long long)m->bytes, (unsigned long long)m->created,
                                     (unsigned long long)m->modified, m->last_user)
                            : dupstr(folder_display_name(m->name));
                    msg_add(&r, line);
                    free(line);
                }
            }
        return r;
    }
    if (!strcmp(op, "LIST")) {
        if (q->n != 1)
            return failure(E_PROTOCOL, "Usage: LIST");
        Msg r = message(1, "OK");
        for (size_t b = 0; b < users.capacity; b++)
            for (Entry *e = users.bucket[b]; e; e = e->next)
                msg_add(&r, e->key);
        return r;
    }
    if (!strcmp(op, "STATS")) {
        if (q->n != 1)
            return failure(E_PROTOCOL, "Usage: STATS");
        char *text = format("Files: %zu\nCache hits: %llu\nCache misses: %llu\n", files.count,
                            (unsigned long long)cache_hits, (unsigned long long)cache_misses);
        Msg r = message(2, "OK", text);
        free(text);
        return r;
    }
    if (q->n < 2 || !valid_name(q->v[1]))
        return failure(E_PROTOCOL,
                       "Provide a valid filename (1..255 printable ASCII characters, no slashes)");
    const char *name = q->v[1];
    Meta *m = lookup(name);
    if (!m)
        return failure(E_NOT_FOUND, "File does not exist");
    if (!strcmp(op, "ADDACCESS") || !strcmp(op, "REMACCESS"))
        return change_acl(m, q, user);
    int writing = !strcmp(op, "WRITE") || !strcmp(op, "UNDO");
    if (!permission(m, user, writing))
        return failure(E_ACCESS,
                       writing ? "Write permission required" : "Read permission required");
    Server *s = map_get(&servers, m->server);
    if (checkpoint_command(op)) {
        int list = !strcmp(op, "LISTCHECKPOINTS");
        int mutation = !strcmp(op, "CHECKPOINT") || !strcmp(op, "REVERT");
        if (q->n != (list ? 2u : 3u))
            return failure(
                E_PROTOCOL,
                "Provide a filename and a checkpoint tag (LISTCHECKPOINTS takes only a filename)");
        if (!permission(m, user, mutation))
            return failure(E_ACCESS, "Insufficient checkpoint permissions");
        Msg request = control_msg(op, name, user);
        if (!list)
            msg_add(&request, q->v[2]);
        Msg reply = ss_call(s, &request);
        msg_free(&request);
        if (!mutation || !is_ok(&reply))
            return reply;
        Meta *fresh = xmalloc(sizeof(*fresh));
        if (!read_file_meta(&reply, 1, fresh)) {
            free(fresh);
            msg_free(&reply);
            return failure(E_PROTOCOL, "Incomplete checkpoint metadata");
        }
        install_meta(fresh, 0);
        msg_free(&reply);
        if (!save_catalog())
            return failure(E_IO, "Could not persist checkpoint metadata at name server");
        return message(2, "OK", !strcmp(op, "REVERT") ? "Checkpoint restored" : "Checkpoint saved");
    }
    if (!strcmp(op, "INFO")) {
        if (q->n != 2)
            return failure(E_PROTOCOL, "Usage: INFO filename");
        char *text = info_text(m), *replicas = replica_summary(m), *full = concat(text, replicas);
        Msg r = message(2, "OK", full);
        free(text);
        free(replicas);
        free(full);
        return r;
    }
    if (!strcmp(op, "READ") || !strcmp(op, "STREAM") || !strcmp(op, "WRITE")) {
        if (q->n != (!strcmp(op, "WRITE") ? 3u : 2u))
            return failure(E_PROTOCOL,
                           "Usage: READ/STREAM filename or WRITE filename sentence-index");
        if (!strcmp(op, "WRITE")) {
            size_t index;
            if (!parse_index(q->v[2], &index))
                return failure(E_INDEX, "Sentence index must be a nonnegative integer");
        }
        Msg c = control_msg("PREPARE", name, user);
        msg_add(&c, op);
        Msg r = ss_call(s, &c);
        msg_free(&c);
        if (is_ok(&r) && r.n == 2) {
            Msg route = message(4, "ROUTE", s->host, s->client, r.v[1]);
            msg_free(&r);
            return route;
        }
        if (r.n >= 2 && !strcmp(r.v[1], E_OFFLINE) && strcmp(op, "WRITE")) {
            msg_free(&r);
            return route_copy(name, m->revision, user, op);
        }
        return r;
    }
    if (!strcmp(op, "DELETE") || !strcmp(op, "UNDO")) {
        if (q->n != 2)
            return failure(E_PROTOCOL, "Invalid command arguments");
        if (!strcmp(op, "DELETE")) {
            if (strcmp(m->owner, user))
                return failure(E_ACCESS, "Only the owner may delete a file");
            if (file_has_permit(name))
                return failure(E_LOCKED, "A commit is finishing on this file");
        }
        Msg c = control_msg(op, name, user);
        Msg r = ss_call(s, &c);
        msg_free(&c);
        /* Storage without the file has already run a DELETE whose reply was
         * lost. Finish it here, or the name could never be used again. */
        int gone = !strcmp(op, "DELETE") && r.n > 1 && !strcmp(r.v[1], E_NOT_FOUND);
        if (is_ok(&r) || gone) {
            if (!strcmp(op, "DELETE")) {
                forget_copies(name);
                forget_permits(name);
                map_put(&retired_keys, name, (void *)1);
                forget_requests(name);
                cache_clear();
                forget_alias(name);
                Meta *old = map_remove(&files, name);
                meta_free(old);
                free(old);
            } else {
                Meta *fresh = xmalloc(sizeof(*fresh));
                if (!read_file_meta(&r, 1, fresh)) {
                    free(fresh);
                    msg_free(&r);
                    return failure(E_PROTOCOL, "Invalid storage metadata");
                }
                install_meta(fresh, 0);
            }
            if (!save_catalog()) {
                msg_free(&r);
                return failure(E_IO, "Storage updated but catalog persistence failed");
            }
            msg_free(&r);
            return message(2, "OK", !strcmp(op, "DELETE") ? "File deleted" : "Undo successful");
        }
        return r;
    }
    return failure(E_PROTOCOL, "Unknown command; type HELP in the client");
}
static int client_command(const char *op) {
    static const char *const commands[] = {
        "VIEW", "LIST", "STATS", "INFO", "CREATE", "DELETE", "READ", "WRITE", "STREAM",
        "UNDO", "ADDACCESS", "REMACCESS", "CREATEFOLDER", "VIEWFOLDER", "MOVE", "EXEC", "QUIT"
    };
    for (size_t i = 0; i < sizeof(commands) / sizeof(*commands); ++i)
        if (!strcmp(op, commands[i]))
            return 1;
    return checkpoint_command(op) || is_inbox_command(op);
}

static Msg move_file(const char *path, const char *dest, const char *user) {
    const char *base = strrchr(path, '/');
    base = base ? base + 1 : path;
    char *next = !strcmp(dest, "/") ? dupstr(base) : format("%s/%s", dest, base);
    wait_for_name(next); /* A CREATE in progress may be taking this path. */
    const char *key = storage_key(path);
    Meta *m = key ? map_get(&files, key) : NULL;
    Msg reply;
    if (!m) {
        reply = failure(E_NOT_FOUND, "File does not exist");
    } else if (strcmp(m->owner, user)) {
        reply = failure(E_ACCESS, "Only the owner can move a file");
    } else if (strcmp(dest, "/") && !map_get(&folders, dest)) {
        reply = failure(E_NOT_FOUND, "Destination folder does not exist");
    } else if (storage_key(next) || map_get(&folders, next)) {
        reply = failure("ALREADY_EXISTS", "Destination is occupied");
    } else {
        set_alias(m->name, next);
        if (save_catalog()) {
            reply = message(2, "OK", "File moved");
        } else {
            set_alias(m->name, path);
            reply = failure(E_IO, "Could not save move");
        }
    }
    free(next);
    return reply;
}

/* Translate a public path once while holding the catalog mutex. The storage
 * key remains stable across moves, so open transactions and ACLs follow it. */
static Msg path_request(Msg *q, const char *user) {
    if (!q->n)
        return client_request(q, user);
    const char *op = q->v[0];
    if (!client_command(op))
        return failure(E_PROTOCOL, "Unknown command; type HELP in the client");
    if (!strcmp(op, "VIEW") || !strcmp(op, "LIST") || !strcmp(op, "STATS"))
        return client_request(q, user);
    if (!strcmp(op, "VIEWFOLDER")) {
        if (q->n != 2)
            return failure(E_PROTOCOL, "Usage: VIEWFOLDER / or folder/path");
        if (!strcmp(q->v[1], "/"))
            return list_folder("", user);
        if (!map_get(&folders, q->v[1]))
            return failure(E_NOT_FOUND, "Folder does not exist");
        return list_folder(q->v[1], user);
    }
    if (q->n < 2)
        return client_request(q, user);
    char *path = q->v[1];
    if (!valid_path(path))
        return failure(E_PROTOCOL, "Use a relative path with a filename in every component");
    if (!strcmp(op, "CREATEFOLDER")) {
        if (q->n != 2)
            return failure(E_PROTOCOL, "Usage: CREATEFOLDER folder/path");
        wait_for_name(path);
        if (storage_key(path) || map_get(&folders, path))
            return failure("ALREADY_EXISTS", "Name already in use");
        if (!parent_exists(path))
            return failure(E_NOT_FOUND, "Parent folder does not exist");
        map_put(&folders, path, (void *)1);
        folder_generation[0] = 0;
        if (!save_catalog()) {
            map_remove(&folders, path);
            return failure(E_IO, "Could not save folder");
        }
        return message(2, "OK", "Folder created");
    }
    if (!strcmp(op, "MOVE"))
        return q->n == 3 ? move_file(path, q->v[2], user)
                         : failure(E_PROTOCOL, "Usage: MOVE file destination-folder");
    if (!strcmp(op, "CREATE"))
        return q->n == 2 ? create_file(path, user) : failure(E_PROTOCOL, "Usage: CREATE file");
    /* INFO and access requests only read or extend the catalog, so they answer
     * at once even while another request on the same file waits for storage. */
    int claim = strcmp(op, "INFO") && !is_inbox_command(op);
    const char *current = storage_key(path);
    char *key = claim ? claim_file(path) : current ? dupstr(current) : NULL;
    if (!key)
        return failure(E_NOT_FOUND, "File does not exist");
    q->v[1] = key;
    Msg reply = client_request(q, user);
    q->v[1] = path;
    if (claim)
        release_name(key);
    free(key);
    return reply;
}

/* Only NM fetches committed text and calls the local isolated worker. */
static void execute_file(sock_t socket, const char *peer, const Msg *q, const char *user) {
    Msg reply = {0};
    pthread_mutex_lock(&mu);
    char *key = q->n == 2 ? claim_file(q->v[1]) : NULL;
    Meta *file = key ? lookup(key) : NULL;
    if (q->n != 2) {
        reply = failure(E_PROTOCOL, "Usage: EXEC filename");
    } else if (!file) {
        reply = failure(E_NOT_FOUND, "File does not exist");
    } else if (!permission(file, user, 0)) {
        reply = failure(E_ACCESS, "Read permission required");
    } else {
        Msg request = control_msg("FETCH", file->name, user);
        reply = ss_call(map_get(&servers, file->server), &request);
        msg_free(&request);
        if (is_ok(&reply)) {
            if (reply.n != META_FIELDS + 2) {
                msg_free(&reply);
                reply = failure(E_PROTOCOL, "Incomplete storage response");
            } else {
                Meta *latest = xmalloc(sizeof(*latest));
                if (!read_file_meta(&reply, 1, latest)) {
                    free(latest);
                    msg_free(&reply);
                    reply = failure(E_PROTOCOL, "Invalid storage metadata");
                } else {
                    install_meta(latest, 1);
                    save_access_time();
                }
            }
        }
    }
    if (key)
        release_name(key);
    free(key);
    pthread_mutex_unlock(&mu);
    if (is_ok(&reply))
        isolated_exec(socket, reply.v[META_FIELDS + 1], peer, user);
    else
        log_send(socket, peer, user, "EXEC", "RESPONSE", &reply);
    msg_free(&reply);
}
typedef struct {
    sock_t socket;
    char peer[96];
    char client_ip[INET_ADDRSTRLEN];
    unsigned client_nm_port;
} Connection;

static int read_hello(Connection *c, const Msg *q) {
    struct in_addr ipv4;
    size_t port;
    if (q->n != 5 || strcmp(q->v[0], "HELLO") || !valid_user(q->v[1]) ||
        inet_pton(AF_INET, q->v[2], &ipv4) != 1 || !parse_index(q->v[3], &port) ||
        !port || port > 65535 || strcmp(q->v[4], "DEFERRED"))
        return 0;
    /* Keep the client-facing endpoint separate from the observed TCP peer.
     * Port forwarding and NAT can make the two views differ. */
    snprintf(c->client_ip, sizeof(c->client_ip), "%s", q->v[2]);
    c->client_nm_port = (unsigned)port;
    return 1;
}
static void *serve(void *arg) {
    Connection *c = arg;
    net_timeout(c->socket, 15);
    Msg q = {0}, r = {0};
    char *username = NULL;
    int joined = 0;
    if (!recv_request(c->socket, &q))
        goto done;
    if (q.n &&
        (!strcmp(q.v[0], "REGISTER") || !strcmp(q.v[0], "NAMESPACE") || !strcmp(q.v[0], "PING") ||
         !strcmp(q.v[0], "UPDATE") || !strcmp(q.v[0], "REP_VERIFY") ||
         !strcmp(q.v[0], "ACL_CHECK") || !strcmp(q.v[0], "COMMIT_BEGIN") ||
         !strcmp(q.v[0], "COMMIT_END"))) {
        const char *op = q.v[0];
        log_event(c->peer, "-", op, "REQUEST");
        pthread_mutex_lock(&mu);
        r = internal(&q);
        pthread_mutex_unlock(&mu);
        log_send(c->socket, c->peer, "-", op, "RESPONSE", &r);
        msg_free(&r);
        goto done;
    }
    int valid = read_hello(c, &q);
    if (valid) {
        char startup[96];
        snprintf(startup, sizeof(startup), "REQUEST client_ip=%s nm_port=%u ss_port=DEFERRED",
                 c->client_ip, c->client_nm_port);
        log_event(c->peer, q.v[1], "HELLO", startup);
    } else
        log_event(c->peer, "-", "HELLO", "REQUEST");
    if (!valid) {
        r = failure(E_PROTOCOL, "Start with HELLO username client-ip nm-port DEFERRED");
        log_send(c->socket, c->peer, "-", "HELLO", "RESPONSE", &r);
        msg_free(&r);
        goto done;
    }
    username = dupstr(q.v[1]);
    pthread_mutex_lock(&mu);
    User *u = map_get(&users, username);
    if (!u) {
        u = xmalloc(sizeof(*u));
        u->name = dupstr(username);
        map_put(&users, username, u);
        if (!save_catalog()) {
            map_remove(&users, username);
            free(u->name);
            free(u);
            u = NULL;
        }
    }
    if (u) {
        u->online++;
        joined = 1;
    }
    pthread_mutex_unlock(&mu);
    r = joined ? message(2, "OK", "Registered")
              : failure(E_IO, "Could not persist user registration");
    int sent = log_send(c->socket, c->peer, username, "HELLO", "RESPONSE", &r);
    msg_free(&r);
    msg_free(&q);
    if (!joined || !sent)
        goto done;
    net_timeout(c->socket, 3600);
    while (recv_request(c->socket, &q)) {
        const char *op = !q.n ? "EMPTY" : client_command(q.v[0]) ? q.v[0] : "UNKNOWN";
        log_event(c->peer, username, op, "REQUEST");
        int quit = !strcmp(op, "QUIT");
        if (quit) {
            r = q.n == 1 ? message(2, "OK", "Goodbye") : failure(E_PROTOCOL, "Usage: QUIT");
        } else if (!strcmp(op, "EXEC")) {
            execute_file(c->socket, c->peer, &q, username);
            msg_free(&q);
            continue;
        } else {
            pthread_mutex_lock(&mu);
            r = path_request(&q, username);
            pthread_mutex_unlock(&mu);
        }
        sent = log_send(c->socket, c->peer, username, op, "RESPONSE", &r);
        msg_free(&r);
        int closing = quit && q.n == 1;
        msg_free(&q);
        if (!sent || closing)
            break;
    }
done:
    msg_free(&q);
    if (username) {
        pthread_mutex_lock(&mu);
        User *u = map_get(&users, username);
        if (joined && u && u->online)
            u->online--;
        pthread_mutex_unlock(&mu);
        log_event(c->peer, username, "DISCONNECT", "CLOSED");
        free(username);
    }
    net_close(c->socket);
    free(c);
    return NULL;
}
int main(int argc, char **argv) {
    if (argc < 3 || argc > 5) {
        fprintf(stderr, "Usage: nameserver <port> <data-dir> [secret] [bind-host]\n");
        return 2;
    }
    const char *port = argv[1];
    data_dir = argv[2];
    secret = argc > 3 ? argv[3] : getenv("DOCSPP_CLUSTER_SECRET");
    if (!secret || !*secret) {
        fprintf(stderr, "Set DOCSPP_CLUSTER_SECRET or pass a nonempty cluster secret.\n");
        return 2;
    }
    const char *bind_host = argc > 4 ? argv[4] : "127.0.0.1";
    net_init();
    if (mkdir_one(data_dir) && errno != EEXIST) {
        perror(data_dir);
        return 2;
    }
    catalog_path = format("%s/catalog.db", data_dir);
    char *logpath = format("%s/nameserver.log", data_dir);
    log_open(logpath, "NM");
    free(logpath);
    load_catalog();
    sock_t listener = net_listen(bind_host, port);
    if (listener == BAD_SOCKET) {
        fprintf(stderr, "Cannot bind name server port\n");
        return 2;
    }
    log_event(bind_host, "-", "START", port);
    load_ledger();
    pthread_t replica_worker;
    if (pthread_create(&replica_worker, NULL, replicate, NULL)) {
        fprintf(stderr, "Could not start replication worker\n");
        return 2;
    }
    pthread_detach(replica_worker);
    pthread_t permit_worker;
    if (pthread_create(&permit_worker, NULL, reconcile_permits, NULL)) {
        fprintf(stderr, "Could not start commit reconciliation worker\n");
        return 2;
    }
    pthread_detach(permit_worker);
    for (;;) {
        struct sockaddr_in a;
#ifdef _WIN32
        int len = sizeof(a);
#else
        socklen_t len = sizeof(a);
#endif
        sock_t s = accept(listener, (struct sockaddr *)&a, &len);
        if (s == BAD_SOCKET) {
            pause_ms(100);
            continue;
        }
        net_low_latency(s);
        Connection *c = xmalloc(sizeof(*c));
        c->socket = s;
        char address[INET_ADDRSTRLEN];
        const char *ip = inet_ntop(AF_INET, &a.sin_addr, address, sizeof(address));
        snprintf(c->peer, sizeof(c->peer), "%s:%u", ip ? ip : "unknown",
                 (unsigned)ntohs(a.sin_port));
        pthread_t t;
        if (pthread_create(&t, NULL, serve, c)) {
            net_close(s);
            free(c);
        } else
            pthread_detach(t);
    }
    return 0;
}
