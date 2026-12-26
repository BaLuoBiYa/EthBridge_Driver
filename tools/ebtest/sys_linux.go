//go:build linux

package main

import (
	"encoding/binary"
	"errors"
	"fmt"
	"net"
	"syscall"
	"time"
	"unsafe"
)

// Linux termios2 / RS-485 / TTY ioctl constants (identical on amd64 & arm64).
const (
	ioctlTCGETS2     = 0x802C542A
	ioctlTCSETS2     = 0x402C542B
	ioctlTCFLSH      = 0x540B
	ioctlTCSBRK      = 0x5409
	ioctlTIOCMGET    = 0x5415
	ioctlTIOCMBIS    = 0x5416
	ioctlTIOCMBIC    = 0x5417
	ioctlTIOCMSET    = 0x5418
	ioctlTIOCGSERIAL = 0x541E
	ioctlTIOCSSERIAL = 0x541F
	ioctlTIOCGRS485  = 0x542E
	ioctlTIOCSRS485  = 0x542F

	tcIFLUSH  = 0
	tcIOFLUSH = 2

	serRS485Enabled = 1 << 0

	tiocmDTR        = 0x002
	tiocmRTS        = 0x004
	asyncLowLatency = 1 << 13

	cFlagCS8    = 0x0030
	cFlagCREAD  = 0x0080
	cFlagCLOCAL = 0x0800
	cFlagPARENB = 0x0100
	cFlagPARODD = 0x0200
	cFlagCSTOPB = 0x0040
	cFlagCBAUD  = 0x100F
	cFlagBOTHER = 0x1000

	ccVTIME = 5
	ccVMIN  = 6
)

// termios2 matches Linux asm-generic/termbits.h struct termios2 (44 bytes).
type termios2 struct {
	Iflag  uint32
	Oflag  uint32
	Cflag  uint32
	Lflag  uint32
	Line   uint8
	Cc     [19]uint8
	Ispeed uint32
	Ospeed uint32
}

// serialRS485 matches Linux include/uapi/linux/serial.h struct serial_rs485 (32 bytes).
type serialRS485 struct {
	Flags                uint32
	DelayRtsBeforeSend   uint32
	DelayRtsAfterSend    uint32
	Padding              [5]uint32
}

// serialStruct matches Linux include/uapi/linux/serial.h struct serial_struct.
type serialStruct struct {
	Type          int32
	Line          int32
	Port          uint32
	Irq           int32
	Flags         int32
	XmitFifoSize  int32
	CustomDivisor int32
	BaudBase      int32
	CloseDelay    uint16
	IoType        uint8
	ReservedChar  [1]uint8
	Hub6          int32
	ClosingWait   uint16
	ClosingWait2  uint16
	IomemBase     uintptr
	IomemRegShift uint16
	PortHigh      uint32
	IomapBase     uintptr
}

// pollfd matches Linux struct pollfd.
type pollfd struct {
	Fd      int32
	Events  int16
	Revents int16
}

const (
	pollIN  = 0x0001
	pollOUT = 0x0004
)

func sysPoll(fds []pollfd, timeoutMs int) (int, error) {
	if len(fds) == 0 {
		return 0, nil
	}
	var deadline time.Time
	if timeoutMs >= 0 {
		deadline = time.Now().Add(time.Duration(timeoutMs) * time.Millisecond)
	}
	for {
		var ts syscall.Timespec
		var tsPtr uintptr
		if timeoutMs >= 0 {
			rem := time.Until(deadline)
			if rem <= 0 {
				return 0, nil
			}
			ts = syscall.NsecToTimespec(rem.Nanoseconds())
			tsPtr = uintptr(unsafe.Pointer(&ts))
		}
		// SYS_PPOLL exists on both amd64 (271) and arm64 (73).
		n, _, errno := syscall.Syscall6(
			syscall.SYS_PPOLL,
			uintptr(unsafe.Pointer(&fds[0])),
			uintptr(len(fds)),
			tsPtr,
			0,
			0,
			0,
		)
		if errno == syscall.EINTR {
			continue
		}
		if errno != 0 {
			return 0, errno
		}
		return int(n), nil
	}
}

func ioctlPtr(fd int, req uintptr, ptr unsafe.Pointer) error {
	_, _, errno := syscall.Syscall(syscall.SYS_IOCTL, uintptr(fd), req, uintptr(ptr))
	if errno != 0 {
		return errno
	}
	return nil
}

func ioctlInt(fd int, req uintptr, arg uintptr) error {
	_, _, errno := syscall.Syscall(syscall.SYS_IOCTL, uintptr(fd), req, arg)
	if errno != 0 {
		return errno
	}
	return nil
}

// openTTY opens a TTY in raw non-blocking mode and configures baud/parity via TCSETS2.
// parity: "none", "even", or "odd".
func openTTY(path string, baud uint32, parity string) (int, error) {
	fd, err := syscall.Open(path, syscall.O_RDWR|syscall.O_NOCTTY|syscall.O_NONBLOCK, 0)
	if err != nil {
		return -1, fmt.Errorf("open %s: %w", path, err)
	}
	if err := setTTYConfig(fd, baud, parity); err != nil {
		syscall.Close(fd)
		return -1, fmt.Errorf("configure %s: %w", path, err)
	}
	_ = ttyFlush(fd, tcIOFLUSH)
	return fd, nil
}

func setTTYConfig(fd int, baud uint32, parity string) error {
	var tio termios2
	if err := ioctlPtr(fd, ioctlTCGETS2, unsafe.Pointer(&tio)); err != nil {
		return fmt.Errorf("TCGETS2: %w", err)
	}
	tio.Iflag = 0
	tio.Oflag = 0
	tio.Lflag = 0
	tio.Cflag = cFlagCS8 | cFlagCREAD | cFlagCLOCAL
	switch parity {
	case "even":
		tio.Cflag |= cFlagPARENB
	case "odd":
		tio.Cflag |= cFlagPARENB | cFlagPARODD
	}
	tio.Cflag &^= cFlagCBAUD
	tio.Cflag |= cFlagBOTHER
	tio.Ispeed = baud
	tio.Ospeed = baud
	tio.Cc[ccVMIN] = 0
	tio.Cc[ccVTIME] = 0
	if err := ioctlPtr(fd, ioctlTCSETS2, unsafe.Pointer(&tio)); err != nil {
		return fmt.Errorf("TCSETS2(%d): %w", baud, err)
	}
	return nil
}

func ttyFlush(fd int, queue uintptr) error {
	return ioctlInt(fd, ioctlTCFLSH, queue)
}

func ttyDrain(fd int) error {
	return ioctlInt(fd, ioctlTCSBRK, 1)
}

func ttyGetRS485(fd int) (uint32, error) {
	var rs serialRS485
	if err := ioctlPtr(fd, ioctlTIOCGRS485, unsafe.Pointer(&rs)); err != nil {
		return 0, err
	}
	return rs.Flags, nil
}

func ttySetRS485(fd int, flags uint32) (uint32, error) {
	rs := serialRS485{Flags: flags}
	if err := ioctlPtr(fd, ioctlTIOCSRS485, unsafe.Pointer(&rs)); err != nil {
		return 0, err
	}
	return rs.Flags, nil
}

func ttyGetModem(fd int) (uint32, error) {
	var m uint32
	if err := ioctlPtr(fd, ioctlTIOCMGET, unsafe.Pointer(&m)); err != nil {
		return 0, err
	}
	return m, nil
}

func ttyBisModem(fd int, bits uint32) error {
	return ioctlPtr(fd, ioctlTIOCMBIS, unsafe.Pointer(&bits))
}

func ttyBicModem(fd int, bits uint32) error {
	return ioctlPtr(fd, ioctlTIOCMBIC, unsafe.Pointer(&bits))
}

func ttySetModem(fd int, bits uint32) error {
	return ioctlPtr(fd, ioctlTIOCMSET, unsafe.Pointer(&bits))
}

func ttyGetSerial(fd int) (serialStruct, error) {
	var ss serialStruct
	if err := ioctlPtr(fd, ioctlTIOCGSERIAL, unsafe.Pointer(&ss)); err != nil {
		return ss, err
	}
	return ss, nil
}

func ttySetSerial(fd int, ss serialStruct) error {
	return ioctlPtr(fd, ioctlTIOCSSERIAL, unsafe.Pointer(&ss))
}

func writeAllNonBlock(fd int, data []byte, timeout time.Duration) error {
	deadline := time.Now().Add(timeout)
	off := 0
	for off < len(data) {
		n, err := syscall.Write(fd, data[off:])
		if n > 0 {
			off += n
			continue
		}
		if err == syscall.EAGAIN || err == syscall.EWOULDBLOCK {
			rem := time.Until(deadline)
			if rem <= 0 {
				return errors.New("write timeout")
			}
			pfd := []pollfd{{Fd: int32(fd), Events: pollOUT}}
			if _, perr := sysPoll(pfd, int(rem.Milliseconds())+1); perr != nil {
				return perr
			}
			continue
		}
		if err != nil {
			return err
		}
	}
	return nil
}

// SocketCAN constants and structures.
const (
	afCAN          = 29
	canRAW         = 1
	solCANRaw      = 101
	canRawLoopback = 3
	canRawFDFrames = 5

	canMTU    = 16
	canFDMTU  = 72
	canFDBRS  = 0x01
)

type sockaddrCAN struct {
	Family  uint16
	Pad     uint16
	Ifindex int32
	RxID    uint32
	TxID    uint32
	Pad2    uint64
}

func openCANSocket(iface string, enableFD bool, disableLocalLoopback bool) (int, error) {
	ifi, err := net.InterfaceByName(iface)
	if err != nil {
		return -1, fmt.Errorf("interface %s: %w", iface, err)
	}
	fd, err := syscall.Socket(afCAN, syscall.SOCK_RAW|syscall.SOCK_NONBLOCK, canRAW)
	if err != nil {
		return -1, fmt.Errorf("socket(AF_CAN): %w", err)
	}
	if enableFD {
		if err := syscall.SetsockoptInt(fd, solCANRaw, canRawFDFrames, 1); err != nil {
			syscall.Close(fd)
			return -1, fmt.Errorf("CAN_RAW_FD_FRAMES: %w", err)
		}
	}
	if disableLocalLoopback {
		if err := syscall.SetsockoptInt(fd, solCANRaw, canRawLoopback, 0); err != nil {
			syscall.Close(fd)
			return -1, fmt.Errorf("CAN_RAW_LOOPBACK: %w", err)
		}
	}
	sa := sockaddrCAN{
		Family:  afCAN,
		Ifindex: int32(ifi.Index),
	}
	_, _, errno := syscall.Syscall(
		syscall.SYS_BIND,
		uintptr(fd),
		uintptr(unsafe.Pointer(&sa)),
		unsafe.Sizeof(sa),
	)
	if errno != 0 {
		syscall.Close(fd)
		return -1, fmt.Errorf("bind(%s): %w", iface, errno)
	}
	return fd, nil
}

func packClassicCAN(id uint32, data []byte) [canMTU]byte {
	var f [canMTU]byte
	binary.LittleEndian.PutUint32(f[0:4], id)
	n := len(data)
	if n > 8 {
		n = 8
	}
	f[4] = byte(n)
	copy(f[8:8+n], data[:n])
	return f
}

func packFDFrame(id uint32, flags byte, data []byte) [canFDMTU]byte {
	var f [canFDMTU]byte
	binary.LittleEndian.PutUint32(f[0:4], id)
	n := len(data)
	if n > 64 {
		n = 64
	}
	f[4] = byte(n)
	f[5] = flags
	copy(f[8:8+n], data[:n])
	return f
}

func drainCANSocket(fd int) {
	var buf [canFDMTU]byte
	for {
		_, err := syscall.Read(fd, buf[:])
		if err != nil {
			return
		}
	}
}
