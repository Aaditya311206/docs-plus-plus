#ifndef DOCSPP_COMMON_H
#define DOCSPP_COMMON_H
#define _POSIX_C_SOURCE 200809L
#include <stdio.h>
#include <stdlib.h>
#include <stdint.h>
#include <string.h>
#include <stdarg.h>
#include <time.h>
#include <errno.h>
#include <ctype.h>
#include <limits.h>
#include <pthread.h>
#ifdef _WIN32
#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>
#include <bcrypt.h>
#include <direct.h>
#include <io.h>
typedef SOCKET sock_t;
#define BAD_SOCKET INVALID_SOCKET
#define mkdir_one(p) _mkdir(p)
#else
#include <unistd.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <netdb.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <arpa/inet.h>
#include <signal.h>
#include <fcntl.h>
typedef int sock_t;
#define BAD_SOCKET (-1)
#define mkdir_one(p) mkdir(p, 0700)
#endif

/* Shared error names are the wire-level error codes. */
#define E_NOT_FOUND "NOT_FOUND"
#define E_ACCESS "ACCESS_DENIED"
#define E_LOCKED "LOCKED"
#define E_INDEX "INVALID_INDEX"
#define E_OFFLINE "SERVER_UNAVAILABLE"
#define E_COMMIT_UNCONFIRMED "COMMIT_UNCONFIRMED"
#define E_PROTOCOL "BAD_REQUEST"
#define E_IO "IO_ERROR"
typedef struct {
    size_t n, cap;
    char **v;
} Msg;
void *xmalloc(size_t n);
void *xrealloc(void *p, size_t n);
char *dupstr(const char *s);
char *format(const char *fmt, ...);
char *concat(const char *a, const char *b);
void msg_add(Msg *m, const char *s);
void msg_free(Msg *m);
Msg message(size_t n, ...);
Msg failure(const char *code, const char *detail);
int is_ok(const Msg *m);
int msg_send(sock_t s, const Msg *m);
int msg_recv(sock_t s, Msg *m);
int recv_request(sock_t s, Msg *m);
int disk_save(const char *path, const Msg *m);
int disk_save_catalog(const char *path, const Msg *m);
int disk_load(const char *path, Msg *m);
void net_init(void);
sock_t net_connect(const char *host, const char *port);
sock_t net_listen(const char *host, const char *port);
void net_close(sock_t s);
void net_timeout(sock_t s, int seconds);
void net_low_latency(sock_t s);
void pause_ms(unsigned ms);
int rpc(const char *host, const char *port, const Msg *q, Msg *r);
void random_hex(char out[33]);
static inline int checkpoint_command(const char *op) {
    return !strcmp(op, "CHECKPOINT") || !strcmp(op, "REVERT") || !strcmp(op, "VIEWCHECKPOINT") ||
           !strcmp(op, "LISTCHECKPOINTS");
}
int valid_name(const char *s);
int ascii_text(const char *s);
int valid_user(const char *s);
int parse_index(const char *s, size_t *out);
char *word_insert(const char *draft, size_t index, const char *content);
int delimiter(char c);
static inline int word_separator(char c) { return c == 0x20; }
size_t word_count(const char *text);
void log_open(const char *path, const char *role);
void log_event(const char *peer, const char *user, const char *op, const char *status);
void log_request_id(char out[33]);
void log_restore_request_id(const char id[33]);
void log_result(const char *peer, const char *user, const char *op, const char *status,
                const char *result);
int log_send(sock_t s, const char *peer, const char *user, const char *op, const char *phase,
             const Msg *reply);

/* A hash table is used for file lookup. Keys belong to the table. */
typedef struct Entry {
    char *key;
    void *value;
    struct Entry *next;
} Entry;
typedef struct {
    Entry **bucket;
    size_t capacity, count;
} Map;
void *map_get(Map *map, const char *key);
void map_put(Map *map, const char *key, void *value);
void *map_remove(Map *map, const char *key);

/* Metadata is mirrored at NM; document text and undo live only at SS. */
#define META_FIELDS 11
typedef struct {
    char *name, *owner, *acl, *server;
    uint64_t bytes, words, created, modified, accessed, revision;
    char *last_user;
} Meta;
void meta_init(Meta *m, const char *name, const char *owner, const char *server);
void meta_free(Meta *m);
void meta_add(Msg *out, const Meta *m);
int meta_read(const Msg *in, size_t offset, Meta *m);
int permission(const Meta *m, const char *user, int write);
char *acl_set(const char *acl, const char *user, const char *right);
void meta_text(Meta *m, const char *text);

#endif
