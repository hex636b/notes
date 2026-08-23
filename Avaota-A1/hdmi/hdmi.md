# Avaota-A1 (T527) HDMI 显示输出指南

## 一、硬件概述

Avaota-A1 开发板基于全志 T527 SoC，板载 HDMI 2.0 接口。

- **SoC**: Allwinner T527 (ARM Cortex-A55 x8)
- **HDMI 版本**: HDMI 2.0，支持最高 1920x1080@60Hz
- **HDMI PHY**: InnoTek PHY
- **HDMI 接口地址**: `0x05520000`

## 二、显示框架与数据流

```
┌─────────────────────────────────────────────────────────┐
│                    用户空间                               │
│  ┌──────────┐   ┌──────────┐   ┌──────────────────┐     │
│  │ fb0 (SPI │   │ modetest │   │ Weston/X11/etc.  │     │
│  │   LCD)   │   │ (DRM)    │   │ (DRM/KMS)        │     │
│  └──────────┘   └────┬─────┘   └───────┬──────────┘     │
│                      │                 │                  │
├──────────────────────┼─────────────────┼─────────────────┤
│                      │      DRM/KMS 内核接口              │
│                      ▼                 ▼                  │
│  ┌──────────────────────────────────────────────┐        │
│  │           sun4i-drm (Allwinner DRM 驱动)       │        │
│  │  ┌─────────┐                                  │        │
│  │  │  DE 0   │── Display Engine (缩放/混合/图层) │        │
│  │  └────┬────┘                                  │        │
│  │       │                                       │        │
│  │  ┌────┴────┐    ┌──────────┐   ┌─────────┐  │        │
│  │  │ TCON 0  │    │ TCON 2   │   │ TCON 3  │  │        │
│  │  │(LCD)    │    │(HDMI)    │   │(TV/VGA) │  │        │
│  │  └────┬────┘    └────┬─────┘   └────┬────┘  │        │
│  │       │              │              │        │        │
│  └───────┼──────────────┼──────────────┼────────┘        │
│          │              │              │                  │
│          ▼              ▼              ▼                  │
│    ┌──────────┐  ┌──────────┐  ┌──────────┐             │
│    │SPI LCD   │  │  HDMI    │  │ TV/VGA   │             │
│    │(ST7789V) │  │Connector │  │          │             │
│    └──────────┘  └──────────┘  └──────────┘             │
└─────────────────────────────────────────────────────────┘
```

**关键组件说明**:

| 组件 | ID | 说明 |
|------|-----|------|
| Connector | 147 (HDMI-A-1) | HDMI 物理接口，EDID 读取/热插拔检测 |
| Encoder | 146 (TMDS) | HDMI 编码器，TMDS 信号编码 |
| CRTC | 100 | 显示管线 0 (vo0 → tcon2 → HDMI) |
| CRTC | 126 | 显示管线 1 (vo1 → tcon3 → TV/VGA) |
| Plane | 93 (Primary) | 主图层，支持 CRTC 100 |
| Plane | 101, 107, 113 | Overlay 图层，支持 CRTC 100 |
| Plane | 120, 127, 133 | 图层，支持 CRTC 126 |
| Framebuffer | /dev/fb0 | SPI LCD (ST7789V, 240x135)，**不是HDMI** |

## 三、软件包安装

### 已安装的软件包

```bash
# modetest 工具（DRM/KMS 测试）
sudo apt-get install -y libdrm-tests

# DRM 开发库（编译自定义程序需要）
sudo apt-get install -y libdrm-dev
```

> **注意**: 系统镜像是命令行版本，默认没有安装图形桌面。

## 四、内核配置

### HDMI 相关内核配置项（已启用）

```
CONFIG_AW_DRM_HDMI_TX=y      # Allwinner HDMI 输出主开关
CONFIG_AW_DRM_HDMI20=y       # HDMI 2.0 支持（自动选择 CEC）
CONFIG_HDMI=y                 # 通用 HDMI 子系统
CONFIG_DRM=y                  # DRM 子系统
```

### HDMI 驱动位置

| 路径 | 说明 |
|------|------|
| `bsp/drivers/drm/sunxi_drm_hdmi.c` | Allwinner DRM HDMI 桥接/编码器（顶层） |
| `bsp/drivers/drm/sunxi_device/sunxi_hdmi.c` | HDMI 设备驱动核心 |
| `bsp/drivers/drm/sunxi_device/hardware/lowlevel_hdmi20/` | HDMI 2.0 底层硬件库 |
| `bsp/drivers/sound/platform/snd_sunxi_codec_hdmi.c` | HDMI 音频 codec |

> 注意：T527 使用的是 Allwinner BSP 定制驱动（`allwinner,sunxi-hdmi`），**不是** upstream Linux DRM 驱动。

## 五、设备树配置

### 板级设备树 (`sun55i-t527-avaota-a1.dts`)

```dts
&hdmi {
    bldo3-supply = <&reg_bldo3>;
    hdmi_power0 = "bldo3";
    hdmi_power_cnt = <1>;
    hdmi_hdcp1x_enable = <1>;
    hdmi_hdcp2x_enable = <0>;
    hdmi_cec_enable = <0>;
    inno_phy = <
         25000 165000 0x01000102 0x1c1c1c1c 0x00000000 0x00000000
        165000 340000 0x01040506 0x1c1c1c1c 0x00000000 0x03030300
        340000 600000 0x010f0f0f 0x1c1c1c1c 0x00000000 0x00000000>;
    status = "okay";
};

&tv0 { status = "okay"; };   /* TCON-TV 0 → HDMI */
&tv1 { status = "okay"; };   /* TCON-TV 1 → TV/VGA */
```

### SoC 级设备树 (`sun55i-t527.dtsi`)

```dts
hdmi: hdmi@5520000 {
    compatible = "allwinner,sunxi-hdmi";
    reg = <0x0 0x05520000 0x0 0x100000>;
    interrupts = <GIC_SPI 93 IRQ_TYPE_LEVEL_HIGH>;
    clocks = <&ccu CLK_HDMI>, <&ccu CLK_HDMI_24M>,
             <&ccu CLK_HDMI_CEC>, <&ccu CLK_TCONTV>;
    resets = <&ccu RST_BUS_HDMI_SUB>, <&ccu RST_BUS_HDMI_MAIN>;
    power-domains = <&pd1 A523_PCK_VO0>;
    ports {
        hdmi_in: port@0 {
            hdmi_in_tcon2: endpoint@0 {
                remote-endpoint = <&tcon2_out_hdmi>;
            };
        };
    };
};
```

### 显示管线连接

```
DE (Display Engine) → TCON2 (5503000) → HDMI (5520000) → 物理HDMI接口
```

## 六、HDMI 输出操作

### 6.1 检测 HDMI 连接状态

```bash
# 检查是否连接显示器
cat /sys/class/drm/card0-HDMI-A-1/status
# 输出: connected

# 检查 EDID（显示器信息）
cat /sys/class/drm/card0-HDMI-A-1/edid | hexdump -C | head -20
```

### 6.2 查看支持的分辨率

```bash
sudo modetest -c
# 会列出 Connector 147 (HDMI-A-1) 的 19 种模式
# 默认首选: 1920x1080@60Hz
```

### 6.3 输出彩色条纹到 HDMI

```bash
# 关键：modetest 必须保持运行！退出时会 teardown 显示管线
# 使用 tail -f /dev/null 保持 stdin 打开

sudo bash -c "tail -f /dev/null | modetest -s 147:#0 -P 93@100:1920x1080"
```

**参数说明**:

| 参数 | 含义 |
|------|------|
| `-s 147:#0` | 在 Connector 147 (HDMI) 上设置 Mode #0 (1920x1080@60) |
| `-P 93@100:1920x1080` | 在 Plane 93 (Primary) 上显示 1920x1080 测试图案，绑定到 CRTC 100 |
| `tail -f /dev/null` | 保持 stdin 打开，防止 modetest 退出 |

### 6.4 测试不同分辨率

```bash
# 1280x720@60 (Mode #9)
sudo bash -c "tail -f /dev/null | modetest -s 147:#9 -P 93@100:1280x720"

# 1024x768@60 (Mode #12)
sudo bash -c "tail -f /dev/null | modetest -s 147:#12 -P 93@100:1024x768"

# 使用首选模式 (-r)
sudo bash -c "tail -f /dev/null | modetest -r -P 93@100:1920x1080"
```

### 6.5 后台运行

```bash
# 后台运行（终端关闭后仍保持输出）
sudo bash -c "nohup bash -c 'tail -f /dev/null | modetest -s 147:#0 -P 93@100:1920x1080' > /tmp/hdmi.log 2>&1 &"

# 停止 HDMI 输出
sudo killall modetest
```

### 6.6 仅设置模式（不显示图案）

```bash
# 只激活 HDMI 输出（黑屏，无测试图案）
sudo bash -c "tail -f /dev/null | modetest -s 147:#0"
```

## 七、支持的 HDMI 分辨率

| 序号 | 分辨率 | 刷新率 | Pixel Clock |
|------|--------|--------|-------------|
| #0 | 1920x1080 | 60Hz | 148.5 MHz |
| #1 | 1920x1080 | 59.94Hz | 148.35 MHz |
| #2 | 1920x1080 | 50Hz | 148.5 MHz |
| #3 | 1680x1050 | 59.88Hz | 119.0 MHz |
| #4 | 1600x900 | 60Hz | 108.0 MHz |
| #5 | 1280x1024 | 60.02Hz | 108.0 MHz |
| #6 | 1440x900 | 59.90Hz | 88.75 MHz |
| #7 | 1280x960 | 60Hz | 108.0 MHz |
| #8 | 1280x800 | 59.91Hz | 71.0 MHz |
| #9 | 1280x720 | 60Hz | 74.25 MHz |
| #10 | 1280x720 | 59.94Hz | 74.176 MHz |
| #11 | 1280x720 | 50Hz | 74.25 MHz |
| #12 | 1024x768 | 60Hz | 65.0 MHz |
| #13 | 800x600 | 60.32Hz | 40.0 MHz |
| #14 | 720x576 | 50Hz | 27.0 MHz |
| #15 | 720x480 | 60Hz | 27.027 MHz |
| #16 | 720x480 | 59.94Hz | 27.0 MHz |
| #17 | 640x480 | 60Hz | 25.2 MHz |
| #18 | 640x480 | 59.94Hz | 25.175 MHz |

## 八、编程输出画面

### 8.1 使用 modetest（最简单）

```bash
# 一行命令输出 1920x1080 彩色条纹
sudo bash -c "tail -f /dev/null | modetest -s 147:#0 -P 93@100:1920x1080"
```

### 8.2 使用 libdrm API（✅ 推荐，已验证可用）

**这是唯一可靠的 C 编程方案。** Allwinner BSP 内核的 DRM 结构体布局与标准 `<drm/drm_mode.h>` 头文件不匹配，直接用 `ioctl()` 调用会导致 SETCRTC/SETPLANE 返回 OK 但实际不生效。必须使用 libdrm API 函数。

```bash
sudo apt-get install -y libdrm-dev
gcc -o hdmi_test hdmi_test.c -I/usr/include/libdrm -ldrm
```

```c
#include <xf86drm.h>
#include <xf86drmMode.h>

int fd = open("/dev/dri/card0", O_RDWR | O_CLOEXEC);
drmSetMaster(fd);

/* 查询 connector 模式（从内核获取，不可硬编码） */
drmModeConnector *conn = drmModeGetConnector(fd, 147);
drmModeModeInfo *mode = &conn->modes[0];  /* #0: 1920x1080@60 */

/* 创建 dumb buffer（需 raw ioctl，libdrm 未封装） */
struct drm_mode_create_dumb creq = { .height=1080, .width=1920, .bpp=32 };
ioctl(fd, DRM_IOCTL_MODE_CREATE_DUMB, &creq);

/* 注册 framebuffer */
uint32_t fb_id;
drmModeAddFB(fd, 1920, 1080, 24, 32, creq.pitch, creq.handle, &fb_id);

/* 映射到用户空间 */
struct drm_mode_map_dumb mreq = { .handle=creq.handle };
ioctl(fd, DRM_IOCTL_MODE_MAP_DUMB, &mreq);
uint8_t *buf = mmap(0, creq.pitch * 1080, PROT_READ|PROT_WRITE, MAP_SHARED, fd, mreq.offset);

/* 设置 CRTC（用 libdrm API，传入内核返回的 mode） */
uint32_t conn_id = 147;
drmModeSetCrtc(fd, 100, fb_id, 0, 0, &conn_id, 1, mode);

/* 设置 Plane */
drmModeSetPlane(fd, 93, 100, fb_id, 0, 0, 0, 1920, 1080,
                0, 0, 1920 << 16, 1080 << 16);

/* 验证 */
drmModeCrtc *info = drmModeGetCrtc(fd, 100);
fprintf(stderr, "fb=%u mode_valid=%d\n", info->buffer_id, info->mode_valid);
```

> **⚠️ 关键经验**：
> 1. **必须用 libdrm API**（`drmModeSetCrtc`/`drmModeSetPlane`/`drmModeGetConnector`），**不能**直接用 `ioctl()` + 硬编码结构体。Allwinner BSP 内核的 `drm_mode_get_connector` 等结构体与标准头文件布局不同，raw ioctl 会静默失败。
> 2. **必须调用 SETPLANE**，仅 SETCRTC 不够。
> 3. **Mode 参数从 `drmModeGetConnector` 获取**，不可硬编码（虽然数值相同，但结构体内部可能有差异）。
> 4. 仍需 raw ioctl 的操作：`DRM_IOCTL_MODE_CREATE_DUMB`、`DRM_IOCTL_MODE_MAP_DUMB`（libdrm 未封装）。
> 5. **必须持有 DRM master**（`drmSetMaster`），否则 SETCRTC/SETPLANE 权限被拒。

### 8.3 使用 modetest（快速验证）

```bash
sudo apt-get install -y libdrm-tests
# 一行命令显示 1920x1080 测试图案
sudo bash -c "tail -f /dev/null | modetest -s 147:#0 -P 93@100:1920x1080"
```

> **注意**: modetest 进程必须保持运行（用 `tail -f /dev/null` 管道保持），退出后显示管线会被拆除。

## 九、注意事项

1. **fb0 是 SPI 小屏**: `/dev/fb0` 对应 ST7789V SPI LCD (240x135)，**不是 HDMI**。HDMI 通过 DRM/KMS 接口输出，不走 fbdev。

2. **modetest 必须保持运行**: Allwinner sun4i-drm 驱动在进程退出释放 DRM master 后会 teardown 显示管线。必须用 `tail -f /dev/null | modetest ...` 保持进程存活。

3. **启动时 HDMI 未连接**: 内核启动时 HDMI 可能尚未热插拔检测到显示器，导致 logo 无法显示。可以在用户空间延迟设置 HDMI 输出。

4. **HDCP**: 板级设备树默认启用 HDCP 1.x，禁用 HDCP 2.x 和 CEC。

5. **EDID 解析警告**: 内核日志中 `dw edid parse dtd timing pixel clock[0KHz] invalid!` 是 EDID 解析警告，不影响正常使用。

6. **initramfs 空间不足**: 安装额外包时可能出现 `No space left on device` 导致 initramfs 更新失败，不影响 HDMI 功能。

## 十、常见问题

### Q: modetest 退出后画面消失？
A: Allwinner DRM 驱动会在进程退出时释放 DRM master 并重置显示状态。解决方案是保持 modetest 进程运行。

### Q: HDMI 显示 connected 但黑屏？
A: 需要通过 modetest 设置模式并激活 plane。仅连接显示器不会自动显示内容。

### Q: fb0 写入内容会显示到 HDMI 吗？
A: 不会。fb0 是 SPI LCD 的 framebuffer，与 HDMI 完全独立。

### Q: 如何开机自动输出到 HDMI？
A: 可以在 `/etc/rc.local` 或 systemd service 中添加 modetest 命令：
```bash
# /etc/rc.local
(sleep 10 && bash -c 'tail -f /dev/null | modetest -s 147:#0 -P 93@100:1920x1080' &)
exit 0
```
