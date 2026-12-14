# EthBridge Driver & CLI

> 发布与版本说明：[EthBridge Release Wiki](https://wiki.qryy.fun/zh/finished/ethbridge/release)

## 依赖

- Linux 内核头文件 / 源码树（默认 `KDIR=/lib/modules/$(uname -r)/build`）
- `make`、`gcc`、`python3`
- Go >= 1.25（默认使用 `PATH` 中的 `go`，或通过 `GO=` 指定）
- `dkms`（可选，用于 DKMS 部署）

## 编译

```bash
# 编译驱动与 ebctl
make

# 仅编译内核模块 -> build/driver/ethbridge.ko
make driver

# 仅编译 CLI -> build/ebctl（静态链接 CGO_ENABLED=0）
make host

# 指定当前宿主机内核头文件和 Go 路径
make KDIR=/lib/modules/$(uname -r)/build GO=$(which go)

# 清理构建产物
make clean
```

构建产物：
- `build/driver/ethbridge.ko`
- `build/ebctl`
- `compile_commands.json`

## 部署

### 方式一：DKMS 安装

```bash
sudo make dkms-install
sudo modprobe ethbridge
sudo install -m 755 build/ebctl /usr/local/bin/ebctl
```

卸载：

```bash
sudo modprobe -r ethbridge
sudo make dkms-uninstall
sudo rm -f /usr/local/bin/ebctl
```

### 方式二：手动加载

```bash
sudo insmod build/driver/ethbridge.ko
sudo install -m 644 driver/99-ethbridge.rules /etc/udev/rules.d/99-ethbridge.rules
sudo udevadm control --reload-rules
```

卸载：

```bash
sudo rmmod ethbridge
```

### 设备路径与权限

`driver/99-ethbridge.rules` 配置：
- `/dev/ttyEB*` 权限为 `0660 root:dialout`
- 固定符号链接：`/dev/ethbridge/by-mac/<MAC>/<channel>`（由驱动 sysfs 属性 `mac`、`ch_id`、`ch_name` 生成）
- `ebctl apply` 配置 `device_path`（非 `/dev/ttyEB*`）时会自动创建业务别名软链接（优先指向 `by-mac` 路径，否则指向 `/dev/ttyEB*`）

```bash
sudo usermod -aG dialout $USER
```

## 基本使用

```bash
# 扫描指定网卡上的在线节点（需 root / CAP_NET_RAW）
sudo ebctl scan [-timeout <ms>] <ethX>

# 扫描并自动绑定节点
sudo ebctl scan [-timeout <ms>] -attach [-hb <ms>] <ethX>

# 手动绑定 / 解绑 / 查看节点（需 root / CAP_NET_ADMIN）
sudo ebctl attach [-hb <ms>] <ethX> <MAC>
sudo ebctl detach <MAC>
ebctl ls

# 按配置文件批量绑定并下发参数（配置模板见 docs/ethbridge.json）
sudo ebctl apply <ethbridge.json>

# 透传控制帧
sudo ebctl xfer [-timeout <ms>] [-retries <n>] [-no-ack] <MAC> <ch> <ctrl_hex> [json|hex]
```

## 测试

`tools/ebtest` 是纯 Go（仅依赖标准库）编写的业务运行态测试与压测工具，直接调用 `ebctl`、Linux TTY (`/dev/ttyEB*`) 与 SocketCAN (`ebcan*`)，不绕过驱动与 CLI，也不耦合内核编译环境。支持自动发现所有物理回环对（RS-485 与 CAN），未检测到物理对时自动回退单通道内部回环。

```bash
# 编译测试工具
make ebtest

# 一键运行业务功能测试（默认网卡 enp0s31f6）
sudo make test

# 指定网卡、开启压力测试或重启重连测试
sudo make test TEST_IFACE=enp0s31f6 TEST_FLAGS="-stress -stress-duration 60s"
sudo ./build/ebtest -i enp0s31f6 -stress -stress-duration 30m -test-reboot
```

常用选项：
- `-i <iface>`：指定以太网卡名（默认 `enp0s31f6`）
- `-m <mac>`：指定节点 MAC（默认自动通过 `ebctl scan` 发现）
- `-stress`：开启 RS-485 并发长程压测（含 1us 精度延时分位数统计）与 SocketCAN（Classic + FD）压测
- `-stress-duration <dur>`：RS-485 压测时长（默认 `10s`，如 `60s`、`30m`）
- `-stress-baud <baud>` / `-stress-freq <hz>` / `-stress-pkt <bytes>`：RS-485 压测参数（默认 `8000000` / `1000` / `17`）
- `-stress-can-count <n>`：CAN 压测每通道对每种模式发送帧数（默认 `500`）
- `-rs485-pair` / `-can-pair`：手动指定物理回环对，可重复传入（默认自动探测）
- `-test-reboot`：触发 `NODE_STATE=REBOOT`，验证驱动重连及 TTY/CAN 配置自动重放
- `-no-loopback`：跳过数据面回环收发测试
