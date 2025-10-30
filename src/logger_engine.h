#ifndef DATTODB_LOGGER_ENGINE_H
#define DATTODB_LOGGER_ENGINE_H

#include <linux/bio.h>
#include <linux/spinlock.h>
#include <linux/atomic.h>

// --- Data Plane function, called by tracer.c ---
void logger_log_write(struct bio *bio);

// --- Control Plane functions, called by module_control.c ---
int logger_init(void);
void logger_exit(void);

// --- Shared Data Structures ---
#define METADATA_AREA_SIZE 64
#define LOG_BUFFER_SIZE (16 * 1024 * 1024)

// IOCTL Definitions
#define IOCTL_MAGIC 'k'
#define IOCTL_SETUP_BUFFER _IO(IOCTL_MAGIC, 1)
#define IOCTL_TEARDOWN_BUFFER _IO(IOCTL_MAGIC, 2)

struct log_entry_header {
	u64 seq_no;
	u64 timestamp_ns;
	sector_t block_offset;
	u32 data_len;
	u32 data_checksum;
} __attribute__((packed));

#endif // DATTODB_LOGGER_ENGINE_H

