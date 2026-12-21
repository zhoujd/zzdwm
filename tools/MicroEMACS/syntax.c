/*
 * Filename syntax.c
 */

#include "def.h"

#ifdef COLOR

#define SYNTAX_FEATURE_BLOCK_COMMENT        0x01
#define SYNTAX_FEATURE_SLASH_COMMENTS       0x02
#define SYNTAX_FEATURE_HASH_COMMENTS        0x04
#define SYNTAX_FEATURE_PREPROCESSOR         0x08
#define SYNTAX_FEATURE_TRIPLE_STRINGS       0x10
#define SYNTAX_FEATURE_BASH_VARIABLES       0x20
#define SYNTAX_FEATURE_MARKDOWN             0x40
#define SYNTAX_FEATURE_LISP                 0x80
#define SYNTAX_FEATURE_LISP_BLOCK_COMMENTS  0x100
#define SYNTAX_FEATURE_SEMICOLON_COMMENTS   0x200
#define SYNTAX_FEATURE_COLON_KEYS           0x400
#define SYNTAX_FEATURE_EQUAL_KEYS           0x800
#define SYNTAX_FEATURE_BRACKET_HEADERS      0x1000
#define SYNTAX_FEATURE_VARIABLES            0x2000
#define SYNTAX_FEATURE_MAKEFILE             0x4000
#define SYNTAX_FEATURE_BRACKET_COMMENTS     0x8000
#define SYNTAX_FEATURE_CASE_INSENSITIVE     0x10000
#define SYNTAX_FEATURE_SCHEME               0x20000
#define SYNTAX_FEATURE_DASH_COMMENTS        0x40000
#define SYNTAX_FEATURE_LINE_KEYS            0x80000
#define SYNTAX_FEATURE_LINE_KEYWORDS        0x100000
#define SYNTAX_FEATURE_ANGLE_HEADERS        0x200000
#define SYNTAX_FEATURE_ASSEMBLY             0x400000

#define SYNTAX_STATE_C_COMMENT              1
#define SYNTAX_STATE_PYTHON_DQUOTE          2
#define SYNTAX_STATE_PYTHON_SQUOTE          3
#define SYNTAX_STATE_MARKDOWN_BACKTICK      4
#define SYNTAX_STATE_MARKDOWN_TILDE         5
#define SYNTAX_STATE_LISP_BLOCK_COMMENT     6
#define SYNTAX_STATE_LISP_BLOCK_COMMENT_MAX 127
#define SYNTAX_STATE_CMAKE_BRACKET_COMMENT  7
#define SYNTAX_STATE_CMAKE_BRACKET_MAX      31

static const char *const c_keywords[] = {
  "_Alignas", "_Alignof", "_Atomic", "_Bool", "_Complex",
  "_Generic", "_Imaginary", "_Noreturn", "_Static_assert",
  "_Thread_local", "auto", "break", "case", "char", "const",
  "continue", "default", "do", "double", "else", "enum", "extern",
  "float", "for", "goto", "if", "inline", "int", "long", "register",
  "restrict", "return", "short", "signed", "sizeof", "static",
  "struct", "switch", "typedef", "union", "unsigned", "void",
  "volatile", "while"
};

static const char *const cpp_keywords[] = {
  "_Alignas", "_Alignof", "_Atomic", "_Bool", "_Complex",
  "_Generic", "_Imaginary", "_Noreturn", "_Static_assert",
  "_Thread_local", "alignas", "alignof", "and", "and_eq", "asm",
  "auto", "bool", "break", "case", "catch", "char", "class",
  "concept", "const", "const_cast", "consteval", "constexpr",
  "constinit", "continue", "co_await", "co_return", "co_yield",
  "decltype", "default", "delete", "do", "double", "dynamic_cast",
  "else", "enum", "explicit", "export", "extern", "false", "float",
  "for", "friend", "goto", "if", "inline", "int", "long",
  "mutable", "namespace", "new", "noexcept", "not", "not_eq",
  "nullptr", "operator", "or", "or_eq", "private", "protected",
  "public", "register", "reinterpret_cast", "requires", "return",
  "short", "signed", "sizeof", "static", "static_assert",
  "static_cast", "struct", "switch", "template", "this", "thread_local",
  "throw", "true", "try", "typedef", "typeid", "typename", "union",
  "unsigned", "using", "virtual", "void", "volatile", "wchar_t",
  "while", "xor", "xor_eq"
};

static const char *const bash_keywords[] = {
  "alias", "break", "case", "coproc", "continue", "declare",
  "do", "done", "elif", "else", "esac", "eval", "exec", "exit",
  "export", "fi", "for", "function", "if", "in", "local",
  "readonly", "return", "select", "set", "shift", "source",
  "then", "time", "trap", "typeset", "unalias", "unset", "until",
  "while"
};

static const char *const python_keywords[] = {
  "False", "None", "True", "and", "as", "assert", "async", "await",
  "break", "class", "continue", "def", "del", "elif", "else",
  "except", "finally", "for", "from", "global", "if", "import",
  "in", "is", "lambda", "nonlocal", "not", "or", "pass", "raise",
  "return", "try", "while", "with", "yield"
};

static const char *const json_keywords[] = {
  "false", "null", "true"
};

static const char *const yaml_keywords[] = {
  "false", "null", "no", "off", "on", "true", "yes"
};

static const char *const toml_keywords[] = {
  "false", "true"
};

static const char *const cmake_keywords[] = {
  "add_executable", "add_library", "add_subdirectory", "break",
  "cmake_minimum_required", "continue", "else", "elseif", "endif",
  "endforeach", "endfunction", "endmacro", "endwhile", "find_package",
  "foreach", "function", "if", "include", "install", "list", "macro",
  "math", "message", "option", "project", "return", "set", "string",
  "target_compile_definitions", "target_compile_options",
  "target_include_directories", "target_link_libraries", "unset",
  "while"
};

static const char *const makefile_keywords[] = {
  "define", "else", "endef", "endif", "export", "ifdef", "ifeq",
  "ifndef", "ifneq", "include", "override", "sinclude", "unexport",
  "vpath"
};

static const char *const dockerfile_keywords[] = {
  "ADD", "ARG", "CMD", "COPY", "ENTRYPOINT", "ENV", "EXPOSE",
  "FROM", "HEALTHCHECK", "LABEL", "MAINTAINER", "ONBUILD", "RUN",
  "SHELL", "STOPSIGNAL", "USER", "VOLUME", "WORKDIR"
};

static const char *const lisp_keywords[] = {
  "&aux", "&body", "&environment", "&key", "&optional", "&rest",
  "&whole", "and", "block", "case", "ccase", "cond", "ctypecase",
  "decf", "declare", "defclass", "defconstant", "defgeneric",
  "define-compiler-macro", "define-modify-macro",
  "define-setf-expander", "defmacro", "defmethod", "defpackage",
  "defparameter", "defsetf", "defstruct", "deftype", "defun",
  "defvar", "destructuring-bind", "do", "do*", "dolist", "dotimes",
  "ecase", "etypecase", "flet", "function", "go", "handler-bind",
  "handler-case", "if", "ignore-errors", "in-package", "incf",
  "labels", "lambda", "let", "let*", "load-time-value", "locally",
  "loop", "macrolet", "multiple-value-bind", "multiple-value-call",
  "multiple-value-list", "multiple-value-prog1",
  "multiple-value-setq", "nil", "or", "pop", "prog", "prog*",
  "progn", "progv", "push", "pushnew", "quote", "remf",
  "restart-bind", "restart-case", "return", "return-from",
  "rotatef", "setf", "setq", "shiftf", "symbol-macrolet", "tagbody",
  "the", "throw", "typecase", "unless", "unwind-protect", "when",
  "with-accessors", "with-compilation-unit",
  "with-condition-restarts", "with-hash-table-iterator",
  "with-input-from-string", "with-open-file", "with-open-stream",
  "with-output-to-string", "with-package-iterator", "with-restarts",
  "with-simple-restart", "with-slots", "with-standard-io-syntax", "t"
};

static const char *const emacs_lisp_keywords[] = {
  "&aux", "&body", "&environment", "&key", "&optional", "&rest",
  "&whole", "and", "append", "apply", "arrayp", "atom", "autoload",
  "backward-char", "buffer-file-name", "buffer-name", "car",
  "car-safe", "cdr", "cdr-safe", "concat", "condition-case", "cons",
  "consp", "copy-sequence", "defconst", "defcustom", "defface",
  "defgroup", "define-derived-mode", "define-key",
  "define-minor-mode", "defmacro", "defsubst", "defun", "defvar",
  "delete-region", "dolist", "dotimes", "eq", "eql", "equal",
  "error", "fboundp", "featurep", "format", "forward-char",
  "funcall", "function", "goto-char", "if", "ignore", "insert",
  "interactive", "kill-new", "lambda", "length", "let", "let*",
  "list", "listp", "load", "lookup-key", "make-local-variable",
  "make-variable-buffer-local", "mapc", "mapcar", "marker-position",
  "max", "member", "message", "min", "mod", "narrow-to-region",
  "nil", "not", "null", "numberp", "or", "point", "point-max",
  "point-min", "prin1", "princ", "print", "prog1", "progn",
  "propertize", "provide", "require", "reverse",
  "save-current-buffer", "save-excursion", "save-match-data",
  "save-restriction", "search-forward", "search-regexp", "set",
  "setcar", "setcdr", "setq", "setq-local", "string-match",
  "stringp", "substring", "symbol-name", "symbol-value", "t",
  "throw", "unwind-protect", "vector", "vectorp", "when", "while",
  "with-current-buffer", "with-output-to-temp-buffer",
  "with-silent-modifications", "with-temp-buffer", "with-temp-file",
  "y-or-n-p", "yes-or-no-p"
};

static const char *const scheme_keywords[] = {
  "&aux", "&body", "&key", "&opt", "&optional", "&rest", "&whole",
  "and", "append", "apply", "begin", "boolean?", "car", "case",
  "case-lambda", "cdr", "cond", "cond-expand", "cons", "define",
  "define-library", "define-record-type", "define-syntax",
  "define-values", "delay", "delay-force", "display", "do", "else",
  "end", "environment", "eq?", "equal?", "eqv?", "error", "even?",
  "exact", "exact?", "export", "features", "for-each", "guard", "if",
  "import", "include", "include-ci", "inexact", "inexact?", "lambda",
  "length",
  "let", "let*", "let*-values", "let-syntax", "let-values", "letrec",
  "letrec*", "letrec-syntax", "list", "list?", "map", "newline",
  "not", "null?", "number?", "odd?", "or", "parameterize",
  "positive?", "quasiquote", "quote", "read", "reverse", "set!",
  "sqrt", "string-append", "string-length", "string->number",
  "string->symbol", "substring", "symbol->string", "syntax-rules",
  "unquote", "unquote-splicing", "unless", "vector", "vector?",
  "when", "write", "zero?"
};

static const char *const sql_keywords[] = {
  "alter", "and", "as", "begin", "by", "case", "check", "commit",
  "constraint", "create", "default", "delete", "desc", "distinct",
  "drop", "else", "end", "foreign", "from", "group", "having", "in",
  "index", "inner", "insert", "into", "is", "join", "key", "left",
  "like", "limit", "not", "null", "on", "or", "order", "primary",
  "references", "rollback", "select", "set", "table", "then",
  "union", "update", "values", "when", "where"
};

static const char *const assembly_extensions[] = { ".s", ".asm" };
static const char *const cpp_extensions[] = {
  ".cpp", ".cc", ".cxx", ".C", ".hpp", ".hh", ".hxx", ".ipp", ".tcc"
};
static const char *const c_extensions[] = { ".c", ".h" };
static const char *const bash_extensions[] = {
  ".sh", ".bash", ".bashrc", ".bash_profile", ".profile"
};
static const char *const python_extensions[] = { ".py", ".pyw", ".pyi" };
static const char *const markdown_extensions[] = {
  ".md", ".markdown", ".mdown", ".mkd"
};
static const char *const lisp_extensions[] = {
  ".lisp", ".lsp", ".l", ".cl", ".mel"
};
static const char *const emacs_lisp_extensions[] = {
  ".el", ".emacs"
};
static const char *const scheme_extensions[] = {
  ".scm", ".ss", ".sps", ".sls", ".sld"
};
static const char *const json_extensions[] = { ".json" };
static const char *const yaml_extensions[] = { ".yaml", ".yml" };
static const char *const toml_extensions[] = { ".toml" };
static const char *const cmake_extensions[] = {
  ".cmake", "CMakeLists.txt"
};
static const char *const makefile_extensions[] = {
  ".mak", ".mk", "GNUmakefile", "Makefile", "makefile"
};
static const char *const sql_extensions[] = { ".sql" };
static const char *const dockerfile_extensions[] = {
  "Dockerfile", ".dockerfile"
};

static const char *const bash_shebangs[] = { "bash", "sh" };
static const char *const python_shebangs[] = { "python" };
static const char *const lisp_shebangs[] = { "sbcl", "clisp", "lisp" };
static const char *const emacs_lisp_shebangs[] = { "emacs" };
static const char *const scheme_shebangs[] = {
  "guile", "gosh", "csi", "gsi", "scheme"
};

static const char *const cpp_filetypes[] = { "cpp", "c++" };
static const char *const c_filetypes[] = { "c" };
static const char *const bash_filetypes[] = { "bash", "sh" };
static const char *const python_filetypes[] = { "python" };
static const char *const markdown_filetypes[] = { "markdown" };
static const char *const lisp_filetypes[] = { "lisp" };
static const char *const emacs_lisp_filetypes[] = { "emacs-lisp" };
static const char *const scheme_filetypes[] = { "scheme" };
static const char *const json_filetypes[] = { "json" };
static const char *const yaml_filetypes[] = { "yaml", "yml" };
static const char *const toml_filetypes[] = { "toml" };
static const char *const cmake_filetypes[] = { "cmake" };
static const char *const makefile_filetypes[] = { "makefile", "make" };
static const char *const sql_filetypes[] = { "sql" };
static const char *const dockerfile_filetypes[] = { "dockerfile" };
static const char *const assembly_filetypes[] = { "assembly", "asm" };

static const SYNTAX syntax_definitions[] = {
  {
    "C++",
    cpp_filetypes, sizeof (cpp_filetypes) / sizeof (cpp_filetypes[0]),
    cpp_keywords, sizeof (cpp_keywords) / sizeof (cpp_keywords[0]),
    cpp_extensions, sizeof (cpp_extensions) / sizeof (cpp_extensions[0]),
    NULL, 0,
    SYNTAX_FEATURE_BLOCK_COMMENT | SYNTAX_FEATURE_SLASH_COMMENTS
      | SYNTAX_FEATURE_PREPROCESSOR | SYNTAX_FEATURE_ANGLE_HEADERS
  },
  {
    "C",
    c_filetypes, sizeof (c_filetypes) / sizeof (c_filetypes[0]),
    c_keywords, sizeof (c_keywords) / sizeof (c_keywords[0]),
    c_extensions, sizeof (c_extensions) / sizeof (c_extensions[0]),
    NULL, 0,
    SYNTAX_FEATURE_BLOCK_COMMENT | SYNTAX_FEATURE_SLASH_COMMENTS
      | SYNTAX_FEATURE_PREPROCESSOR | SYNTAX_FEATURE_ANGLE_HEADERS
  },
  {
    "Bash",
    bash_filetypes, sizeof (bash_filetypes) / sizeof (bash_filetypes[0]),
    bash_keywords, sizeof (bash_keywords) / sizeof (bash_keywords[0]),
    bash_extensions, sizeof (bash_extensions) / sizeof (bash_extensions[0]),
    bash_shebangs, sizeof (bash_shebangs) / sizeof (bash_shebangs[0]),
    SYNTAX_FEATURE_HASH_COMMENTS | SYNTAX_FEATURE_BASH_VARIABLES
  },
  {
    "Assembly",
    assembly_filetypes,
    sizeof (assembly_filetypes) / sizeof (assembly_filetypes[0]),
    NULL, 0,
    assembly_extensions,
    sizeof (assembly_extensions) / sizeof (assembly_extensions[0]),
    NULL, 0,
    SYNTAX_FEATURE_BLOCK_COMMENT | SYNTAX_FEATURE_SLASH_COMMENTS
      | SYNTAX_FEATURE_SEMICOLON_COMMENTS | SYNTAX_FEATURE_ASSEMBLY
  },
  {
    "Python",
    python_filetypes,
    sizeof (python_filetypes) / sizeof (python_filetypes[0]),
    python_keywords, sizeof (python_keywords) / sizeof (python_keywords[0]),
    python_extensions, sizeof (python_extensions) / sizeof (python_extensions[0]),
    python_shebangs, sizeof (python_shebangs) / sizeof (python_shebangs[0]),
    SYNTAX_FEATURE_HASH_COMMENTS | SYNTAX_FEATURE_TRIPLE_STRINGS
  },
  {
    "JSON",
    json_filetypes, sizeof (json_filetypes) / sizeof (json_filetypes[0]),
    json_keywords, sizeof (json_keywords) / sizeof (json_keywords[0]),
    json_extensions, sizeof (json_extensions) / sizeof (json_extensions[0]),
    NULL, 0,
    SYNTAX_FEATURE_COLON_KEYS
  },
  {
    "YAML",
    yaml_filetypes, sizeof (yaml_filetypes) / sizeof (yaml_filetypes[0]),
    yaml_keywords, sizeof (yaml_keywords) / sizeof (yaml_keywords[0]),
    yaml_extensions, sizeof (yaml_extensions) / sizeof (yaml_extensions[0]),
    NULL, 0,
    SYNTAX_FEATURE_HASH_COMMENTS | SYNTAX_FEATURE_COLON_KEYS
      | SYNTAX_FEATURE_LINE_KEYS
  },
  {
    "TOML",
    toml_filetypes, sizeof (toml_filetypes) / sizeof (toml_filetypes[0]),
    toml_keywords, sizeof (toml_keywords) / sizeof (toml_keywords[0]),
    toml_extensions, sizeof (toml_extensions) / sizeof (toml_extensions[0]),
    NULL, 0,
    SYNTAX_FEATURE_HASH_COMMENTS | SYNTAX_FEATURE_EQUAL_KEYS
      | SYNTAX_FEATURE_BRACKET_HEADERS | SYNTAX_FEATURE_TRIPLE_STRINGS
  },
  {
    "CMake",
    cmake_filetypes, sizeof (cmake_filetypes) / sizeof (cmake_filetypes[0]),
    cmake_keywords, sizeof (cmake_keywords) / sizeof (cmake_keywords[0]),
    cmake_extensions, sizeof (cmake_extensions) / sizeof (cmake_extensions[0]),
    NULL, 0,
    SYNTAX_FEATURE_HASH_COMMENTS | SYNTAX_FEATURE_VARIABLES
      | SYNTAX_FEATURE_BRACKET_COMMENTS | SYNTAX_FEATURE_CASE_INSENSITIVE
  },
  {
    "Makefile",
    makefile_filetypes,
    sizeof (makefile_filetypes) / sizeof (makefile_filetypes[0]),
    makefile_keywords,
    sizeof (makefile_keywords) / sizeof (makefile_keywords[0]),
    makefile_extensions,
    sizeof (makefile_extensions) / sizeof (makefile_extensions[0]),
    NULL, 0,
    SYNTAX_FEATURE_HASH_COMMENTS | SYNTAX_FEATURE_VARIABLES
      | SYNTAX_FEATURE_MAKEFILE
  },
  {
    "Markdown",
    markdown_filetypes,
    sizeof (markdown_filetypes) / sizeof (markdown_filetypes[0]),
    NULL, 0,
    markdown_extensions, sizeof (markdown_extensions)
                           / sizeof (markdown_extensions[0]),
    NULL, 0,
    SYNTAX_FEATURE_MARKDOWN
  },
  {
    "Dockerfile",
    dockerfile_filetypes,
    sizeof (dockerfile_filetypes) / sizeof (dockerfile_filetypes[0]),
    dockerfile_keywords,
    sizeof (dockerfile_keywords) / sizeof (dockerfile_keywords[0]),
    dockerfile_extensions,
    sizeof (dockerfile_extensions) / sizeof (dockerfile_extensions[0]),
    NULL, 0,
    SYNTAX_FEATURE_HASH_COMMENTS | SYNTAX_FEATURE_VARIABLES
      | SYNTAX_FEATURE_CASE_INSENSITIVE | SYNTAX_FEATURE_LINE_KEYWORDS
  },
  {
    "Lisp",
    lisp_filetypes, sizeof (lisp_filetypes) / sizeof (lisp_filetypes[0]),
    lisp_keywords, sizeof (lisp_keywords) / sizeof (lisp_keywords[0]),
    lisp_extensions, sizeof (lisp_extensions)
                     / sizeof (lisp_extensions[0]),
    lisp_shebangs, sizeof (lisp_shebangs)
                   / sizeof (lisp_shebangs[0]),
    SYNTAX_FEATURE_LISP | SYNTAX_FEATURE_LISP_BLOCK_COMMENTS
      | SYNTAX_FEATURE_SEMICOLON_COMMENTS
  },
  {
    "Emacs Lisp",
    emacs_lisp_filetypes,
    sizeof (emacs_lisp_filetypes) / sizeof (emacs_lisp_filetypes[0]),
    emacs_lisp_keywords,
    sizeof (emacs_lisp_keywords) / sizeof (emacs_lisp_keywords[0]),
    emacs_lisp_extensions,
    sizeof (emacs_lisp_extensions) / sizeof (emacs_lisp_extensions[0]),
    emacs_lisp_shebangs,
    sizeof (emacs_lisp_shebangs) / sizeof (emacs_lisp_shebangs[0]),
    SYNTAX_FEATURE_LISP | SYNTAX_FEATURE_SEMICOLON_COMMENTS
  },
  {
    "Scheme",
    scheme_filetypes,
    sizeof (scheme_filetypes) / sizeof (scheme_filetypes[0]),
    scheme_keywords, sizeof (scheme_keywords) / sizeof (scheme_keywords[0]),
    scheme_extensions,
    sizeof (scheme_extensions) / sizeof (scheme_extensions[0]),
    scheme_shebangs,
    sizeof (scheme_shebangs) / sizeof (scheme_shebangs[0]),
    SYNTAX_FEATURE_LISP | SYNTAX_FEATURE_LISP_BLOCK_COMMENTS
      | SYNTAX_FEATURE_SEMICOLON_COMMENTS | SYNTAX_FEATURE_SCHEME
  },
  {
    "SQL",
    sql_filetypes, sizeof (sql_filetypes) / sizeof (sql_filetypes[0]),
    sql_keywords, sizeof (sql_keywords) / sizeof (sql_keywords[0]),
    sql_extensions, sizeof (sql_extensions) / sizeof (sql_extensions[0]),
    NULL, 0,
    SYNTAX_FEATURE_BLOCK_COMMENT | SYNTAX_FEATURE_DASH_COMMENTS
      | SYNTAX_FEATURE_CASE_INSENSITIVE
  }
};

static int
syntax_has_keyword (const SYNTAX *syntax,
                    const uchar *word, int len)
{
  size_t i;

  for (i = 0; i < syntax->keyword_count; ++i)
    {
      if ((int) strlen (syntax->keywords[i]) == len
          && (((syntax->features
                & (SYNTAX_FEATURE_LISP
                   | SYNTAX_FEATURE_CASE_INSENSITIVE)) != 0
               && strncasecmp ((const char *) word, syntax->keywords[i],
                               (size_t) len) == 0)
              || ((syntax->features
                   & (SYNTAX_FEATURE_LISP
                      | SYNTAX_FEATURE_CASE_INSENSITIVE)) == 0
                  && strncmp ((const char *) word, syntax->keywords[i],
                              (size_t) len) == 0)))
        return TRUE;
    }
  return FALSE;
}

static int
has_syntax_suffix (const char *name, const char *suffix)
{
  size_t name_len = strlen (name);
  size_t suffix_len = strlen (suffix);

  if (strcmp (suffix, ".C") == 0)
    return name_len >= suffix_len
           && strcmp (name + name_len - suffix_len, suffix) == 0;

  return name_len >= suffix_len
         && strcasecmp (name + name_len - suffix_len, suffix) == 0;
}

static int
is_dockerfile_name (const char *name)
{
  const char *slash = strrchr (name, '/');
  const char *backslash = strrchr (name, '\\');
  const char *base;
  size_t length;

  if (backslash != NULL && (slash == NULL || backslash > slash))
    base = backslash;
  else
    base = slash;
  if (base != NULL)
    ++base;
  else
    base = name;
  length = strlen (base);

  return strcasecmp (base, "Dockerfile") == 0
         || strncasecmp (base, "Dockerfile.", sizeof ("Dockerfile.") - 1) == 0
         || (length >= sizeof (".Dockerfile") - 1
             && strcasecmp (base + length - (sizeof (".Dockerfile") - 1),
                            ".Dockerfile") == 0);
}

static const SYNTAX *
syntax_for_filetype (const char *filetype)
{
  size_t definition_index;
  size_t filetype_index;

  for (definition_index = 0;
       definition_index < sizeof (syntax_definitions)
                          / sizeof (syntax_definitions[0]);
       ++definition_index)
    {
      const SYNTAX *syntax
        = &syntax_definitions[definition_index];

      for (filetype_index = 0;
           filetype_index < syntax->filetype_count; ++filetype_index)
        {
          if (strcmp (filetype, syntax->filetypes[filetype_index]) == 0)
            return syntax;
        }
    }
  return NULL;
}

static const SYNTAX *
syntax_for_name (const char *name)
{
  size_t definition_index;
  size_t extension_index;

  if (is_dockerfile_name (name) != FALSE)
    return syntax_for_filetype ("dockerfile");

  for (definition_index = 0;
       definition_index < sizeof (syntax_definitions)
                          / sizeof (syntax_definitions[0]);
       ++definition_index)
    {
      const SYNTAX *syntax
        = &syntax_definitions[definition_index];

      for (extension_index = 0;
           extension_index < syntax->extension_count; ++extension_index)
        {
          if (has_syntax_suffix (name, syntax->extensions[extension_index]))
            return syntax;
        }
    }
  return NULL;
}

static int
line_has_shebang (const LINE *lp, const char *name)
{
  const uchar *text = lgets ((LINE *) lp);
  int len = llength ((LINE *) lp);
  int name_len = (int) strlen (name);
  int pos;

  if (len < 2 || text[0] != '#' || text[1] != '!')
    return FALSE;
  for (pos = 2; pos + name_len <= len; ++pos)
    {
      if (strncasecmp ((const char *) text + pos, name,
                       (size_t) name_len) == 0)
        return TRUE;
    }
  return FALSE;
}

static int
line_has_makefile_marker (const LINE *lp)
{
  const uchar *text = lgets ((LINE *) lp);
  int len = llength ((LINE *) lp);
  int pos;

  if (len < 1 || text[0] != '#')
    return FALSE;
  for (pos = 1; pos + 8 <= len; ++pos)
    {
      if (strncasecmp ((const char *) text + pos, "Makefile",
                       sizeof ("Makefile") - 1) == 0)
        return TRUE;
    }
  return FALSE;
}

static const SYNTAX *
syntax_detect_for_buffer (const BUFFER *bp)
{
  const SYNTAX *syntax;
  const LINE *first = firstline ((BUFFER *) bp);
  size_t definition_index;
  size_t shebang_index;

  if (bp == NULL)
    return NULL;

  if (bp->b_syntax_explicit != FALSE)
    return bp->b_syntax;

  syntax = syntax_for_name (bp->b_fname);
  if (syntax != NULL || first == bp->b_linep)
    return syntax;
  if (line_has_makefile_marker (first))
    return syntax_for_filetype ("makefile");
  for (definition_index = 0;
       definition_index < sizeof (syntax_definitions)
                          / sizeof (syntax_definitions[0]);
       ++definition_index)
    {
      syntax = &syntax_definitions[definition_index];
      for (shebang_index = 0;
           shebang_index < syntax->shebang_count; ++shebang_index)
        {
          if (line_has_shebang (first, syntax->shebangs[shebang_index]))
            return syntax;
        }
    }
  return NULL;
}

const SYNTAX *
syntax_for_buffer (const BUFFER *bp)
{
  if (colorflag == FALSE)
    return NULL;

  return syntax_detect_for_buffer (bp);
}

const char *
syntax_name_for_buffer (const BUFFER *bp)
{
  const SYNTAX *syntax;

  if (colorflag == FALSE)
    return NULL;

  syntax = syntax_detect_for_buffer (bp);
  if (syntax != NULL)
    return syntax->name;
  return NULL;
}

int
syntax_set_buffer (BUFFER *bp, const char *filetype)
{
  const SYNTAX *syntax = NULL;

  if (bp == NULL || colorflag == FALSE)
    return FALSE;

  if (strcmp (filetype, "text") != 0)
    {
      syntax = syntax_for_filetype (filetype);
      if (syntax == NULL)
        return FALSE;
    }

  bp->b_syntax = syntax;
  bp->b_syntax_explicit = TRUE;
  syntax_cache_clear_buffer (bp);
  return TRUE;
}

void
syntax_clear_buffer (BUFFER *bp)
{
  if (bp == NULL)
    return;

  bp->b_syntax = NULL;
  bp->b_syntax_explicit = FALSE;
  syntax_cache_clear_buffer (bp);
}

static int
is_identifier_start (wchar_t c)
{
  return c == '_' || (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z');
}

static int
is_identifier_char (uchar c)
{
  return c == '_' || (c >= 'a' && c <= 'z')
         || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9');
}

static int
is_lisp_symbol_start (wchar_t c)
{
  return is_identifier_start (c) != FALSE
         || c == '*' || c == '+' || c == '-' || c == '/' || c == '<'
         || c == '=' || c == '>' || c == '&' || c == '?' || c == '!';
}

static int
is_lisp_symbol_char (uchar c)
{
  return is_identifier_char (c) != FALSE || c == '*' || c == '+'
         || c == '-' || c == '/' || c == '<' || c == '=' || c == '>'
         || c == '&' || c == '?' || c == '!' || c == '.' || c == '$'
         || c == '%' || c == '@' || c == ':';
}

static int
syntax_markdown_indent_end (const uchar *s, int len)
{
  int pos = 0;

  while (pos < 3 && pos < len && (s[pos] == ' ' || s[pos] == '\t'))
    ++pos;
  return pos;
}

static int
syntax_markdown_rest_blank (const uchar *s, int len, int pos)
{
  while (pos < len && (s[pos] == ' ' || s[pos] == '\t'))
    ++pos;
  return pos == len;
}

static int
syntax_markdown_is_heading (const uchar *s, int len)
{
  int pos = syntax_markdown_indent_end (s, len);
  int end = pos;

  while (end < len && s[end] == '#')
    ++end;
  return end > pos && end - pos <= 6
         && (end == len || s[end] == ' ' || s[end] == '\t');
}

static int
syntax_markdown_is_rule (const uchar *s, int len)
{
  int pos = syntax_markdown_indent_end (s, len);
  int end = pos;
  uchar marker;

  if (pos >= len)
    return FALSE;
  marker = s[pos];
  if (marker != '-' && marker != '*' && marker != '_')
    return FALSE;
  while (end < len && s[end] == marker)
    ++end;
  return end - pos >= 3 && syntax_markdown_rest_blank (s, len, end);
}

static int
syntax_markdown_is_fence_start (const uchar *s, int len, int *state)
{
  int pos = syntax_markdown_indent_end (s, len);
  int end = pos;
  int scan;
  uchar marker;

  if (pos >= len)
    return FALSE;
  marker = s[pos];
  if (marker != '`' && marker != '~')
    return FALSE;
  while (end < len && s[end] == marker)
    ++end;
  if (end - pos < 3)
    return FALSE;
  if (marker == '`')
    {
      for (scan = end; scan < len; ++scan)
        {
          if (s[scan] == '`')
            return FALSE;
        }
    }
  *state = marker == '`' ? SYNTAX_STATE_MARKDOWN_BACKTICK
                         : SYNTAX_STATE_MARKDOWN_TILDE;
  return TRUE;
}

static int
syntax_markdown_is_fence_end (const uchar *s, int len, uchar marker)
{
  int pos = syntax_markdown_indent_end (s, len);
  int end = pos;

  while (end < len && s[end] == marker)
    ++end;
  return end - pos >= 3 && syntax_markdown_rest_blank (s, len, end);
}

static int
syntax_markdown_prefix (const uchar *s, int len, int *prefix_end, int *color)
{
  int pos = syntax_markdown_indent_end (s, len);
  int digits = pos;

  if (pos >= len)
    return FALSE;
  if (s[pos] == '>')
    {
      *prefix_end = pos + 1;
      *color = CPREPROC;
      return TRUE;
    }
  if ((s[pos] == '-' || s[pos] == '+' || s[pos] == '*')
      && (pos + 1 == len || s[pos + 1] == ' ' || s[pos + 1] == '\t'))
    {
      *prefix_end = pos + 1;
      *color = CKEYWORD;
      return TRUE;
    }
  while (digits < len && s[digits] >= '0' && s[digits] <= '9')
    ++digits;
  if (digits > pos && digits < len
      && (s[digits] == '.' || s[digits] == ')')
      && (digits + 1 == len || s[digits + 1] == ' '
          || s[digits + 1] == '\t'))
    {
      *prefix_end = digits + 1;
      *color = CKEYWORD;
      return TRUE;
    }
  return FALSE;
}

static int
syntax_plain_key_end (const uchar *s, int len, int start)
{
  int pos = start;

  while (pos < len
         && (is_identifier_char (s[pos]) != FALSE
             || s[pos] == '-' || s[pos] == '.'))
    ++pos;
  return pos;
}

static int
syntax_word_at_line_start (const uchar *s, int start)
{
  int pos = 0;

  while (pos < start && (s[pos] == ' ' || s[pos] == '\t'))
    ++pos;
  return pos == start;
}

static int
syntax_assembly_label_end (const uchar *s, int len, int pos, int *end)
{
  int scan = pos;

  if (syntax_word_at_line_start (s, pos) == FALSE
      || (is_identifier_start ((wchar_t) s[pos]) == FALSE
          && (s[pos] < '0' || s[pos] > '9')))
    return FALSE;
  while (scan < len && is_identifier_char (s[scan]) != FALSE)
    ++scan;
  if (scan >= len || s[scan] != ':')
    return FALSE;

  *end = scan + 1;
  return TRUE;
}

static int
syntax_assembly_directive_end (const uchar *s, int len, int pos, int *end)
{
  int scan = pos + 1;

  if ((s[pos] != '.' && s[pos] != '%')
      || (s[pos] == '%' && syntax_word_at_line_start (s, pos) == FALSE)
      || scan >= len
      || is_identifier_start ((wchar_t) s[scan]) == FALSE)
    return FALSE;
  while (scan < len && is_identifier_char (s[scan]) != FALSE)
    ++scan;
  if (scan < len && s[scan] == ':')
    ++scan;

  *end = scan;
  return TRUE;
}

static int
syntax_assembly_hash_comment (const uchar *s, int len, int pos)
{
  if (pos >= len || s[pos] != '#')
    return FALSE;
  if (pos == 0)
    return TRUE;
  if (s[pos - 1] != ' ' && s[pos - 1] != '\t')
    return FALSE;
  return pos + 1 >= len || s[pos + 1] == ' ' || s[pos + 1] == '\t';
}

static int
syntax_plain_key_at_line_start (const uchar *s, int start)
{
  int pos;

  if (syntax_word_at_line_start (s, start) != FALSE)
    return TRUE;

  pos = 0;
  while (pos < start && (s[pos] == ' ' || s[pos] == '\t'))
    ++pos;
  if (pos + 1 < start && s[pos] == '-'
      && (s[pos + 1] == ' ' || s[pos + 1] == '\t'))
    {
      pos += 2;
      while (pos < start && (s[pos] == ' ' || s[pos] == '\t'))
        ++pos;
    }
  return pos == start;
}

static int
syntax_makefile_keyword_at_line_start (const uchar *s, int start)
{
  int pos = 0;

  while (pos < start && (s[pos] == ' ' || s[pos] == '\t'))
    ++pos;
  if (pos == start)
    return TRUE;
  if (pos + 1 == start && s[pos] == '-')
    return TRUE;
  if (pos + 4 <= start
      && strncmp ((const char *) s + pos, "else", 4) == 0)
    {
      int scan = pos + 4;

      while (scan < start && (s[scan] == ' ' || s[scan] == '\t'))
        ++scan;
      if (scan == start && scan > pos + 4)
        return TRUE;
    }
  return FALSE;
}

static int
syntax_key_delimiter_after (const uchar *s, int len, int pos,
                            uchar delimiter)
{
  while (pos < len && (s[pos] == ' ' || s[pos] == '\t'))
    ++pos;
  return pos < len && s[pos] == delimiter;
}

static int
syntax_c_angle_header_end (const uchar *s, int len, int pos, int *end)
{
  int scan = 0;
  int index;

  while (scan < len && (s[scan] == ' ' || s[scan] == '\t'))
    ++scan;
  if (scan >= len || s[scan] != '#')
    return FALSE;
  ++scan;
  while (scan < len && (s[scan] == ' ' || s[scan] == '\t'))
    ++scan;
  if (scan + (int) sizeof ("include") - 1 > len
      || strncmp ((const char *) s + scan, "include",
                  sizeof ("include") - 1) != 0)
    return FALSE;
  scan += sizeof ("include") - 1;
  while (scan < len && (s[scan] == ' ' || s[scan] == '\t'))
    ++scan;
  if (scan != pos || pos >= len || s[pos] != '<')
    return FALSE;

  *end = len;
  for (index = pos + 1; index < len; ++index)
    {
      if (s[index] == '>')
        {
          *end = index + 1;
          break;
        }
    }
  return TRUE;
}

static int
syntax_quoted_end (const uchar *s, int len, int start)
{
  uchar quote = s[start];
  int pos = start + 1;

  while (pos < len)
    {
      if (s[pos] == '\\')
        {
          pos += 2;
          continue;
        }
      if (s[pos] == quote)
        return pos + 1;
      ++pos;
    }
  return -1;
}

static int
syntax_scheme_boolean_end (const uchar *s, int len, int pos)
{
  int end = -1;

  if (pos + 1 >= len || s[pos] != '#')
    return -1;
  if (s[pos + 1] == 't')
    {
      if (pos + 2 == len || is_lisp_symbol_char (s[pos + 2]) == FALSE)
        end = pos + 2;
      else if (pos + 6 <= len
               && strncmp ((const char *) s + pos + 1, "true", 4) == 0
               && (pos + 6 == len
                   || is_lisp_symbol_char (s[pos + 6]) == FALSE))
        end = pos + 6;
    }
  else if (s[pos + 1] == 'f')
    {
      if (pos + 2 == len || is_lisp_symbol_char (s[pos + 2]) == FALSE)
        end = pos + 2;
      else if (pos + 7 <= len
               && strncmp ((const char *) s + pos + 1, "false", 5) == 0
               && (pos + 7 == len
                   || is_lisp_symbol_char (s[pos + 7]) == FALSE))
        end = pos + 7;
    }
  return end;
}

static int
syntax_cmake_bracket_start (const uchar *s, int len, int pos, int *end,
                            int *level)
{
  int scan = pos + 2;
  int equals = 0;

  if (pos + 1 >= len || s[pos] != '#' || s[pos + 1] != '[')
    return FALSE;
  while (scan < len && s[scan] == '=')
    {
      ++scan;
      ++equals;
    }
  if (scan >= len || s[scan] != '[' || equals > 15)
    return FALSE;

  *end = scan + 1;
  *level = SYNTAX_STATE_CMAKE_BRACKET_COMMENT + equals;
  return TRUE;
}

static int
syntax_cmake_bracket_end (const uchar *s, int len, int pos, int level,
                          int *end)
{
  int equals = level - SYNTAX_STATE_CMAKE_BRACKET_COMMENT;
  int scan;

  while (pos < len)
    {
      if (s[pos] != ']')
        {
          ++pos;
          continue;
        }
      scan = pos + 1;
      while (scan < len && s[scan] == '=')
        ++scan;
      if (scan - pos - 1 == equals && scan < len && s[scan] == ']')
        {
          *end = scan + 1;
          return TRUE;
        }
      ++pos;
    }
  return FALSE;
}

static int
syntax_makefile_prefix (const uchar *s, int len, int *end, int *color)
{
  int pos = 0;
  int token_end;

  if (len > 0 && s[0] == '\t')
    {
      *end = len;
      *color = CPREPROC;
      return TRUE;
    }

  if (len == 0
      || (is_identifier_start (s[0]) == FALSE && s[0] != '.'))
    return FALSE;
  while (pos < len
         && (is_identifier_char (s[pos]) != FALSE
             || s[pos] == '/' || s[pos] == '-' || s[pos] == '.'
             || s[pos] == '%'))
    ++pos;
  token_end = pos;
  while (pos < len && (s[pos] == ' ' || s[pos] == '\t'))
    ++pos;
  if (pos < len)
    {
      int assignment = FALSE;

      if (s[pos] == '=')
        assignment = TRUE;
      else if (pos + 1 < len
               && (s[pos] == '?' || s[pos] == '+' || s[pos] == '!')
               && s[pos + 1] == '=')
        assignment = TRUE;
      else if (s[pos] == ':')
        {
          int scan = pos + 1;

          while (scan < len && s[scan] == ':')
            ++scan;
          assignment = scan < len && s[scan] == '=';
        }
      if (assignment != FALSE)
        {
          /* Variable assignment: color the whole line so it matches
             its tab prefixed continuation lines.  */
          *end = len;
          *color = CPREPROC;
          return TRUE;
        }
      if (s[pos] == ':')
        {
          /* Target rule: color the target, not the prerequisites.  */
          *end = token_end;
          *color = CPREPROC;
          return TRUE;
        }
    }
  return FALSE;
}

static void
syntax_draw_range (const uchar *s, int start, int end, int color, int draw)
{
  int pos = start;

  while (pos < end)
    {
      int ulen;
      wchar_t c = ugetc (s + pos, 0, &ulen);

      if (ulen < 1)
        ulen = 1;
      if (draw != FALSE)
        vtputc_color (c, color);
      pos += ulen;
    }
}

static int
syntax_markdown_code_span_end (const uchar *s, int len, int start,
                               int marker_len)
{
  int pos = start;

  while (pos + marker_len <= len)
    {
      int i = 0;

      while (i < marker_len && s[pos + i] == '`')
        ++i;
      if (i == marker_len)
        return pos + marker_len;
      ++pos;
    }
  return len;
}

static int
syntax_markdown_link_end (const uchar *s, int len, int opening_end,
                          int *text_end, int *url_start, int *url_end)
{
  int pos = opening_end;
  int depth = 1;

  while (pos < len)
    {
      if (s[pos] == '\\' && pos + 1 < len)
        pos += 2;
      else
        {
          if (s[pos] == '[')
            ++depth;
          else if (s[pos] == ']')
            {
              --depth;
              if (depth == 0)
                break;
            }
          ++pos;
        }
    }
  if (pos >= len || depth != 0)
    return FALSE;
  *text_end = pos;
  ++pos;
  if (pos >= len || s[pos] != '(')
    return FALSE;
  ++pos;
  *url_start = pos;
  depth = 1;
  while (pos < len)
    {
      if (s[pos] == '\\' && pos + 1 < len)
        pos += 2;
      else
        {
          if (s[pos] == '(')
            ++depth;
          else if (s[pos] == ')')
            {
              --depth;
              if (depth == 0)
                {
                  *url_end = pos;
                  return pos + 1;
                }
            }
          ++pos;
        }
    }
  return FALSE;
}

void
syntax_line (const SYNTAX *syntax,
             const uchar *s, int len, int *state, int draw)
{
  int pos = 0;

  while (pos < len)
    {
      int ulen;
      wchar_t c = ugetc (s + pos, 0, &ulen);

      if (ulen < 1)
        ulen = 1;

      if ((syntax->features & SYNTAX_FEATURE_MARKDOWN) != 0)
        {
          if (*state == SYNTAX_STATE_MARKDOWN_BACKTICK
              || *state == SYNTAX_STATE_MARKDOWN_TILDE)
            {
              uchar marker = *state == SYNTAX_STATE_MARKDOWN_BACKTICK
                               ? '`' : '~';

              if (syntax_markdown_is_fence_end (s, len, marker) != FALSE)
                *state = SYNTAX_STATE_NONE;
              syntax_draw_range (s, 0, len, CCOMMENT, draw);
              pos = len;
              continue;
            }

          if (pos == 0)
            {
              int prefix_end;
              int color;

              if (syntax_markdown_is_heading (s, len) != FALSE
                  || syntax_markdown_is_rule (s, len) != FALSE)
                {
                  syntax_draw_range (s, 0, len, CPREPROC, draw);
                  pos = len;
                  continue;
                }
              if (syntax_markdown_is_fence_start (s, len, state) != FALSE)
                {
                  syntax_draw_range (s, 0, len, CCOMMENT, draw);
                  pos = len;
                  continue;
                }
              if (syntax_markdown_prefix (s, len, &prefix_end, &color) != FALSE)
                {
                  syntax_draw_range (s, 0, prefix_end, color, draw);
                  pos = prefix_end;
                  continue;
                }
            }

          if (c == '`')
            {
              int start = pos;
              int end;

              while (pos < len && s[pos] == '`')
                ++pos;
              end = syntax_markdown_code_span_end (s, len, pos,
                                                   pos - start);
              syntax_draw_range (s, start, end, CCOMMENT, draw);
              pos = end;
              continue;
            }

          if (c == '[' || (c == '!' && pos + 1 < len && s[pos + 1] == '['))
            {
              int opening_end = c == '[' ? pos + 1 : pos + 2;
              int text_end;
              int url_start;
              int url_end;
              int link_end;

              if (syntax_markdown_link_end (s, len, opening_end, &text_end,
                                            &url_start, &url_end) != FALSE)
                {
                  link_end = url_end + 1;
                  syntax_draw_range (s, pos, opening_end, CKEYWORD, draw);
                  syntax_draw_range (s, opening_end, text_end, CTEXT, draw);
                  syntax_draw_range (s, text_end, url_start, CKEYWORD, draw);
                  syntax_draw_range (s, url_start, url_end, CSTRING, draw);
                  syntax_draw_range (s, url_end, link_end, CKEYWORD, draw);
                  pos = link_end;
                  continue;
                }
              syntax_draw_range (s, pos, opening_end, CKEYWORD, draw);
              pos = opening_end;
              continue;
            }

          if (c == '*' || c == '_')
            {
              int start = pos;

              while (pos < len && s[pos] == (uchar) c)
                ++pos;
              syntax_draw_range (s, start, pos, CKEYWORD, draw);
              continue;
            }

          if (draw != FALSE)
            vtputc_color (c, CTEXT);
          pos += ulen;
          continue;
        }

      if (*state == SYNTAX_STATE_C_COMMENT
          && (syntax->features & SYNTAX_FEATURE_BLOCK_COMMENT) != 0)
        {
          if (c == '*' && pos + 1 < len && s[pos + 1] == '/')
            {
              if (draw != FALSE)
                {
                  vtputc_color ('*', CCOMMENT);
                  vtputc_color ('/', CCOMMENT);
              }
              *state = SYNTAX_STATE_NONE;
              pos += 2;
              continue;
            }
          if (draw != FALSE)
            vtputc_color (c, CCOMMENT);
          pos += ulen;
          continue;
        }

      if (*state >= SYNTAX_STATE_CMAKE_BRACKET_COMMENT
          && *state <= SYNTAX_STATE_CMAKE_BRACKET_MAX
          && (syntax->features & SYNTAX_FEATURE_BRACKET_COMMENTS) != 0)
        {
          int end = len;

          if (syntax_cmake_bracket_end (s, len, pos, *state, &end) != FALSE)
            *state = SYNTAX_STATE_NONE;
          syntax_draw_range (s, pos, end, CCOMMENT, draw);
          pos = end;
          continue;
        }

      if (pos == 0 && *state == SYNTAX_STATE_NONE
          && (syntax->features & SYNTAX_FEATURE_MAKEFILE) != 0)
        {
          int prefix_end;
          int color;

          if (syntax_makefile_prefix (s, len, &prefix_end, &color) != FALSE)
            {
              syntax_draw_range (s, 0, prefix_end, color, draw);
              pos = prefix_end;
              continue;
            }
        }

      if (pos == 0 && *state == SYNTAX_STATE_NONE && c == '['
          && (syntax->features & SYNTAX_FEATURE_BRACKET_HEADERS) != 0)
        {
          syntax_draw_range (s, 0, len, CPREPROC, draw);
          pos = len;
          continue;
        }

      if (c == '<'
          && (syntax->features & SYNTAX_FEATURE_ANGLE_HEADERS) != 0)
        {
          int end;

          if (syntax_c_angle_header_end (s, len, pos, &end) != FALSE)
            {
              syntax_draw_range (s, pos, end, CSTRING, draw);
              pos = end;
              continue;
            }
        }

      if ((syntax->features & SYNTAX_FEATURE_TRIPLE_STRINGS) != 0
          && *state != SYNTAX_STATE_NONE)
        {
          wchar_t quote = *state == SYNTAX_STATE_PYTHON_DQUOTE ? '"' : '\'';

          while (pos < len)
            {
              c = ugetc (s + pos, 0, &ulen);
              if (ulen < 1)
                ulen = 1;
              if (c == quote && pos + 2 < len
                  && s[pos + 1] == quote && s[pos + 2] == quote)
                {
                  if (draw != FALSE)
                    {
                      vtputc_color (c, CSTRING);
                      vtputc_color (s[pos + 1], CSTRING);
                      vtputc_color (s[pos + 2], CSTRING);
                    }
                  pos += 3;
                  *state = SYNTAX_STATE_NONE;
                  break;
                }
              if (draw != FALSE)
                vtputc_color (c, CSTRING);
              pos += ulen;
            }
          continue;
        }

      if (*state >= SYNTAX_STATE_LISP_BLOCK_COMMENT
          && (syntax->features & SYNTAX_FEATURE_LISP_BLOCK_COMMENTS) != 0)
        {
          if (c == '#' && pos + 1 < len && s[pos + 1] == '|')
            {
              if (*state < SYNTAX_STATE_LISP_BLOCK_COMMENT_MAX)
                ++*state;
              if (draw != FALSE)
                {
                  vtputc_color (c, CCOMMENT);
                  vtputc_color (s[pos + 1], CCOMMENT);
                }
              pos += 2;
              continue;
            }
            if (c == '|' && pos + 1 < len && s[pos + 1] == '#')
              {
                --*state;
                if (*state < SYNTAX_STATE_LISP_BLOCK_COMMENT)
                  *state = SYNTAX_STATE_NONE;
                if (draw != FALSE)
                  {
                    vtputc_color ('|', CCOMMENT);
                    vtputc_color ('#', CCOMMENT);
                  }
                pos += 2;
                continue;
              }
          if (draw != FALSE)
            vtputc_color (c, CCOMMENT);
          pos += ulen;
          continue;
        }

      if ((syntax->features & SYNTAX_FEATURE_TRIPLE_STRINGS) != 0
          && (c == '"' || c == '\'')
          && pos + 2 < len && s[pos + 1] == c && s[pos + 2] == c)
        {
          *state = c == '"' ? SYNTAX_STATE_PYTHON_DQUOTE
                            : SYNTAX_STATE_PYTHON_SQUOTE;
          if (draw != FALSE)
            {
              vtputc_color (c, CSTRING);
              vtputc_color (s[pos + 1], CSTRING);
              vtputc_color (s[pos + 2], CSTRING);
            }
          pos += 3;
          continue;
        }

      if ((syntax->features & SYNTAX_FEATURE_LISP) != 0
          && (c == '\'' || c == '`' || c == ','))
        {
          if (draw != FALSE)
            vtputc_color (c, CPREPROC);
          pos += ulen;
          continue;
        }

      if ((c == '"' || c == '\'')
          && (syntax->features
              & (SYNTAX_FEATURE_COLON_KEYS
                 | SYNTAX_FEATURE_EQUAL_KEYS)) != 0)
        {
          int end = syntax_quoted_end (s, len, pos);
          uchar delimiter
            = (syntax->features & SYNTAX_FEATURE_EQUAL_KEYS) != 0 ? '=' : ':';
          int line_keys
            = (syntax->features & SYNTAX_FEATURE_LINE_KEYS) != FALSE;

          if (end > pos
              && syntax_key_delimiter_after (s, len, end, delimiter) != FALSE
              && (line_keys == FALSE
                  || syntax_plain_key_at_line_start (s, pos) != FALSE))
            {
              syntax_draw_range (s, pos, end, CPREPROC, draw);
              pos = end;
              continue;
            }
        }

      if (c == '"' || c == '\'')
        {
          wchar_t quote = c;

          if (draw != FALSE)
            vtputc_color (c, CSTRING);
          pos += ulen;
          while (pos < len)
            {
              c = ugetc (s + pos, 0, &ulen);
              if (ulen < 1)
                ulen = 1;
              if (draw != FALSE)
                vtputc_color (c, CSTRING);
              pos += ulen;
              if (c == '\\' && pos < len)
                {
                  c = ugetc (s + pos, 0, &ulen);
                  if (ulen < 1)
                    ulen = 1;
                  if (draw != FALSE)
                    vtputc_color (c, CSTRING);
                  pos += ulen;
                }
              else if (c == quote)
                break;
            }
          continue;
        }

      if ((syntax->features & SYNTAX_FEATURE_SEMICOLON_COMMENTS) != 0
          && c == ';')
        {
          while (pos < len)
            {
              c = ugetc (s + pos, 0, &ulen);
              if (ulen < 1)
                ulen = 1;
              if (draw != FALSE)
                vtputc_color (c, CCOMMENT);
              pos += ulen;
            }
          continue;
        }

      if ((syntax->features & SYNTAX_FEATURE_LISP_BLOCK_COMMENTS) != 0
          && c == '#' && pos + 1 < len && s[pos + 1] == '|')
        {
          *state = SYNTAX_STATE_LISP_BLOCK_COMMENT;
          if (draw != FALSE)
            {
              vtputc_color (c, CCOMMENT);
              vtputc_color (s[pos + 1], CCOMMENT);
            }
          pos += 2;
          continue;
        }

      if ((syntax->features & SYNTAX_FEATURE_SCHEME) != 0 && c == '#')
        {
          int end = syntax_scheme_boolean_end (s, len, pos);

          if (end >= 0)
            {
              syntax_draw_range (s, pos, end, CPREPROC, draw);
              pos = end;
              continue;
            }
        }

      if ((syntax->features & SYNTAX_FEATURE_LISP) != 0
          && c == '#' && pos + 1 < len
          && (s[pos + 1] == '\'' || s[pos + 1] == '+'
              || s[pos + 1] == '-' || s[pos + 1] == ':'))
        {
          if (draw != FALSE)
            {
              vtputc_color (c, CPREPROC);
              vtputc_color (s[pos + 1], CPREPROC);
            }
          pos += 2;
          continue;
        }

      if ((syntax->features & SYNTAX_FEATURE_LISP) != 0
          && c == ':')
        {
          int start = pos;

          while (pos < len
                 && (pos == start || is_lisp_symbol_char (s[pos]) != FALSE))
            ++pos;
          syntax_draw_range (s, start, pos, CPREPROC, draw);
          continue;
        }

      if ((syntax->features & SYNTAX_FEATURE_PREPROCESSOR) != 0
          && c == '#')
        {
          while (pos < len)
            {
              c = ugetc (s + pos, 0, &ulen);
              if (ulen < 1)
                ulen = 1;
              if (c == ' ' || c == '\t')
                break;
              if (draw != FALSE)
                vtputc_color (c, CPREPROC);
              pos += ulen;
            }
          continue;
        }

      if ((syntax->features & SYNTAX_FEATURE_BRACKET_COMMENTS) != 0
          && c == '#')
        {
          int end;
          int level;

          if (syntax_cmake_bracket_start (s, len, pos, &end, &level)
              != FALSE)
            {
              *state = level;
              syntax_draw_range (s, pos, end, CCOMMENT, draw);
              pos = end;
              continue;
            }
        }

      if ((syntax->features & SYNTAX_FEATURE_SLASH_COMMENTS) != 0
          && c == '/' && pos + 1 < len && s[pos + 1] == '/')
        {
          if (draw != FALSE)
            {
              vtputc_color ('/', CCOMMENT);
              vtputc_color ('/', CCOMMENT);
            }
          pos += 2;
          while (pos < len)
            {
              c = ugetc (s + pos, 0, &ulen);
              if (ulen < 1)
                ulen = 1;
              if (draw != FALSE)
                vtputc_color (c, CCOMMENT);
              pos += ulen;
            }
          continue;
        }

      if ((syntax->features & SYNTAX_FEATURE_DASH_COMMENTS) != 0
          && c == '-' && pos + 1 < len && s[pos + 1] == '-')
        {
          syntax_draw_range (s, pos, len, CCOMMENT, draw);
          pos = len;
          continue;
        }

      if ((syntax->features & SYNTAX_FEATURE_BLOCK_COMMENT) != 0
          && c == '/' && pos + 1 < len && s[pos + 1] == '*')
        {
          *state = SYNTAX_STATE_C_COMMENT;
          if (draw != FALSE)
            {
              vtputc_color ('/', CCOMMENT);
              vtputc_color ('*', CCOMMENT);
            }
          pos += 2;
          continue;
        }

      if ((syntax->features & SYNTAX_FEATURE_HASH_COMMENTS) != 0
          && c == '#')
        {
          while (pos < len)
            {
              c = ugetc (s + pos, 0, &ulen);
              if (ulen < 1)
                ulen = 1;
              if (draw != FALSE)
                vtputc_color (c, CCOMMENT);
              pos += ulen;
            }
          continue;
        }

      if ((syntax->features & SYNTAX_FEATURE_ASSEMBLY) != 0
          && c == '#'
          && syntax_assembly_hash_comment (s, len, pos) != FALSE)
        {
          syntax_draw_range (s, pos, len, CCOMMENT, draw);
          pos = len;
          continue;
        }

      if ((syntax->features & SYNTAX_FEATURE_ASSEMBLY) != 0
          && (c == '.' || c == '%'))
        {
          int end;

          if (syntax_assembly_directive_end (s, len, pos, &end) != FALSE)
            {
              syntax_draw_range (s, pos, end, CPREPROC, draw);
              pos = end;
              continue;
            }
        }

      if ((syntax->features & SYNTAX_FEATURE_ASSEMBLY) != 0
          && syntax_word_at_line_start (s, pos) != FALSE
          && (is_identifier_start (c) != FALSE
              || (c >= '0' && c <= '9')))
        {
          int end;

          if (syntax_assembly_label_end (s, len, pos, &end) != FALSE)
            {
              syntax_draw_range (s, pos, end, CPREPROC, draw);
              pos = end;
              continue;
            }
        }

      if ((syntax->features & SYNTAX_FEATURE_BASH_VARIABLES) != 0
          && c == '$')
        {
          int start = pos;

          pos += ulen;
          if (pos < len && s[pos] == '{')
            {
              while (pos < len && s[pos] != '}')
                ++pos;
              if (pos < len)
                ++pos;
            }
          else if (pos < len
                   && is_identifier_start ((wchar_t) s[pos]) != FALSE)
            {
              while (pos < len && is_identifier_char (s[pos]) != FALSE)
                ++pos;
            }
          else if (pos < len && s[pos] != 0
                   && strchr ("?#@*!0123456789", s[pos]) != NULL)
            ++pos;
          if (draw != FALSE)
            {
              int i;

              for (i = start; i < pos; ++i)
                vtputc_color (s[i], CPREPROC);
            }
          continue;
        }

      if ((syntax->features & SYNTAX_FEATURE_VARIABLES) != 0
          && c == '$')
        {
          int start = pos;
          uchar closing = 0;

          ++pos;
          if (pos < len && (s[pos] == '{' || s[pos] == '('))
            {
              closing = s[pos] == '{' ? '}' : ')';
              ++pos;
              while (pos < len && s[pos] != closing)
                ++pos;
              if (pos < len)
                ++pos;
            }
          else if (pos < len
                   && is_identifier_start ((wchar_t) s[pos]) != FALSE)
            {
              while (pos < len && is_identifier_char (s[pos]) != FALSE)
                ++pos;
            }
          syntax_draw_range (s, start, pos, CPREPROC, draw);
          continue;
        }

      if ((syntax->features & SYNTAX_FEATURE_LISP) != 0
          && is_lisp_symbol_start (c) != FALSE)
        {
          int start = pos;
          int color;

          while (pos < len && is_lisp_symbol_char (s[pos]) != FALSE)
            ++pos;
          color = syntax_has_keyword (syntax, s + start, pos - start) != FALSE
                    ? CKEYWORD : CTEXT;
          syntax_draw_range (s, start, pos, color, draw);
          continue;
        }

      if (is_identifier_start (c) != FALSE)
        {
          int start = pos;
          int color;
          int key_syntax
            = (syntax->features
               & (SYNTAX_FEATURE_COLON_KEYS
                  | SYNTAX_FEATURE_EQUAL_KEYS)) != 0;
          uchar delimiter
            = (syntax->features & SYNTAX_FEATURE_EQUAL_KEYS) != 0
                ? '=' : ':';
          int line_keys
            = (syntax->features & SYNTAX_FEATURE_LINE_KEYS) != FALSE;
          int line_keywords
            = (syntax->features & SYNTAX_FEATURE_LINE_KEYWORDS) != FALSE;

          if (key_syntax != FALSE)
            pos = syntax_plain_key_end (s, len, pos);
          else
            while (pos < len && is_identifier_char (s[pos]) != FALSE)
              ++pos;
          if (key_syntax != FALSE
              && syntax_key_delimiter_after (s, len, pos, delimiter) != FALSE
              && (line_keys == FALSE
                  || syntax_plain_key_at_line_start (s, start) != FALSE))
            {
              syntax_draw_range (s, start, pos, CPREPROC, draw);
              continue;
            }
          color = syntax_has_keyword (syntax, s + start, pos - start) != FALSE
                    ? CKEYWORD : CTEXT;
          if ((syntax->features & SYNTAX_FEATURE_MAKEFILE) != 0)
            {
              if (syntax_makefile_keyword_at_line_start (s, start) == FALSE)
                color = CTEXT;
            }
          else if (line_keywords != FALSE
                   && syntax_word_at_line_start (s, start) == FALSE)
            color = CTEXT;
          if (draw != FALSE)
            {
              int i;

              for (i = start; i < pos; ++i)
                vtputc_color (s[i], color);
            }
          continue;
        }

      if (draw != FALSE)
        vtputc_color (c, CTEXT);
      pos += ulen;
    }
}

int
syntax_state_before (const BUFFER *bp, const LINE *lp)
{
  const SYNTAX *syntax = syntax_for_buffer (bp);
  LINE *scan;
  LINE *target = (LINE *) lp;
  int state = SYNTAX_STATE_NONE;

  if (syntax == NULL)
    return state;

  if (target != bp->b_linep
      && target->l_syntax_in != SYNTAX_STATE_UNKNOWN)
    return target->l_syntax_in;

  scan = firstline ((BUFFER *) bp);
  while (scan != bp->b_linep && scan != target)
    {
      if (scan->l_syntax_out != SYNTAX_STATE_UNKNOWN)
        {
          state = scan->l_syntax_out;
          scan = lforw (scan);
          continue;
        }
      if (scan->l_syntax_in != SYNTAX_STATE_UNKNOWN)
        state = scan->l_syntax_in;
      else
        scan->l_syntax_in = state;
      syntax_line (syntax, lgets (scan), llength (scan), &state, FALSE);
      scan->l_syntax_out = state;
      scan = lforw (scan);
    }
  if (target != bp->b_linep)
    target->l_syntax_in = state;
  return state;
}

static void
syntax_cache_invalidate_from (BUFFER *bp, LINE *lp)
{
  while (lp != bp->b_linep)
    {
      syntax_cache_clear_line (lp);
      lp = lforw (lp);
    }
}

void
syntax_cache_clear_line (LINE *lp)
{
  lp->l_syntax_in = SYNTAX_STATE_UNKNOWN;
  lp->l_syntax_out = SYNTAX_STATE_UNKNOWN;
}

void
syntax_cache_copy_line (LINE *dst, const LINE *src)
{
  dst->l_syntax_in = src->l_syntax_in;
  dst->l_syntax_out = src->l_syntax_out;
}

void
syntax_cache_clear_buffer (BUFFER *bp)
{
  syntax_cache_invalidate_from (bp, firstline (bp));
}

void
syntax_cache_after_edit (BUFFER *bp, LINE *lp)
{
  const SYNTAX *syntax = syntax_for_buffer (bp);
  int old_in;
  int old_out;
  int new_state;

  if (syntax == NULL || lp == bp->b_linep)
    {
      syntax_cache_clear_line (lp);
      return;
    }

  old_in = lp->l_syntax_in;
  old_out = lp->l_syntax_out;
  if (old_in == SYNTAX_STATE_UNKNOWN)
    old_in = syntax_state_before (bp, lp);

  new_state = old_in;
  syntax_line (syntax, lgets (lp), llength (lp), &new_state, FALSE);
  lp->l_syntax_in = old_in;
  lp->l_syntax_out = new_state;

  if (old_out != SYNTAX_STATE_UNKNOWN && old_out != new_state)
    syntax_cache_invalidate_from (bp, lforw (lp));
}

void
syntax_cache_line_split (BUFFER *bp, LINE *prefix, LINE *suffix)
{
  if (syntax_for_buffer (bp) == NULL)
    {
      syntax_cache_clear_line (prefix);
      syntax_cache_clear_line (suffix);
      return;
    }

  syntax_cache_clear_line (suffix);
  syntax_cache_after_edit (bp, prefix);
  syntax_cache_after_edit (bp, suffix);
}

void
syntax_cache_lines_merged (BUFFER *bp, LINE *result, LINE *first, LINE *second)
{
  if (syntax_for_buffer (bp) == NULL)
    {
      syntax_cache_clear_line (result);
      return;
    }

  if (first->l_syntax_in != SYNTAX_STATE_UNKNOWN
      && second->l_syntax_out != SYNTAX_STATE_UNKNOWN)
    {
      result->l_syntax_in = first->l_syntax_in;
      result->l_syntax_out = second->l_syntax_out;
      return;
    }

  syntax_cache_clear_line (result);
  syntax_cache_after_edit (bp, result);
}

void
syntax_cache_line_read (BUFFER *bp, LINE *lp)
{
  const SYNTAX *syntax = syntax_for_buffer (bp);
  LINE *previous;
  int state;

  if (syntax == NULL)
    {
      syntax_cache_clear_line (lp);
      return;
    }

  previous = lback (lp);
  if (previous == bp->b_linep)
    state = SYNTAX_STATE_NONE;
  else if (previous->l_syntax_out != SYNTAX_STATE_UNKNOWN)
    state = previous->l_syntax_out;
  else
    state = SYNTAX_STATE_UNKNOWN;

  lp->l_syntax_in = state;
  if (state == SYNTAX_STATE_UNKNOWN)
    {
      lp->l_syntax_out = SYNTAX_STATE_UNKNOWN;
      return;
    }

  syntax_line (syntax, lgets (lp), llength (lp), &state, FALSE);
  lp->l_syntax_out = state;
}

void
syntax_cache_read_finished (BUFFER *bp, LINE *next, int old_state)
{
  const SYNTAX *syntax = syntax_for_buffer (bp);
  LINE *last;

  if (syntax == NULL || next == bp->b_linep
      || old_state == SYNTAX_STATE_UNKNOWN)
    {
      return;
    }

  last = lback (next);
  if (last == bp->b_linep)
    return;
  if (last->l_syntax_out == SYNTAX_STATE_UNKNOWN
      || last->l_syntax_out != old_state)
    syntax_cache_invalidate_from (bp, next);
}

void
syntax_mode_changed (BUFFER *bp)
{
  EWINDOW *wp;

  ALLWIND (wp)
    {
      if (wp->w_bufp == bp)
        wp->w_flag |= WFMODE | WFHARD;
    }
  sgarbf = TRUE;
}

static int
set_syntax_mode (const char *filetype)
{
  const char *mode_name;

  if (colorflag == FALSE)
    {
      eprintf ("[Color is disabled]");
      return FALSE;
    }

  if (curbp == NULL || syntax_set_buffer (curbp, filetype) == FALSE)
    return FALSE;

  mode_name = syntax_name_for_buffer (curbp);
  syntax_mode_changed (curbp);
  eprintf ("[Syntax mode: %s]", mode_name);
  return TRUE;
}

int
cmode (int f, int n, int k)
{
  (void) f;
  (void) n;
  (void) k;
  return set_syntax_mode ("c");
}

int
cppmode (int f, int n, int k)
{
  (void) f;
  (void) n;
  (void) k;
  return set_syntax_mode ("cpp");
}

int
assemblymode (int f, int n, int k)
{
  (void) f;
  (void) n;
  (void) k;
  return set_syntax_mode ("assembly");
}

int
bashmode (int f, int n, int k)
{
  (void) f;
  (void) n;
  (void) k;
  return set_syntax_mode ("bash");
}

int
pythonmode (int f, int n, int k)
{
  (void) f;
  (void) n;
  (void) k;
  return set_syntax_mode ("python");
}

int
markdownmode (int f, int n, int k)
{
  (void) f;
  (void) n;
  (void) k;
  return set_syntax_mode ("markdown");
}

int
dockerfilemode (int f, int n, int k)
{
  (void) f;
  (void) n;
  (void) k;
  return set_syntax_mode ("dockerfile");
}

int
jsonmode (int f, int n, int k)
{
  (void) f;
  (void) n;
  (void) k;
  return set_syntax_mode ("json");
}

int
yamlmode (int f, int n, int k)
{
  (void) f;
  (void) n;
  (void) k;
  return set_syntax_mode ("yaml");
}

int
tomlmode (int f, int n, int k)
{
  (void) f;
  (void) n;
  (void) k;
  return set_syntax_mode ("toml");
}

int
cmakemode (int f, int n, int k)
{
  (void) f;
  (void) n;
  (void) k;
  return set_syntax_mode ("cmake");
}

int
makefilemode (int f, int n, int k)
{
  (void) f;
  (void) n;
  (void) k;
  return set_syntax_mode ("makefile");
}

int
lispmode (int f, int n, int k)
{
  (void) f;
  (void) n;
  (void) k;
  return set_syntax_mode ("lisp");
}

int
emacslispmode (int f, int n, int k)
{
  (void) f;
  (void) n;
  (void) k;
  return set_syntax_mode ("emacs-lisp");
}

int
schememode (int f, int n, int k)
{
  (void) f;
  (void) n;
  (void) k;
  return set_syntax_mode ("scheme");
}

int
sqlmode (int f, int n, int k)
{
  (void) f;
  (void) n;
  (void) k;
  return set_syntax_mode ("sql");
}

int
textmode (int f, int n, int k)
{
  (void) f;
  (void) n;
  (void) k;

  if (colorflag == FALSE)
    {
      eprintf ("[Color is disabled]");
      return FALSE;
    }

  if (curbp == NULL || syntax_set_buffer (curbp, "text") == FALSE)
    return FALSE;

  syntax_mode_changed (curbp);
  eprintf ("[Syntax highlighting disabled]");
  return TRUE;
}

#endif
