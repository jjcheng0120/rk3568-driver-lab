# 用户态测试程序

| 程序 | 测什么 |
|---|---|
| test_dmsbuf | M1：读写/阻塞/ioctl/并发 |
| test_led.sh | M2：sysfs 控制亮度与闪烁 |
| test_key | M3：阻塞读按键事件 + 延迟统计 |
| test_fb | M4：mmap vs read 的吞吐/CPU 对比 |

编译：gcc -O2 -o build/xxx xxx.c（板子上编译，或用交叉工具链）
