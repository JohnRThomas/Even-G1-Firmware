/*
 * Phone protocol: health (0x0E). What the health service keeps of the app's numbers for the
 * dashboard's health widget.
 */
#ifndef SVC_HEALTH_H_
#define SVC_HEALTH_H_

#include <stdint.h>

/* eHealthDataType: the metrics the glasses keep */
enum health_type {
	HEALTH_STEPS = 2,
	HEALTH_CALORIES = 3,
	HEALTH_SLEEP = 4, /* value: the sleep score; duration: seconds */
	HEALTH_HEART_RATE = 5,
	HEALTH_BLOOD_OXYGEN = 6,
	HEALTH_TEMPERATURE = 7,
	HEALTH_HRV = 8,
	HEALTH_PRODUCTIVITY = 9,
};

/* HealthSingleData as it was sent; all 0 until the app sent the metric */
struct health_metric {
	uint32_t goal;
	float value;
	float avg;
	uint32_t duration;
	uint8_t trend; /* eHealthDataTrend: 1 up, 3 down */
};

/* The metric of a type HEALTH_STEPS..HEALTH_PRODUCTIVITY. */
const struct health_metric *health_metric(enum health_type type);

#endif /* SVC_HEALTH_H_ */
