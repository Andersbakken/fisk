#ifndef CPPCHECK_H
#define CPPCHECK_H

#include "Client.h"
#include <string>
#include <vector>

struct CompilerArgs;

// Distributed cppcheck.
//
// fiskc --fisk-compiler=<compiler> <compile command> --fisk-cppcheck <cppcheck> <args>
//
// preprocesses the translation unit with the compile command, exactly as for a
// compile, and runs cppcheck on the result instead of compiling it. Remotely
// that happens in a cppcheck environment, which is made, uploaded and handed
// out to builders like a compiler's.
//
// The translation unit is preprocessed with -E -fdirectives-only -C: the
// compiler resolves the includes and the conditionals, so cppcheck analyzes
// the configuration that is compiled, but leaves the macros for cppcheck to
// expand, as when it reads the sources. Comments stay, inline suppressions
// included. The code in system headers is taken out again, since cppcheck
// models the standard library through its cfg files and tends to choke on the
// real one; their macro definitions stay.
//
// cppcheck runs from a directory holding the translation unit and copies of
// any files it reads, under names of our choosing, with every path relative. That
// is the same whether it runs on a builder or here, so a job falling back to
// running locally gives the same answer. Only the name cppcheck knows the
// translation unit by is ours, and that is turned back into the source file in
// whatever cppcheck prints or writes.
namespace Cppcheck {
// Where cppcheck lives in its environment, whatever it is called here.
extern const char *const BuilderPath;

struct File
{
    // The file's name in the job directory.
    std::string jobName;
    // The file as named on our command line, relative to our working directory.
    std::string path;
    // Inputs only: read up front, so the cache key and the job use the same bytes.
    std::string contents;
    // An output that is a file of --cppcheck-build-dir.
    bool buildDir { false };
};

// Identifies cppcheck and checks its arguments. Fails for a cppcheck that
// cannot be found or run and for arguments fiskc cannot honour; there is no
// falling back to anything then. Everything else here needs this first.
bool init(std::string *error);

// The cppcheck environment: hash is what the scheduler and builders know it by.
const Client::CompilerInfo &compilerInfo();
// The cppcheck binary here, symlinks resolved.
const std::string &path();

// Completes cppcheck's command line from the compile command: the translation
// unit, and the language and standard unless cppcheck was given them.
bool prepareJob(const CompilerArgs &compilerArgs, std::string *error);
bool jobPrepared();
// cppcheck's arguments in the job directory, translation unit last. Complete
// only once the translation unit is preprocessed: its file suppressions are
// among them.
std::vector<std::string> jobArguments();
// What the translation unit is called in the job directory.
const std::string &translationUnit();
const std::vector<File> &inputs();
// What a builder's output file is called here, or null for one nobody asked for.
// With --cppcheck-build-dir, any file cppcheck wrote that is not otherwise
// accounted for belongs in the build directory: the job runs with the job
// directory as its build directory, so the files come back as outputs.
const File *output(const std::string &jobName);

// Feeds the job into the object cache key.
void sha1Update();

// Makes the translation unit cppcheck gets out of the compiler's output with
// -fdirectives-only: the includes and conditionals resolved, the macros not
// expanded. Normalizes the line markers to #line, which every cppcheck version
// understands. Of system headers and the compiler's own definitions it keeps
// only the #define and #undef lines unless told otherwise, so cppcheck has
// every macro but models the standard library through its cfg files; those of
// the macros it models itself, NULL, assert, va_start and friends, are left
// out altogether. With --inline-suppr it also takes out the
// cppcheck-suppress-file comments, which cppcheck cannot honour once the
// headers are inlined, and turns them into arguments.
std::vector<unsigned char> filterPreprocessed(const std::vector<unsigned char> &data, bool dropSystemHeaders);

// Replaces the translation unit's name in cppcheck's output with the source file.
std::string rewrite(const std::string &text);

// Applies rewrite() to the output files a builder sent, and points the build
// directory's files.txt at the source file.
bool finishOutputs(std::string *error);

std::string prepareEnvironmentForUpload(std::string *directory);

// Runs the job here and exits with cppcheck's exit code.
[[noreturn]] void runLocal(const std::string &reason);
} // namespace Cppcheck

#endif /* CPPCHECK_H */
