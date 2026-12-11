// A file a job needs besides its source, sent inline with the job: cppcheck's
// suppression lists, library configurations and the like. Written into the job
// directory under name, which is a plain file name.
export interface InputFile {
    name: string;
    // base64, so any bytes survive the JSON message.
    contents: string;
}

export function isInputFileName(name: unknown): name is string {
    return typeof name === "string" && /^[A-Za-z0-9._+-]+$/.test(name) && name !== "." && name !== "..";
}

// Validates what a client sent. Returns undefined if any of it is unusable,
// so a job is either run with all of its inputs or not at all.
export function parseInputFiles(value: unknown): InputFile[] | undefined {
    if (value === undefined) {
        return [];
    }
    if (!Array.isArray(value)) {
        return undefined;
    }
    const ret: InputFile[] = [];
    const names = new Set<string>();
    for (const item of value) {
        const file = item as Partial<InputFile> | null;
        if (!file || !isInputFileName(file.name) || typeof file.contents !== "string" || names.has(file.name)) {
            return undefined;
        }
        names.add(file.name);
        ret.push({ name: file.name, contents: file.contents });
    }
    return ret;
}
