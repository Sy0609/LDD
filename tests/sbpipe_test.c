// SPDX-License-Identifier: GPL-2.0
/*
 * sbpipe_test.c - bo test cho driver sbpipe.
 *
 *   sbpipe_test <testcase> [tham so]
 *
 * Moi test case in ra cac dong "[TCxx] ..." va ket thuc voi
 * "[TCxx] PASS" (ma thoat 0) hoac "[TCxx] FAIL" (ma thoat 1).
 * Mot watchdog thread giet tien trinh (ma thoat 2) neu test bi treo,
 * vi du khi driver ngu trong luc giu lock.
 */
#define _GNU_SOURCE
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <stdarg.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/time.h>
#include <time.h>
#include <unistd.h>

#define DEV0		"/dev/sbpipe0"
#define DEV1		"/dev/sbpipe1"
#define ATOMIC_MAX	64
#define MIN(a, b)	((a) < (b) ? (a) : (b))

static const char *tc_id = "TC??";
/* dia chi user khong hop le; volatile de gcc khong bat loi luc bien dich */
static void *volatile bad_ptr = (void *)8;
static int failures;

/* ------------------------------------------------------------------ */
/* tien ich chung                                                      */
/* ------------------------------------------------------------------ */

static void logmsg(const char *fmt, ...)
{
	va_list ap;

	printf("[%s] ", tc_id);
	va_start(ap, fmt);
	vprintf(fmt, ap);
	va_end(ap);
	printf("\n");
	fflush(stdout);
}

#define CHECK(cond, ...)						\
	do {								\
		if (cond) {						\
			logmsg("  ok   : " __VA_ARGS__);		\
		} else {						\
			logmsg("  FAIL : " __VA_ARGS__);		\
			failures++;					\
		}							\
	} while (0)

static long long now_ms(void)
{
	struct timespec ts;

	clock_gettime(CLOCK_MONOTONIC, &ts);
	return (long long)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}

static void msleep(int ms)
{
	struct timespec ts = { ms / 1000, (long)(ms % 1000) * 1000000L };

	while (nanosleep(&ts, &ts) && errno == EINTR)
		;
}

static int xopen(const char *path, int flags)
{
	int fd = open(path, flags);

	if (fd < 0) {
		logmsg("open(%s) failed: %s", path, strerror(errno));
		exit(1);
	}
	return fd;
}

static unsigned int get_capacity(void)
{
	FILE *f = fopen("/sys/module/sbpipe/parameters/capacity", "r");
	unsigned int cap = 4096;

	if (f) {
		if (fscanf(f, "%u", &cap) != 1)
			cap = 4096;
		fclose(f);
	}
	return cap;
}

/* doc het du lieu con lai (fd phai la O_NONBLOCK), tra ve so byte */
static size_t drain(int fd)
{
	char buf[4096];
	size_t total = 0;
	ssize_t r;

	while ((r = read(fd, buf, sizeof(buf))) > 0)
		total += r;
	return total;
}

/* ghi day buffer bang mau i & 0xff, fd phai la O_NONBLOCK */
static size_t fill_full(int fd)
{
	unsigned char buf[256];
	size_t total = 0;
	ssize_t r;
	int i;

	for (;;) {
		for (i = 0; i < (int)sizeof(buf); i++)
			buf[i] = (unsigned char)(total + i);
		r = write(fd, buf, sizeof(buf));
		if (r <= 0) {
			/* phan cuoi < 64 byte: ghi tung byte */
			r = write(fd, buf, 1);
			if (r <= 0)
				break;
		}
		total += r;
	}
	return total;
}

/*
 * In stack trong kernel cua moi thread (can root): cho biet thread bi treo
 * dang ngu o ham nao cua driver. Bo qua dong cua chinh watchdog.
 */
static void dump_task_stacks(void)
{
	char path[300], line[256];
	pid_t self = getpid();
	DIR *d = opendir("/proc/self/task");
	struct dirent *e;

	if (!d)
		return;
	while ((e = readdir(d))) {
		FILE *f;

		if (e->d_name[0] == '.')
			continue;
		snprintf(path, sizeof(path), "/proc/%d/task/%s/stack",
			 self, e->d_name);
		f = fopen(path, "r");
		if (!f)
			continue;
		if (!fgets(line, sizeof(line), f) || strstr(line, "hrtimer_nanosleep") ||
		    strstr(line, "do_nanosleep")) {
			fclose(f);
			continue;	/* thread dang sleep() (watchdog) */
		}
		printf("[%s]   stack cua tid %s:\n", tc_id, e->d_name);
		do {
			printf("[%s]     %s", tc_id, line);
		} while (fgets(line, sizeof(line), f));
		fclose(f);
	}
	closedir(d);
}

/* watchdog: test treo qua 'secs' giay -> FAIL, thoat ma 2 */
static void *watchdog_fn(void *arg)
{
	int secs = (int)(intptr_t)arg;
	sigset_t all;

	/* tin hieu cua test (SIGALRM, SIGUSR1) khong duoc roi vao thread nay */
	sigfillset(&all);
	pthread_sigmask(SIG_BLOCK, &all, NULL);
	sleep(secs);
	printf("[%s] FAIL : watchdog timeout sau %d s (test bi treo)\n",
	       tc_id, secs);
	dump_task_stacks();
	printf("[%s] FAIL\n", tc_id);
	fflush(stdout);
	_exit(2);
	return NULL;
}

static void start_watchdog(int secs)
{
	pthread_t t;

	pthread_create(&t, NULL, watchdog_fn, (void *)(intptr_t)secs);
	pthread_detach(t);
}

static int finish(void)
{
	logmsg("%s", failures ? "FAIL" : "PASS");
	return failures ? 1 : 0;
}

/* xorshift32 cho du lieu gia ngau nhien co the tai tao */
static uint32_t xs32(uint32_t *s)
{
	uint32_t x = *s;

	x ^= x << 13;
	x ^= x >> 17;
	x ^= x << 5;
	*s = x;
	return x;
}

/* ------------------------------------------------------------------ */
/* luong doc/ghi chay nen, dung cho test chan (blocking)               */
/* ------------------------------------------------------------------ */

struct io_job {
	int fd;
	int is_write;
	size_t len;
	char buf[8192];
	volatile int done;
	ssize_t ret;
	int err;
	long long t_start, t_end;
};

static void *io_thread(void *arg)
{
	struct io_job *j = arg;

	j->t_start = now_ms();
	if (j->is_write)
		j->ret = write(j->fd, j->buf, j->len);
	else
		j->ret = read(j->fd, j->buf, j->len);
	j->err = errno;
	j->t_end = now_ms();
	__atomic_store_n(&j->done, 1, __ATOMIC_SEQ_CST);
	return NULL;
}

static int wait_done(struct io_job *j, int timeout_ms)
{
	long long dl = now_ms() + timeout_ms;

	while (!__atomic_load_n(&j->done, __ATOMIC_SEQ_CST)) {
		if (now_ms() > dl)
			return 0;
		msleep(5);
	}
	return 1;
}

/* ------------------------------------------------------------------ */
/* TC02: lseek -> ESPIPE (thiet bi la stream)                          */
/* ------------------------------------------------------------------ */

static int tc_lseek(void)
{
	int fd = xopen(DEV0, O_RDWR | O_NONBLOCK);
	char c;
	off_t r;

	r = lseek(fd, 0, SEEK_SET);
	CHECK(r == -1 && errno == ESPIPE, "lseek(SEEK_SET) = %lld, errno=%s",
	      (long long)r, strerror(errno));
	r = lseek(fd, 1, SEEK_CUR);
	CHECK(r == -1 && errno == ESPIPE, "lseek(SEEK_CUR) = %lld, errno=%s",
	      (long long)r, strerror(errno));
	r = lseek(fd, 0, SEEK_END);
	CHECK(r == -1 && errno == ESPIPE, "lseek(SEEK_END) = %lld, errno=%s",
	      (long long)r, strerror(errno));
	r = pread(fd, &c, 1, 0);
	CHECK(r == -1 && errno == ESPIPE, "pread() = %lld, errno=%s",
	      (long long)r, strerror(errno));
	close(fd);
	return finish();
}

/* ------------------------------------------------------------------ */
/* TC03: read() co du lieu -> toi da so byte yeu cau, FIFO, xoa khoi buf */
/* ------------------------------------------------------------------ */

static int tc_read_fifo(void)
{
	int fd = xopen(DEV0, O_RDWR | O_NONBLOCK);
	char buf[128];
	ssize_t r;

	drain(fd);
	r = write(fd, "ABCDEFGHIJ", 10);
	CHECK(r == 10, "write(\"ABCDEFGHIJ\") = %zd", r);

	memset(buf, 0, sizeof(buf));
	r = read(fd, buf, 4);
	CHECK(r == 4 && !memcmp(buf, "ABCD", 4),
	      "read(4) = %zd \"%.*s\" (mong doi 4 \"ABCD\")", r, (int)(r > 0 ? r : 0), buf);

	memset(buf, 0, sizeof(buf));
	r = read(fd, buf, 100);
	CHECK(r == 6 && !memcmp(buf, "EFGHIJ", 6),
	      "read(100) = %zd \"%.*s\" (mong doi 6 \"EFGHIJ\")", r, (int)(r > 0 ? r : 0), buf);

	r = read(fd, buf, 1);
	CHECK(r == -1 && errno == EAGAIN,
	      "read() lan 3 = %zd errno=%s: du lieu da bi xoa khoi buffer",
	      r, strerror(errno));
	close(fd);
	return finish();
}

/* ------------------------------------------------------------------ */
/* TC04: read() buffer rong, con writer -> ngu cho den khi co du lieu   */
/* ------------------------------------------------------------------ */

static int tc_read_block(void)
{
	int fw = xopen(DEV0, O_WRONLY);
	int fr = xopen(DEV0, O_RDONLY);
	static struct io_job j;
	pthread_t t;
	ssize_t w;

	j.fd = fr;
	j.len = 16;
	pthread_create(&t, NULL, io_thread, &j);

	msleep(500);
	CHECK(!j.done, "sau 500 ms reader van dang ngu (done=%d)", j.done);

	w = write(fw, "hi", 2);
	CHECK(w == 2, "writer ghi 2 byte = %zd", w);
	CHECK(wait_done(&j, 2000), "reader duoc danh thuc trong 2 s");
	pthread_join(t, NULL);
	CHECK(j.ret == 2 && !memcmp(j.buf, "hi", 2),
	      "read() tra ve %zd \"%.2s\", da ngu %lld ms",
	      j.ret, j.buf, j.t_end - j.t_start);
	CHECK(j.t_end - j.t_start >= 400, "thoi gian ngu >= 400 ms");
	close(fr);
	close(fw);
	return finish();
}

/* ------------------------------------------------------------------ */
/* TC05: read() buffer rong, khong con writer -> 0 (EOF)               */
/* ------------------------------------------------------------------ */

static int tc_read_eof(void)
{
	static struct io_job j;
	char buf[16];
	long long t0;
	pthread_t t;
	ssize_t r;
	int fr, fw;

	/* (a) chi co reader */
	fr = xopen(DEV0, O_RDONLY);
	t0 = now_ms();
	r = read(fr, buf, sizeof(buf));
	CHECK(r == 0 && now_ms() - t0 < 200,
	      "(a) khong co writer: read() = %zd sau %lld ms", r, now_ms() - t0);

	/* (b) reader dang ngu, writer cuoi cung dong -> reader nhan EOF */
	fw = xopen(DEV0, O_WRONLY);
	j.fd = fr;
	j.len = 16;
	pthread_create(&t, NULL, io_thread, &j);
	msleep(300);
	CHECK(!j.done, "(b) reader ngu khi writer con mo");
	close(fw);
	CHECK(wait_done(&j, 2000), "(b) reader thuc day khi writer dong");
	pthread_join(t, NULL);
	CHECK(j.ret == 0, "(b) read() = %zd (mong doi 0)", j.ret);

	/* (c) con du lieu khi writer dong: doc het roi moi EOF */
	fw = xopen(DEV0, O_WRONLY);
	r = write(fw, "xy", 2);
	close(fw);
	r = read(fr, buf, sizeof(buf));
	CHECK(r == 2, "(c) du lieu con lai van doc duoc: read() = %zd", r);
	r = read(fr, buf, sizeof(buf));
	CHECK(r == 0, "(c) sau khi doc het: read() = %zd (EOF)", r);
	close(fr);
	return finish();
}

/* ------------------------------------------------------------------ */
/* TC06: write() con cho -> luu nhieu nhat co the, tra so byte da luu   */
/* ------------------------------------------------------------------ */

static int tc_write_partial(void)
{
	unsigned int cap = get_capacity();
	int fd = xopen(DEV0, O_RDWR | O_NONBLOCK);
	unsigned char *wbuf = malloc(cap + 256), *rbuf = malloc(cap + 256);
	size_t i, got;
	ssize_t r;

	drain(fd);
	for (i = 0; i < cap + 256; i++)
		wbuf[i] = (unsigned char)(i * 7 + 3);

	r = write(fd, wbuf, cap - 100);
	CHECK(r == (ssize_t)cap - 100, "write(%u) = %zd", cap - 100, r);
	r = write(fd, wbuf + cap - 100, 200);
	CHECK(r == 100, "write(200) khi con 100 byte trong = %zd (mong doi 100)", r);
	r = write(fd, wbuf, 1);
	CHECK(r == -1 && errno == EAGAIN, "buffer day: write(1) = %zd errno=%s",
	      r, strerror(errno));

	got = 0;
	while (got < cap + 256 &&
	       (r = read(fd, rbuf + got, MIN(1000, cap + 256 - got))) > 0)
		got += r;
	CHECK(got == cap && !memcmp(rbuf, wbuf, cap),
	      "doc lai %zu byte, noi dung khop dung thu tu", got);
	free(wbuf);
	free(rbuf);
	close(fd);
	return finish();
}

/* ------------------------------------------------------------------ */
/* TC07: write() buffer day -> ngu cho den khi reader giai phong cho    */
/* ------------------------------------------------------------------ */

static int tc_write_block(void)
{
	int fr = xopen(DEV0, O_RDONLY | O_NONBLOCK);
	int fwn = xopen(DEV0, O_WRONLY | O_NONBLOCK);
	int fw = xopen(DEV0, O_WRONLY);
	static struct io_job j1, j2;
	char buf[256];
	pthread_t t;
	size_t filled;
	ssize_t r;

	drain(fr);
	filled = fill_full(fwn);
	logmsg("da ghi day buffer: %zu byte", filled);

	/* (a) khoi nho (10 byte <= 64) */
	j1.fd = fw;
	j1.is_write = 1;
	j1.len = 10;
	memset(j1.buf, 'w', 10);
	pthread_create(&t, NULL, io_thread, &j1);
	msleep(500);
	CHECK(!j1.done, "(a) writer 10 byte dang ngu khi buffer day");
	r = read(fr, buf, 10);
	CHECK(r == 10, "(a) reader doc 10 byte = %zd", r);
	CHECK(wait_done(&j1, 2000), "(a) writer duoc danh thuc");
	pthread_join(t, NULL);
	CHECK(j1.ret == 10, "(a) write() tra ve %zd sau %lld ms",
	      j1.ret, j1.t_end - j1.t_start);

	/* (b) khoi lon (1000 byte > 64): thuc day khi co >= 1 byte trong */
	j2.fd = fw;
	j2.is_write = 1;
	j2.len = 1000;
	memset(j2.buf, 'W', 1000);
	pthread_create(&t, NULL, io_thread, &j2);
	msleep(500);
	CHECK(!j2.done, "(b) writer 1000 byte dang ngu khi buffer day");
	r = read(fr, buf, 100);
	CHECK(r == 100, "(b) reader doc 100 byte = %zd", r);
	CHECK(wait_done(&j2, 2000), "(b) writer duoc danh thuc");
	pthread_join(t, NULL);
	CHECK(j2.ret == 100, "(b) write(1000) tra ve %zd (= so cho trong)", j2.ret);

	drain(fr);
	close(fw);
	close(fwn);
	close(fr);
	return finish();
}

/* ------------------------------------------------------------------ */
/* TC08: write() <= 64 byte khong bao gio xen ke voi writer khac        */
/* ------------------------------------------------------------------ */

#define T8_WRITERS 4

struct t8_writer {
	int id;
	int fd;
	volatile int *stop;
	unsigned long records;
	int errors;
};

static void *t8_writer_fn(void *arg)
{
	struct t8_writer *w = arg;
	uint32_t seed = 0x9e3779b9u * (w->id + 1);
	unsigned char rec[ATOMIC_MAX];
	ssize_t r;

	while (!*w->stop) {
		int len = 3 + xs32(&seed) % (ATOMIC_MAX - 2);	/* 3..64 */

		memset(rec, 'A' + w->id, len);
		rec[0] = (unsigned char)w->id;
		rec[1] = (unsigned char)len;
		r = write(w->fd, rec, len);
		if (r != len) {
			w->errors++;
			break;
		}
		w->records++;
	}
	close(w->fd);
	return NULL;
}

static int tc_atomic(int secs)
{
	struct t8_writer w[T8_WRITERS];
	pthread_t tw[T8_WRITERS];
	volatile int stop = 0;
	unsigned long parsed = 0, per[T8_WRITERS] = { 0 }, total = 0;
	unsigned char rec[ATOMIC_MAX + 1];
	int bad = 0, pos = 0, need = 2, i, fr;
	uint32_t seed = 12345;
	unsigned char buf[512];
	ssize_t r;

	fr = xopen(DEV0, O_RDONLY);
	for (i = 0; i < T8_WRITERS; i++) {
		w[i].id = i;
		w[i].fd = xopen(DEV0, O_WRONLY);
		w[i].stop = &stop;
		w[i].records = 0;
		w[i].errors = 0;
	}
	for (i = 0; i < T8_WRITERS; i++)
		pthread_create(&tw[i], NULL, t8_writer_fn, &w[i]);

	long long end = now_ms() + secs * 1000LL;
	int stopped = 0;

	/* reader doc kich thuoc ngau nhien 1..300 byte va phan tich tung khoi */
	for (;;) {
		if (!stopped && now_ms() > end) {
			stop = 1;
			stopped = 1;
		}
		r = read(fr, buf, 1 + xs32(&seed) % 300);
		if (r <= 0)
			break;			/* EOF: moi writer da dong */
		for (ssize_t k = 0; k < r; k++) {
			rec[pos++] = buf[k];
			if (pos == 2) {
				if (rec[0] >= T8_WRITERS || rec[1] < 3 ||
				    rec[1] > ATOMIC_MAX) {
					bad++;
					pos = 0;
					continue;
				}
				need = rec[1];
			}
			if (pos >= 2 && pos == need) {
				for (int m = 2; m < need; m++)
					if (rec[m] != 'A' + rec[0]) {
						bad++;
						break;
					}
				per[rec[0]]++;
				parsed++;
				pos = 0;
				need = 2;
			}
		}
	}
	for (i = 0; i < T8_WRITERS; i++) {
		pthread_join(tw[i], NULL);
		total += w[i].records;
		CHECK(w[i].errors == 0 && per[i] == w[i].records,
		      "writer %d: ghi %lu khoi, reader nhan %lu khoi nguyen ven",
		      i, w[i].records, per[i]);
	}
	CHECK(bad == 0, "so khoi bi tron lan / sai cau truc: %d", bad);
	CHECK(pos == 0, "khong con khoi do dang o cuoi luong (pos=%d)", pos);
	CHECK(parsed == total && total > 0, "tong: ghi %lu, doc %lu khoi", total, parsed);
	close(fr);
	return finish();
}

/* ------------------------------------------------------------------ */
/* TC09: O_NONBLOCK -> -EAGAIN khi le ra phai ngu                       */
/* ------------------------------------------------------------------ */

static int tc_nonblock(void)
{
	int fr = xopen(DEV0, O_RDONLY | O_NONBLOCK);
	int fw = xopen(DEV0, O_WRONLY | O_NONBLOCK);
	unsigned int cap = get_capacity();
	char buf[ATOMIC_MAX];
	size_t filled, got;
	ssize_t r;

	drain(fr);
	r = read(fr, buf, 1);
	CHECK(r == -1 && errno == EAGAIN, "buffer rong: read() = %zd errno=%s",
	      r, strerror(errno));

	filled = fill_full(fw);
	CHECK(filled == cap, "ghi day buffer: %zu byte (capacity=%u)", filled, cap);
	r = write(fw, "x", 1);
	CHECK(r == -1 && errno == EAGAIN, "buffer day: write(1) = %zd errno=%s",
	      r, strerror(errno));

	r = read(fr, buf, 10);
	CHECK(r == 10, "giai phong 10 byte: read(10) = %zd", r);
	memset(buf, 'z', sizeof(buf));
	r = write(fw, buf, ATOMIC_MAX);
	CHECK(r == -1 && errno == EAGAIN,
	      "con 10 byte trong: write(64) = %zd errno=%s (khong ghi mot phan)",
	      r, strerror(errno));
	r = write(fw, buf, 10);
	CHECK(r == 10, "write(10) vua du cho = %zd", r);
	got = drain(fr);
	CHECK(got == cap,
	      "tong so byte con lai = %zu (mong doi %u)", got, cap);
	close(fr);
	close(fw);
	return finish();
}

/* ------------------------------------------------------------------ */
/* TC10: dang ngu ma nhan tin hieu -> -ERESTARTSYS                      */
/* ------------------------------------------------------------------ */

static volatile int sig_count;

static void on_signal(int sig)
{
	(void)sig;
	sig_count++;
}

static void set_handler(int sig, int restart)
{
	struct sigaction sa;

	memset(&sa, 0, sizeof(sa));
	sa.sa_handler = on_signal;
	sa.sa_flags = restart ? SA_RESTART : 0;
	sigemptyset(&sa.sa_mask);
	sigaction(sig, &sa, NULL);
}

static void arm_timer_ms(int ms)
{
	struct itimerval it;

	memset(&it, 0, sizeof(it));
	it.it_value.tv_sec = ms / 1000;
	it.it_value.tv_usec = (ms % 1000) * 1000;
	setitimer(ITIMER_REAL, &it, NULL);
}

static int tc_signal(void)
{
	int fr = xopen(DEV0, O_RDONLY);
	int fw = xopen(DEV0, O_WRONLY);
	int frn = xopen(DEV0, O_RDONLY | O_NONBLOCK);
	int fwn = xopen(DEV0, O_WRONLY | O_NONBLOCK);
	static struct io_job j;
	char buf[16];
	long long t0;
	pthread_t t;
	ssize_t r;

	drain(frn);

	/* (a) read dang ngu + SIGALRM (khong SA_RESTART) -> EINTR */
	set_handler(SIGALRM, 0);
	sig_count = 0;
	arm_timer_ms(300);
	t0 = now_ms();
	r = read(fr, buf, sizeof(buf));
	CHECK(r == -1 && errno == EINTR && sig_count == 1,
	      "(a) read() bi ngat sau %lld ms: ret=%zd errno=%s",
	      now_ms() - t0, r, strerror(errno));

	/* (b) write dang ngu (buffer day) + SIGALRM -> EINTR */
	fill_full(fwn);
	sig_count = 0;
	arm_timer_ms(300);
	t0 = now_ms();
	r = write(fw, "abcd", 4);
	CHECK(r == -1 && errno == EINTR && sig_count == 1,
	      "(b) write() bi ngat sau %lld ms: ret=%zd errno=%s",
	      now_ms() - t0, r, strerror(errno));
	drain(frn);

	/*
	 * (c) SA_RESTART: -ERESTARTSYS khien kernel tu goi lai read().
	 * Neu driver tra ve -EINTR thi read() se that bai thay vi doi tiep.
	 */
	set_handler(SIGUSR1, 1);
	sig_count = 0;
	j.fd = fr;
	j.len = 16;
	pthread_create(&t, NULL, io_thread, &j);
	msleep(300);
	pthread_kill(t, SIGUSR1);
	msleep(300);
	CHECK(sig_count == 1 && !j.done,
	      "(c) sau tin hieu (SA_RESTART) read() duoc khoi dong lai, van dang cho");
	r = write(fw, "ok", 2);
	CHECK(wait_done(&j, 2000), "(c) read() hoan tat sau khi co du lieu");
	pthread_join(t, NULL);
	CHECK(j.ret == 2 && !memcmp(j.buf, "ok", 2),
	      "(c) read() = %zd \"%.2s\"", j.ret, j.buf);

	close(fr);
	close(fw);
	close(frn);
	close(fwn);
	return finish();
}

/* ------------------------------------------------------------------ */
/* TC11: con tro user khong hop le -> -EFAULT, buffer khong doi         */
/* ------------------------------------------------------------------ */

static int tc_efault(void)
{
	int fd = xopen(DEV0, O_RDWR | O_NONBLOCK);
	long pg = sysconf(_SC_PAGESIZE);
	char *map, *edge, buf[128];
	ssize_t r;

	drain(fd);
	/* hai trang lien tiep, trang thu hai PROT_NONE */
	map = mmap(NULL, 2 * pg, PROT_READ | PROT_WRITE,
		   MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
	mprotect(map + pg, pg, PROT_NONE);
	edge = map + pg - 20;	/* 20 byte hop le, phan con lai loi */
	memset(map, 'm', pg);

	r = write(fd, "HELLO", 5);
	CHECK(r == 5, "chuan bi: write(\"HELLO\") = %zd", r);

	r = read(fd, bad_ptr, 5);
	CHECK(r == -1 && errno == EFAULT, "read() vao dia chi 0x8 = %zd errno=%s",
	      r, strerror(errno));
	r = read(fd, map + pg, 5);
	CHECK(r == -1 && errno == EFAULT, "read() vao trang PROT_NONE = %zd errno=%s",
	      r, strerror(errno));
	/* 5 byte nam tron trong 20 byte hop le -> phai thanh cong */
	r = read(fd, edge, 5);
	CHECK(r == 5 && !memcmp(edge, "HELLO", 5),
	      "du lieu khong bi mat sau 2 lan EFAULT: read() = %zd", r);

	r = write(fd, bad_ptr, 10);
	CHECK(r == -1 && errno == EFAULT, "write() tu dia chi 0x8 = %zd errno=%s",
	      r, strerror(errno));
	r = write(fd, edge, 40);
	CHECK(r == -1 && errno == EFAULT,
	      "write(40) vat qua bien trang (20 byte hop le) = %zd errno=%s",
	      r, strerror(errno));
	r = read(fd, buf, sizeof(buf));
	CHECK(r == -1 && errno == EAGAIN,
	      "khong co byte nao duoc luu sau write() loi: read() = %zd errno=%s",
	      r, strerror(errno));

	r = write(fd, "0123456789abcdefghij0123456789abcdefghij", 40);
	CHECK(r == 40, "chuan bi: write(40) = %zd", r);
	r = read(fd, edge, 40);
	CHECK(r == -1 && errno == EFAULT,
	      "read(40) vat qua bien trang = %zd errno=%s", r, strerror(errno));
	memset(buf, 0, sizeof(buf));
	r = read(fd, buf, sizeof(buf));
	CHECK(r == 40 && !memcmp(buf, "0123456789abcdefghij0123456789abcdefghij", 40),
	      "40 byte van con nguyen trong buffer: read() = %zd", r);

	munmap(map, 2 * pg);
	close(fd);
	return finish();
}

/* ------------------------------------------------------------------ */
/* TC12: poll() bao doc duoc khi co du lieu, ghi duoc khi con cho       */
/* ------------------------------------------------------------------ */

static short poll1(int fd, short ev, int timeout)
{
	struct pollfd p = { .fd = fd, .events = ev };
	int r = poll(&p, 1, timeout);

	return r > 0 ? p.revents : 0;
}

struct poll_job {
	int fd;
	short ev;
	short revents;
	volatile int done;
	long long ms;
};

static void *poll_thread(void *arg)
{
	struct poll_job *p = arg;
	long long t0 = now_ms();

	p->revents = poll1(p->fd, p->ev, 5000);
	p->ms = now_ms() - t0;
	__atomic_store_n(&p->done, 1, __ATOMIC_SEQ_CST);
	return NULL;
}

static int tc_poll(void)
{
	int fr = xopen(DEV0, O_RDONLY | O_NONBLOCK);
	int fw = xopen(DEV0, O_WRONLY | O_NONBLOCK);
	static struct poll_job pj;
	char buf[8];
	pthread_t t;
	short re;

	drain(fr);
	re = poll1(fr, POLLIN, 0);
	CHECK(!(re & POLLIN), "buffer rong: reader revents=0x%x, khong co POLLIN", re);
	re = poll1(fw, POLLOUT, 0);
	CHECK(re & POLLOUT, "buffer rong: writer revents=0x%x, co POLLOUT", re);

	if (write(fw, "a", 1) != 1)
		failures++;
	re = poll1(fr, POLLIN, 0);
	CHECK(re & POLLIN, "co 1 byte: reader revents=0x%x, co POLLIN", re);

	fill_full(fw);
	re = poll1(fw, POLLOUT, 0);
	CHECK(!(re & POLLOUT), "buffer day: writer revents=0x%x, khong co POLLOUT", re);
	re = poll1(fr, POLLIN, 0);
	CHECK(re & POLLIN, "buffer day: reader revents=0x%x, co POLLIN", re);

	/* poll() dang cho POLLOUT phai thuc day khi reader giai phong cho */
	pj.fd = fw;
	pj.ev = POLLOUT;
	pj.done = 0;
	pthread_create(&t, NULL, poll_thread, &pj);
	msleep(300);
	CHECK(!pj.done, "poll(POLLOUT) dang cho khi buffer day");
	if (read(fr, buf, 1) != 1)
		failures++;
	pthread_join(t, NULL);
	CHECK((pj.revents & POLLOUT) && pj.ms < 2000,
	      "poll(POLLOUT) thuc day sau %lld ms, revents=0x%x", pj.ms, pj.revents);

	/* poll() dang cho POLLIN phai thuc day khi writer ghi */
	drain(fr);
	pj.fd = fr;
	pj.ev = POLLIN;
	pj.done = 0;
	pthread_create(&t, NULL, poll_thread, &pj);
	msleep(300);
	CHECK(!pj.done, "poll(POLLIN) dang cho khi buffer rong");
	if (write(fw, "b", 1) != 1)
		failures++;
	pthread_join(t, NULL);
	CHECK((pj.revents & POLLIN) && pj.ms < 2000,
	      "poll(POLLIN) thuc day sau %lld ms, revents=0x%x", pj.ms, pj.revents);

	drain(fr);
	close(fw);
	re = poll1(fr, POLLIN, 0);
	logmsg("  info : rong va khong con writer: revents=0x%x (POLLHUP=0x%x)",
	       re, POLLHUP);
	close(fr);
	return finish();
}

/* ------------------------------------------------------------------ */
/* TC14: stress 4 writer + 4 reader, du lieu tu kiem chung              */
/* ------------------------------------------------------------------ */

#define REC_SIZE	32
#define S_WRITERS	4
#define S_READERS	4
#define MAX_SEQ		(1u << 24)

struct rec {
	uint8_t magic;
	uint8_t wid;
	uint16_t reserved;
	uint32_t seq;
	uint8_t payload[20];
	uint32_t sum;
};

_Static_assert(sizeof(struct rec) == REC_SIZE, "record phai 32 byte");

static uint32_t fnv1a(const void *p, size_t n)
{
	const uint8_t *b = p;
	uint32_t h = 2166136261u;

	while (n--)
		h = (h ^ *b++) * 16777619u;
	return h;
}

static void rec_make(struct rec *r, int wid, uint32_t seq)
{
	uint32_t s = (seq * 2654435761u) ^ ((uint32_t)wid << 24) ^ 0x5bd1e995u;

	r->magic = 0xA5;
	r->wid = (uint8_t)wid;
	r->reserved = 0;
	r->seq = seq;
	for (int i = 0; i < 20; i++)
		r->payload[i] = (uint8_t)xs32(&s);
	r->sum = fnv1a(r, offsetof(struct rec, sum));
}

static uint64_t *seen[S_WRITERS];		/* bitmap seq da doc */
static volatile int s_stop;
static unsigned long s_written[S_WRITERS];
static unsigned long s_read_total;
static unsigned long s_bad_sum, s_bad_size, s_dup, s_order;

static void *s_writer(void *arg)
{
	int wid = (int)(intptr_t)arg;
	int fd = xopen(DEV0, O_WRONLY);
	uint32_t seed = 777 + wid, seq = 0;
	struct rec r[2];

	while (!s_stop && seq + 2 < MAX_SEQ) {
		int k = 1 + xs32(&seed) % 2;	/* 32 hoac 64 byte: <= 64 */

		for (int i = 0; i < k; i++)
			rec_make(&r[i], wid, seq + i);
		ssize_t n = write(fd, r, k * REC_SIZE);

		if (n != k * REC_SIZE) {
			__atomic_add_fetch(&s_bad_size, 1, __ATOMIC_RELAXED);
			break;
		}
		seq += k;
	}
	s_written[wid] = seq;
	close(fd);
	return NULL;
}

static void *s_reader(void *arg)
{
	int rid = (int)(intptr_t)arg;
	int fd = xopen(DEV0, O_RDONLY);
	uint32_t seed = 4242 + rid;
	int64_t last[S_WRITERS];
	struct rec buf[8];
	unsigned long cnt = 0;

	for (int i = 0; i < S_WRITERS; i++)
		last[i] = -1;

	for (;;) {
		size_t want = REC_SIZE * (1 + xs32(&seed) % 8);
		ssize_t n = read(fd, buf, want);

		if (n == 0)
			break;			/* EOF */
		if (n < 0) {
			__atomic_add_fetch(&s_bad_size, 1, __ATOMIC_RELAXED);
			break;
		}
		if (n % REC_SIZE) {
			/* doc duoc mot phan record: du lieu da bi lech */
			__atomic_add_fetch(&s_bad_size, 1, __ATOMIC_RELAXED);
			break;
		}
		for (int i = 0; i < n / REC_SIZE; i++) {
			struct rec *r = &buf[i];

			if (r->magic != 0xA5 || r->wid >= S_WRITERS ||
			    r->seq >= MAX_SEQ ||
			    r->sum != fnv1a(r, offsetof(struct rec, sum))) {
				__atomic_add_fetch(&s_bad_sum, 1, __ATOMIC_RELAXED);
				continue;
			}
			struct rec ref;

			rec_make(&ref, r->wid, r->seq);
			if (memcmp(&ref, r, REC_SIZE)) {
				__atomic_add_fetch(&s_bad_sum, 1, __ATOMIC_RELAXED);
				continue;
			}
			uint64_t bit = 1ull << (r->seq & 63);
			uint64_t old = __atomic_fetch_or(&seen[r->wid][r->seq >> 6],
							 bit, __ATOMIC_RELAXED);
			if (old & bit)
				__atomic_add_fetch(&s_dup, 1, __ATOMIC_RELAXED);
			/* cung mot reader: seq cua mot writer phai tang dan (FIFO) */
			if ((int64_t)r->seq <= last[r->wid])
				__atomic_add_fetch(&s_order, 1, __ATOMIC_RELAXED);
			last[r->wid] = r->seq;
			cnt++;
		}
		__atomic_add_fetch(&s_read_total, cnt, __ATOMIC_RELAXED);
		cnt = 0;
	}
	close(fd);
	return NULL;
}

static int tc_stress(int secs)
{
	pthread_t tw[S_WRITERS], tr[S_READERS];
	unsigned long missing = 0, extra = 0, total_w = 0;
	int i;

	for (i = 0; i < S_WRITERS; i++)
		seen[i] = calloc(MAX_SEQ / 64, sizeof(uint64_t));

	logmsg("%d writer + %d reader, record %d byte, thoi gian %d s",
	       S_WRITERS, S_READERS, REC_SIZE, secs);

	/*
	 * Mo truoc mot fd ghi de reader khong gap EOF trong luc writer
	 * dang khoi dong; dong no ngay khi cac writer da chay.
	 */
	int guard = xopen(DEV0, O_WRONLY);

	for (i = 0; i < S_WRITERS; i++)
		pthread_create(&tw[i], NULL, s_writer, (void *)(intptr_t)i);
	for (i = 0; i < S_READERS; i++)
		pthread_create(&tr[i], NULL, s_reader, (void *)(intptr_t)i);
	msleep(200);
	close(guard);

	for (int s = 1; s <= secs; s++) {
		sleep(1);
		if (s % 10 == 0 || s == secs)
			logmsg("  t=%3ds  da doc %lu record", s,
			       __atomic_load_n(&s_read_total, __ATOMIC_RELAXED));
	}
	s_stop = 1;
	for (i = 0; i < S_WRITERS; i++)
		pthread_join(tw[i], NULL);
	for (i = 0; i < S_READERS; i++)
		pthread_join(tr[i], NULL);

	for (i = 0; i < S_WRITERS; i++) {
		total_w += s_written[i];
		for (uint32_t q = 0; q < MAX_SEQ; q++) {
			int set = (seen[i][q >> 6] >> (q & 63)) & 1;

			if (q < s_written[i] && !set)
				missing++;
			else if (q >= s_written[i] && set)
				extra++;
		}
		logmsg("  writer %d: %lu record", i, s_written[i]);
	}
	logmsg("  tong ghi %lu record (%lu byte), tong doc %lu record",
	       total_w, total_w * REC_SIZE, s_read_total);
	CHECK(s_bad_size == 0, "loi kich thuoc / doc lech record: %lu", s_bad_size);
	CHECK(s_bad_sum == 0, "record hong (checksum/noi dung sai): %lu", s_bad_sum);
	CHECK(missing == 0, "record bi mat: %lu", missing);
	CHECK(s_dup == 0, "record bi doc hai lan: %lu", s_dup);
	CHECK(extra == 0, "record la (khong duoc ghi): %lu", extra);
	CHECK(s_order == 0, "vi pham thu tu FIFO trong mot reader: %lu", s_order);
	CHECK(s_read_total == total_w && total_w > 0,
	      "moi record duoc doc dung mot lan (%lu/%lu)", s_read_total, total_w);
	return finish();
}

/* ------------------------------------------------------------------ */
/* TC15: khong ngu khi giu lock ma phia danh thuc can                   */
/* ------------------------------------------------------------------ */

static int tc_nosleep_lock(void)
{
	enum { N = 4 };
	static struct io_job jr[N], jw[N];
	int frn = xopen(DEV0, O_RDONLY | O_NONBLOCK);
	int fwn = xopen(DEV0, O_WRONLY | O_NONBLOCK);
	int fw_keep = xopen(DEV0, O_WRONLY);
	pthread_t t[N];
	int i, all;
	ssize_t r;
	char buf[256];
	long long t0;

	drain(frn);

	/* (a) 4 reader ngu tren buffer rong; writer van phai lay duoc lock */
	for (i = 0; i < N; i++) {
		jr[i].fd = xopen(DEV0, O_RDONLY);
		jr[i].len = 4;
		pthread_create(&t[i], NULL, io_thread, &jr[i]);
	}
	msleep(300);
	t0 = now_ms();
	for (i = 0; i < N; i++) {
		r = write(fwn, "rrrr", 4);
		if (r != 4)
			failures++;
	}
	CHECK(now_ms() - t0 < 1000,
	      "(a) writer ghi xong trong %lld ms khi 4 reader dang ngu", now_ms() - t0);
	all = 1;
	for (i = 0; i < N; i++)
		all &= wait_done(&jr[i], 2000);
	CHECK(all, "(a) ca 4 reader duoc danh thuc");
	for (i = 0; i < N; i++) {
		pthread_join(t[i], NULL);
		close(jr[i].fd);
	}
	drain(frn);

	/* (b) 4 writer ngu tren buffer day; reader van phai lay duoc lock */
	fill_full(fwn);
	for (i = 0; i < N; i++) {
		jw[i].fd = xopen(DEV0, O_WRONLY);
		jw[i].is_write = 1;
		jw[i].len = 16;
		memset(jw[i].buf, 'q', 16);
		pthread_create(&t[i], NULL, io_thread, &jw[i]);
	}
	msleep(300);
	t0 = now_ms();
	r = read(frn, buf, sizeof(buf));
	CHECK(r == (ssize_t)sizeof(buf) && now_ms() - t0 < 1000,
	      "(b) reader doc %zd byte trong %lld ms khi 4 writer dang ngu",
	      r, now_ms() - t0);
	all = 1;
	for (i = 0; i < N; i++)
		all &= wait_done(&jw[i], 2000);
	CHECK(all, "(b) ca 4 writer duoc danh thuc va ghi xong");
	for (i = 0; i < N; i++) {
		pthread_join(t[i], NULL);
		close(jw[i].fd);
	}
	drain(frn);
	close(fw_keep);
	close(fwn);
	close(frn);
	return finish();
}

/* ------------------------------------------------------------------ */
/* TC17: hai thiet bi doc lap; tham so capacity                         */
/* ------------------------------------------------------------------ */

static int tc_independent(void)
{
	int a = xopen(DEV0, O_RDWR | O_NONBLOCK);
	int b = xopen(DEV1, O_RDWR | O_NONBLOCK);
	char buf[16];
	ssize_t r;

	drain(a);
	drain(b);
	r = write(a, "abc", 3);
	CHECK(r == 3, "ghi \"abc\" vao sbpipe0 = %zd", r);
	r = read(b, buf, sizeof(buf));
	CHECK(r == -1 && errno == EAGAIN, "sbpipe1 van rong: read() = %zd errno=%s",
	      r, strerror(errno));
	r = write(b, "XY", 2);
	r = read(a, buf, sizeof(buf));
	CHECK(r == 3 && !memcmp(buf, "abc", 3), "sbpipe0 tra ve dung \"abc\" (%zd)", r);
	r = read(b, buf, sizeof(buf));
	CHECK(r == 2 && !memcmp(buf, "XY", 2), "sbpipe1 tra ve dung \"XY\" (%zd)", r);
	close(a);
	close(b);
	return finish();
}

static int tc_capacity(unsigned int expect)
{
	int fd = xopen(DEV1, O_RDWR | O_NONBLOCK);
	size_t filled;

	drain(fd);
	CHECK(get_capacity() == expect, "/sys/module/sbpipe/parameters/capacity = %u",
	      get_capacity());
	filled = fill_full(fd);
	CHECK(filled == expect, "ghi day buffer duoc %zu byte (mong doi %u)",
	      filled, expect);
	CHECK(drain(fd) == expect, "doc lai dung %u byte", expect);
	close(fd);
	return finish();
}

/* ------------------------------------------------------------------ */
/* TC18: luong byte lon, kich thuoc ngau nhien, vong qua bien buffer    */
/* ------------------------------------------------------------------ */

static size_t t18_bytes;

static void *t18_writer(void *arg)
{
	int fd = xopen(DEV0, O_WRONLY);
	uint32_t seed = 99, data = 2024;
	unsigned int cap = get_capacity();
	unsigned char *buf = malloc(3 * cap);
	size_t sent = 0, i;

	(void)arg;
	while (sent < t18_bytes) {
		size_t len = 1 + xs32(&seed) % (3 * cap);

		if (len > t18_bytes - sent)
			len = t18_bytes - sent;
		for (i = 0; i < len; i++)
			buf[i] = (unsigned char)xs32(&data);
		size_t off = 0;

		while (off < len) {
			ssize_t n = write(fd, buf + off, len - off);

			if (n <= 0)
				goto out;
			off += n;
		}
		sent += len;
	}
out:
	free(buf);
	close(fd);
	return NULL;
}

static int tc_stream(int mbytes)
{
	int fr = xopen(DEV0, O_RDONLY);
	unsigned int cap = get_capacity();
	unsigned char *buf = malloc(3 * cap);
	uint32_t seed = 31337, data = 2024;
	size_t got = 0, bad = 0, short_reads = 0;
	pthread_t t;
	int guard = xopen(DEV0, O_WRONLY);

	t18_bytes = (size_t)mbytes << 20;
	pthread_create(&t, NULL, t18_writer, NULL);
	msleep(100);
	close(guard);
	for (;;) {
		size_t want = 1 + xs32(&seed) % (3 * cap);
		ssize_t n = read(fr, buf, want);

		if (n <= 0)
			break;
		if ((size_t)n < want)
			short_reads++;
		for (ssize_t i = 0; i < n; i++)
			if (buf[i] != (unsigned char)xs32(&data))
				bad++;
		got += n;
	}
	pthread_join(t, NULL);
	logmsg("  %zu byte, %zu lan doc ngan (short read)", got, short_reads);
	CHECK(got == t18_bytes, "nhan du %zu/%zu byte roi EOF", got, t18_bytes);
	CHECK(bad == 0, "so byte sai noi dung/thu tu: %zu", bad);
	free(buf);
	close(fr);
	return finish();
}

/* ------------------------------------------------------------------ */

struct tcase {
	const char *name;
	const char *id;
	int timeout;
};

static const struct tcase cases[] = {
	{ "lseek",       "TC02", 10 },
	{ "read_fifo",   "TC03", 10 },
	{ "read_block",  "TC04", 15 },
	{ "read_eof",    "TC05", 15 },
	{ "write_partial","TC06", 15 },
	{ "write_block", "TC07", 15 },
	{ "atomic",      "TC08", 60 },
	{ "nonblock",    "TC09", 10 },
	{ "signal",      "TC10", 15 },
	{ "efault",      "TC11", 10 },
	{ "poll",        "TC12", 20 },
	{ "stress",      "TC14", 0 },
	{ "nosleep_lock","TC15", 15 },
	{ "independent", "TC17", 10 },
	{ "capacity",    "TC19", 10 },
	{ "stream",      "TC18", 120 },
};

int main(int argc, char **argv)
{
	const struct tcase *tc = NULL;
	int arg = argc > 2 ? atoi(argv[2]) : 0;

	setvbuf(stdout, NULL, _IOLBF, 0);
	if (argc < 2) {
		fprintf(stderr, "usage: %s <testcase> [arg]\n", argv[0]);
		return 1;
	}
	for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); i++)
		if (!strcmp(argv[1], cases[i].name))
			tc = &cases[i];
	if (!tc) {
		fprintf(stderr, "unknown testcase %s\n", argv[1]);
		return 1;
	}
	tc_id = tc->id;
	if (!strcmp(tc->name, "stress")) {
		if (arg <= 0)
			arg = 60;
		start_watchdog(arg + 60);
	} else {
		start_watchdog(tc->timeout);
	}

	if (!strcmp(tc->name, "lseek"))		return tc_lseek();
	if (!strcmp(tc->name, "read_fifo"))	return tc_read_fifo();
	if (!strcmp(tc->name, "read_block"))	return tc_read_block();
	if (!strcmp(tc->name, "read_eof"))	return tc_read_eof();
	if (!strcmp(tc->name, "write_partial"))	return tc_write_partial();
	if (!strcmp(tc->name, "write_block"))	return tc_write_block();
	if (!strcmp(tc->name, "atomic"))	return tc_atomic(arg > 0 ? arg : 5);
	if (!strcmp(tc->name, "nonblock"))	return tc_nonblock();
	if (!strcmp(tc->name, "signal"))	return tc_signal();
	if (!strcmp(tc->name, "efault"))	return tc_efault();
	if (!strcmp(tc->name, "poll"))		return tc_poll();
	if (!strcmp(tc->name, "stress"))	return tc_stress(arg);
	if (!strcmp(tc->name, "nosleep_lock"))	return tc_nosleep_lock();
	if (!strcmp(tc->name, "independent"))	return tc_independent();
	if (!strcmp(tc->name, "capacity"))	return tc_capacity(arg > 0 ? arg : 4096);
	if (!strcmp(tc->name, "stream"))	return tc_stream(arg > 0 ? arg : 8);
	return 1;
}
