/*
 * Phone protocol: what the export engines (svc_file_export.c, svc_ota.c) and the
 * logger service (svc_logger.c) share.
 */
#ifndef G2_EFS_EXPORT_H_
#define G2_EFS_EXPORT_H_

#include <stdint.h>
#include <stddef.h>

/*
 * CRC-32C as the file and update engines carry it: polynomial 0x1edc6f41, MSB
 * first, initial value 0, no final xor ("123456789" -> 0xc052a8c8). `crc` is the
 * value so far (0 to start).
 */
uint32_t efs_crc32c(uint32_t crc, const void *data, size_t len);

/*
 * The glasses have no file system: a file is written out whole each time it is
 * read. The writer counts its size and CRC-32C and keeps only the bytes of the
 * window [off, off + cap) in dst.
 */
struct efs_out {
	uint8_t *dst;
	uint32_t off;
	uint32_t cap;
	uint32_t pos; /* size so far */
	uint32_t crc; /* CRC-32C so far */
};

void efs_out_put(struct efs_out *o, const void *data, size_t len);

/* svc_logger.c: the logger's one file, the tail of the console log */
#define LOGGER_FILE_PATH "/log/compress_log_0.bin"
void logger_file_write(struct efs_out *o);

/* An application started on the glasses (svc_app_sync.c, BLE work thread): a running export
 * (svc_file_export.c) and the live log (svc_logger.c) end, as on a G2. */
void efs_export_local_cancel(void);
void logger_live_cancel(void);

#endif /* G2_EFS_EXPORT_H_ */
