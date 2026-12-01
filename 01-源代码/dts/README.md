# 设备树片段

| 文件 | 给谁用 |
|---|---|
| dms-led.dtsi | M2 的 tk,dms-led 节点 |
| dms-key.dtsi | M3 的 tk,dms-key 节点 |
| dms-fb.dtsi | M4（不需要硬件，可以不写） |

加进内核 dts 的位置：

``n
kernel/arch/arm64/boot/dts/rockchip/rk3568-atk-dlrk3568.dts

``n
或者做成 overlay 从 /sys/kernel/config/device-tree/overlays/ 加载。
