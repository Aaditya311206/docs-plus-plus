#include "common.h"

/* A worker handles one request at a time. Forwarded RPCs carry its trace ID. */
static _Thread_local char request_id[33];
static _Thread_local char request_user[65];

void *xmalloc(size_t n) {
    void *p = calloc(1, n ? n : 1);
    if (!p) {
        perror("allocation");
        exit(2);
    }
    return p;
}
void *xrealloc(void *p, size_t n) {
    p = realloc(p, n ? n : 1);
    if (!p) {
        perror("allocation");
        exit(2);
    }
    return p;
}
char *dupstr(const char *s) {
    size_t n = strlen(s) + 1;
    char *p = xmalloc(n);
    memcpy(p, s, n);
    return p;
}
char *format(const char *fmt, ...) {
    va_list a, b;
    va_start(a, fmt);
    va_copy(b, a);
    int n = vsnprintf(NULL, 0, fmt, a);
    va_end(a);
    if (n < 0) {
        va_end(b);
        return dupstr("");
    }
    char *s = xmalloc((size_t)n + 1);
    vsnprintf(s, (size_t)n + 1, fmt, b);
    va_end(b);
    return s;
}
char *concat(const char *a, const char *b) {
    size_t n = strlen(a), k = strlen(b);
    char *s = xmalloc(n + k + 1);
    memcpy(s, a, n);
    memcpy(s + n, b, k + 1);
    return s;
}
void msg_add(Msg *m, const char *s) {
    if (m->n == m->cap) {
        m->cap = m->cap ? m->cap * 2 : 8;
        m->v = xrealloc(m->v, m->cap * sizeof(char *));
    }
    m->v[m->n++] = dupstr(s);
}
Msg message(size_t n, ...) {
    Msg m = {0};
    va_list a;
    va_start(a, n);
    for (size_t i = 0; i < n; i++)
        msg_add(&m, va_arg(a, const char *));
    va_end(a);
    return m;
}
void msg_free(Msg *m) {
    for (size_t i = 0; i < m->n; i++)
        free(m->v[i]);
    free(m->v);
    memset(m, 0, sizeof(*m));
}
Msg failure(const char *code, const char *detail) { return message(3, "ERR", code, detail); }
int is_ok(const Msg *m) { return m->n && !strcmp(m->v[0], "OK"); }
static int transfer(sock_t s, void *buf, size_t n, int sending) {
    char *p = buf;
    while (n) {
        int k = (int)(n > INT_MAX ? INT_MAX : n);
        int r = sending ? send(s, p, k, 0) : recv(s, p, k, 0);
        if (r < 0) {
#ifdef _WIN32
            if (WSAGetLastError() == WSAEINTR)
#else
            if (errno == EINTR)
#endif
                continue;
        }
        if (r <= 0)
            return 0;
        p += r;
        n -= (size_t)r;
    }
    return 1;
}
static void u64_encode(unsigned char p[8], uint64_t n) {
    for (int i = 7; i >= 0; i--) {
        p[i] = (unsigned char)(n & 255);
        n >>= 8;
    }
}
static uint64_t u64_decode(const unsigned char p[8]) {
    uint64_t n = 0;
    for (int i = 0; i < 8; i++)
        n = (n << 8) | p[i];
    return n;
}
/* A frame is many small fields. Sending each one separately makes Nagle hold
 * the tail until the peer's delayed ACK, which costs about 40 ms per message. */
typedef struct {
    sock_t socket;
    size_t used;
    unsigned char data[16384];
} SendBuffer;

static int buffer_flush(SendBuffer *b) {
    int ok = transfer(b->socket, b->data, b->used, 1);
    b->used = 0;
    return ok;
}

static int buffer_add(SendBuffer *b, const void *data, size_t n) {
    if (n > sizeof(b->data) - b->used && !buffer_flush(b))
        return 0;
    if (n > sizeof(b->data))
        return transfer(b->socket, (void *)data, n, 1);
    memcpy(b->data + b->used, data, n);
    b->used += n;
    return 1;
}

int msg_send(sock_t s, const Msg *m) {
    SendBuffer out;
    unsigned char p[8];
    out.socket = s;
    out.used = 0;
    u64_encode(p, (uint64_t)m->n);
    if (!buffer_add(&out, p, 8))
        return 0;
    for (size_t i = 0; i < m->n; i++) {
        size_t n = strlen(m->v[i]);
        u64_encode(p, n);
        if (!buffer_add(&out, p, 8) || !buffer_add(&out, m->v[i], n))
            return 0;
    }
    return buffer_flush(&out);
}
typedef int (*ReadExact)(void *, void *, size_t);

static int read_socket(void *source, void *data, size_t n) {
    return transfer(*(sock_t *)source, data, n, 0);
}

static int read_disk(void *source, void *data, size_t n) {
    return fread(data, 1, n, (FILE *)source) == n;
}

/* Disk and network use the same framing. Allocate in proportion to bytes
 * received, and transfer each finished field directly into its message. */
static int decode_message(void *source, ReadExact read_exact, Msg *m) {
    unsigned char header[8];
    char *field = NULL;
    memset(m, 0, sizeof(*m));
    if (!read_exact(source, header, sizeof(header)))
        return 0;
    uint64_t count = u64_decode(header);
    if (count > SIZE_MAX / sizeof(char *))
        return 0;
    while (m->n < count) {
        if (!read_exact(source, header, sizeof(header)))
            goto bad;
        uint64_t encoded = u64_decode(header);
        if (encoded > SIZE_MAX - 1)
            goto bad;
        size_t length = (size_t)encoded, used = 0, capacity = 0;
        do {
            size_t chunk = length - used;
            if (chunk > 65536)
                chunk = 65536;
            size_t needed = used + chunk + 1;
            if (capacity < needed) {
                size_t grown = capacity <= SIZE_MAX / 2 ? capacity * 2 : needed;
                capacity = grown > needed ? grown : needed;
                if (capacity > length + 1)
                    capacity = length + 1;
                char *next = realloc(field, capacity);
                if (!next)
                    goto bad;
                field = next;
            }
            if (chunk && (!read_exact(source, field + used, chunk) ||
                          memchr(field + used, 0, chunk)))
                goto bad;
            used += chunk;
        } while (used < length);
        field[length] = 0;
        if (m->n == m->cap) {
            size_t next = m->cap ? m->cap : 4;
            if (next <= (size_t)count / 2)
                next *= 2;
            else
                next = (size_t)count;
            char **fields = realloc(m->v, next * sizeof(*fields));
            if (!fields)
                goto bad;
            m->v = fields;
            m->cap = next;
        }
        m->v[m->n++] = field;
        field = NULL;
    }
    return 1;
bad:
    free(field);
    msg_free(m);
    return 0;
}

int msg_recv(sock_t s, Msg *m) {
    return decode_message(&s, read_socket, m);
}
int recv_request(sock_t s, Msg *m) {
    if (!msg_recv(s, m))
        return 0;
    request_user[0] = 0;
    if (m->n >= 3 && !strcmp(m->v[0], "TRACE") && strlen(m->v[1]) == 32 &&
        strspn(m->v[1], "0123456789abcdef") == 32) {
        memcpy(request_id, m->v[1], 33);
        free(m->v[0]);
        free(m->v[1]);
        m->n -= 2;
        memmove(m->v, m->v + 2, m->n * sizeof(*m->v));
    } else
        random_hex(request_id);
    return 1;
}
static int save_snapshot(const char *path, const Msg *m, int strict) {
#ifdef _WIN32
    (void)strict;
#endif
    char *tmp = format("%s.tmp", path);
    FILE *f = fopen(tmp, "wb");
    if (!f) {
        free(tmp);
        return 0;
    }
    unsigned char p[8];
    int ok = 1;
    u64_encode(p, m->n);
    ok = fwrite(p, 1, 8, f) == 8;
    for (size_t i = 0; ok && i < m->n; i++) {
        size_t n = strlen(m->v[i]);
        u64_encode(p, n);
        ok = fwrite(p, 1, 8, f) == 8 && fwrite(m->v[i], 1, n, f) == n;
    }
    if (fflush(f))
        ok = 0;
#ifdef _WIN32
    if (ok && _commit(_fileno(f)))
        ok = 0;
#else
    if (ok && fsync(fileno(f)))
        ok = 0;
#endif
    if (fclose(f))
        ok = 0;
#ifdef _WIN32
    if (ok)
        ok = MoveFileExA(tmp, path, MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH) != 0;
#else
    if (ok)
        ok = rename(tmp, path) == 0;
    if (ok) {
        char *parent = dupstr(path);
        char *slash = strrchr(parent, '/');
        if (slash == parent)
            parent[1] = 0;
        else if (slash)
            *slash = 0;
        else
            strcpy(parent, ".");
        int fd = open(parent, O_RDONLY);
        if (fd < 0 || fsync(fd)) {
            perror("Snapshot replaced; directory sync failed");
            /* The previous catalog can no longer be restored in memory with
             * certainty. Do not acknowledge or issue more authorizations. */
            if (strict)
                exit(2);
        }
        if (fd >= 0)
            close(fd);
        free(parent);
    }
#endif
    if (!ok)
        remove(tmp);
    free(tmp);
    return ok;
}
int disk_save(const char *path, const Msg *m) { return save_snapshot(path, m, 0); }
int disk_save_catalog(const char *path, const Msg *m) { return save_snapshot(path, m, 1); }

int disk_load(const char *path, Msg *m) {
    memset(m, 0, sizeof(*m));
    FILE *f = fopen(path, "rb");
    if (!f)
        return 0;
    int ok = decode_message(f, read_disk, m) && fgetc(f) == EOF && !ferror(f);
    if (fclose(f))
        ok = 0;
    if (!ok)
        msg_free(m);
    return ok;
}
void net_init(void) {
#ifdef _WIN32
    WSADATA d;
    if (WSAStartup(MAKEWORD(2, 2), &d)) {
        fprintf(stderr, "WSAStartup failed\n");
        exit(2);
    }
#else
    signal(SIGPIPE, SIG_IGN);
#endif
}
void net_close(sock_t s) {
#ifdef _WIN32
    closesocket(s);
#else
    close(s);
#endif
}
void net_timeout(sock_t s, int seconds) {
#ifdef _WIN32
    DWORD t = (DWORD)seconds * 1000;
    setsockopt(s, SOL_SOCKET, SO_RCVTIMEO, (const char *)&t, sizeof(t));
    setsockopt(s, SOL_SOCKET, SO_SNDTIMEO, (const char *)&t, sizeof(t));
#else
    struct timeval t = {seconds, 0};
    setsockopt(s, SOL_SOCKET, SO_RCVTIMEO, &t, sizeof(t));
    setsockopt(s, SOL_SOCKET, SO_SNDTIMEO, &t, sizeof(t));
#endif
}
/* Frames larger than the send buffer still end in a short segment. */
void net_low_latency(sock_t s) {
    int yes = 1;
    setsockopt(s, IPPROTO_TCP, TCP_NODELAY, (const char *)&yes, sizeof(yes));
}
sock_t net_connect(const char *host, const char *port) {
    struct addrinfo hint = {0}, *res = NULL, *p;
    hint.ai_family = AF_INET;
    hint.ai_socktype = SOCK_STREAM;
    if (getaddrinfo(host, port, &hint, &res))
        return BAD_SOCKET;
    sock_t s = BAD_SOCKET;
    for (p = res; p; p = p->ai_next) {
        s = socket(p->ai_family, p->ai_socktype, p->ai_protocol);
        if (s == BAD_SOCKET)
            continue;
        net_timeout(s, 10);
        net_low_latency(s);
        if (!connect(s, p->ai_addr, (int)p->ai_addrlen))
            break;
        net_close(s);
        s = BAD_SOCKET;
    }
    freeaddrinfo(res);
    return s;
}
sock_t net_listen(const char *host, const char *port) {
    struct addrinfo hint = {0}, *res = NULL, *p;
    hint.ai_family = AF_INET;
    hint.ai_socktype = SOCK_STREAM;
    hint.ai_flags = AI_PASSIVE;
    if (getaddrinfo(host, port, &hint, &res))
        return BAD_SOCKET;
    sock_t s = BAD_SOCKET;
    for (p = res; p; p = p->ai_next) {
        s = socket(p->ai_family, p->ai_socktype, p->ai_protocol);
        if (s == BAD_SOCKET)
            continue;
        int yes = 1;
#ifdef _WIN32
        /* Winsock's REUSEADDR allows two listeners to claim the same endpoint. */
        int bind_option = SO_EXCLUSIVEADDRUSE;
#else
        int bind_option = SO_REUSEADDR;
#endif
        if (setsockopt(s, SOL_SOCKET, bind_option, (const char *)&yes, sizeof(yes))) {
            net_close(s);
            s = BAD_SOCKET;
            continue;
        }
        if (!bind(s, p->ai_addr, (int)p->ai_addrlen) && !listen(s, 128))
            break;
        net_close(s);
        s = BAD_SOCKET;
    }
    freeaddrinfo(res);
    return s;
}
int rpc(const char *host, const char *port, const Msg *q, Msg *r) {
    memset(r, 0, sizeof(*r));
    sock_t s = net_connect(host, port);
    if (s == BAD_SOCKET)
        return 0;
    char id[33];
    if (*request_id)
        memcpy(id, request_id, sizeof(id));
    else
        random_hex(id);
    /* The wrapper borrows payload fields, including large inventory messages. */
    Msg traced = {0};
    traced.n = q->n + 2;
    traced.v = xmalloc(traced.n * sizeof(*traced.v));
    traced.v[0] = "TRACE";
    traced.v[1] = id;
    memcpy(traced.v + 2, q->v, q->n * sizeof(*q->v));
    int ok = msg_send(s, &traced) && msg_recv(s, r);
    free(traced.v);
    net_close(s);
    return ok;
}
void pause_ms(unsigned ms) {
#ifdef _WIN32
    Sleep(ms);
#else
    struct timespec t = {(time_t)(ms / 1000), (long)(ms % 1000) * 1000000L};
    while (nanosleep(&t, &t) && errno == EINTR) {
    }
#endif
}
void random_hex(char out[33]) {
    unsigned char b[16];
#ifdef _WIN32
    if (BCryptGenRandom(NULL, b, sizeof(b), BCRYPT_USE_SYSTEM_PREFERRED_RNG)) {
        fprintf(stderr, "random source failed\n");
        exit(2);
    }
#else
    FILE *f = fopen("/dev/urandom", "rb");
    if (!f || fread(b, 1, sizeof(b), f) != sizeof(b)) {
        fprintf(stderr, "random source failed\n");
        exit(2);
    }
    fclose(f);
#endif
    for (int i = 0; i < 16; i++)
        sprintf(out + 2 * i, "%02x", b[i]);
    out[32] = 0;
}
int valid_name(const char *s) {
    size_t n = strlen(s);
    if (!n || n > 255 || !strcmp(s, ".") || !strcmp(s, ".."))
        return 0;
    for (; *s; s++)
        if ((unsigned char)*s < 32 || (unsigned char)*s > 126 || *s == '/' || *s == '\\')
            return 0;
    return 1;
}
int valid_user(const char *s) {
    size_t n = strlen(s);
    if (!n || n > 64)
        return 0;
    for (; *s; s++)
        if (!isalnum((unsigned char)*s) && *s != '_' && *s != '-' && *s != '.')
            return 0;
    return 1;
}
int parse_index(const char *s, size_t *out) {
    if (!*s)
        return 0;
    size_t n = 0;
    for (; *s; s++) {
        if (*s < '0' || *s > '9' || n > (SIZE_MAX - (size_t)(*s - '0')) / 10)
            return 0;
        n = n * 10 + (size_t)(*s - '0');
    }
    *out = n;
    return 1;
}
int delimiter(char c) { return c == '.' || c == '!' || c == '?'; }
size_t word_count(const char *s) {
    size_t n = 0;
    int in = 0;
    for (; *s; s++) {
        if (word_separator(*s))
            in = 0;
        else if (!in) {
            n++;
            in = 1;
        }
    }
    return n;
}
int ascii_text(const char *s) {
    for (const unsigned char *p = (const unsigned char *)s; *p; ++p)
        if (*p > 127)
            return 0;
    return 1;
}

/* Edits insert before zero-based word positions in the first draft sentence.
 * The remainder is kept, so delimiter-containing insertions stay transactional. */
char *word_insert(const char *draft, size_t index, const char *content) {
    if (!ascii_text(content))
        return NULL;

    /* Keep original bytes, including inter-word runs and the other fragments.
     * Insert immediately before the next word, after its original indentation. */
    size_t end = 0;
    while (draft[end] && !delimiter(draft[end]))
        ++end;
    if (draft[end])
        ++end;
    size_t count = 0, pos = 0, offset = end;
    while (pos < end) {
        while (pos < end && word_separator(draft[pos]))
            ++pos;
        if (pos == end)
            break;
        if (count == index)
            offset = pos;
        ++count;
        while (pos < end && !word_separator(draft[pos]))
            ++pos;
    }
    if (index > count && index - count > 1)
        return NULL;
    size_t added = strlen(content), length = strlen(draft);
    if (!added)
        return dupstr(draft);
    if (added > SIZE_MAX - 3 || length > SIZE_MAX - added - 3)
        return NULL;

    int left_space =
        offset && !word_separator(draft[offset - 1]) && !word_separator(content[0]);
    int right_space = draft[offset] && !word_separator(draft[offset]) &&
                      !word_separator(content[added - 1]);
    char *result = xmalloc(length + added + 3);
    memcpy(result, draft, offset);
    size_t dest = offset;
    if (left_space)
        result[dest++] = ' ';
    memcpy(result + dest, content, added);
    dest += added;
    if (right_space)
        result[dest++] = ' ';
    memcpy(result + dest, draft + offset, length - offset + 1);
    return result;
}
static FILE *log_file;
static const char *log_role;
static pthread_mutex_t log_mu = PTHREAD_MUTEX_INITIALIZER;
void log_open(const char *path, const char *role) {
    log_file = fopen(path, "a");
    log_role = role;
    if (!log_file) {
        perror(path);
        exit(2);
    }
}
static void log_field(char *dest, size_t size, const char *value) {
    size_t i = 0;
    while (i + 1 < size && value[i]) {
        unsigned char c = (unsigned char)value[i];
        dest[i++] = c >= 32 && c < 127 ? (char)c : '?';
    }
    dest[i] = 0;
}

void log_event(const char *peer, const char *user, const char *op, const char *status) {
    if (!*request_id)
        random_hex(request_id);
    if (strcmp(user, "-") && valid_user(user))
        snprintf(request_user, sizeof(request_user), "%s", user);
    char clean_op[64], clean_status[160], clean_peer[128];
    log_field(clean_op, sizeof(clean_op), op);
    log_field(clean_status, sizeof(clean_status), status);
    log_field(clean_peer, sizeof(clean_peer), peer);
    const char *actor = *request_user ? request_user : "-";
    pthread_mutex_lock(&log_mu);
    time_t now = time(NULL);
    struct tm t;
#ifdef _WIN32
    localtime_s(&t, &now);
#else
    localtime_r(&now, &t);
#endif
    char stamp[32];
    strftime(stamp, sizeof(stamp), "%Y-%m-%dT%H:%M:%S%z", &t);
    fprintf(log_file, "%s role=%s request_id=%s peer=%s user=%s op=%s status=%s\n", stamp, log_role,
            request_id, clean_peer, actor, clean_op, clean_status);
    fflush(log_file);
    printf("%s %s request_id=%s peer=%s user=%s %s %s\n", stamp, log_role, request_id, clean_peer, actor,
           clean_op, clean_status);
    fflush(stdout);
    pthread_mutex_unlock(&log_mu);
}
void log_request_id(char out[33]) { memcpy(out, request_id, 33); }
void log_restore_request_id(const char id[33]) { memcpy(request_id, id, 33); }

void log_result(const char *peer, const char *user, const char *op, const char *status,
                const char *result) {
    char detail[160];
    snprintf(detail, sizeof(detail), "%s result=%s", status, result);
    log_event(peer, user, op, detail);
}

int log_send(sock_t s, const char *peer, const char *user, const char *op, const char *phase,
             const Msg *reply) {
    const char *result = reply->n ? reply->v[0] : "EMPTY";
    if (!strcmp(result, "ERR") && reply->n > 1)
        result = reply->v[1];
    else if (!strcmp(result, "STOP") && reply->n == 3)
        result = reply->v[2]; /* EXEC termination reason, never output text. */
    int sent = msg_send(s, reply);
    log_result(peer, user, op, sent ? phase : "SEND_FAILED", result);
    return sent;
}
static uint64_t hash_key(const char *s) {
    uint64_t h = 14695981039346656037ULL;
    while (*s) {
        h ^= (unsigned char)*s++;
        h *= 1099511628211ULL;
    }
    return h;
}
void *map_get(Map *m, const char *key) {
    if (!m->capacity)
        return NULL;
    for (Entry *e = m->bucket[hash_key(key) % m->capacity]; e; e = e->next)
        if (!strcmp(e->key, key))
            return e->value;
    return NULL;
}
static void map_grow(Map *m) {
    size_t capacity = m->capacity ? m->capacity * 2 : 64;
    Entry **next = xmalloc(capacity * sizeof(Entry *));
    for (size_t b = 0; b < m->capacity; b++) {
        Entry *e = m->bucket[b];
        while (e) {
            Entry *after = e->next;
            size_t slot = (size_t)(hash_key(e->key) % capacity);
            e->next = next[slot];
            next[slot] = e;
            e = after;
        }
    }
    free(m->bucket);
    m->bucket = next;
    m->capacity = capacity;
}
void map_put(Map *m, const char *key, void *value) {
    if (!m->capacity || m->count >= m->capacity * 3 / 4)
        map_grow(m);
    size_t b = (size_t)(hash_key(key) % m->capacity);
    for (Entry *e = m->bucket[b]; e; e = e->next)
        if (!strcmp(e->key, key)) {
            e->value = value;
            return;
        }
    Entry *e = xmalloc(sizeof(*e));
    e->key = dupstr(key);
    e->value = value;
    e->next = m->bucket[b];
    m->bucket[b] = e;
    m->count++;
}
void *map_remove(Map *m, const char *key) {
    if (!m->capacity)
        return NULL;
    size_t b = (size_t)(hash_key(key) % m->capacity);
    Entry **p = &m->bucket[b];
    while (*p) {
        Entry *e = *p;
        if (!strcmp(e->key, key)) {
            void *v = e->value;
            *p = e->next;
            free(e->key);
            free(e);
            m->count--;
            return v;
        }
        p = &e->next;
    }
    return NULL;
}
void meta_init(Meta *m, const char *name, const char *owner, const char *server) {
    memset(m, 0, sizeof(*m));
    m->name = dupstr(name);
    m->owner = dupstr(owner);
    m->acl = dupstr("");
    m->server = dupstr(server);
    m->last_user = dupstr(owner);
    m->created = m->modified = m->accessed = (uint64_t)time(NULL);
    m->revision = 1;
}
void meta_free(Meta *m) {
    free(m->name);
    free(m->owner);
    free(m->acl);
    free(m->server);
    free(m->last_user);
    memset(m, 0, sizeof(*m));
}
void meta_add(Msg *out, const Meta *m) {
    msg_add(out, m->name);
    msg_add(out, m->owner);
    msg_add(out, m->acl);
    msg_add(out, m->server);
    uint64_t nums[] = {m->bytes, m->words, m->created, m->modified, m->accessed, m->revision};
    for (int i = 0; i < 6; i++) {
        char number[32];
        snprintf(number, sizeof(number), "%llu", (unsigned long long)nums[i]);
        msg_add(out, number);
    }
    msg_add(out, m->last_user);
}
int meta_read(const Msg *in, size_t o, Meta *m) {
    if (in->n < o + META_FIELDS)
        return 0;
    memset(m, 0, sizeof(*m));
    m->name = dupstr(in->v[o]);
    m->owner = dupstr(in->v[o + 1]);
    m->acl = dupstr(in->v[o + 2]);
    m->server = dupstr(in->v[o + 3]);
    uint64_t *nums[] = {&m->bytes,    &m->words,    &m->created,
                        &m->modified, &m->accessed, &m->revision};
    for (int i = 0; i < 6; i++)
        *nums[i] = strtoull(in->v[o + 4 + i], NULL, 10);
    m->last_user = dupstr(in->v[o + 10]);
    return 1;
}
int permission(const Meta *m, const char *user, int write) {
    if (!strcmp(m->owner, user))
        return 1;
    char *prefix = format("%s:", user);
    size_t n = strlen(prefix);
    const char *p = m->acl;
    int found = 0;
    while (*p) {
        if (!strncmp(p, prefix, n) && (p[n] == 'W' || (!write && p[n] == 'R'))) {
            found = 1;
            break;
        }
        const char *q = strchr(p, '\n');
        if (!q)
            break;
        p = q + 1;
    }
    free(prefix);
    return found;
}
char *acl_set(const char *acl, const char *user, const char *right) {
    char *out = dupstr(""), *prefix = format("%s:", user);
    size_t n = strlen(prefix);
    const char *p = acl;
    while (*p) {
        const char *q = strchr(p, '\n');
        size_t k = q ? (size_t)(q - p) + 1 : strlen(p);
        if (strncmp(p, prefix, n)) {
            size_t old = strlen(out);
            out = xrealloc(out, old + k + 1);
            memcpy(out + old, p, k);
            out[old + k] = 0;
        }
        p += k;
    }
    if (*right) {
        char *next = format("%s%s:%s\n", out, user, right);
        free(out);
        out = next;
    }
    free(prefix);
    return out;
}
void meta_text(Meta *m, const char *text) {
    m->bytes = strlen(text);
    m->words = word_count(text);
    m->modified = (uint64_t)time(NULL);
    m->revision++;
}
