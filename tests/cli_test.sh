#!/bin/sh
# End-to-end test of the tarn command line tool.
# usage: cli_test.sh path/to/tarn
set -eu
TARN="$1"
WORK=$(mktemp -d "${TMPDIR:-/tmp}/tarn-cli.XXXXXX")
trap 'rm -rf "$WORK"' EXIT
cd "$WORK"

fail() { echo "FAIL: $*" >&2; exit 1; }

cat > schema.json <<'JSON'
{"fields":{"title":{"type":"text","analyzer":"english"},"body":{"type":"text","analyzer":"english"},
 "tag":{"type":"keyword"},"price":{"type":"numeric"}}}
JSON
cat > docs.jsonl <<'JSON'
{"id":"1","title":"The quick brown fox","body":"A quick brown fox jumps over the lazy dog","tag":"animal","price":10}
{"id":"2","title":"Lazy dogs","body":"Dogs sleep all day in the sun","tag":"animal","price":5}
{"id":"3","title":"Bread","body":"Brown bread with butter","tag":"food","price":3}
this line is not json
JSON

# One bad line: exit code 2, three documents indexed.
set +e
"$TARN" index idx docs.jsonl --schema schema.json > out.txt 2> err.txt
code=$?
set -e
[ "$code" -eq 2 ] || fail "index exit code $code"
grep -q "indexed 3 documents (1 rejected)" out.txt || fail "index summary: $(cat out.txt)"
grep -q "line 4" err.txt || fail "bad line not reported"

"$TARN" search idx 'brown' > out.txt
grep -q "^2 hits" out.txt || fail "search brown: $(cat out.txt)"
"$TARN" search idx 'dogs AND tag:animal' --json > out.json
grep -q '"total": 2' out.json || fail "search json: $(cat out.json)"
"$TARN" search idx 'price:[4 TO *]' --sort price:desc > out.txt
head -2 out.txt | tail -1 | grep -q "^1 " || fail "sort order: $(cat out.txt)"
"$TARN" search idx '*' --facet tag > out.txt
grep -q "animal *2" out.txt || fail "facet: $(cat out.txt)"
"$TARN" get idx 2 | grep -q '"Lazy dogs"' || fail "get"
"$TARN" delete idx 2
"$TARN" search idx 'dogs' > out.txt
grep -q "^1 hits" out.txt || fail "after delete: $(cat out.txt)"
"$TARN" stats idx | grep -q "2 live, 1 deleted" || fail "stats"
"$TARN" merge idx | grep -q "merged" || fail "merge"
"$TARN" stats idx | grep -q "2 live, 0 deleted" || fail "stats after merge"
"$TARN" check idx | grep -q "^ok" || fail "check"

# Corrupt one byte in the middle of a postings file: check must fail.
f=$(ls idx/*.pst | head -1)
size=$(wc -c < "$f")
printf 'Z' | dd of="$f" bs=1 seek=$((size / 2)) conv=notrunc 2> /dev/null
set +e
"$TARN" check idx > out.txt
code=$?
set -e
[ "$code" -eq 1 ] || fail "check on corrupt index returned $code"
grep -q "checksum" out.txt || fail "check output: $(cat out.txt)"

"$TARN" search missing-dir x 2> err.txt && fail "search on missing dir succeeded"
"$TARN" bogus 2> /dev/null && fail "unknown command succeeded"
echo "cli tests passed"
