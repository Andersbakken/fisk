#include "Preprocessed.h"
#include "Client.h"
#include "DaemonSocket.h"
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

Preprocessed::Preprocessed()
{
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
                                                   DaemonSocket *daemonSocket)
{
    const unsigned long long started = Client::mono();
    Preprocessed *ptr = new Preprocessed;
    std::unique_ptr<Preprocessed> ret(ptr);
    ret->mThread = std::thread([ptr, args, compiler, started, daemonSocket, select] {
        std::string out, err;
        ptr->stdOut.reserve(1024 * 1024);
        std::string commandLine = args->preprocessCommandLine(compiler);

        DEBUG("Acquiring preprocess slot: %s", commandLine.c_str());

        if (daemonSocket && !daemonSocket->waitForCppSlot()) {
            ptr->exitStatus = 2;
        } else {
            ptr->slotDuration = Client::mono() - started;
            DEBUG("Running preprocess: %s", commandLine.c_str());
            if (args->flags & (CompilerArgs::CPreprocessed | CompilerArgs::ObjectiveCPreprocessed | CompilerArgs::ObjectiveCPlusPlusPreprocessed | CompilerArgs::CPlusPlusPreprocessed)) {
                DEBUG("Already preprocessed. No need to do it");
                ptr->exitStatus = Client::readFile(args->sourceFile(), ptr->stdOut) ? 0 : 1;
                if (ptr->exitStatus == 0)
                    writeCppOutput(ptr->stdOut);
            } else {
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
