# 二层以太网通信协议规范（`0x88B5 / 0x88B6 / 0x88B7`）

本文档定义网关固件（`src/net/`）与上位机之间基于原生 Ethernet II 的多平面数据透传与控制通信协议。

---

## 1. 链路层约定与平面划分

### 1.1 基本参数

| 参数 | 规范定义 |
| :--- | :--- |
| **物理封装** | 标准 Ethernet II 帧（无 VLAN 标签，无 IP/TCP/UDP 头） |
| **`EtherType` 划分** | • `0x88B5`（`HighPrio`）：高优先级实时数据面<br>• `0x88B6`（`Normal`）：普通外设数据面<br>• `0x88B7`（`Config`）：控制、配置与异步事件面 |
| **字节序** | • 偏移 `0..14` 中 `EtherType` 为**大端序（BE）**<br>• 偏移 `14` 起所有多字节整数统一为**小端序（LE）** |
| **节点本机 MAC** | `02:xx:xx:xx:xx:xx`（由芯片 96-bit UID 经 FNV-1a 生成的本地管理单播 MAC） |
| **目的 MAC 规则** | • `0x88B7` 应答帧 (`ACK/NACK`)：按对应请求帧的 `Src MAC` 单播原路返回<br>• `0x88B5 / 0x88B6` 上行数据帧及 `0x88B7` 异步事件帧 (`EVT`)：发往当前记录的对端单播 MAC `peer_mac`；`peer_mac` 仅由数据面帧（`0x88B5 / 0x88B6`）或控制面写请求（`Write = 1`）自动更新，只读查询（`Write = 0`）不改写 `peer_mac`，物理断链时清空 |
| **单帧最大载荷** | • 外层 `Payload`：`1494` 字节（`1514B` 扣除 `20B` 外层头）<br>• `0x88B7` 控制 `Body`：`1486` 字节（`1494B` 扣除 `8B` 控制子头） |
| **短帧补零剥离** | 不足 `60B`（不含 4B FCS）的帧由硬件补 `0x00`，接收端必须按帧头 `PayloadLen` 截取有效字节 |

### 1.2 三平面收发调度规则

| `EtherType` | 平面标识 | 节点发送行为（MCU -> Host） | 节点接收行为（Host -> MCU） |
| :---: | :--- | :--- | :--- |
| **`0x88B5`** | `HighPrio` | 入 `TX_HIGH` 队列，严格优先于 `TX_NORM` 抢占发送 | 按 `ChId` 投递；目标队列满时丢弃最旧帧、写入最新帧 |
| **`0x88B6`** | `Normal` | 入 `TX_NORM` 队列，按 FIFO 顺序发送 | 按 `ChId` 投递；目标队列满时丢弃新到帧 |
| **`0x88B7`** | `Config` | 入 `TX_NORM` 队列发送 | `NODE / CH` 域由核心层处理，`CFG` 域按 `ChId` 投递至外设配置队列 |

---

## 2. 外层统一帧头（固定 20 字节）

三类 `EtherType` 共用固定 **20 字节**外层头，`Payload` 起始于偏移 `20`（4 字节对齐）：

```text
 0                   1                   2                   3
 0 1 2 3 4 5 6 7 8 9 0 1 2 3 4 5 6 7 8 9 0 1 2 3 4 5 6 7 8 9 0 1
+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+
|                      Dst MAC (Bytes 0..3)                     |
+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+
|      Dst MAC (Bytes 4..5)     |      Src MAC (Bytes 0..1)     |
+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+
|                      Src MAC (Bytes 2..5)                     |
+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+
|    EtherType (0x88B5..B7)     |     ChId      | Reserved0 (0) |
+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+
|       PayloadLen (LE)         |       Reserved1 (0x0000)      |
+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+
|                     Payload (0 ..= 1494B) ...                 |
+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+
```

| 整帧偏移 | 长度 | 字段名 | 定义 |
| :---: | :---: | :--- | :--- |
| `0..6` | 6B | `Dst MAC` | 目的 MAC（单播地址或广播 `FF:FF:FF:FF:FF:FF`） |
| `6..12` | 6B | `Src MAC` | 源 MAC |
| `12..14` | 2B | `EtherType` | 大端 `u16`：`0x88B5` / `0x88B6` / `0x88B7` |
| `14` | 1B | `ChId` | • `0x00 .. N-1`：已注册外设通道号<br>• `0xFF`（`CH_SYSTEM`）：系统全局通道 |
| `15` | 1B | `Reserved0` | 保留，发送置 `0x00`，接收忽略 |
| `16..18` | 2B | `PayloadLen` | 小端 `u16`（`0 ..= 1494`），外层 `Payload` 有效字节数 |
| `18..20` | 2B | `Reserved1` | 保留，发送置 `0x0000`，接收忽略 |
| `20..` | `PayloadLen` | `Payload` | 数据面承载透传数据；控制面承载 `8B` 控制子头 + `Body` |

---

## 3. 数据面封装规范（`0x88B5` & `0x88B6`）

* 各外设在节点启动时以 `"<实例名>:<类型>"` 格式（如 `"usart1:rs485"`、`"fdcan1:can"`、`"lan9252:ecat"`、`"i2s2:audio"`）动态注册并分配递增 `ChId`（`0 .. N-1`）。
* 数据面帧在 `20B` 外层头之后无额外通用子头，`Payload[0..PayloadLen]` 即为目标通道的业务载荷。

### 3.1 板载外设通道与实现状态

| 通道名 | 平面 (`EtherType`) | 数据面 `Payload` 格式 | 当前状态 |
| :--- | :---: | :--- | :---: |
| `usart1:rs485` / `usart6:rs485`<br>`uart4:rs485` / `uart5:rs485` | `0x88B6` (`Normal`) | 串口原始字节流（无额外子头，`1 ..= 1494B`） | **已实现** |
| `fdcan1:can` / `fdcan2:can` | `0x88B6` (`Normal`) | `8B` 定长 CAN 帧头 + 原始数据字节（见 3.2 节） | **已实现** |
| `lan9252:ecat` | `0x88B5` (`HighPrio`) | EtherCAT 过程数据（PDO） | **未实现** |
| `i2s2:audio` | `0x88B6` (`Normal`) | PCM 音频流 | **未实现** |

### 3.2 CAN / FDCAN 数据面载荷格式（`0x88B6`）

单个 CAN / FDCAN 帧在 `Payload` 中采用 **8 字节固定头（小端序，4 字节对齐）+ 原始数据字节** 封装，同时兼容经典 CAN 2.0A/2.0B（含 29-bit 扩展帧、RTR 远程帧）与 CAN FD（含 BRS）：

| `Payload` 偏移 | 长度 | 字段名 | 定义 |
| :---: | :---: | :--- | :--- |
| `+0..+4` | 4B | `id` | 小端 `u32`：11-bit 标准 ID（`0..=0x7FF`）或 29-bit 扩展 ID（`0..=0x1FFF_FFFF`） |
| `+4` | 1B | `flags` | 位掩码：`Bit0 = EXT`（扩展帧）、`Bit1 = RTR`（远程帧，仅经典 CAN）、`Bit2 = FD`（CAN FD）、`Bit3 = BRS`（数据段加速） |
| `+5` | 1B | `len` | 有效数据字节数（经典 CAN `0..=8`，CAN FD `0..=64`） |
| `+6..+8` | 2B | `reserved` | 保留，发送置 `0x0000`，接收忽略 |
| `+8..+8+len` | `len` B | `data` | 原始 CAN 数据字节（RTR 帧下行可省略数据段） |

---

## 4. 控制面协议规范（`0x88B7`）

### 4.1 控制帧公共子头（固定 8 字节）

`0x88B7` 帧在 `Payload[0..8]`（整帧偏移 `20..28`）固定放置 **8 字节控制子头**，`Body` 起始于 `Payload[8..]`（整帧偏移 `28`，4 字节对齐）：

```text
 0                   1                   2                   3
 0 1 2 3 4 5 6 7 8 9 0 1 2 3 4 5 6 7 8 9 0 1 2 3 4 5 6 7 8 9 0 1
+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+
|         CtrlWord (LE)         |    Status     |     Flags     |
+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+
|                           Seq (LE)                            |
+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+
|                      Body (0 ..= 1486B) ...                   |
+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+
```

| `Payload` 偏移 | 整帧偏移 | 长度 | 字段名 | 定义 |
| :---: | :---: | :---: | :--- | :--- |
| `+0..+2` | `20..22` | 2B | `CtrlWord` | 小端 `u16` 控制字 |
| `+2` | `22` | 1B | `Status` | • `REQ`：置 `0x00`<br>• `ACK/NACK`：填状态码 `StatusCode`<br>• `EVT`：填事件等级 `Severity` |
| `+3` | `23` | 1B | `Flags` | 扩展标志位，当前固定置 `0x00` |
| `+4..+8` | `24..28` | 4B | `Seq` | 小端 `u32` 模回绕序列号：<br>• `REQ/ACK/NACK`：上位机递增发送，节点在应答中原样回填<br>• `EVT`：节点独立维护 `evt_seq` 自增发送 |
| `+8..` | `28..` | `0..=1486B` | `Body` | 原语载荷（小端二进制结构体或无 `\0` 结尾的 UTF-8 JSON 文本，长度 = `PayloadLen - 8`） |

### 4.2 状态码与事件等级

#### 应答状态码（`ACK/NACK` 的 `Status` 字段）

返回 `NACK` 时，`Status` 为非零错误码，`Body` 可附带 UTF-8 错误描述文本：

| 值 | 名称 | 含义 |
| :---: | :--- | :--- |
| `0x00` | `STATUS_OK` | 执行成功 |
| `0x01` | `ERR_BAD_FRAME` | 帧长度不足（`PayloadLen < 8` 或小于原语结构体长度）或头字段非法 |
| `0x02` | `ERR_UNKNOWN_CH` | `ChId` 未注册或越界 |
| `0x03` | `ERR_UNSUPPORTED` | 目标通道或节点不支持该 `CtrlWord` |
| `0x04` | `ERR_INVALID_ARG` | 参数越界、魔数错误、格式非法或 JSON 解析失败 |
| `0x05` | `ERR_BUSY_STATE` | 当前运行状态禁止该操作 |
| `0x06` | `ERR_HW_IO` | 底层外设总线或 Flash 读写失败 |
| `0x07` | `ERR_TIMEOUT` | 底层外设响应超时 |
| `0x08` | `ERR_VERIFY_FAIL` | `CFG_BLOCK` 数据 CRC32 校验失败 |

#### 异步事件等级（`EVT` 的 `Status` 字段）

| 值 | 名称 | 含义 |
| :---: | :--- | :--- |
| `0x00` | `SEV_INFO` | 常规状态通知 |
| `0x01` | `SEV_WARN` | 轻度异常或水位告警 |
| `0x02` | `SEV_ERROR` | 通道或外设功能故障 |
| `0x03` | `SEV_FATAL` | 触发全局安全停机保护 |

### 4.3 `CtrlWord`（`u16`）位域编码

```text
  Bit 15..14 |  Bit 13  |  Bit 12  |  Bit 11..8   |    Bit 7..0
+------------+----------+----------+--------------+----------------+
|  Role (2b) | NoAck(1b)| Write(1b)|  Group (4b)  |    Op (8b)     |
+------------+----------+----------+--------------+----------------+
```

| 位域 | 取值定义 |
| :--- | :--- |
| `Role (15..14)` | `00` = 请求 (`REQ`)；`01` = 异步事件 (`EVT`)；`10` = 成功应答 (`ACK = REQ \| 0x8000`)；`11` = 失败应答 (`NACK = REQ \| 0xC000`) |
| `NoAck (13)` | `0` = 需应答；`1` = 免应答（无论成功或失败均不回包，用于广播同步/急停） |
| `Write (12)` | `0` = 读查询 (`GET`)；`1` = 写配置/执行 (`SET/DO`)。同一资源的 `GET/SET` 共享低 12 位 |
| `Group (11..8)` | • `0x0` = `NODE`：节点全局域（要求 `ChId = 0xFF`，否则回 `ERR_INVALID_ARG`）<br>• `0x1` = `CH`：单通道控制域（要求 `ChId = 0 .. N-1`，否则回 `ERR_UNKNOWN_CH`）<br>• `0x2` = `CFG`：外设/板级业务域（允许 `ChId = 0 .. N-1` 或 `0xFF`，越界回 `ERR_UNKNOWN_CH`） |
| `Op (7..0)` | 域内操作码 `0x01..0xFF`（`0x00` 保留） |

**高 4 位前缀对照**：
* `0x0___`：读请求 (`GET`) ➔ `ACK = 0x8___` / `NACK = 0xC___`
* `0x1___`：写请求 (`SET`) ➔ `ACK = 0x9___` / `NACK = 0xD___`
* `0x3___`：免应答写请求 (`SET + NoAck`)
* `0x4___`：节点异步事件 (`EVT`)

### 4.4 控制字索引总表

#### (1) `Group 0x0`：`NODE` 节点管理域（`ChId = 0xFF`，二进制 `Body`）

| `GET` | `SET/DO` | 名称 | 定义 |
| :---: | :---: | :--- | :--- |
| `0x0001` | — | `NODE_DISCOVER` | 读取已注册通道映射表与节点当前状态 |
| `0x0002` | — | `NODE_INFO` | 读取协议版本、固件版本、96-bit UID、Commit Hash 与板卡标识 |
| — | `0x1003` | `NODE_HEARTBEAT` | 喂连接看门狗、测量 RTT 并同步主从单调微秒时钟 |
| `0x0004` | `0x1004` | `NODE_STATE` | 查询 / 切换节点运行态：`INIT / READY / RUN / SAFE_STOP / REBOOT`（支持 `0x3004` 广播急停） |
| `0x0005` | `0x1005` | `NODE_WATCHDOG` | 查询 / 配置宿主心跳超时阈值（ms）及超时保护动作 |
| `0x0006` | `0x1006` | `NODE_NET_STATS` | 读取 / 清零 `0x88B5 / 0x88B6 / 0x88B7` 三平面全局收发、覆写与丢包计数 |
| — | `0x1007` | `NODE_SYNC_TRIG` | 全局同步触发脉冲（支持 `0x3007` 二层广播同步锁存/输出） |

#### (2) `Group 0x1`：`CH` 通道控制域（`ChId = 0 .. N-1`，二进制 `Body`）

| `GET` | `SET/DO` | 名称 | 定义 |
| :---: | :---: | :--- | :--- |
| `0x0101` | `0x1101` | `CH_STATE` | 查询 / 切换通道转发状态：`DISABLED`（挂起）/ `ENABLED`（激活）/ `LOOPBACK`（通道回环） |
| — | `0x1102` | `CH_FLUSH` | 清空通道在节点侧积压的软件收发队列（RX / TX / 双向） |
| `0x0103` | `0x1103` | `CH_STATS` | 读取 / 清零单通道传输层收发字节、帧数与丢包计数 |

#### (3) `Group 0x2`：`CFG` 外设业务域（`ChId = 0 .. N-1` 或 `0xFF`）

| `GET` | `SET/DO` | 名称 | `Body` 编码 | 定义 |
| :---: | :---: | :--- | :---: | :--- |
| `0x0201` | `0x1201` | `CFG_SETTING` | UTF-8 JSON | 读取通道完整配置与扩展状态字典 / 下发静态配置参数（含周期、水位阈值、总线参数等） |
| — | `0x1202` | `CFG_ACTION` | UTF-8 JSON | 执行单次瞬态动作（如 `{"cmd":"bus_recover"}`），`0x9202` 返回结果 JSON |
| `0x0203` | `0x1203` | `CFG_BLOCK` | 小端二进制 | 地址空间连续字节读写、区间擦除、CRC32 校验（覆盖从片寄存器/PRAM、EEPROM 与固件 OTA） |

#### (4) `EVT` 异步事件（`Role = 01`）

| 控制字 | 名称 | `ChId` | 触发条件 |
| :---: | :--- | :---: | :--- |
| `0x4001` | `EVT_NODE_BOOT` | `0xFF` | 节点上电或复位就绪 |
| `0x4004` | `EVT_NODE_STATE` | `0xFF` | 节点全局运行状态跃迁（如看门狗超时进入 `SAFE_STOP`） |
| `0x4101` | `EVT_CH_STATE` | `0 .. N-1` | 通道转发状态变化 |
| `0x4201` | `EVT_CH_ALERT` | `0 .. N-1` | 外设硬件故障或外部中断事件（如 Bus-Off、帧校验错、从片链路变化、`IRQ` 触发） |
| `0x4202` | `EVT_CH_WATERMARK` | `0 .. N-1` | 外设流缓冲区到达 TX 低水位（请求喂流）或 RX 高水位（拥塞告警） |

---

### 4.5 `NODE_*` 载荷格式

#### `0x0001` `NODE_DISCOVER`
* `GET (0x0001)` 请求 `Body`：空（`0B`）
* `ACK (0x8001)` 应答 `Body`：`4B` 头部 + `ch_count` 条紧凑变长记录
  * 头部（`4B`）：`+0: ch_count (u8)`，`+1: node_state (u8)`，`+2..+4: reserved (u16=0)`
  * 单条记录（`7 + L` 字节）：

| 记录内偏移 | 长度 | 字段名 | 定义 |
| :---: | :---: | :--- | :--- |
| `+0` | 1B | `ch_id` | 通道号 `0 .. N-1` |
| `+1` | 1B | `ch_state` | 当前通道状态：`0=DISABLED`，`1=ENABLED`，`2=LOOPBACK` |
| `+2..+4` | 2B | `default_ethertype` | 小端 `u16`：`0x88B5` 或 `0x88B6` |
| `+4..+6` | 2B | `cap_flags` | 小端 `u16` 能力掩码：`Bit0=CFG_SETTING`，`Bit1=CFG_ACTION`，`Bit2=CFG_BLOCK` |
| `+6` | 1B | `name_len` | 名称长度 `L` |
| `+7..+7+L` | `L` B | `name` | UTF-8 `"<实例名>:<类型>"`（无 `\0`） |

#### `0x0002` `NODE_INFO`
* `GET (0x0002)` 请求 `Body`：空（`0B`）
* `ACK (0x8002)` 应答 `Body`（`24 + L` 字节）：

| `Body` 偏移 | 长度 | 字段名 | 定义 |
| :---: | :---: | :--- | :--- |
| `+0` | 1B | `proto_major` | 协议主版本号（当前 `1`） |
| `+1` | 1B | `proto_minor` | 协议次版本号（当前 `0`） |
| `+2` | 1B | `fw_major` | 固件主版本号 |
| `+3` | 1B | `fw_minor` | 固件次版本号 |
| `+4..+6` | 2B | `fw_patch` | 小端 `u16`，固件修订号 |
| `+6` | 1B | `max_channels` | 固件最大支持通道数 |
| `+7` | 1B | `board_name_len` | 板卡型号字符串长度 `L` |
| `+8..+20` | 12B | `uid` | 芯片 96-bit 硬件唯一 UID（不足 12B 高字节补 `0`） |
| `+20..+24` | 4B | `git_hash` | 小端 `u32`，短 Commit Hash（未知置 `0`） |
| `+24..+24+L` | `L` B | `board_name` | UTF-8 板卡标识字符串（无 `\0`） |

#### `0x1003` `NODE_HEARTBEAT`
* `SET (0x1003)` 请求 `Body`（`8B`）：`+0..+8: host_time_us (u64 LE)`（上位机单调微秒时间戳，不需要对时填 `0`）
* `ACK (0x9003)` 应答 `Body`（`16B`）：

| `Body` 偏移 | 长度 | 字段名 | 定义 |
| :---: | :---: | :--- | :--- |
| `+0..+8` | 8B | `node_uptime_us` | 小端 `u64`，节点启动以来的单调微秒时钟 |
| `+8..+16` | 8B | `host_time_echo_us` | 小端 `u64`，原样回显请求中的 `host_time_us` |

#### `0x0004 / 0x1004`（及 `0x3004`）`NODE_STATE`
* `GET (0x0004)` 请求 `Body`：空（`0B`）
* `SET (0x1004 / 0x3004)` 请求 `Body`（`4B`）：
  * `+0`: `target_state (u8)` — `0=INIT`，`1=READY`，`2=RUN`，`3=SAFE_STOP`，`0xFF=REBOOT`
  * `+1..+4`: `magic ([u8; 3])` — `target_state == 0xFF` 时须填 `[0x52, 0x53, 0x54]`（`"RST"`，错误回 `ERR_INVALID_ARG`），其余置 `0`
* `ACK (0x8004 / 0x9004)` 应答 `Body`（`4B`）：
  * `+0: curr_state (u8)`，`+1: prev_state (u8)`，`+2: reason (u8)`（`0=Boot, 1=HostCmd, 2=Watchdog, 3=LinkDown, 4=HwFault`），`+3: reserved (u8=0)`

#### `0x0005 / 0x1005` `NODE_WATCHDOG`
* `GET (0x0005)` 请求 `Body`：空（`0B`）
* `SET (0x1005)` 请求与 `ACK (0x8005 / 0x9005)` 应答共用 `Body`（`8B`）：

| `Body` 偏移 | 长度 | 字段名 | 定义 |
| :---: | :---: | :--- | :--- |
| `+0..+4` | 4B | `timeout_ms` | 小端 `u32`，宿主心跳超时毫秒数（`0` = 禁用看门狗） |
| `+4` | 1B | `on_timeout` | 超时动作：`0=切入 SAFE_STOP`，`1=整板 REBOOT` |
| `+5` | 1B | `on_link_down` | 物理断链动作：`0=仅等超时`，`1=立即触发保护` |
| `+6..+8` | 2B | `reserved` | 置 `0x0000` |

* **喂狗与触发语义**：
  * 收到 `NODE_HEARTBEAT (0x1003)`、通过 `0x1005` 启用看门狗（`timeout_ms > 0`）、或通过 `NODE_STATE (0x1004)` 切入 `READY / RUN` 时刷新看门狗计时器。
  * 当 `timeout_ms > 0` 且节点未处于 `SAFE_STOP` 时：
    * 超过 `timeout_ms` 未收到心跳 → 触发保护（`reason = 2 (Watchdog)`）。
    * 若 `on_link_down = 1` 且物理链路从 Up 变为 Down → 立即触发保护（`reason = 3 (LinkDown)`）。
  * 保护动作：`on_timeout = 0` 时节点切入 `SAFE_STOP`（各非 `DISABLED` 通道先按序发送各自的 `safe_stop_seq`，随后关闭下行 `0x88B6` 发送；上行接收仍保留）；`on_timeout = 1` 时整板复位。
  * 退出 `SAFE_STOP`：上位机恢复通信后发送 `NODE_STATE (0x1004)` 切入 `RUN`（或 `READY`），节点自动恢复下行发送并重置看门狗计时。

#### `0x0006 / 0x1006` `NODE_NET_STATS`
* `GET (0x0006)` 请求、`SET (0x1006)` 清零请求及 `ACK (0x9006)` 应答 `Body`：均为空（`0B`）
* `GET ACK (0x8006)` 应答 `Body`（`40B`，全为小端 `u32`）：

| `Body` 偏移 | 字段名 | 定义 |
| :---: | :--- | :--- |
| `+0..+8` | `high_rx_frames`, `high_tx_frames` | `0x88B5` 平面收/发帧数 |
| `+8..+16` | `norm_rx_frames`, `norm_tx_frames` | `0x88B6` 平面收/发帧数 |
| `+16..+24` | `cfg_rx_frames`, `cfg_tx_frames` | `0x88B7` 平面收/发帧数 |
| `+24..+28` | `high_overwrite_cnt` | `0x88B5` 满队列覆写旧帧次数 |
| `+28..+32` | `rx_drop_cnt` | `0x88B6 / 0x88B7` 满队列或未知通道丢帧数 |
| `+32..+36` | `tx_drop_cnt` | 发送队列满丢帧数 |
| `+36..+40` | `bad_frame_cnt` | 帧头或长度非法被丢弃的帧数 |

#### `0x1007`（及 `0x3007`）`NODE_SYNC_TRIG`
* `SET (0x1007 / 0x3007)` 请求 `Body`（`8B`）：`+0..+4: ch_mask (u32 LE)`（`Bit i` 对应 `ChId = i`，`0xFFFF_FFFF` 表示全通道），`+4..+8: sync_id (u32 LE)`（同步批次号）
* `ACK (0x9007)` 应答 `Body`：空（`0B`）

---

### 4.6 `CH_*` 载荷格式

#### `0x0101 / 0x1101` `CH_STATE`
* `GET (0x0101)` 请求 `Body`：空（`0B`）
* `SET (0x1101)` 请求 `Body`（`4B`）：`+0: target_state (u8)`（`0=DISABLED`，`1=ENABLED`，`2=LOOPBACK`），`+1..+4: reserved ([u8; 3] = 0)`
* `ACK (0x8101 / 0x9101)` 应答 `Body`（`4B`）：`+0: curr_state (u8)`，`+1: prev_state (u8)`，`+2..+4: reserved (u16=0)`

#### `0x1102` `CH_FLUSH`
* `SET (0x1102)` 请求 `Body`（`4B`）：`+0: dir (u8)`（`0x01=RX`，`0x02=TX`，`0x03=BOTH`），`+1..+4: reserved ([u8; 3] = 0)`
* `ACK (0x9102)` 应答 `Body`（`4B`）：`+0..+4: purged_frames (u32 LE)`（实际清除的积压帧数）

#### `0x0103 / 0x1103` `CH_STATS`
* `GET (0x0103)` 请求、`SET (0x1103)` 清零请求及 `ACK (0x9103)` 应答 `Body`：均为空（`0B`）
* `GET ACK (0x8103)` 应答 `Body`（`32B`）：

| `Body` 偏移 | 长度 | 字段名 | 定义 |
| :---: | :---: | :--- | :--- |
| `+0..+8` | 8B | `rx_bytes` | 小端 `u64`，下行累计有效载荷字节数 |
| `+8..+16` | 8B | `tx_bytes` | 小端 `u64`，上行累计有效载荷字节数 |
| `+16..+20` | 4B | `rx_frames` | 小端 `u32`，下行累计接收帧数 |
| `+20..+24` | 4B | `tx_frames` | 小端 `u32`，上行累计发送帧数 |
| `+24..+28` | 4B | `rx_drop_cnt` | 小端 `u32`，下行满队列丢弃或覆写帧数 |
| `+28..+32` | 4B | `tx_drop_cnt` | 小端 `u32`，上行满队列丢帧数 |

---

### 4.7 `CFG_BLOCK`（`0x0203 / 0x1203`）载荷格式

`CFG_BLOCK` 通过 **外层 `ChId`（目标外设或 `0xFF` 系统存储） + `Space`（设备内子地址空间） + `Addr`（字节偏移）** 定位目标区间。`Body[0..12]`（整帧偏移 `28..40`）为固定 **12 字节块头**，`Data` 起始于 `Body[12..]`（整帧偏移 `40`，4 字节对齐）：

```text
 0                   1                   2                   3
 0 1 2 3 4 5 6 7 8 9 0 1 2 3 4 5 6 7 8 9 0 1 2 3 4 5 6 7 8 9 0 1
+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+
|     Space     |     Mode      |        Reserved (0x0000)      |
+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+
|                           Addr (LE)                           |
+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+
|                           Len  (LE)                           |
+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+
|                      Data (0 ..= 1474B) ...                   |
+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+
```

| `Body` 偏移 | 整帧偏移 | 长度 | 字段名 | 定义 |
| :---: | :---: | :---: | :--- | :--- |
| `+0` | `28` | 1B | `Space` | 设备内子地址空间编号（单空间默认 `0`；OTA 分区采用分区内相对偏移 `0..size`） |
| `+1` | `29` | 1B | `Mode` | `0x00 = RAW`；`0x01 = ERASE`；`0x02 = VERIFY` |
| `+2..+4` | `30..32` | 2B | `Reserved` | 保留，发送置 `0x0000`，接收忽略 |
| `+4..+8` | `32..36` | 4B | `Addr` | 小端 `u32` 起始字节偏移地址（不要求整数地址对齐，底层对齐访问由节点驱动拼装） |
| `+8..+12` | `36..40` | 4B | `Len` | 小端 `u32` 作用字节长度 |
| `+12..` | `40..` | `0..=1474B` | `Data` | 模式附加数据（长度 = `PayloadLen - 20`） |

#### `Mode` 行为规范

| `Mode` | 名称 | `0x0203 (GET)` 请求与 `0x8203` 应答 | `0x1203 (SET)` 请求与 `0x9203` 应答 |
| :---: | :--- | :--- | :--- |
| `0x00` | `RAW` | 请求 `Data` 为空（`1 <= Len <= 1474`）；`ACK` 回填 `12B` 块头并在 `Data` 返回读取到的 `Len` 字节 | 请求 `Data` 长度须等于 `Len`（`1 <= Len <= 1474`），写入 `[Addr .. Addr+Len)`；`ACK` 仅回填 `12B` 块头 |
| `0x01` | `ERASE` | 不支持，回 `NACK (ERR_UNSUPPORTED)` | 擦除 `[Addr .. Addr+Len)`；请求 `Data` 固定 `4B` 填小端解锁魔数 `0x45524153`（`"ERAS"`，错误回 `ERR_INVALID_ARG`）；`ACK` 回填 `12B` 块头 |
| `0x02` | `VERIFY` | 请求 `Data` 为空；`ACK` 回填 `12B` 块头并在 `Data`（`4B`）返回 `[Addr .. Addr+Len)` 的小端 IEEE `CRC32` | 请求 `Data`（`4B`）填期望小端 `CRC32`，校验 `[Addr .. Addr+Len)`（OTA 分区通过即置位待激活标志，不一致回 `ERR_VERIFY_FAIL`）；`ACK` 回填 `12B` 块头 |

---

### 4.8 `EVT_*` 载荷格式

| 控制字 | 名称 | `Body` 布局（小端序） |
| :---: | :--- | :--- |
| `0x4001` | `EVT_NODE_BOOT` | `8B`：`+0: reset_reason (u8)`（`0=POR, 1=Pin, 2=Soft, 3=Wdg, 4=BOR, 0xFF=Other`），`+1: node_state (u8)`，`+2..+4: reserved (u16=0)`，`+4..+8: boot_count (u32 LE)` |
| `0x4004` | `EVT_NODE_STATE` | `4B`（同 `NODE_STATE` 应答）：`+0: curr_state (u8)`，`+1: prev_state (u8)`，`+2: reason (u8)`，`+3: reserved (u8=0)` |
| `0x4101` | `EVT_CH_STATE` | `4B`（同 `CH_STATE` 应答）：`+0: curr_state (u8)`，`+1: prev_state (u8)`，`+2..+4: reserved (u16=0)` |
| `0x4201` | `EVT_CH_ALERT` | `8 + L` 字节：`+0..+2: alert_code (u16 LE)`，`+2..+4: detail_len (u16 LE)`，`+4..+8: raw_status (u32 LE)`，`+8..+8+L: detail (UTF-8, 可选)` |
| `0x4202` | `EVT_CH_WATERMARK` | `12B`：`+0: dir (u8)`（`0x01=RX 高水位`，`0x02=TX 低水位`），`+1..+4: reserved ([u8; 3]=0)`，`+4..+8: used_bytes (u32 LE)`，`+8..+12: capacity_bytes (u32 LE)` |

---

### 4.9 外设能力映射规范

| 外设类别 | 通道名 | 当前状态 | `CFG_SETTING` (JSON) | `CFG_ACTION` (JSON) | `CFG_BLOCK` (Binary) | `EVT_*` |
| :--- | :--- | :---: | :--- | :--- | :--- | :--- |
| **RS-485 串口** | `usart1:rs485` / `usart6:rs485`<br>`uart4:rs485` / `uart5:rs485` | **已实现** | 波特率、帧格式、断帧超时、`turnaround_us`、`max_frame_len` | — | — | `EVT_CH_ALERT`（未实现） |
| **CAN / FDCAN** | `fdcan1:can` / `fdcan2:can` | **已实现** | 仲裁/数据波特率、FD/BRS/TDC、只听/重传、滤波表 | `bus_recover` | — | `EVT_CH_ALERT`（未实现） |
| **EtherCAT 从片** | `lan9252:ecat` | **未实现** | PDO 映射、同步模式、中断掩码、目标状态 | 硬复位、EEPROM 重载 | 寄存器/PRAM 读写、EEPROM 烧录 | `EVT_CH_ALERT` |
| **I2S 音频流** | `i2s2:audio` | **未实现** | 采样率、位宽、增益/音量、功放使能策略 | 静音打断、零偏校准 | — | `EVT_CH_WATERMARK` |
| **板级全局控制** | `ChId = 0xFF` | **部分实现** | `WS2812` 灯效、`EN_PC` 电源策略（未实现） | 电源复位、交换机复位（未实现） | MCU Flash OTA 分片读写（**已实现**） | `EVT_NODE_BOOT`<br>`EVT_NODE_STATE`（未实现） |

> **JSON 配置修改约定**：`CFG_SETTING` 文本不带末尾 `\0`；上位机修改参数时，先通过 `0x0201` 读取当前 JSON，修改对应键值后通过 `0x1201` 写回（或按外设定义仅下发增量键值）。

#### RS-485 通道 `CFG_SETTING`（`*:rs485`）字典规范

单个 RS-485 通道（如 `usart1:rs485`、`usart6:rs485`、`uart4:rs485`、`uart5:rs485`）在 `0x0201 / 0x1201` 中使用**扁平 UTF-8 JSON 对象**，所有枚举值采用小写 `snake_case`：

| 字段名 | 类型 | 取值范围 / 枚举 | 默认值 | 说明 |
| :--- | :---: | :--- | :---: | :--- |
| `baud_rate` | `u32` | 硬件支持波特率（如 `1200 ..= 20000000`） | `115200` | 串口波特率（bps） |
| `data_bits` | `u8` | `7` / `8` | `8` | 数据位宽 |
| `parity` | `string` | `"none"` / `"even"` / `"odd"` | `"none"` | 校验位（全小写） |
| `stop_bits` | `u8` | `1` / `2` | `1` | 停止位数 |
| `idle_timeout_us` | `u32` | `0 ..= 1000000`（`0` = 仅按硬件 IDLE 断帧） | `20000` | 接收断帧空闲超时（μs） |
| `turnaround_us` | `u32` | `0 ..= 100000` | `200` | 半双工收发切换保护间隔（μs） |
| `max_frame_len` | `u16` | `1 ..= 1494` | `1024` | 单次透传分帧上限字节数（受外层 `Payload` `1494B` 限制） |
| `safe_stop_seq` | `array` | `["hex...", ...]`（最多 4 帧，每帧 1..=32 字节） | `[]` | 节点进入 `SAFE_STOP` 时按顺序发送的安全停止十六进制字节帧序列（空数组表示不发送），发完后关闭通道下行发送 |

* **`safe_stop_seq` 约束与行为**：
  * 数组最多 `4` 帧，每帧为非空偶数长度十六进制字符串（`1 ..= 32` 字节，大小写均可，固件 `0x0201 / 0x9201` 回显小写）。
  * 节点进入 `SAFE_STOP` 时，若该通道未处于 `DISABLED`，按数组顺序将每帧原始字节写入 UART（每帧发完后若 `turnaround_us > 0` 则等待 `turnaround_us`），随后关闭下行 `0x88B6` 发送。
* `0x1201` 完整下发示例（无末尾 `\0`，亦支持仅下发需修改的增量键）：
  ```json
  {
    "baud_rate": 9600,
    "data_bits": 8,
    "parity": "even",
    "stop_bits": 1,
    "idle_timeout_us": 20000,
    "turnaround_us": 200,
    "max_frame_len": 1024,
    "safe_stop_seq": ["01060000000089ca", "02060000000089f9"]
  }
  ```

#### CAN / FDCAN 通道 `CFG_SETTING`（`*:can`）字典规范

单个 CAN 通道（如 `fdcan1:can`、`fdcan2:can`）在 `0x0201 / 0x1201` 中使用扁平 UTF-8 JSON 对象（`filters` 为滤波规则数组）：

| 字段名 | 类型 | 取值范围 / 枚举 | 默认值 | 说明 |
| :--- | :---: | :--- | :---: | :--- |
| `bitrate` | `u32` | `10000 ..= 1000000` | `1000000` | 仲裁段波特率（bps） |
| `fd` | `bool` | `true` / `false` | `false` | 是否启用 CAN FD 模式 |
| `brs` | `bool` | `true` / `false` | `false` | 是否启用数据段速率切换（仅 `fd=true` 生效） |
| `data_bitrate` | `u32` | `500000 ..= 8000000` | `5000000` | CAN FD 数据段波特率（bps，仅 `fd=true && brs=true` 生效） |
| `tdc` | `bool` | `true` / `false` | `true` | 是否启用发送延迟补偿（TDC，高速 FD 数据段建议开启） |
| `listen_only` | `bool` | `true` / `false` | `false` | 只听模式（仅监听总线，不发送 ACK） |
| `auto_retransmit` | `bool` | `true` / `false` | `true` | 发送失败自动重传 |
| `filters` | `array` | `[{"ext":bool,"id":u32,"mask":u32}, ...]` | `[]` | 硬件接收滤波表（空数组接收全部帧；最多 16 条，受硬件槽位限制：标准 ID ≤ 28 条、扩展 ID ≤ 8 条；`mask` 对应位为 `1` 须匹配） |
| `safe_stop_seq` | `array` | `[{"id":u32,"ext":bool,"fd":bool,"brs":bool,"data":"hex"}, ...]`（最多 4 帧） | `[]` | 节点进入 `SAFE_STOP` 时按顺序发送的安全停止帧序列（`ext/fd/brs/data` 可选，默认 `false`/`""`；空数组表示不发送），发完后关闭通道下行发送 |

* **`safe_stop_seq` 元素字段与约束**（最多 `4` 帧）：

  | 字段名 | 类型 | 必填 | 默认值 | 说明 |
  | :--- | :---: | :---: | :---: | :--- |
  | `id` | `u32` | 是 | — | 帧 ID（`ext=false` 为 `0..=0x7FF`；`ext=true` 为 `0..=0x1FFF_FFFF`） |
  | `ext` | `bool` | 否 | `false` | 是否 29-bit 扩展帧 |
  | `fd` | `bool` | 否 | `false` | 是否 CAN FD 帧（为 `true` 时要求通道本身 `fd=true`） |
  | `brs` | `bool` | 否 | `false` | 是否数据段加速（仅 `fd=true` 时允许为 `true`） |
  | `data` | `string` | 否 | `""` | 偶数长度十六进制字节串（经典 CAN `0..=8` 字节；CAN FD 须为合法 FD DLC 长度：`0..=8, 12, 16, 20, 24, 32, 48, 64` 字节） |

  * 节点进入 `SAFE_STOP` 时，若通道未处于 `DISABLED` 且 `listen_only=false`，按数组顺序将每帧发往总线，随后关闭下行 `0x88B6` 发送。
* `0x1201` 完整下发示例（无末尾 `\0`，支持增量下发；配置生效时固件自动热重建 FDCAN 外设并回显规范化完整 JSON）：
  ```json
  {
    "bitrate": 1000000,
    "fd": true,
    "brs": true,
    "data_bitrate": 5000000,
    "tdc": true,
    "listen_only": false,
    "auto_retransmit": true,
    "filters": [
      {"ext": false, "id": 256, "mask": 2032},
      {"ext": true, "id": 16777216, "mask": 536870656}
    ],
    "safe_stop_seq": [
      {"id": 256, "ext": false, "fd": false, "brs": false, "data": "0000000000000000"},
      {"id": 512, "ext": false, "fd": true, "brs": true, "data": "000000000000000000000000"}
    ]
  }
  ```
* `CFG_ACTION (0x1202)` 支持 `{"cmd":"bus_recover"}` 触发 Bus-Off 恢复（成功回 `0x9202` 且 `Body = {"ok":true}`）。

> **上位机统一配置文件**：上位机可将网卡参数、超时重试、节点运行态、心跳周期、看门狗策略及所有外设通道配置集中管理在 `docs/ethbridge.json` 中；下位机协议解析保持不变，由上位机按通道发现结果拆分为对应 `0x88B7` 控制帧依次下发（EtherCAT 与 I2S 暂未实现）。

---

## 5. 上位机配置拆分映射与标准交互时序

### 5.1 `docs/ethbridge.json` → `0x88B7` 控制帧拆分映射

| JSON 字段路径 | 目标 `ChId` | 对应控制帧 (`CtrlWord`) | 编码方式与字段映射 |
| :--- | :---: | :---: | :--- |
| `interface` / `discover_timeout_ms` / `ctrl_timeout_ms` / `ctrl_retries` | — | 仅上位机使用 | 绑定原始套接字网卡、发现超时与控制面重试策略 |
| `nodes[].rs485[].setting`<br>`nodes[].can[].setting` | `ch_id` | `0x1201` (`CFG_SETTING`) | 将 `setting` 对象直接序列化为无 `\0` UTF-8 JSON 下发 |
| `nodes[].rs485[].state`<br>`nodes[].can[].state` | `ch_id` | `0x1101` (`CH_STATE`) | 4B 二进制 `[state, 0, 0, 0]`：`"disabled"=0`，`"enabled"=1`，`"loopback"=2` |
| `nodes[].watchdog` | `0xFF` | `0x1005` (`NODE_WATCHDOG`) | 8B 二进制 `[timeout_ms(u32 LE), on_timeout, on_link_down, 0, 0]`：<br>• `on_timeout`：`"safe_stop"=0`，`"reboot"=1`<br>• `on_link_down`：`"wait_timeout"=0`，`"immediate"=1` |
| `nodes[].target_state` | `0xFF` | `0x1004` (`NODE_STATE`) | 4B 二进制 `[target_state, 0, 0, 0]`：`"ready"=1`，`"run"=2` |
| `nodes[].heartbeat_interval_ms` | `0xFF` | `0x1003` (`NODE_HEARTBEAT`) | 运行期按该周期发送 8B `host_time_us (u64 LE)` 保活（建议 `< watchdog.timeout_ms / 3`；`0` = 不发） |

### 5.2 标准交互时序

1. **绑定平面套接字**：按 `interface` 分别绑定 `0x88B7`（控制面）、`0x88B5`（高优实时面）与 `0x88B6`（普通数据面）原始套接字。
2. **通道发现**：向 `0x88B7`（`ChId = 0xFF`）广播或向 `node_mac` 单播发送 `NODE_DISCOVER (0x0001)`，解析 `0x8001` 应答建立本地 `"name:type" -> (ch_id, ethertype)` 路由表。
3. **按配置拆分下发并启动**：
   1. 遍历 `rs485[]` 与 `can[]`，按 `channel` 查得 `ch_id` 后，依次发送 `CFG_SETTING (0x1201)`（下发 `setting`）与 `CH_STATE (0x1101)`（下发 `state`）；
   2. 若配置了 `watchdog`，发送 `NODE_WATCHDOG (0x1005)` 启用宿主看门狗；
   3. 发送 `NODE_STATE (0x1004)` 切入 `target_state`（通常为 `RUN`；若此前因看门狗进入 `SAFE_STOP`，同样通过此指令恢复下行发送）。
4. **运行期收发**：在 `0x88B5 / 0x88B6` 平面按 `20B` 外层头收发通道透传数据；在 `0x88B7` 平面按 `heartbeat_interval_ms` 周期发送 `NODE_HEARTBEAT (0x1003)` 保活。
