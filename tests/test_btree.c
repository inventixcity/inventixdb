/*
 * B+ tree storage tests.
 *
 * Exercises the leaf node layout, ordered insertion through table_find and
 * leaf_node_insert, leaf splits under an internal root, ordered cursor scans
 * across leaves, point lookups, several trees in one file, and persistence
 * across a reopen.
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

/*
 * Walks the subtree at `page_num` and checks its structure: every child
 * points back at its parent, each internal key equals the largest key under
 * its child, keys rise strictly from left to right within (lower, upper],
 * and all leaves sit at the same depth. Returns the number of rows.
 */
struct tree_walk {
    int ok;
    int leaf_depth;
    uint32_t leaves;
    uint32_t internal_nodes;
};

static void walk_fail(struct tree_walk *walk, const char *what, uint32_t page_num) {
    if (walk->ok) fprintf(stderr, "tree: %s at page %u\n", what, (unsigned)page_num);
    walk->ok = 0;
}

static uint32_t walk_subtree(Table *table, uint32_t page_num, uint32_t parent, int depth,
                             int has_lower, uint32_t lower, int has_upper, uint32_t upper,
                             uint32_t *max_key, struct tree_walk *walk) {
    void *node = buffer_pool_get_page(table->pager, page_num);
    if (!node) {
        walk_fail(walk, "unreadable page", page_num);
        return 0;
    }
    if (depth > 0 && (is_node_root(node) || *node_parent(node) != parent)) {
        walk_fail(walk, "wrong parent or root flag", page_num);
    }

    if (get_node_type(node) == NODE_LEAF) {
        uint32_t n = *leaf_node_num_cells(node);
        if (walk->leaf_depth < 0) walk->leaf_depth = depth;
        if (walk->leaf_depth != depth) walk_fail(walk, "leaf at uneven depth", page_num);
        if (n == 0 && depth > 0) walk_fail(walk, "empty leaf", page_num);
        for (uint32_t i = 0; i < n; i++) {
            uint32_t key = *leaf_node_key(node, i);
            if ((i > 0 && key <= *leaf_node_key(node, i - 1)) ||
                (has_lower && key <= lower) || (has_upper && key > upper)) {
                walk_fail(walk, "leaf key out of order", page_num);
            }
        }
        *max_key = n ? *leaf_node_key(node, n - 1) : 0;
        walk->leaves++;
        buffer_pool_unpin(table->pager, page_num);
        return n;
    }

    uint32_t num_keys = *internal_node_num_keys(node);
    if (num_keys == 0 || num_keys > INTERNAL_NODE_MAX_CELLS) {
        walk_fail(walk, "bad internal key count", page_num);
    }
    uint32_t *children = malloc((num_keys + 1) * sizeof(uint32_t));
    uint32_t *keys = malloc((num_keys + 1) * sizeof(uint32_t));
    for (uint32_t i = 0; i <= num_keys; i++) {
        children[i] = *internal_node_child(node, i);
        keys[i] = i < num_keys ? *internal_node_key(node, i) : 0;
    }
    buffer_pool_unpin(table->pager, page_num);
    walk->internal_nodes++;

    uint32_t rows = 0;
    for (uint32_t i = 0; i <= num_keys; i++) {
        int child_has_lower = i > 0 ? 1 : has_lower;
        uint32_t child_lower = i > 0 ? keys[i - 1] : lower;
        int child_has_upper = i < num_keys ? 1 : has_upper;
        uint32_t child_upper = i < num_keys ? keys[i] : upper;
        uint32_t child_max = 0;
        rows += walk_subtree(table, children[i], page_num, depth + 1,
                             child_has_lower, child_lower, child_has_upper, child_upper,
                             &child_max, walk);
        if (i < num_keys && child_max != keys[i]) {
            walk_fail(walk, "internal key is not its child's largest key", page_num);
        }
        if (i == num_keys) *max_key = child_max;
    }
    free(children);
    free(keys);
    return rows;
}

/* Checks the whole tree's structure and that it holds `rows` rows; returns its height. */
static int check_tree(Table *table, uint32_t rows) {
    struct tree_walk walk = { 1, -1, 0, 0 };
    uint32_t max_key = 0;
    void *root = buffer_pool_get_page(table->pager, table->root_page_num);
    CHECK(is_node_root(root));
    buffer_pool_unpin(table->pager, table->root_page_num);

    uint32_t seen = walk_subtree(table, table->root_page_num, 0, 0, 0, 0, 0, 0, &max_key, &walk);
    CHECK(walk.ok);
    CHECK(seen == rows);
    return walk.leaf_depth + 1;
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

/*
 * 50,000 shuffled keys: with 7 rows per leaf and 510 children per internal
 * node, the root has to split at least once, so the tree reaches three levels.
 */
static void test_fifty_thousand_shuffled(void) {
    enum { N = 50000 };
    static uint32_t sorted[N], keys[N];
    for (uint32_t i = 0; i < N; i++) {
        sorted[i] = i * 3 + 1;
        keys[i] = sorted[i];
    }
    shuffle(keys, N, 2026);

    remove(TEST_DB);
    Table *table = db_open(TEST_DB);
    uint32_t failed = 0;
    for (uint32_t i = 0; i < N; i++) {
        if (insert_key(table, keys[i]) != 0) failed++;
        if (i == N / 2) check_tree(table, i + 1);
    }
    CHECK(failed == 0);
    int height = check_tree(table, N);
    CHECK(height >= 3);
    check_point_lookups(table, sorted, N);
    check_scan(table, sorted, N);

    /* Keys that were never inserted land on the next larger key. */
    uint32_t wrong = 0;
    for (uint32_t i = 0; i + 1 < N; i += 97) {
        Cursor *cursor = table_find(table, sorted[i] + 1);
        uint32_t key = 0;
        cursor_read(cursor, &key, NULL);
        if (key != sorted[i + 1]) wrong++;
        free(cursor);
    }
    CHECK(wrong == 0);

    db_close(table);
    table = db_open(TEST_DB);
    CHECK(check_tree(table, N) == height);
    check_point_lookups(table, sorted, N);
    check_scan(table, sorted, N);

    db_close(table);
    remove(TEST_DB);
}

/* A full parent splits instead of rejecting the row, at every level. */
static void test_internal_nodes_split(void) {
    /* Enough ascending rows to fill the root's children several times over. */
    const uint32_t n = (INTERNAL_NODE_MAX_CELLS + 1) * LEAF_NODE_LEFT_SPLIT_COUNT * 3;
    uint32_t *sorted = malloc(n * sizeof(uint32_t));
    uint32_t *keys = malloc(n * sizeof(uint32_t));
    for (enum key_order order = ASCENDING; order <= SHUFFLED; order++) {
        for (uint32_t i = 0; i < n; i++) {
            sorted[i] = i + 1;
            keys[i] = order == DESCENDING ? n - i : i + 1;
        }
        if (order == SHUFFLED) shuffle(keys, n, 99);

        remove(TEST_DB);
        Table *table = db_open(TEST_DB);
        uint32_t failed = 0;
        for (uint32_t i = 0; i < n; i++) {
            if (insert_key(table, keys[i]) != 0) failed++;
        }
        CHECK(failed == 0);
        CHECK(check_tree(table, n) >= 3);
        check_point_lookups(table, sorted, n);
        check_scan(table, sorted, n);
        db_close(table);
    }
    remove(TEST_DB);
    free(sorted);
    free(keys);
}

/* Prints the tree to a scratch file and returns the text (caller frees). */
static char *tree_text(Table *table) {
    const char *path = "test_btree_tree.out";
    FILE *out = fopen(path, "w+b");
    CHECK(out != NULL);
    if (!out) return NULL;
    btree_print_tree(table, out);
    long size = ftell(out);
    rewind(out);
    char *text = calloc((size_t)size + 1, 1);
    size_t got = fread(text, 1, (size_t)size, out);
    fclose(out);
    remove(path);
    CHECK(got == (size_t)size);
    return text;
}

static uint32_t count_lines_starting(const char *text, const char *what) {
    uint32_t count = 0;
    size_t len = strlen(what);
    for (const char *line = text; line && *line; ) {
        while (*line == ' ') line++;
        if (strncmp(line, what, len) == 0) count++;
        line = strchr(line, '\n');
        if (line) line++;
    }
    return count;
}

static void test_print_small_tree(void) {
    static const char expected[] =
        "- internal (size 1)\n"
        "  - leaf (size 4)\n"
        "    - 1\n"
        "    - 2\n"
        "    - 3\n"
        "    - 4\n"
        "  - key 4\n"
        "  - leaf (size 4)\n"
        "    - 5\n"
        "    - 6\n"
        "    - 7\n"
        "    - 8\n";

    remove(TEST_DB);
    Table *table = db_open(TEST_DB);
    char *text = tree_text(table);
    CHECK(text && strcmp(text, "- leaf (size 0)\n") == 0);
    free(text);

    for (uint32_t key = 8; key >= 1; key--) {
        insert_key(table, key);
    }
    text = tree_text(table);
    CHECK(text && strcmp(text, expected) == 0);
    if (text && strcmp(text, expected) != 0) fprintf(stderr, "tree was:\n%s", text);
    free(text);

    db_close(table);
    remove(TEST_DB);
}

/* The printout of a deeper tree lists every node and row exactly once. */
static void test_print_deep_tree(void) {
    const uint32_t n = (INTERNAL_NODE_MAX_CELLS + 1) * LEAF_NODE_LEFT_SPLIT_COUNT * 3;
    uint32_t *keys = malloc(n * sizeof(uint32_t));
    for (uint32_t i = 0; i < n; i++) keys[i] = i + 1;
    shuffle(keys, n, 7);

    remove(TEST_DB);
    Table *table = db_open(TEST_DB);
    for (uint32_t i = 0; i < n; i++) insert_key(table, keys[i]);

    struct tree_walk walk = { 1, -1, 0, 0 };
    uint32_t max_key = 0;
    walk_subtree(table, table->root_page_num, 0, 0, 0, 0, 0, 0, &max_key, &walk);
    CHECK(walk.leaf_depth >= 2);

    char *text = tree_text(table);
    CHECK(text != NULL);
    if (text) {
        uint32_t nodes = walk.leaves + walk.internal_nodes;
        CHECK(count_lines_starting(text, "- leaf") == walk.leaves);
        CHECK(count_lines_starting(text, "- internal") == walk.internal_nodes);
        /* Every non-root node has a separator key except the last child. */
        CHECK(count_lines_starting(text, "- key") == nodes - 1 - walk.internal_nodes);
        CHECK(count_lines_starting(text, "- ") == nodes + n + (nodes - 1 - walk.internal_nodes));
        /* Leaves are indented by their depth. */
        char leaf_line[64] = "\n";
        for (int d = 0; d < walk.leaf_depth; d++) strcat(leaf_line, "  ");
        strcat(leaf_line, "- leaf");
        CHECK(strstr(text, leaf_line) != NULL);
    }
    free(text);
    free(keys);
    db_close(table);
    remove(TEST_DB);
}

/* When the file runs out of pages the insert fails and nothing is lost. */
/* Keys 1..n, each checked with btree_get; returns how many were missing or wrong. */
static uint32_t count_get_misses(Table *table, uint32_t n) {
    uint32_t misses = 0;
    for (uint32_t key = 1; key <= n; key++) {
        Row row;
        char expected[32];
        snprintf(expected, sizeof(expected), "row-%u", (unsigned)key);
        if (!btree_get(table, key, &row) || strcmp((const char *)row.data, expected) != 0) {
            misses++;
        }
    }
    return misses;
}

static void test_get_finds_only_stored_keys(void) {
    enum { N = 300 };
    remove(TEST_DB);
    Table *table = db_open(TEST_DB);
    for (uint32_t key = 2; key <= 2 * N; key += 2) {
        CHECK(insert_key(table, key) == 0);
    }
    uint32_t hits = 0, odd_hits = 0;
    for (uint32_t key = 1; key <= 2 * N + 1; key++) {
        int found = btree_get(table, key, NULL);
        if (key % 2 == 0) hits += found; else odd_hits += found;
    }
    CHECK(hits == N);
    CHECK(odd_hits == 0);
    db_close(table);
    remove(TEST_DB);
}

/*
 * Two trees share one file: the one db_open returns (root on page 0) and a
 * second with a root from btree_alloc_root. Inserts alternate between them
 * so their pages interleave, and each must keep only its own rows through
 * splits and a reopen.
 */
static void test_two_trees_share_a_file(void) {
    enum { N = 400, M = 150 };
    static uint32_t keys_a[N], keys_b[M];
    for (uint32_t i = 0; i < N; i++) keys_a[i] = i + 1;
    for (uint32_t i = 0; i < M; i++) keys_b[i] = i + 1;
    shuffle(keys_a, N, 7);
    shuffle(keys_b, M, 11);

    remove(TEST_DB);
    Table *file = db_open(TEST_DB);
    uint32_t second_root = btree_alloc_root(file);
    CHECK(second_root != 0 && second_root != UINT32_MAX);
    Table second = { second_root, file->pager };

    for (uint32_t i = 0; i < N; i++) {
        CHECK(insert_key(file, keys_a[i]) == 0);
        if (i < M) CHECK(insert_key(&second, keys_b[i]) == 0);
    }
    CHECK(root_node_type(file) == NODE_INTERNAL);
    CHECK(root_node_type(&second) == NODE_INTERNAL);

    for (uint32_t i = 0; i < N; i++) keys_a[i] = i + 1;
    for (uint32_t i = 0; i < M; i++) keys_b[i] = i + 1;
    check_tree(file, N);
    check_tree(&second, M);
    check_scan(file, keys_a, N);
    check_scan(&second, keys_b, M);
    CHECK(count_get_misses(file, N) == 0);
    CHECK(count_get_misses(&second, M) == 0);
    CHECK(!btree_get(&second, M + 1, NULL));
    db_close(file);

    file = db_open(TEST_DB);
    second.pager = file->pager;
    check_tree(file, N);
    check_tree(&second, M);
    check_scan(file, keys_a, N);
    check_scan(&second, keys_b, M);
    db_close(file);
    remove(TEST_DB);
}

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
    check_tree(table, n);
    check_scan(table, stored, n);
    check_point_lookups(table, stored, n);

    db_close(table);
    remove(TEST_DB);
}

/* Writes `size` bytes of a fixed pattern to path. */
static void write_pattern_file(const char *path, long size) {
    FILE *f = fopen(path, "wb");
    CHECK(f != NULL);
    if (!f) return;
    for (long i = 0; i < size; i++) {
        fputc((int)((i * 31 + 7) & 0xff), f);
    }
    fclose(f);
}

/* True if path holds exactly the bytes write_pattern_file wrote. */
static int has_pattern_file(const char *path, long size) {
    FILE *f = fopen(path, "rb");
    if (!f) return 0;
    long i = 0;
    int c;
    int same = 1;
    while ((c = fgetc(f)) != EOF) {
        if (i >= size || c != (int)((i * 31 + 7) & 0xff)) same = 0;
        i++;
    }
    fclose(f);
    return same && i == size;
}

static long file_length(const char *path) {
    FILE *f = fopen(path, "rb");
    if (!f) return -1;
    fseek(f, 0, SEEK_END);
    long n = ftell(f);
    fclose(f);
    return n;
}

static void test_open_creates_missing_file(void) {
    remove(TEST_DB);
    Pager *pager = pager_open(TEST_DB);
    CHECK(pager != NULL);
    if (pager) {
        CHECK(pager->file_length == 0);
        CHECK(pager_get_num_pages(pager) == 0);
        pager_close(pager);
    }
    CHECK(file_length(TEST_DB) == 0);

    /* An empty existing file is a new database as well. */
    Table *table = db_open(TEST_DB);
    CHECK(table != NULL);
    if (table) db_close(table);
    CHECK(file_length(TEST_DB) == PAGE_SIZE);
    remove(TEST_DB);
}

static void test_open_accepts_whole_pages(void) {
    write_pattern_file(TEST_DB, 2 * PAGE_SIZE);
    Pager *pager = pager_open(TEST_DB);
    CHECK(pager != NULL);
    if (pager) {
        CHECK(pager->file_length == 2 * PAGE_SIZE);
        CHECK(pager_get_num_pages(pager) == 2);
        unsigned char page[PAGE_SIZE];
        pager_read(pager, 1, page);
        CHECK(page[0] == (unsigned char)((PAGE_SIZE * 31 + 7) & 0xff));
        pager_close(pager);
    }
    CHECK(has_pattern_file(TEST_DB, 2 * PAGE_SIZE));
    remove(TEST_DB);
}

static void test_open_rejects_partial_page(void) {
    static const long sizes[] = { 1, PAGE_SIZE - 1, PAGE_SIZE + 1, 3 * PAGE_SIZE + 100 };
    for (size_t i = 0; i < sizeof(sizes) / sizeof(sizes[0]); i++) {
        write_pattern_file(TEST_DB, sizes[i]);
        Pager *pager = pager_open(TEST_DB);
        CHECK(pager == NULL);
        if (pager) pager_close(pager);

        BufferPool *pool = buffer_pool_init(TEST_DB);
        CHECK(pool == NULL);
        if (pool) buffer_pool_close(pool);

        Table *table = db_open(TEST_DB);
        CHECK(table == NULL);
        if (table) db_close(table);

        CHECK(has_pattern_file(TEST_DB, sizes[i]));
    }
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
    test_internal_nodes_split();
    test_fifty_thousand_shuffled();
    test_print_small_tree();
    test_print_deep_tree();
    test_full_table_rejects_inserts();
    test_get_finds_only_stored_keys();
    test_two_trees_share_a_file();
    test_open_creates_missing_file();
    test_open_accepts_whole_pages();
    test_open_rejects_partial_page();

    if (g_failures) {
        fprintf(stderr, "test_btree: %d of %d checks failed\n", g_failures, g_checks);
        return 1;
    }
    printf("test_btree: all %d checks passed\n", g_checks);
    return 0;
}
