/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * Filename tinylisp.c
 * Derived from https://github.com/matp/tiny-lisp (Unlicense/public domain)
 */

#include <ctype.h>
#include <setjmp.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "tinylisp.h"

#define MEMORY_SIZE          131072UL
#define ERROR_SIZE           256
#define MAX_HOST_FUNCTIONS   48
#define MAX_HOST_ARGS        8
#define HOST_ARG_SIZE        32

typedef TinyLispHostFunction HostFunction;

typedef struct Object Object;

typedef enum Type {
  TYPE_NUMBER,
  TYPE_STRING,
  TYPE_SYMBOL,
  TYPE_CONS,
  TYPE_LAMBDA,
  TYPE_MACRO,
  TYPE_BYTECODE,
  TYPE_PRIMITIVE,
  TYPE_HOST,
  TYPE_ENV
} Type;

struct Object {
  Type type;
  size_t size;
  union {
    struct { double number; };                      // number
    struct { char string[sizeof (Object *[3])]; };  // string, symbol
    struct { Object *car, *cdr; };                  // cons
    struct { Object *params, *body, *env; };        // lambda, macro
    struct { int primitive; const char *name; };    // primitive
    struct { HostFunction eval; const char *host_name; };// host function
    struct { Object *parent, *vars, *vals; };       // env
    struct { Object *forward; };                    // forwarding pointer
  };
};

static Object *symbols = NULL;
static Object *nil = &(Object){ TYPE_SYMBOL, .string = "nil" };
static Object *t = &(Object){ TYPE_SYMBOL, .string = "t" };

typedef struct Stream {
  const char *buffer;
  size_t length, offset;
} Stream;

typedef struct Memory {
  size_t capacity, fromOffset, toOffset;
  void *fromSpace, *toSpace;
} Memory;

static Memory *memory = &(Memory){ MEMORY_SIZE, 0, 0, NULL, NULL };

typedef struct Buffer {
  char *data;
  size_t capacity, length;
} Buffer;

static Buffer outputBuffer;
static char errorData[ERROR_SIZE];
static Buffer errorBuffer = { errorData, ERROR_SIZE, 0 };

typedef struct EvalContext {
  jmp_buf *exception;
  Buffer previousOutput;
  jmp_buf *previousException;
} EvalContext;

#define MAX_EVAL_CONTEXTS 32

static jmp_buf *exceptionEnv = NULL;

typedef struct HostDefinition {
  const char *name;
  HostFunction eval;
} HostDefinition;

static HostDefinition hostDefinitions[MAX_HOST_FUNCTIONS];
static size_t hostDefinitionCount = 0;

static Object *environment = NULL;
static bool initialized = false;
static EvalContext evalContexts[MAX_EVAL_CONTEXTS];
static size_t evalContextCount = 0;
static Object *hostRoots = NULL;

static void bufferPutc(Buffer *buffer, char value);
static void bufferPuts(Buffer *buffer, const char *value);
static void bufferPrintf(Buffer *buffer, const char *format, ...);
static void writeObject(Object *object, bool readably, Buffer *buffer);
Object *reverseList(Object *list);

// EXCEPTION HANDLING /////////////////////////////////////////////////////////

#define exception(...)       exceptionWithObject(NULL, __VA_ARGS__)

#ifdef __GNUC__
void exceptionWithObject(Object *object, char *format, ...)
  __attribute__ ((noreturn, format(printf, 2, 3)));
#endif

void exceptionWithObject(Object *object, char *format, ...) {
  errorBuffer.length = 0;
  bufferPuts(&errorBuffer, "error: ");

  if (object) {
    writeObject(object, true, &errorBuffer);
    bufferPutc(&errorBuffer, ' ');
  }

  va_list args;
  va_start(args, format);
  {
    int length = vsnprintf(errorBuffer.data + errorBuffer.length,
                           errorBuffer.capacity - errorBuffer.length,
                           format, args);

    if (length > 0)
      errorBuffer.length += (size_t) length;
  }
  va_end(args);

  longjmp(*exceptionEnv, 1);
}

/* Host interrupt: an embedder may install a step hook to make long or
 * runaway evaluation stoppable (the ai agent wires its ESC gesture this
 * way). NULL — the default — leaves evaluation untouched, so hosts that
 * never set a hook pay one pointer test per step at most.
 */
static TinyLispStepHook stepHook = NULL;

#define STEP_CHECK_INTERVAL 1024

static void
stepHookCheck(void)
{
  static unsigned countdown = STEP_CHECK_INTERVAL;

  if (stepHook == NULL)
    return;
  if (--countdown == 0)
    {
      countdown = STEP_CHECK_INTERVAL;
      if (stepHook() != 0)
        exception("evaluation interrupted by host");
    }
}

static void
bufferPutc(Buffer *buffer, char value)
{
  if (buffer->length + 1 >= buffer->capacity)
    return;
  buffer->data[buffer->length++] = value;
  buffer->data[buffer->length] = 0;
}

static void
bufferPuts(Buffer *buffer, const char *value)
{
  size_t length = strlen(value);

  if (length >= buffer->capacity - buffer->length)
    length = buffer->capacity - buffer->length - 1;
  memcpy(buffer->data + buffer->length, value, length);
  buffer->length += length;
  buffer->data[buffer->length] = 0;
}

static void
bufferVPrintf(Buffer *buffer, const char *format, va_list args)
{
  int length = vsnprintf(buffer->data + buffer->length,
                         buffer->capacity - buffer->length,
                         format, args);

  if (length > 0)
    buffer->length += (size_t) length;
  if (buffer->length >= buffer->capacity)
    buffer->length = buffer->capacity - 1;
  buffer->data[buffer->length] = 0;
}

static void
bufferPrintf(Buffer *buffer, const char *format, ...)
{
  va_list args;

  va_start(args, format);
  bufferVPrintf(buffer, format, args);
  va_end(args);
}

// GARBAGE COLLECTION /////////////////////////////////////////////////////////

/* This implements Cheney's copying garbage collector, with which memory is
 * divided into two equal halves (semispaces): from- and to-space. From-space
 * is where new objects are allocated, whereas to-space is used during garbage
 * collection.
 *
 * When garbage collection is performed, objects that are still in use (live)
 * are copied from from-space to to-space. To-space then becomes the new
 * from-space and vice versa, thereby discarding all objects that have not
 * been copied.
 *
 * Our garbage collector takes as input a list of root objects. Objects that
 * can be reached by recursively traversing this list are considered live and
 * will be moved to to-space. When we move an object, we must also update its
 * pointer within the list to point to the objects new location in memory.
 *
 * However, this implies that our interpreter cannot use raw pointers to
 * objects in any function that might trigger garbage collection (or risk
 * causing a SEGV when accessing an object that has been moved). Instead,
 * objects must be added to the list and then only accessed through the
 * pointer inside the list.
 *
 * Thus, whenever we would have used a raw pointer to an object, we use a
 * pointer to the pointer inside the list instead:
 *
 *   function:              pointer to pointer inside list (Object **)
 *                                  |
 *                                  v
 *   list of root objects:  pointer to object (Object *)
 *                                  |
 *                                  v
 *   semispace:             object in memory
 *
 * GC_ROOTS and GC_PARAM are used to pass the list from function to function.
 *
 * GC_TRACE adds an object to the list and declares a variable which points to
 * the objects pointer inside the list.
 *
 *   GC_TRACE(gcX, X):  add object X to the list and declare Object **gcX
 *                      to point to the pointer to X inside the list.
 */

#define GC_ROOTS             gcRoots
#define GC_PARAM             Object *GC_ROOTS

#define GC_PASTE1(name, id)  name ## id
#define GC_PASTE2(name, id)  GC_PASTE1(name, id)
#define GC_UNIQUE(name)      GC_PASTE2(name, __LINE__)

#define GC_TRACE(name, init)                                                 \
  Object GC_UNIQUE(GC_ROOTS) = { TYPE_CONS, .car = init, .cdr = GC_ROOTS };  \
  Object **name = &GC_UNIQUE(GC_ROOTS).car;                                  \
  GC_ROOTS = &GC_UNIQUE(GC_ROOTS)

Object *gcMoveObject(Object *object) {
  // skip object if it is not within from-space (i.e. on the stack)
  if (object < (Object *)memory->fromSpace
    || object >= (Object *)((char *)memory->fromSpace + memory->fromOffset))
    return object;

  // if the object has already been moved, return its new location
  if (object->type == (Type)-1)
    return object->forward;

  // copy object to to-space
  Object *forward = (Object *)((char *)memory->toSpace + memory->toOffset);
  memcpy(forward, object, object->size);
  memory->toOffset += object->size;

  // mark object as moved and set forwarding pointer
  object->type = (Type)-1;
  object->forward = forward;

  return object->forward;
}

void gc(GC_PARAM) {
  memory->toOffset = 0;

  // move symbols and root objects
  symbols = gcMoveObject(symbols);

  for (Object *object = GC_ROOTS; object != nil; object = object->cdr)
    object->car = gcMoveObject(object->car);

  // iterate over objects in to-space and move all objects they reference
  for (Object *object = memory->toSpace;
    object < (Object *)((char *)memory->toSpace + memory->toOffset);
    object = (Object *)((char *)object + object->size)) {

    switch (object->type) {
      case TYPE_NUMBER:
      case TYPE_STRING:
      case TYPE_SYMBOL:
      case TYPE_PRIMITIVE:
      case TYPE_HOST:
        break;
      case TYPE_CONS:
        object->car = gcMoveObject(object->car);
        object->cdr = gcMoveObject(object->cdr);
        break;
      case TYPE_LAMBDA:
      case TYPE_MACRO:
      case TYPE_BYTECODE:
        object->params = gcMoveObject(object->params);
        object->body = gcMoveObject(object->body);
        object->env = gcMoveObject(object->env);
        break;
      case TYPE_ENV:
        object->parent = gcMoveObject(object->parent);
        object->vars = gcMoveObject(object->vars);
        object->vals = gcMoveObject(object->vals);
        break;
    }
  }

  // swap from- and to-space
  void *swap = memory->fromSpace;
  memory->fromSpace = memory->toSpace;
  memory->toSpace = swap;
  memory->fromOffset = memory->toOffset;
}

// MEMORY MANAGEMENT //////////////////////////////////////////////////////////

size_t memoryAlign(size_t size, size_t alignment) {
  return (size + alignment - 1) & ~(alignment - 1);
}

Object *memoryAllocObject(Type type, size_t size, GC_PARAM) {
  size = memoryAlign(size, sizeof (void *));

  // allocate from- and to-space
  if (!memory->fromSpace) {
    memory->fromSpace = malloc(memory->capacity * 2);
    if (memory->fromSpace == NULL)
      exception("out of memory, %lu bytes",
                (unsigned long)(memory->capacity * 2));

    memory->toSpace = (char *)memory->fromSpace + memory->capacity;
  }

  // run garbage collection if capacity exceeded
  if (memory->fromOffset + size >= memory->capacity)
    gc(GC_ROOTS);
  if (memory->fromOffset + size >= memory->capacity)
    exception("out of memory, %lu bytes", (unsigned long)size);

  // allocate object in from-space
  Object *object = (Object *)((char *)memory->fromSpace + memory->fromOffset);
  object->type = type;
  object->size = size;
  memory->fromOffset += size;

  return object;
}

// CONSTRUCTING OBJECTS ///////////////////////////////////////////////////////

Object *newObject(Type type, GC_PARAM) {
  return memoryAllocObject(type, sizeof (Object), GC_ROOTS);
}

Object *newObjectFrom(Object **from, GC_PARAM) {
  Object *object = memoryAllocObject((*from)->type, (*from)->size, GC_ROOTS);
  memcpy(object, *from, (*from)->size);
  return object;
}

Object *newNumber(double number, GC_PARAM) {
  Object *object = newObject(TYPE_NUMBER, GC_ROOTS);
  object->number = number;
  return object;
}

Object *newObjectWithString(Type type, size_t size, GC_PARAM) {
  size = (size > sizeof (((Object *)NULL)->string))
    ? size - sizeof (((Object *)NULL)->string)
    : 0;
  return memoryAllocObject(type, sizeof (Object) + size, GC_ROOTS);
}

Object *newStringWithLength(const char *string, size_t length, GC_PARAM) {
  size_t nEscapes = 0;

  for (size_t i = 1; i < length; ++i)
    if (string[i - 1] == '\\' && strchr("\\\"trn", string[i]))
      ++i, ++nEscapes;

  Object *object = newObjectWithString(TYPE_STRING,
    length - nEscapes + 1, GC_ROOTS);

  for (size_t r = 1, w = 0; r <= length; ++r) {
    if (string[r - 1] == '\\' && r < length) {
      switch (string[r]) {
      case '\\': object->string[w++] = '\\'; r++; break;
      case '"':  object->string[w++] = '"';  r++; break;
      case 't':  object->string[w++] = '\t'; r++; break;
      case 'r':  object->string[w++] = '\r'; r++; break;
      case 'n':  object->string[w++] = '\n'; r++; break;
      default:   object->string[w++] = '\\';      break;
      }
    } else
      object->string[w++] = string[r - 1];
  }

  object->string[length - nEscapes] = '\0';
  return object;
}

Object *newString(const char *string, GC_PARAM) {
  return newStringWithLength(string, strlen(string), GC_ROOTS);
}

Object *newCons(Object **car, Object **cdr, GC_PARAM) {
  Object *object = newObject(TYPE_CONS, GC_ROOTS);
  object->car = *car;
  object->cdr = *cdr;
  return object;
}

Object *newSymbolWithLength(const char *string, size_t length, GC_PARAM) {
  for (Object *object = symbols; object != nil; object = object->cdr)
    if (memcmp(object->car->string, string, length) == 0
      && object->car->string[length] == '\0')
      return object->car;

  GC_TRACE(gcObject, newObjectWithString(TYPE_SYMBOL, length + 1, GC_ROOTS));
  memcpy((*gcObject)->string, string, length);
  (*gcObject)->string[length] = '\0';

  symbols = newCons(gcObject, &symbols, GC_ROOTS);

  return *gcObject;
}

Object *newSymbol(const char *string, GC_PARAM) {
  return newSymbolWithLength(string, strlen(string), GC_ROOTS);
}

static void
validateParams(Object **params)
{
  Object *list;

  for (list = *params; list->type == TYPE_CONS; list = list->cdr) {
    if (list->car->type != TYPE_SYMBOL)
      exceptionWithObject(list->car, "is not a symbol");
    if (list->car == nil || list->car == t)
      exceptionWithObject(list->car, "cannot be used as a parameter");
  }

  if (list != nil && list->type != TYPE_SYMBOL)
    exceptionWithObject(list, "is not a symbol");
}

Object *newObjectWithClosure(
  Type type, Object **params, Object **body, Object **env, GC_PARAM) {
  validateParams(params);

  Object *object = newObject(type, GC_ROOTS);
  object->params = *params;
  object->body = *body;
  object->env = *env;
  return object;
}

Object *newLambda(Object **params, Object **body, Object **env, GC_PARAM) {
  return newObjectWithClosure(TYPE_LAMBDA, params, body, env, GC_ROOTS);
}

Object *newMacro(Object **params, Object **body, Object **env, GC_PARAM) {
  return newObjectWithClosure(TYPE_MACRO, params, body, env, GC_ROOTS);
}

/* A compiled function stores its instruction bytes inline after the object
 * header, so one allocation holds the header, its fields and the code.
 * The allocation is aligned to sizeof (void *), so trailing padding may
 * extend past the code; it is zeroed and execution stops at the RETURN
 * instruction the compiler appends, before any padding.
 */
Object *newBytecode(Object **params, Object **body, Object **env,
  const unsigned char *code, size_t length, GC_PARAM) {
  validateParams(params);

  Object *object = memoryAllocObject(TYPE_BYTECODE,
    sizeof (Object) + length, GC_ROOTS);
  object->params = *params;
  object->body = *body;
  object->env = *env;
  memcpy((unsigned char *)object + sizeof (Object), code, length);
  memset((unsigned char *)object + sizeof (Object) + length, 0,
    object->size - sizeof (Object) - length);
  return object;
}

Object *newPrimitive(int primitive, const char *name, GC_PARAM) {
  Object *object = newObject(TYPE_PRIMITIVE, GC_ROOTS);
  object->primitive = primitive;
  object->name = name;
  return object;
}

Object *newHost(HostFunction eval, const char *name, GC_PARAM) {
  Object *object = newObject(TYPE_HOST, GC_ROOTS);
  object->eval = eval;
  object->host_name = name;
  return object;
}

Object *primitiveCompiledFunctionP(Object **args, GC_PARAM);
Object *primitiveDisassemble(Object **args, GC_PARAM);

static bool
isOptionalParameter (Object *object)
{
  return object != nil && object != t && object->type == TYPE_SYMBOL
         && strcmp (object->string, "&optional") == 0;
}

Object *newEnv(Object **func, Object **vals, GC_PARAM) {
  GC_TRACE(gcObject, newObject(TYPE_ENV, GC_ROOTS));
  (*gcObject)->parent = nil;
  (*gcObject)->vars = nil;
  (*gcObject)->vals = nil;

  if ((*func) == nil)
    return *gcObject;
  else {
    GC_TRACE(gcVars, nil);
    GC_TRACE(gcVals, nil);
    GC_TRACE(gcVar, nil);
    GC_TRACE(gcVal, nil);
    GC_TRACE(gcParam, (*func)->params);
    GC_TRACE(gcArgument, *vals);
    bool optional = false;
    int nArgs = 0;

    while (*gcParam != nil && (*gcParam)->type == TYPE_CONS) {
      *gcVar = (*gcParam)->car;
      if (isOptionalParameter (*gcVar) != false) {
        optional = true;
        *gcVal = nil;
      } else {
        if (*gcArgument == nil) {
          if (!optional)
            exceptionWithObject(*func, "expects at least %d arguments", nArgs);
          *gcVal = nil;
        } else {
          if ((*gcArgument)->type != TYPE_CONS)
            exceptionWithObject(*gcArgument, "is not a list");
          *gcVal = (*gcArgument)->car;
          *gcArgument = (*gcArgument)->cdr;
        }
        ++nArgs;
      }
      *gcVars = newCons(gcVar, gcVars, GC_ROOTS);
      *gcVals = newCons(gcVal, gcVals, GC_ROOTS);
      *gcParam = (*gcParam)->cdr;
    }

    if (*gcParam != nil) {
      if ((*gcParam)->type != TYPE_SYMBOL)
        exceptionWithObject(*gcParam, "is not a symbol");
      if (*gcArgument != nil && (*gcArgument)->type != TYPE_CONS)
        exceptionWithObject(*gcArgument, "is not a list");
      *gcVar = *gcParam;
      *gcVal = *gcArgument;
      *gcVars = newCons(gcVar, gcVars, GC_ROOTS);
      *gcVals = newCons(gcVal, gcVals, GC_ROOTS);
      ++nArgs;
      *gcArgument = nil;
    }
    if (*gcArgument != nil)
      exceptionWithObject(*func, "expects at most %d arguments", nArgs);

    (*gcObject)->parent = (*func)->env;
    (*gcObject)->vars = reverseList(*gcVars);
    (*gcObject)->vals = reverseList(*gcVals);
  }

  return *gcObject;
}

// STREAM INPUT ///////////////////////////////////////////////////////////////

int streamGetc(Stream *stream) {
  if (stream->offset >= stream->length) {
    if (!stream->length && stream->buffer != NULL && *stream->buffer != 0) {
      stream->length = strlen(stream->buffer);
      return streamGetc(stream);
    }
    return EOF;
  }

  return (unsigned char)stream->buffer[stream->offset++];
}

Stream *streamSeek(Stream *stream, int offset) {
  if (offset < 0) {
    size_t backward = (size_t)(-(long)offset);

    stream->offset = backward >= stream->offset ? 0 : stream->offset - backward;
  } else
    stream->offset += (size_t)offset;
  return stream;
}

int streamPeek(Stream *stream) {
  int ch = streamGetc(stream);
  if (ch != EOF)
    streamSeek(stream, -1);
  return ch;
}

// READING S-EXPRESSIONS //////////////////////////////////////////////////////

Object *readExpr(Stream *stream, GC_PARAM);

int readNext(Stream *stream) {
  for (;;) {
    int ch = streamGetc(stream);
    if (ch == '#' && streamPeek(stream) == '!') {
      while ((ch = streamGetc(stream)) != EOF && ch != '\n');
      continue;
    }
    if (ch == ';')
      while ((ch = streamGetc(stream)) != EOF && ch != '\n');
    if (isspace(ch))
      continue;
    return ch;
  }
}

int peekNext(Stream *stream) {
  int ch = readNext(stream);
  if (ch != EOF)
    streamSeek(stream, -1);
  return ch;
}

int readWhile(Stream *stream, int (*predicate)(int ch)) {
  for (;;) {
    int ch = streamPeek(stream);
    if (!predicate(ch))
      return ch;
    streamGetc(stream);
  }
}

Object *readUnary(Stream *stream, const char *symbol, GC_PARAM) {
  if (peekNext(stream) == EOF)
    exception("unexpected end of stream in %s", symbol);

  GC_TRACE(gcSymbol, newSymbol(symbol, GC_ROOTS));
  GC_TRACE(gcObject, readExpr(stream, GC_ROOTS));

  *gcObject = newCons(gcObject, &nil, GC_ROOTS);
  *gcObject = newCons(gcSymbol, gcObject, GC_ROOTS);

  return *gcObject;
}

Object *readString(Stream *stream, GC_PARAM) {
  size_t offset = stream->offset;

  for (bool isEscaped = false;;) {
    int ch = streamGetc(stream);
    if (ch == EOF)
      exception("unexpected end of stream in string literal \"%.*s\"",
        (int)(stream->offset - offset), stream->buffer + offset);
    if (ch == '"' && !isEscaped)
      return newStringWithLength(stream->buffer + offset,
        stream->offset - offset - 1, GC_ROOTS);

    isEscaped = (ch == '\\' && !isEscaped);
  }
}

int isSymbolChar(int ch) {
  static const char *valid = "!#$%&*+-./:<=>?@^_~";
  return isalnum(ch) || strchr(valid, ch);
}

Object *readNumberOrSymbol(Stream *stream, GC_PARAM) {
  size_t offset = stream->offset;
  int ch = streamPeek(stream);

  // skip optional leading sign
  if (ch == '+' || ch == '-') {
    streamGetc(stream);
    ch = streamPeek(stream);
  }

  // try to read a number in integer or decimal format
  if (ch == '.' || isdigit(ch)) {
    if (isdigit(ch))
      ch = readWhile(stream, isdigit);
    if (!isSymbolChar(ch))
      return newNumber(strtol(stream->buffer + offset, NULL, 10), GC_ROOTS);
    if (ch == '.') {
      ch = streamGetc(stream);
      if (isdigit(streamPeek(stream))) {
        ch = readWhile(stream, isdigit);
        if (!isSymbolChar(ch))
          return newNumber(strtod(stream->buffer + offset, NULL), GC_ROOTS);
      }
    }
  }

  // non-numeric character encountered, read a symbol
  readWhile(stream, isSymbolChar);
  return newSymbolWithLength(stream->buffer + offset,
    stream->offset - offset, GC_ROOTS);
}

Object *reverseList(Object *list) {
  Object *object = nil;

  while (list != nil) {
    Object *swap = list;
    list = list->cdr;
    swap->cdr = object;
    object = swap;
  }

  return object;
}

Object *readList(Stream *stream, GC_PARAM) {
  GC_TRACE(gcList, nil);
  GC_TRACE(gcLast, nil);

  for (;;) {
    int ch = readNext(stream);
    if (ch == EOF)
      exception("unexpected end of stream in list");
    else if (ch == ')')
      return reverseList(*gcList);
    else if (ch == '.' && !isSymbolChar(streamPeek(stream))) {
      if (*gcLast == nil)
        exception("unexpected dot at start of list");
      if ((ch = peekNext(stream)) == ')')
        exception("expected object at end of dotted list");
      if (!(*gcLast = readExpr(stream, GC_ROOTS)))
        exception("unexpected end of stream in dotted list");
      if ((ch = peekNext(stream)) != ')')
        exception("unexpected object at end of dotted list");

      readNext(stream);
      Object *list = reverseList(*gcList);
      (*gcList)->cdr = *gcLast;

      return list;
    } else {
      *gcLast = readExpr(streamSeek(stream, -1), GC_ROOTS);
      *gcList = newCons(gcLast, gcList, GC_ROOTS);
    }
  }
}

Object *readExpr(Stream *stream, GC_PARAM) {
  for (;;) {
    int ch = readNext(stream);
    if (ch == EOF)
      return NULL;
    else if (ch == '#' && streamPeek(stream) == '\'')
      {
        streamGetc(stream);
        return readUnary(stream, "function", GC_ROOTS);
      }
    else if (ch == '\'')
      return readUnary(stream, "quote", GC_ROOTS);
    else if (ch == '"')
      return readString(stream, GC_ROOTS);
    else if (ch == '(')
      return readList(stream, GC_ROOTS);
    else if (isSymbolChar(ch)
      && (ch != '.' || isSymbolChar(streamPeek(stream))))
      return readNumberOrSymbol(streamSeek(stream, -1), GC_ROOTS);
    else
      exception("unexpected character, `%c'", ch);
  }
}

// WRITING OBJECTS ////////////////////////////////////////////////////////////

void writeObject(Object *object, bool readably, Buffer *buffer) {
  switch (object->type) {
#define CASE(type, ...)                                                      \
  case type:                                                                 \
    bufferPrintf(buffer, __VA_ARGS__);                                       \
    break
  CASE(TYPE_NUMBER, "%g", object->number);
  CASE(TYPE_SYMBOL, "%s", object->string);
  CASE(TYPE_PRIMITIVE, "#<Primitive %s>", object->name);
#undef CASE
  case TYPE_STRING:
    if (readably) {
      bufferPutc(buffer, '"');
      for (char *string = object->string; *string; ++string) {
        switch (*string) {
        case '"':  bufferPuts(buffer, "\\\""); break;
        case '\t': bufferPuts(buffer, "\\t");  break;
        case '\r': bufferPuts(buffer, "\\r");  break;
        case '\n': bufferPuts(buffer, "\\n");  break;
        case '\\': bufferPuts(buffer, "\\\\"); break;
        default:   bufferPutc(buffer, *string); break;
        }
      }
      bufferPutc(buffer, '"');
    } else
      bufferPuts(buffer, object->string);
    break;
  case TYPE_CONS:
    bufferPutc(buffer, '(');
    writeObject(object->car, readably, buffer);
    while (object->cdr != nil) {
      object = object->cdr;
      if (object->type == TYPE_CONS) {
        bufferPutc(buffer, ' ');
        writeObject(object->car, readably, buffer);
      } else {
        bufferPuts(buffer, " . ");
        writeObject(object, readably, buffer);
        break;
      }
    }
    bufferPutc(buffer, ')');
    break;
#define CASE(type, name, object)                                             \
  case type:                                                                 \
    bufferPrintf(buffer, "#<%s ", name);                                     \
    writeObject(object, readably, buffer);                                   \
    bufferPutc(buffer, '>');                                                 \
    break
  CASE(TYPE_LAMBDA, "Lambda", object->params);
  CASE(TYPE_MACRO, "Macro", object->params);
  CASE(TYPE_BYTECODE, "Bytecode", object->params);
  CASE(TYPE_ENV, "Env", object->vars);
#undef CASE
  case TYPE_HOST:
    bufferPrintf(buffer, "#<Function %s>", object->host_name);
    break;
  }
}

// ENVIRONMENT ////////////////////////////////////////////////////////////////

/* An environment consists of a pointer to its parent environment (if any) and
 * two parallel lists - vars and vals.
 *
 * Case 1 - vars is a regular list:
 *   vars: (a b c), vals: (1 2 3)        ; a = 1, b = 2, c = 3
 *
 * Case 2 - vars is a dotted list:
 *   vars: (a b . c), vals: (1 2)        ; a = 1, b = 2, c = nil
 *   vars: (a b . c), vals: (1 2 3)      ; a = 1, b = 2, c = (3)
 *   vars: (a b . c), vals: (1 2 3 4 5)  ; a = 1, b = 2, c = (3 4 5)
 *
 * Case 3 - vars is a symbol:
 *   vars: a, vals: nil                  ; a = nil
 *   vars: a, vals: (1)                  ; a = (1)
 *   vars: a, vals: (1 2 3)              ; a = (1 2 3)
 *
 * Case 4 - vars and vals are both nil:
 *   vars: nil, vals: nil
 */

Object *envLookup(Object *var, Object *env) {
  for (; env != nil; env = env->parent) {
    Object *vars = env->vars, *vals = env->vals;

    for (; vars->type == TYPE_CONS; vars = vars->cdr, vals = vals->cdr)
      if (vars->car == var)
        return vals->car;

    if (vars == var)
      return vals;
  }

  exceptionWithObject(var, "has no value");
}

Object *envAdd(Object **var, Object **val, Object **env, GC_PARAM) {
  GC_TRACE(gcVars, newCons(var, &nil, GC_ROOTS));
  GC_TRACE(gcVals, newCons(val, &nil, GC_ROOTS));

  (*gcVars)->cdr = (*env)->vars, (*env)->vars = *gcVars;
  (*gcVals)->cdr = (*env)->vals, (*env)->vals = *gcVals;

  return *val;
}

Object *envSet(Object **var, Object **val, Object **env, GC_PARAM) {
  GC_TRACE(gcEnv, *env);

  for (;;) {
    Object *vars = (*gcEnv)->vars, *vals = (*gcEnv)->vals;

    for (; vars->type == TYPE_CONS; vars = vars->cdr, vals = vals->cdr) {
      if (vars->car == *var)
        return vals->car = *val;
      if (vars->cdr == *var)
        return vals->cdr = *val;
    }

    if ((*gcEnv)->parent == nil)
      return envAdd(var, val, gcEnv, GC_ROOTS);
    else
      *gcEnv = (*gcEnv)->parent;
  }
}

Object *envLookupOptional(Object *var, Object *env) {
  for (; env != nil; env = env->parent) {
    Object *vars = env->vars, *vals = env->vals;

    for (; vars->type == TYPE_CONS; vars = vars->cdr, vals = vals->cdr)
      if (vars->car == var)
        return vals->car;

    if (vars == var)
      return vals;
  }

  return nil;
}

// PRIMITIVES /////////////////////////////////////////////////////////////////

Object *primitiveAtom(Object **args, GC_PARAM) {
  return ((*args)->car->type != TYPE_CONS) ? t : nil;
}

Object *primitiveEq(Object **args, GC_PARAM) {
  Object *first = (*args)->car, *second = (*args)->cdr->car;

  if (first->type == TYPE_NUMBER && second->type == TYPE_NUMBER)
    return (first->number == second->number) ? t : nil;
  else if (first->type == TYPE_STRING && second->type == TYPE_STRING)
    return !strcmp(first->string, second->string) ? t : nil;
  else
    return (first == second) ? t : nil;
}

Object *primitiveFboundp(Object **args, GC_PARAM) {
  Object *object = envLookupOptional((*args)->car, environment);

  (void) gcRoots;
  return (object->type == TYPE_LAMBDA
          || object->type == TYPE_MACRO
          || object->type == TYPE_BYTECODE
          || object->type == TYPE_PRIMITIVE
          || object->type == TYPE_HOST) ? t : nil;
}

Object *primitiveCountChar(Object **args, GC_PARAM) {
  GC_TRACE(gcText, (*args)->car);
  GC_TRACE(gcTarget, (*args)->cdr->car);
  size_t count = 0;

  if ((*gcText)->type != TYPE_STRING)
    exceptionWithObject(*gcText, "is not a string");
  if ((*gcTarget)->type != TYPE_STRING
      || strlen((*gcTarget)->string) != 1)
    exceptionWithObject(*gcTarget, "is not a one-character string");

  for (const char *text = (*gcText)->string; *text != 0; text++)
    if (*text == (*gcTarget)->string[0])
      count++;

  return newNumber((double) count, GC_ROOTS);
}

/* String pieces copied byte-exact (newObjectWithString, the same
 * allocation callHost uses) rather than newStringWithLength, whose
 * reader service unescapes backslash sequences: substring, concat, and
 * split must reproduce their input bytes verbatim. All scanning works
 * in offsets from the traced string because collection moves objects. */

Object *primitiveStringLength(Object **args, GC_PARAM) {
  if ((*args)->car->type != TYPE_STRING)
    exceptionWithObject((*args)->car, "is not a string");
  return newNumber((double) strlen((*args)->car->string), GC_ROOTS);
}

Object *primitiveSubstring(Object **args, GC_PARAM) {
  GC_TRACE(gcString, (*args)->car);
  double startValue = (*args)->cdr->car->number;
  double endValue = (double) -1;
  size_t length;
  long start, end;

  if ((*gcString)->type != TYPE_STRING)
    exceptionWithObject(*gcString, "is not a string");
  if ((*args)->cdr->car->type != TYPE_NUMBER
      || startValue != (double) (long) startValue)
    exceptionWithObject((*args)->cdr->car, "is not an integer");
  if ((*args)->cdr->cdr != nil) {
    endValue = (*args)->cdr->cdr->car->number;
    if ((*args)->cdr->cdr->car->type != TYPE_NUMBER
        || endValue != (double) (long) endValue)
      exceptionWithObject((*args)->cdr->cdr->car, "is not an integer");
  }
  length = strlen((*gcString)->string);
  start = (long) startValue;
  end = endValue < 0 ? (long) length : (long) endValue;
  if (start < 0 || end < start || end > (long) length)
    exceptionWithObject(*gcString, "is out of range for substring");

  {
    size_t piece = (size_t) (end - start);
    Object *object = newObjectWithString(TYPE_STRING, piece + 1, GC_ROOTS);

    memcpy(object->string, (*gcString)->string + start, piece);
    object->string[piece] = 0;
    return object;
  }
}

Object *primitiveConcat(Object **args, GC_PARAM) {
  GC_TRACE(gcArgs, *args);
  GC_TRACE(gcPiece, nil);
  size_t total = 0;
  size_t used = 0;

  for (Object *arg = *gcArgs; arg != nil; arg = arg->cdr) {
    if (arg->car->type != TYPE_STRING)
      exceptionWithObject(arg->car, "is not a string");
    total += strlen(arg->car->string);
  }
  *gcPiece = newObjectWithString(TYPE_STRING, total + 1, GC_ROOTS);
  for (Object *arg = *gcArgs; arg != nil; arg = arg->cdr) {
    size_t length = strlen(arg->car->string);

    memcpy((*gcPiece)->string + used, arg->car->string, length);
    used += length;
  }
  (*gcPiece)->string[used] = 0;
  return *gcPiece;
}

/* (split string [separator]) — the pieces of a string. Without a
 * separator, or with an empty one, they are the maximal runs of
 * non-whitespace; with one, they sit between its occurrences and empty
 * pieces stay. An empty string splits to nil. The list is built by
 * prepending, then relinked in order — the relink allocates nothing,
 * so its raw pointers stay valid.
 */
Object *primitiveSplit(Object **args, GC_PARAM) {
  GC_TRACE(gcText, (*args)->car);
  GC_TRACE(gcSeparator, nil);
  GC_TRACE(gcList, nil);
  GC_TRACE(gcPiece, nil);
  size_t textLength;
  size_t offset = 0;

  if ((*gcText)->type != TYPE_STRING)
    exceptionWithObject(*gcText, "is not a string");
  textLength = strlen((*gcText)->string);
  if ((*args)->cdr != nil) {
    *gcSeparator = (*args)->cdr->car;
    if ((*gcSeparator)->type != TYPE_STRING)
      exceptionWithObject(*gcSeparator, "is not a string");
  }
  if (textLength == 0)
    return nil;

  if (*gcSeparator == nil || (*gcSeparator)->string[0] == 0) {
    while (offset < textLength) {
      size_t start;

      while (offset < textLength && strchr(" \t\r\n", (*gcText)->string[offset]) != NULL)
        offset++;
      if (offset >= textLength)
        break;
      start = offset;
      while (offset < textLength && strchr(" \t\r\n", (*gcText)->string[offset]) == NULL)
        offset++;
      *gcPiece = newObjectWithString(TYPE_STRING, offset - start + 1, GC_ROOTS);
      memcpy((*gcPiece)->string, (*gcText)->string + start, offset - start);
      (*gcPiece)->string[offset - start] = 0;
      *gcList = newCons(gcPiece, gcList, GC_ROOTS);
    }
  } else {
    size_t separatorLength = strlen((*gcSeparator)->string);

    for (;;) {
      const char *found = strstr((*gcText)->string + offset, (*gcSeparator)->string);
      size_t piece = found != NULL ? (size_t) (found - ((*gcText)->string + offset))
                                   : textLength - offset;

      *gcPiece = newObjectWithString(TYPE_STRING, piece + 1, GC_ROOTS);
      memcpy((*gcPiece)->string, (*gcText)->string + offset, piece);
      (*gcPiece)->string[piece] = 0;
      *gcList = newCons(gcPiece, gcList, GC_ROOTS);
      if (found == NULL)
        break;
      offset += piece + separatorLength;
    }
  }

  {
    Object *forward = nil;
    Object *current = *gcList;

    while (current != nil) {
      Object *next = current->cdr;

      current->cdr = forward;
      forward = current;
      current = next;
    }
    return forward;
  }
}

Object *primitiveCar(Object **args, GC_PARAM) {
  Object *first = (*args)->car;

  if (first == nil)
    return nil;
  else if (first->type == TYPE_CONS)
    return first->car;
  else
    exceptionWithObject(first, "is not a list");
}

Object *primitiveCdr(Object **args, GC_PARAM) {
  Object *first = (*args)->car;

  if (first == nil)
    return nil;
  else if (first->type == TYPE_CONS)
    return first->cdr;
  else
    exceptionWithObject(first, "is not a list");
}

Object *primitiveCons(Object **args, GC_PARAM) {
  GC_TRACE(gcFirst, (*args)->car);
  GC_TRACE(gcSecond, (*args)->cdr->car);

  return newCons(gcFirst, gcSecond, GC_ROOTS);
}

Object *primitivePrint(Object **args, GC_PARAM) {
  bufferPutc(&outputBuffer, '\n');
  writeObject((*args)->car, true, &outputBuffer);
  bufferPutc(&outputBuffer, ' ');
  return (*args)->car;
}

Object *primitivePrinc(Object **args, GC_PARAM) {
  writeObject((*args)->car, false, &outputBuffer);
  return (*args)->car;
}

#define DEFINE_PRIMITIVE_ARITHMETIC(name, op, init)                          \
Object *name(Object **args, GC_PARAM) {                                      \
  if (*args == nil)                                                          \
    return newNumber(init, GC_ROOTS);                                        \
  else if ((*args)->car->type != TYPE_NUMBER)                                \
    exceptionWithObject((*args)->car, "is not a number");                    \
  else {                                                                     \
    Object *object, *rest;                                                   \
                                                                             \
    if ((*args)->cdr == nil) {                                               \
      object = newNumber(init, GC_ROOTS);                                    \
      rest = *args;                                                          \
    } else {                                                                 \
      GC_TRACE(gcFirst, (*args)->car);                                       \
      object = newObjectFrom(gcFirst, GC_ROOTS);                             \
      rest = (*args)->cdr;                                                   \
    }                                                                        \
                                                                             \
    for (; rest != nil; rest = rest->cdr) {                                  \
      if (rest->car->type != TYPE_NUMBER)                                    \
        exceptionWithObject(rest->car, "is not a number");                   \
                                                                             \
      object->number = object->number op rest->car->number;                  \
    }                                                                        \
                                                                             \
    return object;                                                           \
  }                                                                          \
}

DEFINE_PRIMITIVE_ARITHMETIC(primitiveAdd,      +, 0)
DEFINE_PRIMITIVE_ARITHMETIC(primitiveSubtract, -, 0)
DEFINE_PRIMITIVE_ARITHMETIC(primitiveMultiply, *, 1)
DEFINE_PRIMITIVE_ARITHMETIC(primitiveDivide,   /, 1)

#define DEFINE_PRIMITIVE_RELATIONAL(name, op)                                \
Object *name(Object **args, GC_PARAM) {                                      \
  if ((*args)->car->type != TYPE_NUMBER)                                     \
    exceptionWithObject((*args)->car, "is not a number");                    \
  else {                                                                     \
    Object *rest = *args;                                                    \
    bool result = true;                                                      \
                                                                             \
    for (; result && rest->cdr != nil; rest = rest->cdr) {                   \
      if (rest->cdr->car->type != TYPE_NUMBER)                               \
        exceptionWithObject(rest->cdr->car, "is not a number");              \
                                                                             \
      result &= rest->car->number op rest->cdr->car->number;                 \
    }                                                                        \
                                                                             \
    return result ? t : nil;                                                 \
  }                                                                          \
}

DEFINE_PRIMITIVE_RELATIONAL(primitiveEqual,        ==)
DEFINE_PRIMITIVE_RELATIONAL(primitiveLess,         < )
DEFINE_PRIMITIVE_RELATIONAL(primitiveLessEqual,    <=)
DEFINE_PRIMITIVE_RELATIONAL(primitiveGreater,      > )
DEFINE_PRIMITIVE_RELATIONAL(primitiveGreaterEqual, >=)

typedef struct Primitive {
  const char *name;
  int nMinArgs, nMaxArgs;
  Object *(* eval)(Object **args, GC_PARAM);
} Primitive;

/* Convert a tool-parameter string into a number. strtod must consume the
 * whole string: "42x", "", and "abc" raise rather than parse partially.
 */
Object *primitiveStringToNumber(Object **args, GC_PARAM) {
  Object *object = (*args)->car;

  if (object->type != TYPE_STRING)
    exceptionWithObject(object, "is not a string");

  char *end = NULL;
  double value = strtod(object->string, &end);
  if (end == object->string || *end != '\0')
    exceptionWithObject(object, "is not a number");

  return newNumber(value, GC_ROOTS);
}

/* Print with the same "%g" writeObject uses, so numbers round-trip
 * identically: 42 stays "42", never "42.000000".
 */
Object *primitiveNumberToString(Object **args, GC_PARAM) {
  Object *object = (*args)->car;

  if (object->type != TYPE_NUMBER)
    exceptionWithObject(object, "is not a number");

  char buffer[64];
  int length = snprintf(buffer, sizeof buffer, "%g", object->number);
  if (length < 0 || (size_t)length >= sizeof buffer)
    exceptionWithObject(object, "cannot be converted to a string");

  return newString(buffer, GC_ROOTS);
}

/* read — parse one form from a string: read is to strings what the
   loader is to files.  Trailing text after the form is an error, the
   same rule the loader applies to a file of expressions. */
Object *primitiveRead(Object **args, GC_PARAM) {
  Object *object = (*args)->car;

  if (object->type != TYPE_STRING)
    exceptionWithObject(object, "is not a string");

  Stream stream = { object->string, strlen(object->string), 0 };

  if (peekNext(&stream) == EOF)
    exception("unexpected end of input in read");

  GC_TRACE(gcObject, readExpr(&stream, GC_ROOTS));

  if (peekNext(&stream) != EOF)
    exception("unexpected data after expression in read");

  return *gcObject;
}

/* assoc — (assoc key alist) returns the first pair whose car matches
   the key, or nil.  Keys compare the way eq does: numbers by value,
   strings by content, everything else by identity. */
Object *primitiveAssoc(Object **args, GC_PARAM) {
  Object *key = (*args)->car;
  Object *list = (*args)->cdr->car;

  (void) gcRoots;
  for (; list->type == TYPE_CONS; list = list->cdr) {
    Object *pair = list->car;

    if (pair->type != TYPE_CONS)
      exceptionWithObject(pair, "is not an association list");

    Object *candidate = pair->car;

    if (key->type == TYPE_NUMBER && candidate->type == TYPE_NUMBER
        && key->number == candidate->number)
      return pair;
    if (key->type == TYPE_STRING && candidate->type == TYPE_STRING
        && strcmp(key->string, candidate->string) == 0)
      return pair;
    if (key == candidate)
      return pair;
  }

  return nil;
}

// equal: structural comparison where eq stops at identity - strings
// by content, numbers by value, conses recursively, other atoms by
// eq's rules. Replaces the prelude defun, which overwrote the
// primitive this table seeds after startup.
static int equalObjects(Object *first, Object *second) {
  if (first->type == TYPE_CONS && second->type == TYPE_CONS)
    return equalObjects(first->car, second->car)
           && equalObjects(first->cdr, second->cdr);
  if (first->type == TYPE_CONS || second->type == TYPE_CONS)
    return 0;
  if (first->type != second->type)
    return 0;
  if (first->type == TYPE_NUMBER)
    return first->number == second->number;
  if (first->type == TYPE_STRING)
    return !strcmp(first->string, second->string);
  return first == second;
}

Object *primitiveStructuralEqual(Object **args, GC_PARAM) {
  (void) gcRoots;
  return equalObjects((*args)->car, (*args)->cdr->car) ? t : nil;
}

// nth: 0-based list access with the prelude defun's semantics minus
// its bugs - the index must be a nonnegative integer (the defun
// looped forever on negatives), running off the end returns nil so
// short JSON arrays degrade gracefully, and any other non-cons
// argument raises.
Object *primitiveNth(Object **args, GC_PARAM) {
  Object *index = (*args)->car, *list = (*args)->cdr->car;
  long n;

  (void) gcRoots;
  if (index->type != TYPE_NUMBER
      || index->number != (double) (long) index->number)
    exceptionWithObject(index, "is not an integer");
  n = (long) index->number;
  if (n < 0)
    exceptionWithObject(index, "is a negative index");
  while (n > 0) {
    if (list == nil)
      return nil;
    if (list->type != TYPE_CONS)
      exceptionWithObject(list, "is not a list");
    list = list->cdr;
    n--;
  }
  if (list == nil)
    return nil;
  if (list->type != TYPE_CONS)
    exceptionWithObject(list, "is not a list");
  return list->car;
}

Primitive primitives[] = {
  { "quote",  1,  1, NULL /* special form */ },
  { "function", 1, 1, NULL /* special form */ },
  { "setq",   0, -2, NULL /* special form */ },
  { "progn",  0, -1, NULL /* special form */ },
  { "if",     2,  3, NULL /* special form */ },
  { "cond",   0, -1, NULL /* special form */ },
  { "lambda", 1, -1, NULL /* special form */ },
  { "macro",  1, -1, NULL /* special form */ },
  { "interactive", 0, 1, NULL /* special form */ },
  { "compile", 1, 1, NULL /* special form */ },
  { "let",    2, -1, NULL /* special form */ },
  { "let*",   2, -1, NULL /* special form */ },
  { "atom",   1,  1, primitiveAtom         },
  { "eq",     2,  2, primitiveEq           },
  { "fboundp", 1, 1, primitiveFboundp      },
  { "count-char", 2, 2, primitiveCountChar },
  { "string-length", 1, 1, primitiveStringLength },
  { "string-to-number", 1, 1, primitiveStringToNumber },
  { "number-to-string", 1, 1, primitiveNumberToString },
  { "substring", 2, 3, primitiveSubstring },
  { "concat", 0, -1, primitiveConcat },
  { "split", 1, 2, primitiveSplit },
  { "car",    1,  1, primitiveCar          },
  { "cdr",    1,  1, primitiveCdr          },
  { "cons",   2,  2, primitiveCons         },
  { "print",  1,  1, primitivePrint        },
  { "princ",  1,  1, primitivePrinc        },
  { "+",      0, -1, primitiveAdd          },
  { "-",      1, -1, primitiveSubtract     },
  { "*",      0, -1, primitiveMultiply     },
  { "/",      1, -1, primitiveDivide       },
  { "=",      1, -1, primitiveEqual        },
  { "<",      1, -1, primitiveLess         },
  { "<=",     1, -1, primitiveLessEqual    },
  { ">",      1, -1, primitiveGreater      },
  { ">=",     1, -1, primitiveGreaterEqual },
  { "compiled-function-p", 1, 1, primitiveCompiledFunctionP },
  { "disassemble", 1, 1, primitiveDisassemble },
  { "read", 1, 1, primitiveRead },
  { "assoc", 2, 2, primitiveAssoc },
  { "equal", 2, 2, primitiveStructuralEqual },
  { "nth", 2, 2, primitiveNth }
};

// Special forms handled by evalExpr. Must be in the same order as above.
enum {
  PRIMITIVE_QUOTE,
  PRIMITIVE_FUNCTION,
  PRIMITIVE_SETQ,
  PRIMITIVE_PROGN,
  PRIMITIVE_IF,
  PRIMITIVE_COND,
  PRIMITIVE_LAMBDA,
  PRIMITIVE_MACRO,
  PRIMITIVE_INTERACTIVE,
  PRIMITIVE_COMPILE,
  PRIMITIVE_LET,
  PRIMITIVE_LETSTAR
};

// EVALUATION /////////////////////////////////////////////////////////////////

/* Scheme-style tail recursive evaluation. evalProgn, evalIf and evalCond
 * return the object in the tail recursive position to be evaluated by
 * evalExpr. Macros are expanded in-place the first time they are evaluated.
 */

Object *evalExpr(Object **object, Object **env, GC_PARAM);
Object *runBytecode(Object **gcFunc, Object **gcEnv, GC_PARAM);
Object *evalCompile(Object **args, Object **env, GC_PARAM);

Object *evalSetq(Object **args, Object **env, GC_PARAM) {
  if (*args == nil)
    return nil;
  else {
    GC_TRACE(gcVar, (*args)->car);
    GC_TRACE(gcVal, (*args)->cdr->car);

    if ((*gcVar)->type != TYPE_SYMBOL)
      exceptionWithObject(*gcVar, "is not a symbol");
    if (*gcVar == nil || *gcVar == t)
      exceptionWithObject(*gcVar, "is a constant and cannot be set");

    *gcVal = evalExpr(gcVal, env, GC_ROOTS);
    envSet(gcVar, gcVal, env, GC_ROOTS);

    if ((*args)->cdr->cdr == nil)
      return *gcVal;
    else {
      GC_TRACE(gcArgs, (*args)->cdr->cdr);
      return evalSetq(gcArgs, env, GC_ROOTS);
    }
  }
}

Object *evalProgn(Object **args, Object **env, GC_PARAM) {
  if (*args == nil)
    return nil;
  else if ((*args)->cdr == nil)
    return (*args)->car;
  else {
    GC_TRACE(gcObject, (*args)->car);
    GC_TRACE(gcArgs, (*args)->cdr);

    evalExpr(gcObject, env, GC_ROOTS);
    return evalProgn(gcArgs, env, GC_ROOTS);
  }
}

/* Add each (symbol value) binding to *env with envAdd, evaluating values
 * against outer — the environment let was called in, so plain let
 * bindings cannot see each other, or against *env itself when let* wants
 * each value to see the bindings made so far. envAdd conses onto the
 * frame's vars/vals lists, so setq inside the body writes the let binding
 * where envSet finds it: the change is visible in the body and dies with
 * the frame instead of leaking into the global session. */
static void bindLet(Object **args, Object **env, Object **outer, GC_PARAM) {
  if (*args == nil)
    return;
  else {
    if ((*args)->type != TYPE_CONS)
      exceptionWithObject(*args, "is not a binding list");

    GC_TRACE(gcArgs, (*args)->cdr);
    GC_TRACE(gcPair, (*args)->car);

    if ((*gcPair)->type != TYPE_CONS || (*gcPair)->cdr == nil ||
        (*gcPair)->cdr->type != TYPE_CONS || (*gcPair)->cdr->cdr != nil)
      exceptionWithObject(*gcPair, "is not a (symbol value) binding");

    GC_TRACE(gcVar, (*gcPair)->car);
    GC_TRACE(gcVal, (*gcPair)->cdr->car);

    if ((*gcVar)->type != TYPE_SYMBOL)
      exceptionWithObject(*gcVar, "is not a symbol");

    *gcVal = evalExpr(gcVal, outer, GC_ROOTS);

    envAdd(gcVar, gcVal, env, GC_ROOTS);

    bindLet(gcArgs, env, outer, GC_ROOTS);
  }
}

/* (let ((symbol value)...) body...) — evaluate every value in the
 * environment let was called in, bind the symbols, then evaluate the body
 * in the extended environment. */
Object *evalLet(Object **args, Object **env, GC_PARAM) {
  GC_TRACE(gcBindings, (*args)->car);
  GC_TRACE(gcBody, (*args)->cdr);
  GC_TRACE(gcOuter, *env);

  GC_TRACE(gcFrame, newEnv(&nil, &nil, GC_ROOTS));
  (*gcFrame)->parent = *gcOuter;
  *env = *gcFrame;

  bindLet(gcBindings, env, gcOuter, GC_ROOTS);

  return evalProgn(gcBody, env, GC_ROOTS);
}

/* (let* ((symbol value)...) body...) — like let, but each value sees the
 * bindings before it. */
Object *evalLetStar(Object **args, Object **env, GC_PARAM) {
  GC_TRACE(gcBindings, (*args)->car);
  GC_TRACE(gcBody, (*args)->cdr);
  GC_TRACE(gcOuter, *env);

  GC_TRACE(gcFrame, newEnv(&nil, &nil, GC_ROOTS));
  (*gcFrame)->parent = *gcOuter;
  *env = *gcFrame;

  bindLet(gcBindings, env, env, GC_ROOTS);

  return evalProgn(gcBody, env, GC_ROOTS);
}

Object *evalIf(Object **args, Object **env, GC_PARAM) {
  GC_TRACE(gcObject, (*args)->car);

  if (evalExpr(gcObject, env, GC_ROOTS) != nil)
    return (*args)->cdr->car;
  else if ((*args)->cdr->cdr != nil)
    return (*args)->cdr->cdr->car;
  else
    return nil;
}

Object *evalCond(Object **args, Object **env, GC_PARAM) {
  if (*args == nil)
    return nil;
  else if ((*args)->car->type != TYPE_CONS)
    exceptionWithObject((*args)->car, "is not a list");
  else {
    GC_TRACE(gcCar, (*args)->car->car);
    GC_TRACE(gcCdr, (*args)->car->cdr);

    if ((*gcCar = evalExpr(gcCar, env, GC_ROOTS)) != nil)
      return (*gcCdr != nil) ? evalProgn(gcCdr, env, GC_ROOTS) : *gcCar;
    else {
      GC_TRACE(gcArgs, (*args)->cdr);
      return evalCond(gcArgs, env, GC_ROOTS);
    }
  }
}

Object *evalInteractive(Object **args, Object **env, GC_PARAM) {
  GC_TRACE(gcPrefixSymbol, newSymbol("prefix-arg", GC_ROOTS));
  GC_TRACE(gcPrefix, envLookup(*gcPrefixSymbol, *env));
  bool prefixArgument = false;

  if (*args != nil) {
    Object *spec = (*args)->car;

    if (spec->type != TYPE_STRING || strcmp(spec->string, "p") != 0)
      exceptionWithObject(spec, "is not a supported interactive specification");
    prefixArgument = true;
  }

  {
    Object *vars = (*env)->vars, *vals = (*env)->vals;
    bool optional = false;

    if ((*env)->parent != nil)
      for (; vars->type == TYPE_CONS; vars = vars->cdr, vals = vals->cdr) {
        if (isOptionalParameter(vars->car) != false) {
          optional = true;
          continue;
        }
        if (prefixArgument != false && optional != false && vals->car == nil) {
          vals->car = *gcPrefix;
          return *gcPrefix;
        }
      }
  }

  return *gcPrefix;
}

Object *evalLambda(Object **args, Object **env, GC_PARAM) {
  GC_TRACE(gcParams, (*args)->car);
  GC_TRACE(gcBody, (*args)->cdr);

  return newLambda(gcParams, gcBody, env, GC_ROOTS);
}

Object *evalMacro(Object **args, Object **env, GC_PARAM) {
  GC_TRACE(gcParams, (*args)->car);
  GC_TRACE(gcBody, (*args)->cdr);

  return newMacro(gcParams, gcBody, env, GC_ROOTS);
}

Object *expandMacro(Object **macro, Object **args, GC_PARAM) {
  GC_TRACE(gcEnv, newEnv(macro, args, GC_ROOTS));
  GC_TRACE(gcBody, (*macro)->body);

  GC_TRACE(gcObject, evalProgn(gcBody, gcEnv, GC_ROOTS));
  *gcObject = evalExpr(gcObject, gcEnv, GC_ROOTS);

  return *gcObject;
}

Object *expandMacroTo(Object **macro, Object **args, Object **cons, GC_PARAM) {
  GC_TRACE(gcObject, expandMacro(macro, args, GC_ROOTS));

  if ((*gcObject)->type == TYPE_CONS) {
    (*cons)->car = (*gcObject)->car;
    (*cons)->cdr = (*gcObject)->cdr;
  } else {
    (*cons)->car = newSymbol("progn", GC_ROOTS);
    (*cons)->cdr = newCons(gcObject, &nil, GC_ROOTS);
  }

  return *cons;
}

Object *evalList(Object **args, Object **env, GC_PARAM) {
  if ((*args)->type != TYPE_CONS)
    return evalExpr(args, env, GC_ROOTS);
  else {
    GC_TRACE(gcObject, (*args)->car);
    GC_TRACE(gcArgs, (*args)->cdr);

    *gcObject = evalExpr(gcObject, env, GC_ROOTS);
    *gcArgs = evalList(gcArgs, env, GC_ROOTS);

    return newCons(gcObject, gcArgs, GC_ROOTS);
  }
}

Object *callHost(Object **function, Object **args, GC_PARAM) {
  const char *argv[MAX_HOST_ARGS];
  char numbers[MAX_HOST_ARGS][HOST_ARG_SIZE];
  char result[TINY_LISP_HOST_RESULT_SIZE];
  HostFunction eval = (*function)->eval;
  int argc = 0;
  Object *previousHostRoots = hostRoots;

  for (Object *object = *args; object != nil; object = object->cdr, argc++) {
    if (argc == MAX_HOST_ARGS)
      exceptionWithObject(*function, "expects at most %d arguments",
                          MAX_HOST_ARGS);
    if (object->type != TYPE_CONS)
      exceptionWithObject(object, "is not a list");

    if (object->car->type == TYPE_NUMBER) {
      snprintf(numbers[argc], HOST_ARG_SIZE, "%g", object->car->number);
      argv[argc] = numbers[argc];
    } else if (object->car->type == TYPE_STRING
               || object->car->type == TYPE_SYMBOL)
      argv[argc] = object->car->string;
    else
      exceptionWithObject(object->car, "is not a number or string");
  }

  result[0] = 0;
  hostRoots = GC_ROOTS;
  int status = eval(argc, argv, result, sizeof (result));
  hostRoots = previousHostRoots;

  if (status == 0)
    exception("host command failed: %s", (*function)->host_name);
  if (status == TINY_LISP_HOST_NIL)
    return nil;
  if (status == TINY_LISP_HOST_STRING) {
    size_t length = strlen(result);
    Object *object = newObjectWithString(TYPE_STRING, length + 1, GC_ROOTS);

    memcpy(object->string, result, length + 1);
    return object;
  }
  return t;
}

Object *evalExpr(Object **object, Object **env, GC_PARAM) {
  GC_TRACE(gcObject, *object);
  GC_TRACE(gcEnv, *env);

  GC_TRACE(gcFunc, nil);
  GC_TRACE(gcArgs, nil);
  GC_TRACE(gcBody, nil);

  for (;;) {
    stepHookCheck();

    if ((*gcObject)->type == TYPE_SYMBOL)
      return envLookup(*gcObject, *gcEnv);
    if ((*gcObject)->type != TYPE_CONS)
      return *gcObject;

    *gcFunc = (*gcObject)->car;
    *gcArgs = (*gcObject)->cdr;

    *gcFunc = evalExpr(gcFunc, gcEnv, GC_ROOTS);
    *gcBody = nil;

    if ((*gcFunc)->type == TYPE_LAMBDA) {
      *gcBody = (*gcFunc)->body;
      *gcArgs = evalList(gcArgs, gcEnv, GC_ROOTS);
      *gcEnv = newEnv(gcFunc, gcArgs, GC_ROOTS);
      *gcObject = evalProgn(gcBody, gcEnv, GC_ROOTS);
    } else if ((*gcFunc)->type == TYPE_BYTECODE) {
      *gcArgs = evalList(gcArgs, gcEnv, GC_ROOTS);
      *gcEnv = newEnv(gcFunc, gcArgs, GC_ROOTS);
      return runBytecode(gcFunc, gcEnv, GC_ROOTS);
    } else if ((*gcFunc)->type == TYPE_MACRO) {
      *gcObject = expandMacroTo(gcFunc, gcArgs, gcObject, GC_ROOTS);
    } else if ((*gcFunc)->type == TYPE_HOST) {
      *gcArgs = evalList(gcArgs, gcEnv, GC_ROOTS);
      return callHost(gcFunc, gcArgs, GC_ROOTS);
    } else if ((*gcFunc)->type == TYPE_PRIMITIVE) {
      Primitive *primitive = &primitives[(*gcFunc)->primitive];
      int nArgs = 0;

      for (Object *args = *gcArgs; args != nil; args = args->cdr, nArgs++)
        if (args->type != TYPE_CONS)
          exceptionWithObject(args, "is not a list");

      if (nArgs < primitive->nMinArgs)
        exceptionWithObject(*gcFunc, "expects at least %d arguments",
          primitive->nMinArgs);
      if (nArgs > primitive->nMaxArgs && primitive->nMaxArgs >= 0)
        exceptionWithObject(*gcFunc, "expects at most %d arguments",
          primitive->nMaxArgs);
      if (primitive->nMaxArgs < 0 && nArgs % -primitive->nMaxArgs)
        exceptionWithObject(*gcFunc, "expects a multiple of %d arguments",
          -primitive->nMaxArgs);

      switch ((*gcFunc)->primitive) {
      case PRIMITIVE_QUOTE:  return (*gcArgs)->car;
      case PRIMITIVE_FUNCTION: return (*gcArgs)->car;
      case PRIMITIVE_SETQ:   return evalSetq(gcArgs, gcEnv, GC_ROOTS);
      case PRIMITIVE_PROGN:  *gcObject = evalProgn(gcArgs, gcEnv, GC_ROOTS);
                             break;
      case PRIMITIVE_IF:     *gcObject = evalIf(gcArgs, gcEnv, GC_ROOTS);
                             break;
      case PRIMITIVE_COND:   *gcObject = evalCond(gcArgs, gcEnv, GC_ROOTS);
                             break;
      case PRIMITIVE_LAMBDA: return evalLambda(gcArgs, gcEnv, GC_ROOTS);
      case PRIMITIVE_MACRO:  return evalMacro(gcArgs, gcEnv, GC_ROOTS);
      case PRIMITIVE_INTERACTIVE:
                             return evalInteractive(gcArgs, gcEnv, GC_ROOTS);
      case PRIMITIVE_COMPILE:
                             return evalCompile(gcArgs, gcEnv, GC_ROOTS);
      case PRIMITIVE_LET:
                             *gcObject = evalLet(gcArgs, gcEnv, GC_ROOTS);
                             break;
      case PRIMITIVE_LETSTAR:
                             *gcObject = evalLetStar(gcArgs, gcEnv, GC_ROOTS);
                             break;
      default:               *gcArgs = evalList(gcArgs, gcEnv, GC_ROOTS);
                             return primitive->eval(gcArgs, GC_ROOTS);
      }
    } else
      exceptionWithObject(*gcFunc, "is not a function");
  }
}

// BYTECODE VIRTUAL MACHINE ///////////////////////////////////////////////////

/* Opcodes are one byte; every operand is a two-byte little-endian integer
 * (constant index, argument count, or absolute code offset). Instruction
 * bytes live inline after the TYPE_BYTECODE object header, so the code is
 * recovered from the object size and moves with it during collection.
 */
enum {
  OP_CONSTANT,   // k: push pool[k]
  OP_LOOKUP,     // k: push the value of pool[k] (a symbol) in env
  OP_SET,        // k: pop value, envSet pool[k], push the value
  OP_POP,        // discard the top of stack
  OP_DUP,        // duplicate the top of stack
  OP_CALL,       // n: pop n args plus fn, apply, push the result
  OP_TAILCALL,   // n: as CALL, but resets the frame
  OP_JUMP,       // off: pc = off
  OP_JUMP_NIL,   // off: pop, pc = off when the value is nil
  OP_CLOSURE,    // k: push a clone of pool[k] with env = current env
  OP_INTERPRET,  // k: evaluate pool[k] with evalExpr in this env
  OP_RETURN      // return the top of the stack as the frame result
};

static Object *
poolEntry (Object *pool, unsigned index)
{
  for (; index > 0; index--, pool = pool->cdr)
    if (pool->type != TYPE_CONS)
      exception ("bytecode constant index out of range");
  if (pool->type != TYPE_CONS)
    exception ("bytecode constant index out of range");
  return pool->car;
}

/* Apply an already evaluated callee to already evaluated arguments. Used by
 * the CALL and TAILCALL instructions; mirrors the interpreter's apply
 * branches, including the argument count check for primitives. Funcalling a
 * macro value raises an error: the interpreter hands macros unevaluated
 * argument forms, which a runtime call site cannot reproduce.
 */
static Object *
applyCall (Object **gcFunc, Object **gcArgs, Object **gcEnv, GC_PARAM)
{
  switch ((*gcFunc)->type)
    {
    case TYPE_BYTECODE:
      {
        GC_TRACE (gcCallEnv, newEnv (gcFunc, gcArgs, GC_ROOTS));
        return runBytecode (gcFunc, gcCallEnv, GC_ROOTS);
      }
    case TYPE_LAMBDA:
      {
        GC_TRACE (gcCallEnv, newEnv (gcFunc, gcArgs, GC_ROOTS));
        GC_TRACE (gcBody, (*gcFunc)->body);
        GC_TRACE (gcObject, evalProgn (gcBody, gcCallEnv, GC_ROOTS));
        return evalExpr (gcObject, gcCallEnv, GC_ROOTS);
      }
    case TYPE_HOST:
      return callHost (gcFunc, gcArgs, GC_ROOTS);
    case TYPE_PRIMITIVE:
      {
        Primitive *primitive = &primitives[(*gcFunc)->primitive];
        int nArgs = 0;

        for (Object *args = *gcArgs; args != nil; args = args->cdr, nArgs++)
          if (args->type != TYPE_CONS)
            exceptionWithObject (args, "is not a list");
        if (nArgs < primitive->nMinArgs)
          exceptionWithObject (*gcFunc, "expects at least %d arguments",
                               primitive->nMinArgs);
        if (nArgs > primitive->nMaxArgs && primitive->nMaxArgs >= 0)
          exceptionWithObject (*gcFunc, "expects at most %d arguments",
                               primitive->nMaxArgs);
        if (primitive->nMaxArgs < 0 && nArgs % -primitive->nMaxArgs)
          exceptionWithObject (*gcFunc, "expects a multiple of %d arguments",
                               -primitive->nMaxArgs);

        switch ((*gcFunc)->primitive)
          {
          case PRIMITIVE_QUOTE:
          case PRIMITIVE_FUNCTION:
            return (*gcArgs)->car;
          case PRIMITIVE_SETQ:
            return evalSetq (gcArgs, gcEnv, GC_ROOTS);
          default:
            return primitive->eval (gcArgs, GC_ROOTS);
          }
      }
    case TYPE_MACRO:
      exceptionWithObject (*gcFunc,
                           "cannot be funcalled from compiled code");
    default:
      exceptionWithObject (*gcFunc, "is not a function");
    }
}

/* Pop the function and n arguments off the value stack. Arguments come off
 * in reverse order, so consing them rebuilds the application order.
 */
static void
popCall (Object **gcStack, Object **gcFunc, Object **gcArgs, unsigned nArgs,
         GC_PARAM)
{
  *gcArgs = nil;

  for (unsigned i = 0; i < nArgs; i++)
    {
      if (*gcStack == nil)
        exception ("bytecode stack underflow");
      *gcFunc = (*gcStack)->car;
      *gcStack = (*gcStack)->cdr;
      *gcArgs = newCons (gcFunc, gcArgs, GC_ROOTS);
    }

  if (*gcStack == nil)
    exception ("bytecode stack underflow");
  *gcFunc = (*gcStack)->car;
  *gcStack = (*gcStack)->cdr;
}

/* The value stack is a rooted cons chain: push allocates one cons, pop walks
 * cdr. The code pointer is recomputed from the function slot on every
 * instruction because collection may move the object, while pc is an offset
 * into the object and stays valid across moves. A frame ends at its RETURN
 * instruction, through a TAILCALL to a non-compiled function, or — as a
 * safety net for corrupt code — at end of code; each returns the top of the
 * stack.
 */
Object *
runBytecode (Object **gcFunc, Object **gcEnv, GC_PARAM)
{
  GC_TRACE (gcStack, nil);
  GC_TRACE (gcValue, nil);
  GC_TRACE (gcArgs, nil);
  GC_TRACE (gcCallee, nil);
  size_t pc = 0;

  for (;;)
    {
      stepHookCheck ();

      Object *function = *gcFunc;
      size_t length = function->size - sizeof (Object);
      unsigned char *code;

      if (pc >= length)
        {
          if (*gcStack == nil)
            return nil;
          return (*gcStack)->car;
        }

      code = (unsigned char *) function + sizeof (Object);
      unsigned char opcode = code[pc++];
      unsigned operand = 0;

      if (opcode != OP_POP && opcode != OP_DUP && opcode != OP_RETURN)
        {
          if (pc + 2 > length)
            exception ("truncated bytecode instruction");
          operand = code[pc] | (code[pc + 1] << 8);
          pc += 2;
        }

      switch (opcode)
        {
        case OP_CONSTANT:
          *gcValue = poolEntry ((*gcFunc)->body, operand);
          *gcStack = newCons (gcValue, gcStack, GC_ROOTS);
          break;
        case OP_LOOKUP:
          *gcValue = poolEntry ((*gcFunc)->body, operand);
          *gcValue = envLookup (*gcValue, *gcEnv);
          *gcStack = newCons (gcValue, gcStack, GC_ROOTS);
          break;
        case OP_SET:
          if (*gcStack == nil)
            exception ("bytecode stack underflow");
          *gcValue = (*gcStack)->car;
          *gcStack = (*gcStack)->cdr;
          *gcCallee = poolEntry ((*gcFunc)->body, operand);
          envSet (gcCallee, gcValue, gcEnv, GC_ROOTS);
          *gcStack = newCons (gcValue, gcStack, GC_ROOTS);
          break;
        case OP_POP:
          if (*gcStack == nil)
            exception ("bytecode stack underflow");
          *gcStack = (*gcStack)->cdr;
          break;
        case OP_DUP:
          if (*gcStack == nil)
            exception ("bytecode stack underflow");
          *gcValue = (*gcStack)->car;
          *gcStack = newCons (gcValue, gcStack, GC_ROOTS);
          break;
        case OP_CALL:
          popCall (gcStack, gcCallee, gcArgs, operand, GC_ROOTS);
          *gcValue = applyCall (gcCallee, gcArgs, gcEnv, GC_ROOTS);
          *gcStack = newCons (gcValue, gcStack, GC_ROOTS);
          break;
        case OP_TAILCALL:
          popCall (gcStack, gcCallee, gcArgs, operand, GC_ROOTS);
          if ((*gcCallee)->type == TYPE_BYTECODE)
            {
              *gcEnv = newEnv (gcCallee, gcArgs, GC_ROOTS);
              *gcFunc = *gcCallee;
              pc = 0;
              *gcStack = nil;
            }
          else
            return applyCall (gcCallee, gcArgs, gcEnv, GC_ROOTS);
          break;
        case OP_JUMP:
          pc = operand;
          break;
        case OP_JUMP_NIL:
          if (*gcStack == nil)
            exception ("bytecode stack underflow");
          *gcValue = (*gcStack)->car;
          *gcStack = (*gcStack)->cdr;
          if (*gcValue == nil)
            pc = operand;
          break;
        case OP_CLOSURE:
          *gcValue = poolEntry ((*gcFunc)->body, operand);
          *gcValue = newObjectFrom (gcValue, GC_ROOTS);
          (*gcValue)->env = *gcEnv;
          *gcStack = newCons (gcValue, gcStack, GC_ROOTS);
          break;
        case OP_INTERPRET:
          *gcValue = poolEntry ((*gcFunc)->body, operand);
          *gcValue = evalExpr (gcValue, gcEnv, GC_ROOTS);
          *gcStack = newCons (gcValue, gcStack, GC_ROOTS);
          break;
        case OP_RETURN:
          if (*gcStack == nil)
            return nil;
          return (*gcStack)->car;
        default:
          exception ("unknown bytecode opcode, %u", (unsigned) opcode);
        }
    }
}

// BYTECODE COMPILER //////////////////////////////////////////////////////////

/* Compilation is opt-in through the compile special form; the compiler falls
 * back to the interpreter for every form it does not model by keeping the
 * form itself in the constant pool and emitting INTERPRET.
 *
 * Macro expansion happens at compile time: while the head symbol's value is
 * a TYPE_MACRO, the form is expanded with the interpreter's macro machinery.
 * A macro may expand to a form containing itself (while does), so expansion
 * is budgeted and an exhausted budget falls back to INTERPRET, keeping the
 * runtime semantics byte for byte identical while guaranteeing termination.
 *
 * Code is emitted into a malloc'd Buffer and jump operands are patched after
 * the branch bodies are compiled. The buffer is freed once the template is
 * built; a compile error longjmps past it and leaks one buffer.
 */

#define COMPILE_MACRO_BUDGET 100
#define COMPILE_MAX_JUMPS    128

typedef struct Compiler {
  Buffer code;         // emitted instruction bytes
  Object **gcPool;     // rooted slot with the constant pool (reversed)
  size_t nPool;
} Compiler;

/* Find-or-add by pointer identity, so interned symbols and the nil/t
 * singletons share one entry. New entries are prepended; an entry at walk
 * position p therefore has index nPool - 1 - p until the pool is reversed.
 */
static unsigned
poolAdd (Compiler *compiler, Object **gcValue, GC_PARAM)
{
  size_t position = 0;

  if (compiler->nPool >= 0xffff)
    exception ("compiled constant pool is too large");

  for (Object *pool = *compiler->gcPool; pool != nil;
       pool = pool->cdr, position++)
    if (pool->car == *gcValue)
      return (unsigned) (compiler->nPool - 1 - position);

  *compiler->gcPool = newCons (gcValue, compiler->gcPool, GC_ROOTS);
  compiler->nPool++;
  return (unsigned) (compiler->nPool - 1);
}

static void
codeReserve (Compiler *compiler, size_t extra)
{
  if (compiler->code.length + extra <= compiler->code.capacity)
    return;

  size_t capacity = compiler->code.capacity ? compiler->code.capacity : 64;

  while (capacity < compiler->code.length + extra)
    capacity *= 2;
  compiler->code.data = realloc (compiler->code.data, capacity);
  if (compiler->code.data == NULL)
    exception ("out of memory compiling %lu bytes",
               (unsigned long) capacity);
  compiler->code.capacity = capacity;
}

static void
emitByte (Compiler *compiler, unsigned char opcode)
{
  codeReserve (compiler, 1);
  compiler->code.data[compiler->code.length++] = (char) opcode;
}

static void
emitOperand (Compiler *compiler, unsigned operand)
{
  codeReserve (compiler, 2);
  compiler->code.data[compiler->code.length++] = (char) (operand & 0xff);
  compiler->code.data[compiler->code.length++] = (char) (operand >> 8);
}

static size_t
emitJump (Compiler *compiler, unsigned char opcode)
{
  emitByte (compiler, opcode);

  size_t at = compiler->code.length;
  emitOperand (compiler, 0);
  return at;
}

static void
patchJump (Compiler *compiler, size_t at)
{
  size_t target = compiler->code.length;

  if (target > 0xffff)
    exception ("compiled code is too large");
  compiler->code.data[at] = (char) (target & 0xff);
  compiler->code.data[at + 1] = (char) (target >> 8);
}

/* Terminate the code with RETURN and zero-fill to pointer alignment, so the
 * object size stays aligned and the padding is never executed.
 */
static void
finishCode (Compiler *compiler)
{
  emitByte (compiler, OP_RETURN);
  while (compiler->code.length % sizeof (void *) != 0)
    emitByte (compiler, 0);
}

static void
compileForm (Compiler *compiler, Object **gcForm, Object **env, bool tail,
             unsigned budget, GC_PARAM);

/* Compile the forms of a progn-like body: every form but the last is popped
 * after evaluation, the last inherits the tail position.
 */
static void
compileBody (Compiler *compiler, Object **gcBody, Object **env, bool tail,
             unsigned budget, GC_PARAM)
{
  GC_TRACE (gcRest, *gcBody);
  GC_TRACE (gcForm, nil);

  if (*gcRest == nil)
    {
      *gcForm = nil;
      unsigned k = poolAdd (compiler, gcForm, GC_ROOTS);
      emitByte (compiler, OP_CONSTANT);
      emitOperand (compiler, k);
      return;
    }

  while ((*gcRest)->cdr != nil)
    {
      *gcForm = (*gcRest)->car;
      compileForm (compiler, gcForm, env, false, budget, GC_ROOTS);
      emitByte (compiler, OP_POP);
      *gcRest = (*gcRest)->cdr;
    }

  *gcForm = (*gcRest)->car;
  compileForm (compiler, gcForm, env, tail, budget, GC_ROOTS);
}

static void
compileForm (Compiler *compiler, Object **gcForm, Object **env, bool tail,
             unsigned budget, GC_PARAM)
{
  GC_TRACE (gcHead, nil);
  GC_TRACE (gcArgs, nil);
  GC_TRACE (gcValue, nil);
  GC_TRACE (gcArg, nil);
  GC_TRACE (gcRest, nil);
  GC_TRACE (gcPool, nil);
  GC_TRACE (gcTemplate, nil);
  unsigned k;

  for (;;)
    {
      if ((*gcForm)->type == TYPE_SYMBOL)
        {
          k = poolAdd (compiler, gcForm, GC_ROOTS);
          emitByte (compiler, OP_LOOKUP);
          emitOperand (compiler, k);
          return;
        }
      if ((*gcForm)->type != TYPE_CONS)
        {
          k = poolAdd (compiler, gcForm, GC_ROOTS);
          emitByte (compiler, OP_CONSTANT);
          emitOperand (compiler, k);
          return;
        }

      *gcHead = (*gcForm)->car;
      *gcArgs = (*gcForm)->cdr;

      if ((*gcHead)->type == TYPE_SYMBOL)
        {
          int index = -1;
          int nPrimitives = sizeof (primitives) / sizeof (primitives[0]);

          for (int i = 0; i < nPrimitives; i++)
            if (primitives[i].eval == NULL
                && strcmp (primitives[i].name, (*gcHead)->string) == 0)
              {
                index = i;
                break;
              }

          if (index >= 0)
            switch (index)
              {
              case PRIMITIVE_QUOTE:
              case PRIMITIVE_FUNCTION:
                if ((*gcArgs)->type == TYPE_CONS
                    && (*gcArgs)->cdr == nil)
                  {
                    *gcValue = (*gcArgs)->car;
                    k = poolAdd (compiler, gcValue, GC_ROOTS);
                    emitByte (compiler, OP_CONSTANT);
                    emitOperand (compiler, k);
                  }
                else
                  goto interpret;
                return;
              case PRIMITIVE_SETQ:
                {
                  for (Object *args = *gcArgs; args != nil;)
                    {
                      if (args->type != TYPE_CONS)
                        goto interpret;
                      *gcArg = args->car;
                      if ((*gcArg)->type != TYPE_SYMBOL
                          || *gcArg == nil || *gcArg == t)
                        goto interpret;
                      *gcValue = args->cdr;
                      if ((*gcValue)->type != TYPE_CONS)
                        goto interpret;
                      args = (*gcValue)->cdr;
                    }

                  *gcRest = *gcArgs;
                  for (;;)
                    {
                      if (*gcRest == nil)
                        return;
                      *gcArg = (*gcRest)->car;
                      *gcValue = (*gcRest)->cdr->car;
                      compileForm (compiler, gcValue, env, false, budget,
                                   GC_ROOTS);
                      k = poolAdd (compiler, gcArg, GC_ROOTS);
                      emitByte (compiler, OP_SET);
                      emitOperand (compiler, k);
                      /* one value per form: drop every pair's value but
                       * the last, like the interpreter's setq result */
                      if ((*gcRest)->cdr->cdr != nil)
                        emitByte (compiler, OP_POP);
                      *gcRest = (*gcRest)->cdr->cdr;
                    }
                }
              case PRIMITIVE_PROGN:
                compileBody (compiler, gcArgs, env, tail, budget, GC_ROOTS);
                return;
              case PRIMITIVE_IF:
                {
                  Object *rest = *gcArgs;

                  if (rest->type != TYPE_CONS
                      || rest->cdr->type != TYPE_CONS)
                    goto interpret;
                  Object *cddr = rest->cdr->cdr;
                  if (cddr != nil
                      && (cddr->type != TYPE_CONS || cddr->cdr != nil))
                    goto interpret;
                  bool hasElse = cddr != nil;

                  *gcRest = *gcArgs;
                  *gcValue = (*gcRest)->car;
                  compileForm (compiler, gcValue, env, false, budget,
                               GC_ROOTS);
                  size_t jNil = emitJump (compiler, OP_JUMP_NIL);
                  *gcValue = (*gcRest)->cdr->car;
                  compileForm (compiler, gcValue, env, tail, budget,
                               GC_ROOTS);
                  size_t jEnd = emitJump (compiler, OP_JUMP);

                  patchJump (compiler, jNil);
                  if (!hasElse)
                    {
                      *gcValue = nil;
                      k = poolAdd (compiler, gcValue, GC_ROOTS);
                      emitByte (compiler, OP_CONSTANT);
                      emitOperand (compiler, k);
                    }
                  else
                    {
                      *gcValue = (*gcRest)->cdr->cdr->car;
                      compileForm (compiler, gcValue, env, tail, budget,
                                   GC_ROOTS);
                    }
                  patchJump (compiler, jEnd);
                  return;
                }
              case PRIMITIVE_COND:
                {
                  size_t nClauses = 0;

                  for (Object *args = *gcArgs; args != nil;
                       args = args->cdr, nClauses++)
                    if (args->type != TYPE_CONS
                        || args->car->type != TYPE_CONS)
                      goto interpret;
                  if (nClauses > COMPILE_MAX_JUMPS)
                    goto interpret;

                  size_t jumps[COMPILE_MAX_JUMPS];
                  *gcRest = *gcArgs;

                  for (size_t i = 0; *gcRest != nil;
                       i++, *gcRest = (*gcRest)->cdr)
                    {
                      *gcValue = (*gcRest)->car->car;
                      compileForm (compiler, gcValue, env, false, budget,
                                   GC_ROOTS);
                      /* A clause without a body yields the test value, so
                       * keep a copy while JUMP_NIL consumes its operand. */
                      bool emptyBody = (*gcRest)->car->cdr == nil;
                      if (emptyBody)
                        emitByte (compiler, OP_DUP);
                      size_t jNil = emitJump (compiler, OP_JUMP_NIL);

                      *gcValue = (*gcRest)->car->cdr;
                      if (*gcValue != nil)
                        compileBody (compiler, gcValue, env, tail, budget,
                                     GC_ROOTS);
                      jumps[i] = emitJump (compiler, OP_JUMP);

                      patchJump (compiler, jNil);
                      if (emptyBody)
                        emitByte (compiler, OP_POP);
                    }

                  // fallthrough when every test is nil, then route the
                  // clause exits past it
                  *gcValue = nil;
                  k = poolAdd (compiler, gcValue, GC_ROOTS);
                  emitByte (compiler, OP_CONSTANT);
                  emitOperand (compiler, k);

                  for (size_t i = 0; i < nClauses; i++)
                    patchJump (compiler, jumps[i]);
                  return;
                }
              case PRIMITIVE_LAMBDA:
                if ((*gcArgs)->type != TYPE_CONS)
                  goto interpret;
                {
                  Compiler sub = { { NULL, 0, 0 }, gcPool, 0 };

                  *gcArg = (*gcArgs)->cdr;
                  compileBody (&sub, gcArg, env, true,
                               COMPILE_MACRO_BUDGET, GC_ROOTS);
                  finishCode (&sub);
                  *gcPool = reverseList (*gcPool);

                  *gcValue = (*gcArgs)->car;
                  *gcTemplate = newBytecode (gcValue, gcPool, env,
                                             (const unsigned char *)
                                               sub.code.data,
                                             sub.code.length, GC_ROOTS);
                  free (sub.code.data);

                  k = poolAdd (compiler, gcTemplate, GC_ROOTS);
                  emitByte (compiler, OP_CLOSURE);
                  emitOperand (compiler, k);
                  return;
                }
              default:  // macro, interactive, nested compile
                goto interpret;
              }

          *gcValue = envLookupOptional (*gcHead, *env);
          if ((*gcValue)->type == TYPE_MACRO)
            {
              if (budget == 0)
                goto interpret;
              expandMacroTo (gcValue, gcArgs, gcForm, GC_ROOTS);
              budget--;
              continue;
            }
        }

      // application: validate before emitting anything, so an INTERPRET
      // fallback never leaves dead code behind
      {
        unsigned nArgs = 0;

        for (Object *args = *gcArgs; args != nil; args = args->cdr, nArgs++)
          if (args->type != TYPE_CONS)
            goto interpret;
        if (nArgs > 0xffff)
          goto interpret;

        compileForm (compiler, gcHead, env, false, budget, GC_ROOTS);

        *gcRest = *gcArgs;
        while (*gcRest != nil)
          {
            *gcArg = (*gcRest)->car;
            compileForm (compiler, gcArg, env, false, budget, GC_ROOTS);
            *gcRest = (*gcRest)->cdr;
          }

        emitByte (compiler, tail ? OP_TAILCALL : OP_CALL);
        emitOperand (compiler, nArgs);
        return;
      }

    interpret:
      k = poolAdd (compiler, gcForm, GC_ROOTS);
      emitByte (compiler, OP_INTERPRET);
      emitOperand (compiler, k);
      return;
    }
}

/* Compile params and body into a TYPE_BYTECODE function value capturing env.
 * A lambda template compiled into an enclosing pool carries the definition
 * env here too; CLOSURE clones override it at runtime.
 */
static Object *
compileFunction (Object **gcParams, Object **gcBody, Object **env, GC_PARAM)
{
  GC_TRACE (gcPool, nil);
  GC_TRACE (gcResult, nil);
  Compiler compiler = { { NULL, 0, 0 }, gcPool, 0 };

  compileBody (&compiler, gcBody, env, true, COMPILE_MACRO_BUDGET, GC_ROOTS);
  finishCode (&compiler);
  *gcPool = reverseList (*gcPool);

  *gcResult = newBytecode (gcParams, gcPool, env,
                           (const unsigned char *) compiler.code.data,
                           compiler.code.length, GC_ROOTS);
  free (compiler.code.data);
  return *gcResult;
}

/* The compile special form: compile the unevaluated argument (usually a
 * lambda) in the current environment, so the result captures the same
 * environment an interpreted lambda written in that position would.
 */
Object *
evalCompile (Object **args, Object **env, GC_PARAM)
{
  GC_TRACE (gcForm, (*args)->car);
  GC_TRACE (gcParams, nil);
  GC_TRACE (gcBody, nil);

  if ((*gcForm)->type == TYPE_CONS
      && (*gcForm)->car->type == TYPE_SYMBOL
      && strcmp ((*gcForm)->car->string, "lambda") == 0
      && (*gcForm)->cdr->type == TYPE_CONS)
    {
      *gcParams = (*gcForm)->cdr->car;
      *gcBody = (*gcForm)->cdr->cdr;
    }
  else
    {
      *gcParams = nil;
      *gcBody = newCons (gcForm, gcParams, GC_ROOTS);
    }

  return compileFunction (gcParams, gcBody, env, GC_ROOTS);
}

Object *
primitiveCompiledFunctionP (Object **args, GC_PARAM)
{
  (void) gcRoots;
  return ((*args)->car->type == TYPE_BYTECODE) ? t : nil;
}

Object *
primitiveDisassemble (Object **args, GC_PARAM)
{
  static const char *names[] = {
    "CONSTANT", "LOOKUP", "SET", "POP", "DUP", "CALL",
    "TAILCALL", "JUMP", "JUMP-NIL", "CLOSURE", "INTERPRET", "RETURN"
  };
  Object *function = (*args)->car;

  (void) gcRoots;
  if (function->type != TYPE_BYTECODE)
    exceptionWithObject (function, "is not a compiled function");

  unsigned char *code = (unsigned char *) function + sizeof (Object);
  size_t length = function->size - sizeof (Object);

  for (size_t pc = 0; pc < length;)
    {
      unsigned char opcode = code[pc++];
      unsigned operand = 0;

      if (opcode >= sizeof (names) / sizeof (names[0]))
        exception ("unknown bytecode opcode, %u", (unsigned) opcode);

      bufferPrintf (&outputBuffer, "\n%lu %s", (unsigned long) (pc - 1),
                    names[opcode]);
      if (opcode == OP_RETURN)
        break;
      if (opcode != OP_POP && opcode != OP_DUP)
        {
          if (pc + 2 > length)
            exception ("truncated bytecode instruction");
          operand = code[pc] | (code[pc + 1] << 8);
          pc += 2;
          bufferPrintf (&outputBuffer, " %lu", (unsigned long) operand);
        }
    }

  return function;
}

// STANDARD LIBRARY ///////////////////////////////////////////////////////////

#define TINY_LISP_SOURCE(...) #__VA_ARGS__

static const char *stdlib = TINY_LISP_SOURCE(
  (setq prefix-arg 1)
  (setq features nil)

  (setq list (lambda args args))

  (setq defmacro (macro (name params . body)
    (list (quote setq) name (list (quote macro) params . body))))

  (defmacro defun (name params . body)
    (list (quote setq) name (list (quote lambda) params . body)))

  (defun null (x) (eq x nil))

  (defun map1 (func xs)
    (if (null xs)
        nil
        (cons (func (car xs))
              (map1 func (cdr xs)))))

  (defmacro and args
    (cond ((null args) t)
          ((null (cdr args)) (car args))
          (t (list (quote if) (car args) (cons (quote and) (cdr args))))))

  (defmacro or args
    (if (null args)
        nil
        (cons (quote cond) (map1 list args))))

  (defun not (x) (if x nil t))

  (defun consp (x) (not (atom x)))
  (defun listp (x) (or (null x) (consp x)))

  (defun zerop (x) (= x 0))

  (defun append (xs y)
    (if (null xs)
        y
        (cons (car xs) (append (cdr xs) y))))

  (defun cadr (x) (car (cdr x)))

  (defmacro unless (condition . body)
    (list (quote if) condition nil (cons (quote progn) body)))

  (defmacro when (condition . body)
    (list (quote if) condition (cons (quote progn) body)))

  (defmacro dotimes (spec . body)
    (list (quote let) (list (list (car spec) 0))
      (list (quote while) (list (quote <) (car spec) (cadr spec))
        (cons (quote progn) body)
        (list (quote setq) (car spec)
              (list (quote +) (car spec) 1)))))

  (defmacro while (condition . body)
    (list (quote if) condition
          (cons (quote progn)
                (cons (cons (quote progn) body)
                      (list (list (quote while) condition . body))))
          nil))

  (defmacro provide (feature)
    (list (quote progn)
          (list (quote %host-provide) feature)
          (list (quote setq) (quote features)
                (list (quote cons) feature (quote features)))))
);

// MAIN ///////////////////////////////////////////////////////////////////////

Object *newRootEnv(GC_PARAM) {
  GC_TRACE(gcEnv, newEnv(&nil, &nil, GC_ROOTS));
  GC_TRACE(gcVar, nil);
  GC_TRACE(gcVal, nil);

  // add constants
  envSet(&nil, &nil, gcEnv, GC_ROOTS);
  envSet(&t, &t, gcEnv, GC_ROOTS);

  // add primitives
  int nPrimitives = sizeof (primitives) / sizeof (primitives[0]);

  for (int i = 0; i < nPrimitives; ++i) {
    *gcVar = newSymbol(primitives[i].name, GC_ROOTS);
    *gcVal = newPrimitive(i, primitives[i].name, GC_ROOTS);

    envSet(gcVar, gcVal, gcEnv, GC_ROOTS);
  }

  for (size_t i = 0; i < hostDefinitionCount; ++i) {
    *gcVar = newSymbol(hostDefinitions[i].name, GC_ROOTS);
    *gcVal = newHost(hostDefinitions[i].eval,
                     hostDefinitions[i].name, GC_ROOTS);
    envSet(gcVar, gcVal, gcEnv, GC_ROOTS);
  }

  // add standard library
  Stream stream = { stdlib, strlen(stdlib), 0 };
  GC_TRACE(gcObject, nil);

  while (peekNext(&stream) != EOF) {
    *gcObject = nil;
    *gcObject = readExpr(&stream, GC_ROOTS);
    evalExpr(gcObject, gcEnv, GC_ROOTS);
  }

  return *gcEnv;
}

int
tiny_lisp_define_host(const char *name, HostFunction function)
{
  size_t i;

  if (name == NULL || *name == 0 || function == NULL)
    return 0;
  for (i = 0; i < hostDefinitionCount; ++i)
    if (strcmp(hostDefinitions[i].name, name) == 0) {
      hostDefinitions[i].eval = function;
      return 1;
    }
  if (hostDefinitionCount == MAX_HOST_FUNCTIONS)
    return 0;
  hostDefinitions[hostDefinitionCount].name = name;
  hostDefinitions[hostDefinitionCount].eval = function;
  ++hostDefinitionCount;
  return 1;
}

void
tiny_lisp_set_step_hook(TinyLispStepHook hook)
{
  stepHook = hook;
}

static int
eval_source(const char *source, char *output, size_t output_size,
            bool single_expression, bool raw)
{
  Object *gcRoots = hostRoots == NULL ? nil : hostRoots;
  Object envRoot = { TYPE_CONS, .car = NULL, .cdr = gcRoots };
  Object **gcEnv = &envRoot.car;
  Stream stream;
  jmp_buf exceptionTarget;
  EvalContext *context;

  if (source == NULL || output == NULL || output_size == 0)
    return 0;

  if (evalContextCount == MAX_EVAL_CONTEXTS) {
    Buffer previousOutput = outputBuffer;

    outputBuffer.data = output;
    outputBuffer.capacity = output_size;
    outputBuffer.length = 0;
    output[0] = 0;
    bufferPuts(&outputBuffer, "error: nested evaluation depth exceeded");
    outputBuffer = previousOutput;
    return 0;
  }

  context = &evalContexts[evalContextCount++];
  context->exception = &exceptionTarget;
  context->previousOutput = outputBuffer;
  context->previousException = exceptionEnv;

  outputBuffer.data = output;
  outputBuffer.capacity = output_size;
  outputBuffer.length = 0;
  output[0] = 0;

  if (setjmp(exceptionTarget)) {
    if (initialized)
      environment = *gcEnv;
    outputBuffer.length = 0;
    bufferPuts(&outputBuffer, errorBuffer.data);
    outputBuffer = context->previousOutput;
    exceptionEnv = context->previousException;
    --evalContextCount;
    return 0;
  }
  exceptionEnv = context->exception;

  gcRoots = &envRoot;
  if (!initialized) {
    symbols = nil;
    symbols = newCons(&nil, &symbols, gcRoots);
    symbols = newCons(&t, &symbols, gcRoots);
    envRoot.car = newRootEnv(gcRoots);
    environment = envRoot.car;
    initialized = true;
  } else {
    envRoot.car = environment;
  }

  stream.buffer = source;
  stream.length = strlen(source);
  stream.offset = 0;

  GC_TRACE(gcObject, nil);
  if (peekNext(&stream) == EOF)
    {
      if (single_expression)
        exception("empty expression");
      *gcObject = nil;
    }
  else
    while (peekNext(&stream) != EOF)
      {
        *gcObject = readExpr(&stream, gcRoots);
        if (single_expression && peekNext(&stream) != EOF)
          exception("unexpected data after expression");
        *gcObject = evalExpr(gcObject, gcEnv, gcRoots);
        environment = *gcEnv;
      }

  writeObject(*gcObject, !raw, &outputBuffer);
  outputBuffer = context->previousOutput;
  exceptionEnv = context->previousException;
  --evalContextCount;
  return 1;
}

int
tiny_lisp_eval(const char *expression, char *output, size_t output_size)
{
  return eval_source(expression, output, output_size, true, false);
}

/* Same single-expression evaluation, but the final value renders raw
   - a string prints as its own bytes, not the quoted and escaped source
   form - for callers that consume the value as data. */
int
tiny_lisp_eval_raw(const char *expression, char *output, size_t output_size)
{
  return eval_source(expression, output, output_size, true, true);
}

int
tiny_lisp_eval_source(const char *source, char *output, size_t output_size)
{
  return eval_source(source, output, output_size, false, false);
}
