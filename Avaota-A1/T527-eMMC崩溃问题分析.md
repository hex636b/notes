# Avaota-A1（T527）eMMC 写入崩溃问题分析报告

- 日期：2026-12-12
- 平台：Avaota-A1，Allwinner T527
- 内核：当前 `5.15.154 #1 SMP PREEMPT`（2026-12-12 15:57 干净源码 + 补丁重建）；此前 `#4` 为同一修复的旧构建（原始故障内核 `5.15.154-ga464bc4feaff #1`）
- eMMC：`HAG4a2`（`/dev/mmcblk1`），HS400，8 bit，150 MHz，CQE 开启
- 根文件系统：eMMC `/dev/mmcblk1p2`（当前 eMMC 独立启动，SD 卡已拔出；原始故障时根文件系统在 SD 卡）
- 现象：持续写入 eMMC 约 1～2 分钟后出现 I/O 错误、ext4 journal abort、文件系统只读，最终内核 panic

---

## 1. 结论摘要

本问题由两层原因叠加造成：

1. **触发层（时序问题）**
   板级 DTS 为 eMMC 开启了 HS200/HS400（150 MHz），但没有启用内核采样点校准属性 `execute_tuning_in_kernel`。内核驱动因此打印 `sdc2 :the host don't support tuning in kernel` 并直接返回成功，实际采样相位完全沿用 boot0/U-Boot 的校准结果。持续写入时 HS400 时序余量不足，出现响应 CRC 错（RCE）和写超时（CMD25 WR RTO）。

2. **致命层（BSP 驱动 bug）**
   - `sunxi_mmc_request_parallel()` 对**每一个请求**都执行 `INIT_DELAYED_WORK(&host->sunxi_timerout_work, ...)`。
   - 该 5 秒超时 work 在 `sunxi_timerout_handle()` 里会无条件重新入队，而 `sunxi_mmc_request_done()` 只做非同步的 `cancel_delayed_work()`，存在 work 已入队/正在运行的窗口。
   - 对已经入队的 work 再次 `INIT_DELAYED_WORK` 会把 `work->data` 重置为 `WORK_STRUCT_NO_POOL`（清除 PWQ 标志位），但 work 仍挂在 worker pool 链表上。worker 下一次处理它时 `get_work_pwq()` 返回 `NULL`，`process_one_work()` 访问 `pwq->wq->flags` 触发空指针 Oops，最终 `Kernel panic`。

3. **放大层（恢复逻辑缺陷）**
   请求重试失败后 `host->mrq` 没有被清理。CQE 最后一次超时触发 recovery 时，recovery 自己要通过 `mmc_wait_for_cmd()` 发送 CMD12/CMDQ_TASK_MGMT，却全部撞上 `request already pending` 返回 `-EBUSY`。此后所有新请求都拿不到 host，cache flush 失败（`-16`），ext4 元数据写失败，journal abort，文件系统只读，最后在某个新请求再次 `INIT_DELAYED_WORK` 时触发 panic。

**一句话总结：HS400 时序问题是导火索；BSP 驱动重复初始化已入队的 delayed work 是直接死因；CQE recovery 不清理僵死请求把小错误放大成了文件系统只读。**

**修复后验证：** 在 eMMC 独立启动环境下，旧构建 `#4` + 调优 DTB 完成两次冷启动和 30 分钟、约 **122 GiB** + **11,130 次** 4K `fsync` 的长压测；干净源码 + 补丁重建的 `#1` 也完成 10 分钟、约 **41 GiB** + **5,739 次** 4K `fsync` 压测。两轮均全程 150 MHz HS400，零 RCE/RTO/I/O error、零 CQE recovery、无 panic，文件系统保持读写，eMMC 健康度正常。原崩溃链未再复现。

---

## 2. 现场时间线（来自 t527-emmc-dmesg.txt）

| 时间 | 事件 |
| --- | --- |
| 34.123894 | `smc 1 p2 err, RCE !!`：CMD12 响应 CRC 错 |
| 34.135111 | `recovery to disabled cqe`：第一次 CQE 错误恢复 |
| 34.186862 | `cqhci: recovery done` |
| 34.192980 | `sdc2 :the host don't support tuning in kernel`：内核无法重新 tuning |
| 34.2～64.8 | CMD25 写超时（WR RTO）反复重试，`retry:stop`、`manual stop failed` |
| 64.86 | `retry:set phase failed or over retry times`、`retry:give up` |
| 65.17～65.21 | 多次 `avoid to switch power_off_notification to POWERED_ON(0x01)` |
| 65.225993 | `blk_update_request: I/O error, dev mmcblk1, sector 265147` |
| 70.469707～121.670416 | 每 5.12 秒一条 `timer timout`（超时 work 空转） |
| 126.023354 | `cqhci: timeout for tag 15`，CQE 最后一次超时 |
| 126.127235 | `recovery to disabled cqe`，第二次 recovery |
| 126.138～126.303 | 连续 `request already pending,ffffff8005286c50,...` |
| 126.317942 | `cqhci_recovery_finish` |
| 126.477410 | `mmc1: cache flush error -16` |
| 126.965824 | `EXT4-fs (mmcblk1p2): previous I/O error to superblock detected` |
| 127.239839 | `Aborting journal on device mmcblk1p2-8` |
| 127.255 | 多次 `request already pending`，并伴随 ext4 报错 |
| 127.268607 | `Internal error: Oops: 0000000096000005`，`pc : process_one_work+0x38` |
| 127.588874 | `Kernel panic - not syncing: Oops: Fatal exception` |

---

## 3. 根因分析

### 3.1 致命 panic：对已入队的 work 重复 INIT

修改前的代码位于 `bsp/drivers/mmc/sunxi-mmc.c` 的 `sunxi_mmc_request_parallel()`：

```c
if (cmd->opcode == SD_SWITCH_VOLTAGE && ...)
    INIT_DELAYED_WORK(&host->sunxi_timerout_work, sunxi_cmd11_timerout_handle);
else if (host->ctl_spec_cap & SUNXI_SC_EN_TIMEOUT_DETECT)
    INIT_DELAYED_WORK(&host->sunxi_timerout_work, sunxi_timerout_handle);
```

板级 DTS 配置：

```dts
ctl-spec-caps = <0x308>;   /* 0x200 = SUNXI_SC_EN_TIMEOUT_DETECT */
```

因此每个请求都会重新初始化同一个 delayed work。与此同时：

```c
static void sunxi_timerout_handle(struct work_struct *work)
{
    ...
    spin_lock_irqsave(&host->lock, flags);
    SM_ERR(mmc_dev(host->mmc), "timer timout\n");
    queue_delayed_work(system_wq, &host->sunxi_timerout_work,
                       SUNXI_TRANS_TIMEOUT);   /* 无条件自我续期 */
    ...
}
```

`sunxi_mmc_request_done()` 中只有：

```c
cancel_delayed_work(&host->sunxi_timerout_work);   /* 非同步 */
```

失败请求风暴期间，每秒有大量请求进入 `sunxi_mmc_request_parallel()`，每个都执行一次 `INIT_DELAYED_WORK`。一旦此时 work 已经排在 worker pool 的链表上：

- `INIT_WORK` 把 `work->data` 写成 `WORK_STRUCT_NO_POOL`，**PWQ 标志位被清零**；
- 但 work 结点仍然留在 worker pool 的 worklist 中；
- worker 下一次处理该结点时，`get_work_pwq()` 因为 PWQ 位为 0 返回 `NULL`；
- `process_one_work()` 执行 `pwq->wq->flags`，即访问地址 `0x8`，产生 Oops `96000005`。

内核源码对应关系：

```c
/* kernel/workqueue.c:2208 */
bool cpu_intensive = pwq->wq->flags & WQ_CPU_INTENSIVE;
```

```
/* kernel/workqueue.c:705 */
static struct pool_workqueue *get_work_pwq(struct work_struct *work)
{
    unsigned long data = atomic_long_read(&work->data);

    if (data & WORK_STRUCT_PWQ)
        return work_struct_pwq(data);
    else
        return NULL;
}
```

反汇编/符号验证结果：

- `process_one_work+0x38` → `kernel/workqueue.c:2208`；
- panic 时 `x23`（pwq）为 0，`work->data & ~0xff` 因 `WORK_STRUCT_NO_POOL` 被算成 0；
- `ldr x1, [x23, #8]` 触发地址 `0x8` 的翻译错误。

需要说明的是：日志中大量出现的

```
sunxi_mmc_request_parallel.isra.0+0x628/0x6f0
```

是 `request already pending` 分支里的 `dump_stack()` 输出（修改前对应 `sunxi-mmc.c:2758`），属于错误路径的噪音；真正致命的是 `process_one_work+0x38`。

### 3.2 触发层：HS400 没有内核 tuning

板级 `&sdc2` 配置：

```dts
mmc-ddr-1_8v;
mmc-hs200-1_8v;
mmc-hs400-1_8v;
max-frequency = <150000000>;
```

但没有 `execute_tuning_in_kernel`。驱动 `sunxi_mmc_execute_tuning()` 开头：

```c
if (host->tuning_in_kernel != 1) {
    SM_ERR(mmc_dev(mmc), "sdc%d :the host don't support tuning in kernel\n",
           host->phy_index);
    return 0;
}
```

即：内核以为 tuning 成功，实际什么也没做。HS400 在 150 MHz 下对采样相位非常敏感，持续写负载使 eMMC 内部时序/温漂发生变化后，采样点滑出有效窗口，出现 RCE 和 CMD25 WR RTO。

补充检查结果：

- eMMC 健康度正常：`life_time = 0x01 0x01`，`pre_eol_info = 0x01`；
- `fsck.ext4 -n /dev/mmcblk1p2` 显示 clean；
- 12V/2.5A 外接供电并加 USB 风扇，温度因素已排除。

因此可以判断：主要不是 eMMC 寿命或掉电问题，而是 HS400 采样相位与信号余量问题。

### 3.3 放大层：CQE recovery 后 `host->mrq` 僵死

BSP 的 `bsp/drivers/mmc/cqhci-core.c:1243` 在 recovery 完成时执行：

```c
mmc->cqe_enabled = false;
```

第一次 recovery（34 秒）之后，CQE 实际被永久关闭（直到重新初始化卡），所有数据请求退回传统路径。这也解释了为什么 70～121 秒会每 5 秒出现一次 `timer timout`——传统路径的超时 work 一直在运行。

传统路径重试失败后，某个请求没有被真正完成，`host->mrq` 一直保持为同一地址 `ffffff8005286c50`。第二次 recovery 时：

- recovery 需要发送 CMD12（STOP）和 CMD48（CMDQ_TASK_MGMT）；
- 这些命令也走 `sunxi_mmc_request_parallel()`；
- 每次都检测到 `host->mrq` 非空，打印 `request already pending` 并返回 `-EBUSY`；
- 后续 cache flush、ext4 元数据写全部失败，journal abort，文件系统只读。

最终，在这些失败请求反复执行 `INIT_DELAYED_WORK` 的过程中，workqueue 被写坏并 panic。

---

## 4. 修复内容

### 4.1 驱动修改（bsp/drivers/mmc/sunxi-mmc.c）

| 位置 | 修改 |
| --- | --- |
| probe（约 4023 行） | 只初始化一次：`INIT_DELAYED_WORK(&host->sunxi_timerout_work, sunxi_mmc_timerout_work);` |
| `sunxi_mmc_request_parallel()` | 删除每请求的两次 `INIT_DELAYED_WORK`，只保留超时时间选择 |
| 新增 `sunxi_mmc_timerout_work()`（约 329 行） | 统一入口，根据当前 `host->mrq->cmd->opcode` 分发 CMD11/普通超时处理 |
| `sunxi_timerout_handle()`（约 232 行） | 仅在 `host->mrq` 仍存在时重新入队，请求完成后不再空转 |
| `sunxi_cmd11_timerout_handle()`（约 198 行） | 增加 `mrq == NULL` 保护，避免与完成路径竞争 |
| `sunxi_mmc_cqe_disable()`（约 3160～3195 行） | recovery 复位控制器后，若发现遗留的 `host->mrq`（且无 busy/retry/manual-stop），以 `-ETIMEDOUT` 完成并清空，避免 recovery 命令全部 `-EBUSY` |

关键代码（修改后）：

```c
/* probe 中只初始化一次 */
INIT_DELAYED_WORK(&host->sunxi_timerout_work, sunxi_mmc_timerout_work);

/* 统一分发入口 */
static void sunxi_mmc_timerout_work(struct work_struct *work)
{
    struct sunxi_mmc_host *host =
        container_of(work, struct sunxi_mmc_host, sunxi_timerout_work.work);
    struct mmc_request *mrq = READ_ONCE(host->mrq);

    if (mrq && mrq->cmd && mrq->cmd->opcode == SD_SWITCH_VOLTAGE)
        sunxi_cmd11_timerout_handle(work);
    else
        sunxi_timerout_handle(work);
}

/* 超时处理：没有请求就不再续期 */
spin_lock_irqsave(&host->lock, flags);
if (!host->mrq) {
    spin_unlock_irqrestore(&host->lock, flags);
    return;
}
SM_ERR(mmc_dev(host->mmc), "timer timout\n");
queue_delayed_work(system_wq, &host->sunxi_timerout_work,
                   SUNXI_TRANS_TIMEOUT);
```

### 4.2 设备树修改

文件：`arch/arm64/boot/dts/allwinner/sun55i-t527-avaota-a1.dts`

```dts
&sdc2 {
    ...
    ctl-cmdq-md = <0x2>;
    max-frequency = <150000000>;
    /* let the kernel re-tune HS200/HS400 sampling delays instead of
     * relying on the phase left over by boot0/u-boot
     */
    execute_tuning_in_kernel;
    ...
};
```

效果：

- 内核启动及 HS400 重调时执行 64 个采样点扫描，选择最佳采样窗口；
- 驱动设置 `retune_period = 3600`，运行中每小时重新校准一次；
- 不再出现 `the host don't support tuning in kernel`。

### 4.3 HS400 采样延迟修复（bsp/drivers/mmc/sunxi-mmc-v4p5x.c）

T527 的 `&sdc2` 实际 `compatible = "allwinner,sunxi-mmc-v4p6x"`，而 v4p6x 的初始化与延迟设置和 v4p5x 共用 `bsp/drivers/mmc/sunxi-mmc-v4p5x.c`（`sunxi_mmc_set_clk_dly()`），因此补丁落在这个文件。

启用 `execute_tuning_in_kernel` 后暴露了第二个问题：内核 tuning 是在 **HS200 模式**下完成的，得到的是 HS200 采样延迟；原来的 `sunxi_mmc_set_clk_dly()` 只要 `tuning_in_kernel` 为真，就把这个值直接用于 HS400，绕过了 HS400 专用的延迟表，导致 HS400 切换失败并回落到 50 MHz HS。

修改为：kernel tuning 采样延迟只用于非 HS400 模式，HS400 仍走专用延迟表。

```c
if (host->tuning_in_kernel && timing != MMC_TIMING_MMC_HS400) {
    sam_dly = host->kernel_tuning_sample_dly;
    ...
} else {
    ...
    if (timing == MMC_TIMING_MMC_HS400) {
        sunxi_mmc_get_hs400_cmd_dly(host, clk, &hs400_cmd_dly);
        sam_dly = hs400_cmd_dly;
    }
}
```

### 4.4 改动文件清单

本次实际修改涉及 3 个源码文件，另有编译产物和 eMMC 部署产物。

**源码修改：**

| 文件 | 修改内容 |
| --- | --- |
| `bsp/drivers/mmc/sunxi-mmc.c` | 超时 delayed work 改为 probe 时只初始化一次；新增统一超时分发入口 `sunxi_mmc_timerout_work()`；`sunxi_timerout_handle()` 仅在 `host->mrq` 仍存在时续期；`sunxi_cmd11_timerout_handle()` 增加空指针保护；`sunxi_mmc_cqe_disable()` 在 recovery 时清理遗留的 `host->mrq`，避免 recovery 命令被 `-EBUSY` 阻塞。 |
| `arch/arm64/boot/dts/allwinner/sun55i-t527-avaota-a1.dts` | 在 `&sdc2` 节点增加 `execute_tuning_in_kernel;`，启用内核 HS200/HS400 采样点校准。 |
| `bsp/drivers/mmc/sunxi-mmc-v4p5x.c` | `sunxi_mmc_set_clk_dly()` 中 kernel tuning 采样延迟仅用于非 HS400 模式；HS400 保留专用延迟表和 `sunxi_mmc_get_hs400_cmd_dly()`，避免 HS400 切换失败后回落 50 MHz HS。 |

> `bsp/drivers/mmc/cqhci-core.c` 和 `kernel/workqueue.c` 仅用于根因分析，本次未修改。

**完整补丁：** `~/work/avaota/T527-eMMC-fix.patch`，基于原始 BSP 源码基线生成，包含上述 3 个源码文件的全部修改。已在原始文件副本上执行 `patch -p1` 校验，并应用到干净源码树 `linux-5.15` 后重新完整编译验证。

**编译产物：**

| 文件 | 说明 |
| --- | --- |
| `arch/arm64/boot/Image` | 重新编译的内核镜像（当前 `#1`，md5 `661ac1a534ccc147ddba3e50a5bffa77`） |
| `arch/arm64/boot/dts/allwinner/sun55i-t527-avaota-a1.dtb` | 带 `execute_tuning_in_kernel` 的 DTB |
| `out_modules/lib/modules/5.15.154/` | `modules_install` 生成的模块目录 |
| `System.map` | 内核符号表 |
| `.config` | 当前内核配置 |

**部署到 eMMC（`/dev/mmcblk1`）的文件：**

| 目标路径 | 说明 |
| --- | --- |
| `/boot/Image` | 新内核镜像（当前 `#1`，md5 `661ac1a5…`，含 HS400 采样延迟修复） |
| `/boot/dtb/allwinner/sun55i-t527-avaota-a1.dtb` | 调优 DTB（当前生效） |
| `/boot/initrd.img-5.15.154` | 新生成 initramfs（15 MB，实际为 zstd） |
| `/boot/uInitrd` | U-Boot 格式 initrd |
| `/boot/config-5.15.154` | 内核配置 |
| `/boot/System.map-5.15.154` | 新内核符号表 |
| `/lib/modules/5.15.154/` | 新内核模块（107 MB） |

以上为 2026-12-12 16:24 干净源码 + 补丁重建后的实际部署内容（`System.map`/`config` 于 16:52 补齐）。`/boot/extlinux/extlinux.conf` 为原始镜像自带的单一 `AvaotaOS` 条目，未再添加额外启动项。

---

## 5. 构建与部署

### 5.1 构建

已执行的构建命令：

```bash
cd ~/work/avaota/linux-5.15
CROSS_COMPILE=aarch64-linux-gnu- ARCH=arm64 make sun55i_t527_bsp_defconfig
CROSS_COMPILE=aarch64-linux-gnu- ARCH=arm64 make -j16
CROSS_COMPILE=aarch64-linux-gnu- ARCH=arm64 make modules_install INSTALL_MOD_PATH=./out_modules
```

产物：

- `arch/arm64/boot/Image`
- `arch/arm64/boot/dts/allwinner/sun55i-t527-avaota-a1.dtb`
- `out_modules/lib/modules/5.15.154/`

当前 `linux-5.15` 是从干净原始源码 + `T527-eMMC-fix.patch` 重新执行 defconfig 和完整编译得到的 `#1`（2026-12-12 15:57）；`#4` 是此前在旧工作树上只重编 `Image` 的构建。

由于 `CONFIG_AW_MMC=y`，MMC 驱动是内建的，本次修改**不需要更新内核模块**，只需替换 `Image` 和 DTB。

### 5.2 部署步骤（已执行）

```bash
# 板端挂载主机 NFS
sudo mkdir -p /home/avaota/work
sudo mount -t nfs 192.168.1.24:/home/konga/work /home/avaota/work
cd /home/avaota/work/avaota/linux-5.15

# 模块（107 MB，小文件较多；实际用 tar 包避免 NFS 逐文件拷贝过慢）
sudo rm -fr /lib/modules/5.15.154
sudo tar --owner=0 --group=0 -xzf out_modules/modules-5.15.154.tar.gz -C /lib/modules/
sudo depmod -a 5.15.154

# DTB / Image / 符号表 / 配置
sudo cp arch/arm64/boot/dts/allwinner/sun55i-t527-avaota-a1.dtb /boot/dtb/allwinner/
sudo cp arch/arm64/boot/Image /boot/
sudo cp System.map /boot/System.map-5.15.154
sudo cp .config /boot/config-5.15.154

# initramfs 与 U-Boot ramdisk
sudo update-initramfs -c -k 5.15.154
sudo mkimage -A arm64 -O linux -T ramdisk -C gzip \
    -d /boot/initrd.img-5.15.154 /boot/uInitrd
sync
sudo reboot
```

> 原始镜像的 `/boot/extlinux/extlinux.conf` 只有一个 `AvaotaOS` 条目（`/Image` + 调优 DTB + `/uInitrd`），重新部署后保持不变。

---

## 6. 验证方案与验收标准

### 6.1 启动后检查

```bash
uname -a
dmesg | grep -iE "sunxi-mmc|mmc1|tuning|retune"
cat /sys/kernel/debug/mmc1/ios
```

预期：

- 出现 `execute tuning in kernel, retune_period=3600`；
- 出现 `start tuning ...`、`tuning result: ... best: ...`；
- 不再出现 `the host don't support tuning in kernel`；
- `timing spec` 仍为 `MMC HS400`（如果希望先保守验证，也可临时去掉 `mmc-hs400-1_8v` 降到 HS200）。

### 6.2 写压测

eMMC 已作为根文件系统运行（`/dev/mmcblk1p2`），直接在 eMMC 上创建压测目录，避免写 SD 卡。实际采用 4 路并发大文件 + 1 路 4K 小文件 `fsync`：

```bash
cd /root
rm -rf hs400-stress && mkdir -p hs400-stress
end=$(( $(date +%s) + 1800 ))          # 30 分钟
for j in 0 1 2 3; do
  ( i=0
    while [ $(date +%s) -lt $end ]; do
      i=$((i+1))
      dd if=/dev/zero of=hs400-stress/f$j.bin bs=1M count=256 \
         conv=fsync oflag=direct || break
      rm -f hs400-stress/f$j.bin
    done ) &
done
( while [ $(date +%s) -lt $end ]; do
    dd if=/dev/zero of=hs400-stress/small.bin bs=4k count=1 conv=fsync
  done ) &
wait
sync
```

同时另开终端监控：

```bash
dmesg -w | grep -E "cmd [0-9]+, (RCE|RTO)|I/O error|Aborting|Kernel panic|Oops|request already pending|timer timout|cqhci: timeout"
```

长压测期间建议每分钟记录一次时钟/温度和定时检查点，便于判断是否发生 HS400 回落或热漂移。压测期间保持 SD 卡拔出，避免 `root=LABEL=rootfs` 歧义。

### 6.3 验收标准

必须满足：

- 不再出现 `process_one_work` Oops / `Kernel panic`；
- 不再出现 `request already pending` 刷屏；
- 空闲时不再每 5 秒打印 `timer timout`；
- 压测期间不出现 `Aborting journal` / 文件系统 remount read-only。

可接受：

- 若硬件信号余量确实不足，仍可能出现少量 RCE/RTO 或 I/O 错误，但系统应能完成 recovery 或向上层返回错误，而不是 panic。

### 6.4 若仍有错误的后备方案

> 若启用 `execute_tuning_in_kernel` 后 HS400 回落，优先检查 `sunxi_mmc_set_clk_dly()` 是否把 HS200 的 tuning 延迟误用于 HS400（见 4.3），而不是直接降频。

按以下顺序做二分定位（仅用于定位，不是最终修复）：

1. DTS 去掉 `mmc-hs400-1_8v;`，保留 HS200，观察是否还报错；
2. 将 `max-frequency` 从 150 MHz 降到 100 MHz 或 50 MHz；
3. 临时注释 `cqe-on;` 关闭 CQE，排除 CQE 调度因素；
4. 用示波器检查 eMMC VCC/VCCQ 在写峰值时的跌落，以及 CLK/CMD/DATA/DS 信号完整性。

---

## 7. 关键经验

1. **`INIT_WORK` / `INIT_DELAYED_WORK` 只能用于未入队、未运行的 work。** 运行时切换 handler 应使用统一入口 + 分发，或使用独立的 work 结构。
2. **delayed work 的自我续期必须与请求生命周期绑定。** 没有请求时应停止续期，否则会形成永久 5 秒定时器，扩大竞争窗口。
3. **CQE recovery 必须清理传统路径遗留的 `host->mrq`。** 否则 recovery 自己的 STOP/TASK_MGMT 命令会被 `-EBUSY` 挡住，进而导致上层文件系统只读。
4. **`sunxi_mmc_execute_tuning()` 在未开启 `tuning_in_kernel` 时返回 0 是危险的。** 它让内核误以为 tuning 成功，实际采样相位仍来自 bootloader；应在 DTS 中显式开启内核 tuning。
5. **HS200 的 tuning 采样延迟不能直接用于 HS400。** HS400 使用独立的采样/DQS 延迟表，必须走 `sunxi_mmc_get_hs400_cmd_dly()`；否则会出现“tuning 成功但 HS400 切换失败、回落 50 MHz HS”的假象。

---

## 8. 附录：关键日志

```
[   34.123894] sunxi-mmc 4022000.sdmmc: sunxi:sunxi_mmc_hostsmc 1 p2 err,  RCE !!
[   34.135111] ... recovery to disabled cqe sunxi_mmc_cqe_disable 3109
[   34.186862] mmc1: cqhci: recovery done
[   34.192980] ... sdc2 :the host don't support tuning in kernel
[   64.862640] ... retry:set phase failed or over retry times
[   64.872575] ... retry:give up
[   70.469707] ... timer timout
...
[  121.670416] ... timer timout
[  126.023354] mmc1: cqhci: timeout for tag 15
[  126.127235] ... recovery to disabled cqe sunxi_mmc_cqe_disable 3109
[  126.138173] ... request already pending,ffffff8005286c50,0000000000000000,...
...
[  126.477410] mmc1: cache flush error -16
[  127.239839] Aborting journal on device mmcblk1p2-8.
[  127.268607] Internal error: Oops: 0000000096000005 [#1] PREEMPT SMP
[  127.299797] pc : process_one_work+0x38/0x380
[  127.588874] Kernel panic - not syncing: Oops: Fatal exception
```

---

## 9. 当前状态

- [x] 源码级根因定位
- [x] 驱动补丁
- [x] DTS 补丁
- [x] `Image` 与 DTB 编译通过
- [x] 部署到 192.168.1.82（eMMC，SD 卡已拔出）
- [x] 板端启动验证（内核 `#3`，eMMC 使用调优 DTB）
- [x] eMMC 50 MHz HS 持续写压测（5 GB 顺序写 + 500 次小文件 fsync，无 I/O 错误）
- [x] eMMC 150 MHz HS400 压测（原始 DTB + 驱动补丁，约 44 GB，无错误、无 panic）
- [x] 修复 HS200 tuning 延迟被误用于 HS400 的问题（`sunxi-mmc-v4p5x.c`）
- [x] 内核 `#4` + 调优 DTB 启动验证（eMMC 稳定在 150 MHz HS400）
- [x] 内核 `#4` + 调优 DTB 的 150 MHz HS400 持续写压测（约 44 GB，无错误、无 panic）
- [x] 内核 `#4` + 调优 DTB 的 30 分钟 HS400 长压测（约 122 GiB + 11,130 次 4K fsync，全程 150 MHz HS400，无错误、无 panic）
- [x] 最终部署核对（内核/DTB/模块/initrd/System.map/config）
- [x] 重烧原始镜像后重新执行第 2-7 步部署，并通过 2 分钟 HS400 短压测
- [x] 干净源码 + `T527-eMMC-fix.patch` 重建内核 `#1`（2026-12-12 15:57）并部署
- [x] 内核 `#1` + 调优 DTB 的 10 分钟 HS400 压测（约 41 GiB + 5,739 次 4K fsync，全程 150 MHz HS400，无错误、无 panic）

---

## 10. 最新测试进展（2026-12-12）

### 10.1 eMMC 独立启动与新内核部署

- 块设备对应关系：`/dev/mmcblk0` = SD 卡，`/dev/mmcblk1` = eMMC。当前 SD 卡已拔出，系统中只有 `mmcblk1`；测试期间不要插回 SD 卡，避免 `root=LABEL=rootfs` 歧义。
- 拔出 SD 卡后，板子已确认从 eMMC 独立启动：
  - 根文件系统：`/dev/mmcblk1p2`
  - `/boot`：`/dev/mmcblk1p1`
  - eMMC 设备名：`HAG4a2`
- eMMC 上已部署带补丁的新内核：
  - 初始部署内核：`5.15.154 #3 SMP PREEMPT Sat Dec 12 12:02:16 CST 2026`（驱动补丁 + DTS）
  - 修复 HS400 采样延迟后升级为：`5.15.154 #4 SMP PREEMPT Sat Dec 12 12:44:58 CST 2026`（见 10.4）
  - 干净源码 + 补丁重建：`5.15.154 #1 SMP PREEMPT Sat Dec 12 15:57:29 CST 2026`（当前运行，见 10.4 末尾）
  - `/boot/Image` 中可检索到 `drop stale request` 补丁标记；
  - `/boot/dtb/allwinner/sun55i-t527-avaota-a1.dtb` 当前为调优 DTB，包含 `execute_tuning_in_kernel`；
  - 模块目录 `/lib/modules/5.15.154` 已替换，`depmod` 通过；
  - initramfs 与 `uInitrd` 已重新生成。

### 10.2 调优 DTB 下的 50 MHz HS 稳定性

调优 DTB 启动时，eMMC 在 HS400 校准后回落到 **50 MHz HS**（`timing spec: 1`）。在该模式下完成：

- 20 轮 × 256 MB 顺序写，`O_DIRECT + fsync`，共 5 GB；
- 500 次 4 KB 小文件写入 + `fsync`；
- 压测期间 `RCE/RTO/I/O error/panic/request already pending/timer timout` 计数为 **0**。

说明驱动修复和 50 MHz HS 模式本身是稳定的，但该模式性能较低，尚未达到 HS400 目标。该回落问题已在 10.4 中定位并修复，修复后调优 DTB 可以保持 150 MHz HS400。

### 10.3 原始 DTB 下的 HS400 复现测试（已完成）

切回原始 DTB（无 `execute_tuning_in_kernel`）后，eMMC 运行在：

- `clock: 150000000 Hz`
- `timing spec: 10 (mmc HS400)`
- 8 bit，1.80 V

启动阶段出现一次 `cmd 6, RE RCE`，驱动执行 `retry:start` 后重新发送成功；根文件系统正常挂载。当前正在做 4 路并发、每路 256 MB、`O_DIRECT + fsync` 的 10 分钟持续写压测，串口日志通过 `192.168.1.11:50082` 独立捕获，用于确认：

- 是否还会出现 `request already pending`；
- 是否还会出现 `process_one_work` Oops / panic；
- 出现 I/O 错误后能否正常 recovery，而不是文件系统直接 abort。

**压测结果（2026-12-12 12:32～12:42）：**

- 4 路并发，每路 44 轮 × 256 MB，`O_DIRECT + fsync`，合计约 **44 GB**；
- `RCE/RTO/I/O error/Aborting/panic/Oops/request already pending/timer timout` 计数全部为 **0**；
- 压测结束后仍保持 `150000000 Hz`、`timing spec: 10 (mmc HS400)`；
- 未触发 CQE recovery，根文件系统保持读写，eMMC 健康度仍为 `life_time=0x01 0x01`、`pre_eol_info=0x01`。

结论：**原始 DTB（不启用内核 tuning）+ 驱动补丁** 在 150 MHz HS400 下通过了 44 GB 并发持续写压测，没有再出现原崩溃链。

### 10.4 内核 tuning 与 HS400 采样延迟冲突（已修复）

调优 DTB 下 HS400 会回落到 50 MHz HS，原因在 `bsp/drivers/mmc/sunxi-mmc-v4p5x.c` 的 `sunxi_mmc_set_clk_dly()`：

```c
if (host->tuning_in_kernel) {
    sam_dly = host->kernel_tuning_sample_dly;
    ...
} else {
    ...
    if (timing == MMC_TIMING_MMC_HS400) {
        sunxi_mmc_get_hs400_cmd_dly(host, clk, &hs400_cmd_dly);
        sam_dly = hs400_cmd_dly;
    }
}
```

`sunxi_mmc_execute_tuning()` 是在 **HS200 模式**下扫描 64 个采样点（本次 `tuning result: 7 - 60, best: 34`），得到的 `kernel_tuning_sample_dly = 34` 只适用于 HS200。启用 `tuning_in_kernel` 后，这段代码把 34 直接用于 HS400，绕过了 HS400 专用的采样延迟表/`sunxi_mmc_get_hs400_cmd_dly()`，导致 HS400 采样点错误，最终回落到 50 MHz HS。

原始 DTB 不启用内核 tuning，走 HS400 专用延迟表，因此 44 GB 压测稳定。

**修复（源码修改，`#4`/`#1` 均包含）：** 在 `bsp/drivers/mmc/sunxi-mmc-v4p5x.c` 的 `sunxi_mmc_set_clk_dly()` 中，kernel tuning 采样延迟只用于非 HS400 模式；HS400 继续使用专用延迟表和 `sunxi_mmc_get_hs400_cmd_dly()`。

```c
if (host->tuning_in_kernel && timing != MMC_TIMING_MMC_HS400) {
    sam_dly = host->kernel_tuning_sample_dly;
    ...
} else {
    ...
    if (timing == MMC_TIMING_MMC_HS400) {
        sunxi_mmc_get_hs400_cmd_dly(host, clk, &hs400_cmd_dly);
        sam_dly = hs400_cmd_dly;
    }
}
```

**验证结果（旧构建 `#4` + 调优 DTB）：**

- 内核：`5.15.154 #4 SMP PREEMPT Sat Dec 12 12:44:58 CST 2026`；
- eMMC 完成 HS200 tuning（`tuning result: 7 - 61, best: 34`）后成功切换到 HS400：
  - `clock: 150000000 Hz`
  - `timing spec: 10 (mmc HS400)`
  - `signal voltage: 1 (1.80 V)`，8 bit；
- 连续两次冷启动复验均稳定进入 150 MHz HS400，HS200 tuning 结果均为 `7 - 61, best: 34`；
- eMMC 启动阶段出现 1 次 `cmd 6, RE RCE`（与原始 DTB 启动相同），驱动重试后成功；未出现 `the host don't support tuning in kernel`；
- 日志中 `4021000`（mmc2，AIC WiFi SDIO）在 WiFi 初始化时出现的 CMD52/CMD7 RTO 属于 WiFi 重新初始化，不是 eMMC，随后自动恢复，不影响根文件系统；
- **压测结果（12:48:27～12:58:33）：** 4 路并发，每路 44 轮 × 256 MB，`O_DIRECT + fsync`，合计约 **44 GB**；`RCE/RTO/I/O error/Aborting/panic/Oops/request already pending/timer timout` 计数为 **0**；压测后仍保持 `150 MHz` HS400，未触发 CQE recovery，eMMC 健康度仍为 `life_time=0x01 0x01`、`pre_eol_info=0x01`。
- **30 分钟长压测（13:01:11～13:31:11）：** 4 路大文件每路 122 轮 × 256 MiB，合计约 **122 GiB**；同时完成 **11,130 次** 4K 文件 `fsync`；30 个每分钟检查点均为 `150000000 Hz` + `timing spec: 10 (mmc HS400)`，温度区间约 **40.4～43.0°C**；`RCE/RTO/I/O error/Aborting/panic/Oops/request already pending/timer timout` 计数为 **0**，无 CQE recovery，根文件系统保持 `rw`，eMMC 健康度仍为 `0x01 0x01` / `0x01`。
- 长压测的 SSH 客户端在 13:31:37 因 1800 秒读超时断开，但板端 `HS400_LONG_STRESS_DONE` 已于 13:31:11 写入 dmesg，测试完整结束，并非板端故障。

**重烧后重新部署（15:25）：** 板子重烧原始镜像后，按第 2-7 步重新部署同一套 `#4` 产物：模块 107 MB、`Image` md5 `771fedf1…`、DTB md5 `80887f55…`、initrd 15 MB、uInitrd 15 MB、`System.map` 5 MB、`config` 177 KB。重启后内核为 `5.15.154 #4`，eMMC 仍为 150 MHz HS400（HS200 tuning `7 - 61, best: 34`）；2 分钟短压测约 8.25 GB + 1,095 次 4K fsync，零 RCE/RTO/I/O error、无 panic。模块拷贝因 NFS 小文件较慢，改为主机打 tar 包、板端解包，最终目录与 `cp -r` 一致。

**干净源码 + 补丁重建（15:57 / 16:24）：** 在 `~/work/avaota/linux-5.15` 上用干净原始源码 + `T527-eMMC-fix.patch` 重新执行 `make sun55i_t527_bsp_defconfig`、`make -j16` 和 `modules_install`，得到新构建 `5.15.154 #1`。部署后 `/boot/Image` md5 `661ac1a5…`，DTB md5 `80887f55…`，initrd/uInitrd 各 15 MB，`/lib/modules/5.15.154` 107 MB，`System.map`/`config` 于 16:52 补齐。重启后内核为 `5.15.154 #1 SMP PREEMPT Sat Dec 12 15:57:29 CST 2026`，eMMC 保持 150 MHz HS400（HS200 tuning `7 - 61, best: 34`）。10 分钟压测（16:52～17:02）：4 路 × 41 轮 × 256 MiB ≈ **41 GiB**，另完成 **5,739 次** 4K `fsync`；10 个检查点全部为 150 MHz HS400，最高温度约 **49.7°C**，`RCE/RTO/I/O error/Aborting/panic/Oops/request already pending/timer timout` 计数为 **0**。

**最终结论：** 同一套源码修复（超时 work / CQE recovery + HS400 采样延迟）已在旧构建 `#4` 和干净源码重建的 `#1` 上验证：`#4` 完成 30 分钟、约 122 GiB + 11,130 次 4K `fsync` 长压测；`#1` 完成 10 分钟、约 41 GiB + 5,739 次 4K `fsync` 压测。两轮均保持 150 MHz HS400，未再出现 RCE/RTO、`request already pending`、`timer timout`、CQE recovery 卡死或 `process_one_work` panic。当前运行 `5.15.154 #1`，`/boot/extlinux/extlinux.conf` 为单一 `AvaotaOS` 启动项（调优 DTB）。
