#ifndef AI_STATE_H
#define AI_STATE_H

#include <signal.h>

/* The one shared runtime-state module: flags written or read from more
   than one module (the signal handler in ai.c, the request path in
   transport.c, the command path in ai.c). They stay plain externs rather
   than accessors because `interrupted` is written from a signal handler
   and read in EINTR loops: every site must keep the exact
   volatile-qualified access, not a function call.

   interrupted: set by SIGINT/SIGTERM; cleared before a command runs so a
   signal meant for the child is not mistaken for one meant for the agent;
   polled by the request receiver, the retry sleeper, and the idle prompt.

   agent_exit_status: the process's exit status while it runs — EXIT_SUCCESS
   normally, EXIT_CANCELLED after SIGINT, EXIT_TIMEOUT after an API or
   command timeout. ai_main returns it at exit. */

extern volatile sig_atomic_t interrupted;
extern volatile sig_atomic_t agent_exit_status;

#endif
