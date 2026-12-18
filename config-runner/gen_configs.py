#!/usr/bin/env python3
"""
gen_configs.py — генератор конфигураций для сбора обучающих данных ML-модели.

Режимы:
  single — только одноядерные работы (cores = 1). 2..10 работ в конфигурации.
  mixed  — работы с cores 1..10, суммарно 2..10 ядер, обязательно есть
           хотя бы одна работа с cores > 1.

Уникальность: конфигурации не повторяются; перестановки работ считаются
одной конфигурацией. Файлы, уже содержащие конфигурации, передаются через
--exclude (дедупликация между single и mixed, если нужно).

Запуск:
  python3 gen_configs.py single 3000 configs_single.txt
  python3 gen_configs.py mixed  3000 configs_mixed.txt --exclude configs_single.txt

Результат: файл, где каждая строка — конфигурация в формате, понятном Runner.cpp, например:
    COPY:60:2,XPY:48:2
    ERF:24:1,POW:24:2,TGAMMA:60:1
"""

import argparse
import random
from collections import Counter

# Текущий пул: 8 типов × 3 размера = 24 (тип, размер)
POOL = [
    ("TGAMMA", 123480), ("TGAMMA", 133560), ("TGAMMA", 143640),
    ("POW", 100800), ("POW", 128520), ("POW", 153720),
    ("ERF", 138600), ("ERF", 191520), ("ERF", 244440),
    ("SUM", 47880), ("SUM", 68040), ("SUM", 88200),
    ("DOT", 25200), ("DOT", 37800), ("DOT", 47880),
    ("COPY", 17640), ("COPY", 27720), ("COPY", 37800),
    ("XPY", 17640), ("XPY", 30240), ("XPY", 42840),
    ("SQRTX", 25200), ("SQRTX", 47880), ("SQRTX", 68040),
]

MAX_CORES = 10


def canon_key(jobs_str):
    """Канонический ключ для дедупликации: работы сортируются как строки."""
    return tuple(sorted(jobs_str.split(",")))


def load_excluded(paths):
    seen = set()
    for p in paths:
        try:
            with open(p, "r") as f:
                for line in f:
                    line = line.strip()
                    if line:
                        seen.add(canon_key(line))
        except FileNotFoundError:
            print(f"  [warning] файл {p} не найден — пропускаю.")
    return seen


def split_cores(total, n_parts):
    """Случайное разбиение total на n_parts положительных частей."""
    parts = [1] * n_parts
    for _ in range(total - n_parts):
        parts[random.randrange(n_parts)] += 1
    return parts


def gen_single(n_target, seen):
    """Только одноядерные работы. Суммарное число ядер = число работ."""
    lines, attempts = [], 0
    max_attempts = n_target * 100
    while len(lines) < n_target and attempts < max_attempts:
        attempts += 1
        n_works = random.randint(2, MAX_CORES)
        chosen = [random.choice(POOL) for _ in range(n_works)]
        job_str = ",".join(f"{t}:{s}:1" for (t, s) in chosen)
        key = canon_key(job_str)
        if key in seen:
            continue
        seen.add(key)
        lines.append(job_str)
    return lines, attempts


def gen_mixed(n_target, seen):
    """Работы с cores 1..10, суммарно 2..10, хотя бы одна с cores > 1."""
    lines, attempts = [], 0
    max_attempts = n_target * 200
    while len(lines) < n_target and attempts < max_attempts:
        attempts += 1
        total = random.randint(2, MAX_CORES)
        n_works = random.randint(2, total)
        parts = split_cores(total, n_works)
        if max(parts) == 1:
            # все 1-ядерные — это будет дубль single-режима, пропускаем
            continue
        chosen = [random.choice(POOL) for _ in range(n_works)]
        job_str = ",".join(f"{t}:{s}:{c}" for (t, s), c in zip(chosen, parts))
        key = canon_key(job_str)
        if key in seen:
            continue
        seen.add(key)
        lines.append(job_str)
    return lines, attempts


def main():
    ap = argparse.ArgumentParser(description=__doc__,
                                 formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("mode", choices=["single", "mixed"])
    ap.add_argument("n", type=int)
    ap.add_argument("output")
    ap.add_argument("--seed", type=int, default=42)
    ap.add_argument("--exclude", action="append", default=[])
    args = ap.parse_args()

    random.seed(args.seed)
    seen = load_excluded(args.exclude)
    print(f"Исключено {len(seen)} существующих конфигураций.")

    if args.mode == "single":
        lines, attempts = gen_single(args.n, seen)
    else:
        lines, attempts = gen_mixed(args.n, seen)

    with open(args.output, "w") as f:
        f.write("\n".join(lines) + "\n")
    print(f"Сгенерировано {len(lines)} (попыток: {attempts}) → {args.output}")

    tc, nw = Counter(), Counter()
    for l in lines:
        p = l.split(",")
        tc[sum(int(x.split(":")[2]) for x in p)] += 1
        nw[len(p)] += 1
    print(f"  по сумме ядер:  {dict(sorted(tc.items()))}")
    print(f"  по числу работ: {dict(sorted(nw.items()))}")
    if lines:
        print("Примеры:")
        for l in lines[:5]:
            print(f"  {l}")


if __name__ == "__main__":
    main()
