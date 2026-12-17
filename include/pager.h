#ifndef INVENTIX_PAGER_H
#define INVENTIX_PAGER_H

#include <stdint.h>
#include <stdio.h>

#define PAGE_SIZE 4096
// Upper bound on pages in one file. Page offsets are passed to fseek as a
// long, which is 32 bits on Windows, so the file must stay below 2 GiB.
#define TABLE_MAX_PAGES (1u << 19)

// Page Structure
typedef struct {
    void *data; // 4KB raw data
} Page;

// Pager manages the file IO
typedef struct {
    FILE *file_descriptor;
    uint32_t file_length;
    uint32_t num_pages;
    uint32_t max_pages; // Allocation limit, TABLE_MAX_PAGES unless lowered
    char *filename;
} Pager;

Pager* pager_open(const char* filename);
void pager_read(Pager* pager, uint32_t page_num, void* out_data);
// Returns 0 once the page has been written and flushed, -1 on any error.
int pager_write(Pager* pager, uint32_t page_num, const void* data);
void pager_close(Pager* pager);
uint32_t pager_get_num_pages(Pager* pager);

#endif
