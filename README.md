# EthBridge Driver & CLI

> 发布与版本说明：[EthBridge Release Wiki](https://wiki.qryy.fun/zh/finished/ethbridge/release)

## 依赖

- Linux 内核头文件 / 源码树（默认 `KDIR=/home/luo/Project/linux`）
- `make`、`gcc`、`python3`
- Go >= 1.25（默认 `GO=/opt/go/latest/bin/go`）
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
