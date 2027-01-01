#include "common.h"
#include <dirent.h>

typedef struct {
    uint64_t id;
    size_t start, len;
} Sentence;
typedef struct Txn {
    uint64_t sid;
    size_t start, len; /* Current byte span of this session's original sentence. */
    struct Txn *next;
} Txn;
typedef struct {
    Meta meta;
    char *text, *undo, *path;
    int has_undo;
    Msg checkpoints; /* Adjacent immutable tag and committed text pairs. */
    Sentence *sentences;
    size_t count;
    uint64_t next_id;
    Txn *locks;
} Document;
typedef struct Ticket {
    char token[33];
    char *name, *user, *op, *generation;
    time_t expires;
    uint64_t replica_revision;
    struct Ticket *next;
} Ticket;
static Map documents, active_commits;
static Ticket *tickets;
static pthread_mutex_t mu = PTHREAD_MUTEX_INITIALIZER;
static const char *nm_host, *nm_port, *server_id, *advertise, *control_port, *client_port,
    *data_dir, *secret;
static int registered;
/* A failed metadata update invalidates any concurrent heartbeat or inventory. */
static uint64_t registration_epoch;

static Meta meta_copy(const Meta *m) {
    Msg b = {0};
    meta_add(&b, m);
    Meta out;
    meta_read(&b, 0, &out);
    msg_free(&b);
    return out;
}
enum { SNAPSHOT_BASE = META_FIELDS + 4, SNAPSHOT_WORD_COUNT = 6 };

/* DOCSPP1 snapshots from earlier versions used isspace for their stored count. */
static size_t legacy_word_count(const char *text) {
    size_t count = 0;
    int in_word = 0;
    for (; *text; ++text) {
        int word = !isspace((unsigned char)*text);
        if (word && !in_word)
            ++count;
        in_word = word;
    }
    return count;
}

static int valid_snapshot_shape(const Msg *record) {
    if (record->n < SNAPSHOT_BASE || (record->n - SNAPSHOT_BASE) % 2 ||
        strcmp(record->v[0], "DOCSPP1") || !valid_name(record->v[1]) ||
        !valid_user(record->v[2]) || !valid_user(record->v[4]) || !valid_user(record->v[11]))
        return 0;
    size_t number[6];
    for (size_t i = 0; i < 6; ++i)
        if (!parse_index(record->v[5 + i], &number[i]))
            return 0;
    const char *text = record->v[1 + META_FIELDS], *undo_flag = record->v[2 + META_FIELDS];
    if (!number[5] || number[0] != strlen(text) ||
        (number[1] != word_count(text) && number[1] != legacy_word_count(text)) ||
        (strcmp(undo_flag, "0") && strcmp(undo_flag, "1")))
        return 0;
    for (size_t i = SNAPSHOT_BASE; i < record->n; i += 2)
        if (!valid_user(record->v[i]))
            return 0;
    return 1;
}

static void load_checkpoints(Document *doc, const Msg *record) {
    msg_free(&doc->checkpoints);
    for (size_t i = SNAPSHOT_BASE; i < record->n; ++i)
        msg_add(&doc->checkpoints, record->v[i]);
}

static Msg snapshot(Document *doc) {
    Msg record = message(1, "DOCSPP1");
    meta_add(&record, &doc->meta);
    msg_add(&record, doc->text);
    msg_add(&record, doc->has_undo ? "1" : "0");
    msg_add(&record, doc->undo);
    for (size_t i = 0; i < doc->checkpoints.n; ++i)
        msg_add(&record, doc->checkpoints.v[i]);
    return record;
}
/* One primary-side cursor per enrolled destination. A cursor pins the snapshot
 * being exported until the coordinator reports its successful installation.
 * All operations run under the storage mutex, without network I/O. */
enum { HISTORY_SLOTS = 64 };

static char *history_path(Document *d, uint64_t revision) {
    return format("%s.pending.%u", d->path, (unsigned)(revision % HISTORY_SLOTS));
}

/* Cursors only order the replay of older snapshots. If they cannot be trusted,
 * forget them and let every destination resume from the current snapshot. */
static Msg load_cursors(Document *d, uint64_t *floor) {
    Msg state = {0};
    char *path = format("%s.cursors", d->path);
    FILE *f = fopen(path, "rb");
    int ok = !f && errno == ENOENT;
    if (f) {
        fclose(f);
        ok = disk_load(path, &state) && !(state.n % 2);
    }
    free(path);
    *floor = d->meta.revision;
    for (size_t i = 0; ok && i < state.n; i += 2) {
        size_t next;
        ok = valid_user(state.v[i]) && parse_index(state.v[i + 1], &next) &&
             next && next <= d->meta.revision;
        if (ok && next < *floor)
            *floor = next;
    }
    if (!ok) {
        log_event("local", "-", "REPLICATION_CURSORS", "Reset; replicas resume from a current snapshot");
        msg_free(&state);
        *floor = d->meta.revision;
    }
    return state;
}

static int save_cursors(Document *d, const Msg *state) {
    char *path = format("%s.cursors", d->path);
    int ok = state->n ? disk_save_catalog(path, state) : !remove(path) || errno == ENOENT;
    free(path);
    return ok;
}

/* Delete the retained snapshots of revisions from <= n < to. */
static void drop_history(Document *d, uint64_t from, uint64_t to) {
    if (to > from + HISTORY_SLOTS)
        from = to - HISTORY_SLOTS;
    for (; from < to; ++from) {
        char *path = history_path(d, from);
        if (remove(path) && errno != ENOENT)
            log_event("local", "-", "REPLICATION_CLEANUP", E_IO);
        free(path);
    }
}

/* Replicas install whole snapshots, so one that falls out of the window loses
 * nothing by resuming from the current state. Waiting for it instead would let
 * a single absent replica stop every operation on a healthy primary. */
static int release_laggards(Document *d, Msg *state, uint64_t floor) {
    uint64_t oldest = d->meta.revision - HISTORY_SLOTS + 1, keep = d->meta.revision;
    for (size_t i = 0; i < state->n;) {
        size_t pinned = 0;
        parse_index(state->v[i + 1], &pinned);
        if (pinned >= oldest) {
            if (pinned < keep)
                keep = pinned;
            i += 2;
            continue;
        }
        log_event("local", "-", "REPLICATION_BACKLOG", "Replica will resume from a current snapshot");
        free(state->v[i]);
        free(state->v[i + 1]);
        state->n -= 2;
        state->v[i] = state->v[state->n];
        state->v[i + 1] = state->v[state->n + 1];
    }
    if (!save_cursors(d, state))
        return 0;
    drop_history(d, floor, keep);
    return 1;
}

/* The previous .doc is immutable because disk_save_catalog replaces by rename.
 * A failed replacement leaves the same revision available on a retry. */
static int retain_previous(Document *d) {
    if (d->meta.revision == 1)
        return 1;
    uint64_t floor;
    Msg state = load_cursors(d, &floor);
    int ok = d->meta.revision - floor < HISTORY_SLOTS || release_laggards(d, &state, floor);
    int enrolled = state.n != 0;
    msg_free(&state);
    if (!ok || !enrolled)
        return ok;
    char *path = history_path(d, d->meta.revision - 1);
    ok = !remove(path) || errno == ENOENT;
#ifdef _WIN32
    if (ok) ok = CreateHardLinkA(path, d->path, NULL) != 0;
#else
    if (ok) ok = link(d->path, path) == 0;
#endif
    free(path);
    return ok;
}

static void discard_history(Document *d) {
    Msg none = {0};
    if (!save_cursors(d, &none))
        log_event("local", "-", "REPLICATION_CLEANUP", E_IO);
    drop_history(d, 0, HISTORY_SLOTS);
}

static int save_document(Document *d) {
    if (!retain_previous(d))
        return 0;
    Msg m = snapshot(d);
    int ok = disk_save_catalog(d->path, &m);
    msg_free(&m);
    return ok;
}
static void parse_sentences(Document *d) {
    free(d->sentences);
    d->sentences = NULL;
    d->count = 0;
    size_t start = 0, n = strlen(d->text), cap = 0;
    for (size_t i = 0; i <= n; i++)
        if (i == n || delimiter(d->text[i])) {
            size_t end = i == n ? i : i + 1;
            if (end == start)
                continue;
            int nonspace = 0;
            for (size_t j = start; j < end; j++)
                if (!isspace((unsigned char)d->text[j])) {
                    nonspace = 1;
                    break;
                }
            if (!nonspace && d->count) {
                d->sentences[d->count - 1].len += end - start;
                start = end;
                continue;
            }
            if (nonspace) {
                if (d->count == cap) {
                    cap = cap ? cap * 2 : 8;
                    d->sentences = xrealloc(d->sentences, cap * sizeof(Sentence));
                }
                d->sentences[d->count++] = (Sentence){++d->next_id, start, end - start};
            }
            start = end;
        }
}
static void free_document(Document *d) {
    meta_free(&d->meta);
    free(d->text);
    free(d->undo);
    free(d->path);
    free(d->sentences);
    msg_free(&d->checkpoints);
    free(d);
}
/* Keeps the document when its file cannot be removed. */
static int remove_document(Document *d) {
    if (remove(d->path))
        return 0;
    discard_history(d);
    map_remove(&documents, d->meta.name);
    free_document(d);
    return 1;
}
static Document *document_from_snapshot(const char *path, const Msg *record) {
    Document *doc = xmalloc(sizeof(*doc));
    meta_read(record, 1, &doc->meta);
    doc->path = dupstr(path);
    doc->text = dupstr(record->v[1 + META_FIELDS]);
    doc->meta.words = word_count(doc->text);
    doc->has_undo = !strcmp(record->v[2 + META_FIELDS], "1");
    doc->undo = dupstr(record->v[3 + META_FIELDS]);
    load_checkpoints(doc, record);
    parse_sentences(doc);
    return doc;
}

static void load_documents(void) {
    DIR *dir = opendir(data_dir);
    if (!dir) {
        perror(data_dir);
        exit(2);
    }
    struct dirent *e;
    while ((e = readdir(dir))) {
        size_t n = strlen(e->d_name);
        if (n < 5 || strcmp(e->d_name + n - 4, ".doc"))
            continue;
        char *path = format("%s/%s", data_dir, e->d_name);
        Msg m = {0};
        if (!disk_load(path, &m) || !valid_snapshot_shape(&m)) {
            fprintf(stderr, "Corrupt document: %s (refusing startup)\n", path);
            exit(2);
        }
        Document *d = document_from_snapshot(path, &m);
        if (strcmp(d->meta.server, server_id) || map_get(&documents, d->meta.name)) {
            fprintf(stderr, "Server ID mismatch or duplicate filename in %s\n", path);
            exit(2);
        }
        free(path);
        map_put(&documents, d->meta.name, d);
        msg_free(&m);
    }
    closedir(dir);
}
static int notify_meta(const Msg *meta, int edit) {
    Msg q = message(3, "UPDATE", secret, server_id), r = {0};
    for (size_t i = 0; i < meta->n; i++)
        msg_add(&q, meta->v[i]);
    if (edit)
        msg_add(&q, "EDIT");
    int confirmed = rpc(nm_host, nm_port, &q, &r) && is_ok(&r);
    /* NOT_FOUND means the file was deleted while this update was on its way.
     * The registration is still valid and serves every other document. */
    int deleted = r.n > 1 && !strcmp(r.v[1], E_NOT_FOUND);
    if (!confirmed && !deleted) {
        pthread_mutex_lock(&mu);
        registered = 0;
        ++registration_epoch;
        pthread_mutex_unlock(&mu);
        log_event(nm_host, "-", "UPDATE", "NM unavailable; registration will retry");
    }
    msg_free(&q);
    msg_free(&r);
    return confirmed;
}
static Msg meta_response(Document *d) {
    Msg r = message(1, "OK");
    meta_add(&r, &d->meta);
    return r;
}
static int touch(Document *d, const char *user) {
    Meta old = meta_copy(&d->meta);
    d->meta.accessed = (uint64_t)time(NULL);
    d->meta.revision++;
    free(d->meta.last_user);
    d->meta.last_user = dupstr(user);
    if (!save_document(d)) {
        meta_free(&d->meta);
        d->meta = old;
        return 0;
    }
    meta_free(&old);
    return 1;
}
static void free_ticket(Ticket *t) {
    free(t->name);
    free(t->user);
    free(t->op);
    free(t->generation);
    free(t);
}
static void expire_tickets(void) {
    Ticket **p = &tickets;
    while (*p) {
        Ticket *t = *p;
        if (t->expires < time(NULL)) {
            *p = t->next;
            free_ticket(t);
        } else
            p = &t->next;
    }
}
/* The authenticated NM dispatch checks permissions before sending the request.
 * A checkpoint captures committed text even when a writer has a private draft. */
static Msg checkpoint_request(Document *doc, const Msg *q) {
    const char *op = q->v[2];
    int list = !strcmp(op, "LISTCHECKPOINTS");
    int create = !strcmp(op, "CHECKPOINT");
    int revert = !strcmp(op, "REVERT");
    if (q->n != (list ? 5u : 6u))
        return failure(E_PROTOCOL, "Incorrect checkpoint arguments");
    if (list) {
        Msg result = message(1, "OK");
        for (size_t i = 0; i < doc->checkpoints.n; i += 2)
            msg_add(&result, doc->checkpoints.v[i]);
        return result;
    }
    const char *tag = q->v[5];
    if (!valid_user(tag))
        return failure(E_PROTOCOL,
                       "Tag must be 1 to 64 letters, digits, dots, underscores or hyphens");
    size_t i = 0;
    while (i < doc->checkpoints.n && strcmp(doc->checkpoints.v[i], tag))
        i += 2;
    if (create) {
        if (i != doc->checkpoints.n)
            return failure("ALREADY_EXISTS", "Tag already exists");
        msg_add(&doc->checkpoints, tag);
        msg_add(&doc->checkpoints, doc->text);
        ++doc->meta.revision;
        if (!save_document(doc)) {
            --doc->meta.revision;
            free(doc->checkpoints.v[--doc->checkpoints.n]);
            free(doc->checkpoints.v[--doc->checkpoints.n]);
            return failure(E_IO, "Could not save checkpoint");
        }
        return meta_response(doc);
    }
    if (i == doc->checkpoints.n)
        return failure(E_NOT_FOUND, "Checkpoint does not exist");
    const char *saved = doc->checkpoints.v[i + 1];
    if (!revert)
        return message(2, "OK", saved);
    if (doc->locks)
        return failure(E_LOCKED, "Cannot revert while a sentence is being edited");
    if (!strcmp(saved, doc->text))
        return meta_response(doc);

    Meta before = meta_copy(&doc->meta);
    char *old_undo = doc->undo;
    int had_undo = doc->has_undo;
    doc->undo = doc->text;
    doc->text = dupstr(saved);
    doc->has_undo = 1;
    meta_text(&doc->meta, doc->text);
    if (!save_document(doc)) {
        free(doc->text);
        doc->text = doc->undo;
        doc->undo = old_undo;
        doc->has_undo = had_undo;
        meta_free(&doc->meta);
        doc->meta = before;
        return failure(E_IO, "Could not persist revert");
    }
    meta_free(&before);
    free(old_undo);
    parse_sentences(doc);
    return meta_response(doc);
}

#include "replica_storage.inc"

static int control_command(const char *op) {
    static const char *const commands[] = {
        "CREATE", "DELETE", "PREPARE", "UNDO", "FETCH", "COMMIT_STATUS",
        "REP_EXPORT", "REP_LOAD", "REP_DROP", "REP_PROBE", "REP_REPAIR", "REP_STORE", "REP_PREPARE"
    };
    for (size_t i = 0; i < sizeof(commands) / sizeof(*commands); ++i)
        if (!strcmp(op, commands[i]))
            return 1;
    return checkpoint_command(op);
}
static Msg control(const Msg *q) {
    if (q->n < 3 || strcmp(q->v[0], "CONTROL") || strcmp(q->v[1], secret))
        return failure(E_ACCESS, "Invalid storage control credentials");
    const char *op = q->v[2];
    if (!control_command(op))
        return failure(E_PROTOCOL, "Unknown control operation");
    if (!strcmp(op, "COMMIT_STATUS")) {
        if (q->n != 5 || strcmp(q->v[3], server_id))
            return failure(E_ACCESS, "Commit status requested from the wrong storage server");
        return message(2, "OK", map_get(&active_commits, q->v[4]) ? "ACTIVE" : "FINISHED");
    }
    Document *d = q->n > 3 ? map_get(&documents, q->v[3]) : NULL;
    if (!registered && strcmp(op, "REP_PROBE"))
        return failure(E_OFFLINE, "Waiting for name server to verify storage inventory");
    if (!strncmp(op, "REP_", 4))
        return replica_control(q);
    if (!strcmp(op, "CREATE")) {
        if (q->n != 5 || !valid_name(q->v[3]) || !valid_user(q->v[4]))
            return failure(E_PROTOCOL, "CREATE requires filename and owner");
        if (d) {
            /* The coordinator only creates names missing from its catalog. An
             * untouched file is left over from a create whose reply was lost. */
            if (d->meta.revision != 1 || *d->text || d->locks)
                return failure("ALREADY_EXISTS", "Filename already exists");
            if (!remove_document(d))
                return failure(E_IO, "Could not replace an unconfirmed document");
        }
        d = xmalloc(sizeof(*d));
        meta_init(&d->meta, q->v[3], q->v[4], server_id);
        d->text = dupstr("");
        d->undo = dupstr("");
        char id[33];
        random_hex(id);
        d->path = format("%s/%s.doc", data_dir, id);
        if (!save_document(d)) {
            free_document(d);
            return failure(E_IO, "Could not persist document");
        }
        map_put(&documents, d->meta.name, d);
        return meta_response(d);
    }
    if (!d)
        return failure(E_NOT_FOUND, "Document does not exist on this storage server");
    if (checkpoint_command(op))
        return checkpoint_request(d, q);
    if (!strcmp(op, "DELETE")) {
        if (q->n != 5 || strcmp(d->meta.owner, q->v[4]))
            return failure(E_ACCESS, "Only the owner may delete a file");
        if (d->locks)
            return failure(E_LOCKED, "A sentence is being edited");
        if (!remove_document(d))
            return failure(E_IO, "Could not remove document");
        return message(2, "OK", "Deleted");
    }
    if (!strcmp(op, "PREPARE")) {
        if (q->n != 6)
            return failure(E_PROTOCOL, "PREPARE requires filename, user, operation");
        if (strcmp(q->v[5], "READ") && strcmp(q->v[5], "WRITE") && strcmp(q->v[5], "STREAM"))
            return failure(E_PROTOCOL, "Invalid direct operation");
        expire_tickets();
        Ticket *t = xmalloc(sizeof(*t));
        random_hex(t->token);
        t->name = dupstr(d->meta.name);
        t->user = dupstr(q->v[4]);
        t->op = dupstr(q->v[5]);
        t->generation = dupstr(d->path);
        t->expires = time(NULL) + 30;
        t->next = tickets;
        tickets = t;
        return message(2, "OK", t->token);
    }
    if (!strcmp(op, "UNDO")) {
        if (q->n != 5)
            return failure(E_PROTOCOL, "UNDO requires filename and user");
        if (d->locks)
            return failure(E_LOCKED, "Cannot undo during an active edit");
        if (!d->has_undo)
            return failure("NO_UNDO", "No change to undo");
        Meta old = meta_copy(&d->meta);
        char *oldtext = d->text;
        d->text = d->undo;
        d->undo = oldtext;
        d->has_undo = 0;
        meta_text(&d->meta, d->text);
        if (!save_document(d)) {
            d->undo = d->text;
            d->text = oldtext;
            d->has_undo = 1;
            meta_free(&d->meta);
            d->meta = old;
            return failure(E_IO, "Could not persist undo");
        }
        meta_free(&old);
        parse_sentences(d);
        return meta_response(d);
    }
    if (!strcmp(op, "FETCH")) {
        if (q->n != 5)
            return failure(E_PROTOCOL, "FETCH requires filename and user");
        if (!touch(d, q->v[4]))
            log_event("local", q->v[4], "ACCESS_TIME", E_IO);
        Msg r = meta_response(d);
        msg_add(&r, d->text);
        return r;
    }
    return failure(E_PROTOCOL, "Unknown control operation");
}
static Msg acquire(const char *name, const char *index_text, Txn *txn, char **draft) {
    Document *doc = map_get(&documents, name);
    if (!doc)
        return failure(E_NOT_FOUND, "Document deleted");
    size_t index;
    if (!parse_index(index_text, &index) || index > doc->count)
        return failure(E_INDEX, "Sentence index out of range");

    size_t end = strlen(doc->text);
    Sentence target = {0, end, 0}; /* Virtual append slot. */
    if (index < doc->count) {
        target = doc->sentences[index];
    } else {
        size_t last = end;
        while (last && isspace((unsigned char)doc->text[last - 1]))
            --last;
        if (last && !delimiter(doc->text[last - 1]))
            return failure(E_INDEX, "Final sentence has no delimiter");
    }
    for (Txn *held = doc->locks; held; held = held->next) {
        int overlap =
            target.start < held->start + held->len && held->start < target.start + target.len;
        if (held->sid == target.id || overlap)
            return failure(E_LOCKED, "Sentence is already locked");
    }
    txn->sid = target.id;
    txn->start = target.start;
    txn->len = target.len;
    txn->next = doc->locks;
    doc->locks = txn;
    *draft = xmalloc(target.len + 1);
    memcpy(*draft, doc->text + target.start, target.len);
    return message(2, "OK", "Sentence locked; send INSERT index content, then ETIRW or ABORT");
}

/* Keep old IDs for unchanged delimiter-bounded sentences. Active edits also
 * retain their byte spans: an insertion can make the next existing sentence
 * start earlier without changing which bytes its editor was granted. */
static void restore_ids(Document *doc, const Sentence *old, size_t old_count, size_t start,
                        size_t end, size_t inserted, uint64_t edited_id) {
    size_t delta = inserted - (end - start);
    size_t j = 0;
    for (size_t i = 0; i < old_count; ++i) {
        Sentence before = old[i];
        size_t old_end = before.start + before.len;
        if (before.id == edited_id) {
            while (j < doc->count && doc->sentences[j].start + doc->sentences[j].len <= start)
                ++j;
            if (j < doc->count)
                doc->sentences[j++].id = edited_id;
            continue;
        }
        size_t expected_end = old_end + (before.start >= end ? delta : 0);
        while (j < doc->count && doc->sentences[j].start + doc->sentences[j].len < expected_end)
            ++j;
        if (j < doc->count && doc->sentences[j].start + doc->sentences[j].len == expected_end)
            doc->sentences[j++].id = before.id;
    }
}

static Msg commit(const char *name, Txn *txn, const char *draft, Msg *update) {
    Document *doc = map_get(&documents, name);
    if (!doc)
        return failure(E_NOT_FOUND, "Document deleted");

    size_t length = strlen(doc->text), draft_len = strlen(draft);
    size_t start = txn->start, end = start + txn->len;
    if (start > length || end < start || end > length)
        return failure("CONFLICT", "Original edit span is unavailable");
    if (draft_len == txn->len && !memcmp(draft, doc->text + start, draft_len))
        return message(2, "OK", "No changes");
    /* Inserting into an append slot starts a new sentence. An insertion
     * after an existing delimiter can also introduce a new word next to
     * the following sentence when the source had no separating space. */
    int gap = !txn->sid && start && draft_len && !word_separator(doc->text[start - 1]) &&
              !word_separator(draft[0]);
    int tail_gap = end < length && draft_len && !delimiter(draft[draft_len - 1]) &&
                   !word_separator(draft[draft_len - 1]) &&
                   !word_separator(doc->text[end]);
    size_t inserted = draft_len + (size_t)gap + (size_t)tail_gap;
    char *text = xmalloc(length - txn->len + inserted + 1);
    memcpy(text, doc->text, start);
    size_t cursor = start;
    if (gap)
        text[cursor++] = ' ';
    memcpy(text + cursor, draft, draft_len);
    cursor += draft_len;
    if (tail_gap)
        text[cursor++] = ' ';
    memcpy(text + cursor, doc->text + end, length - end + 1);

    Meta old_meta = meta_copy(&doc->meta);
    char *old_text = doc->text, *old_undo = doc->undo;
    int had_undo = doc->has_undo;
    doc->text = text;
    doc->undo = old_text;
    doc->has_undo = 1;
    meta_text(&doc->meta, text);
    if (!save_document(doc)) {
        doc->text = old_text;
        doc->undo = old_undo;
        doc->has_undo = had_undo;
        meta_free(&doc->meta);
        doc->meta = old_meta;
        free(text);
        return failure(E_IO, "Could not persist edit");
    }
    meta_free(&old_meta);
    free(old_undo);

    Sentence *old = doc->sentences;
    size_t old_count = doc->count;
    doc->sentences = NULL;
    parse_sentences(doc);
    restore_ids(doc, old, old_count, start, end, inserted, txn->sid);
    free(old);
    for (Txn *other = doc->locks; other; other = other->next) {
        if (other != txn && other->start >= end)
            other->start = other->start - txn->len + inserted;
    }
    meta_add(update, &doc->meta);
    return message(2, "OK", "Write committed");
}
static void release_lock(const char *name, Txn *txn) {
    Document *d = map_get(&documents, name);
    if (d) {
        Txn **p = &d->locks;
        while (*p) {
            if (*p == txn) {
                *p = txn->next;
                break;
            }
            p = &(*p)->next;
        }
    }
}
static Msg check_authorization(const Ticket *ticket, const char *mode, const char *commit_id) {
    Msg request = message(8, commit_id ? "COMMIT_BEGIN" : "ACL_CHECK", secret, server_id,
                          ticket->name, ticket->user, commit_id ? commit_id : mode,
                          advertise, control_port), reply = {0};
    if (!rpc(nm_host, nm_port, &request, &reply)) {
        msg_free(&reply);
        reply = failure(E_OFFLINE, "Current authorization could not be confirmed");
    }
    msg_free(&request);
    return reply;
}

static void end_commit(const char *id) {
    pthread_mutex_lock(&mu);
    map_remove(&active_commits, id);
    pthread_mutex_unlock(&mu);
    Msg request = message(4, "COMMIT_END", secret, server_id, id), reply = {0};
    if (!rpc(nm_host, nm_port, &request, &reply) || !is_ok(&reply))
        log_event(nm_host, "-", "COMMIT_END", "Name server will reconcile commit permit");
    msg_free(&reply);
    msg_free(&request);
}

static void direct(sock_t s, const char *peer, const Msg *q) {
    if (q->n < 2) {
        Msg r = failure(E_PROTOCOL, "DIRECT requires a ticket");
        log_event(peer, "-", "DIRECT", "REQUEST");
        log_send(s, peer, "-", "DIRECT", "RESPONSE", &r);
        msg_free(&r);
        return;
    }
    pthread_mutex_lock(&mu);
    expire_tickets();
    Ticket **p = &tickets, *t = NULL;
    while (*p) {
        if (!strcmp((*p)->token, q->v[1])) {
            t = *p;
            *p = t->next;
            break;
        }
        p = &(*p)->next;
    }
    if (!t) {
        pthread_mutex_unlock(&mu);
        Msg r = failure(E_ACCESS, "Ticket invalid, expired, or already used");
        log_event(peer, "-", "DIRECT", "REQUEST");
        log_send(s, peer, "-", "DIRECT", "RESPONSE", &r);
        msg_free(&r);
        return;
    }
    log_event(peer, t->user, t->op, "REQUEST");
    if (q->n != (!strcmp(t->op, "WRITE") ? 3u : 2u)) {
        pthread_mutex_unlock(&mu);
        Msg invalid = failure(E_PROTOCOL, "Incorrect arguments for direct operation");
        log_send(s, peer, t->user, t->op, "RESPONSE", &invalid);
        msg_free(&invalid);
        free_ticket(t);
        return;
    }
    if (t->replica_revision) {
        pthread_mutex_unlock(&mu);
        read_copy(s, peer, t);
        return;
    }
    pthread_mutex_unlock(&mu);
    Msg r = check_authorization(t, !strcmp(t->op, "WRITE") ? "W" : "R", NULL);
    if (!is_ok(&r)) {
        log_send(s, peer, t->user, t->op, "RESPONSE", &r);
        msg_free(&r);
        free_ticket(t);
        return;
    }
    msg_free(&r);
    pthread_mutex_lock(&mu);
    Document *d = map_get(&documents, t->name);
    Msg update = {0};
    char *text = NULL, *draft = NULL;
    Txn txn = {0};
    int locked = 0;
    if (!d || strcmp(d->path, t->generation))
        r = failure(E_ACCESS, "This ticket belongs to an earlier document");
    else if (!strcmp(t->op, "WRITE")) {
        r = acquire(t->name, q->v[2], &txn, &draft);
        locked = is_ok(&r);
    } else {
        /* A full or read-only disk must not make saved documents unreadable. */
        if (touch(d, t->user))
            meta_add(&update, &d->meta);
        else
            log_event(peer, t->user, "ACCESS_TIME", E_IO);
        text = dupstr(d->text);
        r = message(2, "OK", t->op);
    }
    pthread_mutex_unlock(&mu);
    if (update.n) {
        notify_meta(&update, 0);
        msg_free(&update);
    }
    int sent = log_send(s, peer, t->user, t->op, is_ok(&r) ? "ACK" : "RESPONSE", &r);
    msg_free(&r);
    if (locked) {
        net_timeout(s, 60);
        char write_id[33];
        log_request_id(write_id);
        int acknowledged = sent, finished = 0;
        Msg edit = {0};
        while (sent && recv_request(s, &edit)) {
            const char *operation = edit.n ? edit.v[0] : "";
            if (strcmp(operation, "INSERT") && strcmp(operation, "ETIRW") && strcmp(operation, "ABORT"))
                operation = "INVALID_EDIT";
            log_event(peer, t->user, operation, "REQUEST");
            int committing = edit.n == 1 && !strcmp(edit.v[0], "ETIRW");
            int inserting = edit.n == 3 && !strcmp(edit.v[0], "INSERT");
            int done = committing;
            char commit_id[33] = "";
            if (committing) {
                /* Publish the active ID before asking NM. An NM status probe
                 * cannot report FINISHED while this write can still happen. */
                random_hex(commit_id);
                pthread_mutex_lock(&mu);
                map_put(&active_commits, commit_id, (void *)1);
                pthread_mutex_unlock(&mu);
            }
            if (committing || inserting)
                r = check_authorization(t, "W", committing ? commit_id : NULL);
            pthread_mutex_lock(&mu);
            if ((committing || inserting) && !is_ok(&r)) {
                done = 1;
            } else if (committing) {
                msg_free(&r);
                r = commit(t->name, &txn, draft, &update);
            } else if (edit.n == 1 && !strcmp(edit.v[0], "ABORT")) {
                r = message(2, "OK", "Edit discarded");
                done = 1;
            } else if (inserting) {
                msg_free(&r);
                size_t idx;
                const char *content = edit.v[2];
                char *next = NULL;
                int ascii = ascii_text(content);
                if (ascii && parse_index(edit.v[1], &idx))
                    next = word_insert(draft, idx, content);
                if (!ascii)
                    r = failure(E_PROTOCOL, "Insert content must be ASCII");
                else if (!next)
                    r = failure(E_INDEX, "Invalid word index");
                else {
                    free(draft);
                    draft = next;
                    r = message(2, "OK", draft);
                }
            } else
                r = failure(E_PROTOCOL, "Expected INSERT index content, ETIRW, or ABORT");
            if (done)
                release_lock(t->name, &txn);
            pthread_mutex_unlock(&mu);
            if (update.n) {
                if (!notify_meta(&update, 1)) {
                    msg_free(&r);
                    r = failure(E_COMMIT_UNCONFIRMED, "Edit saved on storage. The name server has "
                                "not confirmed it. Check READ or INFO before retrying.");
                }
                msg_free(&update);
            }
            if (*commit_id)
                end_commit(commit_id);
            sent = log_send(s, peer, t->user, operation, "RESPONSE", &r);
            msg_free(&r);
            msg_free(&edit);
            if (done) {
                finished = sent;
                break;
            }
        }
        msg_free(&edit);
        pthread_mutex_lock(&mu);
        release_lock(t->name, &txn);
        pthread_mutex_unlock(&mu);
        log_restore_request_id(write_id);
        if (acknowledged)
            log_event(peer, t->user, t->op, finished ? "CLOSED" : "INTERRUPTED");
    } else if (text && sent) {
        if (!strcmp(t->op, "STREAM")) {
            char *word = text;
            while (*word) {
                while (word_separator(*word))
                    word++;
                if (!*word)
                    break;
                char *end = word;
                while (*end && !word_separator(*end))
                    end++;
                char saved = *end;
                *end = 0;
                r = check_authorization(t, "R", NULL);
                pthread_mutex_lock(&mu);
                d = map_get(&documents, t->name);
                int same_file = d && !strcmp(d->path, t->generation);
                pthread_mutex_unlock(&mu);
                if (!is_ok(&r) || !same_file) {
                    if (is_ok(&r)) {
                        msg_free(&r);
                        r = failure(E_ACCESS, "File changed during stream");
                    }
                    log_send(s, peer, t->user, t->op, "RESPONSE", &r);
                    msg_free(&r);
                    goto finish;
                }
                msg_free(&r);
                r = message(2, "WORD", word);
                int ok = log_send(s, peer, t->user, t->op, "FRAME", &r);
                msg_free(&r);
                if (!ok)
                    goto finish;
                pause_ms(100);
                if (!saved)
                    break;
                word = end + 1;
            }
        } else {
            size_t len = strlen(text);
            for (size_t i = 0; i < len; i += 65536) {
                size_t n = len - i > 65536 ? 65536 : len - i;
                char saved = text[i + n];
                text[i + n] = 0;
                r = message(2, "DATA", text + i);
                int ok = log_send(s, peer, t->user, t->op, "FRAME", &r);
                msg_free(&r);
                text[i + n] = saved;
                if (!ok)
                    goto finish;
            }
        }
        r = message(1, "STOP");
        log_send(s, peer, t->user, t->op, "RESPONSE", &r);
        msg_free(&r);
    }
finish:
    free(text);
    free(draft);
    free_ticket(t);
}
typedef struct {
    sock_t socket;
    int control;
    char peer[96];
} Connection;

static const char *log_control_request(const char *peer, const Msg *q) {
    const char *op = "INVALID_CONTROL", *user = "-";
    if (q->n >= 3 && !strcmp(q->v[0], "CONTROL") && !strcmp(q->v[1], secret)) {
        if (control_command(q->v[2]))
            op = q->v[2];
        if (!strcmp(op, "REP_PREPARE") && q->n == 8)
            user = q->v[6];
        else if (q->n >= 5 && strcmp(op, "INVALID_CONTROL") && strcmp(op, "COMMIT_STATUS") &&
                 strncmp(op, "REP_", 4))
            user = q->v[4];
    }
    log_event(peer, user, op, "REQUEST");
    return op;
}

static void *serve(void *arg) {
    Connection *c = arg;
    net_timeout(c->socket, 15);
    Msg q = {0};
    if (recv_request(c->socket, &q)) {
        if (c->control) {
            const char *op = log_control_request(c->peer, &q);
            pthread_mutex_lock(&mu);
            Msg r = control(&q);
            pthread_mutex_unlock(&mu);
            log_send(c->socket, c->peer, "-", op, "RESPONSE", &r);
            msg_free(&r);
        } else if (q.n && !strcmp(q.v[0], "DIRECT")) {
            direct(c->socket, c->peer, &q);
        } else {
            log_event(c->peer, "-", "INVALID_DIRECT", "REQUEST");
            Msg r = failure(E_PROTOCOL, "Expected DIRECT");
            log_send(c->socket, c->peer, "-", "INVALID_DIRECT", "RESPONSE", &r);
            msg_free(&r);
        }
        msg_free(&q);
    }
    net_close(c->socket);
    free(c);
    return NULL;
}
typedef struct {
    sock_t socket;
    int control;
} Listener;
static void *accept_loop(void *arg) {
    Listener *l = arg;
    for (;;) {
        struct sockaddr_in a;
#ifdef _WIN32
        int len = sizeof(a);
#else
        socklen_t len = sizeof(a);
#endif
        sock_t s = accept(l->socket, (struct sockaddr *)&a, &len);
        if (s == BAD_SOCKET) {
            pause_ms(100);
            continue;
        }
        net_low_latency(s);
        Connection *c = xmalloc(sizeof(*c));
        c->socket = s;
        c->control = l->control;
        char address[INET_ADDRSTRLEN];
        const char *ip = inet_ntop(AF_INET, &a.sin_addr, address, sizeof(address));
        snprintf(c->peer, sizeof(c->peer), "%s:%u", ip ? ip : "unknown", (unsigned)ntohs(a.sin_port));
        pthread_t t;
        if (pthread_create(&t, NULL, serve, c)) {
            net_close(s);
            free(c);
        } else
            pthread_detach(t);
    }
    return NULL;
}
/* Each store keeps a durable copy of the logical directory tree. Only NM
 * assigns names. A recovered store always downloads the coordinator's tree. */
static void sync_folder_manifest(void) {
    static char installed[33];
    Msg q = message(4, "NAMESPACE", secret, server_id, installed), r = {0};
    if (rpc(nm_host, nm_port, &q, &r) && is_ok(&r) && r.n >= 2 && strlen(r.v[1]) == 32) {
        char *path = format("%s/namespace.idx", data_dir);
        if (disk_save(path, &r))
            memcpy(installed, r.v[1], 33);
        free(path);
    }
    msg_free(&q);
    msg_free(&r);
}
static void *registration_loop(void *unused) {
    (void)unused;
    for (;;) {
        pthread_mutex_lock(&mu);
        expire_tickets();
        int full = !registered;
        uint64_t epoch = registration_epoch;
        Msg q = full ? message(7, "REGISTER", secret, server_id, advertise, control_port,
                               client_port, "DOCSPP2")
                     : message(3, "PING", secret, server_id);
        if (full)
            for (size_t b = 0; b < documents.capacity; b++)
                for (Entry *e = documents.bucket[b]; e; e = e->next)
                    meta_add(&q, &((Document *)e->value)->meta);
        pthread_mutex_unlock(&mu);
        Msg r = {0};
        int ok = rpc(nm_host, nm_port, &q, &r) && is_ok(&r);
        pthread_mutex_lock(&mu);
        int superseded = epoch != registration_epoch;
        if (full && ok && !superseded) {
            ok = r.n >= 2 && !(r.n % 2);
            for (size_t i = 2; ok && i < r.n; i += 2) {
                Document *doc = map_get(&documents, r.v[i]);
                ok = doc && valid_user(r.v[i + 1]);
                if (ok && !enroll(doc, r.v[i + 1]))
                    log_event("local", "-", "REPLICATION_CURSORS", E_IO);
            }
        }
        registered = ok && !superseded;
        pthread_mutex_unlock(&mu);
        if (ok && !superseded)
            sync_folder_manifest();
        if (full || !ok || superseded)
            log_event(nm_host, "-", full ? "REGISTER" : "PING",
                      superseded ? "inventory changed; retrying" :
                      ok ? "ACK" : (r.n > 1 ? r.v[1] : "NM unavailable"));
        msg_free(&q);
        msg_free(&r);
        pause_ms(2000);
    }
    return NULL;
}
int main(int argc, char **argv) {
    if (argc < 8 || argc > 10) {
        fprintf(stderr, "Usage: storage <nm-host> <nm-port> <server-id> <control-port> "
                        "<client-port> <data-dir> <advertise-host> [secret] [bind-host]\n");
        return 2;
    }
    nm_host = argv[1];
    nm_port = argv[2];
    server_id = argv[3];
    control_port = argv[4];
    client_port = argv[5];
    data_dir = argv[6];
    advertise = argv[7];
    secret = argc > 8 ? argv[8] : getenv("DOCSPP_CLUSTER_SECRET");
    if (!secret || !*secret) {
        fprintf(stderr, "Set DOCSPP_CLUSTER_SECRET or supply the shared secret argument\n");
        return 2;
    }
    const char *bind_host = argc > 9 ? argv[9] : "127.0.0.1";
    if (!valid_user(server_id)) {
        fprintf(stderr, "Invalid server ID\n");
        return 2;
    }
    net_init();
    if (mkdir_one(data_dir) && errno != EEXIST) {
        perror(data_dir);
        return 2;
    }
    char *logpath = format("%s/storage.log", data_dir);
    log_open(logpath, "SS");
    free(logpath);
    load_documents();
    Listener control_l = {net_listen(bind_host, control_port), 1},
             client_l = {net_listen(bind_host, client_port), 0};
    if (control_l.socket == BAD_SOCKET || client_l.socket == BAD_SOCKET) {
        fprintf(stderr, "Cannot bind storage ports\n");
        if (control_l.socket != BAD_SOCKET) net_close(control_l.socket);
        if (client_l.socket != BAD_SOCKET) net_close(client_l.socket);
        return 2;
    }
    log_event(bind_host, "-", "START", server_id);
    pthread_t t, u;
    if (pthread_create(&t, NULL, accept_loop, &control_l) ||
        pthread_create(&u, NULL, registration_loop, NULL)) {
        fprintf(stderr, "Could not start storage control or registration thread\n");
        return 2;
    }
    accept_loop(&client_l);
    return 0;
}
