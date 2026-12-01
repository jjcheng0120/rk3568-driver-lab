// M4 用户态测试：对比 read() 拷贝 与 mmap 零拷贝
//
//   ./test_fb --mode=mmap --frames=300     零拷贝
//   ./test_fb --mode=read  --frames=300     传统 read() 拷贝（对照组）
//
// 结构：父进程 fork 一个写进程（mmap + DEQUEUE/QUEUE 生产帧，1ms/帧），
//      父进程当读者，按模式分别用 poll+mmap 或 poll+read。
// 校验：每帧在 4 个位置打同一个 32 位 tag，读的时候四个值必须一致 —— 能检出"撕裂帧"。
// 统计：收帧数、丢帧、墙钟、读者 CPU 占比、吞吐、每帧耗时。

#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/resource.h>
#include <sys/time.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#define DEV_PATH "/dev/dms_fb"

struct dmsfb_info {
	uint32_t buf_count;
	uint32_t buf_size;
	uint32_t ready_index;
	uint32_t pad;
	uint64_t seq;
};

struct dmsfb_frame {
	uint32_t index;
	uint32_t size;
	uint64_t seq;
	uint64_t t_ns;
};

struct dmsfb_stats {
	uint64_t frames_in;
	uint64_t frames_out;
	uint64_t drops;
	uint32_t bufs;
	uint32_t size;
};

#define DMSFB_IOC_MAGIC 'F'
#define DMSFB_GET_INFO _IOR(DMSFB_IOC_MAGIC, 1, struct dmsfb_info)
#define DMSFB_GET_STATS _IOR(DMSFB_IOC_MAGIC, 2, struct dmsfb_stats)
#define DMSFB_DEQUEUE _IOR(DMSFB_IOC_MAGIC, 3, uint32_t)
#define DMSFB_QUEUE _IOW(DMSFB_IOC_MAGIC, 4, uint32_t)
#define DMSFB_ACQUIRE _IOR(DMSFB_IOC_MAGIC, 5, struct dmsfb_frame)
#define DMSFB_RELEASE _IOW(DMSFB_IOC_MAGIC, 6, uint32_t)

static double now_ms(void)
{
	struct timespec ts;

	clock_gettime(CLOCK_MONOTONIC, &ts);
	return ts.tv_sec * 1000.0 + ts.tv_nsec / 1e6;
}

static double cpu_ms(void)
{
	struct rusage ru;

	getrusage(RUSAGE_SELF, &ru);
	return ru.ru_utime.tv_sec * 1000.0 + ru.ru_utime.tv_usec / 1000.0 +
	       ru.ru_stime.tv_sec * 1000.0 + ru.ru_stime.tv_usec / 1000.0;
}

/* 在 4 个位置打同一个 tag；读时四个位置必须一致，否则说明帧被写坏了 */
static void put_tag(unsigned char *p, size_t size, uint32_t tag)
{
	memcpy(p, &tag, sizeof(tag));
	memcpy(p + size / 4, &tag, sizeof(tag));
	memcpy(p + size / 2, &tag, sizeof(tag));
	memcpy(p + size - sizeof(tag), &tag, sizeof(tag));
}

static int check_tag(const unsigned char *p, size_t size)
{
	uint32_t t0, t1, t2, t3;

	memcpy(&t0, p, sizeof(t0));
	memcpy(&t1, p + size / 4, sizeof(t1));
	memcpy(&t2, p + size / 2, sizeof(t2));
	memcpy(&t3, p + size - sizeof(t3), sizeof(t3));
	return (t0 == t1 && t1 == t2 && t2 == t3) ? 0 : -1;
}

static void writer_loop(int fd, struct dmsfb_info *info, int frames)
{
	size_t total = (size_t)info->buf_count * info->buf_size;
	unsigned char *pool;

	pool = mmap(NULL, total, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
	if (pool == MAP_FAILED) {
		fprintf(stderr, "[writer] mmap 失败: %s\n", strerror(errno));
		_exit(1);
	}

	for (int i = 0; i < frames; i++) {
		uint32_t idx;

		if (ioctl(fd, DMSFB_DEQUEUE, &idx) < 0) {
			fprintf(stderr, "[writer] dequeue 失败: %s\n", strerror(errno));
			_exit(1);
		}
		put_tag(pool + (size_t)idx * info->buf_size, info->buf_size, (uint32_t)i);
		if (ioctl(fd, DMSFB_QUEUE, &idx) < 0) {
			fprintf(stderr, "[writer] queue 失败: %s\n", strerror(errno));
			_exit(1);
		}
		usleep(1000); /* 1ms/帧，约 1000fps，保证读者跟得上 */
	}
	munmap(pool, total);
	_exit(0);
}

int main(int argc, char **argv)
{
	const char *mode = "mmap";
	int frames = 300;
	int fd;
	struct dmsfb_info info;
	struct dmsfb_stats st;
	pid_t pid;
	double t0 = 0, t1 = 0, c0, c1;
	size_t total;
	unsigned char *pool = NULL;
	unsigned char *copybuf = NULL;
	int got = 0, bad = 0, first = 1;

	for (int i = 1; i < argc; i++) {
		if (!strncmp(argv[i], "--mode=", 7))
			mode = argv[i] + 7;
		else if (!strncmp(argv[i], "--frames=", 9))
			frames = atoi(argv[i] + 9);
		else {
			fprintf(stderr, "未知参数 %s\n", argv[i]);
			return 2;
		}
	}

	fd = open(DEV_PATH, O_RDWR);
	if (fd < 0) {
		fprintf(stderr, "打不开 %s: %s（先 insmod dms_fb.ko）\n", DEV_PATH, strerror(errno));
		return 2;
	}
	if (ioctl(fd, DMSFB_GET_INFO, &info) < 0) {
		fprintf(stderr, "GET_INFO 失败: %s\n", strerror(errno));
		return 2;
	}
	printf("设备: %u 槽 × %u KB\n", info.buf_count, info.buf_size / 1024);

	total = (size_t)info.buf_count * info.buf_size;
	if (!strcmp(mode, "mmap")) {
		pool = mmap(NULL, total, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
		if (pool == MAP_FAILED) {
			fprintf(stderr, "读者 mmap 失败: %s\n", strerror(errno));
			return 2;
		}
	} else if (!strcmp(mode, "read")) {
		copybuf = malloc(info.buf_size);
	} else {
		fprintf(stderr, "mode 只能是 mmap 或 read\n");
		return 2;
	}

	pid = fork();
	if (pid == 0) {
		int wfd = open(DEV_PATH, O_RDWR); /* mmap PROT_READ 要求文件可读 */

		if (wfd < 0)
			_exit(1);
		writer_loop(wfd, &info, frames);
		_exit(0);
	}

	printf("模式 %s，%d 帧 × %u KB，写进程 1ms/帧\n", mode, frames, info.buf_size / 1024);

	c0 = cpu_ms();

	while (got < frames) {
		struct pollfd pfd = { .fd = fd, .events = POLLIN };
		int pr, wr;

		pr = poll(&pfd, 1, 1000);
		if (pr <= 0) {
			/* 写进程退出了就收工，别死等 */
			if (waitpid(pid, &wr, WNOHANG) == pid)
				break;
			continue;
		}

		if (!strcmp(mode, "mmap")) {
			struct dmsfb_frame fr;

			if (ioctl(fd, DMSFB_ACQUIRE, &fr) < 0) {
				if (errno == EAGAIN)
					continue;
				fprintf(stderr, "acquire 失败: %s\n", strerror(errno));
				break;
			}
			if (check_tag(pool + (size_t)fr.index * info.buf_size, info.buf_size) < 0)
				bad++;
			ioctl(fd, DMSFB_RELEASE, &fr.index);
		} else {
			ssize_t n = read(fd, copybuf, info.buf_size);

			if (n < 0) {
				if (errno == EAGAIN)
					continue;
				fprintf(stderr, "read 失败: %s\n", strerror(errno));
				break;
			}
			if (check_tag(copybuf, info.buf_size) < 0)
				bad++;
		}

		if (first) { /* 第一帧到达才开始计时，排除启动开销 */
			t0 = now_ms();
			first = 0;
		}
		t1 = now_ms();
		got++;
	}

	c1 = cpu_ms();
	if (pid > 0)
		waitpid(pid, NULL, 0);
	ioctl(fd, DMSFB_GET_STATS, &st);

	double wall = (t1 > t0) ? (t1 - t0) : 1;
	double mbytes = got * (double)info.buf_size / 1024.0 / 1024.0;

	printf("\n==== 结果（%s） ====\n", mode);
	printf("收到帧      : %d / %d（驱动丢帧 %llu）\n", got, frames,
	       (unsigned long long)st.drops);
	printf("校验失败    : %d\n", bad);
	printf("传输窗口    : %.1f ms\n", wall);
	printf("读者 CPU    : %.1f ms（占窗口 %.1f%%）\n", c1 - c0, (c1 - c0) * 100.0 / wall);
	printf("每帧 CPU    : %.3f ms\n", (c1 - c0) / (got ? got : 1));
	printf("吞吐        : %.1f MB/s\n", mbytes / (wall / 1000.0));
	printf("驱动统计    : in=%llu out=%llu drop=%llu\n",
	       (unsigned long long)st.frames_in, (unsigned long long)st.frames_out,
	       (unsigned long long)st.drops);

	if (pool)
		munmap(pool, total);
	free(copybuf);
	close(fd);
	return bad ? 1 : 0;
}