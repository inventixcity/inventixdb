/*
 * B+ tree storage tests.
 *
 * Exercises the leaf node layout, ordered insertion through table_find and
 * leaf_node_insert, and persistence of the root leaf across a reopen.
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

static void insert_key(Table *table, uint32_t key) {
    Row row;
    fill_row(&row, key);
    Cursor *cursor = table_find(table, key);
    leaf_node_insert(cursor, key, &row);
    free(cursor);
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
    /* 4096-byte pages, 10-byte leaf header, 4-byte key + 512-byte row. */
    CHECK(PAGE_SIZE == 4096);
    CHECK(LEAF_NODE_HEADER_SIZE == 10);
    CHECK(LEAF_NODE_CELL_SIZE == 516);
    CHECK(LEAF_NODE_MAX_CELLS == 7);
    CHECK(LEAF_NODE_HEADER_SIZE + LEAF_NODE_MAX_CELLS * LEAF_NODE_CELL_SIZE <= PAGE_SIZE);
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

int main(void) {
    test_layout();
    test_new_table_is_empty();
    test_inserts_stay_sorted();
    test_rows_survive_reopen();

    if (g_failures) {
        fprintf(stderr, "test_btree: %d of %d checks failed\n", g_failures, g_checks);
        return 1;
    }
    printf("test_btree: all %d checks passed\n", g_checks);
    return 0;
}
