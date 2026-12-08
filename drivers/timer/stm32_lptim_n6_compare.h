/* SPDX-License-Identifier: Apache-2.0 */

/* Included by stm32_lptim_timer.c after the synchronized CNT reader. */
#define LPTIM_COMPARE_HORIZON 0x8000U
#define LPTIM_COMPARE_ACK_GUARD 2U
#define LPTIM_COMPARE_LEAD \
	MAX(LPTIM_COMPARE_ACK_GUARD + 1U, \
	    DIV_ROUND_UP(4U, DT_PROP(LPTIM_SYSTIMER_NODE, st_prescaler)) + 1U)
#define LPTIM_COUNTS_PER_TICK \
	(CONFIG_STM32_LPTIM_CLOCK / DT_PROP(LPTIM_SYSTIMER_NODE, st_prescaler) / \
	 CONFIG_SYS_CLOCK_TICKS_PER_SEC)

BUILD_ASSERT(DT_SAME_NODE(LPTIM_SYSTIMER_NODE, DT_NODELABEL(lptim1)));
BUILD_ASSERT(CONFIG_STM32_LPTIM_CLOCK ==
	     LPTIM_COUNTS_PER_TICK * CONFIG_SYS_CLOCK_TICKS_PER_SEC *
		     DT_PROP(LPTIM_SYSTIMER_NODE, st_prescaler));
BUILD_ASSERT(LPTIM_COUNTS_PER_TICK <= LPTIM_COMPARE_HORIZON);

static uint64_t compare_counts;
static uint64_t compare_announced_ticks;
static uint16_t compare_last_cnt;
static uint64_t compare_deadline;
static uint64_t compare_programmed_deadline;
static uint64_t compare_irq_at;
static bool compare_write_pending;

/* Read with a debugger or a bench probe. No logging from the timer ISR. */
static volatile struct {
	uint32_t wraps;
	uint32_t compare_irqs;
	uint32_t write_acks;
	uint32_t near_deadlines;
	uint32_t late_acks;
	uint32_t max_deadline_late_counts;
	uint32_t max_sample_delta;
	uint32_t idle_deferrals;
} lptim_compare_trace __used;

static uint64_t lptim_compare_now(void)
{
	uint16_t cnt = z_clock_lptim_getcounter();
	uint16_t delta = (uint16_t)(cnt - compare_last_cnt);

	/* A maintenance compare limits the time between samples to half
	 * a wrap plus interrupt latency. The timer never resets on compare.
	 */
	if (cnt < compare_last_cnt) {
		lptim_compare_trace.wraps++;
	}
	if (delta > lptim_compare_trace.max_sample_delta) {
		lptim_compare_trace.max_sample_delta = delta;
	}
	compare_last_cnt = cnt;
	compare_counts += delta;
	return compare_counts;
}

static void lptim_compare_program(uint64_t now)
{
	if (compare_deadline <= now) {
		k_irq_set_pending(DT_IRQN(LPTIM_SYSTIMER_NODE));
		return;
	}
	if (compare_write_pending ||
	    (compare_programmed_deadline == compare_deadline && compare_irq_at > now)) {
		return;
	}

	uint64_t irq_at = compare_deadline;
	uint64_t first_safe = now + LPTIM_COMPARE_LEAD;

	if (irq_at < first_safe) {
		irq_at = first_safe;
		lptim_compare_trace.near_deadlines++;
	}
	/* The match flag asserts one count after equality. CCR1 must be
	 * below ARR, so move a phase-zero interrupt one count later.
	 */
	if ((uint16_t)irq_at == 0U) {
		irq_at++;
	}

	compare_irq_at = irq_at;
	compare_programmed_deadline = compare_deadline;
	compare_write_pending = true;
	LL_LPTIM_OC_SetCompareCH1(LPTIM, (uint16_t)(irq_at - 1U));
}

static void lptim_irq_handler(const struct device *unused)
{
	ARG_UNUSED(unused);
	k_spinlock_key_t clock_key = sys_clock_lock();
	k_spinlock_key_t key = k_spin_lock(&lock);
	const uint32_t status = LL_LPTIM_ReadReg(LPTIM, ISR);
	const uint64_t now = lptim_compare_now();

	if ((status & LL_LPTIM_ISR_CC1IF) != 0U) {
		LL_LPTIM_ClearFlag_CC1(LPTIM);
		lptim_compare_trace.compare_irqs++;
		if (!compare_write_pending) {
			/* The match flag can reach the CPU before the CNT sample. */
			compare_programmed_deadline = 0U;
		}
	}
	if ((status & LL_LPTIM_ISR_CMP1OK) != 0U) {
		LL_LPTIM_ClearFlag_CMP1OK(LPTIM);
		compare_write_pending = false;
		lptim_compare_trace.write_acks++;
		if (compare_irq_at <= now + LPTIM_COMPARE_ACK_GUARD) {
			/* Equality is one count before the IRQ. Allow one count
			 * for a stale counter sample when the write completes.
			 */
			compare_programmed_deadline = 0U;
			lptim_compare_trace.late_acks++;
		}
	}
	if (now < compare_deadline) {
		lptim_compare_program(now);
		k_spin_unlock(&lock, key);
		sys_clock_unlock(clock_key);
		return;
	}

	const uint32_t late = (uint32_t)(now - compare_deadline);
	const uint64_t ticks = now / LPTIM_COUNTS_PER_TICK;
	const uint32_t elapsed = (uint32_t)(ticks - compare_announced_ticks);

	if (late > lptim_compare_trace.max_deadline_late_counts) {
		lptim_compare_trace.max_deadline_late_counts = late;
	}
	compare_announced_ticks = ticks;
	compare_deadline = now + LPTIM_COMPARE_HORIZON;
	k_spin_unlock(&lock, key);

	/* The kernel selects the next deadline during announce. */
	sys_clock_announce_locked(elapsed, clock_key);
}

static uint64_t lptim_compare_service_at(uint64_t now, uint32_t ticks)
{
	const uint64_t tick_start = (now / LPTIM_COUNTS_PER_TICK) * LPTIM_COUNTS_PER_TICK;
	const uint64_t requested = tick_start + (uint64_t)MAX(ticks, 1U) * LPTIM_COUNTS_PER_TICK;

	return MIN(requested, now + LPTIM_COMPARE_HORIZON);
}

void sys_clock_set_timeout(uint32_t ticks, bool idle)
{
	ARG_UNUSED(idle);
	k_spinlock_key_t key = k_spin_lock(&lock);
	const uint64_t now = lptim_compare_now();

	compare_deadline = lptim_compare_service_at(now, ticks);
	lptim_compare_program(now);
	k_spin_unlock(&lock, key);
}

uint32_t sys_clock_elapsed(void)
{
	k_spinlock_key_t key = k_spin_lock(&lock);
	const uint64_t ticks = lptim_compare_now() / LPTIM_COUNTS_PER_TICK;
	const uint32_t elapsed = (uint32_t)(ticks - compare_announced_ticks);

	k_spin_unlock(&lock, key);
	return elapsed;
}

#ifdef CONFIG_STM32N6_PM_RETAINED_HSI
void sys_clock_idle_enter(uint32_t ticks)
{
	k_spinlock_key_t key = k_spin_lock(&lock);
	const uint64_t now = lptim_compare_now();

	/* PM supplies a wake time that accounts for the Stop exit latency.
	 * An early IRQ only announces elapsed ticks. The kernel retains the
	 * original timeout and requests another alarm if it is still pending.
	 */
	compare_deadline = MIN(compare_deadline, lptim_compare_service_at(now, ticks));
	lptim_compare_program(now);

	/* Give the ACK handler a chance to verify the alarm before Stop. */
	if (compare_write_pending) {
		lptim_compare_trace.idle_deferrals++;
		k_irq_set_pending(DT_IRQN(LPTIM_SYSTIMER_NODE));
	}
	k_spin_unlock(&lock, key);
}
#endif
