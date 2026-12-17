# Recover from oversized tool-call arguments

Status: done (2026-12-11)

Goal:

- The worklog steering round (2026-12-11) died on the stream bound: one
  apply_patch call whose streamed arguments exceeded MAX_STREAM_ARGUMENTS
  set state->failed at transport.c:456, the receive failed, and the retry
  ladder (transport.c:1163-1256) regenerated the same deterministic
  oversize call five times before the one-shot exited 1 with nothing
  landed. An oversize call is not transient — retrying cannot fix model
  determinism, and the run treats it as if it were.
- The graceful pattern already exists one layer up: an unparseable call
  becomes a per-call tool result — "Error: malformed or missing tool
  arguments." (dispatch.c:999-1000) — that the model answers and corrects in
  the next round. The stream bound is the only arguments failure that
  takes the whole run down with it.
- The bounds are inconsistent too. The tool layer promises MAX_PATCH
  64 KiB (tool.h:16) with a full slot at parse (toolcall.c:228), but
  delivery caps far below: MAX_STREAM_ARGUMENTS (transport.c:277) is
  MAX_PATCH + MAX_COMMAND + 1024 — sizing the ESCAPED arguments text as
  if it were unescaped. Newline-heavy patch JSON roughly doubles, so a
  full 64 KiB patch cannot arrive (realistic ceiling ~35-38 KiB), and
  the worst case the house already sizes for elsewhere (6 * MAX_PATCH,
  toolcall.c:64) is far past it.

Proposal:

- Recoverable rejection. Exceeding the stream bound marks that one
  call, not the stream: an overflow flag on StreamToolCall, the scan
  continues, the response's other calls complete, and the dispatcher
  synthesizes the per-call result in the dispatch.c:999-1000 shape — "Error: tool
  <name> arguments exceed the <N>-byte delivery bound; land this change
  as smaller patches, one file per call." The run lives and the model
  self-corrects, which is exactly what the relaunched steering round
  did when told to split: the same fix landed in minutes. The tool-name
  overflow beside it (transport.c:444) takes the same treatment — both
  are deterministic model output, neither deserves a fatal.
- Bound honesty. Decide and pin one direction: (a) trim MAX_PATCH to
  the deliverable ceiling (~36 KiB) so the tool layer stops promising
  what cannot arrive, reclaiming the patch slots, the 6 * MAX_PATCH
  re-encode static, and the apply_patch save buffers; or (b) size
  MAX_STREAM_ARGUMENTS for realistic escaped delivery (~2 * MAX_PATCH +
  MAX_COMMAND) so 64 KiB is real, paying the larger StreamState. The
  house bias — small patches, static memory, no observed legitimate
  patch above ~22 KiB escaped — points to (a), but the arithmetic and
  the decision belong to the run.
- Not proposed: worst-case 6x stream sizing. Eight call slots
  (MAX_TOOL_CALLS, def.h:60) at ~400 KiB each is megabytes of BSS to
  serve a pathological escape density nothing produces; the recoverable
  error is the net for that tail.

Implementation sketch:

- StreamToolCall (transport.c:305-311) gains an overflow flag;
  stream_append_data's failure at the arguments site (transport.c:453-
  460) and the name site sets it instead of state->failed, and the scan
  continues.
- Where the stream state converts into ToolCalls, an overflowed call
  carries no arguments text and synthesizes the bounded error result
  the way dispatch.c:999-1000 does for malformed calls; nothing of it partially
  executes.
- The chosen bound direction applied consistently across def.h,
  tool.h, and transport.c:277, with the arithmetic stated where the
  constant is defined.
- Tests in test_agent.py: a scripted response carrying one oversize
  call and one healthy call — the healthy call executes, the oversize
  call's result names the tool and the bound, and the run continues to
  a next round; a regression pin for whichever bound direction landed.
