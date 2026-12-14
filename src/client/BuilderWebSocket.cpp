#include "BuilderWebSocket.h"
#include "Cppcheck.h"

std::string BuilderWebSocket::type() const
{
    return "Builder";
}

void BuilderWebSocket::onConnected()
{
}

void BuilderWebSocket::onMessage(MessageType messageType, const void *bytes, size_t len)
{
    Client::Data &data = Client::data();
    DEBUG("Got message %s %zu bytes", messageType == WebSocket::Text ? "text" : "binary", len);

    if (messageType == WebSocket::Binary) {
        handleFileContents(bytes, len);
        return;
    }

    WARN("Got message from builder %s %s", url().c_str(), std::string(reinterpret_cast<const char *>(bytes), len).c_str());
    const std::string rawMsg(reinterpret_cast<const char *>(bytes), len);
    const nlohmann::json msg = nlohmann::json::parse(rawMsg, nullptr, false, true);
    if (msg.is_discarded() || !msg.is_object()) {
        ERROR("Failed to parse json from builder %s (raw message: %.200s%s)", url().c_str(), rawMsg.c_str(), rawMsg.size() > 200 ? "..." : "");
        data.watchdog->stop();
        error = "builder json parse error";
        done = true;
        return;
    }

    const std::string type = msg.value("type", std::string());

    if (type == "resume") {
        wait = false;
        DEBUG("Resume happened. Let's upload data");
        return;
    }

    if (type == "heartbeat") {
        DEBUG("Got a heartbeat.");
        data.watchdog->heartbeat();
        return;
    }

    if (type == "response") {
        const bool success = msg.value("success", false);
        if (!success) {
            const std::string builderError = msg.value("error", std::string());
            WARN("Builder %s failed to compile %s: %s %s",
                 url().c_str(),
                 data.compilerArgs ? data.compilerArgs->sourceFile().c_str() : "unknown",
                 builderError.empty() ? "(no error message)" : builderError.c_str(),
                 data.compilerArgs ? data.compilerArgs->arguments().c_str() : "(no arguments)");

            data.watchdog->stop();
            error = "builder run failure";
            done = true;
            return;
        }

        const nlohmann::json &index = msg.value("index", nlohmann::json());
        const bool hasIndex = index.is_array();
        data.exitCode = msg.value("exitCode", -1);
        std::string stdOut = msg.value("stdout", std::string());
        std::string stdErr = msg.value("stderr", std::string());
        const bool cppcheck = Config::isCppcheck();

        if (cppcheck) {
            // A failing exit code is just findings with --error-exitcode, so none
            // of the compile's guesswork about it applies. What does is a cppcheck
            // that did not exit at all, which the builder reports as 111.
            if (data.exitCode == 111) {
                WARN("cppcheck crashed on builder %s analyzing %s, running locally:\n%s",
                     url().c_str(),
                     data.compilerArgs->sourceFile().c_str(),
                     Client::base64(stdErr).c_str());
                data.watchdog->stop();
                error = "cppcheck crashed";
                done = true;
                return;
            }
            stdOut = Cppcheck::rewrite(stdOut);
            stdErr = Cppcheck::rewrite(stdErr);
        } else if (data.exitCode) {
            std::string uncolored;
            const std::string *haystack;
            if (stdErr.size() < 128 * 1024 && !Client::data().builderHasJSONDiagnostics) {
                uncolored = Client::uncolor(stdErr);
                haystack = &uncolored;
            } else {
                haystack = &stdErr;
            }
            if (haystack->empty() || haystack->find("unable to rename temporary ") != std::string::npos || haystack->find("execvp: No such file or directory") != std::string::npos || haystack->find("cannot execute ") != std::string::npos || haystack->find("cannot open ") != std::string::npos || haystack->find("internal compiler error") != std::string::npos || haystack->find("error trying to exec") != std::string::npos) {
                WARN("Builder %s%s had a suspicious error. Building locally:\n%s",
                     data.builderHostname.empty() ? "" : (" " + data.builderHostname).c_str(),
                     url().c_str(),
                     Client::base64(stdErr).c_str());
                data.watchdog->stop();
                error = "suspicious error";
                done = true;
                return;
            }
            fprintf(stderr, "error: exit code: %d Fisk builder: %s source file: %s cache: %s fisk-version: %s\n", data.exitCode, url().c_str(), data.compilerArgs->sourceFile().c_str(), data.objectCache ? "true" : "false", npm_version);
        }

        // Not for cppcheck: the preprocessor's warnings mixed into cppcheck's
        // stderr would corrupt --xml.
        if (!data.preprocessed->stdErr.empty() && !cppcheck) {
            if (Client::data().builderHasJSONDiagnostics) {
                const std::string formatted = Client::formatJSONDiagnostics(data.preprocessed->stdErr);
                if (!formatted.empty()) {
                    fwrite(formatted.c_str(), sizeof(char), formatted.size(), stderr);
                }
            } else {
                fwrite(data.preprocessed->stdErr.c_str(), sizeof(char), data.preprocessed->stdErr.size(), stderr);
            }
        }

        if (!stdOut.empty()) {
            fwrite(stdOut.c_str(), 1, stdOut.size(), stdout);
        }
        if (!stdErr.empty()) {
            if (Client::data().builderHasJSONDiagnostics) {
                const std::string formatted = Client::formatJSONDiagnostics(stdErr);
                if (!formatted.empty()) {
                    fwrite(formatted.c_str(), sizeof(char), formatted.size(), stderr);
                }
            } else {
                fwrite(stdErr.c_str(), 1, stdErr.size(), stderr);
            }
        }

        const bool objectCache = msg.value("objectCache", false);
        if (objectCache) {
            data.objectCache = true;
        }
        if (hasIndex && !index.empty()) {
            files.reserve(index.size());
            for (size_t i = 0; i < index.size(); ++i) {
                File ff;
                ff.path = index[i].value("path", std::string());
                ff.size = index[i].value("bytes", 0);
                Client::data().totalWritten += ff.size;
                if (ff.path.empty()) {
                    ERROR("No file for idx: %zu", i);
                    Client::data().watchdog->stop();
                    error = "builder protocol error";
                    done = true;
                    return;
                }
                if (cppcheck) {
                    // Named as in the job directory; ours are wherever the user said.
                    if (const Cppcheck::File *output = Cppcheck::output(ff.path)) {
                        ff.path = output->path;
                    } else {
                        DEBUG("Ignoring cppcheck output %s", ff.path.c_str());
                        ff.discard = true;
                    }
                }
                if (ff.discard) {
                    if (ff.size) {
                        files.push_back(ff);
                    }
                } else if (!ff.size) {
                    FILE *f = fopen(ff.path.c_str(), "w");
                    DEBUG("Opened file [%s] -> [%s] -> %p", ff.path.c_str(), Client::realpath(ff.path).c_str(), f);
                    if (!f) {
                        ERROR("Can't open file: %s", ff.path.c_str());
                        Client::data().watchdog->stop();
                        error = "builder file open error";
                        done = true;
                    } else {
                        fclose(f);
                    }
                } else {
                    files.push_back(ff);
                }
            }
            done = files.empty();
        } else {
            done = true;
        }
        return;
    }

    ERROR("Unexpected message type '%s' from builder %s while compiling %s", msg.value("type", std::string()).c_str(), url().c_str(), data.compilerArgs ? data.compilerArgs->sourceFile().c_str() : "unknown");
    Client::data().watchdog->stop();
    error = "builder protocol error 5";
    done = true;
}

bool BuilderWebSocket::connectFinished()
{
    return state() == WebSocket::ConnectedWebSocket;
}

void BuilderWebSocket::handleFileContents(const void *data, size_t len)
{
    Client::Data &clientData = Client::data();
    DEBUG("Got binary data: %zu bytes", len);
    if (files.empty()) {
        ERROR("Unexpected binary data (%zu bytes) from builder %s while compiling %s - no files expected", len, url().c_str(), clientData.compilerArgs ? clientData.compilerArgs->sourceFile().c_str() : "unknown");
        clientData.watchdog->stop();
        error = "builder protocol error 2";
        done = true;
        return;
    }
    File &front = files.front();
    if (front.discard && len == front.size) {
        files.erase(files.begin());
        done = files.empty();
        return;
    }
    if (len != front.size) {
        ERROR("File size mismatch from builder %s for output file %s: expected %zu bytes, got %zu bytes (source: %s)", url().c_str(), front.path.c_str(), front.size, len, clientData.compilerArgs ? clientData.compilerArgs->sourceFile().c_str() : "unknown");
        clientData.watchdog->stop();
        error = "builder file data error";
        done = true;
        return;
    }

    FILE *f = fopen(front.path.c_str(), "w");
    DEBUG("Opened file [%s] -> [%s] -> %p", front.path.c_str(), Client::realpath(front.path).c_str(), f);
    if (!f) {
        ERROR("Failed to open output file for writing: %s (%d %s) - builder: %s, source: %s", front.path.c_str(), errno, strerror(errno), url().c_str(), clientData.compilerArgs ? clientData.compilerArgs->sourceFile().c_str() : "unknown");
        clientData.watchdog->stop();
        error = "builder file open error";
        done = true;
        return;
    }

    bool ok;
    if (Config::compress) {
        ok = Client::uncompressToFile(front.path, f, data, len);
    } else {
        ok = fwrite(data, 1, len, f) == len;
    }
    fclose(f);
    if (!ok) {
        ERROR("Failed to write to output file: %s (%d %s) - builder: %s, source: %s", front.path.c_str(), errno, strerror(errno), url().c_str(), clientData.compilerArgs ? clientData.compilerArgs->sourceFile().c_str() : "unknown");
        clientData.watchdog->stop();
        error = "builder file write error";
        done = true;
        return;
    }

    // Nothing to rewrite: the builder bakes our real source path and compilation
    // directory in at compile time, which is the only thing that works for LTO
    // bitcode and for the .debug_line file table anyway.
    files.erase(files.begin());
    done = files.empty();
}
