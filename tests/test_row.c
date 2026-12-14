/*
 * Row encoding tests.
 *
 * Round-trips rows through row_serialize/row_deserialize and feeds the
 * decoder truncated and corrupt buffers, which must be rejected without
 * reading past the end of the input.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "row.h"

static int g_failures = 0;
static int g_checks = 0;

#define CHECK(cond) do { \
    g_checks++; \
    if (!(cond)) { \
        fprintf(stderr, "%s:%d: check failed: %s\n", __FILE__, __LINE__, #cond); \
        g_failures++; \
    } \
} while (0)

/* Builds a linked NodeList over `values` using the caller's storage. */
static NodeList *make_list(NodeList *nodes, char **values, int n) {
    for (int i = 0; i < n; i++) {
        memset(&nodes[i], 0, sizeof(nodes[i]));
        nodes[i].value = values[i];
        nodes[i].next = (i + 1 < n) ? &nodes[i + 1] : NULL;
    }
    return n > 0 ? &nodes[0] : NULL;
}

/* Appends a 4-byte native int to buf at *pos. */
static void put_int(unsigned char *buf, size_t *pos, int v) {
    memcpy(buf + *pos, &v, sizeof(int));
    *pos += sizeof(int);
}

/*
 * Decodes a heap copy of exactly `size` bytes so ASan flags any read past
 * the end of the input. Expects failure, a zeroed count and no result.
 */
static void check_rejected(const unsigned char *bytes, size_t size) {
    unsigned char *copy = malloc(size ? size : 1);
    memcpy(copy, bytes, size);
    int count = 12345;
    char **cols = row_deserialize(copy, size, &count);
    CHECK(cols == NULL);
    CHECK(count == 0);
    row_free_result(cols, count);
    free(copy);
}

static void test_round_trip_multiple_columns(void) {
    char *values[] = {"42", "alice", "", "a longer value with spaces"};
    NodeList nodes[4];
    size_t size = 0;
    void *buf = row_serialize(make_list(nodes, values, 4), &size);
    CHECK(buf != NULL);
    CHECK(size == sizeof(int) + 4 * sizeof(int) + 2 + 5 + 0 + 26);

    int count = -1;
    char **cols = row_deserialize(buf, size, &count);
    CHECK(cols != NULL);
    CHECK(count == 4);
    for (int i = 0; cols && i < count && i < 4; i++) {
        CHECK(strcmp(cols[i], values[i]) == 0);
    }
    row_free_result(cols, count);
    free(buf);
}

static void test_round_trip_empty_strings(void) {
    char *values[] = {"", ""};
    NodeList nodes[2];
    size_t size = 0;
    void *buf = row_serialize(make_list(nodes, values, 2), &size);
    CHECK(size == 3 * sizeof(int));

    int count = -1;
    char **cols = row_deserialize(buf, size, &count);
    CHECK(cols != NULL);
    CHECK(count == 2);
    if (cols && count == 2) {
        CHECK(cols[0][0] == '\0');
        CHECK(cols[1][0] == '\0');
    }
    row_free_result(cols, count);
    free(buf);
}

static void test_zero_columns(void) {
    size_t size = 0;
    void *buf = row_serialize(NULL, &size);
    CHECK(size == sizeof(int));

    int count = -1;
    char **cols = row_deserialize(buf, size, &count);
    CHECK(cols != NULL);
    CHECK(count == 0);
    row_free_result(cols, count);
    free(buf);
}

static void test_short_count(void) {
    unsigned char buf[8];
    size_t pos = 0;
    put_int(buf, &pos, 1);
    check_rejected(buf, 0);
    check_rejected(buf, sizeof(int) - 1);

    int count = 7;
    CHECK(row_deserialize(NULL, 16, &count) == NULL);
    CHECK(count == 0);
}

static void test_count_out_of_range(void) {
    unsigned char buf[8];
    size_t pos = 0;
    put_int(buf, &pos, -1);
    check_rejected(buf, pos);

    /* Claims three columns but has room for no length fields at all. */
    pos = 0;
    put_int(buf, &pos, 3);
    check_rejected(buf, pos);
}

static void test_incomplete_length_field(void) {
    unsigned char buf[32];
    size_t pos = 0;
    put_int(buf, &pos, 2);
    put_int(buf, &pos, 2);
    memcpy(buf + pos, "ok", 2);
    pos += 2;
    /* Second column's length is cut off after two of its four bytes. */
    put_int(buf, &pos, 5);
    check_rejected(buf, pos - 2);
}

static void test_negative_length(void) {
    unsigned char buf[32];
    size_t pos = 0;
    put_int(buf, &pos, 2);
    put_int(buf, &pos, 1);
    buf[pos++] = 'x';
    put_int(buf, &pos, -4);
    memcpy(buf + pos, "abcd", 4);
    pos += 4;
    check_rejected(buf, pos);
}

static void test_truncated_final_value(void) {
    char *values[] = {"7", "bob", "truncated"};
    NodeList nodes[3];
    size_t size = 0;
    unsigned char *buf = row_serialize(make_list(nodes, values, 3), &size);

    /* Every proper prefix of a valid row is invalid. */
    for (size_t cut = 0; cut < size; cut++) {
        check_rejected(buf, cut);
    }
    free(buf);
}

static void test_length_past_end(void) {
    unsigned char buf[16];
    size_t pos = 0;
    put_int(buf, &pos, 1);
    put_int(buf, &pos, 0x7fffffff);
    memcpy(buf + pos, "abc", 3);
    pos += 3;
    check_rejected(buf, pos);
}

int main(void) {
    test_round_trip_multiple_columns();
    test_round_trip_empty_strings();
    test_zero_columns();
    test_short_count();
    test_count_out_of_range();
    test_incomplete_length_field();
    test_negative_length();
    test_truncated_final_value();
    test_length_past_end();

    if (g_failures) {
        fprintf(stderr, "test_row: %d of %d checks failed\n", g_failures, g_checks);
        return 1;
    }
    printf("test_row: all %d checks passed\n", g_checks);
    return 0;
}
