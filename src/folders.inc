/* Included by the name server. Callers hold the catalog mutex. The visible
 * path may change while a grant or edit refers to an immutable storage key. */
static Map folders;
static Map paths_by_key;
static Map keys_by_path;
static char folder_generation[33];

static const char *folder_display_name(const char *key) {
    const char *path = map_get(&paths_by_key, key);
    return path ? path : key;
}

static const char *storage_key(const char *path) {
    const char *key = map_get(&keys_by_path, path);
    if (key)
        return key;
    if (map_get(&paths_by_key, path))
        return NULL;
    return map_get(&files, path) ? path : NULL;
}

static int valid_path(const char *path) {
    const char *component = path;
    for (;;) {
        const char *end = strchr(component, '/');
        size_t length = end ? (size_t)(end - component) : strlen(component);
        if (!length || length > 255)
            return 0;
        char name[256];
        memcpy(name, component, length);
        name[length] = 0;
        if (!valid_name(name))
            return 0;
        if (!end)
            return 1;
        component = end + 1;
    }
}

static int parent_exists(const char *path) {
    char *copy = dupstr(path);
    char *slash = strrchr(copy, '/');
    if (slash)
        *slash = 0;
    int exists = !slash || map_get(&folders, copy) != NULL;
    free(copy);
    return exists;
}

static void forget_alias(const char *key) {
    char *path = map_remove(&paths_by_key, key);
    if (path) {
        free(map_remove(&keys_by_path, path));
        free(path);
        folder_generation[0] = 0;
    }
}

static void set_alias(const char *key, const char *path) {
    forget_alias(key);
    if (strcmp(key, path)) {
        map_put(&paths_by_key, key, dupstr(path));
        map_put(&keys_by_path, path, dupstr(key));
        folder_generation[0] = 0;
    }
}

static void folder_save(Msg *out) {
    for (size_t i = 0; i < folders.capacity; i++)
        for (Entry *entry = folders.bucket[i]; entry; entry = entry->next) {
            msg_add(out, "FOLDER");
            msg_add(out, entry->key);
        }
    for (size_t i = 0; i < paths_by_key.capacity; i++)
        for (Entry *entry = paths_by_key.bucket[i]; entry; entry = entry->next) {
            msg_add(out, "PATH");
            msg_add(out, entry->key);
            msg_add(out, entry->value);
        }
}

static int folder_restore(const Msg *m, size_t *pos) {
    size_t i = *pos;
    if (!strcmp(m->v[i], "FOLDER") && m->n - i >= 2 && valid_path(m->v[i + 1]) &&
        !map_get(&folders, m->v[i + 1])) {
        map_put(&folders, m->v[i + 1], (void *)1);
        *pos = i + 2;
        return 1;
    }
    if (!strcmp(m->v[i], "PATH") && m->n - i >= 3 && valid_path(m->v[i + 2]) &&
        map_get(&files, m->v[i + 1]) && strcmp(m->v[i + 1], m->v[i + 2]) &&
        !map_get(&paths_by_key, m->v[i + 1]) && !map_get(&keys_by_path, m->v[i + 2])) {
        set_alias(m->v[i + 1], m->v[i + 2]);
        *pos = i + 3;
        return 1;
    }
    return 0;
}

/* Extensions can arrive in any order. Verify parent links and the complete
 * public-to-physical mapping only after every folder and alias has loaded. */
static int catalog_paths_consistent(void) {
    for (size_t i = 0; i < folders.capacity; ++i)
        for (Entry *e = folders.bucket[i]; e; e = e->next)
            if (!parent_exists(e->key) || storage_key(e->key))
                return 0;
    for (size_t i = 0; i < files.capacity; ++i)
        for (Entry *e = files.bucket[i]; e; e = e->next) {
            const char *path = folder_display_name(e->key);
            const char *key = storage_key(path);
            if (!key || strcmp(key, e->key) || !parent_exists(path))
                return 0;
        }
    return 1;
}

static int child_of(const char *parent, const char *path) {
    if (!*parent)
        return !strchr(path, '/');
    size_t n = strlen(parent);
    return !strncmp(path, parent, n) && path[n] == '/' && !strchr(path + n + 1, '/');
}

static Msg list_folder(const char *path, const char *user) {
    Msg reply = message(1, "OK");
    for (size_t i = 0; i < folders.capacity; i++)
        for (Entry *e = folders.bucket[i]; e; e = e->next)
            if (child_of(path, e->key)) {
                char *label = format("%s/", e->key);
                msg_add(&reply, label);
                free(label);
            }
    for (size_t i = 0; i < files.capacity; i++)
        for (Entry *e = files.bucket[i]; e; e = e->next) {
            const char *name = folder_display_name(e->key);
            if (child_of(path, name) && permission(e->value, user, 0))
                msg_add(&reply, name);
        }
    return reply;
}
