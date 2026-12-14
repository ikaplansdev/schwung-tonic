/* SPDX-License-Identifier: GPL-3.0-only */
/* .mtpreset (Microtonic / Patternarium) -> the 8 TNP voice records (tnp.h: 21 x u16 LE, pan u8, flags u8). */
#pragma once
#include <stdint.h>

#define KF_VOICE 44
#define KF_VOICES (8 * KF_VOICE)
#define KF_NAME 32
#define KF_MAX_BYTES (256 * 1024)  /* a Patternarium kit is ~16 KB, almost all of it patterns */

enum { KF_OK, KF_E_OPEN, KF_E_SIZE, KF_E_MEM, KF_E_FORMAT, KF_E_DRUM1 /* .. + 7: that drum did not parse */ };

/* parses a NUL-terminated .mtpreset in place (the text is cut up); name: the preset's Name, "" if it has none */
int kitfile_parse(char *text, uint8_t voices[KF_VOICES], char name[KF_NAME]);
/* reads and parses a file; name falls back to the file's own name */
int kitfile_load(const char *file, uint8_t voices[KF_VOICES], char name[KF_NAME]);
