/*
 * Copyright (c) 2026
 * SPDX-License-Identifier: Apache-2.0
 *
 * The one copy of the L2 containers' working memory. Rules of use:
 * container_scratch.h.
 */

#include "container_scratch.h"

/* Word-aligned like blob_db's own buffers. */
struct container_scratch container_scratch;
