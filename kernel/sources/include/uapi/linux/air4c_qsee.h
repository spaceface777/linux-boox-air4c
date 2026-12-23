/* SPDX-License-Identifier: GPL-2.0-only WITH Linux-syscall-note */
#ifndef _UAPI_LINUX_AIR4C_QSEE_H
#define _UAPI_LINUX_AIR4C_QSEE_H

#include <linux/ioctl.h>
#include <linux/types.h>

struct air4c_qsee_load {
	char name[32];
	__u32 app_id;		/* out */
};

struct air4c_qsee_listener {
	__u32 id;
	__u32 size;
};

/*
 * SEND passes buf/len/cap, RESUME passes lbuf/llen/lstatus. On return,
 * state 0: the app finished, buf holds the answer. State 1: the app wants
 * a file operation, lbuf holds the request; answer it with RESUME.
 */
struct air4c_qsee_call {
	__u64 buf;
	__u32 len;
	__u32 cap;
	__u64 lbuf;
	__u32 lcap;
	__u32 llen;
	__u32 lstatus;
	__u32 state;
	__u32 lid;
	__u32 result;
};

struct air4c_qsee_wait {
	__u32 timeout_ms;
	__u32 count;
};

#define AIR4C_QSEE_LOAD		_IOWR(0xA4, 1, struct air4c_qsee_load)
#define AIR4C_QSEE_LISTEN	_IOW(0xA4, 2, struct air4c_qsee_listener)
#define AIR4C_QSEE_SEND		_IOWR(0xA4, 3, struct air4c_qsee_call)
#define AIR4C_QSEE_RESUME	_IOWR(0xA4, 4, struct air4c_qsee_call)
#define AIR4C_QSEE_IRQ_ARM	_IO(0xA4, 5)
#define AIR4C_QSEE_IRQ_WAIT	_IOWR(0xA4, 6, struct air4c_qsee_wait)
#define AIR4C_QSEE_IRQ_KICK	_IO(0xA4, 7)

#endif
