import { NodeData } from "./NodeData";
import { SHA1Data } from "./SHA1Data";
import { isVerbose, verbose } from "./Verbose";
import { prettySize } from "./prettySize";
import EventEmitter from "events";
import assert from "assert";
import type { Builder } from "./Builder";
import type { ObjectCacheManagerMessage } from "./ObjectCacheManagerMessage";
import type { ObjectCacheMessage } from "../common/ObjectCacheMessage";
import type { Options } from "@jhanssen/options";
import type express from "express";

function addToSHA1Map(bySHA1: Map<string, SHA1Data>, sha1: string, fileSize: number, node: Builder): number {
    const data = bySHA1.get(sha1);
    if (data) {
        data.nodes.add(node);
        return data.nodes.size;
    }
    bySHA1.set(sha1, new SHA1Data(fileSize, node));
    return 1;
}

function removeFromSHA1Map(bySHA1: Map<string, SHA1Data>, sha1: string, node: Builder): void {
    const data = bySHA1.get(sha1);
    if (data) {
        if (data.nodes.delete(node)) {
            if (data.nodes.size === 0) {
                bySHA1.delete(sha1);
            }
        } else {
            console.error("We don't have", node.ip + ":" + node.port, "for", sha1);
        }
    } else {
        console.error("We don't have", sha1);
    }
}

function pendingKey(sha1: string, node: Builder): string {
    return sha1 + ":" + node.ip + ":" + node.port;
}

interface CommandType {
    available: number;
    objects: unknown[];
}

export class ObjectCacheManager extends EventEmitter {
    private bySHA1: Map<string, SHA1Data>;
    private byNode: Map<Builder, NodeData>;
    // Indexed both ways because both directions are asked for on hot paths:
    // by sha1 to count existing copies of an object, by node to drop
    // everything a builder had outstanding when it disconnects. This used to
    // be one flat set of "sha1:ip:port" strings, which meant answering either
    // question was a scan of every pending transfer in the system, with a
    // startsWith or endsWith per entry.
    private pendingBySHA1: Map<string, Set<Builder>>;
    private pendingByNode: Map<Builder, Set<string>>;
    private pendingTransferTimers: Map<string, NodeJS.Timeout>;
    private distributeOnInsertion: boolean;
    private distributeOnCacheHit: boolean;
    private redundancy: number;
    private pendingTransferTimeoutMs: number;
    private log: boolean;

    hits: number;

    constructor(option: Options) {
        super();
        this.hits = 0;
        this.bySHA1 = new Map();
        this.byNode = new Map();
        this.pendingBySHA1 = new Map();
        this.pendingByNode = new Map();
        this.pendingTransferTimers = new Map();
        this.redundancy = option.int("object-cache-redundancy", 1);
        if (this.redundancy <= 0) {
            this.redundancy = 1;
        }
        this.pendingTransferTimeoutMs = option.int("object-cache-transfer-timeout", 5 * 60 * 1000);
        this.distributeOnInsertion = Boolean(option("distribute-object-cache-on-insertion"));
        this.distributeOnCacheHit = Boolean(option("distribute-object-cache-on-cache-hit"));
        // --verbose implies --log-object-cache
        this.log = Boolean(option("log-object-cache")) || isVerbose();
    }

    clear(): void {
        this.hits = 0;
        for (const timer of this.pendingTransferTimers.values()) {
            clearTimeout(timer);
        }
        this.pendingBySHA1.clear();
        this.pendingByNode.clear();
        this.pendingTransferTimers.clear();
        this.emit("cleared");
    }

    hit(sha1: string): void {
        ++this.hits;
        if (this.distributeOnCacheHit) {
            this.distribute({ sha1: sha1, redundancy: this.redundancy });
        }
    }

    get(sha1: string): SHA1Data | undefined {
        // console.log("looking for", sha1, [ this.bySHA1.keys() ]);
        return this.bySHA1.get(sha1);
    }

    insert(msg: ObjectCacheManagerMessage, node: Builder): void {
        const nodeData = this.byNode.get(node);
        if (this.log) {
            console.log(
                "adding",
                msg.sourcePath,
                msg.sha1,
                "for",
                node.ip + ":" + node.port,
                nodeData ? nodeData.sha1s.size : -1
            );
        }
        if (nodeData) {
            this.clearPendingTransfer(msg.sha1, node);
            nodeData.sha1s.add(msg.sha1);
            nodeData.size = msg.cacheSize;
            const count = addToSHA1Map(this.bySHA1, msg.sha1, msg.fileSize, node);
            if (this.distributeOnInsertion && count - 1 < this.redundancy) {
                this.distribute({ sha1: msg.sha1, redundancy: this.redundancy });
            }
        } else {
            console.error("insert: We don't seem to have this node", node.ip + ":" + node.port);
        }
    }

    remove(msg: ObjectCacheManagerMessage, node: Builder): void {
        const nodeData = this.byNode.get(node);
        if (this.log) {
            console.log(
                "removing",
                msg.sourcePath,
                msg.sha1,
                "for",
                node.ip + ":" + node.port,
                nodeData ? nodeData.sha1s.size : -1
            );
        }
        if (nodeData) {
            if (!nodeData.sha1s.delete(msg.sha1)) {
                console.error("We don't have", msg.sha1, "on", node.ip + ":" + node.port);
            }
            removeFromSHA1Map(this.bySHA1, msg.sha1, node);
            nodeData.size = msg.cacheSize;
        } else {
            console.error("remove: We don't seem to have this node", node.ip + ":" + node.port);
        }
    }

    addNode(node: Builder, data: ObjectCacheMessage): void {
        console.log(
            "adding object cache node",
            node.ip + ":" + node.port,
            node.name,
            node.hostname,
            "maxSize",
            prettySize(data.maxSize),
            "cacheSize",
            prettySize(data.cacheSize),
            "sha1s",
            data.sha1s.length
        );
        if (this.byNode.get(node)) {
            console.log("We already have", node.ip + ":" + node.port);
            return;
        }
        const nodeData = new NodeData(data.cacheSize, data.maxSize, []);
        this.byNode.set(node, nodeData);
        for (const item of data.sha1s) {
            nodeData.sha1s.add(item.sha1);
            addToSHA1Map(this.bySHA1, item.sha1, item.fileSize, node);
        }
    }

    removeNode(node: Builder): void {
        console.log("removing node", node.ip + ":" + node.port);
        const nodeData = this.byNode.get(node);
        if (!nodeData) {
            console.error("We don't have", node.ip + ":" + node.port);
            return;
        }
        this.byNode.delete(node);
        this.clearAllPendingForNode(node);
        for (const sha1 of nodeData.sha1s) {
            removeFromSHA1Map(this.bySHA1, sha1, node);
        }
    }

    dump(query: Record<string, unknown>): unknown {
        if ("clear" in query) {
            this.clear();
        }
        const ret: Record<string, unknown> = {
            hits: this.hits
        };

        if ("nodes" in query) {
            const nodes: Record<string, unknown> = {};
            const verboseDump = "verbose" in query;
            this.byNode.forEach((value, key) => {
                const data: Record<string, unknown> = {
                    sha1s: verboseDump ? Array.from(value.sha1s) : value.sha1s.size,
                    maxSize: prettySize(value.maxSize),
                    size: prettySize(value.size)
                };
                if (key.name) {
                    data.name = key.name;
                }
                if (key.hostname) {
                    data.hostname = key.hostname;
                }
                nodes[key.ip + ":" + key.port] = data;
            });
            ret.nodes = nodes;
        }

        if ("objects" in query) {
            const sha1: Record<string, unknown> = {};
            this.bySHA1.forEach((value, key) => {
                // console.log(key, value);
                sha1[key] = {
                    fileSize: prettySize(value.fileSize),
                    nodes: Array.from(value.nodes, (node: Builder) => node.ip + ":" + node.port)
                };
            });
            ret.sha1 = sha1;
        }

        return ret;
    }

    distribute(query: Record<string, unknown>, res?: express.Response): void {
        const dry = "dry" in query;
        let redundancy: number = parseInt(String(query.redundancy));
        if (isNaN(redundancy) || redundancy <= 0) {
            redundancy = 1;
        }
        let max: number | undefined = parseInt(String(query.max));
        if (isNaN(max) || max <= 0) {
            max = undefined;
        }
        const sha1 = query.sha1 && typeof query.sha1 === "string" ? query.sha1 : undefined;
        const nodeRestriction = query.node && typeof query.node === "string" ? query.node : undefined;

        let ret: Record<string, unknown> | undefined;
        if (res) {
            ret = { type: "fetch_cache_objects", dry: dry, commands: {} as Record<string, unknown> };
            console.log(
                "distribute called with redundancy of",
                redundancy,
                "and max of",
                max,
                "dry",
                dry,
                "sha1",
                sha1 || "(all)"
            );
        }

        const nodes = Array.from(this.byNode.keys());
        let nodeIdx = 0;
        const commands = new Map<Builder, CommandType>();
        if (!sha1) {
            this.byNode.forEach((value: NodeData, key: Builder) => {
                commands.set(key, { objects: [], available: value.maxSize - value.size });
            });
        }
        let count = 0;
        if (this.byNode.size >= 2) {
            let roundRobinIndex = 0;
            const processObject = (sha: string, value: SHA1Data): void => {
                if (max !== undefined && max <= 0) {
                    return;
                }
                const pendingCount = this.pendingCountForSha1(sha);
                const totalCopies = value.nodes.size + pendingCount;
                const needed = Math.min(redundancy + 1 - totalCopies, this.byNode.size - 1);
                if (needed > 0) {
                    let firstIdx;
                    let found = 0;
                    // Only materialised if we actually pick a source, since
                    // most objects already have enough copies and never get
                    // this far.
                    let sources: Builder[] | undefined;
                    while (found < needed) {
                        if (++nodeIdx === nodes.length) {
                            nodeIdx = 0;
                        }
                        if (firstIdx === undefined) {
                            firstIdx = nodeIdx;
                        } else if (firstIdx === nodeIdx) {
                            break;
                        }
                        const node = nodes[nodeIdx];
                        if (value.nodes.has(node)) {
                            continue;
                        }
                        if (this.hasPendingTransfer(sha, node)) {
                            continue;
                        }
                        if (nodeRestriction && node.ip + ":" + node.port !== nodeRestriction) {
                            continue;
                        }
                        let data = commands.get(node);
                        let available;
                        if (data) {
                            available = data.available;
                        } else {
                            const nodeData = this.byNode.get(node);
                            assert(nodeData);
                            available = nodeData.maxSize - nodeData.size;
                        }
                        if (available < value.fileSize) {
                            continue;
                        }
                        if (!data) {
                            data = { objects: [], available: available };
                            commands.set(node, data);
                        }
                        ++found;
                        data.available -= value.fileSize;
                        if (!sources) {
                            sources = Array.from(value.nodes);
                        }
                        const src = sources[roundRobinIndex++ % sources.length];
                        data.objects.push({ source: src.ip + ":" + src.port, sha1: sha });
                        if (max !== undefined && !--max) {
                            break;
                        }
                    }
                }
            };
            if (sha1) {
                const val = this.bySHA1.get(sha1);
                if (val) {
                    processObject(sha1, val);
                } else {
                    console.error("Couldn't find sha1", sha1);
                }
            } else {
                this.bySHA1.forEach((value, key) => {
                    processObject(key, value);
                });
            }
        }
        commands.forEach((value, key) => {
            if (value.objects.length) {
                verbose(
                    `sending ${value.objects.length}/${this.bySHA1.size} fetch_cache_objects to ${key.ip}:${key.port}`
                );
                if (ret) {
                    (ret.commands as Record<string, unknown>)[`${key.ip}:${key.port}`] = value.objects;
                }
                count += value.objects.length;
                if (!dry) {
                    for (const obj of value.objects as Array<{ sha1: string }>) {
                        this.addPendingTransfer(obj.sha1, key);
                    }
                    key.send({ type: "fetch_cache_objects", objects: value.objects });
                }
            }
        });
        if (ret && res) {
            ret.count = count;
            res.send(JSON.stringify(ret, null, 4) + "\n");
        }
    }

    private addPendingTransfer(sha1: string, node: Builder): void {
        let nodes = this.pendingBySHA1.get(sha1);
        if (!nodes) {
            nodes = new Set();
            this.pendingBySHA1.set(sha1, nodes);
        }
        nodes.add(node);

        let sha1s = this.pendingByNode.get(node);
        if (!sha1s) {
            sha1s = new Set();
            this.pendingByNode.set(node, sha1s);
        }
        sha1s.add(sha1);

        const key = pendingKey(sha1, node);
        const existing = this.pendingTransferTimers.get(key);
        if (existing) {
            clearTimeout(existing);
        }
        const timer = setTimeout(() => {
            this.forgetPendingTransfer(sha1, node);
        }, this.pendingTransferTimeoutMs);
        timer.unref();
        this.pendingTransferTimers.set(key, timer);
    }

    private clearPendingTransfer(sha1: string, node: Builder): void {
        const timer = this.pendingTransferTimers.get(pendingKey(sha1, node));
        if (timer) {
            clearTimeout(timer);
        }
        this.forgetPendingTransfer(sha1, node);
    }

    private forgetPendingTransfer(sha1: string, node: Builder): void {
        const nodes = this.pendingBySHA1.get(sha1);
        if (nodes && nodes.delete(node) && nodes.size === 0) {
            this.pendingBySHA1.delete(sha1);
        }
        const sha1s = this.pendingByNode.get(node);
        if (sha1s && sha1s.delete(sha1) && sha1s.size === 0) {
            this.pendingByNode.delete(node);
        }
        this.pendingTransferTimers.delete(pendingKey(sha1, node));
    }

    private clearAllPendingForNode(node: Builder): void {
        const sha1s = this.pendingByNode.get(node);
        if (!sha1s) {
            return;
        }
        for (const sha1 of Array.from(sha1s)) {
            this.clearPendingTransfer(sha1, node);
        }
        this.pendingByNode.delete(node);
    }

    private pendingCountForSha1(sha1: string): number {
        return this.pendingBySHA1.get(sha1)?.size ?? 0;
    }

    private hasPendingTransfer(sha1: string, node: Builder): boolean {
        return this.pendingBySHA1.get(sha1)?.has(node) ?? false;
    }
}
