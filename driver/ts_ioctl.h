/* SPDX-License-Identifier: BSD-2-Clause */
/*
 * What programs ask of the driver, through /dev/tensor_search0 and so on.
 * lib/tensor_search.c is the only intended user; programs use api/tensor_search.h.
 *
 * COPY and SEARCH return at once with a number, seq. Work in one stream runs in order.
 * WAIT returns when the work with that number, and all before it, is over.
 */
#ifndef TS_IOCTL_H
#define TS_IOCTL_H
#include <linux/ioctl.h>
#include <linux/types.h>

struct ts_ioctl_info {
	__u32 interface_version;	/* major << 16 | minor, of the card */
	__u32 search_units;
	__u32 multipliers;
	__u32 max_k;
	__u64 memory_bytes;
	__u64 window_bytes;		/* card memory that other devices can reach */
	__u32 tile_buffer_bytes;
	__u32 direct_copy;		/* 1 if COPY takes a dma-buf */
	__u32 max_row_bytes;		/* the longest row of a SEARCH */
	__u32 pad;
};

struct ts_ioctl_memory {
	__u64 bytes;
	__u64 address;			/* on the card */
};

struct ts_ioctl_export {
	__u64 address;
	__u64 bytes;
	__s32 fd;			/* returned: a dma-buf */
	__u32 pad;
};

struct ts_ioctl_stream {
	__u32 stream;
	__u32 pad;
};

enum { TS_SIDE_HOST = 0, TS_SIDE_CARD = 1, TS_SIDE_DMABUF = 2 };

struct ts_side {
	__u32 space;
	__s32 fd;			/* TS_SIDE_DMABUF only */
	__u64 address;			/* pointer, card address, or offset in the dma-buf */
};

#define TS_COPY_MAX_BYTES (4u << 20)

struct ts_ioctl_copy {
	__u32 stream;
	__u32 pad;
	struct ts_side to, from;
	__u64 bytes;			/* 1 to TS_COPY_MAX_BYTES */
	__u64 seq;			/* returned */
};

/* The fields of a SEARCH in card/command.h. All addresses are on the card. */
struct ts_ioctl_search {
	__u32 stream;
	__u32 k;
	__u32 segment_count;
	__u32 query_count;
	__u64 row_bytes;
	__u64 target, source, segments, query_rows, allowed;
	__u64 seq;			/* returned */
};

/* Why work failed: a number from error_code_e in card/registers.rdl, or this one. */
#define TS_WORK_CARD_GONE 255

struct ts_ioctl_wait {
	__u32 stream;
	__u32 error;			/* returned: 0, or why this or earlier work failed */
	__u64 seq;
	__s64 timeout_ms;		/* negative waits for ever; else -ETIME when it is over */
};

#define TS_IOCTL_INFO		_IOR('T', 0x80, struct ts_ioctl_info)
#define TS_IOCTL_ALLOC		_IOWR('T', 0x81, struct ts_ioctl_memory)
#define TS_IOCTL_FREE		_IOW('T', 0x82, struct ts_ioctl_memory)
#define TS_IOCTL_EXPORT		_IOWR('T', 0x83, struct ts_ioctl_export)
#define TS_IOCTL_STREAM_CREATE	_IOR('T', 0x84, struct ts_ioctl_stream)
#define TS_IOCTL_STREAM_DESTROY	_IOW('T', 0x85, struct ts_ioctl_stream)
#define TS_IOCTL_COPY		_IOWR('T', 0x86, struct ts_ioctl_copy)
#define TS_IOCTL_SEARCH		_IOWR('T', 0x87, struct ts_ioctl_search)
#define TS_IOCTL_WAIT		_IOWR('T', 0x88, struct ts_ioctl_wait)

#endif
