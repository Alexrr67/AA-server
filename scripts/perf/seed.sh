#!/usr/bin/env bash
# Создаёт count объектов с id = 1..count на только что запущенном сервере.
# Использование: scripts/perf/seed.sh [base_url] [count]
set -euo pipefail

base_url="${1:-http://127.0.0.1:8080}"
count="${2:-100}"

for ((i = 1; i <= count; i++)); do
  curl -fsS -o /dev/null -X POST "${base_url}/items" \
    -H 'Content-Type: application/json' \
    --data "{\"name\":\"seed-${i}\",\"value\":${i}}"
done
