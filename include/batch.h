#ifndef INVENTIX_BATCH_H
#define INVENTIX_BATCH_H

// Exit statuses of `inventixdb --batch`.
enum {
    BATCH_OK = 0,
    BATCH_FAILED = 1,      // a statement failed, or the database could not be opened or written
    BATCH_USAGE = 2,       // bad arguments or an unreadable script
    BATCH_AUTH_FAILED = 3  // credentials missing from the environment or rejected
};

// Runs the statements in `path` ("-" for stdin) without a prompt.
// Credentials come from INVENTIXDB_USER and INVENTIXDB_PASSWORD. SELECT
// results go to stdout as TSV, or as one JSON object per line when `json`
// is set; everything else goes to stderr. Returns one of the statuses above.
int batch_run(const char *path, int json);

#endif
