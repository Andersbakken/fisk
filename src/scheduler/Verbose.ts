// Per-job logging (every scheduling decision, every object-cache insert) is 93%
// of the scheduler's log volume: at the observed 1600 assignments/s journald
// simply drops it -- we regularly see "Suppressed 7000+ messages" -- so it costs
// us the event loop without buying any visibility. It lives behind --verbose now.
// Exceptional conditions (no builder, version mismatch, disconnects) stay on
// unconditionally.
let enabled = false;

export function setVerbose(on: boolean): void {
    enabled = on;
}

// Guard call sites whose message is expensive to build (template literals over
// several fields, object dumps) with this rather than paying for the string and
// throwing it away inside verbose().
export function isVerbose(): boolean {
    return enabled;
}

export function verbose(...args: unknown[]): void {
    if (enabled) {
        console.log(...args);
    }
}
