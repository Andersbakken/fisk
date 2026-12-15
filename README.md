# fisk
Fisk, a nice distributed compile system

If you get:

  Could NOT find OpenSSL, try to set the path to OpenSSL root folder in the

On mac.

Install openssl with brew and do:

OPENSSL_ROOT_DIR=/usr/local//Cellar/openssl/1.0.2o_1/ cmake ...

## cppcheck

fiskc distributes cppcheck like it distributes compiles. Give it the compile
command for a translation unit, then `--fisk-cppcheck` and the cppcheck command
line:

    fiskc --fisk-compiler=clang++ -DFOO -Iinclude -std=c++17 -c src/foo.cpp \
        --fisk-cppcheck /path/to/cppcheck --enable=all --inline-suppr --xml --output-file=foo.xml

`--fisk-cppcheck` must come last; everything after it is cppcheck's. fiskc
preprocesses the file with the compile command, like a compile but with
`-E -fdirectives-only -C`, and sends the result to a builder that runs cppcheck on it. No object
or dependency file is written. cppcheck gets an environment of its own,
holding the binary, the shared libraries it needs, its `cfg/` and
`platforms/` files and `cppcheck.cfg`; fiskc packs and uploads it the first time
the scheduler does not have it, as it does for compilers. Two cppchecks share an
environment only if the binary, the cfg and platform files and `cppcheck.cfg`
are all identical.

The compiler resolves the includes and the conditionals, so cppcheck analyzes
the code the build actually compiles, with the compile command's `-D` and `-I`
and the compiler's predefined macros. It leaves the macros unexpanded:
cppcheck expands them itself, as when it reads the sources, and so knows
which code came from a macro, which several of its checks go by. Comments are
kept, so inline suppressions work. The code from system headers (`-isystem`,
the sysroot, the compiler's own) is left out, since cppcheck models the
standard library with its cfg files and often cannot parse the real one, but
their macro definitions stay, so a project's use of `O_RDONLY` or a vendor
macro expands as it does for the compiler. The few macros cppcheck models
itself (`NULL`, `assert`, `va_start` and friends, `offsetof`, C's `bool`,
`true` and `false`) are left undefined for it to recognize.
`--fisk-cppcheck-system-headers` keeps the system headers' code as well. The compile command's dependency options are ignored, so a
cppcheck job does not overwrite the build's dependency files;
`--fisk-cppcheck-depfile=<file>` has the preprocessor write one for the
translation unit there instead, for a build system that reruns the analysis
when a header changes. With every header inlined into one file, cppcheck would reject a
`cppcheck-suppress-file` comment in any of them as not at the top of its file,
so with `--inline-suppr` fiskc turns those into the equivalent
`--suppress=<id>:<file>`.

Locations in the results point at the real files. cppcheck runs in a
directory holding the translation unit and copies of the files it reads, and
fiskc renames the translation unit back to the source file in whatever cppcheck
prints or writes. When a job runs locally (fisk disabled, no builder, a local
slot) fiskc does exactly the same here, so local and remote runs produce the
same results, and results are cached in the object cache like objects are.

cppcheck's arguments are handled like this:

- Files cppcheck reads are sent along: `--suppressions-list=`,
  `--suppress-xml=`, `--exitcode-suppressions=`, `--rule-file=`, and
  `--library=` / `--platform=` when they name a file rather than one that comes
  with cppcheck.
- Files it writes come back: `--output-file=` and `--checkers-report=`.
- `--cppcheck-build-dir=` gets this run's results: the job runs with a build
  directory of its own, which starts out empty, and its files are written into
  the given one under the names cppcheck would give them, with `files.txt`
  pointing at the source file and the analyzer file listing the project
  headers, as cppcheck's own would, so that a later run reusing it reads their
  inline suppressions. Nothing in the directory is reused. The analyzer file is the translation unit's as preprocessed, so its hash never
  matches a cppcheck run on the sources; a later run over the sources that is
  to reuse it needs to skip that check (NRDP's cppcheck has
  `--trust-build-dir` for this).
- Its preprocessor options (`-D`, `-U`, `-I`, `--include=`, `--includes-file=`,
  `--config-exclude=`, `--config-excludes-file=`) are dropped: there is nothing
  left for them to act on. Put defines in the compile command instead. `-i`,
  `-j` and `-l` are dropped too.
- `--language=` and `--std=` default to what the compile command says.
- Options that need more than one translation unit or files a builder does not
  have are refused: source files, `--project=`, `--file-list=`,
  `--file-filter=`, `--plist-output=`, `--dump`, `--addon=`, `--clang` and
  bare `--relative-paths`.

Some differences from running cppcheck on the sources:

- Each translation unit is analyzed on its own, so there is no whole program
  analysis (`unusedFunction` across files, CTU checks) unless something runs it
  over the `--cppcheck-build-dir` results afterwards.
- cppcheck knows the values of the system headers' macros, which it does not
  when it reads the sources without them, and so sees a little more:
  `switch (CONSTANT) { case SCHED_FIFO: ... }` can be reported as an
  unreachable case, for instance.
- cppcheck quotes the source line of a finding from disk, which a builder does
  not have, so in text output that line is empty for remote runs. Use `--xml`,
  or a `--template` without `{code}`.
- Only results with exit code 0 are cached, as for compiles. With
  `--error-exitcode` anything with findings is analyzed again every time.

To analyze a whole project, `bin/fisk-cppcheck` runs every entry in a
compilation database through fiskc in parallel and merges the reports into one
xml file, with findings in headers reported once:

    bin/fisk-cppcheck -p build -j 64 -o reports -- --enable=all --inline-suppr

Findings are printed as they come in, each once; `--show` picks which
(`error`, the default, `warning`, `all` or `none`). All of them are in the
report. `--cppcheck` picks the cppcheck, `-D` defines a macro for preprocessing
and `-n` prints the commands without running them. `--filter` and `--exclude`
pick files by regex. Interrupting it merges the
reports of the files done so far.
