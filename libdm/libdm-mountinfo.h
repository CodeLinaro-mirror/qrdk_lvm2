/*
 * Copyright (C) 2026 Red Hat, Inc. All rights reserved.
 *
 * This file is part of the device-mapper userspace tools.
 *
 * This copyrighted material is made available to anyone wishing to use,
 * modify, copy, or redistribute it subject to the terms and conditions
 * of the GNU Lesser General Public License v.2.1.
 *
 * You should have received a copy of the GNU Lesser General Public License
 * along with this program; if not, write to the Free Software Foundation,
 * Inc., 51 Franklin Street, Fifth Floor, Boston, MA 02110-1301 USA
 */

#ifndef LIBDM_MOUNTINFO_H
#define LIBDM_MOUNTINFO_H

#include <stddef.h>

/*
 * Field helpers for /proc/self/mountinfo.  They are static in this header
 * so the unit test compiles the same code libdm runs; the parser that
 * uses them stays in libdm-common.c.
 */

static int _is_octal(int a)
{
	return (((a) & ~7) == '0');
}

static int _is_mountinfo_field_end(int c)
{
	return !c || (c == ' ') || (c == '\t') || (c == '\n');
}

/*
 * Convert one mangled mountinfo field into normal ASCII.  The field ends
 * at the first blank, tab or newline.  A buf_size of 0 is refused with
 * the buffer left untouched; otherwise the result is always terminated,
 * and 0 is returned when the field did not fit in buf_size.
 */
static int _unmangle_mountinfo_string(const char *src, char *buf,
				      size_t buf_size)
{
	if (!buf_size)
		return 0;

	while (!_is_mountinfo_field_end(*src) && (buf_size > 1)) {
		if ((*src == '\\') &&
		    _is_octal(src[1]) && _is_octal(src[2]) && _is_octal(src[3])) {
			*buf++ = 64 * (src[1] & 7) + 8 * (src[2] & 7) + (src[3] & 7);
			src += 4;
		} else
			*buf++ = *src++;
		buf_size--;
	}

	*buf = '\0';

	/* The field ended only if every byte of it was consumed. */
	return _is_mountinfo_field_end(*src);
}

#endif
