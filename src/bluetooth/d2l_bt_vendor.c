/*
 * libbt_vendor.z.so for HarmonyOS on the Galaxy S8+ (dream2lte, mainline kernel).
 *
 * The OpenHarmony Bluetooth HCI service (blue_host) loads this library, asks it to power the controller on and to
 * hand over a file descriptor that carries the H4 byte stream (packet type byte + HCI packet).
 *
 * On mainline the BCM4361 on UART1 belongs to the kernel: hci_bcm (serdev) powers it through its GPIOs, and btbcm
 * loads the patch file (brcm/BCM4347B0.hcd, from /vendor/firmware) when hci0 is registered. The controller is
 * reached through an HCI "user channel" socket on hci0, which gives raw HCI packets with their type byte while the
 * kernel's own Bluetooth stack stays out of the way (as Android's btlinux HAL does). A user channel socket keeps
 * packet boundaries (one read = one packet), while the HarmonyOS stack reads the UART as a byte stream, so a
 * thread bridges it to one end of a stream socketpair:
 *
 *   controller -> host: every packet read from the user channel is written to the stream as it is
 *   host -> controller: the stream is cut into packets by their H4 headers, each one is one write to the socket
 *
 * The user channel needs CAP_NET_ADMIN in blue_host (patch 35-bluetooth adds it).
 *
 * The chip starts with a placeholder address (hci_bcm marks hci0 unconfigured): the phone's own address is read
 * from /dev/hmos/bt_addr (copied from EFS by hmos-preinit) and written with the Broadcom Write_BD_ADDR command
 * before the stack takes over.
 */
#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <pthread.h>
#include <stdarg.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>

/* ------------------------------------------------------------ OHOS ABI */
typedef enum { HCI_CMD, HCI_EVT, HCI_ACL_OUT, HCI_ACL_IN, HCI_MAX_CHANNEL } hci_channels_t;
typedef enum { BTC_OP_RESULT_SUCCESS, BTC_OP_RESULT_FAIL } BtOpResultT;
typedef enum {
    BT_OP_POWER_ON, BT_OP_POWER_OFF, BT_OP_HCI_CHANNEL_OPEN, BT_OP_HCI_CHANNEL_CLOSE, BT_OP_INIT,
    BT_OP_GET_LPM_TIMER, BT_OP_LPM_ENABLE, BT_OP_LPM_DISABLE, BT_OP_WAKEUP_LOCK, BT_OP_WAKEUP_UNLOCK,
    BT_OP_EVENT_CALLBACK
} BtOpcodeT;
typedef void (*InitCallback)(BtOpResultT result);
typedef struct {
    size_t size;
    InitCallback initCb;
    void *(*alloc)(int size);
    void (*dealloc)(void *buf);
    size_t (*xmitCb)(uint16_t opcode, void *pBuf);
} BtVendorCallbacksT;
typedef struct {
    size_t size;
    int (*init)(const BtVendorCallbacksT *pCb, unsigned char *localBdaddr);
    int (*op)(BtOpcodeT opcode, void *param);
    void (*close)(void);
} BtVendorInterfaceT;

/* ------------------------------------------------------ Linux HCI ABI */
#ifndef AF_BLUETOOTH
#define AF_BLUETOOTH 31
#endif
#define BTPROTO_HCI 1
#define HCI_CHANNEL_USER 1
#define HCIDEVDOWN _IOW('H', 202, int)
struct sockaddr_hci {
    sa_family_t hci_family;
    unsigned short hci_dev;
    unsigned short hci_channel;
};

#define H4_CMD 0x01
#define H4_ACL 0x02
#define H4_SCO 0x03
#define H4_EVT 0x04
#define H4_ISO 0x05
#define HCI_MAX_PACKET 4096
#define BCM_WRITE_BD_ADDR 0xfc01
#define HCI_RESET 0x0c03

static const BtVendorCallbacksT *g_cb;
static unsigned char g_bdaddr[6];
static int g_hci = -1;         /* user channel socket */
static int g_host = -1;        /* stream end handed to the stack */
static int g_bridge = -1;      /* stream end used by the bridge thread */
static int g_stop[2] = {-1, -1};
static pthread_t g_thread;
static int g_running;

/* --------------------------------------------------------------- log */
typedef int (*LogFn)(int, int, unsigned int, const char *, const char *, ...);
static void LOG(const char *fmt, ...)
{
    static LogFn fn = (LogFn)-1;
    char buf[300];
    va_list ap;
    if (fn == (LogFn)-1) {
        void *h = dlopen("libhilog.so", RTLD_NOW);
        fn = h ? (LogFn)dlsym(h, "HiLogPrint") : NULL;
    }
    va_start(ap, fmt);
    vsnprintf(buf, sizeof(buf), fmt, ap);
    va_end(ap);
    if (fn)
        fn(3, 4, 0xD000105, "D2L_BT", "%{public}s", buf);
    int k = open("/dev/kmsg", O_WRONLY | O_CLOEXEC);
    if (k >= 0) {
        char line[340];
        int n = snprintf(line, sizeof(line), "<6>d2l-bt: %s\n", buf);
        if (write(k, line, n) < 0) {
        }
        close(k);
    }
}

static int write_all(int fd, const uint8_t *p, size_t n)
{
    while (n) {
        ssize_t w = write(fd, p, n);
        if (w < 0) {
            if (errno == EINTR || errno == EAGAIN)
                continue;
            return -1;
        }
        p += w;
        n -= (size_t)w;
    }
    return 0;
}

/* --------------------------------------------- setup commands (before the stack) */
/* send one command on the user channel and wait for its Command Complete */
static int hci_cmd_sync(uint16_t opcode, const uint8_t *param, uint8_t plen)
{
    uint8_t pkt[4 + 255];
    pkt[0] = H4_CMD;
    pkt[1] = opcode & 0xff;
    pkt[2] = opcode >> 8;
    pkt[3] = plen;
    if (plen)
        memcpy(pkt + 4, param, plen);
    if (write(g_hci, pkt, 4 + plen) != 4 + plen)
        return -1;
    for (int tries = 0; tries < 20; tries++) {
        struct pollfd pf = {g_hci, POLLIN, 0};
        if (poll(&pf, 1, 200) <= 0)
            continue;
        uint8_t ev[HCI_MAX_PACKET];
        ssize_t n = read(g_hci, ev, sizeof(ev));
        /* Command Complete: 04 0e len ncmd opcode(2) status */
        if (n >= 7 && ev[0] == H4_EVT && ev[1] == 0x0e && (ev[4] | (ev[5] << 8)) == opcode)
            return ev[6];
        /* Command Status: 04 0f len status ncmd opcode(2) */
        if (n >= 7 && ev[0] == H4_EVT && ev[1] == 0x0f && (ev[5] | (ev[6] << 8)) == opcode)
            return ev[3];
    }
    return -1;
}

static int parse_bdaddr(const char *s, unsigned char out[6])
{
    unsigned v[6];
    if (sscanf(s, "%x:%x:%x:%x:%x:%x", &v[0], &v[1], &v[2], &v[3], &v[4], &v[5]) != 6 &&
        sscanf(s, "%2x%2x%2x%2x%2x%2x", &v[0], &v[1], &v[2], &v[3], &v[4], &v[5]) != 6)
        return -1;
    for (int i = 0; i < 6; i++)
        out[i] = (unsigned char)v[i];
    return 0;
}

static void set_bdaddr(void)
{
    unsigned char a[6] = {0};
    char buf[64] = {0};
    /* written at boot by d2l_modules.sh / hmos-preinit from EFS: the stack may get here first */
    int fd = -1;
    for (int i = 0; i < 50 && (fd = open("/dev/hmos/bt_addr", O_RDONLY | O_CLOEXEC)) < 0; i++)
        usleep(200000);
    if (fd < 0)
        LOG("/dev/hmos/bt_addr: %s", strerror(errno));
    if (fd >= 0) {
        if (read(fd, buf, sizeof(buf) - 1) < 0)
            buf[0] = 0;
        close(fd);
    }
    if (!buf[0] || parse_bdaddr(buf, a) < 0) {
        int zero = 1;
        for (int i = 0; i < 6; i++)
            if (g_bdaddr[i])
                zero = 0;
        if (zero) {
            LOG("no Bluetooth address (no /dev/hmos/bt_addr): the chip keeps its placeholder one");
            return;
        }
        memcpy(a, g_bdaddr, 6);
    }
    uint8_t p[6];
    for (int i = 0; i < 6; i++)
        p[i] = a[5 - i]; /* HCI is little endian */
    int st = hci_cmd_sync(BCM_WRITE_BD_ADDR, p, 6);
    LOG("address %02X:%02X:%02X:xx:xx:xx -> status %d", a[0], a[1], a[2], st);
}

/* ------------------------------------------------------------- bridge */
static void *bridge(void *arg)
{
    (void)arg;
    uint8_t in[HCI_MAX_PACKET];   /* controller -> host */
    uint8_t out[HCI_MAX_PACKET];  /* host -> controller, one H4 packet being assembled */
    size_t have = 0;
    while (g_running) {
        struct pollfd pf[3] = {{g_hci, POLLIN, 0}, {g_bridge, POLLIN, 0}, {g_stop[0], POLLIN, 0}};
        if (poll(pf, 3, -1) < 0) {
            if (errno == EINTR)
                continue;
            break;
        }
        if (pf[2].revents)
            break;
        if (pf[0].revents & (POLLERR | POLLHUP)) {
            LOG("user channel closed (%x)", pf[0].revents);
            break;
        }
        if (pf[0].revents & POLLIN) {
            ssize_t n = read(g_hci, in, sizeof(in));
            if (n > 0 && write_all(g_bridge, in, (size_t)n) < 0)
                break;
        }
        if (pf[1].revents & (POLLERR | POLLHUP))
            break;
        if (pf[1].revents & POLLIN) {
            ssize_t n = read(g_bridge, out + have, sizeof(out) - have);
            if (n <= 0)
                break;
            have += (size_t)n;
            /* cut complete packets */
            for (;;) {
                size_t hdr, len;
                if (have < 1)
                    break;
                switch (out[0]) {
                    case H4_CMD: hdr = 4; break;
                    case H4_ACL: hdr = 5; break;
                    case H4_SCO: hdr = 4; break;
                    case H4_ISO: hdr = 5; break;
                    default:
                        LOG("bad H4 type %02x from the stack, dropping %zu bytes", out[0], have);
                        have = 0;
                        continue;
                }
                if (have < hdr)
                    break;
                if (out[0] == H4_CMD || out[0] == H4_SCO)
                    len = hdr + out[3];
                else if (out[0] == H4_ACL)
                    len = hdr + (out[3] | (out[4] << 8));
                else
                    len = hdr + ((out[3] | (out[4] << 8)) & 0x3fff);
                if (len > sizeof(out)) {
                    LOG("oversized packet (%zu), resetting the stream", len);
                    have = 0;
                    break;
                }
                if (have < len)
                    break;
                if (write(g_hci, out, len) != (ssize_t)len)
                    LOG("write to hci0: %s", strerror(errno));
                memmove(out, out + len, have - len);
                have -= len;
            }
        }
    }
    LOG("bridge stopped");
    return NULL;
}

static void channel_close(void)
{
    if (g_running) {
        g_running = 0;
        if (g_stop[1] >= 0 && write(g_stop[1], "x", 1) < 0) {
        }
        pthread_join(g_thread, NULL);
    }
    if (g_hci >= 0)
        close(g_hci);
    if (g_bridge >= 0)
        close(g_bridge);
    if (g_host >= 0)
        close(g_host);
    if (g_stop[0] >= 0)
        close(g_stop[0]);
    if (g_stop[1] >= 0)
        close(g_stop[1]);
    g_hci = g_bridge = g_host = g_stop[0] = g_stop[1] = -1;
}

static int channel_open(int *fds)
{
    int ctl = socket(AF_BLUETOOTH, SOCK_RAW | SOCK_CLOEXEC, BTPROTO_HCI);
    if (ctl < 0) {
        LOG("no Bluetooth sockets: %s (bluetooth/hci_uart modules not loaded?)", strerror(errno));
        return -1;
    }
    ioctl(ctl, HCIDEVDOWN, 0); /* the user channel needs hci0 down */
    close(ctl);

    /* hci0 appears once hci_bcm probed and btbcm loaded the patch: wait for it a little */
    for (int i = 0; i < 50; i++) {
        g_hci = socket(AF_BLUETOOTH, SOCK_RAW | SOCK_CLOEXEC, BTPROTO_HCI);
        if (g_hci < 0)
            break;
        struct sockaddr_hci a = {AF_BLUETOOTH, 0, HCI_CHANNEL_USER};
        if (bind(g_hci, (struct sockaddr *)&a, sizeof(a)) == 0)
            break;
        int e = errno;
        close(g_hci);
        g_hci = -1;
        if (i == 0 || i == 49)
            LOG("bind hci0 user channel: %s", strerror(e));
        if (e == EPERM || e == EACCES)
            return -1;
        usleep(100000);
    }
    if (g_hci < 0)
        return -1;
    LOG("hci0 user channel open");

    /* a reset first (the chip may hold state from the kernel's setup), then the real address */
    int st = hci_cmd_sync(HCI_RESET, NULL, 0);
    if (st != 0)
        LOG("HCI reset -> %d", st);
    set_bdaddr();

    int sp[2];
    if (socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, sp) < 0 || pipe2(g_stop, O_CLOEXEC) < 0) {
        LOG("socketpair: %s", strerror(errno));
        channel_close();
        return -1;
    }
    g_host = sp[0];
    g_bridge = sp[1];
    g_running = 1;
    if (pthread_create(&g_thread, NULL, bridge, NULL) != 0) {
        g_running = 0;
        channel_close();
        return -1;
    }
    for (int i = 0; i < HCI_MAX_CHANNEL; i++)
        fds[i] = g_host;
    return 1;
}

/* ------------------------------------------------------- interface */
static int vendor_init(const BtVendorCallbacksT *cb, unsigned char *addr)
{
    g_cb = cb;
    if (addr)
        memcpy(g_bdaddr, addr, 6);
    return 0;
}

static int vendor_op(BtOpcodeT opcode, void *param)
{
    switch (opcode) {
        case BT_OP_POWER_ON:
        case BT_OP_POWER_OFF:
            return 0; /* hci_bcm switches the chip with hci0 */
        case BT_OP_HCI_CHANNEL_OPEN:
            return channel_open((int *)param);
        case BT_OP_HCI_CHANNEL_CLOSE:
            channel_close();
            return 0;
        case BT_OP_INIT:
            if (g_cb && g_cb->initCb)
                g_cb->initCb(BTC_OP_RESULT_SUCCESS);
            return 0;
        case BT_OP_GET_LPM_TIMER:
            if (param)
                *(uint32_t *)param = 3000;
            return 0;
        default:
            return 0;
    }
}

static void vendor_close(void)
{
    channel_close();
}

__attribute__((visibility("default"))) const BtVendorInterfaceT BLUETOOTH_VENDOR_LIB_INTERFACE = {
    sizeof(BtVendorInterfaceT), vendor_init, vendor_op, vendor_close,
};
