/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * The authors of this software are Rob Pike and Ken Thompson.
 *              Copyright (c) 2002 by Lucent Technologies.
 * Permission to use, copy, modify, and distribute this software for any
 * purpose without fee is hereby granted, provided that this entire notice
 * is included in all copies of any software which is or includes a copy
 * or modification of this software and in all copies of the supporting
 * documentation for such software.
 * THIS SOFTWARE IS BEING PROVIDED "AS IS", WITHOUT ANY EXPRESS OR IMPLIED
 * WARRANTY.  IN PARTICULAR, NEITHER THE AUTHORS NOR LUCENT TECHNOLOGIES MAKE
 * ANY REPRESENTATION OR WARRANTY OF ANY KIND CONCERNING THE MERCHANTABILITY
 * OF THIS SOFTWARE OR ITS FITNESS FOR ANY PARTICULAR PURPOSE.
 */
#include <stdarg.h>
#include <string.h>
#include "def.h"
#include "utf.h"

enum
{
  Bit1 = 7,
  Bitx = 6,
  Bit2 = 5,
  Bit3 = 4,
  Bit4 = 3,
  Bit5 = 2,

  T1 = ((1 << (Bit1 + 1)) - 1) ^ 0xFF, /* 0000 0000 */
  Tx = ((1 << (Bitx + 1)) - 1) ^ 0xFF, /* 1000 0000 */
  T2 = ((1 << (Bit2 + 1)) - 1) ^ 0xFF, /* 1100 0000 */
  T3 = ((1 << (Bit3 + 1)) - 1) ^ 0xFF, /* 1110 0000 */
  T4 = ((1 << (Bit4 + 1)) - 1) ^ 0xFF, /* 1111 0000 */
  T5 = ((1 << (Bit5 + 1)) - 1) ^ 0xFF, /* 1111 1000 */

  Rune1 = (1 << (Bit1 + 0 * Bitx)) - 1, /* 0000 0000 0000 0000 0111 1111 */
  Rune2 = (1 << (Bit2 + 1 * Bitx)) - 1, /* 0000 0000 0000 0111 1111 1111 */
  Rune3 = (1 << (Bit3 + 2 * Bitx)) - 1, /* 0000 0000 1111 1111 1111 1111 */
  Rune4 = (1 << (Bit4 + 3 * Bitx)) - 1, /* 0011 1111 1111 1111 1111 1111 */

  Maskx = (1 << Bitx) - 1, /* 0011 1111 */
  Testx = Maskx ^ 0xFF,    /* 1100 0000 */

  Bad = Runeerror
};

int
chartorune (Rune *rune, char *str)
{
  int c, c1, c2, c3;
  long l;

  /*
   * one character sequence
   *	00000-0007F => T1
   */
  c = *(uchar *)str;
  if (c < Tx)
    {
      *rune = c;
      return 1;
    }

  /*
   * two character sequence
   *	0080-07FF => T2 Tx
   */
  c1 = *(uchar *)(str + 1) ^ Tx;
  if (c1 & Testx)
    goto bad;
  if (c < T3)
    {
      if (c < T2)
        goto bad;
      l = ((c << Bitx) | c1) & Rune2;
      if (l <= Rune1)
        goto bad;
      *rune = l;
      return 2;
    }

  /*
   * three character sequence
   *	0800-FFFF => T3 Tx Tx
   */
  c2 = *(uchar *)(str + 2) ^ Tx;
  if (c2 & Testx)
    goto bad;
  if (c < T4)
    {
      l = ((((c << Bitx) | c1) << Bitx) | c2) & Rune3;
      if (l <= Rune2)
        goto bad;
      *rune = l;
      return 3;
    }

  /*
   * four character sequence
   *	10000-10FFFF => T4 Tx Tx Tx
   */
  if (UTFmax >= 4)
    {
      c3 = *(uchar *)(str + 3) ^ Tx;
      if (c3 & Testx)
        goto bad;
      if (c < T5)
        {
          l = ((((((c << Bitx) | c1) << Bitx) | c2) << Bitx) | c3) & Rune4;
          if (l <= Rune3)
            goto bad;
          if (l > Runemax)
            goto bad;
          *rune = l;
          return 4;
        }
    }

  /*
   * bad decoding
   */
bad:
  *rune = Bad;
  return 1;
}

int
runetochar (char *str, Rune *rune)
{
  long c;

  /*
   * one character sequence
   *	00000-0007F => 00-7F
   */
  c = *rune;
  if (c <= Rune1)
    {
      str[0] = c;
      return 1;
    }

  /*
   * two character sequence
   *	00080-007FF => T2 Tx
   */
  if (c <= Rune2)
    {
      str[0] = T2 | (c >> 1 * Bitx);
      str[1] = Tx | (c & Maskx);
      return 2;
    }

  /*
   * three character sequence
   *	00800-0FFFF => T3 Tx Tx
   */
  if (c > Runemax)
    c = Runeerror;
  if (c <= Rune3)
    {
      str[0] = T3 | (c >> 2 * Bitx);
      str[1] = Tx | ((c >> 1 * Bitx) & Maskx);
      str[2] = Tx | (c & Maskx);
      return 3;
    }

  /*
   * four character sequence
   *	010000-1FFFFF => T4 Tx Tx Tx
   */
  str[0] = T4 | (c >> 3 * Bitx);
  str[1] = Tx | ((c >> 2 * Bitx) & Maskx);
  str[2] = Tx | ((c >> 1 * Bitx) & Maskx);
  str[3] = Tx | (c & Maskx);
  return 4;
}

int
runelen (long c)
{
  Rune rune;
  char str[10];

  rune = c;
  return runetochar (str, &rune);
}

int
runenlen (Rune *r, int nrune)
{
  int nb, c;

  nb = 0;
  while (nrune--)
    {
      c = *r++;
      if (c <= Rune1)
        nb++;
      else if (c <= Rune2)
        nb += 2;
      else if (c <= Rune3 || c > Runemax)
        nb += 3;
      else
        nb += 4;
    }
  return nb;
}

int
fullrune (char *str, int n)
{
  int c;

  if (n <= 0)
    return 0;
  c = *(uchar *)str;
  if (c < Tx)
    return 1;
  if (c < T3)
    return n >= 2;
  if (UTFmax == 3 || c < T4)
    return n >= 3;
  return n >= 4;
}

/* --- display width ----------------------------------------------- */

typedef struct
{
  Rune first;
  Rune last;
} RuneRange;

/* Combining marks and format controls that share the cell of the rune
   they follow. Selected from the Unicode General Category Mn/Me/Cf
   ranges for the scripts a terminal actually renders; unknown runes
   measure one cell, so an unlisted mark only shifts a wrap by one. */
static const RuneRange zero_ranges[] = {
  {0x0300, 0x036F}, {0x0483, 0x0489}, {0x0591, 0x05BD}, {0x05C1, 0x05C2},
  {0x05C4, 0x05C5}, {0x0610, 0x061A}, {0x064B, 0x065F}, {0x0670, 0x0670},
  {0x06D6, 0x06DC}, {0x06DF, 0x06E4}, {0x0730, 0x074A}, {0x07EB, 0x07F3},
  {0x0816, 0x0823}, {0x08D3, 0x0902}, {0x093A, 0x093C}, {0x0941, 0x0948},
  {0x094D, 0x094D}, {0x0951, 0x0957}, {0x0962, 0x0963}, {0x0981, 0x0983},
  {0x09BC, 0x09BC}, {0x09C1, 0x09C4}, {0x09C7, 0x09C8}, {0x09CB, 0x09CD},
  {0x09E2, 0x09E3}, {0x0A01, 0x0A03}, {0x0A3C, 0x0A3C}, {0x0A41, 0x0A51},
  {0x0A70, 0x0A71}, {0x0A81, 0x0A82}, {0x0ABC, 0x0ABC}, {0x0AC1, 0x0AC8},
  {0x0ACD, 0x0ACD}, {0x0B01, 0x0B01}, {0x0B3C, 0x0B3C}, {0x0B3F, 0x0B3F},
  {0x0B41, 0x0B44}, {0x0B4D, 0x0B56}, {0x0B82, 0x0B82}, {0x0BC0, 0x0BCD},
  {0x0C00, 0x0C00}, {0x0C3E, 0x0C40}, {0x0C46, 0x0C56}, {0x0CBC, 0x0CBC},
  {0x0CBF, 0x0CBF}, {0x0CC6, 0x0CC6}, {0x0CCC, 0x0CCD}, {0x0D01, 0x0D01},
  {0x0D41, 0x0D44}, {0x0D4D, 0x0D4D}, {0x0DCA, 0x0DCA}, {0x0DD1, 0x0DD6},
  {0x0E31, 0x0E31}, {0x0E34, 0x0E3A}, {0x0E47, 0x0E4E}, {0x0EB1, 0x0EB1},
  {0x0EB4, 0x0EBC}, {0x0EC8, 0x0ECD}, {0x1160, 0x11FF}, {0x135D, 0x135F},
  {0x1712, 0x1714}, {0x1732, 0x1734}, {0x1752, 0x1753}, {0x1772, 0x1773},
  {0x17B4, 0x17B5}, {0x17B7, 0x17BD}, {0x17C6, 0x17C6}, {0x17C9, 0x17D3},
  {0x180B, 0x180E}, {0x18A9, 0x18A9}, {0x1920, 0x192B}, {0x1930, 0x193B},
  {0x1AB0, 0x1AFF}, {0x1B00, 0x1B04}, {0x1B34, 0x1B34}, {0x1B36, 0x1B3A},
  {0x1B3C, 0x1B3C}, {0x1B42, 0x1B42}, {0x1B6B, 0x1B73}, {0x1DC0, 0x1DFF},
  {0x200B, 0x200F}, {0x202A, 0x202E}, {0x2060, 0x2064}, {0x206A, 0x206F},
  {0x20D0, 0x20F0}, {0x2CEF, 0x2CF1}, {0x2D7F, 0x2D7F}, {0x302A, 0x302D},
  {0x3099, 0x309A}, {0xA66F, 0xA672}, {0xA674, 0xA67D}, {0xA69E, 0xA69F},
  {0xA6F0, 0xA6F1}, {0xA802, 0xA802}, {0xA806, 0xA806}, {0xA80B, 0xA80B},
  {0xA825, 0xA826}, {0xA8C4, 0xA8C5}, {0xA8E0, 0xA8F1}, {0xA926, 0xA92D},
  {0xA947, 0xA953}, {0xA980, 0xA983}, {0xA9B3, 0xA9C0}, {0xAA29, 0xAA36},
  {0xAA43, 0xAA43}, {0xAA4C, 0xAA4D}, {0xAA7B, 0xAA7D}, {0xAAB0, 0xAAB0},
  {0xAAB2, 0xAAB4}, {0xAAB7, 0xAAB8}, {0xAABE, 0xAABF}, {0xAAC1, 0xAAC1},
  {0xAAEB, 0xAAEF}, {0xAAF5, 0xAAF6}, {0xABE5, 0xABE5}, {0xABE8, 0xABE8},
  {0xABED, 0xABED}, {0xFB1E, 0xFB1E}, {0xFE00, 0xFE0F}, {0xFE20, 0xFE2F},
  {0xFEFF, 0xFEFF}, {0xFFF9, 0xFFFB}, {0xE0100, 0xE01EF}
};

/* East Asian Wide and Fullwidth runes: two terminal cells each. */
static const RuneRange wide_ranges[] = {
  {0x1100, 0x115F}, {0x2329, 0x232A}, {0x2E80, 0x303E}, {0x3041, 0x33FF},
  {0x3400, 0x4DBF}, {0x4E00, 0x9FFF}, {0xA000, 0xA4CF}, {0xA960, 0xA97F},
  {0xAC00, 0xD7A3}, {0xF900, 0xFAFF}, {0xFE10, 0xFE19}, {0xFE30, 0xFE6F},
  {0xFF00, 0xFF60}, {0xFFE0, 0xFFE6}, {0x1F300, 0x1F64F}, {0x1F680, 0x1F6FF},
  {0x1F900, 0x1F9FF}, {0x20000, 0x2FFFD}, {0x30000, 0x3FFFD}
};

static int
rune_in_ranges (const RuneRange *ranges, size_t count, Rune rune)
{
  size_t low = 0;
  size_t high = count;

  while (low < high)
    {
      size_t middle = low + (high - low) / 2;

      if (rune < ranges[middle].first)
        high = middle;
      else if (rune > ranges[middle].last)
        low = middle + 1;
      else
        return 1;
    }
  return 0;
}

/* Cells the rune occupies on a terminal, independent of the process
   locale: glibc's wcwidth answers -1 for every non-Latin-1 rune in the
   C locale, which would collapse double-width text to one cell per
   rune and break the wrap-aware cursor math. Control runes and
   decoding errors take one cell. */
int
runewidth (Rune rune)
{
  if (rune < 0x20 || (rune >= 0x7F && rune < 0xA0))
    return 1;
  if (rune_in_ranges (zero_ranges, sizeof (zero_ranges) / sizeof (zero_ranges[0]),
                      rune))
    return 0;
  if (rune_in_ranges (wide_ranges, sizeof (wide_ranges) / sizeof (wide_ranges[0]),
                      rune))
    return 2;
  return 1;
}
