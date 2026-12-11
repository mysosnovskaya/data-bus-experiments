#!/bin/bash
# Запуск OpenMP-раннера (между работами — omp task, внутри работы — omp taskloop,
# MKL однопоточный).
#   bash run.sh <папка_с_проектами> <файл_результатов>
# Фоновый запуск с логом в файл:
#   nohup bash run.sh ../tbb-parallel-runner/two-chains-series-new/ omp_parallel_two_chains_new_results.txt > omp_parallel_two_chains_new_run.log 2>&1 &

# Переменные окружения OpenMP/MKL, которые могли бы переопределить число потоков
# или привязку, убираем: всё это задаёт сама программа.
unset OMP_NUM_THREADS OMP_PLACES OMP_PROC_BIND OMP_DYNAMIC OMP_WAIT_POLICY GOMP_CPU_AFFINITY GOMP_SPINCOUNT
unset MKL_NUM_THREADS MKL_THREADING_LAYER MKL_DYNAMIC

echo "=== запуск $(date '+%F %T') на $(hostname), коммит $(git -C "$(dirname "$0")" rev-parse --short HEAD 2>/dev/null), аргументы: $* ==="

exec "$(dirname "$0")/a.out" "$@"
