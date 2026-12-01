# fisk
Fisk, a nice distributed compile system

If you get:

  Could NOT find OpenSSL, try to set the path to OpenSSL root folder in the

On mac.

Install openssl with brew and do:

OPENSSL_ROOT_DIR=/usr/local//Cellar/openssl/1.0.2o_1/ cmake ...

## Static analysis

fiskc distributes `clang --analyze` jobs like compiles. The builder analyzes
the preprocessed translation unit and fiskc maps the locations in the report
back to the real files, so plist, plist-multi-file and sarif reports (and the
warnings printed on stderr) come out as a local run would produce them.

A few kinds of analysis need files a builder does not have and run locally:
html reports (`--analyzer-output html`, `plist-html`, `sarif-html`), cross-TU
analysis (`ctu-dir=`) and API models (`model-path=`). `--analyze` with a
compiler other than clang also runs locally.

One difference from a local run: with plain `plist` output clang drops reports
whose path crosses files. Remotely the whole translation unit is one file, so
those reports are kept. Use `plist-multi-file` to get them locally too.

To analyze a whole project, `bin/fisk-analyze` runs every entry in a
compilation database through fiskc in parallel:

    bin/fisk-analyze -p build -j 64 -o reports --format sarif

Entries built with gcc are analyzed with clang (`--clang`/`--clang++`). Extra
analyzer arguments go after `--`, for instance
`-- -Xanalyzer -analyzer-checker=alpha.core`. Use `-n` to print the commands
without running them.

scan-build is not supported: it runs `clang -cc1` itself, which fiskc does not
distribute.
