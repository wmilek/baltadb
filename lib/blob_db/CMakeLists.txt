# Copyright (c) 2026
# SPDX-License-Identifier: Apache-2.0

zephyr_library_named(blob_db)
zephyr_library_sources(blob_db.c)
# Keying material for UBI and for CONFIG_BLOB_DB_PROTECT.
zephyr_library_sources_ifdef(CONFIG_BLOB_DB_KEYS               blob_db_protect.c)
# Protection under the published key stops no attacker: say so at build time.
if(CONFIG_BLOB_DB_PROTECTED AND CONFIG_BLOB_DB_KEY_BUILTIN)
  message(WARNING
    "blob_db: CONFIG_BLOB_DB_PROTECT_* is built with CONFIG_BLOB_DB_KEY_BUILTIN, "
    "a key published in the source. Stored data is not protected against an "
    "attacker who can read or write the flash. Set CONFIG_BLOB_DB_KEY_APP=y and "
    "define blob_db_ikm_key() before shipping.")
endif()
zephyr_library_sources_ifdef(CONFIG_BLOB_DB_SLOT_INDEX          blob_db_slot_index.c)
zephyr_library_sources_ifdef(CONFIG_BLOB_DB_BACKEND_FLASH_AREA blob_db_store_flash.c)
zephyr_library_sources_ifdef(CONFIG_BLOB_DB_BACKEND_UBI        blob_db_store_ubi.c)
# blob_db_maintain() on a work queue (<app/lib/blob_db.h>, blob_db_maint_start()).
zephyr_library_sources_ifdef(CONFIG_BLOB_DB_MAINT_WORK          blob_db_maint_work.c)
# Diagnostics outside the blob_db contract (<app/lib/blob_db_inspect.h>).
zephyr_library_sources_ifdef(CONFIG_BLOB_DB_INSPECT            blob_db_inspect.c)
zephyr_library_sources_ifdef(CONFIG_BLOB_DB_SHELL              blob_db_shell.c)
# blob_db export / import: the store as checksummed text lines.
zephyr_library_sources_ifdef(CONFIG_BLOB_DB_SHELL              blob_db_shell_xfer.c)
