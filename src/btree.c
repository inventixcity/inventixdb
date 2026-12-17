#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "btree.h"

#define INVALID_PAGE_NUM UINT32_MAX

// Common node header accessors
uint8_t get_node_type(void* node) {
    return *(uint8_t*)((char*)node + NODE_TYPE_OFFSET);
}

static void set_node_type(void* node, uint8_t type) {
    *(uint8_t*)((char*)node + NODE_TYPE_OFFSET) = type;
}

int is_node_root(void* node) {
    return *(uint8_t*)((char*)node + IS_ROOT_OFFSET) != 0;
}

static void set_node_root(void* node, int is_root) {
    *(uint8_t*)((char*)node + IS_ROOT_OFFSET) = (uint8_t)(is_root ? 1 : 0);
}

node_u32* node_parent(void* node) {
    return (node_u32*)((char*)node + PARENT_POINTER_OFFSET);
}

// Accessors for Leaf Node Headers
node_u32* leaf_node_num_cells(void* node) {
    return (node_u32 *)((char*)node + LEAF_NODE_NUM_CELLS_OFFSET);
}

node_u32* leaf_node_next_leaf(void* node) {
    return (node_u32*)((char*)node + LEAF_NODE_NEXT_LEAF_OFFSET);
}

void* leaf_node_cell(void* node, uint32_t cell_num) {
    return (char*)node + LEAF_NODE_HEADER_SIZE + cell_num * LEAF_NODE_CELL_SIZE;
}

node_u32* leaf_node_key(void* node, uint32_t cell_num) {
    return (node_u32*)leaf_node_cell(node, cell_num);
}

void* leaf_node_value(void* node, uint32_t cell_num) {
    return (char*)leaf_node_cell(node, cell_num) + LEAF_NODE_KEY_SIZE;
}

// Accessors for Internal Nodes
node_u32* internal_node_num_keys(void* node) {
    return (node_u32*)((char*)node + INTERNAL_NODE_NUM_KEYS_OFFSET);
}

node_u32* internal_node_right_child(void* node) {
    return (node_u32*)((char*)node + INTERNAL_NODE_RIGHT_CHILD_OFFSET);
}

static void* internal_node_cell(void* node, uint32_t cell_num) {
    return (char*)node + INTERNAL_NODE_HEADER_SIZE + cell_num * INTERNAL_NODE_CELL_SIZE;
}

// Child `num_keys` is the right child; lower numbers are cell children.
node_u32* internal_node_child(void* node, uint32_t child_num) {
    uint32_t num_keys = *internal_node_num_keys(node);
    if (child_num > num_keys) {
        fprintf(stderr, "btree: child %u out of range (%u keys)\n", child_num, num_keys);
        abort();
    }
    if (child_num == num_keys) {
        return internal_node_right_child(node);
    }
    return (node_u32*)internal_node_cell(node, child_num);
}

node_u32* internal_node_key(void* node, uint32_t key_num) {
    return (node_u32*)((char*)internal_node_cell(node, key_num) + INTERNAL_NODE_CHILD_SIZE);
}

void leaf_node_init(void* node) {
    set_node_type(node, NODE_LEAF);
    set_node_root(node, 0);
    *node_parent(node) = 0;
    *leaf_node_num_cells(node) = 0;
    *leaf_node_next_leaf(node) = 0;
}

void internal_node_init(void* node) {
    set_node_type(node, NODE_INTERNAL);
    set_node_root(node, 0);
    *node_parent(node) = 0;
    *internal_node_num_keys(node) = 0;
    *internal_node_right_child(node) = 0;
}

// Pages are handed out from the end of the file. The pager counts pages that
// only exist in the buffer pool so far, so two allocations never collide.
static uint32_t table_unused_page_count(Table* table) {
    Pager* pager = table->pager->pager;
    return pager->num_pages < pager->max_pages ? pager->max_pages - pager->num_pages : 0;
}

static uint32_t table_alloc_page(Table* table) {
    Pager* pager = table->pager->pager;
    if (pager->num_pages >= pager->max_pages) {
        return INVALID_PAGE_NUM;
    }
    return pager->num_pages++;
}

// Largest key stored under `page_num`.
static uint32_t get_node_max_key(Table* table, uint32_t page_num) {
    void* node = buffer_pool_get_page(table->pager, page_num);
    uint32_t max_key;
    if (get_node_type(node) == NODE_LEAF) {
        uint32_t num_cells = *leaf_node_num_cells(node);
        max_key = num_cells ? *leaf_node_key(node, num_cells - 1) : 0;
    } else {
        uint32_t right = *internal_node_right_child(node);
        buffer_pool_unpin(table->pager, page_num);
        return get_node_max_key(table, right);
    }
    buffer_pool_unpin(table->pager, page_num);
    return max_key;
}

static void set_parent(Table* table, uint32_t page_num, uint32_t parent_page_num) {
    void* node = buffer_pool_get_page(table->pager, page_num);
    *node_parent(node) = parent_page_num;
    buffer_pool_mark_dirty(table->pager, page_num);
    buffer_pool_unpin(table->pager, page_num);
}

// DB Management
Table* db_open(const char* filename) {
    Table* table = malloc(sizeof(Table));
    if (!table) {
        return NULL;
    }
    table->pager = buffer_pool_init(filename);
    if (!table->pager) {
        free(table);
        return NULL;
    }

    uint32_t num_pages = table->pager->pager->file_length / PAGE_SIZE;
    if (num_pages == 0) {
        // New database file. Initialize page 0 as leaf root
        uint32_t root_page_num = table_alloc_page(table);
        void* root_node = buffer_pool_get_page(table->pager, root_page_num);
        leaf_node_init(root_node);
        set_node_root(root_node, 1);
        buffer_pool_mark_dirty(table->pager, root_page_num);
        buffer_pool_unpin(table->pager, root_page_num); // Done initializing
    }
    // The root never moves: when it splits, its contents move to a new page.
    table->root_page_num = 0;

    return table;
}

uint32_t btree_alloc_root(Table* table) {
    uint32_t page_num = table_alloc_page(table);
    if (page_num == INVALID_PAGE_NUM) {
        return INVALID_PAGE_NUM;
    }
    void* node = buffer_pool_get_page(table->pager, page_num);
    if (!node) {
        return INVALID_PAGE_NUM;
    }
    leaf_node_init(node);
    set_node_root(node, 1);
    buffer_pool_mark_dirty(table->pager, page_num);
    buffer_pool_unpin(table->pager, page_num);
    return page_num;
}

int db_close(Table* table) {
    int rc = buffer_pool_close(table->pager);
    free(table);
    return rc;
}

// Index of the child that holds `key`: the first cell whose key is >= `key`,
// or the right child when `key` is above every cell key.
static uint32_t internal_node_find_child(void* node, uint32_t key) {
    uint32_t min_index = 0;
    uint32_t max_index = *internal_node_num_keys(node);

    while (min_index != max_index) {
        uint32_t index = (min_index + max_index) / 2;
        if (*internal_node_key(node, index) >= key) {
            max_index = index;
        } else {
            min_index = index + 1;
        }
    }
    return min_index;
}

static Cursor* leaf_node_find(Table* table, uint32_t page_num, uint32_t key) {
    void* node = buffer_pool_get_page(table->pager, page_num);
    uint32_t num_cells = *leaf_node_num_cells(node);

    Cursor* cursor = malloc(sizeof(Cursor));
    cursor->table = table;
    cursor->page_num = page_num;
    cursor->end_of_table = 0;

    uint32_t min_index = 0;
    uint32_t one_past_max_index = num_cells;

    while (one_past_max_index != min_index) {
        uint32_t index = (min_index + one_past_max_index) / 2;
        uint32_t key_at_index = *leaf_node_key(node, index);
        if (key == key_at_index) {
            cursor->cell_num = index;
            buffer_pool_unpin(table->pager, page_num);
            return cursor;
        }
        if (key < key_at_index) {
            one_past_max_index = index;
        } else {
            min_index = index + 1;
        }
    }

    cursor->cell_num = min_index;
    buffer_pool_unpin(table->pager, page_num);
    return cursor;
}

// Cursor / Find
Cursor* table_find(Table* table, uint32_t key) {
    uint32_t page_num = table->root_page_num;
    for (;;) {
        void* node = buffer_pool_get_page(table->pager, page_num);
        if (get_node_type(node) == NODE_LEAF) {
            buffer_pool_unpin(table->pager, page_num);
            return leaf_node_find(table, page_num, key);
        }
        uint32_t child_index = internal_node_find_child(node, key);
        uint32_t child_page_num = *internal_node_child(node, child_index);
        buffer_pool_unpin(table->pager, page_num);
        page_num = child_page_num;
    }
}

int btree_get(Table* table, uint32_t key, Row* value) {
    Cursor* cursor = table_find(table, key);
    void* node = buffer_pool_get_page(table->pager, cursor->page_num);
    int found = 0;
    if (node) {
        if (cursor->cell_num < *leaf_node_num_cells(node) &&
            *leaf_node_key(node, cursor->cell_num) == key) {
            found = 1;
            if (value) {
                memcpy(value, leaf_node_value(node, cursor->cell_num), ROW_SIZE);
            }
        }
        buffer_pool_unpin(table->pager, cursor->page_num);
    }
    free(cursor);
    return found;
}

Cursor* table_start(Table* table) {
    // Key 0 sorts first, so this lands on cell 0 of the leftmost leaf.
    Cursor* cursor = table_find(table, 0);
    cursor->cell_num = 0;

    void* node = buffer_pool_get_page(table->pager, cursor->page_num);
    uint32_t num_cells = *leaf_node_num_cells(node);
    cursor->end_of_table = (num_cells == 0);

    buffer_pool_unpin(table->pager, cursor->page_num);
    return cursor;
}

void cursor_read(Cursor* cursor, uint32_t* key, Row* value) {
    void* node = buffer_pool_get_page(cursor->table->pager, cursor->page_num);
    if (key) {
        *key = *leaf_node_key(node, cursor->cell_num);
    }
    if (value) {
        memcpy(value, leaf_node_value(node, cursor->cell_num), ROW_SIZE);
    }
    buffer_pool_unpin(cursor->table->pager, cursor->page_num);
}

void cursor_advance(Cursor* cursor) {
    uint32_t page_num = cursor->page_num;
    void* node = buffer_pool_get_page(cursor->table->pager, page_num);

    cursor->cell_num += 1;
    if (cursor->cell_num >= *leaf_node_num_cells(node)) {
        uint32_t next_page_num = *leaf_node_next_leaf(node);
        if (next_page_num == 0) {
            cursor->end_of_table = 1;
        } else {
            cursor->page_num = next_page_num;
            cursor->cell_num = 0;
        }
    }
    buffer_pool_unpin(cursor->table->pager, page_num);
}

// Moves the root's contents to a new left child and turns the root into an
// internal node over that child and `right_child_page_num`. The root stays
// on page 0.
static void create_new_root(Table* table, uint32_t right_child_page_num) {
    uint32_t root_page_num = table->root_page_num;
    uint32_t left_child_page_num = table_alloc_page(table);

    void* root = buffer_pool_get_page(table->pager, root_page_num);
    void* left_child = buffer_pool_get_page(table->pager, left_child_page_num);

    memcpy(left_child, root, PAGE_SIZE);
    set_node_root(left_child, 0);
    *node_parent(left_child) = root_page_num;
    int left_is_internal = get_node_type(left_child) == NODE_INTERNAL;
    uint32_t left_num_keys = left_is_internal ? *internal_node_num_keys(left_child) : 0;
    buffer_pool_mark_dirty(table->pager, left_child_page_num);
    buffer_pool_unpin(table->pager, left_child_page_num);

    // Children of a moved internal node must point at its new page.
    if (left_is_internal) {
        for (uint32_t i = 0; i <= left_num_keys; i++) {
            void* left = buffer_pool_get_page(table->pager, left_child_page_num);
            uint32_t child = *internal_node_child(left, i);
            buffer_pool_unpin(table->pager, left_child_page_num);
            set_parent(table, child, left_child_page_num);
        }
    }

    uint32_t left_max_key = get_node_max_key(table, left_child_page_num);

    internal_node_init(root);
    set_node_root(root, 1);
    *internal_node_num_keys(root) = 1;
    *internal_node_child(root, 0) = left_child_page_num;
    *internal_node_key(root, 0) = left_max_key;
    *internal_node_right_child(root) = right_child_page_num;
    buffer_pool_mark_dirty(table->pager, root_page_num);
    buffer_pool_unpin(table->pager, root_page_num);

    set_parent(table, right_child_page_num, root_page_num);
}

static void update_internal_node_key(void* node, uint32_t old_key, uint32_t new_key) {
    uint32_t index = internal_node_find_child(node, old_key);
    // The right child has no key of its own; its bound comes from the parent.
    if (index < *internal_node_num_keys(node)) {
        *internal_node_key(node, index) = new_key;
    }
}

static void internal_node_split_and_insert(Table* table, uint32_t page_num, uint32_t child_page_num);

// Adds `child_page_num` to the internal node `parent_page_num`, keeping
// children ordered by key. A full parent is split first, which can carry up
// to the root. The caller has checked that enough pages are free.
static void internal_node_insert(Table* table, uint32_t parent_page_num, uint32_t child_page_num) {
    void* parent = buffer_pool_get_page(table->pager, parent_page_num);
    uint32_t original_num_keys = *internal_node_num_keys(parent);
    buffer_pool_unpin(table->pager, parent_page_num);

    if (original_num_keys >= INTERNAL_NODE_MAX_CELLS) {
        internal_node_split_and_insert(table, parent_page_num, child_page_num);
        return;
    }

    uint32_t child_max_key = get_node_max_key(table, child_page_num);

    parent = buffer_pool_get_page(table->pager, parent_page_num);
    uint32_t index = internal_node_find_child(parent, child_max_key);
    uint32_t right_child_page_num = *internal_node_right_child(parent);
    buffer_pool_unpin(table->pager, parent_page_num);

    uint32_t right_max_key = get_node_max_key(table, right_child_page_num);

    parent = buffer_pool_get_page(table->pager, parent_page_num);
    *internal_node_num_keys(parent) = original_num_keys + 1;
    if (child_max_key > right_max_key) {
        // The new child becomes the right child; the old one gets a cell.
        *internal_node_child(parent, original_num_keys) = right_child_page_num;
        *internal_node_key(parent, original_num_keys) = right_max_key;
        *internal_node_right_child(parent) = child_page_num;
    } else {
        for (uint32_t i = original_num_keys; i > index; i--) {
            memcpy(internal_node_cell(parent, i), internal_node_cell(parent, i - 1),
                   INTERNAL_NODE_CELL_SIZE);
        }
        *internal_node_child(parent, index) = child_page_num;
        *internal_node_key(parent, index) = child_max_key;
    }
    buffer_pool_mark_dirty(table->pager, parent_page_num);
    buffer_pool_unpin(table->pager, parent_page_num);

    set_parent(table, child_page_num, parent_page_num);
}

// Writes `count` children (with their max keys) into an internal node,
// keeping its type, root flag and parent. The last child becomes the right
// child and its key is implied by the node's parent.
static void internal_node_fill(void* node, const uint32_t* pages, const uint32_t* keys,
                               uint32_t count) {
    *internal_node_num_keys(node) = count - 1;
    for (uint32_t i = 0; i + 1 < count; i++) {
        *internal_node_child(node, i) = pages[i];
        *internal_node_key(node, i) = keys[i];
    }
    *internal_node_right_child(node) = pages[count - 1];
}

// Splits the full internal node at `page_num` while adding `child_page_num`
// to it. The lower half of the children stays, the upper half moves to a new
// node to its right, and that node is added to the parent in turn. When the
// root splits, the tree grows a level.
static void internal_node_split_and_insert(Table* table, uint32_t page_num, uint32_t child_page_num) {
    uint32_t child_max_key = get_node_max_key(table, child_page_num);

    void* node = buffer_pool_get_page(table->pager, page_num);
    uint32_t num_keys = *internal_node_num_keys(node);
    uint32_t right_child_page_num = *internal_node_right_child(node);
    uint32_t parent_page_num = *node_parent(node);
    int was_root = is_node_root(node);

    // Every child of the node plus the new one, in key order.
    uint32_t total = num_keys + 2;
    uint32_t* pages = malloc(total * sizeof(uint32_t));
    uint32_t* keys = malloc(total * sizeof(uint32_t));
    if (!pages || !keys) {
        fprintf(stderr, "btree: out of memory splitting node %u\n", page_num);
        abort();
    }
    for (uint32_t i = 0; i < num_keys; i++) {
        pages[i] = *internal_node_child(node, i);
        keys[i] = *internal_node_key(node, i);
    }
    buffer_pool_unpin(table->pager, page_num);

    pages[num_keys] = right_child_page_num;
    keys[num_keys] = get_node_max_key(table, right_child_page_num);

    uint32_t position = num_keys + 1;
    while (position > 0 && keys[position - 1] > child_max_key) {
        pages[position] = pages[position - 1];
        keys[position] = keys[position - 1];
        position--;
    }
    pages[position] = child_page_num;
    keys[position] = child_max_key;

    // The parent's key for this node is the largest key under it, which
    // already counts the new child: when a leaf splits, its upper half moves
    // into the new child before the parent hears about it.
    uint32_t old_max_key = keys[total - 1];

    uint32_t left_count = total / 2;
    uint32_t right_count = total - left_count;
    uint32_t new_page_num = table_alloc_page(table);

    node = buffer_pool_get_page(table->pager, page_num);
    internal_node_fill(node, pages, keys, left_count);
    buffer_pool_mark_dirty(table->pager, page_num);
    buffer_pool_unpin(table->pager, page_num);

    void* new_node = buffer_pool_get_page(table->pager, new_page_num);
    internal_node_init(new_node);
    *node_parent(new_node) = parent_page_num;
    internal_node_fill(new_node, pages + left_count, keys + left_count, right_count);
    buffer_pool_mark_dirty(table->pager, new_page_num);
    buffer_pool_unpin(table->pager, new_page_num);

    if (position < left_count) {
        set_parent(table, child_page_num, page_num);
    }
    for (uint32_t i = left_count; i < total; i++) {
        set_parent(table, pages[i], new_page_num);
    }

    uint32_t new_left_max_key = keys[left_count - 1];
    free(pages);
    free(keys);

    if (was_root) {
        create_new_root(table, new_page_num);
        return;
    }

    void* parent = buffer_pool_get_page(table->pager, parent_page_num);
    update_internal_node_key(parent, old_max_key, new_left_max_key);
    buffer_pool_mark_dirty(table->pager, parent_page_num);
    buffer_pool_unpin(table->pager, parent_page_num);

    internal_node_insert(table, parent_page_num, new_page_num);
}

// Pages that inserting into the full leaf at `page_num` will allocate: a new
// sibling at the leaf and at every full ancestor above it, plus one more if
// the split reaches the root, whose contents move off page 0.
static uint32_t split_pages_needed(Table* table, uint32_t page_num) {
    uint32_t needed = 0;
    for (;;) {
        void* node = buffer_pool_get_page(table->pager, page_num);
        int root = is_node_root(node);
        uint32_t parent_page_num = *node_parent(node);
        buffer_pool_unpin(table->pager, page_num);

        needed++;
        if (root) {
            return needed + 1;
        }

        void* parent = buffer_pool_get_page(table->pager, parent_page_num);
        uint32_t num_keys = *internal_node_num_keys(parent);
        buffer_pool_unpin(table->pager, parent_page_num);
        if (num_keys < INTERNAL_NODE_MAX_CELLS) {
            return needed;
        }
        page_num = parent_page_num;
    }
}

// Splits the full leaf under the cursor: the lower half (with the new cell
// in its place) stays in the old leaf, the upper half moves to a new leaf to
// its right, and the parent gains a pointer to the new leaf.
static int leaf_node_split_and_insert(Cursor* cursor, uint32_t key, Row* value) {
    Table* table = cursor->table;
    uint32_t old_page_num = cursor->page_num;

    if (table_unused_page_count(table) < split_pages_needed(table, old_page_num)) {
        fprintf(stderr, "btree: no room to split leaf %u, key %u not inserted\n",
                old_page_num, key);
        return -1;
    }

    uint32_t old_max_key = get_node_max_key(table, old_page_num);
    uint32_t new_page_num = table_alloc_page(table);

    void* old_node = buffer_pool_get_page(table->pager, old_page_num);
    void* new_node = buffer_pool_get_page(table->pager, new_page_num);
    leaf_node_init(new_node);
    *node_parent(new_node) = *node_parent(old_node);
    *leaf_node_next_leaf(new_node) = *leaf_node_next_leaf(old_node);
    *leaf_node_next_leaf(old_node) = new_page_num;

    // Walk from the top so cells in the old leaf move up before being
    // overwritten. Position i is the cell's place in the combined sequence.
    for (int32_t i = LEAF_NODE_MAX_CELLS; i >= 0; i--) {
        void* destination_node = (i >= (int32_t)LEAF_NODE_LEFT_SPLIT_COUNT) ? new_node : old_node;
        uint32_t index_within_node = (uint32_t)i % LEAF_NODE_LEFT_SPLIT_COUNT;
        void* destination = leaf_node_cell(destination_node, index_within_node);

        if ((uint32_t)i == cursor->cell_num) {
            *leaf_node_key(destination_node, index_within_node) = key;
            memcpy(leaf_node_value(destination_node, index_within_node), value, ROW_SIZE);
        } else if ((uint32_t)i > cursor->cell_num) {
            memcpy(destination, leaf_node_cell(old_node, (uint32_t)i - 1), LEAF_NODE_CELL_SIZE);
        } else {
            memcpy(destination, leaf_node_cell(old_node, (uint32_t)i), LEAF_NODE_CELL_SIZE);
        }
    }

    *leaf_node_num_cells(old_node) = LEAF_NODE_LEFT_SPLIT_COUNT;
    *leaf_node_num_cells(new_node) = LEAF_NODE_RIGHT_SPLIT_COUNT;

    int old_was_root = is_node_root(old_node);
    uint32_t parent_page_num = *node_parent(old_node);
    buffer_pool_mark_dirty(table->pager, old_page_num);
    buffer_pool_mark_dirty(table->pager, new_page_num);
    buffer_pool_unpin(table->pager, new_page_num);
    buffer_pool_unpin(table->pager, old_page_num);

    if (old_was_root) {
        create_new_root(table, new_page_num);
        return 0;
    }

    uint32_t new_max_key = get_node_max_key(table, old_page_num);
    void* parent = buffer_pool_get_page(table->pager, parent_page_num);
    update_internal_node_key(parent, old_max_key, new_max_key);
    buffer_pool_mark_dirty(table->pager, parent_page_num);
    buffer_pool_unpin(table->pager, parent_page_num);

    internal_node_insert(table, parent_page_num, new_page_num);
    return 0;
}

int leaf_node_insert(Cursor* cursor, uint32_t key, Row* value) {
    void* node = buffer_pool_get_page(cursor->table->pager, cursor->page_num);
    if (!node) {
        return -1;
    }

    uint32_t num_cells = *leaf_node_num_cells(node);

    // Writing an existing key replaces its row rather than adding a duplicate.
    if (cursor->cell_num < num_cells && *leaf_node_key(node, cursor->cell_num) == key) {
        memcpy(leaf_node_value(node, cursor->cell_num), value, ROW_SIZE);
        buffer_pool_mark_dirty(cursor->table->pager, cursor->page_num);
        buffer_pool_unpin(cursor->table->pager, cursor->page_num);
        return 0;
    }

    if (num_cells >= LEAF_NODE_MAX_CELLS) {
        buffer_pool_unpin(cursor->table->pager, cursor->page_num);
        return leaf_node_split_and_insert(cursor, key, value);
    }

    if (cursor->cell_num < num_cells) {
        // Make room for new cell
        for (uint32_t i = num_cells; i > cursor->cell_num; i--) {
            memcpy(leaf_node_cell(node, i), leaf_node_cell(node, i - 1), LEAF_NODE_CELL_SIZE);
        }
    }

    *leaf_node_num_cells(node) += 1;
    *leaf_node_key(node, cursor->cell_num) = key;
    memcpy(leaf_node_value(node, cursor->cell_num), value, ROW_SIZE);

    buffer_pool_mark_dirty(cursor->table->pager, cursor->page_num);
    buffer_pool_unpin(cursor->table->pager, cursor->page_num);
    return 0;
}

void print_leaf_node(void* node) {
    uint32_t num_cells = *leaf_node_num_cells(node);
    printf("Leaf (size %u)\n", num_cells);
    for (uint32_t i = 0; i < num_cells; i++) {
        uint32_t key = *leaf_node_key(node, i);
        printf("  - %u : [Row Data]\n", key);
    }
}

static void print_indent(FILE* out, uint32_t level) {
    for (uint32_t i = 0; i < level; i++) {
        fputs("  ", out);
    }
}

static void print_subtree(Table* table, uint32_t page_num, uint32_t level, FILE* out) {
    void* node = buffer_pool_get_page(table->pager, page_num);
    if (!node) {
        print_indent(out, level);
        fprintf(out, "- page %u unreadable\n", page_num);
        return;
    }

    if (get_node_type(node) == NODE_LEAF) {
        uint32_t num_cells = *leaf_node_num_cells(node);
        print_indent(out, level);
        fprintf(out, "- leaf (size %u)\n", num_cells);
        for (uint32_t i = 0; i < num_cells; i++) {
            print_indent(out, level + 1);
            fprintf(out, "- %u\n", (unsigned)*leaf_node_key(node, i));
        }
        buffer_pool_unpin(table->pager, page_num);
        return;
    }

    uint32_t num_keys = *internal_node_num_keys(node);
    print_indent(out, level);
    fprintf(out, "- internal (size %u)\n", num_keys);
    buffer_pool_unpin(table->pager, page_num);

    // Re-read the node for each child so only one page per level stays pinned.
    for (uint32_t i = 0; i <= num_keys; i++) {
        node = buffer_pool_get_page(table->pager, page_num);
        uint32_t child = *internal_node_child(node, i);
        uint32_t key = i < num_keys ? *internal_node_key(node, i) : 0;
        buffer_pool_unpin(table->pager, page_num);

        print_subtree(table, child, level + 1, out);
        if (i < num_keys) {
            print_indent(out, level + 1);
            fprintf(out, "- key %u\n", (unsigned)key);
        }
    }
}

void btree_print_tree(Table* table, FILE* out) {
    print_subtree(table, table->root_page_num, 0, out);
}
