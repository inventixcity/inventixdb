#ifndef BTREE_H
#define BTREE_H

#include <stdint.h>
#include <stdio.h>
#include "buffer_pool.h"

// Node fields sit at unaligned offsets (the leaf header is 10 bytes and each
// cell is 516), so 32-bit fields are accessed through a 1-byte-aligned type.
// Plain uint32_t loads from these addresses are undefined behaviour and fault
// on strict-alignment targets.
typedef uint32_t __attribute__((aligned(1))) node_u32;

// Node Type Constants
#define NODE_INTERNAL 0
#define NODE_LEAF 1

// Node Header Constants
#define NODE_TYPE_SIZE          sizeof(uint8_t)
#define NODE_TYPE_OFFSET        0
#define IS_ROOT_SIZE            sizeof(uint8_t)
#define IS_ROOT_OFFSET          (NODE_TYPE_SIZE)
#define PARENT_POINTER_SIZE     sizeof(uint32_t)
#define PARENT_POINTER_OFFSET   (IS_ROOT_OFFSET + IS_ROOT_SIZE)
#define COMMON_NODE_HEADER_SIZE (NODE_TYPE_SIZE + IS_ROOT_SIZE + PARENT_POINTER_SIZE)

// Leaf Node Constants
#define LEAF_NODE_NUM_CELLS_SIZE   sizeof(uint32_t)
#define LEAF_NODE_NUM_CELLS_OFFSET (COMMON_NODE_HEADER_SIZE)
// Page number of the next leaf to the right, for ordered scans. Page 0 is
// always a root and no leaf links to a root, so 0 doubles as "no next leaf".
#define LEAF_NODE_NEXT_LEAF_SIZE   sizeof(uint32_t)
#define LEAF_NODE_NEXT_LEAF_OFFSET (LEAF_NODE_NUM_CELLS_OFFSET + LEAF_NODE_NUM_CELLS_SIZE)
#define LEAF_NODE_HEADER_SIZE      (COMMON_NODE_HEADER_SIZE + LEAF_NODE_NUM_CELLS_SIZE + LEAF_NODE_NEXT_LEAF_SIZE)

// Table Structure
typedef struct {
    uint32_t root_page_num;
    BufferPool* pager;
} Table;

// Cursor Structure
typedef struct {
    Table* table;
    uint32_t page_num;
    uint32_t cell_num;
    int end_of_table; // boolean
} Cursor;

// Row Structure (Fixed size for B+ Tree Demo)
// We will use a generic large buffer for the Row in the integrated version
#define INTERNAL_ROW_SIZE 512

typedef struct {
    uint8_t data[INTERNAL_ROW_SIZE];
} Row;

#define ROW_SIZE sizeof(Row)

// Leaf Node Body Layout
#define LEAF_NODE_KEY_SIZE        sizeof(uint32_t)
#define LEAF_NODE_VALUE_SIZE      ROW_SIZE
#define LEAF_NODE_CELL_SIZE       (LEAF_NODE_KEY_SIZE + LEAF_NODE_VALUE_SIZE)
#define LEAF_NODE_SPACE_FOR_CELLS (PAGE_SIZE - LEAF_NODE_HEADER_SIZE)
#define LEAF_NODE_MAX_CELLS       (LEAF_NODE_SPACE_FOR_CELLS / LEAF_NODE_CELL_SIZE)

// A full leaf plus the incoming cell is divided between the old leaf (left)
// and a new leaf (right).
#define LEAF_NODE_RIGHT_SPLIT_COUNT ((LEAF_NODE_MAX_CELLS + 1) / 2)
#define LEAF_NODE_LEFT_SPLIT_COUNT  ((LEAF_NODE_MAX_CELLS + 1) - LEAF_NODE_RIGHT_SPLIT_COUNT)

// Internal Node Header Layout
#define INTERNAL_NODE_NUM_KEYS_SIZE      sizeof(uint32_t)
#define INTERNAL_NODE_NUM_KEYS_OFFSET    COMMON_NODE_HEADER_SIZE
#define INTERNAL_NODE_RIGHT_CHILD_SIZE   sizeof(uint32_t)
#define INTERNAL_NODE_RIGHT_CHILD_OFFSET (INTERNAL_NODE_NUM_KEYS_OFFSET + INTERNAL_NODE_NUM_KEYS_SIZE)
#define INTERNAL_NODE_HEADER_SIZE        (COMMON_NODE_HEADER_SIZE + INTERNAL_NODE_NUM_KEYS_SIZE + INTERNAL_NODE_RIGHT_CHILD_SIZE)

// Internal Node Body Layout
#define INTERNAL_NODE_KEY_SIZE           sizeof(uint32_t)
#define INTERNAL_NODE_CHILD_SIZE         sizeof(uint32_t)
#define INTERNAL_NODE_CELL_SIZE          (INTERNAL_NODE_CHILD_SIZE + INTERNAL_NODE_KEY_SIZE)
// Tests build a second copy with a tiny fanout so that deep trees appear
// after a few dozen rows. Files written with a different fanout are not
// compatible.
#ifndef INTERNAL_NODE_MAX_CELLS
#define INTERNAL_NODE_MAX_CELLS          ((PAGE_SIZE - INTERNAL_NODE_HEADER_SIZE) / INTERNAL_NODE_CELL_SIZE)
#endif

// Each internal cell holds a child page and the largest key in that child's
// subtree. The right child (in the header) holds every key above the last cell.

// Function prototypes
// Returns NULL, with the reason on stderr, if the file cannot be opened or
// is not a whole number of pages; the file is then left as it was.
Table* db_open(const char* filename);
// Writes every dirty page and frees the table. Returns 0, or -1 if a page
// could not be written (the table is freed either way).
int db_close(Table* table);

// Allocates an empty root leaf for another tree in the same file and returns
// its page number, or UINT32_MAX if the file has no free page. A Table with
// the same pager and this root_page_num then works like the one db_open
// returns (its root also stays put when it splits); only the db_open Table
// is passed to db_close.
uint32_t btree_alloc_root(Table* table);

void leaf_node_init(void* node);
void internal_node_init(void* node);

// Inserts `value` under `key` at the cursor position found by table_find,
// splitting the leaf when it is full. An existing key has its row replaced.
// Returns 0 on success, -1 if the tree has no room (the tree is unchanged).
int leaf_node_insert(Cursor* cursor, uint32_t key, Row* value);

// Positions a cursor on `key`, or on the slot where it would be inserted.
Cursor* table_find(Table* table, uint32_t key);
// Copies the row stored under `key` into `value` (which may be NULL).
// Returns 1 if the key is present, 0 if not.
int btree_get(Table* table, uint32_t key, Row* value);
// Positions a cursor on the smallest key; end_of_table is set if empty.
Cursor* table_start(Table* table);
// Copies the key and row under the cursor; either output may be NULL.
void cursor_read(Cursor* cursor, uint32_t* key, Row* value);
// Moves to the next key in order, following next-leaf links.
void cursor_advance(Cursor* cursor);
void print_leaf_node(void* node);
// Prints every node from the root down, one line per node, key and
// separator, indented by depth. For debugging; the REPL's .btree uses it.
void btree_print_tree(Table* table, FILE* out);

// Node Accessors (Exposed for testing)
node_u32* leaf_node_num_cells(void* node);
void* leaf_node_cell(void* node, uint32_t cell_num);
node_u32* leaf_node_key(void* node, uint32_t cell_num);
void* leaf_node_value(void* node, uint32_t cell_num);
node_u32* leaf_node_next_leaf(void* node);
uint8_t get_node_type(void* node);
int is_node_root(void* node);
node_u32* node_parent(void* node);
node_u32* internal_node_num_keys(void* node);
node_u32* internal_node_right_child(void* node);
node_u32* internal_node_child(void* node, uint32_t child_num);
node_u32* internal_node_key(void* node, uint32_t key_num);

#endif
