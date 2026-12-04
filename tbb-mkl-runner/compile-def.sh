#!/bin/bash
# Сборка раннера, в котором работу параллелит сам oneMKL (OpenMP-слой),
# а oneTBB однопоточный. Результат: ./a.out (запускать через run.sh).
#
# Слой MKL: предпочтительно libmkl_gnu_thread + libgomp (из gcc, есть всегда).
# Если его нет — libmkl_intel_thread + libiomp5. TBB-слой (libmkl_tbb_thread)
# НЕ подходит: при однопоточном TBB он тоже получил бы один поток.

LIB=/home/sosnovskaya/.local/lib
INC=/home/sosnovskaya/.local/include

if [ -f "$LIB/libmkl_gnu_thread.so.2" ]; then
  echo "Слой MKL: GNU OpenMP (libmkl_gnu_thread + libgomp)"
  THREAD_LIBS=("$LIB/libmkl_gnu_thread.so.2")
  OMP_FLAGS=(-fopenmp)
elif [ -f "$LIB/libmkl_intel_thread.so.2" ] && ls "$LIB"/libiomp5.so* >/dev/null 2>&1; then
  echo "Слой MKL: Intel OpenMP (libmkl_intel_thread + libiomp5)"
  THREAD_LIBS=("$LIB/libmkl_intel_thread.so.2" "$(ls "$LIB"/libiomp5.so* | head -1)")
  OMP_FLAGS=()      # без -fopenmp: второй рантайм OpenMP (libgomp) подтягивать нельзя
else
  echo "Не найден многопоточный OpenMP-слой MKL в $LIB. Есть такие слои:"
  ls "$LIB" | grep -E 'libmkl_.*(thread|sequential)|libiomp|libgomp'
  exit 1
fi

g++ -O3 -std=c++17 "${OMP_FLAGS[@]}" ./TbbMklRunner.cpp \
  -I"$INC" -L"$LIB" \
  -Wl,-rpath,"$LIB" \
  -Wl,--no-as-needed \
  "$LIB/libmkl_intel_lp64.so.2" \
  "${THREAD_LIBS[@]}" \
  "$LIB/libmkl_core.so.2" \
  "$LIB/libtbb.so" \
  -lpthread -lm -ldl \
  -o a.out && chmod +x a.out
