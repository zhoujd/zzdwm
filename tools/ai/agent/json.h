/* SPDX-License-Identifier: GPL-3.0-or-later */
#ifndef AI_JSON_H
#define AI_JSON_H

#include <stddef.h>

#include "cJSON.h"

/* Thin, pure wrappers over the vendored cJSON parser: the seam where
   decoded values cross from cJSON items into plain caller-owned
   storage. Everything here is a function over storage the caller
   owns — nothing holds state, and nothing builds documents. The
   Buffer-based JSON string escaping and building live in util.h
   beside the other buffer primitives. */

/* Copy the string value of a JSON item into caller storage as a
   NUL-terminated string. Returns 0, or -1 when the item is absent or
   not a string, or the value with its terminator does not fit in
   capacity bytes. */
int copy_json_string (const cJSON *item, char *output, size_t capacity);

#endif
