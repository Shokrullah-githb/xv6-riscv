struct pinfo {
    int pid;
    int ppid;
    int state;

    // Legacy fields
    int priority;
    int ticks_used;

    // Hybrid MLFQ fields
    int queue;
    int wait_ticks;
    int burst_time;
    int confidence;

    uint64 sz;
    char name[16];
};
