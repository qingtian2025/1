// test_fpga.c
#include <stdio.h>
#include <fcntl.h>
#include <unistd.h>
#include <sys/ioctl.h>
#include <string.h>

int main() {
    int fd = open("/dev/fpga_pcie", O_RDWR);
    if (fd < 0) {
        perror("open");
        return 1;
    }
    char buf[256] = "Hello FPGA!";
    write(fd, buf, strlen(buf) + 1);
    lseek(fd, 0, SEEK_SET);
    char rbuf[256] = {0};
    read(fd, rbuf, sizeof(rbuf));
    printf("Read: %s\n", rbuf);
    ioctl(fd, 0, 0);
    close(fd);
    return 0;
}