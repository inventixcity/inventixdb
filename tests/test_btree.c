/*
 * B+ tree storage tests.
 *
 * Exercises the leaf node layout, ordered insertion through table_find and
 * leaf_node_insert, leaf splits under an internal root, ordered cursor scans
 * across leaves, and persistence across a reopen.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "btree.h"

static int g_failures = 0;
static int g_checks = 0;

#define CHECK(cond) do { \
    g_checks++; \
    if (!(cond)) { \
        fprintf(stderr, "%s:%d: check failed: %s\n", __FILE__, __LINE__, #cond); \
        g_failures++; \
    } \
} while (0)

#define TEST_DB "test_btree.db"

static void fill_row(Row *row, uint32_t key) {
    memset(row, 0, sizeof(*row));
    snprintf((char *)row->data, sizeof(row->data), "row-%u", (unsigned)key);
}

static int insert_key(Table *table, uint32_t key) {
    Row row;
    fill_row(&row, key);
    Cursor *cursor = table_find(table, key);
    int rc = leaf_node_insert(cursor, key, &row);
    free(cursor);
    return rc;
}

static uint8_t root_node_type(Table *table) {
    void *root = buffer_pool_get_page(table->pager, table->root_page_num);
    uint8_t type = get_node_type(root);
    buffer_pool_unpin(table->pager, table->root_page_num);
    return type;
}

/*
 * Scans the whole table with a cursor and checks it yields exactly
 * keys[0..n) in order, each with its own row. Returns the number of rows seen.
 */
static uint32_t check_scan(Table *table, const uint32_t *keys, uint32_t n) {
    uint32_t seen = 0;
    int ok = 1;
    Cursor *cursor = table_start(table);
    while (!cursor->end_of_table && seen <= n) {
        uint32_t key;
        Row row;
        char expected[32];
        cursor_read(cursor, &key, &row);
        if (seen < n) {
            snprintf(expected, sizeof(expected), "row-%u", (unsigned)keys[seen]);
            if (key != keys[seen] || strcmp((const char *)row.data, expected) != 0) {
                if (ok) {
                    fprintf(stderr, "scan: position %u has key %u, want %u\n",
                            (unsigned)seen, (unsigned)key, (unsigned)keys[seen]);
                }
                ok = 0;
            }
        }
        seen++;
        cursor_advance(cursor);
    }
    free(cursor);
    CHECK(ok);
    CHECK(seen == n);
    return seen;
}

/* Checks that table_find lands exactly on every key in keys[0..n). */
static void check_point_lookups(Table *table, const uint32_t *keys, uint32_t n) {
    uint32_t misses = 0;
    for (uint32_t i = 0; i < n; i++) {
        Cursor *cursor = table_find(table, keys[i]);
        uint32_t key = UINT32_MAX;
        cursor_read(cursor, &key, NULL);
        if (key != keys[i]) misses++;
        free(cursor);
    }
    CHECK(misses == 0);
}

/* Deterministic Fisher-Yates shuffle so failures reproduce. */
static void shuffle(uint32_t *keys, uint32_t n, uint32_t seed) {
    uint32_t state = seed;
    for (uint32_t i = n - 1; i > 0; i--) {
        state = state * 1664525u + 1013904223u;
        uint32_t j = (state >> 8) % (i + 1);
        uint32_t tmp = keys[i];
        keys[i] = keys[j];
        keys[j] = tmp;
    }
}

/* Checks that the root leaf holds exactly `n` cells with keys keys[0..n) in order. */
static void check_root_leaf(Table *table, const uint32_t *keys, uint32_t n) {
    void *node = buffer_pool_get_page(table->pager, table->root_page_num);
    CHECK(node != NULL);
    if (!node) return;

    CHECK(*(uint8_t *)((char *)node + NODE_TYPE_OFFSET) == NODE_LEAF);
    CHECK(*(uint8_t *)((char *)node + IS_ROOT_OFFSET) == 1);
    CHECK(*leaf_node_num_cells(node) == n);

    for (uint32_t i = 0; i < n && i < *leaf_node_num_cells(node); i++) {
        char expected[32];
        snprintf(expected, sizeof(expected), "row-%u", (unsigned)keys[i]);
        CHECK(*leaf_node_key(node, i) == keys[i]);
        CHECK(strcmp((const char *)leaf_node_value(node, i), expected) == 0);
    }
    buffer_pool_unpin(table->pager, table->root_page_num);
}

static void test_layout(void) {
    CHECK(PAGE_SIZE == 4096);
    /* 4096-byte pages, 14-byte leaf header (with the next-leaf pointer),
     * 4-byte key + 512-byte row. */
    CHECK(LEAF_NODE_HEADER_SIZE == 14);
    CHECK(LEAF_NODE_CELL_SIZE == 516);
    CHECK(LEAF_NODE_MAX_CELLS == 7);
    CHECK(LEAF_NODE_HEADER_SIZE + LEAF_NODE_MAX_CELLS * LEAF_NODE_CELL_SIZE <= PAGE_SIZE);
    CHECK(LEAF_NODE_LEFT_SPLIT_COUNT + LEAF_NODE_RIGHT_SPLIT_COUNT == LEAF_NODE_MAX_CELLS + 1);
    CHECK(INTERNAL_NODE_HEADER_SIZE == 14);
    CHECK(INTERNAL_NODE_HEADER_SIZE + INTERNAL_NODE_MAX_CELLS * INTERNAL_NODE_CELL_SIZE <= PAGE_SIZE);
}

static void test_new_table_is_empty(void) {
    remove(TEST_DB);
    Table *table = db_open(TEST_DB);
    CHECK(table != NULL);
    CHECK(table->root_page_num == 0);

    Cursor *cursor = table_start(table);
    CHECK(cursor->end_of_table);
    free(cursor);

    db_close(table);
    remove(TEST_DB);
}

static void test_inserts_stay_sorted(void) {
    static const uint32_t shuffled[] = { 40, 10, 70, 30, 60, 20, 50 };
    static const uint32_t sorted[]   = { 10, 20, 30, 40, 50, 60, 70 };
    const uint32_t n = sizeof(shuffled) / sizeof(shuffled[0]);

    remove(TEST_DB);
    Table *table = db_open(TEST_DB);
    for (uint32_t i = 0; i < n; i++) {
        insert_key(table, shuffled[i]);
    }
    check_root_leaf(table, sorted, n);

    /* table_find lands on an existing key, or on the slot where it belongs. */
    Cursor *cursor = table_find(table, 30);
    CHECK(cursor->cell_num == 2);
    free(cursor);
    cursor = table_find(table, 35);
    CHECK(cursor->cell_num == 3);
    free(cursor);
    cursor = table_find(table, 5);
    CHECK(cursor->cell_num == 0);
    free(cursor);
    cursor = table_find(table, 99);
    CHECK(cursor->cell_num == n);
    free(cursor);

    db_close(table);
    remove(TEST_DB);
}

static void test_rows_survive_reopen(void) {
    static const uint32_t keys[] = { 3, 1, 2 };
    static const uint32_t sorted[] = { 1, 2, 3 };

    remove(TEST_DB);
    Table *table = db_open(TEST_DB);
    for (uint32_t i = 0; i < 3; i++) {
        insert_key(table, keys[i]);
    }
    db_close(table);

    table = db_open(TEST_DB);
    CHECK(table != NULL);
    check_root_leaf(table, sorted, 3);

    Cursor *cursor = table_start(table);
    CHECK(!cursor->end_of_table);
    free(cursor);

    db_close(table);
    remove(TEST_DB);
}

/* The eighth row used to be dropped because the root leaf could not split. */
static void test_eighth_row_splits_root(void) {
    static const uint32_t keys[] = { 1, 2, 3, 4, 5, 6, 7, 8 };

    remove(TEST_DB);
    Table *table = db_open(TEST_DB);
    for (uint32_t i = 0; i < 8; i++) {
        CHECK(insert_key(table, keys[i]) == 0);
    }
    CHECK(root_node_type(table) == NODE_INTERNAL);

    void *root = buffer_pool_get_page(table->pager, table->root_page_num);
    CHECK(is_node_root(root));
    CHECK(*internal_node_num_keys(root) == 1);
    CHECK(*internal_node_key(root, 0) == LEAF_NODE_LEFT_SPLIT_COUNT);
    uint32_t left = *internal_node_child(root, 0);
    uint32_t right = *internal_node_right_child(root);
    buffer_pool_unpin(table->pager, table->root_page_num);

    void *node = buffer_pool_get_page(table->pager, left);
    CHECK(get_node_type(node) == NODE_LEAF);
    CHECK(!is_node_root(node));
    CHECK(*node_parent(node) == table->root_page_num);
    CHECK(*leaf_node_num_cells(node) == LEAF_NODE_LEFT_SPLIT_COUNT);
    CHECK(*leaf_node_next_leaf(node) == right);
    buffer_pool_unpin(table->pager, left);

    node = buffer_pool_get_page(table->pager, right);
    CHECK(*node_parent(node) == table->root_page_num);
    CHECK(*leaf_node_num_cells(node) == LEAF_NODE_RIGHT_SPLIT_COUNT);
    CHECK(*leaf_node_next_leaf(node) == 0);
    buffer_pool_unpin(table->pager, right);

    check_scan(table, keys, 8);
    db_close(table);
    remove(TEST_DB);
}

enum key_order { ASCENDING, DESCENDING, SHUFFLED };

static void test_hundred_rows(enum key_order order) {
    enum { N = 100 };
    uint32_t sorted[N], keys[N];
    for (uint32_t i = 0; i < N; i++) {
        sorted[i] = (i + 1) * 10;
        keys[i] = order == DESCENDING ? (N - i) * 10 : sorted[i];
    }
    if (order == SHUFFLED) shuffle(keys, N, 12345);

    remove(TEST_DB);
    Table *table = db_open(TEST_DB);
    int failed = 0;
    for (uint32_t i = 0; i < N; i++) {
        if (insert_key(table, keys[i]) != 0) failed++;
    }
    CHECK(failed == 0);
    CHECK(root_node_type(table) == NODE_INTERNAL);
    check_scan(table, sorted, N);
    check_point_lookups(table, sorted, N);

    /* Keys between and around the stored ones land where they would go. */
    Cursor *cursor = table_find(table, 15);
    uint32_t key = 0;
    cursor_read(cursor, &key, NULL);
    CHECK(key == 20);
    free(cursor);

    /* Every page reaches the file and the tree reads back the same. */
    db_close(table);
    table = db_open(TEST_DB);
    check_scan(table, sorted, N);
    check_point_lookups(table, sorted, N);

    /* Inserting after a reopen allocates fresh pages, not used ones. */
    CHECK(insert_key(table, 5) == 0);
    CHECK(insert_key(table, 1005) == 0);
    uint32_t more[N + 2];
    more[0] = 5;
    memcpy(more + 1, sorted, sizeof(sorted));
    more[N + 1] = 1005;
    check_scan(table, more, N + 2);

    db_close(table);
    remove(TEST_DB);
}

static void test_ascending_hundred(void)  { test_hundred_rows(ASCENDING); }
static void test_descending_hundred(void) { test_hundred_rows(DESCENDING); }
static void test_shuffled_hundred(void)   { test_hundred_rows(SHUFFLED); }

static void test_existing_key_is_replaced(void) {
    remove(TEST_DB);
    Table *table = db_open(TEST_DB);
    for (uint32_t key = 1; key <= 20; key++) {
        CHECK(insert_key(table, key) == 0);
    }

    Row row;
    memset(&row, 0, sizeof(row));
    strcpy((char *)row.data, "replaced");
    Cursor *cursor = table_find(table, 9);
    CHECK(leaf_node_insert(cursor, 9, &row) == 0);
    free(cursor);

    uint32_t count = 0, key = 0;
    cursor = table_start(table);
    while (!cursor->end_of_table) {
        cursor_read(cursor, &key, &row);
        if (key == 9) CHECK(strcmp((const char *)row.data, "replaced") == 0);
        count++;
        cursor_advance(cursor);
    }
    free(cursor);
    CHECK(count == 20);

    db_close(table);
    remove(TEST_DB);
}

/* A file is no longer capped at 100 pages (about 400 rows). */
static void test_file_grows_past_hundred_pages(void) {
    enum { N = 1000 };
    static uint32_t keys[N];
    for (uint32_t i = 0; i < N; i++) keys[i] = i + 1;

    remove(TEST_DB);
    Table *table = db_open(TEST_DB);
    int failed = 0;
    for (uint32_t i = 0; i < N; i++) {
        if (insert_key(table, keys[i]) != 0) failed++;
    }
    CHECK(failed == 0);
    CHECK(pager_get_num_pages(table->pager->pager) > 100);
    check_scan(table, keys, N);
    check_point_lookups(table, keys, N);

    db_close(table);
    table = db_open(TEST_DB);
    check_scan(table, keys, N);
    check_point_lookups(table, keys, N);
    db_close(table);
    remove(TEST_DB);
}

/* When the file runs out of pages the insert fails and nothing is lost. */
static void test_full_table_rejects_inserts(void) {
    enum { MAX_PAGES = 100, MAX_KEYS = MAX_PAGES * LEAF_NODE_MAX_CELLS };
    static uint32_t stored[MAX_KEYS];
    uint32_t n = 0;

    remove(TEST_DB);
    Table *table = db_open(TEST_DB);
    table->pager->pager->max_pages = MAX_PAGES;
    for (uint32_t key = 1; key <= MAX_KEYS; key++) {
        if (insert_key(table, key) != 0) break;
        stored[n++] = key;
    }
    CHECK(n > 100);
    CHECK(n < MAX_KEYS);
    CHECK(insert_key(table, n + 1) != 0);
    check_scan(table, stored, n);
    check_point_lookups(table, stored, n);

    db_close(table);
    remove(TEST_DB);
}

int main(void) {
    test_layout();
    test_new_table_is_empty();
    test_inserts_stay_sorted();
    test_rows_survive_reopen();
    test_eighth_row_splits_root();
    test_ascending_hundred();
    test_descending_hundred();
    test_shuffled_hundred();
    test_existing_key_is_replaced();
    test_file_grows_past_hundred_pages();
    test_full_table_rejects_inserts();

    if (g_failures) {
        fprintf(stderr, "test_btree: %d of %d checks failed\n", g_failures, g_checks);
        return 1;
    }
    printf("test_btree: all %d checks passed\n", g_checks);
    return 0;
}
