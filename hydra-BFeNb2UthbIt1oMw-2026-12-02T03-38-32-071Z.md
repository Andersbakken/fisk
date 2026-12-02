# Please investigate what it would take to allow clang-analyze and cppcheck to be

- **Session:** `BFeNb2UthbIt1oMw` (lineage `hydra_lineage_96Uolzbn7CFdd7XN`)
- **Agent:** pi-acp · model: ncp-anthropic/claude-opus-5-5 · mode: medium
- **Cwd:** /home/abakken/dev/fisk2
- **Exported:** 2026-12-02T03:38:32.067Z from t (hydra 0.1.222)
- **Usage:** 220,163 / 1,000,000 tokens

pi v1.5.0
---

## Skills
- /home/abakken/.agents/skills/xp-test-context/SKILL.md
- /home/abakken/.agents/skills/xp-results/SKILL.md
- /home/abakken/.agents/skills/xp-gateway-query/SKILL.md
- /home/abakken/.agents/skills/xp/SKILL.md
- /home/abakken/.agents/skills/rtags-rc/SKILL.md
- /home/abakken/.agents/skills/programs-metric-results/SKILL.md
- /home/abakken/.agents/skills/opencode-session-export/SKILL.md
- /home/abakken/.agents/skills/nrdp-cpp-context/SKILL.md
- /home/abakken/.agents/skills/nrdp-build-pvmeta-api/SKILL.md
- /home/abakken/.agents/skills/nrdp-build-prod-query/SKILL.md
- /home/abakken/.agents/skills/nrdp-ayuda/SKILL.md
- /home/abakken/.agents/skills/netflix-titus-api/SKILL.md
- /home/abakken/.agents/skills/netflix-spinnaker-api/SKILL.md
- /home/abakken/.agents/skills/netflix-sourcegraph-api/SKILL.md
- /home/abakken/.agents/skills/netflix-jira-api/SKILL.md
- /home/abakken/.agents/skills/netflix-jenkins-api/SKILL.md
- /home/abakken/.agents/skills/netflix-iceberg-bdp-query/SKILL.md
- /home/abakken/.agents/skills/netflix-github-api/SKILL.md
- /home/abakken/.agents/skills/netflix-elasticsearch-api/SKILL.md
- /home/abakken/.agents/skills/netflix-dta-test-service-api/SKILL.md
- /home/abakken/.agents/skills/netflix-dta-runner-api/SKILL.md
- /home/abakken/.agents/skills/netflix-dta-infra-logs/SKILL.md
- /home/abakken/.agents/skills/netflix-dta-file-service-api/SKILL.md
- /home/abakken/.agents/skills/netflix-dta-diff-service-api/SKILL.md
- /home/abakken/.agents/skills/netflix-dta-device-service-api/SKILL.md
- /home/abakken/.agents/skills/netflix-dta-build-service/SKILL.md
- /home/abakken/.agents/skills/netflix-core-tools-api/SKILL.md
- /home/abakken/.agents/skills/netflix-atlas-api/SKILL.md
- /home/abakken/.agents/skills/netflix-argus-api/SKILL.md
- /home/abakken/.agents/skills/hydra-acp-message/SKILL.md
- /home/abakken/.agents/skills/hydra-acp-blame/SKILL.md
- /home/abakken/.agents/skills/clangd-compile-commands/SKILL.md
- /home/abakken/.agents/skills/access/SKILL.md
- /home/abakken/.agents/skills/GitHub Enterprise/SKILL.md

---
New version available: v1.7.0 (installed v1.5.0). Run: `npm i -g @earendil-works/pi-coding-agent`

---

**Please investigate what it would take to allow clang-analyze and cppcheck to be used with fisk? E.g. distribute the jobs like a normal compile. **

Now main.cpp, the core flow.Now the builder side: how commands are executed and outputs collected.Let me verify some key assumptions empirically with local clang/cppcheck.Key finding: plist output uses physical buffer locations, not `#line` markers. Let me check the other output formats and cppcheck behavior.I looked through the code and tested the main assumptions with clang 18 and cppcheck 2.13 (scratch files are in `/tmp/fa`). I didn't change anything in the repo.

**Short answer:** clang's analyzer (`clang --analyze`) can be distributed with moderate work. cppcheck can't use the way fisk currently ships jobs, so it needs a new job type and its own builder environment.

## How fisk ships a job today
1. The client preprocesses locally with `-E -frewrite-includes` (or `-fdirectives-only` for gcc) (`CompilerArgs::preprocessCommandLine`).
2. It sends that output and the command line to a builder. The builder runs the compiler inside a chroot holding a packaged copy of the client's compiler (`builder/VM_runtime/Compile.ts`).
3. The builder returns whatever files appeared in the job directory, and the client writes them out.
4. Anything `CompilerArgs::create` doesn't understand runs locally. Right now that includes every `--analyze` invocation, because there's no `-c` and it falls into `Local_Link`.

## Clang static analyzer

**What already works:**
- The clang binary already shipped to builders contains the analyzer, so packaging, fingerprinting and scheduling need no changes.
- The object cache key hashes every unrecognised argument, so `--analyze` jobs get their own cache entries automatically.
- The response watchdog resets on each heartbeat, so long analyses won't time out.
- Analyzing the preprocessed output finds the same bugs as analyzing the source directly. The text warnings on stderr point at the right file and line, and the issue hash for the matching report was identical.

**Problems I hit:**
1. **The machine-readable reports point at the wrong place.** The plist and sarif reports give positions in the single preprocessed buffer instead of the original files. In the test, line 8433 of `t.c` was reported instead of line 6 of `inc/h.h`. Sarif also contains the builder's absolute path (`file:///tmp/fa/remote/t.c`). Code that relies on `#ifdef __clang_analyzer__` is a further catch:
   - `-E` doesn't define `__clang_analyzer__` (`--analyze` does), so preprocessing would pick different includes under that `#ifdef`.
   - **Fix:** pass `-D__clang_analyzer__` when preprocessing.
2. **The tools people usually use don't call clang in a form fiskc can handle:**
   - `scan-build`/`ccc-analyzer` runs `clang -###` and then calls `clang -cc1` directly. fiskc won't take `-cc1` command lines, so only the normal compile half would be distributed there.
   - CodeChecker and `run-clang-tidy`-style scripts build `clang --analyze ... -o x.plist` command lines, which can be pointed at fiskc.

**Changes needed:**
- **`src/client/CompilerArgs.cpp`:**
  - Add an "analyze" flag that stands in for `-c`; when there's no `-o`, default the output to `<base>.plist`.
  - Parse `--analyzer-output <fmt>` / `--analyzer-output=` and leave the analyzer options out of the preprocessing command.
  - Run locally when the output is HTML (it renders source and writes a directory), for cross-TU analysis, for analyzer config options that name files (e.g. `model-path=`), and for non-clang compilers.
- **Preprocessing:** add `-D__clang_analyzer__` for analyze jobs.
- **`src/builder/VM_runtime/Compile.ts`:** default the output to `.plist` instead of `.o`. Probably skip the `-fdebug-prefix-map` it adds, since it does nothing for analysis and may cause unused-argument warnings.
- **Client-side location fix-up:**
  - Before the preprocessed data is cleared after upload, build a map from buffer line to (file, line) using the `# N "file"` markers.
  - When the plist/sarif comes back, rewrite its `line`/`file` entries and the `files` list, and the `ExecutedLines` section. Strip the builder path from sarif URIs.
  - Doing this on the client means the cache keeps the path-independent version.
- **A driver script** (e.g. `fisk-analyze`) that reads `compile_commands.json`, turns each `-c` entry into a `fiskc --analyze --analyzer-output plist -o out/N.plist ...` command, and runs N of them in parallel.

**Estimate:** a few days. Most of the risk is in the plist/sarif rewriting.

Side note: gcc's `-fanalyzer` is just a compile flag next to `-c`, so it may already distribute today. I haven't tested it, and its sarif-file output would need checking.

## cppcheck

**The current way of shipping jobs doesn't work for cppcheck:**
- On the rewrite-includes output, cppcheck reported the uninitialised variable at line 12 instead of 8.
- It also hit the `toomanyconfigs` limit, because the system headers' `#ifdef`s are now inside the file.
- On plain `-E` output it reported line 1319 and only checks one configuration. By default cppcheck explores up to 12 `#ifdef` combinations itself.

**What it would take:**
1. **A new "source bundle" job type.** Upload the source file plus the user headers it needs, keeping their directory layout so paths in reports stay correct. Ideally the builder caches files by content hash.
   - Working out the header list is harder than for a compiler: cppcheck may open headers from `#ifdef` branches that a normal compile never takes, so a `-M` dependency list isn't enough.
   - This same mechanism would also fix the clang problems properly, including HTML reports.
2. **A new kind of builder environment:**
   - Package the cppcheck binary, its libraries and its `cfg/` and `platforms/` files.
   - Identify the environment by `cppcheck --version` plus a hash of the config files.
   - Today `VM.ts` rejects anything that isn't clang or gcc, the daemon only knows how to fingerprint compilers, and `create-fisk-env` only packages compilers.
3. **cppcheck command-line parsing in fiskc.** Run locally for `--addon` (needs python), `--project`, and options that name extra files (`--suppressions-list`, `--file-list`).
4. **A builder-side job runner** separate from `Compile.ts`, with outputs from `--xml` / `--output-file`.
5. **Whole-program checks are lost.** Per-file jobs drop the unusedFunction and cross-TU checks unless the `--cppcheck-build-dir` files are sent back and a final pass runs locally, and I'm not sure that final pass works.

**Estimate:** weeks, not days. cppcheck's own `-j` with `--project=compile_commands.json` may be good enough unless the codebase is very large.

## Suggested order
1. Add `--analyze` support with the location fix-up and the `fisk-analyze` driver.
2. Only if cppcheck (or correct HTML reports) is really wanted, build the source-bundle job type and the cppcheck environment.

---

**Please start on the work. Make a commit per distinct change.**

Now let me implement. Commit 1: client argument parsing.Edit the header:Commit 2: builder side.Commit 3: client-side report location rewriting. Let me look at `Preprocessed.h` and the CMake source list.Now wire into CMake, Preprocessed, and main.Ad hoc verification harness against real clang output:plist-multi-file is byte-identical to a local run. Compare sarif semantically:Now a bigger real-world check, using a fisk C++ source with system headers:No findings there; build a C++ test with findings in headers, macros and templates:Semantically identical (clang's ExecutedLines key order is arbitrary). Format and commit:Commit 4: a `compile_commands.json` driver.Now an end-to-end test. Builders chroot, so check whether I can run a private stack:No sudo, so no private builder. I'll test the builder's `Compile` class directly (it only chroots in `VM_runtime`):Builder side is good. Now the client: run a private daemon (no root needed) and exercise fiskc's parse/preprocess path:The cluster needed this machine's clang environment uploaded first (normal fisk behavior); retry:As expected: the deployed builders predate commit 2 and choke on `--analyzer-output`'s value, and fiskc falls back cleanly. Retry with the default format, which old builders handle:Commit the driver first:Both formats now run remotely even on the deployed builders. Commit, then run `fisk-analyze` over part of fisk itself:One field differs. Let me look at it:Identical now. Commit:Now a broader check: every `src/client` file, remote through the cluster vs. local clang, report-by-report:Clang emits `endLine: 0` for invalid range ends; I must leave those alone. Fix both issues:Re-run the full comparison, now requiring byte-identical plists (only `clang_version` excluded):SARIF artifact order in clang comes from a hash map, so byte equality isn't achievable there; I'll compare SARIF semantically (resolving indices to URIs). The plist diff is real, let me look:Clang's SARIF uses the file's real path and a different set of unescaped characters (`+` etc.). Match both: realpath on the client (the files are there) and clang's character set:Analyzer event messages embed raw buffer line numbers ("Execution continues on line N"). Let me find all such message templates in this clang:Debug logging went to stderr too; otherwise identical. Re-run the full `src/client` comparison of reports, plus stderr, without debug logging:The two C entries weren't run locally due to my sed (only `clang++` replaced). Redo those:All 16 TUs now match: plists byte-identical, sarif semantically identical, and stderr identical for all 32 runs. Quick check of a "declared on line N" message in a header:Confirmed remote (builder said line 6069, now 4). I'll split this into two commits: report-fidelity fixes, then message line numbers.Last: document it in the README.Final sanity checks: `-Xanalyzer` passthrough and that ordinary compiles are unaffected:I've implemented distributed `clang --analyze` in 9 commits. Analysis jobs now go to builders like compiles, and the reports come back as if run locally. I haven't started on cppcheck; as the investigation found, it needs a new kind of job and is a much bigger project.

## Commits
| Commit | Change |
|---|---|
| `b0b9500` | fiskc treats `--analyze` like `-c` and sends it remote. HTML report formats, cross-file analysis (`ctu-dir=`), API models (`model-path=`) and non-clang compilers run locally. |
| `0a3a0e9` | Builder: names the default output `.plist` and no longer mistakes the `--analyzer-output` value for a source file. |
| `b9ae766` | New `src/client/AnalyzerReport.{h,cpp}`: rewrites plist/sarif locations back to the real files and lines. If the rewrite fails, the job reruns locally. |
| `7d21b22` | `bin/fisk-analyze`: runs every entry in `compile_commands.json` through fiskc in parallel. |
| `bc27d04` | Sends `--analyzer-output X` to builders as `-Xclang -analyzer-output=X`, so the builders already deployed handle it. |
| `9235bf6` | Recomputes `issue_hash_function_offset`, which was off by one when a line marker fell inside a function. |
| `436a836` | Ordering, file-path and edge-case fixes so plist output is byte-identical to a local run. |
| `a7fd71a` | Fixes line numbers quoted inside messages ("Execution continues on line N", "declared on line N"), in the reports and on stderr. |
| `f25d568` | README section. |

## Testing
- There's no test suite in the repo. I checked with throwaway scripts in `/tmp/fa`.
- **Against the real cluster (`t.local`):**
  - I ran a private daemon (`/tmp/fa/fisk.sock`, now stopped).
  - The first job uploaded this machine's clang 18 environment to the scheduler; that's normal fisk behaviour.
  - I compared all 16 `src/client` files analyzed remotely with local clang runs:
    - plist is byte-identical (only `clang_version` differs).
    - sarif is identical except artifact order and indices, which clang takes from a hash map, so they can't match.
    - Warnings on stderr are identical in all 32 runs.
- **Builder change:** the deployed builders don't have it yet, so I tested `Compile.ts` directly, without the chroot. I don't have sudo, so I couldn't run a private builder.
- Ordinary `-c` compiles still go remote and produce normal object files.

## Things to know
- **Plain `plist` keeps more reports.** Locally, clang drops reports whose path crosses files in this format. Remotely the whole translation unit is one file, so those reports are kept. `plist-multi-file` matches exactly. This is in the README.
- **scan-build isn't covered.** It calls `clang -cc1` directly, which fiskc can't distribute. Use `fisk-analyze`, or a tool like CodeChecker pointed at fiskc.
- **Message fixing is pattern-based.** It rewrites any "on/at/to line N" in messages. That matches every such message in clang 18, but a future clang message with a real line number in that form would be rewritten wrongly.
- **Unrelated:** clang 18 itself repeats "returned to caller" in the compound-literal warning.
