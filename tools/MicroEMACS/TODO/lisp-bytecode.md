# Tiny Lisp Bytecode

Design record for the bytecode compiler and stack virtual machine in
`tinylisp.c`. The tree-walking interpreter (`evalExpr`) remains the
reference semantics; compilation is opt-in, and the compiler falls back
to the interpreter for every form it does not model.

## Scope

- New special form `(compile form)` that compiles its unevaluated
  argument (usually a `lambda`) into a `TYPE_BYTECODE` function value
  that `evalExpr` applies like a lambda.
- `runBytecode`, a stack VM with tail-call optimization for compiled
  functions.
- New primitives `compiled-function-p` and `disassemble` for inspection.
- Tests in `test/lisp.c` comparing compiled results against interpreted
  results for the same forms.

Non-goals: transparent auto-compilation, bytecode serialization, a
separate function-cell namespace, or benchmark-driven optimization.
Plain forms keep flowing through `evalExpr` unchanged.

## Object representation

`TYPE_BYTECODE` joins the `Type` enum and reuses the lambda/macro union
member (`params`, `body`, `env`), so no new union fields are introduced:

| field    | meaning for `TYPE_BYTECODE`              |
|----------|-----------------------------------------|
| `params` | parameter list, same shapes as `lambda` |
| `body`   | constant pool (list of literal objects) |
| `env`    | captured environment (closure)          |

Instruction bytes are allocated inline after the object header, so one
allocation holds header, fields and code. The object size is aligned up
to `sizeof (void *)` by `memoryAllocObject`, so `size` can exceed
`sizeof (Object) + codeLength`; the trailing padding is zeroed at
allocation and never executed, because every code sequence ends with an
`OP_RETURN` before the padding. The VM recovers the code extent from the
size and reads instructions at
`(unsigned char *)object + sizeof (Object)`. The copying collector moves
whole objects by `size`, so the code bytes survive collection untouched;
`TYPE_BYTECODE` joins the existing `TYPE_LAMBDA`/`TYPE_MACRO` Cheney case
so `params`, `body` and `env` are traced. `writeObject` prints compiled
functions as `#<Bytecode (params)>`.

Reusing the member also means `newEnv` binds bytecode parameters exactly
like lambda parameters (dotted rest arguments and argument-count errors
included), and `newObjectFrom` clones a compiled template into a closure
by allocating the same type and size and copying the code with it.

## Instruction set

Opcodes are one byte; every operand is a two-byte little-endian integer
(constant index, argument count, or absolute code offset). `POP`, `DUP`
and `RETURN` take no operand.

| opcode      | operand | effect                                         |
|-------------|---------|------------------------------------------------|
| `CONSTANT`  | k       | push pool[k]                                   |
| `LOOKUP`    | k       | push the value of pool[k] (a symbol) in env    |
| `SET`       | k       | pop value, `envSet` pool[k], push the value    |
| `POP`       |         | discard the top of stack                       |
| `DUP`       |         | duplicate the top of stack                     |
| `CALL`      | n       | pop n args plus fn, apply, push the result     |
| `TAILCALL`  | n       | as `CALL`, but resets the frame                |
| `JUMP`      | off     | pc = off                                       |
| `JUMP_NIL`  | off     | pop, pc = off when the value is nil            |
| `CLOSURE`   | k       | push a clone of pool[k] with env = current env |
| `INTERPRET` | k       | evaluate pool[k] with `evalExpr` in this env   |
| `RETURN`    |         | return the top of the stack as the frame result|

`RETURN` ends every frame before the alignment padding, so the VM and
`disassemble` both stop at it.

`INTERPRET` is the correctness escape hatch: `macro`, `interactive` and
anything else the compiler declines to model stays a pool constant and
is handed to the interpreter at runtime, byte for byte the same
semantics as before compilation.

## Compiler

`compileForm` consumes the same AST the reader produces:

1. Macro expansion happens at compile time: while the head symbol's
   value (resolved through the compile-time environment chain) is a
   `TYPE_MACRO`, the form is expanded with the interpreter's macro
   machinery. Expansion happens once at compile time instead of once
   per evaluation. Each compiled function carries an expansion budget
   (100, `COMPILE_MACRO_BUDGET`) shared by its nested forms; a
   self-expanding macro that would loop forever instead exhausts the
   budget and the form falls back to `INTERPRET`, keeping the compiler
   terminating without changing runtime semantics.
2. Special forms compile to dedicated code: `quote` (constant),
   `function`, `setq` (`SET`), `progn`, `if` and `cond` (jumps), and
   `lambda` (`CLOSURE` with a compiled template in the pool). A `cond`
   clause without a body yields the test value, like the interpreter,
   so its test compiles to `DUP` + `JUMP_NIL` and the nil path pops the
   duplicate. Anything else, including `macro`, `interactive` and
   nested `compile`, compiles to `INTERPRET`.
3. Symbols compile to `LOOKUP`, self-evaluating objects to `CONSTANT`,
   and applications compile their operands then emit `CALL` or
   `TAILCALL`.

Tail position is tracked through `progn` bodies, `if` branches and
`cond` clause bodies so calls in tail position emit `TAILCALL`. The
constant pool is find-or-add by pointer identity, so interned symbols
and the `nil`/`t` singletons share one entry (both are off-heap and
pass through `gcMoveObject` unchanged). Code is emitted into a `Buffer`
and jump offsets are patched after the branch bodies are compiled.

## Virtual machine

`runBytecode` receives already-rooted slots from its caller and roots
its own state with `GC_TRACE`:

- the value stack is a rooted cons chain; push allocates one cons, pop
  walks `cdr`;
- the code pointer is recomputed from the function slot on every
  instruction, because collection may move the object, while `pc` is an
  offset into the object and stays valid across moves;
- `CALL` applies the callee directly: `TYPE_BYTECODE` binds parameters
  with `newEnv` and recurses into `runBytecode`, `TYPE_LAMBDA` builds
  the environment and evaluates the last body form with `evalExpr`,
  `TYPE_HOST` calls `callHost`, and `TYPE_PRIMITIVE` replicates the
  interpreter's argument count check before calling;
- `TAILCALL` to a bytecode function resets function, env, `pc` and the
  stack instead of recursing, so compiled tail recursion runs in
  constant C stack space; a tail call to any other function is evaluated
  and returned as the frame's result;
- funcalling a macro value from compiled code raises an error: the
  interpreter hands macros unevaluated argument forms, which a runtime
  call site with evaluated arguments cannot reproduce. Global macros
  called by name are expanded at compile time, so this only affects
  macros stored in variables.

## evalExpr integration

One apply branch, mirroring the lambda branch, plus the `compile`
special form next to `lambda` in the primitive table and the
special-form enum:

```c
} else if ((*gcFunc)->type == TYPE_BYTECODE) {
  *gcArgs = evalList(gcArgs, gcEnv, GC_ROOTS);
  *gcEnv = newEnv(gcFunc, gcArgs, GC_ROOTS);
  return runBytecode(gcFunc, gcEnv, GC_ROOTS);
}
```

`compile` compiles its argument in the current environment, so the
resulting closure captures the same environment an interpreted `lambda`
written in that position would capture.

## Semantic differences

Deliberate and documented:

- Macros expand at compile time; redefining a macro after compilation
  does not change already compiled code.
- Special forms and macros are resolved through the compile-time
  environment chain; local shadowing of special-form names inside
  compiled code is not supported.
- Funcalling a macro value raises an error instead of expanding.
- An interpreted tail call entering compiled code keeps one extra C
  frame for the duration of the compiled call; compiled-to-compiled
  tail calls are fully iterative.

## Tests

`test/lisp.c` gains cases that compile and then apply: arithmetic and
`setq` (with the global side effect checked afterwards), `let`/`while`
(stdlib macros expanded at compile time), dotted rest arguments,
closures created by nested compiled lambdas, `cond` including a clause
without a body (whose result is the test value, matching the
interpreter), deep tail recursion (100000 calls that would exhaust the
C stack without `TAILCALL`), recursive `fib`, `compiled-function-p`,
printing as `#<Bytecode (params)>`, `disassemble` opcode output (plus
its error on non-compiled values), an `INTERPRET` fallback that keeps
`interactive` prefix semantics, and the error raised by funcalling a
macro value from compiled code.

## Validation

`./build.sh -b test clean all` followed by `lisp-test`, `syntax-test`
and `display-test`, a `LISP=no` minimal build check (`./build.sh -m`
with `eval-lisp` absent from the binary), and `git diff --check` on the
final diff.
