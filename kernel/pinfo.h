struct pinfo {
    int pid;
    int ppid;
    int state;
    int priority;
    int ticks_used;
    uint64 sz;
    char name[16];
};
