/*
 * Copyright (c) 2026
 * SPDX-License-Identifier: Apache-2.0
 */

#ifndef APP_LIB_CONTAINERS_SEQ_H_
#define APP_LIB_CONTAINERS_SEQ_H_

#include <stdbool.h>

#include <app/lib/containers/shape_seq.h>

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @brief seq's Sequence provider — the sparse indexed array.
 *
 * Bind this into an L3 interface or an application via its @ref seq_ops.
 * See doc/layers/l2_containers.md §4.1 for what it guarantees and costs, and
 * doc/impl/l2_seq.md for the on-flash layout.
 */
extern const struct seq_ops seq_array_ops;

#if defined(CONFIG_BLOB_CONTAINER_SEQ_TEST_HOOKS)
/**
 * @brief Cut power after this many flash writes (default -1: never).
 *
 * Test builds only. Counts every blob_db update and delete seq issues; when
 * it reaches 0, that write and every later one fail with -EINTR and do
 * nothing, as if power had gone. blob_db writes are atomic, so cutting
 * between writes reaches every state a real power loss can leave. A test then
 * sets it back to -1 and remounts.
 */
extern int seq_test_cut_after;

/**
 * @brief Set when a cut refused a write; the test clears it.
 *
 * An operation's return value cannot always say this: a tidy-up write after
 * the commit point swallows its error, so a cut there still returns 0.
 */
extern bool seq_test_cut_fired;
#endif

#ifdef __cplusplus
}
#endif

#endif /* APP_LIB_CONTAINERS_SEQ_H_ */
