// SPDX-License-Identifier: GPL-2.0-or-later
/*
 * HCI proxy for Barrot BR8554 adapters (USB 33fa:0010).
 *
 * The adapter advertises LE extended scan/connect, then stops answering when
 * Linux uses them. This takes the real adapter through HCI_CHANNEL_USER,
 * presents a virtual one through /dev/vhci, and edits the adapter's replies so
 * that the kernel uses the legacy LE commands.
 *
 * Only stable userspace interfaces are used, so a kernel update does not need
 * a rebuild.
 */
#define _GNU_SOURCE

#include <bluetooth/bluetooth.h>
#include <bluetooth/hci.h>
#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <poll.h>
#include <signal.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/signalfd.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <time.h>
#include <unistd.h>

#define VERSION "0.5"
#define USB_VENDOR "33fa"
#define USB_PRODUCT "0010"

#define OP_READ_COMMANDS 0x1002
#define OP_LE_READ_FEATURES 0x2003
#define OP_LE_READ_REMOTE_FEATURES 0x2016
#define OP_LE_EXT_FIRST 0x2041
#define OP_LE_EXT_LAST 0x2043

#define ERR_CONTROLLER_BUSY 0x3a

#define ACQUIRE_TIMEOUT_MS 15000
#define REACQUIRE_TIMEOUT_MS 10000 /* after that the adapter counts as gone */
#define RETRY_MS 5 /* short: bluetoothd races us for a new adapter */
#define PACKET_MAX 4096
#define DONE_LEN 15 /* injected Read Remote Features Complete event */

static uint16_t le16(const uint8_t *p)
{
	return p[0] | p[1] << 8;
}

/* ---- packet rewriting ------------------------------------------------- */

struct rewriter {
	int have_handle;
	uint8_t handle[2]; /* of the last LE Read Remote Features */
};

static void from_host(struct rewriter *r, const uint8_t *pkt, size_t len)
{
	uint16_t opcode;

	if (len < 4 || pkt[0] != HCI_COMMAND_PKT)
		return;
	opcode = le16(pkt + 1);
	if (opcode == OP_LE_READ_REMOTE_FEATURES && len >= 6) {
		memcpy(r->handle, pkt + 4, 2);
		r->have_handle = 1;
	} else if (opcode >= OP_LE_EXT_FIRST && opcode <= OP_LE_EXT_LAST) {
		printf("WARNING: kernel sent extended command 0x%04x\n", opcode);
	}
}

/*
 * Edit a packet from the controller in place. Returns the length of an extra
 * event written to done[], which the kernel must get after pkt, or 0.
 */
static size_t from_controller(struct rewriter *r, uint8_t *pkt, size_t len,
			      uint8_t done[DONE_LEN])
{
	if (len < 7 || pkt[0] != HCI_EVENT_PKT)
		return 0;

	/* Command Complete: 04 0e len ncmd opcode(2) status params... */
	if (pkt[1] == EVT_CMD_COMPLETE) {
		uint16_t opcode = le16(pkt + 4);

		if (pkt[6] != 0)
			return 0;
		/*
		 * Supported Commands, octet 37: bits 5-7 are extended scan
		 * parameters, extended scan enable and extended create
		 * connection.
		 */
		if (opcode == OP_READ_COMMANDS && len > 7 + 37) {
			pkt[7 + 37] &= (uint8_t)~0xe0;
			printf("hid LE extended scan/connect commands\n");
		/* LE features, octet 1: bit 3 Coded PHY, bit 4 Ext Adv. */
		} else if (opcode == OP_LE_READ_FEATURES && len >= 15) {
			pkt[8] &= (uint8_t)~0x18;
			printf("hid LE Coded PHY and Extended Advertising features\n");
		}
		return 0;
	}

	/* Command Status: 04 0f 04 status ncmd opcode(2) */
	if (pkt[1] == EVT_CMD_STATUS &&
	    le16(pkt + 5) == OP_LE_READ_REMOTE_FEATURES &&
	    pkt[3] == ERR_CONTROLLER_BUSY && r->have_handle) {
		/* LE Meta / Read Remote Features Complete, no features. */
		static const uint8_t head[] = {
			HCI_EVENT_PKT, 0x3e, 0x0c, 0x04, 0x00
		};

		pkt[3] = 0;
		memset(done, 0, DONE_LEN);
		memcpy(done, head, sizeof(head));
		memcpy(done + sizeof(head), r->handle, 2);
		printf("masked Controller Busy on LE Read Remote Features\n");
		return DONE_LEN;
	}
	return 0;
}

/* ---- relay ------------------------------------------------------------ */

enum relay_end { RELAY_STOPPED, RELAY_GONE };

/* One packet per write; a short write would cut a packet in half. */
static int send_packet(int fd, const uint8_t *pkt, size_t len)
{
	ssize_t n;

	do
		n = write(fd, pkt, len);
	while (n < 0 && errno == EINTR);
	if (n == (ssize_t)len)
		return 0;
	printf("error: write: %s\n", n < 0 ? strerror(errno) : "short write");
	return -1;
}

/* Pass packets both ways until a signal (stop_fd) or a device goes away. */
static enum relay_end relay(int real, int vhci, int stop_fd)
{
	struct rewriter rewriter = { 0 };
	struct pollfd fds[3] = {
		{ .fd = stop_fd, .events = POLLIN },
		{ .fd = real, .events = POLLIN },
		{ .fd = vhci, .events = POLLIN },
	};
	uint8_t pkt[PACKET_MAX], done[DONE_LEN];

	for (;;) {
		if (poll(fds, 3, -1) < 0) {
			if (errno == EINTR)
				continue;
			printf("error: poll: %s\n", strerror(errno));
			return RELAY_GONE;
		}
		if (fds[0].revents)
			return RELAY_STOPPED;
		for (int i = 1; i < 3; i++) {
			ssize_t n;
			size_t extra;

			if (!fds[i].revents)
				continue;
			if (fds[i].revents & (POLLERR | POLLHUP | POLLNVAL)) {
				printf("adapter or virtual device went away\n");
				return RELAY_GONE;
			}
			n = read(fds[i].fd, pkt, sizeof(pkt));
			if (n < 0 && (errno == EINTR || errno == EAGAIN))
				continue;
			if (n <= 0) {
				if (n < 0)
					printf("error: read: %s\n", strerror(errno));
				return RELAY_GONE;
			}
			if (fds[i].fd == vhci) {
				if (pkt[0] == HCI_VENDOR_PKT)
					continue;
				from_host(&rewriter, pkt, n);
				if (send_packet(real, pkt, n))
					return RELAY_GONE;
			} else {
				extra = from_controller(&rewriter, pkt, n, done);
				if (send_packet(vhci, pkt, n) ||
				    (extra && send_packet(vhci, done, extra)))
					return RELAY_GONE;
			}
		}
	}
}

/* ---- taking over the adapter ------------------------------------------ */

struct acquire_ops {
	int (*bind)(void *ctx);		/* 0 or an errno */
	int (*get_flags)(void *ctx);	/* HCI flags, or -errno */
	int (*down)(void *ctx);		/* 0 or an errno */
	int (*unblock)(void *ctx);	/* 0 or an errno */
	long (*now_ms)(void *ctx);
	int (*sleep_ms)(void *ctx, int ms); /* non-zero: asked to stop */
};

/*
 * Call bind() until it succeeds. Returns 0 or an errno (ECANCELED on a signal).
 *
 * EBUSY means the kernel is still setting the adapter up (wait), or bluetoothd
 * has already powered it (take it down). ERFKILL means a saved software block,
 * which systemd-rfkill may restore late.
 */
static int acquire(const struct acquire_ops *ops, void *ctx, long deadline)
{
	for (;;) {
		int err = ops->bind(ctx), failed;

		if (!err)
			return 0;
		if (ops->now_ms(ctx) >= deadline)
			return err;
		if (err == ERFKILL) {
			printf("adapter is soft-blocked, unblocking it\n");
			failed = ops->unblock(ctx);
			if (failed)
				return failed;
		} else if (err == EBUSY) {
			int flags = ops->get_flags(ctx);

			if (flags < 0)
				return -flags;
			if (flags & 1 << HCI_UP && !(flags & 1 << HCI_INIT)) {
				printf("adapter is already powered, taking it down\n");
				failed = ops->down(ctx);
				if (failed)
					return failed;
				continue;
			}
		} else {
			return err;
		}
		if (ops->sleep_ms(ctx, RETRY_MS))
			return ECANCELED;
	}
}

/* ---- session ---------------------------------------------------------- */

struct session_ops {
	const struct acquire_ops *acquire;
	int (*find)(void *ctx);		/* hci index of the adapter, or -1 */
	int (*open)(void *ctx, int index);	/* new HCI socket: 0 or errno */
	void (*close)(void *ctx);	/* close the HCI socket */
	int (*vhci_open)(void *ctx);	/* create the virtual adapter: 0 or -1 */
	void (*vhci_close)(void *ctx);	/* remove it, if there is one */
	void (*ready)(void *ctx);
	enum relay_end (*relay)(void *ctx);
};

/*
 * Find the adapter and take it over. The index changes when the adapter is
 * re-registered, and a dying one can still be listed, so look it up each time.
 */
static int take(const struct session_ops *ops, void *ctx, int timeout_ms)
{
	long deadline = ops->acquire->now_ms(ctx) + timeout_ms;

	for (;;) {
		int index = ops->find(ctx), err = ENODEV;

		if (index >= 0) {
			err = ops->open(ctx, index);
			if (!err)
				err = acquire(ops->acquire, ctx, deadline);
			if (!err)
				return 0;
			ops->close(ctx);
			if (err == ECANCELED || err == EPERM)
				return err;
		}
		if (ops->acquire->now_ms(ctx) >= deadline)
			return err;
		if (ops->acquire->sleep_ms(ctx, RETRY_MS))
			return ECANCELED;
	}
}

/*
 * Relay until a signal or until the adapter stays away. Returns RELAY_STOPPED
 * or RELAY_GONE; all devices are closed on return.
 *
 * When the adapter is re-registered (resume, USB reset), the old virtual one
 * stays registered until the new one is ours. Both have the same address, so
 * bluetoothd rejects the new adapter and cannot send it the commands that hang
 * it.
 */
static enum relay_end serve(const struct session_ops *ops, void *ctx)
{
	int timeout = ACQUIRE_TIMEOUT_MS, ready = 0;
	enum relay_end end = RELAY_GONE;

	for (;;) {
		int err = take(ops, ctx, timeout);

		if (err) {
			if (err == ECANCELED)
				end = RELAY_STOPPED;
			else if (err == ENODEV)
				printf("adapter did not come back\n");
			else
				printf("error: cannot take the adapter: %s\n",
				       strerror(err));
			break;
		}
		/* Old one first: bluetoothd would reject a second virtual one. */
		ops->vhci_close(ctx);
		if (ops->vhci_open(ctx)) {
			ops->close(ctx);
			break;
		}
		if (!ready)
			ops->ready(ctx);
		ready = 1;
		end = ops->relay(ctx);
		if (end == RELAY_STOPPED)
			break;
		ops->close(ctx); /* frees the old hci index */
		printf("waiting for the adapter to come back\n");
		timeout = REACQUIRE_TIMEOUT_MS;
	}
	/*
	 * Virtual first: bluetoothd rejects the real adapter while the virtual
	 * one is still registered.
	 */
	ops->vhci_close(ctx);
	ops->close(ctx);
	return end;
}

struct adapter {
	int vhci;
	int sock;
	int index;
	int stop_fd;
};

static int adapter_bind(void *ctx)
{
	struct adapter *a = ctx;
	struct sockaddr_hci addr = {
		.hci_family = AF_BLUETOOTH,
		.hci_dev = a->index,
		.hci_channel = HCI_CHANNEL_USER,
	};

	return bind(a->sock, (struct sockaddr *)&addr, sizeof(addr)) ? errno : 0;
}

static int adapter_get_flags(void *ctx)
{
	struct adapter *a = ctx;
	struct hci_dev_info info = { .dev_id = a->index };

	if (ioctl(a->sock, HCIGETDEVINFO, &info))
		return -errno;
	return info.flags;
}

static int adapter_down(void *ctx)
{
	struct adapter *a = ctx;

	return ioctl(a->sock, HCIDEVDOWN, a->index) ? errno : 0;
}

/* Only this adapter; other radios keep the user's setting. */
static int adapter_unblock(void *ctx)
{
	struct adapter *a = ctx;
	char path[PATH_MAX];
	struct dirent *e;
	DIR *dir;
	int err = 0;

	snprintf(path, sizeof(path), "/sys/class/bluetooth/hci%d", a->index);
	dir = opendir(path);
	if (!dir)
		return errno;
	while (!err && (e = readdir(dir))) {
		char soft[PATH_MAX + NAME_MAX + 8];
		int fd;

		if (strncmp(e->d_name, "rfkill", 6))
			continue;
		snprintf(soft, sizeof(soft), "%s/%s/soft", path, e->d_name);
		fd = open(soft, O_WRONLY | O_CLOEXEC);
		if (fd < 0 || write(fd, "0", 1) != 1)
			err = errno;
		if (fd >= 0)
			close(fd);
	}
	closedir(dir);
	return err;
}

static long adapter_now_ms(void *ctx)
{
	struct timespec ts;

	(void)ctx;
	clock_gettime(CLOCK_MONOTONIC, &ts);
	return ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}

static int adapter_sleep_ms(void *ctx, int ms)
{
	struct adapter *a = ctx;
	struct pollfd fd = { .fd = a->stop_fd, .events = POLLIN };

	return poll(&fd, 1, ms) > 0;
}

static const struct acquire_ops adapter_ops = {
	.bind = adapter_bind,
	.get_flags = adapter_get_flags,
	.down = adapter_down,
	.unblock = adapter_unblock,
	.now_ms = adapter_now_ms,
	.sleep_ms = adapter_sleep_ms,
};

/* ---- finding devices, systemd ----------------------------------------- */

static int attr_is(const char *dir, const char *name, const char *want)
{
	char path[PATH_MAX + 32], value[16] = "";
	FILE *f;

	snprintf(path, sizeof(path), "%s/%s", dir, name);
	f = fopen(path, "re");
	if (!f)
		return 0;
	if (fgets(value, sizeof(value), f))
		value[strcspn(value, "\n")] = '\0';
	fclose(f);
	return !strcmp(value, want);
}

/*
 * Lowest hci index of a matching USB adapter, or -1. The virtual adapter has no
 * USB parent, so it never matches.
 */
static int find_adapter(void)
{
	DIR *dir = opendir("/sys/class/bluetooth");
	struct dirent *e;
	int found = -1;

	if (!dir)
		return -1;
	while ((e = readdir(dir))) {
		char link[PATH_MAX], usb[PATH_MAX];
		const char *digits = e->d_name + 3;
		int index;

		if (strncmp(e->d_name, "hci", 3) || !isdigit((uint8_t)*digits) ||
		    digits[strspn(digits, "0123456789")])
			continue;
		snprintf(link, sizeof(link), "/sys/class/bluetooth/%s/device",
			 e->d_name);
		if (!realpath(link, usb))
			continue;
		*strrchr(usb, '/') = '\0'; /* USB interface -> USB device */
		if (!attr_is(usb, "idVendor", USB_VENDOR) ||
		    !attr_is(usb, "idProduct", USB_PRODUCT))
			continue;
		index = atoi(digits);
		if (found < 0 || index < found)
			found = index;
	}
	closedir(dir);
	return found;
}

/* Tell systemd (Type=notify) that the virtual adapter exists. */
static void notify_ready(void)
{
	const char *path = getenv("NOTIFY_SOCKET");
	struct sockaddr_un addr = { .sun_family = AF_UNIX };
	size_t len;
	int fd;

	if (!path)
		return;
	len = strlen(path);
	if (!len || len >= sizeof(addr.sun_path))
		return;
	memcpy(addr.sun_path, path, len);
	if (addr.sun_path[0] == '@')
		addr.sun_path[0] = '\0'; /* abstract namespace */
	fd = socket(AF_UNIX, SOCK_DGRAM | SOCK_CLOEXEC, 0);
	if (fd < 0 || sendto(fd, "READY=1", 7, 0, (struct sockaddr *)&addr,
			     offsetof(struct sockaddr_un, sun_path) + len) != 7)
		printf("error: notify: %s\n", strerror(errno));
	if (fd >= 0)
		close(fd);
}

/* Returns the /dev/vhci descriptor of a new virtual controller, or -1. */
static int open_vhci(int *index)
{
	static const uint8_t create[] = { HCI_VENDOR_PKT, 0x00 }; /* primary */
	uint8_t reply[PACKET_MAX];
	ssize_t n;
	int fd = open("/dev/vhci", O_RDWR | O_CLOEXEC);

	if (fd < 0) {
		printf("error: /dev/vhci: %s\n", strerror(errno));
		return -1;
	}
	if (send_packet(fd, create, sizeof(create)))
		goto fail;
	n = read(fd, reply, sizeof(reply));
	if (n < 4 || reply[0] != HCI_VENDOR_PKT) {
		printf("error: unexpected /dev/vhci reply\n");
		goto fail;
	}
	*index = le16(reply + 2);
	return fd;
fail:
	close(fd);
	return -1;
}

/* Non-zero makes systemd restart us while an adapter is still there. */
static int exit_status(int present)
{
	if (present >= 0) {
		printf("stopped while an adapter is still present\n");
		return 1;
	}
	printf("adapter removed\n");
	return 0;
}

static int session_find(void *ctx)
{
	(void)ctx;
	return find_adapter();
}

static int session_open(void *ctx, int index)
{
	struct adapter *a = ctx;

	a->index = index;
	a->sock = socket(AF_BLUETOOTH, SOCK_RAW | SOCK_CLOEXEC, BTPROTO_HCI);
	return a->sock < 0 ? errno : 0;
}

static void session_close(void *ctx)
{
	struct adapter *a = ctx;

	if (a->sock >= 0)
		close(a->sock);
	a->sock = -1;
}

static int session_vhci_open(void *ctx)
{
	struct adapter *a = ctx;
	int vindex;

	a->vhci = open_vhci(&vindex);
	if (a->vhci < 0)
		return -1;
	printf("relaying hci%d (real) <-> hci%d (virtual)\n", a->index, vindex);
	return 0;
}

static void session_vhci_close(void *ctx)
{
	struct adapter *a = ctx;

	if (a->vhci >= 0)
		close(a->vhci);
	a->vhci = -1;
}

static void session_ready(void *ctx)
{
	(void)ctx;
	notify_ready();
}

static enum relay_end session_relay(void *ctx)
{
	struct adapter *a = ctx;

	return relay(a->sock, a->vhci, a->stop_fd);
}

static const struct session_ops session_ops = {
	.acquire = &adapter_ops,
	.find = session_find,
	.open = session_open,
	.close = session_close,
	.vhci_open = session_vhci_open,
	.vhci_close = session_vhci_close,
	.ready = session_ready,
	.relay = session_relay,
};

int main(int argc, char **argv)
{
	struct adapter adapter = { .vhci = -1, .sock = -1 };
	sigset_t signals;

	(void)argv;
	setvbuf(stdout, NULL, _IOLBF, 0); /* or the journal stays empty */
	if (argc > 1) {
		fprintf(stderr, "usage: barrot-proxy (run as root, no arguments)\n");
		return 2;
	}

	/* Take signals through a descriptor, so that cleanup always runs. */
	sigemptyset(&signals);
	sigaddset(&signals, SIGINT);
	sigaddset(&signals, SIGTERM);
	sigprocmask(SIG_BLOCK, &signals, NULL);
	adapter.stop_fd = signalfd(-1, &signals, SFD_CLOEXEC);
	if (adapter.stop_fd < 0) {
		perror("signalfd");
		return 1;
	}

	printf("barrot-proxy %s\n", VERSION);
	if (find_adapter() < 0) {
		printf("no %s:%s adapter, nothing to do\n", USB_VENDOR,
		       USB_PRODUCT);
		return 0;
	}
	if (serve(&session_ops, &adapter) == RELAY_STOPPED)
		return 0;

	usleep(500000); /* let sysfs catch up after an unplug */
	/* Any match, not only the old index: a quick replug may be back. */
	return exit_status(find_adapter());
}
