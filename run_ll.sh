#!/bin/bash
# Пропускаем UI-скрипты (открывают окна и висят в цикле)
SKIP="guide.lolli mini.lolli mini2.lolli mini3.lolli narrow.lolli diag.lolli"

FAIL_DIR="$PWD/examples/fail"
mkdir -p "$FAIL_DIR"
# Чистим только .txt от прошлых прогонов (сами .lolli не трогаем)
rm -f "$FAIL_DIR"/*.txt

echo "=== Прогон всех examples/*.lolli (кроме UI) ==="
PASS=0
FAIL=0
FAILED=""

for f in examples/*.lolli; do
    base=$(basename "$f")
    skip=0
    for s in $SKIP; do
        [ "$base" = "$s" ] && skip=1 && break
    done
    [ $skip -eq 1 ] && continue

    printf "%-28s ... " "$base"
    out=$(timeout 10 ./lolli "$f" 2>&1)
    rc=$?

    if [ $rc -eq 0 ]; then
        echo "OK"
        PASS=$((PASS+1))
    elif [ $rc -eq 124 ]; then
        echo "TIMEOUT"
        FAIL=$((FAIL+1))
        FAILED="$FAILED $base(timeout)"
        cp "$f" "$FAIL_DIR/${base}.txt"
        echo "--- TIMEOUT after 10s ---" > "$FAIL_DIR/${base}.log.txt"
        echo "$out" >> "$FAIL_DIR/${base}.log.txt"
    else
        echo "FAIL (rc=$rc)"
        echo "  $out" | head -3
        FAIL=$((FAIL+1))
        FAILED="$FAILED $base"
        cp "$f" "$FAIL_DIR/${base}.txt"
        {
            echo "=== exit code: $rc ==="
            echo "=== output ==="
            echo "$out"
        } > "$FAIL_DIR/${base}.log.txt"
    fi
done

echo ""
echo "=== Итого: PASS=$PASS, FAIL=$FAIL ==="
[ -n "$FAILED" ] && echo "Провалились:$FAILED"
[ $FAIL -gt 0 ] && echo "Сохранено в: $FAIL_DIR/ (копии как *.txt, вывод как *.log.txt)"
