/*
 * Copyright (c) 2026
 * SPDX-License-Identifier: Apache-2.0
 *
 * Working memory shared by every L2 container. Private to lib/containers.
 *
 * A container needs a payload-sized buffer or two to read, edit and write
 * back the blob it is working on (a root, a bucket, a leaf, an entry). Kept
 * per container, that RAM is paid once for every container linked in;
 * shared, it is paid once for the layer. Sharing is safe because of three
 * rules every container keeps:
 *
 *   1. The buffers hold nothing between calls. A public op may use them from
 *      entry to return, and must assume they are garbage on entry.
 *   2. A container never calls another container's op, or code outside
 *      blob_db that might, while it uses them. (No container calls back into
 *      its caller: neither shape has a callback iterate.)
 *   3. Calls are serialized: the single-threaded contract of every L2 API
 *      (shape_map.h, shape_seq.h, logring.h) covers the shared buffers too.
 *
 * blob_db's own buffers are separate, so a buffer here may be passed to any
 * blob_db call.
 */

#ifndef APP_LIB_CONTAINERS_SCRATCH_H_
#define APP_LIB_CONTAINERS_SCRATCH_H_

#include <stdint.h>

#include <zephyr/toolchain.h>

/* Two, because a two-level container works on a parent and a child at once
 * (kvhash: directory and bucket; seq: root and leaf). */
struct container_scratch {
	uint8_t a[CONFIG_BLOB_DB_MAX_PAYLOAD_LEN] __aligned(4);
	uint8_t b[CONFIG_BLOB_DB_MAX_PAYLOAD_LEN] __aligned(4);
};

extern struct container_scratch container_scratch;

#endif /* APP_LIB_CONTAINERS_SCRATCH_H_ */
