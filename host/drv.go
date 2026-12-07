package main

import (
	"encoding/hex"
	"encoding/json"
	"errors"
	"flag"
	"fmt"
	"net"
	"os"
	"strconv"
	"strings"
	"unicode/utf8"

	"github.com/mdlayher/genetlink"
	"github.com/mdlayher/netlink"
)

// Generic Netlink constants mirrored from driver/include/uapi/linux/ethbridge.h.
const (
	ebGenlName    = "ethbridge"
	ebGenlVersion = 1

	ebCmdAttach = 1
	ebCmdDetach = 2
	ebCmdList   = 3
	ebCmdXfer   = 4

	ebAttrIfindex      = 1
	ebAttrMAC          = 2
	ebAttrHBIntervalMS = 3
	ebAttrLink         = 4
	ebAttrFWVer        = 5
	ebAttrRTTUS        = 6
	ebAttrChannels     = 7
	ebAttrChID         = 8
	ebAttrCtrl         = 9
	ebAttrBody         = 10
	ebAttrTimeoutMS    = 11
	ebAttrRetries      = 12
	ebAttrNoAck        = 13
	ebAttrStatus       = 14
	ebAttrRspBody      = 15

	ebChAttrID      = 1
	ebChAttrName    = 2
	ebChAttrDevName = 3

	ebChSystem        = 0xFF
	ebCtrlNodeState   = 0x1004
	ebCtrlNodeWdgSet  = 0x1005
	ebCtrlChStateSet  = 0x1101
	ebCtrlCfgSettingS = 0x1201

	ebStatusOK = 0x00
)

var errNotImplemented = errors.New("not implemented yet")

var ebStatusNames = [...]string{
	0x00: "STATUS_OK",
	0x01: "ERR_BAD_FRAME",
	0x02: "ERR_UNKNOWN_CH",
	0x03: "ERR_UNSUPPORTED",
	0x04: "ERR_INVALID_ARG",
	0x05: "ERR_BUSY_STATE",
	0x06: "ERR_HW_IO",
	0x07: "ERR_TIMEOUT",
	0x08: "ERR_VERIFY_FAIL",
}

func statusName(code uint8) string {
	if int(code) < len(ebStatusNames) && ebStatusNames[code] != "" {
		return ebStatusNames[code]
	}
	return fmt.Sprintf("UNKNOWN(0x%02x)", code)
}

type ChannelInfo struct {
	ID      uint8
	Name    string
	DevName string
}

type NodeInfo struct {
	Ifindex  uint32
	MAC      string
	Online   bool
	FWVer    string
	RTTUS    uint32
	Channels []ChannelInfo
}

type XferRequest struct {
	MAC       net.HardwareAddr
	ChID      uint8
	Ctrl      uint16
	Body      []byte
	TimeoutMS uint32
	Retries   uint8
	NoAck     bool
}

type XferResponse struct {
	Status  uint8
	RspBody []byte
}

type ebClient struct {
	conn   *genetlink.Conn
	family genetlink.Family
}

func dialEB() (*ebClient, error) {
	conn, err := genetlink.Dial(nil)
	if err != nil {
		return nil, fmt.Errorf("dial genetlink: %w", err)
	}

	family, err := conn.GetFamily(ebGenlName)
	if err != nil {
		conn.Close()
		if errors.Is(err, os.ErrNotExist) {
			return nil, fmt.Errorf("genetlink family %q not found (is ethbridge.ko loaded?)", ebGenlName)
		}
		return nil, err
	}
	return &ebClient{conn: conn, family: family}, nil
}

func (c *ebClient) Close() error {
	return c.conn.Close()
}

func (c *ebClient) Attach(ifindex uint32, mac net.HardwareAddr, hbIntervalMS uint32) (*NodeInfo, error) {
	ae := netlink.NewAttributeEncoder()
	ae.Uint32(ebAttrIfindex, ifindex)
	ae.Bytes(ebAttrMAC, mac)
	if hbIntervalMS > 0 {
		ae.Uint32(ebAttrHBIntervalMS, hbIntervalMS)
	}
	data, err := ae.Encode()
	if err != nil {
		return nil, err
	}

	msgs, err := c.conn.Execute(genetlink.Message{
		Header: genetlink.Header{Command: ebCmdAttach, Version: ebGenlVersion},
		Data:   data,
	}, c.family.ID, netlink.Request|netlink.Acknowledge)
	if err != nil {
		return nil, err
	}
	if len(msgs) == 0 {
		return nil, errors.New("empty reply from EB_CMD_ATTACH")
	}
	return decodeNodeInfo(msgs[0].Data)
}

func (c *ebClient) Detach(mac net.HardwareAddr) error {
	ae := netlink.NewAttributeEncoder()
	ae.Bytes(ebAttrMAC, mac)
	data, err := ae.Encode()
	if err != nil {
		return err
	}

	_, err = c.conn.Execute(genetlink.Message{
		Header: genetlink.Header{Command: ebCmdDetach, Version: ebGenlVersion},
		Data:   data,
	}, c.family.ID, netlink.Request|netlink.Acknowledge)
	return err
}

func (c *ebClient) List() ([]NodeInfo, error) {
	msgs, err := c.conn.Execute(genetlink.Message{
		Header: genetlink.Header{Command: ebCmdList, Version: ebGenlVersion},
	}, c.family.ID, netlink.Request|netlink.Dump)
	if err != nil {
		return nil, err
	}

	nodes := make([]NodeInfo, 0, len(msgs))
	for _, m := range msgs {
		node, err := decodeNodeInfo(m.Data)
		if err != nil {
			return nil, err
		}
		nodes = append(nodes, *node)
	}
	return nodes, nil
}

func (c *ebClient) Xfer(req XferRequest) (*XferResponse, error) {
	ae := netlink.NewAttributeEncoder()
	ae.Bytes(ebAttrMAC, req.MAC)
	ae.Uint8(ebAttrChID, req.ChID)
	ae.Uint16(ebAttrCtrl, req.Ctrl)
	if len(req.Body) > 0 {
		ae.Bytes(ebAttrBody, req.Body)
	}
	if req.TimeoutMS > 0 {
		ae.Uint32(ebAttrTimeoutMS, req.TimeoutMS)
	}
	if req.Retries > 0 {
		ae.Uint8(ebAttrRetries, req.Retries)
	}
	if req.NoAck {
		ae.Flag(ebAttrNoAck, true)
	}
	data, err := ae.Encode()
	if err != nil {
		return nil, err
	}

	msgs, err := c.conn.Execute(genetlink.Message{
		Header: genetlink.Header{Command: ebCmdXfer, Version: ebGenlVersion},
		Data:   data,
	}, c.family.ID, netlink.Request|netlink.Acknowledge)
	if err != nil {
		return nil, err
	}
	if len(msgs) == 0 {
		return nil, errors.New("empty reply from EB_CMD_XFER")
	}
	return decodeXferResponse(msgs[0].Data)
}

func decodeNodeInfo(b []byte) (*NodeInfo, error) {
	ad, err := netlink.NewAttributeDecoder(b)
	if err != nil {
		return nil, err
	}

	node := &NodeInfo{}
	for ad.Next() {
		switch ad.Type() {
		case ebAttrIfindex:
			node.Ifindex = ad.Uint32()
		case ebAttrMAC:
			node.MAC = net.HardwareAddr(ad.Bytes()).String()
		case ebAttrLink:
			node.Online = ad.Uint8() != 0
		case ebAttrFWVer:
			node.FWVer = ad.String()
		case ebAttrRTTUS:
			node.RTTUS = ad.Uint32()
		case ebAttrChannels:
			ad.Nested(func(nad *netlink.AttributeDecoder) error {
				for nad.Next() {
					var ch ChannelInfo
					nad.Nested(func(cad *netlink.AttributeDecoder) error {
						for cad.Next() {
							switch cad.Type() {
							case ebChAttrID:
								ch.ID = cad.Uint8()
							case ebChAttrName:
								ch.Name = cad.String()
							case ebChAttrDevName:
								ch.DevName = cad.String()
							}
						}
						return cad.Err()
					})
					node.Channels = append(node.Channels, ch)
				}
				return nad.Err()
			})
		}
	}
	return node, ad.Err()
}

func decodeXferResponse(b []byte) (*XferResponse, error) {
	ad, err := netlink.NewAttributeDecoder(b)
	if err != nil {
		return nil, err
	}

	rsp := &XferResponse{}
	for ad.Next() {
		switch ad.Type() {
		case ebAttrStatus:
			rsp.Status = ad.Uint8()
		case ebAttrRspBody:
			rsp.RspBody = ad.Bytes()
		}
	}
	return rsp, ad.Err()
}

func parseMAC(s string) (net.HardwareAddr, error) {
	mac, err := net.ParseMAC(s)
	if err != nil || len(mac) != 6 {
		return nil, fmt.Errorf("invalid MAC %q", s)
	}
	return mac, nil
}

func parseChannelID(s string) (uint8, error) {
	if s == "sys" || s == "system" {
		return ebChSystem, nil
	}
	n, err := strconv.ParseUint(s, 0, 8)
	if err != nil {
		return 0, fmt.Errorf("invalid channel %q", s)
	}
	return uint8(n), nil
}

func parseCtrlWord(s string) (uint16, error) {
	s = strings.TrimPrefix(strings.TrimPrefix(s, "0x"), "0X")
	n, err := strconv.ParseUint(s, 16, 16)
	if err != nil {
		return 0, fmt.Errorf("invalid ctrl_hex %q", s)
	}
	return uint16(n), nil
}

func parseXferBody(s string) ([]byte, error) {
	if s == "" {
		return nil, nil
	}
	if s[0] == '{' || s[0] == '[' {
		return []byte(s), nil
	}
	s = strings.TrimPrefix(strings.TrimPrefix(s, "0x"), "0X")
	return hex.DecodeString(s)
}

func printNode(node *NodeInfo) {
	dev := fmt.Sprintf("ifindex=%d", node.Ifindex)
	if ifi, err := net.InterfaceByIndex(int(node.Ifindex)); err == nil {
		dev = ifi.Name
	}
	link := "offline"
	if node.Online {
		link = "online"
	}
	fmt.Printf("%s  dev=%s  link=%s  fw=%s  rtt=%dus\n",
		node.MAC, dev, link, node.FWVer, node.RTTUS)
	for _, ch := range node.Channels {
		fmt.Printf("  ch %-3d %-18s -> %s\n", ch.ID, ch.Name, ch.DevName)
	}
}

func cmdAttach(args []string) error {
	fs := flag.NewFlagSet("attach", flag.ContinueOnError)
	hbMS := fs.Uint("hb", 0, "heartbeat interval in ms")
	if err := fs.Parse(args); err != nil {
		return err
	}
	if fs.NArg() != 2 {
		return errors.New("usage: ebctl attach [-hb <ms>] <ethX> <MAC>")
	}

	ifi, err := net.InterfaceByName(fs.Arg(0))
	if err != nil {
		return err
	}
	mac, err := parseMAC(fs.Arg(1))
	if err != nil {
		return err
	}

	c, err := dialEB()
	if err != nil {
		return err
	}
	defer c.Close()

	node, err := c.Attach(uint32(ifi.Index), mac, uint32(*hbMS))
	if err != nil {
		return err
	}
	printNode(node)
	return nil
}

func cmdDetach(args []string) error {
	if len(args) != 1 {
		return errors.New("usage: ebctl detach <MAC>")
	}
	mac, err := parseMAC(args[0])
	if err != nil {
		return err
	}

	c, err := dialEB()
	if err != nil {
		return err
	}
	defer c.Close()

	if err := c.Detach(mac); err != nil {
		return err
	}
	fmt.Printf("detached %s\n", mac)
	return nil
}

func cmdList(args []string) error {
	if len(args) != 0 {
		return errors.New("usage: ebctl ls")
	}

	c, err := dialEB()
	if err != nil {
		return err
	}
	defer c.Close()

	nodes, err := c.List()
	if err != nil {
		return err
	}
	if len(nodes) == 0 {
		fmt.Println("(no attached nodes)")
		return nil
	}
	for i := range nodes {
		printNode(&nodes[i])
	}
	return nil
}

func cmdXfer(args []string) error {
	fs := flag.NewFlagSet("xfer", flag.ContinueOnError)
	timeoutMS := fs.Uint("timeout", 0, "timeout in ms")
	retries := fs.Uint("retries", 0, "retry count")
	noAck := fs.Bool("no-ack", false, "fire-and-forget")
	if err := fs.Parse(args); err != nil {
		return err
	}
	if fs.NArg() < 3 || fs.NArg() > 4 {
		return errors.New("usage: ebctl xfer [-timeout <ms>] [-retries <n>] [-no-ack] <MAC> <ch> <ctrl_hex> [json|hex]")
	}

	mac, err := parseMAC(fs.Arg(0))
	if err != nil {
		return err
	}
	chID, err := parseChannelID(fs.Arg(1))
	if err != nil {
		return err
	}
	ctrl, err := parseCtrlWord(fs.Arg(2))
	if err != nil {
		return err
	}

	var body []byte
	if fs.NArg() == 4 {
		body, err = parseXferBody(fs.Arg(3))
		if err != nil {
			return err
		}
	}

	c, err := dialEB()
	if err != nil {
		return err
	}
	defer c.Close()

	rsp, err := c.Xfer(XferRequest{
		MAC:       mac,
		ChID:      chID,
		Ctrl:      ctrl,
		Body:      body,
		TimeoutMS: uint32(*timeoutMS),
		Retries:   uint8(*retries),
		NoAck:     *noAck,
	})
	if err != nil {
		return err
	}

	fmt.Printf("status: 0x%02x (%s)\n", rsp.Status, statusName(rsp.Status))
	if len(rsp.RspBody) > 0 {
		if json.Valid(rsp.RspBody) || (rsp.Status != ebStatusOK && utf8.Valid(rsp.RspBody)) {
			fmt.Println(string(rsp.RspBody))
		} else {
			fmt.Println(hex.EncodeToString(rsp.RspBody))
		}
	}
	if rsp.Status != ebStatusOK {
		return fmt.Errorf("NACK 0x%02x (%s)", rsp.Status, statusName(rsp.Status))
	}
	return nil
}
