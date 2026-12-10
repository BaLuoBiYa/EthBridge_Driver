package main

import (
	"bytes"
	"encoding/binary"
	"encoding/json"
	"errors"
	"fmt"
	"net"
	"os"
	"path/filepath"
	"strings"
	"syscall"
)

type applyConfig struct {
	Interface     string            `json:"interface"`
	CtrlTimeoutMS uint32            `json:"ctrl_timeout_ms"`
	CtrlRetries   uint8             `json:"ctrl_retries"`
	Nodes         []applyNodeConfig `json:"nodes"`
}

type applyNodeConfig struct {
	NodeMAC             string               `json:"node_mac"`
	TargetState         string               `json:"target_state"`
	HeartbeatIntervalMS uint32               `json:"heartbeat_interval_ms"`
	Watchdog            *applyWatchdogConfig `json:"watchdog"`
	Channels            []applyChannelConfig `json:"channels"`
}

type applyWatchdogConfig struct {
	TimeoutMS  uint32 `json:"timeout_ms"`
	OnTimeout  string `json:"on_timeout"`
	OnLinkDown string `json:"on_link_down"`
}

type applyChannelConfig struct {
	Channel    string          `json:"channel"`
	DevicePath string          `json:"device_path"`
	State      string          `json:"state"`
	Setting    json.RawMessage `json:"setting"`
}

func encodeChannelState(state string) ([]byte, error) {
	switch state {
	case "disabled":
		return []byte{0, 0, 0, 0}, nil
	case "enabled":
		return []byte{1, 0, 0, 0}, nil
	case "loopback":
		return []byte{2, 0, 0, 0}, nil
	default:
		return nil, fmt.Errorf("invalid channel state %q", state)
	}
}

func encodeNodeState(state string) ([]byte, error) {
	switch state {
	case "init":
		return []byte{0, 0, 0, 0}, nil
	case "ready":
		return []byte{1, 0, 0, 0}, nil
	case "run":
		return []byte{2, 0, 0, 0}, nil
	case "safe_stop":
		return []byte{3, 0, 0, 0}, nil
	default:
		return nil, fmt.Errorf("invalid target_state %q", state)
	}
}

func encodeWatchdog(w *applyWatchdogConfig) ([]byte, error) {
	var onTimeout, onLinkDown uint8
	switch w.OnTimeout {
	case "", "safe_stop":
		onTimeout = 0
	case "reboot":
		onTimeout = 1
	default:
		return nil, fmt.Errorf("invalid watchdog.on_timeout %q", w.OnTimeout)
	}
	switch w.OnLinkDown {
	case "", "wait_timeout":
		onLinkDown = 0
	case "immediate":
		onLinkDown = 1
	default:
		return nil, fmt.Errorf("invalid watchdog.on_link_down %q", w.OnLinkDown)
	}

	buf := make([]byte, 8)
	binary.LittleEndian.PutUint32(buf[0:4], w.TimeoutMS)
	buf[4] = onTimeout
	buf[5] = onLinkDown
	return buf, nil
}

func xferChecked(c *ebClient, req XferRequest, desc string) error {
	rsp, err := c.Xfer(req)
	if err != nil {
		return fmt.Errorf("%s: %w", desc, err)
	}
	if rsp.Status != ebStatusOK {
		if len(rsp.RspBody) > 0 {
			return fmt.Errorf("%s: NACK 0x%02x (%s): %s",
				desc, rsp.Status, statusName(rsp.Status), strings.TrimSpace(string(rsp.RspBody)))
		}
		return fmt.Errorf("%s: NACK 0x%02x (%s)", desc, rsp.Status, statusName(rsp.Status))
	}
	return nil
}

func ensureAttached(c *ebClient, ifindex uint32, mac net.HardwareAddr, hbMS uint32) (*NodeInfo, error) {
	node, err := c.Attach(ifindex, mac, hbMS)
	if err == nil {
		return node, nil
	}
	if !errors.Is(err, syscall.EEXIST) {
		return nil, err
	}

	nodes, err := c.List()
	if err != nil {
		return nil, err
	}
	target := strings.ToLower(mac.String())
	for i := range nodes {
		if strings.ToLower(nodes[i].MAC) == target {
			return &nodes[i], nil
		}
	}
	return nil, fmt.Errorf("node %s already exists but not in EB_CMD_LIST", mac)
}

func ensureDeviceSymlink(mac net.HardwareAddr, chInfo ChannelInfo, devicePath string) error {
	devicePath = filepath.Clean(devicePath)
	if !filepath.IsAbs(devicePath) {
		return fmt.Errorf("device_path %q must be an absolute path", devicePath)
	}
	if filepath.Dir(devicePath) == "/dev" && strings.HasPrefix(filepath.Base(devicePath), "ttyEB") {
		return fmt.Errorf("device_path %q conflicts with kernel-managed /dev/ttyEB*; use an alias path such as /dev/ethbridge/<name>", devicePath)
	}
	if chInfo.DevName == "" {
		return fmt.Errorf("channel %q has no device node for device_path %q", chInfo.Name, devicePath)
	}

	target := filepath.Join("/dev", chInfo.DevName)
	byMac := filepath.Join("/dev/ethbridge/by-mac", strings.ToLower(mac.String()), chInfo.Name)
	if _, err := os.Lstat(byMac); err == nil {
		target = byMac
	}

	if err := os.MkdirAll(filepath.Dir(devicePath), 0o755); err != nil {
		return fmt.Errorf("mkdir %s: %w", filepath.Dir(devicePath), err)
	}
	if fi, err := os.Lstat(devicePath); err == nil {
		if fi.Mode()&os.ModeSymlink == 0 {
			return fmt.Errorf("device_path %q already exists and is not a symlink", devicePath)
		}
		if cur, err := os.Readlink(devicePath); err == nil && cur == target {
			return nil
		}
		if err := os.Remove(devicePath); err != nil {
			return fmt.Errorf("remove old symlink %s: %w", devicePath, err)
		}
	} else if !os.IsNotExist(err) {
		return err
	}

	if err := os.Symlink(target, devicePath); err != nil {
		return fmt.Errorf("symlink %s -> %s: %w", devicePath, target, err)
	}
	return nil
}

func applyNode(c *ebClient, ifindex uint32, timeoutMS uint32, retries uint8, cfg applyNodeConfig) error {
	mac, err := parseMAC(cfg.NodeMAC)
	if err != nil {
		return err
	}

	nodeInfo, err := ensureAttached(c, ifindex, mac, cfg.HeartbeatIntervalMS)
	if err != nil {
		return fmt.Errorf("attach %s: %w", mac, err)
	}

	chMap := make(map[string]ChannelInfo, len(nodeInfo.Channels))
	for _, ch := range nodeInfo.Channels {
		chMap[ch.Name] = ch
	}

	for _, ch := range cfg.Channels {
		chInfo, ok := chMap[ch.Channel]
		if !ok {
			return fmt.Errorf("node %s: channel %q not found", mac, ch.Channel)
		}
		chID := chInfo.ID

		if ch.DevicePath != "" {
			if err := ensureDeviceSymlink(mac, chInfo, ch.DevicePath); err != nil {
				return fmt.Errorf("node %s ch %s: %w", mac, ch.Channel, err)
			}
		}

		if len(ch.Setting) > 0 && !bytes.Equal(bytes.TrimSpace(ch.Setting), []byte("null")) {
			var compact bytes.Buffer
			if err := json.Compact(&compact, ch.Setting); err != nil {
				return fmt.Errorf("node %s ch %s setting: %w", mac, ch.Channel, err)
			}
			err := xferChecked(c, XferRequest{
				MAC: mac, ChID: chID, Ctrl: ebCtrlCfgSettingS,
				Body: compact.Bytes(), TimeoutMS: timeoutMS, Retries: retries,
			}, fmt.Sprintf("%s ch%d CFG_SETTING", mac, chID))
			if err != nil {
				return err
			}
		}

		if ch.State != "" {
			body, err := encodeChannelState(ch.State)
			if err != nil {
				return err
			}
			err = xferChecked(c, XferRequest{
				MAC: mac, ChID: chID, Ctrl: ebCtrlChStateSet,
				Body: body, TimeoutMS: timeoutMS, Retries: retries,
			}, fmt.Sprintf("%s ch%d CH_STATE=%s", mac, chID, ch.State))
			if err != nil {
				return err
			}
		}
	}

	if cfg.Watchdog != nil {
		body, err := encodeWatchdog(cfg.Watchdog)
		if err != nil {
			return err
		}
		err = xferChecked(c, XferRequest{
			MAC: mac, ChID: ebChSystem, Ctrl: ebCtrlNodeWdgSet,
			Body: body, TimeoutMS: timeoutMS, Retries: retries,
		}, fmt.Sprintf("%s NODE_WATCHDOG", mac))
		if err != nil {
			return err
		}
	}

	if cfg.TargetState != "" {
		body, err := encodeNodeState(cfg.TargetState)
		if err != nil {
			return err
		}
		err = xferChecked(c, XferRequest{
			MAC: mac, ChID: ebChSystem, Ctrl: ebCtrlNodeState,
			Body: body, TimeoutMS: timeoutMS, Retries: retries,
		}, fmt.Sprintf("%s NODE_STATE=%s", mac, cfg.TargetState))
		if err != nil {
			return err
		}
	}

	fmt.Printf("applied %s (%d channels, state=%s)\n", mac, len(cfg.Channels), cfg.TargetState)
	return nil
}

func cmdApply(args []string) error {
	if len(args) != 1 {
		return errors.New("usage: ebctl apply <ethbridge.json>")
	}

	raw, err := os.ReadFile(args[0])
	if err != nil {
		return err
	}
	var cfg applyConfig
	if err := json.Unmarshal(raw, &cfg); err != nil {
		return err
	}
	if cfg.Interface == "" || len(cfg.Nodes) == 0 {
		return errors.New("config requires non-empty \"interface\" and \"nodes\"")
	}

	ifi, err := net.InterfaceByName(cfg.Interface)
	if err != nil {
		return err
	}

	c, err := dialEB()
	if err != nil {
		return err
	}
	defer c.Close()

	for _, nodeCfg := range cfg.Nodes {
		if err := applyNode(c, uint32(ifi.Index), cfg.CtrlTimeoutMS, cfg.CtrlRetries, nodeCfg); err != nil {
			return err
		}
	}
	return nil
}
