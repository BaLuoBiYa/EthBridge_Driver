//go:build linux

package main

import (
	"bytes"
	"context"
	"encoding/binary"
	"encoding/json"
	"flag"
	"fmt"
	"hash/crc32"
	"os"
	"os/exec"
	"os/signal"
	"path/filepath"
	"regexp"
	"strconv"
	"strings"
	"sync"
	"syscall"
	"time"
)

const (
	aliasLink = "/dev/ethbridge/selftest_rs485"
	histMaxUS = 20000
	histBins  = histMaxUS + 1
	soakMag0  = 0xEB
	soakMag1  = 0x5A
)

var (
	macRE = regexp.MustCompile(`(?:[0-9a-fA-F]{2}:){5}[0-9a-fA-F]{2}`)
	chRE  = regexp.MustCompile(`^\s+ch\s+(\d+)\s+(\S+)\s+->\s*(\S*)$`)
)

type channelInfo struct {
	ID   string
	Name string
	Dev  string
}

type pairTarget struct {
	Tx string
	Rx string
}

type stringList []string

func (s *stringList) String() string { return strings.Join(*s, ",") }
func (s *stringList) Set(v string) error {
	*s = append(*s, v)
	return nil
}

type config struct {
	iface          string
	mac            string
	ebctlPath      string
	scanTimeoutMs  int
	noLoopback     bool
	testReboot     bool
	stress         bool
	stressDuration time.Duration
	stressBaud     uint
	stressFreq     int
	stressPkt      int
	stressIdleUS   int
	stressTurnUS   int
	stressCANCount int
	rs485Pairs     stringList
	canPairs       stringList
}

type runner struct {
	cfg              config
	ebctl            string
	mac              string
	passed           int
	failed           int
	skipped          int
	attachedByScript bool
	canUpList        []string
	allRS485         []channelInfo
	allCAN           []channelInfo
	rs485Targets     []pairTarget
	rs485IsPhysical  bool
	canTargets       []pairTarget
	canIsPhysical    bool
	tmpDir           string
	cleaned          bool
}

func (r *runner) ok(format string, args ...any) {
	r.passed++
	fmt.Printf("\033[32m[PASS]\033[0m %s\n", fmt.Sprintf(format, args...))
}

func (r *runner) err(format string, args ...any) {
	r.failed++
	fmt.Printf("\033[31m[FAIL]\033[0m %s\n", fmt.Sprintf(format, args...))
}

func (r *runner) skip(format string, args ...any) {
	r.skipped++
	fmt.Printf("\033[33m[SKIP]\033[0m %s\n", fmt.Sprintf(format, args...))
}

func (r *runner) info(format string, args ...any) {
	fmt.Printf("\033[36m[INFO]\033[0m %s\n", fmt.Sprintf(format, args...))
}

func runCmd(name string, args ...string) (string, string, error) {
	cmd := exec.Command(name, args...)
	var stdout, stderr bytes.Buffer
	cmd.Stdout = &stdout
	cmd.Stderr = &stderr
	err := cmd.Run()
	return stdout.String(), stderr.String(), err
}

func (r *runner) ebctlCmd(args ...string) (string, string, error) {
	return runCmd(r.ebctl, args...)
}

func (r *runner) xferJSON(ch, ctrl string) (bool, map[string]any, string) {
	out, errOut, err := r.ebctlCmd("xfer", r.mac, ch, ctrl)
	raw := strings.TrimSpace(out + errOut)
	if err != nil || !strings.Contains(out, "STATUS_OK") {
		return false, nil, raw
	}
	var lines []string
	for _, ln := range strings.Split(out, "\n") {
		ln = strings.TrimSpace(ln)
		if ln != "" {
			lines = append(lines, ln)
		}
	}
	if len(lines) <= 1 {
		return true, map[string]any{}, raw
	}
	body := strings.Join(lines[1:], "\n")
	var parsed map[string]any
	if jerr := json.Unmarshal([]byte(body), &parsed); jerr != nil {
		return true, nil, raw
	}
	return true, parsed, raw
}

func resolveEbctl(explicit string) (string, error) {
	if explicit != "" {
		if _, err := os.Stat(explicit); err == nil {
			return explicit, nil
		}
		return "", fmt.Errorf("specified ebctl not found: %s", explicit)
	}
	if env := os.Getenv("EBCTL"); env != "" {
		if _, err := os.Stat(env); err == nil {
			return env, nil
		}
	}
	if exe, err := os.Executable(); err == nil {
		candidate := filepath.Join(filepath.Dir(exe), "ebctl")
		if _, err := os.Stat(candidate); err == nil {
			return candidate, nil
		}
	}
	if _, err := os.Stat("build/ebctl"); err == nil {
		abs, _ := filepath.Abs("build/ebctl")
		return abs, nil
	}
	if p, err := exec.LookPath("ebctl"); err == nil {
		return p, nil
	}
	return "", fmt.Errorf("ebctl not found (set -ebctl, EBCTL env, build/ebctl, or PATH)")
}

func parseChannels(lsOut string) (rs485 []channelInfo, can []channelInfo) {
	for _, line := range strings.Split(lsOut, "\n") {
		m := chRE.FindStringSubmatch(line)
		if len(m) != 4 {
			continue
		}
		ch := channelInfo{ID: m[1], Name: m[2], Dev: m[3]}
		if strings.HasSuffix(ch.Name, ":rs485") {
			rs485 = append(rs485, ch)
		} else if strings.HasSuffix(ch.Name, ":can") {
			can = append(can, ch)
		}
	}
	return
}

func (r *runner) setCANLink(dev string, fd bool, bitrate, dbitrate int) error {
	_, _, _ = runCmd("ip", "link", "set", dev, "down")
	args := []string{"link", "set", dev, "type", "can", "bitrate", fmt.Sprint(bitrate)}
	if fd {
		args = append(args, "dbitrate", fmt.Sprint(dbitrate), "fd", "on")
	} else {
		args = append(args, "fd", "off")
	}
	if _, stderr, err := runCmd("ip", args...); err != nil {
		return fmt.Errorf("%v: %s", err, strings.TrimSpace(stderr))
	}
	if _, stderr, err := runCmd("ip", "link", "set", dev, "up"); err != nil {
		return fmt.Errorf("%v: %s", err, strings.TrimSpace(stderr))
	}
	found := false
	for _, d := range r.canUpList {
		if d == dev {
			found = true
			break
		}
	}
	if !found {
		r.canUpList = append(r.canUpList, dev)
	}
	return nil
}

func (r *runner) discoverRS485Pairs(devs []string) []pairTarget {
	if len(devs) < 2 {
		return nil
	}
	fds := make(map[string]int, len(devs))
	defer func() {
		for _, fd := range fds {
			syscall.Close(fd)
		}
	}()
	for _, dev := range devs {
		fd, err := openTTY(dev, 115200, "none")
		if err != nil {
			r.info("跳过无法打开的 RS-485 探测端口 %s: %v", dev, err)
			continue
		}
		fds[dev] = fd
	}

	var pairs []pairTarget
	matched := make(map[string]bool)
	pid := os.Getpid()

	for idx, txDev := range devs {
		txFD, ok := fds[txDev]
		if !ok || matched[txDev] {
			continue
		}
		token := []byte(fmt.Sprintf("EB_RS485_PROBE_%d_%d", idx, pid))
		for d, fd := range fds {
			if !matched[d] {
				_ = ttyFlush(fd, tcIFLUSH)
			}
		}
		if err := writeAllNonBlock(txFD, token, 200*time.Millisecond); err != nil {
			continue
		}
		_ = ttyDrain(txFD)

		rxBufs := make(map[string][]byte)
		var watchDevs []string
		for _, d := range devs {
			if d != txDev && !matched[d] {
				if _, ok := fds[d]; ok {
					watchDevs = append(watchDevs, d)
				}
			}
		}
		deadline := time.Now().Add(250 * time.Millisecond)
		peer := ""
		tmp := make([]byte, 256)
		for time.Now().Before(deadline) && len(watchDevs) > 0 && peer == "" {
			pfds := make([]pollfd, len(watchDevs))
			for i, d := range watchDevs {
				pfds[i] = pollfd{Fd: int32(fds[d]), Events: pollIN}
			}
			n, _ := sysPoll(pfds, 50)
			if n <= 0 {
				continue
			}
			for i, p := range pfds {
				if p.Revents&pollIN == 0 {
					continue
				}
				d := watchDevs[i]
				rn, _ := syscall.Read(int(p.Fd), tmp)
				if rn > 0 {
					rxBufs[d] = append(rxBufs[d], tmp[:rn]...)
					if bytes.Contains(rxBufs[d], token) {
						peer = d
						break
					}
				}
			}
		}
		if peer != "" {
			matched[txDev] = true
			matched[peer] = true
			pairs = append(pairs, pairTarget{Tx: txDev, Rx: peer})
		}
	}
	return pairs
}

func (r *runner) discoverCANPairs(devs []string) []pairTarget {
	if len(devs) < 2 {
		return nil
	}
	socks := make(map[string]int, len(devs))
	defer func() {
		for _, fd := range socks {
			syscall.Close(fd)
		}
	}()
	for _, dev := range devs {
		if err := r.setCANLink(dev, false, 1000000, 0); err != nil {
			r.info("跳过无法拉起的 CAN 探测端口 %s: %v", dev, err)
			continue
		}
		fd, err := openCANSocket(dev, false, true)
		if err != nil {
			continue
		}
		socks[dev] = fd
	}

	var pairs []pairTarget
	matched := make(map[string]bool)

	for idx, txDev := range devs {
		txFD, ok := socks[txDev]
		if !ok || matched[txDev] {
			continue
		}
		probeID := uint32(0x700 + (idx & 0xFF))
		probeData := []byte(fmt.Sprintf("EBPRB%03d", idx%1000))
		for d, fd := range socks {
			if !matched[d] {
				drainCANSocket(fd)
			}
		}
		frame := packClassicCAN(probeID, probeData)
		if _, err := syscall.Write(txFD, frame[:]); err != nil {
			continue
		}

		var watchDevs []string
		for _, d := range devs {
			if d != txDev && !matched[d] {
				if _, ok := socks[d]; ok {
					watchDevs = append(watchDevs, d)
				}
			}
		}
		deadline := time.Now().Add(250 * time.Millisecond)
		peer := ""
		var rxBuf [canMTU]byte
		for time.Now().Before(deadline) && len(watchDevs) > 0 && peer == "" {
			pfds := make([]pollfd, len(watchDevs))
			for i, d := range watchDevs {
				pfds[i] = pollfd{Fd: int32(socks[d]), Events: pollIN}
			}
			n, _ := sysPoll(pfds, 50)
			if n <= 0 {
				continue
			}
			for i, p := range pfds {
				if p.Revents&pollIN == 0 {
					continue
				}
				rn, err := syscall.Read(int(p.Fd), rxBuf[:])
				if err != nil || rn < canMTU {
					continue
				}
				rid := binary.LittleEndian.Uint32(rxBuf[0:4])
				rlen := rxBuf[4]
				if rid == probeID && rlen == 8 && bytes.Equal(rxBuf[8:16], probeData) {
					peer = watchDevs[i]
					break
				}
			}
		}
		if peer != "" {
			matched[txDev] = true
			matched[peer] = true
			pairs = append(pairs, pairTarget{Tx: txDev, Rx: peer})
		}
	}
	return pairs
}

// ------------------------------------------------------------------
// 测试阶段
// ------------------------------------------------------------------

func (r *runner) stepCheckRuntime() bool {
	r.info("1. 检查运行态环境 (ebctl 与内核驱动 Generic Netlink)...")
	if _, stderr, err := r.ebctlCmd("ls"); err != nil {
		r.err("ebctl ls 失败（请确认 ethbridge 驱动已加载且具备权限）: %s", strings.TrimSpace(stderr))
		return false
	}
	r.ok("运行态正常 (%s ls 通信成功)", r.ebctl)
	return true
}

func (r *runner) stepScanAndAttach() bool {
	r.info("2. 在网卡 %s 上扫描在线节点...", r.cfg.iface)
	out, errOut, _ := r.ebctlCmd("scan", "-timeout", fmt.Sprint(r.cfg.scanTimeoutMs), r.cfg.iface)
	if r.mac == "" {
		if m := macRE.FindString(out); m != "" {
			r.mac = m
		}
	}
	if r.mac == "" {
		r.err("ebctl scan 未在 %s 发现节点 (输出: %s)", r.cfg.iface, strings.TrimSpace(out+errOut))
		return false
	}
	r.ok("ebctl scan 发现节点 MAC=%s", r.mac)

	r.info("3. 挂载节点 %s 并检查通道设备...", r.mac)
	lsBefore, _, _ := r.ebctlCmd("ls")
	if strings.Contains(strings.ToLower(lsBefore), strings.ToLower(r.mac)) {
		r.info("节点 %s 已挂载，复用当前挂载状态", r.mac)
	} else {
		aOut, aErr, err := r.ebctlCmd("attach", r.cfg.iface, r.mac)
		if err != nil {
			r.err("ebctl attach 失败: %s", strings.TrimSpace(aOut+aErr))
			return false
		}
		r.attachedByScript = true
		r.ok("ebctl attach %s %s 成功", r.cfg.iface, r.mac)
	}

	time.Sleep(300 * time.Millisecond)
	lsOut, _, _ := r.ebctlCmd("ls")
	if strings.Contains(strings.ToLower(lsOut), strings.ToLower(r.mac)) && strings.Contains(lsOut, "link=online") {
		r.ok("ebctl ls 显示节点 online")
	} else {
		r.err("ebctl ls 状态异常:\n%s", lsOut)
	}

	r.allRS485, r.allCAN = parseChannels(lsOut)
	r.info("发现通道: RS-485=%d 路, CAN=%d 路", len(r.allRS485), len(r.allCAN))

	if len(r.allRS485) > 0 {
		ch := r.allRS485[0]
		devPath := "/dev/" + ch.Dev
		sysCID, err := os.ReadFile(fmt.Sprintf("/sys/class/tty/%s/ch_id", ch.Dev))
		if _, serr := os.Stat(devPath); serr == nil && err == nil && strings.TrimSpace(string(sysCID)) == ch.ID {
			r.ok("TTY 设备 %s 与 sysfs 属性正常", devPath)
		} else {
			r.err("TTY 设备 %s 或 sysfs 属性缺失", devPath)
		}
		byMac := fmt.Sprintf("/dev/ethbridge/by-mac/%s/%s", strings.ToLower(r.mac), ch.Name)
		if fi, err := os.Lstat(byMac); err == nil && fi.Mode()&os.ModeSymlink != 0 {
			r.ok("udev by-mac 软链存在 (%s)", byMac)
		} else {
			r.skip("udev by-mac 软链不存在（可能未安装 99-ethbridge.rules）")
		}
	}

	if len(r.allCAN) > 0 {
		ch := r.allCAN[0]
		sysCID, err := os.ReadFile(fmt.Sprintf("/sys/class/net/%s/ch_id", ch.Dev))
		if err == nil && strings.TrimSpace(string(sysCID)) == ch.ID {
			r.ok("SocketCAN 设备 %s 与 sysfs 属性正常", ch.Dev)
		} else {
			r.err("SocketCAN 设备 %s 或 sysfs 属性缺失", ch.Dev)
		}
	}
	return true
}

func (r *runner) stepXfer() {
	r.info("4. 测试控制面 ebctl xfer...")
	cases := []struct{ name, code string }{
		{"NODE_INFO", "0002"},
		{"NODE_DISCOVER", "0001"},
		{"NODE_STATE_GET", "0004"},
		{"NODE_STATS_GET", "0006"},
	}
	for _, tc := range cases {
		out, errOut, err := r.ebctlCmd("xfer", r.mac, "sys", tc.code)
		if err == nil && strings.Contains(out, "STATUS_OK") {
			r.ok("ebctl xfer %s (0x%s)", tc.name, tc.code)
		} else {
			r.err("ebctl xfer %s (0x%s): %s", tc.name, tc.code, strings.TrimSpace(out+errOut))
		}
	}
}

func (r *runner) stepApply() {
	r.info("5. 测试 ebctl apply 配置下发...")
	if len(r.allRS485) == 0 {
		r.skip("无 RS-485 通道，跳过 ebctl apply")
		return
	}
	ch := r.allRS485[0]
	cfgObj := map[string]any{
		"interface":       r.cfg.iface,
		"ctrl_timeout_ms": 200,
		"ctrl_retries":    3,
		"nodes": []map[string]any{
			{
				"node_mac":              r.mac,
				"target_state":          "run",
				"heartbeat_interval_ms": 200,
				"watchdog": map[string]any{
					"timeout_ms":   1500,
					"on_timeout":   "safe_stop",
					"on_link_down": "wait_timeout",
				},
				"channels": []map[string]any{
					{
						"channel":     ch.Name,
						"device_path": aliasLink,
						"state":       "enabled",
						"setting": map[string]any{
							"baud_rate": 115200,
							"data_bits": 8,
							"parity":    "none",
							"stop_bits": 1,
						},
					},
				},
			},
		},
	}
	data, _ := json.MarshalIndent(cfgObj, "", "  ")
	cfgFile := filepath.Join(r.tmpDir, "apply.json")
	_ = os.WriteFile(cfgFile, data, 0644)

	out, errOut, err := r.ebctlCmd("apply", cfgFile)
	fi, lerr := os.Lstat(aliasLink)
	if err == nil && lerr == nil && fi.Mode()&os.ModeSymlink != 0 {
		r.ok("ebctl apply 成功且创建业务别名软链 %s", aliasLink)
	} else {
		r.err("ebctl apply 失败或别名软链未创建: %s", strings.TrimSpace(out+errOut))
	}
}

func (r *runner) stepRS485() {
	r.info("6. 测试 RS-485 TTY 流程...")
	if len(r.allRS485) == 0 {
		r.skip("无 RS-485 通道，跳过 TTY 测试")
		return
	}
	ch := r.allRS485[0]
	devPath := "/dev/" + ch.Dev

	// 6.1 termios 同步 (57600 8E1)
	if fd, err := openTTY(devPath, 57600, "even"); err != nil {
		r.err("打开并配置 %s (57600 8E1) 失败: %v", devPath, err)
	} else {
		syscall.Close(fd)
		ok, cfgMap, raw := r.xferJSON(ch.ID, "0201")
		baudVal, _ := cfgMap["baud_rate"].(float64)
		parityVal, _ := cfgMap["parity"].(string)
		if ok && int(baudVal) == 57600 && parityVal == "even" {
			r.ok("TTY set_termios (57600 8E1) 已同步到固件")
		} else {
			r.err("TTY set_termios 未正确同步 (固件返回: %s)", raw)
		}
		if fd2, err := openTTY(devPath, 115200, "none"); err == nil {
			syscall.Close(fd2)
		}
	}

	// 6.2 TIOCGRS485 / TIOCSRS485
	if fd, err := openTTY(devPath, 115200, "none"); err != nil {
		r.err("打开 %s 失败: %v", devPath, err)
	} else {
		f1, err1 := ttyGetRS485(fd)
		f2, err2 := ttySetRS485(fd, 0)
		syscall.Close(fd)
		if err1 != nil || err2 != nil {
			r.err("TIOCGRS485/TIOCSRS485 ioctl 失败: %v / %v", err1, err2)
		} else if (f1&serRS485Enabled) != 0 && (f2&serRS485Enabled) != 0 {
			r.ok("TIOCGRS485 / TIOCSRS485 返回 SER_RS485_ENABLED")
		} else {
			r.err("TIOCGRS485/TIOCSRS485 flags 异常: %#x, %#x", f1, f2)
		}
	}

	// 6.3 非 root (dialout) 兼容 IOCTL: TIOCM* 与 TIOCGSERIAL/TIOCSSERIAL
	r.stepRS485CompatIoctls(devPath)

	if r.cfg.noLoopback {
		return
	}

	// 6.4 物理回环对发现与数据面收发
	if len(r.cfg.rs485Pairs) > 0 {
		for _, p := range r.cfg.rs485Pairs {
			parts := strings.SplitN(p, ",", 2)
			if len(parts) == 2 {
				r.rs485Targets = append(r.rs485Targets, pairTarget{Tx: parts[0], Rx: parts[1]})
			}
		}
		r.rs485IsPhysical = true
	} else {
		var devs []string
		for _, c := range r.allRS485 {
			devs = append(devs, "/dev/"+c.Dev)
		}
		discovered := r.discoverRS485Pairs(devs)
		if len(discovered) > 0 {
			r.info("自动发现 RS-485 物理回环对: %v", discovered)
			r.rs485Targets = discovered
			r.rs485IsPhysical = true
		} else {
			r.info("未发现物理互连 RS-485 对，回退为单通道内部回环")
			r.rs485Targets = []pairTarget{{Tx: devPath, Rx: devPath}}
			r.rs485IsPhysical = false
		}
	}

	payload := []byte("ETHBRIDGE_RS485_PING_0123456789")
	for _, pair := range r.rs485Targets {
		desc := fmt.Sprintf("物理对 (%s -> %s)", pair.Tx, pair.Rx)
		if !r.rs485IsPhysical {
			desc = fmt.Sprintf("通道回环 (%s)", pair.Tx)
			_, _, _ = r.ebctlCmd("xfer", r.mac, ch.ID, "1101", "02000000")
		}

		txFD, err := openTTY(pair.Tx, 115200, "none")
		if err != nil {
			r.err("RS-485 打开发送口失败 [%s]: %v", desc, err)
			if !r.rs485IsPhysical {
				_, _, _ = r.ebctlCmd("xfer", r.mac, ch.ID, "1101", "01000000")
			}
			continue
		}
		rxFD := txFD
		if pair.Rx != pair.Tx {
			rxFD, err = openTTY(pair.Rx, 115200, "none")
			if err != nil {
				syscall.Close(txFD)
				r.err("RS-485 打开接收口失败 [%s]: %v", desc, err)
				continue
			}
		}

		_ = ttyFlush(rxFD, tcIFLUSH)
		werr := writeAllNonBlock(txFD, payload, time.Second)
		_ = ttyDrain(txFD)
		var got []byte
		if werr == nil {
			deadline := time.Now().Add(1500 * time.Millisecond)
			buf := make([]byte, 256)
			for time.Now().Before(deadline) && !bytes.Contains(got, payload) {
				pfd := []pollfd{{Fd: int32(rxFD), Events: pollIN}}
				n, _ := sysPoll(pfd, 200)
				if n > 0 && pfd[0].Revents&pollIN != 0 {
					rn, _ := syscall.Read(rxFD, buf)
					if rn > 0 {
						got = append(got, buf[:rn]...)
					}
				}
			}
		}

		syscall.Close(txFD)
		if rxFD != txFD {
			syscall.Close(rxFD)
		}
		if !r.rs485IsPhysical {
			_, _, _ = r.ebctlCmd("xfer", r.mac, ch.ID, "1101", "01000000")
		}

		if werr != nil {
			r.err("RS-485 发送失败 [%s]: %v", desc, werr)
		} else if bytes.Contains(got, payload) {
			r.ok("RS-485 数据面收发与 tcdrain 正常 [%s]", desc)
		} else {
			r.err("RS-485 数据面收发失败 [%s]: got=%q", desc, string(got))
		}
	}
}

func (r *runner) stepCAN() {
	r.info("7. 测试 SocketCAN 流程...")
	if len(r.allCAN) == 0 {
		r.skip("无 CAN 通道，跳过 SocketCAN 测试")
		return
	}
	ch := r.allCAN[0]

	// 7.1 Classic CAN 1Mbps
	if err := r.setCANLink(ch.Dev, false, 1000000, 0); err != nil {
		r.err("SocketCAN Classic up 失败: %v", err)
		return
	}
	if ok, cfgMap, raw := r.xferJSON(ch.ID, "0201"); ok {
		br, _ := cfgMap["bitrate"].(float64)
		fd, _ := cfgMap["fd"].(bool)
		if int(br) == 1000000 && !fd {
			r.ok("SocketCAN Classic 1Mbps 配置同步到固件 (%s)", ch.Dev)
		} else {
			r.err("SocketCAN Classic 配置同步失败 (固件返回: %s)", raw)
		}
	} else {
		r.err("SocketCAN Classic 配置查询失败 (固件返回: %s)", raw)
	}

	// 7.2 CAN-FD 1M / 5M
	if err := r.setCANLink(ch.Dev, true, 1000000, 5000000); err != nil {
		r.err("SocketCAN CAN-FD up 失败: %v", err)
		return
	}
	if ok, cfgMap, raw := r.xferJSON(ch.ID, "0201"); ok {
		fd, _ := cfgMap["fd"].(bool)
		dbr, _ := cfgMap["data_bitrate"].(float64)
		if fd && int(dbr) == 5000000 {
			r.ok("SocketCAN CAN-FD 1M/5M 配置同步到固件 (%s)", ch.Dev)
		} else {
			r.err("SocketCAN CAN-FD 配置同步失败 (固件返回: %s)", raw)
		}
	} else {
		r.err("SocketCAN CAN-FD 配置查询失败 (固件返回: %s)", raw)
	}

	if r.cfg.noLoopback {
		return
	}

	// 7.3 物理回环对发现与数据面收发
	if len(r.cfg.canPairs) > 0 {
		for _, p := range r.cfg.canPairs {
			parts := strings.SplitN(p, ",", 2)
			if len(parts) == 2 {
				r.canTargets = append(r.canTargets, pairTarget{Tx: parts[0], Rx: parts[1]})
			}
		}
		r.canIsPhysical = true
	} else {
		var devs []string
		for _, c := range r.allCAN {
			devs = append(devs, c.Dev)
		}
		discovered := r.discoverCANPairs(devs)
		if len(discovered) > 0 {
			r.info("自动发现 CAN 物理回环对: %v", discovered)
			r.canTargets = discovered
			r.canIsPhysical = true
		} else {
			r.info("未发现物理互连 CAN 对，回退为单通道内部回环")
			r.canTargets = []pairTarget{{Tx: ch.Dev, Rx: ch.Dev}}
			r.canIsPhysical = false
		}
	}

	for _, pair := range r.canTargets {
		desc := fmt.Sprintf("物理对 (%s -> %s)", pair.Tx, pair.Rx)
		if r.canIsPhysical {
			if err := r.setCANLink(pair.Tx, true, 1000000, 5000000); err != nil {
				r.err("SocketCAN up 失败 [%s]: %v", desc, err)
				continue
			}
			if err := r.setCANLink(pair.Rx, true, 1000000, 5000000); err != nil {
				r.err("SocketCAN up 失败 [%s]: %v", desc, err)
				continue
			}
		} else {
			desc = fmt.Sprintf("通道回环 (%s)", pair.Tx)
			_, _, _ = r.ebctlCmd("xfer", r.mac, ch.ID, "1101", "02000000")
		}

		txFD, err := openCANSocket(pair.Tx, true, pair.Tx == pair.Rx)
		if err != nil {
			r.err("SocketCAN 打开 TX 失败 [%s]: %v", desc, err)
			if !r.canIsPhysical {
				_, _, _ = r.ebctlCmd("xfer", r.mac, ch.ID, "1101", "01000000")
			}
			continue
		}
		rxFD, err := openCANSocket(pair.Rx, true, false)
		if err != nil {
			syscall.Close(txFD)
			r.err("SocketCAN 打开 RX 失败 [%s]: %v", desc, err)
			if !r.canIsPhysical {
				_, _, _ = r.ebctlCmd("xfer", r.mac, ch.ID, "1101", "01000000")
			}
			continue
		}
		drainCANSocket(rxFD)

		testErr := func() error {
			// Classic CAN (16B)
			cData := []byte{0x11, 0x22, 0x33, 0x44, 0x55, 0x66, 0x77, 0x88}
			cFrame := packClassicCAN(0x123, cData)
			if _, err := syscall.Write(txFD, cFrame[:]); err != nil {
				return fmt.Errorf("Classic TX: %w", err)
			}
			pfd := []pollfd{{Fd: int32(rxFD), Events: pollIN}}
			if n, err := sysPoll(pfd, 1000); err != nil || n == 0 {
				return fmt.Errorf("Classic CAN RX timeout")
			}
			var rxBuf [canFDMTU]byte
			rn, err := syscall.Read(rxFD, rxBuf[:])
			if err != nil || rn < canMTU {
				return fmt.Errorf("Classic RX read: %v", err)
			}
			rid := binary.LittleEndian.Uint32(rxBuf[0:4])
			if rid != 0x123 || rxBuf[4] != 8 || !bytes.Equal(rxBuf[8:16], cData) {
				return fmt.Errorf("Classic mismatch: id=%#x len=%d", rid, rxBuf[4])
			}

			// CAN-FD (72B, BRS)
			fdData := make([]byte, 16)
			for i := range fdData {
				fdData[i] = byte(i)
			}
			fdFrame := packFDFrame(0x234, canFDBRS, fdData)
			if _, err := syscall.Write(txFD, fdFrame[:]); err != nil {
				return fmt.Errorf("CAN-FD TX: %w", err)
			}
			if n, err := sysPoll(pfd, 1000); err != nil || n == 0 {
				return fmt.Errorf("CAN-FD RX timeout")
			}
			rn, err = syscall.Read(rxFD, rxBuf[:])
			if err != nil || rn < canFDMTU {
				return fmt.Errorf("CAN-FD RX read: %v", err)
			}
			fid := binary.LittleEndian.Uint32(rxBuf[0:4])
			if fid != 0x234 || rxBuf[4] != 16 || !bytes.Equal(rxBuf[8:24], fdData) {
				return fmt.Errorf("CAN-FD mismatch: id=%#x len=%d", fid, rxBuf[4])
			}
			return nil
		}()

		syscall.Close(txFD)
		syscall.Close(rxFD)
		if !r.canIsPhysical {
			_, _, _ = r.ebctlCmd("xfer", r.mac, ch.ID, "1101", "01000000")
		}

		if testErr == nil {
			r.ok("SocketCAN Classic + CAN-FD 数据面收发正常 [%s]", desc)
		} else {
			r.err("SocketCAN 数据面收发失败 [%s]: %v", desc, testErr)
		}
	}
}

// ------------------------------------------------------------------
// 压力与长程稳定性测试 (合并原 rs485_soak + CAN 压测)
// ------------------------------------------------------------------

func crc16CCITT(buf []byte) uint16 {
	var crc uint16 = 0xFFFF
	for _, b := range buf {
		crc ^= uint16(b) << 8
		for i := 0; i < 8; i++ {
			if crc&0x8000 != 0 {
				crc = (crc << 1) ^ 0x1021
			} else {
				crc <<= 1
			}
		}
	}
	return crc
}

type soakStats struct {
	sent     uint64
	ok       uint64
	lost     uint64
	badCRC   uint64
	badSeq   uint64
	minUS    float64
	maxUS    float64
	sumUS    float64
	over1ms  uint64
	over2ms  uint64
	hist     [histBins]uint64
	duration time.Duration
}

func (s *soakStats) recordLatency(latUS float64) {
	if s.ok == 1 || latUS < s.minUS {
		s.minUS = latUS
	}
	if latUS > s.maxUS {
		s.maxUS = latUS
	}
	s.sumUS += latUS
	if latUS > 1000 {
		s.over1ms++
	}
	if latUS > 2000 {
		s.over2ms++
	}
	bin := int(latUS + 0.5)
	if bin < 0 {
		bin = 0
	} else if bin > histMaxUS {
		bin = histMaxUS
	}
	s.hist[bin]++
}

func (s *soakStats) percentile(p float64) int {
	if s.ok == 0 {
		return 0
	}
	target := uint64(float64(s.ok)*p + 0.999999)
	if target == 0 {
		target = 1
	}
	var acc uint64
	for i := 0; i < histBins; i++ {
		acc += s.hist[i]
		if acc >= target {
			return i
		}
	}
	return histMaxUS
}

func runRS485SoakPair(ctx context.Context, pair pairTarget, baud uint32, freq int, pktSize int, dur time.Duration) (soakStats, error) {
	var st soakStats
	if pktSize < 17 {
		pktSize = 17
	}
	txFD, err := openTTY(pair.Tx, baud, "none")
	if err != nil {
		return st, err
	}
	defer syscall.Close(txFD)

	rxFD := txFD
	if pair.Rx != pair.Tx {
		rxFD, err = openTTY(pair.Rx, baud, "none")
		if err != nil {
			return st, err
		}
		defer syscall.Close(rxFD)
	}
	_ = ttyFlush(rxFD, tcIOFLUSH)

	period := time.Second / time.Duration(freq)
	txPkt := make([]byte, pktSize)
	rxBuf := make([]byte, pktSize*4)
	rxLen := 0
	pfd := [1]pollfd{{Fd: int32(rxFD), Events: pollIN}}
	start := time.Now()
	nextTick := start
	endTime := start.Add(dur)
	var seq uint32

	for time.Now().Before(endTime) {
		select {
		case <-ctx.Done():
			goto done
		default:
		}
		if wait := time.Until(nextTick); wait > 0 {
			time.Sleep(wait)
		}
		nextTick = nextTick.Add(period)
		if now := time.Now(); nextTick.Before(now) {
			nextTick = now
		}

		t0 := time.Now()
		txPkt[0] = soakMag0
		txPkt[1] = soakMag1
		binary.LittleEndian.PutUint32(txPkt[2:6], seq)
		binary.LittleEndian.PutUint64(txPkt[6:14], uint64(t0.UnixNano()))
		for i := 14; i < pktSize-2; i++ {
			txPkt[i] = byte((seq + uint32(i)) & 0xFF)
		}
		crc := crc16CCITT(txPkt[:pktSize-2])
		binary.LittleEndian.PutUint16(txPkt[pktSize-2:], crc)

		if err := writeAllNonBlock(txFD, txPkt, 20*time.Millisecond); err != nil {
			st.sent++
			st.lost++
			seq++
			continue
		}
		st.sent++

		matched := false
		rxDeadline := t0.Add(50 * time.Millisecond)
		for time.Now().Before(rxDeadline) {
			// 先尝试从已有缓冲中按帧头 [0xEB, 0x5A] 同步并解析完整帧
			for rxLen >= pktSize {
				syncIdx := -1
				for i := 0; i <= rxLen-2; i++ {
					if rxBuf[i] == soakMag0 && rxBuf[i+1] == soakMag1 {
						syncIdx = i
						break
					}
				}
				if syncIdx < 0 {
					// 保留最后一个字节，防止帧头跨 Read 边界被截断
					if rxLen > 0 && rxBuf[rxLen-1] == soakMag0 {
						rxBuf[0] = soakMag0
						rxLen = 1
					} else {
						rxLen = 0
					}
					break
				}
				if syncIdx > 0 {
					copy(rxBuf, rxBuf[syncIdx:rxLen])
					rxLen -= syncIdx
				}
				if rxLen < pktSize {
					break
				}

				gotCRC := binary.LittleEndian.Uint16(rxBuf[pktSize-2 : pktSize])
				expCRC := crc16CCITT(rxBuf[:pktSize-2])
				if gotCRC != expCRC {
					st.badCRC++
					copy(rxBuf, rxBuf[2:rxLen])
					rxLen -= 2
					continue
				}
				rseq := binary.LittleEndian.Uint32(rxBuf[2:6])
				copy(rxBuf, rxBuf[pktSize:rxLen])
				rxLen -= pktSize

				if rseq < seq {
					// 丢弃迟到的旧序号帧，继续等当前帧
					st.badSeq++
					continue
				}
				if rseq != seq {
					st.badSeq++
				} else {
					st.ok++
					st.recordLatency(float64(time.Since(t0).Nanoseconds()) / 1000.0)
				}
				matched = true
				break
			}
			if matched {
				break
			}

			remMs := int(time.Until(rxDeadline).Milliseconds()) + 1
			if remMs <= 0 {
				break
			}
			pfd[0].Revents = 0
			n, _ := sysPoll(pfd[:], remMs)
			if n <= 0 {
				continue
			}
			if rxLen >= len(rxBuf) {
				rxLen = 0
			}
			rn, _ := syscall.Read(rxFD, rxBuf[rxLen:])
			if rn > 0 {
				rxLen += rn
			}
		}

		if !matched {
			st.lost++
		}
		seq++
	}

done:
	st.duration = time.Since(start)
	return st, nil
}

func (r *runner) stepStress(ctx context.Context) {
	if !r.cfg.stress {
		r.skip("压力测试未开启（可加 -stress 启用）")
		return
	}
	r.info("8. 执行数据面压力测试 (RS-485: %v @ %d baud / %dHz / %dB; CAN: %d 帧)...",
		r.cfg.stressDuration, r.cfg.stressBaud, r.cfg.stressFreq, r.cfg.stressPkt, r.cfg.stressCANCount)

	// 8.1 RS-485 多对并发压测 (替代原 rs485_soak)
	if len(r.allRS485) > 0 && len(r.rs485Targets) > 0 {
		paramJSON := fmt.Sprintf(`{"baud_rate":%d,"idle_timeout_us":%d,"turnaround_us":%d}`,
			r.cfg.stressBaud, r.cfg.stressIdleUS, r.cfg.stressTurnUS)
		for _, ch := range r.allRS485 {
			_, _, _ = r.ebctlCmd("xfer", r.mac, ch.ID, "1201", paramJSON)
		}
		if !r.rs485IsPhysical {
			_, _, _ = r.ebctlCmd("xfer", r.mac, r.allRS485[0].ID, "1101", "02000000")
		}

		type pairRes struct {
			pair pairTarget
			st   soakStats
			err  error
		}
		results := make([]pairRes, len(r.rs485Targets))
		var wg sync.WaitGroup
		for i, pair := range r.rs485Targets {
			wg.Add(1)
			go func(idx int, p pairTarget) {
				defer wg.Done()
				st, err := runRS485SoakPair(ctx, p, uint32(r.cfg.stressBaud), r.cfg.stressFreq, r.cfg.stressPkt, r.cfg.stressDuration)
				results[idx] = pairRes{pair: p, st: st, err: err}
			}(i, pair)
		}
		wg.Wait()

		// 恢复默认 RS-485 固件参数
		for _, ch := range r.allRS485 {
			_, _, _ = r.ebctlCmd("xfer", r.mac, ch.ID, "1201",
				`{"baud_rate":115200,"idle_timeout_us":20000,"turnaround_us":200}`)
		}
		if !r.rs485IsPhysical {
			_, _, _ = r.ebctlCmd("xfer", r.mac, r.allRS485[0].ID, "1101", "01000000")
		}

		for _, res := range results {
			desc := fmt.Sprintf("%s -> %s", res.pair.Tx, res.pair.Rx)
			if res.err != nil {
				r.err("RS-485 压测异常 [%s]: %v", desc, res.err)
				continue
			}
			st := res.st
			avg := 0.0
			if st.ok > 0 {
				avg = st.sumUS / float64(st.ok)
			}
			rate := float64(st.sent) / st.duration.Seconds()
			summary := fmt.Sprintf("[%s] sent=%d ok=%d lost=%d crc=%d seq=%d rate=%.1fHz lat(us): min=%.1f avg=%.1f p50=%d p95=%d p99=%d p99.9=%d max=%.1f >1ms=%d >2ms=%d",
				desc, st.sent, st.ok, st.lost, st.badCRC, st.badSeq, rate,
				st.minUS, avg, st.percentile(0.50), st.percentile(0.95), st.percentile(0.99), st.percentile(0.999),
				st.maxUS, st.over1ms, st.over2ms)
			if st.sent > 0 && st.lost == 0 && st.badCRC == 0 && st.badSeq == 0 {
				r.ok("RS-485 压测通过 %s", summary)
			} else {
				r.err("RS-485 压测存在异常 %s", summary)
			}
		}
	}

	// 8.2 CAN Classic + CAN-FD 压测
	if len(r.allCAN) > 0 && len(r.canTargets) > 0 {
		ch := r.allCAN[0]
		count := r.cfg.stressCANCount
		for _, pair := range r.canTargets {
			desc := fmt.Sprintf("物理对 (%s -> %s)", pair.Tx, pair.Rx)
			if !r.canIsPhysical {
				desc = fmt.Sprintf("通道回环 (%s)", pair.Tx)
				_, _, _ = r.ebctlCmd("xfer", r.mac, ch.ID, "1101", "02000000")
			}

			txFD, err1 := openCANSocket(pair.Tx, true, pair.Tx == pair.Rx)
			rxFD, err2 := openCANSocket(pair.Rx, true, false)
			if err1 != nil || err2 != nil {
				if txFD >= 0 {
					syscall.Close(txFD)
				}
				if rxFD >= 0 {
					syscall.Close(rxFD)
				}
				r.err("SocketCAN 压测打开接口失败 [%s]: %v / %v", desc, err1, err2)
				continue
			}

			for _, mode := range []struct {
				name string
				fd   bool
			}{{"Classic", false}, {"CAN-FD", true}} {
				drainCANSocket(rxFD)
				sent, recvd, bad := 0, 0, 0
				t0 := time.Now()
				deadline := t0.Add(maxDuration(5*time.Second, time.Duration(count)*10*time.Millisecond))
				var rxBuf [canFDMTU]byte

				for recvd < count && time.Now().Before(deadline) {
					if sent < count && (sent-recvd) < 16 {
						if mode.fd {
							body := make([]byte, 64)
							binary.LittleEndian.PutUint32(body[0:4], uint32(sent))
							for i := 4; i < 64; i++ {
								body[i] = byte((sent + i) & 0xFF)
							}
							f := packFDFrame(uint32(0x300+(sent&0xFF)), canFDBRS, body)
							if _, err := syscall.Write(txFD, f[:]); err == nil {
								sent++
							}
						} else {
							var body [8]byte
							binary.LittleEndian.PutUint32(body[0:4], uint32(sent))
							binary.LittleEndian.PutUint32(body[4:8], crc32.ChecksumIEEE(body[0:4]))
							f := packClassicCAN(uint32(0x100+(sent&0xFF)), body[:])
							if _, err := syscall.Write(txFD, f[:]); err == nil {
								sent++
							}
						}
					}

					pfd := []pollfd{{Fd: int32(rxFD), Events: pollIN}}
					n, _ := sysPoll(pfd, 20)
					if n > 0 && pfd[0].Revents&pollIN != 0 {
						for recvd < count {
							rn, err := syscall.Read(rxFD, rxBuf[:])
							if err != nil || rn < canMTU {
								break
							}
							rid := binary.LittleEndian.Uint32(rxBuf[0:4])
							if mode.fd {
								rseq := binary.LittleEndian.Uint32(rxBuf[8:12])
								if rid != uint32(0x300+(recvd&0xFF)) || rxBuf[4] != 64 || int(rseq) != recvd {
									bad++
								}
							} else {
								rseq := binary.LittleEndian.Uint32(rxBuf[8:12])
								rcrc := binary.LittleEndian.Uint32(rxBuf[12:16])
								ecrc := crc32.ChecksumIEEE(rxBuf[8:12])
								if rid != uint32(0x100+(recvd&0xFF)) || rxBuf[4] != 8 || int(rseq) != recvd || rcrc != ecrc {
									bad++
								}
							}
							recvd++
						}
					}
				}

				elapsed := time.Since(t0).Seconds()
				if elapsed < 1e-6 {
					elapsed = 1e-6
				}
				if recvd == count && bad == 0 {
					r.ok("SocketCAN %s 压测通过 [%s]: %d/%d 帧, 0 错帧, %.1f fps",
						mode.name, desc, recvd, count, float64(count)/elapsed)
				} else {
					r.err("SocketCAN %s 压测失败 [%s]: recv=%d/%d, bad=%d",
						mode.name, desc, recvd, count, bad)
				}
			}

			syscall.Close(txFD)
			syscall.Close(rxFD)
			if !r.canIsPhysical {
				_, _, _ = r.ebctlCmd("xfer", r.mac, ch.ID, "1101", "01000000")
			}
		}
	}
}

func (r *runner) stepRebootReconnect() {
	if !r.cfg.testReboot {
		r.skip("重连与配置重放测试未开启（可加 -test-reboot 启用）")
		return
	}
	r.info("9. 触发下位机重启，验证重连与 TTY/CAN 配置重放...")
	ttyFD := -1
	if len(r.allRS485) > 0 {
		fd, err := openTTY("/dev/"+r.allRS485[0].Dev, 38400, "even")
		if err == nil {
			ttyFD = fd
			defer syscall.Close(ttyFD)
		}
	}

	_, _, _ = r.ebctlCmd("xfer", "-no-ack", r.mac, "sys", "1004", "ff525354")

	// 先等待下位机重启并重新上线
	time.Sleep(1500 * time.Millisecond)
	reconnected := false
	for i := 0; i < 30; i++ {
		time.Sleep(500 * time.Millisecond)
		lsOut, _, _ := r.ebctlCmd("ls")
		if strings.Contains(strings.ToLower(lsOut), strings.ToLower(r.mac)) && strings.Contains(lsOut, "link=online") {
			reconnected = true
			break
		}
	}
	if !reconnected {
		r.err("等待下位机重启重连超时")
		return
	}
	r.ok("下位机重启后驱动自动重连成功")

	if len(r.allRS485) > 0 {
		ok, cfgMap, raw := r.xferJSON(r.allRS485[0].ID, "0201")
		br, _ := cfgMap["baud_rate"].(float64)
		if ok && int(br) == 38400 {
			r.ok("重连后 TTY termios (38400 8E1) 自动重放成功")
		} else {
			r.err("重连后 TTY termios 未重放 (固件返回: %s)", raw)
		}
	}
	if len(r.allCAN) > 0 {
		ok, cfgMap, raw := r.xferJSON(r.allCAN[0].ID, "0201")
		fd, _ := cfgMap["fd"].(bool)
		dbr, _ := cfgMap["data_bitrate"].(float64)
		if ok && fd && int(dbr) == 5000000 {
			r.ok("重连后 SocketCAN (1M/5M FD) 配置自动重放成功")
		} else {
			r.err("重连后 SocketCAN 配置未重放 (固件返回: %s)", raw)
		}
	}
}

func (r *runner) cleanup() {
	if r.cleaned {
		return
	}
	r.cleaned = true
	r.info("10. 清理测试状态...")
	for _, dev := range r.canUpList {
		_, _, _ = runCmd("ip", "link", "set", dev, "down")
	}
	r.canUpList = nil
	_ = os.Remove(aliasLink)

	if r.attachedByScript && r.mac != "" {
		out, errOut, err := r.ebctlCmd("detach", r.mac)
		r.attachedByScript = false
		lsOut, _, _ := r.ebctlCmd("ls")
		if err == nil && !strings.Contains(strings.ToLower(lsOut), strings.ToLower(r.mac)) {
			r.ok("ebctl detach %s 成功且通道已注销", r.mac)
		} else {
			r.err("ebctl detach %s 失败: %s", r.mac, strings.TrimSpace(out+errOut))
		}
	}
	if r.tmpDir != "" {
		_ = os.RemoveAll(r.tmpDir)
	}
}

func maxDuration(a, b time.Duration) time.Duration {
	if a > b {
		return a
	}
	return b
}

type ttyCompatIoctlResult struct {
	EUID      int    `json:"euid"`
	OpenErr   string `json:"open_err,omitempty"`
	ModemErr  string `json:"modem_err,omitempty"`
	SerialErr string `json:"serial_err,omitempty"`
}

func testTTYModemLines(fd int) error {
	const mask = tiocmRTS | tiocmDTR
	orig, err := ttyGetModem(fd)
	if err != nil {
		return fmt.Errorf("TIOCMGET: %w", err)
	}
	defer ttySetModem(fd, orig)

	if err := ttySetModem(fd, 0); err != nil {
		return fmt.Errorf("TIOCMSET(0): %w", err)
	}
	if v, err := ttyGetModem(fd); err != nil || (v&mask) != 0 {
		return fmt.Errorf("TIOCMGET after clear: val=%#x err=%v", v, err)
	}
	if err := ttyBisModem(fd, tiocmRTS); err != nil {
		return fmt.Errorf("TIOCMBIS(RTS): %w", err)
	}
	if v, err := ttyGetModem(fd); err != nil || (v&mask) != tiocmRTS {
		return fmt.Errorf("TIOCMGET after BIS(RTS): val=%#x err=%v", v, err)
	}
	if err := ttyBisModem(fd, tiocmDTR); err != nil {
		return fmt.Errorf("TIOCMBIS(DTR): %w", err)
	}
	if v, err := ttyGetModem(fd); err != nil || (v&mask) != (tiocmRTS|tiocmDTR) {
		return fmt.Errorf("TIOCMGET after BIS(DTR): val=%#x err=%v", v, err)
	}
	if err := ttyBicModem(fd, tiocmRTS); err != nil {
		return fmt.Errorf("TIOCMBIC(RTS): %w", err)
	}
	if v, err := ttyGetModem(fd); err != nil || (v&mask) != tiocmDTR {
		return fmt.Errorf("TIOCMGET after BIC(RTS): val=%#x err=%v", v, err)
	}
	if err := ttySetModem(fd, tiocmRTS); err != nil {
		return fmt.Errorf("TIOCMSET(RTS): %w", err)
	}
	if v, err := ttyGetModem(fd); err != nil || (v&mask) != tiocmRTS {
		return fmt.Errorf("TIOCMGET after SET(RTS): val=%#x err=%v", v, err)
	}
	return nil
}

func testTTYSerialLowLatency(fd int) error {
	orig, err := ttyGetSerial(fd)
	if err != nil {
		return fmt.Errorf("TIOCGSERIAL: %w", err)
	}
	if orig.BaudBase <= 0 || orig.XmitFifoSize <= 0 {
		return fmt.Errorf("TIOCGSERIAL unexpected values: baud_base=%d xmit_fifo_size=%d",
			orig.BaudBase, orig.XmitFifoSize)
	}
	defer ttySetSerial(fd, orig)

	ss := orig
	ss.Flags |= asyncLowLatency
	if err := ttySetSerial(fd, ss); err != nil {
		return fmt.Errorf("TIOCSSERIAL(set ASYNC_LOW_LATENCY): %w", err)
	}
	got, err := ttyGetSerial(fd)
	if err != nil {
		return fmt.Errorf("TIOCGSERIAL after set: %w", err)
	}
	if (got.Flags & asyncLowLatency) == 0 {
		return fmt.Errorf("ASYNC_LOW_LATENCY not reflected in TIOCGSERIAL (flags=%#x)", got.Flags)
	}

	ss.Flags &^= asyncLowLatency
	if err := ttySetSerial(fd, ss); err != nil {
		return fmt.Errorf("TIOCSSERIAL(clear ASYNC_LOW_LATENCY): %w", err)
	}
	got, err = ttyGetSerial(fd)
	if err != nil {
		return fmt.Errorf("TIOCGSERIAL after clear: %w", err)
	}
	if (got.Flags & asyncLowLatency) != 0 {
		return fmt.Errorf("ASYNC_LOW_LATENCY not cleared in TIOCGSERIAL (flags=%#x)", got.Flags)
	}
	return nil
}

func runTTYCompatIoctls(devPath string, inheritedFD int) ttyCompatIoctlResult {
	res := ttyCompatIoctlResult{EUID: os.Geteuid()}
	fd := inheritedFD
	if fd < 0 {
		var err error
		fd, err = syscall.Open(devPath, syscall.O_RDWR|syscall.O_NOCTTY|syscall.O_NONBLOCK, 0)
		if err != nil {
			res.OpenErr = fmt.Sprintf("open %s: %v", devPath, err)
			return res
		}
		defer syscall.Close(fd)
	}
	if err := testTTYModemLines(fd); err != nil {
		res.ModemErr = err.Error()
	}
	if err := testTTYSerialLowLatency(fd); err != nil {
		res.SerialErr = err.Error()
	}
	return res
}

func (r *runner) stepRS485CompatIoctls(devPath string) {
	var res ttyCompatIoctlResult
	ranAsNonRoot := false

	if selfExe, err := os.Executable(); err == nil {
		uid := uint32(65534)
		gid := uint32(65534)
		if s := os.Getenv("SUDO_UID"); s != "" {
			if u, perr := strconv.ParseUint(s, 10, 32); perr == nil && u > 0 {
				uid = uint32(u)
			}
		}
		if s := os.Getenv("SUDO_GID"); s != "" {
			if g, perr := strconv.ParseUint(s, 10, 32); perr == nil && g > 0 {
				gid = uint32(g)
			}
		}

		canOpenDirect := false
		var groups []uint32
		if fi, serr := os.Stat(devPath); serr == nil {
			if st, ok := fi.Sys().(*syscall.Stat_t); ok && (st.Mode&0o060) == 0o060 && st.Gid != 0 {
				gid = st.Gid
				groups = []uint32{st.Gid}
				canOpenDirect = true
			}
		}

		var cmd *exec.Cmd
		var parentFile *os.File
		if canOpenDirect {
			cmd = exec.Command(selfExe, "-tty-ioctl-only", devPath, "-tty-ioctl-json")
		} else {
			if fd, oerr := syscall.Open(devPath, syscall.O_RDWR|syscall.O_NOCTTY|syscall.O_NONBLOCK, 0); oerr == nil {
				parentFile = os.NewFile(uintptr(fd), devPath)
				cmd = exec.Command(selfExe, "-tty-ioctl-child-fd", "3", "-tty-ioctl-json")
				cmd.ExtraFiles = []*os.File{parentFile}
			}
		}

		if cmd != nil {
			cmd.SysProcAttr = &syscall.SysProcAttr{
				Credential: &syscall.Credential{
					Uid:    uid,
					Gid:    gid,
					Groups: groups,
				},
			}
			var stdout, stderr bytes.Buffer
			cmd.Stdout = &stdout
			cmd.Stderr = &stderr
			runErr := cmd.Run()
			if parentFile != nil {
				parentFile.Close()
			}
			if runErr == nil {
				if jerr := json.Unmarshal(stdout.Bytes(), &res); jerr == nil && res.EUID != 0 {
					ranAsNonRoot = true
				}
			} else {
				r.info("非 root 子进程执行受限 (%v)，回退到当前进程执行 IOCTL 检查", runErr)
			}
		}
	}

	if !ranAsNonRoot {
		res = runTTYCompatIoctls(devPath, -1)
	}

	tag := fmt.Sprintf("uid=%d", res.EUID)
	if res.EUID != 0 {
		tag = fmt.Sprintf("non-root uid=%d", res.EUID)
	}
	if res.OpenErr != "" {
		r.err("TTY 兼容 IOCTL 打开 %s 失败 (%s): %s", devPath, tag, res.OpenErr)
		return
	}
	if res.ModemErr == "" {
		r.ok("TIOCMGET / TIOCMBIS / TIOCMBIC / TIOCMSET 读写闭环正常 (%s)", tag)
	} else {
		r.err("TIOCMGET/TIOCM* 校验失败 (%s): %s", tag, res.ModemErr)
	}
	if res.SerialErr == "" {
		r.ok("TIOCGSERIAL / TIOCSSERIAL (ASYNC_LOW_LATENCY) 读写闭环正常 (%s)", tag)
	} else {
		r.err("TIOCGSERIAL/TIOCSSERIAL 校验失败 (%s): %s", tag, res.SerialErr)
	}
}

func main() {
	var cfg config
	var ttyIoctlOnly string
	var ttyIoctlChildFD int
	var ttyIoctlJSON bool
	flag.StringVar(&cfg.iface, "i", "enp0s31f6", "以太网卡名")
	flag.StringVar(&cfg.mac, "m", "", "指定下位机 MAC (默认自动通过 ebctl scan 发现)")
	flag.StringVar(&cfg.ebctlPath, "ebctl", "", "ebctl 可执行文件路径 (默认自动查找)")
	flag.IntVar(&cfg.scanTimeoutMs, "scan-timeout", 1000, "scan 超时时间 ms")
	flag.BoolVar(&cfg.noLoopback, "no-loopback", false, "跳过数据面回环收发测试")
	flag.BoolVar(&cfg.testReboot, "test-reboot", false, "触发下位机重启，验证重连与 TTY/CAN 配置重放")
	flag.BoolVar(&cfg.stress, "stress", false, "执行 RS-485 并发长程压测与 SocketCAN 压力测试")
	flag.DurationVar(&cfg.stressDuration, "stress-duration", 10*time.Second, "RS-485 压测持续时长 (如 10s, 60s, 30m)")
	flag.UintVar(&cfg.stressBaud, "stress-baud", 8000000, "RS-485 压测波特率")
	flag.IntVar(&cfg.stressFreq, "stress-freq", 1000, "RS-485 压测单对发包频率 Hz")
	flag.IntVar(&cfg.stressPkt, "stress-pkt", 17, "RS-485 压测包大小字节数 (>=17)")
	flag.IntVar(&cfg.stressIdleUS, "stress-idle-us", 50, "RS-485 压测固件 idle_timeout_us")
	flag.IntVar(&cfg.stressTurnUS, "stress-turn-us", 0, "RS-485 压测固件 turnaround_us")
	flag.IntVar(&cfg.stressCANCount, "stress-can-count", 500, "CAN 压测每通道对每种模式发送帧数")
	flag.Var(&cfg.rs485Pairs, "rs485-pair", "手动指定 RS-485 物理回环对 (如 /dev/ttyEB0,/dev/ttyEB1，可重复传入)")
	flag.Var(&cfg.canPairs, "can-pair", "手动指定 CAN 物理回环对 (如 ebcan0,ebcan1，可重复传入)")
	flag.StringVar(&ttyIoctlOnly, "tty-ioctl-only", "", "仅对指定 TTY 设备执行无负载 IOCTL 回归测试 (TIOCM*/TIOCGSERIAL/TIOCSSERIAL，支持普通 dialout 用户无 sudo 运行)")
	flag.IntVar(&ttyIoctlChildFD, "tty-ioctl-child-fd", -1, "内部参数：在已打开的 TTY FD 上执行 IOCTL 回归测试")
	flag.BoolVar(&ttyIoctlJSON, "tty-ioctl-json", false, "内部参数：以 JSON 格式输出 TTY IOCTL 回归测试结果")
	flag.Parse()

	if ttyIoctlOnly != "" || ttyIoctlChildFD >= 0 {
		res := runTTYCompatIoctls(ttyIoctlOnly, ttyIoctlChildFD)
		if ttyIoctlJSON {
			_ = json.NewEncoder(os.Stdout).Encode(res)
			os.Exit(0)
		}
		failed := 0
		if res.OpenErr != "" {
			fmt.Printf("\033[31m[FAIL]\033[0m %s (uid=%d)\n", res.OpenErr, res.EUID)
			os.Exit(1)
		}
		if res.ModemErr == "" {
			fmt.Printf("\033[32m[PASS]\033[0m TIOCMGET / TIOCMBIS / TIOCMBIC / TIOCMSET 读写闭环正常 (uid=%d)\n", res.EUID)
		} else {
			failed++
			fmt.Printf("\033[31m[FAIL]\033[0m TIOCMGET/TIOCM* 校验失败 (uid=%d): %s\n", res.EUID, res.ModemErr)
		}
		if res.SerialErr == "" {
			fmt.Printf("\033[32m[PASS]\033[0m TIOCGSERIAL / TIOCSSERIAL (ASYNC_LOW_LATENCY) 读写闭环正常 (uid=%d)\n", res.EUID)
		} else {
			failed++
			fmt.Printf("\033[31m[FAIL]\033[0m TIOCGSERIAL/TIOCSSERIAL 校验失败 (uid=%d): %s\n", res.EUID, res.SerialErr)
		}
		if failed > 0 {
			os.Exit(1)
		}
		os.Exit(0)
	}

	if os.Geteuid() != 0 {
		fmt.Fprintln(os.Stderr, "ERROR: 请使用 sudo 运行此测试工具（需要 CAP_NET_RAW / CAP_NET_ADMIN / ip link）")
		os.Exit(1)
	}

	ebctl, err := resolveEbctl(cfg.ebctlPath)
	if err != nil {
		fmt.Fprintf(os.Stderr, "ERROR: %v\n", err)
		os.Exit(1)
	}

	tmpDir, err := os.MkdirTemp("", "ethbridge-test.")
	if err != nil {
		fmt.Fprintf(os.Stderr, "ERROR: create temp dir: %v\n", err)
		os.Exit(1)
	}

	ctx, stop := signal.NotifyContext(context.Background(), os.Interrupt, syscall.SIGTERM)
	defer stop()

	r := &runner{
		cfg:    cfg,
		ebctl:  ebctl,
		mac:    cfg.mac,
		tmpDir: tmpDir,
	}
	defer r.cleanup()

	if !r.stepCheckRuntime() {
		os.Exit(1)
	}
	if !r.stepScanAndAttach() {
		os.Exit(1)
	}
	r.stepXfer()
	r.stepApply()
	r.stepRS485()
	r.stepCAN()
	r.stepStress(ctx)
	r.stepRebootReconnect()

	r.cleanup()

	fmt.Println("\n========================================")
	fmt.Printf("测试完成: PASS=%d  FAIL=%d  SKIP=%d\n", r.passed, r.failed, r.skipped)
	fmt.Println("========================================")
	if r.failed > 0 {
		os.Exit(1)
	}
}
