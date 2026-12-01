# 顶层 Makefile：统一编译所有驱动模块
#
#   make            编全部
#   make m0_hello   只编一个
#   make clean      清理
#   make info       打印当前用的内核/工具链
#
# 换机器就用环境变量覆盖：
#   export KDIR=/path/to/kernel
#   export TOOLCHAIN=/path/to/host/bin

KDIR ?= $(HOME)/rk3568_linux_sdk/kernel
TOOLCHAIN ?= $(HOME)/rk3568_linux_sdk/buildroot/output/rockchip_atk_dlrk3568/host/bin
ARCH ?= arm64
CROSS_COMPILE ?= aarch64-buildroot-linux-gnu-

# 把 SDK 的工具链加进 PATH（否则 make 找不到 aarch64-buildroot-linux-gnu-gcc）
export PATH := $(TOOLCHAIN):$(PATH)

MODULES := m0_hello m1_chardev m2_led m3_key m4_framebuf

all: $(MODULES)

# 每个模块目录里有自己的 Makefile（obj-m += xxx.o）
$(MODULES):
	@if [ ! -f $@/Makefile ]; then \
	  echo "跳过 $@（还没写）"; \
	else \
	  echo "==> 编译 $@"; \
	  $(MAKE) -C $(KDIR) M=$(CURDIR)/$@ ARCH=$(ARCH) CROSS_COMPILE=$(CROSS_COMPILE) modules || exit 1; \
	fi

clean:
	@for d in $(MODULES); do \
	  if [ -f $$d/Makefile ]; then \
	    $(MAKE) -C $(KDIR) M=$(CURDIR)/$$d ARCH=$(ARCH) CROSS_COMPILE=$(CROSS_COMPILE) clean >/dev/null 2>&1 || true; \
	  fi; \
	done
	@echo "已清理"

# 打印环境，排查问题时先跑这个
info:
	@echo "KDIR       = $(KDIR)"
	@echo "TOOLCHAIN  = $(TOOLCHAIN)"
	@echo "ARCH       = $(ARCH)"
	@echo "CROSS      = $(CROSS_COMPILE)"
	@echo "编译器     = $$(command -v $(CROSS_COMPILE)gcc || echo '❌ 找不到，检查 TOOLCHAIN')"
	@ls -l $(KDIR)/Module.symvers 2>&1 || echo "⚠️  没有 Module.symvers，模块能编但可能加载失败"

.PHONY: all clean info $(MODULES)
