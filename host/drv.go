package main

import "errors"

// Generic Netlink constants mirrored from driver/include/uapi/linux/ethbridge.h.
const (
	ebGenlName    = "ethbridge"
	ebGenlVersion = 1

	ebCmdAttach = 1
	ebCmdDetach = 2
	ebCmdList   = 3
	ebCmdXfer   = 4
)

var errNotImplemented = errors.New("not implemented yet")

func cmdAttach(args []string) error {
	return errNotImplemented
}

func cmdDetach(args []string) error {
	return errNotImplemented
}

func cmdList(args []string) error {
	return errNotImplemented
}

func cmdXfer(args []string) error {
	return errNotImplemented
}
