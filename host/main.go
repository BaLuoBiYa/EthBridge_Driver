package main

import (
	"fmt"
	"os"
)

const version = "0.1.0"

func usage() {
	fmt.Fprintf(os.Stderr, `ebctl %s — EthBridge gateway control CLI

Usage:
  ebctl scan [-timeout <ms>] [-attach] [-hb <ms>] <ethX>
  ebctl attach [-hb <ms>] <ethX> <MAC>
  ebctl detach <MAC>
  ebctl ls
  ebctl apply <ethbridge.json>
  ebctl xfer [-timeout <ms>] [-retries <n>] [-no-ack] <MAC> <ch> <ctrl_hex> [json|hex]
  ebctl ota <MAC> <firmware.img>  (not implemented yet)
`, version)
}

func main() {
	if len(os.Args) < 2 {
		usage()
		os.Exit(2)
	}

	var err error
	switch os.Args[1] {
	case "scan":
		err = cmdScan(os.Args[2:])
	case "attach":
		err = cmdAttach(os.Args[2:])
	case "detach":
		err = cmdDetach(os.Args[2:])
	case "ls":
		err = cmdList(os.Args[2:])
	case "apply":
		err = cmdApply(os.Args[2:])
	case "ota":
		err = cmdOTA(os.Args[2:])
	case "xfer":
		err = cmdXfer(os.Args[2:])
	case "-h", "--help", "help":
		usage()
		return
	default:
		fmt.Fprintf(os.Stderr, "unknown command: %s\n", os.Args[1])
		usage()
		os.Exit(2)
	}

	if err != nil {
		fmt.Fprintf(os.Stderr, "ebctl %s: %v\n", os.Args[1], err)
		os.Exit(1)
	}
}
