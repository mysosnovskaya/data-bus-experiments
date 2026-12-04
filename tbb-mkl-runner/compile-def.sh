#!/bin/bash
# Сборка раннера: между работами параллелит oneTBB (flow graph), внутри работы —
# oneMKL с TBB-слоем (libmkl_tbb_thread), оба на одном планировщике TBB.
# Результат: ./a.out (запускать через run.sh).

LIB=/home/sosnovskaya/.local/lib
INC=/home/sosnovskaya/.local/include

if [ ! -f "$LIB/libmkl_tbb_thread.so.2" ]; then
  echo "Не найден $LIB/libmkl_tbb_thread.so.2 — нужен TBB-слой MKL. Есть такие слои:"
  ls "$LIB" | grep -E 'libmkl_.*(thread|sequential)'
  exit 1
fi

g++ -O3 -std=c++17 ./TbbMklRunner.cpp \
  -I"$INC" -L"$LIB" \
  -Wl,-rpath,"$LIB" \
  -Wl,--no-as-needed \
  "$LIB/libmkl_intel_lp64.so.2" \
  "$LIB/libmkl_tbb_thread.so.2" \
  "$LIB/libmkl_core.so.2" \
  "$LIB/libtbb.so" \
  -lstdc++ -lpthread -lm -ldl \
  -o a.out && chmod +x a.out
