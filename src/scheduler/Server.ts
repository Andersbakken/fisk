import { Builder } from "./Builder";
import { Client, ClientType } from "./Client";
import { Compile } from "./Compile";
import { DaemonConnection } from "./DaemonConnection";
import { EnvironmentInfoVersion, isCompilerInfo } from "../common/CompilerInfo";
import { defaultBacklog } from "../common";
import EventEmitter from "events";
import Url from "url-parse";
import WebSocket from "ws";
import assert from "assert";
import bodyParser from "body-parser";
import crypto from "crypto";
import express from "express";
import fs from "fs";
import http from "http";
import https from "https";
import type { Options } from "@jhanssen/options";
import type stream from "stream";

function header(req: express.Request, name: string): string | undefined {
    const ret = req.headers[name];
    if (ret === undefined) {
        return undefined;
    }
    return String(ret);
}

export class Server extends EventEmitter {
    private id: number;
    private app?: express.Express;
    private ws?: WebSocket.Server;
    private server?: http.Server;
    private secureServer?: https.Server;
    private nonces: WeakMap<express.Request, string>;
    private readonly baseUrl: string;

    objectCache: boolean;

    constructor(private readonly option: Options, private readonly configVersion: number) {
        super();
        this.id = 0;
        this.objectCache = false;
        this.nonces = new WeakMap();
        this.baseUrl = `http://localhost:${this.option.int("port", 8097)}`;
    }

    get express(): express.Express | undefined {
        return this.app;
    }

    listen(): Promise<void> {
        return new Promise<void>((resolve: () => void, reject: (error: Error) => void) => {
            this.app = express();
            this.app.use(bodyParser.urlencoded({ extended: true }));

            this.emit("listen", this.app);

            const ui = this.option("ui");
            if (ui) {
                this.app.all("/*", (_: express.Request, res: express.Response) => {
                    res.redirect(String(ui));
                });
            }

            this.server = http.createServer(this.app);
            const keyFile = this.option.string("key");
            const certFile = this.option.string("cert");
            let key: Buffer | undefined;
            let cert: Buffer | undefined;
            if (keyFile && certFile) {
                try {
                    key = fs.readFileSync(keyFile);
                    cert = fs.readFileSync(certFile);
                } catch (err: unknown) {
                    reject(
                        new Error(`Failed to read key (${keyFile}) or cert (${certFile}): ${(err as Error).message}`)
                    );
                    return;
                }
            }
            const backlog = this.option.int("backlog", defaultBacklog());
            this.ws = new WebSocket.Server({ noServer: true });
            let waitingServers = 1;
            const port = this.option.int("port", 8097);

            this.server.listen({ port, backlog, host: "0.0.0.0" });

            this.server.on("upgrade", (req: express.Request, socket: stream.Duplex, head: Buffer) => {
                assert(this.ws);
                this.ws.handleUpgrade(req, socket, head, (ws) => {
                    this._handleConnection(ws, req);
                });
            });

            this.server.on("error", (error: Error) => {
                if ((error as NodeJS.ErrnoException).code === "EADDRINUSE") {
                    console.log(`Port ${port} is in use...`);
                    setTimeout(() => {
                        assert(this.server);
                        this.server.listen({ port, backlog, host: "0.0.0.0" });
                    }, 1000);
                } else {
                    console.error("Got server error", error.toString());
                    this.emit("error", error);
                }
            });
            this.server.once("listening", () => {
                console.log("http://listening on", port);
                if (!--waitingServers) {
                    resolve();
                }
            });

            let securePort: number | undefined;
            if (key && cert) {
                securePort = this.option.int("securePort", 8098);
                this.secureServer = https.createServer({ key, cert }, this.app);
                this.secureServer!.listen({ port: securePort, backlog, host: "0.0.0.0" });
                ++waitingServers;
                this.secureServer!.on("error", (error: NodeJS.ErrnoException) => {
                    if (error.code === "EADDRINUSE") {
                        console.log(`Port ${securePort} is in use...`);
                        setTimeout(() => {
                            assert(this.secureServer);
                            this.secureServer.listen({ port: securePort, backlog, host: "0.0.0.0" });
                        }, 1000);
                    } else {
                        console.error("Got secure server error", error.message);
                        this.emit("error", error);
                    }
                });

                this.secureServer.on("upgrade", (req: express.Request, socket: stream.Duplex, head: Buffer) => {
                    assert(this.ws);
                    this.ws.handleUpgrade(req, socket, head, (ws) => {
                        this._handleConnection(ws, req);
                    });
                });

                this.secureServer.once("listening", () => {
                    console.log("https://listening on", securePort);
                    if (!--waitingServers) {
                        resolve();
                    }
                });
            }
            this.ws.on("headers", (headers: string[], request: express.Request) => {
                const url = new Url(request.url, this.baseUrl);
                headers.push("x-fisk-object-cache: " + (this.objectCache ? "true" : "false"));
                if (url.pathname === "/monitor") {
                    const nonce = crypto.randomBytes(256).toString("base64");
                    headers.push(`x-fisk-nonce: ${nonce}`);
                    this.nonces.set(request, nonce);
                }
            });
        });
    }

    _handleCompile(req: express.Request, ws: WebSocket, ip: string): void {
        // look at headers
        if (!("x-fisk-environments" in req.headers)) {
            ws.send(`{"error": "No x-fisk-environments header"}`);
            ws.close();
            return;
        }

        // Exact match: this is a wire format, not a compatibility surface. A peer
        // on a different version is not something to negotiate with, and NaN from
        // a missing or unparseable header fails this comparison too.
        const configVersion = parseInt(header(req, "x-fisk-config-version") || "");
        if (configVersion !== this.configVersion) {
            ws.send(`{"error": "Bad config version, expected ${this.configVersion}, got ${configVersion}"}`);
            ws.close();
            return;
        }
        const compileEnvironment = header(req, "x-fisk-environments");

        if (!compileEnvironment) {
            ws.send(`{"error": "No environment"}`);
            ws.close();
            return;
        }

        const sourcePath = header(req, "x-fisk-sourcefile");
        if (!sourcePath) {
            ws.send(`{"error": "No sourcePath"}`);
            ws.close();
            return;
        }
        const sha1 = header(req, "x-fisk-sha1");

        if (sha1 && sha1.length !== 40) {
            ws.send(`{"error": "Bad sha1 sum: ${sha1}"}`);
            ws.close();
            return;
        }
        const client = new Compile(ws, ip, compileEnvironment, sourcePath, sha1, this.option);
        const npmVersion = header(req, "x-fisk-npm-version");
        if (npmVersion) {
            client.npmVersion = npmVersion;
        }
        const preferredBuilder = header(req, "x-fisk-builder");
        if (preferredBuilder) {
            client.builder = preferredBuilder;
        }
        const labels = header(req, "x-fisk-builder-labels");
        if (labels) {
            client.labels = labels.split(/ +/).filter((x) => x);
        }
        const clientName = header(req, "x-fisk-client-name");
        if (clientName) {
            client.name = clientName;
        }
        const user = header(req, "x-fisk-user");
        if (user) {
            client.user = user;
        }
        const clientHostname = header(req, "x-fisk-client-hostname");
        if (clientHostname) {
            client.hostname = clientHostname;
        }
        client.crossCompile = header(req, "x-fisk-cross-compile") === "true";
        this.emit("compile", client);
        const remaining: { bytes?: number; type?: string } = {};
        ws.on("pong", () => {
            client.notePong();
        });
        ws.on("error", (err) => client.emit("error", err));
        ws.on("close", (code, reason) => {
            if (remaining.bytes) {
                client.emit("error", "Got close while reading a binary message");
            }
            if (client) {
                client.emit("close", { code: code, reason: reason });
            }
            ws.removeAllListeners();
        });

        ws.on("message", (msg) => {
            switch (typeof msg) {
                case "string": {
                    if (remaining.bytes) {
                        // bad, client have to send all the data in a binary message before sending JSON
                        client.error(`Got JSON message while ${remaining.bytes} bytes remained of a binary message`);
                        return;
                    }
                    // assume JSON
                    let json: Record<string, unknown> | undefined;
                    let err = "";
                    try {
                        json = JSON.parse(msg);
                    } catch (e: unknown) {
                        err = (e as Error).message;
                    }
                    if (json === undefined) {
                        client.error(`Unable to parse string message as JSON: ${err}`);
                        return;
                    }

                    if (json.type === "log") {
                        client.emit("log", json);
                        return;
                    }
                    if (json.type !== "uploadEnvironment") {
                        client.error('Expected type: "uploadEnvironment"');
                        return;
                    }

                    if (typeof json.hash !== "string" || !json.hash) {
                        console.log(json);
                        client.error("Need a non-empty hash property");
                        return;
                    }
                    if (!("bytes" in json) || typeof json.bytes !== "number") {
                        console.log(json);
                        client.error("Need a bytes property");
                        return;
                    }
                    if (
                        json.environmentInfoVersion !== EnvironmentInfoVersion ||
                        !isCompilerInfo(json.compilerInfo) ||
                        json.compilerInfo.type === "unknown" ||
                        json.compilerInfo.hash !== json.hash
                    ) {
                        client.error("Need current compiler info matching the environment hash");
                        return;
                    }

                    remaining.type = "uploadEnvironmentData";
                    remaining.bytes = json.bytes;

                    client.emit("uploadEnvironment", json);
                    break;
                }
                case "object":
                    if (msg instanceof Buffer) {
                        if (!msg.length) {
                            // no data?
                            client.error("No data in buffer");
                            return;
                        }
                        if (!remaining.bytes) {
                            client.error("Got binary message without a preceeding json message describing the data");
                            return;
                        }
                        if (msg.length > remaining.bytes) {
                            // woops
                            client.error(`length ${msg.length} > ${remaining.bytes}`);
                            return;
                        }
                        remaining.bytes -= msg.length;
                        assert(typeof remaining.type === "string");
                        client.emit(remaining.type, { data: msg, last: !remaining.bytes });
                    }
                    break;
                default:
                    break;
            }
        });
    }

    _handleBuilder(req: express.Request, ws: WebSocket, ip: string): void {
        const client = new Builder(ws, ip);

        ws.on("pong", () => {
            client.notePong();
        });
        ws.on("close", (code, reason) => {
            client.emit("close", { code: code, reason: reason });
            ws.removeAllListeners();
        });

        ws.on("error", () => {
            client.emit("close", { code: 1005, reason: "unknown" });
            ws.removeAllListeners();
        });

        if (!("x-fisk-port" in req.headers)) {
            client.error("No x-fisk-port header");
            return;
        }

        if (!("x-fisk-environments" in req.headers)) {
            client.error("No x-fisk-builder-environment header");
            return;
        }

        if (!("x-fisk-slots" in req.headers) || !parseInt(header(req, "x-fisk-slots") || "")) {
            client.error("No x-fisk-slots header");
            return;
        }

        const confVersion = parseInt(header(req, "x-fisk-config-version") || "");
        if (confVersion !== this.configVersion) {
            client.error(`Bad config version, expected ${this.configVersion}, got ${confVersion}`);
            return;
        }

        client.port = parseInt(header(req, "x-fisk-port") || "");
        client.name = header(req, "x-fisk-builder-name") || "";
        client.hostname = header(req, "x-fisk-builder-hostname") || "";
        const labels = header(req, "x-fisk-builder-labels");
        if (labels) {
            client.labels = labels.split(/ +/).filter((x) => x);
        }
        client.system = header(req, "x-fisk-system") || "";
        client.slots = parseInt(header(req, "x-fisk-slots") || "");
        client.npmVersion = header(req, "x-fisk-npm-version") || "";
        (header(req, "x-fisk-environments") || "")
            .replace(/\s+/g, "")
            .split(";")
            .forEach((env) => {
                if (env) {
                    client.environments[env] = true;
                }
            });
        ws.on("message", (msg) => {
            // console.log("Got message from builder", typeof msg, msg.length);
            switch (typeof msg) {
                case "string": {
                    // assume JSON
                    let json: Record<string, unknown> | undefined;
                    try {
                        json = JSON.parse(msg);
                    } catch (e) {
                        json = undefined;
                        /* */
                    }

                    if (json === undefined) {
                        client.error("Unable to parse string message as JSON");
                        return;
                    }
                    // console.log("Got message", json);
                    if ("type" in json && typeof json.type === "string") {
                        client.emit(json.type, json);
                    } else {
                        console.error("Bad message without type", json);
                    }
                    break;
                }
                case "object":
                    if (msg instanceof Buffer) {
                        client.emit("data", msg);
                    }
                    break;
                default:
                    break;
            }
        });
        // console.log("Got dude", client);
        this.emit("builder", client);
    }

    _handleMonitor(req: express.Request, ws: WebSocket, ip: string): void {
        const client = new Client(ClientType.Monitor, ws, ip);
        client.nonce = this.nonces.get(req);
        // console.log("Got nonce", req.nonce);
        ws.on("pong", () => {
            client.notePong();
        });
        ws.on("message", (message) => client.emit("message", message));
        this.emit("monitor", client);
        ws.on("close", (code, reason) => {
            ws.removeAllListeners();
            client.emit("close", { code: code, reason: reason });
        });

        ws.on("error", (err) => client.emit("error", err));
    }

    _handleClientVerify(req: express.Request, ws: WebSocket, ip: string): void {
        const client = new Client(ClientType.ClientVerify, ws, ip);
        Object.assign(client, { npmVersion: header(req, "x-fisk-npm-version") });
        this.emit("clientVerify", client);
        ws.on("pong", () => {
            client.notePong();
        });
        ws.on("close", (code, reason) => {
            ws.removeAllListeners();
            client.emit("close", { code: code, reason: reason });
        });

        ws.on("error", (err) => client.emit("error", err));
    }

    // One connection per host, shared by every fiskc process on it. fiskc used to
    // open its own websocket per translation unit, which is a TCP connect plus an
    // HTTP upgrade per compile; when this scheduler's event loop stalls the listen
    // backlog fills, SYNs get dropped and those clients time out and compile
    // locally instead. Jobs are multiplexed here as messages tagged with the
    // daemon's request id, and each one gets a Compile that behaves like any other
    // client so the scheduling and accounting code below stays untouched.
    _handleDaemon(req: express.Request, ws: WebSocket, ip: string): void {
        const configVersion = parseInt(header(req, "x-fisk-config-version") || "");
        if (configVersion !== this.configVersion) {
            ws.send(`{"error": "Bad config version, expected ${this.configVersion}, got ${configVersion}"}`);
            ws.close();
            return;
        }

        const connection = new DaemonConnection(ws, ip, this.option);
        connection.name = header(req, "x-fisk-daemon-name") || "";
        connection.hostname = header(req, "x-fisk-daemon-hostname") || "";
        connection.npmVersion = header(req, "x-fisk-npm-version") || "";

        ws.on("pong", () => {
            connection.notePong();
        });
        ws.on("close", (code, reason) => {
            connection.finishAllJobs(`daemon ${ip} disconnected: ${code} ${String(reason)}`);
            ws.removeAllListeners();
            connection.emit("close", { code: code, reason: reason });
        });
        ws.on("error", (err) => {
            connection.finishAllJobs(`daemon ${ip} error: ${err.message}`);
            connection.emit("error", err);
        });
        ws.on("message", (msg) => {
            if (typeof msg !== "string") {
                console.error("Unexpected binary message from daemon", ip);
                return;
            }
            let json: Record<string, unknown> | undefined;
            try {
                json = JSON.parse(msg);
            } catch (err) {
                console.error(`Unable to parse message from daemon ${ip} as JSON`, err);
                return;
            }
            if (!json || typeof json.id !== "number") {
                console.error("Message from daemon without a job id", ip, json);
                return;
            }
            const id = json.id;
            switch (json.type) {
                case "compileRequest": {
                    if (typeof json.environment !== "string" || !json.environment) {
                        connection.send({ type: "jobMessage", id, message: { error: "No environment" } });
                        return;
                    }
                    if (typeof json.sourceFile !== "string" || !json.sourceFile) {
                        connection.send({ type: "jobMessage", id, message: { error: "No sourceFile" } });
                        return;
                    }
                    const sha1 = typeof json.sha1 === "string" ? json.sha1 : undefined;
                    if (sha1 && sha1.length !== 40) {
                        connection.send({ type: "jobMessage", id, message: { error: `Bad sha1 sum: ${sha1}` } });
                        return;
                    }
                    const labels =
                        typeof json.labels === "string" ? json.labels.split(/ +/).filter((x) => x) : undefined;
                    const compile = connection.createJob({
                        id,
                        environment: json.environment,
                        sourcePath: json.sourceFile,
                        sha1,
                        name: typeof json.name === "string" ? json.name : undefined,
                        user: typeof json.user === "string" ? json.user : undefined,
                        hostname: typeof json.hostname === "string" ? json.hostname : undefined,
                        builder: typeof json.builder === "string" ? json.builder : undefined,
                        labels,
                        npmVersion: typeof json.npmVersion === "string" ? json.npmVersion : undefined,
                        crossCompile: json.crossCompile === "true"
                    });
                    if (!compile) {
                        connection.send({ type: "jobMessage", id, message: { error: `Duplicate job id ${id}` } });
                        return;
                    }
                    this.emit("compile", compile);
                    break;
                }
                case "compileDone":
                    connection.finishJob(id, typeof json.reason === "string" ? json.reason : "done", false);
                    break;
                default:
                    console.error("Unexpected message type from daemon", ip, json.type);
                    break;
            }
        });

        this.emit("daemon", connection);
    }

    _handleConnection(ws: WebSocket, req: express.Request): void {
        let ip = req.connection.remoteAddress;
        // console.log("_handleConnection", ip);

        if (!ip) {
            ws.send('{"error": "no ip for some reason"}');
            ws.close();
            return;
        }
        if (ip.substr(0, 7) === "::ffff:") {
            ip = ip.substr(7);
        }

        const url = new Url(req.url, this.baseUrl);
        switch (url.pathname) {
            case "/compile":
                this._handleCompile(req, ws, ip);
                break;

            case "/builder":
                this._handleBuilder(req, ws, ip);
                break;

            case "/monitor":
                this._handleMonitor(req, ws, ip);
                break;

            case "/client_verify":
                this._handleClientVerify(req, ws, ip);
                break;

            case "/daemon":
                this._handleDaemon(req, ws, ip);
                break;

            default:
                console.error(`Invalid pathname ${url.pathname} from: ${ip}`);
                ws.close();
        }
    }
}
