/* SPDX-License-Identifier: GPL-2.0 */
#ifndef _EB_INTERNAL_H
#define _EB_INTERNAL_H

#include <linux/types.h>

#include "ethbridge_proto.h"

#define EB_DRV_NAME		"ethbridge"
#define EB_DRV_VERSION		"0.1.0"

/* eb_xfer.c */
int eb_xfer_status_to_errno(u8 status);

/* eb_genl.c */
int eb_genl_init(void);
void eb_genl_exit(void);

/* eb_tty.c */
int eb_tty_init(void);
void eb_tty_exit(void);

/* eb_can.c */
int eb_can_init(void);
void eb_can_exit(void);

/* eb_json.c */
int eb_json_fmt_rs485(char *buf, size_t len, u32 baud_rate, u8 data_bits,
		      const char *parity, u8 stop_bits);

#endif /* _EB_INTERNAL_H */
