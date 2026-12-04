#!/bin/bash
# Запуск раннера с окружением OpenMP, которое прибивает потоки MKL к счётным ядрам.
#   ./run.sh <папка_с_проектами> <файл_результатов> [--no-dynamic] [--no-checks]
# Пример фонового запуска (лог в файл):
#   nohup ./run.sh ../tbb-parallel-runner/two-chains-series-new tbb_mkl_two_chains_new_results.txt \
#       > tbb_mkl_two_chains_new_run.log 2>&1 &

# 4 потока MKL: мастер (главный поток) на ядре 0, остальные — на 1, 4, 5.
export OMP_NUM_THREADS=4
export MKL_NUM_THREADS=4
export OMP_PLACES="{0},{1},{4},{5}"
export OMP_PROC_BIND=close
# Конкурирующие способы привязки убираем, чтобы не перебили OMP_PLACES.
unset KMP_AFFINITY GOMP_CPU_AFFINITY
# MKL_DYNAMIC не трогаем: сколько потоков брать на вызов, решает сам MKL
# (принудительно все потоки — флаг --no-dynamic).

echo "=== запуск $(date '+%F %T') на $(hostname), коммит $(git -C "$(dirname "$0")" rev-parse --short HEAD 2>/dev/null), аргументы: $* ==="

exec "$(dirname "$0")/a.out" "$@"
