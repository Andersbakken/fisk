import { CompileJob } from "./CompileJob";
import EventEmitter from "events";
import child_process from "child_process";
import fs from "fs-extra";
import path from "path";
import type { CompileFinishedEvent } from "./CompileFinishedEvent";
import type { CompileOutputFile } from "./CompileOutputFile";
import type { CompilerInfo } from "../common/CompilerInfo";
import type { InputFile } from "./InputFile";
import type { Options } from "@jhanssen/options";
import type { VMCompileFinished, VMRuntimeMessage } from "./VMRuntimeMessage";
import type { VMMessage } from "./VMMessage";

export class VM extends EventEmitter {
    #child: child_process.ChildProcess;
    compiles: Record<number, CompileJob>;
    keepCompiles: boolean;
    destroying: boolean;
    ready: boolean;

    constructor(readonly root: string, readonly hash: string, readonly option: Options, compilerInfo: CompilerInfo) {
        super();
        if (compilerInfo.type !== "clang" && compilerInfo.type !== "gcc" && compilerInfo.type !== "cppcheck") {
            throw new Error(`Unsupported compiler type for environment ${hash}: ${compilerInfo.type}`);
        }
        this.compiles = {};
        this.destroying = false;
        this.keepCompiles = Boolean(option("keep-compiles"));

        fs.remove(path.join(root, "compiles"));

        const args = [`--root=${root}`, `--hash=${hash}`];
        args.push(`--compiler-type=${compilerInfo.type}`);
        const user = option("vm-user");
        if (typeof user === "string") {
            args.push(`--user=${user}`);
        }
        if (option("debug")) {
            args.push("--debug");
        }

        this.#child = child_process.fork(path.join(__dirname, "VM_runtime.js"), args);
        this.ready = false;
        this.#child.on("message", (msg: VMRuntimeMessage) => {
            // console.log("Got message", msg);
            switch (msg.type) {
                case "ready":
                    this.ready = true;
                    this.emit("ready", { success: true });
                    break;
                case "error":
                    console.error("Got error from runtime", this.hash, msg.message);
                    break;
                case "compileStdOut": {
                    const compile = this.compiles[msg.id];
                    if (compile) {
                        compile.emit("stdout", msg.data);
                    }
                    break;
                }
                case "compileStdErr": {
                    const compile = this.compiles[msg.id];
                    if (compile) {
                        compile.emit("stderr", msg.data);
                    }
                    break;
                }
                case "compileFinished":
                    this.compileFinished(msg);
                    break;
            }
        });
        this.#child.on("error", (err) => {
            if (!this.ready) {
                this.emit("ready", { success: false, error: err });
            } else {
                console.error("Got error", err);
            }
        });
        this.#child.on("exit", (evt) => {
            console.log("Child going down", evt, this.destroying);
            if (this.destroying) {
                fs.remove(root);
            }
            // ### need to handle the helper accidentally going down maybe?
            this.emit("exit");
        });
    }

    compileFinished(msg: VMCompileFinished): void {
        const compile = this.compiles[msg.id];
        if (!compile) {
            return;
        }
        if (msg.error) {
            console.error("Got some error", msg.error);
        }
        const now = Date.now();
        const dir = this.compiles[msg.id].dir;
        let released = false;
        const release = (): void => {
            if (released) {
                return;
            }
            released = true;
            clearTimeout(leakTimer);
            if (!this.keepCompiles) {
                fs.remove(dir).catch((err: unknown) => {
                    console.error(`Failed to remove compile directory ${dir}`, err);
                });
            }
        };
        // A handler that throws before releasing would keep the directory
        // until the builder restarts and cleared its whole compiles root. The
        // reads it is holding the directory for take milliseconds, so anything
        // still outstanding this much later is a bug, not slow disk.
        const leakTimer = setTimeout(() => {
            console.error(`Compile directory ${dir} was never released, removing it anyway`);
            release();
        }, 5 * 60000).unref();
        const finishedEvent: CompileFinishedEvent = {
            cppSize: compile.cppSize,
            compileDuration: now - (compile.startCompile || 0),
            exitCode: msg.exitCode,
            success: msg.success,
            error: msg.error,
            sourcePath: msg.sourcePath,
            files: msg.files.map((file: CompileOutputFile) => {
                return {
                    path: file.path,
                    absolute: path.join(this.root, file.mapped ? file.mapped : file.path)
                };
            }),
            release
        };

        delete this.compiles[msg.id];

        // The directory used to be removed right here, which forced the
        // handler to read and compress every output file synchronously to beat
        // the cleanup. It owns the directory now and releases it when done.
        if (compile.listenerCount("finished")) {
            compile.emit("finished", finishedEvent);
        } else {
            release();
        }
    }

    destroy(): void {
        this.destroying = true;
        this.send({ type: "destroy" }).catch((err: Error) => {
            console.error("Failed to send destroy message to child", this.hash, err);
            this.#child.kill();
        });
    }

    startCompile(
        commandLine: string[],
        argv0: string,
        id: number,
        sourcePath: string,
        cwd: string,
        inputFiles: InputFile[],
        sourceFileName?: string
    ): CompileJob {
        const compile = new CompileJob(commandLine, argv0, id, this, sourcePath, cwd, inputFiles, sourceFileName);
        this.compiles[compile.id] = compile;
        // console.log("startCompile " + compile.id);
        return compile;
    }

    setDebug(debug: boolean): void {
        this.send({ type: "setDebug", debug }).catch((error: Error) => {
            console.error("Failed to send setDebug message to child", this.hash, error);
        });
    }

    send(msg: VMMessage): Promise<void> {
        return new Promise((resolve: () => void, reject: (err: Error) => void) => {
            this.#child.send(msg, (err: Error | null) => {
                if (err) {
                    console.error("Failed to send message to child", this.hash, msg, err);
                    reject(err);
                } else {
                    resolve();
                }
            });
        });
    }
}
