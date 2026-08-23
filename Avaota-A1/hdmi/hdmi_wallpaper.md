# HDMI 时钟壁纸

Avaota-A1 (Allwinner T527) HDMI 输出的模拟时钟 + 日期壁纸。

## 视觉效果

- 深蓝渐变背景
- 圆形模拟时钟（白色时针、浅蓝分针、红色秒针）
- 12 个小时刻度 + 60 个分钟刻度
- 数字时间 `HH:MM:SS`
- 日期 `YYYY-MM-DD`
- 星期几

## 编译

```bash
gcc -O2 -o hdmi_wallpaper hdmi_wallpaper.c -I/usr/include/libdrm -ldrm -lm
```

## 运行

```bash
# 后台运行
setsid nohup sudo /tmp/hdmi_wallpaper > /tmp/hud.log 2>&1 &

# 停止
sudo killall hdmi_wallpaper
```

## 部署

```bash
scp hdmi_wallpaper.c avaota@192.168.1.82:/tmp/
ssh avaota@192.168.1.82
cd /tmp && gcc -O2 -o hdmi_wallpaper hdmi_wallpaper.c -I/usr/include/libdrm -ldrm -lm
setsid nohup sudo /tmp/hdmi_wallpaper > /tmp/hud.log 2>&1 &
```

## 性能

- 分辨率：1920x1080@60Hz
- CPU 占用：~10%（仅秒变化时重绘，背景渲染一次复用）
- 5x7 位图字体，无外部字体依赖
