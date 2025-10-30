#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <fcntl.h>
#include <unistd.h>
#include <sys/ioctl.h>
#include <errno.h>

// These definitions MUST be copied from the dattobd source (dattobd.h)
// to ensure they match the kernel module.
#define DATTOBD_IOCTL_BASE 'd'
#define PATH_MAX 4096

struct dattobd_create_snap_device {
	char bdev[PATH_MAX];
	char cow[PATH_MAX];
	unsigned long long falloc_size;
	unsigned long long cache_size;
	unsigned int minor;
};

// This is our new custom IOCTL command
#define IOCTL_SETUP_PASSTHROUGH _IOWR(DATTOBD_IOCTL_BASE, 11, struct dattobd_create_snap_device)

// The original dattobd control device
#define DATTODB_CTL_DEVICE "/dev/datto-ctl"

void usage(const char *prog_name) {
    fprintf(stderr, "Usage: %s <block_device> <minor>\n", prog_name);
    fprintf(stderr, "Example: sudo %s /dev/sdb1 0\n", prog_name);
}

int main(int argc, char **argv) {
    int fd;
    int ret;
    struct dattobd_create_snap_device ds;

    if (argc != 3) {
        usage(argv[0]);
        return EXIT_FAILURE;
    }

    const char *block_device = argv[1];
    unsigned int minor = atoi(argv[2]);

    printf("Attempting to attach passthrough logger to %s on minor %u...\n", block_device, minor);

    // Open the main dattobd control device
    fd = open(DATTODB_CTL_DEVICE, O_RDWR);
    if (fd < 0) {
        fprintf(stderr, "Failed to open control device '%s': %s\n", DATTODB_CTL_DEVICE, strerror(errno));
        fprintf(stderr, "Is the dattobd.ko module loaded?\n");
        return EXIT_FAILURE;
    }

    // Prepare the structure for the IOCTL call
    memset(&ds, 0, sizeof(ds));
    ds.minor = minor;
    strncpy(ds.bdev, block_device, sizeof(ds.bdev) - 1);
    // The cow_file path is not used by this IOCTL, but we provide an empty string.

    // Send the command to the kernel module
    ret = ioctl(fd, IOCTL_SETUP_PASSTHROUGH, &ds);
    if (ret < 0) {
        perror("IOCTL_SETUP_PASSTHROUGH failed");
        close(fd);
        return EXIT_FAILURE;
    }

    printf("Successfully attached logger. New device should be available at /dev/dattobd%u (though it is not used for logging).\n", minor);
    printf("Interception on %s is now live.\n", block_device);

    close(fd);
    return EXIT_SUCCESS;
}
