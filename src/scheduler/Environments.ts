import { Environment } from "./Environment";
import { EnvironmentInfoVersion, isCompilerInfo } from "../common/CompilerInfo";
import { File } from "./File";
import { Links } from "./Links";
import { crossIdentity } from "./crossIdentity";
import { untarFile } from "./untarFile";
import assert from "assert";
import fs from "fs-extra";
import path from "path";
import type { CompilerInfo } from "../common/CompilerInfo";
import type { Database } from "./Database";
import type { LinkProperties } from "./LinkProperties";

interface EnvironmentMetadata {
    hash: string;
    system: string;
    originalPath: string;
    compilerInfo: CompilerInfo;
    info: string;
}

function parseEnvironmentMetadata(data: string, expectedHash: string): EnvironmentMetadata | undefined {
    const idx = data.indexOf("\n");
    if (idx === -1) {
        return undefined;
    }
    let info: Record<string, unknown>;
    try {
        info = JSON.parse(data.substr(0, idx)) as Record<string, unknown>;
    } catch (err: unknown) {
        return undefined;
    }
    if (
        info.environmentInfoVersion !== EnvironmentInfoVersion ||
        info.hash !== expectedHash ||
        typeof info.system !== "string" ||
        typeof info.originalPath !== "string" ||
        !isCompilerInfo(info.compilerInfo) ||
        info.compilerInfo.type === "unknown" ||
        info.compilerInfo.hash !== expectedHash
    ) {
        return undefined;
    }
    return {
        hash: expectedHash,
        system: info.system,
        originalPath: info.originalPath,
        compilerInfo: info.compilerInfo,
        info: data.substr(idx + 1)
    };
}

export class Environments {
    private _data: Record<string, Environment>;
    private _links: Record<string, Links>;
    private _path?: string;
    private _db?: Database;

    static instance: Environments = new Environments();

    constructor() {
        this._data = {};
        this._links = {};
    }

    get environments(): Record<string, Environment> {
        return this._data;
    }

    get path(): string {
        return this._path || "";
    }

    load(db: Database, p: string): Promise<void> {
        this._db = db;
        return db.get("links").then((l: Record<string, unknown> | undefined) => {
            if (l) {
                const links = l as Record<string, Record<string, LinkProperties>>;
                for (const srcHash in links) {
                    const targets = links[srcHash];
                    const data = (this._links[srcHash] = new Links());
                    for (const target in targets) {
                        const obj = targets[target];
                        data.set(target, obj.arguments, obj.blacklist);
                    }
                }
            }
            return new Promise<void>((resolve, reject) => {
                fs.stat(p)
                    .then((st) => {
                        if (st.isDirectory()) {
                            // we're good
                            this._path = p;
                            fs.readdir(p)
                                .then((files) => {
                                    const promises: Array<Promise<void>> = [];
                                    files.forEach((e) => {
                                        if (e.length === 47 && e.indexOf(".tar.gz", 40) === 40) {
                                            const tarFile = path.join(p, e);
                                            const hash = e.substr(0, 40);
                                            promises.push(
                                                untarFile(tarFile, "etc/compiler_info")
                                                    .then((data: string) => {
                                                        const info = parseEnvironmentMetadata(data, hash);
                                                        if (!info) {
                                                            console.log("Removing stale environment metadata", tarFile);
                                                            return fs.remove(tarFile);
                                                        }
                                                        const env = new Environment(
                                                            tarFile,
                                                            hash,
                                                            info.system,
                                                            info.originalPath,
                                                            info.compilerInfo
                                                        );
                                                        env.info = info.info;

                                                        this._data[hash] = env;
                                                        return undefined;
                                                    })
                                                    .catch((err: unknown) => {
                                                        console.error("Failed to extract compiler_info", err);
                                                    })
                                            );
                                        }
                                    });
                                    return Promise.all(promises).then(() => {
                                        resolve();
                                    });
                                })
                                .catch((err: unknown) => {
                                    reject(`Failed to read environments directory ${p}: ${err}`);
                                });
                        } else {
                            reject(`Can't use path ${p}`);
                        }
                    })
                    .catch((e) => {
                        if ("code" in e && e.code === "ENOENT") {
                            // make the directory
                            fs.mkdirp(p, (err) => {
                                if (err) {
                                    reject(`Can't make directory ${p}: ${e.message}`);
                                    return;
                                }
                                // we're good
                                this._path = p;
                                resolve();
                            });
                        } else {
                            reject(`Can't make directory ${p}: ${e.message}`);
                        }
                    });
            });
        });
    }

    prepare(environment: Environment): File | undefined {
        if (environment.hash in this._data) {
            return undefined;
        }
        assert(this._path);
        fs.mkdirpSync(this._path);
        return new File(path.join(this._path, `${environment.hash}.tar.gz`), environment.hash);
    }

    complete(file: File): Promise<void> {
        return untarFile(file.path, "etc/compiler_info").then((data) => {
            const info = parseEnvironmentMetadata(data, file.hash);
            if (!info) {
                throw new Error(`Invalid or stale compiler metadata in environment ${file.hash}`);
            }
            const env = new Environment(file.path, file.hash, info.system, info.originalPath, info.compilerInfo);
            env.info = info.info;
            this._data[file.hash] = env;
        });
    }

    hasEnvironment(hash: string): boolean {
        return hash in this._data;
    }

    compatibleEnvironments(srcHash: string): string[] {
        const compatible = [];
        if (srcHash in this._data) {
            compatible.push(srcHash);
        }
        // console.log("checking", srcHash, this._links);
        const data = this._links[srcHash];
        if (data) {
            return compatible.concat(data.targetHashes);
        }
        return compatible;
    }

    // Environments holding the same compiler as srcHash, built for a different
    // host (see crossIdentity). Using one means the client has to pin the target
    // on the command line, so only clients that know how to are offered these.
    // Exact and linked environments are never listed: they need no help.
    crossCompatibleEnvironments(srcHash: string): string[] {
        const src = this._data[srcHash];
        if (!src) {
            return [];
        }
        const identity = crossIdentity(src.compilerInfo, src.info);
        if (!identity) {
            return [];
        }
        const links = this._links[srcHash];
        const ret: string[] = [];
        for (const hash in this._data) {
            if (hash === srcHash || (links && links.contains(hash))) {
                continue;
            }
            const env = this._data[hash];
            if (crossIdentity(env.compilerInfo, env.info) === identity) {
                ret.push(hash);
            }
        }
        return ret;
    }

    extraArgs(srcHash: string, targetHash: string): string[] {
        const data = this._links[srcHash];
        if (data) {
            return data.arguments(targetHash);
        }
        return [];
    }

    link(srcHash: string, targetHash: string, args: string[], blacklist: string[]): Promise<void> {
        let data = this._links[srcHash];
        if (!data) {
            data = this._links[srcHash] = new Links();
        }
        data.set(targetHash, args, blacklist);
        return this.syncLinks();
    }

    unlink(srcHash?: string, targetHash?: string): Promise<void> {
        if (!srcHash) {
            if (targetHash) {
                for (const src in this._links) {
                    const targets = this._links[src];
                    targets.unset(targetHash);
                    if (!targets.size) {
                        delete this._links[src];
                    }
                }
            }
        } else if (!targetHash) {
            delete this._links[srcHash];
        } else {
            const targets = this._links[srcHash];
            if (targets) {
                targets.unset(targetHash);
                if (!targets.size) {
                    delete this._links[srcHash];
                }
            }
        }
        return this.syncLinks();
    }

    environment(hash: string): Environment | undefined {
        if (!(hash in this._data)) {
            return undefined;
        }
        return this._data[hash];
    }

    linksInfo(): Record<string, Record<string, LinkProperties>> {
        const obj: Record<string, Record<string, LinkProperties>> = {};
        for (const srcHash in this._links) {
            obj[srcHash] = this._links[srcHash].targets;
        }
        return obj;
    }

    syncLinks(): Promise<void> {
        if (!this._db) {
            throw new Error("No db set");
        }
        return this._db.set("links", this.linksInfo());
    }

    remove(hash: string): void {
        const env = this._data[hash];
        if (!env) {
            return;
        }
        try {
            fs.removeSync(env.path);
        } catch (err: unknown) {
            console.error("Failed to remove environment", env.path, err);
            return;
        }
        delete this._data[hash];
        this.unlink(hash)
            .then(() => this.unlink(undefined, hash))
            .then(() => this.syncLinks())
            .catch((err: unknown) => {
                console.error("Failed to unlink environment metadata", env.path, err);
            });
    }
}
