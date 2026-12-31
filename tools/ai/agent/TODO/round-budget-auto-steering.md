# Round Budget Auto-Steering (`AI_TOOL_ROUNDS` & `AI_WRAPUP_ROUNDS`)

## Problem
Models (particularly open-weight models such as `glm-5.3` / `glm-5.4`) sometimes over-explore large repositories with sequential read/search calls without committing to an edit, burning 40–100+ rounds before landing a single patch. Conversely, hard-gating or stripping tools early at round 32 or 48 unfairly aborts legitimately complex multi-file audits or large refactors, while hitting `AI_TOOL_ROUNDS` with no grace window terminates mid-tool-call without a final summary.

## Goal
Implement a two-part loop-progress mechanism in the C11 agent loop:
1. **Advisory-only 3-tier zero-edit auto-steering** (`1/8`, `1/4`, `3/8` of `AI_TOOL_ROUNDS`) that injects progressive context nudges via `msg_append_context` when `patches_landed == 0`, while keeping all tools unlocked and preserving the static `tools` schema for KV prompt caching.
2. **Bounded wrap-up grace period (`AI_WRAPUP_ROUNDS`)** triggered only when the main `AI_TOOL_ROUNDS` budget is reached, giving the model a clean runway to finish verification and emit a final text summary.

## Configuration
- `AI_TOOL_ROUNDS` (env + `~/.ai/settings.json`, default `128`): Main tool-call round budget.
- `AI_WRAPUP_ROUNDS` (env + `~/.ai/settings.json`, default `16`): Grace rounds allowed after `AI_TOOL_ROUNDS` expires before forcing a tool-free final reply.
- Both keys accept integer values or numeric strings (e.g., `"128"`, `"16"`) in `~/.ai/settings.json` and should be documented in `--help`.

## 3-Tier Advisory Ladder (`patches_landed == 0`)

| Checkpoint (at `AI_TOOL_ROUNDS=128`) | Formula | Condition | Action & Message |
| :--- | :--- | :--- | :--- |
| **Round 16** (Gentle) | `tool_rounds / 8` | `patches_landed == 0` | Inject context nudge; keep all tools enabled. |
| **Round 32** (Firm) | `tool_rounds / 4` | `patches_landed == 0` | Inject firmer context nudge; keep all tools enabled. |
| **Round 48** (Final Blame) | `(tool_rounds * 3) / 8` | `patches_landed == 0` | Inject final zero-edit warning; keep all tools enabled; no further edit warnings until `AI_TOOL_ROUNDS`. |

### Scaling Across Custom `AI_TOOL_ROUNDS`

| `AI_TOOL_ROUNDS` | `AI_WRAPUP_ROUNDS` | Gentle (`1/8`) | Firm (`1/4`) | Final Blame (`3/8`) | Wrap-Up Start | Hard Stop |
| :--- | :--- | :--- | :--- | :--- | :--- | :--- |
| `128` (default) | `16` (default) | `16` | `32` | `48` | `128` | `144` |
| `128` | `32` | `16` | `32` | `48` | `128` | `160` |
| `256` | `16` | `32` | `64` | `96` | `256` | `272` |
| `256` | `32` | `32` | `64` | `96` | `256` | `288` |

## Requirements
- **Patch tracking (`patches_landed`):** Increment `patches_landed` whenever `write_file` or `search_replace` succeeds. Once `patches_landed > 0`, suppress all remaining advisory checkpoints.
- **No early tool gating:** Never remove or restrict `tools` during the `1/8`, `1/4`, or `3/8` checkpoints so complex tasks can finish uninterrupted and provider prefix prompt caches stay warm.
- **Read-only task safety:** Nudge wording must explicitly allow answering directly if the user's request is read-only/investigative, so the model is not pressured into fabricating unwanted edits.
- **Small-budget guard:** If `tool_rounds <= 8` (or `nudge1 == 0`), skip the proportional zero-edit nudges so they do not collide with `round >= tool_rounds`.
- **Wrap-up & hard stop (`AI_WRAPUP_ROUNDS`):**
  - When `tool_rounds > 0 && round >= tool_rounds`, enter wrap-up mode (`wrapup_left = wrapup_limit`) and inject a wrap-up context notice.
  - Keep `tools` intact during `wrapup_left > 0` (preserving prompt cache) and omit `tools` only on `wrapup_left == 0` so the final turn is guaranteed to return text.
  - If `AI_WRAPUP_ROUNDS == 0`, omit `tools` immediately on `round == tool_rounds`.
- **Optional trace log:** Emit a concise diagnostic line (e.g., `[auto-steer: round %d/%d, 0 patches landed]`) when a checkpoint fires.

## Reference C11 Loop Logic

```c
int tool_rounds  = cfg_int("AI_TOOL_ROUNDS", 128);
int wrapup_limit = cfg_int("AI_WRAPUP_ROUNDS", 16);

int nudge1 = (tool_rounds > 8) ? (tool_rounds / 8) : 0;
int nudge2 = (tool_rounds > 8) ? (tool_rounds / 4) : 0;
int nudge3 = (tool_rounds > 8) ? ((tool_rounds * 3) / 8) : 0;

int patches_landed = 0;
int wrapup_left    = -1;
bool nudged_1      = false;
bool nudged_2      = false;
bool nudged_3      = false;

for (int round = 0; ; round++) {
    if (wrapup_left < 0) {
        if (tool_rounds > 0 && round >= tool_rounds) {
            wrapup_left = wrapup_limit;
            msg_append_context("Tool round budget reached. Wrap up now and "
                               "return your final response.");
        } else if (patches_landed == 0) {
            char msg[256];
            if (nudge3 > 0 && round == nudge3 && !nudged_3) {
                nudged_3 = true;
                snprintf(msg, sizeof(msg),
                         "%d rounds elapsed with zero edits landed. Either "
                         "apply a concrete patch immediately or stop and "
                         "explain why you cannot proceed (or answer directly "
                         "if read-only). No further edit warnings until the "
                         "round limit.",
                         round);
                msg_append_context(msg);
            } else if (nudge2 > 0 && round == nudge2 && !nudged_2) {
                nudged_2 = true;
                snprintf(msg, sizeof(msg),
                         "%d rounds used with no edits yet; stop redundant "
                         "searches and begin writing changes or state "
                         "blockers (or answer directly if read-only).",
                         round);
                msg_append_context(msg);
            } else if (nudge1 > 0 && round == nudge1 && !nudged_1) {
                nudged_1 = true;
                snprintf(msg, sizeof(msg),
                         "%d rounds used with no edits yet; apply your first "
                         "edit once ready, or answer directly if read-only.",
                         round);
                msg_append_context(msg);
            }
        }
    }

    bool include_tools = (wrapup_left != 0);

    /* ... execute model turn(include_tools); break if no tool_calls ... */

    if (wrapup_left == 0)
        break;
    if (wrapup_left > 0)
        wrapup_left--;
}
```

## Verification
- Compile cleanly with `-std=c11 -Wall -Wextra -Werror` and zero external dependencies.
- Add mock-server tests in `.agents/skills/ai-agent-test` verifying:
  1. Nudges inject at `16`, `32`, and `48` (at default `128`) when `patches_landed == 0`, and no further edit nudges fire between `49` and `127`.
  2. Landing a `write_file` or `search_replace` at round `10` suppresses all three checkpoints (`16`, `32`, `48`).
  3. Reaching `AI_TOOL_ROUNDS` enters `AI_WRAPUP_ROUNDS` and strips `tools` on the final wrap-up turn.
