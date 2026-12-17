# Slim the ai core, round two

Status: done (2026-12-18). ai.c 2,986 -> 1,592 lines across four
phases: export.c and dispatch.c and request.c carry the /export
writer, the tool-handler family, and the request cluster; ai_main
split in place into two startup stages, one turn engine, and
fifteen command handlers (596 -> 179 lines). Assignment record:
phase 1 by the run slim-ai-p1 (code landed, run died of context
exhaustion, supervisor took gates and bookkeeping); phase 2 by the
supervisor by hand after three delegated runs stalled identically
with zero patches; phase 3 the same after a fourth stall; phase 4
by the run slim-ai-p4, which landed the code across fifty rounds,
fixed one regression its own suite caught, then treadmilled to
death on an endpoint timeout with the suite and bookkeeping left —
the supervisor gated and recorded it. Residuals, deliberately
left: the in-place decomposition's ~127 lines of glue put ai.c 6%
over the ~1,500 cap; ai_main (179) and build_request (275, in
request.c) sit over the ~150 function cap. A commands.c
extraction of the handlers or a build_request split would close
each — follow-up briefs, not this round's scope. Full suite
green, musl publish clean, every TODO citation re-pointed by
construct at each phase.

## Why

REFACTOR.md's ten phases landed ai.c at 1,766 lines against a
definition of done — ai.c under ~1,500 lines, no function over ~150 —
and its closing note named where growth would return. It has: as of
2026-12-17 ai.c is 2,986 lines and both caps are broken again.

- ai_main: ai.c lines 2391-2986, 596 lines.
- build_request: ai.c lines 471-745, 276 lines, heading the request
  cluster — add_skills_message (ai.c lines 125-179), add_workspace_message
  and add_memory_message (ai.c lines 279-314).
- The tool-handler family — read_log_tail, append_bounded_output, the
  capture buffer, every handle_* function, print_patch_text,
  drain_task_slots, note_command_reads, process_tool_calls (ai.c
  lines 785-1744, about 960 lines) — accreted back one handler at a
  time as jobs, tasks, memory, lisp, and ask_user landed.
- The /export writer — export_copy_capped, export_tool_result,
  export_conversation (ai.c lines 1986-2188) — landed whole inside
  ai.c.

## Goals

- ai.c under ~1,500 lines; no function over ~150 anywhere it touches.
- Zero behavior change: same messages, same pins, same flags. The
  suites stay green with no test edits a move does not force (none
  should).
- REFACTOR.md's move mechanics, restated because conventions do not
  survive compaction:
  - Verbatim moves: cut and paste bodies unchanged — no drive-by
    edits, no reformatting, no renames. Each phase's diff must read
    mechanically: functions identical, includes adjusted, statics
    resolved.
  - Module-private statics behind narrow function APIs. No new
    externs: shared state goes through state.c accessors or a
    registered sink/setter, matching transport_set_request_builder
    and toolcall_set_tool_message_sink.
  - New modules: lowercase single word, added to the Makefile OBJ
    list and HEADERS; the module header exposes only what callers
    need, family helpers stay static inside the module.
  - Read TODO/REFACTOR.md before starting: its phase record is the
    worked example for every convention above.

## Non-goals

- No feature work, no behavior widenings, no prompt or doc rewording.
- handle_skill_command and handle_file_command (ai.c lines 123-220
  after the phase-3 move)
  are command-loop handlers: they stay in ai.c unless a phase gives
  them a natural home; forcing them out is not a goal.
- The REPL loop stays recognizable when phase 4 ends: it splits into
  helpers, not into a new architecture.

## Phases

The supervisor assigns one phase per run; earlier-phase work is
already in the working tree — build on it, do not re-verify it. Each
phase ends with the full agent suite green: make -C tools/ai/agent
test (about 38 minutes; run it as a job under timeout 2700 and read
the job log's OK line, not just the exit code).

Phase 1 — export.c. Move export_copy_capped, export_tool_result, and
export_conversation verbatim into a new export.c. export.h exposes
export_conversation (its only caller is the /export command in
ai.c); the other two stay static. Add export.o and export.h to the
Makefile.

Phase 2 — dispatch.c. Move the tool-handler family: process_tool_calls,
every handle_* function, print_patch_text, drain_task_slots,
note_command_reads, and the helpers only they use — read_log_tail,
append_bounded_output, and the capture buffer, which is
dispatch-private and moves with the family. Known seams, mechanisms
chosen under the no-extern constraint:
- patches_applied is written by handle_apply_patch and read by the
  wrap-up notice in ai.c: shared state, so a state.c accessor or a
  registered counter, never an extern.
- process_tool_calls computes scope_root from workspace_root and
  current_directory, which stay owned by ai.c (enter_workspace,
  lisp_setup, the banner, ai_main all read them): pass the roots in
  at the dispatch entry, or register them at setup.

Phase 3 — request.c. Move build_request with its context-pin helpers
verbatim. Current lines after the phase-2 move: build_request
(ai.c lines 468-742, 275 lines), add_skills_message (ai.c lines
122-175), add_workspace_message (ai.c lines 276-292), and
add_memory_message (ai.c lines 294-310). Seams, verified against the
tree: build_request reads five run-config statics — model,
thinking_effort, streaming_enabled, subagent_depth, ask_user_enabled —
and add_workspace_message reads workspace_root/current_directory
(request.c:110); all of them settle in configure_environment and
enter_workspace before setup_runtime, so one request_configure call
there (mirroring dispatch_configure) plus a live
request_set_ask_enabled at the /ask toggle (mirroring
dispatch_set_ask_enabled at setup_terminal and the toggle site)
covers every read. The three helpers have a second caller that stays
in ai.c — conversation_reset (ai.c lines 222-249) — so request.h
exposes them all (the export.h precedent), not just the builder.
transport_set_request_builder keeps registering the moved builder.
Landed with one extra seam the audit missed and the suite caught:
/model rewrites the model array mid-session, so
request_set_model mirrors the swap at the command site.

Phase 4 — ai_main, in place. Decompose ai_main into
flag-group setup helpers and per-region helpers, each under ~150
lines, the loop's flow unchanged. Current lines after the phase-3
move: ai_main (ai.c lines 866-1465, ~600 lines). process_response
(ai.c lines 480-621, 142 lines) and configure_environment stay as
they are unless a helper extraction falls out naturally.

## Bookkeeping

- Append each landed phase to REFACTOR.md's phase record, matching
  its entry style, as the phase lands — not all at the end.
- The maintainer commits and publishes: do not commit, tag, or push,
  and do not run build.sh. Leave every change in the working tree.
- Set this brief's Status line per phase ("phase 1 landed, ..."),
  and to done with a summary when phase 4 lands.
