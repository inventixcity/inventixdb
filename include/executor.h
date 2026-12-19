#ifndef INVENTIX_EXECUTOR_H
#define INVENTIX_EXECUTOR_H

#include "parser.h"
#include "storage.h"
#include "query_result.h"

typedef struct {
    char current_db[64];
    char current_user[64];
    // Set by the executor when the current statement fails.
    int failed;
    // When nonzero, SELECT keeps its rows in `results` instead of printing
    // a table. The caller owns `results` and frees it with result_set_free.
    int capture_results;
    ResultSet *results;
} SessionContext;

// Runs one statement. Returns 0 on success and -1 when the statement failed;
// the reason is written to `out` either way.
int execute_query(ASTNode *node, KVStore *store, SessionContext *ctx, FILE *out);

#endif
