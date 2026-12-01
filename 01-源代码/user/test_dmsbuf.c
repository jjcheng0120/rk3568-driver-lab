// M1 用户态测试：验证 dmsbuf 字符设备的 5 个验收点
//
//   ./test_dmsbuf           跑全部测试
//   ./test_dmsbuf basic     只跑某一项（basic/nonblock/block/overwrite/concurrent/stats）
//
// 编译（板子上或交叉编译都行）：
//   gcc -O2 -Wall -o test_dmsbuf test_dmsbuf.c
//   aarch64-buildroot-linux-gnu-gcc -O2 -Wall -o test_dmsbuf test_dmsbuf.c

#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#define DEV_PATH "/dev/dmsbuf"
#define SYSFS_DIR "/sys/class/misc/dmsbuf"

struct dmsbuf_stats {
	uint64_t read_bytes;
	uint64_t write_bytes;
	uint64_t overflow;
	uint32_t size;
	uint32_t count;
	uint32_t mode;
};

#define DMSBUF_IOC_MAGIC 'D'
#define DMSBUF_GET_STATS _IOR(DMSBUF_IOC_MAGIC, 1, struct dmsbuf_stats)
#define DMSBUF_RESET _IO(DMSBUF_IOC_MAGIC, 2)
#define DMSBUF_SET_MODE _IOW(DMSBUF_IOC_MAGIC, 3, int)

static int g_fail;

static void ok(const char *what) { printf("  [PASS] %s\n", what); }

static void fail(const char *what, const char *why)
{
	printf("  [FAIL] %s —— %s\n", what, why);
	g_fail++;
}

static double now_ms(void)
{
	struct timespec ts;

	clock_gettime(CLOCK_MONOTONIC, &ts);
	return ts.tv_sec * 1000.0 + ts.tv_nsec / 1e6;
}

static int read_file(const char *path, char *buf, size_t len)
{
	int fd = open(path, O_RDONLY);
	ssize_t n;

	if (fd < 0)
		return -1;
	n = read(fd, buf, len - 1);
	close(fd);
	if (n < 0)
		return -1;
	buf[n] = '\0';
	while (n > 0 && (buf[n - 1] == '\n' || buf[n - 1] == '\r'))
		buf[--n] = '\0';
	return 0;
}

/* 复位设备状态，保证每个用例互不影响 */
static void reset_dev(int fd)
{
	int mode = 0;

	ioctl(fd, DMSBUF_SET_MODE, &mode);
	ioctl(fd, DMSBUF_RESET, 0);
}

/* ---------- 1) 基本读写 + 数据校验 ---------- */
static void test_basic(void)
{
	const size_t total = 100 * 1024;
	int fd = open(DEV_PATH, O_RDWR);
	unsigned char *w = malloc(total), *r = malloc(total);

	printf("[1] 基本读写（%zu KB）\n", total / 1024);
	if (fd < 0) {
		fail("open", strerror(errno));
		return;
	}
	reset_dev(fd);

	for (size_t i = 0; i < total; i++)
		w[i] = (unsigned char)(i * 7 + 13);

	if (write(fd, w, total) != (ssize_t)total)
		fail("write 全量", strerror(errno));
	else
		ok("write 100KB");

	ssize_t got = read(fd, r, total);
	if (got != (ssize_t)total)
		fail("read 全量", "字节数不符");
	else if (memcmp(w, r, total) != 0)
		fail("数据校验", "内容不一致");
	else
		ok("读回内容逐字节一致");

	reset_dev(fd);
	close(fd);
	free(w);
	free(r);
}

/* ---------- 2) 非阻塞读空设备应返回 EAGAIN ---------- */
static void test_nonblock(void)
{
	int fd = open(DEV_PATH, O_RDONLY | O_NONBLOCK);
	char c;

	printf("[2] 非阻塞读空设备\n");
	if (fd < 0) {
		fail("open", strerror(errno));
		return;
	}
	/* 先清空 */
	int fdrw = open(DEV_PATH, O_RDWR);
	reset_dev(fdrw);
	close(fdrw);

	ssize_t n = read(fd, &c, 1);
	if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK))
		ok("返回 EAGAIN（不是卡住）");
	else
		fail("非阻塞读", n < 0 ? strerror(errno) : "居然读到了数据");

	close(fd);
}

/* ---------- 3) 阻塞读：另一个进程写入后被唤醒 ---------- */
static void test_block(void)
{
	int fd = open(DEV_PATH, O_RDONLY);
	pid_t pid;
	char buf[64] = {0};
	double t0, t1;

	printf("[3] 阻塞读 + 唤醒\n");
	if (fd < 0) {
		fail("open", strerror(errno));
		return;
	}

	pid = fork();
	if (pid == 0) {
		/* 子进程：等 300ms 后写入 */
		int wfd;

		usleep(300 * 1000);
		wfd = open(DEV_PATH, O_WRONLY);
		if (wfd >= 0) {
			write(wfd, "hello-dms", 9);
			close(wfd);
		}
		_exit(0);
	}

	t0 = now_ms();
	ssize_t n = read(fd, buf, sizeof(buf));
	t1 = now_ms();
	waitpid(pid, NULL, 0);

	if (n == 9 && memcmp(buf, "hello-dms", 9) == 0) {
		char msg[128];

		snprintf(msg, sizeof(msg), "被唤醒并读到 9 字节，耗时 %.1f ms（预期 ≈300ms）", t1 - t0);
		if (t1 - t0 > 250 && t1 - t0 < 600)
			ok(msg);
		else
			fail("唤醒时延", msg);
	} else {
		fail("阻塞读", n < 0 ? strerror(errno) : "内容不符");
	}
	close(fd);
}

/* ---------- 4) 覆盖模式：写满后再写，最旧的被丢弃 ---------- */
static void test_overwrite(void)
{
	int fd = open(DEV_PATH, O_RDWR);
	struct dmsbuf_stats st;
	char *chunk;
	unsigned char *out;
	int mode = 1;
	ssize_t n;

	printf("[4] 覆盖模式（overflow 统计）\n");
	if (fd < 0) {
		fail("open", strerror(errno));
		return;
	}

	ioctl(fd, DMSBUF_GET_STATS, &st);
	chunk = malloc(st.size);
	out = malloc(64);
	memset(chunk, 0xAA, st.size);

	ioctl(fd, DMSBUF_RESET, 0);
	ioctl(fd, DMSBUF_SET_MODE, &mode);

	/* 先写满整个缓冲，再写 4KB，应该触发覆盖 */
	write(fd, chunk, st.size);
	memset(chunk, 0xBB, 4096);
	write(fd, chunk, 4096);

	ioctl(fd, DMSBUF_GET_STATS, &st);
	if (st.overflow >= 4096)
		ok("overflow 统计正确（>=4096）");
	else
		fail("overflow", "没有统计到被覆盖的字节");

	/* 读第一个字节应该是 0xAA（旧数据），说明前面只丢了最旧的 4KB */
	n = read(fd, out, 1);
	if (n == 1 && out[0] == 0xAA)
		ok("旧数据仍在（只丢最旧的 4KB）");
	else
		fail("覆盖顺序", "读到的不是旧数据");

	free(chunk);
	free(out);
	reset_dev(fd);
	close(fd);
}

/* ---------- 5) 两个进程并发写，父进程读满并校验 ---------- */
static void test_concurrent(void)
{
	const int kids = 2;
	const size_t per_kid = 32 * 1024;
	int fd = open(DEV_PATH, O_RDWR);
	size_t total = per_kid * kids, got_total = 0;
	unsigned char *buf;

	printf("[5] 两进程并发写（每进程 %zu KB）\n", per_kid / 1024);
	if (fd < 0) {
		fail("open", strerror(errno));
		return;
	}
	reset_dev(fd);

	for (int k = 0; k < kids; k++) {
		if (fork() == 0) {
			int wfd = open(DEV_PATH, O_WRONLY);
			unsigned char *p = malloc(per_kid);
			size_t off = 0;

			memset(p, 'A' + k, per_kid);
			while (off < per_kid) {
				ssize_t n = write(wfd, p + off, per_kid - off);
				if (n < 0) {
					if (errno == ENOSPC) {
						usleep(1000);
						continue;
					}
					break;
				}
				off += n;
			}
			free(p);
			close(wfd);
			_exit(0);
		}
	}

	buf = malloc(4096);
	while (got_total < total) {
		ssize_t n = read(fd, buf, 4096);
		if (n <= 0)
			break;
		got_total += n;
	}
	free(buf);
	for (int k = 0; k < kids; k++)
		wait(NULL);

	if (got_total == total)
		ok("并发写无丢失（读满 64KB）");
	else {
		char msg[128];

		snprintf(msg, sizeof(msg), "只读到 %zu/%zu 字节", got_total, total);
		fail("并发写", msg);
	}

	reset_dev(fd);
	close(fd);
}

/* ---------- 6) ioctl + sysfs ---------- */
static void test_stats(void)
{
	int fd = open(DEV_PATH, O_RDWR);
	struct dmsbuf_stats st;
	char line[64];

	printf("[6] ioctl 统计 + sysfs\n");
	if (fd < 0) {
		fail("open", strerror(errno));
		return;
	}

	reset_dev(fd);
	write(fd, "0123456789", 10);
	ioctl(fd, DMSBUF_GET_STATS, &st);
	if (st.write_bytes == 10 && st.count == 10)
		ok("ioctl 统计正确（写 10 字节，可读 10 字节）");
	else
		fail("ioctl 统计", "数值不符");

	if (read_file(SYSFS_DIR "/size", line, sizeof(line)) == 0 && atoi(line) > 0)
		ok("sysfs size 可读");
	else
		fail("sysfs size", "读取失败");

	if (read_file(SYSFS_DIR "/overflow", line, sizeof(line)) == 0)
		ok("sysfs overflow 可读");
	else
		fail("sysfs overflow", "读取失败");

	reset_dev(fd);
	close(fd);
}

static void usage(const char *p)
{
	printf("用法: %s [all|basic|nonblock|block|overwrite|concurrent|stats]\n", p);
}

int main(int argc, char **argv)
{
	const char *which = argc > 1 ? argv[1] : "all";

	if (access(DEV_PATH, F_OK) != 0) {
		fprintf(stderr, "找不到 %s —— 先 insmod dmsbuf.ko\n", DEV_PATH);
		return 2;
	}

	printf("==== dmsbuf 测试（%s） ====\n", which);

	if (!strcmp(which, "all") || !strcmp(which, "basic"))
		test_basic();
	if (!strcmp(which, "all") || !strcmp(which, "nonblock"))
		test_nonblock();
	if (!strcmp(which, "all") || !strcmp(which, "block"))
		test_block();
	if (!strcmp(which, "all") || !strcmp(which, "overwrite"))
		test_overwrite();
	if (!strcmp(which, "all") || !strcmp(which, "concurrent"))
		test_concurrent();
	if (!strcmp(which, "all") || !strcmp(which, "stats"))
		test_stats();

	if (strcmp(which, "all") && strcmp(which, "basic") && strcmp(which, "nonblock") &&
	    strcmp(which, "block") && strcmp(which, "overwrite") && strcmp(which, "concurrent") &&
	    strcmp(which, "stats")) {
		usage(argv[0]);
		return 2;
	}

	printf("==== 结果：%s ====\n", g_fail ? "有失败" : "全部通过");
	return g_fail ? 1 : 0;
}