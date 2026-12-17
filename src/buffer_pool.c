#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "buffer_pool.h"

// Returns NULL when the file cannot be opened (see pager_open).
BufferPool* buffer_pool_init(const char* filename) {
    BufferPool *pool = malloc(sizeof(BufferPool));
    if (!pool) {
        return NULL;
    }
    pool->pager = pager_open(filename);
    if (!pool->pager) {
        free(pool);
        return NULL;
    }
    pool->clock = 0;
    
    for (int i = 0; i < POOL_SIZE; i++) {
        pool->pages[i] = NULL;
        pool->page_ids[i] = UINT32_MAX; // Empty
        pool->is_dirty[i] = 0;
        pool->pin_count[i] = 0;
        pool->last_used[i] = 0;
    }
    return pool;
}

// Frees an unpinned frame and returns its index, or -1 if there is none
// that can be freed. Frames are tried least recently used first. A dirty
// frame is written back before it is freed; if that write fails the frame
// keeps its page ID, dirty bit and bytes, and the next candidate is tried.
int buffer_pool_evict(BufferPool* pool) {
    int tried[POOL_SIZE] = {0};
    int any_unpinned = 0;

    for (;;) {
        int lru_idx = -1;
        int min_time = 0x7FFFFFFF;
        for (int i = 0; i < POOL_SIZE; i++) {
            if (pool->pin_count[i] == 0 && !tried[i]) { // Can only evict unpinned pages
                if (pool->last_used[i] < min_time) {
                    min_time = pool->last_used[i];
                    lru_idx = i;
                }
            }
        }
        if (lru_idx == -1) break;
        any_unpinned = 1;
        tried[lru_idx] = 1;

        // Write back if dirty
        if (pool->is_dirty[lru_idx] &&
            pager_write(pool->pager, pool->page_ids[lru_idx], pool->pages[lru_idx]) != 0) {
            continue; // Keep it resident so the write can be retried
        }

        if (pool->pages[lru_idx]) {
            free(pool->pages[lru_idx]);
            pool->pages[lru_idx] = NULL;
        }

        pool->page_ids[lru_idx] = UINT32_MAX;
        pool->is_dirty[lru_idx] = 0;
        pool->pin_count[lru_idx] = 0;

        return lru_idx;
    }

    if (any_unpinned) {
        fprintf(stderr, "Error: no page could be evicted; every unpinned page is dirty and could not be written.\n");
    } else {
        fprintf(stderr, "Error: All pages are pinned! Cannot evict.\n");
    }
    return -1;
}

void* buffer_pool_get_page(BufferPool* pool, uint32_t page_id) {
    pool->clock++;
    
    // Check if in pool
    for (int i = 0; i < POOL_SIZE; i++) {
        if (pool->page_ids[i] == page_id) {
            pool->last_used[i] = pool->clock;
            pool->pin_count[i]++;
            return pool->pages[i];
        }
    }
    
    // Find empty slot or evict
    int slot = -1;
    for (int i = 0; i < POOL_SIZE; i++) {
        if (pool->page_ids[i] == UINT32_MAX) {
            slot = i;
            break;
        }
    }
    
    if (slot == -1) {
        slot = buffer_pool_evict(pool);
        if (slot == -1) return NULL; // Critical failure
    }
    
    void *page_data = malloc(PAGE_SIZE);
    pager_read(pool->pager, page_id, page_data);
    
    pool->pages[slot] = page_data;
    pool->page_ids[slot] = page_id;
    pool->last_used[slot] = pool->clock;
    pool->pin_count[slot] = 1; // Pin it immediately for use
    pool->is_dirty[slot] = 0;
    
    return page_data;
}

void buffer_pool_pin(BufferPool* pool, uint32_t page_id) {
    // Usually implicit in get_page, but explicit here for safety
    for (int i = 0; i < POOL_SIZE; i++) {
        if (pool->page_ids[i] == page_id) {
            pool->pin_count[i]++;
            return;
        }
    }
}

void buffer_pool_unpin(BufferPool* pool, uint32_t page_id) {
    for (int i = 0; i < POOL_SIZE; i++) {
        if (pool->page_ids[i] == page_id) {
            if (pool->pin_count[i] > 0)
                pool->pin_count[i]--;
            return;
        }
    }
}

void buffer_pool_mark_dirty(BufferPool* pool, uint32_t page_id) {
    for (int i = 0; i < POOL_SIZE; i++) {
        if (pool->page_ids[i] == page_id) {
            pool->is_dirty[i] = 1;
            return;
        }
    }
}

// Writes every dirty page. A page whose write fails stays dirty, so a later
// flush retries it. Returns 0 if every dirty page was written, -1 otherwise.
int buffer_pool_flush_all(BufferPool* pool) {
    int rc = 0;
    for (int i = 0; i < POOL_SIZE; i++) {
        if (pool->page_ids[i] != UINT32_MAX && pool->is_dirty[i]) {
            if (pager_write(pool->pager, pool->page_ids[i], pool->pages[i]) == 0) {
                pool->is_dirty[i] = 0;
            } else {
                rc = -1;
            }
        }
    }
    return rc;
}

// Flushes and frees the pool. Returns -1 if a dirty page could not be
// written; the pool is freed either way, so those changes are lost.
int buffer_pool_close(BufferPool* pool) {
    int rc = buffer_pool_flush_all(pool);
    for (int i = 0; i < POOL_SIZE; i++) {
        if (pool->pages[i]) free(pool->pages[i]);
    }
    pager_close(pool->pager);
    free(pool);
    return rc;
}
