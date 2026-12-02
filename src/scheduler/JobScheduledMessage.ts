export interface JobScheduledMessage {
    client: {
        name: string;
        hostname: string;
        ip: string;
        user: string;
        labels?: string[];
    };
    builder: {
        id?: number;
        name: string;
        hostname: string;
        ip: string;
        user: string;
        port: number;
        labels?: string[];
    };
    id: number;
    sourcePath: string;
    objectCache?: boolean;
}
