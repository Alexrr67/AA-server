#!/usr/bin/env bash
# Нагрузочный прогон wrk по сценариям A-E.
#
# Переменные окружения:
#   OUT_DIR=perf-results/mutex     куда писать summary.csv и raw/
#   DURATION=60s                   длительность одного замера wrk
#   CONNECTIONS=100,1000,10000     число keep-alive соединений
#   SERVER_THREADS=1,2,4,8         --threads сервера
#   WRK_THREADS=2                  число потоков генератора wrk
#   STORAGE=mutex|sharded
#   SCENARIOS=health,read_heavy,write_heavy,hot_key,mixed
#   SERVER_BIN=build/server
#   PORT=8080
#   WRK_TIMEOUT=30s
set -euo pipefail

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/../.." && pwd)"
cd "$ROOT"

OUT_DIR="${OUT_DIR:-perf-results/mutex}"
DURATION="${DURATION:-60s}"
CONNECTIONS="${CONNECTIONS:-100,1000,10000}"
SERVER_THREADS="${SERVER_THREADS:-1,2,4,8}"
WRK_THREADS="${WRK_THREADS:-2}"
STORAGE="${STORAGE:-mutex}"
SCENARIOS="${SCENARIOS:-health,read_heavy,write_heavy,hot_key,mixed}"
SERVER_BIN="${SERVER_BIN:-build/server}"
PORT="${PORT:-8080}"
WRK_TIMEOUT="${WRK_TIMEOUT:-30s}"
BASE_URL="http://127.0.0.1:${PORT}"

if [[ ! -x "$SERVER_BIN" ]]; then
  echo "server binary not found or not executable: $SERVER_BIN" >&2
  exit 1
fi
if ! command -v wrk >/dev/null 2>&1; then
  echo "wrk is not installed" >&2
  exit 1
fi

mkdir -p "${OUT_DIR}/raw"
CSV="${OUT_DIR}/summary.csv"
if [[ ! -f "$CSV" ]]; then
  echo "scenario,storage,server_threads,wrk_threads,connections,duration,rps,latency_avg_ms,latency_p50_ms,latency_p99_ms,latency_max_ms,socket_errors,non2xx,server_rss_kb,raw_file" > "$CSV"
fi

declare -a conn_list thread_list scenario_list
IFS=',' read -r -a conn_list <<< "$CONNECTIONS"
IFS=',' read -r -a thread_list <<< "$SERVER_THREADS"
IFS=',' read -r -a scenario_list <<< "$SCENARIOS"

server_pid=""
cleanup() {
  if [[ -n "$server_pid" ]] && kill -0 "$server_pid" 2>/dev/null; then
    kill -TERM "$server_pid" 2>/dev/null || true
    wait "$server_pid" 2>/dev/null || true
  fi
}
trap cleanup EXIT INT TERM

wait_for_health() {
  for _ in $(seq 1 100); do
    if curl -fsS "${BASE_URL}/health" >/dev/null 2>&1; then
      return 0
    fi
    if ! kill -0 "$server_pid" 2>/dev/null; then
      return 1
    fi
    sleep 0.1
  done
  return 1
}

# Печатает строку CSV для одного файла wrk. Если метрики не найдены — NA.
parse_wrk_csv() {
  local raw_file="$1"
  awk -v scenario="$2" -v storage="$3" -v threads="$4" -v wrk_threads="$5" \
      -v connections="$6" -v duration="$7" -v raw_path="$raw_file" '
    function to_ms(text) {
      value = text + 0
      if (text ~ /us$/) return value / 1000.0
      if (text ~ /ms$/) return value
      if (text ~ /s$/) return value * 1000.0
      return value
    }
    /Requests\/sec:/ { rps = $2 }
    /^[[:space:]]+Latency[[:space:]]+[0-9]/ {
      avg = to_ms($2)
      max = to_ms($4)
    }
    /^[[:space:]]+[0-9]+%/ {
      pct = $1
      gsub(/%/, "", pct)
      if (pct == "50") p50 = to_ms($2)
      if (pct == "99") p99 = to_ms($2)
    }
    /Socket errors:/ {
      for (i = 1; i <= NF; i++) {
        if ($i == "connect" || $i == "read" || $i == "write" || $i == "timeout") {
          count = $(i + 1)
          gsub(/,/, "", count)
          socket_errors += count
        }
      }
      saw_socket_errors = 1
    }
    /Non-2xx or 3xx responses:/ {
      non2xx = $NF
      saw_non2xx = 1
    }
    END {
      if (!saw_socket_errors) socket_errors = 0
      if (!saw_non2xx) non2xx = 0
      if (rps == "" || p50 == "" || p99 == "") {
        printf "%s,%s,%s,%s,%s,%s,NA,NA,NA,NA,NA,%s,%s,__RSS__,__RAW__\n",
               scenario, storage, threads, wrk_threads, connections, duration,
               socket_errors, non2xx
      } else {
        printf "%s,%s,%s,%s,%s,%s,%.2f,%.3f,%.3f,%.3f,%.3f,%d,%d,__RSS__,__RAW__\n",
               scenario, storage, threads, wrk_threads, connections, duration,
               rps, avg, p50, p99, max, socket_errors, non2xx
      }
    }' "$raw_file"
}

for scenario in "${scenario_list[@]}"; do
  script="${ROOT}/scripts/perf/${scenario}.lua"
  if [[ ! -f "$script" ]]; then
    echo "unknown scenario or missing script: $scenario" >&2
    exit 2
  fi

  for threads in "${thread_list[@]}"; do
    for connections in "${conn_list[@]}"; do
      tag="${scenario}_t${threads}_c${connections}"
      raw_file="${OUT_DIR}/raw/${tag}.txt"
      server_log="${OUT_DIR}/raw/server_${tag}.log"

      echo "[$(date -u +%H:%M:%S)] start ${tag} storage=${STORAGE} duration=${DURATION}"
      "$SERVER_BIN" --port "$PORT" --threads "$threads" --storage "$STORAGE" \
        >"$server_log" 2>&1 &
      server_pid=$!
      if ! wait_for_health; then
        echo "server failed to start; see $server_log" >&2
        cat "$server_log" >&2 || true
        exit 1
      fi

      # Для B нужно 100 исходных объектов; для остальных достаточно id=1.
      seed_count=100
      if [[ "$scenario" == "health" || "$scenario" == "hot_key" ]]; then
        seed_count=1
      fi
      bash "${ROOT}/scripts/perf/seed.sh" "$BASE_URL" "$seed_count"

      set +e
      wrk --latency -t"$WRK_THREADS" -c"$connections" -d"$DURATION" -T"$WRK_TIMEOUT" \
        -s "$script" "${BASE_URL}/" >"$raw_file" 2>&1
      wrk_status=$?
      set -e

      rss_kb="$(awk '/^VmRSS:/ { print $2 }' "/proc/${server_pid}/status" 2>/dev/null || echo 0)"
      row="$(parse_wrk_csv "$raw_file" "$scenario" "$STORAGE" "$threads" "$WRK_THREADS" "$connections" "$DURATION")"
      row="${row/__RSS__/$rss_kb}"
      row="${row/__RAW__/$raw_file}"
      echo "$row" >> "$CSV"
      echo "[$(date -u +%H:%M:%S)] done  ${tag} wrk_exit=${wrk_status} rss_kb=${rss_kb} $(echo "$row" | awk -F, '{print "rps=" $7 " p50=" $9 " p99=" $10}')"

      kill -TERM "$server_pid" 2>/dev/null || true
      wait "$server_pid" 2>/dev/null || true
      server_pid=""
    done
  done
done

echo "Done. Summary: ${CSV}"
