/* Included by the name server. Callers hold the NM mutex. A request is
 * addressed by (stable filename, requester); moving a file keeps its inbox. */
typedef struct AccessRequest {
    char *file;
    char *requester;
    char mode[2];
    struct AccessRequest *next;
} AccessRequest;

static AccessRequest *inbox;
static int save_catalog(void);
static const char *folder_display_name(const char *internal);

static AccessRequest **find_request(const char *file, const char *requester) {
    AccessRequest **slot = &inbox;
    while (*slot && (strcmp((*slot)->file, file) || strcmp((*slot)->requester, requester))) {
        slot = &(*slot)->next;
    }
    return slot;
}

static AccessRequest *allocate_request(const char *file, const char *requester, char mode) {
    AccessRequest *r = xmalloc(sizeof(*r));
    r->file = dupstr(file);
    r->requester = dupstr(requester);
    r->mode[0] = mode;
    return r;
}

static void free_request(AccessRequest *r) {
    free(r->file);
    free(r->requester);
    free(r);
}

static void forget_requests(const char *file) {
    AccessRequest **slot = &inbox;
    while (*slot) {
        AccessRequest *r = *slot;
        if (!strcmp(r->file, file)) {
            *slot = r->next;
            free_request(r);
        } else
            slot = &r->next;
    }
}

static void access_requests_save(Msg *snapshot) {
    for (AccessRequest *r = inbox; r; r = r->next) {
        msg_add(snapshot, "REQUEST");
        msg_add(snapshot, r->file);
        msg_add(snapshot, r->requester);
        msg_add(snapshot, r->mode);
    }
}

static int access_requests_restore(const Msg *snapshot, size_t *pos) {
    if (*pos >= snapshot->n || snapshot->n - *pos < 4 || strcmp(snapshot->v[*pos], "REQUEST"))
        return 0;
    const char *file = snapshot->v[*pos + 1];
    const char *requester = snapshot->v[*pos + 2];
    const char *mode = snapshot->v[*pos + 3];
    if (!map_get(&files, file) || !map_get(&users, requester) ||
        (strcmp(mode, "R") && strcmp(mode, "W")) || *find_request(file, requester))
        return 0;
    AccessRequest *r = allocate_request(file, requester, mode[0]);
    r->next = inbox;
    inbox = r;
    *pos += 4;
    return 1;
}

static int is_inbox_command(const char *op) {
    return !strcmp(op, "REQUESTS") || !strcmp(op, "REQUESTACCESS") || !strcmp(op, "APPROVE") ||
           !strcmp(op, "DENY");
}

typedef Msg (*AclDispatch)(const Msg *, const char *);
static Msg inbox_command(const Msg *q, const char *user, AclDispatch dispatch) {
    const char *op = q->v[0];
    int list = !strcmp(op, "REQUESTS");
    int ask = !strcmp(op, "REQUESTACCESS");
    if ((list && q->n > 2) || (!list && q->n != 3))
        return failure(
            E_PROTOCOL,
            "Use REQUESTS [file], REQUESTACCESS file R|W, APPROVE file user, or DENY file user");
    const char *name = q->n > 1 ? q->v[1] : NULL;
    Meta *m = name ? map_get(&files, name) : NULL;
    if (name && !m)
        return failure(E_NOT_FOUND, "File does not exist");
    if (!ask && m && strcmp(m->owner, user))
        return failure(E_ACCESS, "Only the owner manages requests");
    if (list) {
        Msg reply = message(1, "OK");
        for (AccessRequest *r = inbox; r; r = r->next) {
            if (name && strcmp(name, r->file))
                continue;
            Meta *record = map_get(&files, r->file);
            if (!record || strcmp(record->owner, user))
                continue;
            char *line = format("%s\t%s\t%s", folder_display_name(r->file), r->requester, r->mode);
            msg_add(&reply, line);
            free(line);
        }
        return reply;
    }
    const char *requester = ask ? user : q->v[2];
    AccessRequest **slot = find_request(name, requester);
    AccessRequest *r = *slot;
    if (ask) {
        const char *mode = q->v[2];
        if (strcmp(mode, "R") && strcmp(mode, "W"))
            return failure(E_PROTOCOL, "Access mode must be R or W");
        if (permission(m, user, *mode == 'W'))
            return failure("ALREADY_GRANTED", "User already has this access");
        if (r && r->mode[0] == *mode)
            return message(2, "OK", "Request already pending");
        char oldmode = r ? r->mode[0] : 0;
        if (!r)
            *slot = r = allocate_request(name, user, *mode);
        else
            r->mode[0] = *mode;
        if (!save_catalog()) {
            if (oldmode)
                r->mode[0] = oldmode;
            else {
                *slot = NULL;
                free_request(r);
            }
            return failure(E_IO, "Could not save access request");
        }
        return message(2, "OK", "Access request saved");
    }
    if (!r)
        return failure("NO_REQUEST", "No pending request for this user and file");
    if (!strcmp(op, "APPROVE") && !permission(m, requester, r->mode[0] == 'W')) {
        Msg grant = message(4, "ADDACCESS", name, requester, r->mode);
        Msg result = dispatch(&grant, user);
        msg_free(&grant);
        if (!is_ok(&result))
            return result;
        msg_free(&result);
    }
    *slot = r->next;
    if (!save_catalog()) {
        *slot = r;
        return failure(E_IO, "Could not close request; owner may retry");
    }
    free_request(r);
    return message(2, "OK", !strcmp(op, "APPROVE") ? "Request approved" : "Request denied");
}
