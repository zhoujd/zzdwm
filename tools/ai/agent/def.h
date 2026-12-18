/* SPDX-License-Identifier: GPL-3.0-or-later */
#ifndef AI_DEF_H
#define AI_DEF_H

/*
 * compiler directive
 */
#ifndef USED
#define USED(x)      \
  if (x)             \
    ;                \
  else
#endif

/*
 * easiest way to make sure these are defined
 */
#define uchar _utfuchar
#define ushort _utfushort
#define uint _utfuint
#define ulong _utfulong
typedef unsigned char uchar;
typedef unsigned short ushort;
typedef unsigned int uint;
typedef unsigned long ulong;

/*
 * nil cannot be ((void*)0) on ANSI C,
 * because it is used for function pointers
 */
#undef nil
#define nil 0

#undef nelem
#define nelem(x) (sizeof (x) / sizeof (x)[0])

/*
 * agent limits and exit codes
 */
#define MAX_MODEL 128
#define MAX_ATTACHMENTS 8
#define MAX_LISP_LOADS 8
/* Extra directories one run may grant outside the -C workspace, per
   source: the --add-dir flags and the settings.json
   permissions.additionalDirectories list each hold at most this many.
   The registered-roots table sizes itself from both. */
#define MAX_ADD_DIRECTORIES 8
#define MAX_COMMAND 8192
/* The ask_user tool's question text — model prose addressed to the
   human, so tighter than a command. An oversize question fails with
   this bound named, never truncation. */
#define MAX_ASK_QUESTION 2048
#define MAX_NAME 128
#define MAX_PATH 384
/* One ledger entry's stored line — a read command, or the first hunk's
   summary line of an applied patch — shared by the msg.c ledgers and
   the session.c records that persist them. */
#define MAX_LEDGER_CMD 64
/* The /undo journal's depth: how many recently applied patch calls the
   session can still revert, newest first. Bounded like the ledgers so
   the machinery stays fixed-cost. */
#define MAX_UNDO 8
#define MAX_PLAN 4096
#define MAX_TASKS 64
#define MAX_TASK_TITLE 128
#define MAX_TASK_NOTES 512
#define MAX_TASK_DEPS 8
#define MAX_TASK_ARGS (16 * 1024)
#define MAX_TASK_JSON (256 * 1024)
#define MAX_TOOL_ARGS (16 * 1024)
#define MAX_TASK_RENDER (64 * 1024)
#define MAX_SUMMARY (8 * 1024)
#define MAX_ID 256
#define MAX_TOOL_CALLS 8
/* Fan-out delegation: the task calls of one response run concurrently
   up to this many subagents; further calls drain the table first, so a
   delegation is never refused for lack of a slot. */
#define MAX_PARALLEL_TASKS 4
#define MAX_RESPONSE (256 * 1024)
#define MAX_TIMEOUT 1800
#define CAPTURE_SIZE 65536
#define MODEL_OUTPUT_SIZE 3072
#define MESSAGE_SIZE (512 * 1024)
#define DEFAULT_ENDPOINT "http://127.0.0.1:8090/v1/chat/completions"
#define VERSION "1.0"
/* Named exits, kept distinct so a supervisor reading a status knows
   which failure it is without the transcript: 3 is the one-shot
   empty-final-response ending (context exhaustion surfacing), 124 the
   API timeout, 130 the human's interrupt. */
#define EXIT_EMPTY_RESPONSE 3
#define EXIT_TIMEOUT 124
#define EXIT_CANCELLED 130

#endif
