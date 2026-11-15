/*
 * Small helpers: UTC -> date conversion, weekday name, float formatting,
 * ANCS / hex dumps, uptime based timekeeping, generic CRC16 and a
 * run-length decoder.
 */
#include <math.h>
#include <stdint.h>
#include <stdbool.h>
#include <stdlib.h>
#include <string.h>
#include <zephyr/kernel.h>

#include "system/logging.h"
#include "util/common_utils.h"
#include "ui/gui/gui.h"
#include "ui/screens/ui.h"
#include "util/crc.h"
