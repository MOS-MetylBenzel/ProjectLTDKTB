#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <time.h>
#include <unistd.h>

#define DEV0 "/dev/sbpipe0"
#define DEV1 "/dev/sbpipe1"
#define CAP_DEFAULT 4096
#define PKT_SIZE 64
#define PKT_MAGIC 0x53425050U

#define N_WRITERS 4
#define N_READERS 4
#define MAX_SEQ_TRACK 2000000

struct __attribute__((packed)) packet {
	uint32_t magic;
	uint32_t writer_id;
	uint64_t seq;
	uint32_t checksum;
	uint8_t  payload[PKT_SIZE - 20];
};

static uint32_t calc_csum(const struct packet *p)
{
	uint32_t c = p->magic ^ p->writer_id ^ (uint32_t)(p->seq & 0xffffffffU)
		     ^ (uint32_t)(p->seq >> 32);
	for (size_t i = 0; i < sizeof(p->payload); i++)
		c = (c << 5) - c + p->payload[i];
	return c;
}

static volatile sig_atomic_t got_sig = 0;
static void sig_handler(int s) { (void)s; got_sig = 1; }

static long long now_ms(void)
{
	struct timespec ts;
	clock_gettime(CLOCK_MONOTONIC, &ts);
	return (long long)ts.tv_sec * 1000LL + ts.tv_nsec / 1000000LL;
}

static int drain_nonblock(const char *dev)
{
	int fd = open(dev, O_RDONLY | O_NONBLOCK);
	if (fd < 0) return -1;
	char buf[1024];
	while (read(fd, buf, sizeof(buf)) > 0) {}
	close(fd);
	return 0;
}

static int check_fail = 0;
#define EXPECT(cond, id, msg) do { \
	if (!(cond)) { \
		printf("[FAIL] %s: %s (errno=%d %s)\n", id, msg, errno, strerror(errno)); \
		check_fail++; \
		return -1; \
	} \
} while (0)

#define PASS(id, msg) printf("[PASS] %s: %s\n", id, msg)

static int tc01_devices_and_lseek(void)
{
	drain_nonblock(DEV0);
	drain_nonblock(DEV1);

	int fd0w = open(DEV0, O_WRONLY);
	int fd1r = open(DEV1, O_RDONLY | O_NONBLOCK);
	int fd0r = open(DEV0, O_RDONLY | O_NONBLOCK);
	EXPECT(fd0w >= 0 && fd1r >= 0 && fd0r >= 0, "TC01", "open devices failed");

	errno = 0;
	off_t off = lseek(fd0r, 0, SEEK_SET);
	EXPECT(off == -1 && errno == ESPIPE, "TC01", "lseek did not return -ESPIPE");

	const char *msg = "hello-dev0";
	EXPECT(write(fd0w, msg, strlen(msg)) == (ssize_t)strlen(msg), "TC01", "write dev0 failed");

	char buf[64] = {0};
	errno = 0;
	EXPECT(read(fd1r, buf, sizeof(buf)) == 0, "TC01", "dev1 leaked data from dev0");
	EXPECT(read(fd0r, buf, sizeof(buf)) == (ssize_t)strlen(msg) &&
	       memcmp(buf, msg, strlen(msg)) == 0, "TC01", "dev0 read mismatch");

	close(fd0w); close(fd1r); close(fd0r);
	PASS("TC01", "2 devices exist, independent, lseek returns ESPIPE");
	return 0;
}

static int tc02_fifo_read(void)
{
	drain_nonblock(DEV0);
	int fd = open(DEV0, O_RDWR);
	EXPECT(fd >= 0, "TC02", "open failed");

	const char *data = "ABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789";
	size_t n = strlen(data);
	EXPECT(write(fd, data, n) == (ssize_t)n, "TC02", "write failed");

	char out[64] = {0};
	size_t pos = 0;
	while (pos < n) {
		ssize_t r = read(fd, out + pos, 7);
		EXPECT(r > 0, "TC02", "read chunk failed");
		pos += (size_t)r;
	}
	EXPECT(memcmp(data, out, n) == 0, "TC02", "FIFO order mismatch");
	close(fd);
	PASS("TC02", "read() returns bytes in FIFO order and removes them");
	return 0;
}

struct block_arg {
	int fd;
	long long wake_ms;
	ssize_t ret;
	int err;
	char buf[64];
};

static void *blocker_read(void *a)
{
	struct block_arg *ba = a;
	ba->ret = read(ba->fd, ba->buf, sizeof(ba->buf));
	ba->err = errno;
	ba->wake_ms = now_ms();
	return NULL;
}

static int tc03_blocking_read(void)
{
	drain_nonblock(DEV0);
	int fdw = open(DEV0, O_WRONLY);
	int fdr = open(DEV0, O_RDONLY);
	EXPECT(fdw >= 0 && fdr >= 0, "TC03", "open failed");

	struct block_arg ba = { .fd = fdr };
	pthread_t th;
	long long t0 = now_ms();
	pthread_create(&th, NULL, blocker_read, &ba);

	usleep(250000);
	const char *msg = "wake-reader";
	EXPECT(write(fdw, msg, strlen(msg)) == (ssize_t)strlen(msg), "TC03", "write wake failed");
	pthread_join(th, NULL);

	EXPECT(ba.wake_ms - t0 >= 200, "TC03", "reader did not block");
	EXPECT(ba.ret == (ssize_t)strlen(msg) && memcmp(ba.buf, msg, strlen(msg)) == 0,
	       "TC03", "reader got wrong data");

	close(fdw); close(fdr);
	PASS("TC03", "read() blocks when empty with writer open, wakes on write");
	return 0;
}

static int tc04_eof(void)
{
	drain_nonblock(DEV0);
	int fdr = open(DEV0, O_RDONLY);
	EXPECT(fdr >= 0, "TC04", "open failed");

	char buf[16];
	ssize_t r = read(fdr, buf, sizeof(buf));
	EXPECT(r == 0, "TC04", "expected EOF (0) with no writers open");
	close(fdr);
	PASS("TC04", "read() returns 0 (EOF) when empty and no writer open");
	return 0;
}

static int tc05_partial_write(void)
{
	drain_nonblock(DEV0);
	int fdw = open(DEV0, O_WRONLY | O_NONBLOCK);
	EXPECT(fdw >= 0, "TC05", "open failed");

	char big[CAP_DEFAULT];
	memset(big, 'A', sizeof(big));
	ssize_t w1 = write(fdw, big, CAP_DEFAULT - 100);
	EXPECT(w1 == CAP_DEFAULT - 100, "TC05", "initial write failed");

	ssize_t w2 = write(fdw, big, 250);
	EXPECT(w2 == 100, "TC05", "expected partial write of 100 bytes");

	close(fdw);
	drain_nonblock(DEV0);
	PASS("TC05", "write() (>64B) stores as many bytes as fit and returns count");
	return 0;
}

static void *blocker_write(void *a)
{
	struct block_arg *ba = a;
	ba->ret = write(ba->fd, ba->buf, 32);
	ba->err = errno;
	ba->wake_ms = now_ms();
	return NULL;
}

static int tc06_blocking_write(void)
{
	drain_nonblock(DEV0);
	int fdw = open(DEV0, O_WRONLY);
	int fdr = open(DEV0, O_RDONLY);
	EXPECT(fdw >= 0 && fdr >= 0, "TC06", "open failed");

	char big[CAP_DEFAULT];
	memset(big, 'B', sizeof(big));
	EXPECT(write(fdw, big, CAP_DEFAULT) == CAP_DEFAULT, "TC06", "fill buffer failed");

	struct block_arg ba = { .fd = fdw };
	memset(ba.buf, 'C', sizeof(ba.buf));
	pthread_t th;
	long long t0 = now_ms();
	pthread_create(&th, NULL, blocker_write, &ba);

	usleep(250000);
	char tmp[64];
	EXPECT(read(fdr, tmp, sizeof(tmp)) == 64, "TC06", "reader failed to free space");
	pthread_join(th, NULL);

	EXPECT(ba.wake_ms - t0 >= 200, "TC06", "writer did not block on full buffer");
	EXPECT(ba.ret == 32, "TC06", "writer did not finish after space freed");

	close(fdw); close(fdr);
	drain_nonblock(DEV0);
	PASS("TC06", "write() blocks when full, wakes when reader frees space");
	return 0;
}

struct atomic_warg {
	int wid;
	int count;
	int fd;
};

static void *atomic_writer(void *a)
{
	struct atomic_warg *wa = a;
	int fd = wa->fd;
	if (fd < 0) return (void *)-1;
	for (int i = 0; i < wa->count; i++) {
		struct packet p;
		p.magic = PKT_MAGIC;
		p.writer_id = (uint32_t)wa->wid;
		p.seq = (uint64_t)i;
		memset(p.payload, (uint8_t)('A' + wa->wid), sizeof(p.payload));
		p.checksum = calc_csum(&p);
		if (write(fd, &p, sizeof(p)) != (ssize_t)sizeof(p)) {
			close(fd);
			return (void *)-1;
		}
	}
	close(fd);
	return NULL;
}

static int tc07_atomic_write_64(void)
{
	drain_nonblock(DEV0);
	int fdr = open(DEV0, O_RDONLY);
	EXPECT(fdr >= 0, "TC07", "open reader failed");

	pthread_t wt[4];
	struct atomic_warg wa[4];
	const int per_writer = 2000;
	for (int i = 0; i < 4; i++) {
		wa[i].wid = i;
		wa[i].count = per_writer;
		wa[i].fd = open(DEV0, O_WRONLY);
		EXPECT(wa[i].fd >= 0, "TC07", "open writer failed");
		pthread_create(&wt[i], NULL, atomic_writer, &wa[i]);
	}

	int total = 0, bad = 0;
	struct packet p;
	while (1) {
		ssize_t r = read(fdr, &p, sizeof(p));
		if (r == 0) break;
		if (r != (ssize_t)sizeof(p) || p.magic != PKT_MAGIC ||
		    p.checksum != calc_csum(&p) || p.writer_id >= 4) {
			bad++;
			continue;
		}
		total++;
	}
	for (int i = 0; i < 4; i++)
		pthread_join(wt[i], NULL);
	close(fdr);

	EXPECT(bad == 0 && total == 4 * per_writer, "TC07",
	       "atomic 64B packets corrupted or lost");
	PASS("TC07", "write() <= 64B is atomic, no interleaving across 4 writers");
	return 0;
}

static int tc08_nonblock(void)
{
	drain_nonblock(DEV0);
	int fd = open(DEV0, O_RDWR | O_NONBLOCK);
	EXPECT(fd >= 0, "TC08", "open failed");

	char buf[CAP_DEFAULT];
	errno = 0;
	EXPECT(read(fd, buf, 16) == -1 && errno == EAGAIN, "TC08", "read on empty did not return EAGAIN");

	memset(buf, 'X', sizeof(buf));
	EXPECT(write(fd, buf, CAP_DEFAULT) == CAP_DEFAULT, "TC08", "fill failed");

	errno = 0;
	EXPECT(write(fd, buf, 16) == -1 && errno == EAGAIN, "TC08", "write on full did not return EAGAIN");

	close(fd);
	drain_nonblock(DEV0);
	PASS("TC08", "O_NONBLOCK returns -EAGAIN when read/write would sleep");
	return 0;
}

static int tc09_signal(void)
{
	drain_nonblock(DEV0);
	struct sigaction sa;
	memset(&sa, 0, sizeof(sa));
	sa.sa_handler = sig_handler;
	sigaction(SIGUSR1, &sa, NULL); /* Không đặt SA_RESTART */

	int fdw = open(DEV0, O_WRONLY);
	int fdr = open(DEV0, O_RDONLY);
	EXPECT(fdw >= 0 && fdr >= 0, "TC09", "open failed");

	struct block_arg ba = { .fd = fdr };
	pthread_t th;
	pthread_create(&th, NULL, blocker_read, &ba);
	usleep(150000);
	pthread_kill(th, SIGUSR1);
	pthread_join(th, NULL);
	EXPECT(ba.ret == -1 && ba.err == EINTR, "TC09", "read did not abort with EINTR on signal");

	char big[CAP_DEFAULT];
	memset(big, 'Z', sizeof(big));
	EXPECT(write(fdw, big, CAP_DEFAULT) == CAP_DEFAULT, "TC09", "fill failed");

	struct block_arg baw = { .fd = fdw };
	pthread_create(&th, NULL, blocker_write, &baw);
	usleep(150000);
	pthread_kill(th, SIGUSR1);
	pthread_join(th, NULL);
	EXPECT(baw.ret == -1 && baw.err == EINTR, "TC09", "write did not abort with EINTR on signal");

	close(fdw); close(fdr);
	drain_nonblock(DEV0);
	PASS("TC09", "signal interrupts sleeping read()/write() (ERESTARTSYS->EINTR)");
	return 0;
}

static int tc10_efault(void)
{
	drain_nonblock(DEV0);
	int fd = open(DEV0, O_RDWR | O_NONBLOCK);
	EXPECT(fd >= 0, "TC10", "open failed");

	const char *ok = "KEEPME!";
	EXPECT(write(fd, ok, strlen(ok)) == (ssize_t)strlen(ok), "TC10", "seed write failed");

	errno = 0;
	EXPECT(write(fd, (const void *)0xdeadbeef, 16) == -1 && errno == EFAULT,
	       "TC10", "bad write ptr did not return EFAULT");
	errno = 0;
	EXPECT(read(fd, (void *)0xdeadbeef, 16) == -1 && errno == EFAULT,
	       "TC10", "bad read ptr did not return EFAULT");

	char out[32] = {0};
	EXPECT(read(fd, out, sizeof(out)) == (ssize_t)strlen(ok) &&
	       memcmp(out, ok, strlen(ok)) == 0, "TC10", "buffer changed after EFAULT");

	close(fd);
	PASS("TC10", "invalid user pointers return -EFAULT without altering buffer");
	return 0;
}

static int tc11_poll(void)
{
	drain_nonblock(DEV0);
	int fd = open(DEV0, O_RDWR | O_NONBLOCK);
	EXPECT(fd >= 0, "TC11", "open failed");

	struct pollfd pfd = { .fd = fd, .events = POLLIN | POLLOUT };
	EXPECT(poll(&pfd, 1, 100) == 1 && (pfd.revents & POLLOUT) && !(pfd.revents & POLLIN),
	       "TC11", "empty buffer should be writable only");

	char buf[CAP_DEFAULT];
	memset(buf, 'P', sizeof(buf));
	EXPECT(write(fd, buf, 100) == 100, "TC11", "write 100 failed");
	pfd.revents = 0;
	EXPECT(poll(&pfd, 1, 100) == 1 && (pfd.revents & POLLIN) && (pfd.revents & POLLOUT),
	       "TC11", "partial buffer should be both readable and writable");

	EXPECT(write(fd, buf, CAP_DEFAULT - 100) == CAP_DEFAULT - 100, "TC11", "fill failed");
	pfd.revents = 0;
	EXPECT(poll(&pfd, 1, 100) == 1 && (pfd.revents & POLLIN) && !(pfd.revents & POLLOUT),
	       "TC11", "full buffer should be readable only");

	close(fd);
	drain_nonblock(DEV0);
	PASS("TC11", "poll() reports POLLIN/POLLOUT accurately in all 3 states");
	return 0;
}

/* --- TC13: Stress test >= 4W / 4R, >= 60s --- */
static pthread_mutex_t stats_lock = PTHREAD_MUTEX_INITIALIZER;
static uint64_t written_count[N_WRITERS];
static uint8_t *seen[N_WRITERS];
static uint64_t stress_bad = 0, stress_dup = 0, stress_read = 0, stress_short = 0;
static volatile int stress_stop = 0;
static int stress_deadline_sec = 60;

static void *stress_writer(void *a)
{
	int wid = *(int *)a;
	int fd = open(DEV0, O_WRONLY);
	if (fd < 0) return (void *)-1;
	long long end = now_ms() + (long long)stress_deadline_sec * 1000LL;
	uint64_t seq = 0;

	while (now_ms() < end && seq < MAX_SEQ_TRACK) {
		struct packet p;
		p.magic = PKT_MAGIC;
		p.writer_id = (uint32_t)wid;
		p.seq = seq;
		memset(p.payload, (uint8_t)(wid * 31 + (seq & 0xff)), sizeof(p.payload));
		p.checksum = calc_csum(&p);

		ssize_t w = write(fd, &p, sizeof(p));
		if (w != (ssize_t)sizeof(p)) {
			pthread_mutex_lock(&stats_lock);
			stress_bad++;
			pthread_mutex_unlock(&stats_lock);
			break;
		}
		seq++;
	}
	pthread_mutex_lock(&stats_lock);
	written_count[wid] = seq;
	pthread_mutex_unlock(&stats_lock);
	close(fd);
	return NULL;
}

static void *stress_reader(void *a)
{
	(void)a;
	int fd = open(DEV0, O_RDONLY);
	if (fd < 0) return (void *)-1;

	struct packet p;
	while (1) {
		ssize_t r = read(fd, &p, sizeof(p));
		if (r == 0)
			break;
		if (r < 0) {
			if (errno == EINTR) continue;
			pthread_mutex_lock(&stats_lock);
			stress_bad++;
			pthread_mutex_unlock(&stats_lock);
			break;
		}
		if (r != (ssize_t)sizeof(p)) {
			pthread_mutex_lock(&stats_lock);
			stress_short++;
			pthread_mutex_unlock(&stats_lock);
			continue;
		}
		if (p.magic != PKT_MAGIC || p.writer_id >= N_WRITERS ||
		    p.seq >= MAX_SEQ_TRACK || p.checksum != calc_csum(&p)) {
			pthread_mutex_lock(&stats_lock);
			stress_bad++;
			pthread_mutex_unlock(&stats_lock);
			continue;
		}
		pthread_mutex_lock(&stats_lock);
		if (seen[p.writer_id][p.seq])
			stress_dup++;
		else
			seen[p.writer_id][p.seq] = 1;
		stress_read++;
		pthread_mutex_unlock(&stats_lock);
	}
	close(fd);
	return NULL;
}

static int tc13_stress(int secs)
{
	drain_nonblock(DEV0);
	stress_deadline_sec = secs;
	stress_bad = stress_dup = stress_read = stress_short = 0;
	stress_stop = 0;

	for (int i = 0; i < N_WRITERS; i++) {
		written_count[i] = 0;
		seen[i] = calloc(MAX_SEQ_TRACK, 1);
	}

	pthread_t wt[N_WRITERS], rt[N_READERS];
	int wid[N_WRITERS];

	printf("[INFO] TC13: running stress test (%dW/%dR) for %ds...\n",
	       N_WRITERS, N_READERS, secs);
	fflush(stdout);

	int hold_w = open(DEV0, O_WRONLY);
	for (int i = 0; i < N_READERS; i++)
		pthread_create(&rt[i], NULL, stress_reader, NULL);
	for (int i = 0; i < N_WRITERS; i++) {
		wid[i] = i;
		pthread_create(&wt[i], NULL, stress_writer, &wid[i]);
	}

	for (int i = 0; i < N_WRITERS; i++)
		pthread_join(wt[i], NULL);
	if (hold_w >= 0) close(hold_w);
	for (int i = 0; i < N_READERS; i++)
		pthread_join(rt[i], NULL);

	uint64_t total_written = 0, missing = 0;
	for (int i = 0; i < N_WRITERS; i++) {
		total_written += written_count[i];
		for (uint64_t s = 0; s < written_count[i]; s++) {
			if (!seen[i][s]) missing++;
		}
		free(seen[i]);
	}

	printf("[INFO] TC13: written=%llu read=%llu missing=%llu dup=%llu bad=%llu short=%llu\n",
	       (unsigned long long)total_written,
	       (unsigned long long)stress_read,
	       (unsigned long long)missing,
	       (unsigned long long)stress_dup,
	       (unsigned long long)stress_bad,
	       (unsigned long long)stress_short);

	if (total_written == 0 || missing || stress_dup || stress_bad || stress_short ||
	    stress_read != total_written) {
		printf("[FAIL] TC13: stress test detected data corruption/loss/duplication\n");
		check_fail++;
		return -1;
	}
	PASS("TC13", "all packets delivered exactly once without corruption");
	return 0;
}

int main(int argc, char **argv)
{
	int stress_sec = 60;
	if (argc >= 2 && strcmp(argv[1], "stress") == 0) {
		if (argc >= 3) stress_sec = atoi(argv[2]);
		return tc13_stress(stress_sec) == 0 ? 0 : 1;
	}
	if (argc >= 2)
		stress_sec = atoi(argv[1]);

	tc01_devices_and_lseek();
	tc02_fifo_read();
	tc03_blocking_read();
	tc04_eof();
	tc05_partial_write();
	tc06_blocking_write();
	tc07_atomic_write_64();
	tc08_nonblock();
	tc09_signal();
	tc10_efault();
	tc11_poll();
	tc13_stress(stress_sec);

	printf("\nSummary: %s (failures=%d)\n", check_fail == 0 ? "ALL PASSED" : "FAILED", check_fail);
	return check_fail == 0 ? 0 : 1;
}
