/*
 * Copyright (c) 2026
 * SPDX-License-Identifier: Apache-2.0
 *
 * Helpers shared by the L2 containers for the blobs they own. See
 * container_part.h.
 */

#include "container_part.h"

#if defined(CONFIG_BLOB_CONTAINERS_TEST_HOOKS)
int container_test_cut_after = -1;
bool container_test_cut_fired;

static int power_cut(void)
{
	if (container_test_cut_after < 0) {
		return 0;
	}
	if (container_test_cut_after == 0) {
		container_test_cut_fired = true;
		return -EINTR; /* power is off: this and every later write */
	}
	container_test_cut_after--;
	return 0;
}

int cpart_update(uint64_t id, const void *payload, size_t len)
{
	int rc = power_cut();

	return rc != 0 ? rc : blob_db_update(id, payload, len);
}

int cpart_delete(uint64_t id)
{
	int rc = power_cut();

	return rc != 0 ? rc : blob_db_delete(id);
}
#endif

int cpart_release(uint64_t id)
{
	int rc = cpart_delete(id);

	return rc == -ENOENT ? 0 : rc;
}

int cpart_read(uint64_t id, void *out, size_t out_sz, size_t *out_len)
{
	size_t got = 0;
	int rc = out_sz == 0 ? -ENOMEM : blob_db_get(id, out, out_sz, &got);

	if (rc == -ENOMEM) {
		/* blob_db_get does not report the length on -ENOMEM; ask. */
		rc = blob_db_size(id, &got);
		if (rc == 0 && got > out_sz) {
			rc = -ENOMEM;
		}
	}
	if (out_len != NULL && (rc == 0 || rc == -ENOMEM)) {
		*out_len = got;
	}
	return rc;
}
