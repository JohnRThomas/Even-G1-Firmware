/*
 * Log output.  g1_printk() is the sink of the G1_LOG_* macros: it prints to
 * the console, whose output the logger service (comm/g2/svc_logger.c) also
 * keeps for the phone app.
 */
#include <stdarg.h>
#include <zephyr/kernel.h>
#include <zephyr/sys/printk.h>

#include "system/logging.h"

int LOG_LEVEL = 2;

void g1_printk(const char *fmt, ...)
{
	va_list ap;

	va_start(ap, fmt);
	vprintk(fmt, ap);
	va_end(ap);
}
