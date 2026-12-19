/* Exercise the real NM selector without RPCs. Count comparisons instead of
 * timing the scheduler, filesystem, or loopback network. */
#include "../src/common.h"
#include <assert.h>

static size_t comparisons;
static int counted_compare(const char *a, const char *b) {
    if (!strncmp(a, "test-", 5))
        comparisons++;
    return strcmp(a, b);
}

#define strcmp counted_compare
#define main nameserver_main
#include "../src/nameserver.c"
#undef main
#undef strcmp

static void add_file(size_t i) {
    char name[32];
    snprintf(name, sizeof(name), "test-%zu", i);
    Meta *file = xmalloc(sizeof(*file));
    meta_init(file, name, "alice", "a");
    install_meta(file, 0);
}

int main(int argc, char **argv) {
    assert(argc == 2);
    catalog_path = argv[1];
    secret = "local-test";
    Server a = {.id = "a"}, b = {.id = "b"};
    map_put(&servers, a.id, &a);
    map_put(&servers, b.id, &b);
    WorkItem job = {0};
    size_t previous = 0;
    for (size_t n = 64; n <= 128; n *= 2) {
        for (size_t i = previous; i < n; ++i)
            add_file(i);
        /* Both servers are offline. Discovery still records every target. */
        assert(!select_copy(&job));
        assert(next_copy_serial == n);
        comparisons = 0;
        assert(!select_copy(&job));
        size_t cost = comparisons;
        printf("%zu files, %zu comparisons on stable selection\n", n, cost);
        fflush(stdout);
        assert(cost == 0);
        previous = n;
    }
    /* A newly registered destination must be discovered without a file change. */
    Msg registration = message(7, "REGISTER", secret, "c", "127.0.0.1", "2", "3", "DOCSPP2");
    Msg reply = internal(&registration);
    assert(is_ok(&reply));
    msg_free(&registration);
    msg_free(&reply);
    assert(!select_copy(&job));
    assert(next_copy_serial == 256);
    assert(copy_record("test-127", "c", 0));

    /* A previously offline primary can progress without rebuilding targets. */
    a.seen = b.seen = time(NULL);
    a.host = b.host = "127.0.0.1";
    a.control = b.control = "1";
    assert(select_copy(&job));
    assert(job.serial && job.name && !job.drop);
    free(job.name);
    free(job.key);
    free(job.from_host);
    free(job.from_port);
    free(job.to_host);
    free(job.to_port);
    return 0;
}
