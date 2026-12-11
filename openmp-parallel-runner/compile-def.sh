#!/bin/bash
# Сборка OpenMP-раннера: g++ -fopenmp (libgomp) + однопоточный MKL (libmkl_sequential).
LIB=/home/sosnovskaya/.local/lib
INC=/home/sosnovskaya/.local/include

g++ -O3 -std=c++17 -fopenmp ./OmpParallelRunner.cpp \
  -I"$INC" -L"$LIB" -Wl,-rpath,"$LIB" \
  $LIB/libmkl_intel_lp64.so.2 \
  $LIB/libmkl_sequential.so.2 \
  $LIB/libmkl_core.so.2 \
  -lpthread -lm -ldl -o a.out && chmod +x a.out
