// SPDX-License-Identifier: GPL-2.0
/* Copyright (C) 2026 Microchip Technology Inc. */

#include <linux/array_size.h>
#include <linux/debugfs.h>
#include <linux/device.h>
#include <linux/etherdevice.h>
#include <linux/export.h>
#include <linux/hex.h>
#include <linux/kstrtox.h>
#include <linux/seq_file.h>
#include <linux/string.h>
#include <linux/uaccess.h>

#include "mact_debugfs.h"

#define MCHP_MACT_CMD_MAX_LEN	128
#define MCHP_MACT_KEY_LEN	48
#define MCHP_MACT_RAW_COL_LEN	11

struct mchp_mact_dbg {
	void *priv;
	const struct mchp_mact_ops *ops;
};

static const char * const mchp_mact_type_names[] = {
	[MCHP_MACT_TYPE_NORMAL]	= "normal",
	[MCHP_MACT_TYPE_LOCKED]	= "locked",
	[MCHP_MACT_TYPE_MACV4]	= "macv4",
	[MCHP_MACT_TYPE_MACV6]	= "macv6",
};

static const char *mchp_mact_type_name(enum mchp_mact_type type)
{
	if ((unsigned int)type >= ARRAY_SIZE(mchp_mact_type_names))
		return "?";

	return mchp_mact_type_names[type];
}

static int mchp_mact_show_entry(void *data, const struct mchp_mact_entry *entry)
{
	struct seq_file *m = data;
	struct mchp_mact_dbg *dbg = m->private;
	int i;

	seq_printf(m, "%-4u %pM %4u %-6s %3u %3u", entry->vid, entry->mac,
		   entry->dest, mchp_mact_type_name(entry->type), entry->age,
		   entry->cpu_copy);

	for (i = 0; i < dbg->ops->n_raw; i++)
		seq_printf(m, " 0x%08x", entry->raw[i]);

	seq_putc(m, '\n');

	return 0;
}

static int mchp_mact_table_show(struct seq_file *m, void *unused)
{
	struct mchp_mact_dbg *dbg = m->private;
	int err;

	seq_printf(m, "VID  MAC               DEST TYPE   AGE CPU %s\n",
		   dbg->ops->raw_header);

	err = dbg->ops->walk(dbg->priv, mchp_mact_show_entry, m);
	if (err)
		seq_printf(m, "walk aborted: %d\n", err);

	return 0;
}

static int mchp_mact_table_open(struct inode *inode, struct file *file)
{
	struct mchp_mact_dbg *dbg = inode->i_private;
	size_t line, size;

	line = MCHP_MACT_KEY_LEN + dbg->ops->n_raw * MCHP_MACT_RAW_COL_LEN;
	size = strlen(dbg->ops->raw_header) + MCHP_MACT_KEY_LEN;
	size += (size_t)dbg->ops->max_entries * line;

	return single_open_size(file, mchp_mact_table_show, dbg, size);
}

static const struct file_operations mchp_mact_table_fops = {
	.owner = THIS_MODULE,
	.open = mchp_mact_table_open,
	.read = seq_read,
	.llseek = seq_lseek,
	.release = single_release,
};

static int mchp_mact_cmd_show(struct seq_file *m, void *unused)
{
	struct mchp_mact_dbg *dbg = m->private;
	int i;

	if (dbg->ops->learn)
		seq_puts(m,
			 "learn  mac=<addr> [vid=<n>] [dest=<n>] [type=<t>] [cpu_copy=<0|1>]\n");
	if (dbg->ops->forget)
		seq_puts(m, "forget mac=<addr> [vid=<n>] [type=<t>]\n");

	seq_printf(m, "\nvid   0..%u (default 0)\n", dbg->ops->max_vid);
	seq_printf(m, "dest  0..%u (default 0)\n", dbg->ops->max_dest);
	seq_puts(m, "type ");

	for (i = 0; i < ARRAY_SIZE(mchp_mact_type_names); i++)
		seq_printf(m, " %s", mchp_mact_type_names[i]);

	seq_printf(m, " (default %s)\n",
		   mchp_mact_type_names[MCHP_MACT_TYPE_NORMAL]);

	return 0;
}

static int mchp_mact_cmd_open(struct inode *inode, struct file *file)
{
	return single_open(file, mchp_mact_cmd_show, inode->i_private);
}

static int mchp_mact_parse_type(const char *val, enum mchp_mact_type *type)
{
	int i;

	for (i = 0; i < ARRAY_SIZE(mchp_mact_type_names); i++) {
		if (sysfs_streq(val, mchp_mact_type_names[i])) {
			*type = i;
			return 0;
		}
	}

	return -EINVAL;
}

static int mchp_mact_parse(struct mchp_mact_dbg *dbg, char *line,
			   struct mchp_mact_cmd *cmd)
{
	bool have_mac = false;
	char *tok;
	u32 val32;
	int err;

	while ((tok = strsep(&line, " \t\n")) != NULL) {
		char *val = strchr(tok, '=');

		if (!*tok)
			continue;
		if (!val)
			return -EINVAL;
		*val++ = '\0';

		if (!strcmp(tok, "mac")) {
			if (!mac_pton(val, cmd->mac))
				return -EINVAL;
			have_mac = true;
		} else if (!strcmp(tok, "vid")) {
			err = kstrtou32(val, 0, &val32);
			if (err)
				return err;
			if (val32 > dbg->ops->max_vid)
				return -ERANGE;
			cmd->vid = val32;
		} else if (!strcmp(tok, "dest")) {
			err = kstrtou32(val, 0, &val32);
			if (err)
				return err;
			if (val32 > dbg->ops->max_dest)
				return -ERANGE;
			cmd->dest = val32;
		} else if (!strcmp(tok, "type")) {
			err = mchp_mact_parse_type(val, &cmd->type);
			if (err)
				return err;
		} else if (!strcmp(tok, "cpu_copy")) {
			err = kstrtobool(val, &cmd->cpu_copy);
			if (err)
				return err;
		} else {
			return -EINVAL;
		}
	}

	return have_mac ? 0 : -EINVAL;
}

static ssize_t mchp_mact_cmd_write(struct file *file,
				   const char __user *user_buf,
				   size_t count, loff_t *ppos)
{
	struct seq_file *m = file->private_data;
	struct mchp_mact_dbg *dbg = m->private;
	struct mchp_mact_cmd cmd = {};
	char buf[MCHP_MACT_CMD_MAX_LEN];
	char *line, *op;
	int err;

	if (count >= sizeof(buf))
		return -E2BIG;

	if (copy_from_user(buf, user_buf, count))
		return -EFAULT;
	buf[count] = '\0';

	line = strim(buf);
	op = strsep(&line, " \t\n");
	if (!line)
		return -EINVAL;

	err = mchp_mact_parse(dbg, line, &cmd);
	if (err)
		return err;

	if (!strcmp(op, "learn")) {
		if (!dbg->ops->learn)
			return -EOPNOTSUPP;
		err = dbg->ops->learn(dbg->priv, &cmd);
	} else if (!strcmp(op, "forget")) {
		if (!dbg->ops->forget)
			return -EOPNOTSUPP;
		err = dbg->ops->forget(dbg->priv, &cmd);
	} else {
		return -EINVAL;
	}

	if (err)
		return err;

	return count;
}

static const struct file_operations mchp_mact_cmd_fops = {
	.owner = THIS_MODULE,
	.open = mchp_mact_cmd_open,
	.read = seq_read,
	.write = mchp_mact_cmd_write,
	.llseek = seq_lseek,
	.release = single_release,
};

int mchp_mact_debugfs_create(struct device *dev, struct dentry *parent,
			     void *priv, const struct mchp_mact_ops *ops)
{
	struct mchp_mact_dbg *dbg;
	struct dentry *dir;

	if (!ops->walk && !ops->learn && !ops->forget)
		return -EINVAL;

	if (ops->walk && (!ops->raw_header || !ops->max_entries || !ops->n_raw ||
			  ops->n_raw > MCHP_MACT_RAW_MAX))
		return -EINVAL;

	dbg = devm_kzalloc(dev, sizeof(*dbg), GFP_KERNEL);
	if (!dbg)
		return -ENOMEM;

	dbg->priv = priv;
	dbg->ops = ops;

	dir = debugfs_create_dir("mact", parent);

	if (ops->walk)
		debugfs_create_file("table", 0400, dir, dbg,
				    &mchp_mact_table_fops);

	if (ops->learn || ops->forget)
		debugfs_create_file("cmd", 0600, dir, dbg,
				    &mchp_mact_cmd_fops);

	return 0;
}
EXPORT_SYMBOL_GPL(mchp_mact_debugfs_create);
