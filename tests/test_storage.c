/*
 * Key-value store tests.
 *
 * Runs inside its own scratch directory (test_storage.tmp) because the store
 * keeps its log, snapshot and data.db next to the working directory.
 *
 * Without arguments it runs the in-process tests. The table row tests need a
 * fresh process for each step, so `make test` runs them as three commands:
 *   --write    creates tables through SQL, writes rows and closes the store
 *   --reopen   checks the rows came back from data.db, writes more and exits
 *              without closing, as a crash would
 *   --recover  checks the log brought those writes back into the trees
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
#include "lexer.h"
#include "parser.h"
#include "executor.h"
#include "system.h"
#include "row.h"
#include "config.h"
#include "logger.h"
#include "transaction.h"
#include "btree.h"

/* Defined in storage.c, which owns the data.db Table. */
Table *kv_tree_file(KVStore *store);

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
    remove("data.db.ckpt");
    remove("data.db.ckpt.tmp");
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

/* Counts the table row names ("name0001q" ...) in a binary buffer. */
static int memmem_count_name(const char *data, long size) {
    int n = 0;
    for (long i = 0; i + 9 <= size; i++) {
        if (memcmp(data + i, "name", 4) == 0 && data[i + 8] == 'q') n++;
    }
    return n;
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

/* ---------------------------------------------------------------------- */
/* Table rows through SQL, across processes                               */
/* ---------------------------------------------------------------------- */

enum { ROWS = 600, MORE_ROWS = 100, SHOP_ROWS = 50, LONG_ID = 5000 };

/* Runs one statement and returns everything it printed (caller frees). */
static char *run_sql(KVStore *store, SessionContext *session, const char *sql) {
    FILE *out = fopen("sql_output.tmp", "w+b");
    if (!out) {
        perror("sql_output.tmp");
        exit(2);
    }
    TokenList *tokens = tokenize(sql);
    if (tokens->count > 0 && tokens->tokens[0].type != TOKEN_EOF) {
        ASTNode *ast = parse(tokens);
        if (ast) {
            execute_query(ast, store, session, out);
        } else {
            fprintf(out, "PARSE ERROR\n");
        }
    }
    free_token_list(tokens);

    long size = ftell(out);
    char *text = malloc((size_t)size + 1);
    rewind(out);
    size_t got = fread(text, 1, (size_t)size, out);
    text[got] = '\0';
    fclose(out);
    remove("sql_output.tmp");
    return text;
}

static void exec_sql(KVStore *store, SessionContext *session, const char *sql) {
    free(run_sql(store, session, sql));
}

static int count_occurrences(const char *text, const char *needle) {
    int n = 0;
    for (const char *p = strstr(text, needle); p; p = strstr(p + 1, needle)) n++;
    return n;
}

static char *read_file(const char *path, long *size_out) {
    FILE *f = fopen(path, "rb");
    if (!f) {
        *size_out = -1;
        return NULL;
    }
    fseek(f, 0, SEEK_END);
    long size = ftell(f);
    rewind(f);
    char *data = malloc((size_t)size + 1);
    size_t got = fread(data, 1, (size_t)size, f);
    data[got] = '\0';
    fclose(f);
    *size_out = size;
    return data;
}

static void make_long_name(char *buf, size_t len) {
    memset(buf, 'L', len);
    buf[len] = '\0';
}

static KVStore *open_store(SessionContext *session) {
    memset(session, 0, sizeof(*session));
    KVStore *store = kv_create();
    sys_init(store);
    strcpy(session->current_db, "public");
    strcpy(session->current_user, "admin");
    return store;
}

/* The name a row has after every step up to `phase` (0 write, 1 reopen). */
static void expected_name(int id, int phase, char *buf, size_t size) {
    if (id == 7) snprintf(buf, size, "renamed0007q");
    else if (phase >= 1 && id == ROWS) snprintf(buf, size, "renamed0600q");
    else snprintf(buf, size, "name%04dq", id);
}

static int row_deleted(int id, int phase) {
    return id == 8 || (phase >= 1 && id == 1);
}

/*
 * Checks SELECT * returns every row of public.items exactly once, with the
 * writes of every phase up to `phase` applied, plus the rows that are kept
 * in the snapshot and the other database's table of the same name.
 */
static void check_tables(KVStore *store, SessionContext *session, int phase) {
    int last_id = phase >= 1 ? ROWS + MORE_ROWS : ROWS;
    char name[32];

    char *all = run_sql(store, session, "SELECT * FROM items;");
    int wrong = 0;
    for (int id = 1; id <= last_id; id++) {
        expected_name(id, phase, name, sizeof(name));
        int want = row_deleted(id, phase) ? 0 : 1;
        if (count_occurrences(all, name) != want) {
            if (wrong < 5) fprintf(stderr, "row %d: '%s' seen %d times, want %d\n",
                                   id, name, count_occurrences(all, name), want);
            wrong++;
        }
    }
    CHECK(wrong == 0);
    CHECK(count_occurrences(all, "name0008q") == 0);
    CHECK(count_occurrences(all, "shop00") == 0);

    free(all);

    // Too long for a tree cell, so it lives in the snapshot. The REPL cuts
    // cells to 15 characters, so read it back directly.
    char long_name[600];
    make_long_name(long_name, sizeof(long_name) - 1);
    Value *val = kv_get(store, "DB:public:TBL:items:5000");
    CHECK(val != NULL);
    if (val) {
        int cols = 0;
        char **values = row_deserialize(val->data, val->size, &cols);
        CHECK(cols == 3 && strcmp(values[1], long_name) == 0);
        row_free_result(values, cols);
    }

    char sql[128];
    snprintf(sql, sizeof(sql), "SELECT * FROM items WHERE id = %d;", ROWS - 1);
    char *one = run_sql(store, session, sql);
    snprintf(name, sizeof(name), "name%04dq", ROWS - 1);
    CHECK(count_occurrences(one, name) == 1);
    free(one);

    char *tags = run_sql(store, session, "SELECT * FROM tags;");
    CHECK(count_occurrences(tags, "crimson") == 1);
    free(tags);

    exec_sql(store, session, "USE shop;");
    char *shop = run_sql(store, session, "SELECT * FROM items;");
    wrong = 0;
    for (int id = 1; id <= SHOP_ROWS; id++) {
        snprintf(name, sizeof(name), "shop%04dq", id);
        if (count_occurrences(shop, name) != 1) wrong++;
    }
    CHECK(wrong == 0);
    CHECK(count_occurrences(shop, "name0") == 0);
    free(shop);
    exec_sql(store, session, "USE public;");
}

static void insert_item(KVStore *store, SessionContext *session, int id, const char *name) {
    char sql[700];
    snprintf(sql, sizeof(sql), "INSERT INTO items VALUES (%d, '%s', %d);", id, name, id * 3);
    exec_sql(store, session, sql);
}

static void phase_write(void) {
    SessionContext session;
    char name[32];
    remove_store_files();
    KVStore *store = open_store(&session);

    exec_sql(store, &session, "CREATE TABLE items (id INT PRIMARY KEY, name TEXT, qty INT);");
    exec_sql(store, &session, "CREATE TABLE tags (tag TEXT PRIMARY KEY, colour TEXT);");
    exec_sql(store, &session, "INSERT INTO tags VALUES ('red', 'crimson');");

    // Descending ids, so every leaf split happens at the left edge.
    for (int id = ROWS; id >= 1; id--) {
        snprintf(name, sizeof(name), "name%04dq", id);
        insert_item(store, &session, id, name);
    }
    char long_name[600];
    make_long_name(long_name, sizeof(long_name) - 1);
    insert_item(store, &session, LONG_ID, long_name);
    exec_sql(store, &session, "UPDATE items SET name = 'renamed0007q' WHERE id = 7;");
    exec_sql(store, &session, "NIKALO SE items JAHAN id = 8;");

    exec_sql(store, &session, "CREATE DATABASE shop;");
    exec_sql(store, &session, "USE shop;");
    exec_sql(store, &session, "CREATE TABLE items (id INT PRIMARY KEY, name TEXT, qty INT);");
    for (int id = 1; id <= SHOP_ROWS; id++) {
        snprintf(name, sizeof(name), "shop%04dq", id);
        insert_item(store, &session, id, name);
    }
    exec_sql(store, &session, "USE public;");

    check_tables(store, &session, 0);
    kv_destroy(store);
}

/*
 * Left open at exit on purpose: the next phase recovers from the log. Not
 * static, so the store stays reachable and leak checkers do not flag it.
 */
KVStore *g_unclosed_store;

static void phase_reopen(void) {
    SessionContext session;
    char name[32];

    // Closing checkpointed: the log is empty and the snapshot has none of
    // the rows that fit in a tree, so they can only come from data.db.
    long size;
    char *log = read_file("inventix.log", &size);
    CHECK(size == 0);
    free(log);
    char *snap = read_file("inventix.snap", &size);
    CHECK(snap != NULL);
    if (snap) {
        CHECK(memmem_count_name(snap, size) == 0);
        free(snap);
    }

    KVStore *store = open_store(&session);
    Value *val = kv_get(store, "DB:public:TBL:items:42");
    CHECK(val != NULL);
    CHECK(kv_get(store, "DB:public:TBL:items:8") == NULL);
    check_tables(store, &session, 0);

    for (int id = ROWS + 1; id <= ROWS + MORE_ROWS; id++) {
        snprintf(name, sizeof(name), "name%04dq", id);
        insert_item(store, &session, id, name);
    }
    exec_sql(store, &session, "UPDATE items SET name = 'renamed0600q' WHERE id = 600;");
    exec_sql(store, &session, "NIKALO SE items JAHAN id = 1;");
    check_tables(store, &session, 1);
    g_unclosed_store = store;
}

static void phase_recover(void) {
    SessionContext session;
    long size;
    char *log = read_file("inventix.log", &size);
    CHECK(size > 0);
    free(log);

    KVStore *store = open_store(&session);
    check_tables(store, &session, 1);
    kv_destroy(store);

    // A second clean reopen reads everything from data.db alone.
    store = open_store(&session);
    check_tables(store, &session, 1);
    kv_destroy(store);
    remove_store_files();
}

/*
 * The parser does not free ASTs or token lists yet (main.c has the same
 * TODO), so LeakSanitizer would fail every SQL phase on them.
 */
/*
 * A data.db that ends in a partial page must not be opened: kv_create returns
 * NULL and leaves the file, and every other store file, as they were.
 */
static void test_partial_page_is_refused(void) {
    remove_store_files();
    FILE *f = fopen("data.db", "wb");
    CHECK(f != NULL);
    if (!f) return;
    for (int i = 0; i < 4097; i++) fputc((i * 13 + 5) & 0xff, f);
    fclose(f);

    KVStore *store = kv_create();
    CHECK(store == NULL);
    if (store) kv_destroy(store);

    long size = 0;
    char *data = read_file("data.db", &size);
    CHECK(data != NULL && size == 4097);
    int same = data != NULL;
    for (long i = 0; data && i < size; i++) {
        if ((unsigned char)data[i] != ((i * 13 + 5) & 0xff)) same = 0;
    }
    CHECK(same);
    free(data);

    FILE *log = fopen("inventix.log", "rb");
    CHECK(log == NULL);
    if (log) fclose(log);
    FILE *ckpt = fopen("data.db.ckpt", "rb");
    CHECK(ckpt == NULL);
    if (ckpt) fclose(ckpt);
    remove_store_files();
}

/*
 * When the final write of data.db fails, kv_destroy must report it and keep
 * the log, so the next open still has every row. Writes are made to fail by
 * reopening the pager's file read-only.
 */
/* Runs one statement and returns what execute_query returned; a statement
 * that does not parse counts as -2. */
static int sql_status(KVStore *store, SessionContext *session, const char *sql) {
    FILE *out = fopen("sql_output.tmp", "w+b");
    if (!out) {
        perror("sql_output.tmp");
        exit(2);
    }
    int status = -2;
    TokenList *tokens = tokenize(sql);
    ASTNode *ast = parse(tokens);
    if (ast) status = execute_query(ast, store, session, out);
    free_token_list(tokens);
    fclose(out);
    remove("sql_output.tmp");
    return status;
}

/* Value of row `row`, column `col` of a captured result set, or NULL. */
static const char *result_cell(const ResultSet *rs, int row, int col) {
    const ResultRow *r = rs ? rs->rows : NULL;
    for (int i = 0; r && i < row; i++) r = r->next;
    if (!r || col >= r->column_count) return NULL;
    return r->values[col];
}

static int cell_is(const ResultSet *rs, int row, int col, const char *want) {
    const char *got = result_cell(rs, row, col);
    return got && strcmp(got, want) == 0;
}

static void test_statement_status_and_captured_rows(void) {
    SessionContext session;
    remove_store_files();
    KVStore *store = open_store(&session);
    CHECK(store != NULL);
    if (!store) return;

    /* Each statement reports whether it failed. */
    CHECK(sql_status(store, &session, "CREATE TABLE pets (id INT PRIMARY KEY, kind TEXT, age INT);") == 0);
    CHECK(sql_status(store, &session, "CREATE TABLE pets (id INT PRIMARY KEY);") == -1);
    CHECK(sql_status(store, &session, "INSERT INTO pets VALUES (1, 'cat', 4), (2, 'dog', 7), (3, 'cat', 2);") == 0);
    CHECK(sql_status(store, &session, "INSERT INTO pets VALUES (2, 'owl', 1);") == -1);
    CHECK(sql_status(store, &session, "SELECT * FROM nothing;") == -1);
    CHECK(sql_status(store, &session, "UPDATE pets SET kind = 'fox' WHERE id = 99;") == -1);
    CHECK(sql_status(store, &session, "USE nowhere;") == -1);
    /* A failure does not stick to the next statement. */
    CHECK(sql_status(store, &session, "SELECT * FROM pets;") == 0);
    CHECK(session.results == NULL);

    /* In capture mode SELECT hands its rows over instead of printing. */
    session.capture_results = 1;
    char *printed = run_sql(store, &session, "SELECT * FROM pets ORDER BY id;");
    CHECK(count_occurrences(printed, "cat") == 0);
    free(printed);
    ResultSet *rs = session.results;
    CHECK(rs != NULL && rs->column_count == 3 && rs->row_count == 3);
    if (rs && rs->column_count == 3) {
        CHECK(strcmp(rs->column_names[0], "id") == 0);
        CHECK(strcmp(rs->column_names[2], "age") == 0);
    }
    CHECK(cell_is(rs, 0, 0, "1") && cell_is(rs, 1, 1, "dog") && cell_is(rs, 2, 2, "2"));

    /* A full scan without ORDER BY or LIMIT is captured too. */
    exec_sql(store, &session, "SELECT kind FROM pets WHERE id = 2;");
    rs = session.results;
    CHECK(rs != NULL && rs->row_count == 1 && rs->column_count == 1);
    CHECK(cell_is(rs, 0, 0, "dog"));

    /* Grouped rows are captured and ordered like any others; they used to be
     * dropped whenever the query also had ORDER BY or LIMIT. */
    exec_sql(store, &session, "SELECT kind, COUNT(*) FROM pets GROUP BY kind ORDER BY kind;");
    rs = session.results;
    CHECK(rs != NULL && rs->row_count == 2);
    CHECK(cell_is(rs, 0, 0, "cat") && cell_is(rs, 0, 1, "2"));
    CHECK(cell_is(rs, 1, 0, "dog") && cell_is(rs, 1, 1, "1"));

    session.capture_results = 0;
    char *grouped = run_sql(store, &session, "SELECT kind, COUNT(*) FROM pets GROUP BY kind LIMIT 5;");
    CHECK(count_occurrences(grouped, "cat") == 1 && count_occurrences(grouped, "dog") == 1);
    free(grouped);

    if (session.results) result_set_free(session.results);
    session.results = NULL;
    CHECK(kv_destroy(store) == 0);
    remove_store_files();
}

static void test_failed_final_flush_keeps_the_log(void) {
    enum { N = 40 };
    char sql[160], name[32];
    SessionContext session;
    remove_store_files();

    KVStore *store = open_store(&session);
    CHECK(store != NULL);
    if (!store) return;
    exec_sql(store, &session, "CREATE TABLE flushed (id INT PRIMARY KEY, name TEXT);");
    for (int id = 1; id <= N; id++) {
        snprintf(sql, sizeof(sql), "INSERT INTO flushed VALUES (%d, 'flush%04dq');", id, id);
        exec_sql(store, &session, sql);
    }
    long log_before = -1;
    free(read_file("inventix.log", &log_before));
    CHECK(log_before > 0);

    Pager *pager = kv_tree_file(store)->pager->pager;
    fclose(pager->file_descriptor);
    pager->file_descriptor = fopen("data.db", "rb");
    CHECK(pager->file_descriptor != NULL);
    CHECK(kv_destroy(store) == -1);

    long log_after = -1;
    free(read_file("inventix.log", &log_after));
    CHECK(log_after == log_before);

    /* The next open replays the log and every row is back. */
    store = open_store(&session);
    CHECK(store != NULL);
    if (!store) return;
    char *all = run_sql(store, &session, "SELECT * FROM flushed;");
    int wrong = 0;
    for (int id = 1; id <= N; id++) {
        snprintf(name, sizeof(name), "flush%04dq", id);
        if (count_occurrences(all, name) != 1) wrong++;
    }
    free(all);
    CHECK(wrong == 0);
    CHECK(kv_destroy(store) == 0);

    /* After a clean close the log is empty. */
    free(read_file("inventix.log", &log_after));
    CHECK(log_after == 0);
    remove_store_files();
}

const char *__lsan_default_suppressions(void);
const char *__lsan_default_suppressions(void) {
    return "leak:create_node\nleak:parse\nleak:tokenize\n";
}

int main(int argc, char **argv) {
    enter_scratch_dir();
    config_init_defaults(&g_config);
    txn_manager_init();

    if (argc > 1 && strcmp(argv[1], "--write") == 0) {
        phase_write();
    } else if (argc > 1 && strcmp(argv[1], "--reopen") == 0) {
        phase_reopen();
    } else if (argc > 1 && strcmp(argv[1], "--recover") == 0) {
        phase_recover();
    } else if (argc > 1) {
        fprintf(stderr, "usage: test_storage [--write|--reopen|--recover]\n");
        return 2;
    } else {
        test_many_keys_and_deletes();
        test_partial_page_is_refused();
        test_failed_final_flush_keeps_the_log();
        test_statement_status_and_captured_rows();
    }

    if (g_failures) {
        fprintf(stderr, "test_storage: %d of %d checks failed\n", g_failures, g_checks);
        return 1;
    }
    printf("test_storage: all %d checks passed\n", g_checks);
    return 0;
}
