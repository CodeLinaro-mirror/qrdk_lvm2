/*
 * Copyright (C) 2022 Red Hat, Inc. All rights reserved.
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
#include "lib/device/device.h"
#include "lib/device/device_id.h"

#include <stdio.h>
#include <unistd.h>
#include <stdint.h>
#include <stdlib.h>
#include <stdarg.h>
#include <string.h>
#include <inttypes.h>
#include <sys/types.h>
#include <sys/stat.h>
#include <fcntl.h>
#include <ctype.h>
#include <limits.h>
#include <dirent.h>
#include <errno.h>
#include <stdbool.h>
#include <assert.h>

/*
 * format_t10_id() can emit two bytes in one loop iteration (underscore +
 * character) after a single _id_output_full() check; one reserved byte
 * absorbs that extra write.  The second ensures the byte just past the last
 * written position is never touched, so callers that pre-zero their buffer
 * get a NUL-terminated result without the formatters writing one explicitly.
 */
#define VPD_ID_RESERVED_BYTES	2

/* id_size value meaning a descriptor did not produce an id. */
#define VPD_NO_ID		(-1)

static bool _id_output_full(size_t out_bytes, unsigned j)
{
	return out_bytes < VPD_ID_RESERVED_BYTES ||
	       j >= out_bytes - VPD_ID_RESERVED_BYTES;
}

/*
 * Remove leading spaces.
 * Remove trailing spaces.
 * Replace each space with underscore.
 * Skip quotes, non-ascii, non-printable.
 */
int format_general_id(const char *in, size_t in_bytes, unsigned char *out, size_t out_bytes)
{
	const char *end, *nul;
	size_t end_bytes;
	int retlen = 0;
	unsigned j = 0;
	unsigned i;

	nul = memchr(in, '\0', in_bytes);
	end_bytes = nul ? (size_t) (nul - in) : in_bytes;

	if (!end_bytes)
		return 0;

	end = in + end_bytes - 1;
	while ((end > in) && (*end == ' ')) {
		end--;
		end_bytes--;
	}

	for (i = 0; i < end_bytes; i++) {
		if (_id_output_full(out_bytes, j))
			break;
		/* skip leading spaces */
		if (!retlen && (in[i] == ' '))
			continue;
		/* skip non-ascii non-printable characters */
		if (!isascii(in[i]) || !isprint(in[i]))
			continue;
		/* skip quote */
		if (in[i] == '"')
			continue;
		/* replace each space with _ */
		if (in[i] == ' ')
			out[j++] = '_';
		else
			out[j++] = in[i];
		retlen++;
	}
	return retlen;
}

/*
 * Remove leading spaces.
 * Remove trailing spaces.
 * Replace series of spaces with a single _.
 * Skip quotes, non-ascii, non-printable.
 */
int format_t10_id(const unsigned char *in, size_t in_bytes, unsigned char *out, size_t out_bytes)
{
	int in_space = 0;
	int retlen = 0;
	unsigned j = 0;
	unsigned i;

	for (i = 0; i < in_bytes; i++) {
		if (!in[i])
			break;
		if (_id_output_full(out_bytes, j))
			break;
		/* skip leading spaces */
		if (!retlen && (in[i] == ' '))
			continue;
		/* skip non-ascii non-printable characters */
		if (!isascii(in[i]) || !isprint(in[i]))
			continue;
		/* skip quote */
		if (in[i] == '"')
			continue;
		/* replace one or more spaces with _ */
		if (in[i] == ' ') {
			in_space = 1;
			continue;
		}
		/* spaces are finished so insert _ */
		if (in_space) {
			out[j++] = '_';
			in_space = 0;
			retlen++;
		}
		out[j++] = in[i];
		retlen++;
	}
	return retlen;
}

static int _to_hex(const unsigned char *in, int in_bytes, unsigned char *out, int out_bytes)
{
	int off = 0;
	int num;
	int i;

	for (i = 0; i < in_bytes; i++) {
		num = sprintf((char *)out + off, "%02x", in[i]);
		if (num < 0)
			break;
		off += num;
		if (off + 2 >= out_bytes)
			break;
	}
	return off;
}

#define ID_BUFSIZE 1024

static uint8_t _vpd_descriptor_id_size(const unsigned char *d,
				       const unsigned char *vpd_end)
{
	uint8_t id_size = d[3];

	if (d + 4 + id_size > vpd_end)
		id_size = (uint8_t) (vpd_end - d - 4);
	return id_size;
}

static const uint8_t _eui_sizes[] = { 8, 12, 16 };
static const uint8_t _naa_sizes[] = { 8, 16 };

/*
 * Hex-encode cur_id_size bytes from cur_id_str, format the result as
 * "<prefix><hex>", and add it to ids with scsi_type, provided cur_id_size
 * matches one of the n_valid entries in valid_sizes.  Returns the formatted
 * id length on success, VPD_NO_ID if the size is not in the valid set or
 * the format call fails.
 */
static int _parse_hex_id(const char *prefix, int scsi_type,
			  const unsigned char *cur_id_str, uint8_t cur_id_size,
			  const uint8_t *valid_sizes, unsigned n_valid,
			  struct dm_list *ids)
{
	char id[ID_BUFSIZE];
	unsigned char tmp_str[ID_BUFSIZE];
	unsigned i;
	int id_size;

	for (i = 0; i < n_valid; i++) {
		if (cur_id_size != valid_sizes[i])
			continue;
		memset(tmp_str, 0, sizeof(tmp_str));
		_to_hex(cur_id_str, (int)cur_id_size, tmp_str, ID_BUFSIZE);
		id_size = dm_snprintf(id, ID_BUFSIZE, "%s%s", prefix, tmp_str);
		if (id_size < 0)
			return VPD_NO_ID;
		dev_add_scsi_wwid(id, scsi_type, ids);
		return id_size;
	}
	return VPD_NO_ID;
}

/*
 * based on linux kernel function
 */
int parse_vpd_ids(const unsigned char *vpd_data, int vpd_datalen, struct dm_list *ids)
{
	char id[ID_BUFSIZE];
	unsigned char tmp_str[ID_BUFSIZE];
	const unsigned char *d, *cur_id_str;
	const unsigned char *vpd_end = vpd_data + vpd_datalen;
	int id_size = VPD_NO_ID;
	int type;
	uint8_t cur_id_size;

	for (d = vpd_data + 4;
	     d + 4 <= vpd_end;
	     d += d[3] + 4) {
		memset(id, 0, ID_BUFSIZE);
		memset(tmp_str, 0, sizeof(tmp_str));
		id_size = VPD_NO_ID;

		cur_id_size = _vpd_descriptor_id_size(d, vpd_end);
		/* a descriptor with no payload cannot provide an id */
		if (!cur_id_size)
			continue;

		switch (d[1] & 0xf) {
		case 0x1:
			/* T10 Vendor ID */
			cur_id_str = d + 4;
			format_t10_id(cur_id_str, cur_id_size, tmp_str, sizeof(tmp_str));
			id_size = dm_snprintf(id, ID_BUFSIZE, "t10.%s", tmp_str);
			if (id_size < 0)
				break;
			dev_add_scsi_wwid(id, 1, ids);
			break;
		case 0x2:
			/* EUI-64 */
			id_size = _parse_hex_id("eui.", 2, d + 4, cur_id_size,
						_eui_sizes, DM_ARRAY_SIZE(_eui_sizes),
						ids);
			break;
		case 0x3:
			/* NAA */
			id_size = _parse_hex_id("naa.", 3, d + 4, cur_id_size,
						_naa_sizes, DM_ARRAY_SIZE(_naa_sizes),
						ids);
			break;
		case 0x8:
			/* SCSI name string */
			cur_id_str = d + 4;
			memcpy(id, cur_id_str, cur_id_size);
			id_size = cur_id_size;

			/*
			 * if naa or eui ids are provided as scsi names,
			 * consider them to be naa/eui types.
			 */
			if (!memcmp(id, "eui.", 4))
				type = 2;
			else if (!memcmp(id, "naa.", 4))
				type = 3;
			else
				type = 8;

			/*
			 * Not in the kernel version, copying multipath code,
			 * which checks if this string begins with naa or eui
			 * and if so does tolower() on the chars.
			 */
			if ((type == 2) || (type == 3)) {
				unsigned i;
				for (i = 0; i < strlen(id); i++)
					id[i] = (char) tolower((unsigned char) id[i]);
			}
			dev_add_scsi_wwid(id, type, ids);
			break;
		default:
			break;
		}
	}

	return id_size;
}

int parse_vpd_serial(const unsigned char *in, char *out, size_t outsize)
{
	uint8_t len_buf[2] __attribute__((aligned(8))) = { 0 };
	size_t len;

	/* parsing code from multipath tools */
	/* ignore in[0] and in[1] */
	/* len is in[2] and in[3] */
	/* serial begins at in[4] */

	len_buf[0] = in[2];
	len_buf[1] = in[3];
	len = len_buf[0] << 8 | len_buf[1];

	if (outsize == 0)
		return 0;

	if (len > DEV_WWID_SIZE)
		len = DEV_WWID_SIZE;
	/*
	 * Strip leading and trailing whitespace
	 */
	while (len > 0 && in[len + 3] == ' ')
		--len;
	while (len > 0 && in[4] == ' ') {
		++in;
		--len;
	}

	if (len >= outsize)
		len = outsize - 1;

	if (len > 0) {
		memcpy(out, in + 4, len);
		out[len] = '\0';
	}
	return len;
}
