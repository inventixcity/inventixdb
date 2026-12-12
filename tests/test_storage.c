/*
 * Key-value store tests.
 *
 * Runs inside its own scratch directory (test_storage.tmp) because the store
 * keeps its log, snapshot and data.db next to the working directory.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <errno.h>

#ifdef _WIN32
#include <direct.h>
#define make_dir(path) _mkdir(path)
#define change_dir(path) _chdir(path)
#else
#include <sys/stat.h>
#include <unistd.h>
#define make_dir(path) mkdir(path, 0755)
#define change_dir(path) chdir(path)
#endif

#include "storage.h"

#define SCRATCH_DIR "test_storage.tmp"

static int g_failures = 0;
static int g_checks = 0;

#define CHECK(cond) do { \
    g_checks++; \
    if (!(cond)) { \
        fprintf(stderr, "%s:%d: check failed: %s\n", __FILE__, __LINE__, #cond); \
        g_failures++; \
    } \
} while (0)

static void remove_store_files(void) {
    remove("inventix.log");
    remove("inventix.snap");
    remove("inventix.snap.tmp");
    remove("data.db");
}

static void enter_scratch_dir(void) {
    if (make_dir(SCRATCH_DIR) != 0 && errno != EEXIST) {
        perror("mkdir " SCRATCH_DIR);
        exit(2);
    }
    if (change_dir(SCRATCH_DIR) != 0) {
        perror("chdir " SCRATCH_DIR);
        exit(2);
    }
}

static void put_string(KVStore *store, const char *key, const char *text) {
    kv_put(store, key, (void *)text, strlen(text) + 1, VAL_TYPE_JSON);
}

static int has_string(KVStore *store, const char *key, const char *text) {
    Value *val = kv_get(store, key);
    return val && val->size == strlen(text) + 1 && memcmp(val->data, text, val->size) == 0;
}

/*
 * More keys than the initial 1024 slots, then a delete of every third key.
 * The table used to drop every key once it was full, and a delete cut the
 * probe chain so later keys that had collided with it went missing.
 */
static void test_many_keys_and_deletes(void) {
    enum { N = 5000 };
    char key[64], text[64];
    remove_store_files();
    KVStore *store = kv_create();

    put_string(store, "DOC:pinned:1", "first");
    Value *pinned = kv_get(store, "DOC:pinned:1");

    for (int i = 0; i < N; i++) {
        snprintf(key, sizeof(key), "DOC:many:%d", i);
        snprintf(text, sizeof(text), "value-%d", i);
        put_string(store, key, text);
    }
    CHECK(kv_get(store, "DOC:pinned:1") == pinned);
    CHECK(has_string(store, "DOC:pinned:1", "first"));

    int missing = 0;
    for (int i = 0; i < N; i++) {
        snprintf(key, sizeof(key), "DOC:many:%d", i);
        snprintf(text, sizeof(text), "value-%d", i);
        if (!has_string(store, key, text)) missing++;
    }
    CHECK(missing == 0);

    for (int i = 0; i < N; i += 3) {
        snprintf(key, sizeof(key), "DOC:many:%d", i);
        kv_delete(store, key);
    }
    int wrong = 0;
    for (int i = 0; i < N; i++) {
        snprintf(key, sizeof(key), "DOC:many:%d", i);
        snprintf(text, sizeof(text), "value-%d", i);
        int present = has_string(store, key, text);
        if (present != (i % 3 != 0)) wrong++;
    }
    CHECK(wrong == 0);

    put_string(store, "DOC:many:3", "again");
    put_string(store, "DOC:many:4", "replaced");
    CHECK(has_string(store, "DOC:many:3", "again"));
    CHECK(has_string(store, "DOC:many:4", "replaced"));
    kv_destroy(store);

    // The log replays the same puts and deletes.
    store = kv_create();
    wrong = 0;
    for (int i = 0; i < N; i++) {
        snprintf(key, sizeof(key), "DOC:many:%d", i);
        snprintf(text, sizeof(text), "value-%d", i);
        if (i == 3 || i == 4) continue;
        if (has_string(store, key, text) != (i % 3 != 0)) wrong++;
    }
    CHECK(wrong == 0);
    CHECK(has_string(store, "DOC:many:3", "again"));
    CHECK(has_string(store, "DOC:many:4", "replaced"));
    kv_destroy(store);
    remove_store_files();
}

int main(void) {
    enter_scratch_dir();
    test_many_keys_and_deletes();

    if (g_failures) {
        fprintf(stderr, "test_storage: %d of %d checks failed\n", g_failures, g_checks);
        return 1;
    }
    printf("test_storage: all %d checks passed\n", g_checks);
    return 0;
}
