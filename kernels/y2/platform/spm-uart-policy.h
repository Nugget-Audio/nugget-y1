/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef Y2_SPM_UART_POLICY_H
#define Y2_SPM_UART_POLICY_H
#include "spm-policy.h"
#include "spm-regs.h"
/* Stock Y2 spm_request_uart_to_sleep (FM kernel 0xc0033180) reads the ACK
 * once, then up to ten times after udelay(250): 2.5 ms in all. Y2Linux waited
 * 10 x 10 us, and on some boots every request timed out with an idle UART
 * (F47, Y2Linux #169). Polling every 10 us keeps the stock limit while
 * measuring how long the ACK takes. */
#define Y2_UART_ACK_POLL_US 10U
#define Y2_UART_ACK_TIMEOUT_US 2500U
/* The old limit: an ACK slower than this was refused before #169. */
#define Y2_UART_ACK_OLD_LIMIT_US 100U
static inline int y2_spm_uart_wait_ack(const struct y2_spm_io *io,
		unsigned *r13, unsigned *waited_us)
{
	unsigned us = 0;
	for (;;) {
		*r13 = io->read(io->context, SPM_PCM_REG13_DATA);
		if (*r13 & R13_UART_CLK_OFF_ACK) break;
		if (us >= Y2_UART_ACK_TIMEOUT_US) {
			*waited_us = us;
			return -EBUSY;
		}
		io->delay(Y2_UART_ACK_POLL_US);
		us += Y2_UART_ACK_POLL_US;
	}
	*waited_us = us;
	return 0;
}
struct y2_spm_uart_sleep {
	unsigned attempts, successes, timeouts, restore_failures;
	unsigned ack_us, ack_us_max, slow_acks; /* slow: over the old 100 us limit */
	unsigned power_before, power_request, power_after, r13_before, r13_ack;
	unsigned request, ack;
	int result;
};
static inline int y2_spm_uart_request(const struct y2_spm_io *io,
		struct y2_spm_uart_sleep *s)
{
	s->attempts++;
	s->request = s->ack = 0;
	s->power_before = io->read(io->context, SPM_POWER_ON_VAL1);
	s->power_request = s->power_before;
	s->r13_before = io->read(io->context, SPM_PCM_REG13_DATA);
	s->r13_ack = s->r13_before;
	s->power_after = s->power_before;
	if (s->power_before & R7_UART_CLK_OFF_REQ) return s->result = -EBUSY;
	io->write(io->context, SPM_POWER_ON_VAL1,
		s->power_before | R7_UART_CLK_OFF_REQ);
	s->power_request = io->read(io->context, SPM_POWER_ON_VAL1);
	s->request = !!(s->power_request & R7_UART_CLK_OFF_REQ);
	if (s->power_request != (s->power_before | R7_UART_CLK_OFF_REQ)) {
		s->result = -EIO;
		goto unwind;
	}
	if (!y2_spm_uart_wait_ack(io, &s->r13_ack, &s->ack_us)) {
		s->ack = 1;
		s->successes++;
		if (s->ack_us > s->ack_us_max) s->ack_us_max = s->ack_us;
		if (s->ack_us > Y2_UART_ACK_OLD_LIMIT_US) s->slow_acks++;
		return s->result = 0;
	}
	s->timeouts++;
	s->result = -EBUSY; /* exact stock WR_UART_BUSY; never enter without ACK */
unwind:
	io->write(io->context, SPM_POWER_ON_VAL1, s->power_before);
	s->power_after = io->read(io->context, SPM_POWER_ON_VAL1);
	if (s->power_after != s->power_before) {
		s->restore_failures++;
		s->result = -EIO;
	}
	return s->result;
}
#endif
