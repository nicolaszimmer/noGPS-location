/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* Reading ASN.1's unaligned packed encoding (UPER, X.691), as far as LTE's system information needs it. */
#ifndef UPER_H_
#define UPER_H_

#include <stdbool.h>
#include <stdint.h>

struct uper {
	const uint8_t *b;
	int at, end;		/* bits */
	bool bad;		/* read past the end, or something unknown: all that follows is worthless */
};

static inline unsigned get(struct uper *u, int count)
{
	unsigned v = 0;
	if (u->bad || count > u->end - u->at) {
		u->bad = true;
		return 0;
	}
	for (; count > 0; count--, u->at++) v = v << 1 | (u->b[u->at / 8] >> (7 - u->at % 8) & 1U);
	return v;
}

static inline void skip(struct uper *u, int count)
{
	if (u->bad || count > u->end - u->at) u->bad = true;
	else u->at += count;
}

/* A field of its own length in bytes: the part inside; the reader goes on after it. */
static inline struct uper get_open(struct uper *u)
{
	unsigned bytes = get(u, 8);
	if (bytes & 0x80) bytes = bytes & 0x40 ? 1U << 20 : (bytes & 0x3f) << 8 | get(u, 8);	/* in pieces: not used here */
	struct uper in = *u;
	skip(u, 8 * (int)bytes);
	in.end = u->at, in.bad = u->bad;
	return in;
}

/* What later releases added to a sequence. Returns which of the additions are there (bit 0: the first), their fields follow. */
static inline uint64_t get_additions(struct uper *u)
{
	if (get(u, 1)) u->bad = true;	/* more than 64 */
	const int n = (int)get(u, 6) + 1;
	uint64_t map = 0;
	for (int i = 0; i < n; i++) map |= (uint64_t)get(u, 1) << i;
	return map;
}

static inline void skip_additions(struct uper *u, bool any)
{
	if (!any) return;
	for (uint64_t map = get_additions(u); map; map &= map - 1) (void)get_open(u);
}
#endif
