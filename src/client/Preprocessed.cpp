#include "Preprocessed.h"
#include "Client.h"
#include "Cppcheck.h"
#include "DaemonSocket.h"
#include <map>
#include <process.hpp>
#define ZLIB_CONST
#include <zlib.h>

// Writes the uncompressed preprocessed output to --fisk-cpp-output if set.
static void writeCppOutput(const std::vector<unsigned char> &data)
{
    const std::string path = Config::cppOutput;
    if (path.empty())
        return;
    FILE *f = fopen(path.c_str(), "w");
    if (!f) {
        ERROR("Failed to open %s for writing preprocessed output: %d %s", path.c_str(), errno, strerror(errno));
        return;
    }
    const bool ok = data.empty() || fwrite(data.data(), data.size(), 1, f) == 1;
    if (fclose(f) != 0 || !ok) {
        ERROR("Failed to write preprocessed output to %s: %d %s", path.c_str(), errno, strerror(errno));
        unlink(path.c_str());
        return;
    }
    DEBUG("Wrote %zu bytes of preprocessed output to %s", data.size(), path.c_str());
}

static int runCapture(const std::string &commandLine, std::string &out, std::string &err)
{
    DEBUG("Executing:\n%s", commandLine.c_str());
    TinyProcessLib::Process proc(
        commandLine,
        std::string(),
        [&out](const char *bytes, size_t n) {
        out.append(bytes, n);
    },
        [&err](const char *bytes, size_t n) {
        err.append(bytes, n);
    });
    return proc.get_exit_status();
}

// Parses -dM output into macro name -> full #define line.
static std::map<std::string, std::string> parseMacroDump(const std::string &dump)
{
    std::map<std::string, std::string> ret;
    size_t pos = 0;
    while (pos < dump.size()) {
        size_t end = dump.find('\n', pos);
        if (end == std::string::npos)
            end = dump.size();
        if (!dump.compare(pos, 8, "#define ")) {
            const size_t nameStart = pos + 8;
            size_t nameEnd = nameStart;
            while (nameEnd < end && dump[nameEnd] != '(' && dump[nameEnd] != ' ')
                ++nameEnd;
            ret[dump.substr(nameStart, nameEnd - nameStart)] = dump.substr(pos, end - pos);
        }
        pos = end + 1;
    }
    return ret;
}

// Recovers what -imacros did to the macro table, as #define / #undef lines to
// put in front of clang's -frewrite-includes output. Only the difference from a
// run without -imacros is emitted, so the builder keeps its own predefined
// macros for everything -imacros left alone. Returns the failing exit status, or
// 0 on success.
static int buildImacrosPrologue(const std::string &compiler, const CompilerArgs &args, std::string &prologue, std::string &err)
{
    std::string baseDump, fullDump;
    int status = runCapture(args.macroDumpCommandLine(compiler, false), baseDump, err);
    if (status != 0)
        return status;
    status = runCapture(args.macroDumpCommandLine(compiler, true), fullDump, err);
    if (status != 0)
        return status;

    const std::map<std::string, std::string> base = parseMacroDump(baseDump);
    const std::map<std::string, std::string> full = parseMacroDump(fullDump);

    // Wrapped in an entered/left <built-in> pseudo-file, which is where clang
    // itself reports -imacros content from. Entering it with flag 1 matters: a
    // plain line marker would leave the definitions in the main file, where
    // -Wunused-macros (and -Werror) would complain about every unused one. The
    // rewritten source starts with its own line marker after this.
    prologue = "# 1 \"<built-in>\" 1\n";
    for (const auto &[name, line] : base) {
        if (!full.count(name)) {
            prologue += "#undef " + name + '\n';
        }
    }
    for (const auto &[name, line] : full) {
        const auto it = base.find(name);
        if (it == base.end()) {
            prologue += line + '\n';
        } else if (it->second != line) {
            prologue += "#undef " + name + '\n' + line + '\n';
        }
    }
    prologue += "# 1 \"<built-in>\" 2\n";
    DEBUG("-imacros prologue:\n%s", prologue.c_str());
    return 0;
}

Preprocessed::Preprocessed()
{
}

// gzip, which is what the builder inflates.
static std::vector<unsigned char> compress(const std::vector<unsigned char> &data)
{
    z_stream strm;
    strm.zalloc = Z_NULL;
    strm.zfree = Z_NULL;
    strm.opaque = Z_NULL;
    const int r = deflateInit2(&strm, Z_DEFAULT_COMPRESSION, Z_DEFLATED, 31, 9, Z_DEFAULT_STRATEGY);
    assert(r == Z_OK);
    static_cast<void>(r);
    std::vector<unsigned char> ret(deflateBound(&strm, static_cast<uLong>(data.size())) + 32);
    strm.next_in = data.data();
    strm.avail_in = static_cast<uInt>(data.size());
    strm.next_out = ret.data();
    strm.avail_out = static_cast<uInt>(ret.size());
    const int status = deflate(&strm, Z_FINISH);
    assert(status == Z_STREAM_END);
    static_cast<void>(status);
    ret.resize(strm.total_out);
    deflateEnd(&strm);
    return ret;
}

// Preprocessing for cppcheck. The whole output is needed before anything can
// be done with it, since the system headers come out of it first, so there is
// no compressing it as it arrives.
static void preprocessForCppcheck(Preprocessed *ptr, const std::string &commandLine, const std::shared_ptr<CompilerArgs> &args, bool local)
{
    if (args->flags & (CompilerArgs::CPreprocessed | CompilerArgs::ObjectiveCPreprocessed | CompilerArgs::ObjectiveCPlusPlusPreprocessed | CompilerArgs::CPlusPlusPreprocessed)) {
        DEBUG("Already preprocessed. No need to do it");
        ptr->exitStatus = Client::readFile(args->sourceFile(), ptr->stdOut) ? 0 : 1;
    } else {
        DEBUG("Executing:\n%s", commandLine.c_str());
        TinyProcessLib::Process proc(
            commandLine,
            std::string(),
            [ptr](const char *bytes, size_t n) {
            ptr->stdOut.insert(ptr->stdOut.end(), reinterpret_cast<const unsigned char *>(bytes), reinterpret_cast<const unsigned char *>(bytes) + n);
        },
            [ptr](const char *bytes, size_t n) {
            ptr->stdErr.append(bytes, n);
        });
        ptr->exitStatus = proc.get_exit_status();
        DEBUG("Preprocess got status %d", ptr->exitStatus);
    }
    if (ptr->exitStatus != 0) {
        return;
    }

    const size_t before = ptr->stdOut.size();
    ptr->stdOut = Cppcheck::filterPreprocessed(ptr->stdOut, !Config::cppcheckSystemHeaders);
    DEBUG("Translation unit for cppcheck is %zu bytes, %zu before filtering", ptr->stdOut.size(), before);
    if (local) {
        return;
    }
    if (Config::objectCache || Config::dumpSha1) {
        Client::data().sha1Update(ptr->stdOut.data(), ptr->stdOut.size());
    }
    if (Config::compress) {
        ptr->stdOut = compress(ptr->stdOut);
    }
}

Preprocessed::~Preprocessed()
{
    wait();
}

void Preprocessed::wait()
{
    {
        std::unique_lock<std::mutex> lock(mMutex);
        if (mJoined)
            return;
        while (!mDone) {
            mCond.wait(lock);
        }
        mJoined = true;
    }
    mThread.join();
}

bool Preprocessed::done() const
{
    std::unique_lock<std::mutex> lock(mMutex);
    return mDone;
}

std::unique_ptr<Preprocessed> Preprocessed::create(const std::string &compiler,
                                                   const std::shared_ptr<CompilerArgs> &args,
                                                   Select *select,
                                                   DaemonSocket *daemonSocket,
                                                   bool forLocalCppcheck)
{
    const unsigned long long started = Client::mono();
    Preprocessed *ptr = new Preprocessed;
    std::unique_ptr<Preprocessed> ret(ptr);
    ret->mThread = std::thread([ptr, args, compiler, started, daemonSocket, select, forLocalCppcheck] {
        std::string out, err;
        ptr->stdOut.reserve(1024 * 1024);
        const bool cppcheck = Config::isCppcheck();
        std::string commandLine =
            args->preprocessCommandLine(compiler, cppcheck ? CompilerArgs::PreprocessForCppcheck : CompilerArgs::PreprocessForCompile);

        DEBUG("Acquiring preprocess slot: %s", commandLine.c_str());

        if (daemonSocket && !daemonSocket->waitForCppSlot()) {
            ptr->exitStatus = 2;
        } else {
            ptr->slotDuration = Client::mono() - started;
            DEBUG("Running preprocess: %s", commandLine.c_str());
            if (cppcheck) {
                preprocessForCppcheck(ptr, commandLine, args, forLocalCppcheck);
            } else if (args->flags & (CompilerArgs::CPreprocessed | CompilerArgs::ObjectiveCPreprocessed | CompilerArgs::ObjectiveCPlusPlusPreprocessed | CompilerArgs::CPlusPlusPreprocessed)) {
                DEBUG("Already preprocessed. No need to do it");
                ptr->exitStatus = Client::readFile(args->sourceFile(), ptr->stdOut) ? 0 : 1;
                if (ptr->exitStatus == 0)
                    writeCppOutput(ptr->stdOut);
            } else if (std::string prologue; args->needsImacrosPrologue() && (ptr->exitStatus = buildImacrosPrologue(compiler, *args, prologue, ptr->stdErr)) != 0) {
                DEBUG("Failed to recover -imacros definitions: %d", ptr->exitStatus);
            } else {
                ptr->stdOut.insert(ptr->stdOut.end(), prologue.begin(), prologue.end());
                z_stream strm;
                std::vector<unsigned char> compressed;
                size_t compressOffset = 0;
                if (Config::compress) {
                    strm.zalloc = Z_NULL;
                    strm.zfree = Z_NULL;
                    strm.opaque = Z_NULL;
                    const int r = deflateInit2(&strm, Z_DEFAULT_COMPRESSION, Z_DEFLATED, 31, 9, Z_DEFAULT_STRATEGY);
                    assert(r == Z_OK);
                    static_cast<void>(r);
                    compressed.reserve(1024 * 1024);
                }
                DEBUG("Executing:\n%s", commandLine.c_str());
                TinyProcessLib::Process proc(
                    commandLine,
                    std::string(),
                    [ptr, &strm, &compressed, &compressOffset](const char *bytes, size_t n) {
                    VERBOSE("Preprocess appending %zu bytes to stdout", n);
                    ptr->stdOut.insert(ptr->stdOut.end(), reinterpret_cast<const unsigned char *>(bytes), reinterpret_cast<const unsigned char *>(bytes) + n);
                    if (Config::compress) {
                        unsigned char outBuf[16384];
                        strm.avail_in = static_cast<uint32_t>(ptr->stdOut.size() - compressOffset);
                        strm.next_in = ptr->stdOut.data() + compressOffset;
                        int r;
                        do {
                            strm.next_out = outBuf;
                            strm.avail_out = sizeof(outBuf);
                            r = deflate(&strm, Z_NO_FLUSH);
                            const size_t written = sizeof(outBuf) - strm.avail_out;
                            compressed.insert(compressed.end(), outBuf, outBuf + written);
                        } while (r != Z_STREAM_END && r != Z_BUF_ERROR);
                        compressOffset = ptr->stdOut.size() - strm.avail_in;
                    }
                },
                    [ptr](const char *bytes, size_t n) {
                    VERBOSE("Preprocess appending %zu bytes to stderr", n);
                    ptr->stdErr.append(bytes, n);
                });
                VERBOSE("Preprocess calling get_status");
                ptr->exitStatus = proc.get_exit_status();
                if (Config::compress) {
                    unsigned char outBuf[16384];
                    strm.avail_in = static_cast<uint32_t>(ptr->stdOut.size() - compressOffset);
                    strm.next_in = ptr->stdOut.data() + compressOffset;
                    int r;
                    do {
                        strm.next_out = outBuf;
                        strm.avail_out = sizeof(outBuf);
                        r = deflate(&strm, Z_FINISH);
                        const size_t written = sizeof(outBuf) - strm.avail_out;
                        compressed.insert(compressed.end(), outBuf, outBuf + written);
                        // printf("GOT RET %d %zu\n", ret, written);
                    } while (r != Z_STREAM_END && r != Z_BUF_ERROR);
                    compressOffset = ptr->stdOut.size() - strm.avail_in;
                    assert(compressOffset == ptr->stdOut.size());
                    deflateEnd(&strm);
                }
                DEBUG("Preprocess got status %d", ptr->exitStatus);
                if (Config::objectCache || Config::dumpSha1) {
                    Client::data().sha1Update(ptr->stdOut.data(), ptr->stdOut.size());
                }
                if (ptr->exitStatus == 0)
                    writeCppOutput(ptr->stdOut);
                if (Config::compress) {
                    ptr->stdOut = std::move(compressed);
                }
            }
        }
        {
            std::unique_lock<std::mutex> lock(ptr->mMutex);
            ptr->mDone = true;
            ptr->cppSize = ptr->stdOut.size();
            ptr->duration = Client::mono() - started;
            ptr->mCond.notify_one();
        }
        if (select) {
            select->wakeup();
        }
    });
    return ret;
}
