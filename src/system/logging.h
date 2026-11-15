/*
 * Logging helpers.
 *
 * Every log line is "%s(): <msg>" with __func__, gated on the runtime
 * LOG_LEVEL at the call site and passed to g1_printk(), which prints it
 * (logging.c, where LOG_LEVEL is defined; the phone app sets it through the
 * logger service).
 */
#ifndef G1_LOG_H_
#define G1_LOG_H_

#include <zephyr/sys/printk.h>

extern int LOG_LEVEL;

/* printk() */
void g1_printk(const char *fmt, ...) __printf_like(1, 2);

#define G1_LOG(lvl, fmt, ...)                                                                      \
	do {                                                                                       \
		if (LOG_LEVEL > (lvl)) {                                                           \
			g1_printk("%s(): " fmt, __func__, ##__VA_ARGS__);                          \
		}                                                                                  \
	} while (0)

#define G1_LOG_ERR(fmt, ...) G1_LOG(0, fmt, ##__VA_ARGS__)
#define G1_LOG_WRN(fmt, ...) G1_LOG(1, fmt, ##__VA_ARGS__)
#define G1_LOG_INF(fmt, ...) G1_LOG(2, fmt, ##__VA_ARGS__)
#define G1_LOG_DBG(fmt, ...) G1_LOG(3, fmt, ##__VA_ARGS__)

#endif /* G1_LOG_H_ */
