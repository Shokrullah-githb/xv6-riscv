#include "kernel/types.h"
#include "user/user.h"

#define NCHILD 3
#define MAX_PROCS 64

int child_pids[NCHILD];

char *
state_name(int state)
{
  switch (state) {
  case 1: return "USED";
  case 2: return "SLEEP";
  case 3: return "RUNNABLE";
  case 4: return "RUNNING";
  case 5: return "ZOMBIE";
  default: return "UNKNOWN";
  }
}

void
show_snapshot(int sample)
{
  struct pinfo info[MAX_PROCS];

  int count = getprocs(info, MAX_PROCS);

  printf("\n--- MLFQ snapshot %d ---\n", sample);
  printf("PID\tSTATE\tPRIORITY\tTICKS\n");

  if (count < 0) {
    printf("getprocs failed\n");
    return;
  }

  for (int i = 0; i < count; i++) {
    for (int j = 0; j < NCHILD; j++) {
      if (info[i].pid == child_pids[j]) {
        printf("%d\t%s\t%d\t\t%d\n",
               info[i].pid,
               state_name(info[i].state),
               info[i].priority,
               info[i].ticks_used);
      }
    }
  }
}

int
main(void)
{
  printf("Starting MLFQ test...\n");
  printf("Creating three CPU-intensive processes.\n");

  for (int i = 0; i < NCHILD; i++) {
    int pid = fork();

    if (pid < 0) {
      printf("fork failed\n");

      for (int j = 0; j < i; j++)
        kill(child_pids[j]);

      for (int j = 0; j < i; j++)
        wait(0);

      exit(1);
    }

    if (pid == 0) {
      volatile uint64 work = 0;

      while (1)
        work++;
    }

    child_pids[i] = pid;
  }

  // Observe the processes at regular intervals.
  for (int i = 1; i <= 11; i++) {
    sleep(10);
    show_snapshot(i * 10);
  }

  printf("\nStopping child processes...\n");

  for (int i = 0; i < NCHILD; i++)
    kill(child_pids[i]);

  for (int i = 0; i < NCHILD; i++)
    wait(0);

  printf("MLFQ test completed.\n");
  exit(0);
}
