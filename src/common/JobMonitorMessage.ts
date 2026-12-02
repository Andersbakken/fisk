export interface JobMonitorMessageClient {
    // Builder id from builderAdded; only set for the builder side.
    id?: number;
    hostname?: string;
    ip: string;
    name?: string;
    user?: string;
    labels?: string[];
    port?: number;
}

export interface JobMonitorMessageBase {
    client: JobMonitorMessageClient;
    sourcePath: string;
    builder: JobMonitorMessageClient;
    id: number;
    jobs?: number;
    jobsFailed?: number;
    jobsStarted?: number;
    jobsFinished?: number;
    jobsScheduled?: number;
    cacheHits?: number;
    // jobScheduled only: the builder was picked because its object cache has
    // this sha1, so the job is expected to come back as a cacheHit.
    objectCache?: boolean;
}

export interface JobMonitorMessage extends JobMonitorMessageBase {
    type: "jobStarted" | "jobScheduled" | "cacheHit";
}

// Sent when the scheduler gives back the slot it reserved in jobScheduled,
// which happens when the client's scheduler connection goes away. This is the
// only end-of-job signal for jobs that never reached a builder (for example
// when the client fell back to compiling locally).
export interface JobReleasedMessage {
    type: "jobReleased";
    id: number;
    reason?: string;
}
