#include "common.h"
#ifdef _WIN32
#include <fcntl.h>
#endif

static int batch;
static int command_failed;

/* Keep interactive sessions usable after a rejected command. A batch caller
 * still needs a failing exit status if any earlier command failed. */
static void client_error(const char *format, ...) {
    command_failed = 1;
    va_list args;
    va_start(args, format);
    vfprintf(stderr, format, args);
    va_end(args);
}

static char *read_line(void) {
    size_t n = 0, cap = 128;
    char *s = xmalloc(cap);
    int c;
    while ((c = getchar()) != EOF && c != '\n') {
        if (n + 1 == cap) {
            cap *= 2;
            s = xrealloc(s, cap);
        }
        s[n++] = (char)c;
    }
    if (c == '\n' && n && s[n-1] == '\r') --n;
    if (!n && c == EOF) {
        free(s);
        return NULL;
    }
    s[n] = 0;
    return s;
}
static Msg tokens(const char *line) {
    Msg m = {0};
    while (*line) {
        while (isspace((unsigned char)*line))
            line++;
        if (!*line)
            break;
        char *word = xmalloc(strlen(line) + 1);
        size_t n = 0;
        char quote = 0;
        while (*line && (quote || !isspace((unsigned char)*line))) {
            char c = *line++;
            if (c == '\\' && (*line == '"' || *line == '\'' || *line == '\\'))
                word[n++] = *line++;
            else if (quote) {
                if (c == quote)
                    quote = 0;
                else
                    word[n++] = c;
            } else if (c == '"' || c == '\'')
                quote = c;
            else
                word[n++] = c;
        }
        if (quote) {
            client_error("Unclosed quote\n");
            free(word);
            msg_free(&m);
            return m;
        }
        word[n] = 0;
        msg_add(&m, word);
        free(word);
    }
    return m;
}
static void print_response(const Msg *r) {
    if (!r->n) {
        client_error("Empty response\n");
        return;
    }
    if (!strcmp(r->v[0], "ERR")) {
        client_error("ERROR [%s]: %s\n", r->n > 1 ? r->v[1] : "UNKNOWN",
                r->n > 2 ? r->v[2] : "");
        return;
    }
    for (size_t i = 1; i < r->n; i++) {
        fputs(r->v[i], stdout);
        size_t n = strlen(r->v[i]);
        if (!n || r->v[i][n - 1] != '\n')
            putchar('\n');
    }
    fflush(stdout);
}
static void help(void) {
    puts("VIEW [-a|-l|-al]                    List documents\n"
         "CREATE <filename>                   Create an empty file\n"
         "READ <filename>                     Read the complete file\n"
         "WRITE <filename> <sentence-index>    Begin a sentence transaction\n"
         "  <word-index> <literal content>     Insert words (quotes are preserved)\n"
         "  <word-index> <<TAG                 Enter literal lines through a line containing TAG\n"
         "  ETIRW                             Commit all insertions together\n"
         "  ABORT                             Discard the transaction\n"
         "UNDO <filename>                     Undo the latest committed change\n"
         "INFO <filename>                     Metadata and permissions\n"
         "DELETE <filename>                   Delete an owned file\n"
         "STREAM <filename>                   One word every 0.1 seconds\n"
         "LIST                                List registered usernames\n"
         "ADDACCESS -R|-W <filename> <user>     Owner grants read or read/write\n"
         "REMACCESS <filename> <user>          Owner revokes access\n"
         "REQUESTACCESS <filename> R|W        Ask the owner for access\n"
         "CREATEFOLDER <path>                 Create a folder under an existing parent\n"
         "VIEWFOLDER <path or />              List child folders and accessible files\n"
         "MOVE <file> <folder or />           Move an owned file\n"
         "REQUESTS [filename]                 List pending requests for owned files\n"
         "APPROVE|DENY <filename> <user>      Decide a pending request\n"
         "EXEC <filename>                     Execute its shell commands on NM\n"
         "CHECKPOINT <filename> <tag>          Save committed text under a unique tag\n"
         "VIEWCHECKPOINT <filename> <tag>      Read a checkpoint\n"
         "LISTCHECKPOINTS <filename>           List saved tags\n"
         "REVERT <filename> <tag>              Restore a checkpoint (undoable)\n"
         "STATS                               Lookup cache statistics\n"
         "QUIT                                Disconnect\n"
         "Use quotes around filenames containing spaces. Sentence indices start at 0.\n"
         "Word positions start at 0; position N appends to N words. N+1 also appends.\n"
         "An empty file has sentence slot 0; a terminated file has a final append slot.");
}
static char *multiline_text(const char *tag) {
    size_t used = 0, capacity = 128;
    char *value = xmalloc(capacity);
    if (!batch)
        printf("Enter text; finish with %s on its own line.\n", tag);
    for (;;) {
        char *line = read_line();
        if (!line) {
            free(value);
            return NULL;
        }
        if (!strcmp(line, tag)) {
            free(line);
            value[used] = '\0';
            return value;
        }
        size_t length = strlen(line);
        if (length > SIZE_MAX - used - 2) {
            free(line);
            free(value);
            return NULL;
        }
        size_t required = used + length + 2;
        if (required > capacity) {
            capacity = required <= SIZE_MAX / 2 ? required * 2 : required;
            value = xrealloc(value, capacity);
        }
        memcpy(value + used, line, length);
        used += length;
        value[used++] = '\n';
        free(line);
    }
}

/* Read one line of edit mode. ETIRW, ABORT and end of input finish the edit.
 * Returns 0 for a line that is none of those and has no content. */
static int read_edit(Msg *q, int *done) {
    char *line = read_line();
    *done = 0;
    if (!line) {
        if (batch) client_error("Incomplete edit: input ended before ETIRW; changes discarded\n");
        *q = message(1, "ABORT");
        *done = 1;
        return 1;
    }
    char *content = line;
    while (*content && !isspace((unsigned char)*content))
        content++;
    if (!strcmp(line, "ETIRW") || !strcmp(line, "ABORT")) {
        *q = message(1, line);
        *done = 1;
    } else if (!*content) {
        client_error("Expected: <word-index> <content>, ETIRW, or ABORT\n");
        free(line);
        return 0;
    } else {
        *content++ = 0;
        if (!strncmp(content, "<<", 2) && valid_user(content + 2)) {
            char *value = multiline_text(content + 2);
            if (value) {
                *q = message(3, "INSERT", line, value);
                free(value);
            } else {
                if (batch) client_error("Incomplete multiline input; changes discarded\n");
                *q = message(1, "ABORT");
                *done = 1;
            }
        } else
            *q = message(3, "INSERT", line, content);
    }
    free(line);
    return 1;
}

/* A batch script cannot react when its WRITE is refused. The lines up to ETIRW
 * are still document text. Running them as commands could delete other files. */
static void skip_edit(void) {
    client_error("Edit text for the failed WRITE was discarded\n");
    for (int done = 0; !done;) {
        Msg ignored = {0};
        read_edit(&ignored, &done);
        msg_free(&ignored);
    }
}

/* Returns 1 once the input for this edit has been read to its end. */
static int edit_file(sock_t s) {
    int done = 0, open = 1;
    while (open && !done) {
        if (!batch) {
            fputs("edit> ", stdout);
            fflush(stdout);
        }
        Msg q = {0}, r = {0};
        if (!read_edit(&q, &done))
            continue;
        if (msg_send(s, &q) && msg_recv(s, &r)) {
            print_response(&r);
            /* Storage keeps an edit open only when it rejects an argument. */
            open = r.n < 2 || strcmp(r.v[0], "ERR") || !strcmp(r.v[1], E_INDEX) ||
                   !strcmp(r.v[1], E_PROTOCOL);
            if (!open && !done)
                client_error("Edit closed; uncommitted changes were discarded\n");
        } else {
            client_error("ERROR [CONNECTION_LOST]: edit connection lost; check READ before "
                         "retrying a commit\n");
            open = 0;
        }
        msg_free(&q);
        msg_free(&r);
    }
    return done;
}

/* For WRITE, returns 1 if the edit text that follows the command was read. */
static int direct_file(const Msg *route, const Msg *command) {
    int writing = !strcmp(command->v[0], "WRITE");
    int stream = !strcmp(command->v[0], "STREAM");
    if (route->n != 4 || command->n != (writing ? 3u : 2u) ||
        (!writing && !stream && strcmp(command->v[0], "READ"))) {
        client_error("Invalid storage route\n");
        return 0;
    }
    sock_t s = net_connect(route->v[1], route->v[2]);
    if (s == BAD_SOCKET) {
        client_error("ERROR [SERVER_UNAVAILABLE]: cannot connect to storage server\n");
        return 0;
    }
    int edited = 0;
    net_timeout(s, 120);
    Msg q = message(2, "DIRECT", route->v[3]), r = {0};
    if (writing)
        msg_add(&q, command->v[2]);
    if (!msg_send(s, &q) || !msg_recv(s, &r)) {
        client_error("ERROR [CONNECTION_LOST]: storage server disconnected\n");
        goto done;
    }
    msg_free(&q);
    if (!is_ok(&r)) {
        print_response(&r);
        goto done;
    }
    if (writing) {
        print_response(&r);
        msg_free(&r);
        edited = edit_file(s);
        goto done;
    }
    msg_free(&r);
    int stopped = 0;
    int last_byte = -1, output_failed = 0;
    while (msg_recv(s, &r)) {
        if (r.n == 1 && !strcmp(r.v[0], "STOP")) {
            stopped = 1;
            msg_free(&r);
            break;
        }
        if (r.n == 2 && !strcmp(r.v[0], stream ? "WORD" : "DATA")) {
            size_t length = strlen(r.v[1]);
            if (length) last_byte = (unsigned char)r.v[1][length-1];
            if (fwrite(r.v[1], 1, length, stdout) != length ||
                (stream && putchar(' ') == EOF) || fflush(stdout) == EOF) {
                client_error("Could not write document to stdout\n");
                output_failed = 1;
                break;
            }
        } else {
            if (r.n && !strcmp(r.v[0], "ERR"))
                print_response(&r);
            else
                client_error("Unexpected storage transfer frame\n");
            stopped = 1;
            break;
        }
        msg_free(&r);
    }
    if (stream || (!batch && last_byte != '\n')) putchar('\n');
    if (!stopped && !output_failed)
        client_error("ERROR [CONNECTION_LOST]: storage server disconnected before STOP; "
                        "transfer incomplete\n");
done:
    msg_free(&q);
    msg_free(&r);
    net_close(s);
    return edited;
}
static int hex_value(char c) {
    if (c >= '0' && c <= '9')
        return c - '0';
    if (c >= 'a' && c <= 'f')
        return c - 'a' + 10;
    return -1;
}
static int write_chunk(char *hex, FILE *stream) {
    size_t n = strlen(hex);
    if (n % 2)
        return 0;
    for (size_t i = 0; i < n; i += 2) {
        int high = hex_value(hex[i]), low = hex_value(hex[i + 1]);
        if (high < 0 || low < 0)
            return 0;
        hex[i / 2] = (char)((high << 4) | low);
    }
    return fwrite(hex, 1, n / 2, stream) == n / 2 && !fflush(stream);
}
static void exec_output(sock_t s, Msg *r) {
    if (!is_ok(r)) {
        print_response(r);
        return;
    }
    msg_free(r);
    while (msg_recv(s, r)) {
        if (r->n == 3 && !strcmp(r->v[0], "STOP")) {
            if (strcmp(r->v[1], "0")) command_failed = 1;
            fprintf(stderr, "Shell exit status: %s (%s)\n", r->v[1], r->v[2]);
            return;
        }
        FILE *channel = NULL;
        if (r->n == 2 && !strcmp(r->v[0], "STDOUT"))
            channel = stdout;
        if (r->n == 2 && !strcmp(r->v[0], "STDERR"))
            channel = stderr;
        if (!channel || !write_chunk(r->v[1], channel)) {
            client_error(
                    "ERROR [BAD_REQUEST]: invalid execution output or local output failure\n");
        }
        msg_free(r);
    }
    client_error("ERROR [CONNECTION_LOST]: name server disconnected during execution\n");
}
/* True for a WRITE line even if its arguments cannot be parsed. */
static int starts_edit(const char *line) {
    const char *expected = "WRITE";
    while (isspace((unsigned char)*line))
        line++;
    for (; *expected; expected++, line++)
        if (toupper((unsigned char)*line) != *expected)
            return 0;
    return !*line || isspace((unsigned char)*line);
}
int main(int argc, char **argv) {
    if (argc < 3 || argc > 5 || (argc == 5 && strcmp(argv[4], "--batch"))) {
        client_error("Usage: client <nm-host> <nm-port> [username] [--batch]\n");
        return 2;
    }
    batch = argc == 5 && !strcmp(argv[4], "--batch");
#ifdef _WIN32
    if (batch) {
        _setmode(_fileno(stdout), _O_BINARY);
        _setmode(_fileno(stderr), _O_BINARY);
    }
#endif
    char *user = NULL;
    if (argc > 3)
        user = dupstr(argv[3]);
    else {
        fputs("Username: ", stdout);
        fflush(stdout);
        user = read_line();
    }
    if (!user || !valid_user(user)) {
        client_error("Invalid username\n");
        free(user);
        return 2;
    }
    net_init();
    sock_t s = net_connect(argv[1], argv[2]);
    if (s == BAD_SOCKET) {
        client_error("Cannot connect to name server\n");
        free(user);
        return 1;
    }
    net_timeout(s, 3600);
    struct sockaddr_in local = {0}, remote = {0};
#ifdef _WIN32
    int local_len = sizeof(local), remote_len = sizeof(remote);
#else
    socklen_t local_len = sizeof(local), remote_len = sizeof(remote);
#endif
    char client_ip[INET_ADDRSTRLEN], nm_port[6];
    if (getsockname(s, (struct sockaddr *)&local, &local_len) ||
        getpeername(s, (struct sockaddr *)&remote, &remote_len) ||
        !inet_ntop(AF_INET, &local.sin_addr, client_ip, sizeof(client_ip))) {
        client_error("Cannot determine registration endpoints\n");
        free(user);
        net_close(s);
        return 1;
    }
    snprintf(nm_port, sizeof(nm_port), "%u", (unsigned)ntohs(remote.sin_port));
    Msg q = message(5, "HELLO", user, client_ip, nm_port, "DEFERRED"), r = {0};
    free(user);
    if (!msg_send(s, &q) || !msg_recv(s, &r)) {
        client_error("Registration failed\n");
        msg_free(&q);
        net_close(s);
        return 1;
    }
    msg_free(&q);
    if (!is_ok(&r)) {
        print_response(&r);
        msg_free(&r);
        net_close(s);
        return 1;
    }
    msg_free(&r);
    if (!batch)
        puts("Connected to Docs++. Type HELP for commands.");
    for (;;) {
        if (!batch) {
            fputs("docs++> ", stdout);
            fflush(stdout);
        }
        char *line = read_line();
        if (!line)
            break;
        q = tokens(line);
        int unparsed_edit = !q.n && starts_edit(line);
        free(line);
        if (!q.n) {
            if (batch && unparsed_edit)
                skip_edit();
            continue;
        }
        for (char *p = q.v[0]; *p; p++)
            *p = (char)toupper((unsigned char)*p);
        if (!strcmp(q.v[0], "HELP")) {
            if (q.n == 1)
                help();
            else
                client_error("Usage: HELP\n");
            msg_free(&q);
            continue;
        }
        if (!strcmp(q.v[0], "ADDACCESS") && q.n == 4 &&
            (!strcmp(q.v[1], "-R") || !strcmp(q.v[1], "-W"))) {
            Msg canonical = message(4, "ADDACCESS", q.v[2], q.v[3], q.v[1] + 1);
            msg_free(&q);
            q = canonical;
        }
        if (!msg_send(s, &q) || !msg_recv(s, &r)) {
            client_error("ERROR [CONNECTION_LOST]: name server disconnected\n");
            msg_free(&q);
            break;
        }
        int edited = 0;
        if (r.n && !strcmp(r.v[0], "ROUTE"))
            edited = direct_file(&r, &q);
        else if (!strcmp(q.v[0], "EXEC"))
            exec_output(s, &r);
        else
            print_response(&r);
        if (batch && !edited && !strcmp(q.v[0], "WRITE"))
            skip_edit();
        int quit = q.n == 1 && !strcmp(q.v[0], "QUIT") && is_ok(&r);
        msg_free(&q);
        msg_free(&r);
        if (quit)
            break;
    }
    msg_free(&r);
    net_close(s);
    return batch && command_failed ? 1 : 0;
}
