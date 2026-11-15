/*
 * The watchface layout file (comm/g2/svc_dashboard_ext.c) on the external flash: one file of
 * up to WATCHFACE_FILE_MAX bytes, kept as the app sent it, on each lens.
 */
#ifndef G1_SERVICES_STORAGE_WATCHFACE_STORE_H_
#define G1_SERVICES_STORAGE_WATCHFACE_STORE_H_

#include <stddef.h>
#include <stdint.h>

/* the largest layout file a G2 takes (handle_send_pb_file_data 0x51a264) */
#define WATCHFACE_FILE_MAX 20480

/* Looks for the file: 0 with its length and the CRC-32 of its bytes, -ENOENT when there is
 * none (never written, erased, or damaged), another -errno when the flash cannot be read. */
int watchface_store_find(uint32_t *len, uint32_t *crc);
/* Reads `len` bytes of the file from `offset`; 0 or -errno. */
int watchface_store_read(uint32_t offset, void *buf, size_t len);
/* Replaces the file (1..WATCHFACE_FILE_MAX bytes); 0 or -errno, and then there is none. */
int watchface_store_write(const uint8_t *data, uint32_t len);
/* Removes the file (also what a factory reset does). */
void watchface_store_erase(void);

#endif /* G1_SERVICES_STORAGE_WATCHFACE_STORE_H_ */
