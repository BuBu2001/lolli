#!/bin/bash
echo "=== Запуск всех тестов LoLLI ==="
PASS=0
FAIL=0

for test_file in examples/*.lolli; do
    if [ -f "$test_file" ]; then
        echo -n "Запуск $test_file... "
        if ./lolli "$test_file" > /dev/null 2>&1; then
            echo "✅ OK"
            ((PASS++))
        else
            echo "❌ FAIL"
            ((FAIL++))
        fi
    fi
done

echo "==================================="
echo "Пройдено: $PASS, Провалено: $FAIL"

if [ $FAIL -eq 0 ]; then
    exit 0
else
    exit 1
fi