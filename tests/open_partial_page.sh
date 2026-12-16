#!/bin/sh
# The CLI must refuse a data.db that ends in a partial page: exit nonzero,
# say why on stderr, and leave the file exactly as it was.
#
# Usage: tests/open_partial_page.sh PATH_TO_INVENTIXDB
set -u

bin=$1
case $bin in
    /*) ;;
    *) bin=$(pwd)/$bin ;;
esac

dir=open_partial_page.tmp
rm -rf "$dir"
mkdir "$dir" || exit 2
cd "$dir" || exit 2

fail() {
    echo "open_partial_page: $1" >&2
    exit 1
}

# One page of a repeating pattern plus one trailing byte.
awk 'BEGIN { for (i = 0; i < 4097; i++) printf "%c", 65 + i % 26 }' > data.db
cp data.db expected.db
[ "$(wc -c < data.db | tr -d ' ')" = 4097 ] || fail "could not build a 4097-byte data.db"

"$bin" < /dev/null > stdout.txt 2> stderr.txt
status=$?

# Exactly 1: a crash also exits nonzero but is not a clean refusal.
[ "$status" -eq 1 ] || fail "exit status was $status, expected 1"
grep -q "data.db is 4097 bytes" stderr.txt && grep -q "cannot start" stderr.txt || {
    cat stderr.txt >&2
    fail "stderr does not explain the error"
}
# cksum is in coreutils; cmp is not installed on every MSYS2 runner.
[ "$(cksum < data.db)" = "$(cksum < expected.db)" ] || fail "data.db was modified"
[ ! -e inventix.log ] || fail "the write-ahead log was created"

cd .. && rm -rf "$dir"
echo "open_partial_page: refused with exit status $status, data.db unchanged"
