/* SPDX-License-Identifier: GPL-3.0-or-later */
#define _GNU_SOURCE

#include <string.h>

#include "json.h"

int
copy_json_string (const cJSON *item, char *output, size_t capacity)
{
  const char *value;

  if (!cJSON_IsString (item) || capacity == 0)
    return -1;
  value = cJSON_GetStringValue (item);
  if (strlen (value) >= capacity)
    return -1;
  strcpy (output, value);
  return 0;
}
