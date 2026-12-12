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
} KVEntry;

// Forward Declaration
typedef struct Index Index;
typedef struct SkipNode SkipNode;

struct KVStore {
    KVEntry *entries;
    int capacity;
    int count;
    FILE *log_fp;
    long log_size; // Track AOF size for auto-checkpoint
    pthread_mutex_t lock;
    Index *indexes; // Linked list of active indexes
    Table *btree_table; // Integration: B+ Tree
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
void kv_snapshot_internal(KVStore *store);
void kv_recover(KVStore *store);
void kv_put_internal(KVStore *store, const char *key, void *data, size_t size, ValueType type);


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

// Places an entry into a table known to have a free slot and not to hold its key.
static void kv_place_entry(KVStore *store, char *key, Value *val) {
    int idx = kv_home_slot(store, key);
    while (store->entries[idx].occupied) {
        idx = (idx + 1) % store->capacity;
    }
    store->entries[idx].key = key;
    store->entries[idx].val = val;
    store->entries[idx].occupied = 1;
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
            kv_place_entry(store, old_entries[i].key, old_entries[i].val);
        }
    }
    free(old_entries);
    return 0;
}

// Internal put without logging or locking. An existing key keeps its Value
// struct and only swaps the data.
void kv_put_internal(KVStore *store, const char *key, void *data, size_t size, ValueType type) {
    void *copy = malloc(size ? size : 1);
    if (!copy) {
        LOG_STORAGE(LOG_LEVEL_ERROR, "Out of memory storing %s", key);
        return;
    }
    memcpy(copy, data, size);

    int idx = kv_find_slot(store, key);
    if (idx >= 0) {
        Value *val = store->entries[idx].val;
        free(val->data);
        val->data = copy;
        val->size = size;
        val->type = type;
        return;
    }

    Value *val = malloc(sizeof(Value));
    char *key_copy = strdup(key);
    if (!val || !key_copy || kv_reserve_one(store) != 0) {
        LOG_STORAGE(LOG_LEVEL_ERROR, "Out of memory storing %s", key);
        free(val);
        free(key_copy);
        free(copy);
        return;
    }
    val->data = copy;
    val->size = size;
    val->type = type;
    kv_place_entry(store, key_copy, val);
    store->count++;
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

void kv_put(KVStore *store, const char *key, void *data, size_t size, ValueType type) {
    // ---------------------------------------------------------
    // INTEGRATION: Write User Data to B+ Tree
    // Check if key is "TBL:<table>:<id>" AND type is ROW
    // ---------------------------------------------------------
    if (type == VAL_TYPE_ROW && strncmp(key, "TBL:", 4) == 0) {
        const char *last_colon = strrchr(key, ':');
        if (last_colon) {
            uint32_t id = (uint32_t)atoi(last_colon + 1);
            if (id > 0) { 
                // Copy data to Row buffer (serialize)
                Row btree_row;
                memset(&btree_row, 0, sizeof(Row));
                // Cap size
                size_t copy_size = (size <= sizeof(Row)) ? size : sizeof(Row);
                memcpy(btree_row.data, data, copy_size);
                
                // New Engine Insert
                Cursor* cursor = table_find(store->btree_table, id);
                if (leaf_node_insert(cursor, id, &btree_row) != 0) {
                    LOG_STORAGE(LOG_LEVEL_ERROR, "B+ tree is full, row %s was not stored in the tree", key);
                }
                free(cursor);
            }
        }
    }

    pthread_mutex_lock(&store->lock);
    kv_put_internal(store, key, data, size, type);
    kv_append_log(store, 1, key, data, size, type);
    pthread_mutex_unlock(&store->lock);
}

Value* kv_get(KVStore *store, const char *key) {
    // ---------------------------------------------------------
    // INTEGRATION: Read from B+ Tree first if applicable
    // ---------------------------------------------------------
    if (strncmp(key, "TBL:", 4) == 0) {
        const char *last_colon = strrchr(key, ':');
        if (last_colon) {
            uint32_t id = (uint32_t)atoi(last_colon + 1);
            if (id > 0) {
                // Here we could perform a read from the B+ Tree.
                // Currently, we mostly rely on the in-memory cache for speed and simplicity.
                // However, the B+ Tree is being updated on writes.
                // In a future full-disk mode, we would return data from here.
            }
        }
    }

    pthread_mutex_lock(&store->lock);
    int idx = kv_find_slot(store, key);
    Value *val = (idx >= 0) ? store->entries[idx].val : NULL;
    pthread_mutex_unlock(&store->lock);
    return val;
}

void kv_delete(KVStore *store, const char *key) {
    pthread_mutex_lock(&store->lock);
    if (kv_delete_internal(store, key)) {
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

void kv_snapshot_internal(KVStore *store) {
    // Internal function - assumes lock is already held
    if (store->log_fp) {
        fclose(store->log_fp);
        store->log_fp = NULL;
    }
    
    // Get file paths from config
    const char *snap_path = get_snap_file();
    char snap_tmp[512];
    snprintf(snap_tmp, sizeof(snap_tmp), "%s.tmp", snap_path);
    
    // Write tmp file first for atomic rename
    FILE *snap = fopen(snap_tmp, "wb");
    if (!snap) {
         return;
    }
    
    int valid_count = 0;
    for(int i=0; i<store->capacity; i++) {
        if (store->entries[i].occupied) valid_count++;
    }
    
    fwrite(&valid_count, sizeof(int), 1, snap);
    for(int i=0; i<store->capacity; i++) {
        if (store->entries[i].occupied) {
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
    remove(snap_path);
    rename(snap_tmp, snap_path);
    
    // Reset Log
    const char *log_path = get_log_file();
    store->log_fp = fopen(log_path, "wb"); 
    fclose(store->log_fp);
    store->log_fp = fopen(log_path, "ab"); 
    store->log_size = 0; // Reset Auto-Checkpoint counter
}

void kv_snapshot(KVStore *store) {
    pthread_mutex_lock(&store->lock);
    kv_snapshot_internal(store);
    pthread_mutex_unlock(&store->lock);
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
                
                kv_put_internal(store, key, data, size, vtype);
                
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
                
                kv_put_internal(store, key, data, size, vtype);
                free(data);
            } else if (op == 2) { // DELETE
                kv_delete_internal(store, key);
            }
            free(key);
        }
        fclose(log);
    }
}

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
    
    // Initialize New Engine
    store->btree_table = db_open("data.db");
    
    kv_recover(store);
    
    // Open AOF Log (AFTER recover, or reuse logic inside recover?)
    // kv_recover opens log for appending at the end. 
    // If kv_recover didn't run (fresh), we need to handle it.
    if (!store->log_fp) {
        store->log_fp = fopen(get_log_file(), "a"); // Ensure open
        store->log_size = 0;
    }

    return store;
}

void kv_print_btree(KVStore *store, FILE *out) {
    pthread_mutex_lock(&store->lock);
    if (store->btree_table) {
        btree_print_tree(store->btree_table, out);
    } else {
        fprintf(out, "B+ tree is not open\n");
    }
    pthread_mutex_unlock(&store->lock);
}

void kv_destroy(KVStore *store) {
    if (store->log_fp) fclose(store->log_fp);
    
    // Close B+ Tree
    if (store->btree_table) {
        db_close(store->btree_table);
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
