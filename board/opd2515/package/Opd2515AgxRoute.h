// SPDX-License-Identifier: BSD-2-Clause-Patent
// Copyright (c) 2026, UniXNU-iceland contributors. All rights reserved.
// Copyright (c) 2026, OPPO Pad Mini (OPD2515) Native macOS Port contributors. All rights reserved.
// Which processes are told NativeMetal's plug-in names, and the way back to AdrenoMetal when the window server cannot run
// on NativeMetal. Shared by Opd2515AgxAccelerator.cpp and tests/agx_route_host_test.cpp.
#pragma once

#include <stddef.h>
#include <stdint.h>

/* is the text from `at` to `end` the whole of name */
static inline bool
agx_list_same(const char * at, const char * end, const char * name)
{
	while (at != end && *name != '\0' && *at == *name) {
		at++;
		name++;
	}
	return at == end && *name == '\0';
}

/* is name one of list's comma-separated names (compared whole); with `mark`, of those that begin with it */
static inline bool
agx_list_has(const char * list, const char * name, char mark = '\0')
{
	for (const char * at = list; name[0] != '\0' && *at != '\0';) {
		const char * end = at;

		while (*end != '\0' && *end != ',') {
			end++;
		}
		if (mark == '\0' ? agx_list_same(at, end, name) : *at == mark && agx_list_same(at + 1, end, name)) {
			return true;
		}
		at = *end == ',' ? end + 1 : end;
	}
	return false;
}

/* "NAME,NAME": those; "/": everyone; "/,-NAME,-NAME": everyone but those. No process name holds a '/'. */
static inline bool
agx_nm_listed(const char * list, const char * name)
{
	if (name[0] == '\0') {
		return false;
	}
	if (list[0] == '/' && (list[1] == '\0' || list[1] == ',')) {
		return !agx_list_has(list, name, '-');
	}
	return agx_list_has(list, name);
}

/*
 * The way back. The window server's process is noted when it is told NativeMetal's names, with the display's accepted swaps
 * and the time. Its end is a strike when the display accepted no swap since, or when it lived for less than a minute; any
 * other end clears the count. The second strike in a row turns NativeMetal off for every process until the next boot or the
 * next list. Nothing is stored.
 */
static const uint64_t kAGXNmfbLiveMs = 60000;

struct agx_nmfb {
	int pid;                /* the window server that was told NativeMetal's names; 0: none */
	uint32_t swaps;         /* the display's accepted swaps then */
	uint32_t strikes;       /* in a row */
	uint32_t off;           /* 1: NativeMetal is off */
	uint32_t said;          /* the "armed" line is out */
	uint64_t at_ms;         /* when it was told */
};
enum { kAGXNmfbNone = 0, kAGXNmfbCleared, kAGXNmfbStrike, kAGXNmfbOff };

static inline void
agx_nmfb_told(struct agx_nmfb * s, int pid, uint32_t swaps, uint64_t now_ms)
{
	if (pid != 0 && s->pid != pid) {
		s->swaps = swaps;
		s->at_ms = now_ms;
		s->pid = pid;
	}
}

static inline int
agx_nmfb_left(struct agx_nmfb * s, int pid, uint32_t swaps, uint64_t now_ms, bool armed)
{
	if (pid == 0 || s->pid != pid) {
		return kAGXNmfbNone;
	}
	s->pid = 0;
	if (swaps != s->swaps && now_ms - s->at_ms >= kAGXNmfbLiveMs) {
		s->strikes = 0;
		return kAGXNmfbCleared;
	}
	s->strikes++;
	if (armed && s->strikes >= 2 && s->off == 0) {
		s->off = 1;
		return kAGXNmfbOff;
	}
	return kAGXNmfbStrike;
}

/* the list that sysctl kern.opd2515.nm_list set in this boot */
struct agx_nm_list {
	bool set;               /* false: the boot arguments decide */
	char names[160];
};

/* "boot": back to the boot arguments; "off": nobody. False: too long, or a character that no list has. */
static inline bool
agx_nm_list_set(struct agx_nm_list * l, const char * text)
{
	size_t n = 0;

	for (; text[n] != '\0'; n++) {
		if (n + 1 >= sizeof(l->names) || text[n] < ' ' || text[n] > '~') {
			return false;
		}
	}
	if (agx_list_same(text, text + n, "boot")) {
		l->set = false;
		n = 0;
	} else {
		l->set = true;
		if (agx_list_same(text, text + n, "off")) {
			n = 0;
		}
	}
	for (size_t i = 0; i < sizeof(l->names); i++) {
		l->names[i] = i < n ? text[i] : '\0';
	}
	return true;
}

/*
 * The list that counts: the one set in this boot, else boot argument agx-nmv2 (`boot`, NULL: none) when agx-nmone=0, else
 * none (NULL). With agx-nmone at its default of 1 the image's own plug-in kind decides, which is AdrenoMetal here.
 */
static inline const char *
agx_nm_active_list(const struct agx_nm_list * l, uint32_t nmone, const char * boot)
{
	return l->set ? l->names : nmone == 0 ? boot : NULL;
}

/* A list set in this boot has the way back unless agx-nmfb=0 (`nmfb`, -1: not on the line); a boot list needs agx-nmfb=1. */
static inline bool
agx_nm_way_back(const struct agx_nm_list * l, uint32_t nmone, int nmfb)
{
	return l->set ? nmfb != 0 : nmone == 0 && nmfb > 0;
}
