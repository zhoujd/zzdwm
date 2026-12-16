# Building

Building, testing, publishing, and installing the agent.

`build.sh build` (or `-b`) builds an unstripped debug binary for gdb:

```sh
tools/ai/agent/build.sh -b
```

Build the release agent and optional ncurses TUI with:

```sh
make -C tools/ai/agent ai
```

`build.sh -b` passes `DEBUG=yes` to make (`make -C tools/ai/agent DEBUG=yes ai`
is the direct equivalent), which swaps `-Os` for `-g -O0` and drops the
link-time strip while keeping the static link and the hardening flags, so the
debugged binary has the same shape as the shipped one. Modules compile to
objects, and the makefile records the build flags in `.build-flags`; toggling
`DEBUG` (or changing any flag) rebuilds every object instead of mixing
compilations.

Linking against glibc with `-static` makes `ld` warn that `getaddrinfo` needs
the linking glibc's NSS shared libraries at runtime. The makefile adds
`-Wl,-w` on static links only, so that known and accepted caveat stays out of
otherwise-clean build output; the Alpine musl publish builds raise no such
note.

Run the integration and binary checks with:

```sh
make -C tools/ai/agent test
```

The suite is long and mostly waits: expect roughly twenty to twenty-five
minutes for the full run, with a `[progress]` line every tenth of the way —
visible progress is the sign of a healthy run, so watch the counter rather
than CPU time before calling one slow. Prefer this makefile target over
invoking `python3 -m unittest` directly (the harness relies on its working
directory), and give the run a plain log file rather than a pipe like
`| tail`, which hides the progress lines until exit.

`build.sh test` (or `make test-ai`) runs the session-replay suite, kept out
of `make test` because it compiles patched files with `cc`.

`make test` also builds and runs `test-execpath`, a C harness for
`execpath.c`, the resolver that points a running TUI at its sibling
backend. `/proc/self/exe` cannot be aimed at a chosen target from
outside the process, so the truncation and bounds edges run there
rather than in the Python suite, which covers the deep-directory
end-to-end case instead.

The release build uses the local toolchain: it links `ai` statically when
`cc` can link `ncursesw` that way, and otherwise falls back to a dynamically
linked binary with a note. Each model request runs in a joined worker thread
while the main thread collects live steering; cancellation is coordinated
through one bounded polling loop.

Publish stripped, statically linked `ai` executables built in
the `zhoujd/alpine` Docker image with:

```sh
tools/ai/agent/build.sh publish
```

Override the image with `MUSL_IMG`. `build.sh` also accepts `build` (the
debug build), `release`, `install`, `test`, and `clean`; a bare
`build.sh` prints that list.

Install `ai` into `/usr/local/bin` by default, or another directory with
`DEST`:

```sh
make -C tools/ai/agent install
make -C tools/ai/agent install DEST="$HOME/.local/bin"
```

`ai --version` reports the program version, build date, and short Git commit ID.
