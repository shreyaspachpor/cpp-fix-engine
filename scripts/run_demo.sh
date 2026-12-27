#!/usr/bin/env bash
# Builds the server if needed, starts a simulated market and opens the dashboard.
# Extra arguments go to the server, e.g. scripts/run_demo.sh --port 9000
set -euo pipefail
cd "$(dirname "$0")/.."

cmake -B build -DCMAKE_BUILD_TYPE=Release -DEXCH_BUILD_TESTS=OFF
cmake --build build --config Release --parallel --target exchange_server

port=8080
args=("$@")
for ((i = 0; i < ${#args[@]}; i++)); do
    if [[ ${args[i]} == --port ]]; then port=${args[i + 1]:-8080}; fi
done
url="http://127.0.0.1:${port}"

(
    for _ in $(seq 50); do
        if (exec 3<>"/dev/tcp/127.0.0.1/${port}") 2>/dev/null; then
            if command -v xdg-open >/dev/null; then xdg-open "$url" >/dev/null 2>&1
            elif command -v open >/dev/null; then open "$url"
            fi
            break
        fi
        sleep 0.2
    done
) &

exec ./build/exchange_server --demo "$@"
