// SPDX-License-Identifier: GPL-2.0-or-later
/*
 * Offline tests for barrot-proxy.c; no adapter or root needed.
 */
#define main proxy_main
#include "../src/barrot-proxy.c"
#undef main

#include <sys/wait.h>

#define CHECK(cond) do { \
	if (!(cond)) { \
		fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); \
		exit(1); \
	} \
} while (0)

static size_t unhex(const char *s, uint8_t *out)
{
	size_t n = 0;
	unsigned int byte;

	while (n < PACKET_MAX && sscanf(s + 2 * n, "%2x", &byte) == 1)
		out[n++] = byte;
	return n;
}

/* ---- relay over socketpairs ------------------------------------------- */

static void expect(int fd, const char *hex)
{
	uint8_t want[PACKET_MAX], got[PACKET_MAX];
	size_t len = unhex(hex, want);
	struct pollfd p = { .fd = fd, .events = POLLIN };

	CHECK(poll(&p, 1, 2000) == 1);
	CHECK(read(fd, got, sizeof(got)) == (ssize_t)len);
	CHECK(!memcmp(got, want, len));
}

static void send_hex(int fd, const char *hex)
{
	uint8_t pkt[PACKET_MAX];
	size_t len = unhex(hex, pkt);

	CHECK(write(fd, pkt, len) == (ssize_t)len);
}

/* by_signal: end the relay through stop_fd, else by closing the adapter. */
static void test_relay(int by_signal)
{
	int real[2], vhci[2], stop[2], status;
	pid_t pid;

	CHECK(!socketpair(AF_UNIX, SOCK_SEQPACKET, 0, real));
	CHECK(!socketpair(AF_UNIX, SOCK_SEQPACKET, 0, vhci));
	CHECK(!pipe(stop));
	pid = fork();
	CHECK(pid >= 0);
	if (!pid) {
		close(real[0]);
		close(vhci[0]);
		exit(relay(real[1], vhci[1], stop[0]) ==
		     (by_signal ? RELAY_STOPPED : RELAY_GONE) ? 0 : 1);
	}
	close(real[1]);
	close(vhci[1]);

	send_hex(vhci[0], "ff000000");	/* vhci's own packet is not forwarded */
	send_hex(vhci[0], "01030c00");
	expect(real[0], "01030c00");
	send_hex(real[0], "040e0401030c00");
	expect(vhci[0], "040e0401030c00");
	send_hex(real[0], "040e0c01032000fff9010000000000");
	expect(vhci[0], "040e0c01032000ffe1010000000000");
	send_hex(vhci[0], "011620024100");
	expect(real[0], "011620024100");
	send_hex(real[0], "040f043a011620");
	expect(vhci[0], "040f0400011620");	/* status first */
	expect(vhci[0], "043e0c040041000000000000000000");

	if (by_signal)
		CHECK(write(stop[1], "x", 1) == 1);
	else
		close(real[0]);
	CHECK(waitpid(pid, &status, 0) == pid);
	CHECK(WIFEXITED(status) && !WEXITSTATUS(status));
	close(vhci[0]);
	close(stop[0]);
	close(stop[1]);
	if (by_signal)
		close(real[0]);
}

/* ---- acquire with scripted results ------------------------------------ */

struct fake {
	int results[2], count, next; /* the last result repeats */
	int flags, stop, downs, unblocks;
	long now;
};

static int fake_bind(void *ctx)
{
	struct fake *f = ctx;
	int i = f->next < f->count - 1 ? f->next++ : f->count - 1;

	return f->results[i];
}

static int fake_flags(void *ctx) { return ((struct fake *)ctx)->flags; }
static int fake_down(void *ctx) { ((struct fake *)ctx)->downs++; return 0; }
static int fake_unblock(void *ctx) { ((struct fake *)ctx)->unblocks++; return 0; }
static long fake_now(void *ctx) { return ((struct fake *)ctx)->now; }

static int fake_sleep(void *ctx, int ms)
{
	struct fake *f = ctx;

	f->now += ms;
	return f->stop;
}

static const struct acquire_ops fake_ops = {
	fake_bind, fake_flags, fake_down, fake_unblock, fake_now, fake_sleep,
};

static void test_acquire(void)
{
	const int up = 1 << HCI_UP, init = 1 << HCI_INIT;
	struct fake f;

#define RUN(want, ...) do { \
	f = (struct fake){ __VA_ARGS__ }; \
	CHECK(acquire(&fake_ops, &f) == (want)); \
} while (0)

	RUN(0, .results = { 0 }, .count = 1);
	CHECK(!f.downs && !f.unblocks);
	RUN(0, .results = { ERFKILL, 0 }, .count = 2);
	CHECK(!f.downs && f.unblocks == 1);
	RUN(0, .results = { EBUSY, 0 }, .count = 2, .flags = up);
	CHECK(f.downs == 1 && !f.unblocks);
	RUN(0, .results = { EBUSY, 0 }, .count = 2, .flags = up | init);
	CHECK(!f.downs && f.now == RETRY_MS); /* setup: only wait */
	RUN(0, .results = { EBUSY, 0 }, .count = 2);
	CHECK(!f.downs);
	RUN(EBUSY, .results = { EBUSY }, .count = 1);
	CHECK(f.now >= ACQUIRE_TIMEOUT_MS);
	RUN(EPERM, .results = { EPERM, 0 }, .count = 2);
	RUN(ECANCELED, .results = { EBUSY }, .count = 1, .stop = 1);
#undef RUN
}

/* ---- replies that must pass unchanged --------------------------------- */

static void unchanged(struct rewriter *r, const char *hex)
{
	uint8_t pkt[PACKET_MAX], copy[PACKET_MAX], done[DONE_LEN];
	size_t len = unhex(hex, pkt);

	memcpy(copy, pkt, len);
	CHECK(!from_controller(r, pkt, len, done));
	CHECK(!memcmp(pkt, copy, len));
}

static void test_unchanged(void)
{
	struct rewriter r = { 0 };

	from_host(&r, (const uint8_t *)"\x01\x16\x20\x02\x41", 5); /* truncated */
	CHECK(!r.have_handle);
	from_host(&r, (const uint8_t *)"\x01\x16\x20\x02\x41\x00", 6);
	CHECK(r.have_handle);

	unchanged(&r, "040e0401030c00");		/* other command */
	unchanged(&r, "040e0c0103200cfff9010000000000");	/* failed status */
	unchanged(&r, "040e0701032000fff901");		/* truncated features */
	unchanged(&r, "040e0601021000ffff");		/* truncated commands */
	unchanged(&r, "040f040c011620");		/* other error */
	unchanged(&r, "040f043a010b20");		/* busy, other command */
	unchanged(&r, "040f043a0116");			/* truncated status */
	unchanged(&r, "020e0c01032000fff9010000000000");	/* not an event */
}

int main(void)
{
	uint8_t busy[] = { 0x04, 0x0f, 0x04, 0x3a, 0x01, 0x16, 0x20 };
	uint8_t pkt[PACKET_MAX], done[DONE_LEN];
	struct rewriter r = { 0 };
	size_t len;

	/* The adapter's own Supported Commands reply. */
	len = unhex("040e4401021000"
		    "bfffff03ccffefff3ffffc1ff20fe8fe3ff78fff1c00040061f7ffff7f380000"
		    "7effffffffffff07"
		    "000000000000000000000000000000000000000000000000", pkt);
	CHECK(len == 71 && pkt[44] == 0xff);
	CHECK(!from_controller(&r, pkt, len, done));
	CHECK(pkt[44] == 0x1f && pkt[43] == 0xff && pkt[45] == 0xff);

	CHECK(!from_controller(&r, busy, sizeof(busy), done)); /* no handle */
	CHECK(busy[3] == 0x3a);

	test_unchanged();
	test_relay(0);
	test_relay(1);
	test_acquire();
	CHECK(exit_status(0) && exit_status(1) && !exit_status(-1));
	puts("C tests passed");
	return 0;
}
