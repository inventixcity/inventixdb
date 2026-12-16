#include <stdio.h>
#include <stdlib.h>
#include <errno.h>
#include <string.h>
#include <sys/stat.h>
#include "pager.h"

// Opens an existing database file or creates it when it does not exist.
// Returns NULL, with the reason on stderr, when the file cannot be opened
// or its length is not a whole number of pages. A file is only created when
// it is absent, so an existing file that fails to open is never truncated.
Pager* pager_open(const char* filename) {
    FILE *fd = fopen(filename, "r+b"); // Try open existing
    if (!fd) {
        if (errno != ENOENT) {
            fprintf(stderr, "Could not open database file %s: %s\n", filename, strerror(errno));
            return NULL;
        }
        fd = fopen(filename, "w+b"); // Create new
        if (!fd) {
            fprintf(stderr, "Could not create database file %s: %s\n", filename, strerror(errno));
            return NULL;
        }
    }

    long length = -1;
    if (fseek(fd, 0, SEEK_END) == 0) {
        length = ftell(fd);
    }
    if (length < 0) {
        fprintf(stderr, "Could not read the length of database file %s: %s\n", filename, strerror(errno));
        fclose(fd);
        return NULL;
    }
    if (length % PAGE_SIZE != 0) {
        // A partial page means a torn write or a file that is not a
        // database. Refuse it rather than guess, and leave it untouched.
        fprintf(stderr, "Database file %s is %ld bytes, which is not a whole number of %d-byte pages; "
                        "it is damaged or not an InventixDB file. Refusing to open it.\n",
                filename, length, PAGE_SIZE);
        fclose(fd);
        return NULL;
    }

    Pager* pager = malloc(sizeof(Pager));
    char *name = strdup(filename);
    if (!pager || !name) {
        fprintf(stderr, "Out of memory opening database file %s\n", filename);
        free(pager);
        free(name);
        fclose(fd);
        return NULL;
    }
    pager->file_descriptor = fd;
    pager->filename = name;
    pager->file_length = (uint32_t)length;
    pager->num_pages = pager->file_length / PAGE_SIZE;
    pager->max_pages = TABLE_MAX_PAGES;

    return pager;
}

void pager_read(Pager* pager, uint32_t page_num, void* out_data) {
    if (page_num >= pager->max_pages) {
         printf("Tried to fetch page number out of bounds. %u >= %u\n", page_num, pager->max_pages);
         memset(out_data, 0, PAGE_SIZE);
         return; 
         // In real DB, we would grow file. Here we treat read OOB as error or empty?
         // Proper flow checks num_pages first.
    }
    
    // Check key
    fseek(pager->file_descriptor, (long)page_num * PAGE_SIZE, SEEK_SET);
    size_t bytes_read = fread(out_data, 1, PAGE_SIZE, pager->file_descriptor);
    
    if (bytes_read < PAGE_SIZE) {
        // If could not read full page, it might be a new page allocation scenario
        // Zero out the rest
        memset((char*)out_data + bytes_read, 0, PAGE_SIZE - bytes_read);
    }
}

void pager_write(Pager* pager, uint32_t page_num, const void* data) {
    fseek(pager->file_descriptor, (long)page_num * PAGE_SIZE, SEEK_SET);
    size_t bytes_written = fwrite(data, 1, PAGE_SIZE, pager->file_descriptor);
    if (bytes_written != PAGE_SIZE) {
        printf("Could not write full page to disk.\n");
    }
    fflush(pager->file_descriptor);
}

void pager_close(Pager* pager) {
    if (pager->file_descriptor) {
         fclose(pager->file_descriptor);
    }
    if (pager->filename) {
        free(pager->filename);
    }
    free(pager);
}

// Pages handed out so far. This includes pages that are still only in the
// buffer pool, so it can be ahead of the file length.
uint32_t pager_get_num_pages(Pager* pager) {
    return pager->num_pages;
}
