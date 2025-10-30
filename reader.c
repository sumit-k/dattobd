#include <stdio.h>
#include <stdlib.h>
#include <stdint.h>
#include <fcntl.h>
#include <sys/mman.h>
#include <unistd.h>
#include <string.h>
#include <errno.h>

#define BUFFER_SIZE (16 * 1024 * 1024)
#define METADATA_AREA_SIZE 64

// Header for each log entry.
// This MUST exactly match the kernel module's struct definition.
// The 'packed' attribute prevents the compiler from adding padding.
struct log_entry_header {
    uint64_t seq_no;
    uint64_t timestamp_ns;
    uint64_t block_offset; // sector_t is u64 on 64-bit systems
    uint32_t data_len;
    uint32_t data_checksum;
} __attribute__((packed));

// A standard, table-based implementation for CRC32C (Castagnoli).
// This is efficient and commonly used.
static uint32_t crc32c_table[256];

void build_crc32c_table(void) {
    for (uint32_t i = 0; i < 256; i++) {
        uint32_t ch = i;
        uint32_t crc = 0;
        for (uint32_t j = 0; j < 8; j++) {
            if ((ch ^ crc) & 1) {
                crc = (crc >> 1) ^ 0x82F63B78;
            } else {
                crc = crc >> 1;
            }
            ch = ch >> 1;
        }
        crc32c_table[i] = crc;
    }
}

uint32_t crc32c(uint32_t crc, const void *buf, size_t len) {
    const uint8_t *p = buf;
    crc = ~crc;
    while (len--) {
        crc = crc32c_table[(crc ^ *p++) & 0xFF] ^ (crc >> 8);
    }
    return ~crc;
}

int main(int argc, char **argv) {
    int fd;
    char *mapped_buffer;
    uint64_t local_read_offset = METADATA_AREA_SIZE;
    const char *device_path;

    // --- Argument Parsing ---
    if (argc != 2) {
        fprintf(stderr, "Usage: %s <device_path>\n", argv[0]);
        fprintf(stderr, "Example: sudo %s /dev/io_logger_ctl\n", argv[0]);
        return EXIT_FAILURE;
    }
    device_path = argv[1];

    build_crc32c_table();

    printf("--- Userspace I/O Verifier ---\n");
    printf("Attempting to open: %s\n", device_path);

    // --- Open the control device ---
    fd = open(device_path, O_RDONLY);
    if (fd < 0) {
        fprintf(stderr, "Failed to open device. Is the kernel module loaded?, error: %s (errno: %d)\n",
                strerror(errno), errno);
        return EXIT_FAILURE;
    }

    // --- Memory-map the shared buffer ---
    mapped_buffer = mmap(NULL, BUFFER_SIZE, PROT_READ, MAP_SHARED, fd, 0);
    if (mapped_buffer == MAP_FAILED) {
        fprintf(stderr, "mmap failed, error: %s (errno: %d)\n",
                strerror(errno), errno);
        perror("Failed to mmap shared buffer");
        close(fd);
        return EXIT_FAILURE;
    }

    printf("Successfully mapped shared buffer. Watching for new entries...\n");

    // --- Main processing loop ---
    while (1) {
        // Read the commit offset VOLATILELY to ensure we get the latest value
        // from kernel memory and not a cached register value.
        uint64_t remote_commit_offset = *(volatile uint64_t *)mapped_buffer;

        // If we've caught up, wait a bit to avoid burning CPU.
        if (local_read_offset == remote_commit_offset) {
            usleep(100000); // Sleep for 100ms
            continue;
        }

        // Handle the case where the kernel's buffer has wrapped around.
        if (local_read_offset > remote_commit_offset) {
             printf("\n--- Remote buffer wrapped. Resetting local offset. ---\n\n");
             local_read_offset = METADATA_AREA_SIZE;
        }

        // Process all available contiguous log entries.
        while (local_read_offset < remote_commit_offset) {
            // Sanity check: can we at least read a full header?
            if (local_read_offset + sizeof(struct log_entry_header) > remote_commit_offset) {
                break; // Not enough data for a full header, wait for more.
            }

            struct log_entry_header header;
            memcpy(&header, mapped_buffer + local_read_offset, sizeof(header));

            // Sanity check: is the full data payload available?
            if (local_read_offset + sizeof(header) + header.data_len > remote_commit_offset) {
                break; // Partial data, wait for the full write to be committed.
            }

            // We have a full, valid entry. Let's process it.
            const char* data_ptr = mapped_buffer + local_read_offset + sizeof(header);

            // Re-compute the checksum to verify data integrity.
            uint32_t computed_checksum = crc32c(0, data_ptr, header.data_len);

            // Print the results.
            printf("Seq: %-8lu | Offset: %-10lu | Len: %-7u | ",
                   (unsigned long)header.seq_no,
                   (unsigned long)header.block_offset,
                   header.data_len);

            if (computed_checksum == header.data_checksum) {
                printf("Checksum: OK\n");
            } else {
                // ***************************************************************
                // ** THE FIX IS HERE (missing '%' added)                     **
                // ***************************************************************
                printf("Checksum: FAILED! (Got: 0x%08x, Expected: 0x%08x)\n",
                       computed_checksum, header.data_checksum);
            }

            // Advance our local offset to the next entry.
            local_read_offset += sizeof(header) + header.data_len;
        }
    }

    // --- Cleanup ---
    munmap(mapped_buffer, BUFFER_SIZE);
    close(fd);
    return EXIT_SUCCESS;
}


