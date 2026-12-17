#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <pthread.h>
#include "storage.h"
#include "btree.h"  // Integration: Include B+ Tree
#include "config.h" // Configuration System
#include "logger.h" // Logging System

// Configuration-based values - using helper functions for string paths
static int get_initial_capacity() {
    return g_config.config_loaded ? CFG_STORAGE.initial_capacity : 1024;
}

static const char* get_log_file() {
    return g_config.config_loaded ? CFG_STORAGE.log_file : "inventix.log";
}

static const char* get_snap_file() {
    return g_config.config_loaded ? CFG_STORAGE.snap_file : "inventix.snap";
}

static int get_checkpoint_threshold() {
    return g_config.config_loaded ? (CFG_STORAGE.checkpoint_threshold_kb * 1024) : (2 * 1024 * 1024);
}

// Open-addressing hash table with linear probing. Values live on the heap so
// the Value pointers kv_get hands out stay valid when the table grows.
typedef struct {
    char *key;
    Value *val;
    int occupied; // 0 or 1
    int in_tree;  // The row is stored in a B+ tree, so snapshots leave it out
} KVEntry;

// Forward Declaration
typedef struct Index Index;
typedef struct SkipNode SkipNode;

// One B+ tree per table, all in data.db. The tree on page 0 is a catalog
// with one row per table tree: CATALOG_MAGIC, the tree's root page and the
// key prefix it holds ("DB:<db>:TBL:<table>").
typedef struct RowTree {
    char *name;
    Table table;
    struct RowTree *next;
} RowTree;

struct KVStore {
    KVEntry *entries;
    int capacity;
    int count;
    FILE *log_fp;
    long log_size; // Track AOF size for auto-checkpoint
    pthread_mutex_t lock;
    Index *indexes; // Linked list of active indexes
    Table *btree_table; // data.db; its own tree is the catalog
    RowTree *trees;     // Table trees listed in the catalog
    uint32_t next_tree_id;
};

// ---------------------------------------------------------
// STORAGE ENGINE WITH SKIP LIST INDEX
// ---------------------------------------------------------

// MAX_LEVEL from config (default 6 if not loaded)
#define MAX_LEVEL (g_config.config_loaded ? CFG_STORAGE.skip_list_max_level : 6)

typedef struct SkipNode {
    char *value; // Indexed Value (e.g. "Ali")
    char *pk;    // Primary Key (e.g. "TBL:users:1")
    struct SkipNode **forward;
} SkipNode;

typedef struct Index {
    char *table;
    char *column;
    int level;
    SkipNode *header;
    struct Index *next;
} Index;

struct IndexBuilderCtx {
    Index *index;
};

// Forward Declarations
void kv_add_to_index(Index *idx, const char *val, const char *pk);
SkipNode* create_skip_node(int level, const char *value, const char *pk);
int kv_snapshot_internal(KVStore *store);
void kv_recover(KVStore *store);
int kv_put_internal(KVStore *store, const char *key, void *data, size_t size, ValueType type);


// Helper Hash
unsigned long hash(const char *str) {
    unsigned long hash = 5381;
    int c;
    while ((c = *str++))
        hash = ((hash << 5) + hash) + c;
    return hash;
}

SkipNode* create_skip_node(int level, const char *value, const char *pk) {
    SkipNode *n = malloc(sizeof(SkipNode));
    n->value = strdup(value);
    n->pk = strdup(pk);
    n->forward = malloc(sizeof(SkipNode*) * (level + 1));
    memset(n->forward, 0, sizeof(SkipNode*) * (level + 1));
    return n;
}

void kv_create_index(KVStore *store, const char *table, const char *col) {
    Index *idx = malloc(sizeof(Index));
    idx->table = strdup(table);
    idx->column = strdup(col);
    idx->level = 0;
    idx->header = create_skip_node(MAX_LEVEL, "", ""); // Sentinel
    idx->next = store->indexes;
    store->indexes = idx;
    
    // Future Note: Backfill logic removed to avoid dependency loop with executor.
    // Indexes will only contain new data inserted from this point on.
}

void kv_add_to_index(Index *idx, const char *val, const char *pk) {
    if (!idx || !val || !pk) return;
    
    SkipNode *update[MAX_LEVEL + 1];
    SkipNode *x = idx->header;
    
    for (int i = idx->level; i >= 0; i--) {
        while (x->forward[i] && strcmp(x->forward[i]->value, val) < 0) {
            x = x->forward[i];
        }
        update[i] = x;
    }
    
    int lvl = 0;
    while (rand() % 2 && lvl < MAX_LEVEL) lvl++;
    if (lvl > idx->level) {
        for (int i = idx->level + 1; i <= lvl; i++) {
            update[i] = idx->header;
        }
        idx->level = lvl;
    }
    
    x = create_skip_node(lvl, val, pk);
    for (int i = 0; i <= lvl; i++) {
        x->forward[i] = update[i]->forward[i];
        update[i]->forward[i] = x;
    }
}

// Search Index returns PK or NULL
char* kv_search_index(KVStore *store, const char *table, const char *col, const char *val) {
    Index *idx = store->indexes;
    while(idx) {
        if (strcmp(idx->table, table) == 0 && strcmp(idx->column, col) == 0) break;
        idx = idx->next;
    }
    if (!idx) return NULL; // No index
    
    SkipNode *x = idx->header;
    for (int i = idx->level; i >= 0; i--) {
        while (x->forward[i] && strcmp(x->forward[i]->value, val) < 0) {
            x = x->forward[i];
        }
    }
    x = x->forward[0];
    
    if (x && strcmp(x->value, val) == 0) {
        return x->pk; // Found
    }
    return NULL;
}

int kv_has_index(KVStore *store, const char *table, const char *col) {
    Index *idx = store->indexes;
    while(idx) {
        if (strcmp(idx->table, table) == 0 && strcmp(idx->column, col) == 0) return 1;
        idx = idx->next;
    }
    return 0;
}

// Range Search (scan start point)
SkipNode* kv_search_index_range(KVStore *store, const char *table, const char *col, const char *val) {
    Index *idx = store->indexes;
    while(idx) {
        if (strcmp(idx->table, table) == 0 && strcmp(idx->column, col) == 0) break;
        idx = idx->next;
    }
    if (!idx) return NULL;
    
    SkipNode *x = idx->header;
    for (int i = idx->level; i >= 0; i--) {
        while (x->forward[i] && strcmp(x->forward[i]->value, val) < 0) {
            x = x->forward[i];
        }
    }
    return x->forward[0];
}

void kv_scan_index_range(KVStore *store, const char *table, const char *col, const char *start_val, int inclusive, IndexRangeCallback cb, void *ctx) {
    SkipNode *node = kv_search_index_range(store, table, col, start_val);
    while (node) {
        if (!inclusive && strcmp(node->value, start_val) == 0) {
            node = node->forward[0];
            continue;
        }
        if (!cb(node->pk, node->value, ctx)) break; // Stop if cb returns 0
        node = node->forward[0];
    }
}

void kv_update_indexes(KVStore *store, const char *table, const char *pk, const char *row_str) {
    Index *idx = store->indexes;
    while(idx) {
        if (strcmp(idx->table, table) == 0) {
            // Safe parsing
            char *copy = strdup(row_str);
            char *tok = strtok(copy, ";");
            while(tok) {
                 char *colon = strchr(tok, ':');
                 if (colon) {
                     *colon = 0;
                     if (strcmp(tok, idx->column) == 0) {
                         // Found col
                         char *val = colon + 1;
                         kv_add_to_index(idx, val, pk);
                     }
                 }
                 tok = strtok(NULL, ";");
            }
            free(copy);
        }
        idx = idx->next;
    }
}

void kv_append_log(KVStore *store, int op_type, const char *key, void *data, size_t size, ValueType vtype) {
    if (!store->log_fp) return;
    
    // Op: 1=PUT, 2=DELETE
    fputc(op_type, store->log_fp);
    store->log_size += 1;
    
    int klen = strlen(key);
    fwrite(&klen, sizeof(int), 1, store->log_fp);
    fwrite(key, 1, klen, store->log_fp);
    store->log_size += sizeof(int) + klen;

    if (op_type == 1) { // PUT
        fwrite(&size, sizeof(size_t), 1, store->log_fp);
        fwrite(&vtype, sizeof(ValueType), 1, store->log_fp);
        fwrite(data, 1, size, store->log_fp);
        store->log_size += sizeof(size_t) + sizeof(ValueType) + size;
    }
    
    fflush(store->log_fp);

    // Auto Checkpoint logic
    if (store->log_size > get_checkpoint_threshold()) {
        LOG_STORAGE(LOG_LEVEL_INFO, "Auto-Checkpoint triggered (Log Size: %ld bytes)", store->log_size);
        kv_snapshot_internal(store);
    }
}

static int kv_home_slot(KVStore *store, const char *key) {
    return (int)(hash(key) % (unsigned long)store->capacity);
}

// Slot holding `key`, or -1. Caller holds the lock.
static int kv_find_slot(KVStore *store, const char *key) {
    int idx = kv_home_slot(store, key);
    for (int probes = 0; probes < store->capacity && store->entries[idx].occupied; probes++) {
        if (strcmp(store->entries[idx].key, key) == 0) {
            return idx;
        }
        idx = (idx + 1) % store->capacity;
    }
    return -1;
}

// Places an entry into a table known to have a free slot and not to hold
// its key, and returns the slot.
static int kv_place_entry(KVStore *store, KVEntry entry) {
    int idx = kv_home_slot(store, entry.key);
    while (store->entries[idx].occupied) {
        idx = (idx + 1) % store->capacity;
    }
    store->entries[idx] = entry;
    store->entries[idx].occupied = 1;
    return idx;
}

// Doubles the table once it is three quarters full, so probe chains stay
// short and there is always a free slot. Returns -1 if memory runs out.
static int kv_reserve_one(KVStore *store) {
    if ((long)(store->count + 1) * 4 <= (long)store->capacity * 3) {
        return 0;
    }
    int old_capacity = store->capacity;
    KVEntry *old_entries = store->entries;
    KVEntry *entries = calloc((size_t)old_capacity * 2, sizeof(KVEntry));
    if (!entries) {
        return (store->count < old_capacity) ? 0 : -1;
    }
    store->entries = entries;
    store->capacity = old_capacity * 2;
    for (int i = 0; i < old_capacity; i++) {
        if (old_entries[i].occupied) {
            kv_place_entry(store, old_entries[i]);
        }
    }
    free(old_entries);
    return 0;
}

// Internal put without logging or locking. An existing key keeps its Value
// struct and only swaps the data. Returns the slot (with in_tree cleared),
// or -1 if memory ran out.
int kv_put_internal(KVStore *store, const char *key, void *data, size_t size, ValueType type) {
    void *copy = malloc(size ? size : 1);
    if (!copy) {
        LOG_STORAGE(LOG_LEVEL_ERROR, "Out of memory storing %s", key);
        return -1;
    }
    memcpy(copy, data, size);

    int idx = kv_find_slot(store, key);
    if (idx >= 0) {
        Value *val = store->entries[idx].val;
        free(val->data);
        val->data = copy;
        val->size = size;
        val->type = type;
        store->entries[idx].in_tree = 0;
        return idx;
    }

    Value *val = malloc(sizeof(Value));
    char *key_copy = strdup(key);
    if (!val || !key_copy || kv_reserve_one(store) != 0) {
        LOG_STORAGE(LOG_LEVEL_ERROR, "Out of memory storing %s", key);
        free(val);
        free(key_copy);
        free(copy);
        return -1;
    }
    val->data = copy;
    val->size = size;
    val->type = type;
    KVEntry entry = { key_copy, val, 1, 0 };
    idx = kv_place_entry(store, entry);
    store->count++;
    return idx;
}

// Removes `key` without logging or locking. Later entries of the same probe
// chain shift back into the gap, so lookups never stop early at it.
// Returns 1 if the key was present.
static int kv_delete_internal(KVStore *store, const char *key) {
    int hole = kv_find_slot(store, key);
    if (hole < 0) {
        return 0;
    }
    free(store->entries[hole].key);
    free(store->entries[hole].val->data);
    free(store->entries[hole].val);
    store->entries[hole].occupied = 0;
    store->count--;

    int idx = (hole + 1) % store->capacity;
    while (store->entries[idx].occupied) {
        int home = kv_home_slot(store, store->entries[idx].key);
        // The entry may move into the hole unless its home slot lies
        // cyclically in (hole, idx].
        int stays = (hole <= idx) ? (home > hole && home <= idx)
                                  : (home > hole || home <= idx);
        if (!stays) {
            store->entries[hole] = store->entries[idx];
            store->entries[idx].occupied = 0;
            hole = idx;
        }
        idx = (idx + 1) % store->capacity;
    }
    return 1;
}

// ---------------------------------------------------------
// TABLE ROWS IN B+ TREES
// ---------------------------------------------------------
// A row key "DB:<db>:TBL:<table>:<id>" (or "TBL:<table>:<id>") whose id is
// a decimal number from 1 to 2^32-1 is stored in that table's tree under
// the id. The row data is prefixed with its length; rows that do not fit in
// a tree cell, and keys with other ids, stay in the snapshot as before.
// The log still records every write, and replaying it rewrites the tree,
// so rows written since the last checkpoint survive a crash.

#define TREE_FILE "data.db"
// Copy of TREE_FILE as of the last checkpoint. Dirty pages reach TREE_FILE
// whenever the buffer pool evicts them, so after a crash the file can hold
// half of a split; the copy plus the log rebuilds a consistent tree.
#define TREE_CHECKPOINT_FILE "data.db.ckpt"

#define CATALOG_MAGIC "IXTREE01"
#define CATALOG_MAGIC_SIZE 8
#define CATALOG_NAME_OFFSET (CATALOG_MAGIC_SIZE + sizeof(uint32_t))
#define CATALOG_NAME_MAX (ROW_SIZE - CATALOG_NAME_OFFSET - 1)

#define TREE_ROW_HEADER sizeof(uint32_t)
#define TREE_ROW_MAX_DATA (ROW_SIZE - TREE_ROW_HEADER)
// Length stored for a deleted row. The tree cannot remove cells yet, so a
// delete leaves this marker in place of the row.
#define TREE_ROW_DELETED UINT32_MAX

// Splits a row key into its tree name (everything before the last colon)
// and id. Returns the name length, or 0 if the key does not belong in a tree.
static size_t row_key_split(const char *key, uint32_t *id) {
    if (strncmp(key, "TBL:", 4) != 0 &&
        (strncmp(key, "DB:", 3) != 0 || !strstr(key, ":TBL:"))) {
        return 0;
    }
    const char *colon = strrchr(key, ':');
    const char *digits = colon + 1;
    size_t len = strlen(digits);
    // One spelling per id: no sign, no leading zeros, at most 10 digits.
    if (len == 0 || len > 10 || digits[0] == '0' || strspn(digits, "0123456789") != len) {
        return 0;
    }
    unsigned long long value = strtoull(digits, NULL, 10);
    if (value > UINT32_MAX) {
        return 0;
    }
    size_t name_len = (size_t)(colon - key);
    if (name_len > CATALOG_NAME_MAX) {
        return 0;
    }
    *id = (uint32_t)value;
    return name_len;
}

static RowTree* row_tree_find(KVStore *store, const char *name, size_t name_len) {
    for (RowTree *tree = store->trees; tree; tree = tree->next) {
        if (strlen(tree->name) == name_len && memcmp(tree->name, name, name_len) == 0) {
            return tree;
        }
    }
    return NULL;
}

static RowTree* row_tree_add(KVStore *store, const char *name, size_t name_len, uint32_t root) {
    RowTree *tree = malloc(sizeof(RowTree));
    char *copy = malloc(name_len + 1);
    if (!tree || !copy) {
        free(tree);
        free(copy);
        return NULL;
    }
    memcpy(copy, name, name_len);
    copy[name_len] = '\0';
    tree->name = copy;
    tree->table.root_page_num = root;
    tree->table.pager = store->btree_table->pager;
    tree->next = store->trees;
    store->trees = tree;
    return tree;
}

// Creates a tree for `name` and records it in the catalog.
static RowTree* row_tree_create(KVStore *store, const char *name, size_t name_len) {
    uint32_t root = btree_alloc_root(store->btree_table);
    if (root == UINT32_MAX) {
        return NULL;
    }
    Row entry;
    memset(&entry, 0, sizeof(entry));
    memcpy(entry.data, CATALOG_MAGIC, CATALOG_MAGIC_SIZE);
    memcpy(entry.data + CATALOG_MAGIC_SIZE, &root, sizeof(root));
    memcpy(entry.data + CATALOG_NAME_OFFSET, name, name_len);

    uint32_t tree_id = store->next_tree_id;
    Cursor *cursor = table_find(store->btree_table, tree_id);
    int rc = leaf_node_insert(cursor, tree_id, &entry);
    free(cursor);
    if (rc != 0) {
        return NULL;
    }
    store->next_tree_id++;
    return row_tree_add(store, name, name_len, root);
}

// Writes a row, or the deleted marker when data is NULL. Returns 0 on success.
static int row_tree_write(RowTree *tree, uint32_t id, const void *data, size_t size) {
    Row row;
    memset(&row, 0, sizeof(row));
    uint32_t stored_size = data ? (uint32_t)size : TREE_ROW_DELETED;
    memcpy(row.data, &stored_size, TREE_ROW_HEADER);
    if (data) {
        memcpy(row.data + TREE_ROW_HEADER, data, size);
    }
    Cursor *cursor = table_find(&tree->table, id);
    int rc = leaf_node_insert(cursor, id, &row);
    free(cursor);
    return rc;
}

// Reads a live row into `row`; returns its length, or -1 if there is none.
static long row_tree_read(RowTree *tree, uint32_t id, Row *row) {
    if (!btree_get(&tree->table, id, row)) {
        return -1;
    }
    uint32_t size;
    memcpy(&size, row->data, TREE_ROW_HEADER);
    if (size == TREE_ROW_DELETED || size > TREE_ROW_MAX_DATA) {
        return -1;
    }
    return (long)size;
}

// Marks a row deleted if its table's tree holds it.
static void row_tree_delete(KVStore *store, const char *key) {
    uint32_t id;
    size_t name_len = row_key_split(key, &id);
    if (!name_len) return;
    RowTree *tree = row_tree_find(store, key, name_len);
    Row row;
    if (tree && row_tree_read(tree, id, &row) >= 0 && row_tree_write(tree, id, NULL, 0) != 0) {
        LOG_STORAGE(LOG_LEVEL_ERROR, "Could not mark row %s deleted in its B+ tree", key);
    }
}

// Writes a row to its table's tree if it belongs there. A row that no longer
// fits (or is no longer a row) is marked deleted in the tree instead.
// Returns 1 if the tree now holds the row.
static int row_tree_put(KVStore *store, const char *key, const void *data, size_t size, ValueType type) {
    uint32_t id;
    size_t name_len = row_key_split(key, &id);
    if (!name_len) return 0;
    if (type != VAL_TYPE_ROW || size > TREE_ROW_MAX_DATA) {
        row_tree_delete(store, key);
        return 0;
    }
    RowTree *tree = row_tree_find(store, key, name_len);
    if (!tree) {
        tree = row_tree_create(store, key, name_len);
    }
    if (!tree || row_tree_write(tree, id, data, size) != 0) {
        LOG_STORAGE(LOG_LEVEL_ERROR, "B+ tree is full, row %s is kept in the snapshot instead", key);
        row_tree_delete(store, key);
        return 0;
    }
    return 1;
}

// Copies `from` to `to` through a temporary file, so `to` is either the old
// copy or the complete new one. Returns 0 on success.
static int copy_file_atomically(const char *from, const char *to) {
    char tmp[512];
    snprintf(tmp, sizeof(tmp), "%s.tmp", to);
    FILE *in = fopen(from, "rb");
    if (!in) return -1;
    FILE *out = fopen(tmp, "wb");
    if (!out) {
        fclose(in);
        return -1;
    }
    char buf[8192];
    size_t n;
    int failed = 0;
    while ((n = fread(buf, 1, sizeof(buf), in)) > 0) {
        if (fwrite(buf, 1, n, out) != n) {
            failed = 1;
            break;
        }
    }
    if (ferror(in)) failed = 1;
    fclose(in);
    if (fclose(out) != 0) failed = 1;
    if (!failed) {
        remove(to); // rename does not replace an existing file on Windows
        failed = rename(tmp, to) != 0;
    }
    if (failed) remove(tmp);
    return failed ? -1 : 0;
}

static long file_size(const char *path) {
    FILE *f = fopen(path, "rb");
    if (!f) return -1;
    fseek(f, 0, SEEK_END);
    long size = ftell(f);
    fclose(f);
    return size;
}

// A clean shutdown checkpoints and leaves the log empty. A non-empty log
// means the process stopped early, so TREE_FILE may be half written: go back
// to the checkpoint copy (or to an empty file if there is none yet), and let
// the log replay every write made since.
static void restore_tree_file_after_crash(void) {
    if (file_size(get_log_file()) <= 0) {
        return;
    }
    FILE *ckpt = fopen(TREE_CHECKPOINT_FILE, "rb");
    if (ckpt) {
        fclose(ckpt);
        if (copy_file_atomically(TREE_CHECKPOINT_FILE, TREE_FILE) == 0) {
            LOG_STORAGE(LOG_LEVEL_WARN, "Log is not empty; restored %s from %s", TREE_FILE, TREE_CHECKPOINT_FILE);
            return;
        }
        LOG_STORAGE(LOG_LEVEL_ERROR, "Could not restore %s from %s", TREE_FILE, TREE_CHECKPOINT_FILE);
        return;
    }
    remove(TREE_FILE);
    LOG_STORAGE(LOG_LEVEL_WARN, "Log is not empty and there is no checkpoint; rebuilding %s from the log", TREE_FILE);
}

// Applies a put to the cache and the trees, without logging or locking.
static void kv_apply_put(KVStore *store, const char *key, void *data, size_t size, ValueType type) {
    int in_tree = row_tree_put(store, key, data, size, type);
    int idx = kv_put_internal(store, key, data, size, type);
    if (idx >= 0) {
        store->entries[idx].in_tree = in_tree;
    }
}

// Reads every table tree listed in the catalog into the cache.
static void kv_load_trees(KVStore *store) {
    Table *catalog = store->btree_table;
    uint32_t num_pages = catalog->pager->pager->num_pages;
    store->next_tree_id = 1;

    Cursor *entry_cursor = table_start(catalog);
    while (!entry_cursor->end_of_table) {
        uint32_t tree_id;
        Row entry;
        cursor_read(entry_cursor, &tree_id, &entry);
        cursor_advance(entry_cursor);
        if (tree_id >= store->next_tree_id) {
            store->next_tree_id = tree_id + 1;
        }

        uint32_t root;
        memcpy(&root, entry.data + CATALOG_MAGIC_SIZE, sizeof(root));
        const char *name = (const char *)entry.data + CATALOG_NAME_OFFSET;
        const char *name_end = memchr(name, '\0', CATALOG_NAME_MAX + 1);
        size_t name_len = name_end ? (size_t)(name_end - name) : CATALOG_NAME_MAX + 1;
        if (memcmp(entry.data, CATALOG_MAGIC, CATALOG_MAGIC_SIZE) != 0 ||
            root == 0 || root >= num_pages || name_len == 0 || name_len > CATALOG_NAME_MAX) {
            LOG_STORAGE(LOG_LEVEL_ERROR, "Skipping unreadable catalog entry %u in data.db", tree_id);
            continue;
        }
        RowTree *tree = row_tree_add(store, name, name_len, root);
        if (!tree) {
            LOG_STORAGE(LOG_LEVEL_ERROR, "Out of memory loading table tree %s", name);
            continue;
        }

        char key[CATALOG_NAME_MAX + 16];
        Cursor *row_cursor = table_start(&tree->table);
        while (!row_cursor->end_of_table) {
            uint32_t id;
            Row row;
            cursor_read(row_cursor, &id, &row);
            cursor_advance(row_cursor);
            uint32_t size;
            memcpy(&size, row.data, TREE_ROW_HEADER);
            if (size == TREE_ROW_DELETED) continue;
            if (size > TREE_ROW_MAX_DATA) {
                LOG_STORAGE(LOG_LEVEL_ERROR, "Skipping row %u of %s with bad length %u", id, tree->name, size);
                continue;
            }
            snprintf(key, sizeof(key), "%s:%u", tree->name, (unsigned)id);
            int idx = kv_put_internal(store, key, row.data + TREE_ROW_HEADER, size, VAL_TYPE_ROW);
            if (idx >= 0) {
                store->entries[idx].in_tree = 1;
            }
        }
        free(row_cursor);
    }
    free(entry_cursor);
}

void kv_put(KVStore *store, const char *key, void *data, size_t size, ValueType type) {
    pthread_mutex_lock(&store->lock);
    kv_apply_put(store, key, data, size, type);
    kv_append_log(store, 1, key, data, size, type);
    pthread_mutex_unlock(&store->lock);
}

// Table rows are looked up in the cache first and then in their tree; a
// row found in the tree is added to the cache.
Value* kv_get(KVStore *store, const char *key) {
    pthread_mutex_lock(&store->lock);
    int idx = kv_find_slot(store, key);
    if (idx < 0) {
        uint32_t id;
        size_t name_len = row_key_split(key, &id);
        RowTree *tree = name_len ? row_tree_find(store, key, name_len) : NULL;
        Row row;
        long size = tree ? row_tree_read(tree, id, &row) : -1;
        if (size >= 0) {
            idx = kv_put_internal(store, key, row.data + TREE_ROW_HEADER, (size_t)size, VAL_TYPE_ROW);
            if (idx >= 0) {
                store->entries[idx].in_tree = 1;
            }
        }
    }
    Value *val = (idx >= 0) ? store->entries[idx].val : NULL;
    pthread_mutex_unlock(&store->lock);
    return val;
}

void kv_delete(KVStore *store, const char *key) {
    pthread_mutex_lock(&store->lock);
    int in_cache = kv_delete_internal(store, key);
    row_tree_delete(store, key);
    if (in_cache) {
        kv_append_log(store, 2, key, NULL, 0, 0); // DELETE
    }
    pthread_mutex_unlock(&store->lock);
}

void kv_iterate(KVStore *store, KVIteratorCallback callback, void *ctx) {
    // Should lock iterate, but might be slow. Locking for safety.
    pthread_mutex_lock(&store->lock);
    for(int i=0; i<store->capacity; i++) {
        if (store->entries[i].occupied) {
            callback(store->entries[i].key, store->entries[i].val, ctx);
        }
    }
    pthread_mutex_unlock(&store->lock);
}

// Checkpoint: writes every dirty tree page to data.db and copies it to
// data.db.ckpt, then writes a snapshot of the keys the trees do not hold,
// then empties the log. Returns 0, or -1 if any step failed; the log is
// then kept, so the next open replays it.
int kv_snapshot_internal(KVStore *store) {
    // Internal function - assumes lock is already held
    if (store->btree_table) {
        if (buffer_pool_flush_all(store->btree_table->pager) != 0) {
            // data.db may now hold some of the new pages but not all of them.
            // Keep the log and the previous checkpoint so a restart can rebuild.
            LOG_STORAGE(LOG_LEVEL_ERROR, "Could not write every page of %s, keeping the log", TREE_FILE);
            return -1;
        }
        if (copy_file_atomically(TREE_FILE, TREE_CHECKPOINT_FILE) != 0) {
            LOG_STORAGE(LOG_LEVEL_ERROR, "Could not copy %s to %s, keeping the log", TREE_FILE, TREE_CHECKPOINT_FILE);
            return -1;
        }
    }

    // Get file paths from config
    const char *snap_path = get_snap_file();
    char snap_tmp[512];
    snprintf(snap_tmp, sizeof(snap_tmp), "%s.tmp", snap_path);
    
    // Write tmp file first for atomic rename
    FILE *snap = fopen(snap_tmp, "wb");
    if (!snap) {
         LOG_STORAGE(LOG_LEVEL_ERROR, "Could not write %s, keeping the log", snap_tmp);
         return -1;
    }
    
    int valid_count = 0;
    for(int i=0; i<store->capacity; i++) {
        if (store->entries[i].occupied && !store->entries[i].in_tree) valid_count++;
    }
    
    fwrite(&valid_count, sizeof(int), 1, snap);
    for(int i=0; i<store->capacity; i++) {
        if (store->entries[i].occupied && !store->entries[i].in_tree) {
            int klen = strlen(store->entries[i].key);
            fwrite(&klen, sizeof(int), 1, snap);
            fwrite(store->entries[i].key, 1, klen, snap);
            
            size_t size = store->entries[i].val->size;
            fwrite(&size, sizeof(size_t), 1, snap);
            ValueType vtype = store->entries[i].val->type;
            fwrite(&vtype, sizeof(ValueType), 1, snap);
            fwrite(store->entries[i].val->data, 1, size, snap);
        }
    }
    fflush(snap);
    fclose(snap);
    
    // Atomic Swap
    if (store->log_fp) {
        fclose(store->log_fp);
        store->log_fp = NULL;
    }
    remove(snap_path);
    rename(snap_tmp, snap_path);
    
    // Reset Log
    const char *log_path = get_log_file();
    FILE *truncated = fopen(log_path, "wb");
    if (truncated) fclose(truncated);
    store->log_fp = fopen(log_path, "ab");
    store->log_size = 0; // Reset Auto-Checkpoint counter
    return 0;
}

// The Table for data.db: its own tree is the catalog and its pager holds
// every table tree. Not in storage.h, which does not include btree.h; the
// storage tests declare it to make writes to data.db fail.
Table *kv_tree_file(KVStore *store);
Table *kv_tree_file(KVStore *store) {
    return store->btree_table;
}

int kv_snapshot(KVStore *store) {
    pthread_mutex_lock(&store->lock);
    int rc = kv_snapshot_internal(store);
    pthread_mutex_unlock(&store->lock);
    return rc;
}

void kv_recover(KVStore *store) {
    // 1. Load Snapshot
    const char *snap_path = get_snap_file();
    FILE *snap = fopen(snap_path, "rb");
    if (snap) {
        LOG_STORAGE(LOG_LEVEL_INFO, "Loading snapshot from %s", snap_path);
        int count;
        if (fread(&count, sizeof(int), 1, snap) > 0) {
            for(int i=0; i<count; i++) {
                int klen;
                fread(&klen, sizeof(int), 1, snap);
                char *key = malloc(klen + 1);
                fread(key, 1, klen, snap);
                key[klen] = 0;
                
                size_t size;
                fread(&size, sizeof(size_t), 1, snap);
                ValueType vtype;
                fread(&vtype, sizeof(ValueType), 1, snap);
                
                void *data = malloc(size);
                fread(data, 1, size, snap);
                
                kv_apply_put(store, key, data, size, vtype);
                
                free(key);
                free(data);
            }
        }
        fclose(snap);
    }

    // 2. Replay Log
    const char *log_path = get_log_file();
    FILE *log = fopen(log_path, "rb");
    if (log) {
        LOG_STORAGE(LOG_LEVEL_INFO, "Replaying WAL from %s", log_path);
        while(1) {
            int op = fgetc(log);
            if (op == EOF) break;
            
            int klen;
            if (fread(&klen, sizeof(int), 1, log) < 1) break;
            char *key = malloc(klen + 1);
            fread(key, 1, klen, log);
            key[klen] = 0;
            
            if (op == 1) { // PUT
                size_t size;
                fread(&size, sizeof(size_t), 1, log);
                ValueType vtype;
                fread(&vtype, sizeof(ValueType), 1, log);
                void *data = malloc(size);
                fread(data, 1, size, log);
                
                kv_apply_put(store, key, data, size, vtype);
                free(data);
            } else if (op == 2) { // DELETE
                kv_delete_internal(store, key);
                row_tree_delete(store, key);
            }
            free(key);
        }
        fclose(log);
    }
}

// Returns NULL if data.db cannot be opened, for example when it is not a
// whole number of pages; the files on disk are then left as they were.
KVStore* kv_create() {
    KVStore *store = malloc(sizeof(KVStore));
    store->capacity = get_initial_capacity();
    if (store->capacity < 16) store->capacity = 16;
    store->count = 0;
    store->entries = calloc(store->capacity, sizeof(KVEntry));
    store->indexes = NULL;
    store->log_fp = NULL;
    store->log_size = 0;
    pthread_mutex_init(&store->lock, NULL);
    
    // Table rows come from data.db first; the snapshot and log then bring
    // in everything else and any writes since the last checkpoint.
    store->trees = NULL;
    restore_tree_file_after_crash();
    store->btree_table = db_open(TREE_FILE);
    if (!store->btree_table) {
        // db_open has said why on stderr. Stop before the log is replayed
        // or opened, so nothing on disk changes.
        LOG_STORAGE(LOG_LEVEL_ERROR, "Could not open %s", TREE_FILE);
        pthread_mutex_destroy(&store->lock);
        free(store->entries);
        free(store);
        return NULL;
    }
    kv_load_trees(store);

    kv_recover(store);
    
    // Open AOF Log (AFTER recover, or reuse logic inside recover?)
    // kv_recover opens log for appending at the end. 
    // If kv_recover didn't run (fresh), we need to handle it.
    if (!store->log_fp) {
        store->log_fp = fopen(get_log_file(), "ab"); // Binary: text mode would turn \n into \r\n on Windows
        store->log_size = 0;
    }

    return store;
}

void kv_print_btree(KVStore *store, FILE *out) {
    pthread_mutex_lock(&store->lock);
    if (!store->btree_table) {
        fprintf(out, "B+ tree is not open\n");
    } else if (!store->trees) {
        fprintf(out, "No table rows are stored in B+ trees yet\n");
    }
    for (RowTree *tree = store->trees; tree; tree = tree->next) {
        fprintf(out, "%s (root page %u)\n", tree->name, (unsigned)tree->table.root_page_num);
        btree_print_tree(&tree->table, out);
    }
    pthread_mutex_unlock(&store->lock);
}

// Checkpoints, so the trees are flushed and the log is empty, then frees
// the store. Returns -1 if the checkpoint or the final write of data.db
// failed; the log is then left in place for the next open to replay.
int kv_destroy(KVStore *store) {
    pthread_mutex_lock(&store->lock);
    int rc = kv_snapshot_internal(store);
    pthread_mutex_unlock(&store->lock);
    if (store->log_fp) fclose(store->log_fp);

    while (store->trees) {
        RowTree *next = store->trees->next;
        free(store->trees->name);
        free(store->trees);
        store->trees = next;
    }
    if (store->btree_table && db_close(store->btree_table) != 0) {
        rc = -1;
    }
    
    pthread_mutex_destroy(&store->lock);
    
    for(int i=0; i<store->capacity; i++) {
        if (store->entries[i].occupied) {
            free(store->entries[i].key);
            free(store->entries[i].val->data);
            free(store->entries[i].val);
        }
    }
    free(store->entries);
    free(store);
    return rc;
}

// Helpers
char* generate_key_table(const char *table, int id) {
    char *buf = malloc(256);
    sprintf(buf, "TBL:%s:%d", table, id);
    return buf;
}

char* generate_key_doc(const char *collection, const char *doc_id) {
    char *buf = malloc(256);
    sprintf(buf, "DOC:%s:%s", collection, doc_id);
    return buf;
}

char* generate_key_schema(const char *table) {
    char *buf = malloc(256);
    sprintf(buf, "META:TBL:%s", table);
    return buf;
}
