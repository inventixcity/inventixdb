/*
 * Buffer pool write-back tests.
 *
 * A failing writer is simulated by reopening the pager's file read-only, so
 * every fwrite fails the same way on every platform. Then checks that a
 * failed eviction or flush leaves the dirty frame resident with its page ID,
 * dirty bit and bytes, that a later successful flush persists those bytes,
 * and that close reports a page it could not write.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "buffer_pool.h"

static int g_failures = 0;
static int g_checks = 0;

#define CHECK(cond) do { \
    g_checks++; \
    if (!(cond)) { \
        fprintf(stderr, "%s:%d: check failed: %s\n", __FILE__, __LINE__, #cond); \
        g_failures++; \
    } \
} while (0)

#define TEST_DB "test_buffer_pool.db"

static unsigned char pattern_byte(uint32_t page_id, int version) {
    return (unsigned char)(page_id * 37 + 11 + version * 101);
}

static void fill_page(void *page, uint32_t page_id, int version) {
    memset(page, pattern_byte(page_id, version), PAGE_SIZE);
}

static int page_has(const void *page, uint32_t page_id, int version) {
    const unsigned char *bytes = page;
    unsigned char want = pattern_byte(page_id, version);
    for (size_t i = 0; i < PAGE_SIZE; i++) {
        if (bytes[i] != want) return 0;
    }
    return 1;
}

/* Swaps the pager's stream for one opened with `mode` on the same file. */
static int reopen_pager_file(BufferPool *pool, const char *mode) {
    fclose(pool->pager->file_descriptor);
    pool->pager->file_descriptor = fopen(TEST_DB, mode);
    return pool->pager->file_descriptor != NULL;
}

static int frame_of(BufferPool *pool, uint32_t page_id) {
    for (int i = 0; i < POOL_SIZE; i++) {
        if (pool->page_ids[i] == page_id) return i;
    }
    return -1;
}

/* Fills every frame with pages 0..POOL_SIZE-1, each dirty and unpinned. */
static void dirty_every_frame(BufferPool *pool, int version) {
    for (uint32_t id = 0; id < POOL_SIZE; id++) {
        void *page = buffer_pool_get_page(pool, id);
        CHECK(page != NULL);
        if (!page) continue;
        fill_page(page, id, version);
        buffer_pool_mark_dirty(pool, id);
        buffer_pool_unpin(pool, id);
    }
}

static void check_frames_resident_and_dirty(BufferPool *pool, uint32_t first, uint32_t count, int version) {
    for (uint32_t id = first; id < first + count; id++) {
        int frame = frame_of(pool, id);
        CHECK(frame >= 0);
        if (frame < 0) continue;
        CHECK(pool->is_dirty[frame] == 1);
        CHECK(pool->pages[frame] != NULL);
        CHECK(pool->pages[frame] && page_has(pool->pages[frame], id, version));
    }
}

/* Reads the file back with a fresh pager and checks pages first..first+count. */
static void check_file_pages(uint32_t first, uint32_t count, int version) {
    Pager *pager = pager_open(TEST_DB);
    CHECK(pager != NULL);
    if (!pager) return;
    CHECK(pager_get_num_pages(pager) >= first + count);
    unsigned char page[PAGE_SIZE];
    for (uint32_t id = first; id < first + count; id++) {
        pager_read(pager, id, page);
        CHECK(page_has(page, id, version));
    }
    pager_close(pager);
}

static void test_pager_write_reports_failure(void) {
    remove(TEST_DB);
    Pager *pager = pager_open(TEST_DB);
    CHECK(pager != NULL);
    if (!pager) return;
    unsigned char page[PAGE_SIZE];
    fill_page(page, 0, 0);
    CHECK(pager_write(pager, 0, page) == 0);

    fclose(pager->file_descriptor);
    pager->file_descriptor = fopen(TEST_DB, "rb");
    CHECK(pager->file_descriptor != NULL);
    fill_page(page, 0, 1);
    CHECK(pager_write(pager, 0, page) == -1);
    /* The error is cleared, so the next failure is reported again. */
    CHECK(pager_write(pager, 1, page) == -1);
    pager_close(pager);

    check_file_pages(0, 1, 0);
    remove(TEST_DB);
}

static void test_failed_eviction_keeps_dirty_frames(void) {
    remove(TEST_DB);
    BufferPool *pool = buffer_pool_init(TEST_DB);
    CHECK(pool != NULL);
    if (!pool) return;
    dirty_every_frame(pool, 0);

    CHECK(reopen_pager_file(pool, "rb"));
    /* Every frame is dirty and no write can succeed, so nothing is evicted. */
    CHECK(buffer_pool_get_page(pool, POOL_SIZE) == NULL);
    CHECK(frame_of(pool, POOL_SIZE) == -1);
    check_frames_resident_and_dirty(pool, 0, POOL_SIZE, 0);

    /* A failed flush keeps them dirty as well. */
    CHECK(buffer_pool_flush_all(pool) == -1);
    check_frames_resident_and_dirty(pool, 0, POOL_SIZE, 0);

    /* Once writes work again the same bytes reach the file. */
    CHECK(reopen_pager_file(pool, "r+b"));
    CHECK(buffer_pool_flush_all(pool) == 0);
    for (int i = 0; i < POOL_SIZE; i++) CHECK(pool->is_dirty[i] == 0);
    CHECK(buffer_pool_close(pool) == 0);
    check_file_pages(0, POOL_SIZE, 0);
    remove(TEST_DB);
}

static void test_eviction_skips_unwritable_dirty_frame(void) {
    remove(TEST_DB);
    BufferPool *pool = buffer_pool_init(TEST_DB);
    CHECK(pool != NULL);
    if (!pool) return;
    dirty_every_frame(pool, 0);
    CHECK(buffer_pool_flush_all(pool) == 0);

    /* Pages 0..4 are dirty again and are the least recently used. */
    const uint32_t dirty = POOL_SIZE / 2;
    for (uint32_t id = 0; id < dirty; id++) {
        int frame = frame_of(pool, id);
        CHECK(frame >= 0);
        if (frame < 0) continue;
        fill_page(pool->pages[frame], id, 1);
        buffer_pool_mark_dirty(pool, id);
    }

    CHECK(reopen_pager_file(pool, "rb"));
    void *page = buffer_pool_get_page(pool, POOL_SIZE);
    CHECK(page != NULL);
    if (page) buffer_pool_unpin(pool, POOL_SIZE);
    /* A clean page made room; the dirty ones were kept. */
    CHECK(frame_of(pool, dirty) == -1);
    check_frames_resident_and_dirty(pool, 0, dirty, 1);

    CHECK(reopen_pager_file(pool, "r+b"));
    CHECK(buffer_pool_close(pool) == 0);
    check_file_pages(0, dirty, 1);
    check_file_pages(dirty, POOL_SIZE - dirty, 0);
    remove(TEST_DB);
}

static void test_close_reports_unwritten_page(void) {
    remove(TEST_DB);
    BufferPool *pool = buffer_pool_init(TEST_DB);
    CHECK(pool != NULL);
    if (!pool) return;
    void *page = buffer_pool_get_page(pool, 0);
    CHECK(page != NULL);
    if (page) {
        fill_page(page, 0, 0);
        buffer_pool_mark_dirty(pool, 0);
        buffer_pool_unpin(pool, 0);
    }
    CHECK(reopen_pager_file(pool, "rb"));
    CHECK(buffer_pool_close(pool) == -1);

    /* A clean pool closes without error. */
    pool = buffer_pool_init(TEST_DB);
    CHECK(pool != NULL);
    if (pool) CHECK(buffer_pool_close(pool) == 0);
    remove(TEST_DB);
}

int main(void) {
    test_pager_write_reports_failure();
    test_failed_eviction_keeps_dirty_frames();
    test_eviction_skips_unwritable_dirty_frame();
    test_close_reports_unwritten_page();

    if (g_failures) {
        fprintf(stderr, "test_buffer_pool: %d of %d checks failed\n", g_failures, g_checks);
        return 1;
    }
    printf("test_buffer_pool: all %d checks passed\n", g_checks);
    return 0;
}
