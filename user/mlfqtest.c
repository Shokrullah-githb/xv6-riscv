#include "kernel/types.h"
#include "user/user.h"

#define NCHILD 3
#define MAX_PROCS 64

// Temporary test duration.
#define TEST_STAGE_TICKS 820
#define PARENT_SLEEP_TICKS 5

#define Q_RR 1
#define Q_SJF 2
#define Q_FCFS 3

static int child_pids[NCHILD];
static int tester_pid;
static struct pinfo info[MAX_PROCS];

char *
state_name(int state)
{
  switch (state) {
  case 1: return "USED";
  case 2: return "SLEEPING";
  case 3: return "RUNNABLE";
  case 4: return "RUNNING";
  case 5: return "ZOMBIE";
  default: return "UNKNOWN";
  }
}

char *
queue_name(int queue)
{
  switch (queue) {
  case Q_RR: return "RR";
  case Q_SJF: return "SJF";
  case Q_FCFS: return "FCFS";
  default: return "UNKNOWN";
  }
}

int
process_queue(int pid)
{
  int count = getprocs(info, MAX_PROCS);

  if (count < 0)
    return -1;

  for (int i = 0; i < count; i++) {
    if (info[i].pid == pid)
      return info[i].queue;
  }

  return -1;
}

void
show_snapshot(char *title)
{
  int count = getprocs(info, MAX_PROCS);

  printf("\n================================\n");
  printf("%s\n", title);
  printf("================================\n");

  if (count < 0) {
    printf("getprocs failed\n");
    return;
  }

  printf("PID\tPPID\tSTATE\tQUEUE\tWAIT\tBURST\tCONF\n");

  for (int i = 0; i < count; i++) {
    if (info[i].pid == tester_pid ||
        info[i].ppid == tester_pid) {

      printf("%d\t%d\t%s\t%s\t%d\t%d\t%d\n",
             info[i].pid,
             info[i].ppid,
             state_name(info[i].state),
             queue_name(info[i].queue),
             info[i].wait_ticks,
             info[i].burst_time,
             info[i].confidence);
    }
  }
}

void
busy_for_ticks(uint duration, char *stage)
{
  uint start = uptime();
  uint next_report = 10;

  volatile uint64 work = 0;

  printf("\n%s started. Target: %d ticks\n",
         stage, (int)duration);

  while (1) {
    for (int i = 0; i < 10000; i++)
      work += (uint64)i;

    uint elapsed = uptime() - start;

    if (elapsed >= next_report) {
      printf("%s: %d/%d ticks\n",
             stage, (int)elapsed, (int)duration);

      next_report += 10;
    }

    if (elapsed >= duration)
      break;
  }
}

int
main(void)
{
  tester_pid = getpid();

  printf("Starting dedicated MLFQ aging test...\n");

  // Create three children.
  for (int i = 0; i < NCHILD; i++) {
    int pid = fork();

    if (pid < 0) {
      printf("fork failed\n");
      exit(1);
    }

    if (pid == 0) {

      // Child 1: Keep CPU in FCFS for the first stage.
      if (i == 0) {
        busy_for_ticks(TEST_STAGE_TICKS, "FCFS stage");

        show_snapshot(
          "After FCFS aging: waiting processes should be in SJF"
        );

        exit(0);
      }

      // Other children enter the next available queue.
      int q = process_queue(getpid());

      printf("\nChild PID %d selected from queue %s\n",
             getpid(), queue_name(q));

      if (q == Q_SJF) {
        busy_for_ticks(TEST_STAGE_TICKS, "SJF stage");

        show_snapshot(
          "After SJF aging: waiting processes should be in RR"
        );

      } else if (q == Q_RR) {
        printf("Child PID %d has reached RR.\n", getpid());

      } else {
        printf("Unexpected queue: %d\n", q);
      }

      exit(0);
    }

    child_pids[i] = pid;
  }

  // Let the first FCFS child start running.
  sleep(PARENT_SLEEP_TICKS);

  int q = process_queue(tester_pid);

  printf("\nMain process selected from queue %s\n",
         queue_name(q));

  // If main is selected from SJF, it performs the second
  // waiting stage. Otherwise, another child already did it.
  if (q == Q_SJF) {
    busy_for_ticks(TEST_STAGE_TICKS, "SJF stage (main)");

    show_snapshot(
      "After SJF aging: waiting processes should be in RR"
    );

  } else if (q == Q_RR) {
    show_snapshot(
      "Main process reached RR after aging"
    );

  } else {
    printf("Unexpected main queue: %d\n", q);
    show_snapshot("Current process information");
  }

  printf("\nStopping child processes...\n");

  for (int i = 0; i < NCHILD; i++)
    kill(child_pids[i]);

  for (int i = 0; i < NCHILD; i++)
    wait(0);

  printf("MLFQ aging test completed.\n");

  exit(0);
}
