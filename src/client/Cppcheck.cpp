#include "Cppcheck.h"
#include "CompilerArgs.h"
#include "Config.h"
#include "Log.h"
#include "Preprocessed.h"
#include <algorithm>
#include <climits>
#include <dirent.h>
#include <initializer_list>
#include <map>
#include <process.hpp>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

const char *const Cppcheck::BuilderPath = "/usr/bin/cppcheck";

// Bump to stop sharing environments with cppchecks fingerprinted differently.
static constexpr int FingerprintVersion = 1;

namespace {
struct State
{
    std::string path;
    std::string versionOutput;
    Client::CompilerInfo compilerInfo;
    // Local file -> where it goes in the environment, sorted by the latter.
    std::vector<std::pair<std::string, std::string>> dataFiles;

    // cppcheck's own arguments, rewritten for the job directory.
    std::vector<std::string> args;
    bool languageGiven { false };
    bool standardGiven { false };
    bool inlineSuppressions { false };
    std::vector<Cppcheck::File> inputs, outputs;
    // --cppcheck-build-dir, here.
    std::string buildDir;

    bool prepared { false };
    // Everything but the file suppressions and the translation unit.
    std::vector<std::string> jobArgs;
    // The translation unit's cppcheck-suppress-file comments, as --suppress.
    // Found while filtering the preprocessed source, by the preprocessing thread.
    std::vector<std::string> fileSuppressions;
    std::string translationUnit;
    std::string sourceFile;
};

State sState;

bool startsWith(const std::string &str, const char *prefix)
{
    return !strncmp(str.c_str(), prefix, strlen(prefix));
}

std::string baseName(const std::string &path)
{
    std::string ret;
    Client::parsePath(path, &ret, nullptr);
    return ret;
}

std::string dirName(const std::string &path)
{
    const size_t slash = path.rfind('/');
    if (slash == std::string::npos)
        return ".";
    if (!slash)
        return "/";
    return path.substr(0, slash);
}

bool isRegularFile(const std::string &path)
{
    struct stat st;
    return !stat(path.c_str(), &st) && S_ISREG(st.st_mode);
}

bool isDirectory(const std::string &path)
{
    struct stat st;
    return !stat(path.c_str(), &st) && S_ISDIR(st.st_mode);
}

int run(const std::vector<std::string> &argv, const std::string &cwd, std::string *out, std::string *err)
{
    TinyProcessLib::Process proc(
        argv,
        cwd,
        [out](const char *bytes, size_t n) {
        out->append(bytes, n);
    },
        [err](const char *bytes, size_t n) {
        err->append(bytes, n);
    });
    return proc.get_exit_status();
}

std::vector<std::string> lines(const std::string &text)
{
    std::vector<std::string> ret = Client::split(text, "\n");
    for (std::string &line : ret) {
        while (!line.empty() && (line.back() == '\r' || line.back() == ' '))
            line.pop_back();
    }
    return ret;
}

// Every file under dir, as dest/<relative path>, first one in wins.
void addDirectory(const std::string &dir, const std::string &dest, std::map<std::string, std::string> &files)
{
    DIR *d = opendir(dir.c_str());
    if (!d)
        return;
    std::vector<std::string> names;
    while (const dirent *entry = readdir(d)) {
        if (strcmp(entry->d_name, ".") && strcmp(entry->d_name, "..")) {
            names.emplace_back(entry->d_name);
        }
    }
    closedir(d);
    std::sort(names.begin(), names.end());
    for (const std::string &name : names) {
        const std::string path = dir + '/' + name;
        if (isDirectory(path)) {
            addDirectory(path, dest + '/' + name, files);
        } else if (isRegularFile(path)) {
            files.emplace(dest + '/' + name, path);
        }
    }
}

// What cppcheck needs besides its executable: its cfg and platform files and
// its configuration file, if it has one. cppcheck finds them relative to its
// executable and, if it was built with FILESDIR, under that. In the
// environment it only has the former, at /usr/bin, so that is where all of it
// goes, in the order cppcheck looks for it: cfg/ and platforms/ beside the
// executable come first, cppcheck.cfg is taken from wherever it looks first.
std::vector<std::pair<std::string, std::string>> findDataFiles(const std::string &executable, const std::vector<std::string> &lookupDirs)
{
    const std::string exeDir = dirName(executable);
    std::vector<std::string> dataDirs { exeDir };
    for (const std::string &dir : lookupDirs) {
        if (std::find(dataDirs.begin(), dataDirs.end(), dir) == dataDirs.end()) {
            dataDirs.push_back(dir);
        }
    }
    if (lookupDirs.empty()) {
        // Too old to tell us. This is where a make or cmake install puts them.
        dataDirs.push_back(dirName(exeDir) + "/share/cppcheck");
    }

    std::map<std::string, std::string> files;
    for (const std::string &dir : dataDirs) {
        addDirectory(dir + "/cfg", "/usr/bin/cfg", files);
        addDirectory(dir + "/platforms", "/usr/bin/platforms", files);
    }
    for (const std::string &dir : lookupDirs.empty() ? std::vector<std::string> { exeDir } : lookupDirs) {
        const std::string config = dir + "/cppcheck.cfg";
        if (isRegularFile(config)) {
            files.emplace("/usr/bin/cppcheck.cfg", config);
            break;
        }
    }

    std::vector<std::pair<std::string, std::string>> ret;
    for (const auto &file : files) {
        ret.emplace_back(file.second, file.first);
    }
    return ret;
}

bool probe(const std::string &executable, std::string *error)
{
    // --debug-lookup=config makes cppcheck say where it looks for cppcheck.cfg,
    // which are the directories it reads its data from too.
    std::string out, err;
    bool lookup = true;
    int status = run({ executable, "--debug-lookup=config", "--version" }, std::string(), &out, &err);
    if (status) {
        lookup = false;
        out.clear();
        err.clear();
        status = run({ executable, "--version" }, std::string(), &out, &err);
    }
    if (status) {
        *error = Client::format("Failed to run %s --version: %s", executable.c_str(), err.c_str());
        return false;
    }

    std::string version;
    std::vector<std::string> lookupDirs;
    for (const std::string &line : lines(out + '\n' + err)) {
        if (line.empty() || line == "no configuration found") {
            continue;
        }
        if (lookup && startsWith(line, "looking for '")) {
            const std::string suffix = "/cppcheck.cfg'";
            if (line.size() > 13 + suffix.size() && !line.compare(line.size() - suffix.size(), suffix.size(), suffix)) {
                lookupDirs.push_back(line.substr(13, line.size() - 13 - suffix.size()));
            }
            continue;
        }
        // The version comes last.
        version = line;
    }
    if (version.empty()) {
        *error = Client::format("%s --version printed no version", executable.c_str());
        return false;
    }

    sState.path = executable;
    sState.versionOutput = version;
    sState.dataFiles = findDataFiles(executable, lookupDirs);

    // The fingerprint is the bytes: two builds of one cppcheck version, say one
    // with a patch or two, can still report different things, and so can the
    // same cppcheck with different cfg files.
    std::string binary;
    if (!Client::readFile(executable, binary, nullptr, error)) {
        return false;
    }
    std::string blob = Client::format("fisk-cppcheck-fingerprint-v%d", FingerprintVersion);
    auto field = [&blob](const std::string &value) {
        blob.push_back('\0');
        blob += value;
    };
    field(version);
    field("binary");
    field(Client::toHex(Client::sha1(binary)));
    for (const auto &file : sState.dataFiles) {
        std::string contents;
        if (!Client::readFile(file.first, contents, nullptr, error)) {
            return false;
        }
        field(file.second);
        field(Client::toHex(Client::sha1(contents)));
    }

    Client::CompilerInfo &info = sState.compilerInfo;
    info.type = Client::CompilerType::Cppcheck;
    info.hash = Client::toHex(Client::sha1(blob));
    const size_t digit = version.find_first_of("0123456789");
    if (digit != std::string::npos) {
        sscanf(version.c_str() + digit, "%d.%d.%d", &info.version.major, &info.version.minor, &info.version.patch);
    }
    info.input = Client::format("type=cppcheck\nversion=%s\nbinary=%s\ndata-files=%zu",
                                version.c_str(),
                                Client::toHex(Client::sha1(binary)).c_str(),
                                sState.dataFiles.size());
    DEBUG("cppcheck %s is %s (%s), %zu data files", executable.c_str(), info.hash.c_str(), version.c_str(), sState.dataFiles.size());
    return true;
}

// A name the builder accepts for a file in the job directory.
std::string jobFileName(const char *kind, size_t index, const std::string &path)
{
    std::string name = baseName(path);
    for (char &ch : name) {
        if (!isalnum(static_cast<unsigned char>(ch)) && ch != '.' && ch != '_' && ch != '+' && ch != '-') {
            ch = '_';
        }
    }
    if (name.empty() || name[0] == '.') {
        return Client::format("fisk-%s-%zu%s", kind, index, name.c_str());
    }
    return Client::format("fisk-%s-%zu-%s", kind, index, name.c_str());
}

bool addInput(const std::string &path, std::string *jobName, std::string *error)
{
    Cppcheck::File file;
    file.path = path;
    file.jobName = jobFileName("input", sState.inputs.size(), path);
    if (!Client::readFile(path, file.contents, nullptr, error)) {
        return false;
    }
    *jobName = file.jobName;
    sState.inputs.push_back(std::move(file));
    return true;
}

// Unlike an input's, an output's name is not the user's business: it goes into
// cppcheck's command line and so into the cache key, and where the result ends
// up here has no bearing on what it is.
std::string addOutput(const std::string &path)
{
    Cppcheck::File file;
    file.path = path;
    std::string extension = baseName(path);
    const size_t dot = extension.rfind('.');
    extension = dot == std::string::npos ? std::string() : extension.substr(dot);
    file.jobName = jobFileName("output", sState.outputs.size(), extension);
    sState.outputs.push_back(file);
    return file.jobName;
}

// cppcheck's arguments, rewritten for the job directory. What cppcheck reads
// is sent along, what it writes comes back. Its preprocessor options have
// nothing left to act on: the compiler already did the preprocessing, with
// the compile command's -D and -I, which is where any more of those belong.
bool parseArguments(std::string *error)
{
    static const char *const inputOptions[] = { "--suppressions-list=", "--suppress-xml=", "--exitcode-suppressions=", "--rule-file=" };
    static const char *const outputOptions[] = { "--output-file=", "--checkers-report=" };
    static const char *const preprocessorOptions[] = { "--include=", "--includes-file=", "--config-exclude=", "--config-excludes-file=" };
    // Short options whose value may be attached or separate. The preprocessor
    // ones, -i (it picks files, but the compile command did) and -j / -l, which
    // only matter for several files and would otherwise have one job take more
    // than its slot.
    static const char *const droppedShortOptions[] = { "-D", "-U", "-I", "-i", "-j", "-l" };
    // Options that need things a job does not have: other files to analyze,
    // addons and their python, clang.
    static const char *const unsupportedOptions[] = { "--project", "--project-configuration", "--file-list", "--file-filter", "--plist-output", "--dump", "--addon", "--addon-python", "--clang", "-E", "--errorlist", "--doc", "--version", "-h", "--help" };

    const std::vector<std::string> &command = Config::cppcheckCommand;
    for (size_t i = 1; i < command.size(); ++i) {
        const std::string &arg = command[i];
        if (arg.size() < 2 || arg[0] != '-') {
            *error = Client::format("cppcheck analyzes the compile command's source file, don't give it files to analyze: %s", arg.c_str());
            return false;
        }

        const size_t eq = arg.find('=');
        const std::string name = arg.substr(0, eq);
        const std::string value = eq == std::string::npos ? std::string() : arg.substr(eq + 1);
        const std::string key = eq == std::string::npos ? arg : arg.substr(0, eq + 1);

        bool handled = false;
        for (const char *option : unsupportedOptions) {
            if (name == option) {
                *error = Client::format("fiskc can't run cppcheck with %s", arg.c_str());
                return false;
            }
        }
        // Bare, these take the paths of the files given to cppcheck as the base,
        // which is the translation unit's name in the job directory.
        if (arg == "-rp" || arg == "--relative-paths") {
            *error = Client::format("fiskc can't run cppcheck with %s, give it the paths: %s=<paths>", arg.c_str(), arg.c_str());
            return false;
        }

        for (const char *option : droppedShortOptions) {
            if (startsWith(arg, option) && arg[1] != '-') {
                if (arg.size() == 2) {
                    ++i;
                }
                DEBUG("Dropping cppcheck option %s", arg.c_str());
                handled = true;
                break;
            }
        }
        for (const char *option : preprocessorOptions) {
            if (key == option) {
                DEBUG("Dropping cppcheck option %s", arg.c_str());
                handled = true;
            }
        }
        if (handled) {
            continue;
        }

        for (const char *option : inputOptions) {
            if (key == option) {
                std::string jobName;
                if (!addInput(value, &jobName, error)) {
                    return false;
                }
                sState.args.push_back(key + jobName);
                handled = true;
            }
        }
        for (const char *option : outputOptions) {
            if (key == option) {
                sState.args.push_back(key + addOutput(value));
                handled = true;
            }
        }
        if (handled) {
            continue;
        }

        // The job's build directory is the job directory, which starts out
        // empty: there are no earlier results to reuse, only this run's to
        // bring back. The analyzer file is named after the translation unit,
        // as cppcheck would locally, and files.txt points at the source file.
        // Whatever else was in the directory stays, as with cppcheck.
        if (key == "--cppcheck-build-dir=") {
            if (!isDirectory(value)) {
                *error = Client::format("cppcheck build directory %s does not exist", value.c_str());
                return false;
            }
            sState.buildDir = value;
            sState.args.push_back("--cppcheck-build-dir=.");
            continue;
        }

        // A library or platform is either a file, which cppcheck looks for
        // relative to the working directory before anything else, or the name of
        // one that comes with cppcheck and so is in the environment.
        if (key == "--library=" || key == "--platform=") {
            std::string file;
            if (isRegularFile(value)) {
                file = value;
            } else if (key == "--library=" && isRegularFile(value + ".cfg")) {
                file = value + ".cfg";
            }
            if (!file.empty()) {
                std::string jobName;
                if (!addInput(file, &jobName, error)) {
                    return false;
                }
                sState.args.push_back(key + jobName);
                continue;
            }
        }

        if (arg == "-x") {
            if (i + 1 >= command.size()) {
                *error = "cppcheck option -x needs a language";
                return false;
            }
            sState.languageGiven = true;
            sState.args.push_back(arg);
            sState.args.push_back(command[++i]);
            continue;
        }
        if (arg == "--inline-suppr") {
            sState.inlineSuppressions = true;
        }
        if (key == "--language=") {
            sState.languageGiven = true;
        } else if (key == "--std=") {
            sState.standardGiven = true;
        }
        sState.args.push_back(arg);
    }
    return true;
}

// The compiler's -std= as cppcheck spells it. Only standards every cppcheck
// fiskc is likely to meet knows: for newer ones cppcheck's default is its
// latest, which is as close as it gets, where naming one an older cppcheck has
// not heard of would fail the job.
std::string cppcheckStandard(std::string standard)
{
    if (startsWith(standard, "gnu")) {
        standard = "c" + standard.substr(3);
    }
    static const std::pair<const char *, const char *> aliases[] = {
        { "c90", "c89" },
        { "iso9899:1990", "c89" },
        { "c9x", "c99" },
        { "iso9899:1999", "c99" },
        { "c1x", "c11" },
        { "iso9899:2011", "c11" },
        { "c18", "c17" },
        { "iso9899:2017", "c17" },
        { "iso9899:2018", "c17" },
        { "c++98", "c++03" },
        { "c++0x", "c++11" },
        { "c++1y", "c++14" },
        { "c++1z", "c++17" },
        { "c++2a", "c++20" },
    };
    for (const auto &alias : aliases) {
        if (standard == alias.first) {
            standard = alias.second;
            break;
        }
    }
    static const char *const known[] = { "c89", "c99", "c11", "c17", "c++03", "c++11", "c++14", "c++17", "c++20" };
    for (const char *k : known) {
        if (standard == k) {
            return standard;
        }
    }
    return std::string();
}

struct LineMarker
{
    // The marker as #line, without the flags.
    std::string line;
    std::string file;
    bool push { false }; // flag 1, entering an include
    bool pop { false }; // flag 2, back from one
    bool system { false }; // flag 3
};

// A line marker: # <line> "<file>" <flags>.
bool parseLineMarker(const char *line, size_t len, LineMarker *result)
{
    std::string *fileName = &result->file;
    size_t i = 0;
    if (i == len || line[i] != '#')
        return false;
    ++i;
    while (i < len && (line[i] == ' ' || line[i] == '\t'))
        ++i;
    const size_t number = i;
    while (i < len && isdigit(static_cast<unsigned char>(line[i])))
        ++i;
    if (i == number || i == len || (line[i] != ' ' && line[i] != '\t'))
        return false;
    const std::string lineNumber(line + number, i - number);
    while (i < len && (line[i] == ' ' || line[i] == '\t'))
        ++i;
    if (i == len || line[i] != '"')
        return false;
    const size_t file = i++;
    fileName->clear();
    while (i < len && line[i] != '"' && line[i] != '\n') {
        if (line[i] == '\\' && i + 1 < len)
            ++i;
        fileName->push_back(line[i]);
        ++i;
    }
    if (i == len || line[i] != '"')
        return false;
    ++i;
    result->line = "#line " + lineNumber + ' ' + std::string(line + file, i - file);

    result->push = result->pop = result->system = false;
    while (i < len) {
        if (isdigit(static_cast<unsigned char>(line[i]))) {
            size_t end = i;
            while (end < len && isdigit(static_cast<unsigned char>(line[end])))
                ++end;
            if (end - i == 1) {
                result->push = result->push || line[i] == '1';
                result->pop = result->pop || line[i] == '2';
                result->system = result->system || line[i] == '3';
            }
            i = end;
        } else {
            ++i;
        }
    }
    return true;
}

// Whether line has anything but comments and whitespace, keeping track of a
// block comment running across lines.
bool hasCode(const std::string &line, bool *inComment)
{
    for (size_t i = 0; i < line.size(); ++i) {
        if (*inComment) {
            if (line[i] == '*' && i + 1 < line.size() && line[i + 1] == '/') {
                *inComment = false;
                ++i;
            }
        } else if (line[i] == '/' && i + 1 < line.size() && line[i + 1] == '/') {
            return false;
        } else if (line[i] == '/' && i + 1 < line.size() && line[i + 1] == '*') {
            *inComment = true;
            ++i;
        } else if (!isspace(static_cast<unsigned char>(line[i]))) {
            return true;
        }
    }
    return false;
}

// cppcheck takes a cppcheck-suppress-file comment only with nothing but
// comments before it in its file. It looks at each header on its own, but here
// every header is part of the one file, so the comment would be rejected in
// all of them as not at the top and the suppression lost. Where cppcheck would
// have taken it, this turns it into the --suppress that means the same and
// renames it in place so cppcheck leaves it alone; the line keeps its length,
// so no column moves.
void moveFileSuppression(std::string &line, const std::string &file)
{
    static const char keyword[] = "cppcheck-suppress-file";
    static const char replacement[] = "fisk-moved-suppression";
    static_assert(sizeof(keyword) == sizeof(replacement), "the line must keep its length");
    const size_t pos = line.find(keyword);
    if (pos == std::string::npos)
        return;
    const size_t comment = std::min(line.find("//"), line.find("/*"));
    if (comment == std::string::npos || comment > pos || file.empty() || file.find(':') != std::string::npos)
        return;

    // cppcheck-suppress-file id or cppcheck-suppress-file [id1, id2]
    std::vector<std::string> ids;
    size_t i = pos + sizeof(keyword) - 1;
    auto isIdChar = [](char ch) {
        return isalnum(static_cast<unsigned char>(ch)) || ch == '_';
    };
    const size_t afterKeyword = i;
    while (i < line.size() && (line[i] == ' ' || line[i] == '\t'))
        ++i;
    if (i < line.size() && line[i] == '[') {
        const size_t end = line.find(']', i);
        if (end == std::string::npos)
            return;
        for (std::string id : Client::split(line.substr(i + 1, end - i - 1), ",")) {
            id.erase(0, id.find_first_not_of(" \t"));
            id.erase(id.find_last_not_of(" \t") + 1);
            ids.push_back(id);
        }
    } else {
        if (i == afterKeyword)
            return;
        const size_t start = i;
        while (i < line.size() && isIdChar(line[i]))
            ++i;
        ids.push_back(line.substr(start, i - start));
    }
    for (const std::string &id : ids) {
        if (id.empty() || !std::all_of(id.begin(), id.end(), isIdChar))
            return;
    }

    for (const std::string &id : ids) {
        const std::string suppression = "--suppress=" + id + ':' + file;
        if (std::find(sState.fileSuppressions.begin(), sState.fileSuppressions.end(), suppression) == sState.fileSuppressions.end()) {
            sState.fileSuppressions.push_back(suppression);
        }
    }
    line.replace(pos, sizeof(keyword) - 1, replacement);
}

// What the standard library's macros become, for cppcheck to recognize them
// again. It knows va_start and NULL through std.cfg, but by now the
// preprocessor has turned them into compiler builtins it has never heard of:
// every va_list then looks unstarted and a null pointer from NULL looks like
// any other value. Expansions this simple can be put back.
struct Builtin
{
    const char *name;
    const char *standard;
};

const Builtin builtins[] = {
    { "__builtin_va_start", "va_start" },
    { "__builtin_c23_va_start", "va_start" },
    { "__builtin_va_end", "va_end" },
    { "__builtin_va_copy", "va_copy" },
    { "__builtin_va_arg", "va_arg" },
    { "__null", "NULL" },
};

bool isIdentifierChar(char ch)
{
    return isalnum(static_cast<unsigned char>(ch)) || ch == '_';
}

// Renames the builtins in line, outside string and character literals and
// comments, padding with spaces so that nothing after them moves. A block
// comment carried over from an earlier line is not noticed; renaming in one
// changes nothing.
void restoreStandardNames(std::string &line)
{
    for (size_t i = 0; i < line.size(); ++i) {
        const char ch = line[i];
        if (ch == '"' || ch == '\'') {
            for (++i; i < line.size() && line[i] != ch; ++i) {
                if (line[i] == '\\')
                    ++i;
            }
            continue;
        }
        if (ch == '/' && i + 1 < line.size()) {
            if (line[i + 1] == '/')
                return;
            if (line[i + 1] == '*') {
                const size_t end = line.find("*/", i + 2);
                if (end == std::string::npos)
                    return;
                i = end + 1;
                continue;
            }
        }
        if (ch != '_' || (i && isIdentifierChar(line[i - 1])))
            continue;
        size_t end = i;
        while (end < line.size() && isIdentifierChar(line[end]))
            ++end;
        for (const Builtin &builtin : builtins) {
            const size_t len = strlen(builtin.name);
            if (end - i == len && !line.compare(i, len, builtin.name)) {
                const size_t standard = strlen(builtin.standard);
                line.replace(i, len, builtin.standard);
                line.insert(i + standard, len - standard, ' ');
                break;
            }
        }
        i = end - 1;
    }
}

// Index past the parenthesis that closes the one at open, string and
// character literals skipped, or npos if it does not close on this line.
size_t skipParentheses(const std::string &line, size_t open)
{
    int depth = 0;
    for (size_t i = open; i < line.size(); ++i) {
        const char ch = line[i];
        if (ch == '"' || ch == '\'') {
            for (++i; i < line.size() && line[i] != ch; ++i) {
                if (line[i] == '\\')
                    ++i;
            }
        } else if (ch == '(') {
            ++depth;
        } else if (ch == ')' && !--depth) {
            return i + 1;
        }
    }
    return std::string::npos;
}

// Matches the tokens in pattern at pos, whitespace between them allowed, and
// returns where the match ends, or npos.
size_t matchTokens(const std::string &line, size_t pos, std::initializer_list<const char *> pattern)
{
    for (const char *token : pattern) {
        while (pos < line.size() && isspace(static_cast<unsigned char>(line[pos])))
            ++pos;
        const size_t len = strlen(token);
        if (line.compare(pos, len, token))
            return std::string::npos;
        pos += len;
        if (isIdentifierChar(token[len - 1]) && pos < line.size() && isIdentifierChar(line[pos]))
            return std::string::npos;
    }
    return pos;
}

// glibc's assert() as C++ gets it:
//
//   (static_cast <bool> (expr) ? void (0) : __assert_fail ("expr", ...))
//
// cppcheck knows assert and what is idiomatic in one, assert(p && "why") for
// instance. The expansion it takes for code: a string literal converted to
// bool, conditions that are always true. Puts assert(expr) back, padded to the
// expansion's length. One that spans lines stays as it is.
void restoreAsserts(std::string &line)
{
    size_t pos = 0;
    while ((pos = line.find("static_cast", pos)) != std::string::npos) {
        // The ( that the expansion starts with.
        size_t start = pos;
        while (start > 0 && isspace(static_cast<unsigned char>(line[start - 1])))
            --start;
        const size_t next = pos + 11;
        if (!start || line[start - 1] != '(') {
            pos = next;
            continue;
        }
        --start;
        const size_t exprOpen = matchTokens(line, pos, { "static_cast", "<", "bool", ">" });
        size_t exprStart = exprOpen;
        while (exprStart < line.size() && isspace(static_cast<unsigned char>(line[exprStart])))
            ++exprStart;
        if (exprOpen == std::string::npos || exprStart >= line.size() || line[exprStart] != '(') {
            pos = next;
            continue;
        }
        const size_t exprEnd = skipParentheses(line, exprStart);
        const size_t argsOpen =
            exprEnd == std::string::npos ? exprEnd : matchTokens(line, exprEnd, { "?", "void", "(", "0", ")", ":", "__assert_fail" });
        size_t argsStart = argsOpen;
        while (argsStart < line.size() && isspace(static_cast<unsigned char>(line[argsStart])))
            ++argsStart;
        const size_t argsEnd = argsOpen == std::string::npos || argsStart >= line.size() || line[argsStart] != '('
            ? std::string::npos
            : skipParentheses(line, argsStart);
        const size_t end = argsEnd == std::string::npos ? argsEnd : matchTokens(line, argsEnd, { ")" });
        if (end == std::string::npos) {
            pos = next;
            continue;
        }
        std::string replacement = "assert" + line.substr(exprStart, exprEnd - exprStart);
        replacement.append(end - start - replacement.size(), ' ');
        line.replace(start, end - start, replacement);
        pos = start + replacement.size();
    }
}

bool mayHaveBuiltins(const unsigned char *data, size_t len)
{
    return memmem(data, len, "__builtin_", 10) || memmem(data, len, "__null", 6) || memmem(data, len, "__assert_fail", 13);
}

bool needsEscaping(const std::string &str)
{
    return str.find_first_of("\"'&<>\\") != std::string::npos;
}
} // anonymous namespace

bool Cppcheck::init(std::string *error)
{
    const std::vector<std::string> &command = Config::cppcheckCommand;
    assert(!command.empty());
    std::string executable = command[0];
    if (executable.find('/') == std::string::npos) {
        executable = Client::findInPath(executable);
        if (executable.empty()) {
            *error = Client::format("Can't find %s", command[0].c_str());
            return false;
        }
    }
    const std::string resolved = Client::realpath(executable);
    if (resolved.empty() || !isRegularFile(resolved)) {
        *error = Client::format("Can't find %s", executable.c_str());
        return false;
    }
    return probe(resolved, error) && parseArguments(error);
}

const Client::CompilerInfo &Cppcheck::compilerInfo()
{
    return sState.compilerInfo;
}

const std::string &Cppcheck::path()
{
    return sState.path;
}

bool Cppcheck::prepareJob(const CompilerArgs &compilerArgs, std::string *error)
{
    sState.sourceFile = compilerArgs.sourceFile();
    // Not just the source file's name: with the source given as a bare file
    // name that is also what the line markers call it, and cppcheck would quote
    // the preprocessed source as the source's code. The extension stays, for
    // cppcheck to go by when the language is unknown.
    sState.translationUnit = jobFileName("tu", 0, sState.sourceFile);
    sState.jobArgs.clear();

    if (!sState.languageGiven) {
        switch (compilerArgs.flags & CompilerArgs::LanguageMask) {
            case CompilerArgs::C:
            case CompilerArgs::CPreprocessed:
                sState.jobArgs.push_back("--language=c");
                break;
            case CompilerArgs::CPlusPlus:
            case CompilerArgs::CPlusPlusPreprocessed:
                sState.jobArgs.push_back("--language=c++");
                break;
            case CompilerArgs::None:
                // cppcheck goes by the extension, as with the compiler.
                break;
            default:
                *error = Client::format("cppcheck can't analyze %s, it only knows C and C++", sState.sourceFile.c_str());
                return false;
        }
    }

    if (!sState.standardGiven) {
        std::string standard;
        for (const std::string &arg : compilerArgs.commandLine) {
            if (startsWith(arg, "-std=")) {
                standard = arg.substr(5);
            } else if (startsWith(arg, "--std=")) {
                standard = arg.substr(6);
            }
        }
        standard = cppcheckStandard(standard);
        if (!standard.empty()) {
            sState.jobArgs.push_back("--std=" + standard);
        }
    }

    sState.jobArgs.insert(sState.jobArgs.end(), sState.args.begin(), sState.args.end());
    sState.prepared = true;
    return true;
}

bool Cppcheck::jobPrepared()
{
    return sState.prepared;
}

std::vector<std::string> Cppcheck::jobArguments()
{
    std::vector<std::string> ret = sState.jobArgs;
    ret.insert(ret.end(), sState.fileSuppressions.begin(), sState.fileSuppressions.end());
    ret.push_back(sState.translationUnit);
    return ret;
}

const std::string &Cppcheck::translationUnit()
{
    return sState.translationUnit;
}

const std::vector<Cppcheck::File> &Cppcheck::inputs()
{
    return sState.inputs;
}

// The stem cppcheck names a translation unit's build directory files after.
static std::string fileStem(const std::string &path)
{
    std::string ret = baseName(path);
    const size_t dot = ret.rfind('.');
    if (dot != std::string::npos && dot) {
        ret.resize(dot);
    }
    return ret;
}

const Cppcheck::File *Cppcheck::output(const std::string &jobName)
{
    for (const File &file : sState.outputs) {
        if (file.jobName == jobName) {
            return &file;
        }
    }
    if (sState.buildDir.empty() || jobName.empty() || jobName.find('/') != std::string::npos || jobName == sState.translationUnit) {
        return nullptr;
    }
    for (const File &file : sState.inputs) {
        if (file.jobName == jobName) {
            return nullptr;
        }
    }
    // fisk-tu-0-Foo.a1 is Foo.a1 here.
    std::string name = jobName;
    const std::string stem = fileStem(sState.translationUnit) + '.';
    if (startsWith(name, stem.c_str())) {
        name = fileStem(sState.sourceFile) + name.substr(stem.size() - 1);
    }
    File file;
    file.jobName = jobName;
    file.path = sState.buildDir + '/' + name;
    file.buildDir = true;
    sState.outputs.push_back(std::move(file));
    return &sState.outputs.back();
}

// files.txt: <analyzer file>:<configuration>:<file index>:<source file> per line.
static std::string rewriteFilesTxt(const std::string &text)
{
    const std::string stem = fileStem(sState.translationUnit) + '.';
    const std::string sourceStem = fileStem(sState.sourceFile) + '.';
    std::string ret;
    for (const std::string &line : Client::split(text, "\n")) {
        std::string fields[4];
        size_t start = 0;
        bool ok = true;
        for (int i = 0; i < 3; ++i) {
            const size_t colon = line.find(':', start);
            if (colon == std::string::npos) {
                ok = false;
                break;
            }
            fields[i] = line.substr(start, colon - start);
            start = colon + 1;
        }
        if (!ok) {
            ret += line + '\n';
            continue;
        }
        fields[3] = line.substr(start);
        if (startsWith(fields[0], stem.c_str())) {
            fields[0] = sourceStem + fields[0].substr(stem.size());
        }
        if (fields[3] == sState.translationUnit) {
            fields[3] = sState.sourceFile;
        }
        ret += fields[0] + ':' + fields[1] + ':' + fields[2] + ':' + fields[3] + '\n';
    }
    return ret;
}

static std::string rewriteOutput(const Cppcheck::File &file, const std::string &contents)
{
    if (file.buildDir && baseName(file.path) == "files.txt") {
        return rewriteFilesTxt(contents);
    }
    return Cppcheck::rewrite(contents);
}

void Cppcheck::sha1Update()
{
    Client::Data &data = Client::data();
    auto update = [&data](const std::string &value) {
        VERBOSE("SHA1'ing cppcheck [%s]", value.size() > 256 ? (value.substr(0, 256) + "...").c_str() : value.c_str());
        data.sha1Update(value.c_str(), value.size() + 1); // with the terminator, to keep fields apart
    };
    update("cppcheck");
    for (const std::string &arg : jobArguments()) {
        update(arg);
    }
    for (const File &file : sState.inputs) {
        update(file.jobName);
        update(file.contents);
    }
}

std::vector<unsigned char> Cppcheck::filterPreprocessed(const std::vector<unsigned char> &data, bool dropSystemHeaders)
{
    sState.fileSuppressions.clear();
    std::vector<unsigned char> ret;
    ret.reserve(data.size() / 4);
    bool skipping = false;
    LineMarker marker;

    // The include stack, with whether each file has had nothing but comments
    // so far, and whether it is a system header. Preprocessor directives are
    // gone by now, so the former does not see them; cppcheck would, and is a
    // little stricter for a suppression after one.
    //
    // A file is a system header if it was found as one. #pragma system_header
    // can also make the rest of a file one, and the compiler then flags the
    // lines after it like that, but dropping the rest of a file can drop the }
    // to a { before the pragma, extern "C" { around a vendor's headers say,
    // and nothing in the translation unit parses after that. So the pragma
    // only counts before any code, which is where the standard libraries put
    // it.
    struct OpenFile
    {
        std::string name;
        bool top;
        bool system;
    };

    std::vector<OpenFile> files;
    bool inComment = false;
    std::string line;
    size_t pos = 0;
    while (pos < data.size()) {
        const unsigned char *start = data.data() + pos;
        const void *newline = memchr(start, '\n', data.size() - pos);
        const size_t len = newline ? static_cast<size_t>(static_cast<const unsigned char *>(newline) - start) + 1 : data.size() - pos;
        if (parseLineMarker(reinterpret_cast<const char *>(start), len, &marker)) {
            if (marker.push || files.empty()) {
                files.push_back({ marker.file, true, marker.system });
            } else if (marker.pop) {
                if (files.size() > 1) {
                    files.pop_back();
                } else {
                    files.back().system = marker.system;
                }
                files.back().name = marker.file;
            } else if (files.back().name != marker.file) {
                files.back() = { marker.file, true, marker.system };
            } else if (marker.system && files.back().top) {
                files.back().system = true;
            }
            inComment = false;
            skipping = dropSystemHeaders && files.back().system;
            if (!skipping) {
                // The flags are gone; older cppchecks lose track of the file with them.
                ret.insert(ret.end(), marker.line.begin(), marker.line.end());
                ret.push_back('\n');
            }
        } else if (!skipping) {
            const bool top = !files.empty() && files.back().top;
            if (!top && !mayHaveBuiltins(start, len)) {
                ret.insert(ret.end(), start, start + len);
            } else {
                line.assign(reinterpret_cast<const char *>(start), len);
                if (top) {
                    if (hasCode(line, &inComment)) {
                        files.back().top = false;
                    } else if (sState.inlineSuppressions) {
                        moveFileSuppression(line, files.back().name);
                    }
                }
                if (line.find("__assert_fail") != std::string::npos) {
                    restoreAsserts(line);
                }
                restoreStandardNames(line);
                ret.insert(ret.end(), line.begin(), line.end());
            }
        }
        pos += len;
    }
    return ret;
}

std::string Cppcheck::rewrite(const std::string &text)
{
    const std::string &from = sState.translationUnit;
    const std::string &to = sState.sourceFile;
    if (from.empty() || from == to || needsEscaping(to)) {
        return text;
    }
    // Only where it stands on its own: a quoted string (xml, sarif),
    // "Checking <name> ..." or <name>:<line>: at the start of a line.
    auto before = [](char ch) {
        return ch == '"' || ch == '\'' || ch == ' ' || ch == '\n';
    };
    auto after = [](char ch) {
        return ch == '"' || ch == '\'' || ch == ' ' || ch == ':' || ch == '\n' || ch == '\r';
    };
    std::string ret;
    size_t last = 0;
    size_t pos = 0;
    while ((pos = text.find(from, pos)) != std::string::npos) {
        const size_t end = pos + from.size();
        if ((!pos || before(text[pos - 1])) && (end == text.size() || after(text[end]))) {
            ret.append(text, last, pos - last);
            ret += to;
            last = end;
        }
        pos = end;
    }
    if (last) {
        ret.append(text, last, std::string::npos);
    } else {
        ret = text;
    }
    return ret;
}

bool Cppcheck::finishOutputs(std::string *error)
{
    for (const File &file : sState.outputs) {
        std::string contents;
        bool opened;
        if (!Client::readFile(file.path, contents, &opened, error)) {
            if (!opened) {
                // cppcheck did not write this one.
                error->clear();
                continue;
            }
            return false;
        }
        const std::string rewritten = rewriteOutput(file, contents);
        if (rewritten == contents) {
            continue;
        }
        FILE *f = fopen(file.path.c_str(), "w");
        if (!f || fwrite(rewritten.data(), 1, rewritten.size(), f) != rewritten.size()) {
            *error = Client::format("Failed to write %s: %d %s", file.path.c_str(), errno, strerror(errno));
            if (f)
                fclose(f);
            return false;
        }
        fclose(f);
    }
    return true;
}

std::string Cppcheck::prepareEnvironmentForUpload(std::string *directory)
{
    char dir[PATH_MAX];
    strcpy(dir, "/tmp/fisk-env-XXXXXX");
    if (!mkdtemp(dir)) {
        ERROR("Failed to mkdtemp %d %s", errno, strerror(errno));
        return std::string();
    }
    *directory = dir;

    const std::string info = Client::format("%s/compiler-info_%s", dir, sState.compilerInfo.hash.c_str());
    if (!Client::writeEnvironmentInfo(info, sState.path, sState.compilerInfo, sState.versionOutput + '\n')) {
        return std::string();
    }

    const std::string list = Client::format("%s/data-files", dir);
    std::string contents;
    for (const auto &file : sState.dataFiles) {
        contents += file.first + '\t' + file.second + '\n';
    }
    FILE *f = fopen(list.c_str(), "w");
    if (!f || fwrite(contents.data(), 1, contents.size(), f) != contents.size()) {
        ERROR("Failed to write %s: %d %s", list.c_str(), errno, strerror(errno));
        if (f)
            fclose(f);
        return std::string();
    }
    fclose(f);

    return Client::createEnvironment(dir, { "--cppcheck", sState.path, "--addlist", list, "--addfile", info + ":/etc/compiler_info" });
}

// Nothing was analyzed. Same exit code as when init() fails.
[[noreturn]] static void fail(const std::string &message)
{
    fprintf(stderr, "fiskc: %s\n", message.c_str());
    fflush(stderr);
    _exit(110);
}

static bool writeFile(const std::string &path, const void *data, size_t size)
{
    FILE *f = fopen(path.c_str(), "w");
    if (!f)
        return false;
    const bool ok = fwrite(data, 1, size, f) == size;
    return !fclose(f) && ok;
}

void Cppcheck::runLocal(const std::string &reason)
{
    Client::Data &data = Client::data();
    DEBUG("Running cppcheck locally because %s", reason.c_str());

    if (!data.compilerArgs) {
        data.compilerArgs = CompilerArgs::create(std::vector<std::string>(data.argv, data.argv + data.argc), &data.localReason);
        if (!data.compilerArgs) {
            fail(Client::format("Can't preprocess %s for cppcheck: %s", data.argc > 1 ? data.argv[data.argc - 1] : "nothing", CompilerArgs::localReasonToString(data.localReason)));
        }
    }
    std::string error;
    if (!sState.prepared && !prepareJob(*data.compilerArgs, &error)) {
        fail(error);
    }

    std::unique_ptr<Preprocessed> preprocessed = Preprocessed::create(data.compiler, data.compilerArgs, nullptr, nullptr, true);
    preprocessed->wait();
    if (preprocessed->exitStatus) {
        fwrite(preprocessed->stdErr.c_str(), 1, preprocessed->stdErr.size(), stderr);
        fflush(stderr);
        _exit(preprocessed->exitStatus > 0 ? preprocessed->exitStatus : 1);
    }

    char dir[PATH_MAX];
    strcpy(dir, "/tmp/fisk-cppcheck-XXXXXX");
    if (!mkdtemp(dir)) {
        fail(Client::format("Failed to mkdtemp %d %s", errno, strerror(errno)));
    }
    const std::string jobDir = dir;
    auto cleanupAndFail = [&jobDir](const std::string &message) {
        Client::recursiveRmdir(jobDir);
        fail(message);
    };
    if (!writeFile(jobDir + '/' + sState.translationUnit, preprocessed->stdOut.data(), preprocessed->stdOut.size())) {
        cleanupAndFail(Client::format("Failed to write %s/%s: %d %s", dir, sState.translationUnit.c_str(), errno, strerror(errno)));
    }
    for (const File &file : sState.inputs) {
        if (!writeFile(jobDir + '/' + file.jobName, file.contents.data(), file.contents.size())) {
            cleanupAndFail(Client::format("Failed to write %s/%s: %d %s", dir, file.jobName.c_str(), errno, strerror(errno)));
        }
    }

    std::vector<std::string> argv { sState.path };
    const std::vector<std::string> jobArgs = jobArguments();
    argv.insert(argv.end(), jobArgs.begin(), jobArgs.end());
    std::string out, err;
    const int status = run(argv, jobDir, &out, &err);
    out = rewrite(out);
    err = rewrite(err);
    fwrite(out.c_str(), 1, out.size(), stdout);
    fwrite(err.c_str(), 1, err.size(), stderr);

    // As the builder does: what cppcheck wrote is what is new in the directory.
    if (!sState.buildDir.empty()) {
        if (DIR *d = opendir(jobDir.c_str())) {
            while (const dirent *entry = readdir(d)) {
                if (entry->d_name[0] != '.' && isRegularFile(jobDir + '/' + entry->d_name)) {
                    output(entry->d_name);
                }
            }
            closedir(d);
        }
    }
    for (const File &file : sState.outputs) {
        std::string contents;
        bool opened;
        if (!Client::readFile(jobDir + '/' + file.jobName, contents, &opened, &error)) {
            if (opened) {
                cleanupAndFail(error);
            }
            continue;
        }
        contents = rewriteOutput(file, contents);
        if (!writeFile(file.path, contents.data(), contents.size())) {
            cleanupAndFail(Client::format("Failed to write %s: %d %s", file.path.c_str(), errno, strerror(errno)));
        }
    }

    Client::recursiveRmdir(jobDir);
    Client::writeStatistics();
    fflush(stdout);
    fflush(stderr);
    _exit(status);
}
