/* Copyright (c) 2026 Magnominus
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 *
 * Save state helpers. */
#include "parts.h"

// ---- Save states
void stateBytes(struct StateMem* sm, bool load, void* p, size_t n)
{
	if (sm->failed) {
		return;
	}
	if (load) {
		if (sm->pos + n > sm->len) {
			sm->failed = true;
			return;
		}
		memcpy(p, sm->data + sm->pos, n);
	} else if (sm->data) {
		if (sm->pos + n > sm->len) {
			sm->failed = true;
			return;
		}
		memcpy(sm->data + sm->pos, p, n);
	}
	sm->pos += n;
}
