#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "row.h"

// Format:
// [4 bytes: Count]
// For each column:
//   [4 bytes: Length]
//   [Length bytes: Data]

void* row_serialize(NodeList *values, size_t *out_size) {
    // 1. Calculate size
    int count = 0;
    size_t total_size = sizeof(int); // For count
    NodeList *curr = values;
    
    while(curr) {
        count++;
        total_size += sizeof(int); // For length
        total_size += strlen(curr->value); // For data
        curr = curr->next;
    }

    // 2. Allocate
    unsigned char *buffer = malloc(total_size);
    if (!buffer) return NULL;

    // 3. Write Data
    unsigned char *ptr = buffer;
    
    // Write Count
    memcpy(ptr, &count, sizeof(int));
    ptr += sizeof(int);
    
    curr = values;
    while(curr) {
        int len = strlen(curr->value);
        memcpy(ptr, &len, sizeof(int));
        ptr += sizeof(int);
        
        memcpy(ptr, curr->value, len);
        ptr += len;
        
        curr = curr->next;
    }
    
    *out_size = total_size;
    return (void*)buffer;
}

char** row_deserialize(void *data, size_t size, int *out_count) {
    if (out_count) *out_count = 0;
    if (!data || !out_count || size < sizeof(int)) return NULL;

    const unsigned char *ptr = (const unsigned char*)data;
    size_t remaining = size;

    // Read count
    int count;
    memcpy(&count, ptr, sizeof(int));
    ptr += sizeof(int);
    remaining -= sizeof(int);

    // Every column needs at least its length field, so a count larger than
    // the rest of the buffer can hold is corrupt.
    if (count < 0 || count > 1000 || (size_t)count > remaining / sizeof(int)) {
        return NULL;
    }

    // Allocate at least one slot so an empty row is not mistaken for failure.
    char **result = calloc(count > 0 ? (size_t)count : 1, sizeof(char*));
    if (!result) return NULL;

    for (int i = 0; i < count; i++) {
        int len;
        if (remaining < sizeof(int)) goto fail;
        memcpy(&len, ptr, sizeof(int));
        ptr += sizeof(int);
        remaining -= sizeof(int);

        if (len < 0 || (size_t)len > remaining) goto fail;

        result[i] = malloc((size_t)len + 1);
        if (!result[i]) goto fail;
        memcpy(result[i], ptr, (size_t)len);
        result[i][len] = '\0';

        ptr += len;
        remaining -= (size_t)len;
    }

    *out_count = count;
    return result;

fail:
    row_free_result(result, count);
    return NULL;
}

void row_free_result(char **columns, int count) {
    if (!columns) return;
    for(int i=0; i<count; i++) {
        if (columns[i]) free(columns[i]);
    }
    free(columns);
}
