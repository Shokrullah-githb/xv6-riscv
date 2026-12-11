#include "kernel/types.h"
#include "user/user.h"

#define MAX_PROCS 64
#define N_HOGS 2
#define N_WAITERS 3
#define MAX_CHILDREN (N_HOGS + N_WAITERS)

#define AGING_TICKS 800
#define EXTRA_TICKS 30
#define START_TIMEOUT 500

#define Q_RR 1
#define Q_SJF 2
#define Q_FCFS 3

static struct pinfo infos[MAX_PROCS];

static int child_pids[MAX_CHILDREN];
static int hog_pids[N_HOGS];
static int waiter_pids[N_WAITERS];

static int children_created = 0;
static int tester_pid;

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

void
spin_forever(void)
{
  volatile uint64 work = 0;

  while (1)
    work++;
}

int
read_process(int pid, struct pinfo *result)
{
  int count = getprocs(infos, MAX_PROCS);

  if (count < 0)
    return -1;

  for (int i = 0; i < count; i++) {
    if (infos[i].pid == pid) {
      *result = infos[i];
      return 0;
    }
  }

  return -1;
}

int
hogs_are_running(void)
{
  struct pinfo p;

  for (int i = 0; i < N_HOGS; i++) {
    if (read_process(hog_pids[i], &p) < 0)
      return 0;

    if (p.state != 4 || p.queue != Q_FCFS)
      return 0;
  }

  return 1;
}

void
show_snapshot(char *title)
{
  int count = getprocs(infos, MAX_PROCS);

  printf("\n====================================\n");
  printf("%s\n", title);
  printf("====================================\n");

  if (count < 0) {
    printf("getprocs failed\n");
    return;
  }

  printf("PID\tPPID\tSTATE\tQUEUE\tWAIT\tBURST\tCONF\n");

  for (int i = 0; i < count; i++) {
    int selected = infos[i].pid == tester_pid;

    for (int j = 0; j < children_created; j++) {
      if (infos[i].pid == child_pids[j])
        selected = 1;
    }

    if (selected) {
      printf("%d\t%d\t%s\t%s\t%d\t%d\t%d\n",
             infos[i].pid,
             infos[i].ppid,
             state_name(infos[i].state),
             queue_name(infos[i].queue),
             infos[i].wait_ticks,
             infos[i].burst_time,
             infos[i].confidence);
    }
  }
}

int
verify_waiters(int expected_queue)
{
  int found = 0;
  int good = 1;
  int count = getprocs(infos, MAX_PROCS);

  if (count < 0)
    return 0;

  for (int j = 0; j < N_WAITERS; j++) {
    int matched = 0;

    for (int i = 0; i < count; i++) {
      if (infos[i].pid == waiter_pids[j]) {
        matched = 1;
        found++;

        if (infos[i].state != 3 ||
            infos[i].queue != expected_queue) {
          good = 0;

          printf("PID %d: STATE=%s QUEUE=%s\n",
                 infos[i].pid,
                 state_name(infos[i].state),
                 queue_name(infos[i].queue));
        }
        break;
      }
    }

    if (!matched)
      good = 0;
  }

  if (found != N_WAITERS)
    good = 0;

  if (good)
    printf("PASS: all waiting processes are RUNNABLE in %s.\n",
           queue_name(expected_queue));
  else
    printf("FAIL: expected all waiting processes in %s.\n",
           queue_name(expected_queue));

  return good;
}

void
busy_for_ticks(uint duration, char *stage)
{
  uint start = uptime();
  uint elapsed = 0;
  uint next_report = 200;

  volatile uint64 work = 0;

  printf("\n%s: waiting for %d ticks...\n",
         stage, (int)duration);

  while (elapsed < duration) {
    for (int i = 0; i < 10000; i++)
      work += (uint64)i;

    elapsed = uptime() - start;

    if (elapsed >= next_report) {
      printf("%s: %d/%d ticks\n",
             stage, (int)elapsed, (int)duration);

      next_report += 200;
    }
  }
}

int
wait_for_rr_running(void)
{
  uint start = uptime();

  while (uptime() - start < 100) {
    int count = getprocs(infos, MAX_PROCS);

    if (count < 0)
      return -1;

    for (int i = 0; i < count; i++) {
      for (int j = 0; j < N_WAITERS; j++) {
        if (infos[i].pid == waiter_pids[j] &&
            infos[i].state == 4 &&
            infos[i].queue == Q_RR) {
          return infos[i].pid;
        }
      }
    }
  }

  return -1;
}

void
stop_children(void)
{
  for (int i = 0; i < children_created; i++)
    kill(child_pids[i]);

  for (int i = 0; i < children_created; i++)
    wait(0);

  children_created = 0;
}

int
main(void)
{
  int pid;
  int fcfs_ok;
  int sjf_ok;
  int rr_pid;

  tester_pid = getpid();

  printf("Starting SMP MLFQ test...\n");
  printf("This test is designed for CPUS=3.\n");

  // Create two CPU-intensive processes.
  for (int i = 0; i < N_HOGS; i++) {
    pid = fork();

    if (pid < 0) {
      printf("fork failed\n");
      stop_children();
      exit(1);
    }

    if (pid == 0) {
      spin_forever();
      exit(0);
    }

    hog_pids[i] = pid;
    child_pids[children_created++] = pid;
  }

  // Wait until both workers are running on the other CPUs.
  uint start = uptime();

  while (uptime() - start < START_TIMEOUT) {
    if (hogs_are_running())
      break;
  }

  if (!hogs_are_running()) {
    printf("FAIL: could not occupy all three CPUs.\n");
    stop_children();
    exit(1);
  }

  printf("PASS: observer and two workers occupy three CPUs.\n");

  // Create three processes that must wait in FCFS.
  for (int i = 0; i < N_WAITERS; i++) {
    pid = fork();

    if (pid < 0) {
      printf("fork failed\n");
      stop_children();
      exit(1);
    }

    if (pid == 0) {
      spin_forever();
      exit(0);
    }

    waiter_pids[i] = pid;
    child_pids[children_created++] = pid;
  }

  printf("Three waiting processes created in FCFS.\n");

  // Stage 1: FCFS -> SJF.
  busy_for_ticks(AGING_TICKS + EXTRA_TICKS, "FCFS aging");

  show_snapshot("SMP SNAPSHOT 1: FCFS to SJF");

  fcfs_ok = verify_waiters(Q_SJF);

  // Stage 2: SJF -> RR.
  busy_for_ticks(AGING_TICKS + EXTRA_TICKS, "SJF aging");

  show_snapshot("SMP SNAPSHOT 2: SJF to RR");

  sjf_ok = verify_waiters(Q_RR);

  // Release one CPU and verify that an RR process is selected.
  printf("\nReleasing one CPU worker...\n");

  kill(hog_pids[0]);

  rr_pid = wait_for_rr_running();

  if (rr_pid >= 0)
    printf("PASS: PID %d was selected from RR.\n", rr_pid);
  else
    printf("FAIL: no waiting RR process was observed running.\n");

  show_snapshot("SMP SNAPSHOT 3: RR selection");

  printf("\nStopping child processes...\n");

  stop_children();

  if (fcfs_ok && sjf_ok && rr_pid >= 0) {
    printf("\nSMP MLFQ TEST: PASSED\n");
    exit(0);
  }

  printf("\nSMP MLFQ TEST: FAILED\n");
  exit(1);
}
