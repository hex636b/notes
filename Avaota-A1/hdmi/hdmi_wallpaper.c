/*
 * hdmi_wallpaper.c - Analog Clock + Date Wallpaper
 * Allwinner T527 / Avaota-A1 via libdrm
 */

#define _GNU_SOURCE

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <math.h>
#include <unistd.h>
#include <fcntl.h>
#include <errno.h>
#include <signal.h>
#include <stdint.h>
#include <time.h>
#include <sys/mman.h>
#include <sys/ioctl.h>
#include <drm/drm.h>
#include <drm/drm_mode.h>
#include <xf86drm.h>
#include <xf86drmMode.h>

#define W 1920
#define H 1080

static volatile int running = 1;
static void sig_handler(int sig) { running = 0; }

/* ---- DRM dumb buffer ---- */
struct dumb_buf {
	uint32_t handle, pitch, fb_id;
	uint64_t size;
	uint8_t *map;
};

static int create_dumb(int fd, uint32_t w, uint32_t h, struct dumb_buf *buf)
{
	struct drm_mode_create_dumb creq = { .width=w, .height=h, .bpp=32 };
	if (ioctl(fd, DRM_IOCTL_MODE_CREATE_DUMB, &creq)) return -1;
	buf->handle = creq.handle;
	buf->pitch = creq.pitch;
	buf->size = creq.size;
	if (drmModeAddFB(fd, w, h, 24, 32, buf->pitch, buf->handle, &buf->fb_id)) return -1;
	struct drm_mode_map_dumb mreq = { .handle = buf->handle };
	if (ioctl(fd, DRM_IOCTL_MODE_MAP_DUMB, &mreq)) return -1;
	buf->map = mmap(0, buf->size, PROT_READ|PROT_WRITE, MAP_SHARED, fd, mreq.offset);
	if (buf->map == MAP_FAILED) return -1;
	return 0;
}

static void destroy_dumb(int fd, struct dumb_buf *buf)
{
	if (buf->map && buf->map != MAP_FAILED) munmap(buf->map, buf->size);
	if (buf->fb_id) drmModeRmFB(fd, buf->fb_id);
	if (buf->handle) {
		struct drm_mode_destroy_dumb d = { .handle = buf->handle };
		ioctl(fd, DRM_IOCTL_MODE_DESTROY_DUMB, &d);
	}
}

/* ---- pixel helpers (DRM XRGB8888: B in low byte) ---- */
static inline uint32_t rgba(uint8_t r, uint8_t g, uint8_t b, uint8_t a)
{
	return (a << 24) | (r << 16) | (g << 8) | b;
}

static inline void put_px(uint32_t *fb, int x, int y, uint32_t c)
{
	if (x >= 0 && x < W && y >= 0 && y < H)
		fb[y * W + x] = c;
}

static void draw_line(uint32_t *fb, int x0, int y0, int x1, int y1, uint32_t c)
{
	int dx = abs(x1-x0), sx = x0<x1?1:-1;
	int dy = -abs(y1-y0), sy = y0<y1?1:-1;
	int err = dx+dy;
	while (1) {
		put_px(fb, x0, y0, c);
		if (x0==x1 && y0==y1) break;
		int e2 = 2*err;
		if (e2 >= dy) { err += dy; x0 += sx; }
		if (e2 <= dx) { err += dx; y0 += sy; }
	}
}

static void draw_circle(uint32_t *fb, int cx, int cy, int r, uint32_t c)
{
	int x = r, y = 0, d = 1-r;
	while (x >= y) {
		put_px(fb, cx+x, cy+y, c); put_px(fb, cx-x, cy+y, c);
		put_px(fb, cx+x, cy-y, c); put_px(fb, cx-x, cy-y, c);
		put_px(fb, cx+y, cy+x, c); put_px(fb, cx-y, cy+x, c);
		put_px(fb, cx+y, cy-x, c); put_px(fb, cx-y, cy-x, c);
		y++;
		if (d <= 0) d += 2*y+1;
		else { x--; d += 2*(y-x)+1; }
	}
}

static void draw_circle_filled(uint32_t *fb, int cx, int cy, int r, uint32_t c)
{
	for (int y = -r; y <= r; y++)
		for (int x = -r; x <= r; x++)
			if (x*x + y*y <= r*r)
				put_px(fb, cx+x, cy+y, c);
}

static void draw_thick_line(uint32_t *fb, int x0, int y0, int x1, int y1, int thick, uint32_t c)
{
	int dx = abs(x1-x0), sx = x0<x1?1:-1;
	int dy = -abs(y1-y0), sy = y0<y1?1:-1;
	int err = dx+dy;
	int half = thick/2;
	while (1) {
		for (int i = -half; i <= half; i++) {
			if (dx > dy)
				put_px(fb, x0, y0+i, c);
			else
				put_px(fb, x0+i, y0, c);
		}
		if (x0==x1 && y0==y1) break;
		int e2 = 2*err;
		if (e2 >= dy) { err += dy; x0 += sx; }
		if (e2 <= dx) { err += dx; y0 += sy; }
	}
}

/* ---- 5x7 bitmap font for digits and basic chars ---- */
static const uint8_t font_5x7[][7] = {
	/* 0 */ { 0x0E,0x11,0x13,0x15,0x19,0x11,0x0E },
	/* 1 */ { 0x04,0x0C,0x04,0x04,0x04,0x04,0x0E },
	/* 2 */ { 0x0E,0x11,0x01,0x02,0x04,0x08,0x1F },
	/* 3 */ { 0x1F,0x02,0x04,0x02,0x01,0x11,0x0E },
	/* 4 */ { 0x02,0x06,0x0A,0x12,0x1F,0x02,0x02 },
	/* 5 */ { 0x1F,0x10,0x1E,0x01,0x01,0x11,0x0E },
	/* 6 */ { 0x06,0x08,0x10,0x1E,0x11,0x11,0x0E },
	/* 7 */ { 0x1F,0x01,0x02,0x04,0x08,0x08,0x08 },
	/* 8 */ { 0x0E,0x11,0x11,0x0E,0x11,0x11,0x0E },
	/* 9 */ { 0x0E,0x11,0x11,0x0F,0x01,0x02,0x0C },
	/* : */ { 0x00,0x00,0x04,0x00,0x04,0x00,0x00 },
	/* - */ { 0x00,0x00,0x00,0x1F,0x00,0x00,0x00 },
	/* / */ { 0x00,0x01,0x02,0x04,0x08,0x10,0x00 },
	/* space */ { 0x00,0x00,0x00,0x00,0x00,0x00,0x00 },
	/* . */ { 0x00,0x00,0x00,0x00,0x00,0x00,0x04 },
};

static int char_to_index(char c)
{
	if (c >= '0' && c <= '9') return c - '0';
	if (c == ':') return 10;
	if (c == '-') return 11;
	if (c == '/') return 12;
	if (c == ' ') return 13;
	if (c == '.') return 14;
	return 13; /* space for unknown */
}

static inline uint32_t blend_alpha(uint32_t dst, uint32_t src, uint8_t a)
{
	if (a == 0) return dst;
	if (a == 255) return src;
	uint8_t da = 255 - a;
	uint8_t dr = (dst>>16)&0xff, dg = (dst>>8)&0xff, db = dst&0xff;
	uint8_t sr = (src>>16)&0xff, sg = (src>>8)&0xff, sb = src&0xff;
	uint8_t r = (sr*a + dr*da) >> 8;
	uint8_t g = (sg*a + dg*da) >> 8;
	uint8_t b = (sb*a + db*da) >> 8;
	return rgba(r, g, b, 255);
}

static inline int glyph_sample(const uint8_t *glyph, float fx, float fy)
{
	/* bilinear sample the 5x7 bitmap at fractional coords, returns 0-255 */
	int ix = (int)fx, iy = (int)fy;
	if (ix < 0 || ix >= 5 || iy < 0 || iy >= 7) return 0;
	float dx = fx - ix, dy = fy - iy;
	int v00 = (glyph[iy] >> (4-ix)) & 1;
	int v10 = (ix < 4) ? ((glyph[iy] >> (3-ix)) & 1) : 0;
	int v01 = (iy < 6) ? ((glyph[iy+1] >> (4-ix)) & 1) : 0;
	int v11 = (ix < 4 && iy < 6) ? ((glyph[iy+1] >> (3-ix)) & 1) : 0;
	float val = v00*(1-dx)*(1-dy) + v10*dx*(1-dy) + v01*(1-dx)*dy + v11*dx*dy;
	/* boost contrast: remap 0-1 through a curve */
	val = val * val * (3.0f - 2.0f * val); /* smoothstep */
	return (int)(val * 255);
}

static void draw_char(uint32_t *fb, int x, int y, char c, int scale, uint32_t color)
{
	int idx = char_to_index(c);
	const uint8_t *glyph = font_5x7[idx];
	uint8_t cr = (color>>16)&0xff, cg = (color>>8)&0xff, cb = color&0xff;
	for (int py = 0; py < 7 * scale; py++) {
		float fy = (float)py / scale;
		for (int px = 0; px < 5 * scale; px++) {
			float fx = (float)px / scale;
			int a = glyph_sample(glyph, fx, fy);
			if (a < 5) continue;
			int sx = x + px, sy = y + py;
			if (sx < 0 || sx >= W || sy < 0 || sy >= H) continue;
			uint32_t dst = fb[sy * W + sx];
			uint8_t dd = (dst>>16)&0xff, dg = (dst>>8)&0xff, db = dst&0xff;
			uint8_t r = (cr*a + dd*(255-a)) >> 8;
			uint8_t g = (cg*a + dg*(255-a)) >> 8;
			uint8_t b = (cb*a + db*(255-a)) >> 8;
			fb[sy * W + sx] = rgba(r, g, b, 255);
		}
	}
}

static void draw_string(uint32_t *fb, int x, int y, const char *s, int scale, uint32_t color)
{
	while (*s) {
		draw_char(fb, x, y, *s, scale, color);
		x += 6 * scale;
		s++;
	}
}

/* ---- clock rendering ---- */
#define CX (W/2)
#define CY (H/2 - 40)
#define CLOCK_R 300

static void render_clock_face(uint32_t *fb)
{
	/* outer ring */
	draw_circle(fb, CX, CY, CLOCK_R, rgba(0, 200, 255, 255));
	draw_circle(fb, CX, CY, CLOCK_R+1, rgba(0, 120, 180, 120));

	/* hour marks */
	for (int i = 0; i < 12; i++) {
		double a = i * M_PI / 6.0 - M_PI/2;
		int inner = (i % 3 == 0) ? CLOCK_R - 35 : CLOCK_R - 20;
		int outer = CLOCK_R - 5;
		int x0 = CX + (int)(inner * cos(a));
		int y0 = CY + (int)(inner * sin(a));
		int x1 = CX + (int)(outer * cos(a));
		int y1 = CY + (int)(outer * sin(a));
		int thick = (i % 3 == 0) ? 4 : 2;
		uint32_t c = (i % 3 == 0) ? rgba(255,255,255,255) : rgba(0,180,220,200);
		draw_thick_line(fb, x0, y0, x1, y1, thick, c);
	}

	/* minute ticks */
	for (int i = 0; i < 60; i++) {
		if (i % 5 == 0) continue;
		double a = i * M_PI / 30.0 - M_PI/2;
		int x0 = CX + (int)((CLOCK_R - 10) * cos(a));
		int y0 = CY + (int)((CLOCK_R - 10) * sin(a));
		int x1 = CX + (int)((CLOCK_R - 5) * cos(a));
		int y1 = CY + (int)((CLOCK_R - 5) * sin(a));
		draw_line(fb, x0, y0, x1, y1, rgba(0,140,180,120));
	}
}

static void render_hands(uint32_t *fb, int h, int m, int s)
{
	double ha = (h % 12 + m/60.0) * M_PI / 6.0 - M_PI/2;
	double ma = (m + s/60.0) * M_PI / 30.0 - M_PI/2;
	double sa = s * M_PI / 30.0 - M_PI/2;

	/* hour hand - thick, short, white */
	int hx = CX + (int)(160 * cos(ha));
	int hy = CY + (int)(160 * sin(ha));
	draw_thick_line(fb, CX, CY, hx, hy, 8, rgba(255,255,255,255));

	/* minute hand - medium */
	int mx = CX + (int)(230 * cos(ma));
	int my = CY + (int)(230 * sin(ma));
	draw_thick_line(fb, CX, CY, mx, my, 5, rgba(200,230,255,255));

	/* second hand - thin, red */
	int sx = CX + (int)(260 * cos(sa));
	int sy = CY + (int)(260 * sin(sa));
	draw_thick_line(fb, CX, CY, sx, sy, 2, rgba(255,60,60,255));

	/* center dot */
	draw_circle_filled(fb, CX, CY, 8, rgba(255,60,60,255));
	draw_circle_filled(fb, CX, CY, 4, rgba(255,255,255,255));
}

static void render_date(uint32_t *fb, struct tm *tm)
{
	char buf[64];
	int s = 4;
	int step = 6 * s; /* pixels per character */

	/* time "HH:MM:SS" = 8 chars */
	snprintf(buf, sizeof(buf), "%02d:%02d:%02d", tm->tm_hour, tm->tm_min, tm->tm_sec);
	int tlen = 8 * step;
	draw_string(fb, CX - tlen/2, CY + CLOCK_R + 50, buf, s, rgba(200,230,255,255));

	/* date "YYYY-MM-DD" = 10 chars, one line gap below */
	snprintf(buf, sizeof(buf), "%04d-%02d-%02d", tm->tm_year+1900, tm->tm_mon+1, tm->tm_mday);
	int dlen = 10 * step;
	draw_string(fb, CX - dlen/2, CY + CLOCK_R + 50 + 2*step, buf, s, rgba(0,200,255,200));

	/* day of week "XXX" = 3 chars */
	const char *days[] = {"SUN","MON","TUE","WED","THU","FRI","SAT"};
	int wlen = 3 * step;
	draw_string(fb, CX - wlen/2, CY + CLOCK_R + 50 + 4*step, days[tm->tm_wday], s, rgba(0,180,220,160));
}

int main(int argc, char *argv[])
{
	signal(SIGINT, sig_handler);
	signal(SIGTERM, sig_handler);

	int fd = open("/dev/dri/card0", O_RDWR | O_CLOEXEC);
	if (fd < 0) { perror("open"); return 1; }
	if (drmSetMaster(fd)) { perror("drmSetMaster"); return 1; }

	drmModeConnector *conn = drmModeGetConnector(fd, 147);
	if (!conn || conn->connection != DRM_MODE_CONNECTED) {
		fprintf(stderr, "HDMI not connected\n"); return 1;
	}
	drmModeModeInfo *mode = &conn->modes[0];
	fprintf(stderr, "Mode: %dx%d@%d\n", mode->hdisplay, mode->vdisplay, mode->vrefresh);

	/* create 3 buffers: bg (static) + 2 for double buffer */
	struct dumb_buf bg, buf[2];
	if (create_dumb(fd, W, H, &bg)) { perror("create_dumb bg"); return 1; }
	for (int i = 0; i < 2; i++) {
		if (create_dumb(fd, W, H, &buf[i])) { perror("create_dumb"); return 1; }
	}

	uint32_t *bg_fb = (uint32_t *)bg.map;
	uint32_t *buf_fb[2] = { (uint32_t *)buf[0].map, (uint32_t *)buf[1].map };

	/* render static background once */
	memset(bg_fb, 0, W * H * 4);
	/* subtle dark gradient */
	for (int y = 0; y < H; y++) {
		float fy = (float)y / H;
		uint32_t c = rgba(
			(uint8_t)(3 + fy * 5),
			(uint8_t)(5 + fy * 10),
			(uint8_t)(12 + fy * 20), 255);
		uint32_t *row = bg_fb + y * W;
		for (int x = 0; x < W; x++) row[x] = c;
	}
	/* clock face on background */
	render_clock_face(bg_fb);
	fprintf(stderr, "Background rendered\n");

	uint32_t conn_id = 147, crtc_id = 100, plane_id = 93;
	drmModeSetCrtc(fd, crtc_id, bg_fb ? buf[0].fb_id : 0, 0, 0, &conn_id, 1, mode);
	drmModeSetPlane(fd, plane_id, crtc_id, buf[0].fb_id, 0, 0, 0, W, H, 0, 0, W<<16, H<<16);

	drmModeCrtc *info = drmModeGetCrtc(fd, crtc_id);
	fprintf(stderr, "CRTC: fb_id=%u mode_valid=%d\n", info->buffer_id, info->mode_valid);
	drmModeFreeCrtc(info);
	drmModeFreeConnector(conn);

	int cur = 0;
	int last_sec = -1;
	fprintf(stderr, "Clock running... Ctrl+C to stop.\n");

	while (running) {
		time_t now = time(NULL);
		struct tm *tm = localtime(&now);

		int sec = tm->tm_sec;

		/* only redraw when second changes */
		if (sec != last_sec) {
			uint32_t *fb = buf_fb[cur];

			/* copy background */
			memcpy(fb, bg_fb, W * H * 4);

			/* draw hands */
			render_hands(fb, tm->tm_hour, tm->tm_min, tm->tm_sec);

			/* draw date/time text */
			render_date(fb, tm);

			/* flip */
			drmModeSetPlane(fd, plane_id, crtc_id, buf[cur].fb_id, 0,
			                0, 0, W, H, 0, 0, W<<16, H<<16);
			cur = 1 - cur;
			last_sec = sec;
		}

		usleep(100000); /* check 10 times/sec, only redraw on sec change */
	}

	drmModeSetPlane(fd, plane_id, crtc_id, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0);
	destroy_dumb(fd, &bg);
	for (int i = 0; i < 2; i++) destroy_dumb(fd, &buf[i]);
	drmDropMaster(fd);
	close(fd);
	fprintf(stderr, "Done.\n");
	return 0;
}
