#include "../src/common.h"
#include <assert.h>

static void test_map(void) {
    Map map = {0};
    for (size_t i = 0; i < 10000; i++) {
        char *key = format("document-%zu.txt", i);
        map_put(&map, key, (void *)(uintptr_t)(i + 1));
        free(key);
    }
    assert(map.count == 10000);
    assert(map.capacity >= 16384);
    for (size_t i = 0; i < 10000; i++) {
        char *key = format("document-%zu.txt", i);
        assert((uintptr_t)map_get(&map, key) == i + 1);
        free(key);
    }
    map_put(&map, "document-0.txt", (void *)(uintptr_t)99999);
    assert(map.count == 10000);
    assert((uintptr_t)map_get(&map, "document-0.txt") == 99999);
    for (size_t i = 0; i < 10000; i++) {
        char *key = format("document-%zu.txt", i);
        assert(map_remove(&map, key));
        assert(!map_get(&map, key));
        free(key);
    }
    assert(map.count == 0);
    free(map.bucket);
}

static void insertion(const char *text, size_t position, const char *content,
                      const char *expected) {
    char *actual = word_insert(text, position, content);
    assert(actual);
    assert(!strcmp(actual, expected));
    free(actual);
}

static void test_text(void) {
    assert(word_count("") == 0);
    assert(word_count("   ") == 0);
    assert(word_count("  left  right  ") == 2);
    assert(word_count("left\tright") == 1);
    assert(word_count("left\nright") == 1);
    assert(word_count("left\r\nright") == 1);
    insertion("left\tright", 0, "X", "X left\tright");
    insertion("left\nright", 1, "X", "left\nright X");
    insertion("left\r\nright", 2, "X", "left\r\nright X");
    insertion("  left  right  ", 1, "X", "  left  X right  ");
    assert(!word_insert("left\tright", 3, "X"));
    insertion("", 1, "Hello.", "Hello.");
    insertion("I dont like PNS", 3, "T-T", "I dont like T-T PNS");
    insertion("A B.", 0, "New! Extra?", "New! Extra? A B.");
    insertion("New! Extra? A B.", 0, "Prefix", "Prefix New! Extra? A B.");
    insertion("A B", 3, "C", "A B C");
    insertion(" A\t B.\nUntouched", 1, "X", " A\t X B.\nUntouched");
    assert(!word_insert("One word", 4, "X"));
    assert(!word_insert("", 0, "\xff"));
    size_t index;
    assert(parse_index("0", &index) && index == 0);
    assert(!parse_index("-1", &index));
    assert(!parse_index("184467440737095516160", &index));
    assert(!valid_name("../outside"));
    assert(valid_name("team notes.txt"));
    assert(!valid_user("user:R\n"));
}

static void test_acl(void) {
    Meta m;
    meta_init(&m, "file", "alice", "ss1");
    char *next = acl_set(m.acl, "bob", "R");
    free(m.acl);
    m.acl = next;
    next = acl_set(m.acl, "bob2", "W");
    free(m.acl);
    m.acl = next;
    assert(permission(&m, "alice", 1));
    assert(permission(&m, "bob", 0) && !permission(&m, "bob", 1));
    assert(permission(&m, "bob2", 1));
    assert(!permission(&m, "bo", 0));
    next = acl_set(m.acl, "bob", "");
    free(m.acl);
    m.acl = next;
    assert(!permission(&m, "bob", 0));
    assert(permission(&m, "bob2", 1));
    Msg serialized = {0};
    meta_add(&serialized, &m);
    Meta copy;
    assert(meta_read(&serialized, 0, &copy));
    assert(permission(&copy, "bob2", 1));
    assert(!strcmp(copy.name, "file"));
    meta_free(&copy);
    msg_free(&serialized);
    meta_free(&m);
}

static void test_snapshot(const char *path) {
    Msg m = message(4, "DOCSPP_TEST", "", "STOP\nDATA\nETIRW", "quotes \" and apostrophe '");
    assert(disk_save(path, &m));
    Msg read = {0};
    assert(disk_load(path, &read));
    assert(read.n == m.n);
    for (size_t i = 0; i < m.n; i++)
        assert(!strcmp(read.v[i], m.v[i]));
    msg_free(&m);
    msg_free(&read);
    m = message(1, "replaced");
    assert(disk_save(path, &m));
    assert(disk_load(path, &read));
    assert(read.n == 1 && !strcmp(read.v[0], "replaced"));
    msg_free(&m);
    msg_free(&read);
    FILE *extra = fopen(path, "ab");
    assert(extra && fputc('x', extra) != EOF && fclose(extra) == 0);
    assert(!disk_load(path, &read) && !read.n && !read.v);
    FILE *truncated = fopen(path, "wb");
    const unsigned char prefix[] = {0, 0, 0, 0, 0, 0, 0, 1, 0, 0, 0, 0, 0, 2, 0, 0};
    assert(truncated && fwrite(prefix, 1, sizeof(prefix), truncated) == sizeof(prefix));
    assert(fclose(truncated) == 0);
    assert(!disk_load(path, &read) && !read.n && !read.v);
    assert(!remove(path));
}

int main(int argc, char **argv) {
    if (argc != 2)
        return 2;
    test_map();
    test_text();
    test_acl();
    test_snapshot(argv[1]);
    puts("Common tests passed: resizing map, insertion, ACL, durable snapshots.");
    return 0;
}
