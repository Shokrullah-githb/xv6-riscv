#include "types.h"
#include "param.h"
#include "memlayout.h"
#include "riscv.h"
#include "spinlock.h"
#include "proc.h"
#include "defs.h"

struct spinlock tickslock;
uint ticks;

extern char trampoline[], uservec[];

// In kernelvec.S, calls kerneltrap().
void kernelvec();

extern int devintr();

void
trapinit(void)
{
  initlock(&tickslock, "time");
}

// Set up traps while in the kernel.
void
trapinithart(void)
{
  w_stvec((uint64)kernelvec);
}

// Handle an interrupt, exception, or system call from user space.
uint64
usertrap(void)
{
  int which_dev = 0;

  if ((r_sstatus() & SSTATUS_SPP) != 0)
    panic("usertrap: not from user mode");

  w_stvec((uint64)kernelvec);

  struct proc *p = myproc();

  // Save user program counter.
  p->trapframe->epc = r_sepc();

  if (r_scause() == 8) {
    // System call.
    if (killed(p))
      kexit(-1);

    p->trapframe->epc += 4;

    intr_on();
    syscall();

  } else if ((which_dev = devintr()) != 0) {
    // Device interrupt.

  } else if ((r_scause() == 15 || r_scause() == 13) &&
             vmfault(p->pagetable, p->sz, r_stval(),
                     (r_scause() == 13) ? 1 : 0) != 0) {
    // Page fault on lazily allocated page.

  } else {
    printk("usertrap(): unexpected scause 0x%lx pid=%d\n",
           r_scause(), p->pid);
    printk("            sepc=0x%lx stval=0x%lx\n",
           r_sepc(), r_stval());
    setkilled(p);
  }

  if (killed(p))
    kexit(-1);

  // Timer interrupt handling.
  if (which_dev == 2) {

#ifdef SCHEDULER_MLFQ

    // In MLFQ, yield only when the RR quantum expires.
    // SJF and FCFS are not preempted by timer interrupts.
    if (mlfq_tick())
      yield();

#else

    // Default xv6 Round Robin scheduler.
    yield();

#endif

  }

  prepare_return();

  uint64 satp = MAKE_SATP(p->pagetable);

  return satp;
}

// Set up trapframe and control registers before returning to user space.
void
prepare_return(void)
{
  struct proc *p = myproc();

  intr_off();

  uint64 trampoline_uservec = TRAMPOLINE + (uservec - trampoline);
  w_stvec(trampoline_uservec);

  p->trapframe->kernel_satp = r_satp();
  p->trapframe->kernel_sp = p->kstack + PGSIZE;
  p->trapframe->kernel_trap = (uint64)usertrap;
  p->trapframe->kernel_hartid = r_tp();

  unsigned long x = r_sstatus();

  x &= ~SSTATUS_SPP;
  x |= SSTATUS_SPIE;

  w_sstatus(x);

  w_sepc(p->trapframe->epc);
}

// Interrupts and exceptions from kernel code go here.
void
kerneltrap(void)
{
  int which_dev = 0;

  uint64 sepc = r_sepc();
  uint64 sstatus = r_sstatus();
  uint64 scause = r_scause();

  if ((sstatus & SSTATUS_SPP) == 0)
    panic("kerneltrap: not from supervisor mode");

  if (intr_get() != 0)
    panic("kerneltrap: interrupts enabled");

  if ((which_dev = devintr()) == 0) {
    printk("scause=0x%lx sepc=0x%lx stval=0x%lx\n",
           scause, r_sepc(), r_stval());
    panic("kerneltrap");
  }

  // Handle timer interrupts.
  if (which_dev == 2) {

#ifdef SCHEDULER_MLFQ

    // Call mlfq_tick even when no process is running.
    // CPU 0 uses this opportunity to update aging.
    if (mlfq_tick() && myproc() != 0)
      yield();

#else

    // Default xv6 Round Robin behavior.
    if (myproc() != 0)
      yield();

#endif

  }

  // Restore trap registers.
  w_sepc(sepc);
  w_sstatus(sstatus);
}

// Handle a timer interrupt.
void
clockintr(void)
{
  if (cpuid() == 0) {
    acquire(&tickslock);

    ticks++;
    wakeup(&ticks);

    release(&tickslock);
  }

  // Ask for the next timer interrupt.
  // Keep the original timer interval unchanged.
  w_stimecmp(r_time() + 1000000);
}

// Check whether the interrupt is external or a timer interrupt.
// Returns:
// 2 = timer interrupt
// 1 = external interrupt
// 0 = unknown interrupt
int
devintr()
{
  uint64 scause = r_scause();

  if (scause == 0x8000000000000009L) {
    // Supervisor external interrupt through PLIC.

    int irq = plic_claim();

    if (irq == UART0_IRQ) {
      uartintr();

    } else if (irq == VIRTIO0_IRQ) {
      virtio_disk_intr();

    } else if (irq) {
      printk("unexpected interrupt irq=%d\n", irq);
    }

    if (irq)
      plic_complete(irq);

    return 1;

  } else if (scause == 0x8000000000000005L) {
    // Timer interrupt.
    clockintr();
    return 2;

  } else {
    return 0;
  }
}
