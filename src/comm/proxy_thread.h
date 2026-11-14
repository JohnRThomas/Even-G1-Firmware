/* Private declarations of proxy_thread.c */
#ifndef PD_PROXY_THREAD_H_
#define PD_PROXY_THREAD_H_

#include <stdint.h>
#include <zephyr/kernel.h>
#include "system/glasses_state.h"

struct GlassesState;

/* message of the proxy queue */
enum proxy_msg_type {
	PROXY_MSG_POWER = 4,              /* SendPowerInfoToSlave */
	PROXY_MSG_DOUBLE_CLICK = 7,       /* SlaveDoubleClickEventInject */
};

#define PROXY_MSG_DATA_MAX 20

struct proxy_msg {
	uint8_t type;
	uint16_t len;
	uint8_t data[PROXY_MSG_DATA_MAX];
};

/* proxy_thread.c */
int start_proxy_thread_handler(void *gs);
void proxy_thread_handler(void *p1, void *p2, void *p3);
int SendPowerInfoToSlave(uint8_t on);
int SlaveDoubleClickEventInject(void);

#endif
