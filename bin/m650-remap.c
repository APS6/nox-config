#define _GNU_SOURCE
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <linux/input.h>
#include <linux/uinput.h>
#include <poll.h>
#include <signal.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/inotify.h>
#include <sys/ioctl.h>
#include <unistd.h>

#define TARGET_VENDOR  0x046d
#define TARGET_PRODUCT 0xb02a
#define VIRTUAL_NAME   "Logitech Signature M650 L (Remapped)"
#define NBITS(x)       ((((x) - 1) / (8 * sizeof(unsigned long))) + 1)
#define TEST_BIT(arr, bit) (((arr)[(bit) / (8 * sizeof(unsigned long))] >> ((bit) % (8 * sizeof(unsigned long)))) & 1UL)

static volatile sig_atomic_t running = 1;

static void handle_signal(int sig) {
    (void)sig;
    running = 0;
}

static bool is_target_device(int fd) {
    struct input_id id;
    if (ioctl(fd, EVIOCGID, &id) < 0)
        return false;
    if (id.vendor != TARGET_VENDOR || id.product != TARGET_PRODUCT || id.bustype == BUS_VIRTUAL)
        return false;

    char name[256] = {0};
    if (ioctl(fd, EVIOCGNAME(sizeof(name)), name) < 0)
        return false;
    if (strcmp(name, VIRTUAL_NAME) == 0)
        return false;

    unsigned long ev_bits[NBITS(EV_MAX)] = {0};
    if (ioctl(fd, EVIOCGBIT(0, sizeof(ev_bits)), ev_bits) < 0)
        return false;
    if (!TEST_BIT(ev_bits, EV_KEY) || !TEST_BIT(ev_bits, EV_REL))
        return false;

    unsigned long key_bits[NBITS(KEY_MAX)] = {0};
    if (ioctl(fd, EVIOCGBIT(EV_KEY, sizeof(key_bits)), key_bits) < 0)
        return false;
    if (!TEST_BIT(key_bits, BTN_LEFT) || !TEST_BIT(key_bits, BTN_BACK))
        return false;

    return true;
}

static int find_target_device(char *matched_path, size_t path_len) {
    DIR *dir = opendir("/dev/input");
    if (!dir)
        return -1;

    struct dirent *ent;
    while ((ent = readdir(dir)) != NULL) {
        if (strncmp(ent->d_name, "event", 5) != 0)
            continue;

        char path[512];
        snprintf(path, sizeof(path), "/dev/input/%s", ent->d_name);

        int fd = open(path, O_RDONLY | O_CLOEXEC);
        if (fd < 0)
            continue;

        if (is_target_device(fd)) {
            snprintf(matched_path, path_len, "%s", path);
            closedir(dir);
            return fd;
        }
        close(fd);
    }

    closedir(dir);
    return -1;
}

static int create_uinput_clone(int src_fd) {
    int ufd = open("/dev/uinput", O_WRONLY | O_CLOEXEC);
    if (ufd < 0) {
        fprintf(stderr, "m650-remap: failed to open /dev/uinput: %s\n", strerror(errno));
        return -1;
    }

    if (ioctl(ufd, UI_SET_EVBIT, EV_SYN) < 0 ||
        ioctl(ufd, UI_SET_EVBIT, EV_KEY) < 0 ||
        ioctl(ufd, UI_SET_EVBIT, EV_REL) < 0) {
        perror("m650-remap: UI_SET_EVBIT");
        close(ufd);
        return -1;
    }

    unsigned long key_bits[NBITS(KEY_MAX)] = {0};
    if (ioctl(src_fd, EVIOCGBIT(EV_KEY, sizeof(key_bits)), key_bits) < 0) {
        perror("m650-remap: EVIOCGBIT(EV_KEY)");
        close(ufd);
        return -1;
    }

    for (int code = 0; code < KEY_MAX; code++) {
        if (!TEST_BIT(key_bits, code))
            continue;
        if (code == BTN_BACK || code == BTN_FORWARD)
            continue;
        if (ioctl(ufd, UI_SET_KEYBIT, code) < 0) {
            perror("m650-remap: UI_SET_KEYBIT");
            close(ufd);
            return -1;
        }
    }

    // Ensure standard back/forward buttons are always advertised
    ioctl(ufd, UI_SET_KEYBIT, BTN_SIDE);
    ioctl(ufd, UI_SET_KEYBIT, BTN_EXTRA);

    unsigned long rel_bits[NBITS(REL_MAX)] = {0};
    if (ioctl(src_fd, EVIOCGBIT(EV_REL, sizeof(rel_bits)), rel_bits) < 0) {
        perror("m650-remap: EVIOCGBIT(EV_REL)");
        close(ufd);
        return -1;
    }

    for (int code = 0; code < REL_MAX; code++) {
        if (!TEST_BIT(rel_bits, code))
            continue;
        if (ioctl(ufd, UI_SET_RELBIT, code) < 0) {
            perror("m650-remap: UI_SET_RELBIT");
            close(ufd);
            return -1;
        }
    }

    struct uinput_setup usetup;
    memset(&usetup, 0, sizeof(usetup));
    snprintf(usetup.name, UINPUT_MAX_NAME_SIZE, "%s", VIRTUAL_NAME);
    usetup.id.bustype = BUS_VIRTUAL;
    usetup.id.vendor  = TARGET_VENDOR;
    usetup.id.product = TARGET_PRODUCT;
    usetup.id.version = 1;

    if (ioctl(ufd, UI_DEV_SETUP, &usetup) < 0) {
        perror("m650-remap: UI_DEV_SETUP");
        close(ufd);
        return -1;
    }

    if (ioctl(ufd, UI_DEV_CREATE) < 0) {
        perror("m650-remap: UI_DEV_CREATE");
        close(ufd);
        return -1;
    }

    return ufd;
}

static void run_bridge(int in_fd, const char *dev_path) {
    int ufd = create_uinput_clone(in_fd);
    if (ufd < 0)
        return;

    if (ioctl(in_fd, EVIOCGRAB, 1) < 0) {
        fprintf(stderr, "m650-remap: failed to grab %s: %s\n", dev_path, strerror(errno));
        ioctl(ufd, UI_DEV_DESTROY);
        close(ufd);
        return;
    }

    fprintf(stderr, "m650-remap: remapping %s (BTN_BACK->BTN_SIDE, BTN_FORWARD->BTN_EXTRA)\n", dev_path);
    fflush(stderr);

    bool packet_has_events = false;
    while (running) {
        struct input_event ev;
        ssize_t n = read(in_fd, &ev, sizeof(ev));
        if (n < 0) {
            if (errno == EINTR)
                continue;
            break;
        }
        if (n != (ssize_t)sizeof(ev))
            break;

        if (ev.type == EV_MSC)
            continue;

        if (ev.type == EV_KEY) {
            if (ev.code == BTN_BACK)
                ev.code = BTN_SIDE;
            else if (ev.code == BTN_FORWARD)
                ev.code = BTN_EXTRA;
        }

        if (ev.type == EV_SYN && ev.code == SYN_REPORT) {
            if (!packet_has_events)
                continue;
            packet_has_events = false;
        } else {
            packet_has_events = true;
        }

        if (write(ufd, &ev, sizeof(ev)) != (ssize_t)sizeof(ev)) {
            if (errno == EINTR)
                continue;
            break;
        }
    }

    fprintf(stderr, "m650-remap: stopped remapping %s\n", dev_path);
    fflush(stderr);

    ioctl(in_fd, EVIOCGRAB, 0);
    ioctl(ufd, UI_DEV_DESTROY);
    close(ufd);
}

static void wait_for_device_event(int inotify_fd) {
    struct pollfd pfd = { .fd = inotify_fd, .events = POLLIN };
    int rc = poll(&pfd, 1, -1);
    if (rc <= 0)
        return;

    char buf[4096] __attribute__((aligned(__alignof__(struct inotify_event))));
    while (read(inotify_fd, buf, sizeof(buf)) > 0) {
        // Drain all queued inotify events before rescanning
    }
    // Small settle delay for udev permissions/HID++ init on newly added devices
    usleep(150000);
}

int main(void) {
    struct sigaction sa;
    memset(&sa, 0, sizeof(sa));
    sa.sa_handler = handle_signal;
    sigaction(SIGTERM, &sa, NULL);
    sigaction(SIGINT, &sa, NULL);

    int inotify_fd = inotify_init1(IN_CLOEXEC | IN_NONBLOCK);
    if (inotify_fd < 0) {
        perror("m650-remap: inotify_init1");
        return 1;
    }

    if (inotify_add_watch(inotify_fd, "/dev/input", IN_CREATE | IN_ATTRIB) < 0) {
        perror("m650-remap: inotify_add_watch(/dev/input)");
        close(inotify_fd);
        return 1;
    }

    while (running) {
        char dev_path[512];
        int in_fd = find_target_device(dev_path, sizeof(dev_path));
        if (in_fd >= 0) {
            run_bridge(in_fd, dev_path);
            close(in_fd);
            if (running)
                usleep(200000);
        } else {
            wait_for_device_event(inotify_fd);
        }
    }

    close(inotify_fd);
    return 0;
}
