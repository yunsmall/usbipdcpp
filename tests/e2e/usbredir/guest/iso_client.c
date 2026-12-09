// QEMU usb-redir 等时 e2e 的 guest 侧客户端（静态链接，可在 Alpine live 里跑）。
//
// 直接用 usbfs ioctl 驱动 ISO IN/OUT：不依赖 udev/libusb，Alpine 里无需装任何包。
// 流程：找到 1209:0001 设备 → claim 接口 0 → 8 个单包 ISO IN URB（校验内容）
// → 16 个单包 ISO OUT URB（写入带序号的模式）→ 厂商请求 0xF1 读回设备统计，
// 确认 OUT 包确实到达。成功时打印 QEMU_ISO_E2E_OK。
#include <errno.h>
#include <fcntl.h>
#include <linux/usbdevice_fs.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <time.h>
#include <unistd.h>

#define VENDOR_ID 0x1209
#define PRODUCT_ID 0x0001
#define EP_IN 0x81
#define EP_OUT 0x02
#define BULK_IN 0x82
#define BULK_OUT 0x03
#define INT_IN 0x84
#define PACKET_SIZE 64
#define VENDOR_GET_OUT_STATS 0xF1

static const uint32_t packet_magic = 0x5a5a5a5a;

static void fill_packet(uint8_t *data, uint32_t length, uint32_t index) {
    uint32_t i;
    for (i = 0; i < length; ++i) {
        data[i] = (uint8_t) (index * 31 + i);
    }
    if (length >= 8) {
        uint32_t seq = index;
        uint32_t check = index ^ packet_magic;
        memcpy(data, &seq, sizeof(seq));
        memcpy(data + 4, &check, sizeof(check));
    }
}

static int packet_valid(const uint8_t *data, uint32_t length) {
    uint32_t seq, check, i;
    if (length < 8) {
        return 0;
    }
    memcpy(&seq, data, sizeof(seq));
    memcpy(&check, data + 4, sizeof(check));
    if (check != (seq ^ packet_magic)) {
        return 0;
    }
    for (i = 8; i < length; ++i) {
        if (data[i] != (uint8_t) (seq * 31 + i)) {
            return 0;
        }
    }
    return 1;
}

static long long now_ms(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (long long) ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}

static int control(int fd, uint8_t request_type, uint8_t request, uint16_t value,
                   uint16_t index, void *data, uint16_t length) {
    struct usbdevfs_ctrltransfer ctrl;
    memset(&ctrl, 0, sizeof(ctrl));
    ctrl.bRequestType = request_type;
    ctrl.bRequest = request;
    ctrl.wValue = value;
    ctrl.wIndex = index;
    ctrl.wLength = length;
    ctrl.timeout = 2000;
    ctrl.data = data;
    return ioctl(fd, USBDEVFS_CONTROL, &ctrl);
}

static int read_device_descriptor(int fd, uint8_t *data, int length) {
    return control(fd, 0x80, 0x06, 0x0100, 0, data, (uint16_t) length);
}

/* 扫描 /dev/bus/usb 找到目标设备，等枚举完成最多 10 秒 */
static int find_device(void) {
    const long long deadline = now_ms() + 10000;
    for (;;) {
        int bus, dev;
        for (bus = 1; bus <= 255; ++bus) {
            for (dev = 1; dev <= 255; ++dev) {
                char path[64];
                uint8_t desc[18];
                int fd;
                snprintf(path, sizeof(path), "/dev/bus/usb/%03d/%03d", bus, dev);
                fd = open(path, O_RDWR);
                if (fd < 0) {
                    continue;
                }
                if (read_device_descriptor(fd, desc, sizeof(desc)) == (int) sizeof(desc) &&
                    desc[8] == (VENDOR_ID & 0xFF) && desc[9] == (VENDOR_ID >> 8) &&
                    desc[10] == (PRODUCT_ID & 0xFF) && desc[11] == (PRODUCT_ID >> 8)) {
                    fprintf(stderr, "found device at %s\n", path);
                    return fd;
                }
                close(fd);
            }
        }
        if (now_ms() >= deadline) {
            fprintf(stderr, "device %04x:%04x not found in /dev/bus/usb\n", VENDOR_ID, PRODUCT_ID);
            return -1;
        }
        usleep(200000);
    }
}

/* 提交并回收一个 number_of_packets 包的 ISO URB；packets[i].data 指向每个包的缓冲 */
/* 提交并回收一个 number_of_packets 包的 ISO URB；成功时把首包实际长度写入
 * first_actual_length（等时流刚启动时主机侧缓冲还没填满，可能出现 0 字节
 * 的成功包，按协议属于 underrun，调用方自行跳过） */
static int run_iso_urb(int fd, uint8_t endpoint, int number_of_packets, uint8_t *buffer,
                       int *first_actual_length) {
    struct usbdevfs_urb *urb;
    const size_t size = sizeof(struct usbdevfs_urb) +
                        (size_t) number_of_packets * sizeof(struct usbdevfs_iso_packet_desc);
    const long long deadline = now_ms() + 5000;
    int i, rc = -1;

    urb = (struct usbdevfs_urb *) calloc(1, size);
    if (urb == NULL) {
        fprintf(stderr, "out of memory\n");
        return -1;
    }
    urb->type = USBDEVFS_URB_TYPE_ISO;
    urb->endpoint = endpoint;
    urb->flags = USBDEVFS_URB_ISO_ASAP;
    urb->buffer = buffer;
    urb->buffer_length = number_of_packets * PACKET_SIZE;
    urb->number_of_packets = number_of_packets;
    for (i = 0; i < number_of_packets; ++i) {
        urb->iso_frame_desc[i].length = PACKET_SIZE;
    }

    if (ioctl(fd, USBDEVFS_SUBMITURB, urb) < 0) {
        fprintf(stderr, "SUBMITURB ep %02x failed: %s\n", endpoint, strerror(errno));
        free(urb);
        return -1;
    }

    for (;;) {
        void *reaped = NULL;
        if (ioctl(fd, USBDEVFS_REAPURBNDELAY, &reaped) == 0) {
            if (reaped != urb) {
                fprintf(stderr, "reaped unexpected urb\n");
                free(urb);
                return -1;
            }
            break;
        }
        if (errno != EAGAIN) {
            fprintf(stderr, "REAPURBNDELAY failed: %s\n", strerror(errno));
            free(urb);
            return -1;
        }
        if (now_ms() > deadline) {
            fprintf(stderr, "iso urb ep %02x timed out\n", endpoint);
            free(urb);
            return -1;
        }
        usleep(2000);
    }

    if (urb->status != 0) {
        fprintf(stderr, "iso urb ep %02x status %d error_count %d\n", endpoint,
                urb->status, urb->error_count);
        free(urb);
        return -1;
    }
    for (i = 0; i < number_of_packets; ++i) {
        if (urb->iso_frame_desc[i].status != 0) {
            fprintf(stderr, "iso frame %d ep %02x status %d\n", i, endpoint,
                    urb->iso_frame_desc[i].status);
            free(urb);
            return -1;
        }
    }
    if (first_actual_length != NULL) {
        *first_actual_length = (int) urb->iso_frame_desc[0].actual_length;
    }
    rc = 0;
    free(urb);
    return rc;
}

/* 提交/回收一个普通（bulk/interrupt）URB，返回实际传输长度 */
static int run_data_urb(int fd, uint8_t type, uint8_t endpoint, uint8_t *buffer, int length,
                        int *actual_length) {
    struct usbdevfs_urb *urb;
    const long long deadline = now_ms() + 5000;
    int rc = -1;

    urb = (struct usbdevfs_urb *) calloc(1, sizeof(*urb));
    if (urb == NULL) {
        return -1;
    }
    urb->type = type;
    urb->endpoint = endpoint;
    urb->buffer = buffer;
    urb->buffer_length = length;

    if (ioctl(fd, USBDEVFS_SUBMITURB, urb) < 0) {
        fprintf(stderr, "SUBMITURB ep %02x failed: %s\n", endpoint, strerror(errno));
        free(urb);
        return -1;
    }
    for (;;) {
        void *reaped = NULL;
        if (ioctl(fd, USBDEVFS_REAPURBNDELAY, &reaped) == 0) {
            if (reaped == urb) {
                break;
            }
            fprintf(stderr, "reaped unexpected urb on ep %02x\n", endpoint);
            free(urb);
            return -1;
        }
        if (errno != EAGAIN) {
            fprintf(stderr, "REAPURBNDELAY ep %02x failed: %s\n", endpoint, strerror(errno));
            free(urb);
            return -1;
        }
        if (now_ms() > deadline) {
            fprintf(stderr, "urb ep %02x timed out\n", endpoint);
            free(urb);
            return -1;
        }
        usleep(2000);
    }
    if (urb->status != 0) {
        fprintf(stderr, "urb ep %02x status %d\n", endpoint, urb->status);
        free(urb);
        return -1;
    }
    if (actual_length != NULL) {
        *actual_length = (int) urb->actual_length;
    }
    rc = 0;
    free(urb);
    return rc;
}

static int read_out_stats(int fd, uint32_t *packets, uint32_t *errors) {
    uint8_t stats[8];
    if (control(fd, 0xC1, VENDOR_GET_OUT_STATS, 0, 0, stats, sizeof(stats)) !=
        (int) sizeof(stats)) {
        fprintf(stderr, "GET_OUT_STATS failed: %s\n", strerror(errno));
        return -1;
    }
    memcpy(packets, stats, sizeof(*packets));
    memcpy(errors, stats + 4, sizeof(*errors));
    return 0;
}

int main(void) {
    int fd, interface_number, i;
    uint32_t last_seq = 0;
    int have_last = 0;
    uint32_t iso_out_packets = 0, iso_out_errors = 0;

    fd = find_device();
    if (fd < 0) {
        return 1;
    }
    for (interface_number = 0; interface_number <= 2; ++interface_number) {
        if (ioctl(fd, USBDEVFS_CLAIMINTERFACE, &interface_number) < 0) {
            fprintf(stderr, "CLAIMINTERFACE %d failed: %s\n", interface_number, strerror(errno));
            close(fd);
            return 1;
        }
    }

    /* ISO IN：每次一个包。流刚启动时主机侧缓冲未填满会回 0 字节成功包
     * （等时 underrun），跳过它们，直到收到 8 个有效包 */
    {
        int got = 0;
        const long long deadline = now_ms() + 5000;
        while (got < 8 && now_ms() < deadline) {
            uint8_t buffer[PACKET_SIZE];
            int actual = 0;
            uint32_t seq;
            memset(buffer, 0xee, sizeof(buffer));
            if (run_iso_urb(fd, EP_IN, 1, buffer, &actual) < 0) {
                close(fd);
                return 1;
            }
            if (actual == 0) {
                usleep(1000);
                continue;
            }
            if (actual != PACKET_SIZE || !packet_valid(buffer, PACKET_SIZE)) {
                int k;
                fprintf(stderr, "iso in packet invalid (actual=%d):", actual);
                for (k = 0; k < PACKET_SIZE && k < 16; ++k) {
                    fprintf(stderr, " %02x", buffer[k]);
                }
                fprintf(stderr, "\n");
                close(fd);
                return 1;
            }
            memcpy(&seq, buffer, sizeof(seq));
            if (have_last && seq <= last_seq) {
                fprintf(stderr, "iso in seq not increasing: %u after %u\n", seq, last_seq);
                close(fd);
                return 1;
            }
            last_seq = seq;
            have_last = 1;
            ++got;
        }
        if (got < 8) {
            fprintf(stderr, "only received %d iso in packets\n", got);
            close(fd);
            return 1;
        }
    }

    /* ISO OUT：16 个单包 URB；设备侧按 QEMU 的 pkts_per_urb 攒成 URB 后校验 */
    for (i = 0; i < 16; ++i) {
        uint8_t buffer[PACKET_SIZE];
        fill_packet(buffer, PACKET_SIZE, (uint32_t) i);
        if (run_iso_urb(fd, EP_OUT, 1, buffer, NULL) < 0) {
            close(fd);
            return 1;
        }
    }

    /* 厂商请求读回设备侧 OUT 统计：QEMU 顺序处理，控制请求排在 OUT 包之后 */
    if (read_out_stats(fd, &iso_out_packets, &iso_out_errors) < 0) {
        close(fd);
        return 1;
    }
    fprintf(stderr, "device stats: out_packets=%u out_errors=%u\n", iso_out_packets,
            iso_out_errors);
    if (iso_out_errors != 0 || iso_out_packets < 10) {
        fprintf(stderr, "unexpected device stats\n");
        close(fd);
        return 1;
    }

    /* EP0：标准 GET_CONFIGURATION（QEMU 枚举时已配置为 1） */
    {
        uint8_t configuration = 0xff;
        if (control(fd, 0x80, 0x08, 0, 0, &configuration, 1) != 1 || configuration != 1) {
            fprintf(stderr, "GET_CONFIGURATION returned %u\n", configuration);
            close(fd);
            return 1;
        }
    }

    /* Bulk 回显：OUT 写入，IN 读回同一内容 */
    {
        const char message[] = "bulk-echo-over-usbredir";
        const int message_length = (int) sizeof(message) - 1;
        uint8_t reply[64];
        int actual = 0;
        if (run_data_urb(fd, USBDEVFS_URB_TYPE_BULK, BULK_OUT, (uint8_t *) message,
                         message_length, &actual) < 0 ||
            actual != message_length) {
            fprintf(stderr, "bulk out failed (actual=%d)\n", actual);
            close(fd);
            return 1;
        }
        memset(reply, 0, sizeof(reply));
        if (run_data_urb(fd, USBDEVFS_URB_TYPE_BULK, BULK_IN, reply, sizeof(reply), &actual) < 0 ||
            actual != message_length || memcmp(reply, message, (size_t) message_length) != 0) {
            fprintf(stderr, "bulk echo mismatch (actual=%d)\n", actual);
            close(fd);
            return 1;
        }
    }

    /* Interrupt IN：两次请求拿到的计数应严格递增 */
    {
        uint8_t buf[8];
        uint32_t first = 0, second = 0;
        int actual = 0;
        if (run_data_urb(fd, USBDEVFS_URB_TYPE_INTERRUPT, INT_IN, buf, sizeof(buf), &actual) < 0 ||
            actual != (int) sizeof(buf)) {
            fprintf(stderr, "interrupt in failed (actual=%d)\n", actual);
            close(fd);
            return 1;
        }
        memcpy(&first, buf, sizeof(first));
        if (run_data_urb(fd, USBDEVFS_URB_TYPE_INTERRUPT, INT_IN, buf, sizeof(buf), &actual) < 0 ||
            actual != (int) sizeof(buf)) {
            fprintf(stderr, "second interrupt in failed (actual=%d)\n", actual);
            close(fd);
            return 1;
        }
        memcpy(&second, buf, sizeof(second));
        if (second != first + 1) {
            fprintf(stderr, "interrupt counter did not advance: %u -> %u\n", first, second);
            close(fd);
            return 1;
        }
    }

    /* 多包 ISO OUT：验证 QEMU 会把多包 URB 逐包送到设备侧。
     * 设备按 QEMU 的 pkts_per_urb（FS interval 1 时为 10）攒 URB，之前已有
     * 6 个包在缓冲里，再补 4 个正好凑满一笔；统计增量应为 10（或至少 4），
     * 且不能有校验错误 */
    {
        uint8_t buffer[4 * PACKET_SIZE];
        uint32_t after_packets = 0, after_errors = 0;
        for (i = 0; i < 4; ++i) {
            fill_packet(buffer + i * PACKET_SIZE, PACKET_SIZE, (uint32_t) (100 + i));
        }
        if (run_iso_urb(fd, EP_OUT, 4, buffer, NULL) < 0 ||
            read_out_stats(fd, &after_packets, &after_errors) < 0) {
            close(fd);
            return 1;
        }
        {
            const uint32_t delta = after_packets - iso_out_packets;
            printf("MULTI_ISO_OUT_DELTA:%u:%u\n", delta, after_errors);
            fflush(stdout);
            if (delta < 4) {
                fprintf(stderr, "multi-packet iso out was not delivered (delta=%u)\n", delta);
                close(fd);
                return 1;
            }
        }
    }

    printf("QEMU_ISO_E2E_OK\n");
    fflush(stdout);
    close(fd);
    return 0;
}
