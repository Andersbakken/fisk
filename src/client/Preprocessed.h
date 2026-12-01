#ifndef PREPROCESSED_H
#define PREPROCESSED_H

#include "AnalyzerReport.h"
#include "Select.h"
#include <condition_variable>
#include <mutex>
#include <string>
#include <thread>

struct CompilerArgs;
class DaemonSocket;

class Preprocessed
{
public:
    ~Preprocessed();
    void wait();
    bool done() const;

    std::vector<unsigned char> stdOut;
    std::string stdErr;
    size_t cppSize { 0 };
    int exitStatus { -1 };
    unsigned long long duration { 0 };
    unsigned long long slotDuration { 0 };
    // For clang --analyze: where each line of stdOut came from, so the report
    // the builder sends back can be pointed at the real files. Taken before
    // stdOut is compressed or dropped after upload.
    AnalyzerReport::LineMap lineMap;

    static std::unique_ptr<Preprocessed> create(const std::string &compiler, const std::shared_ptr<CompilerArgs> &args, Select *select,
                                                DaemonSocket *daemonSocket);

private:
    Preprocessed();
    mutable std::mutex mMutex;
    std::condition_variable mCond;
    std::thread mThread;
    bool mDone { false };
    bool mJoined { false };
};

#endif /* PREPROCESSED_H */
