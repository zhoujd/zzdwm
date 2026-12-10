# Add number-string conversion to tinylisp

Status: done (2026-12-10) — shipped as proposed. `number-to-string`
prints with "%g" (42 → "42", 42.5 → "42.5") and `string-to-number`
parses with strtod requiring the whole string to be consumed, so "42x",
"abc", and "" raise `"<text>" is not a number`. Both take exactly one
argument. Covered by test_lisp.py (round trips, integer and fractional
rendering, negative numbers, junk/empty/non-numeric input, arity).

Goal:

- add-lisp-tools.md §1 says "handlers convert numbers themselves" — and
  nothing can: tinylisp has arithmetic on TYPE_NUMBER and no converter
  in either direction. A plugin whose tool takes a limit or an offset
  (every schema parameter arrives as a string) cannot compute with it,
  and a computed number cannot be embedded in a reply without manual
  digit building.
- Two primitives, both pure language:
  `(string-to-number "42")` → 42, `(number-to-string 42.5)` → "42.5".
- Parsing mirrors C: strtod with the end pointer required to reach the
  terminating NUL — "42x" is an error, not 42, and "" and "abc" are
  errors. Silent partial parses are how injection-adjacent bugs are
  born; the rejection rides the normal eval exception path like every
  other primitive type error.
- Printing matches writeObject's number case ("%g", tinylisp.c:801), so
  a number that round-trips through number-to-string prints identically
  to itself: 42 stays "42", not "42.000000".
- Shared embedder: both land in the primitives table (tinylisp.c:1235)
  as 1-1-arity entries; MicroEMACS gets them too, harmlessly —
  string→number is the input-side primitive its own command handlers
  have always lacked.

Implementation sketch:

- primitiveStringToNumber / primitiveNumberToString in tinylisp.c beside
  primitiveStringLength (tinylisp.c:985): strtod with the end-pointer
  check, snprintf "%g".
- Tests in test/test_lisp.py: the round trip, integer and fraction
  forms, the "42x" and "" rejections, and the motivating case — a tool
  parameter converted to a number, decremented, and used.
