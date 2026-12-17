#!/bin/sh
# When the CLI cannot write data.db on exit it must exit nonzero, say so on
# stderr and keep the log. data.db is a link to /dev/full, where every write
# fails with ENOSPC, so this runs only where /dev/full exists natively.
#
# Usage: tests/exit_on_failed_flush.sh PATH_TO_INVENTIXDB
set -u

bin=$1
case $bin in
    /*) ;;
    *) bin=$(pwd)/$bin ;;
esac

case $(uname -s) in
    MINGW*|MSYS*|CYGWIN*)
        echo "exit_on_failed_flush: skipped, no /dev/full for native Windows programs"
        exit 0 ;;
esac
if [ ! -c /dev/full ]; then
    echo "exit_on_failed_flush: skipped, /dev/full is not available"
    exit 0
fi

dir=exit_on_failed_flush.tmp
rm -rf "$dir"
mkdir "$dir" || exit 2
cd "$dir" || exit 2

fail() {
    echo "exit_on_failed_flush: $1" >&2
    exit 1
}

# The CLI does not free its ASTs yet (the TODO in main.c), so a sanitizer
# build would report leaks and change the exit status this test checks.
ASAN_OPTIONS=${ASAN_OPTIONS:+$ASAN_OPTIONS:}detect_leaks=0
export ASAN_OPTIONS

run_cli() {
    printf '%s\n' admin 'Admin@123' \
        'CREATE TABLE t (id INT PRIMARY KEY, name TEXT);' \
        "INSERT INTO t VALUES (1, 'kept0001q');" \
        exit | "$bin" > stdout.txt 2> stderr.txt
}

# The same session against a writable data.db exits cleanly.
run_cli
status=$?
[ "$status" -eq 0 ] || { cat stderr.txt >&2; fail "clean run exited with status $status"; }

rm -f data.db data.db.ckpt inventix.log inventix.snap
ln -s /dev/full data.db || exit 2
run_cli
status=$?

[ "$status" -eq 1 ] || { cat stderr.txt >&2; fail "exit status was $status, expected 1"; }
grep -q "could not write the database on exit" stderr.txt || {
    cat stderr.txt >&2
    fail "stderr does not explain the error"
}
grep -q "kept0001q" inventix.log || fail "the log no longer holds the inserted row"

cd .. && rm -rf "$dir"
echo "exit_on_failed_flush: exit status $status, log kept"
