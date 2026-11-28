#!/bin/bash
set -u

SESSION="dispersion"
LOG="dispersion_$(date +%Y%m%d_%H%M%S).log"
export LOG

# Проверка, что такой screen-сеанс уже не висит
if screen -list | grep -q "\.${SESSION}[[:space:]]"; then
    echo "Сессия '$SESSION' уже существует."
    echo "Подключиться:   screen -r $SESSION"
    echo "Убить:          screen -S $SESSION -X quit"
    exit 1
fi

# Запускаем run_all_sizes.sh внутри detached screen.
# Весь stdout+stderr прокидываем через tee в $LOG (снаружи screen, в текущей папке).
screen -dmS "$SESSION" bash -c "
    ./run_all_sizes.sh \
      TGAMMA 123480 133560 143640 \
      POW    100800 128520 153720 \
      ERF    138600 191520 244440 \
      SUM    47880  68040  88200  \
      DOT    25200  37800  47880  \
      COPY   17640  27720  37800  \
      XPY    17640  30240  42840  \
      SQRTX  25200  47880  68040 \
      2>&1 | tee -a '$LOG'

    echo
    echo '=========================================================='
    echo 'Эксперимент завершён. Окно screen остаётся открытым.'
    echo 'Выйти из него: exit'
    echo '=========================================================='
    exec bash
"

# Ждём появления лога, чтобы tail -f не упал
for _ in $(seq 1 20); do
    [ -s "$LOG" ] && break
    sleep 0.5
done

echo "Screen-сессия:  $SESSION   (attach: screen -r $SESSION)"
echo "Лог-файл:       $LOG"
echo "Подцепляюсь к логу через tail -f (Ctrl+C — отцепиться, эксперимент продолжит работать):"
echo

tail -f "$LOG"
