#include <climits>
#include <csignal>
#include <cstdlib>
#include <cstring>
#include <execinfo.h>
#include <unistd.h>
#include <variant>
#ifdef __linux__
#include <sys/prctl.h>
#endif

#include "BuilderWebSocket.h"
#include "Client.h"
#include "CompilerArgs.h"
#include "Config.h"
#include "Cppcheck.h"
#include "DaemonSocket.h"
#include "Log.h"
#include "Preprocessed.h"
#include "SchedulerWebSocket.h"
#include "Select.h"
#include "Watchdog.h"
#include "WebSocket.h"

static unsigned long long preprocessedDuration = 0;
static unsigned long long preprocessedSlotDuration = 0;
extern "C" const char *npm_version;
static std::string schedulerUrl();
static int clientVerify();

static int clampToInt(unsigned long long value)
{
    return value > static_cast<unsigned long long>(INT_MAX) ? INT_MAX : static_cast<int>(value);
}

template <typename T>
static std::variant<std::unique_ptr<T>, std::string> connectWebSocketWithRetry(Select &select,
                                                                               const std::string &url,
                                                                               const std::string &iface,
                                                                               const std::map<std::string, std::string> &headers,
                                                                               const char *name)
{
    Watchdog *watchdog = Client::data().watchdog;
    const size_t maxAttempts = Config::websocketConnectAttempts;
    const unsigned long long backoffMs = Config::websocketConnectBackoff;
    size_t attempt = 0;
    std::unique_ptr<T> websocket;
    do {
        if (websocket) {
            select.remove(websocket.get());
            websocket.reset();
            if (backoffMs) {
                // Exponential backoff: base, 2x, 4x, ..., capped at 64x base.
                size_t shift = attempt - 1;
                if (shift > 6)
                    shift = 6;
                const unsigned long long delay = backoffMs << shift;
                const unsigned long long deadline = Client::mono() + delay;
                DEBUG("Backing off %llu ms before %s connect attempt %zu", delay, name, attempt + 1);
                // Loop because select.exec returns as soon as any fd fires; going
                // through select at all is what keeps the watchdog able to fire.
                for (unsigned long long now = Client::mono(); now < deadline && !watchdog->timedOut(); now = Client::mono()) {
                    select.exec(clampToInt(deadline - now));
                }
                if (watchdog->timedOut()) {
                    DEBUG("Have to run locally because we timed out during %s backoff", name);
                    return std::string("watchdog ") + name + " backoff";
                }
            }
        }
        websocket = std::make_unique<T>();
        ++attempt;
        if (!websocket->connect(url, headers, iface)) {
            DEBUG("Have to run locally because %s connect failed", name);
            return std::string(name) + " connect error";
        }

        select.add(websocket.get());
        DEBUG("Starting %s websocket", name);
        // Separate from the stage watchdog on purpose: a dropped SYN just retransmits
        // (1s, 3s, 7s, 15s), so the coarse stage budget gets burned in full, per
        // translation unit, before we fall back to compiling locally.
        const unsigned long long handshakeTimeout = Config::websocketHandshakeTimeout;
        const unsigned long long handshakeDeadline = handshakeTimeout ? Client::mono() + handshakeTimeout : 0;
        bool handshakeTimedOut = false;
        while (!websocket->connectFinished() && !watchdog->timedOut() && websocket->state() >= WebSocket::None && websocket->state() <= WebSocket::ConnectedWebSocket) {
            int timeout = -1;
            if (handshakeDeadline && websocket->state() != WebSocket::ConnectedWebSocket) {
                const unsigned long long now = Client::mono();
                if (now >= handshakeDeadline) {
                    handshakeTimedOut = true;
                    break;
                }
                timeout = clampToInt(handshakeDeadline - now);
            }
            select.exec(timeout);
        }

        if (watchdog->timedOut()) {
            DEBUG("Have to run locally because we timed out trying to connect to %s", name);
            return std::string("watchdog ") + name + " connect";
        }

        // A handshake timeout means our packets are being dropped rather than
        // rejected, so retrying just black-holes another handshake budget. Retries
        // are for failures that come back fast (a RST while the scheduler restarts).
        if (handshakeTimedOut) {
            WARN("Timed out after %llums waiting for the %s websocket handshake, state %d, running locally",
                 handshakeTimeout,
                 name,
                 static_cast<int>(websocket->state()));
            return std::string(name) + " handshake timeout";
        }

        if (!websocket->connectFinished() && maxAttempts && attempt >= maxAttempts) {
            DEBUG("Have to run locally after %zu %s connect attempt%s", attempt, name, attempt == 1 ? "" : "s");
            return std::string(name) + " connect attempts exhausted";
        }
    } while (!websocket->connectFinished());
    return websocket;
}

// Built from the very headers the direct connection would have sent, so the two
// ways of asking for a builder cannot drift apart.
static nlohmann::json builderRequest(const std::map<std::string, std::string> &headers, const std::string &schedulerUrl)
{
    auto header = [&headers](const char *name) -> std::string {
        const auto it = headers.find(name);
        return it == headers.end() ? std::string() : it->second;
    };

    nlohmann::json request = nlohmann::json::object();
    request["scheduler"] = schedulerUrl;
    request["configVersion"] = static_cast<int>(Config::Version);
    request["environment"] = header("x-fisk-environments");
    request["sourceFile"] = header("x-fisk-sourcefile");
    request["npmVersion"] = header("x-fisk-npm-version");

    static const std::pair<const char *, const char *> optional[] = {
        { "sha1", "x-fisk-sha1" },
        { "name", "x-fisk-client-name" },
        { "user", "x-fisk-user" },
        { "hostname", "x-fisk-client-hostname" },
        { "builder", "x-fisk-builder" },
        { "labels", "x-fisk-builder-labels" },
        { "crossCompile", "x-fisk-cross-compile" }
    };
    for (const auto &pair : optional) {
        const std::string value = header(pair.second);
        if (!value.empty()) {
            request[pair.first] = value;
        }
    }
    return request;
}

int main(int argc, char **argv)
{
    if (getenv("FISKC_INVOKED")) {
        fprintf(stderr, "Recursive invocation of fiskc detected.\n");
        return 104;
    }
    setenv("FISKC_INVOKED", "1", 1);
    // usleep(500 * 1000);
    // return 0;
    std::atexit([]() {
        Client::Data &data = Client::data();
        if (Log::minLogLevel <= Log::Warn) {
            std::string str = Client::format("since epoch: %llu preprocess time: %llu (slot time: %llu)", Client::milliseconds_since_epoch, preprocessedDuration, preprocessedSlotDuration);
            for (size_t i = Watchdog::ConnectedToScheduler; i <= Watchdog::Finished; ++i) {
                str += Client::format("\n %s: %llu (%llu)", Watchdog::stageName(static_cast<Watchdog::Stage>(i)), data.watchdog->timings[i] - data.watchdog->timings[i - 1], data.watchdog->timings[i] - Client::started);
            }
            Log::log(Log::Warn, str);
        }
        delete data.watchdog;
        Log::shutdown();
    });

    if (!Config::init(argc, argv) && !Config::help) {
        return 105;
    }

    if (Config::help && !Config::help.isAmbiguous()) {
        Config::usage(stdout);
        return 0;
    }

    if (Config::version && !Config::version.isAmbiguous()) {
        printf("%s\n", npm_version);
        return 0;
    }

    std::string clientName = Config::name;

    Log::Level level = Log::Error;
    const std::string logLevel = Config::logLevel;
    if (!logLevel.empty()) {
        bool ok;
        level = Log::stringToLevel(logLevel.c_str(), &ok);
        if (!ok) {
            fprintf(stderr, "Invalid log level: %s (\"Verbose\", \"Debug\", \"Warn\", \"Error\" \"Fatal\" or \"Silent\")\n", logLevel.c_str());
            return 106;
        }
    }
    if (Config::verbose) {
        level = Log::Verbose;
    } else if (Config::debug) {
        level = Log::Debug;
    }
    std::string preresolved = Config::compiler;

    Log::init(level, Config::logFile, Config::logFileAppend ? Log::Append : Log::Overwrite);

    if (Log::minLogLevel <= Log::Debug) {
        Log::debug("CWD: %s", Client::cwd().c_str());
        std::string ret;
        for (int i = 0; i < argc; ++i) {
            ret += " \"";
            ret += argv[i];
            ret += '"';
        }
        Log::debug("CMDLINE:%s", ret.c_str());
    }

    if (unsigned long long delay = Config::delay) {
        DEBUG("Sleeping for %llu ms", delay);
        usleep(static_cast<unsigned>(delay * 1000));
    }

    Client::Data &data = Client::data();
    data.watchdog = new Watchdog;
    data.argv = argv;
    data.argc = argc;
    auto signalHandler = [](int signal) {
        if (signal != SIGINT && signal != SIGTERM) {
            fprintf(stderr, "fiskc: Caught signal %d\n", signal);
            void *buffer[64];
            const int count = backtrace(buffer, sizeof(buffer) / sizeof(buffer[0]));
            backtrace_symbols_fd(buffer, count, fileno(stderr));
            fflush(stderr);
        }
        _exit(-signal);
    };
    for (int signal : { SIGHUP, SIGQUIT, SIGILL, SIGABRT, SIGFPE, SIGSEGV, SIGALRM, SIGTERM }) {
        std::signal(signal, signalHandler);
    }
#ifdef __linux__
    prctl(PR_SET_PDEATHSIG, SIGTERM);
    if (getppid() == 1) { // parent already dead
        return -SIGTERM;
    }
#endif

    struct sigaction act;
    memset(&act, 0, sizeof(struct sigaction));
    act.sa_handler = SIG_IGN;
    sigaction(SIGPIPE, &act, nullptr);

    if (Config::verify) {
        return clientVerify();
    }

    if (preresolved.empty()) {
        std::string fn;
        Client::parsePath(argv[0], &fn, nullptr);
        if (fn == "fiskc") {
            bool c = true;
            for (int i = 1; i < argc; ++i) {
                if (Client::endsWith(argv[i], ".cpp", Client::CaseInsensitive) || Client::endsWith(argv[i], ".cxx", Client::CaseInsensitive) || Client::endsWith(argv[i], ".cc", Client::CaseInsensitive) || Client::endsWith(argv[i], ".C") || Client::endsWith(argv[i], ".cpp.o", Client::CaseInsensitive) || Client::endsWith(argv[i], ".cxx.o", Client::CaseInsensitive) || Client::endsWith(argv[i], ".cc.o", Client::CaseInsensitive) || Client::endsWith(argv[i], ".C.o") || (!strncmp(argv[i], "-std=", 4) && strstr(argv[i] + 4, "++"))) {
                    c = false;
                    break;
                }
            }
#ifdef __APPLE__
            preresolved = c ? "clang" : "clang++";
#else
            preresolved = c ? "gcc" : "g++";
#endif
        }
    }

    if (!Config::dumpSlots) {
        if (!Client::findCompiler(preresolved)) {
            FATAL("Can't find executable for %s %s", data.argv[0], preresolved.c_str());
            return 107;
        }

        DEBUG("Resolved compiler %s (%s) to \"%s\" \"%s\" \"%s\")", data.argv[0], preresolved.c_str(), data.compiler.c_str(), data.resolvedCompiler.c_str(), data.builderCompiler.c_str());

        // Before anything can fall back to running locally, which for cppcheck
        // needs all of this too.
        if (Config::isCppcheck()) {
            std::string error;
            if (!Cppcheck::init(&error)) {
                fprintf(stderr, "fiskc: %s\n", error.c_str());
                return 110;
            }
        }
    }

    if (Config::dumpCrossCompileArgs) {
        data.watchdog->stop();
        std::vector<std::string> crossArgs;
        std::string error;
        if (!Client::crossCompileArguments(&crossArgs, &error)) {
            ERROR("Can't cross compile this: %s", error.c_str());
            return 1;
        }
        for (const std::string &arg : crossArgs) {
            printf("%s\n", arg.c_str());
        }
        return 0;
    }
    DaemonSocket daemonSocket;
    if (!daemonSocket.connect()) {
        WARN("Failed to connect to daemon");
        data.watchdog->stop();
        Client::runLocal("daemon connect failure");
    }

    Select select;
    select.add(&daemonSocket);
    select.add(data.watchdog);
    while (daemonSocket.state() == DaemonSocket::Connecting && !data.watchdog->timedOut()) {
        select.exec();
    }

    if (data.watchdog->timedOut()) {
        if (Config::dumpSlots) {
            ERROR("Can't connect to daemon because of watchdog");
            return 1;
        } else {
            WARN("Have to run locally because we timed out connecting to daemon");
            data.watchdog->stop();
            Client::runLocal("daemon connect failure");
        }
    }

    if (daemonSocket.state() != DaemonSocket::Connected) {
        if (Config::dumpSlots) {
            ERROR("Can't connect to daemon because of connect failure");
            return 1;
        } else {
            Client::runLocal("daemon connect failure 2");
        }
    }

    data.watchdog->transition(Watchdog::ConnectedToDaemon);

    if (Config::dumpSlots) {
        daemonSocket.send("{ \"type\": \"dumpSlots\" }");
        while (daemonSocket.state() == DaemonSocket::Connected && !data.watchdog->timedOut()) {
            select.exec();
        }
        return daemonSocket.state() == DaemonSocket::Closed ? 0 : 1;
    }

    auto runLocal = [&daemonSocket, &data, &select](const std::string &reason) {
        data.watchdog->stop();
        daemonSocket.send(DaemonSocket::AcquireCompileSlot);
        daemonSocket.waitForCompileSlot(select);
        Client::runLocal(reason);
    };
    // The builder's output files are written; point them at the source file.
    auto finishCppcheck = [&runLocal]() {
        std::string error;
        if (Config::isCppcheck() && !Cppcheck::finishOutputs(&error)) {
            WARN("Failed to fix up cppcheck output: %s", error.c_str());
            runLocal("cppcheck output");
        }
    };
    if (Config::disabled) {
        DEBUG("Have to run locally because we're disabled");
        runLocal("disabled");
        return 0; // unreachable
    }

    bool deferCompilerArgsUntilCompilerInfo = false;
    for (int i = 1; i < data.argc; ++i) {
        if (!strcmp(data.argv[i], "-MQ")) {
            // -MQ consumes a target with Clang but not GCC. The daemon's probe is
            // authoritative, so do not guess while parsing this command line.
            deferCompilerArgsUntilCompilerInfo = true;
            break;
        }
    }

    auto parseCompilerArgs = [&data]() {
        std::vector<std::string> args(data.argc);
        for (int i = 0; i < data.argc; ++i) {
            // printf("%zu: %s\n", i, argv[i]);
            args[i] = data.argv[i];
        }

        data.compilerArgs = CompilerArgs::create(std::move(args), &data.localReason);
    };
    if (!deferCompilerArgsUntilCompilerInfo) {
        parseCompilerArgs();
    }
    if (!data.compilerArgs && !deferCompilerArgsUntilCompilerInfo) {
        DEBUG("Have to run locally");
        runLocal(Client::format("compiler args parse failure: %s", CompilerArgs::localReasonToString(data.localReason)));
        return 0; // unreachable
    }

    daemonSocket.sendAcquireSlot(data.resolvedCompiler);
    daemonSocket.waitForSlot(select);

    if (daemonSocket.compilerInfo().hash.empty()) {
        DEBUG("Daemon returned no compiler info, running locally");
        runLocal("no compiler info from daemon");
    }

    const Client::CompilerInfo &info = daemonSocket.compilerInfo();
    data.hash = info.hash;
    data.compilerTypeKnown = info.type != Client::CompilerType::Unknown;
    data.compilerIsClang = info.type == Client::CompilerType::Clang;
    if (deferCompilerArgsUntilCompilerInfo) {
        parseCompilerArgs();
        if (!data.compilerArgs) {
            const std::string reason =
                Client::format("compiler args parse failure: %s", CompilerArgs::localReasonToString(data.localReason));
            if (daemonSocket.hasLocalSlot()) {
                data.watchdog->stop();
                Client::runLocal(reason);
            }
            if (daemonSocket.hasCppSlot()) {
                daemonSocket.send(DaemonSocket::ReleaseCppSlot);
            }
            runLocal(reason);
        }
    }
    if (info.type == Client::CompilerType::Clang || info.type == Client::CompilerType::GCC) {
        const uint32_t cxxLanguages = CompilerArgs::CPlusPlus | CompilerArgs::CPlusPlusPreprocessed |
                                      CompilerArgs::ObjectiveCPlusPlus | CompilerArgs::ObjectiveCPlusPlusPreprocessed;
        const bool isCxx = data.builderCompiler.find("++") != std::string::npos || (data.compilerArgs->flags & cxxLanguages);
        if (info.type == Client::CompilerType::Clang) {
            data.builderCompiler = isCxx ? "/usr/bin/clang++" : "/usr/bin/clang";
        } else {
            data.builderCompiler = isCxx ? "/usr/bin/g++" : "/usr/bin/gcc";
        }
    }
    // CONTRACT (see CompilerArgs.cpp): finalize(info) MUST run after CompilerArgs::create and
    // BEFORE any preprocess-side sha1Update. Preprocessed::create below is what starts the
    // preprocess pipeline, so finalize has to happen here.
    data.compilerArgs->finalize(info);

    if (Config::isCppcheck()) {
        std::string error;
        if (!Cppcheck::prepareJob(*data.compilerArgs, &error)) {
            fprintf(stderr, "fiskc: %s\n", error.c_str());
            return 110;
        }
        // The compiler only preprocesses, here. The job runs in cppcheck's
        // environment, so that is the one to ask the scheduler for.
        data.hash = Cppcheck::compilerInfo().hash;
        DEBUG("Running cppcheck in environment %s", data.hash.c_str());
    }

    if (daemonSocket.hasLocalSlot()) {
        DEBUG("Got local compile slot, running locally");
        data.watchdog->stop();
        // Local slot is released by the daemon when our socket closes (on exec)
        Client::runLocal("local slot");
    }

    if (!daemonSocket.hasCppSlot()) {
        DEBUG("Failed to acquire any slot from daemon");
        data.watchdog->stop();
        Client::runLocal("slot acquisition failure");
    }

    // Got a cpp slot - proceed with remote compilation
    data.preprocessed = Preprocessed::create(data.compiler, data.compilerArgs, &select, &daemonSocket);
    assert(data.preprocessed);

    std::map<std::string, std::string> headers;
    {
        char buf[1024];
        if (!getlogin_r(buf, sizeof(buf))) {
            headers["x-fisk-user"] = buf;
        } else if (const char *user = getenv("USER")) {
            headers["x-fisk-user"] = user;
        } else if (const char *username = getenv("USERNAME")) {
            headers["x-fisk-user"] = username;
        }
    }

    headers["x-fisk-environments"] = data.hash;
    headers["x-fisk-sourcefile"] = data.compilerArgs->sourceFile();
    if (Config::crossCompile && info.type == Client::CompilerType::Clang) {
        headers["x-fisk-cross-compile"] = "true";
    }
    headers["x-fisk-client-name"] = Config::name;
    headers["x-fisk-config-version"] = std::to_string(Config::Version);
    headers["x-fisk-npm-version"] = npm_version;
    headers["x-fisk-supports-compressed-response"] = "true";
    {
        std::string builder = Config::builder;
        if (!builder.empty())
            headers["x-fisk-builder"] = std::move(builder);
    }
    {
        std::string labels = Config::labels;
        if (!labels.empty())
            headers["x-fisk-builder-labels"] = std::move(labels);
    }
    {
        std::string hostname = Config::hostname;
        if (!hostname.empty())
            headers["x-fisk-client-hostname"] = std::move(hostname);
    }
    const std::string url = schedulerUrl();

    bool releaseCppSlotOnCppFinished = true;
    {
        const std::string releaseCppSlotMode = Config::releaseCppSlotMode;
        if (!strcasecmp("cpp-finished", releaseCppSlotMode.c_str())) {
            releaseCppSlotOnCppFinished = true;
        } else if (!strcasecmp("upload-finished", releaseCppSlotMode.c_str())) {
            releaseCppSlotOnCppFinished = false;
        } else {
            FATAL("Invalid --release-cpp-slot-mode mode %s", releaseCppSlotMode.c_str());
        }
    }

    // --fisk-dump-sha1 needs the same sha1 the object cache would use, so it
    // takes this path too even when the cache is off.
    if (Config::objectCache || Config::dumpSha1) {
        DEBUG("Waiting for preprocessed");
        while (!data.preprocessed->done() && daemonSocket.state() == DaemonSocket::Connected && !data.watchdog->timedOut()) {
            select.exec();
        }
        if (data.watchdog->timedOut()) {
            WARN("Have to run locally because we timed out waiting for preprocessing");
            runLocal("watchdog preprocessing");
        }
        if (releaseCppSlotOnCppFinished)
            daemonSocket.send(DaemonSocket::ReleaseCppSlot);
        data.watchdog->transition(Watchdog::PreprocessFinished);
        DEBUG("Preprocessed finished");
        preprocessedDuration = data.preprocessed->duration;
        preprocessedSlotDuration = data.preprocessed->slotDuration;

        if (data.preprocessed->exitStatus != 0) {
            WARN("Failed to preprocess. Running locally");
            runLocal("preprocess error 2");
        }

        if (data.preprocessed->stdOut.empty()) {
            WARN("Empty preprocessed output. Running locally");
            runLocal("preprocess error 3");
        }

        if (Config::isCppcheck()) {
            Cppcheck::sha1Update();
        }

        VERBOSE("SHA1'ing compiler hash [%s]", data.hash.c_str());
        Client::data().sha1Update(data.hash.c_str(), data.hash.size());

        const std::string tag = Config::objectCacheTag;
        VERBOSE("SHA1'ing object cache tag [%s]", tag.c_str());
        Client::data().sha1Update(tag.c_str(), tag.size());

        unsigned char sha1Buf[SHA_DIGEST_LENGTH];
        Client::data().sha1Final(sha1Buf);
        std::string sha1 = Client::toHex(sha1Buf, sizeof(sha1Buf));
        WARN("Got sha1: %s", sha1.c_str());
        if (Config::dumpSha1) {
            // The point of --fisk-dump-sha1 is "what object-cache key would this
            // compile use", so it has to be the key this path computes: the
            // daemon's CompilerInfo (via finalize), the compiler hash and the
            // cache tag all feed it. Computing it separately, as this option used
            // to, produced a different number than the build actually used.
            printf("%s\n", sha1.c_str());
            return 0;
        }
        headers["x-fisk-sha1"] = std::move(sha1);
    }

    // Only used when we talk to the scheduler ourselves: either because
    // --fisk-no-daemon-scheduler was passed, or to upload an environment, which
    // the daemon cannot do for us since the compiler lives in our container.
    std::unique_ptr<SchedulerWebSocket> schedulerWebsocket;
    SchedulerResponse schedulerResponse;
    bool objectCache = false;

    auto connectToSchedulerDirectly = [&select, &headers, &url]() -> std::variant<std::unique_ptr<SchedulerWebSocket>, std::string> {
        return connectWebSocketWithRetry<SchedulerWebSocket>(
            select,
            url + "/compile",
            Config::schedulerInterface,
            headers,
            "scheduler");
    };

    bool askDaemonForBuilder = Config::daemonScheduler && daemonSocket.schedulerProxyAvailable();
    if (Config::daemonScheduler && !askDaemonForBuilder) {
        DEBUG("Daemon can't ask the scheduler for us, connecting to it directly");
    }

    if (askDaemonForBuilder) {
        daemonSocket.requestBuilder(builderRequest(headers, url));
        if (daemonSocket.waitForBuilderResponse(select)) {
            // Transitioned here rather than before the request because the direct
            // path below transitions on connect, and doing both trips the
            // watchdog's stage assertion.
            data.watchdog->transition(Watchdog::ConnectedToScheduler);
            schedulerResponse = daemonSocket.builderResponse();
            objectCache = daemonSocket.schedulerHasObjectCache();
        } else if (daemonSocket.shouldFallBackToScheduler()) {
            WARN("Asking the scheduler ourselves because the daemon couldn't: %s",
                 daemonSocket.builderResponse().error.c_str());
            askDaemonForBuilder = false;
        } else {
            WARN("Have to run locally because the daemon couldn't get us a builder: %s",
                 daemonSocket.builderResponse().error.c_str());
            runLocal(daemonSocket.builderResponse().error);
        }
    }

    if (!askDaemonForBuilder) {
        std::variant<std::unique_ptr<SchedulerWebSocket>, std::string> schedulerWebsocketResult = connectToSchedulerDirectly();

        if (std::holds_alternative<std::string>(schedulerWebsocketResult)) {
            WARN("Have to run locally because scheduler connect failed: %s", std::get<std::string>(schedulerWebsocketResult).c_str());
            runLocal(std::get<std::string>(schedulerWebsocketResult));
        }
        schedulerWebsocket = std::get<std::unique_ptr<SchedulerWebSocket>>(std::move(schedulerWebsocketResult));

        if (!schedulerWebsocket->error().empty()) {
            DEBUG("Have to run locally because no server: %s", schedulerWebsocket->error().c_str());
            runLocal(schedulerWebsocket->error());
        }

        schedulerResponse.needsEnvironment = schedulerWebsocket->needsEnvironment;
        schedulerResponse.jobId = schedulerWebsocket->jobId;
        schedulerResponse.environment = schedulerWebsocket->environment;
        schedulerResponse.extraArguments = schedulerWebsocket->extraArguments;
        schedulerResponse.crossCompile = schedulerWebsocket->crossCompile;
        objectCache = schedulerWebsocket->handshakeResponseHeader("x-fisk-object-cache") == "true";
    }

    if (schedulerResponse.needsEnvironment) {
        data.watchdog->stop();
        if (!schedulerWebsocket) {
            // Uploading takes a websocket of our own. This happens once per new
            // environment, not once per translation unit, so paying for a connect
            // here is fine.
            std::variant<std::unique_ptr<SchedulerWebSocket>, std::string> uploadWebsocket = connectToSchedulerDirectly();
            if (std::holds_alternative<std::unique_ptr<SchedulerWebSocket>>(uploadWebsocket)) {
                schedulerWebsocket = std::get<std::unique_ptr<SchedulerWebSocket>>(std::move(uploadWebsocket));
            } else {
                WARN("Couldn't connect to the scheduler to upload our environment: %s", std::get<std::string>(uploadWebsocket).c_str());
            }
        }
        // Only the connection the scheduler asked has somewhere to put the
        // tarball; if it told this one to go compile instead, someone else is
        // already uploading and building 37MB of environment would be wasted.
        if (schedulerWebsocket && schedulerWebsocket->needsEnvironment) {
            std::string dir;
            const bool cppcheck = Config::isCppcheck();
            const std::string tarball =
                cppcheck ? Cppcheck::prepareEnvironmentForUpload(&dir) : Client::prepareEnvironmentForUpload(&dir, info);
            // printf("GOT TARBALL %s\n", tarball.c_str());
            if (!tarball.empty()) {
                select.remove(schedulerWebsocket.get());
                Client::uploadEnvironment(schedulerWebsocket.get(), tarball, cppcheck ? Cppcheck::compilerInfo() : info);
            }
            Client::recursiveRmdir(dir);
        }
        runLocal("needs environment");
    }

    if (!objectCache && Config::objectCache) {
        const auto it = headers.find("x-fisk-sha1");
        if (it != headers.end()) {
            headers.erase(it);
        }
    }

    // In daemon mode there is nothing to close: the daemon tells the scheduler the
    // job is done when our unix socket goes away, which happens as we exit.
    auto closeSchedulerConnection = [&schedulerWebsocket](const char *reason) {
        if (schedulerWebsocket) {
            schedulerWebsocket->close(reason);
        }
    };

    if ((data.builderHostname.empty() && data.builderIp.empty()) || !data.builderPort) {
        WARN("No builder available for environment %s (source: %s). "
             "This may indicate no builders have this compiler environment or a compatible cross-compiler.",
             data.hash.c_str(),
             data.compilerArgs ? data.compilerArgs->sourceFile().c_str() : "unknown");
        runLocal("no builder");
    }

    // Before connecting to the builder: if we can't tell it what to target, the
    // connection would be wasted.
    std::vector<std::string> crossCompileArgs;
    if (schedulerResponse.crossCompile) {
        std::string error;
        if (!Client::crossCompileArguments(&crossCompileArgs, &error)) {
            WARN("Have to run locally because we can't determine our exact target for a cross compile: %s", error.c_str());
            closeSchedulerConnection("cross compile target");
            runLocal("cross compile target");
        }
        if (Log::minLogLevel <= Log::Debug) {
            std::string joined;
            for (const std::string &arg : crossCompileArgs) {
                joined += ' ';
                joined += arg;
            }
            DEBUG("Cross compiling on %s with%s", schedulerResponse.environment.c_str(), joined.c_str());
        }
    }

    // usleep(1000 * 1000 * 16);
    data.watchdog->transition(Watchdog::AcquiredBuilder);
    Client::data().builderHasJSONDiagnostics = ((Config::jsonDiagnostics || Config::jsonDiagnosticsRaw) && info.type == Client::CompilerType::GCC && info.version.major >= 10 && !Config::isCppcheck());
    headers["x-fisk-job-id"] = std::to_string(schedulerResponse.jobId);
    headers["x-fisk-builder-ip"] = data.builderIp;

    headers["x-fisk-priority"] = std::to_string(Config::priority);
    if (!schedulerResponse.environment.empty()) {
        DEBUG("Changing our environment from %s to %s", data.hash.c_str(), schedulerResponse.environment.c_str());
        headers["x-fisk-environments"] = schedulerResponse.environment;
    }
    const std::string builderUrl = Client::format(
        "ws://%s:%d/compile",
        data.builderHostname.empty() ? data.builderIp.c_str() : data.builderHostname.c_str(),
        data.builderPort);
    DEBUG("Connecting to builder %s", builderUrl.c_str());

    std::variant<std::unique_ptr<BuilderWebSocket>, std::string> builderWebSocketResult = connectWebSocketWithRetry<BuilderWebSocket>(
        select,
        builderUrl,
        Config::builderInterface,
        headers,
        "builder");

    if (std::holds_alternative<std::string>(builderWebSocketResult)) {
        WARN("Have to run locally because builder connect failed: %s", std::get<std::string>(builderWebSocketResult).c_str());
        runLocal(std::get<std::string>(builderWebSocketResult));
    }
    std::unique_ptr<BuilderWebSocket> builderWebSocket = std::get<std::unique_ptr<BuilderWebSocket>>(std::move(builderWebSocketResult));

    data.watchdog->transition(Watchdog::ConnectedToBuilder);
    if (!Config::objectCache) {
        DEBUG("Waiting for preprocessed");
        while (!data.preprocessed->done() && daemonSocket.state() == DaemonSocket::Connected && !data.watchdog->timedOut()) {
            select.exec();
        }
        if (data.watchdog->timedOut()) {
            WARN("Have to run locally because we timed out waiting for preprocessing");
            runLocal("watchdog preprocessing");
        }

        if (releaseCppSlotOnCppFinished)
            daemonSocket.send(DaemonSocket::ReleaseCppSlot);
        data.watchdog->transition(Watchdog::PreprocessFinished);
        DEBUG("Preprocessed finished");
        preprocessedDuration = data.preprocessed->duration;
        preprocessedSlotDuration = data.preprocessed->slotDuration;

        if (data.preprocessed->exitStatus != 0) {
            WARN("Failed to preprocess. Running locally");
            runLocal("preprocess error 4");
        }

        if (data.preprocessed->stdOut.empty()) {
            WARN("Empty preprocessed output. Running locally");
            runLocal("preprocess error 5");
        }
    }

    std::vector<std::string> args;
    if (Config::isCppcheck()) {
        args.push_back(Cppcheck::BuilderPath);
        const std::vector<std::string> &jobArgs = Cppcheck::jobArguments();
        args.insert(args.end(), jobArgs.begin(), jobArgs.end());
    } else {
        args = data.compilerArgs->commandLine;
        args[0] = data.builderCompiler;
    }
    if (!schedulerResponse.extraArguments.empty()) {
        args.reserve(args.size() + schedulerResponse.extraArguments.size());
        for (std::string &arg : schedulerResponse.extraArguments) {
            args.push_back(std::move(arg));
        }
        schedulerResponse.extraArguments.clear(); // since we moved it out
    }
    // Last, so the pinned target wins over whatever the command line said; it
    // was derived from it anyway.
    for (std::string &arg : crossCompileArgs) {
        args.push_back(std::move(arg));
    }

    const bool wait = builderWebSocket->handshakeResponseHeader("x-fisk-wait") == "true";
    nlohmann::json msg = {
        { "commandLine", args },
        { "argv0", data.compiler },
        { "cwd", Client::cwd() },
        { "wait", wait },
        { "compressed", Config::compress.get() },
        { "bytes", static_cast<int>(data.preprocessed->stdOut.size()) }
    };
    if (Config::isCppcheck()) {
        nlohmann::json inputFiles = nlohmann::json::array();
        for (const Cppcheck::File &file : Cppcheck::inputs()) {
            inputFiles.push_back({ { "name", file.jobName }, { "contents", Client::base64(file.contents) } });
        }
        msg["inputFiles"] = std::move(inputFiles);
        msg["sourceFileName"] = Cppcheck::translationUnit();
        msg["argv0"] = Cppcheck::path();
    }

    const std::string json = msg.dump();
    DEBUG("Sending to builder:\n%s\n", json.c_str());
    builderWebSocket->wait = wait;
    builderWebSocket->send(WebSocket::Text, json.c_str(), json.size());
    if (wait) {
        while (!builderWebSocket->done && !data.watchdog->timedOut() && (builderWebSocket->hasPendingSendData() || builderWebSocket->wait) && builderWebSocket->state() == WebSocket::ConnectedWebSocket) {
            select.exec();
        }
        if (builderWebSocket->done) {
            if (builderWebSocket->error.empty()) {
                if (!data.preprocessed->stdErr.empty() && !Config::isCppcheck()) {
                    if (Client::data().builderHasJSONDiagnostics) {
                        const std::string formatted = Client::formatJSONDiagnostics(data.preprocessed->stdErr);
                        if (!formatted.empty()) {
                            fwrite(formatted.c_str(), sizeof(char), formatted.size(), stderr);
                        }
                    } else {
                        fwrite(data.preprocessed->stdErr.c_str(), sizeof(char), data.preprocessed->stdErr.size(), stderr);
                    }
                }
                data.watchdog->transition(Watchdog::UploadedJob);
                data.watchdog->transition(Watchdog::Finished);
                data.watchdog->stop();
                closeSchedulerConnection("cachehit");
                finishCppcheck();

                Client::writeStatistics();
                return data.exitCode;
            } else {
                WARN("Builder error while compiling %s on %s:%d (environment: %s): %s", data.compilerArgs->sourceFile().c_str(), data.builderHostname.empty() ? data.builderIp.c_str() : data.builderHostname.c_str(), data.builderPort, data.hash.c_str(), builderWebSocket->error.c_str());

                runLocal("error");
            }
        }
        if (data.watchdog->timedOut()) {
            DEBUG("Have to run locally because we timed out waiting for builder");
            runLocal("watchdog");
        }
        if (builderWebSocket->state() != WebSocket::ConnectedWebSocket) {
            DEBUG("Have to run locally because something went wrong with the builder");
            runLocal("builder protocol error 6");
        }
    }

    assert(!builderWebSocket->wait);
    builderWebSocket->send(WebSocket::Binary, data.preprocessed->stdOut.data(), data.preprocessed->stdOut.size());
    data.preprocessed->stdOut.clear();

    while (!data.watchdog->timedOut() && builderWebSocket->hasPendingSendData() && builderWebSocket->state() == WebSocket::ConnectedWebSocket) {
        select.exec();
    }

    if (data.watchdog->timedOut()) {
        DEBUG("Have to run locally because we timed out waiting for builder");
        runLocal("watchdog upload");
    }

    if (builderWebSocket->state() != WebSocket::ConnectedWebSocket) {
        DEBUG("Have to run locally because something went wrong with the builder");
        runLocal("builder connect error 3");
    }

    data.watchdog->transition(Watchdog::UploadedJob);
    if (!releaseCppSlotOnCppFinished) {
        daemonSocket.send(DaemonSocket::ReleaseCppSlot);
    }

    while (!data.watchdog->timedOut() && !builderWebSocket->done && builderWebSocket->state() == WebSocket::ConnectedWebSocket) {
        select.exec();
    }

    if (data.watchdog->timedOut()) {
        DEBUG("Have to run locally because we timed out waiting for builder somehow");
        runLocal("watchdog builder");
    }

    if (!builderWebSocket->done) {
        DEBUG("Have to run locally because something went wrong with the builder, part deux");
        runLocal("builder network error");
    }

    if (!builderWebSocket->error.empty()) {
        DEBUG("Have to run locally because something went wrong with the builder, part trois: %s", builderWebSocket->error.c_str());
        runLocal("builder error");
    }

    data.watchdog->transition(Watchdog::Finished);
    data.watchdog->stop();
    closeSchedulerConnection("builderd");
    finishCppcheck();

    Client::writeStatistics();
    return data.exitCode;
}

static std::string schedulerUrl()
{
    std::string url = Config::scheduler;
    if (url.find("://") == std::string::npos)
        url.insert(0, "ws://");

    size_t colon = url.find(':', 6);
    if (colon != std::string::npos) {
        ++colon;
        while (std::isdigit(url[colon])) {
            ++colon;
        }
    }
    if (colon != url.size()) {
        url.append(":8097");
    }
    return url;
}

static int clientVerify()
{
    Client::data().watchdog->stop();
    std::map<std::string, std::string> headers;
    {
        char buf[1024];
        if (!getlogin_r(buf, sizeof(buf))) {
            headers["x-fisk-user"] = buf;
        } else if (const char *user = getenv("USER")) {
            headers["x-fisk-user"] = user;
        } else if (const char *username = getenv("USERNAME")) {
            headers["x-fisk-user"] = username;
        }
    }

    headers["x-fisk-client-name"] = Config::name;
    headers["x-fisk-config-version"] = std::to_string(Config::Version);
    headers["x-fisk-npm-version"] = npm_version;
    SchedulerWebSocket schedulerWebsocket;
    if (!schedulerWebsocket.connect(schedulerUrl() + "/client_verify", headers, Config::schedulerInterface)) {
        FATAL("Failed to connect to scheduler %s", schedulerWebsocket.url().c_str());
        return 109;
    }

    {
        Select select;
        select.add(&schedulerWebsocket);

        DEBUG("Starting schedulerWebsocket");
        while (!schedulerWebsocket.done && schedulerWebsocket.state() >= WebSocket::None && schedulerWebsocket.state() <= WebSocket::ConnectedWebSocket) {
            select.exec();
        }
        DEBUG("Finished schedulerWebsocket");
        if (!schedulerWebsocket.done) {
            FATAL("Failed to connect to scheduler 2 %s", schedulerWebsocket.url().c_str());
            return 109;
        }
    }

    return 0;
}
