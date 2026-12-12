# Avaota-A1（T527）eMMC 稳定性与启动卡顿问题分析报告

## 1. 概述

| 项目 | 内容 |
| --- | --- |
| 平台 | Avaota-A1，Allwinner T527 |
| 内核 | Linux 5.15.154（BSP） |
| eMMC | HAG4a2，14.7 GiB，8 bit，HS400 150 MHz |
| 根文件系统 | `/dev/mmcblk1p2` |
| 现象 | 持续写入或空闲写日志一段时间后出现 `RCE`/`RTO`、I/O error；严重时 ext4 remount read-only；早期版本还会触发 `process_one_work` 空指针 panic |
| 衍生问题 | 为消除 VCCQ 2.1V 而收紧 CLDO1 约束后，启动时 AXP2202 驱动算出随机的电压爬升延时，`mdelay()` 卡住 **126～150 秒**（详见第 7 章） |

**结论：eMMC 问题由两层原因叠加造成；修复过程还引出一个启动卡顿问题。**

1. **触发层：eMMC VCCQ 实际为 2.1V，超出 1.8V I/O 规范。**  
   原理图要求 CLDO1 → VCC-PC → eMMC VCCQ = 1.8V，但 boot0/U-Boot 将 CLDO1 留在 2.1V；DTS 的 `sunxi-dis-signal-vol-sw` 又让内核跳过 vqmmc 电压切换，导致 2.1V 一直未被纠正。2.1V 不在 1.8V 模式（1.70～1.95V）内，也不在 3.3V 模式（2.7～3.6V）内，时序余量不足，先出现命令响应 CRC 错（RCE），再发展为 CMD12/CMD25 超时（RTO）。

2. **致命层：BSP 驱动把链路错误放大成 panic / 只读。**  
   包括重复 `INIT_DELAYED_WORK` 破坏 workqueue、CQE recovery 不清理遗留 `host->mrq`、HS200 tuning 延迟误用于 HS400。

3. **衍生问题：CLDO1 1.8V 约束触发 AXP2202 驱动潜伏 bug。**  
   约束收紧后，注册阶段必须把 2.1V 改成 1.8V，`set_voltage_time_sel()` 却拿到 MFD 结构体指针当 `step/final`，算出上亿微秒的延时并 `mdelay()` 死等。修复见 4.3 与第 7 章。

**A/B 验证结果：**

- **1.8V**：2 小时低压力测试 + 30 分钟高强度 112 GiB / 14,232 次 4K `fsync`，全程 HS400，零 `RCE/RTO/I/O error`。
- **2.1V pre-fix**：同一低压力负载约 **1 分 49 秒**复现 `RCE/RTO`，eMMC 回落到 50 MHz HS，最终 remount read-only。
- 2.1V 复现时 **没有 panic / Oops / request already pending**，说明驱动补丁有效，但不能阻止链路本身失联。

---

## 2. 根因分析

### 2.1 eMMC VCCQ 2.1V 超规格

#### 电源树

- eMMC `U8` 的 `VCCQ` 引脚（C6/P5/P3/N4/M4）接 **VCC-PC**；
- PMIC **CLDO1 → VCC-PC，标注 1.8V**；
- `VCC` 引脚（K9/F5/E6/J10）接 **VCC-NAND**，由 CLDO3 提供 3.3V；
- `VDDI`（C2）是 eMMC 内部 LDO 输出，仅接去耦电容。

| eMMC 管脚 | 板级网络 | 供电源 | 正常值 | 规范 |
| --- | --- | --- | --- | --- |
| `VCC`：K9、F5、E6、J10 | VCC-NAND | CLDO3 | 3.3V | 2.7～3.6V |
| `VCCQ`：C6、P5、P3、N4、M4 | VCC-PC | CLDO1 | **1.8V** | 1.8V I/O：**1.70～1.95V**；3.3V I/O：2.7～3.6V |
| `VDDI`：C2 | EMMC-VDDI | 内部 LDO | 仅去耦 | 不接外部电源 |
| `VSS`/`VSSQ` | GND | — | 0V | — |

`CLK`/`CMD`/`DAT0-7`/`DS`/`RST_n` 均工作在 VCCQ 域，电压跟随 VCCQ。VCCQ 为 2.1V 时，这些信号也处于 2.1V 域，与 SoC SDC2 的 1.8V I/O 不匹配。

#### PMIC 实际值

AXP2202 CLDO1：

- I2C bus 6，地址 `0x35`；
- 配置寄存器 `AXP2202_CLDO1_CFG = 0x9b`；
- 电压公式：`V = 500mV + selector × 100mV`。

| 状态 | 寄存器 `0x9b` | 电压 |
| --- | --- | --- |
| 修复前 | `0x10` = 16 | **2100mV** |
| 修复后 | `0x0d` = 13 | **1800mV** |

`regulator_summary` 确认：

```text
axp2202-cldo1                 1    3      0 unknown  1800mV
   4022000.sdmmc-vqmmc        1
```

#### 为什么内核没有纠正

`&sdc2` 中配置了：

```dts
sunxi-dis-signal-vol-sw;
```

驱动 `sunxi_mmc_signal_voltage_switch()` 在此属性存在时直接返回：

```c
disable_vol_switch =
    of_property_read_bool(np, "sunxi-dis-signal-vol-sw");

if (disable_vol_switch || (!vol_switch_without_pmu)) {
    SM_DBG(mmc_dev(mmc), "disable signal voltage-switch\n");
    return 0;
}
```

因此内核不会调用 `regulator_set_voltage(vqmmc, 1800000, 1800000)`。MMC 核心的 `ios.signal_voltage` 仍记录为 1.8V，但 PMIC 实际输出 2.1V。这就是只看 `ios` 无法发现问题的原因。

#### 规范判断

- HS200/HS400 必须使用 **1.8V VCCQ**；
- JEDEC 工作范围：**1.70～1.95V**；
- 常见 datasheet 推荐 1.8V ±5%（约 1.71～1.89V）；
- 2.1V 高于 1.8V 模式上限 1.95V，又低于 3.3V 模式下限 2.7V，属于非法中间电压。

### 2.2 BSP 驱动错误放大

#### 重复 `INIT_DELAYED_WORK`

修改前，`sunxi_mmc_request_parallel()` 对每个请求执行：

```c
if (cmd->opcode == SD_SWITCH_VOLTAGE && ...)
    INIT_DELAYED_WORK(&host->sunxi_timerout_work, sunxi_cmd11_timerout_handle);
else if (host->ctl_spec_cap & SUNXI_SC_EN_TIMEOUT_DETECT)
    INIT_DELAYED_WORK(&host->sunxi_timerout_work, sunxi_timerout_handle);
```

如果 work 已入队或正在运行，再次 `INIT_DELAYED_WORK` 会清除 PWQ 标志，但 work 仍留在 worker pool 链表上。worker 处理时 `get_work_pwq()` 返回 NULL，`process_one_work()` 访问 `pwq->wq->flags`，触发空指针 Oops，最终 panic。

修复：

- probe 时只初始化一次 `sunxi_timerout_work`；
- 新增统一入口 `sunxi_mmc_timerout_work()`，根据当前请求的 opcode 分发 CMD11/普通超时；
- `sunxi_timerout_handle()` 仅在 `host->mrq` 仍存在时续期。

#### CQE recovery 遗留 `host->mrq`

BSP 的 CQE recovery 在控制器复位后没有清理传统路径遗留的 `host->mrq`。recovery 需要通过 `mmc_wait_for_cmd()` 发送 CMD12/CMDQ_TASK_MGMT，却全部撞上 `request already pending`，返回 `-EBUSY`。随后 cache flush 失败、ext4 元数据写失败、journal abort、文件系统只读。

修复：`sunxi_mmc_cqe_disable()` 在 recovery 时检测遗留 `host->mrq`，以 `-ETIMEDOUT` 完成并清空。

#### HS200 tuning 延迟误用于 HS400

`sunxi_mmc_execute_tuning()` 在 HS200 模式扫描 64 个采样点，得到 `kernel_tuning_sample_dly`。原 `sunxi_mmc_set_clk_dly()` 在 `tuning_in_kernel` 为真时把这个值直接用于 HS400，绕过 HS400 专用延迟表，导致切换失败并回落到 50 MHz HS。

修复：kernel tuning 采样延迟只用于非 HS400 模式；HS400 保留 `sunxi_mmc_get_hs400_cmd_dly()` 和专用延迟表。

---

## 3. 复现与验证

### 3.1 A/B 条件

同一块板、同一颗 eMMC、同一板载 USB 风扇、同一低压力负载；唯一变量是 VCCQ。

负载：

- 4K `fsync`，每 5 秒；
- 16 MiB `fsync`，每 10 分钟。

### 3.2 测试结果

| 条件 | 负载/时长 | 结果 |
| --- | --- | --- |
| **1.8V** | 低压力 2 小时 | 1432 轮，12 个检查点，**0 错误**，HS400 |
| **1.8V** | 高强度 30 分钟：4 路 × 112 × 256 MiB + 4K fsync | **112 GiB / 14,232 次 fsync，0 错误**，HS400 |
| **2.1V pre-fix** | 同一低压力 | **约 1 分 49 秒复现 RCE/RTO**，回落 50 MHz HS，最终 remount ro |
| 1.8V 补充 | 只读全盘扫描 15,028 MiB | 0 读错误 |
| 1.8V 补充 | 8 GiB 写读位置扫描（128 × 64 MiB） | 0 失败，84 个 extent |

1.8V 全程：

- `150 MHz HS400 / 1.80V / 8bit`
- 根分区 `rw`
- `mmc1` RCE/RTO/I/O error：0
- 温度：低压力约 34～35°C；高强度约 35～36°C

### 3.3 2.1V 复现时间线

| 相对时间 | 事件 |
| --- | --- |
| T+0 | 低压力测试启动 |
| T+1m49s | 首次 `RE RCE` |
| 同时 | CQE recovery、CMD12 RTO、CMD25 WR RTO、`manual stop command failed 100` |
| T+8m37s | superblock 写失败，ext4 `Remounting filesystem read-only` |
| 复现统计 | `smc 1 p2 err` 11,094 行；`panic`/`Oops`/`request already pending` 0 次 |

关键日志：

```text
[  142.423016] sunxi:sunxi_mmc_hostsmc 1 p2 err,  RE RCE !!
[  142.433238] recovery to disabled cqe sunxi_mmc_cqe_disable 3140
[  142.444232] smc 1 p2 err, cmd 12, RTO !!
[  142.544213] smc 1 p2 err, cmd 25, WR RTO !!
[  142.567568] send  manual stop command failed 100
[  550.596566] EXT4-fs (mmcblk1p2): Remounting filesystem read-only
```

2.1V 复现时没有 panic/Oops，说明驱动补丁仍然有效；但链路本身仍会失联并导致文件系统只读。

### 3.4 位置假设

早期失败点分布在约 128 MiB、192 MiB、1.07 GiB、12.0 GiB 等多个区域。1.8V 下的全盘只读扫描和 8 GiB 写读扫描覆盖了低、中、高多个物理位置，未发现固定坏块。当前证据更支持“电压/时序余量”而非“单一坏位置”。12.0 GiB 的具体失败块当时被文件系统元数据占用，未做破坏性覆盖测试，这是残余不确定性。

---

## 4. 修复方案

### 4.1 驱动修改

`bsp/drivers/mmc/sunxi-mmc.c`：

- probe 时只初始化一次 `sunxi_timerout_work`；
- 新增统一超时分发入口 `sunxi_mmc_timerout_work()`；
- `sunxi_timerout_handle()` 无请求时不再续期；
- `sunxi_cmd11_timerout_handle()` 增加 `mrq == NULL` 保护；
- `sunxi_mmc_cqe_disable()` recovery 时丢弃遗留 `host->mrq`。

`bsp/drivers/mmc/sunxi-mmc-v4p5x.c`：

- kernel tuning 采样延迟只用于非 HS400 模式；
- HS400 保留专用延迟表和 `sunxi_mmc_get_hs400_cmd_dly()`。

### 4.2 DTS 修改

`arch/arm64/boot/dts/allwinner/sun55i-t527-avaota-a1.dts`：

```dts
reg_cldo1: cldo1 {
    regulator-name = "axp2202-cldo1";
    /*
     * CLDO1 feeds VCC-PC, the eMMC VCCQ rail.
     * The schematic specifies 1.8V; boot0/U-Boot leaves it at 2.1V.
     */
    regulator-min-microvolt = <1800000>;
    regulator-max-microvolt = <1800000>;
    regulator-enable-ramp-delay = <1000>;
};
```

```dts
&sdc2 {
    bus-width = <8>;
    mmc-hs200-1_8v;
    mmc-hs400-1_8v;
    sunxi-dis-signal-vol-sw;   /* VCC-PC 是固定 1.8V 域，不能切 3.3V */
    max-frequency = <150000000>;
    execute_tuning_in_kernel;  /* 让内核重新校准 HS200/HS400 采样点 */
    vmmc-supply = <&reg_cldo3>;   /* eMMC VCC 3.3V */
    vqmmc-supply = <&reg_cldo1>;  /* eMMC VCCQ 1.8V */
};
```

启动日志确认：

```text
axp2202-cldo1: Bringing 2100000uV into 1800000-1800000uV
```

> 注意：这条约束是消除 VCCQ 2.1V 的关键，但它会触发 4.3 描述的 AXP2202 驱动 bug。
> 两者必须一起部署，否则每次启动都会多等 126 秒以上。

### 4.3 AXP2202 regulator 驱动修改

`bsp/drivers/power/regulator/axp2101-regulator.c`：

- 把 `axp_reg_data` 的 `devm_kzalloc()` 提前到 `devm_regulator_register()` 之前；
- 设置 `config.driver_data = rdev_data`，使注册期间的 `set_voltage_time_sel()` 拿到正确对象；
- 注册完成后仍按 DT 的 `regulator-step-delay-us` / `regulator-final-delay-us` 填充，
  运行期调压行为不变。

根因与验证见第 7 章。

### 4.4 补丁与产物

- 完整补丁：`T527-eMMC-fix.patch`，基于 `linux-5.15.tgz` 基线，包含 4 个文件：
  - `bsp/drivers/mmc/sunxi-mmc.c`
  - `bsp/drivers/mmc/sunxi-mmc-v4p5x.c`
  - `arch/arm64/boot/dts/allwinner/sun55i-t527-avaota-a1.dts`
  - `bsp/drivers/power/regulator/axp2101-regulator.c`
- 补丁已通过 `patch -p1 --dry-run` 验证；实际应用到基线后与目标源码树逐字节一致；
- 部署时使用 1.8V 修复 DTB + 修复后的 `Image` + 重新生成的 initramfs。

---

## 5. 回归监控

### 5.1 健康日志

`/var/log/emmc-health.log` 每分钟记录一行，包含真实 PMIC 设定值：

```text
2026-12-12 22:42:07 | mmc1: 150000000 Hz | 10 (mmc HS400) | 1 (1.80 V) |
cldo1=1800mV(0x0d) cldo3=3300mV | root: rw,noatime | ... | dmesg_errs=10
```

关键字段：

- `cldo1=1800mV(0x0d)`：eMMC VCCQ 实际设定值；
- `cldo3=3300mV`：eMMC VCC 实际设定值；
- `mmc1: 150000000 Hz | 10 (mmc HS400) | 1 (1.80 V)`：MMC 请求状态；
- `root: rw,noatime`：根分区是否只读；
- `dmesg_errs`：`RCE/RTO/I/O error/Aborting/panic/Oops` 累计计数。

### 5.2 正常基线

- `cldo1=1800mV(0x0d)`；
- `cldo3=3300mV`；
- `150 MHz HS400 / 1.80V / 8bit`；
- 根分区 `rw`；
- `mmc1` 的 `smc 1 p2 err` 为 0。

### 5.3 检查命令

```bash
tail -n 20 /var/log/emmc-health.log
sudo i2cget -y -f 6 0x35 0x9b
sudo cat /sys/kernel/debug/regulator/regulator_summary | grep -E 'cldo1|sdmmc-vqmmc'
sudo cat /sys/kernel/debug/mmc1/ios
journalctl -b -k | grep -E 'smc 1 p2|I/O error|Remounting|retry give|panic|Oops'
```

---

## 6. 风险与建议

1. **保持 VCCQ 1.8V**：不要回到 2.1V；2.1V 已通过 A/B 复现，属于超规格运行。
2. **保留驱动补丁**：即使 VCCQ 正常，workqueue/CQE recovery 修复仍应保留。
3. **保留 AXP2202 驱动修改**：它与 DTS 的 1.8V 约束是一对，缺一个就会在启动时卡 126 秒以上（见第 7 章）。
4. **eMMC 型号较老**：`HAG4a2` 生产日期约 2017 年，健康度为 `life_time=0x01 0x01`、`pre_eol_info=0x01`。若后续仍偶发 `RCE/RTO`，优先降级到 HS200 150 MHz 或 HS400 100 MHz。
5. **风扇影响**：A/B 两段均使用板载 USB 风扇，主要变量是 VCCQ。若要单独验证风扇的供电/震动/EMI，可用外部 5V 供电并将风扇与板子隔离，作为对照实验。
6. **官方仓库**：`AvaotaSBC/linux` 的 `linux-5.15` 分支未包含本次修复；补丁需本地保留。
7. **位置假设**：若再次偶发，先记录失败 LBA，再决定是否需要坏块测试。

---

## 7. 衍生问题：CLDO1 1.8V 约束引发的启动卡顿（126 秒）

### 7.1 现象

dmesg 中 `axp2202-cldo1` 把电压从 2.1V 纠正到 1.8V 时长时间停顿：

```text
[    0.953592] axp2202-cldo1: Bringing 2100000uV into 1800000-1800000uV
[  127.534759] axp2202-cldo1: supplied by regulator-dummy
```

两次启动分别为 **126.58 s / 150.52 s**，时长不固定。
处理前 `systemd-analyze`：`kernel 2min 15.8s + userspace 2min 35s = 4min 50s`。

### 7.2 与 eMMC 补丁的关系

不是 eMMC 驱动补丁引入的，而是同一份补丁里的 **DTS 改动**触发了 AXP 驱动中早已存在的 bug。

| 阶段 | `reg_cldo1` 约束 | 注册时是否调压 | 是否卡顿 |
| --- | --- | --- | --- |
| eMMC 补丁前 | 500000–3500000 µV | 2100mV 在范围内，不调压 | 否 |
| eMMC 补丁后 | 1800000–1800000 µV | 2100mV 越界，必须调压 | 是 |

`regulator_register()` → `set_machine_constraints()` → `machine_constraints_voltage()`
在 `apply_uV` 生效且当前电压越界时调用 `_regulator_do_set_voltage()`，
后者在电压写成功后会调用 `ops->set_voltage_time_sel()` 计算"电压爬升时间"，
再用 `mdelay()` 等待。

### 7.3 定位过程

1. 对比 dmesg 时间戳，确认 126 s 空档位于 cldo1 注册流程内；
2. 运行态实测 `i2cget` 只有 4~7 ms，排除 I2C 总线本身；
3. 内核未开 `CONFIG_FTRACE`、`CONFIG_SOFTLOCKUP_DETECTOR`，长时间 `mdelay()` 不会告警；
4. 临时插桩 `_regulator_do_set_voltage()`、`set_machine_constraints()`、`regulator_register()`、
   `__i2c_transfer()`（>100ms 才打印）；
5. 结果：没有任何 >100ms 的 I2C 传输，卡顿 100% 在 `_regulator_do_set_voltage()` 内部；
6. 在 `axp2101_set_voltage_time_sel()` 中打印入参和中间值：

   ```text
   AXPDBG axp2202-cldo1: drvdata=ffffff80002fbe80 old=16 new=13
          step=42143776 final=4294967168 -> 126431200 us
   ```

### 7.4 根因

`axp2101_set_voltage_time_sel()` 通过 `rdev_get_drvdata()` 取 `axp_reg_data`：

```c
struct axp_reg_data {
    struct regulator_delay rdev_delay;   /* offset 0: u32 step; u32 final */
    ...
};
```

但 `axp2101_regulator_probe()` 的顺序是：

```c
struct regulator_config config = { .driver_data = axp20x };   /* MFD 结构体 */
...
rdev = devm_regulator_register(&pdev->dev, desc, &config);    /* 注册，内部会调压 */
...
rdev_data = devm_kzalloc(...);                                /* 太晚了 */
rdev->reg_data = rdev_data;
```

于是注册阶段 `rdev_get_drvdata()` 返回的是 `struct axp20x_dev *`，
其第一个成员是 `struct device *dev`：

- `step` = `dev` 指针低 32 位 = `0x02832DA0` = 42143776
- `final` = `dev` 指针高 32 位 = `0xFFFFFF80` = 4294967168

`3 * step + final` 按 32 位截断得到 **126431200 µs**，`mdelay(126431)` 死等约 126 秒。
每次启动 `dev` 指针地址不同，所以耗时不固定（126 s / 150 s）。

### 7.5 修复

见 4.3。注册期 delay 为 0，运行期仍按 DT 的 `step/final` 等待。

### 7.6 验证结果（内核 #4）

```text
[    0.959988] axp2202-cldo1: Bringing 2100000uV into 1800000-1800000uV
[    0.966768] axp2202-cldo1: supplied by regulator-dummy
```

| 指标 | 修复前 | 修复后 |
| --- | --- | --- |
| cldo1 调压耗时 | 126.4 s | **6.8 ms** |
| kernel 启动 | 2min 15.8s | **9.10 s** |
| userspace | 2min 35s | 9.55 s（mask networkd 等待后，见网络配置文档） |
| 总启动 | 4min 50s | **18.66 s** |
| 其它 >1s 空档 | 15.3 s、12.3 s | 消失（同一 bug） |
| eMMC 状态 | HS400 150MHz / 1.8V | HS400 150MHz / 1.8V |
| `smc 1` 错误 | 0 | 0 |
| 根分区 | rw,noatime | rw,noatime |

### 7.7 其它观察

1. **`smc 2 p1 err, cmd 52/7, RTO` 共 9 次**：与本次修改无关，修复前后次数完全一致，
   属于 mmc2（SD/SDIO）侧问题。
2. **用户态 2 分钟**是另一个独立问题（`systemd-networkd-wait-online`），
   处理记录见 `T527-启动优化-网络配置.md`。
3. 板端可清理：`/lib/modules/5.15.154.bak`（107M）、`/boot/Image.good`（27M）。


