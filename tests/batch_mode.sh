#!/bin/sh
# inventixdb --batch: results on stdout as TSV or JSON lines, the first failed
# statement stops the run with its line number on stderr, credentials come
# from the environment only.
#
# Usage: tests/batch_mode.sh PATH_TO_INVENTIXDB
set -u

bin=$1
case $bin in
    /*) ;;
    *) bin=$(pwd)/$bin ;;
esac

dir=batch_mode.tmp
rm -rf "$dir"
mkdir "$dir" || exit 2
cd "$dir" || exit 2

fail() {
    echo "batch_mode: $1" >&2
    exit 1
}

# The CLI does not free its ASTs yet (the TODO in main.c), so a sanitizer
# build would report leaks and change the exit statuses this test checks.
ASAN_OPTIONS=${ASAN_OPTIONS:+$ASAN_OPTIONS:}detect_leaks=0
export ASAN_OPTIONS

INVENTIXDB_USER=admin
INVENTIXDB_PASSWORD='Admin@123'
export INVENTIXDB_USER INVENTIXDB_PASSWORD

# Runs the CLI in batch mode; stdout to out.txt, stderr to err.txt, status
# in $status.
run() {
    "$bin" "$@" > out.txt 2> err.txt
    status=$?
}

same_file() {
    [ "$(cksum < "$1")" = "$(cksum < "$2")" ]
}

expect_status() {
    [ "$status" -eq "$1" ] || { cat err.txt >&2; fail "$2: exit status was $status, expected $1"; }
}

# 1. A script with a comment, a statement over two lines, a ';' and an
#    escaped tab inside strings, and two SELECTs.
cat > ok.sql <<'SQL'
-- inventory
CREATE TABLE items (id INT PRIMARY KEY, name TEXT, qty INT);
INSERT INTO items VALUES (2, 'bolt;nut', 40),
                         (1, 'tab\there', 7);
SELECT * FROM items ORDER BY id;
SELECT name FROM items WHERE id = 2;
SQL
printf 'id\tname\tqty\n1\ttab\\there\t7\n2\tbolt;nut\t40\n\nname\nbolt;nut\n' > expected.tsv
run --batch ok.sql
expect_status 0 "successful script"
same_file out.txt expected.tsv || { cat out.txt >&2; fail "TSV output differs"; }
grep -q "Table 'items' created" out.txt && fail "a status message reached stdout"

# 2. A second process reads the rows back from stdin, as JSON.
printf '%s\n' 'SELECT id, qty FROM items ORDER BY id;' ';' 'SELECT * FROM items WHERE id = 9;' |
    "$bin" --batch - --json > out.txt 2> err.txt
status=$?
expect_status 0 "JSON from stdin"
printf '%s\n' '{"line":1,"columns":["id","qty"],"rows":[["1","7"],["2","40"]]}' \
    '{"line":3,"columns":["id","name","qty"],"rows":[]}' > expected.json
same_file out.txt expected.json || { cat out.txt >&2; fail "JSON output differs"; }

# 3. A syntax error stops the run at its line; nothing after it runs.
printf '%s\n' "INSERT INTO items VALUES (3, 'kept', 1);" '' \
    'SELEC * FROM items;' "INSERT INTO items VALUES (4, 'never', 1);" > syntax.sql
run --batch syntax.sql
expect_status 1 "syntax error"
grep -q "line 3: statement failed" err.txt || { cat err.txt >&2; fail "syntax error: no line number on stderr"; }
[ -s out.txt ] && fail "syntax error: output on stdout"
printf 'SELECT id FROM items ORDER BY id;\n' > ids.sql
run --batch ids.sql
expect_status 0 "reading ids"
[ "$(cat out.txt)" = "$(printf 'id\n1\n2\n3')" ] || { cat out.txt >&2; fail "statements around the syntax error ran wrongly"; }

# 4. A statement the executor rejects fails too, with its message on stderr
#    and no colour codes.
printf '%s\n' 'SELECT * FROM items WHERE id = 1;' 'DROP DATABASE public;' 'SELECT * FROM items;' > reject.sql
run --batch reject.sql
expect_status 1 "rejected statement"
grep -q "line 2: statement failed" err.txt || { cat err.txt >&2; fail "rejected statement: no line number"; }
grep -q "Cannot drop the default database" err.txt || { cat err.txt >&2; fail "rejected statement: no reason"; }
esc=$(printf '\033')
grep -q "$esc" err.txt && fail "colour codes on stderr"
[ "$(wc -l < out.txt | tr -d ' ')" = 2 ] || { cat out.txt >&2; fail "only the first SELECT should have printed"; }

# 5. A wrong password or missing credentials: status 3, nothing runs.
printf "INSERT INTO items VALUES (5, 'intruder', 1);\n" > intrude.sql
INVENTIXDB_PASSWORD=wrong run --batch intrude.sql
expect_status 3 "wrong password"
grep -q "login failed" err.txt || { cat err.txt >&2; fail "wrong password: no reason given"; }
[ -s out.txt ] && fail "wrong password: output on stdout"
(unset INVENTIXDB_PASSWORD; "$bin" --batch intrude.sql > out.txt 2> err.txt)
status=$?
expect_status 3 "missing password"
grep -q "INVENTIXDB_PASSWORD" err.txt || fail "missing password: not explained"
run --batch ids.sql
[ "$(cat out.txt)" = "$(printf 'id\n1\n2\n3')" ] || { cat out.txt >&2; fail "a statement ran without a login"; }

# 6. Usage errors and unreadable scripts.
run --batch
expect_status 2 "--batch without a file"
run --json
expect_status 2 "--json without --batch"
run --batch missing.sql
expect_status 2 "missing script"
grep -q "missing.sql" err.txt || fail "missing script: not named"

# 7. A string left open at the end of the script.
printf "INSERT INTO items VALUES (6, 'open, 1);\n" > open.sql
run --batch open.sql
expect_status 1 "unterminated string"
grep -q "line 1: unterminated string" err.txt || { cat err.txt >&2; fail "unterminated string not reported"; }

cd .. && rm -rf "$dir"
echo "batch_mode: all cases passed"
