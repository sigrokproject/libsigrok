/* SPDX-License-Identifier: GPL-3.0-only */
#ifndef DLA_DRAIN_POLICY_H
#define DLA_DRAIN_POLICY_H
#include <stdint.h>

/* Quietness is a bounded host observation, not a device-ready ACK.
 * The reader maps success/timeouts to zero, other errors to negative.
 * Partial timeout payloads must reset the consecutive-empty-read count. */
struct dla_drain_result {
	uint64_t bytes;
	unsigned int empty_reads;
	int read_error;
};

static inline int dla_drain_endpoint(void *opaque, uint8_t *buffer, int capacity,
	uint64_t byte_limit, int64_t deadline, unsigned int required_empty,
	int (*read)(void *, uint8_t *, int, int *), int64_t (*now)(void *),
	struct dla_drain_result *result)
{
	int count, length, ret;
	result->bytes = 0;
	result->empty_reads = 0;
	result->read_error = 0;
	while (result->bytes < byte_limit && now(opaque) < deadline) {
		length = byte_limit - result->bytes < (uint64_t)capacity ?
			(int)(byte_limit - result->bytes) : capacity;
		count = 0;
		ret = read(opaque, buffer, length, &count);
		if (ret < 0 || count < 0 || count > length) {
			result->read_error = ret < 0 ? ret : -1;
			return -1;
		}
		if (count) {
			result->bytes += count;
			result->empty_reads = 0;
		} else if (++result->empty_reads >= required_empty) {
			return 0;
		}
	}
	return -1;
}
#endif
