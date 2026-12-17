/*
 * Copyright (C) 2025 Red Hat, Inc. All rights reserved.
 *
 * This file is part of LVM2.
 *
 * This copyrighted material is made available to anyone wishing to use,
 * modify, copy, or redistribute it subject to the terms and conditions
 * of the GNU Lesser General Public License v.2.1.
 *
 * You should have received a copy of the GNU Lesser General Public License
 * along with this program; if not, write to the Free Software Foundation,
 * Inc., 51 Franklin Street, Fifth Floor, Boston, MA 02110-1301 USA
 */

#include "base/memory/zalloc.h"
#include "lib/misc/lib.h"
#include "lib/commands/toolcontext.h"
#include "lib/device/dev-type.h"
#include "lib/device/persist.h"
#include "lib/config/config.h"
#include "lib/locking/lvmlockd.h"
#include "lib/misc/lvm-exec.h"
#include "lib/mm/xlate.h"
#include "lib/metadata/metadata-exported.h"

#include <unistd.h>
#include <fcntl.h>
#include <stdio.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>
#include <errno.h>
#include <dirent.h>
#include <sys/ioctl.h>
#include <scsi/sg.h>

#define SCSI_PR_BUF_SIZE 8192 /* space for 1024 keys */

/* key format is 0x100000YYYYYYXXXX where XXXX=host_id, YYYYYY=generation */
#define PR_KEY_HOST_ID(k)    ((int)((k) & 0xFFFF))
#define PR_KEY_GEN(k)         ((uint32_t)(((k) & 0xFFFFFF0000) >> 16))
/* identifies a key using the lvm format above, and not an arbitrary key */
#define PR_KEY_IS_LVM(k)      (((uint64_t)(k) >> 48) == 0x1000)

#define PRIN_CMD 0x5e
#define PRIN_CMDLEN 10
#define PRIN_RKEY 0x00 /* READ KEYS */
#define PRIN_RRES 0x01 /* READ RESERVATION */
#define READKEYS_RESPONSE_SIZE 8 + SCSI_PR_BUF_SIZE /* 4 byte pr_gen + 4 byte add_len + 1024 * 8 byte keys */
#define READRES_RESPONSE_SIZE 24

static int _get_our_key(struct cmd_context *cmd, struct volume_group *vg,
			char *local_key, int local_host_id,
			char *ret_key_buf, uint64_t *ret_key_val);

int setpersist_arg_flags(const char *str, uint32_t *flags)
{
	char buf[PATH_MAX];
	char *argv[MAX_SETPR_ARGS];
	int argc;
	int i;

	*flags = 0;

	if (!str)
		return 0;

	dm_strncpy(buf, str, sizeof(buf));

	split_line(buf, &argc, argv, MAX_SETPR_ARGS, ',');

	for (i = 0; i < argc; i++) {
		if (!strcmp(argv[i], "y"))
			*flags |= SETPR_Y;
		else if (!strcmp(argv[i], "n"))
			*flags |= SETPR_N;
		else if (!strcmp(argv[i], "require"))
			*flags |= SETPR_REQUIRE;
		else if (!strcmp(argv[i], "norequire"))
			*flags |= SETPR_NOREQUIRE;
		else if (!strcmp(argv[i], "autostart"))
			*flags |= SETPR_AUTOSTART;
		else if (!strcmp(argv[i], "noautostart"))
			*flags |= SETPR_NOAUTOSTART;
		else if (!strcmp(argv[i], "ptpl"))
			*flags |= SETPR_PTPL;
		else if (!strcmp(argv[i], "noptpl"))
			*flags |= SETPR_NOPTPL;
		else {
			log_error("Unknown setpersist option value: %s.", argv[i]);
			return 0;
		}
	}

	if (((*flags & SETPR_Y) && (*flags & SETPR_N)) ||
	    ((*flags & SETPR_REQUIRE) && (*flags & SETPR_NOREQUIRE)) ||
	    ((*flags & SETPR_AUTOSTART) && (*flags & SETPR_NOAUTOSTART)) ||
	    ((*flags & SETPR_PTPL) && (*flags & SETPR_NOPTPL))) {
		log_error("Invalid setpersist option combination: %s.", str);
		return 0;
	}

	return 1;
}

/*
 * Validate a config array setting that holds a single string value from
 * the NULL-terminated set of valid values, and return the value.
 * Returns NULL on error.
 */
static const char *_config_str_single(struct cmd_context *cmd, int cfg_id,
				      const char *setting_name, const char **valid)
{
	const struct dm_config_node *cn;
	const struct dm_config_value *cv;
	const char *str = NULL;
	int seen = 0;
	int i;

	if (!(cn = find_config_tree_array(cmd, cfg_id, NULL))) {
		log_error("Invalid %s value (empty).", setting_name);
		return NULL;
	}

	for (cv = cn->v; cv; cv = cv->next) {
		if (cv->type == DM_CFG_EMPTY_ARRAY) {
			log_error("Invalid %s value (empty).", setting_name);
			return NULL;
		}

		if (cv->type != DM_CFG_STRING) {
			log_error("Invalid %s value: string expected.", setting_name);
			return NULL;
		}

		str = cv->v.str;

		if (!str || !*str) {
			log_error("Invalid %s value (empty).", setting_name);
			return NULL;
		}

		for (i = 0; valid[i]; i++) {
			if (!strcmp(str, valid[i]))
				break;
		}

		if (!valid[i]) {
			log_error("Unknown %s value: %s.", setting_name, str);
			return NULL;
		}

		if (seen) {
			log_error("Invalid %s value: \"%s\" conflicts with an earlier setting.",
				  setting_name, str);
			return NULL;
		}

		seen = 1;
	}

	if (!seen) {
		log_error("Invalid %s value (empty).", setting_name);
		return NULL;
	}

	return str;
}

/*
 * Parse the lvm.conf global/persistent_reservations value (a string
 * list in which a single value is currently used): auto (the
 * default), full or none.
 * Returns PR_POLICY_*, or -1 on error.
 */

int persist_policy_get(struct cmd_context *cmd)
{
	static const char *valid[] = { "auto", "full", "none", NULL };
	const char *str;

	if (!(str = _config_str_single(cmd, global_persistent_reservations_CFG,
				       "persistent_reservations", valid)))
		return -1;

	if (!strcmp(str, "full"))
		return PR_POLICY_FULL;

	if (!strcmp(str, "none"))
		return PR_POLICY_NONE;

	return PR_POLICY_AUTO;
}

/*
 * Parse the lvm.conf global/lvmlockd_global value (a string list) into
 * the lvmlockd global mode: LOCKD_GLOBAL_MODE_1/2 when a mode is set
 * explicitly, 0 for global_mode_auto (the default.)  Returns -1 on error.
 *
 * The list currently holds a single value, the global mode; future
 * settings may be added as additional list elements.  A global mode
 * value may appear only once.
 */

int lockd_global_mode_parse(struct cmd_context *cmd)
{
	static const char *valid[] = { "global_mode_1", "global_mode_2", "global_mode_auto", NULL };
	const char *str;

	if (!(str = _config_str_single(cmd, global_lvmlockd_global_CFG,
				       "global/lvmlockd_global", valid)))
		return -1;

	if (!strcmp(str, "global_mode_1"))
		return LOCKD_GLOBAL_MODE_1;

	if (!strcmp(str, "global_mode_2"))
		return LOCKD_GLOBAL_MODE_2;

	/* global_mode_auto */
	return 0;
}

/* PR is not permitted on this host (persistent_reservations=none). */

static int _persist_policy_none(struct cmd_context *cmd)
{
	if (persist_policy_get(cmd) == PR_POLICY_NONE) {
		log_error("Persistent reservations are not permitted on this host (persistent_reservations=none).");
		return 1;
	}

	return 0;
}

int dev_allow_pr(struct cmd_context *cmd, struct device *dev)
{
	if (dm_list_empty(&dev->aliases))
		return 0;

	if (dev_is_scsi(cmd, dev))
		return 1;

	if (dev_is_mpath(cmd, dev))
		return 1;

#ifdef NVME_SUPPORT
	if (dev_is_nvme(dev))
		return 1;
#endif
	return 0;
}

static int _prtype_from_scsi(uint8_t scsi_type)
{
	switch (scsi_type) {
	case 1:
		return PR_TYPE_WE;
	case 3:
		return PR_TYPE_EA;
	case 5:
		return PR_TYPE_WERO;
	case 6:
		return PR_TYPE_EARO;
	case 7:
		return PR_TYPE_WEAR;
	case 8:
		return PR_TYPE_EAAR;
	default:
		return -1;
	};
}

static const char *_prtype_to_str(int prtype)
{
	switch (prtype) {
	case PR_TYPE_WE:
		return PR_STR_WE;
	case PR_TYPE_EA:
		return PR_STR_EA;
	case PR_TYPE_WERO:
		return PR_STR_WERO;
	case PR_TYPE_EARO:
		return PR_STR_EARO;
	case PR_TYPE_WEAR:
		return PR_STR_WEAR;
	case PR_TYPE_EAAR:
		return PR_STR_EAAR;
	default:
		return "unknown";
	};
}

/* copied from multipath */
static int _parse_prkey(const char *ptr, uint64_t *prkey)
{
	if (!ptr)
		return_0;
	if (*ptr == '0')
		ptr++;
	if (*ptr == 'x' || *ptr == 'X')
		ptr++;
	if (*ptr == '\0' || strlen(ptr) > 16)
		return_0;
	if (strlen(ptr) != strspn(ptr, "0123456789aAbBcCdDeEfF"))
		return_0;
	if (sscanf(ptr, "%" SCNx64 "", prkey) != 1)
		return_0;
	return 1;
}

/*
 * If there was previously a different VG with the same name (and unknown vgid),
 * remove the key file that it used.
 */
void persist_key_file_remove_name(struct cmd_context *cmd, const char *vg_name)
{
	DIR *dir;
	struct dirent *de;
	char path[PATH_MAX] = { 0 };
	char name[PATH_MAX] = { 0 };
	size_t namelen;

	if (dm_snprintf(name, sizeof(name), "persist_key_%s", vg_name) < 0)
		return;
	namelen = strlen(name);

	if (!(dir = opendir("/var/lib/lvm")))
		return;

	while ((de = readdir(dir))) {
		if (de->d_name[0] == '.')
			continue;
		if (!strncmp(de->d_name, name, namelen)) {
			if (dm_snprintf(path, sizeof(path), "/var/lib/lvm/%s", de->d_name) < 0)
				continue;
			if (unlink(path))
				log_sys_debug("unlink", path);
		}
	}

	(void) closedir(dir);
}

static void _create_persist_key_path(struct volume_group *vg, const char *vg_name, char *path)
{
	char vgid[ID_LEN + 1] __attribute__((aligned(8)));

	vgid[ID_LEN] = 0;
	memcpy(vgid, &vg->id.uuid, ID_LEN);

	(void) dm_snprintf(path, PATH_MAX, "/var/lib/lvm/persist_key_%s_%s", vg_name, vgid);
}

void persist_key_file_remove(struct cmd_context *cmd, struct volume_group *vg)
{
	char path[PATH_MAX] = { 0 };

	_create_persist_key_path(vg, vg->name, path);

	if (unlink(path))
		log_sys_debug("unlink", path);
}

void persist_key_file_rename(struct volume_group *vg, const char *old_name, const char *new_name)
{
	char old_path[PATH_MAX] = { 0 };
	char new_path[PATH_MAX] = { 0 };

	_create_persist_key_path(vg, old_name, old_path);
	_create_persist_key_path(vg, new_name, new_path);

	if (rename(old_path, new_path) < 0) {
		if (errno != ENOENT)
			log_warn("WARNING: Failed to rename %s.", old_path);
	}
}

static int _key_file_exists(struct cmd_context *cmd, struct volume_group *vg)
{
	char path[PATH_MAX] = { 0 };
	struct stat info;

	_create_persist_key_path(vg, vg->name, path);

	if (!stat(path, &info))
		return 1;
	if (errno != ENOENT)
		log_debug("_key_file_exists errno %d %s.", errno, path);
	return 0;
}

static int _read_key_file(struct cmd_context *cmd, struct volume_group *vg,
			  char *key_str, uint64_t *key_val, int *host_id, uint32_t *gen)
{
	char path[PATH_MAX] = { 0 };
	char line[128] = { 0 };
	char buf_key[128] = { 0 };
	char *p;
	uint64_t val = 0;
	uint32_t found_host_id = 0;
	uint32_t found_gen = 0;
	FILE *fp;

	_create_persist_key_path(vg, vg->name, path);

	if (!(fp = fopen(path, "r"))) {
		log_debug("key_file: cannot open %s.", path);
		return 0;
	}

	while (fgets(line, sizeof(line), fp)) {
		if (line[0] == '#')
			continue;

		if (strncmp(line, "key: ", 5))
			continue;

		p = strchr(line, ' ') + 1;

		dm_strncpy(buf_key, p, sizeof(buf_key));
		break;
	}

	if (fclose(fp))
		stack;

	if (!buf_key[0]) {
		log_debug("key_file: empty.");
		if (unlink(path))
			log_sys_debug("unlink", path);
		return 0;
	}

	if ((p = strchr(buf_key, '\n')))
		*p = '\0';

	if (strlen(buf_key) >= PR_KEY_BUF_SIZE) {
		log_debug("key_file: too long.");
		if (unlink(path))
			log_sys_debug("unlink", path);
		return 0;
	}

	if (!_parse_prkey(buf_key, &val)) {
		log_debug("key_file: parse error %s.", buf_key);
		if (unlink(path))
			log_sys_debug("unlink", path);
		return 0;
	}

	found_host_id = PR_KEY_HOST_ID(val);
	found_gen = PR_KEY_GEN(val);

	if (key_str)
		dm_strncpy(key_str, buf_key, PR_KEY_BUF_SIZE);

	if (key_val)
		*key_val = val;

	if (host_id)
		*host_id = (int)found_host_id;

	if (gen)
		*gen = found_gen;

	log_debug("key_file: read 0x%llx host_id %u gen %u.",
		  (unsigned long long) val, found_host_id, found_gen);
	return 1;
}

static int _write_key_file(struct cmd_context *cmd, struct volume_group *vg, uint64_t key)
{
	char path[PATH_MAX] = { 0 };
	FILE *fp;

	_create_persist_key_path(vg, vg->name, path);

	if (!(fp = fopen(path, "w"))) {
		log_debug("Failed to create key file.");
		return 0;
	}

	fprintf(fp, "key: 0x%llx\n", (unsigned long long) key);

	if (fflush(fp))
		log_debug("Failed to write/flush key file.");
	if (fclose(fp))
		log_debug("Failed to write/close key file.");

	log_debug("key_file: wrote 0x%llx.", (unsigned long long) key);
	return 1;
}

static int _dev_read_reservation_scsi(struct cmd_context *cmd, struct device *dev, uint64_t *holder_ret, int *prtype_ret)
{
	const char *devname;
	sg_io_hdr_t io_hdr;
	unsigned char sense_buf[32];
	unsigned char response_buf[READRES_RESPONSE_SIZE] = { 0 };
	unsigned char cdb[PRIN_CMDLEN];
	uint32_t add_len_be, add_len;
	uint32_t pr_gen_be, pr_gen;
	uint64_t key_be, key;
	int response_len;
	int ret_bytes;
	int num;
	int fd;
	int ret = 0;
	unsigned char pr_type_byte;
	unsigned char pr_type_scsi;

	devname = dev_name(dev);

	if ((fd = open(devname, O_RDONLY)) < 0) {
		log_error("dev_read_reservation %s open error %d.", devname, errno);
		return 0;
	}

	response_len = READRES_RESPONSE_SIZE;

	memset(cdb, 0, sizeof(cdb));

	cdb[0] = PRIN_CMD;
	cdb[1] = (unsigned char)(PRIN_RRES & 0x1f);
	cdb[7] = (unsigned char)((response_len >> 8) & 0xff);
	cdb[8] = (unsigned char)(response_len & 0xff);

	memset(&io_hdr, 0, sizeof(sg_io_hdr_t));

	io_hdr.interface_id = 'S';
	io_hdr.cmd_len = PRIN_CMDLEN;
	io_hdr.mx_sb_len = sizeof(sense_buf);
	io_hdr.dxfer_direction = SG_DXFER_FROM_DEV;
	io_hdr.dxfer_len = response_len;
	io_hdr.dxferp = response_buf;
	io_hdr.cmdp = cdb;
	io_hdr.sbp = sense_buf;
	io_hdr.timeout = 2000;     /* millisecs */

	if (ioctl(fd, SG_IO, &io_hdr) < 0) {
		log_error("dev_read_reservation %s sg_io ioctl error %d.", devname, errno);
		ret = 0;
		goto out;
	}

	ret_bytes = response_len - io_hdr.resid;

	log_debug("dev_read_reservation %s sg_io bytes %d of %d status driver:%02x host:%02x scsi:%02x.",
		  devname, ret_bytes, response_len, (unsigned) io_hdr.driver_status,
		  (unsigned) io_hdr.host_status, (unsigned) io_hdr.status);

	io_hdr.status &= 0x7e;
	if (io_hdr.status) {
		log_error("dev_read_reservation %s error 0x%x.", devname, io_hdr.status);
		ret = 0;
		goto out;
	}

	memcpy(&pr_gen_be, response_buf + 0, 4);
	memcpy(&add_len_be, response_buf + 4, 4);
	pr_gen = be32toh(pr_gen_be);
	add_len = be32toh(add_len_be);
	num = add_len / 16;

	log_debug("dev_read_reservation %s pr_gen %u add_len %u num %d.", devname, pr_gen, add_len, num);

	if (num > 0) {
		memcpy(&key_be, response_buf + 8, 8);
		key = be64toh(key_be);

		pr_type_byte = response_buf[21];
		pr_type_scsi = pr_type_byte & 0xf; /* top half of byte is scope */

		if (holder_ret)
			*holder_ret = key;
		if (prtype_ret)
			*prtype_ret = _prtype_from_scsi((uint8_t)pr_type_scsi);

		log_debug("dev_read_reservation %s holder key %llx type 0x%x.",
			  devname, (unsigned long long) key, pr_type_scsi);
	} else {
		if (holder_ret)
			*holder_ret = 0;
		if (prtype_ret)
			*prtype_ret = 0;
	}
	ret = 1;
out:
	if (close(fd))
		log_sys_debug("close", devname);
	return ret;
}

static int _dev_read_reservation(struct cmd_context *cmd, struct device *dev, uint64_t *holder_ret, int *prtype_ret)
{
	if (!dev_allow_pr(cmd, dev)) {
		log_error("Persistent reservation not supported for device type %s.", dev_name(dev));
		return 0;
	}

	if (dev_is_nvme(dev))
		return dev_read_reservation_nvme(cmd, dev, holder_ret, prtype_ret);
	else
		return _dev_read_reservation_scsi(cmd, dev, holder_ret, prtype_ret);
}

static int _dev_find_key_scsi(struct cmd_context *cmd, struct device *dev, int may_fail,
			      uint64_t find_key, int *found_key,
			      int find_host_id, uint64_t *found_host_id_key,
			      int find_all, int *found_count, uint64_t **found_all)
{
	const char *devname;
	sg_io_hdr_t io_hdr;
	unsigned char sense_buf[32];
	unsigned char cdb[PRIN_CMDLEN];
	unsigned char *response_buf;
	uint32_t add_len_be, add_len;
	uint32_t pr_gen_be, pr_gen;
	uint64_t key_be, key;
	uint64_t *all_keys = NULL;
	int response_len;
	int ret_bytes;
	int num_keys;
	int host_id_match_count = 0;
	int fd, i;
	int ret = 0;

	devname = dev_name(dev);

	if ((fd = open(devname, O_RDONLY)) < 0) {
		log_error("_dev_find_key_scsi %s open error %d.", devname, errno);
		return 0;
	}

	if (!(response_buf = zalloc(READKEYS_RESPONSE_SIZE)))
		goto out;

	response_len = READKEYS_RESPONSE_SIZE;

	memset(cdb, 0, sizeof(cdb));

	cdb[0] = PRIN_CMD;
	cdb[1] = (unsigned char)(PRIN_RKEY & 0x1f);
	cdb[7] = (unsigned char)((response_len >> 8) & 0xff);
	cdb[8] = (unsigned char)(response_len & 0xff);

	memset(&io_hdr, 0, sizeof(sg_io_hdr_t));

	io_hdr.interface_id = 'S';
	io_hdr.cmd_len = PRIN_CMDLEN;
	io_hdr.mx_sb_len = sizeof(sense_buf);
	io_hdr.dxfer_direction = SG_DXFER_FROM_DEV;
	io_hdr.dxfer_len = response_len;
	io_hdr.dxferp = response_buf;
	io_hdr.cmdp = cdb;
	io_hdr.sbp = sense_buf;
	io_hdr.timeout = 2000;     /* millisecs */

	if (ioctl(fd, SG_IO, &io_hdr) < 0) {
		if (may_fail)
			log_debug("_dev_find_key_scsi %s sg_io ioctl error %d.", devname, errno);
		else
			log_error("_dev_find_key_scsi %s sg_io ioctl error %d.", devname, errno);
		ret = 0;
		goto out;
	}

	ret_bytes = response_len - io_hdr.resid;

	log_debug("_dev_find_key_scsi %s sg_io ret_bytes %d of %d status driver:%02x host:%02x scsi:%02x.",
		  devname, ret_bytes, response_len, (unsigned) io_hdr.driver_status,
		  (unsigned) io_hdr.host_status, (unsigned) io_hdr.status);

	io_hdr.status &= 0x7e;
	if (io_hdr.status) {
		if (may_fail)
			log_debug("_dev_find_key_scsi %s error scsi:0x%02x driver:%02x host:%02x.",
				  devname, io_hdr.status, io_hdr.driver_status, io_hdr.host_status);
		else
			log_error("_dev_find_key_scsi %s error scsi:0x%02x driver:%02x host:%02x.",
				  devname, io_hdr.status, io_hdr.driver_status, io_hdr.host_status);
		ret = 0;
		goto out;
	}

	/* response_buf: 4 byte pr_gen, 4 byte add_len, N * 8 byte keys */

	memcpy(&pr_gen_be, response_buf + 0, 4);
	memcpy(&add_len_be, response_buf + 4, 4);
	pr_gen = be32toh(pr_gen_be);
	add_len = be32toh(add_len_be);

	/*
	 * add_len is the size of the full key list on the device, which is
	 * not limited by the allocation length we sent, so it can be larger
	 * than the space in response_buf.
	 */
	if (add_len > SCSI_PR_BUF_SIZE) {
		log_warn("WARNING: Too many registered keys %u (limit %d) on %s.",
			 add_len / 8, SCSI_PR_BUF_SIZE / 8, devname);
		add_len = SCSI_PR_BUF_SIZE;
	}

	num_keys = add_len / 8;

	log_debug("_dev_find_key_scsi %s num %d pr_gen %u.", devname, num_keys, pr_gen);

	/* caller wants just a count of all keys */
	if (find_all && found_count && !found_all) {
		*found_count = num_keys;
		ret = 1;
		goto out;
	}

	/* caller wants a count and array of all keys */
	if (find_all && found_count && found_all) {
		*found_count = num_keys;
		*found_all = NULL;

		if (!num_keys) {
			ret = 1;
			goto out;
		}
		if (!(all_keys = dm_pool_zalloc(cmd->mem, num_keys * sizeof(uint64_t)))) {
			ret = 0;
			goto out;
		}
		*found_all = all_keys;
	}

	if (!num_keys) {
		ret = 1;
		goto out;
	}

	for (i = 0; i < num_keys; i++) {
		unsigned char *p = response_buf + 8 + (i * 8);

		memcpy(&key_be, p, 8);
		key = be64toh(key_be);

		log_debug("_dev_find_key_scsi %s 0x%llx.",
			  devname, (unsigned long long) key);

		if (find_all && found_count && found_all)
			all_keys[i] = key;

		if (find_key && (find_key == key)) {
			if (found_key)
				*found_key = 1;
			if (!find_all)
				break;
		}

		if (find_host_id && (find_host_id == PR_KEY_HOST_ID(key))) {
			if (!host_id_match_count && found_host_id_key)
				*found_host_id_key = key;
			host_id_match_count++;
		}
	}

	ret = 1;
out:
	free(response_buf);
	if (close(fd))
		log_sys_debug("close", devname);

	return ret;
}

static int _compare_uint64(const void *a, const void *b)
{
	uint64_t val1 = *(const uint64_t *)a;
	uint64_t val2 = *(const uint64_t *)b;

	if (val1 < val2)
		return -1;
	else if (val1 > val2)
		return 1;
	else
		return 0;
}

/*
 * input:  find_key is set (a key value)
 * output: *found_key will be set to 1 if the specified key is found
 *
 * input:  find_host_id is set (a host_id value)
 * output: *found_host_id_key will be set to a key that is found
 *         containing the specified host_id in the lower bits
 *
 * input:  find_all is set (to 1)
 * output: *found_count is set to the number of keys, and
 *         *found_all is set to an array of keys found.
 *
 *         Note: for mpath devs, an accurate found_count
 *         requires found_all to be provided, to eliminate
 *         duplicate keys for paths.
 */

int dev_find_key(struct cmd_context *cmd, struct device *dev, int may_fail,
		 uint64_t find_key, int *found_key,
		 int find_host_id, uint64_t *found_host_id_key,
		 int find_all, int *found_count, uint64_t **found_all)
{
	int ret;

	if (!dev_allow_pr(cmd, dev)) {
		log_error("Persistent reservation not supported for device type %s.", dev_name(dev));
		return 0;
	}

	if (dev_is_nvme(dev))
		ret = dev_find_key_nvme(cmd, dev, may_fail, find_key, found_key,
					 find_host_id, found_host_id_key,
					 find_all, found_count, found_all);
	else if (dev_is_scsi(cmd, dev) || dev_is_mpath(cmd, dev))
		ret = _dev_find_key_scsi(cmd, dev, may_fail, find_key, found_key,
					 find_host_id, found_host_id_key,
					 find_all, found_count, found_all);
	else
		return_0;

	if (ret && found_all && found_count && *found_all && *found_count > 1) {
		qsort(*found_all, *found_count, sizeof(uint64_t), _compare_uint64);

		/* eliminate repeated keys that appear for a multipath device */
		if (dev_is_mpath(cmd, dev)) {
			uint64_t *keys = *found_all;
			int ri, wi = 1;
			for (ri = 1; ri < *found_count; ri++) {
				if (keys[ri] != keys[wi - 1]) {
					keys[wi] = keys[ri];
					wi++;
				}
			}
			*found_count = wi;
		}
	}

	return ret;
}

static int _vg_is_registered_by_key(struct cmd_context *cmd, struct volume_group *vg, uint64_t key, int *partial)
{
	struct pv_list *pvl;
	struct device *dev;
	int y = 0, n = 0, errors = 0, found;

	dm_list_iterate_items(pvl, &vg->pvs) {
		if (!(dev = pvl->pv->dev))
			continue;
		if (dm_list_empty(&dev->aliases))
			continue;

		found = 0;

		if (!dev_find_key(cmd, dev, 0, key, &found, 0, NULL, 0, NULL, NULL)) {
			log_error("Failed to read persistent reservation key on %s.", dev_name(dev));
			errors++;
			continue;
		}

		if (found)
			y++;
		else
			n++;
	}

	if (y && n)
		*partial = 1;
	if (errors)
		*partial = 1;
	return y;
}

static int _format_host_id_keys(uint64_t *keys, int count, int host_id,
				char *buf, int bufsize)
{
	int pos = 0, num, i;

	for (i = 0; i < count; i++) {
		if (PR_KEY_HOST_ID(keys[i]) != host_id)
			continue;
		/* The keys come from the device, list only those that fit. */
		if ((num = dm_snprintf(buf + pos, bufsize - pos, "%s0x%llx", pos ? ", " : "",
				       (unsigned long long)keys[i])) < 0) {
			buf[pos] = '\0';
			break;
		}
		pos += num;
	}
	return pos;
}

static uint64_t _find_key_by_gen(uint64_t *keys, int count, int host_id,
				 uint32_t gen)
{
	int i;

	for (i = 0; i < count; i++) {
		if (PR_KEY_HOST_ID(keys[i]) == host_id && PR_KEY_GEN(keys[i]) == gen)
			return keys[i];
	}
	return 0;
}

static uint64_t _find_key_newest_gen(uint64_t *keys, int count, int host_id)
{
	uint64_t key = 0;
	uint32_t gen = 0;
	int i;

	for (i = 0; i < count; i++) {
		if (PR_KEY_HOST_ID(keys[i]) != host_id)
			continue;
		if (!key || (PR_KEY_GEN(keys[i]) > gen)) {
			key = keys[i];
			gen = PR_KEY_GEN(keys[i]);
		}
	}
	return key;
}

static int _vg_is_registered_by_host_id(struct cmd_context *cmd, struct volume_group *vg, int host_id,
					uint64_t *key, uint32_t *gen, int *partial,
					uint32_t sanlock_gen)
{
	struct pv_list *pvl;
	struct device *dev;
	uint64_t found_key = 0;
	uint64_t first_key = 0;
	uint64_t *found_keys;
	uint32_t found_gen = 0;
	uint32_t first_gen = 0;
	int found_count;
	int host_id_match_count;
	int multi_key_devs = 0;
	int y = 0, n = 0, errors = 0;
	int i;

	dm_list_iterate_items(pvl, &vg->pvs) {
		if (!(dev = pvl->pv->dev))
			continue;
		if (dm_list_empty(&dev->aliases))
			continue;

		found_key = 0;
		found_count = 0;
		found_keys = NULL;

		if (!dev_find_key(cmd, dev, 0, 0, NULL, host_id, &found_key, 1, &found_count, &found_keys)) {
			log_error("Failed to read persistent reservation key on %s.", dev_name(dev));
			errors++;
			continue;
		}

		if (found_keys && found_count > 1) {
			host_id_match_count = 0;
			for (i = 0; i < found_count; i++) {
				if (PR_KEY_HOST_ID(found_keys[i]) == host_id)
					host_id_match_count++;
			}
			if (host_id_match_count > 1) {
				char keybuf[256];
				multi_key_devs++;
				_format_host_id_keys(found_keys, found_count, host_id, keybuf, sizeof(keybuf));
				log_warn("WARNING: Multiple keys registered for local host_id %d on %s: %s.",
					 host_id, dev_name(dev), keybuf);
				/*
				 * Prefer the key matching the known generation
				 * for a sanlock VG.  For any other VG (dlm or
				 * local), the key derived from host_id always
				 * has generation zero, so prefer that key.
				 * For a sanlock VG with an unknown generation
				 * (the lockspace is not started, e.g. during
				 * lockstart), prefer the newest generation,
				 * which is the key that persist_start just
				 * registered.
				 */
				if (sanlock_gen)
					found_key = _find_key_by_gen(found_keys, found_count, host_id, sanlock_gen);
				else if (!vg_is_sanlock(vg))
					found_key = _find_key_by_gen(found_keys, found_count, host_id, 0);
				else
					found_key = _find_key_newest_gen(found_keys, found_count, host_id);
			}
		}

		if (found_keys)
			dm_pool_free(cmd->mem, found_keys);

		if (!found_key) {
			n++;
			continue;
		}

		y++;

		/* verify the generation number matches on all devices */

		found_gen = PR_KEY_GEN(found_key);

		if (!first_key) {
			first_key = found_key;
			first_gen = found_gen;
			continue;
		}

		if (first_key == found_key)
			continue;

		log_warn("WARNING: Inconsistent reservation keys for host_id %d: 0x%llx 0x%llx (generation %u %u).",
			 host_id, (unsigned long long) first_key, (unsigned long long) found_key,
			 first_gen, found_gen);
		errors++;
	}

	if (multi_key_devs) {
		log_warn("WARNING: Multiple keys are registered for local host_id %d on %d devices.", host_id, multi_key_devs);
		log_warn("WARNING: Remove incorrect local PR keys, see: vgchange --persist check|read|remove.");
	}

	if (y && n && partial)
		*partial = 1;
	if (errors && partial)
		*partial = 1;
	if (y && key)
		*key = first_key;
	if (y && gen)
		*gen = first_gen;
	return y;
}

int vg_is_registered(struct cmd_context *cmd, struct volume_group *vg, uint64_t *our_key_ret, int *partial_ret, uint32_t sanlock_gen)
{
	char our_key_buf[PR_KEY_BUF_SIZE] = { 0 };
	uint64_t our_key_val = 0;
	uint64_t found_key = 0;
	uint32_t found_gen = 0;
	char *local_key = (char *)find_config_tree_str(cmd, local_pr_key_CFG, NULL);
	int local_host_id = find_config_tree_int(cmd, local_host_id_CFG, NULL);
	int partial = 0;

	if (vg_is_sanlock(vg)) {
		local_key = NULL;

		if (!local_host_id)
			return_0;

		if (!_vg_is_registered_by_host_id(cmd, vg, local_host_id, &found_key, &found_gen, &partial, sanlock_gen))
			return_0;

		if (found_key && our_key_ret)
			*our_key_ret = found_key;
		if (partial_ret)
			*partial_ret = partial;
		return 1;
	} else {
		if (!_get_our_key(cmd, vg, local_key, local_host_id, our_key_buf, &our_key_val))
			return_0;

		if (local_key) {
			/* the key is an explicitly configured pr_key */
			if (!_vg_is_registered_by_key(cmd, vg, our_key_val, &partial))
				return_0;
		} else {
			/*
			 * The key is derived from host_id and is always
			 * generation zero.  Search by host_id (like the
			 * sanlock path above) so that multiple keys
			 * registered for the local host_id, e.g. a stale
			 * key with an old generation, are reported.
			 */
			if (!_vg_is_registered_by_host_id(cmd, vg, local_host_id, &found_key, &found_gen, &partial, 0))
				return_0;

			if (found_key)
				our_key_val = found_key;
		}

		if (our_key_ret)
			*our_key_ret = our_key_val;
		if (partial_ret)
			*partial_ret = partial;
		return 1;
	}
}

int persist_is_started_by_other_hosts(struct cmd_context *cmd, struct volume_group *vg, int *is_started_other)
{
	char our_key_buf[PR_KEY_BUF_SIZE] = { 0 };
	uint64_t our_key_val = 0;
	char *local_key = (char *)find_config_tree_str(cmd, local_pr_key_CFG, NULL);
	int local_host_id = find_config_tree_int(cmd, local_host_id_CFG, NULL);
	struct pv_list *pvl;
	struct device *dev;
	uint64_t *found_keys;
	int found_local, found_count;
	int errors = 0;

	if (!_get_our_key(cmd, vg, local_key, local_host_id, our_key_buf, &our_key_val))
		return_0;

	dm_list_iterate_items(pvl, &vg->pvs) {
		if (!(dev = pvl->pv->dev))
			continue;
		if (dm_list_empty(&dev->aliases))
			continue;

		found_local = 0;
		found_count = 0;
		found_keys = NULL;

		if (!dev_find_key(cmd, dev, 1, our_key_val, &found_local, 0, NULL, 1, &found_count, &found_keys)) {
			log_error("Failed to read persistent reservation key on %s.", dev_name(dev));
			errors++;
			continue;
		}

		if (found_keys)
			dm_pool_free(cmd->mem, found_keys);

		if (found_local && (found_count > 1))
			*is_started_other = 1;

		if (!found_local && found_count)
			*is_started_other = 1;

		if (*is_started_other)
			break;
	}
	if (errors)
		return 0;
	return 1;
}

static int _is_started(struct cmd_context *cmd, struct volume_group *vg, int *is_error, int may_fail, uint64_t *our_key_ret, uint32_t sanlock_gen)
{
	struct pv_list *pvl;
	struct device *dev;
	uint64_t our_key_val = 0;
	uint64_t holder;
	int is_stopped = 0;
	int is_started = 0;
	int partial = 0;
	int prtype;

	if (!vg_is_registered(cmd, vg, &our_key_val, &partial, sanlock_gen)) {
		is_stopped = 1;
		goto out;
	}

	if (partial) {
		log_debug("PR is started: partial.");
		goto out;
	}

	dm_list_iterate_items(pvl, &vg->pvs) {
		if (!(dev = pvl->pv->dev))
			continue;
		if (dm_list_empty(&dev->aliases))
			continue;

		prtype = 0;
		holder = 0;

		if (!_dev_read_reservation(cmd, dev, &holder, &prtype)) {
			log_debug("PR is started: failed read %s.", dev_name(dev));
			goto out;
		}

		if (!prtype) {
			log_debug("PR is started: no res %s.", dev_name(dev));
			goto out;
		}

		if ((prtype != PR_TYPE_WE) && (prtype != PR_TYPE_WEAR)) {
			log_debug("PR is started: wrong type %s %s.", _prtype_to_str(prtype), dev_name(dev));
			goto out;
		}

		if ((prtype == PR_TYPE_WE) && (holder != our_key_val)) {
			log_debug("PR is started: other holder 0x%llx %s.",
				  (unsigned long long) holder, dev_name(dev));
			goto out;
		}
	}

	if (our_key_ret)
		*our_key_ret = our_key_val;

	is_started = 1;

out:
	/* if not started and not stopped, then it's some error condition */
	if (!is_started && !is_stopped && is_error)
		*is_error = 1;

	if (!is_started && !may_fail)
		log_error("Persistent reservation is not started.");

	return is_started;
}

int persist_is_started_gen(struct cmd_context *cmd, struct volume_group *vg, int *is_error, int may_fail, uint64_t ls_generation, uint64_t *our_key_ret)
{
	uint64_t our_key_val = 0;
	uint64_t key_gen;
	int ret;

	if (our_key_ret)
		*our_key_ret = 0;

	ret = _is_started(cmd, vg, is_error, may_fail, &our_key_val, (uint32_t)ls_generation);

	if (!ret)
		return 0;

	/* only sanlock vgs use generation in keys */
	if (!vg_is_sanlock(vg))
		goto key_set;

	/* when lockd_vg is skipped there is no ls_generation to check */
	if (cmd->lockd_vg_disable)
		goto key_set;

	/* if the generation in the key isn't correct, then return 0 (not started) */

	key_gen = PR_KEY_GEN(our_key_val);

	if (key_gen != ls_generation) {
		log_error("Persistent reservation key 0x%llx gen %llu vs %llu needs update (run vgchange --persist start)",
			  (unsigned long long) our_key_val, (unsigned long long) key_gen, (unsigned long long) ls_generation);
		return 0;
	}

 key_set:
	if (our_key_ret)
		*our_key_ret = our_key_val;

	return 1;
}

int persist_is_started(struct cmd_context *cmd, struct volume_group *vg, int *is_error, int may_fail)
{
	return _is_started(cmd, vg, is_error, may_fail, NULL, 0);
}

static int _get_our_key(struct cmd_context *cmd, struct volume_group *vg,
		       char *local_key, int local_host_id,
		       char *ret_key_buf, uint64_t *ret_key_val)
{
	char our_key_buf[PR_KEY_BUF_SIZE] = { 0 };
	uint64_t our_key_val = 0;

	if (vg_is_sanlock(vg)) {
		int last_host_id = 0;
		uint32_t last_gen = 0;

		local_key = NULL;

		if (!local_host_id)
			return_0;

		/*
		 * persist_start saves the key it uses to a local file.
		 * This provides a shortcut to let us avoid searching all
		 * the keys on devices to find our key when we need it
		 * for persist_stop, or other commands.  Without the
		 * shortcut we fall back to reading keys from devs to
		 * find the local key (one containing our host_id.)
		 */

		if (!_read_key_file(cmd, vg, our_key_buf, &our_key_val, &last_host_id, &last_gen)) {
			log_debug("Last key from file: none.");
			goto read_keys;
		}

		if (last_host_id != local_host_id) {
			log_debug("Last key from file: wrong host_id %d vs local %d.", last_host_id, local_host_id);
			persist_key_file_remove(cmd, vg);
			goto read_keys;
		}

		log_debug("Our key from file: 0x%llx.", (unsigned long long) our_key_val);
		goto done;

 read_keys:
		/* read keys from device, looking for one with our host_id */

		memset(our_key_buf, 0, sizeof(our_key_buf));
		our_key_val = 0;

		log_debug("Reading keys to find local host_id %d.", local_host_id);

		if (!_vg_is_registered_by_host_id(cmd, vg, local_host_id,
						 &our_key_val, &last_gen, NULL, 0)) {
			log_error("No registered key found for local host.");
			return 0;
		}

		if (dm_snprintf(our_key_buf, sizeof(our_key_buf), "0x100000%06x%04x",
				last_gen, (unsigned) local_host_id) != 18) {
			log_error("Failed to format key string for host_id %d gen %u.", local_host_id, last_gen);
			return 0;
		}

		log_debug("Our key from device: 0x%llx.", (unsigned long long) our_key_val);

	} else if (local_key) {
		if (!_parse_prkey(local_key, &our_key_val)) {
			log_error("Failed to parse local key %s.", local_key);
			return 0;
		}
		if (dm_snprintf(our_key_buf, sizeof(our_key_buf), "0x%llx",
				(unsigned long long) our_key_val) < 0)
			return_0;

		log_debug("Our key from arg: 0x%llx.", (unsigned long long) our_key_val);

	} else if (local_host_id) {
		if (dm_snprintf(our_key_buf, sizeof(our_key_buf), "0x100000000000%04x",
				(unsigned) local_host_id) != 18) {
			log_error("Failed to format key string for host_id %d.", local_host_id);
			return 0;
		}
		if (!_parse_prkey(our_key_buf, &our_key_val)) {
			log_error("Failed to parse generated key %s.", our_key_buf);
			return 0;
		}

		log_debug("Our key from host_id %d: 0x%llx.", local_host_id,
			  (unsigned long long) our_key_val);

	} else {
		log_error("No PR key source.");
		return 0;
	}

 done:
	if (ret_key_buf)
		memcpy(ret_key_buf, our_key_buf, PR_KEY_BUF_SIZE);
	if (ret_key_val)
		*ret_key_val = our_key_val;
	return 1;
}

/*
 * This case of getting our key to start PR when used with a sanlock
 * shared VG is more complicated than other cases using _get_our_key().
 *
 * . If the VG is already started (not expected to be the common case),
 *   then get the current generation number for the key.
 *
 * . Get the last key/gen we used from the file saved in /var/lib, or
 *   if that file is missing, look on devices to see if the last key
 *   we used is still registered there.
 *
 * . It's possible that no info is available about the last key or
 *   gen that we used, in which case we just use gen 1 in the key
 *   (which will be accurate if this is the first time joining.)
 *
 * . Create a new key using the current gen, or the last gen + 1.
 *
 * . After lockstart, the previous (and therefore the next) gen is known,
 *   so the end of lockstart checks that the correct gen was used in the
 *   key, and if not updates the key with the correct gen.
 */

static int _get_our_key_sanlock_start(struct cmd_context *cmd, struct volume_group *vg, int local_host_id,
				      char *ret_key_buf, uint64_t *ret_key_val)
{
	char our_key_buf[PR_KEY_BUF_SIZE] = { 0 };
	uint64_t our_key_val = 0;
	int last_host_id = 0;
	uint32_t cur_gen = 0;
	uint32_t last_gen = 0;
	uint32_t gen = 0;

	/*
	 * Check if the VG lockspace is already started, and if so then the
	 * current sanlock generation is already available.
	 */
	if (lockd_vg_is_started(cmd, vg, &cur_gen)) {
		log_debug("Current host generation %u.", cur_gen);
		last_gen = cur_gen - 1;
		goto done;
	}

	if (!_read_key_file(cmd, vg, our_key_buf, &our_key_val, &last_host_id, &last_gen)) {
		log_debug("Last key from file: none.");
		goto read_keys;
	}

	if (last_host_id != local_host_id) {
		log_debug("Last key from file: wrong host_id %d vs local %d.", last_host_id, local_host_id);
		persist_key_file_remove(cmd, vg);
		goto read_keys;
	}

	/*
	 * It's possible that the last persist_start wrote the key file with
	 * a new generation, but sanlock was not started with that generation.
	 * If persist_start now runs again using last_gen from the key file,
	 * the gen used will be larger than what sanlock uses when it starts
	 * the lockspace.  When lockstart completes successfully, it will
	 * update the registered key and key file with the correct gen
	 * matching the sanlock generation.  To avoid this issue of the key
	 * gen advancing past the sanlock gen, we could have lockstart
	 * add the actual gen it successfully started to the key file.
	 * Then _read_key_file() would use that value as last_gen rather
	 * than taking the gen from the last key that it used.
	 */
	log_debug("Last key from file: 0x%llx gen %u.", (unsigned long long) our_key_val, last_gen);
	goto done;

 read_keys:
	/* read keys from device, looking for one with our host_id */

	memset(our_key_buf, 0, sizeof(our_key_buf));
	our_key_val = 0;

	log_debug("Reading keys to find local host_id %d.", local_host_id);

	if (!_vg_is_registered_by_host_id(cmd, vg, local_host_id, &our_key_val, &last_gen, NULL, 0))
		last_gen = 0;

	log_debug("Last key from device: 0x%llx gen %u.", (unsigned long long) our_key_val, last_gen);

 done:
	/* create our key from host_id and the next generation number */

	memset(our_key_buf, 0, sizeof(our_key_buf));
	our_key_val = 0;

	gen = last_gen + 1;

	if (dm_snprintf(our_key_buf, sizeof(our_key_buf), "0x100000%06x%04x",
			gen, (unsigned) local_host_id) != 18) {
		log_error("Failed to format key string for host_id %d gen %u.", local_host_id, gen);
		return 0;
	}

	if (!_parse_prkey(our_key_buf, &our_key_val)) {
		log_error("Failed to parse generated key %s.", our_key_buf);
		return 0;
	}

	log_debug("Our key from host_id %d gen %u: 0x%llx.",
		  local_host_id, gen, (unsigned long long) our_key_val);

	if (ret_key_buf)
		memcpy(ret_key_buf, our_key_buf, PR_KEY_BUF_SIZE);
	if (ret_key_val)
		*ret_key_val = our_key_val;
	return 1;
}

/*
 * Get the PR key for this host on this VG.
 *
 * If our key was already found in vg_read, then that key was saved in
 * vg->pr_our_key so it can be taken from there without looking it up again.
 *
 * If our key was not already saved in vg->pr_our_key, then get it with the
 * usual _get_our_key().
 *
 * The vg->pr_our_key shortcut is only helpful for sanlock VGs where the key
 * includes a generation number.
 *
 * Returns 1 and sets key_buf/key_val on success.
 * Returns 0 on error.
 * Returns -1 when no local key is configured (neither local/pr_key for a
 * non-sanlock VG nor local/host_id), meaning this host has no PR key to
 * use; callers that do not require a key treat this as nothing to do.
 */

static int _get_our_key_verified(struct cmd_context *cmd, struct volume_group *vg,
				 char *key_buf, uint64_t *key_val)
{
	char *local_key = (char *)find_config_tree_str(cmd, local_pr_key_CFG, NULL);
	int local_host_id = find_config_tree_int(cmd, local_host_id_CFG, NULL);
	uint64_t verified_key = 0;
	uint64_t file_key = 0;

	if (vg_is_sanlock(vg)) {
		local_key = NULL;

		if (vg->pr_our_key) {
			verified_key = vg->pr_our_key;
			if (dm_snprintf(key_buf, PR_KEY_BUF_SIZE, "0x%llx",
					(unsigned long long) verified_key) < 0)
				return_0;
			if (key_val)
				*key_val = verified_key;
			log_debug("Our key verified on existing PVs: 0x%llx.",
				  (unsigned long long) verified_key);

			goto check_file;
		}
	}

	if (!local_key && !local_host_id)
		return -1;

	if (!_get_our_key(cmd, vg, local_key, local_host_id, key_buf, key_val))
		return_0;

	if (key_val)
		verified_key = *key_val;

 check_file:
	/* The key file is an optimization; correct a stale value. */
	if (verified_key &&
	    (!_read_key_file(cmd, vg, NULL, &file_key, NULL, NULL) ||
	    (file_key != verified_key))) {
		if (!_write_key_file(cmd, vg, verified_key))
			log_warn("WARNING: Failed to update persist key file.");
	}
	return 1;
}

static void _remove_own_stale_keys(struct cmd_context *cmd, struct volume_group *vg,
				   int local_host_id, uint32_t want_gen);

/*
 * Called after sanlock lockstart to check if a registered PR key contains the
 * latest generation number (from sanlock) for the host, and if not to update
 * the PR key.  The sanlock lockstart actually returns the previous generation
 * number that was used for this host_id in the lockspace, and we expect that
 * the next generation number just will be +1.
 *
 * In PR start, there may have been no info available about the prev key/gen,
 * in which case gen 1 was used in the key, and it likely needs to be updated
 * here.  (Generally, PR start is expected to happen before lockstart.)
 *
 * Keeping the PR key in sync with the current sanlock generation number is
 * a pain, but we do that to avoid problems from a potential race condition.
 * The common sequence for handling a host failure is expected to be:
 *
 * 1. host A fails, and begins rebooting
 * 2. host B removes A's PR key
 * 3. host A has rebooted and registers it's PR key again
 *
 * There is a potential race between steps 2 and 3.  After rebooting,
 * A may find that its key is still registered and do nothing, just
 * before host B removes A's key, which would leave A unregistered,
 * and failing to use the VG.  So, we include the host_id generation
 * number (from sanlock) in the key.  After each lockspace restart,
 * the host will have a new key value (containing the host_id and
 * generation number.)  The race is then harmless because B will
 * be removing the old key (with generation N) and A will be registering
 * its new key (with generation N+1).
 */

int persist_key_update(struct cmd_context *cmd, struct volume_group *vg, uint32_t prev_gen)
{
	struct pv_list *pvl;
	struct device *dev;
	int local_host_id = find_config_tree_int(cmd, local_host_id_CFG, NULL);
	char new_key_buf[PR_KEY_BUF_SIZE] = { 0 };
	uint64_t our_key_val = 0;
	uint32_t key_gen = 0;
	uint32_t want_gen = prev_gen + 1;

	if (!local_host_id)
		return_0;

	/* persist_vgcreate_done updates the key */
	if (!strcmp(cmd->name, "vgcreate"))
		return 1;

	/*
	 * Check if we are using PR on this VG.  We don't
	 * want to update our PR key if we are not already
	 * using PR for this VG.
	 *
	 * We are not using PR if there's no key file, which
	 * would have been created by persist_start().
	 * If there is a key file (perhaps an old one), and
	 * no PR exists on the device(s) for our host_id,
	 * then we're not using PR, and don't do a key update.
	 */

	if (!(vg->pr & VG_PR_REQUIRE)) {
		/* not using PR, nothing to update */
		return 1;
	}

	if (!_key_file_exists(cmd, vg)) {
		/* not using PR, nothing to update */
		return 1;
	}

	dm_list_iterate_items(pvl, &vg->pvs) {
		if (!(dev = pvl->pv->dev))
			continue;
		if (dm_list_empty(&dev->aliases))
			continue;

		/* may_fail=1 avoids errors when PR is not in use an not supported by the device */

		if (!dev_find_key(cmd, dev, 1, 0, NULL, local_host_id, &our_key_val, 0, NULL, NULL)) {
			/* not using PR, nothing to update */
			return 1;
		}

		if (!our_key_val) {
			/* not using PR, nothing to update */
			return 1;
		}

		key_gen = PR_KEY_GEN(our_key_val);

		log_debug("persist_key_update found local_host_id %d key 0x%llx gen %u.",
			  local_host_id, (unsigned long long) our_key_val, key_gen);
		break;
	}

	if (want_gen == key_gen) {
		/* Common case when using PR with shared VG. */
		log_debug("persist_key_update: 0x%llx already contains gen %u.",
			  (unsigned long long) our_key_val, want_gen);
		_remove_own_stale_keys(cmd, vg, local_host_id, want_gen);
		return 1;
	}

	if (dm_snprintf(new_key_buf, sizeof(new_key_buf), "0x100000%06x%04x", want_gen, (unsigned) local_host_id) != 18) {
		log_error("Failed to format key string for host_id %d gen %u.", local_host_id, want_gen);
		return 0;
	}

	if (!persist_start(cmd, vg, NULL, new_key_buf)) {
		log_error("Failed to update persistent reservation key to %s.", new_key_buf);
		return 0;
	}

	log_debug("persist_key_update: updated 0x%llx to %s.",
		  (unsigned long long) our_key_val, new_key_buf);

	/* Remove keys from previous generations that this host left registered. */
	_remove_own_stale_keys(cmd, vg, local_host_id, want_gen);

	return 1;
}

/*
 * Run lvmpersist <sub_cmd> --quiet with --ourkey <key> when key is set, the
 * fixed options in the NULL-terminated opts, --ptpl when ptpl is set, and
 * --device <name> for each dev.
 * --quiet suppresses lvmpersist result messages (started/stopped/etc) from
 * appearing in LVM command output; the results are still logged to syslog.
 * Returns the exec_cmd result; *status is the lvmpersist exit status.
 */
static int _run_lvmpersist(struct cmd_context *cmd, const char *sub_cmd,
			   const char *key, const char **opts, int ptpl,
			   struct dm_list *devs, int *status)
{
	struct device_list *devl;
	const char *devname;
	const char **argv;
	int num_opts = 0;
	int dev_count = 0;
	int args = 0;
	int i;

	if (status)
		*status = -1;

	while (opts && opts[num_opts])
		num_opts++;

	dm_list_iterate_items(devl, devs) {
		if (dm_list_empty(&devl->dev->aliases))
			continue;
		dev_count++;
	}

	/* prog sub_cmd --quiet [--ourkey key] opts [--ptpl] --device pairs NULL */
	if (!(argv = dm_pool_alloc(cmd->mem, (4 + (key ? 2 : 0) + num_opts + (ptpl ? 1 : 0) + dev_count * 2) * sizeof(char *))))
		return_0;

	argv[args++] = LVMPERSIST_PATH;
	argv[args++] = sub_cmd;
	argv[args++] = "--quiet";

	if (key) {
		argv[args++] = "--ourkey";
		argv[args++] = key;
	}

	for (i = 0; i < num_opts; i++)
		argv[args++] = opts[i];

	if (ptpl)
		argv[args++] = "--ptpl";

	dm_list_iterate_items(devl, devs) {
		if (dm_list_empty(&devl->dev->aliases))
			continue;
		if (!(devname = dm_pool_strdup(cmd->mem, dev_name(devl->dev))))
			return_0;
		argv[args++] = "--device";
		argv[args++] = devname;
	}

	argv[args] = NULL;

	return exec_cmd(cmd, argv, status, 1);
}

/* Max stale keys removed by one persist_key_update; more are removed by a later start. */
#define MAX_STALE_KEYS 32

/*
 * Remove keys that a previous start of this host registered, which can remain
 * after the host rebooted or failed without unregistering them.  On scsi and
 * mpath devices, registrations are per I_T nexus, so sessions created after a
 * reboot cannot replace or remove registrations created by sessions from
 * before the reboot.  (nvme devices have a single registration per host,
 * which is replaced when a new key is registered.)  For scsi, this depends
 * on the transport: with iscsi a registration is identified by the initiator
 * name and per-session ISID, so sessions created after a reboot do not match
 * the registration from before the reboot, and it remains as a stale entry;
 * with FC or SAS a registration is identified by a persistent port identity,
 * so a returning host replaces its previous key when it registers again.
 *
 * Stale keys produce multiple-key warnings, and can make PR state checks fail.
 *
 * This is called after the lockspace has been started, so want_gen is the
 * generation this host is currently using in the lockspace: any other key of
 * this host_id is not in use.  The key with want_gen must be registered on
 * the devices (the caller ensures this), and is required by lvmpersist remove
 * to issue the preempt that removes a stale key.
 *
 * Removal is best effort: a stale key on a missing PV cannot be removed
 * until the device is visible, and a failure to remove a key is tolerated
 * here since the key is removed by a later start.  Keys with generation zero
 * are not removed: they are the global/claim key, which may be in use to
 * protect devices.
 */
static void _remove_own_stale_keys(struct cmd_context *cmd, struct volume_group *vg,
				   int local_host_id, uint32_t want_gen)
{
	struct pv_list *pvl;
	struct device *dev;
	DM_LIST_INIT(devs);
	const char *access_str = vg_is_shared(vg) ? "sh" : "ex";
	const char *opts[7] = { "--removekey", NULL, "--access", access_str, "--vg", vg->name, NULL };
	char our_key_buf[PR_KEY_BUF_SIZE] = { 0 };
	char rem_key_buf[PR_KEY_BUF_SIZE] = { 0 };
	uint64_t found_key = 0;
	uint64_t *found_keys = NULL;
	uint64_t stale_keys[MAX_STALE_KEYS];
	uint32_t key_gen;
	int found_count = 0;
	int stale_count = 0;
	int status;
	int i, j;

	/* The key in use by the lockspace, used to issue the removals. */
	if (dm_snprintf(our_key_buf, sizeof(our_key_buf), "0x100000%06x%04x",
			want_gen, (unsigned) local_host_id) != 18)
		return;

	dm_list_iterate_items(pvl, &vg->pvs) {
		if (!(dev = pvl->pv->dev))
			continue;
		if (dm_list_empty(&dev->aliases))
			continue;

		found_key = 0;
		found_count = 0;
		found_keys = NULL;

		if (!dev_find_key(cmd, dev, 1, 0, NULL, local_host_id, &found_key, 1, &found_count, &found_keys)) {
			log_debug("Failed to read PR keys on %s.", dev_name(dev));
			continue;
		}

		if (!found_keys)
			continue;

		for (i = 0; i < found_count; i++) {
			if (PR_KEY_HOST_ID(found_keys[i]) != local_host_id)
				continue;
			if (!PR_KEY_IS_LVM(found_keys[i]))
				continue;
			key_gen = PR_KEY_GEN(found_keys[i]);
			/* generation zero keys are the global/claim key */
			if (!key_gen)
				continue;
			/* the key in use by the lockspace */
			if (key_gen == want_gen)
				continue;

			for (j = 0; j < stale_count; j++) {
				if (stale_keys[j] == found_keys[i])
					break;
			}
			if (j < stale_count)
				continue;

			if (stale_count == MAX_STALE_KEYS) {
				log_warn("WARNING: More than %d stale PR keys in VG %s; the rest are removed by a later start.",
					 MAX_STALE_KEYS, vg->name);
				continue;
			}
			stale_keys[stale_count++] = found_keys[i];
		}

		dm_pool_free(cmd->mem, found_keys);
	}

	if (!stale_count)
		return;

	if (!pv_list_to_dev_list(cmd->mem, &vg->pvs, &devs))
		return;

	if (!dm_list_size(&devs))
		return;

	for (i = 0; i < stale_count; i++) {
		if (dm_snprintf(rem_key_buf, sizeof(rem_key_buf), "0x%llx",
				(unsigned long long) stale_keys[i]) < 0)
			continue;
		opts[1] = rem_key_buf;

		if (!_run_lvmpersist(cmd, "remove", our_key_buf, opts, 0, &devs, &status)) {
			log_warn("WARNING: Failed to remove stale PR key %s from VG %s.",
				 rem_key_buf, vg->name);
		} else if (status) {
			log_warn("WARNING: Failed to remove stale PR key %s from VG %s (it is removed by a later start).",
				 rem_key_buf, vg->name);
		} else {
			log_debug("Removed stale PR key %s from VG %s.", rem_key_buf, vg->name);
		}
	}
}

int persist_read(struct cmd_context *cmd, struct volume_group *vg)
{
	const char *opts[3] = { "--vg", vg->name, NULL };
	DM_LIST_INIT(devs);
	int status;

	if (!pv_list_to_dev_list(cmd->mem, &vg->pvs, &devs))
		return_0;

	if (!dm_list_size(&devs))
		return_0;

	if (!_run_lvmpersist(cmd, "read", NULL, opts, 0, &devs, &status)) {
		log_error("Persistent reservation read failed: lvmpersist command error.");
		return 0;
	}

	return 1;
}

static char *_key_vals_to_str(struct cmd_context *cmd, int count, uint64_t *vals)
{
	char *str;
	int off = 0;
	int num;
	int i;

	/* printing each key uses up 18 characters plus 1 space */

	if (!(str = dm_pool_zalloc(cmd->mem, (count * 19) + 1)))
		return NULL;

	for (i = 0; i < count; i++) {
		num = sprintf(str + off, "0x%llx ", (unsigned long long) vals[i]);
		if (num < 0)
			break;
		off += num;
	}

	return str;
}

int persist_check(struct cmd_context *cmd, struct volume_group *vg)
{
	char *local_key = (char *)find_config_tree_str(cmd, local_pr_key_CFG, NULL);
	int local_host_id = find_config_tree_int(cmd, local_host_id_CFG, NULL);
	struct pv_list *pvl;
	struct device *dev;
	uint64_t our_key_val = 0;
	uint64_t one_key_val = 0;
	uint64_t file_key = 0;
	uint64_t holder;
	uint64_t other_holder = 0;
	uint64_t found_key_val;
	uint32_t found_key_gen;
	uint32_t our_key_gen = 0;
	uint32_t current_sanlock_gen = 0;
	uint64_t *found_keys;
	uint64_t *saved_keys = NULL;
	int found_our_key;
	int found_key_count;
	int saved_key_count = 0;
	int other_key_count = 0;
	int pv_count = 0;
	int pv_error_reg = 0;
	int pv_error_res = 0;
	int pv_no_reg = 0;
	int pv_no_res = 0;
	int pv_reg = 0;
	int pv_res_wear_local = 0;
	int pv_res_wear_other = 0;
	int pv_res_we_local = 0;
	int pv_res_we_other = 0;
	int pv_res_other_type = 0;
	int pv_res_local = 0;
	int pv_res_other = 0;
	int pv_multi_local_key = 0;
	int have_sanlock_gen = 0;
	int ki, kj, host_id_ki, key_matches;
	int prtype;

	if (vg_is_sanlock(vg) && !local_host_id) {
		log_error("No host_id configured.");
		return 0;
	}

	if (vg_is_sanlock(vg))
		local_key = NULL;

	if (!local_key && !local_host_id) {
		log_error("No pr_key or host_id configured.");
		return 0;
	}

	if (local_key) {
		if (!_parse_prkey(local_key, &our_key_val)) {
			log_error("Failed to parse local key %s.", local_key);
			return 0;
		}
	}

	if (local_host_id && vg->lock_type && !strcmp(vg->lock_type, "sanlock"))
		have_sanlock_gen = lockd_vg_is_started(cmd, vg, &current_sanlock_gen);

	dm_list_iterate_items(pvl, &vg->pvs) {
		pv_count++;

		if (!(dev = pvl->pv->dev))
			continue;
		if (dm_list_empty(&dev->aliases))
			continue;

		found_our_key = 0;
		found_key_val = 0;
		found_key_gen = 0;
		found_key_count = 0;
		found_keys = NULL;

		if (local_key) {
			if (!dev_find_key(cmd, dev, 1, our_key_val, &found_our_key, 0, NULL, 1, &found_key_count, &found_keys)) {
				log_error("Failed to read reservation keys from %s.", dev_name(dev));
				pv_error_reg++;
				continue;
			}
			if (!found_our_key) {
				pv_no_reg++;
			} else {
				found_key_val = our_key_val;
				pv_reg++;
			}
		} else {
			if (!dev_find_key(cmd, dev, 1, 0, NULL, local_host_id, &found_key_val, 1, &found_key_count, &found_keys)) {
				log_error("Failed to read reservation keys from %s.", dev_name(dev));
				pv_error_reg++;
				continue;
			}

			if (found_key_val && found_keys && found_key_count > 1) {
				uint64_t gen_key = 0;

				/*
				 * With multiple keys registered for the local
				 * host_id, prefer the key matching the current
				 * generation for a sanlock VG.  For any other VG
				 * (dlm or local), a key derived from host_id
				 * always has generation zero, so prefer that key.
				 */
				if (have_sanlock_gen && current_sanlock_gen)
					gen_key = _find_key_by_gen(found_keys, found_key_count, local_host_id, current_sanlock_gen);
				else if (!vg_is_sanlock(vg))
					gen_key = _find_key_by_gen(found_keys, found_key_count, local_host_id, 0);
				if (gen_key)
					found_key_val = gen_key;
			}

			if (!found_key_val) {
				pv_no_reg++;
			} else {
				found_our_key = 1;
				pv_reg++;

				if (!our_key_val)
					our_key_val = found_key_val;
				else if (our_key_val != found_key_val)
					log_warn("WARNING: Unexpected local key 0x%llx (previous 0x%llx) on %s.",
						 (unsigned long long) found_key_val, (unsigned long long) our_key_val, dev_name(dev));

				found_key_gen = PR_KEY_GEN(found_key_val);
				if (!our_key_gen)
					our_key_gen = found_key_gen;
				else if (found_key_gen != our_key_gen)
					log_warn("WARNING: Local key 0x%llx generation %u (expect %u) on %s.",
						 (unsigned long long) found_key_val, found_key_gen, our_key_gen, dev_name(dev));

				if (our_key_gen && (found_key_gen == our_key_gen))
					our_key_val = found_key_val;
			}
		}

		if (found_key_count) {
			if (!other_key_count)
				other_key_count = found_key_count;

			if (!vg_is_shared(vg) && (found_key_count > 1))
				log_warn("WARNING: Unexpected number of registered keys %d (expect 1) on %s.",
				 	 found_key_count, dev_name(dev));

			if (vg_is_shared(vg) && other_key_count && (found_key_count != other_key_count))
				log_warn("WARNING: Unexpected number of registered keys %d (vs %d) on %s.",
					  found_key_count, other_key_count, dev_name(dev));

			/* Check for any host_id with multiple registered keys */
			if (!local_key && found_keys && (found_key_count > 1)) {
				for (ki = 0; ki < found_key_count; ki++) {
					host_id_ki = PR_KEY_HOST_ID(found_keys[ki]);
					for (kj = 0; kj < ki; kj++) {
						if (host_id_ki == PR_KEY_HOST_ID(found_keys[kj]))
							break;
					}
					if (kj < ki)
						continue;
					key_matches = 0;
					for (kj = ki; kj < found_key_count; kj++) {
						if (host_id_ki == PR_KEY_HOST_ID(found_keys[kj]))
							key_matches++;
					}
					if (key_matches > 1) {
						char keybuf[256];
						_format_host_id_keys(found_keys, found_key_count, host_id_ki, keybuf, sizeof(keybuf));
						if (host_id_ki == local_host_id) {
							log_warn("WARNING: Multiple keys registered for local host_id %d on %s: %s.",
								 host_id_ki, dev_name(dev), keybuf);
							pv_multi_local_key++;
						} else {
							log_warn("WARNING: Multiple keys registered for host_id %d on %s: %s.",
								 host_id_ki, dev_name(dev), keybuf);
						}
					}
				}
			}

			if (!vg_is_shared(vg) && (found_key_count == 1) && found_keys) {
				if (!one_key_val)
					one_key_val = found_keys[0];
				else if (one_key_val != found_keys[0])
					log_warn("WARNING: Unexpected registered key 0x%llx (other 0x%llx) on %s.",
						 (unsigned long long) found_keys[0], (unsigned long long) one_key_val,
						 dev_name(dev));
			}

			if (vg_is_shared(vg) && !saved_keys && found_keys) {
				saved_keys = found_keys;
				saved_key_count = found_key_count;
				found_keys = NULL;
			}
		}

		if (found_keys)
			dm_pool_free(cmd->mem, found_keys);

		prtype = 0;
		holder = 0;

		if (!_dev_read_reservation(cmd, dev, &holder, &prtype)) {
			log_error("Failed to read reservation from %s.", dev_name(dev));
			pv_error_res++;
			continue;
		}

		if (!prtype && found_key_count)
			log_warn("WARNING: Registered keys without a reservation on %s.", dev_name(dev));

		if (!prtype) {
			pv_no_res++;
			continue;
		}

		if (prtype == PR_TYPE_WEAR) {
			if (found_our_key) {
				pv_res_wear_local++;
				if (found_key_count > 1)
					pv_res_wear_other++;
			} else if (found_key_count) {
				pv_res_wear_other++;
			}
		} else if ((prtype == PR_TYPE_WE) && found_key_val && (holder == found_key_val)) {
			pv_res_we_local++;
		} else if (prtype == PR_TYPE_WE) {
			pv_res_we_other++;

			if (!other_holder)
				other_holder = holder;
			else if (other_holder != holder)
				log_warn("WARNING: Unexpected reservation holder 0x%llx (other 0x%llx) on %s.",
					 (unsigned long long) holder, (unsigned long long) other_holder, dev_name(dev));
		} else {
			pv_res_other_type++;
			log_warn("WARNING: Unexpected reservation type %s on %s.",
				 _prtype_to_str(prtype), dev_name(dev));
		}

		if (vg_is_shared(vg)) {
			if (prtype != PR_TYPE_WEAR)
				log_warn("WARNING: Expected reservation type WEAR (found %s) for shared VG on %s.",
					 _prtype_to_str(prtype), dev_name(dev));
		} else {
			if ((prtype != PR_TYPE_WEAR) && dev_is_mpath(cmd, dev))
				log_warn("WARNING: Expected reservation type WEAR (found %s) for multipath on %s.",
					 _prtype_to_str(prtype), dev_name(dev));
		}
	}

	if (our_key_val && local_host_id &&
	    vg->lock_type && !strcmp(vg->lock_type, "sanlock") &&
	    !have_sanlock_gen)
		log_warn("WARNING: Skipped key generation check (VG not started).");
	else if (our_key_val && have_sanlock_gen && our_key_gen != current_sanlock_gen)
		log_warn("WARNING: Unexpected mismatch between local key generation %u and sanlock generation %u.",
			 our_key_gen, current_sanlock_gen);

	/* Summarize results for all devices */

	pv_res_local = pv_res_we_local + pv_res_wear_local;
	pv_res_other = pv_res_we_other + pv_res_wear_other;

	log_debug("pr_check pv_count %d error_reg %d error_res %d no_reg %d reg %d res: none %d wear_local %d wear_other %d we_local %d we_other %d other_type %d.",
		  pv_count, pv_error_reg, pv_error_res, pv_no_reg, pv_reg, pv_no_res, pv_res_wear_local, pv_res_wear_other, pv_res_we_local, pv_res_we_other, pv_res_other_type);

	if (!pv_reg) {
		if (local_host_id)
			log_print_unless_silent("key for local host is not registered (host_id %d)",
						local_host_id);
		else
			log_print_unless_silent("key for local host is not registered (0x%llx)",
						(unsigned long long) our_key_val);
	} else {
		if (pv_reg == pv_count)
			log_print_unless_silent("key for local host is registered: 0x%llx",
						(unsigned long long) our_key_val);
		else
			log_print_unless_silent("key for local host is registered on %d of %d devices: 0x%llx",
						pv_reg, pv_count, (unsigned long long) our_key_val);

		if (pv_no_reg)
			log_warn("WARNING: Key for local host is missing on %d of %d devices.", pv_no_reg, pv_count);
	}

	if (!vg_is_shared(vg) && one_key_val) {
		if (pv_res_local && (one_key_val != our_key_val))
			log_warn("WARNING: Unexpected mismatch between local key 0x%llx and one registered key 0x%llx.",
				 (unsigned long long) our_key_val,
				 (unsigned long long) one_key_val);
		if (pv_res_other && other_holder && (one_key_val != other_holder))
			log_warn("WARNING: Unexpected mismatch between holder key 0x%llx and one registered key 0x%llx.",
				 (unsigned long long) other_holder,
				 (unsigned long long) one_key_val);
		else if (one_key_val != our_key_val)
			log_print_unless_silent("key for other host is registered: 0x%llx",
						(unsigned long long) one_key_val);
	}

	if (vg_is_shared(vg)) {
		char *str;
		if (!saved_key_count)
			log_print_unless_silent("no keys registered");
		else if ((str = _key_vals_to_str(cmd, saved_key_count, saved_keys))) {
			log_print_unless_silent("keys for all registered hosts: %s", str);
			dm_pool_free(cmd->mem, str);
		}
	}

	if (saved_keys)
		dm_pool_free(cmd->mem, saved_keys);

	if (pv_multi_local_key) {
		log_warn("WARNING: Multiple keys are registered for local host_id %d.", local_host_id);
		log_warn("WARNING: Remove incorrect local PR keys: vgchange --persist remove --removekey <incorrect_key>.");
	}

	if (!pv_res_wear_local && !pv_res_wear_other && !pv_res_we_local && !pv_res_we_other)
		log_print_unless_silent("no reservation");

	if (!vg_is_shared(vg)) {
		if (pv_res_wear_local == pv_count)
			log_print_unless_silent("reservation WEAR for local host");
		else if (pv_res_wear_local)
			log_print_unless_silent("reservation WEAR for local host on %d of %d devices", pv_res_wear_local, pv_count);

		if (!pv_res_wear_local && pv_res_wear_other)
			log_print_unless_silent("reservation WEAR for other host");

		if (pv_res_wear_local && pv_res_wear_other)
			log_warn("WARNING: Unexpected WEAR reservation for other host.");
	} else {
		if (pv_res_wear_local || pv_res_wear_other)
			log_print_unless_silent("reservation WEAR for registered hosts");
	}

	if (pv_res_we_local == pv_count)
		log_print_unless_silent("reservation WE for local host");
	else if (pv_res_we_local)
		log_print_unless_silent("reservation WE for local host on %d of %d devices", pv_res_we_local, pv_count);

	if (pv_res_we_other == pv_count)
		log_print_unless_silent("reservation WE for other host");
	else if (pv_res_we_other)
		log_print_unless_silent("reservation WE for other host on %d of %d devices", pv_res_we_other, pv_count);

	if (pv_error_reg || pv_error_res || pv_no_reg || pv_no_res || pv_res_we_other || pv_res_other_type) {
		log_error("PR is not started.");
		return 0;
	} else if (pv_res_local == pv_count) {
		log_print_unless_silent("PR is started");
	} else {
		log_error("PR is not started.");
		return 0;
	}

	/* key file is an optimization, not strictly required, so don't fail command here */
	if (!_read_key_file(cmd, vg, NULL, &file_key, NULL, NULL) || (file_key != our_key_val)) {
		log_print_unless_silent("updating incorrect key file value 0x%llx to 0x%llx",
					(unsigned long long) file_key,
					(unsigned long long) our_key_val);
		if (!_write_key_file(cmd, vg, our_key_val))
			log_warn("WARNING: Failed to update key file.");
	}

	return 1;
}

static int _run_stop(struct cmd_context *cmd, struct volume_group *vg, struct dm_list *devs, char *our_key_str, int cleanup)
{
	const char *opts[3] = { "--vg", vg->name, NULL };
	int status;

	if (!dm_list_size(devs))
		return_0;

	if (!_run_lvmpersist(cmd, "stop", our_key_str, opts, 0, devs, &status)) {
		if (!cleanup)
			log_error("Persistent reservation stop failed: lvmpersist command error.");
		return 0;
	}

	return 1;
}

static int _run_clear(struct cmd_context *cmd, struct volume_group *vg, struct dm_list *devs, char *our_key_str)
{
	const char *opts[3] = { "--vg", vg->name, NULL };
	int status;

	if (!dm_list_size(devs))
		return_0;

	/* lvmpersist clear verifies that the reservation and keys are gone. */

	if (!_run_lvmpersist(cmd, "clear", our_key_str, opts, 0, devs, &status)) {
		log_error("Persistent reservation clear failed: lvmpersist command error.");
		return 0;
	}

	return 1;
}

/*
 * For vgremove, separate persist_stop into before and after parts:
 * - before cannot happen after normal vgremove, because the list
 * of PVs is no longer available.
 * - after cannot happen before normal vgremove, because removing the
 * reservation will prevent writing metadata for normal vgremove if
 * another host has a PR key registered (which may not happen in the
 * normal usage pattern, but is still possible.)
 */

int persist_finish_before(struct cmd_context *cmd, struct volume_group *vg, struct dm_list *devs, char **key)
{
	char our_key_buf[PR_KEY_BUF_SIZE] = { 0 };
	uint64_t our_key_val = 0;
	int ret;

	ret = _get_our_key_verified(cmd, vg, our_key_buf, &our_key_val);
	if (!ret)
		return_0;
	if (ret < 0)
		return 1;

	/*
	 * When removing a shared VG, verify that other hosts
	 * have stopped PR to avoid leaving dangling reservations.
	 *
	 * TODO: acquire, or upgrade to, an exclusive PR to prevent
	 * other hosts from trying to start the VG while it's being
	 * removed.
	 */
	if (vg_is_shared(vg)) {
		struct pv_list *pvl;
		struct device *dev;
		uint64_t *found_keys;
		int found_key_count;

		dm_list_iterate_items(pvl, &vg->pvs) {
			if (!(dev = pvl->pv->dev))
				continue;

			found_key_count = 0;
			found_keys = NULL;

			if (!dev_find_key(cmd, dev, 0, 0, NULL, 0, NULL, 1, &found_key_count, &found_keys)) {
				/* shouldn't happen */
				log_error("Failed to get PR keys from %s.", dev_name(dev));
				return 0;
			}
			if (found_keys)
				dm_pool_free(cmd->mem, found_keys);
			if (found_key_count > 1) {
				log_error("Found %d PR keys on %s.", found_key_count, dev_name(dev));
				log_error("Stop PR for VG %s on other hosts (vgchange --persist stop).", vg->name);
				return 0;
			}

		}
	}

	if (!pv_list_to_dev_list(cmd->mem, &vg->pvs, devs))
		return_0;

	if (!(*key = dm_pool_strdup(cmd->mem, our_key_buf)))
		return_0;

	return 1;
}

void persist_finish_after(struct cmd_context *cmd, struct volume_group *vg, struct dm_list *devs, char *key)
{
	if (!_run_stop(cmd, vg, devs, key, 0))
		stack;

	persist_key_file_remove(cmd, vg);
}

int persist_stop_devs(struct cmd_context *cmd, struct volume_group *vg, struct dm_list *stop_devs)
{
	char our_key_buf[PR_KEY_BUF_SIZE] = { 0 };
	uint64_t our_key_val = 0;
	int ret;

	ret = _get_our_key_verified(cmd, vg, our_key_buf, &our_key_val);
	if (!ret)
		return_0;
	if (ret < 0)
		return 1;

	if (!_run_stop(cmd, vg, stop_devs, our_key_buf, 0))
		return_0;

	return 1;
}

/*
 * vgreduce has removed these devs from the VG and finished writing them, so
 * the PR for the VG no longer applies to them.  Clear all PR state on them
 * (our key, the keys of other hosts using the VG, and the reservation) so that
 * the devs can be used by another VG.  Our key must still be registered to do
 * the clear.  This must be done after the last write to the devs.
 */

int persist_vgreduce_clear_devs(struct cmd_context *cmd, struct volume_group *vg,
				struct dm_list *clear_devs)
{
	char our_key_buf[PR_KEY_BUF_SIZE] = { 0 };
	uint64_t our_key_val = 0;
	int ret;

	ret = _get_our_key_verified(cmd, vg, our_key_buf, &our_key_val);
	if (!ret)
		return_0;
	if (ret < 0)
		return 1;

	if (!_run_clear(cmd, vg, clear_devs, our_key_buf))
		return_0;

	return 1;
}

int persist_stop(struct cmd_context *cmd, struct volume_group *vg)
{
	DM_LIST_INIT(devs);
	char *local_key = (char *)find_config_tree_str(cmd, local_pr_key_CFG, NULL);
	int local_host_id = find_config_tree_int(cmd, local_host_id_CFG, NULL);
	char our_key_buf[PR_KEY_BUF_SIZE] = { 0 };
	uint64_t our_key_val = 0;
	uint32_t cur_gen = 0;

	if (vg_is_sanlock(vg))
		local_key = NULL;

	if (!local_key && !local_host_id)
		return 1;

	if (lockd_vg_is_started(cmd, vg, &cur_gen) && !(cmd->lockopt & LOCKOPT_FORCE)) {
		log_error("VG %s locking should be stopped before PR (vgchange --lockstop)", vg->name);
		return 0;
	}

	if (!_get_our_key(cmd, vg, local_key, local_host_id, our_key_buf, &our_key_val))
		return_0;

	if (!pv_list_to_dev_list(cmd->mem, &vg->pvs, &devs))
		return_0;

	if (!_run_stop(cmd, vg, &devs, our_key_buf, 0))
		return_0;

	return 1;
}

int persist_upgrade_stop(struct cmd_context *cmd, struct volume_group *vg, uint64_t our_key_val)
{
	DM_LIST_INIT(devs);
	char our_key_buf[PR_KEY_BUF_SIZE] = { 0 };

	if (!pv_list_to_dev_list(cmd->mem, &vg->pvs, &devs))
		return_0;

	if (dm_snprintf(our_key_buf, sizeof(our_key_buf), "0x%llx",
			(unsigned long long) our_key_val) < 0)
		return_0;

	if (!_run_stop(cmd, vg, &devs, our_key_buf, 0))
		return_0;

	return 1;
}

/*
 * Host currently holds a normal sh access PR on shared VG,
 * and wants to switch to an ex access PR on that VG
 * (to prevent other hosts from using it while it's making
 * changes.)
 */

int persist_upgrade_ex(struct cmd_context *cmd, struct volume_group *vg, uint64_t *our_key_held)
{
	DM_LIST_INIT(devs);
	char *local_key = (char *)find_config_tree_str(cmd, local_pr_key_CFG, NULL);
	int local_host_id = find_config_tree_int(cmd, local_host_id_CFG, NULL);
	char our_key_buf[PR_KEY_BUF_SIZE] = { 0 };
	char new_key_buf[PR_KEY_BUF_SIZE] = { 0 };
	const char *opts[5] = { "--access", "ex", "--vg", vg->name, NULL };
	uint64_t our_key_val = 0;
	uint64_t new_key_val = 0;
	int pv_count;
	int status;
	int ret;

	ret = _get_our_key_verified(cmd, vg, our_key_buf, &our_key_val);
	if (!ret)
		return_0;
	if (ret < 0)
		return 1;

	if (!pv_list_to_dev_list(cmd->mem, &vg->pvs, &devs))
		return_0;

	log_debug("persist_upgrade_ex stop PR %s.", our_key_buf);

	if (!_run_stop(cmd, vg, &devs, our_key_buf, 0))
		return_0;

	if (vg_is_sanlock(vg))
		local_key = NULL;

	if (local_key) {
		new_key_val = our_key_val;
		memcpy(new_key_buf, our_key_buf, PR_KEY_BUF_SIZE);
	} else if (local_host_id) {
		/* The ex access key uses 0's in place of the generation number. */
		if (dm_snprintf(new_key_buf, sizeof(new_key_buf), "0x100000000000%04x",
				(unsigned) local_host_id) != 18) {
			log_error("Failed to format key string for host_id %d.", local_host_id);
			return 0;
		}
		if (!_parse_prkey(new_key_buf, &new_key_val)) {
			log_error("Failed to parse generated key %s.", new_key_buf);
			return 0;
		}
	}

	pv_count = dm_list_size(&devs);

	log_debug("persist_upgrade_ex start PR on %d devs with local key %llx.",
		  pv_count, (unsigned long long) new_key_val);

	if (!_run_lvmpersist(cmd, "start", new_key_buf, opts, (vg->pr & VG_PR_PTPL), &devs, &status)) {
		log_error("Persistent reservation exclusive start failed: lvmpersist command error.");
		log_error("(Use vgchange --persist stop to stop PR on other hosts).");

		/*
		 * The register may have succeeded before the reserve failed,
		 * so our new key may be left registered.  Remove it so a
		 * failed upgrade does not leave a key behind blocking other
		 * hosts.  (Stopping a key that is not registered is a no-op.)
		 */
		if (!_run_stop(cmd, vg, &devs, new_key_buf, 0))
			log_warn("Failed to remove PR key %s after failed exclusive start.", new_key_buf);

		return 0;
	}

	*our_key_held = new_key_val;

	return 1;
}

/*
 * Get the key used to protect devices that do not (yet) belong to a VG, e.g.
 * devs claimed by lock_global_devs, or new devs in vgcreate/vgextend before
 * the VG's own key is installed.  Writes the key string to key_buf, which
 * must be PR_KEY_BUF_SIZE.
 *
 * This differs from _get_our_key(), which gets the key for an existing VG:
 *
 * . There is no VG, so the key never has a generation: it is the configured
 *   local pr_key, or else the host_id key with generation 0
 *   (0x100000000000XXXX.)  _get_our_key() uses a generation for a sanlock VG
 *   (0x100000YYYYYYXXXX), taken from the key file or read from the devices.
 *   (_get_our_key_sanlock_start() creates a sanlock VG's first key.)
 *
 * . It reads no key file and no devices, so it is cheap and cannot fail
 *   because no key is registered yet.
 *
 * . It fails if neither pr_key nor host_id is configured, instead of
 *   continuing without a key.
 *
 * For a local VG or a non-sanlock shared VG, _get_our_key() returns this same
 * key, so the PR taken with this key can be kept as the VG's PR.
 */

static int _get_global_pr_key(struct cmd_context *cmd, char *key_buf)
{
	char *local_key = (char *)find_config_tree_str(cmd, local_pr_key_CFG, NULL);
	int local_host_id = find_config_tree_int(cmd, local_host_id_CFG, NULL);
	uint64_t key_val = 0;

	if (local_key) {
		if (!_parse_prkey(local_key, &key_val)) {
			log_error("Failed to parse local key %s.", local_key);
			return 0;
		}
		if (dm_snprintf(key_buf, PR_KEY_BUF_SIZE, "0x%llx",
				(unsigned long long)key_val) < 0)
			return_0;
		return 1;
	}

	if (!local_host_id) {
		log_error("No pr_key or host_id configured (see lvmlocal.conf).");
		return 0;
	}

	if (dm_snprintf(key_buf, PR_KEY_BUF_SIZE, "0x100000000000%04x",
			(unsigned)local_host_id) != 18) {
		log_error("Failed to format key string for host_id %d.", local_host_id);
		return 0;
	}

	if (!_parse_prkey(key_buf, &key_val)) {
		log_error("Failed to parse generated key %s.", key_buf);
		return 0;
	}

	return 1;
}

/*
 * Whether a global PR key can be derived from lvm config (local/pr_key or
 * local/host_id), i.e. whether _get_global_pr_key() would succeed.  Reads
 * no devices and logs nothing; used to check if PR can be used before a
 * global mode that uses PR is selected.
 */
int persist_key_available(struct cmd_context *cmd)
{
	char *local_key = (char *)find_config_tree_str(cmd, local_pr_key_CFG, NULL);
	uint64_t key_val = 0;

	if (local_key)
		return _parse_prkey(local_key, &key_val);

	return find_config_tree_int(cmd, local_host_id_CFG, NULL) != 0;
}

/*
 * lock_global_devs() is eventually followed by unlock_global_devs().
 * When lock_ acquired PR on the devs, then unlock_ releases the PR.
 *
 * Calling _skip_unlock_global_devs() between lock_ and unlock_ tells
 * unlock to skip releasing the PR.  It does this because the PR has
 * been handed off to the VG to use for VG protection instead of
 * global device protection.
 *
 * The update functions stop the PR key that lock_global_devs() took on the
 * devs, and then start PR with potentially new key and mode to match the
 * requirements for the ongoing operation of the VG (although the key/mode
 * could be the same as was used by lock_global_devs.)
 * Tell unlock_global_devs() to not stop PR which has now been handed off
 * to remain on the VG during normal operation.
 */

static void _skip_unlock_global_devs(struct cmd_context *cmd)
{
	if (cmd->global_devs.held == GLOBAL_DEVS_PR)
		cmd->global_devs.handed_off = 1;
}

/*
 * Remember the PR key that persist_vgcreate_begin/persist_vgextend_begin
 * registered, so that it can be stopped if the command fails before the
 * PR is handed off to the VG.
 */
static void _begin_pr_save(struct cmd_context *cmd, const char *key)
{
	dm_strncpy(cmd->global_devs.begin_key, key, sizeof(cmd->global_devs.begin_key));
	cmd->global_devs.begin_pr = 1;
}

/*
 * Start PR on devices that are being used for vgcreate.
 * This is somewhat awkward because it happens early in
 * the vgcreate command, before PVs are initialized, and
 * before a 'vg' struct exists.
 *
 * For shared VGs, we use an ex access PR (like local VGs),
 * then at the end of vgcreate, in persist_vgcreate_update,
 * change the PR sh access (standard for shared VGs.)
 */

int persist_vgcreate_begin(struct cmd_context *cmd, const char *vg_name,
			   uint32_t set_flags, struct dm_list *devs)
{
	char our_key_buf[PR_KEY_BUF_SIZE] = { 0 };
	const char *opts[5] = { "--access", "ex", "--vg", vg_name, NULL };
	int pv_count;
	int status;

	if (_persist_policy_none(cmd))
		return 0;

	persist_key_file_remove_name(cmd, vg_name);

	if (!_get_global_pr_key(cmd, our_key_buf))
		return_0;

	pv_count = dm_list_size(devs);

	log_debug("Start PR on %d devs with local key %s.", pv_count, our_key_buf);

	if (!_run_lvmpersist(cmd, "start", our_key_buf, opts, (set_flags & SETPR_PTPL), devs, &status)) {
		log_error("Persistent reservation start failed: lvmpersist command error.");
		return 0;
	}

	_begin_pr_save(cmd, our_key_buf);

	return 1;
}

/*
 * Check if the devs can be protected with PR.
 * Returns 1 and sets *all_support if every dev supports PR and no PR key
 * is registered on any of them.  Returns 1 with *all_support 0 if no dev
 * supports PR.  Returns 0 on error: some but not all devs support PR, a
 * dev's PR state cannot be read, or a PR key is registered.
 */
static int _persist_global_devices_check(struct cmd_context *cmd, struct dm_list *devs,
					 int *all_support)
{
	struct device_list *devl;
	uint64_t *keys = NULL;
	int key_count = 0;
	int any_support = 0;
	int i;

	dm_list_iterate_items(devl, devs) {
		if (dev_allow_pr(cmd, devl->dev)) {
			any_support = 1;
			break;
		}
	}

	if (!any_support) {
		*all_support = 0;
		return 1;
	}

	dm_list_iterate_items(devl, devs) {
		if (!dev_allow_pr(cmd, devl->dev)) {
			log_error("Cannot protect devices: %s does not support persistent reservation, which all devices must support.", dev_name(devl->dev));
			return 0;
		}

		if (!dev_find_key(cmd, devl->dev, 1, 0, NULL, 0, NULL, 1, &key_count, &keys)) {
			log_error("Failed to access persistent reservation on %s.", dev_name(devl->dev));
			return 0;
		}

		if (key_count) {
			log_error("Cannot use device %s: %d PR key(s) are registered.", dev_name(devl->dev), key_count);
			for (i = 0; (i < key_count) && keys; i++)
				log_error("  registered key 0x%llx", (unsigned long long) keys[i]);
			log_error("The device may be in use by another host, or a key may remain");
			log_error("from a host that failed while claiming the device.");
			log_error("See lvmpersist options read, remove, clear.");
			goto bad;
		}

		if (keys) {
			dm_pool_free(cmd->mem, keys);
			keys = NULL;
		}
	}

	*all_support = 1;
	return 1;

bad:
	if (keys)
		dm_pool_free(cmd->mem, keys);
	return 0;
}

/*
 * Claim the devs with PR (register our key, verify no other host has a
 * key registered, then reserve).  See persist_global_devices_lock.
 */
int persist_global_devices(struct cmd_context *cmd, struct dm_list *devs)
{
	const char *opts[4] = { "--claim", "--access", "ex", NULL };
	char key_buf[PR_KEY_BUF_SIZE] = { 0 };
	int status;

	if (!dm_list_size(devs))
		return_0;

	if (!_get_global_pr_key(cmd, key_buf))
		return_0;

	/*
	 * --access ex translates to PR type WE on scsi/nvme and WEAR on mpath.
	 * PR type WE is sufficient without the --claim check for scsi/nvme devices,
	 * but doesn't work for mpath devices where we cannot use WE (i/o fails to
	 * the mpath device with WE).  PR type WEAR does not provide mutual exclusion,
	 * so it requires the --claim check that limits registrations to one, which
	 * gives us the necessary mutual exclusion.
	 *
	 * --claim makes lvmpersist register our key on the devs, then verify
	 * that no key from another host is registered, before reserving.
	 * Registering our key is the linearization point of the claim: a
	 * competing host either sees our key in its own check (and fails),
	 * or we see its key here (and fail).  This provides mutual exclusion
	 * between hosts without relying on the reservation type.  lvmpersist
	 * unregisters our key and exits with status 2 on a claim conflict.
	 */

	if (!_run_lvmpersist(cmd, "start", key_buf, opts, 0, devs, &status)) {
		if (status == 2) {
			/* hosts may have failed while claiming leaving stale keys in place */
			log_error("Cannot use devices for a new VG: PR keys from another host are registered.");
			log_error("The devices may be in use by another host, or stale keys may need to be cleared.");
			log_error("See lvmpersist options read, remove.");
		} else {
			log_error("Global persistent reservation start failed: lvmpersist command error.");
		}
		return 0;
	}

	return 1;
}

/*
 * Claim the devs with PR if they all support PR.
 * Returns 1 with *used_pr 1 if PR was taken on all devs.
 * Returns 1 with *used_pr 0 if no dev supports PR (or there are no devs).
 * Returns 0 on error, which includes only some devices support PR.
 */
int persist_global_devices_lock(struct cmd_context *cmd, struct dm_list *devs, int *used_pr)
{
	int all_support = 0;

	*used_pr = 0;

	if (!devs || dm_list_empty(devs))
		return 1;

	if (!_persist_global_devices_check(cmd, devs, &all_support))
		return 0;

	if (!all_support)
		return 1;

	if (!persist_global_devices(cmd, devs)) {
		/* lvmpersist start --claim unregisters our key on a claim
		 * conflict or reserve failure, but not for every failure
		 * mode (e.g. a failed register), so remove our key here.
		 * This is benign when the key is not registered. */
		if (!persist_global_devices_release(cmd, devs)) {
			log_error("Failed to stop PR on devices after failed PR start.");
			log_error("See lvmpersist options read, stop.");
		}
		return 0;
	}

	*used_pr = 1;

	return 1;
}

int persist_global_devices_release(struct cmd_context *cmd, struct dm_list *devs)
{
	char key_buf[PR_KEY_BUF_SIZE] = { 0 };
	int status;

	if (!dm_list_size(devs))
		return_0;

	if (!_get_global_pr_key(cmd, key_buf))
		return_0;

	if (!_run_lvmpersist(cmd, "stop", key_buf, NULL, 0, devs, &status)) {
		log_error("Global persistent reservation stop failed: lvmpersist command error.");
		return 0;
	}

	return 1;
}

/*
 * Common function shared by persist_vgextend_begin, persist_vgcreate_begin.
 *
 * Stop a PR key that persist_vgextend_begin/persist_vgcreate_begin registered,
 * unless the PR has been handed off to the VG (in which case begin_pr was set
 * to 0.)
 *
 * Stopping a key that is not registered on a device is a no-op success, so it is
 * safe to call this with a device list that includes devices the key was never
 * registered on.
 *
 * (Must be called before unlock_global_devs which zeroes cmd->global_devs.)
 */
static int _persist_command_end(struct cmd_context *cmd, struct dm_list *devs)
{
	const char *key = cmd->global_devs.begin_key;
	int status;

	if (!key || !key[0])
		return 1;

	if (!devs || !dm_list_size(devs))
		return 1;

	if (!_run_lvmpersist(cmd, "stop", key, NULL, 0, devs, &status)) {
		log_error("Persistent reservation stop failed: lvmpersist command error.");
		log_error("PR key %s remains registered.", key);
		log_error("See lvmpersist options read, stop.");
		return 0;
	}

	return 1;
}

/*
 * persist_cmd_begin -> [persist_cmd_keep] -> persist_cmd_end
 *
 * ("cmd" is either vgcreate or vgextend; both use the same pattern)
 *
 * . persist_vgextend_begin() is eventually followed by persist_vgextend_end()
 * . persist_vgcreate_begin() is eventually followed by persist_vgcreate_end()
 * . persist_vgextend_keep() may be called between persist_vgextend_begin() and persist_vgextend_end().
 * . persist_vgcreate_keep() may be called between persist_vgcreate_begin() and persist_vgcreate_end().
 *
 * _begin acquires PR on dev_args
 * _end   releases PR on dev_args
 * _keep  when called, keep tells _end to skip releasing PR on dev_args,
 *        i.e. to keep the PR on dev_args because the PR has been handed
 *        off to the VG to be used for continued VG protection.
 *
 * _keep: the PR key that _begin registered has become the VG's PR
 * (the VG is written and will keep it), so _end should not stop it.
 */

int persist_vgextend_end(struct cmd_context *cmd, struct dm_list *devs)
{
	/* _begin did not acquire PR, or _keep was called to hand PR off to the VG */
	if (!cmd->global_devs.begin_pr)
		return 1;

	return _persist_command_end(cmd, devs);
}

int persist_vgcreate_end(struct cmd_context *cmd, struct dm_list *devs)
{
	/* _begin did not acquire PR, or _keep was called to hand PR off to the VG */
	if (!cmd->global_devs.begin_pr)
		return 1;

	return _persist_command_end(cmd, devs);
}

void persist_vgextend_keep(struct cmd_context *cmd)
{
	/* hand PR off to the VG, tells _end to not release it */
	cmd->global_devs.begin_pr = 0;
}

void persist_vgcreate_keep(struct cmd_context *cmd)
{
	/* hand PR off to the VG, tells _end to not release it */
	cmd->global_devs.begin_pr = 0;
}

/*
 * At the start of creating a VG that will use PR, before writing anything, PR
 * is started on the devices with an ex access PR, either by
 * persist_vgcreate_begin(), or by lock_global_devs() (which holds a WE PR with
 * the global key, in which case persist_vgcreate_begin() is not used.)
 * At the end of creating the VG (after initializing PVs and writing VG
 * metadata), persist_vgcreate_update() removes the ex access PR (typically WE),
 * and starts the PR that the new VG should have:
 *
 * - a shared VG: the normal sh access PR (typically WEAR), allowing other
 *   hosts to also use the new VG.
 *
 * - a local VG: an ex access PR (WE, or WEAR for mpath devs), with ptpl if
 *   requested.  This is only needed if the PR was started by lock_global_devs,
 *   which does not use ptpl or WEAR.  If the PR was started by
 *   persist_vgcreate_begin, it is already the PR that a local VG should have.
 *
 * start_pr is set if the vgcreate command wants PR started.
 */
int persist_vgcreate_update(struct cmd_context *cmd, struct volume_group *vg,
			    uint32_t set_flags, int start_pr)
{
	DM_LIST_INIT(devs);
	char *local_key = (char *)find_config_tree_str(cmd, local_pr_key_CFG, NULL);
	int local_host_id = find_config_tree_int(cmd, local_host_id_CFG, NULL);
	char our_key_buf[PR_KEY_BUF_SIZE] = { 0 };
	char our_key_buf_stop[PR_KEY_BUF_SIZE] = { 0 };
	const char *access_str = vg_is_shared(vg) ? "sh" : "ex";
	const char *opts[5] = { "--access", access_str, "--vg", vg->name, NULL };
	uint64_t our_key_val = 0;
	uint64_t our_key_val_stop = 0;
	int pv_count;
	int status;
	int stop_done = 0;

	if (!start_pr)
		return 1;

	/*
	 * A local VG keeps the PR in place that was started from persist_vgcreate_begin.
	 */
	if (!vg_is_shared(vg) && (cmd->global_devs.held != GLOBAL_DEVS_PR)) {
		persist_vgcreate_keep(cmd);
		return 1;
	}

	if (vg_is_sanlock(vg)) {
		if (!local_host_id)
			return_0;
		if (dm_snprintf(our_key_buf, sizeof(our_key_buf), "0x100000%06x%04x",
				1U, (unsigned) local_host_id) != 18) {
			log_error("Failed to format key string for host_id %d.", local_host_id);
			return 0;
		}
		if (!_parse_prkey(our_key_buf, &our_key_val)) {
			log_error("Failed to parse generated key %s.", our_key_buf);
			return 0;
		}
	} else if (local_key) {
		if (!_parse_prkey(local_key, &our_key_val)) {
			log_error("Failed to parse local key %s.", local_key);
			return 0;
		}
		if (dm_snprintf(our_key_buf, sizeof(our_key_buf), "0x%llx",
				(unsigned long long) our_key_val) < 0)
			return_0;
	} else if (local_host_id) {
		if (dm_snprintf(our_key_buf, sizeof(our_key_buf), "0x100000000000%04x",
				(unsigned) local_host_id) != 18) {
			log_error("Failed to format key string for host_id %d.", local_host_id);
			return 0;
		}
		if (!_parse_prkey(our_key_buf, &our_key_val)) {
			log_error("Failed to parse generated key %s.", our_key_buf);
			return 0;
		}
	} else {
		log_error("No PR key source.");
		return 0;
	}

	/*
	 * If local_key is set, it was used in persist_vgcreate_begin, even if
	 * a sanlock VG was created and now in update uses host_id for the key.
	 */
	if (local_key) {
		if (!_parse_prkey(local_key, &our_key_val_stop)) {
			log_error("Failed to parse local key %s.", local_key);
			return 0;
		}
		if (dm_snprintf(our_key_buf_stop, sizeof(our_key_buf_stop), "0x%llx",
				(unsigned long long) our_key_val_stop) < 0)
			return_0;
	} else if (local_host_id) {
		/* The key used in persist_vgcreate_begin did not include gen 1. */
		if (dm_snprintf(our_key_buf_stop, sizeof(our_key_buf_stop), "0x100000000000%04x", (unsigned) local_host_id) != 18) {
			log_error("Failed to format key string for host_id %d.", local_host_id);
			return 0;
		}
	}

	if (!pv_list_to_dev_list(cmd->mem, &vg->pvs, &devs))
		return_0;

	pv_count = dm_list_size(&devs);

	log_debug("Stop PR on %d devs with local key %s.", pv_count, our_key_buf_stop);

	/*
	 * lock_global_devs registered the global key on these devs (when PR is
	 * being used for global locking), and that key is stopped here, so that
	 * the VG's own PR can be started below.
	 * (When PR is not used for global locking, persist_vgcreate_begin has
	 * registered the global key instead of lock_global_devs.)
	 *
	 * After the global key has been stopped, mark it "handed off" so that
	 * unlock_global_devs will no longer attempt to stop it.  It's handed
	 * off to the VG, so VG-oriented commands become responsible for managing
	 * the PR, not global-locking.
	 *
	 * If this stop fails, we don't set handed off, and attempt the PR start
	 * for the VG PR below.  If that VG start fails, then the error path at
	 * the end of the command would call unlock_global_devs which would again
	 * attempt to stop the global key (since handed off is not set.)
	 * If that PR start succeeds, after this PR stop fails, then we may be
	 * left with an extra registered key that we don't want (see below.)
	 */
	if (!_run_stop(cmd, vg, &devs, our_key_buf_stop, 0)) {
		log_warn("WARNING: failed to stop PR with key %s.", our_key_buf_stop);
	} else {
		stop_done = 1;
		_skip_unlock_global_devs(cmd); /* unlock_global_devs shouldn't release the PR */
		cmd->global_devs.begin_pr = 0; /* persist_vgcreate_end shouldn't release the PR */
	}

	log_debug("Start PR on %d devs with local key %llx.",
		  pv_count, (unsigned long long) our_key_val);

	if (!_run_lvmpersist(cmd, "start", our_key_buf, opts, (set_flags & SETPR_PTPL), &devs, &status)) {
		log_error("Persistent reservation start failed: lvmpersist command error.");
		return 0;
	}

	/*
	 * VG PR start succeeded, the PR that the VG should have is in place.
	 *
	 * The PR now "belongs" to the VG, and no longer "belongs" to
	 * lock_global_devs or persist_vgcreate_begin (either of which
	 * may have originally acquired the PR).  So, unlock_global_devs
	 * or persist_vgcreate_end should not attempt to release the PR.
	 */
	_skip_unlock_global_devs(cmd); /* unlock_global_devs shouldn't release the PR */
	cmd->global_devs.begin_pr = 0; /* persist_vgcreate_end shouldn't release the PR */

	/*
	 * Unusual error case: the stop above failed, so the PR key that was
	 * acquired from lock_global_dev or persist_vgcreate_begin may still
	 * be registered.  It is left in place rather than checked and
	 * retried: the stop just failed and a retry would most likely fail
	 * the same way, and the key does not affect the VG PR that was just
	 * started.  The user is warned to remove it, since a registered key
	 * can block the devices from being claimed for a new VG (see
	 * lvmpersist read, remove.)
	 *
	 * The key that failed to stop above was likely different from the VG PR
	 * key that is now registered (although it could potentially have been the
	 * same, making this error case a moot point, thus the strcmp here.)
	 */
	if (!stop_done && strcmp(our_key_buf, our_key_buf_stop)) {
		log_warn("WARNING: Failed to stop PR key %s; check if registered and manually remove.",
			 our_key_buf_stop);
	}

	/* key file is an optimization, not an error condition */
	if (vg_is_shared(vg) && !_write_key_file(cmd, vg, our_key_val))
		stack;

	return 1;
}

int persist_vgextend_begin(struct cmd_context *cmd, struct volume_group *vg,
			   struct dm_list *devs)
{
	struct device_list *devl;
	struct device *dev = NULL;
	uint64_t our_key_val = 0;
	char our_key_buf[PR_KEY_BUF_SIZE] = { 0 };
	const char *access_str = vg_is_shared(vg) ? "sh" : "ex";
	const char *opts[5] = { "--access", access_str, "--vg", vg->name, NULL };
	int status;
	int pv_count = 0;
	int errors = 0;
	int not_found = 0;
	int found = 0;
	int ret;

	if (_persist_policy_none(cmd))
		return 0;

	ret = _get_our_key_verified(cmd, vg, our_key_buf, &our_key_val);
	if (ret <= 0) {
		if (ret < 0)
			log_error("No pr_key or host_id configured (see lvmlocal.conf).");
		return 0;
	}

	dm_list_iterate_items(devl, devs) {
		dev = devl->dev;
		if (!dev_allow_pr(cmd, dev)) {
			log_error("Persistent reservation not supported for device type %s.", dev_name(dev));
			return 0;
		}
	}

	/*
	 * The new devs must not have any PR keys registered: this function
	 * starts PR on them itself, and an existing key means the dev may
	 * be in use by another host, or a key remains from a host that
	 * failed while using the dev.  When global PR protection is in use
	 * (lvmlockd global mode 2), the claim in lock_global_devs has
	 * already rejected devs with registered keys.
	 */
	dm_list_iterate_items(devl, devs) {
		int key_count = 0;

		if (!dev_find_key(cmd, devl->dev, 1, 0, NULL, 0, NULL, 1, &key_count, NULL)) {
			log_error("Failed to access persistent reservation on %s.", dev_name(devl->dev));
			return 0;
		}

		if (key_count) {
			log_error("Cannot use device %s: %d PR key(s) are registered.", dev_name(devl->dev), key_count);
			log_error("The device may be in use by another host, or a key may remain");
			log_error("from a host that failed while using the device.");
			log_error("See lvmpersist options read, remove, clear, stop.");
			return 0;
		}
	}

	dm_list_iterate_items(devl, devs) {
		dev = devl->dev;
		if (dm_list_empty(&dev->aliases))
			continue;
		pv_count++;
	}
	if (!pv_count)
		return_0;

	log_debug("Start PR on %d new devs with local key %llx.",
		  pv_count, (unsigned long long) our_key_val);

	if (!_run_lvmpersist(cmd, "start", our_key_buf, opts, (vg->pr & VG_PR_PTPL), devs, &status)) {
		log_error("Persistent reservation start failed: lvmpersist command error.");
		return 0;
	}

	/*
	 * Save the key before verifying the registration so that
	 * a partial registration can be cleaned up on error path.
	 */
	_begin_pr_save(cmd, our_key_buf);

	dm_list_iterate_items(devl, devs) {
		dev = devl->dev;
		if (dm_list_empty(&dev->aliases))
			continue;

		found = 0;

		if (!dev_find_key(cmd, dev, 0, our_key_val, &found, 0, NULL, 0, NULL, NULL)) {
			log_error("Failed to read persistent reservation key on %s.", dev_name(dev));
			errors++;
			continue;
		}

		if (!found)
			not_found++;
	}

	if (not_found || errors)
		return 0;

	/*
	 * If this is a shared VG, the user must start PR on the new devs
	 * by rerunning vgchange --persist start vg (on all hosts). Until
	 * they do that, their persist_is_started_gen() check will fail,
	 * preventing them from modifying or activating the extended VG.
	 */

	if (vg_is_shared(vg))
		log_warn("WARNING: \"vgchange --persist start %s\" is required on other hosts using this VG.", vg->name);

	return 1;
}

int persist_vgextend_update(struct cmd_context *cmd, struct volume_group *vg,
			    struct dm_list *devs)
{
	char global_key_buf[PR_KEY_BUF_SIZE] = { 0 };
	char our_key_buf[PR_KEY_BUF_SIZE] = { 0 };
	int ret;

	/*
	 * Update the PR on newly extended devs.
	 * lock_global_devs already took WE PR, and the PR may need to
	 * be updated to a different PR type (WE to WEAR, i.e. for a shared
	 * VG, or mpath devs), and the PR key may need to be updated to
	 * include the proper sanlock generation.
	 *
	 * - all devs in a shared vg need PR type WEAR
	 * - for devs in a local vg, only new mpath devs need WEAR,
	 *   the other new devs can keep using WE as used by lock_global_devs,
	 *   although the PR key probably requires updating
	 * - WE needs to be released before WEAR is acquired
	 * - the WE -> WEAR transition happens after vg_write/vg_commit so
	 *   that releasing the WE does not leave the device exposed and
	 *   unprotected for a short window
	 */
	if (!_get_global_pr_key(cmd, global_key_buf))
		return_0;

	if (!_run_stop(cmd, vg, devs, global_key_buf, 0))
		return_0;

	/*
	 * With the global key stopped, mark it handed off so that
	 * unlock_global_devs will not attempt to stop it.
	 */
	_skip_unlock_global_devs(cmd);

	ret = _get_our_key_verified(cmd, vg, our_key_buf, NULL);
	if (ret <= 0)
		return 0;

	/* Start again with a new key/mode. */
	if (persist_vgextend_begin(cmd, vg, devs)) {
		persist_vgextend_keep(cmd);
		return 1;
	}

	/* Start may have installed the VG key on only some of the new devs. */
	if (!_run_stop(cmd, vg, devs, our_key_buf, 1))
		log_warn("WARNING: failed to stop PR with key %s on new devices.", our_key_buf);

	return 0;
}

/* Start PR on a VG, i.e. for each PV register local key and add reservation. */

int persist_start(struct cmd_context *cmd, struct volume_group *vg,
		  const char *remkey, const char *update_our_key)
{
	char *local_key = (char *)find_config_tree_str(cmd, local_pr_key_CFG, NULL);
	int local_host_id = find_config_tree_int(cmd, local_host_id_CFG, NULL);
	struct pv_list *pvl;
	struct device *dev;
	DM_LIST_INIT(devs);
	uint64_t our_key_val = 0;
	uint64_t rem_key_val = 0;
	char our_key_buf[PR_KEY_BUF_SIZE] = { 0 };
	char rem_key_buf[PR_KEY_BUF_SIZE] = { 0 };
	const char *access_str = vg_is_shared(vg) ? "sh" : "ex";
	const char *opts[7];
	uint64_t holder = 0;
	int partial_reg = 0;
	int prtype;
	int num_opts = 0;
	int pv_count = 0;
	int missing_count = 0;
	int status;

	if (_persist_policy_none(cmd))
		return 0;

	if (update_our_key) {
		memcpy(our_key_buf, update_our_key, PR_KEY_BUF_SIZE);
		if (!_parse_prkey(our_key_buf, &our_key_val))
			return_0;
		goto key_done;
	}

	if (vg_is_sanlock(vg) && !local_host_id) {
		log_error("No host_id configured.");
		return 0;
	}

	if (vg_is_sanlock(vg))
		local_key = NULL;

	if (!local_key && !local_host_id) {
		log_error("No pr_key or host_id configured (see lvmlocal.conf).");
		return 0;
	}

	if (remkey) {
		if (!_parse_prkey(remkey, &rem_key_val)) {
			log_error("Invalid removekey value: %s.", remkey);
			return 0;
		}
		if (dm_snprintf(rem_key_buf, sizeof(rem_key_buf), "0x%llx",
				(unsigned long long) rem_key_val) < 0)
			return_0;
	}

	if (!local_key && local_host_id && vg->lock_type && !strcmp(vg->lock_type, "sanlock")) {
		if (!_get_our_key_sanlock_start(cmd, vg, local_host_id, our_key_buf, &our_key_val)) {
			log_error("Failed to create a local key.");
			return 0;
		}
	} else {
		if (!_get_our_key(cmd, vg, local_key, local_host_id, our_key_buf, &our_key_val)) {
			log_error("Failed to create a local key.");
			return 0;
		}
	}

 key_done:

	dm_list_iterate_items(pvl, &vg->pvs) {
		if (!(dev = pvl->pv->dev)) {
			missing_count++;
			continue;
		}
		if (!dev_allow_pr(cmd, dev)) {
			log_error("Persistent reservation not supported for device type %s.", dev_name(dev));
			return 0;
		}
		pv_count++;
	}
	if (!pv_count)
		return_0;

	/*
	 * Starting with removekey is a fencing operation, like
	 * persist_remove(): the other host's key and reservation must
	 * be removed from all PV devices.  If any PV device is missing,
	 * the other host may retain its key on that device and still do
	 * I/O, so the start must fail.  Fail before changing any PR
	 * state: lvmpersist start --removekey requires the key on every
	 * device, so a partial takeover could not be repeated once the
	 * missing device returns.  A command that has been told to
	 * handle missing PVs (--majoritypvs) accepts the incomplete
	 * takeover.
	 */
	if (remkey && missing_count && !cmd->handles_missing_pvs) {
		log_error("Cannot start PR and remove key %s: %d PV device(s) missing in VG %s.",
			  rem_key_buf, missing_count, vg->name);
		return 0;
	}

	/*
	 * Enforce one host being started at a time for ex access,
	 * by first checking if another host is currently started.
	 * (This doesn't apply for starting+removing another key.)
	 * When WE is used, the WE type would cause another host
	 * starting to fail, so this check is not strictly needed
	 * for WE, but WEAR can be used (for mpath), and the WEAR
	 * type does not prevent multiple hosts from starting, so
	 * enforce the behavior consistently here by limiting lvm
	 * usage.
	 */
	if (!strcmp(access_str, "ex") && !remkey && !update_our_key) {
		uint64_t found_key_val;
		int found_our_key;
		int found_key_count;
		uint64_t found_key_print = 0;
		uint64_t *found_keys;

		dm_list_iterate_items(pvl, &vg->pvs) {
			if (!(dev = pvl->pv->dev))
				continue;

			found_key_val = 0;
			found_our_key = 0;
			found_key_count = 0;
			found_keys = NULL;

			if (!local_key && local_host_id) {
				if (!dev_find_key(cmd, dev, 0, 0, NULL, local_host_id, &found_key_val, 1, &found_key_count, &found_keys)) {
					log_error("Failed to read keys on %s.", dev_name(dev));
					return 0;
				}
				if (found_key_val)
					found_our_key = 1;
			} else {
				if (!dev_find_key(cmd, dev, 0, our_key_val, &found_our_key, 0, NULL, 1, &found_key_count, &found_keys)) {
					log_error("Failed to read keys on %s.", dev_name(dev));
					return 0;
				}
			}

			if (found_keys) {
				found_key_print = found_keys[0];
				dm_pool_free(cmd->mem, found_keys);
			}

			/* If our key is already found, then allow start even if others exist. */
			if (found_our_key)
				break;

			if (found_key_count) {
				log_error("Persistent reservation is started by another key (0x%llx).",
					  (unsigned long long) found_key_print);
				return 0;
			}
		}
	}

	log_debug("Start PR on %d devs with local key %llx.",
		  pv_count, (unsigned long long) our_key_val);

	opts[num_opts++] = "--access";
	opts[num_opts++] = access_str;
	opts[num_opts++] = "--vg";
	opts[num_opts++] = vg->name;
	if (remkey) {
		opts[num_opts++] = "--removekey";
		opts[num_opts++] = rem_key_buf;
	}
	opts[num_opts] = NULL;

	/*
	 * The list of devices is already known here, so by supplying them,
	 * lvmpersist can avoid running another lvm command to get the list
	 * from the VG name.  We still provide the VG name so that lvmpersist
	 * can use it in log messages.
	 */

	if (!pv_list_to_dev_list(cmd->mem, &vg->pvs, &devs))
		return_0;

	if (!_run_lvmpersist(cmd, "start", our_key_buf, opts, (vg->pr & VG_PR_PTPL), &devs, &status)) {
		log_error("Persistent reservation start failed: lvmpersist command error.");
		return 0;
	}

	/* Verify */

	if (!_vg_is_registered_by_key(cmd, vg, our_key_val, &partial_reg)) {
		log_error("Persistent reservation start failed: local key 0x%llx is not registered.",
			  (unsigned long long) our_key_val);
		return 0;
	}

	if (partial_reg) {
		log_error("Persistent reservation start failed: local key 0x%llx is partially registered.",
			  (unsigned long long) our_key_val);
		return 0;
	}

	dm_list_iterate_items(pvl, &vg->pvs) {
		if (!(dev = pvl->pv->dev))
			continue;
		if (dm_list_empty(&dev->aliases))
			continue;

		prtype = 0;
		holder = 0;

		if (!_dev_read_reservation(cmd, dev, &holder, &prtype)) {
			log_error("Persistent reservation start failed: cannot read reservation on %s.",
				  dev_name(dev));
			return 0;
		}

		if (!prtype) {
			log_error("Persistent reservation start failed: no reservation on %s.",
				  dev_name(dev));
			return 0;
		}

		if ((prtype != PR_TYPE_WE) && (prtype != PR_TYPE_WEAR)) {
			log_error("Persistent reservation start failed: wrong type (%s) on %s.",
				  _prtype_to_str(prtype), dev_name(dev));
			return 0;
		}

		if ((prtype == PR_TYPE_WE) && (holder != our_key_val)) {
			log_error("Persistent reservation start failed: other holder (0x%llx) on %s.",
				  (unsigned long long) holder, dev_name(dev));
			return 0;
		}

		if (vg_is_shared(vg)) {
			if (prtype != PR_TYPE_WEAR)
				log_warn("WARNING: Expected prtype WEAR for shared VG on %s.", dev_name(dev));
		} else {
			if ((prtype != PR_TYPE_WE) && !dev_is_mpath(cmd, dev))
				log_warn("WARNING: Expected prtype WE on %s.", dev_name(dev));
		}
	}

	/* key file is an optimization, not an error condition */
	if (!_write_key_file(cmd, vg, our_key_val))
		stack;

	return 1;
}

int persist_remove(struct cmd_context *cmd, struct volume_group *vg, const char *remkey)
{
	char *local_key = (char *)find_config_tree_str(cmd, local_pr_key_CFG, NULL);
	int local_host_id = find_config_tree_int(cmd, local_host_id_CFG, NULL);
	struct pv_list *pvl;
	struct device *dev;
	DM_LIST_INIT(devs);
	uint64_t our_key_val = 0;
	uint64_t rem_key_val = 0;
	char our_key_buf[PR_KEY_BUF_SIZE] = { 0 };
	char rem_key_buf[PR_KEY_BUF_SIZE] = { 0 };
	const char *access_str = vg_is_shared(vg) ? "sh" : "ex";
	const char *opts[7] = { "--removekey", rem_key_buf, "--access", access_str, "--vg", vg->name, NULL };
	int pv_count = 0;
	int missing_count = 0;
	int status;

	if (!remkey) {
		log_error("A key to remove is required (see --removekey).");
		return 0;
	}

	if (!_parse_prkey(remkey, &rem_key_val)) {
		log_error("Invalid key value: %s.", remkey);
		return 0;
	}

	if (dm_snprintf(rem_key_buf, sizeof(rem_key_buf), "0x%llx",
			(unsigned long long) rem_key_val) < 0)
		return_0;

	if (vg_is_sanlock(vg))
		local_key = NULL;

	if (!_get_our_key(cmd, vg, local_key, local_host_id, our_key_buf, &our_key_val))
		return_0;

	/*
	 * Removing a PR key is a fencing operation: we must remove the
	 * target's key from all PV devices.  If any PV device is missing,
	 * the target may retain its key on that device and still do I/O,
	 * so the remove must fail.  Still remove the key from available
	 * devices to reduce the target's I/O surface.
	 */
	dm_list_iterate_items(pvl, &vg->pvs) {
		if (!(dev = pvl->pv->dev)) {
			missing_count++;
			continue;
		}
		if (dm_list_empty(&dev->aliases))
			continue;
		pv_count++;
	}
	if (!pv_count) {
		if (missing_count)
			log_error("Cannot remove PR key: %d PV device(s) missing in VG %s.", missing_count, vg->name);
		return_0;
	}

	if (!pv_list_to_dev_list(cmd->mem, &vg->pvs, &devs))
		return_0;

	if (!_run_lvmpersist(cmd, "remove", our_key_buf, opts, 0, &devs, &status)) {
		log_error("Persistent reservation remove failed: lvmpersist command error.");
		return 0;
	}

	/* lvmpersist remove verifies that the key was removed. */

	if (missing_count) {
		log_error("Persistent reservation remove incomplete: %d PV device(s) missing in VG %s.",
			  missing_count, vg->name);
		return 0;
	}

	return 1;
}

int persist_clear(struct cmd_context *cmd, struct volume_group *vg)
{
	char *local_key = (char *)find_config_tree_str(cmd, local_pr_key_CFG, NULL);
	int local_host_id = find_config_tree_int(cmd, local_host_id_CFG, NULL);
	const char *opts[3] = { "--vg", vg->name, NULL };
	uint64_t our_key_val = 0;
	char our_key_buf[PR_KEY_BUF_SIZE] = { 0 };
	DM_LIST_INIT(devs);
	int status;

	if (vg_is_sanlock(vg))
		local_key = NULL;

	if (!_get_our_key(cmd, vg, local_key, local_host_id, our_key_buf, &our_key_val))
		return_0;

	if (!pv_list_to_dev_list(cmd->mem, &vg->pvs, &devs))
		return_0;

	if (!dm_list_size(&devs))
		return_0;

	if (!_run_lvmpersist(cmd, "clear", our_key_buf, opts, 0, &devs, &status)) {
		log_error("Persistent reservation clear failed: lvmpersist command error.");
		return 0;
	}

	/* lvmpersist clear verifies that the reservation and keys are gone. */

	return 1;
}
