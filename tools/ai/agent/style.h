/* SPDX-License-Identifier: GPL-3.0-or-later */
#ifndef AI_STYLE_H
#define AI_STYLE_H

/* Shared label classification. The plain terminal's ANSI styler and the
   TUI's color pairs both render from this one table, so the same label
   can never color differently between the two surfaces. */

typedef enum
{
  LINE_STYLE_NONE,
  LINE_STYLE_ERROR,
  LINE_STYLE_AI,
  LINE_STYLE_USER,
  LINE_STYLE_STATUS
} LineStyleClass;

/* Classify a printed line by its leading label: errors (error:, [error]),
   AI activity ([AI Response], [AI requests ...], [btw]), user input
   ([You], [steer]), and status and notice markers ([session], [usage],
   [treadmill], ...). Specific labels are checked before the prefixes
   that contain them, and leading newlines are skipped. Returns
   LINE_STYLE_NONE for unclassified lines. */
LineStyleClass line_style_class (const char *text);

#endif
