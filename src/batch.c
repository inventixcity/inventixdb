// Non-interactive mode: `inventixdb --batch FILE|- [--json]`.
//
// Statements are read from a file or stdin and run in order. SELECT results
// are the only thing written to stdout (TSV by default, JSON lines with
// --json). Messages, warnings and log output go to stderr, and the first
// failed statement stops the run with its line number on stderr.

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <errno.h>

#ifdef _WIN32
#include <io.h>
#include <fcntl.h>
#else
#include <unistd.h>
#endif

#include "batch.h"
#include "lexer.h"
#include "parser.h"
#include "storage.h"
#include "executor.h"
#include "system.h"
#include "config.h"
#include "logger.h"
#include "transaction.h"
#include "query_result.h"
#include "security.h"

// Forward-declare from auth.h (avoid User struct conflict with security.h)
void auth_init(KVStore *store);

// Line of the statement being run, for the exit handler below.
static int g_current_line = 0;

// Some parser errors call exit(1) directly. Say which statement it was.
static void report_unfinished_statement(void) {
    if (g_current_line > 0) {
        fprintf(stderr, "inventixdb: line %d: statement failed\n", g_current_line);
    }
}

// ---------------------------------------------------------------------------
// Output
// ---------------------------------------------------------------------------

// TSV field: backslash, tab, newline and carriage return are escaped so that
// every row stays on one line and splits cleanly on tabs.
static void write_tsv_field(FILE *out, const char *s) {
    for (; *s; s++) {
        switch (*s) {
            case '\\': fputs("\\\\", out); break;
            case '\t': fputs("\\t", out); break;
            case '\n': fputs("\\n", out); break;
            case '\r': fputs("\\r", out); break;
            default: fputc(*s, out);
        }
    }
}

static const char *cell(const ResultRow *row, int i) {
    return (i < row->column_count && row->values[i]) ? row->values[i] : "NULL";
}

// One header line with the column names, then one line per row. Result sets
// after the first are preceded by an empty line.
static void write_tsv(FILE *out, const ResultSet *rs, int first) {
    if (!first) fputc('\n', out);
    for (int i = 0; i < rs->column_count; i++) {
        if (i) fputc('\t', out);
        write_tsv_field(out, rs->column_names[i] ? rs->column_names[i] : "");
    }
    fputc('\n', out);
    for (const ResultRow *row = rs->rows; row; row = row->next) {
        for (int i = 0; i < rs->column_count; i++) {
            if (i) fputc('\t', out);
            write_tsv_field(out, cell(row, i));
        }
        fputc('\n', out);
    }
}

static void write_json_string(FILE *out, const char *s) {
    fputc('"', out);
    for (; *s; s++) {
        unsigned char c = (unsigned char)*s;
        switch (c) {
            case '"': fputs("\\\"", out); break;
            case '\\': fputs("\\\\", out); break;
            case '\n': fputs("\\n", out); break;
            case '\r': fputs("\\r", out); break;
            case '\t': fputs("\\t", out); break;
            default:
                if (c < 0x20) fprintf(out, "\\u%04x", c);
                else fputc(c, out);
        }
    }
    fputc('"', out);
}

// One object per SELECT on a single line:
// {"line":3,"columns":["id","name"],"rows":[["1","a"]]}
static void write_json(FILE *out, const ResultSet *rs, int line) {
    fprintf(out, "{\"line\":%d,\"columns\":[", line);
    for (int i = 0; i < rs->column_count; i++) {
        if (i) fputc(',', out);
        write_json_string(out, rs->column_names[i] ? rs->column_names[i] : "");
    }
    fputs("],\"rows\":[", out);
    for (const ResultRow *row = rs->rows; row; row = row->next) {
        if (row != rs->rows) fputc(',', out);
        fputc('[', out);
        for (int i = 0; i < rs->column_count; i++) {
            if (i) fputc(',', out);
            write_json_string(out, cell(row, i));
        }
        fputc(']', out);
    }
    fputs("]}\n", out);
}

// Copies what a statement printed to stderr without ANSI colour codes.
static void copy_without_colour(FILE *from, FILE *to) {
    int c;
    rewind(from);
    while ((c = fgetc(from)) != EOF) {
        if (c == '\033') {
            int next = fgetc(from);
            if (next == '[') {
                while ((c = fgetc(from)) != EOF && !(c >= '@' && c <= '~')) {}
                continue;
            }
            if (next == EOF) break;
            c = next;
        }
        fputc(c, to);
    }
}

// ---------------------------------------------------------------------------
// Reading statements
// ---------------------------------------------------------------------------

typedef struct {
    FILE *in;
    int line;          // line of the next character to read
    int raw_pending;   // character read past a CR, or EOF
    int pending;       // one character pushed back by read_statement, or EOF
    char *buf;
    size_t len, cap;
} StatementReader;

// Next character with CR LF and lone CR turned into '\n'.
static int reader_raw_getc(StatementReader *r) {
    int c;
    if (r->raw_pending != EOF) {
        c = r->raw_pending;
        r->raw_pending = EOF;
        return c;
    }
    c = fgetc(r->in);
    if (c == '\r') {
        int next = fgetc(r->in);
        if (next != '\n' && next != EOF) r->raw_pending = next;
        c = '\n';
    }
    return c;
}

static int reader_getc(StatementReader *r) {
    int c;
    if (r->pending != EOF) {
        c = r->pending;
        r->pending = EOF;
    } else {
        c = reader_raw_getc(r);
    }
    if (c == '\n') r->line++;
    return c;
}

// Pushes back the character reader_getc just returned.
static void reader_ungetc(StatementReader *r, int c) {
    if (c == EOF) return;
    if (c == '\n') r->line--;
    r->pending = c;
}

static int reader_append(StatementReader *r, int c) {
    if (r->len + 2 > r->cap) {
        size_t cap = r->cap ? r->cap * 2 : 256;
        char *grown = realloc(r->buf, cap);
        if (!grown) return -1;
        r->buf = grown;
        r->cap = cap;
    }
    r->buf[r->len++] = (char)c;
    r->buf[r->len] = '\0';
    return 0;
}

// True when s holds nothing but whitespace and semicolons.
static int is_blank(const char *s) {
    for (; *s; s++) {
        if (*s != ' ' && *s != '\t' && *s != '\n' && *s != ';') return 0;
    }
    return 1;
}

enum { READ_STATEMENT, READ_END, READ_UNTERMINATED, READ_NO_MEMORY };

// Reads the next statement, up to and including its terminating ';', into
// r->buf. Semicolons inside quoted strings do not end a statement, and
// "-- ..." comments outside strings are dropped. A statement may span lines;
// *start_line is the line it starts on.
static int read_statement(StatementReader *r, int *start_line) {
    char quote = 0;
    int c;
    r->len = 0;
    if (r->buf) r->buf[0] = '\0';
    *start_line = 0;

    while ((c = reader_getc(r)) != EOF) {
        if (quote) {
            if (reader_append(r, c) != 0) return READ_NO_MEMORY;
            if (c == '\\') {
                int escaped = reader_getc(r);
                if (escaped == EOF) break;
                if (reader_append(r, escaped) != 0) return READ_NO_MEMORY;
            } else if (c == quote) {
                quote = 0;
            }
            continue;
        }
        if (c == '-') {
            int next = reader_getc(r);
            if (next == '-') {
                while ((c = reader_getc(r)) != EOF && c != '\n') {}
                if (c == EOF) break;
                if (reader_append(r, '\n') != 0) return READ_NO_MEMORY;
                continue;
            }
            reader_ungetc(r, next);
        }
        if (*start_line == 0 && c != ' ' && c != '\t' && c != '\n') {
            *start_line = r->line;
        }
        if (reader_append(r, c) != 0) return READ_NO_MEMORY;
        if (c == '\'' || c == '"') {
            quote = (char)c;
        } else if (c == ';') {
            return READ_STATEMENT;
        }
    }

    if (quote) return READ_UNTERMINATED;
    if (r->len == 0 || is_blank(r->buf)) return READ_END;
    return READ_STATEMENT; // last statement without a ';'
}

// ---------------------------------------------------------------------------
// Running
// ---------------------------------------------------------------------------

// Runs one statement. Returns 0 on success and -1 if it failed; whatever the
// executor printed is shown on stderr only in the second case.
static int run_statement(const char *sql, int line, KVStore *store,
                         SessionContext *ctx, FILE *results, int json, int *selects) {
    FILE *messages = tmpfile();
    FILE *out = messages ? messages : stderr;
    int status = -1;

    TokenList *tokens = tokenize(sql);
    if (tokens->count > 0 && tokens->tokens[0].type != TOKEN_EOF) {
        // The parser prints its own errors to stdout, which is stderr here.
        fflush(stdout);
        ASTNode *ast = parse(tokens);
        fflush(stdout);
        if (ast) {
            status = execute_query(ast, store, ctx, out);
            // free_ast(ast); // TODO: Implement AST cleanup (as in the REPL)
        } else {
            fprintf(out, "syntax error\n");
        }
    } else {
        status = 0;
    }
    free_token_list(tokens);

    if (status == 0 && ctx->results) {
        if (json) write_json(results, ctx->results, line);
        else write_tsv(results, ctx->results, *selects == 0);
        (*selects)++;
    }
    if (ctx->results) {
        result_set_free(ctx->results);
        ctx->results = NULL;
    }

    if (status != 0 && messages) copy_without_colour(messages, stderr);
    if (messages) fclose(messages);
    return status;
}

// Keeps the real stdout for results and points file descriptor 1 at stderr,
// so that banners and messages printed anywhere in the engine cannot end up
// in the machine-readable output.
static FILE *take_stdout(void) {
    fflush(stdout);
    int fd = dup(fileno(stdout));
    if (fd < 0) return NULL;
    if (dup2(fileno(stderr), fileno(stdout)) < 0) {
        close(fd);
        return NULL;
    }
    // Keep stray output in order with what is written to stderr.
    setvbuf(stdout, NULL, _IONBF, 0);
#ifdef _WIN32
    // Same bytes on every platform: no CR LF translation.
    _setmode(fd, _O_BINARY);
#endif
    FILE *results = fdopen(fd, "wb");
    if (!results) close(fd);
    return results;
}

int batch_run(const char *path, int json) {
    FILE *in = stdin;
    if (strcmp(path, "-") != 0) {
        in = fopen(path, "rb");
        if (!in) {
            fprintf(stderr, "inventixdb: cannot read %s: %s\n", path, strerror(errno));
            return BATCH_USAGE;
        }
    }

    FILE *results = take_stdout();
    if (!results) {
        fprintf(stderr, "inventixdb: cannot set up standard output: %s\n", strerror(errno));
        if (in != stdin) fclose(in);
        return BATCH_FAILED;
    }

    config_init_defaults(&g_config);
    config_load(&g_config, "inventix.conf");
    logger_init();
    // Only errors reach stderr; the rest is noise for a script.
    logger_set_console_level(LOG_LEVEL_ERROR);
    txn_manager_init();
    query_cache_init(64 * 1024 * 1024);

    int status = BATCH_OK;
    KVStore *store = kv_create();
    if (!store) {
        fprintf(stderr, "InventixDB cannot start: the database in this directory could not be opened.\n");
        query_cache_shutdown();
        fclose(results);
        if (in != stdin) fclose(in);
        return BATCH_FAILED;
    }
    sys_init(store);
    auth_init(store);
    security_init();

    SessionContext ctx;
    memset(&ctx, 0, sizeof(ctx));
    strcpy(ctx.current_db, "public");
    ctx.capture_results = 1;

    // Credentials only from the environment: arguments are visible to every
    // user on the machine through the process list.
    const char *user = getenv("INVENTIXDB_USER");
    const char *password = getenv("INVENTIXDB_PASSWORD");
    if (!user || !*user || !password) {
        fprintf(stderr, "inventixdb: set INVENTIXDB_USER and INVENTIXDB_PASSWORD to run a batch\n");
        status = BATCH_AUTH_FAILED;
    } else {
        char error_msg[256] = {0};
        Session *session = NULL;
        if (security_login(user, password, "127.0.0.1", 0, &session, error_msg) != 0 || !session) {
            fprintf(stderr, "inventixdb: login failed for user '%s': %s\n", user, error_msg);
            LOG_SECURITY("Batch login failed: user '%s' (%s)", user, error_msg);
            status = BATCH_AUTH_FAILED;
        } else {
            strncpy(ctx.current_user, session->username, sizeof(ctx.current_user) - 1);
            LOG_SECURITY("Batch login: user '%s' authenticated successfully", user);
        }
    }

    if (status == BATCH_OK) {
        StatementReader reader = { in, 1, EOF, EOF, NULL, 0, 0 };
        int selects = 0, line = 0;
        atexit(report_unfinished_statement);
        for (;;) {
            int got = read_statement(&reader, &line);
            if (got == READ_END) break;
            if (got == READ_UNTERMINATED) {
                fprintf(stderr, "inventixdb: line %d: unterminated string\n", line);
                status = BATCH_FAILED;
                break;
            }
            if (got == READ_NO_MEMORY) {
                fprintf(stderr, "inventixdb: line %d: out of memory\n", line);
                status = BATCH_FAILED;
                break;
            }
            if (is_blank(reader.buf)) continue; // a lone ';'
            g_current_line = line;
            int failed = run_statement(reader.buf, line, store, &ctx, results, json, &selects);
            g_current_line = 0;
            fflush(results);
            if (failed) {
                fprintf(stderr, "inventixdb: line %d: statement failed\n", line);
                status = BATCH_FAILED;
                break;
            }
        }
        if (ferror(in)) {
            fprintf(stderr, "inventixdb: error reading %s\n", path);
            status = BATCH_FAILED;
        }
        free(reader.buf);
    }

    if (fclose(results) != 0 && status == BATCH_OK) {
        fprintf(stderr, "inventixdb: could not write the results: %s\n", strerror(errno));
        status = BATCH_FAILED;
    }
    if (in != stdin) fclose(in);

    security_save("security.dat");
    security_shutdown();
    query_cache_shutdown();
    // Statements that succeeded before a failure are kept, as in the REPL.
    if (kv_destroy(store) != 0) {
        fprintf(stderr, "InventixDB could not write the database on exit; "
                        "the log was kept and will be replayed on the next start.\n");
        status = BATCH_FAILED;
    }
    return status;
}
