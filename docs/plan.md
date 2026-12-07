# EthBridge 上位机软件栈最终实施计划（MVP 精简版）

> 依据：`docs/protocol.md`（二层协议 `0x88B5 / 0x88B6 / 0x88B7`，版本 1.0）、`docs/ethbridge.json` 及当前 STM32H563 固件实现。
> **核心原则**：
> 1. **内核独占协议与链路**：`ethbridge.ko` 唯一负责网卡收发、心跳重连、事务重传以及标准数据面暴露。
> 2. **标准接口优先**：串口参数走 `termios`/`stty`，CAN 位速率/启停/改名走 `ip link`/SocketCAN，抓包走 `tcpdump`。
> 3. **极简 Netlink 控制端**：`ebctl` 为单二进制 Go 工具（仅依赖 `genetlink`），提供 6 个命令覆盖挂载、私有配置下发、OTA 与透传调试。
> 4. **实板驱动开发**：不写模拟器与黄金向量样板，直接对接 STM32H563 真机联调，配合 `virtme-ng`（KASAN/Lockdep）保证内核安全。
> 
> 

---

## 0. 总体架构与职责边界

```mermaid
flowchart LR
    subgraph Host["Linux 上位机"]
        APP1["串口生态 (stty / minicom / modbus)"] --> TTY["/dev/ttyEB*"]
        APP2["CAN 生态 (ip link / can-utils)"] --> CAN["ebcan* (SocketCAN)"]
        CLI["ebctl (Go 单二进制)"] -- "Generic Netlink (4 条命令)" --> KO["ethbridge.ko"]
        TTY --> KO
        CAN --> KO
        KO -- "dev_add_pack / dev_queue_xmit" --> NIC["物理网卡 ethX"]
    end
    NIC == "Ethernet II (0x88B5/B6/B7)" ==> GW["EthBridge 网关 (STM32H563)"]

```

| 能力域 | 归属接口 | 说明 |
| --- | --- | --- |
| RS-485 波特率/校验/收发 | `/dev/ttyEB*`（`termios` + `TIOCGRS485`） | 标准串口应用零改造接入，udev 规则提供固定软链 |
| CAN/FDCAN 位速率/启停/改名/收发 | `ebcan*`（SocketCAN + `ip link`） | 标准 CAN 应用零改造接入 |
| 节点挂载、私有参数、`safe_stop_seq`、看门狗、OTA | `ebctl` → Generic Netlink | 标准接口无法覆盖的网关私有能力 |
| 协议抓包与日志 | `tcpdump` + `dmesg` | 无需自建抓包工具与 sysfs |

---

## 1. 仓库与文件布局

```text
EthBridge/
├── Firmware/                  # 现有 STM32H563 Rust 固件
├── driver/                    # Linux 内核驱动 ethbridge.ko（6 个核心 C 文件）
│   ├── Kbuild / Makefile / 99-ethbridge.rules
│   ├── include/uapi/linux/ethbridge.h   # Generic Netlink 4 条命令定义
│   ├── ethbridge_proto.h                # 帧结构（__le16/__le32 + static_assert）
│   ├── eb_main.c              # 模块入口、rx/tx、节点生命周期、心跳与重连
│   ├── eb_xfer.c              # 统一 seq 分配、pending 表、超时重传
│   ├── eb_genl.c              # Generic Netlink 族 "ethbridge"
│   ├── eb_tty.c               # RS-485 → tty_driver / tty_port
│   ├── eb_can.c               # CAN/FDCAN → candev
│   └── eb_json.c              # 极简 snprintf JSON 生成器（只写不读）
└── host/                      # Go 单二进制 ebctl（4 个核心 Go 文件）
    ├── go.mod                 # 唯一外部依赖：github.com/mdlayher/genetlink
    ├── main.go                # stdlib flag + 6 个子命令入口
    ├── drv.go                 # Generic Netlink 封装
    ├── apply.go               # ethbridge.json 解析、attach + 批量 XFER 下发
    └── ota.go                 # MBIH 校验 + 擦除/写入/幂等重传/激活/回连确认

```

---

## 2. Linux 内核驱动 `ethbridge.ko`

### 2.1 Generic Netlink 接口（`include/uapi/linux/ethbridge.h`）

族名 `"ethbridge"`，版本 `1`，写操作需 `GENL_ADMIN_PERM`（`CAP_NET_ADMIN`）。

| 命令 | 输入属性 | 返回属性 | 说明 |
| --- | --- | --- | --- |
| `EB_CMD_ATTACH` | `IFINDEX`, `MAC`, `[HB_INTERVAL_MS]` | 节点摘要 | 执行 `NODE_INFO` + `NODE_DISCOVER`，创建 tty/candev 并启动心跳 |
| `EB_CMD_DETACH` | `MAC` | — | 停止心跳，注销所有通道设备并释放节点 |
| `EB_CMD_LIST` | 无（dump） | 节点列表（`MAC, IFINDEX, LINK, FW_VER, RTT_US` + 嵌套通道列表 `CH_ID, NAME, DEVNAME`） | 一次返回节点与全部通道映射 |
| `EB_CMD_XFER` | `MAC`, `CH_ID`, `CTRL`, `[BODY]`, `[TIMEOUT_MS]`, `[RETRIES]`, `[NO_ACK]` | `STATUS`, `RSP_BODY` | 控制面通用透传，供 `apply` / `ota` / `xfer` 复用 |

### 2.2 核心模块实现要点

* **收发与生命周期（`eb_main.c`）**：
* 注册 `0x88B5 / 0x88B6 / 0x88B7` 三个 `packet_type`；数据面仅收 `PACKET_HOST`，`0x88B7` 放行 `PACKET_HOST | PACKET_BROADCAST`；校验 `PayloadLen ≤ 1494` 并 `pskb_trim()` 去补零。
* 心跳每 `200ms` 发 `NODE_HEARTBEAT (0x1003)`，连续 `5` 次超时判 `OFFLINE`（candev `carrier_off`，tty 写返回 `-EIO`）；检测到 `node_uptime_us` 回退或网卡恢复时自动重连，**保留已有 tty/candev 设备节点不销毁**，重发已打开串口的 termios 与已 `up` 网卡的位速率配置。
* 状态变更直接 `dev_info()` 输出到 `dmesg`。


* **事务引擎（`eb_xfer.c`）**：
* 单调递增 `u32 seq`（跳过 `0`），每节点 `spinlock_irqsave` 保护 8 槽 pending 表；支持调用方自定义超时、重传与 `no_ack`。
* NACK 映射标准 errno，同时将原始 `status` 与 `rsp_body` 透传给 `EB_CMD_XFER`。


* **RS-485 → tty（`eb_tty.c`）**：
* 全局 `ttyEB` 驱动，创建时默认 `115200 8N1`；`set_termios` 通过 `eb_json.c` 生成增量 JSON 下发 `0x1201`。
* 写路径采用 4 KiB `kfifo` + `tx_work` 按 `1494B` 分片发送；实现 `chars_in_buffer()` 保证 `tcdrain()` 语义；`TIOCGRS485/TIOCSRS485` 固定上报 `SER_RS485_ENABLED`。


* **CAN/FDCAN → SocketCAN（`eb_can.c`）**：
* `bitrate_const` / `data_bitrate_const`，不设 `IFF_ECHO`（由 CAN 核心本地回环）。
* `ndo_open` 在 `rtnl_lock` 下调用 `eb_xfer` 使用短超时（`100ms × 1`）；支持 `CAN_MODE_START` 发送 `{"cmd":"bus_recover"}`。


* **并发锁规则**：
* 全局节点表：`mutex`（写）+ `RCU`（softirq 读）。
* 锁顺序严格单向：`rtnl_lock → node->cfg_lock`（禁止在持有 `cfg_lock` 时获取 `rtnl_lock`）。
* 卸载顺序：`dev_remove_pack` → `synchronize_net` → 取消 work → detach 全部节点 → 注销 tty / genl。



---

## 3. Go CLI `ebctl`

权限：`setcap cap_net_admin+ep ebctl`。静态编译：`CGO_ENABLED=0 go build -o ebctl .`。

### 3.1 全部 6 个命令

| 命令 | 说明 |
| --- | --- |
| `ebctl attach <ethX> <MAC>` | 挂载节点并创建 `/dev/ttyEB*` 与 `ebcan*` |
| `ebctl detach <MAC>` | 卸载节点及通道设备 |
| `ebctl ls` | 打印所有已挂载节点状态、固件版本、RTT 及通道设备名映射 |
| `ebctl apply <ethbridge.json>` | 解析配置 → 自动 `attach` → 按序 `XFER` 下发 `CFG_SETTING` / `CH_STATE` / `WATCHDOG` / `NODE_STATE=RUN` |
| `ebctl ota <MAC> <firmware.img>` | 执行完整 OTA 升级并等待重连确认 |
| `ebctl xfer <MAC> <ch> <ctrl_hex> [json|hex]` | 万能调试透传（覆盖 `reboot`、`estop`、`cfg get`、`bus_recover` 等所有原语） |

### 3.2 OTA 流程（`ota.go`）

1. **本地校验**：解析 `MBIH` 头（magic `0x4842494D`、`image_size % 16 == 0`、`≤ 487 KiB`、`image_crc32`、`hdr_crc32`）及向量表范围。
2. **分段擦除**：`XFER(CFG_BLOCK ERASE)` 按 `64 KiB` 分段擦除，`timeout_ms = 3000`。
3. **四字对齐写入**：`1472 B`（`92 × 16`）停等写入；遇超时或 `ERR_HW_IO` 时先对该片执行 `VERIFY GET` 比对本地 CRC，一致则视为成功继续（解决重复编程报错）。
4. **整包校验与激活**：`VERIFY GET [0, total)` 比对 CRC → `VERIFY SET` 触发 `stage_ota`。
5. **重启与转正确认**：发 `NODE_STATE SET 0xFF + "RST"`，轮询 `EB_CMD_LIST`（最长 30 s）等待驱动重连并确认新版本号。

---

## 4. 实施里程碑与验收（约 10–12 天）

| 里程碑 | 预计耗时 | 交付内容 | 真机验收标准 |
| --- | --- | --- | --- |
| **M1 驱动骨架 + `XFER**` | 3 天 | `ethbridge_proto.h`、`eb_main.c`、`eb_xfer.c`、`eb_genl.c` | `insmod` 后可挂载真机，心跳正常、拔插网线自动重连；`rmmod` 在 `virtme-ng`（KASAN/KMEMLEAK）下无泄漏 |
| **M2 `ebctl` 全功能** | 3 天 | `main.go`、`drv.go`、`apply.go`、`ota.go` | `ebctl attach / ls / xfer` 正常读写 `NODE_INFO` 与 `CFG_SETTING`；`apply` 下发 `ethbridge.json` 成功；真机 `ota` 升级并试运行转正 |
| **M3 RS-485 tty** | 2–3 天 | `eb_tty.c`、`eb_json.c`、`99-ethbridge.rules` | `stty -F /dev/ttyEB0 115200 parenb` 同步到固件；USB-RS485 对测收发与 `tcdrain` 正常 |
| **M4 SocketCAN** | 2–3 天 | `eb_can.c` | `ip link set ebcan0 type can bitrate 1000000 dbitrate 5000000 fd on && ip link set ebcan0 up`；两路 FDCAN 互连 `cangen`/`candump` 压测无丢帧 |