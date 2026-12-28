// FILE: user/apps/drv_test.c
// Tests of user-space drivers (docs/drivers.md).
//   drv_test service: vrngd, started by launchd, answers on /run/vrng.port, holds the device alone
//   drv_test device:  with no driver running, the node's registers, interrupts, and DMA memory

#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/mman.h>
#include <time.h>
#include <sys/wait.h>
#include <unistd.h>

#include "vos_drv.h"
#include "vos_port.h"

#define NODE "/dev/drv/virtio-rng0"

#define CHECK(c)                                                                \
    do {                                                                        \
        if (!(c)) {                                                             \
            printf("drv_test: FAIL %s:%d %s (errno %d)\n", __FILE__, __LINE__, #c, errno); \
            return 1;                                                           \
        }                                                                       \
    } while (0)

static int ask(int tx, uint32_t n, uint8_t *out, uint32_t *irqs)
{
    struct port_msg req = port_msg_init(1, &n, sizeof(n));
    struct port_msg rep = port_msg_init(0, out, 0);
    rep.capacity = 4096;
    if (port_call(tx, &req, &rep, 5000000000ULL) != 0) {
        return -1;
    }
    *irqs = rep.id;
    return (int)rep.size;
}

static int service(void)
{
    // launchd starts vrngd once /dev/drv/virtio-rng0 exists: wait for its port
    int tx = -1;
    for (int i = 0; i < 100 && tx < 0; i++) {
        tx = port_lookup("/run/vrng.port", PORT_CLOEXEC);
        if (tx < 0) {
            usleep(100000);
        }
    }
    CHECK(tx >= 0);
    static uint8_t a[4096], b[4096];
    uint32_t irqs1 = 0, irqs2 = 0;
    CHECK(ask(tx, 64, a, &irqs1) == 64);
    CHECK(ask(tx, 2048, b, &irqs2) == 2048);
    CHECK(memcmp(a, b, 64) != 0);
    int zeros = 0;
    for (int i = 0; i < 2048; i++) {
        zeros += b[i] == 0;
    }
    CHECK(zeros < 64); // About 8 expected from random bytes
    CHECK(irqs2 > irqs1 && irqs1 > 0);
    // vrngd holds the device: nobody else may open it
    errno = 0;
    CHECK(open(NODE, O_RDWR) < 0 && errno == EBUSY);
    printf("drv_test: vrngd gave 2112 bytes over %u interrupts\n", irqs2);
    printf("[TEST] drv_test service: PASS\n");
    return 0;
}

// launchctl stop|start vrngd
static void launchctl(const char *what)
{
    pid_t pid = fork();
    if (pid == 0) {
        execl("/usr/bin/launchctl", "launchctl", what, "vrngd", (char *)NULL);
        _exit(127);
    }
    int status;
    if (pid > 0) {
        waitpid(pid, &status, 0);
    }
}

static int device_checks(void);

static int device(void)
{
    launchctl("stop");
    int r = device_checks();
    launchctl("start");
    return r;
}

static int device_checks(void)
{
    int fd = -1;
    for (int i = 0; i < 50 && fd < 0; i++) { // vrngd may still be letting go of it
        fd = open(NODE, O_RDWR);
        if (fd < 0) {
            usleep(100000);
        }
    }
    CHECK(fd >= 0);
    struct udrv_info info;
    CHECK(ioctl(fd, UDRV_INFO, &info) == 0);
    CHECK(info.bus == UDRV_BUS_VIRTIO_MMIO && info.device_id == 4 && info.reg_size >= 0x100);
    CHECK(udrv_read32(fd, 0) == 0x74726976U && udrv_read32(fd, 8) == 4);
    // Out of range or misaligned register accesses fail
    struct udrv_reg bad = {info.reg_size, 4, 0};
    CHECK(ioctl(fd, UDRV_READ, &bad) < 0 && errno == EINVAL);
    struct udrv_reg odd = {2, 4, 0};
    CHECK(ioctl(fd, UDRV_READ, &odd) < 0 && errno == EINVAL);
    // An offset whose sum with the width wraps in 32 bits is out of range like any other
    struct udrv_reg wrap = {0xfffffffcU, 4, 0};
    CHECK(ioctl(fd, UDRV_READ, &wrap) < 0 && errno == EINVAL);
    CHECK(ioctl(fd, UDRV_WRITE, &wrap) < 0 && errno == EINVAL);
    // Every offset the node reports can be read: the device decodes that much
    for (uint32_t off = 0; off + 4 <= info.reg_size; off += 4) {
        struct udrv_reg r = {off, 4, 0};
        CHECK(ioctl(fd, UDRV_READ, &r) == 0);
    }
    // DMA memory: contiguous, mapped shared, and still the device's after the descriptor closes
    struct udrv_dma dma = {.size = 2 * info.page_size + 1};
    CHECK(ioctl(fd, UDRV_DMA, &dma) == 0 && dma.fd >= 0 && dma.phys != 0 && dma.phys % info.page_size == 0);
    uint8_t *p = mmap(NULL, 3 * info.page_size, PROT_READ | PROT_WRITE, MAP_SHARED, dma.fd, 0);
    CHECK(p != MAP_FAILED);
    CHECK(p[0] == 0 && p[3 * info.page_size - 1] == 0);
    memset(p, 0x5a, 3 * info.page_size);
    uint8_t *q = mmap(NULL, info.page_size, PROT_READ, MAP_SHARED, dma.fd, info.page_size);
    CHECK(q != MAP_FAILED && q[0] == 0x5a);
    close(dma.fd);
    CHECK(p[100] == 0x5a);
    struct udrv_dma huge = {.size = 64ULL << 20};
    CHECK(ioctl(fd, UDRV_DMA, &huge) < 0 && errno == EINVAL);
    // Interrupts as port messages need a send right
    struct udrv_irq none = {12345, 1};
    CHECK(ioctl(fd, UDRV_IRQ, &none) < 0 && errno == EBADF);
    int rx = port_create(0);
    int tx = port_send_right(rx, 0);
    struct udrv_irq irq = {tx, 7};
    CHECK(ioctl(fd, UDRV_IRQ, &irq) == 0);
    close(tx);
    // The kernel's post keeps a sender: the receiver does not see the port as abandoned
    uint64_t w[4];
    CHECK(port_recv_short(rx, PORT_NONBLOCK, w) < 0 && errno == EAGAIN);
    CHECK(ioctl(fd, UDRV_IRQ, &(struct udrv_irq){-1, 0}) == 0);
    errno = 0;
    CHECK(port_recv_short(rx, PORT_NONBLOCK, w) < 0 && errno == EPIPE);
    close(rx);
    // One driver at a time; closing lets the next one in
    CHECK(open(NODE, O_RDWR) < 0 && errno == EBUSY);
    munmap(q, info.page_size);
    munmap(p, 3 * info.page_size);
    close(fd);
    fd = open(NODE, O_RDWR);
    CHECK(fd >= 0);
    close(fd);
    printf("[TEST] drv_test device: PASS (info, registers, DMA, interrupts, exclusive)\n");
    return 0;
}

int main(int argc, char **argv)
{
    if (argc > 1 && strcmp(argv[1], "service") == 0) {
        return service();
    }
    if (argc > 1 && strcmp(argv[1], "device") == 0) {
        return device();
    }
    fprintf(stderr, "usage: drv_test service|device\n");
    return 2;
}
