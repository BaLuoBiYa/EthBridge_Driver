package main

import (
	"bytes"
	"encoding/binary"
	"errors"
	"flag"
	"fmt"
	"net"
	"sort"
	"syscall"
	"time"
)

const (
	ethPEBCfg = 0x88B7

	ebCtrlRoleMask = 0xC000
	ebCtrlRoleAck  = 0x8000

	ebCtrlNodeDiscover = 0x0001
	ebCtrlNodeInfo     = 0x0002

	ethHdrLen  = 14
	ebL2HdrLen = 6
	ebCtrlLen  = 8
)

var broadcastMAC = net.HardwareAddr{0xff, 0xff, 0xff, 0xff, 0xff, 0xff}

type scanChannel struct {
	ID    uint8
	State uint8
	Name  string
}

type scanNode struct {
	MAC        net.HardwareAddr
	HasInfo    bool
	ProtoMajor uint8
	ProtoMinor uint8
	FWVer      string
	Board      string
	HasDisc    bool
	NodeState  uint8
	Channels   []scanChannel
}

func htons(v uint16) uint16 {
	return (v << 8) | (v >> 8)
}

func nodeStateName(state uint8) string {
	switch state {
	case 0:
		return "init"
	case 1:
		return "ready"
	case 2:
		return "run"
	case 3:
		return "safe_stop"
	case 0xFF:
		return "reboot"
	default:
		return fmt.Sprintf("0x%02x", state)
	}
}

func chStateName(state uint8) string {
	switch state {
	case 0:
		return "disabled"
	case 1:
		return "enabled"
	case 2:
		return "loopback"
	default:
		return fmt.Sprintf("0x%02x", state)
	}
}

func buildCtrlFrame(dstMAC, srcMAC net.HardwareAddr, chID uint8, ctrlWord uint16, seq uint32, body []byte) []byte {
	payloadLen := ebCtrlLen + len(body)
	frameLen := ethHdrLen + ebL2HdrLen + payloadLen
	if frameLen < 60 {
		frameLen = 60
	}
	buf := make([]byte, frameLen)

	copy(buf[0:6], dstMAC)
	copy(buf[6:12], srcMAC)
	binary.BigEndian.PutUint16(buf[12:14], ethPEBCfg)

	buf[14] = chID
	buf[15] = 0
	binary.LittleEndian.PutUint16(buf[16:18], uint16(payloadLen))
	binary.LittleEndian.PutUint16(buf[18:20], 0)

	binary.LittleEndian.PutUint16(buf[20:22], ctrlWord)
	buf[22] = 0
	buf[23] = 0
	binary.LittleEndian.PutUint32(buf[24:28], seq)

	if len(body) > 0 {
		copy(buf[28:], body)
	}
	return buf
}

func parseNodeInfoBody(node *scanNode, body []byte) bool {
	if len(body) < 24 {
		return false
	}
	node.ProtoMajor = body[0]
	node.ProtoMinor = body[1]
	fwMajor := body[2]
	fwMinor := body[3]
	fwPatch := binary.LittleEndian.Uint16(body[4:6])
	boardLen := int(body[7])
	gitHash := binary.LittleEndian.Uint32(body[20:24])

	if gitHash != 0 {
		node.FWVer = fmt.Sprintf("%d.%d.%d+%08x", fwMajor, fwMinor, fwPatch, gitHash)
	} else {
		node.FWVer = fmt.Sprintf("%d.%d.%d", fwMajor, fwMinor, fwPatch)
	}
	if boardLen > 0 && 24+boardLen <= len(body) {
		node.Board = string(body[24 : 24+boardLen])
	}
	node.HasInfo = true
	return true
}

func parseDiscoverBody(node *scanNode, body []byte) bool {
	if len(body) < 4 {
		return false
	}
	chCount := int(body[0])
	node.NodeState = body[1]

	off := 4
	chs := make([]scanChannel, 0, chCount)
	for i := 0; i < chCount; i++ {
		if off+7 > len(body) {
			return false
		}
		chID := body[off]
		chState := body[off+1]
		nameLen := int(body[off+6])
		off += 7
		if off+nameLen > len(body) {
			return false
		}
		name := string(body[off : off+nameLen])
		off += nameLen
		chs = append(chs, scanChannel{
			ID:    chID,
			State: chState,
			Name:  name,
		})
	}
	node.Channels = chs
	node.HasDisc = true
	return true
}

func scanInterface(ifi *net.Interface, timeout time.Duration) ([]*scanNode, error) {
	if len(ifi.HardwareAddr) != 6 {
		return nil, fmt.Errorf("interface %s has invalid MAC %v", ifi.Name, ifi.HardwareAddr)
	}
	if ifi.Flags&net.FlagUp == 0 {
		return nil, fmt.Errorf("interface %s is down", ifi.Name)
	}

	protoBE := htons(ethPEBCfg)
	fd, err := syscall.Socket(syscall.AF_PACKET, syscall.SOCK_RAW, int(protoBE))
	if err != nil {
		return nil, fmt.Errorf("open raw socket (need root/CAP_NET_RAW): %w", err)
	}
	defer syscall.Close(fd)

	bindAddr := &syscall.SockaddrLinklayer{
		Protocol: protoBE,
		Ifindex:  ifi.Index,
	}
	if err := syscall.Bind(fd, bindAddr); err != nil {
		return nil, fmt.Errorf("bind %s: %w", ifi.Name, err)
	}

	txAddr := &syscall.SockaddrLinklayer{
		Protocol: protoBE,
		Ifindex:  ifi.Index,
		Halen:    6,
		Addr:     [8]byte{0xff, 0xff, 0xff, 0xff, 0xff, 0xff},
	}

	const (
		seqInfo     uint32 = 0x53430001
		seqDiscover uint32 = 0x53430002
	)

	infoFrame := buildCtrlFrame(broadcastMAC, ifi.HardwareAddr, ebChSystem, ebCtrlNodeInfo, seqInfo, nil)
	if err := syscall.Sendto(fd, infoFrame, 0, txAddr); err != nil {
		return nil, fmt.Errorf("send broadcast NODE_INFO: %w", err)
	}

	discFrame := buildCtrlFrame(broadcastMAC, ifi.HardwareAddr, ebChSystem, ebCtrlNodeDiscover, seqDiscover, nil)
	if err := syscall.Sendto(fd, discFrame, 0, txAddr); err != nil {
		return nil, fmt.Errorf("send broadcast NODE_DISCOVER: %w", err)
	}

	nodes := make(map[string]*scanNode)
	buf := make([]byte, 2048)
	deadline := time.Now().Add(timeout)

	for {
		rem := time.Until(deadline)
		if rem <= 0 {
			break
		}
		tv := syscall.NsecToTimeval(rem.Nanoseconds())
		if tv.Sec == 0 && tv.Usec == 0 {
			tv.Usec = 1000
		}
		if err := syscall.SetsockoptTimeval(fd, syscall.SOL_SOCKET, syscall.SO_RCVTIMEO, &tv); err != nil {
			return nil, fmt.Errorf("set SO_RCVTIMEO: %w", err)
		}

		n, from, err := syscall.Recvfrom(fd, buf, 0)
		if err != nil {
			if errors.Is(err, syscall.EINTR) {
				continue
			}
			if errors.Is(err, syscall.EAGAIN) || errors.Is(err, syscall.EWOULDBLOCK) {
				break
			}
			return nil, fmt.Errorf("recvfrom: %w", err)
		}
		if sll, ok := from.(*syscall.SockaddrLinklayer); ok && sll.Pkttype == syscall.PACKET_OUTGOING {
			continue
		}
		if n < ethHdrLen+ebL2HdrLen+ebCtrlLen {
			continue
		}

		ethType := binary.BigEndian.Uint16(buf[12:14])
		if ethType != ethPEBCfg {
			continue
		}
		srcMAC := make(net.HardwareAddr, 6)
		copy(srcMAC, buf[6:12])
		if bytes.Equal(srcMAC, ifi.HardwareAddr) {
			continue
		}

		chID := buf[14]
		payloadLen := int(binary.LittleEndian.Uint16(buf[16:18]))
		if chID != ebChSystem || payloadLen < ebCtrlLen || ethHdrLen+ebL2HdrLen+payloadLen > n {
			continue
		}

		ctrlWord := binary.LittleEndian.Uint16(buf[20:22])
		status := buf[22]
		seq := binary.LittleEndian.Uint32(buf[24:28])
		if (ctrlWord&ebCtrlRoleMask) != ebCtrlRoleAck || status != ebStatusOK {
			continue
		}

		body := buf[28 : ethHdrLen+ebL2HdrLen+payloadLen]
		baseCtrl := ctrlWord & 0x1FFF
		key := srcMAC.String()

		switch {
		case baseCtrl == ebCtrlNodeInfo && seq == seqInfo:
			node := nodes[key]
			if node == nil {
				node = &scanNode{MAC: srcMAC}
				nodes[key] = node
			}
			parseNodeInfoBody(node, body)
		case baseCtrl == ebCtrlNodeDiscover && seq == seqDiscover:
			node := nodes[key]
			if node == nil {
				node = &scanNode{MAC: srcMAC}
				nodes[key] = node
			}
			parseDiscoverBody(node, body)
		}
	}

	result := make([]*scanNode, 0, len(nodes))
	for _, node := range nodes {
		result = append(result, node)
	}
	sort.Slice(result, func(i, j int) bool {
		return result[i].MAC.String() < result[j].MAC.String()
	})
	return result, nil
}

func printScanNode(ifname string, node *scanNode) {
	state := "-"
	if node.HasDisc {
		state = nodeStateName(node.NodeState)
	}
	fw := "-"
	proto := "-"
	board := ""
	if node.HasInfo {
		fw = node.FWVer
		proto = fmt.Sprintf("%d.%d", node.ProtoMajor, node.ProtoMinor)
		if node.Board != "" {
			board = "  board=" + node.Board
		}
	}
	fmt.Printf("%s  dev=%s  state=%s  fw=%s  proto=%s%s\n",
		node.MAC, ifname, state, fw, proto, board)
	for _, ch := range node.Channels {
		fmt.Printf("  ch %-3d %-18s (%s)\n", ch.ID, ch.Name, chStateName(ch.State))
	}
}

func cmdScan(args []string) error {
	fs := flag.NewFlagSet("scan", flag.ContinueOnError)
	timeoutMS := fs.Uint("timeout", 500, "scan timeout in ms")
	autoAttach := fs.Bool("attach", false, "automatically attach discovered nodes")
	hbMS := fs.Uint("hb", 0, "heartbeat interval in ms (used with -attach)")
	if err := fs.Parse(args); err != nil {
		return err
	}
	if fs.NArg() != 1 {
		return errors.New("usage: ebctl scan [-timeout <ms>] [-attach] [-hb <ms>] <ethX>")
	}
	if *timeoutMS == 0 {
		*timeoutMS = 500
	}

	ifi, err := net.InterfaceByName(fs.Arg(0))
	if err != nil {
		return err
	}

	nodes, err := scanInterface(ifi, time.Duration(*timeoutMS)*time.Millisecond)
	if err != nil {
		return err
	}
	if len(nodes) == 0 {
		fmt.Printf("(no nodes found on %s)\n", ifi.Name)
		return nil
	}

	if !*autoAttach {
		for _, node := range nodes {
			printScanNode(ifi.Name, node)
		}
		return nil
	}

	c, err := dialEB()
	if err != nil {
		return err
	}
	defer c.Close()

	for _, node := range nodes {
		attached, err := ensureAttached(c, uint32(ifi.Index), node.MAC, uint32(*hbMS))
		if err != nil {
			return fmt.Errorf("attach %s: %w", node.MAC, err)
		}
		printNode(attached)
	}
	return nil
}
