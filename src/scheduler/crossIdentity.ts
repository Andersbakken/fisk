import type { CompilerInfo } from "../common/CompilerInfo";

// What a compiler is, ignoring which host it runs on and which target it
// defaults to. Two environments with the same identity are the same compiler
// built for different hosts, e.g. llvm-netflix for macOS arm64 and for Linux
// x86_64 from the same recipe. A fiskc on the mac can then compile on the Linux
// builders by telling the Linux clang exactly which target to generate code for.
//
// The environment hash cannot serve: it covers -dumpmachine and the builtin
// macros, both of which depend on the default target, so the same compiler
// never hashes the same on two hosts.
//
// Only clang qualifies. Every clang carries all of its targets; a gcc binary
// generates code for exactly one, and gcc's on two hosts are different
// compilers even when their version strings agree.
//
// The identity is the "... clang version ..." line of `clang -v`, which the
// environment stores, plus the compile features fisk probed for. The version
// line includes the vendor (CLANG_VENDOR) and, when the build records it, the
// source revision, which tells Apple clang from an upstream clang of the same
// number. llvm-netflix puts a hash of its recipe in the vendor, so two of its
// builds only match when they came from the same recipe. Builds that report
// nothing beyond the number may match each other; that is the price of
// matching on version strings at all.
//
// Returns undefined when the environment is not eligible.
export function crossIdentity(compilerInfo: CompilerInfo, info: string | undefined): string | undefined {
    if (compilerInfo.type !== "clang" || !info) {
        return undefined;
    }

    // Some hosts print warnings before the version line (clang complaining
    // about the GCC installations it found, for instance), so look for it
    // rather than taking the first line.
    let versionLine: string | undefined;
    for (const line of info.split("\n")) {
        const trimmed = line.trim();
        if (/\bclang version \S/.test(trimmed) && !/^clang(\+\+)?: (warning|error|note):/.test(trimmed)) {
            versionLine = trimmed;
            break;
        }
    }
    if (!versionLine) {
        return undefined;
    }

    // An older fiskc did not report features at all. That is not the same as
    // reporting none, so it gets its own marker and only matches its own kind.
    let features = "<unknown>";
    for (const line of compilerInfo.input.split("\n")) {
        if (line.startsWith("features=")) {
            features = line.substring(9);
            break;
        }
    }

    return `clang\0${versionLine}\0${features}`;
}
