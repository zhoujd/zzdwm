/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * Filename tinylisp.h
 * Derived from https://github.com/matp/tiny-lisp (Unlicense/public domain)
 */

#ifndef TINYLISP_H
#define TINYLISP_H

#include <stddef.h>

typedef int (*TinyLispHostFunction)(int argc, const char *const *argv,
                                    char *result, size_t result_size);

/* Called every STEP_CHECK_INTERVAL evaluation steps while a host is set.
 * A nonzero return aborts evaluation through the ordinary error path:
 * tiny_lisp_eval returns 0 and the output buffer carries the error text,
 * so an embedder can turn its own interrupt gesture into a safe stop.
 * No hook set (the default) keeps evaluation exactly as before. */
typedef int (*TinyLispStepHook)(void);

#define TINY_LISP_HOST_NIL 2
#define TINY_LISP_HOST_STRING 3
#ifdef AI
#define TINY_LISP_HOST_RESULT_SIZE 4096
#else
#define TINY_LISP_HOST_RESULT_SIZE 512
#endif

int tiny_lisp_define_host(const char *name, TinyLispHostFunction function);
void tiny_lisp_set_step_hook(TinyLispStepHook hook);
int tiny_lisp_eval(const char *expression, char *output, size_t output_size);
int tiny_lisp_eval_raw(const char *expression, char *output, size_t output_size);
int tiny_lisp_eval_source(const char *source, char *output, size_t output_size);

#endif
