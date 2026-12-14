#ifndef CLIENT_H
#define CLIENT_H

#include "CompilerArgs.h"
#include "Config.h"
#include "Log.h"
#include <assert.h>
#include <condition_variable>
#include <cstdarg>
#include <fcntl.h>
#include <memory>
#include <mutex>
#ifdef __clang__
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wcast-function-type-strict"
#endif
#include <openssl/bio.h>
#include <openssl/err.h>
#include <openssl/evp.h>
#include <openssl/sha.h>
#ifdef __clang__
#pragma clang diagnostic pop
#endif

#include <set>
#include <string.h>
#include <string>
#include <sys/stat.h>
#include <thread>
#include <unordered_map>
#include <vector>

#define EINTRWRAP(VAR, BLOCK) \
    do { \
        VAR = BLOCK; \
    } while (VAR == -1 && errno == EINTR)

class Watchdog;
class DaemonSocket;
class SchedulerWebSocket;
class Preprocessed;

namespace Client {
struct Data
{
    Data();
    ~Data();

    int argc { 0 };
    char **argv { nullptr };
    std::vector<std::string> originalArgs;
    std::string compiler; // this is the next one on the path and the one we will exec if we run locally
    std::string resolvedCompiler; // this one resolves g++ to gcc and is used for generating hash
    std::string builderCompiler; // this is the one that actually will exist on the builder
    bool compilerTypeKnown { false };
    bool compilerIsClang { false };
    uint16_t builderPort { 0 };
    std::string builderIp, builderHostname;
    std::string hash;
    bool objectCache { false };
    int exitCode { 0 };
    size_t totalWritten { 0 };
    bool builderHasJSONDiagnostics { false };

    std::unique_ptr<Preprocessed> preprocessed;
    std::shared_ptr<CompilerArgs> compilerArgs;
    Watchdog *watchdog { nullptr };
    CompilerArgs::LocalReason localReason { CompilerArgs::Remote };

    struct CachedFile
    {
        std::string contents;
        std::vector<std::string> lines;
        size_t parsedIdx = 0;

        std::string line(size_t l);
    };

    std::unordered_map<std::string, CachedFile> fileCache;

    std::string commandLineAsString() const;

#if OPENSSL_VERSION_NUMBER >= 0x10100000L
    EVP_MD_CTX *sha1Context;
#else
    SHAstate_st sha1;
#endif

    void sha1Update(const void *data, size_t len)
    {
#if OPENSSL_VERSION_NUMBER >= 0x10100000L
        EVP_DigestUpdate(sha1Context, data, len);
#else
        SHA1_Update(&sha1, data, len);
#endif
    }

    void sha1Final(void *buf)
    {
#if OPENSSL_VERSION_NUMBER >= 0x10100000L
        unsigned int len;
        EVP_DigestFinal_ex(sha1Context, reinterpret_cast<unsigned char *>(buf), &len);
#else
        SHA1_Final(reinterpret_cast<unsigned char *>(buf), &sha1);
#endif
    }
};

Data &data();

extern const unsigned long long started;
extern const unsigned long long milliseconds_since_epoch;

std::mutex &mutex();
bool findCompiler(const std::string &preresolved);
std::string findInPath(const std::string &fn);
void parsePath(const char *path, std::string *basename, std::string *dirname);

inline void parsePath(const std::string &path, std::string *basename, std::string *dirname)
{
    return parsePath(path.c_str(), basename, dirname);
}

void writeStatistics();
[[noreturn]] void runLocal(const std::string &reason);
unsigned long long mono();
bool setFlag(int fd, uint32_t flag);
bool recursiveMkdir(const std::string &path, mode_t mode = S_IRWXU);
bool recursiveRmdir(const std::string &path);
std::string realpath(const std::string &path);
std::string cwd();
bool uncompressToFile(const std::string &fileName, FILE *f, const void *bytes, size_t len);
void checkInterfaces();

template <size_t StaticBufSize = 4096>
inline static std::string vformat(const char *format, va_list args)
{
    va_list copy;
    va_copy(copy, args);

    char buffer[StaticBufSize];
    const size_t size = ::vsnprintf(buffer, StaticBufSize, format, args);
    assert(size >= 0);
    std::string ret;
    if (size < StaticBufSize) {
        ret.assign(buffer, size);
    } else {
        ret.resize(size);
        ::vsnprintf(&ret[0], size + 1, format, copy);
    }
    va_end(copy);
    return ret;
}

template <size_t StaticBufSize = 4096>
inline std::string format(const char *fmt, ...) __attribute__((__format__(__printf__, 1, 2)));

template <size_t StaticBufSize>
inline std::string format(const char *fmt, ...)
{
    va_list args;
    va_start(args, fmt);
    std::string ret = vformat<StaticBufSize>(fmt, args);
    va_end(args);
    return ret;
}

enum CaseSensitivity
{
    CaseInsensitive,
    CaseSensitive
};

inline bool endsWith(const std::string &haystack, const std::string &needle, CaseSensitivity cs = CaseSensitive)
{
    if (needle.size() > haystack.size())
        return false;
    if (cs == CaseSensitive) {
        return !strcmp(haystack.c_str() + (haystack.length() - needle.length()), needle.c_str());
    } else {
        return !strcasecmp(haystack.c_str() + (haystack.length() - needle.length()), needle.c_str());
    }
}

inline std::string sha1(const std::string &str)
{
    std::string res(SHA_DIGEST_LENGTH, ' ');
    SHA1(reinterpret_cast<const unsigned char *>(str.c_str()), str.size(), reinterpret_cast<unsigned char *>(&res[0]));
    return res;
}

std::string base64(const std::string &src);
std::string uncolor(std::string src);

inline std::string toHex(const void *t, size_t s)
{
    std::string ret(s * 2, ' ');
    const unsigned char *in = reinterpret_cast<const unsigned char *>(t);
    const unsigned char hex[] = "0123456789ABCDEF";
    unsigned char *out = reinterpret_cast<unsigned char *>(&ret[0]);
    while (s--) {
        assert(in);
        assert(out);
        *out++ = hex[(*in) >> 4];
        assert(isprint(hex[(*in) >> 4]));

        assert(out);
        *out++ = hex[(*in) & 0x0F];
        assert(isprint(hex[(*in) & 0x0F]));
        ++in;
    }

    return ret;
}

inline std::string toHex(const std::string &src)
{
    return toHex(src.c_str(), src.size());
}

inline std::vector<std::string> split(const std::string &str, const std::string &delim)
{
    std::vector<std::string> ret;
    size_t start = 0U;
    size_t end = str.find(delim);
    while (end != std::string::npos) {
        ret.push_back(str.substr(start, end - start));
        start = end + delim.length();
        end = str.find(delim, start);
    }
    if (start < str.size()) {
        ret.push_back(str.substr(start));
    }
    return ret;
}

enum FileType
{
    File,
    Directory,
    Symlink,
    Invalid
};

inline FileType fileType(const std::string &path, struct stat *st = nullptr)
{
    struct stat dummy;
    struct stat &stat = st ? *st : dummy;
    memset(&stat, 0, sizeof(struct stat));
    if (lstat(path.c_str(), &stat)) {
        printf("ERR [%s] %d %s\n", path.c_str(), errno, strerror(errno));
        return Invalid;
    }

    if (S_ISLNK(stat.st_mode))
        return Symlink;
    if (S_ISDIR(stat.st_mode))
        return Directory;
    if (S_ISREG(stat.st_mode))
        return File;
    printf("BAD MODE %d\n", stat.st_mode);
    return Invalid;
}

template <typename T>
inline bool readFile(const std::string &fileName, T &t, bool *opened = nullptr, std::string *error = nullptr)
{
#ifdef READFILE_ERR
#error Do not define READFILE_ERR
#endif
#define READFILE_ERR(...) \
    do { \
        if (error) { \
            *error = Client::format(__VA_ARGS__); \
        } else { \
            ERROR(__VA_ARGS__); \
        } \
        if (f) { \
            fclose(f); \
        } \
        return false; \
    } while (false)

    FILE *f;
    do {
        f = fopen(fileName.c_str(), "r");
    } while (!f && errno == EINTR);

    if (opened)
        *opened = f;

    if (!f)
        READFILE_ERR("Failed to open %s for reading (%d %s)", fileName.c_str(), errno, strerror(errno));

    {
        int ret;
        EINTRWRAP(ret, fseek(f, 0, SEEK_END));
        if (ret)
            READFILE_ERR("Failed to fseek to end of %s (%d %s)", fileName.c_str(), errno, strerror(errno));
    }

    long size;
    EINTRWRAP(size, ftell(f));
    if (size < 0) {
        READFILE_ERR("Failed to ftell %s (%d %s)", fileName.c_str(), errno, strerror(errno));
        return false;
    }

    {
        int ret;
        EINTRWRAP(ret, fseek(f, 0, SEEK_SET));
        if (ret)
            READFILE_ERR("Failed to fseek to beginning of %s (%d %s)", fileName.c_str(), errno, strerror(errno));
    }

    t.resize(size);
    ssize_t read;
    EINTRWRAP(read, fread(&t[0], sizeof(char), t.size(), f));
    if (read != size)
        READFILE_ERR("Failed to read from %s (%d %s)", fileName.c_str(), errno, strerror(errno));

    fclose(f);

    return true;
}

enum class CompilerType
{
    Unknown,
    GCC,
    Clang,
    // Not a compiler, but its environment is described and distributed the
    // same way. Only ever the type of a cppcheck environment, never what the
    // daemon reports for a compiler.
    Cppcheck
};

const char *compilerTypeToString(CompilerType type);

struct CompilerInfo
{
    std::string hash;
    std::string input;
    CompilerType type { CompilerType::Unknown };

    struct Version
    {
        int major { 0 };
        int minor { 0 };
        int patch { 0 };
    } version;
};

// The arguments that make a builder running this same compiler, built for some
// other host, generate exactly the code the local compiler would: the target
// triple the driver settles on (with the deployment target baked in, and -arch
// applied), plus the Darwin linker and SDK versions and the sysroot recorded in
// the debug info, which the builder cannot derive itself because it never sees
// the SDK or the host linker. Obtained by
// asking the local driver what it would do (-###).
//
// Returns false, with *error set, when that cannot be determined; compile
// locally then rather than risk an object for the wrong target.
bool crossCompileArguments(std::vector<std::string> *args, std::string *error);
// The parsing half of crossCompileArguments, given the driver's -### output.
bool parseCrossCompileArguments(const std::string &driverOutput, std::vector<std::string> *args, std::string *error);

bool uploadEnvironment(SchedulerWebSocket *schedulerWebSocket, const std::string &tarball, const CompilerInfo &compilerInfo);
std::string prepareEnvironmentForUpload(std::string *dir, const CompilerInfo &compilerInfo);
// The pieces prepareEnvironmentForUpload is made of, for environments that are
// not a compiler's. writeEnvironmentInfo writes what becomes /etc/compiler_info:
// the metadata line the scheduler and builders read, then text for humans.
// createEnvironment runs create-fisk-env with args in dir and returns the
// tarball it made, or an empty string.
bool writeEnvironmentInfo(const std::string &file, const std::string &originalPath, const CompilerInfo &compilerInfo, const std::string &text);
std::string createEnvironment(const std::string &dir, const std::vector<std::string> &args);
bool isAtty();
std::string formatJSONDiagnostics(const std::string &json);
} // namespace Client

#endif /* CLIENT_H */
