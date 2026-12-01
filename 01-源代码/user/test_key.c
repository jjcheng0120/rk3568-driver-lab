// M3 用户态测试：阻塞读中断事件，统计延迟
//
//   ./test_key --seconds=5          读 5 秒，打印事件数/延迟统计
//   ./test_key --count=100          读够 100 个事件就退出
//
// 事件结构必须和驱动里的 struct dms_key_event 一致。

#include <errno.h>
#include <poll.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/time.h>
#include <time.h>
#include <unistd.h>

#define DEV_PATH "/dev/dms_key"

struct dms_key_event {
	uint64_t seq;
	uint64_t ts_ns;
	uint64_t delay_ns;
};

static double now_s(void)
{
	struct timespec ts;

	clock_gettime(CLOCK_MONOTONIC, &ts);
	return ts.tv_sec + ts.tv_nsec / 1e9;
}

int main(int argc, char **argv)
{
	int seconds = 5, want = 0, fd;
	struct dms_key_event ev;
	uint64_t n = 0, sum = 0, max = 0, min = ~0ULL;
	double t0, t_end;
	uint64_t first_seq = 0, last_seq = 0;

	for (int i = 1; i < argc; i++) {
		if (!strncmp(argv[i], "--seconds=", 10))
			seconds = atoi(argv[i] + 10);
		else if (!strncmp(argv[i], "--count=", 8))
			want = atoi(argv[i] + 8);
		else {
			fprintf(stderr, "未知参数 %s\n", argv[i]);
			return 2;
		}
	}

	fd = open(DEV_PATH, O_RDONLY);
	if (fd < 0) {
		fprintf(stderr, "打不开 %s: %s（先 insmod dms_key.ko）\n", DEV_PATH, strerror(errno));
		return 2;
	}

	printf("开始读取中断事件（%s）...\n",
	       want ? "按事件数" : "按时间");
	fflush(stdout);

	t0 = now_s();
	t_end = t0 + seconds;

	while (1) {
		struct pollfd pfd = { .fd = fd, .events = POLLIN };
		ssize_t r;

		/* 先 poll（200ms 超时），这样没事件也能按时退出，不会永久阻塞 */
		int pr = poll(&pfd, 1, 200);
		if (pr == 0) {
			if (want) {
				continue;
			}
			if (now_s() >= t_end)
				break;
			continue;
		}
		if (pr < 0) {
			if (errno == EINTR)
				continue;
			fprintf(stderr, "poll 失败: %s\n", strerror(errno));
			break;
		}

		r = read(fd, &ev, sizeof(ev));
		if (r < 0) {
			if (errno == EINTR)
				continue;
			fprintf(stderr, "read 失败: %s\n", strerror(errno));
			break;
		}
		if (r != (ssize_t)sizeof(ev)) {
			fprintf(stderr, "read 返回 %zd，结构体大小 %zu（版本不一致？）\n", r,
			        sizeof(ev));
			break;
		}

		if (!n)
			first_seq = ev.seq;
		last_seq = ev.seq;
		n++;
		sum += ev.delay_ns;
		if (ev.delay_ns > max)
			max = ev.delay_ns;
		if (ev.delay_ns < min)
			min = ev.delay_ns;

		if (want && (int)n >= want)
			break;
		if (!want && now_s() >= t_end)
			break;
	}

	double dt = now_s() - t0;

	printf("\n==== 结果 ====\n");
	printf("事件数      : %llu（%llu → %llu）\n", (unsigned long long)n,
	       (unsigned long long)first_seq, (unsigned long long)last_seq);
	printf("运行时长    : %.2f s，事件率 %.1f 次/秒\n", dt, n / (dt > 0 ? dt : 1));
	if (n) {
		printf("中断延迟    : min %.1f us / avg %.1f us / max %.1f us\n", min / 1000.0,
		       (double)sum / n / 1000.0, max / 1000.0);
	}
	close(fd);
	return n ? 0 : 1;
}