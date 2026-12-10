# RS-485 长程压力与链路延时测试工具

用于在真机物理回环下执行数十分钟（默认 30 分钟）的 8Mbps / 1kHz / 17B RS-485 稳定性与链路延时测试。

## 快速开始

```bash
cd /home/luo/Project/Horse/EthBridge/Driver/tools/rs485_soak

# 默认：双对并发 (2x1kHz = 2000 pkt/s)，8Mbps，17B，持续 30 分钟 (1800s)
./run_soak.sh

# 自定义 45 分钟 (2700s)
./run_soak.sh -d 2700

# 单对单向 30 分钟
./run_soak.sh -M single -d 1800

# 单对双向乒乓 RTT 30 分钟
./run_soak.sh -M pingpong -d 1800
```

随时按 `Ctrl+C` 可安全提前终止，并自动保存已收集的统计、固件计数与恢复默认串口配置。

## 输出文件说明

每次运行会在 `tools/rs485_soak/results/soak_<时间>_<模式>_<时长>s/` 生成：

- `summary.txt`：全局汇总（总发包数、丢包、CRC 错、乱序、错误率、min/avg/P50/P90/P95/P99/P99.9/P99.99/max 延时、>1ms/>2ms 计数）
- `timeseries.csv`：每 10 秒一行窗口统计，可直接画延时随时间漂移曲线
- `histogram_pair_*.csv`：1us 精度延时直方图分布
- `anomalies.csv`：每笔丢包、CRC 错误、乱序或超过阈值（默认 `>2000us`）毛刺的明细时间戳与序号
- `hw_stats.txt`：测试结束时的下位机 `NODE_NET_STATS`、`CH_STATS` 和 `ebctl ls` RTT
- `env.txt`：内核版本、网卡中断合并参数与测试配置快照
