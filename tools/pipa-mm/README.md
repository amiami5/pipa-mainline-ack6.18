# pipa 内存优化验证

参考小米 [shuntian-x-oss 的 kshrink_slabd](https://github.com/MiCode/Xiaomi_Kernel_OpenSource/blob/9e766bdbc268e14a80c875f3c492632e19ec395b/drivers/xiaomi/kshrink_slabd/kshrink_slabd.c)
和 [QCOM DMA-BUF 补页逻辑](https://github.com/MiCode/Xiaomi_Kernel_OpenSource/blob/9e766bdbc268e14a80c875f3c492632e19ec395b/drivers/dma-buf/heaps/qcom_system_heap.c#L252-L309)。
两项功能由 pipa_defconfig 启用，运行时检查设备树兼容字符串 `xiaomi,pipa`。

## 行为与限制

- `CONFIG_PIPA_KSHRINK_SLABD` 只将默认回收优先级、允许文件系统和 I/O 回收且 oom_score_adj 为 0 的普通用户任务作为候选。这只是前台任务的近似判断。后台线程避开最高容量 CPU，最多承接一次扫描。线程忙、内存组不可用、队列提交失败或回收升级时继续同步扫描。关闭后已经入队的扫描会执行完毕。
- `CONFIG_PIPA_DMABUF_SMART_REFILL` 从首个有效请求起合并约 48 ms 的需求，按需补充两个 system 堆共享的清零页。页池不接收用过的缓冲区。4 KiB 分配、CMA 和受保护堆沿用原路径。页池未命中时继续原有分配流程。该实现不包含小米应用预测服务或主动内存规整。
- 补页线程 `pipa_refill` 优先在容量最低的 CPU 簇运行，nice 为 10。两档交替补页，每段最多 1 MiB，段间休眠 2～4 ms。可用内存低于总内存的 1/8 时停止下一段。每次分配前检查扣除空闲 CMA 页和拟分配块后，能否保留内核保留页及额外 4 MiB。后台分配禁止直接回收和唤醒 kswapd。
- 回收优先使用 64 KiB 块。首次回收后停补 1 秒，恢复后若距上次扫描不足 10 秒再次回收，则停补 5 秒。连续回收从最后一次扫描起计时。页池按需增长，以下数字是试验上限。

| MemTotal | 1 MiB 块 | 64 KiB 块 | 总上限 |
| --- | ---: | ---: | ---: |
| 小于 7 GiB | 2 | 64 | 6 MiB |
| 至少 7 GiB | 4 | 128 | 12 MiB |

## 真机检查

先确认启动了包含新选项的内核。内核版本字符串可能和之前相同。以下命令只读取状态，部分 ROM 可能限制 shell 读取 sysfs。

```sh
adb shell 'cat /sys/module/kshrink_slabd/parameters/{enabled,completed}'
adb shell 'cat /sys/module/pipa_smart_refill/parameters/{enabled,stats}'
```

在仓库根目录交叉编译测试程序。它会在两个 system 堆各进行 32 次分配，覆盖 4 KiB、64 KiB、1 MiB 及混合长度。每次检查同步和初始清零，写入非零数据后释放。

```sh
aarch64-linux-gnu-gcc -O2 -static -Wall -Wextra -Werror tools/pipa-mm/heap-smoke.c -o /tmp/pipa-heap-smoke
adb push /tmp/pipa-heap-smoke /data/local/tmp/pipa-heap-smoke
adb shell 'chmod 700 /data/local/tmp/pipa-heap-smoke && /data/local/tmp/pipa-heap-smoke'
adb shell cat /sys/module/pipa_smart_refill/parameters/stats
adb shell rm -f /data/local/tmp/pipa-heap-smoke
```

在这台平板上普通 ADB shell 读取计数器会遇到权限限制。已授权 root 时可在每轮起止各记录一次以下输出。

```sh
adb shell "su -c 'cat /sys/module/kshrink_slabd/parameters/{enabled,completed}; cat /sys/module/pipa_smart_refill/parameters/{enabled,stats,events}'"
```

从 #11 开始，`events` 按阶记录成功补入的块数（filled）、后台分配失败次数（failed）、回收或手动排空释放的块数（reclaimed），以及冷却期间跳过的请求和水位限制或取消导致未完成的计划块数（skipped）。这些是全系统累计量。静止时同一阶的 filled 应等于 hits、reclaimed 和当前 count 之和。两次读取间有并发活动时可能存在微小差异。

比较测试前后的 hits 和 misses。内存充足且有连续页时预期 hits 增长，count 应始终小于等于 limit。缺页或回收冷却期间即使 hits 不增长也应正常完成分配。completed 只统计真正异步完成的 slab 扫描，轻载时可能保持为零。

## 对照与回退

在有权限的设备 shell 分别执行以下命令即可独立关闭功能。将 0 换成 1 可重新开启。关闭补页会等待补页任务退出并排空页池，现有 DMA-BUF 不受影响。

```sh
echo 0 > /sys/module/pipa_smart_refill/parameters/enabled
echo 0 > /sys/module/kshrink_slabd/parameters/enabled
```

对比全关、分别开启和全部开启四种状态。复测相机预览与切换、视频播放、分屏切换和待机唤醒，观察掉帧、应用重启、内存压力与耗电。清零测试通过只说明基础分配路径工作正常。需要永久禁用时可移除对应配置或使用内核命令行参数 `pipa_smart_refill.enabled=0` 和 `kshrink_slabd.enabled=0`。

## 旧内核基准及复测

基准保存在 `out-pipa/mm-bench/`，与打包目录分开。每次用新的目录名以免覆盖记录。连接一台 pipa，USB 供电，平板横屏 2880×1800，刷新率 120 Hz，打开系统设置首页，保持亮屏。滑动脚本会检查前台包名和分辨率，仅在设置左栏滑动。旧数据使用 old（#8）和 new（#10）前缀。以下以 #11 的 v2 前缀复测，预跑不计入汇总。

```sh
bash tools/pipa-mm/run-bench.sh v2-A
bash tools/pipa-mm/scroll-bench.sh v2-warm
bash tools/pipa-mm/run-bench.sh v2-B
bash tools/pipa-mm/scroll-bench.sh v2-scroll
bash tools/pipa-mm/run-bench.sh v2-C
python3 tools/pipa-mm/report.py v2-A v2-B v2-C v2-scroll
python3 tools/pipa-mm/report.py new-A new-B new-C new-scroll
python3 tools/pipa-mm/report.py old-A old-B old-C old-scroll
```

- 每次 DMA-BUF 测试固定在 CPU 4，预热 12 轮，正式 180 轮。每轮交替选择一个堆，轮换尺寸测试顺序，同时保留 4 个 4 KiB、16 个 64 KiB、4 个 1 MiB 缓冲区，关闭后等待 150 ms。仅计分配 ioctl 的耗时。4 KiB 是对照组。此负载专门给后台补页留了时间，不能直接外推到持续高负载或应用启动。
- 滑动测试预热一组后记录 12 组上下滑动。SurfaceFlinger 的 MainSettings 图层每个手势后抓取一次。按实际呈现时间去重，统计每次快照中新出现的首帧起 300 ms 内开始的帧间隔。首帧可能处于上次惯性滚动的尾段。超过 1.5 个刷新周期的长间隔比例与 Android 的卡顿率定义不同。
- 统计使用最近秩百分位。比较各轮 P50、P95 和 P99，核对内存余量、温度、刷新周期和后台换页。vmstat 是全系统累积量，报告计算每次起止差值。新内核重启后的内存压力可能显著降低，应结合新内核开关对照和命中计数判断。
