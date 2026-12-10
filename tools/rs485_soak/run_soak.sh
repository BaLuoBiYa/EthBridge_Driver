#!/usr/bin/env bash
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
BIN="$SCRIPT_DIR/rs485_soak"
SRC="$SCRIPT_DIR/rs485_soak.c"

IFACE="enp0s31f6"
MAC=""
MODE="dual"
DURATION=1800          # 默认 30 分钟
BAUD=8000000
FREQ=1000
PKT_SIZE=17
REPORT_INTERVAL=10
SPIKE_US=2000
IDLE_US=50
TURN_US=0
OUT_BASE="$SCRIPT_DIR/results"

usage() {
    cat <<EOF
Usage: $(basename "$0") [options]
  -i <iface>      以太网卡名 (默认: $IFACE)
  -m <mac>        下位机 MAC (默认自动通过 ebctl scan 发现)
  -M <mode>       测试模式: dual | single | pingpong (默认: $MODE)
  -d <seconds>    测试时长秒数 (默认: $DURATION = 30 分钟)
  -b <baud>       波特率 (默认: $BAUD)
  -f <hz>         控制频率 Hz (默认: $FREQ)
  -s <bytes>      包大小 (默认: $PKT_SIZE)
  -r <seconds>    实时统计打印与 CSV 采样间隔 (默认: $REPORT_INTERVAL)
  -t <us>         记录延时毛刺的阈值 us (默认: $SPIKE_US)
  --idle-us <us>  固件 RS-485 idle_timeout_us (默认: $IDLE_US)
  --turn-us <us>  固件 RS-485 turnaround_us (默认: $TURN_US)
  -o <dir>        结果输出根目录 (默认: $OUT_BASE)
  -h              显示帮助
EOF
}

while [[ $# -gt 0 ]]; do
    case "$1" in
        -i) IFACE="$2"; shift 2 ;;
        -m) MAC="$2"; shift 2 ;;
        -M) MODE="$2"; shift 2 ;;
        -d) DURATION="$2"; shift 2 ;;
        -b) BAUD="$2"; shift 2 ;;
        -f) FREQ="$2"; shift 2 ;;
        -s) PKT_SIZE="$2"; shift 2 ;;
        -r) REPORT_INTERVAL="$2"; shift 2 ;;
        -t) SPIKE_US="$2"; shift 2 ;;
        --idle-us) IDLE_US="$2"; shift 2 ;;
        --turn-us) TURN_US="$2"; shift 2 ;;
        -o) OUT_BASE="$2"; shift 2 ;;
        -h|--help) usage; exit 0 ;;
        *) echo "Unknown option: $1"; usage; exit 2 ;;
    esac
done

# 1. 自动编译压测程序
if [[ ! -x "$BIN" || "$SRC" -nt "$BIN" ]]; then
    echo "[*] Compiling rs485_soak..."
    gcc -O2 -Wall -Wextra -pthread -o "$BIN" "$SRC"
fi

# 2. 自动发现下位机 MAC
if [[ -z "$MAC" ]]; then
    echo "[*] Scanning node on $IFACE..."
    MAC="$(ebctl scan -timeout 1000 "$IFACE" | grep -oE '([0-9a-fA-F]{2}:){5}[0-9a-fA-F]{2}' | head -n 1 || true)"
    if [[ -z "$MAC" ]]; then
        echo "ERROR: No EthBridge node found on $IFACE" >&2
        exit 1
    fi
    echo "[*] Found node MAC: $MAC"
fi

# 3. 检查并挂载节点
ALREADY_ATTACHED=0
if ebctl ls 2>/dev/null | grep -qi "$MAC"; then
    ALREADY_ATTACHED=1
else
    echo "[*] Attaching $MAC on $IFACE..."
    ebctl attach "$IFACE" "$MAC"
    sleep 0.5
fi

# 解析两对 RS-485 的设备路径（优先使用 by-mac 固定软链）
BY_MAC="/dev/ethbridge/by-mac/${MAC,,}"
if [[ -e "$BY_MAC/uart5:rs485" && -e "$BY_MAC/uart4:rs485" && -e "$BY_MAC/usart6:rs485" && -e "$BY_MAC/usart1:rs485" ]]; then
    PAIR_A="$BY_MAC/uart5:rs485,$BY_MAC/uart4:rs485"
    PAIR_B="$BY_MAC/usart6:rs485,$BY_MAC/usart1:rs485"
else
    PAIR_A="/dev/ttyEB0,/dev/ttyEB1"
    PAIR_B="/dev/ttyEB2,/dev/ttyEB3"
fi

TS="$(date +%Y%m%d_%H%M%S)"
OUT_DIR="$OUT_BASE/soak_${TS}_${MODE}_${DURATION}s"
mkdir -p "$OUT_DIR"

cleanup() {
    echo ""
    echo "[*] Collecting post-test firmware stats into $OUT_DIR/hw_stats.txt ..."
    {
        echo "=== ebctl ls ==="
        ebctl ls || true
        echo "=== NODE_NET_STATS (0x0006) ==="
        ebctl xfer "$MAC" 255 0006 || true
        for ch in 2 3 4 5; do
            echo "=== ch $ch CH_STATS (0x0103) ==="
            ebctl xfer "$MAC" "$ch" 0103 || true
        done
    } > "$OUT_DIR/hw_stats.txt" 2>&1 || true

    echo "[*] Restoring RS-485 defaults (115200, idle=20000, turnaround=200, READY)..."
    for ch in 2 3 4 5; do
        ebctl xfer "$MAC" "$ch" 1201 '{"baud_rate":115200,"idle_timeout_us":20000,"turnaround_us":200}' >/dev/null 2>&1 || true
    done
    ebctl xfer "$MAC" 255 1004 01000000 >/dev/null 2>&1 || true

    if [[ "$ALREADY_ATTACHED" -eq 0 ]]; then
        ebctl detach "$MAC" >/dev/null 2>&1 || true
    fi
    echo "[*] Done. Results saved to: $OUT_DIR"
}
trap cleanup EXIT

# 4. 配置节点 RUN 态与 RS-485 低延时参数并清零统计
echo "[*] Configuring node RUN state & RS-485 params (baud=$BAUD, idle=${IDLE_US}us, turnaround=${TURN_US}us)..."
ebctl xfer "$MAC" 255 1004 02000000 >/dev/null
CFG_JSON="{\"baud_rate\":${BAUD},\"idle_timeout_us\":${IDLE_US},\"turnaround_us\":${TURN_US}}"
for ch in 2 3 4 5; do
    ebctl xfer "$MAC" "$ch" 1201 "$CFG_JSON" >/dev/null
    ebctl xfer "$MAC" "$ch" 1103 >/dev/null 2>&1 || true
done
ebctl xfer "$MAC" 255 1006 >/dev/null 2>&1 || true

{
    echo "timestamp=$TS"
    echo "kernel=$(uname -r)"
    echo "iface=$IFACE"
    echo "mac=$MAC"
    echo "mode=$MODE"
    echo "duration_s=$DURATION"
    echo "baud=$BAUD"
    echo "freq_hz=$FREQ"
    echo "pkt_size=$PKT_SIZE"
    echo "idle_us=$IDLE_US"
    echo "turn_us=$TURN_US"
    echo "pair_a=$PAIR_A"
    echo "pair_b=$PAIR_B"
    echo "--- ethtool -c $IFACE ---"
    ethtool -c "$IFACE" 2>&1 || true
} > "$OUT_DIR/env.txt"

echo "[*] Output directory: $OUT_DIR"
echo "[*] Starting soak test..."
"$BIN" \
    --mode "$MODE" \
    --duration "$DURATION" \
    --baud "$BAUD" \
    --freq "$FREQ" \
    --pkt-size "$PKT_SIZE" \
    --report-interval "$REPORT_INTERVAL" \
    --spike-us "$SPIKE_US" \
    --pair-a "$PAIR_A" \
    --pair-b "$PAIR_B" \
    --out-dir "$OUT_DIR"
