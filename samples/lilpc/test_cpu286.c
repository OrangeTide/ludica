/* test_cpu286.c : segment-limit fault restart tests for the 286 core */

/*
 * These tests drive cpu286_step() directly, with no BIOS or devices, to check
 * what a word memory access that crosses a real-mode segment limit leaves
 * behind. On the 286 such an access raises #GP(0) (vector 13), and the fault
 * is restartable: the pushed return address is the faulting instruction's own,
 * and the handler's IRET re-executes it. For the restart to redo the right
 * work, the registers the instruction uses to address memory (SI, DI) and the
 * REP count (CX) must still point at the element that faulted, not past it.
 *
 * MOVSW at the top of a segment is the simplest case that trips the limit:
 * the destination word at offset FFFFh needs bytes FFFFh and 10000h, and the
 * second byte is outside the 64 KB real-mode segment.
 */

#include "lilpc.h"
#include <stdio.h>
#include <string.h>
#include <stdlib.h>
#include <unistd.h>
#include <signal.h>
#include <sys/wait.h>

#define GP_VECTOR	13	/* #GP, raised by a segment-limit violation */

static int failures;

static void
check(const char *label, unsigned long got, unsigned long want)
{
	int ok = (got == want);
	printf("  %-28s got %#06lx  want %#06lx  %s\n",
		label, got, want, ok ? "ok" : "FAIL");
	if (!ok)
		failures++;
}

/* Point a real-mode segment register at paragraph `sel`. */
static void
set_rmseg(lilpc_t *pc, int seg, uint16_t sel)
{
	pc->cpu.seg[seg].sel = sel;
	pc->cpu.seg[seg].base = (uint32_t)sel << 4;
	pc->cpu.seg[seg].limit = 0xFFFF;
	pc->cpu.seg[seg].access = 0x93;
}

/* Common real-mode setup: CS/SS, a #GP gate in the IVT, and a clean CPU. */
static void
reset_machine(lilpc_t *pc)
{
	cpu286_init(&pc->cpu);
	pc->cpu.msw = 0;		/* real mode */
	set_rmseg(pc, SEG_CS, 0x1000);
	set_rmseg(pc, SEG_SS, 0x3000);
	pc->cpu.sp = 0x0100;
	pc->cpu.flags = FLAGS_ALWAYS_ON;	/* DF clear, so string ops count up */

	/* IVT entry 13 -> 1000:0080 (never executed; just a valid target). */
	bus_write16(&pc->bus, GP_VECTOR * 4, 0x0080);
	bus_write16(&pc->bus, GP_VECTOR * 4 + 2, 0x1000);
}

/* True once a fault has been delivered through the vector-13 gate. */
static int
took_gp(lilpc_t *pc)
{
	return pc->cpu.seg[SEG_CS].sel == 0x1000 && pc->cpu.ip == 0x0080;
}

/* Return address pushed by the fault (the lowest word of the frame). */
static uint16_t
pushed_ip(lilpc_t *pc)
{
	return bus_read16(&pc->bus, pc->cpu.seg[SEG_SS].base + pc->cpu.sp);
}

/*
 * A single MOVSW whose destination word sits at ES offset FFFFh. The write
 * faults on the segment limit. SI and DI must be unchanged so the restart
 * copies the same element to the same place.
 */
static void
test_single_movsw_boundary(lilpc_t *pc)
{
	printf("single MOVSW with DI=FFFFh (destination crosses the limit)\n");
	reset_machine(pc);

	bus_write8(&pc->bus, 0x10000, 0xA5);	/* MOVSW at CS:0000 */
	pc->cpu.ip = 0x0000;

	set_rmseg(pc, SEG_DS, 0x2000);
	pc->cpu.si = 0x0000;
	bus_write16(&pc->bus, 0x20000, 0x1234);	/* source word DS:SI */

	set_rmseg(pc, SEG_ES, 0x0000);
	pc->cpu.di = 0xFFFF;			/* destination at ES:FFFFh */
	bus_write8(&pc->bus, 0xFFFF, 0xAA);	/* sentinel: a write turns it 34h */

	cpu286_step(pc);

	check("fault delivered (#GP)", took_gp(pc), 1);
	check("pushed return IP", pushed_ip(pc), 0x0000);
	check("SI after fault", pc->cpu.si, 0x0000);
	check("DI after fault", pc->cpu.di, 0xFFFF);
	check("destination untouched", bus_read8(&pc->bus, 0xFFFF), 0xAA);
}

/*
 * REP MOVSW copying three words with the destination starting at FFFDh. The
 * first word fits (FFFDh..FFFEh); the second needs offset FFFFh and faults.
 * One element is done, so CX must read 2 and SI/DI must point at the element
 * that faulted, so the restart retries it rather than skipping to the third.
 */
static void
test_rep_movsw_boundary(lilpc_t *pc)
{
	printf("REP MOVSW, CX=3, DI=FFFDh (2nd word crosses the limit)\n");
	reset_machine(pc);

	bus_write8(&pc->bus, 0x10010, 0xF3);	/* REP */
	bus_write8(&pc->bus, 0x10011, 0xA5);	/* MOVSW */
	pc->cpu.ip = 0x0010;
	pc->cpu.cx = 3;

	set_rmseg(pc, SEG_DS, 0x4000);
	pc->cpu.si = 0x0000;
	bus_write16(&pc->bus, 0x40000, 0x1111);
	bus_write16(&pc->bus, 0x40002, 0x2222);
	bus_write16(&pc->bus, 0x40004, 0x3333);

	set_rmseg(pc, SEG_ES, 0x0000);
	pc->cpu.di = 0xFFFD;

	cpu286_step(pc);

	check("fault delivered (#GP)", took_gp(pc), 1);
	check("pushed return IP", pushed_ip(pc), 0x0010);
	check("first word copied", bus_read16(&pc->bus, 0xFFFD), 0x1111);
	check("CX after fault", pc->cpu.cx, 2);
	check("SI after fault", pc->cpu.si, 0x0002);
	check("DI after fault", pc->cpu.di, 0xFFFF);
}

/*
 * Run one harmless step buried in a deep recursion, so the setjmp frame it
 * arms inside cpu286_step() sits far below the stack where the faulting step
 * will run, then unwind fully. This frame is a trap for a regression: if the
 * interrupt delivery ever moves back above the step's own setjmp arm, a fault
 * during it would longjmp into this returned frame, and its epilogue would read
 * a clobbered return address and canary and abort. With the delivery inside the
 * armed window the frame is never revisited.
 */
static void
arm_stale_env(lilpc_t *pc, int depth)
{
	volatile char pad[256];	/* keep a real frame; block tail-call folding */
	pad[0] = (char)depth;
	if (depth > 0) {
		arm_stale_env(pc, depth - 1);
		return;
	}
	pc->cpu.msw = 0;
	set_rmseg(pc, SEG_CS, 0x1000);
	bus_write8(&pc->bus, 0x10000, 0x90);	/* NOP */
	pc->cpu.ip = 0x0000;
	cpu286_step(pc);
	(void)pad;
}

/*
 * A pending hardware IRQ is delivered near the top of cpu286_step(). In
 * protected mode the delivery walks the IDT gate, and a gate whose target
 * selector is not a valid code segment makes the core raise a nested #GP
 * through raise_pm_fault, which longjmps to g_fault_env. The regression this
 * guards against is delivering the interrupt before the step arms its own
 * setjmp: then g_fault_env still holds the previous step's frame, which has
 * already returned, and the jump lands in dead stack (undefined behavior).
 *
 * The scenario runs in a child process with a watchdog alarm. The #GP (vector
 * 13) gate here is valid, so a core that delivers the fault on a live frame
 * runs the nested #GP to its handler and the child exits cleanly. If the
 * delivery regresses above the setjmp arm, the longjmp into the returned frame
 * (armed deep by arm_stale_env) trips a stack canary or a sanitizer and the
 * child aborts; the crash stays contained in the child.
 */
static void
test_pm_irq_bad_gate(lilpc_t *pc)
{
	printf("PM hardware IRQ through a bad IDT gate "
		"(fault during delivery must stay on a live frame)\n");

	fflush(NULL);
	pid_t pid = fork();
	if (pid < 0) {
		perror("fork");
		failures++;
		return;
	}

	if (pid == 0) {
		alarm(5);		/* bound an infinite fault loop */

		pic_init(&pc->pic, pc);
		cpu286_init(&pc->cpu);

		/* Leave g_fault_env pointing at a cpu286_step frame that has since
		 * returned, armed deep below the stack the faulting step uses. */
		arm_stale_env(pc, 64);

		/*
		 * Protected mode. GDT selector 0008h is a valid ring-0 code
		 * segment. The IDT's IRQ0 gate (INT 08h) names selector 0010h,
		 * which lies outside the GDT, so delivering the IRQ raises a
		 * nested #GP. Vector 13 (#GP) has a valid gate through 0008h, and
		 * SS points at writable RAM, so the nested #GP is itself
		 * deliverable: correct handling ends at the #GP handler and the
		 * child exits cleanly. Only a jump through the dead setjmp frame
		 * misbehaves.
		 */
		pc->cpu.msw = MSW_PE;
		pc->cpu.seg[SEG_CS].sel = 0x0008;	/* CPL 0 */
		pc->cpu.seg[SEG_CS].base = 0x10000;
		pc->cpu.seg[SEG_CS].limit = 0xFFFF;
		pc->cpu.seg[SEG_CS].access = 0x9A;
		pc->cpu.seg[SEG_SS].base = 0x50000;	/* writable stack RAM */
		pc->cpu.seg[SEG_SS].limit = 0xFFFF;
		pc->cpu.seg[SEG_SS].access = 0x92;
		pc->cpu.sp = 0x0100;

		pc->cpu.gdtr.base = 0x2000;
		pc->cpu.gdtr.limit = 0x000F;		/* room for 2 descriptors */
		/* GDT[1] (sel 0008h): present ring-0 code, base 10000h. */
		bus_write16(&pc->bus, 0x2008, 0xFFFF);		/* limit */
		bus_write16(&pc->bus, 0x200A, 0x0000);		/* base 15:0 */
		bus_write8(&pc->bus, 0x200C, 0x01);		/* base 23:16 */
		bus_write8(&pc->bus, 0x200D, 0x9A);		/* P, code, exec/read */

		pc->cpu.idtr.base = 0x3000;
		pc->cpu.idtr.limit = 0x00FF;
		/* IRQ0 gate (INT 08h): present interrupt gate, target outside GDT. */
		bus_write16(&pc->bus, 0x3000 + 8 * 8, 0x0000);		/* offset */
		bus_write16(&pc->bus, 0x3000 + 8 * 8 + 2, 0x0010);	/* bad sel */
		bus_write8(&pc->bus, 0x3000 + 8 * 8 + 5, 0x86);		/* P,int gate */
		/* #GP gate (INT 0Dh): present interrupt gate through sel 0008h. */
		bus_write16(&pc->bus, 0x3000 + 13 * 8, 0x0100);		/* offset */
		bus_write16(&pc->bus, 0x3000 + 13 * 8 + 2, 0x0008);	/* good sel */
		bus_write8(&pc->bus, 0x3000 + 13 * 8 + 5, 0x8E);	/* P,int gate */

		/* Make the PIC hand out vector 08h and arm the pending IRQ. */
		pc->cpu.flags |= FLAG_IF;
		pc->pic.imr = 0xFE;			/* unmask IRQ0 */
		pic_raise_irq(&pc->pic, 0);
		pc->cpu.irq_pending = true;

		cpu286_step(pc);	/* delivers the IRQ before arming setjmp */

		_exit(0);		/* reached only without a dead-frame jump */
	}

	int status = 0;
	waitpid(pid, &status, 0);

	if (WIFSIGNALED(status))
		printf("  child killed by signal %d (%s)\n", WTERMSIG(status),
			WTERMSIG(status) == SIGALRM ? "hang" : "crash");
	int clean = WIFEXITED(status) && WEXITSTATUS(status) == 0;
	check("IRQ delivery stays on a live frame", clean, 1);
}

int
main(void)
{
	static lilpc_t pc;

	memset(&pc, 0, sizeof pc);
	if (bus_init(&pc.bus, 1024) != 0) {	/* full 1 MB real-mode space */
		fprintf(stderr, "bus_init failed\n");
		return 2;
	}

	test_single_movsw_boundary(&pc);
	printf("\n");
	test_rep_movsw_boundary(&pc);
	printf("\n");
	test_pm_irq_bad_gate(&pc);

	bus_cleanup(&pc.bus);

	printf("\n%d check(s) failed\n", failures);
	return failures ? 1 : 0;
}
