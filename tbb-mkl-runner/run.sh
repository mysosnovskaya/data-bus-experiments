#!/bin/bash
# Запуск раннера (между работами — oneTBB, внутри работы — oneMKL с TBB-слоем).
#   bash run.sh <папка_с_проектами> <файл_результатов> [--no-checks]
# Фоновый запуск с логом в файл:
#   nohup bash run.sh ../tbb-parallel-runner/two-chains-series-new/ tbb_mkl_two_chains_new_results.txt > tbb_mkl_two_chains_new_run.log 2>&1 &

# Переменные, которые могли бы ограничить или перенастроить потоки MKL, убираем:
# число потоков здесь задаёт арена TBB, а не MKL/OpenMP.
unset MKL_NUM_THREADS OMP_NUM_THREADS MKL_THREADING_LAYER MKL_DYNAMIC

echo "=== запуск $(date '+%F %T') на $(hostname), коммит $(git -C "$(dirname "$0")" rev-parse --short HEAD 2>/dev/null), аргументы: $* ==="

exec "$(dirname "$0")/a.out" "$@"
