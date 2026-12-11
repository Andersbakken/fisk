import EventEmitter from "events";
import child_process from "child_process";
import fs from "fs";
import path from "path";
import type { CompileOutputFile } from "../CompileOutputFile";
import type { ExitEvent } from "./ExitEvent";

export interface CppcheckInit {
    args: string[];
    dir: string;
    debug: boolean;
    sourceFileName: string;
    inputFileNames: string[];
}

// Runs cppcheck on a translation unit fiskc preprocessed and filtered.
//
// Unlike a compile there is nothing to rewrite here. fiskc runs exactly this
// command line itself when it analyzes locally, from a directory laid out like
// this one -- the translation unit and any input files side by side, every
// path relative -- so the two produce the same results. It also maps the files
// cppcheck writes back to the paths the user asked for.
export class Cppcheck extends EventEmitter {
    proc: child_process.ChildProcessWithoutNullStreams;

    constructor(init: CppcheckInit) {
        super();

        const cppcheck = init.args.shift();
        if (!cppcheck || !init.dir || !init.sourceFileName) {
            console.error("Bad cppcheck args", init);
            throw new Error("Bad args");
        }

        console.log(`Running cppcheck on: ${init.sourceFileName}\n${[cppcheck, ...init.args].join(" ")}`);
        const proc = child_process.spawn(cppcheck, init.args, { cwd: init.dir });
        this.proc = proc;
        proc.stdout.setEncoding("utf8");
        proc.stderr.setEncoding("utf8");

        proc.stdout.on("data", (data) => {
            this.emit("stdout", data);
        });
        proc.stderr.on("data", (data) => {
            this.emit("stderr", data);
        });
        proc.on("error", (err) => {
            this.emit("error", err);
        });

        proc.on("exit", (exitCode) => {
            // Whatever cppcheck wrote is the result, so it goes back for any exit
            // code: --error-exitcode makes findings fail the run, and those are
            // exactly the runs whose reports matter. Only a cppcheck that did not
            // exit normally has nothing worth sending.
            const files: CompileOutputFile[] = [];
            if (exitCode !== null) {
                const skip = new Set([init.sourceFileName, ...init.inputFileNames]);
                try {
                    for (const file of fs.readdirSync(init.dir)) {
                        if (skip.has(file)) {
                            continue;
                        }
                        const absolute = path.join(init.dir, file);
                        if (fs.statSync(absolute).isFile()) {
                            // path is what the client knows the file by, mapped where it is.
                            files.push({ path: file, mapped: absolute });
                            if (init.debug) {
                                console.log("Added file", file);
                            }
                        }
                    }
                } catch (err: unknown) {
                    console.error("Got an error processing cppcheck outputs for", init.sourceFileName, err);
                    const errorExitEvent: ExitEvent = {
                        exitCode: 110,
                        files: [],
                        error: (err as Error).toString(),
                        sourcePath: init.sourceFileName
                    };
                    this.emit("exit", errorExitEvent);
                    return;
                }
            }
            const exitEvent: ExitEvent = {
                exitCode: exitCode === null ? 111 : exitCode,
                files,
                sourcePath: init.sourceFileName
            };
            this.emit("exit", exitEvent);
        });
    }

    kill(): void {
        this.proc.kill();
    }
}
