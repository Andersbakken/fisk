#include "Client.h"
#include "Config.h"
#include "Cppcheck.h"
#include "DaemonSocket.h"
#include "Preprocessed.h"
#include "SchedulerWebSocket.h"
#include "Select.h"
#include <algorithm>
#include <climits>
#include <cstdlib>
#include <dirent.h>
#include <string.h>
#include <sys/file.h>
#include <unistd.h>
#ifdef __linux__
#include <sys/inotify.h>
#endif
#include <ifaddrs.h>
#include <process.hpp>
#include <sys/types.h>
#include <sys/wait.h>
#ifdef __APPLE__
#include <mach-o/dyld.h>
#include <mach/mach.h>
#include <mach/mach_time.h>
#endif

#define ZLIB_CONST
#include <zlib.h>

#ifdef __APPLE__
static const char *systemName = "Darwin x86_64";
#elif defined(__linux__) && (defined(__i686) || defined(__i386))
static const char *systemName = "Linux i686"
#elif defined(__linux__) && defined(__x86_64)
static const char *systemName = "Linux x86_64";
#else
#error unsupported platform
#endif

Client::Data::Data()
{
#if OPENSSL_VERSION_NUMBER >= 0x10100000L
    sha1Context = EVP_MD_CTX_new();
    EVP_MD_CTX_init(sha1Context);
    const EVP_MD *hashptr = EVP_get_digestbyname("SHA1");
    EVP_DigestInit_ex(sha1Context, hashptr, nullptr);
#else
    SHA1_Init(&sha1);
#endif
}

Client::Data::~Data()
{
#if OPENSSL_VERSION_NUMBER >= 0x10100000L
    EVP_MD_CTX_free(sha1Context);
#endif
}

static Client::Data sData;
const unsigned long long Client::started = Client::mono();
const unsigned long long Client::milliseconds_since_epoch = std::chrono::system_clock::now().time_since_epoch() / std::chrono::milliseconds(1);

Client::Data &Client::data()
{
    return sData;
}

std::string Client::Data::CachedFile::line(size_t l)
{
    while (lines.size() < l && parsedIdx < contents.size()) {
        assert(parsedIdx == 0 || contents[parsedIdx - 1] == '\n');
        size_t newline = contents.find('\n', parsedIdx);
        std::string line;
        if (newline == std::string::npos) {
            line = contents.substr(parsedIdx);
            parsedIdx = newline = contents.size();
        } else {
            line = contents.substr(parsedIdx, newline - parsedIdx);
            parsedIdx = newline + 1;
        }
        for (int i = static_cast<int>(line.size()) - 1; i >= 0; --i) {
            if (line[i] == '\t') {
                line[i] = ' ';
            }
        }
        // printf("Adding line %lu - %s\n", lines.size() + 1, line.c_str());
        lines.push_back(std::move(line));
    }
    assert(l > 0);
    --l; // 0 indexed here, 1-indexed in the diagnostics
    return l < lines.size() ? lines[l] : std::string();
}

static std::mutex sMutex;

std::mutex &Client::mutex()
{
    return sMutex;
}

enum CheckResult
{
    Stop,
    Continue
};

/*
  export COLOR_NC='\e[0m' # No Color
  export COLOR_BLACK='\e[0;30m'
  export COLOR_GRAY='\e[1;30m'
  export COLOR_RED='\e[0;31m'
  export COLOR_LIGHT_RED='\e[1;31m'
  export COLOR_GREEN='\e[0;32m'
  export COLOR_LIGHT_GREEN='\e[1;32m'
  export COLOR_BROWN='\e[0;33m'
  export COLOR_YELLOW='\e[1;33m'
  export COLOR_BLUE='\e[0;34m'
  export COLOR_LIGHT_BLUE='\e[1;34m'
  export COLOR_PURPLE='\e[0;35m'
  export COLOR_LIGHT_PURPLE='\e[1;35m'
  export COLOR_CYAN='\e[0;36m'
  export COLOR_LIGHT_CYAN='\e[1;36m'
  export COLOR_LIGHT_GRAY='\e[0;37m'
  export COLOR_WHITE='\e[1;37m'
*/

namespace {
enum class Color
{
    None,
    Black,
    Gray,
    Red,
    LightRed,
    Green,
    LightGreen,
    Brown,
    Yellow,
    Blue,
    LightBlue,
    Purple,
    LightPurple,
    Cyan,
    LightCyan,
    LightGray,
    White
};

#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wpedantic"

const char *colors[] = {
    "\e[0m", // None
    "\e[0;30m", // Black
    "\e[1;30m", // Gray
    "\e[0;31m", // Red
    "\e[1;31m", // LightRed
    "\e[0;32m", // Green
    "\e[1;32m", // LightGreen
    "\e[0;33m", // Brown
    "\e[1;33m", // Yellow
    "\e[0;34m", // Blue
    "\e[1;34m", // LightBlue
    "\e[0;35m", // Purple
    "\e[1;35m", // LightPurple
    "\e[0;36m", // Cyan
    "\e[1;36m", // LightCyan
    "\e[0;37m", // LightGray
    "\e[1;37m" // White
};

#pragma clang diagnostic pop

std::string colorize(const std::string &str, Color color, size_t start = 0, size_t length = std::string::npos)
{
    if (color == Color::None || !Config::color)
        return str;
    if (length == std::string::npos)
        length = str.size() - start;
    return (str.substr(0, start) + colors[static_cast<int>(color)] + str.substr(start, length) + colors[static_cast<int>(Color::None)] + str.substr(start + length));
}

const std::string lineFromFile(const std::string &file, int line)
{
    const bool exists = Client::data().fileCache.find(file) != Client::data().fileCache.end();
    Client::Data::CachedFile &ref = Client::data().fileCache[file];
    if (!exists) {
        Client::readFile(file, ref.contents);
    }
    return ref.line(line);
}

nlohmann::json resolve(nlohmann::json value, const std::vector<std::string> &children)
{
    for (size_t i = 0; i < children.size(); ++i) {
        if (value.is_object()) {
            auto it = value.find(children[i]);
            if (it == value.end()) {
                return nlohmann::json();
            }
            value = *it;
        } else {
            return nlohmann::json();
        }
    }
    return value;
}

std::string string(nlohmann::json value, const std::vector<std::string> &children)
{
    value = resolve(std::move(value), children);
    if (value.is_string())
        return value.get<std::string>();
    return std::string();
}

std::string string(const nlohmann::json &value, const std::string &child = std::string())
{
    return string(value, Client::split(child, "."));
}

int integer(nlohmann::json value, const std::vector<std::string> &children)
{
    value = resolve(std::move(value), children);
    if (value.is_number())
        return static_cast<int>(value.get<double>());
    return 0;
}

int integer(const nlohmann::json &value, const std::string &child = std::string())
{
    return integer(value, Client::split(child, "."));
}

void filter(const std::string &needle, std::string &output)
{
    size_t i = 0;
    while ((i = output.find(needle, i)) != std::string::npos) {
        if (!i || output[i - 1] == '\n') {
            size_t endLine = output.find("\n", i);
            if (endLine == std::string::npos) {
                output.erase(i);
            } else {
                output.erase(i, endLine - i + 1);
            }
        } else {
            ++i;
        }
    }
}

void filter(std::string &output)
{
    filter("COLLECT_", output);
    filter("InstalledDir: ", output);
    filter("Found candidate GCC installation: ", output);
    filter("Selected GCC installation: ", output);
}

std::string resolveSymlink(const std::string &link, const std::function<CheckResult(const std::string &)> &check)
{
    errno = 0;
    std::string l = link;
    while (true) {
        char buf[PATH_MAX + 1];
        const ssize_t ret = readlink(l.c_str(), buf, PATH_MAX);
        // printf("resolved %s to %s -> %zd %d %s\n", l.c_str(), ret > 0 ? std::string(buf, ret).c_str() : "<nut>", ret, errno,
        // strerror(errno));
        if (ret == -1) {
            if (errno != EINVAL) {
                ERROR("Failed to resolve symlink %s (%d %s)", link.c_str(), errno, strerror(errno));
            }
            break;
        }
        if (buf[0] != '/') {
            std::string dirname;
            Client::parsePath(l, nullptr, &dirname);
            if (!dirname.empty() && dirname[dirname.size() - 1] != '/')
                dirname += '/';
            l = dirname + std::string(buf, ret);
        } else {
            l.assign(buf, ret);
        }
        if (check(l) == Stop) {
            break;
        }
    }
    return l;
}

} // anonymous namespace

std::string Client::findInPath(const std::string &fn)
{
    assert(!fn.empty());
    assert(fn[0] != '/');
    const char *path = getenv("PATH");
    if (!path)
        return std::string();

    const char *begin = path, *end = nullptr;
    std::string exec;
    do {
        end = strchr(begin, ':');
        if (!end) {
            exec = begin;
        } else {
            exec.assign(begin, end - begin);
            begin = end + 1;
        }
        if (!exec.empty()) {
            if (exec[exec.size() - 1] != '/')
                exec += '/';
            exec += fn;
            if (!access(exec.c_str(), X_OK)) {
                std::string resolved = Client::realpath(exec);
                std::string basename;
                Client::parsePath(resolved, nullptr, &basename);
                if (basename != "fiskc") {
                    if (fileType(exec) == Symlink) {
                        char link[PATH_MAX + 1];
                        const ssize_t len = readlink(exec.c_str(), link, sizeof(link) - 1);
                        if (len < 0) {
                            ERROR("Can't follow symlink: %s (%d %s)", exec.c_str(), errno, strerror(errno));
                            exec.clear();
                            continue;
                        }
                        link[len] = '\0';
                        std::string linkedFile;
                        parsePath(link, &linkedFile, nullptr);
                        if (linkedFile == "icecc" || linkedFile == "fiskc") {
                            exec.clear();
                            continue;
                        }
                    }

                    break;
                }
            }
            exec.clear();
        }
    } while (end);
    return exec;
}

bool Client::findCompiler(const std::string &preresolved)
{
    Client::Data &data = Client::data();

    // printf("PATH %s\n", path);
    std::string exec;
    if (preresolved.empty()) {
        std::string fn;
        parsePath(data.argv[0], &fn, nullptr);
        exec = findInPath(fn);
    } else if (preresolved[0] != '/') {
        exec = findInPath(preresolved);
    } else {
        exec = preresolved;
    }

    if (exec.empty())
        return false;

    std::string base;
    parsePath(exec, &base, nullptr);
    if (base.find("g++") != std::string::npos || base.find("gcc") != std::string::npos) {
        data.resolvedCompiler = exec;
    } else {
        resolveSymlink(exec, [&data](const std::string &p) -> CheckResult {
            std::string b;
            parsePath(p, &b, nullptr);
            // Log::debug("GOT BASE %s", base.c_str());
            if (b.find("g++") != std::string::npos || b.find("gcc") != std::string::npos) {
                data.resolvedCompiler = p;
                return Stop;
            }
            return Continue;
        });
    }
    if (data.resolvedCompiler.empty())
        data.resolvedCompiler = exec;
    {
        auto findBuilderCompiler = [&data](const std::string &path) {
            size_t slash = path.rfind('/');
            if (slash == std::string::npos)
                slash = 0;
            const char *ch = &path[slash];
            while (*ch) {
                if (*ch == 'g') {
                    if (!strncmp(ch + 1, "++", 2)) {
                        data.builderCompiler = "/usr/bin/g++";
                        return true;
                    } else if (!strncmp(ch + 1, "cc", 2)) {
                        data.builderCompiler = "/usr/bin/gcc";
                        return true;
                    }
                } else if (*ch == 'c') {
                    if (!strncmp(ch + 1, "lang", 4)) {
                        if (!strncmp(ch + 5, "++", 2)) {
                            data.builderCompiler = "/usr/bin/clang++";
                            return true;
                        } else {
                            data.builderCompiler = "/usr/bin/clang";
                            return true;
                        }
                    }
                }
                ++ch;
            }
            return false;
        };
        if (!findBuilderCompiler(exec) && !findBuilderCompiler(data.resolvedCompiler) && !findBuilderCompiler(Client::realpath(exec)) && !findBuilderCompiler(Client::realpath(data.resolvedCompiler))) {
            if (exec.find("++") != std::string::npos) {
                findBuilderCompiler("g++");
            } else {
                findBuilderCompiler("gcc");
            }
        }
    }
    {
        const size_t slash = data.resolvedCompiler.rfind('/');
        if (slash != std::string::npos) {
            for (size_t i = slash + 2; i < data.resolvedCompiler.size(); ++i) {
                if (data.resolvedCompiler[i] == '+' && data.resolvedCompiler[i - 1] == '+') {
                    if (data.resolvedCompiler[i - 2] == 'c') {
                        data.resolvedCompiler[i - 1] = 'c';
                        data.resolvedCompiler.erase(i);
                    } else if (data.resolvedCompiler[i - 2] == 'g') {
                        if (i > 6 && !strncmp(data.resolvedCompiler.c_str() + i - 6, "clang", 5)) {
                            data.resolvedCompiler.erase(data.resolvedCompiler.begin() + i - 1, data.resolvedCompiler.begin() + i + 1);
                        } else {
                            data.resolvedCompiler[i - 1] = 'c';
                            data.resolvedCompiler[i] = 'c';
                        }
                    }
                }
            }
        }
    }
    // printf("RESULT %s %s %s\n", data.resolvedCompiler.c_str(), data.builderCompiler.c_str(), exec.c_str());

    if (exec.size() >= 5 && !strcmp(exec.c_str() + exec.size() - 5, "fiskc")) { // resolved to ourselves
        // printf("WE'RE HERE %s %s %s\n", exec.c_str(), data.builderCompiler.c_str(), data.resolvedCompiler.c_str());
        data.builderCompiler.clear();
        data.resolvedCompiler.clear();
        return false;
    }
    data.compiler = std::move(exec);
    struct stat st;
    return !stat(data.compiler.c_str(), &st) && (S_ISREG(st.st_mode) || S_ISLNK(st.st_mode));
}

void Client::parsePath(const char *path, std::string *basename, std::string *dirname)
{
    size_t lastSlash = std::string::npos;
    for (size_t i = 0; i < PATH_MAX && path[i]; ++i) {
        if (path[i] == '/' && path[i + 1])
            lastSlash = i;
    }
    if (basename) {
        *basename = lastSlash == std::string::npos ? path : path + lastSlash + 1;
    }
    if (dirname) {
        *dirname = lastSlash == std::string::npos ? std::string(".") : std::string(path, lastSlash + 1);
    }
}

bool Client::setFlag(int fd, uint32_t flag)
{
    int flags, r;

    if (flag & O_CLOEXEC) {
        EINTRWRAP(flags, fcntl(fd, F_GETFD, 0));
        if (flags == -1) {
            ERROR("Failed to read fd flags from %d %d %s", fd, errno, strerror(errno));
            return false;
        }
        EINTRWRAP(r, fcntl(fd, F_SETFD, flags | FD_CLOEXEC));
        if (r == -1) {
            ERROR("Failed to set FD_CLOEXEC on %d %d %s", fd, errno, strerror(errno));
            return false;
        }
        flag &= ~static_cast<uint32_t>(O_CLOEXEC);
        if (!flag)
            return true;
    }

    EINTRWRAP(flags, fcntl(fd, F_GETFL, 0));
    if (flags == -1) {
        ERROR("Failed to read flags from %d %d %s", fd, errno, strerror(errno));
        return false;
    }
    EINTRWRAP(r, fcntl(fd, F_SETFL, flags | flag));

    if (r == -1) {
        ERROR("Failed to set flag 0x%x on socket %d %d %s", flag, fd, errno, strerror(errno));
        return false;
    }
    return true;
}

bool Client::recursiveMkdir(const std::string &dir, mode_t mode)
{
    struct stat statBuf;
    if (!::stat(dir.c_str(), &statBuf))
        return true;

    std::string subdir = dir;
    if (subdir.size() < PATH_MAX && subdir.length()) {
        if (subdir[subdir.length() - 1] != '/')
            subdir += '/';
        for (size_t i = 1; i < subdir.length(); ++i) {
            if (subdir[i] == '/') {
                subdir[i] = 0;
                const int r = mkdir(subdir.c_str(), mode);
                if (r && errno != EEXIST && errno != EISDIR)
                    return false;
                subdir[i] = '/';
            }
        }
        return true;
    }
    return false;
}

bool Client::recursiveRmdir(const std::string &dir)
{
    DIR *d = opendir(dir.c_str());
    size_t path_len = dir.size();

    union
    {
        char buf[PATH_MAX];
        dirent dbuf;
    };

    if (!d) {
        return errno == ENOENT;
    }
    while (dirent *p = readdir(d)) {
        /* Skip the names "." and ".." as we don't want to recurse on them. */
        if (!strcmp(p->d_name, ".") || !strcmp(p->d_name, "..")) {
            continue;
        }

        const size_t len = path_len + strlen(p->d_name) + 2;
        char buffer[PATH_MAX];

        struct stat statbuf;
        snprintf(buffer, len, "%s/%s", dir.c_str(), p->d_name);
        if (!::stat(buffer, &statbuf)) {
            if (S_ISDIR(statbuf.st_mode)) {
                Client::recursiveRmdir(buffer);
            } else {
                unlink(buffer);
            }
        }
    }
    closedir(d);
    return ::rmdir(dir.c_str()) == 0;
}

void Client::writeStatistics()
{
    const Client::Data &data = Client::data();
    if (data.localReason == CompilerArgs::Local_Preprocess)
        return;
    const std::string file = Config::statisticsLog;
    if (file.empty())
        return;

    nlohmann::json stats = {
        { "start", static_cast<double>(Client::milliseconds_since_epoch / 1000.0) },
        { "end", static_cast<double>((Client::milliseconds_since_epoch + (Client::mono() - Client::started)) / 1000.0) }
    };
    if (data.compilerArgs) {
        const std::string sourceFile = data.compilerArgs->sourceFile();
        stats["sourceFile"] = sourceFile;
        struct stat st;
        if (!stat(sourceFile.c_str(), &st)) {
            stats["source_size"] = static_cast<int>(st.st_size);
        }
        int written = static_cast<int>(data.totalWritten);
        if (!written) {
            const std::string output = data.compilerArgs->output();
            if (!stat(output.c_str(), &st)) {
                written = static_cast<int>(st.st_size);
            }
        }
        if (written)
            stats["output_size"] = written;
    } else {
        stats["local"] = CompilerArgs::localReasonToString(data.localReason);
        stats["command_line"] = data.originalArgs;
    }
    stats["object_cache"] = data.objectCache;
    if (data.preprocessed) {
        stats["cpp_size"] = static_cast<int>(data.preprocessed->cppSize);
        stats["cpp_time"] = static_cast<int>(data.preprocessed->duration);
    }
    const std::string json = stats.dump();

    FILE *f = fopen(file.c_str(), "a+");
    if (!f) {
        ERROR("Failed to open %s for statistics log %d %s", file.c_str(), errno, strerror(errno));
        return;
    }
    int fd = fileno(f);

    errno = 0;
    ssize_t ret;
    EINTRWRAP(ret, flock(fd, LOCK_EX));
    if (ret) {
        ERROR("Failed to lock %s for writing %d %s", file.c_str(), errno, strerror(errno));
        fclose(f);
        return;
    }

    EINTRWRAP(ret, fwrite(json.c_str(), 1, json.size(), f));
    EINTRWRAP(ret, fwrite("\n", 1, 1, f));
    EINTRWRAP(ret, flock(fd, LOCK_UN));
    fclose(f);
}

static std::string argsAsString()
{
    const Client::Data &data = Client::data();
    std::string ret = data.compiler;
    for (int i = 1; i < data.argc; ++i) {
        ret += ' ';
        ret += data.argv[i];
    }
    return ret;
}

void Client::runLocal(const std::string &reason)
{
    if (Config::isCppcheck()) {
        // There is no compile to fall back to. Running locally means running
        // the same analysis here, which Cppcheck does without returning.
        Cppcheck::runLocal(reason);
    }
    checkInterfaces();
    const Client::Data &data = Client::data();
    DEBUG("Running local because %s\n%s", reason.c_str(), argsAsString().c_str());

    enum
    {
        Increment = 75000
    };

    auto run = [&data]() {
        char **argvCopy = new char *[data.argc + 1];
        argvCopy[0] = strdup(data.compiler.c_str());
        for (int i = 1; i < data.argc; ++i) {
            argvCopy[i] = data.argv[i];
        }
        argvCopy[data.argc] = nullptr;
        size_t micros = 0;
        while (true) {
            ::execv(data.compiler.c_str(), argvCopy);
            if (micros < Increment * 10)
                micros += Increment;
            fprintf(stderr, "Trying execv(%s) again in %zu ms errno: %d %s\n", data.compiler.c_str(), micros / 1000, errno, strerror(errno));
            usleep(75000);
        }
    };

    pid_t pid;
    size_t micros = 0;
    while (true) {
        pid = fork();
        if (pid == -1 && errno == EAGAIN) {
            if (micros < Increment * 10)
                micros += Increment;
            ERROR("Fork failed (%s) again errno: %d %s. Trying again... in %zums", data.compiler.c_str(), errno, strerror(errno), micros / 1000);
            usleep(static_cast<unsigned int>(micros));
        } else {
            break;
        }
    }
    if (pid == -1) { // errpr
        ERROR("Failed to fork: %d %s", errno, strerror(errno));
        run();
        exit(101);
    } else if (pid == 0) { // child
        run();
        exit(102);
    } else { // parent
        int ret, status;
        EINTRWRAP(ret, waitpid(pid, &status, 0));
        writeStatistics();
        if (WIFEXITED(status))
            _exit(WEXITSTATUS(status));
        _exit(103);
    }
}

static bool gettime(struct timeval *time)
{
#if defined(__APPLE__)
    static mach_timebase_info_data_t info;
    static bool first = true;
    unsigned long long machtime = mach_absolute_time();
    if (first) {
        first = false;
        mach_timebase_info(&info);
    }
    machtime = machtime * info.numer / (info.denom * 1000); // microseconds
    time->tv_sec = static_cast<long>(machtime / 1000000);
    time->tv_usec = machtime % 1000000;
#elif defined(__linux__)
    timespec spec;
    const clockid_t cid = CLOCK_MONOTONIC_RAW;
    const int ret = ::clock_gettime(cid, &spec);
    if (ret == -1) {
        memset(time, 0, sizeof(timeval));
        return false;
    }
    time->tv_sec = spec.tv_sec;
    time->tv_usec = spec.tv_nsec / 1000;
#else
#error No gettime() implementation
#endif
    return true;
}

unsigned long long Client::mono()
{
    timeval time;
    if (gettime(&time)) {
        return (time.tv_sec * static_cast<uint64_t>(1000)) + (time.tv_usec / static_cast<uint64_t>(1000));
    }
    return 0;
}

const char *Client::compilerTypeToString(CompilerType type)
{
    switch (type) {
        case CompilerType::Unknown:
            return "unknown";
        case CompilerType::GCC:
            return "gcc";
        case CompilerType::Clang:
            return "clang";
        case CompilerType::Cppcheck:
            return "cppcheck";
    }
    assert(0 && "Impossible impossibility");
    return "";
}

std::string Client::realpath(const std::string &path)
{
    char buf[PATH_MAX + 1];
    if (::realpath(path.c_str(), buf)) {
        return buf;
    }
    return std::string();
}

// The logical working directory, preferring $PWD over getcwd() when the two
// name the same directory.
//
// getcwd() always returns the path with symlinks resolved, so a build that cds
// into a stable alias -- say builds/flavor -> builds/linux-x86_64-VULKAN-Coverage
// -- still sees the flavor-specific name here. That name becomes DW_AT_comp_dir
// and part of the object-cache key, so two builds that differ only by which
// directory they ran in stop sharing cache entries and their debug info names a
// directory particular to one of them.
//
// $PWD is only trusted after confirming it refers to the same directory: it is
// inherited from the environment, so a stale or hostile value must not be able
// to claim we compiled somewhere we did not. Comparing st_dev/st_ino means we
// accept it exactly when it is a genuine alias -- a different path for the
// directory we are actually in.
std::string Client::cwd()
{
    char buf[PATH_MAX];
    const char *cwd = getcwd(buf, sizeof(buf));
    std::string ret = cwd ? std::string(cwd) : std::string();

    const char *pwd = getenv("PWD");
    if (pwd && pwd[0] == '/' && ret != pwd) {
        struct stat pwdStat, dotStat;
        if (!stat(pwd, &pwdStat) && !stat(".", &dotStat) && pwdStat.st_dev == dotStat.st_dev && pwdStat.st_ino == dotStat.st_ino) {
            DEBUG("Using logical cwd %s instead of %s", pwd, ret.c_str());
            ret = pwd;
        }
    }
    return ret;
}

bool Client::uncompressToFile(const std::string &fileName, FILE *f, const void *bytes, size_t len)
{
    DEBUG("Uncompressing %zu bytes to file %s", len, fileName.c_str());
    z_stream zctx;
    zctx.zalloc = nullptr;
    zctx.zfree = nullptr;
    zctx.opaque = nullptr;
    zctx.avail_in = 0;
    zctx.next_in = nullptr;
    int ret = inflateInit2(&zctx, MAX_WBITS + 16);
    if (ret != Z_OK) {
        ERROR("Failed to inflateInit2 -> %d", ret);
        return false;
    }

    zctx.next_in = static_cast<const Bytef *>(bytes);
    zctx.avail_in = static_cast<uint32_t>(len);

    // temporary buffer for deflated data
    unsigned char buffer[16384];

    int zerr = 0;
    do {
        // point context at the output buffer
        zctx.next_out = buffer;
        zctx.avail_out = sizeof(buffer);

        zerr = ::inflate(&zctx, Z_SYNC_FLUSH);
        if ((zerr != Z_OK) && (zerr != Z_STREAM_END)) {
            inflateEnd(&zctx); // don't leak the context memory
            ERROR("uncompress failed (input %zu bytes): %d %s", len, zerr, zError(zerr));
            return false;
        }

        // output processed data to dst std::string
        const size_t processed = sizeof(buffer) - zctx.avail_out;
        if (fwrite(buffer, 1, processed, f) != processed) {
            ERROR("Failed to write to file %d %s", errno, strerror(errno));
            inflateEnd(&zctx); // don't leak the context memory
            return false;
        }
    } while (zerr != Z_STREAM_END);

    // free context memory
    inflateEnd(&zctx);

    return true;
}

void Client::checkInterfaces()
{
    if ((*Config::schedulerInterface).empty() && (*Config::builderInterface).empty()) {
        return;
    }

    std::string schedulerInterface = Config::schedulerInterface;
    std::string builderInterface = Config::builderInterface;

    struct ifaddrs *ifaddr, *ifa;
    if (getifaddrs(&ifaddr) == -1) {
        ERROR("Failed to get network interfaces: %d %s", errno, strerror(errno));
        return;
    }

    for (ifa = ifaddr; ifa != nullptr; ifa = ifa->ifa_next) {
        if (!ifa->ifa_addr) {
            continue;
        }

        if (ifa->ifa_name == nullptr) {
            continue;
        }

        if (schedulerInterface == ifa->ifa_name) {
            schedulerInterface.clear();
        } else if (builderInterface == ifa->ifa_name) {
            builderInterface.clear();
        }
        if (schedulerInterface.empty() && builderInterface.empty()) {
            break;
        }
    }

    freeifaddrs(ifaddr);

    if (!schedulerInterface.empty()) {
        ERROR("Scheduler interface %s not found", schedulerInterface.c_str());
    }

    if (!builderInterface.empty()) {
        ERROR("Builder interface %s not found", builderInterface.c_str());
    }
}

std::string Client::base64(const std::string &src)
{
    BIO *b64 = BIO_new(BIO_f_base64());
    BIO_set_flags(b64, BIO_FLAGS_BASE64_NO_NL);
    BIO *sink = BIO_new(BIO_s_mem());
    BIO_push(b64, sink);
    BIO_write(b64, &src[0], static_cast<int>(src.size()));
    BIO_flush(b64);
    const char *encoded;
    const long len = BIO_get_mem_data(sink, &encoded);
    std::string ret(encoded, len);
    BIO_free(b64);
    BIO_free(sink);
    return ret;
}

std::string Client::uncolor(std::string str)
{
    size_t last = 0;
    while (true) {
        last = str.find("\x1b", last);
        // printf("Found one at %zu (%zu)\n", last, str.size());
        if (last == std::string::npos)
            break;
        const size_t end = std::min(str.find("m", last), str.find("K", last));
        if (end == std::string::npos)
            break;
        str.erase(last, end - last + 1);
    }
    return str;
}

// Split one line of clang's -### output into arguments. The driver prints every
// argument in double quotes with \, " and $ escaped by a backslash.
static std::vector<std::string> splitDriverLine(const std::string &line)
{
    std::vector<std::string> ret;
    size_t i = 0;
    const size_t size = line.size();
    while (i < size) {
        while (i < size && (line[i] == ' ' || line[i] == '\t'))
            ++i;
        if (i == size)
            break;
        std::string arg;
        if (line[i] == '"') {
            ++i;
            while (i < size && line[i] != '"') {
                if (line[i] == '\\' && i + 1 < size)
                    ++i;
                arg += line[i++];
            }
            ++i; // closing quote
        } else {
            while (i < size && line[i] != ' ' && line[i] != '\t')
                arg += line[i++];
        }
        ret.push_back(std::move(arg));
    }
    return ret;
}

bool Client::parseCrossCompileArguments(const std::string &driverOutput, std::vector<std::string> *args, std::string *error)
{
    std::vector<std::string> job;
    size_t start = 0;
    while (start < driverOutput.size()) {
        size_t end = driverOutput.find('\n', start);
        if (end == std::string::npos)
            end = driverOutput.size();
        std::vector<std::string> line = splitDriverLine(driverOutput.substr(start, end - start));
        start = end + 1;
        if (line.size() < 2 || (line[1] != "-cc1" && line[1] != "-cc1as"))
            continue;
        if (!job.empty()) {
            // Offloading (CUDA, HIP, OpenMP) compiles for several targets in one
            // go. One --target cannot describe that.
            *error = "the driver runs more than one compile job";
            return false;
        }
        job = std::move(line);
    }
    if (job.empty()) {
        *error = "no compile job in the driver's -### output";
        return false;
    }

    std::string triple, linkerVersion, sdkVersion, sysroot;
    for (size_t i = 2; i < job.size(); ++i) {
        const std::string &arg = job[i];
        if (arg == "-triple" && i + 1 < job.size()) {
            triple = job[++i];
        } else if (arg == "-target-linker-version" && i + 1 < job.size()) {
            linkerVersion = job[++i];
        } else if (arg == "-isysroot" && i + 1 < job.size()) {
            sysroot = job[++i];
        } else if (!arg.compare(0, 20, "-target-sdk-version=")) {
            sdkVersion = arg.substr(20);
        }
    }
    if (triple.empty()) {
        *error = "no -triple in the driver's compile job";
        return false;
    }

    args->clear();
    args->push_back("--target=" + triple);
    // Only Darwin toolchains pass these. The linker version steers code
    // generation (objc_msgSend stubs), the SDK version ends up in the object's
    // LC_BUILD_VERSION. Locally they come from the host linker and the SDK, and
    // the builder has neither.
    if (!linkerVersion.empty())
        args->push_back("-mlinker-version=" + linkerVersion);
    if (!sdkVersion.empty()) {
        // There is no driver spelling for this; the driver only ever reads it
        // out of the SDK.
        args->push_back("-Xclang");
        args->push_back("-target-sdk-version=" + sdkVersion);
    }
    // The builder strips -isysroot, which is right for preprocessing but the
    // sysroot also lands in the debug info (DW_AT_LLVM_sysroot, which LLDB uses
    // to find the SDK). Handing it to cc1 directly restores that without the
    // driver going looking for a directory the builder does not have. The
    // source is already preprocessed, so nothing gets searched in it.
    if (!sysroot.empty()) {
        args->push_back("-Xclang");
        args->push_back("-isysroot");
        args->push_back("-Xclang");
        args->push_back(sysroot);
        // With no sysroot for the driver, the builder's clang falls back to the
        // bare /usr/include and /usr/local/include; with one for cc1 it then
        // warns that those are unsafe for cross compilation (on under
        // -Weverything). Nothing is looked up in them since the input is
        // preprocessed, so it is noise, and it would print for every job.
        args->push_back("-Wno-poison-system-directories");
    }
    return true;
}

bool Client::crossCompileArguments(std::vector<std::string> *args, std::string *error)
{
    const Client::Data &data = Client::data();
    // The command line we would exec locally, so the driver resolves the target
    // from exactly what the user asked for: -target, -arch, -m*-version-min,
    // -isysroot, SDKROOT, MACOSX_DEPLOYMENT_TARGET and any config file.
    std::vector<std::string> argv;
    argv.reserve(data.argc + 1);
    argv.push_back(data.compiler);
    for (int i = 1; i < data.argc; ++i) {
        argv.push_back(data.argv[i]);
    }
    argv.push_back("-###");

    std::string output;
    TinyProcessLib::Process proc(
        argv,
        std::string(),
        [&output](const char *bytes, size_t n) {
        output.append(bytes, n);
    },
        [&output](const char *bytes, size_t n) {
        output.append(bytes, n);
    });
    const int exitStatus = proc.get_exit_status();
    if (exitStatus) {
        *error = Client::format("%s -### exited with %d: %s", data.compiler.c_str(), exitStatus, output.c_str());
        return false;
    }
    if (!parseCrossCompileArguments(output, args, error)) {
        VERBOSE("Driver output:\n%s", output.c_str());
        return false;
    }
    return true;
}

static nlohmann::json compilerInfoJSON(const Client::CompilerInfo &compilerInfo)
{
    return {
        { "hash", compilerInfo.hash },
        { "input", compilerInfo.input },
        { "type", Client::compilerTypeToString(compilerInfo.type) },
        { "version",
          { { "major", compilerInfo.version.major },
            { "minor", compilerInfo.version.minor },
            { "patch", compilerInfo.version.patch } } }
    };
}

static constexpr int EnvironmentInfoVersion = 2;

bool Client::uploadEnvironment(SchedulerWebSocket *schedulerWebSocket, const std::string &tarball, const CompilerInfo &compilerInfo)
{
    const Client::Data &data = Client::data();

    FILE *f = fopen(tarball.c_str(), "r");
    if (!f) {
        ERROR("Failed to open %s for reading: %d %s", tarball.c_str(), errno, strerror(errno));
        return false;
    }
    struct stat st;
    if (stat(tarball.c_str(), &st)) {
        ERROR("Failed to stat %s: %d %s", tarball.c_str(), errno, strerror(errno));
        fclose(f);
        return false;
    }
    {
        nlohmann::json msg = {
            { "type", "uploadEnvironment" },
            { "hash", data.hash },
            { "bytes", static_cast<int>(st.st_size) },
            { "environmentInfoVersion", EnvironmentInfoVersion },
            { "compilerInfo", compilerInfoJSON(compilerInfo) }
        };

        std::string json = msg.dump();
        schedulerWebSocket->send(WebSocket::Text, json.c_str(), json.size());
        Select select;
        select.add(schedulerWebSocket);
        char buf[1024 * 256];
        size_t sent = 0;
        do {
            const size_t chunkSize = std::min(static_cast<size_t>(st.st_size - sent), sizeof(buf));
            if (fread(buf, 1, chunkSize, f) != chunkSize) {
                ERROR("Failed to read from %s: %d %s", tarball.c_str(), errno, strerror(errno));
                fclose(f);
                return false;
            }
            schedulerWebSocket->send(WebSocket::Binary, buf, chunkSize);
            DEBUG("Sending %zu bytes %zu/%zu sent", chunkSize, sent, static_cast<size_t>(st.st_size));
            while (schedulerWebSocket->hasPendingSendData() && schedulerWebSocket->state() == SchedulerWebSocket::ConnectedWebSocket)
                select.exec();
            sent += chunkSize;
        } while (sent < static_cast<size_t>(st.st_size) && schedulerWebSocket->state() == SchedulerWebSocket::ConnectedWebSocket);
    }
    fclose(f);
    return schedulerWebSocket->state() == SchedulerWebSocket::ConnectedWebSocket;
}

extern "C" const unsigned char create_fisk_env[];
extern "C" const unsigned create_fisk_env_size;

bool Client::writeEnvironmentInfo(const std::string &file, const std::string &originalPath, const CompilerInfo &compilerInfo, const std::string &text)
{
    const Client::Data &data = Client::data();
    FILE *f = fopen(file.c_str(), "w");
    if (!f) {
        ERROR("Failed to create info file: %s %d %s", file.c_str(), errno, strerror(errno));
        return false;
    }

    const std::string metadataLine = nlohmann::json {
        { "environmentInfoVersion", EnvironmentInfoVersion },
        { "hash", data.hash },
        { "system", systemName },
        { "originalPath", originalPath },
        { "compilerInfo", compilerInfoJSON(compilerInfo) }
    }.dump() +
        "\n";
    if (fwrite(metadataLine.data(), 1, metadataLine.size(), f) != metadataLine.size()) {
        ERROR("Failed to write compiler metadata to %s: %d %s", file.c_str(), errno, strerror(errno));
        fclose(f);
        return false;
    }

    ssize_t w;
    EINTRWRAP(w, fwrite(text.c_str(), 1, text.size(), f));
    if (w != static_cast<ssize_t>(text.size())) {
        ERROR("Failed to write to %s: %d %s", file.c_str(), errno, strerror(errno));
        fclose(f);
        return false;
    }
    fclose(f);
    return true;
}

std::string Client::createEnvironment(const std::string &dir, const std::vector<std::string> &args)
{
    std::string stdOut, stdErr;
    TinyProcessLib::Process proc(
        "bash",
        dir,
        [&stdOut](const char *bytes, size_t n) {
        stdOut.append(bytes, n);
            // printf("%s", std::string(bytes, n).c_str());
        if (Log::minLogLevel <= Log::Debug)
            Log::log(Log::Debug, std::string(bytes, n), Log::NoTrailingNewLine);
    },
        [&stdErr](const char *bytes, size_t n) {
        stdErr.append(bytes, n);
            // fprintf(stderr, "%s", std::string(bytes, n).c_str());
        if (Log::minLogLevel <= Log::Debug)
            Log::log(Log::Debug, std::string(bytes, n), Log::NoTrailingNewLine);
    },
        true);

    // The script turns ARG1..ARGn back into its positional parameters.
    std::string exports, commandLine;
    for (size_t i = 0; i < args.size(); ++i) {
        exports += Client::format("export ARG%zu=%s\n", i + 1, args[i].c_str());
        commandLine += ' ' + args[i];
    }
    proc.write(exports);
    proc.write(reinterpret_cast<const char *>(create_fisk_env), create_fisk_env_size);
    DEBUG("Running create-fisk-env%s", commandLine.c_str());
    proc.close_stdin();
    const int exit_status = proc.get_exit_status();
    if (exit_status) {
        ERROR("Failed to run create-fisk-env: %s", stdErr.c_str());
        return std::string();
    }
    if (stdOut.size() > 1 && stdOut[stdOut.size() - 1] == '\n')
        stdOut.resize(stdOut.size() - 1);
    const size_t idx = stdOut.rfind("\ncreating ");
    if (idx == std::string::npos) {
        ERROR("Failed to parse stdout of create-fisk-env:\n%s", stdOut.c_str());
        return std::string();
    }
    return Client::format("%s/%s", dir.c_str(), stdOut.substr(idx + 10).c_str());
}

std::string Client::prepareEnvironmentForUpload(std::string *directory, const CompilerInfo &compilerInfo)
{
    const Client::Data &data = Client::data();

    if (compilerInfo.type == CompilerType::Unknown) {
        ERROR("Cannot create a distributed environment for an unknown compiler type");
        return std::string();
    }

    char dir[PATH_MAX];
    strcpy(dir, "/tmp/fisk-env-XXXXXX");
    if (!mkdtemp(dir)) {
        ERROR("Failed to mkdtemp %d %s", errno, strerror(errno));
        return std::string();
    }
    *directory = dir;

    // printf("GOT DIR %s\n", dir);

    const std::string info = Client::format("%s/compiler-info_%s", dir, data.hash.c_str());
    std::string stdOut, stdErr;
    {
        TinyProcessLib::Process proc(
            data.resolvedCompiler + " -v",
            dir,
            [&stdOut](const char *bytes, size_t n) {
            stdOut.append(bytes, n);
        },
            [&stdErr](const char *bytes, size_t n) {
            stdErr.append(bytes, n);
        });
        const int exit_status = proc.get_exit_status();
        if (exit_status) {
            ERROR("Failed to run %s -v\n%s", data.resolvedCompiler.c_str(), stdErr.c_str());
            return std::string();
        }
    }
    stdOut += stdErr;
    filter(stdOut);
    if (!writeEnvironmentInfo(info, data.resolvedCompiler, compilerInfo, stdOut)) {
        return std::string();
    }

    return createEnvironment(dir, { data.resolvedCompiler, "--addfile", info + ":/etc/compiler_info" });
}

bool Client::isAtty()
{
    if (!isatty(STDOUT_FILENO)) {
        return false;
    }
    const char *term = getenv("TERM");
    if (!term || strcasecmp(term, "dumb")) {
        return true;
    }
    return false;
}

std::string Client::Data::commandLineAsString() const
{
    std::string ret;
    if (compilerArgs) {
        for (const std::string &arg : compilerArgs->commandLine) {
            if (ret.size())
                ret += ' ';
            ret += arg;
        }
    } else {
        ret = "none";
    }
    return ret;
}

namespace {
int kindScore(const std::string &kind)
{
    if (kind == "error")
        return 1;
    return 0;
}
} // anonymous namespace

std::string Client::formatJSONDiagnostics(const std::string &str)
{
    if (Config::jsonDiagnosticsRaw) {
        return str;
    }
    const nlohmann::json parsed = nlohmann::json::parse(str, nullptr, false);
    if (parsed.is_discarded() || !parsed.is_array()) {
        return str;
    }

    if (parsed.empty())
        return std::string();

    std::string ret;
    ret.reserve(parsed.size() * 256);

    std::function<void(const nlohmann::json &)> print = [&print, &ret](const nlohmann::json &item) {
        const std::string kind = string(item, "kind");
        Color color = Color::None;
        if (Config::color) {
            if (kind == "error") {
                color = Color::LightRed;
            } else if (kind == "note") {
                color = Color::LightCyan;
            } else {
                color = Color::LightPurple;
            }
        }
        std::vector<nlohmann::json> locations, fixits, children;
        {
            auto itLoc = item.is_object() ? item.find("locations") : item.end();
            if (itLoc != item.end() && itLoc->is_array())
                locations = std::vector<nlohmann::json>(itLoc->begin(), itLoc->end());
            auto itFix = item.is_object() ? item.find("fixits") : item.end();
            if (itFix != item.end() && itFix->is_array())
                fixits = std::vector<nlohmann::json>(itFix->begin(), itFix->end());
            auto itChild = item.is_object() ? item.find("children") : item.end();
            if (itChild != item.end() && itChild->is_array()) {
                children = std::vector<nlohmann::json>(itChild->begin(), itChild->end());
                std::sort(children.begin(), children.end(), [](const nlohmann::json &l, const nlohmann::json &r) -> bool {
                    return kindScore(string(l, "kind")) > kindScore(string(r, "kind"));
                });
            }
        }
        if (!locations.empty()) {
            const nlohmann::json &loc = locations[0];
            const std::string file = string(loc, "caret.file");
            const int caretLine = integer(loc, "caret.line");
            const int caretColumn = integer(loc, "caret.column");
            int finishCol = integer(loc, "finish.column");
            int startCol = 0;
            auto startIt = loc.is_object() ? loc.find("start") : loc.end();
            if (startIt != loc.end() && startIt->is_object()) {
                startCol = integer(loc, "start.column");
            }
            if (!startCol) {
                startCol = caretColumn;
            }
            if (!finishCol) {
                finishCol = startCol;
            }
            const std::string message = string(item, "message");
            std::string option = string(item, "option");
            if (!option.empty()) {
                option = " [" + option + ']';
            }

            ret += Client::format("%s:%d:%d: %s: %s%s\n", file.c_str(), caretLine, caretColumn, colorize(kind, color).c_str(), message.c_str(), option.c_str());
            std::string srcLine = lineFromFile(file, caretLine);
            if (!srcLine.empty()) {
                ret += colorize(srcLine, color, startCol - 1, finishCol - startCol + 1) + '\n';
            }
            std::string caret(startCol - 1, ' ');
            std::string tmp;
            for (int i = startCol; i < finishCol + 1; ++i) {
                tmp += i == caretColumn ? '^' : '~';
            }
            caret += colorize(tmp, color);
            caret += "\n";
            ret += caret;
            if (!fixits.empty()) {
                const int fixitStart = integer(fixits[0], "start.column");
                const int fixitEnd = integer(fixits[0], "next.column"); // weird
                const std::string replacement = string(fixits[0], "string");
                if (!replacement.empty() && fixitStart != 0 && fixitEnd != 0) {
                    ret += std::string(fixitStart - 1, ' ') + colorize(replacement, color) + '\n';
                }
            }
        }
        for (const nlohmann::json &child : children) {
            print(child);
        }
    };

    for (const nlohmann::json &item : parsed) {
        print(item);
    }

    return ret;
}
