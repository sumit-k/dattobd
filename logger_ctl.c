#include <stdio.h>
#include <stdlib.h>
#include <fcntl.h>
#include <sys/ioctl.h>
#include <unistd.h>
#include <string.h>

//#define CTL_DEVICE_PATH "/dev/io_logger_ctl"
#define CTL_DEVICE_PATH "/dev/dattobd_log_ctl"

// IOCTL Definitions (must match kernel module)
#define IOCTL_MAGIC 'k'
#define IOCTL_SETUP_BUFFER _IO(IOCTL_MAGIC, 1)
#define IOCTL_TEARDOWN_BUFFER _IO(IOCTL_MAGIC, 2)

int main(int argc, char **argv) {
    int fd;

    if (argc != 2) {
        fprintf(stderr, "Usage: %s <setup|teardown>\n", argv[0]);
        return EXIT_FAILURE;
    }

    fd = open(CTL_DEVICE_PATH, O_RDWR);
    if (fd < 0) {
        perror("Failed to open control device");
        return EXIT_FAILURE;
    }

    if (strcmp(argv[1], "setup") == 0) {
        printf("Sending IOCTL_SETUP_BUFFER...\n");
        if (ioctl(fd, IOCTL_SETUP_BUFFER, NULL) < 0) {
            perror("IOCTL_SETUP_BUFFER failed");
            close(fd);
            return EXIT_FAILURE;
        }
        printf("Setup successful.\n");
    } else if (strcmp(argv[1], "teardown") == 0) {
        printf("Sending IOCTL_TEARDOWN_BUFFER...\n");
        if (ioctl(fd, IOCTL_TEARDOWN_BUFFER, NULL) < 0) {
            perror("IOCTL_TEARDOWN_BUFFER failed");
            close(fd);
            return EXIT_FAILURE;
        }
        printf("Teardown successful.\n");
    } else {
        fprintf(stderr, "Unknown command: %s\n", argv[1]);
        close(fd);
        return EXIT_FAILURE;
    }

    close(fd);
    return EXIT_SUCCESS;
}

