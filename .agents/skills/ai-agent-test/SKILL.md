---
name: ai-agent-test
description: Build, test, and validate the local zero-dependency static AI agent under tools/ai/agent. Use for changes to ai.c, the Makefile or build script, agent behavior, static musl artifacts, endpoint integration, or the bundled Python tests.
---

# AI Agent Testing

## Overview

Validate the local `tools/ai/agent/ai` binary while preserving the project's
zero-runtime-dependency and human-steering design.

## Commit Convention

Use the `AI: ` prefix for AI agent commit subjects, for example:
`AI: add local static AI agent`.

## Workflow

1. Keep implementation and generated output inside `tools/ai/agent` unless the
   user explicitly asks for integration elsewhere.
2. Build the release artifact with the publish build:

   ```sh
   ./tools/ai/agent/build.sh -p
   ```

   The publish build compiles a stripped, statically linked musl binary in
   the `zhoujd/alpine` Docker image (override with `MUSL_IMG`) and needs
   Docker; run it from the repository root. `build.sh -r` is the
   local-toolchain fallback when Docker is unavailable, not the release
   path.

3. Run the complete agent suite:

   ```sh
   make -C tools/ai/agent test
   ```

4. Confirm the binary is static and hardened:

   ```sh
   file tools/ai/agent/ai
   readelf -lW tools/ai/agent/ai | grep -E 'GNU_STACK|GNU_RELRO'
   ```

   Expect `statically linked`, a non-executable stack (`RW`, not `RWE`), and
   `GNU_RELRO`.

5. Check whitespace before reporting results:

   ```sh
   git diff --check
   ```

6. After committing source changes, refresh the tracked binary: rerun
   `./tools/ai/agent/build.sh -p`, copy `tools/ai/agent/ai` over
   `libexec/ai/ai`, and commit it as `Update libexec/ai/ai`. Never commit
   `tools/ai/agent/ai` itself. The order matters: `version.h` embeds the
   build date and short git revision of HEAD at build time, so a publish
   binary built before the source commit stamps the previous commit. The
   rerun after the commit is mandatory even if a publish binary from
   pre-commit testing already exists; confirm the stamp with
   `libexec/ai/ai --version`.

## Debug Build

Build an unstripped binary when a failure needs stepping through under gdb:

```sh
./tools/ai/agent/build.sh -b
```

`build.sh -b` (or `build`) passes `DEBUG=yes` to make;
`make -C tools/ai/agent DEBUG=yes ai` is the direct equivalent. `DEBUG=yes`
swaps `-Os` for `-g -O0` and drops the link-time strip while keeping the
static link and the hardening flags, so gdb sees symbols on the same shape of
binary the publish build ships. Modules compile to objects and the makefile
records the flags in `.build-flags`, so toggling `DEBUG` or changing any flag
rebuilds every object; `make test DEBUG=yes` runs the suite against the debug
binary. The debug build is a local aid only — publish and validate the
release build.

## Environment and Endpoint Checks

- Use `AI_API_URL`, `AI_API_KEY`, and `AI_MODEL` from the environment.
- Never write API keys, endpoint credentials, or command output from a live
  session into repository files.
- The default URL is HTTP-only and intended for a local gateway or trusted
  loopback proxy; do not add a TLS dependency.
- If supplied a live endpoint, run only a minimal non-destructive smoke test
  and avoid logging authorization headers or the API key.

## Guardrails

- The binary and source must remain dependency-free C11 with embedded JSON.
- Never introduce GPL, AGPL, or copyleft code/libraries (including static
  LGPL linking or copy-pasted GPL snippets) into `tools/ai/agent/`.
- When testing or auditing builds in `tools/ai/agent/`, verify that any
  linked libraries or vendored headers use permissive licenses only
  (MIT, BSD, Apache-2.0, ISC, Zlib).
- Function-call arguments must be a JSON string, not a JSON object.
- Preserve human intervention modes: allow, edit, steer, refuse, and quit.
- Preserve `--full-access` post-command steering before the next model request.
- Keep malformed tool-call arguments visible to both the user and model.
- Do not commit the generated `ai` binary.
