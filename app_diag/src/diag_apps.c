/*
 * Copyright (c) 2026
 * SPDX-License-Identifier: Apache-2.0
 *
 * `diag app`: the applications installed in a mounted store.
 *
 *   diag app list                 every application, from the root registry
 *   diag app show <app>           the L2 containers one application owns
 *   diag app delete <app> [yes]   those containers, the superblock and the
 *                                 registry entry, gone
 *
 * An application, here, is a registry entry whose root is a superblock in the
 * layout doc/application_model.md §2.1 recommends: diag_sb_decode() can list
 * the containers it owns without knowing whose it is. Anything else in the
 * registry (a kvdb instance, blobfs, a bare container) is named and left
 * alone.
 *
 * Deleting is the one thing in `diag` that writes, and it does not trust this
 * tool's copy of the formats to do it. The bytes of a root pick the library;
 * the library then has to accept the root as its own, and releases it with
 * its own destroy. All of an application is checked before any of it is
 * released.
 */

#include <errno.h>
#include <string.h>

#include <zephyr/shell/shell.h>
#include <zephyr/sys/byteorder.h>
#include <zephyr/sys/printk.h>
#include <zephyr/sys/util.h>

#include <app/lib/blob_db.h>
#include <app/lib/blob_db_inspect.h>
#include <app/lib/containers/kvhash.h>
#include <app/lib/containers/logring.h>
#include <app/lib/rootreg.h>

#include "diag.h"

/* The superblock being listed, shown or deleted. Not on the stack for its
 * size, nor in diag_buf, which every container looked at overwrites. */
static struct diag_sb g_app;

/* <app>: a FourCC with an optional instance (SENS, SENS/1, and 'SENS'/0x1 as
 * the listing prints it: the shell takes the quotes off), or the whole key as
 * one number. Four characters are always a FourCC. */
static int parse_key(const struct shell *sh, const char *s, uint64_t *key)
{
	const char *slash = strchr(s, '/');
	const size_t n = slash ? (size_t)(slash - s) : strlen(s);
	uint64_t instance = 0;

	if (n != 4 && !slash) {
		return diag_parse_u64(sh, s, key);
	}
	if (n != 4) {
		shell_error(sh, "not a registry key: %s", s);
		return -EINVAL;
	}
	if (slash && diag_parse_u64(sh, slash + 1, &instance) < 0) {
		return -EINVAL;
	}
	if (instance > UINT32_MAX) {
		shell_error(sh, "an instance has 32 bits: %s", slash + 1);
		return -EINVAL;
	}
	*key = ROOTREG_KEY(sys_get_be32((const uint8_t *)s), instance);
	return 0;
}

/* Read the superblock at @p id into g_app. -ENOTSUP: something else is there,
 * or a superblock longer than the buffer, which cannot be read whole. */
static int sb_load(uint64_t id)
{
	size_t size, n;
	int rc = diag_read_obj(id, &size, &n);

	if (rc < 0) {
		return rc;
	}
	return (n == size && diag_sb_decode(diag_buf, n, &g_app) == 0) ?
	       0 : -ENOTSUP;
}

static int registry_load(const struct shell *sh)
{
	struct blob_db_inspect_info in;
	int rc = diag_need_mount(sh, &in);

	if (rc < 0) {
		return rc;
	}
	rc = diag_hints_load();
	if (rc == -EINVAL) {
		shell_error(sh, "id 1 holds no root registry");
	} else if (rc < 0) {
		shell_error(sh, "root registry: %d", rc);
	}
	return rc;
}

/* The registry entry <app> names. */
static const struct diag_hint *app_find(const struct shell *sh,
					const char *name)
{
	uint64_t key;

	if (parse_key(sh, name, &key) < 0) {
		return NULL;
	}
	for (int i = 0; i < diag_hints.n && diag_hints.h[i].parent == 0; i++) {
		if (diag_hints.h[i].key == key) {
			return &diag_hints.h[i];
		}
	}
	shell_error(sh, "%s is not in the root registry; see `diag app list`",
		    name);
	return NULL;
}

/* ---- diag app list --------------------------------------------------- */

int diag_cmd_app_list(const struct shell *sh, size_t argc, char **argv)
{
	char key[DIAG_KEY_TEXT_MAX];
	int apps = 0, others = 0;

	ARG_UNUSED(argc);
	ARG_UNUSED(argv);

	int rc = registry_load(sh);

	if (rc < 0) {
		return rc;
	}
	for (int i = 0; i < diag_hints.n && diag_hints.h[i].parent == 0; i++) {
		if (sb_load(diag_hints.h[i].id) < 0) {
			others++;
			continue;
		}
		if (apps++ == 0) {
			shell_print(sh, "%-28s %-10s %-7s %s", "application",
				    "superblock", "version", "containers");
		}
		diag_key_text(diag_hints.h[i].key, key, sizeof(key));
		shell_print(sh, "%-28s %-10llu %-7llu %u%s", key,
			    (unsigned long long)diag_hints.h[i].id,
			    (unsigned long long)g_app.version, g_app.n_tables,
			    g_app.more ? "+" : "");
	}
	if (apps == 0) {
		shell_print(sh, "no application with the recommended "
			    "superblock");
	}
	if (others) {
		shell_print(sh, "");
		shell_print(sh, "registered, but not by the recommended "
			    "superblock:");
	}
	for (int i = 0; others && i < diag_hints.n &&
	     diag_hints.h[i].parent == 0; i++) {
		char prefix[DIAG_KEY_TEXT_MAX + 1];
		struct diag_class c;
		size_t size, n;

		if (sb_load(diag_hints.h[i].id) == 0) {
			continue;
		}
		diag_key_text(diag_hints.h[i].key, key, sizeof(key));
		snprintk(prefix, sizeof(prefix), "%-28s ", key);
		diag_print_obj(sh, prefix, diag_hints.h[i].id, &c, &size, &n);
	}
	if (diag_hints.more) {
		shell_warn(sh, "more references than CONFIG_APP_DIAG_HINTS_MAX "
			   "or CONFIG_APP_DIAG_TABLES_MAX: the list may be "
			   "incomplete");
	}
	return 0;
}

/* ---- diag app show --------------------------------------------------- */

/* The containers in g_app, one line each. */
static void print_containers(const struct shell *sh, const char *name,
			     uint64_t sb_id)
{
	shell_print(sh, "%s: superblock %llu, version %llu, %u container%s",
		    name, (unsigned long long)sb_id,
		    (unsigned long long)g_app.version, g_app.n_tables,
		    g_app.n_tables == 1 ? "" : "s");
	if (g_app.n_tables) {
		shell_print(sh, "%-7s %-9s %-7s %-6s %-8s %-19s %6s  %s",
			    "table", "class", "schema", "id", "type",
			    "variant", "len", "fields");
	}
	for (int i = 0; i < g_app.n_tables; i++) {
		const struct diag_sb_table *t = &g_app.t[i];
		struct diag_class c;
		char prefix[64];
		size_t size, n;

		snprintk(prefix, sizeof(prefix), "%-7llu %-9s %-7llu ",
			 (unsigned long long)t->id, diag_sb_class_name(t->cls),
			 (unsigned long long)t->schema);
		diag_print_obj(sh, prefix, t->root, &c, &size, &n);
	}
	if (g_app.more) {
		shell_print(sh, "(more tables than "
			    "CONFIG_APP_DIAG_TABLES_MAX)");
	}
}

/* Load the superblock <app> names into g_app, or say why not. */
static int app_load(const struct shell *sh, const struct diag_hint *app)
{
	const int rc = sb_load(app->id);
	struct diag_class c;
	size_t size, n;

	if (rc == -ENOENT) {
		return rc;   /* the caller's: not the same news to each */
	}
	if (rc == -ENOTSUP) {
		shell_error(sh, "not an application with the recommended "
			    "superblock:");
		diag_print_obj(sh, "  ", app->id, &c, &size, &n);
	} else if (rc < 0) {
		shell_error(sh, "superblock %llu: %d",
			    (unsigned long long)app->id, rc);
	}
	return rc;
}

int diag_cmd_app_show(const struct shell *sh, size_t argc, char **argv)
{
	char key[DIAG_KEY_TEXT_MAX];

	ARG_UNUSED(argc);

	int rc = registry_load(sh);

	if (rc < 0) {
		return rc;
	}
	const struct diag_hint *app = app_find(sh, argv[1]);

	if (!app) {
		return -ENOENT;
	}
	rc = app_load(sh, app);
	if (rc == -ENOENT) {
		shell_print(sh, "%llu is registered but not bound: a create or "
			    "a delete was interrupted",
			    (unsigned long long)app->id);
	}
	if (rc < 0) {
		return rc;
	}
	diag_key_text(app->key, key, sizeof(key));
	print_containers(sh, key, app->id);
	return 0;
}

/* ---- diag app delete ------------------------------------------------- */

#if defined(CONFIG_APP_DIAG_APP_DELETE)

/* logring reads an entry into a payload-sized buffer on the stack, and this
 * runs on the shell thread. */
BUILD_ASSERT(!IS_ENABLED(CONFIG_BLOB_CONTAINER_LOGRING) ||
	     CONFIG_SHELL_STACK_SIZE >= CONFIG_BLOB_DB_MAX_PAYLOAD_LEN + 8192,
	     "CONFIG_SHELL_STACK_SIZE too small to delete a logring");

/* What the check found at each table's root. */
static uint8_t g_kind[CONFIG_APP_DIAG_TABLES_MAX];   /* enum diag_container */

/* What reaches @p id from another registry entry, if anything does. */
static const struct diag_hint *foreign_ref(uint64_t id, uint64_t key)
{
	for (int i = 0; i < diag_hints.n; i++) {
		if (diag_hints.h[i].id == id && diag_hints.h[i].key != key) {
			return &diag_hints.h[i];
		}
	}
	return NULL;
}

static bool is_shared(const struct shell *sh, const char *what, uint64_t id,
		      uint64_t key)
{
	const struct diag_hint *h = foreign_ref(id, key);
	char text[DIAG_KEY_TEXT_MAX];

	if (!h) {
		return false;
	}
	diag_key_text(h->key, text, sizeof(text));
	shell_error(sh, "%s %llu also belongs to %s", what,
		    (unsigned long long)id, text);
	return true;
}

/*
 * Whether the container at @p root is one this build can release, asking its
 * library. Writes nothing. A root that is not bound is one an interrupted
 * delete has already released.
 */
static int container_check(const struct shell *sh, uint64_t root,
			   uint8_t *kind)
{
	struct diag_class c;
	size_t size, n;
	int rc = diag_read_obj(root, &size, &n);

	*kind = DIAG_C_NONE;
	if (rc == -ENOENT) {
		return 0;
	}
	if (rc < 0) {
		shell_error(sh, "container %llu: read: %d",
			    (unsigned long long)root, rc);
		return rc;
	}
	diag_classify(root, diag_buf, n, size, &c);
	*kind = diag_container(&c);

	if (*kind == DIAG_C_KVHASH) {
		struct map_info info;

		/* -ENOENT: its destroy has begun, and destroy resumes it. */
		rc = kvhash_map_ops.stat(root, &info);
		if (rc < 0 && rc != -ENOENT) {
			shell_error(sh, "container %llu: kvhash refuses it: %d",
				    (unsigned long long)root, rc);
			return rc;
		}
		return 0;
	}
	if (*kind == DIAG_C_LOGRING &&
	    IS_ENABLED(CONFIG_BLOB_CONTAINER_LOGRING)) {
		return 0;    /* opening one writes: see logs_check() */
	}
	shell_error(sh, "%llu is not a container this build can delete:",
		    (unsigned long long)root);
	diag_print_obj(sh, "  ", root, &c, &size, &n);
	return -ENOTSUP;
}

/* Every table in g_app is a container of this application's alone. */
static int tables_check(const struct shell *sh, uint64_t sb_id, uint64_t key)
{
	for (int i = 0; i < g_app.n_tables; i++) {
		const uint64_t root = g_app.t[i].root;

		if (root == 0 || root == BLOB_DB_ROOT_ID || root == sb_id) {
			shell_error(sh, "table %llu names id %llu",
				    (unsigned long long)g_app.t[i].id,
				    (unsigned long long)root);
			return -EINVAL;
		}
		for (int j = 0; j < i; j++) {
			if (g_app.t[j].root == root) {
				shell_error(sh, "tables %llu and %llu both "
					    "name id %llu",
					    (unsigned long long)g_app.t[j].id,
					    (unsigned long long)g_app.t[i].id,
					    (unsigned long long)root);
				return -EINVAL;
			}
		}
		if (is_shared(sh, "container", root, key)) {
			return -EBUSY;
		}

		int rc = container_check(sh, root, &g_kind[i]);

		if (rc < 0) {
			return rc;
		}
	}
	return 0;
}

/* logring has no read-only check: opening a log finishes an eviction that
 * was cut short. So this runs only once the delete is confirmed, and still
 * before anything is released. */
static int logs_check(const struct shell *sh)
{
#if defined(CONFIG_BLOB_CONTAINER_LOGRING)
	for (int i = 0; i < g_app.n_tables; i++) {
		logring_t log;

		if (g_kind[i] != DIAG_C_LOGRING) {
			continue;
		}
		int rc = logring_open(g_app.t[i].root, &log);

		if (rc < 0) {
			shell_error(sh, "container %llu: logring refuses it: "
				    "%d", (unsigned long long)g_app.t[i].root,
				    rc);
			return rc;
		}
	}
#endif
	return 0;
}

static int container_destroy(const struct shell *sh, uint8_t kind,
			     uint64_t root)
{
	int rc = 0;

	if (kind == DIAG_C_KVHASH) {
		rc = kvhash_map_ops.destroy(root);
#if defined(CONFIG_BLOB_CONTAINER_LOGRING)
	} else if (kind == DIAG_C_LOGRING) {
		logring_t log;

		/* logring_destroy() deletes the root before the entries, so
		 * power lost in between strands them all. logring_reset()
		 * releases them while the root still names the rest, and
		 * picks up where it was cut; it leaves destroy the root. */
		rc = logring_open(root, &log);
		if (rc == 0) {
			rc = logring_reset(&log);
			if (rc < 0) {
				shell_warn(sh, "log %llu: emptying it: %d; "
					   "some entries may be left",
					   (unsigned long long)root, rc);
			}
			rc = logring_destroy(&log);
		}
#endif
	}
	return rc == -ENOENT ? 0 : rc;
}

/*
 * The required tables first: the application has to know those, so it is
 * their absence it can notice if power is cut and it opens the store before
 * the delete is repeated. A class newer than this tool counts as required,
 * as it does everywhere.
 */
static int tables_destroy(const struct shell *sh)
{
	for (int pass = 0; pass < 2; pass++) {
		for (int i = 0; i < g_app.n_tables; i++) {
			const struct diag_sb_table *t = &g_app.t[i];
			const bool optional = t->cls == 1 || t->cls == 2;

			if (optional != (pass == 1)) {
				continue;
			}
			const int rc = container_destroy(sh, g_kind[i],
							 t->root);

			if (rc < 0) {
				shell_error(sh, "table %llu, container %llu: "
					    "%d", (unsigned long long)t->id,
					    (unsigned long long)t->root, rc);
				return rc;
			}
			shell_print(sh, "table %llu: container %llu %s",
				    (unsigned long long)t->id,
				    (unsigned long long)t->root,
				    g_kind[i] == DIAG_C_NONE ?
				    "was already gone" : "destroyed");
		}
	}
	return 0;
}

/*
 * The order is doc/application_model.md §2.4's: the containers while the
 * superblock names them, the superblock, the registry entry. Whatever is left
 * after a power cut is still named by the step before it, so the same command
 * finishes the job; an entry whose superblock is gone has only itself left.
 */
int diag_cmd_app_delete(const struct shell *sh, size_t argc, char **argv)
{
	const bool confirmed = argc > 2 && strcmp(argv[2], "yes") == 0;
	char name[DIAG_KEY_TEXT_MAX];
	uint64_t registered;

	if (argc > 2 && !confirmed) {
		shell_error(sh, "usage: diag app delete <app> [yes]");
		return -EINVAL;
	}
	int rc = registry_load(sh);

	if (rc < 0) {
		return rc;
	}
	const struct diag_hint *app = app_find(sh, argv[1]);

	if (!app) {
		return -ENOENT;
	}
	const uint64_t key = app->key, sb_id = app->id;

	diag_key_text(key, name, sizeof(name));

	/* The registry has to take the last step, so ask it first: it refuses
	 * an image with more roots than it was built for. */
	rc = rootreg_get(key, &registered);
	if (rc == 0 && registered != sb_id) {
		rc = -EIO;
	}
	if (rc < 0) {
		shell_error(sh, "the root registry cannot be changed: %d%s", rc,
			    rc == -EIO ? " (more roots than "
			    "CONFIG_ROOTREG_MAX_ROOTS?)" : "");
		return rc;
	}
	/* An application with more tables than fit, this one or another,
	 * could own a container that nothing below would know of. */
	if (diag_hints.more) {
		shell_error(sh, "cannot tell what each application owns; raise "
			    "CONFIG_APP_DIAG_HINTS_MAX or "
			    "CONFIG_APP_DIAG_TABLES_MAX");
		return -ENOBUFS;
	}
	if (sb_id <= BLOB_DB_ROOT_ID) {
		shell_error(sh, "registered at id %llu",
			    (unsigned long long)sb_id);
		return -EINVAL;
	}
	if (is_shared(sh, "superblock", sb_id, key)) {
		return -EBUSY;
	}

	rc = app_load(sh, app);
	if (rc < 0 && rc != -ENOENT) {
		return rc;
	}
	const bool bound = (rc == 0);

	if (bound) {
		print_containers(sh, name, sb_id);
		rc = tables_check(sh, sb_id, key);
		if (rc < 0) {
			shell_error(sh, "nothing deleted");
			return rc;
		}
	} else {
		shell_print(sh, "%s: superblock %llu is not bound; only the "
			    "registry entry is left", name,
			    (unsigned long long)sb_id);
	}
	if (!confirmed) {
		shell_print(sh, "nothing deleted; run `diag app delete %s yes` "
			    "to do it", argv[1]);
		return 0;
	}

	if (bound) {
		rc = logs_check(sh);
		if (rc < 0) {
			shell_error(sh, "nothing deleted");
			return rc;
		}
		rc = tables_destroy(sh);
		if (rc == 0) {
			rc = blob_db_delete(sb_id);
			if (rc < 0 && rc != -ENOENT) {
				shell_error(sh, "superblock %llu: %d",
					    (unsigned long long)sb_id, rc);
			} else {
				rc = 0;
			}
		}
	} else {
		rc = 0;
	}
	if (rc == 0) {
		rc = rootreg_unregister(key);
		if (rc < 0) {
			shell_error(sh, "registry entry: %d", rc);
		}
	}
	if (rc < 0) {
		shell_error(sh, "stopped part-way; run the command again to "
			    "finish");
		return rc;
	}
	shell_print(sh, "deleted %s", name);
	return 0;
}

#endif /* CONFIG_APP_DIAG_APP_DELETE */
