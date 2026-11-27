#!/usr/bin/env bash
set -euo pipefail

PORT=18080
PORT_RO=18081
TMP_DIR="$(mktemp -d)"
HIST_FILE="${TMP_DIR}/chat_history.log"
SERVER_LOG="${TMP_DIR}/server.log"
SERVER_RO_LOG="${TMP_DIR}/server_ro.log"

SERVER_PID=""
SERVER_RO_PID=""
PIDS_TO_KILL=()

cleanup() {
    local status=$?
    for pid in "${PIDS_TO_KILL[@]:-}"; do
        if [[ -n "${pid}" ]] && kill -0 "${pid}" 2>/dev/null; then
            kill -9 "${pid}" 2>/dev/null || true
            wait "${pid}" 2>/dev/null || true
        fi
    done
    for spid in "${SERVER_PID}" "${SERVER_RO_PID}"; do
        if [[ -n "${spid}" ]] && kill -0 "${spid}" 2>/dev/null; then
            kill -INT "${spid}" 2>/dev/null || true
            wait "${spid}" 2>/dev/null || true
        fi
    done
    if (( status == 0 )); then
        rm -rf "${TMP_DIR}"
    else
        echo "ОШИБКА: тест прервался с кодом ${status}. Журналы сохранены: ${TMP_DIR}" >&2
        for log in "${TMP_DIR}"/*.log; do
            [[ -f "${log}" ]] || continue
            echo "--- Последние 30 строк ${log} ---" >&2
            tail -n 30 "${log}" >&2
        done
    fi
}
trap cleanup EXIT

check_text() {
    local description="$1" pattern="$2" actual="$3"
    echo "  Проверка: ${description}"
    echo "  Ищем в ответе: ${pattern}"
    if grep -q -- "${pattern}" <<<"${actual}"; then
        echo "  Получено: $(grep -m 1 -- "${pattern}" <<<"${actual}" | cut -c 1-180)"
    else
        echo "  НЕ НАЙДЕНО. Фактический ответ:" >&2
        printf '%s\n' "${actual}" >&2
        return 1
    fi
}

wait_for_grep() {
    local file="$1"
    local pattern="$2"
    local tries="${3:-40}"
    for ((i = 0; i < tries; ++i)); do
        if [[ -f "${file}" ]] && grep -q "${pattern}" "${file}"; then
            echo "  Ожидаем: ${pattern}"
            echo "  Получено: $(grep -m 1 "${pattern}" "${file}" | cut -c 1-180)"
            return 0
        fi
        sleep 0.1
    done
    echo "FAIL: не дождались '${pattern}' в ${file}"
    [[ -f "${file}" ]] && tail -n 20 "${file}"
    return 1
}

echo "1. Проверка ошибки подключения при выключенном сервере..."
echo "  Действие: клиент подключается к 127.0.0.1:${PORT} без запущенного сервера."
echo "  Ожидаем: сообщение об ошибке и ненулевой код завершения."
if ./build/chat_client 127.0.0.1 "${PORT}" ghost >"${TMP_DIR}/no_server.log" 2>&1; then
    echo "FAIL: клиент должен был вернуть ошибку"; exit 1
fi
echo "  Получено: $(cat "${TMP_DIR}/no_server.log")"
echo "OK"

echo "2. Запуск сервера и проверка ошибки занятого порта..."
./build/chat_server --debug-fsm "${PORT}" "${HIST_FILE}" >"${SERVER_LOG}" 2>&1 &
SERVER_PID=$!
wait_for_grep "${SERVER_LOG}" "TCP-сервер (П2) запущен"

echo "  Действие: запускаем второй сервер на порту ${PORT}; ожидаем ошибку."
if ./build/chat_server "${PORT}" "${HIST_FILE}" >"${TMP_DIR}/occupied_port.log" 2>&1; then
    echo "FAIL: второй сервер не должен был занять тот же порт"; exit 1
fi
echo "  Получено: $(cat "${TMP_DIR}/occupied_port.log")"
echo "OK"

echo "3. Проверка одновременного общения двух клиентов (alice <-> bob) и занятого ника..."
FIFO_A="${TMP_DIR}/alice.fifo"
FIFO_B="${TMP_DIR}/bob.fifo"
LOG_A="${TMP_DIR}/alice.log"
LOG_B="${TMP_DIR}/bob.log"
mkfifo "${FIFO_A}" "${FIFO_B}"
exec 5<>"${FIFO_A}"
exec 6<>"${FIFO_B}"

./build/chat_client --debug-fsm 127.0.0.1 "${PORT}" alice <"${FIFO_A}" >"${LOG_A}" 2>&1 &
PID_A=$!
PIDS_TO_KILL+=("${PID_A}")

./build/chat_client --debug-fsm 127.0.0.1 "${PORT}" bob <"${FIFO_B}" >"${LOG_B}" 2>&1 &
PID_B=$!
PIDS_TO_KILL+=("${PID_B}")

wait_for_grep "${LOG_A}" "\[OK\] Подключено"
wait_for_grep "${LOG_B}" "\[OK\] Подключено"

# Проверка отказа на дубликат ника, пока alice в сети
DUP_OUT="$(./build/chat_client 127.0.0.1 "${PORT}" alice </dev/null 2>&1 || true)"
check_text "Повторный вход с ником alice" "nickname_in_use" "${DUP_OUT}"

# PING/PONG, двусторонний чат, неизвестная команда и слишком длинная строка
LONG_MSG="$(printf 'A%.0s' $(seq 1 1100))"
echo "  Alice отправляет /ping, 'Привет, Боб!', /badcmd и строку длиной 1100 байт."
printf "/ping\nПривет, Боб!\n/badcmd\n%s\n" "${LONG_MSG}" >&5
wait_for_grep "${LOG_A}" "\[PONG\]"
wait_for_grep "${LOG_B}" "alice: Привет, Боб!"
wait_for_grep "${LOG_A}" "Неизвестная команда"
wait_for_grep "${LOG_A}" "слишком длинное"

printf "Привет, Алиса!\n" >&6
echo "  Bob отправляет: Привет, Алиса!"
wait_for_grep "${LOG_A}" "bob: Привет, Алиса!"

printf "/quit\n" >&5
printf "/quit\n" >&6
wait "${PID_A}"
wait "${PID_B}"
exec 5>&-
exec 6>&-
echo "OK"

echo "4. Проверка ветки 2.2 (ошибка протокола до HELLO) через /dev/tcp..."
exec 3<>"/dev/tcp/127.0.0.1/${PORT}"
printf "PING\nMSG without_hello\nFOOBAR\nQUIT\n" >&3
RAW_RESP="$(timeout 2 cat <&3 || true)"
exec 3>&-
echo "  Отправлено без HELLO: PING, MSG without_hello, FOOBAR, QUIT."
check_text "Ответ на PING" "PONG" "${RAW_RESP}"
check_text "Сообщение до HELLO" "ERR handshake_required" "${RAW_RESP}"
check_text "Неизвестная команда" "ERR unknown_command" "${RAW_RESP}"
check_text "Выход" "BYE" "${RAW_RESP}"
echo "OK"

echo "5. Проверка резкого обрыва точного PID chat_client (kill -9)..."
FIFO_K="${TMP_DIR}/killer.fifo"
LOG_K="${TMP_DIR}/killer.log"
mkfifo "${FIFO_K}"
exec 7<>"${FIFO_K}"

./build/chat_client 127.0.0.1 "${PORT}" killer <"${FIFO_K}" >"${LOG_K}" 2>&1 &
KILL_PID=$!
PIDS_TO_KILL+=("${KILL_PID}")

wait_for_grep "${LOG_K}" "\[OK\] Подключено"
kill -9 "${KILL_PID}"
echo "  Завершён процесс клиента PID=${KILL_PID}; проверяем работу сервера и повторный вход."
wait "${KILL_PID}" 2>/dev/null || true
exec 7>&-

# Сервер должен быть жив, очистить сессию и принять нового клиента с тем же ником
sleep 0.2
kill -0 "${SERVER_PID}"
AFTER_KILL="$(printf "/ping\n/quit\n" | ./build/chat_client 127.0.0.1 "${PORT}" killer 2>&1)"
check_text "PING после аварийного отключения" "\[PONG\]" "${AFTER_KILL}"
echo "OK"

echo "6. Проверка потоковой истории (> 64 КиБ: 120 длинных сообщений)..."
echo "  Отправляем 120 сообщений по 700 символов; запрашиваем /history 120."
PAYLOAD_700="$(printf 'X%.0s' $(seq 1 700))"
BULK_IN="${TMP_DIR}/bulk_in.txt"
: >"${BULK_IN}"
for i in $(seq 1 120); do
    printf "MSG_%03d_%s\n" "${i}" "${PAYLOAD_700}" >>"${BULK_IN}"
done
printf "/quit\n" >>"${BULK_IN}"

./build/chat_client 127.0.0.1 "${PORT}" spammer <"${BULK_IN}" >/dev/null 2>&1

HIST_OUT="$(printf "/history 120\n/quit\n" | ./build/chat_client 127.0.0.1 "${PORT}" reader 2>&1)"
check_text "Количество сообщений" "История переписки (120 сообщ.)" "${HIST_OUT}"
check_text "Первая запись" "MSG_001_" "${HIST_OUT}"
check_text "Последняя запись" "MSG_120_" "${HIST_OUT}"
check_text "История закончилась" "Конец истории" "${HIST_OUT}"
echo "  Длинные строки показаны не полностью; проверяется их наличие в полном ответе."
echo "OK"

echo "7. Перезапуск сервера и проверка сохранённой истории..."
kill -INT "${SERVER_PID}"
wait "${SERVER_PID}" || true
: >"${SERVER_LOG}"
./build/chat_server "${PORT}" "${HIST_FILE}" >>"${SERVER_LOG}" 2>&1 &
SERVER_PID=$!
wait_for_grep "${SERVER_LOG}" "TCP-сервер (П2) запущен"

RESTART_OUT="$(printf "/history 5\n/quit\n" | ./build/chat_client 127.0.0.1 "${PORT}" charlie 2>&1)"
check_text "Последняя запись после перезапуска" "MSG_120_" "${RESTART_OUT}"
echo "OK"

echo "8. Проверка поведения при невозможности записи файла истории..."
./build/chat_server "${PORT_RO}" "${TMP_DIR}/no_such_dir/history.log" >"${SERVER_RO_LOG}" 2>&1 &
SERVER_RO_PID=$!
wait_for_grep "${SERVER_RO_LOG}" "TCP-сервер (П2) запущен"

RO_OUT="$(printf "Тест без записи на диск\n/quit\n" | ./build/chat_client 127.0.0.1 "${PORT_RO}" tester 2>&1)"
echo "  Путь истории находится в несуществующей папке; отправляем сообщение."
check_text "Сообщение доставлено" "tester: Тест без записи на диск" "${RO_OUT}"
check_text "Предупреждение о записи" "history_save_failed" "${RO_OUT}"
echo "OK"

echo "=== ВСЕ 8 ТЕСТОВ ПРОЙДЕНЫ ==="
