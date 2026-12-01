# RK3568 Linux 驱动开发实验

> 一块 RK3568 开发板（kernel 5.10.160 / arm64 / Buildroot），从零写的 **4 个内核模块**，
> 覆盖驱动岗面试的四大块：字符设备、平台驱动与设备树、中断处理、mmap 零拷贝。

---

## 四个模块

| 模块 | 类型 | 关键实现 | 实测数据 |
|---|---|---|---|
| **m1_chardev** `dmsbuf` | 字符设备 | misc 设备 + 256KB 内核环形缓冲 + `waitqueue` + ioctl + sysfs | 6 组用例全过；阻塞读唤醒偏差 0.7ms；双进程并发 64KB 零丢失 |
| **m2_led** `dms-led` | 平台驱动 | `platform_driver` + `of_match_table` + `devm_gpiod` + `timer_list` | 板载 LED 可调闪烁；20 次 insmod/rmmod 无泄漏无 oops |
| **m3_key** `dms-key` | 中断 | `request_threaded_irq` 上下半部分离 + `hrtimer` 自环激励 + 去抖 | 中断延迟 **min 2.9µs / avg 12.5µs**（200Hz） |
| **m4_framebuf** `dms-fb` | mmap / poll | 4 缓冲池 + `remap_pfn_range` + `poll_wait` + 槽状态机 | 零拷贝比 `read()` **省 86% CPU**（29.9ms vs 214.8ms / 300 帧 × 1MB） |

---

## 实测数据（都在板子上跑出来的）

### 中断延迟（GPIO 自环：P3_C5 输出 → 杜邦线 → P3_C4 输入）

| 脉冲频率 | 捕获事件 | 事件率 | min / avg / max |
|---|---|---|---|
| 20 Hz | 116 / 5.04s | 23.0 /s | 13.4 / **94.9** / 156.9 µs |
| **200 Hz** | 616 / 3.00s | 205.0 /s | **2.9** / **12.5** / 42.9 µs |

> 频率低反而慢：20Hz 时 CPU 大部分时间在 idle，从空闲态唤醒要额外几十微秒。
> **中断延迟不只看内核，还看 CPU 空闲状态。**

### mmap 零拷贝 vs read()

| 模式 | 读者 CPU | 每帧 CPU | 收帧 | 校验 |
|---|---|---|---|---|
| **mmap** | **29.9 ms**（8.9%） | **0.100 ms** | 300/300 | 0 失败 |
| `read()` | 214.8 ms（64.6%） | 0.716 ms | 300/300 | 0 失败 |

---

## 目录结构

```
├── 00-索引.md                 项目总览与进度
├── 01-源代码/
│   ├── kernel/                驱动源码（Kbuild 组织）
│   │   ├── Makefile           统一编译
│   │   ├── m0_hello/          最小可加载模块（验证工具链）
│   │   ├── m1_chardev/        dmsbuf.c
│   │   ├── m2_led/            dms_led.c
│   │   ├── m3_key/            dms_key.c
│   │   └── m4_framebuf/       dms_fb.c
│   ├── user/                  用户态测试程序
│   │   ├── test_dmsbuf.c
│   │   ├── test_key.c
│   │   └── test_fb.c
│   └── dts/                   设备树片段
├── 02-文档/
│   ├── 00-方案设计.md          四个模块的完整设计
│   ├── 01-环境准备.md          交叉编译 + 加载失败对照表
│   ├── 02-学习路线与验收.md     四周计划 + 每模块实测数据
│   └── 03-板端硬件与外设.md     LED / 按键 / 22pin 引脚探测结果
├── 05-工具/                    build.sh / deploy.sh / md2docx.py
└── 06-求职/
    ├── 01-简历条目.md          三版简历描述
    └── 02-面试问答.md          44 道驱动岗面试题 + 参考答案
```

---

## 快速开始

```bash
# 1. 编译（需要 SDK 内核源码树，带 Module.symvers）
cd 01-源代码/kernel
make KDIR=~/rk3568_linux_sdk/kernel

# 2. 推到板子
../../05-工具/deploy.sh

# 3. 逐个模块验证
adb shell 'insmod /root/drv/m1_chardev/dmsbuf.ko && /root/drv/test_dmsbuf all'
adb shell 'echo leds > /sys/bus/platform/drivers/leds-gpio/unbind; insmod /root/drv/m2_led/dms_led.ko; echo 200 > /sys/class/dms-led/dms-led0/blink_ms'
adb shell 'insmod /root/drv/m3_key/dms_key.ko && /root/drv/test_key --seconds=5'
adb shell 'insmod /root/drv/m4_framebuf/dms_fb.ko && /root/drv/test_fb --mode=mmap --frames=300'
```

> M3 需要先用一根杜邦线把 22pin 上的 **P3_C5** 和 **P3_C4** 短接（自环激励）。

---

## 硬件

| 项 | 值 |
|---|---|
| 板子 | 正点原子 ATK-DLRK3568（RK3568，4×Cortex-A55） |
| 内核 | 5.10.160（arm64），Buildroot 2021.11，glibc 2.37 |
| 调试 | adb / ssh |
| M2 用 | 板载 LED = GPIO0_C0 = gpio 16（需先 unbind 内核 leds-gpio） |
| M3 用 | 22pin 扩展口 P3_C5(gpio 117) ↔ P3_C4(gpio 116)，一根杜邦线自环 |

---

## 踩过的坑

- **GPIO 号算错一位**：`GPIO3_C4` 是 **116** 不是 118（bank3 基址 96，C 组 16~23，C4=20）。
  用"export 一个输出、一个输入、翻转看另一个"三步定位。
- **mmap 返回 EACCES**：`O_WRONLY` 打开却 `mmap(PROT_READ)`，内核按文件模式校验 `VM_MAYREAD`。
- **probe 失败但 insmod 成功**：`platform_device_register_simple` 不关心 probe 结果，
  要在 init 里检查设备是否真的绑定到驱动，否则驱动"假装加载成功"。
- **测试程序阻塞在 read 上**：超时判断永远不执行，必须先 `poll(fd, timeout)` 再 read。
- **测试本身会骗人**：第一版"校验失败 257 次"其实是校验逻辑写错（拿驱动 seq 比帧号）。

---

## 为什么做这个项目

驱动岗面试的核心就四块能力，这个仓库用四个独立模块一一对应，并且每个都有**可量化的验收数据**
（不是"跑通了"，是"延迟 12.5µs""CPU 降 86%""20 次加载卸载无泄漏"）。

设计文档见 [`02-文档/00-方案设计.md`](02-文档/00-方案设计.md)，
简历写法与面试问答见 [`06-求职/`](06-求职/)。

---

## License

MIT