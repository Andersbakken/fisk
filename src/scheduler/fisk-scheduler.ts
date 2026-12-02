#!/usr/bin/env node

import { Database } from "./Database";
import { Environments } from "./Environments";
import { ObjectCacheManager } from "./ObjectCacheManager";
import { Peak } from "./Peak";
import { Server } from "./Server";
import { common as commonFunc } from "../common";
import { isVerbose, setVerbose, verbose } from "./Verbose";
import { setrlimit } from "@andersbakken/fisk-native";
import assert from "assert";
import bytes from "bytes";
import compareVersions from "compare-versions";
import crypto from "crypto";
import fs from "fs-extra";
import humanizeDuration from "humanize-duration";
import options from "@jhanssen/options";
import path from "path";
import type { Builder } from "./Builder";
import type { BuilderAddedMessage, BuilderRemovedMessage } from "../common/BuilderAddedOrRemovedMessage";
import type { CacheHitMessage } from "./CacheHitMessage";
import type { Client } from "./Client";
import type { Compile } from "./Compile";
import type { CompilerInfo } from "../common/CompilerInfo";
import type { DaemonConnection } from "./DaemonConnection";
import type { EnvironmentsMessage } from "../common/EnvironmentsMessage";
import type { File } from "./File";
import type { JobFinishedMessage } from "./JobFinishedMessage";
import type { JobMonitorMessage, JobReleasedMessage } from "../common/JobMonitorMessage";
import type { JobScheduledMessage } from "./JobScheduledMessage";
import type { JobStartedMessage } from "./JobStartedMessage";
import type { MonitorMessage } from "./MonitorMessage";
import type { Options } from "@jhanssen/options";
import type { PeakData } from "./PeakData";
import type express from "express";

if (process.argv.includes("--help") || process.argv.includes("-h")) {
    console.log(`Usage: fisk-scheduler [options]

Options:
  --port=PORT                  Listen port (default: 8097)
  --verbose                    Verbose logging (implies --log-jobs and --log-object-cache)
  --securePort=PORT            TLS listen port (default: 8098)
  --key=PATH                   TLS key file
  --cert=PATH                  TLS certificate file
  --backlog=N                  Listen backlog
  --object-cache               Enable object cache
  --object-cache-redundancy=N  Cache redundancy across builders
  --max-environment-size=SIZE  Maximum environment tarball size
  --max-pong-interval=MS       Maximum pong interval before disconnect
  --max-file-descriptors=N     File descriptor limit
  --ping-interval=MS           WebSocket ping interval
  --monitor-log=PATH           Log file for monitor events
  --log-jobs                   Log every job assignment
  --log-object-cache           Log every object cache insertion and removal
  --event-loop-lag-interval=MS Event loop lag sample interval (0 disables)
  --event-loop-lag-threshold=MS  Log a stall at or above this lag
  --event-loop-lag-summary-interval=MS  Lag summary interval (0 disables)
  --env-dir=PATH               Directory for compiler environments
  --ui=PATH                    Path to scheduler UI static files
  --cache-dir=PATH             Cache directory (default: ~/.cache/fisk/scheduler)

Config files: ~/.config/fisk/scheduler.conf, /etc/xdg/fisk/scheduler.conf
Environment variables: FISK_SCHEDULER_PORT, FISK_SCHEDULER_KEY, etc.`);
    process.exit(0);
}

const option: Options = options({
    prefix: "fisk/scheduler",
    noApplicationPath: true,
    additionalFiles: ["fisk/scheduler.conf.override"]
});
const common = commonFunc(option);
setVerbose(Boolean(option("verbose")));
let nextCommandId = 0;

const server = new Server(option, common.Version);

// 5.0.20 is the first client that sends daemon-probed compiler metadata with
// environment uploads. Earlier clients cannot provide the compiler type and
// version needed to prepare and select compatible builder environments.
const clientMinimumVersion = "5.0.20";

// compareVersions throws on an empty or malformed version rather than returning
// an ordering, and npmVersion is "" for any client that sends no
// x-fisk-npm-version header. Thrown out of the compile handler that would be a
// silent hang: uncaughtException keeps the scheduler up, but the request is
// abandoned half-handled, so the client waits for a reply that never comes
// instead of being told to update. A version we cannot read is not >= the
// minimum, so treat it as too old and reject it properly.
function clientTooOld(npmVersion: string): boolean {
    if (!npmVersion) {
        return true;
    }
    try {
        return compareVersions(clientMinimumVersion, npmVersion) >= 1;
    } catch (err) {
        console.error(`Unparseable client npm version: "${npmVersion}"`, err);
        return true;
    }
}
const serverStartTime = Date.now();

// A stalled event loop stops calling accept(), the listen backlog fills and the
// kernel then silently drops SYNs, which clients see as a connect timeout rather
// than a refusal. It leaves no trace by the time anyone runs ss(8), so record it
// here with timestamps that can be correlated against client-side timeouts.

const intervalMs = option.int("event-loop-lag-interval", 100);
const thresholdMs = option.int("event-loop-lag-threshold", 250);
const summaryIntervalMs = option.int("event-loop-lag-summary-interval", 60000);

if (intervalMs > 0) {
    let maxLag = 0;
    let stalls = 0;
    let expected = Date.now() + intervalMs;

    const tick = (): void => {
        const now = Date.now();
        const lag = now - expected;
        if (lag > maxLag) {
            maxLag = lag;
        }
        if (lag >= thresholdMs) {
            ++stalls;
            console.log(`event-loop-lag stall ${lag}ms at ${new Date(now).toISOString()}`);
        }
        // Schedule off "now" rather than accumulating on expected, otherwise a
        // single long stall reports as a stall on every subsequent tick.
        expected = now + intervalMs;
        setTimeout(tick, intervalMs).unref();
    };
    setTimeout(tick, intervalMs).unref();

    if (summaryIntervalMs > 0) {
        setInterval(() => {
            console.log(
                `event-loop-lag summary max=${maxLag}ms stalls=${stalls} over last ${summaryIntervalMs}ms (threshold ${thresholdMs}ms)`
            );
            maxLag = 0;
            stalls = 0;
        }, summaryIntervalMs).unref();
    }
}

process.on("unhandledRejection", (reason: Error, p: Promise<unknown>) => {
    console.error("Unhandled Rejection at: Promise", p, "reason:", reason?.stack);
    addLogFile({ source: "no source file", ip: "self", contents: `reason: ${reason.stack} promise` });
    // process.exit();
});

process.on("uncaughtException", (err: Error) => {
    console.error("Uncaught exception", err);
    addLogFile({ source: "no source file", ip: "self", contents: err.toString() + err.stack + "\n" });
    // process.exit();
});

const monitorsLog = option("monitor-log");
// console.log is a synchronous write to journald, and at one line per job it is
// enough volume for journald to start dropping messages.
const logJobs = Boolean(option("log-jobs")) || isVerbose();

server.on("error", (error) => {
    throw error;
});

let schedulerNpmVersion: string;
try {
    schedulerNpmVersion = String(JSON.parse(fs.readFileSync(path.join(__dirname, "../package.json"), "utf8")).version);
} catch (err) {
    console.log("Couldn't parse package json", err);
    process.exit();
}

const builders: Set<Builder> = new Set();
const daemons: Set<DaemonConnection> = new Set();

const monitors: Client[] = [];
let activeJobs = 0;
let capacity = 0;
let jobsFailed = 0;
let jobsStarted = 0;
let jobsScheduled = 0;
let jobsFinished = 0;
let jobId = 0;
const db = new Database(path.join(common.cacheDir(), "db.json"));
let objectCache: ObjectCacheManager | undefined;
const logFileDir = path.join(common.cacheDir(), "logs");
try {
    fs.mkdirSync(logFileDir);
} catch (err) {
    /* */
}

const peaks = [
    new Peak(60 * 60 * 1000, "Last hour"),
    new Peak(24 * 60 * 60 * 1000, "Last 24 hours"),
    new Peak(7 * 24 * 60 * 60 * 1000, "Last 7 days"),
    new Peak(30 * 24 * 60 * 60 * 1000, "Last 30 days"),
    new Peak(0, "Forever")
];

function peakData(): Record<string, PeakData | string | number> {
    const ret: Record<string, PeakData | string | number> = {};
    peaks.forEach((peak) => (ret[peak.name] = peak.toObject()));
    return ret;
}

function statsMessage(): unknown {
    const info = peakData();
    info.type = "stats";
    const jobs = jobsFailed + jobsFinished + (objectCache ? objectCache.hits : 0);
    info.jobs = jobs;
    info.jobsFailed = jobsFailed;
    info.jobsScheduled = jobsScheduled;
    info.jobsFinished = jobsFinished;
    info.jobsStarted = jobsStarted;
    info.cacheHits = objectCache ? objectCache.hits : 0;
    return info;
}

const pendingUsers: Record<string, boolean> = {};

function nextJobId(): number {
    let id = ++jobId;
    if (id === 2147483647) {
        id = 1;
    }
    return id;
}

function jobStartedOrScheduled(
    type: "jobStarted" | "jobScheduled",
    job: JobStartedMessage | JobScheduledMessage
): void {
    if (monitors.length) {
        // console.log("GOT STUFF", job);
        const info: JobMonitorMessage = {
            type: type,
            client: {
                hostname: job.client.hostname,
                ip: job.client.ip,
                name: job.client.name,
                user: job.client.user,
                labels: job.client.labels
            },
            sourcePath: job.sourcePath,
            builder: {
                id: job.builder.id,
                hostname: job.builder.hostname,
                ip: job.builder.ip,
                name: job.builder.name,
                port: job.builder.port,
                labels: job.builder.labels
            },
            id: job.id
        };
        if (type === "jobScheduled") {
            info.objectCache = Boolean(job.objectCache);
        }

        if (monitorsLog) {
            console.log("send to monitors", info);
        }
        monitors.forEach((monitor) => {
            monitor.send(info);
        });
    }
}

function cacheHit(builder: Builder, message: CacheHitMessage): void {
    if (objectCache) {
        objectCache.hit(message.sha1);
    }
    if (monitors.length) {
        const info: JobMonitorMessage = {
            type: "cacheHit",
            client: {
                hostname: message.client.hostname,
                ip: message.client.ip,
                name: message.client.name,
                user: message.client.user
            },
            sourcePath: message.sourcePath,
            builder: {
                id: builder.id,
                ip: builder.ip,
                name: builder.name,
                port: builder.port,
                labels: builder.labels
            },
            id: message.id,
            jobs: (objectCache ? objectCache.hits : 0) + jobsFailed + jobsFinished,
            jobsFailed: jobsFailed,
            jobsStarted: jobsStarted,
            jobsFinished: jobsFinished,
            jobsScheduled: jobsScheduled,
            cacheHits: objectCache ? objectCache.hits : 0
        };
        if (builder.hostname) {
            info.builder.hostname = builder.hostname;
        }
        if (monitorsLog) {
            console.log("send to monitors", info);
        }
        // console.log("sending info", info);
        monitors.forEach((monitor) => {
            monitor.send(info);
        });
    }
}

function jobFinished(builder: Builder, job: JobFinishedMessage): void {
    ++jobsFinished;
    ++builder.jobsPerformed;
    builder.totalCompileSpeed += job.compileSpeed;
    builder.totalUploadSpeed += job.uploadSpeed;
    // console.log(`builder: ${builder.ip}:${builder.port} performed a job`, job);
    if (monitors.length) {
        const jobs = jobsFailed + jobsFinished + (objectCache ? objectCache.hits : 0);
        const info = {
            type: "jobFinished",
            id: job.id,
            cppSize: job.cppSize,
            compileDuration: job.compileDuration,
            uploadDuration: job.uploadDuration,
            jobs: jobs,
            jobsStarted: jobsStarted,
            jobsFailed: jobsFailed,
            jobsFinished: jobsFinished,
            jobsScheduled: jobsScheduled,
            cacheHits: objectCache ? objectCache.hits : 0
        };
        if (monitorsLog) {
            console.log("send to monitors", info);
        }
        monitors.forEach((monitor) => {
            monitor.send(info);
        });
    }
}

function builderToMonitorInfo(
    builder: Builder,
    type: "builderAdded" | "builderRemoved"
): BuilderAddedMessage | BuilderRemovedMessage {
    return {
        type: type,
        id: builder.id,
        ip: builder.ip,
        name: builder.name,
        hostname: builder.hostname,
        slots: builder.slots,
        port: builder.port,
        jobsPerformed: builder.jobsPerformed,
        compileSpeed: builder.jobsPerformed / builder.totalCompileSpeed || 0,
        uploadSpeed: builder.jobsPerformed / builder.totalUploadSpeed || 0,
        system: builder.system,
        created: builder.created.toString(),
        npmVersion: builder.npmVersion,
        environments: builder.environments ? Object.keys(builder.environments) : [],
        labels: builder.labels
    };
}

function insertBuilder(builder: Builder): void {
    builders.add(builder);
    assert(typeof builder.slots === "number");
    capacity += builder.slots;
    if (monitors.length) {
        const info = builderToMonitorInfo(builder, "builderAdded");
        if (monitorsLog) {
            console.log("send to monitors", info);
        }
        monitors.forEach((monitor) => {
            monitor.send(info);
        });
    }
}

function forEachBuilder(cb: (builder: Builder) => void): void {
    for (const builder of builders) {
        cb(builder);
    }
}

function onObjectCacheCleared(): void {
    jobsFailed = 0;
    jobsStarted = 0;
    jobsScheduled = 0;
    jobsFinished = 0;
    const msg = { type: "clearObjectCache" };
    forEachBuilder((builder) => {
        builder.send(msg);
    });
    const info = statsMessage();
    monitors.forEach((monitor) => {
        monitor.send(info);
    });
}

function setObjectCacheEnabled(on: boolean): void {
    if (on && !objectCache) {
        objectCache = new ObjectCacheManager(option);
        objectCache.on("cleared", onObjectCacheCleared);
        server.objectCache = true;
    } else if (!on && objectCache) {
        objectCache.removeAllListeners();
        objectCache = undefined;
        server.objectCache = false;
    }
}

if (option("object-cache")) {
    setObjectCacheEnabled(true);
}

function removeBuilder(builder: Builder): void {
    assert(typeof builder.slots === "number");
    capacity -= builder.slots;
    builders.delete(builder);

    if (monitors.length) {
        const info = builderToMonitorInfo(builder, "builderRemoved");
        if (monitorsLog) {
            console.log("send to monitors", info);
        }
        monitors.forEach((monitor) => {
            monitor.send(info);
        });
    }
}

interface EnvInfo {
    path: string;
    hash: string;
    size: number;
    created: number;
}

function purgeEnvironmentsToMaxSize(): Promise<boolean> {
    return new Promise<boolean>((resolve: (val: boolean) => void) => {
        let max = option("max-environment-size");
        if (typeof max === "string") {
            max = bytes.parse(max);
        } else if (typeof max !== "number") {
            max = 0;
        }
        if (!max) {
            resolve(false);
            return;
        }

        let maxSize: number = max;

        const p = Environments.instance.path;
        try {
            let purged = false;
            fs.readdirSync(p)
                .map((file: string) => {
                    // console.log("got file", file);
                    const abs = path.join(p, file);
                    if (file.length !== 47 || file.indexOf(".tar.gz", 40) !== 40) {
                        try {
                            console.log("Removing unexpected file", abs);
                            fs.removeSync(abs);
                        } catch (err) {
                            console.error("Failed to remove file", abs, err);
                        }
                        return undefined;
                    }
                    let stat;
                    try {
                        stat = fs.statSync(abs);
                    } catch (err) {
                        return undefined;
                    }
                    return {
                        path: abs,
                        hash: file.substr(0, 40),
                        size: stat.size,
                        created: stat.birthtimeMs
                    };
                })
                .filter((x: EnvInfo | undefined) => x)
                .sort((a: EnvInfo | undefined, b: EnvInfo | undefined) => {
                    // console.log(`comparing ${a.path} ${a.created} to ${b.path} ${b.created}`);
                    return (b?.created || 0) - (a?.created || 0);
                })
                .forEach((env: EnvInfo | undefined) => {
                    if (!env) {
                        return;
                    }
                    if (maxSize >= env.size) {
                        maxSize -= env.size;
                        return;
                    }
                    purged = true;
                    Environments.instance.remove(env.hash);
                    console.log("Should purge env", env.hash, maxSize, env.size);
                });
            resolve(purged);
        } catch (err) {
            resolve(false);
        }
    });
}

function syncEnvironments(builder?: Builder): void {
    if (!builder) {
        forEachBuilder(syncEnvironments);
        return;
    }
    const needs = [];
    const unwanted = [];
    const compilerInfo: Record<string, CompilerInfo> = {};
    verbose("scheduler has", Object.keys(Environments.instance.environments).sort());
    assert(builder.environments);
    assert(builder.system);
    verbose("builder has", builder.ip, Object.keys(builder.environments).sort());
    for (const env in Environments.instance.environments) {
        if (env in builder.environments) {
            builder.environments[env] = -1;
        } else if (Environments.instance.environments[env].canRun(builder.system)) {
            needs.push(env);
            compilerInfo[env] = Environments.instance.environments[env].compilerInfo;
        }
    }
    for (const env in builder.environments) {
        if (builder.environments[env] !== -1) {
            unwanted.push(env);
            delete builder.environments[env];
        } else {
            builder.environments[env] = true;
        }
    }
    verbose("unwanted", unwanted);
    verbose("needs", needs);
    if (unwanted.length) {
        builder.send({ type: "dropEnvironments", environments: unwanted });
    }
    if (needs.length) {
        const message: EnvironmentsMessage = { type: "getEnvironments", environments: needs, compilerInfo };
        builder.send(message);
    }
}

function environmentsInfo(): unknown {
    const ret: Record<string, unknown> = Object.assign({}, Environments.instance.environments);
    ret.maxSize = option("max-environment-size") || 0;
    const max = option("max-environment-size");
    ret.maxSizeBytes = max ? bytes.parse(String(max)) || 0 : 0;
    let usedSizeBytes = 0;
    for (const hsh in Environments.instance.environments) {
        const env = Environments.instance.environments[hsh];
        if (env.size) {
            usedSizeBytes += env.size;
        }
    }
    ret.usedSize = bytes.format(usedSizeBytes);
    ret.links = Environments.instance.linksInfo();
    ret.usedSizeBytes = usedSizeBytes;
    return ret;
}

server.on("listen", (app: express.Application) => {
    app.get("/environments", (req: express.Request, res: express.Response) => {
        const pretty = req.query && req.query.unpretty ? undefined : 4;
        res.send(JSON.stringify(environmentsInfo(), null, pretty) + "\n");
    });

    app.get("/clear-log-files", (_: express.Request, res: express.Response) => {
        clearLogFiles();
        res.sendStatus(200);
    });

    app.get("/builders", (req: express.Request, res: express.Response) => {
        const ret = [];
        const now = Date.now();
        for (const builder of builders) {
            ret.push({
                ip: builder.ip,
                name: builder.name,
                labels: builder.labels,
                slots: builder.slots,
                port: builder.port,
                activeClients: builder.activeClients,
                jobsScheduled: builder.jobsScheduled,
                lastJob: builder.lastJob ? new Date(builder.lastJob).toString() : "",
                jobsPerformed: builder.jobsPerformed,
                compileSpeed: builder.jobsPerformed / builder.totalCompileSpeed || 0,
                uploadSpeed: builder.jobsPerformed / builder.totalUploadSpeed || 0,
                hostname: builder.hostname,
                system: builder.system,
                created: builder.created,
                load: builder.load,
                uptime: now - builder.created.valueOf(),
                npmVersion: builder.npmVersion,
                environments: Object.keys(builder.environments)
            });
        }
        const pretty = req.query && req.query.unpretty ? undefined : 4;
        res.send(JSON.stringify(ret, null, pretty) + "\n");
    });

    app.get("/daemons", (req: express.Request, res: express.Response) => {
        const ret = [];
        const now = Date.now();
        for (const daemon of daemons) {
            ret.push({
                ip: daemon.ip,
                name: daemon.name,
                labels: daemon.labels,
                port: daemon.port,
                hostname: daemon.hostname,
                created: daemon.created,
                uptime: now - daemon.created.valueOf(),
                npmVersion: daemon.npmVersion
            });
        }
        const pretty = req.query && req.query.unpretty ? undefined : 4;
        res.send(JSON.stringify(ret, null, pretty) + "\n");
    });

    app.get("/info", (req: express.Request, res: express.Response) => {
        const now = Date.now();
        const jobs = jobsFailed + jobsStarted + (objectCache ? objectCache.hits : 0);
        function percentage(count: number): unknown {
            return { count: count, percentage: (count ? (count * 100) / jobs : 0).toFixed(1) + "%" };
        }

        const obj = {
            builderCount: builders.size,
            daemonCount: daemons.size,
            npmVersion: schedulerNpmVersion,
            environments: environmentsInfo(),
            configVersion: common.Version,
            capacity,
            activeJobs,
            peaks: peakData(),
            jobsFailed: percentage(jobsFailed),
            jobsStarted,
            jobs,
            jobsScheduled,
            jobsFinished: percentage(jobsFinished),
            cacheHits: percentage(objectCache ? objectCache.hits : 0),
            uptimeMS: now - serverStartTime,
            uptime: humanizeDuration(now - serverStartTime),
            serverStartTime: new Date(serverStartTime).toString()
        };
        const pretty = req.query && req.query.unpretty ? undefined : 4;
        res.send(JSON.stringify(obj, null, pretty) + "\n");
    });

    app.get("/objectcache", (req: express.Request, res: express.Response) => {
        if ("on" in req.query) {
            if (option("object-cache")) {
                setObjectCacheEnabled(true);
                res.sendStatus(200);
            } else {
                res.sendStatus(400);
            }
            return;
        }

        if ("off" in req.query) {
            setObjectCacheEnabled(false);
            res.sendStatus(200);
            return;
        }

        if (!objectCache) {
            res.sendStatus(404);
            return;
        }

        if (req.query && "clear" in req.query) {
            objectCache.clear();
            res.sendStatus(200);
        } else if (req.query && "distribute" in req.query) {
            objectCache.distribute(req.query, res);
        } else {
            const pretty = req.query && req.query.unpretty ? undefined : 4;
            res.send(JSON.stringify(objectCache.dump(req.query || {}), null, pretty) + "\n");
        }
    });

    app.get("/quit-builders", (req, res) => {
        res.sendStatus(200);
        const msg = {
            type: "quit",
            code: req.query.code || 0,
            purgeEnvironments: "purge_environments" in req.query
        };
        console.log("Sending quit message to builders", msg, builders.size);
        for (const builder of builders) {
            builder.send(msg);
        }
    });

    app.get("/environment/*", (req, res) => {
        const h = req.path.substr(13);
        const env = Environments.instance.environment(h);
        console.log("got env request", h, env);
        if (!env) {
            res.sendStatus(404);
            return;
        }

        const rstream = fs.createReadStream(env.path);
        rstream.on("error", (err) => {
            console.error("Got read stream error for", env.path, err);
            rstream.close();
            if (!res.headersSent) {
                res.sendStatus(500);
            } else {
                res.destroy(err);
            }
        });
        rstream.pipe(res);
    });

    app.get("/quit", (req, res) => {
        console.log("quitting", req.query);
        if ("purge_environments" in req.query) {
            try {
                fs.removeSync(path.join(common.cacheDir(), "environments"));
            } catch (err) {
                /* */
            }
        }
        res.sendStatus(200);
        setTimeout(() => process.exit(), 100);
    });

    app.post("/builder-command", (req, res) => {
        console.log("Got builder command", req.body);
        if (!req.body || !req.body.builder || !req.body.command) {
            res.sendStatus(404);
            return;
        }
        let found: Builder | undefined;

        for (const builder of builders) {
            console.log(builder.ip, builder.name, builder.hostname, req.body.builder);
            if (
                builder.ip === req.body.builder ||
                builder.name === req.body.builder ||
                builder.hostname === req.body.builder
            ) {
                found = builder;
                break;
            }
        }
        if (!found) {
            console.log("Didn't find builder", req.body);
            res.sendStatus(404);
            return;
        }

        let timedOut = false;

        const id = ++nextCommandId;
        const cmd = { type: "command", command: req.body.command, id };
        console.log("Sending command to builder", found.ip, found.name, cmd);
        found.send(cmd);

        const onCommand = (message: unknown): void => {
            assert(found);
            if (timedOut) {
                console.log("Timed out already");
                return;
            }
            console.log("Got message from builder", found.ip, found.name, "\n", message);
            if (message && typeof message === "object") {
                const msg = message as Record<string, number | string>;
                if (msg.id === id) {
                    found.removeListener("command", onCommand);
                    clearTimeout(timeOut);
                    if (req.body.json) {
                        res.send(JSON.stringify(message, null, 4));
                    } else {
                        res.send(`Builder: ${found.ip} (${found.name})
Command: ${req.body.command}
${msg.stdout ? "stdout:\n" + msg.stdout + "\n" : ""}${msg.stderr ? "stderr:\n" + msg.stderr : ""}
`);
                    }
                }
            }
        };

        found.addListener("command", onCommand);

        const timeOut = setTimeout(() => {
            timedOut = true;
            if (found) {
                found.removeListener("command", onCommand);
            }
            res.sendStatus(408);
        }, parseInt(req.body.timeout) || 30000);

        console.log("Got builder command", req.body);

        // res.sendStatus(200);
    });
});

function updateLogFilesToMonitors(): void {
    if (monitors.length) {
        fs.readdir(logFileDir, (err, files) => {
            if (files) {
                files = files.reverse();
            }
            const msg = { type: "logFiles", files: files || [] };
            // console.log("sending files", msg);
            monitors.forEach((monitor) => {
                monitor.send(msg);
            });
        });
    }
}

function clearLogFiles(): void {
    fs.readdir(logFileDir, (err, files) => {
        if (err) {
            console.log("Got error removing log files", err);
            return;
        }

        for (const file of files) {
            fs.unlink(path.join(logFileDir, file), (error: NodeJS.ErrnoException): void => {
                if (error) {
                    console.log("failed to remove file", path.join(logFileDir, file), error);
                }
            });
        }
        updateLogFilesToMonitors();
    });
}

try {
    fs.watch(logFileDir, (type: string) => {
        if (type === "rename") {
            updateLogFilesToMonitors();
        }
    });
} catch (err) {
    /* */
}

function formatDate(date: Date): string {
    const year = date.getFullYear();
    let month: string | number = date.getMonth() + 1; // months are zero indexed
    let day: string | number = date.getDate();
    let hour: string | number = date.getHours();
    let minute: string | number = date.getMinutes();
    let second: string | number = date.getSeconds();

    if (month < 10) {
        month = "0" + month;
    }
    if (day < 10) {
        day = "0" + day;
    }
    if (hour < 10) {
        hour = "0" + hour;
    }
    if (minute < 10) {
        minute = "0" + minute;
    }
    if (second < 10) {
        second = "0" + second;
    }
    return `${year}_${month}_${day}_${hour}:${minute}:${second}`;
}

interface LogEntry {
    source: string;
    ip: string;
    contents: string;
}

function addLogFile(log: LogEntry): void {
    try {
        fs.writeFileSync(path.join(logFileDir, `${formatDate(new Date())} ${log.source} ${log.ip}`), log.contents);
    } catch (err) {
        console.error(`Failed to write log file from ${log.ip}`, err);
    }
}

server.on("builder", (builder: Builder) => {
    // Builders must run exactly the scheduler's version, older or newer. The
    // builder reacts to version_mismatch by reinstalling required_version and
    // restarting, so this is also what rolls builders back when the scheduler
    // is pinned to an older release. Plain string comparison also means an
    // empty or malformed version is rejected instead of throwing.
    if (builder.npmVersion !== schedulerNpmVersion) {
        console.log(
            `builder ${builder.ip} has bad npm version: ${builder.npmVersion} should have been: ${schedulerNpmVersion}`
        );
        builder.send({ type: "version_mismatch", required_version: schedulerNpmVersion, code: 1 });
        return;
    }
    builder.activeClients = 0;
    insertBuilder(builder);
    console.log(
        "builder connected",
        builder.npmVersion,
        builder.ip,
        builder.name || "",
        builder.hostname || "",
        Object.keys(builder.environments),
        "builderCount is",
        builders.size
    );
    syncEnvironments(builder);

    builder.on("environments", (message: { environments: string[] }) => {
        builder.environments = {};
        message.environments.forEach((env: string) => (builder.environments[env] = true));
        syncEnvironments(builder);
    });

    builder.on("log", (event) => {
        addLogFile({ source: "builder", ip: builder.ip, contents: event.message });
    });

    builder.on("error", (msg) => {
        console.error(`builder error '${msg}' from ${builder.ip}`);
    });

    builder.on("objectCache", (msg) => {
        if (objectCache) {
            objectCache.addNode(builder, msg);
        }
    });

    builder.on("objectCacheAdded", (msg) => {
        if (objectCache) {
            objectCache.insert(msg, builder);
        }
    });

    builder.on("objectCacheRemoved", (msg) => {
        if (objectCache) {
            objectCache.remove(msg, builder);
        }
    });

    builder.on("close", () => {
        removeBuilder(builder);
        if (objectCache) {
            objectCache.removeNode(builder);
        }
        console.log(
            `builder disconnected ${builder.ip}:${builder.port} ${builder.name} ${builder.hostname} builderCount is ${builders.size}`
        );
        builder.removeAllListeners();
    });

    builder.on("load", (message) => {
        builder.load = message.measure;
        // console.log(message);
    });

    builder.on("jobStarted", (job) => {
        ++jobsStarted;
        // The builder reports its ip from a request header that may be missing.
        jobStartedOrScheduled("jobStarted", {
            ...job,
            builder: { ...job.builder, id: builder.id, ip: job.builder.ip || builder.ip }
        });
    });
    builder.on("jobFinished", (job) => {
        jobFinished(builder, job);
    });
    builder.on("cacheHit", (job) => {
        cacheHit(builder, job);
    });

    builder.on("jobAborted", (job) => {
        console.log(`builder: ${builder.ip}:${builder.port} aborted a job`, job);
        if (monitors.length) {
            const info = {
                type: "jobAborted",
                id: job.id
            };

            monitors.forEach((monitor) => {
                monitor.send(info);
            });
        }
    });
});

const pendingEnvironments: Record<string, boolean> = {};
function requestEnvironment(compile: Compile): boolean {
    if (compile.environment in pendingEnvironments) {
        return false;
    }
    if (!compile.canUploadEnvironment) {
        // Tell it what we are missing but leave the pending slot open: this client
        // is going to reconnect with a websocket of its own to do the upload, and
        // that connection is the one that has to claim the slot and get the
        // listeners below.
        console.log(`Asking ${compile.name} ${compile.ip} to upload ${compile.environment} over a direct connection`);
        compile.send({ type: "needsEnvironment" });
        // Nothing further will ever happen on this job -- the upload arrives on a
        // new connection -- so release it now rather than holding it for the whole
        // local compile fiskc does in the meantime. The direct branch below must
        // NOT do this: that client uploads over this very socket.
        compile.close();
        return true;
    }
    pendingEnvironments[compile.environment] = true;

    verbose(`Asking ${compile.name} ${compile.ip} to upload ${compile.environment}`);
    compile.send({ type: "needsEnvironment" });

    let file: File | undefined;
    let gotLast = false;
    compile.on("uploadEnvironment", (environment) => {
        file = Environments.instance.prepare(environment);
        verbose("Got environment message", environment, typeof file);
        if (!file) {
            // we already have this environment
            console.error("already got environment", environment.message);
            compile.send({ error: "already got environment" });
            compile.close();
            return;
        }
        const hsh = environment.hash;
        compile.on("uploadEnvironmentData", (env) => {
            if (!file) {
                console.error("no pending file");
                compile.send({ error: "no pending file" });
                compile.close();
                return;
            }
            if (env.last) {
                gotLast = true;
                verbose("Got environmentdata message", env.data.length, env.last);
            }
            file.save(env.data)
                .then(() => {
                    if (env.last) {
                        assert(file);
                        file.close();
                        compile.close();
                        return Environments.instance.complete(file);
                    }
                    return undefined;
                })
                .then((): Promise<boolean> | undefined => {
                    if (env.last) {
                        file = undefined;
                        // send any new environments to builders
                        delete pendingEnvironments[hsh];
                        return purgeEnvironmentsToMaxSize();
                    }
                    return undefined;
                })
                .then(() => {
                    if (env.last) {
                        syncEnvironments();
                    }
                })
                .catch((error) => {
                    console.error("Got some error here", error);
                    file = undefined;
                });
        });
    });
    compile.on("error", (msg) => {
        console.error(`upload error '${msg}' from ${compile.ip}`);
        if (file) {
            file.discard();
            file = undefined;
        }
        delete pendingEnvironments[compile.environment];
    });
    compile.once("close", () => {
        if (file && !gotLast) {
            console.log("compile with upload closed", compile.environment, "discarding");
            file.discard();
            file = undefined;
        }
        delete pendingEnvironments[compile.environment];
    });
    return true;
}

server.on("clientVerify", (clientVerify: Client) => {
    if (clientTooOld(clientVerify.npmVersion)) {
        clientVerify.send("version_mismatch", { minimum_version: `${clientMinimumVersion}` });
    } else {
        clientVerify.send("version_verified", { minimum_version: `${clientMinimumVersion}` });
    }
});

// Also gives the connection an "error" listener: EventEmitter throws on an
// unhandled "error" event, and this one would take the scheduler down with it.
server.on("daemon", (daemon: DaemonConnection) => {
    console.log(`daemon connected ${daemon.ip} ${daemon.name} ${daemon.hostname} version ${daemon.npmVersion}`);
    daemon.on("error", (err: Error | string) => {
        console.error(`daemon error ${daemon.ip}: ${typeof err === "string" ? err : err.message}`);
        // ### do I get a close if I get an error?
        daemons.delete(daemon);
    });
    daemon.on("close", () => {
        console.log(`daemon disconnected ${daemon.ip} ${daemon.name}`);
        daemon.removeAllListeners();
        daemons.delete(daemon);
    });
    daemons.add(daemon);
});

interface JobRequest {
    environment: string;
    sourcePath: string;
    ip: string;
    name: string;
    hostname: string;
    user: string;
    npmVersion: string;
    sha1?: string;
    builder?: string;
    labels?: string[];
    // The client can pin its target itself, so it may be sent to a builder that
    // runs the same compiler built for another host.
    crossCompile?: boolean;
}

type JobResult =
    | { kind: "builder"; builder: Builder; data: Record<string, string | string[] | undefined | number | boolean> }
    | { kind: "needsEnvironment" }
    | { kind: "noBuilder"; reason: string }
    | { kind: "versionMismatch" };

// Undoes what a successful scheduleJob() reserved. The compile event handler
// releases each reservation once when its connection closes or reports an error.
function releaseJob(builder: Builder, id: number, reason: string): void {
    --builder.activeClients;
    --activeJobs;
    if (monitors.length) {
        const info: JobReleasedMessage = { type: "jobReleased", id, reason };
        if (monitorsLog) {
            console.log("send to monitors", info);
        }
        monitors.forEach((monitor) => {
            monitor.send(info);
        });
    }
}

// Close reasons come through as a Buffer from ws and as a string from daemon jobs.
function closeReason(event: unknown): string {
    const reason = (event as { reason?: unknown } | undefined)?.reason;
    if (reason === undefined || reason === null) {
        return "";
    }
    return String(reason).substring(0, 64);
}

// The scheduling decision, independent of how the request arrived. A fiskc
// talking straight to /compile and a daemon multiplexing a whole host's jobs
// over /daemon both land here, so the two transports cannot drift on scoring,
// counters or what the monitors are told.
//
// requestUpload() claims the upload on a direct Compile. A Compile relayed by a
// DaemonConnection asks the client to reconnect with a dedicated upload socket.
function scheduleJob(req: JobRequest, requestUpload: () => boolean): JobResult {
    if (clientTooOld(req.npmVersion)) {
        ++jobsFailed;
        return { kind: "versionMismatch" };
    }

    const usableEnvs = Environments.instance.compatibleEnvironments(req.environment);
    if (!Environments.instance.hasEnvironment(req.environment) && requestUpload()) {
        ++jobsFailed;
        return { kind: "needsEnvironment" };
    }

    if (!usableEnvs.length) {
        console.log(`We're already waiting for ${req.environment} and we don't have any compatible ones`);
        ++jobsFailed;
        return { kind: "noBuilder", reason: `waiting for environment ${req.environment}` };
    }

    const score = (s: Builder): number => {
        const available = Math.min(4, s.slots - s.activeClients);
        return available * (1 - s.load);
    };
    let builder: undefined | Builder;
    let bestScore = Number.MIN_SAFE_INTEGER;
    let env: undefined | string;
    // ### should have a function match(s) that checks for env, score and req.builder etc
    let foundInCache = false;

    const filterBuilder = (s: Builder): boolean => {
        if (req.builder && req.builder !== s.ip && req.builder !== s.name) {
            return false;
        }

        if (req.labels) {
            for (let i = 0; i < req.labels.length; ++i) {
                if (!s.labels || s.labels.indexOf(req.labels[i]) === -1) {
                    return false;
                }
            }
        }
        return true;
    };

    // Picks the best builder that has one of envs, preferring builders whose
    // object cache already holds this job's output.
    const pickBuilder = (envs: string[]): void => {
        if (objectCache && req.sha1) {
            const data = objectCache.get(req.sha1);
            if (data) {
                data.nodes.forEach((s) => {
                    if (!filterBuilder(s)) {
                        return;
                    }
                    let candidateEnv: string | undefined;
                    for (let i = 0; i < envs.length; ++i) {
                        if (envs[i] in s.environments) {
                            candidateEnv = envs[i];
                            break;
                        }
                    }
                    if (!candidateEnv) {
                        return;
                    }
                    const builderScore = score(s);
                    if (
                        !builder ||
                        builderScore > bestScore ||
                        (builderScore === bestScore && s.lastJob < builder.lastJob)
                    ) {
                        bestScore = builderScore;
                        builder = s;
                        foundInCache = true;
                        env = candidateEnv;
                    }
                });
            }
        }
        if (!builder) {
            forEachBuilder((s) => {
                if (!filterBuilder(s)) {
                    return;
                }

                for (let i = 0; i < envs.length; ++i) {
                    if (envs[i] in s.environments) {
                        const builderScore = score(s);
                        if (
                            !builder ||
                            builderScore > bestScore ||
                            (builderScore === bestScore && s.lastJob < builder.lastJob)
                        ) {
                            bestScore = builderScore;
                            builder = s;
                            env = envs[i];
                            break;
                        }
                    }
                }
            });
        }
    };

    pickBuilder(usableEnvs);

    // Nobody can run this compiler, but maybe the same compiler built for
    // another host. Only as a last resort: the client then has to work out its
    // exact target, which costs it a driver invocation per job.
    let crossCompile = false;
    if (!builder && req.crossCompile) {
        const crossEnvs = Environments.instance.crossCompatibleEnvironments(req.environment);
        if (crossEnvs.length) {
            pickBuilder(crossEnvs);
            crossCompile = builder !== undefined;
        }
    }
    if (!builder) {
        ++jobsFailed;
        if (req.builder) {
            console.log(
                `Specific builder "${req.builder}" was requested and we couldn't find a builder with that ${req.environment}`
            );
            return { kind: "noBuilder", reason: `no builder named ${req.builder}` };
        }

        if (req.labels) {
            console.log(
                `Specific labels "${req.labels}" were specified we couldn't match ${req.environment} with any builder with those labels`
            );
            return { kind: "noBuilder", reason: `no builder with labels ${req.labels.join(" ")}` };
        }
        console.log("No builder for you", req.ip);
        return { kind: "noBuilder", reason: "no builder available" };
    }

    const data: Record<string, string | string[] | undefined | number | boolean> = {};
    if (env && env !== req.environment) {
        data.environment = env;
        if (crossCompile) {
            // The client appends its own target arguments; nothing to add here.
            data.crossCompile = true;
        } else {
            data.extraArgs = Environments.instance.extraArgs(req.environment, env);
        }
    }
    ++activeJobs;
    const utilization = activeJobs / capacity;
    let peakInfo = false;
    const now = Date.now();
    peaks.forEach((peak) => {
        if (peak.record(now, activeJobs, utilization)) {
            peakInfo = true;
        }
    });
    if (peakInfo && monitors.length) {
        const info = statsMessage();
        monitors.forEach((monitor) => {
            monitor.send(info);
        });
    }
    ++builder.activeClients;
    ++builder.jobsScheduled;
    if (logJobs) {
        console.log(
            `${req.name} ${req.ip} ${req.sourcePath} was assigned to builder ${builder.ip} ${builder.port} ${builder.name} score: ${bestScore} objectCache: ${foundInCache}. ` +
                (crossCompile ? `Cross compiling with environment ${env}. ` : "") +
                `Builder has ${builder.activeClients} and performed ${builder.jobsScheduled} jobs. Total active jobs is ${activeJobs}`
        );
    }
    builder.lastJob = Date.now();
    const id = nextJobId();
    data.id = id;
    data.ip = builder.ip;
    data.hostname = builder.hostname;
    data.port = builder.port;
    jobStartedOrScheduled("jobScheduled", {
        client: {
            name: req.name,
            hostname: req.hostname,
            ip: req.ip,
            user: req.user,
            labels: req.labels
        },
        builder: {
            id: builder.id,
            name: builder.name,
            hostname: builder.hostname,
            ip: builder.ip,
            user: builder.user,
            port: builder.port
        },
        id: id,
        sourcePath: req.sourcePath,
        objectCache: foundInCache
    });
    ++jobsScheduled;
    return { kind: "builder", builder, data };
}

server.on("compile", (compile: Compile) => {
    compile.on("log", (event: { message: string }) => {
        addLogFile({ source: "client", ip: compile.ip, contents: event.message });
    });

    const result = scheduleJob(
        {
            environment: compile.environment,
            sourcePath: compile.sourcePath,
            ip: compile.ip,
            name: compile.name,
            hostname: compile.hostname,
            user: compile.user,
            npmVersion: compile.npmVersion,
            sha1: compile.sha1,
            builder: compile.builder,
            labels: compile.labels,
            crossCompile: compile.crossCompile
        },
        () => requestEnvironment(compile)
    );

    // Every dead end below closes the client. On a real websocket fiskc did that
    // for us by disconnecting; a job relayed by a daemon has no socket to drop, so
    // without this it sits in DaemonConnection.jobs holding a Compile until the
    // daemon notices fiskc exit -- which for these paths means all the way through
    // the local compile fiskc falls back to.
    switch (result.kind) {
        case "versionMismatch":
            compile.send("version_mismatch", { minimum_version: `${clientMinimumVersion}` });
            compile.close();
            return;
        case "needsEnvironment":
            // requestEnvironment() already sent the message and took over the socket.
            return;
        case "noBuilder":
            compile.send("builder", {});
            compile.close();
            return;
        case "builder":
            break;
    }

    compile.send("builder", result.data);

    let builder: undefined | Builder = result.builder;
    const id = result.data.id as number;
    compile.on("error", (msg) => {
        if (builder) {
            releaseJob(builder, id, "error");
            builder = undefined;
        }
        console.error(`compile error '${msg}' from ${compile.ip}`);
    });
    compile.on("close", (event: unknown) => {
        // console.log("Client disappeared");
        compile.removeAllListeners();
        if (builder) {
            releaseJob(builder, id, closeReason(event));
            builder = undefined;
        }
    });
});

function writeConfiguration(change: unknown): void {
    console.log(writeConfiguration, change);
}

function hash(password: string, salt: Buffer): Promise<Buffer> {
    return new Promise((resolve, reject) => {
        crypto.pbkdf2(password, salt, 12000, 256, "sha512", (err: Error | null, hsh: Buffer) => {
            if (err) {
                reject(err);
            } else {
                resolve(hsh);
            }
        });
    });
}

function randomBytes(byteLength: number): Promise<Buffer> {
    return new Promise((resolve, reject) => {
        crypto.randomBytes(byteLength, (err: Error | null, result: Buffer) => {
            if (err) {
                reject(new Error(`Failed to random bytes ${err}`));
            } else {
                resolve(result);
            }
        });
    });
}

function sendInfoToClient(client: Client): void {
    forEachBuilder((builder) => {
        const info = builderToMonitorInfo(builder, "builderAdded");
        if (monitorsLog) {
            console.log("sending to monitor", info);
        }
        client.send(info);
    });
    const info = statsMessage();
    if (monitorsLog) {
        console.log("sending info to monitor", info);
    }

    client.send(info);

    const scheduler = { version: schedulerNpmVersion, type: "schedulerInfo" };
    client.send(scheduler);
}

interface User {
    cookie: string;
    cookieIp: string;
    cookieExpiration: number;
    salt: string;
    hash: string;
}

server.on("monitor", (client: Client) => {
    if (monitorsLog) {
        console.log("Got monitor", client.ip, client.hostname);
    }
    monitors.push(client);
    const remove = (): void => {
        const idx = monitors.indexOf(client);
        if (idx !== -1) {
            monitors.splice(idx, 1);
        }
        client.removeAllListeners();
    };
    let user: string | undefined;
    client.on("message", (messageText) => {
        if (monitorsLog) {
            console.log("Got message from monitor", client.ip, client.hostname, messageText);
        }
        let message: MonitorMessage;
        try {
            message = JSON.parse(messageText);
        } catch (err) {
            console.error(`Bad json message from monitor ${(err as Error).message}`);
            client.send({ success: false, error: `Bad message won't parse as JSON: ${err}` });
            client.close();
            return;
        }
        switch (message.type) {
            case "sendInfo":
                sendInfoToClient(client);
                break;
            case "clearLogFiles":
                clearLogFiles();
                updateLogFilesToMonitors();
                break;
            case "logFiles":
                // console.log("logFiles:", message);
                fs.readdir(logFileDir, (err, files) => {
                    if (files) {
                        files = files.reverse();
                    }
                    verbose("sending files", files);
                    client.send({ type: "logFiles", files: files || [] });
                });
                break;
            case "logFile": {
                // console.log("logFile:", message);
                if (!message.file || message.file.indexOf("../") !== -1 || message.file.indexOf("/..") !== -1) {
                    client.close();
                    return;
                }
                const f = path.join(logFileDir, message.file);
                fs.readFile(f, "utf8", (err, contents) => {
                    // console.log("sending file", f, contents.length);
                    client.send({ type: "logFile", file: f, contents: contents || "" });
                });
                break;
            }
            case "readConfiguration":
                break;
            case "writeConfiguration":
                if (!user) {
                    client.send({
                        type: "writeConfiguration",
                        success: false,
                        error: `Unauthenticated message: ${message.type}`
                    });
                    return;
                }
                writeConfiguration(message);
                break;
            case "listEnvironments":
                client.send({ type: "listEnvironments", environments: environmentsInfo() });
                break;
            case "linkEnvironments":
                Environments.instance
                    .link(
                        message.srcHash ?? "",
                        message.targetHash ?? "",
                        message.arguments ?? [],
                        message.blacklist ?? []
                    )
                    .then(() => {
                        const info = { type: "listEnvironments", environments: environmentsInfo() };
                        monitors.forEach((monitor) => {
                            monitor.send(info);
                        });
                    })
                    .catch((err) => {
                        console.error("Failed to link environments", err);
                    });
                break;
            case "unlinkEnvironments":
                Environments.instance
                    .unlink(message.srcHash, message.targetHash)
                    .then(() => {
                        const info = { type: "listEnvironments", environments: environmentsInfo() };
                        monitors.forEach((monitor) => {
                            monitor.send(info);
                        });
                    })
                    .catch((err) => {
                        console.error("Failed to unlink environments", err);
                    });
                break;
            case "listUsers": {
                if (!user) {
                    client.send({
                        type: "listUsers",
                        success: false,
                        error: `Unauthenticated message: ${message.type}`
                    });
                    return;
                }
                db.get("users")
                    .then((users) => {
                        if (!users) {
                            users = {};
                        }
                        client.send({ type: "listUsers", success: true, users: Object.keys(users) });
                    })
                    .catch((err) => {
                        console.error(`Something went wrong ${message.type} ${err.toString()} ${err.stack}`);
                        client.send({ type: "listUsers", success: false, error: err.toString() });
                    });
                break;
            }
            case "removeUser": {
                if (!user) {
                    client.send({
                        type: "removeUser",
                        success: false,
                        error: `Unauthenticated message: ${message.type}`
                    });
                    return;
                }
                if (!message.user) {
                    client.send({ type: "removeUser", success: false, error: "Bad removeUser message" });
                    return;
                }

                if (pendingUsers[message.user]) {
                    client.send({ type: "removeUser", success: false, error: "Someone's here already" });
                    return;
                }
                pendingUsers[message.user] = true;
                db.get("users")
                    .then((users?: Record<string, unknown>) => {
                        if (!users || !message.user || !users[message.user]) {
                            throw new Error(`user ${message.user} doesn't exist`);
                        }
                        delete users[message.user];
                        return db.set("users", users);
                    })
                    .then(() => {
                        client.send({ type: "removeUser", success: true, user: message.user });
                    })
                    .catch((err) => {
                        console.error(`Something went wrong ${message.type} ${err.toString()} ${err.stack}`);
                        client.send({ type: "removeUser", success: false, error: err.toString() });
                    })
                    .finally(() => {
                        if (message.user) {
                            delete pendingUsers[message.user];
                        }
                    });

                // console.log("gotta remove user", message);
                break;
            }
            case "login": {
                user = undefined;
                if (!message.user || (!message.password && !message.hmac)) {
                    client.send({ type: "login", success: false, error: "Bad login message" });
                    return;
                }
                let users: Record<string, User> = {};
                db.get("users")
                    .then((u: Record<string, unknown> | undefined) => {
                        users = u as Record<string, User>;
                        if (!users || !message.user || !users[message.user]) {
                            throw new Error(`User: ${message.user} does not seem to exist`);
                        }
                        if (message.hmac) {
                            if (!users[message.user].cookie) {
                                throw new Error("No cookie");
                            } else if (users[message.user].cookieIp !== client.ip) {
                                throw new Error("Wrong ip address");
                            } else if ((users[message.user].cookieExpiration || 0) <= Date.now()) {
                                throw new Error("Cookie expired");
                            } else {
                                const hmac = crypto.createHmac(
                                    "sha512",
                                    Buffer.from(users[message.user].cookie, "base64")
                                );
                                hmac.write(client.nonce);
                                hmac.end();
                                const hmacString = hmac.read().toString("base64");
                                if (hmacString !== message.hmac) {
                                    throw new Error(`Wrong password ${message.user}`);
                                }
                                return undefined;
                            }
                        } else {
                            return hash(message.password || "", Buffer.from(users[message.user].salt, "base64")).then(
                                (hsh: Buffer) => {
                                    if (users[message.user || ""]?.hash !== hsh.toString("base64")) {
                                        throw new Error(`Wrong password ${message.user}`);
                                    }
                                }
                            );
                        }
                    })
                    .then(() => {
                        return randomBytes(256);
                    })
                    .then((cookie) => {
                        user = message.user;
                        const expiration = new Date(Date.now() + 12096e5);
                        users[message.user || ""].cookie = cookie.toString("base64");
                        users[message.user || ""].cookieIp = client.ip;
                        users[message.user || ""].cookieExpiration = expiration.valueOf();
                        return db.set("users", users);
                    })
                    .then(() => {
                        client.send({
                            type: "login",
                            success: true,
                            user: message.user,
                            cookie: users[message.user || ""].cookie
                        });
                    })
                    .catch((err) => {
                        console.error(`Something went wrong ${message.type} ${err.toString()} ${err.stack}`);
                        client.send({ type: "login", success: false, error: err.toString() });
                    });
                break;
            }
            case "addUser": {
                if (!message.user || !message.password) {
                    client.send({ type: "addUser", success: false, error: "Bad addUser message" });
                    return;
                }
                if (pendingUsers[message.user]) {
                    client.send({ type: "addUser", success: false, error: "Someone's here already" });
                    return;
                }
                pendingUsers[message.user] = true;
                let users: Record<string, User> = {};
                db.get("users")
                    .then((u: Record<string, unknown> | undefined) => {
                        users = (u as Record<string, User>) || {};
                        if (users[message.user || ""]) {
                            throw new Error(`user ${message.user} already exists`);
                        }
                        return randomBytes(256);
                    })
                    .then((salt: Buffer) => {
                        users[message.user || ""] = {
                            cookieIp: "",
                            salt: salt.toString("base64"),
                            cookie: "",
                            cookieExpiration: 0,
                            hash: ""
                        };
                        return hash(message.password || "", salt);
                    })
                    .then((hsh: Buffer) => {
                        users[message.user || ""].hash = hsh.toString("base64");
                        return randomBytes(256);
                    })
                    .then((cookie) => {
                        users[message.user || ""].cookie = cookie.toString("base64");
                        users[message.user || ""].cookieExpiration = Date.now() + 12096e5;
                        users[message.user || ""].cookieIp = client.ip;
                        return db.set("users", users);
                    })
                    .then(() => {
                        // console.log("here", values);
                        // values = [1,2];
                        client.send({
                            type: "addUser",
                            success: true,
                            user: message.user,
                            cookie: users[message.user || ""].cookie
                        });
                    })
                    .catch((err) => {
                        console.error(`Something went wrong ${message.type} ${err.toString()} ${err.stack}`);
                        client.send({ type: "addUser", success: false, error: err.toString() });
                    })
                    .finally(() => {
                        delete pendingUsers[message.user || ""];
                    });

                // console.log("gotta add user", message);
                break;
            }
        }
    });
    client.on("close", remove);
    client.on("error", remove);
});

server.on("error", (err) => {
    console.error(`error '${err.message}' from ${err.ip}`);
});

Environments.instance
    .load(db, String(option("env-dir", path.join(common.cacheDir(), "environments"))))
    .then(() => {
        const limit = option.int("max-file-descriptors");
        if (limit) {
            console.log("setting limit", limit);
            setrlimit("nofile", { soft: limit });
        }
    })
    .then(purgeEnvironmentsToMaxSize)
    // .then(() => {
    //     return db.get("users");
    // }).then(u => {
    //     console.log("got users", u);
    //     users = u || {};
    // })
    .then(() => server.listen())
    .then(() => {
        setInterval(() => {
            // console.log("sending pings");
            for (const builder of builders) {
                builder.ping();
            }
            // A daemon holds every job on its host, so a silently dead one pins
            // activeJobs and activeClients until the kernel gives up on the TCP
            // connection. Pinging is what makes Client.ping close it instead.
            for (const daemon of daemons) {
                daemon.ping();
            }
        }, option.int("ping-interval", 20000));
    })
    .catch((e) => {
        console.error(e);
        process.exit();
    });
