#!/bin/sh
# gentrack.sh - gentrack_server 启动/停止/重启/状态脚本（POSIX sh 兼容）
# 用法: gentrack.sh {start|stop|restart|status}
# 说明: gentrack_server 从进程工作目录相对路径 etc/ 读取配置，
#       启动时必须 cd 到项目根目录再执行 ../gentrack_server。
set -u

# 项目根目录 = 本脚本所在 bin/ 的上级（readlink -f 兼容软链接与任意工作目录）
SCRIPT=$(readlink -f "$0" 2>/dev/null || echo "$0")
BIN_DIR=$(dirname "$SCRIPT")
ROOT_DIR=$(dirname "$BIN_DIR")

BIN="$ROOT_DIR/gentrack_server"
CONF_DIR="etc"
PID_FILE="$BIN_DIR/gentrack.pid"
LOG_DIR="$ROOT_DIR/log"
LOG_FILE="$LOG_DIR/gentrack_server.log"
PORT=7778
HEALTH="http://127.0.0.1:$PORT/api/health"

find_pid() {
    if [ -f "$PID_FILE" ]; then
        pid=$(cat "$PID_FILE" 2>/dev/null)
        if [ -n "$pid" ] && [ -d "/proc/$pid" ] \
           && grep -q "gentrack_server" "/proc/$pid/cmdline" 2>/dev/null; then
            echo "$pid"
            return 0
        fi
        rm -f "$PID_FILE"
    fi
    for d in /proc/[0-9]*; do
        if grep -q "gentrack_server" "$d/cmdline" 2>/dev/null; then
            echo "${d#/proc/}"
            return 0
        fi
    done
    return 1
}

start() {
    if pid=$(find_pid); then
        echo "gentrack_server 已在运行 (pid $pid)"
        return 0
    fi
    # 端口被残留进程占用时明确报错，避免启动假成功
    if curl -sf -o /dev/null "$HEALTH" 2>/dev/null; then
        echo "错误: 端口 $PORT 已有服务响应 /api/health，请先排查残留进程"
        return 1
    fi
    [ -x "$BIN" ] || { echo "错误: 未找到可执行文件 $BIN，请先 make"; return 1; }
    mkdir -p "$LOG_DIR"
    # 关键: 工作目录必须为项目根，服务按相对路径 etc/ 读配置
    cd "$ROOT_DIR" || return 1
    nohup "$BIN" "$CONF_DIR" >> "$LOG_FILE" 2>&1 &
    echo $! > "$PID_FILE"
    # 轮询 /api/health 确认就绪（最多 20 秒）
    i=0
    while [ $i -lt 40 ]; do
        if curl -sf -o /dev/null "$HEALTH" 2>/dev/null; then
            echo "gentrack_server 启动成功 (pid $(cat "$PID_FILE")) $HEALTH"
            return 0
        fi
        if ! kill -0 "$(cat "$PID_FILE" 2>/dev/null)" 2>/dev/null; then
            echo "启动失败，日志末尾:"
            tail -5 "$LOG_FILE"
            rm -f "$PID_FILE"
            return 1
        fi
        sleep 0.5
        i=$((i + 1))
    done
    echo "警告: 进程已拉起但 $PORT 20 秒内未就绪，请查日志 $LOG_FILE"
    return 1
}

stop() {
    if ! pid=$(find_pid); then
        echo "gentrack_server 未在运行"
        return 0
    fi
    kill "$pid" 2>/dev/null
    i=0
    while [ $i -lt 20 ]; do
        kill -0 "$pid" 2>/dev/null || break
        sleep 0.25
        i=$((i + 1))
    done
    if kill -0 "$pid" 2>/dev/null; then
        echo "5 秒未退出, 强制结束"
        kill -9 "$pid" 2>/dev/null
    fi
    rm -f "$PID_FILE"
    echo "gentrack_server 已停止"
}

status() {
    if pid=$(find_pid); then
        echo "gentrack_server 运行中 (pid $pid)"
        curl -s "$HEALTH" && echo
    else
        echo "gentrack_server 未运行"
    fi
}

case "${1:-}" in
    start)   start ;;
    stop)    stop ;;
    restart) stop; start ;;
    status)  status ;;
    *) echo "用法: $0 {start|stop|restart|status}"; exit 1 ;;
esac
