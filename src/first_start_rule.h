/*
 *  SPDX-License-Identifier: LGPL-2.1-or-later
 *
 *  OpenX6X00 - when the first-start guide comes up by itself (first_start_rule.c)
 *
 *  The guide (first_start.c) comes up once, at the start of a radio with no callsign that has not had it: a new card,
 *  or the settings reset (Settings > Info > Factory reset deletes params.db, where the mark is kept). Never on a radio
 *  that has a callsign: one updated from an earlier version and in use gets no guide. Finishing it sets the mark (the
 *  settings' first_start_done), and so does leaving it another way (GEN, another app): it does not come back by itself
 *  after that, Settings > General runs it again. A start that runs on the defaults without saving them (params.db not
 *  usable by this version, or not readable now: params/db.c) shows no guide: the radio's own settings are still on the
 *  card, and the mark could not be kept.
 *
 *  The guide is walked to its end: no Skip button and no ESC that skips it (#F2, the user asked for the two gone).
 *
 *  Copyright (c) 2026 Joeri Van Dooren ON6URE / Guru-RF
 */

#pragma once

#include <stdbool.h>
#include <stdint.h>

/* At the start: true when the guide comes up. callsign the station's ("" or spaces: none), done the mark, unsaved a
 * start on a copy of the defaults that saves nothing */
bool first_start_due(const char *callsign, bool done, bool unsaved);
