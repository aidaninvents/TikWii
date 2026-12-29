#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#include <stdbool.h>
#include <ctype.h>
#include <fcntl.h>
#include <dirent.h>
#include <sys/stat.h>
#include <unistd.h>

#include <gccore.h>
#include <ogcsys.h>
#include <network.h>
#include <wiiuse/wpad.h>
#include <fat.h>

#define STB_IMAGE_IMPLEMENTATION
#define STBI_ONLY_JPEG
#define STBI_NO_STDIO
#include "stb_image.h"

#include "font_smooth.h"

#define TIKWII_VERSION       "0.1.0-beta"
#define DEFAULT_SERVER_HOST  "192.168.1.100"
#define DEFAULT_SERVER_PORT  8096
#define MAX_CLIPS            24
#define MAX_JPEG_BUF         (256 * 1024)

/* Centered 9:16 vertical viewport inside 640x480 */
#define VP_W   240
#define VP_H   426
#define VP_X   ((640 - VP_W) / 2)
#define VP_Y   27

typedef struct {
    char id[32];
    char title[72];
    char author[36];
    int  likes;
    bool liked;
    int  duration;
} ClipItem;

static void *xfb = NULL;
static GXRModeObj *rmode = NULL;

static bool g_net_ready = false;
static bool g_server_ok = false;
static bool g_paused = false;
static bool g_search_open = false;

static char g_server_host[128] = DEFAULT_SERVER_HOST;
static int  g_server_port = DEFAULT_SERVER_PORT;
static char g_status_msg[48] = "Connecting...";
static char g_query[40] = "";
static int  g_kb_row = 0;
static int  g_kb_col = 0;

static ClipItem g_clips[MAX_CLIPS];
static int g_clip_count = 0;
static int g_cur_idx = 0;

/* Streaming MJPEG state */
static int      g_stream_sock = -1;
static uint8_t *g_rx_buf = NULL;
static int      g_rx_len = 0;
static bool     g_has_frame = false;

/* Simple 4x10 on-screen keyboard layout */
static const char *KB_ROWS[4] = {
    "1234567890",
    "qwertyuiop",
    "asdfghjkl@",
    "zxcvbnm _<"
};

/* -------------------------------------------------------------------------- */
/* YCbYCr framebuffer drawing primitives                                      */
/* -------------------------------------------------------------------------- */

static u32 CvtRGB(u8 r1, u8 g1, u8 b1, u8 r2, u8 g2, u8 b2) {
    int y1  = (299 * r1 + 587 * g1 + 114 * b1) / 1000;
    int cb1 = (-16874 * r1 - 33126 * g1 + 50000 * b1 + 12800000) / 100000;
    int cr1 = (50000 * r1 - 41869 * g1 - 8131 * b1 + 12800000) / 100000;

    int y2  = (299 * r2 + 587 * g2 + 114 * b2) / 1000;
    int cb2 = (-16874 * r2 - 33126 * g2 + 50000 * b2 + 12800000) / 100000;
    int cr2 = (50000 * r2 - 41869 * g2 - 8131 * b2 + 12800000) / 100000;

    int cb = (cb1 + cb2) >> 1;
    int cr = (cr1 + cr2) >> 1;

    return ((u32)(y1 & 0xFF) << 24) |
           ((u32)(cb & 0xFF) << 16) |
           ((u32)(y2 & 0xFF) << 8)  |
           ((u32)(cr & 0xFF));
}

static void fb_fill_rect(int x, int y, int w, int h, u8 r, u8 g, u8 b) {
    if (!xfb || !rmode) return;
    int fbw = rmode->fbWidth;
    int fbh = rmode->xfbHeight;
    if (x < 0) { w += x; x = 0; }
    if (y < 0) { h += y; y = 0; }
    if (x + w > fbw) w = fbw - x;
    if (y + h > fbh) h = fbh - y;
    if (w <= 0 || h <= 0) return;

    int x0 = x & ~1;
    int x1 = (x + w) & ~1;
    u32 color = CvtRGB(r, g, b, r, g, b);
    u32 *fb = (u32 *)xfb;
    int stride = fbw >> 1;

    for (int py = y; py < y + h; py++) {
        u32 *row = fb + py * stride;
        for (int px = x0; px < x1; px += 2) {
            row[px >> 1] = color;
        }
    }
}

static void fb_draw_border(int x, int y, int w, int h, int t, u8 r, u8 g, u8 b) {
    fb_fill_rect(x, y, w, t, r, g, b);
    fb_fill_rect(x, y + h - t, w, t, r, g, b);
    fb_fill_rect(x, y, t, h, r, g, b);
    fb_fill_rect(x + w - t, y, t, h, r, g, b);
}

static void fb_fill_bg(void) {
    if (!xfb || !rmode) return;
    int fbw = rmode->fbWidth;
    int fbh = rmode->xfbHeight;
    int stride = fbw >> 1;
    u32 *fb = (u32 *)xfb;
    for (int y = 0; y < fbh; y++) {
        u8 r = (u8)(6 + (y * 6) / fbh);
        u8 g = (u8)(7 + (y * 3) / fbh);
        u8 b = (u8)(13 + (y * 10) / fbh);
        u32 c = CvtRGB(r, g, b, r, g, b);
        u32 *row = fb + y * stride;
        for (int x = 0; x < stride; x++) row[x] = c;
    }
}

static void fb_draw_circle(int cx, int cy, int rad, u8 r, u8 g, u8 b) {
    int r2 = rad * rad;
    for (int dy = -rad; dy <= rad; dy++) {
        int span2 = r2 - dy * dy;
        int dx = 0;
        while ((dx + 1) * (dx + 1) <= span2) dx++;
        fb_fill_rect(cx - dx, cy + dy, dx * 2, 1, r, g, b);
    }
}

static void fb_draw_logo(int x, int y) {
    /* TikWii signature cyan/pink/white musical-note emblem */
    fb_draw_circle(x + 9,  y + 21, 7, 0, 242, 234);
    fb_fill_rect(x + 13, y + 3, 5, 19, 0, 242, 234);
    fb_draw_circle(x + 13, y + 23, 7, 255, 0, 80);
    fb_fill_rect(x + 17, y + 5, 5, 19, 255, 0, 80);
    fb_draw_circle(x + 11, y + 22, 7, 250, 252, 255);
    fb_fill_rect(x + 15, y + 4, 5, 19, 250, 252, 255);
}

static void fb_draw_heart(int cx, int cy, bool filled) {
    u8 r = filled ? 255 : 220;
    u8 g = filled ? 0   : 224;
    u8 b = filled ? 80  : 238;
    fb_draw_circle(cx - 6, cy - 3, 6, r, g, b);
    fb_draw_circle(cx + 6, cy - 3, 6, r, g, b);
    for (int i = 0; i < 13; i++) {
        int hw = 12 - i;
        if (hw <= 0) break;
        fb_fill_rect(cx - hw, cy + i, hw * 2, 1, r, g, b);
    }
    if (!filled) {
        fb_draw_circle(cx - 6, cy - 3, 3, 16, 17, 26);
        fb_draw_circle(cx + 6, cy - 3, 3, 16, 17, 26);
        for (int i = 0; i < 8; i++) {
            int hw = 7 - i;
            if (hw <= 0) break;
            fb_fill_rect(cx - hw, cy + i, hw * 2, 1, 16, 17, 26);
        }
    }
}

static int fb_measure_text_aa(const AaFont *font, const char *s) {
    int w = 0;
    while (*s) {
        unsigned char c = (unsigned char)*s++;
        if (c < 32 || c > 126) c = '?';
        w += font->glyphs[c - 32].adv;
    }
    return w;
}

static void fb_blend_pixel(int x, int y, u8 a,
                           u8 fg_r, u8 fg_g, u8 fg_b,
                           u8 bg_r, u8 bg_g, u8 bg_b) {
    if (!xfb || !rmode || a == 0) return;
    int fbw = rmode->fbWidth;
    int fbh = rmode->xfbHeight;
    if (x < 0 || y < 0 || x >= fbw || y >= fbh) return;

    u8 r = (u8)((fg_r * a + bg_r * (255 - a)) / 255);
    u8 g = (u8)((fg_g * a + bg_g * (255 - a)) / 255);
    u8 b = (u8)((fg_b * a + bg_b * (255 - a)) / 255);

    int yv = (299 * r + 587 * g + 114 * b) / 1000;
    int cb = (-16874 * r - 33126 * g + 50000 * b + 12800000) / 100000;
    int cr = (50000 * r - 41869 * g - 8131 * b + 12800000) / 100000;

    u32 *fb = (u32 *)xfb;
    int stride = fbw >> 1;
    u32 *word = &fb[y * stride + (x >> 1)];
    u32 cur = *word;
    if ((x & 1) == 0) {
        u32 y2 = (cur >> 8) & 0xFF;
        u32 ocb = (cur >> 16) & 0xFF;
        u32 ocr = cur & 0xFF;
        *word = ((u32)(yv & 0xFF) << 24) |
                ((u32)(((cb + (int)ocb) >> 1) & 0xFF) << 16) |
                (y2 << 8) |
                ((u32)(((cr + (int)ocr) >> 1) & 0xFF));
    } else {
        u32 y1 = (cur >> 24) & 0xFF;
        u32 ocb = (cur >> 16) & 0xFF;
        u32 ocr = cur & 0xFF;
        *word = (y1 << 24) |
                ((u32)(((cb + (int)ocb) >> 1) & 0xFF) << 16) |
                ((u32)(yv & 0xFF) << 8) |
                ((u32)(((cr + (int)ocr) >> 1) & 0xFF));
    }
}

static void fb_draw_text_aa(int x, int y, const AaFont *font, const char *s,
                            u8 fg_r, u8 fg_g, u8 fg_b,
                            u8 bg_r, u8 bg_g, u8 bg_b) {
    int cx = x;
    while (*s) {
        unsigned char c = (unsigned char)*s++;
        if (c < 32 || c > 126) c = '?';
        const AaGlyph *g = &font->glyphs[c - 32];
        const uint8_t *src = font->alpha + g->offset;
        int gy0 = y + g->yoff;
        for (int row = 0; row < g->h; row++) {
            for (int col = 0; col < g->w; col++) {
                u8 a = src[row * g->w + col];
                if (a > 12) {
                    fb_blend_pixel(cx + col, gy0 + row, a,
                                   fg_r, fg_g, fg_b, bg_r, bg_g, bg_b);
                }
            }
        }
        cx += g->adv;
    }
}

static void fb_draw_pill(int x, int y, const char *text,
                         u8 bg_r, u8 bg_g, u8 bg_b,
                         u8 fg_r, u8 fg_g, u8 fg_b) {
    int tw = fb_measure_text_aa(&FONT_SM, text);
    int w = tw + 18;
    if (w & 1) w++;
    fb_fill_rect(x, y, w, 22, bg_r, bg_g, bg_b);
    fb_draw_text_aa(x + 9, y + 3, &FONT_SM, text, fg_r, fg_g, fg_b, bg_r, bg_g, bg_b);
}

static void blit_rgb_to_viewport(const unsigned char *rgb, int iw, int ih) {
    if (!rgb || iw <= 0 || ih <= 0 || !xfb || !rmode) return;
    int fbw = rmode->fbWidth;
    int stride = fbw >> 1;
    u32 *fb = (u32 *)xfb;

    for (int dy = 0; dy < VP_H; dy++) {
        int sy = (dy * ih) / VP_H;
        const unsigned char *srow = rgb + (sy * iw * 3);
        u32 *drow = fb + (VP_Y + dy) * stride;
        for (int dx = 0; dx < VP_W; dx += 2) {
            int sx1 = (dx * iw) / VP_W;
            int sx2 = ((dx + 1) * iw) / VP_W;
            const unsigned char *p1 = srow + sx1 * 3;
            const unsigned char *p2 = srow + sx2 * 3;
            drow[(VP_X + dx) >> 1] = CvtRGB(p1[0], p1[1], p1[2], p2[0], p2[1], p2[2]);
        }
    }
}

/* -------------------------------------------------------------------------- */
/* Networking, Search & yt-dlp Streaming                                      */
/* -------------------------------------------------------------------------- */

static void load_server_config(void) {
    FILE *fp = fopen("sd:/tikwii/server.cfg", "r");
    if (!fp) fp = fopen("usb:/tikwii/server.cfg", "r");
    if (!fp) return;

    char line[160] = {0};
    if (fgets(line, sizeof(line), fp)) {
        size_t len = strlen(line);
        while (len > 0 && (line[len - 1] == '\r' || line[len - 1] == '\n' || line[len - 1] == ' ')) {
            line[--len] = '\0';
        }
        char *s = line;
        if (strncmp(s, "http://", 7) == 0) s += 7;
        char *colon = strchr(s, ':');
        if (colon) {
            *colon = '\0';
            g_server_port = atoi(colon + 1);
            if (g_server_port <= 0) g_server_port = DEFAULT_SERVER_PORT;
        }
        if (s[0]) snprintf(g_server_host, sizeof(g_server_host), "%s", s);
    }
    fclose(fp);
}

static void url_encode(const char *src, char *dst, size_t dst_sz) {
    static const char hex[] = "0123456789ABCDEF";
    size_t j = 0;
    for (size_t i = 0; src[i] && j + 4 < dst_sz; i++) {
        unsigned char c = (unsigned char)src[i];
        if (isalnum(c) || c == '-' || c == '_' || c == '.') {
            dst[j++] = (char)c;
        } else if (c == ' ') {
            dst[j++] = '+';
        } else {
            dst[j++] = '%';
            dst[j++] = hex[(c >> 4) & 0xF];
            dst[j++] = hex[c & 0xF];
        }
    }
    dst[j] = '\0';
}

static bool json_get_str(const char *obj, const char *key, char *out, size_t out_sz) {
    char pat[48];
    snprintf(pat, sizeof(pat), "\"%s\":\"", key);
    const char *p = strstr(obj, pat);
    if (!p) return false;
    p += strlen(pat);
    size_t i = 0;
    while (*p && *p != '"' && i + 1 < out_sz) {
        if (*p == '\\' && p[1]) p++;
        out[i++] = *p++;
    }
    out[i] = '\0';
    return true;
}

static int json_get_int(const char *obj, const char *key, int fallback) {
    char pat[48];
    snprintf(pat, sizeof(pat), "\"%s\":", key);
    const char *p = strstr(obj, pat);
    if (!p) return fallback;
    p += strlen(pat);
    while (*p == ' ') p++;
    return atoi(p);
}

static int connect_server(void) {
    int s = net_socket(AF_INET, SOCK_STREAM, IPPROTO_IP);
    if (s < 0) return -1;

    struct sockaddr_in addr;
    memset(&addr, 0, sizeof(addr));
    addr.sin_family = AF_INET;
    addr.sin_port = htons((u16)g_server_port);

    if (inet_aton(g_server_host, &addr.sin_addr) == 0) {
        struct hostent *he = net_gethostbyname(g_server_host);
        if (!he || !he->h_addr_list || !he->h_addr_list[0]) {
            net_close(s);
            return -1;
        }
        memcpy(&addr.sin_addr, he->h_addr_list[0], sizeof(addr.sin_addr));
    }

    if (net_connect(s, (struct sockaddr *)&addr, sizeof(addr)) < 0) {
        net_close(s);
        return -1;
    }
    return s;
}

static void fetch_path(const char *api_path) {
    if (!g_net_ready) {
        g_server_ok = false;
        snprintf(g_status_msg, sizeof(g_status_msg), "No internet");
        return;
    }
    int s = connect_server();
    if (s < 0) {
        g_server_ok = false;
        snprintf(g_status_msg, sizeof(g_status_msg), "Server unreachable");
        return;
    }
    g_server_ok = true;

    char req[384];
    int rlen = snprintf(
        req, sizeof(req),
        "GET %s HTTP/1.1\r\n"
        "Host: %s:%d\r\n"
        "Connection: close\r\n\r\n",
        api_path, g_server_host, g_server_port
    );
    net_send(s, req, rlen, 0);

    char *buf = (char *)malloc(32768);
    if (!buf) {
        net_close(s);
        return;
    }
    int total = 0;
    while (total < 32767) {
        int n = net_recv(s, buf + total, 32767 - total, 0);
        if (n <= 0) break;
        total += n;
    }
    buf[total] = '\0';
    net_close(s);

    const char *body = strstr(buf, "\r\n\r\n");
    if (!body) {
        free(buf);
        snprintf(g_status_msg, sizeof(g_status_msg), "Bad server reply");
        return;
    }
    body += 4;

    int count = 0;
    const char *p = strchr(body, '{');
    while (p && count < MAX_CLIPS) {
        const char *id_pos = strstr(p, "\"id\":\"");
        if (!id_pos) break;
        ClipItem *c = &g_clips[count];
        memset(c, 0, sizeof(*c));
        json_get_str(id_pos - 1, "id", c->id, sizeof(c->id));
        json_get_str(id_pos - 1, "title", c->title, sizeof(c->title));
        json_get_str(id_pos - 1, "author", c->author, sizeof(c->author));
        c->likes = json_get_int(id_pos - 1, "likes", 0);
        c->duration = json_get_int(id_pos - 1, "duration", 15);
        if (!c->title[0]) snprintf(c->title, sizeof(c->title), "TikTok Video");
        if (!c->author[0]) snprintf(c->author, sizeof(c->author), "@tiktok");
        count++;
        p = strchr(id_pos + 6, '{');
    }
    free(buf);

    g_clip_count = count;
    g_cur_idx = 0;
    if (count > 0) {
        snprintf(g_status_msg, sizeof(g_status_msg), "Found %d video(s)", count);
    } else {
        snprintf(g_status_msg, sizeof(g_status_msg), "No results");
    }
}

static void fetch_feed(void) {
    fetch_path("/api/feed");
}

static void run_search(const char *q) {
    char enc[128];
    url_encode(q, enc, sizeof(enc));
    char path[160];
    snprintf(path, sizeof(path), "/api/search?q=%s", enc);
    snprintf(g_status_msg, sizeof(g_status_msg), "Searching TikTok...");
    fetch_path(path);
}

static void close_stream(void) {
    if (g_stream_sock >= 0) {
        net_close(g_stream_sock);
        g_stream_sock = -1;
    }
    g_rx_len = 0;
    g_has_frame = false;
}

static void open_stream_for_current(void) {
    close_stream();
    if (!g_net_ready || !g_server_ok || g_clip_count == 0) return;

    int s = connect_server();
    if (s < 0) {
        snprintf(g_status_msg, sizeof(g_status_msg), "Stream failed");
        return;
    }

    char req[320];
    int rlen = snprintf(
        req, sizeof(req),
        "GET /api/stream/%s HTTP/1.1\r\n"
        "Host: %s:%d\r\n"
        "Connection: close\r\n\r\n",
        g_clips[g_cur_idx].id, g_server_host, g_server_port
    );
    net_send(s, req, rlen, 0);

    int flags = net_fcntl(s, F_GETFL, 0);
    if (flags >= 0) net_fcntl(s, F_SETFL, flags | SOCK_NONBLOCK);

    g_stream_sock = s;
    snprintf(g_status_msg, sizeof(g_status_msg), "yt-dlp loading...");
}

static void pump_mjpeg_stream(void) {
    if (g_stream_sock < 0 || !g_rx_buf || g_paused || g_search_open) return;

    if (g_rx_len < MAX_JPEG_BUF - 1) {
        int n = net_recv(g_stream_sock, g_rx_buf + g_rx_len, MAX_JPEG_BUF - g_rx_len, 0);
        if (n > 0) g_rx_len += n;
        else if (n == 0) { close_stream(); return; }
    }

    int soi = -1;
    for (int i = 0; i < g_rx_len - 1; i++) {
        if (g_rx_buf[i] == 0xFF && g_rx_buf[i + 1] == 0xD8) { soi = i; break; }
    }
    if (soi < 0) {
        if (g_rx_len > MAX_JPEG_BUF / 2) g_rx_len = 0;
        return;
    }

    int eoi = -1;
    for (int i = soi + 2; i < g_rx_len - 1; i++) {
        if (g_rx_buf[i] == 0xFF && g_rx_buf[i + 1] == 0xD9) { eoi = i + 2; break; }
    }
    if (eoi < 0) {
        if (soi > 0) {
            memmove(g_rx_buf, g_rx_buf + soi, g_rx_len - soi);
            g_rx_len -= soi;
        }
        return;
    }

    int iw = 0, ih = 0, comp = 0;
    unsigned char *rgb = stbi_load_from_memory(g_rx_buf + soi, eoi - soi, &iw, &ih, &comp, 3);
    if (rgb) {
        blit_rgb_to_viewport(rgb, iw, ih);
        stbi_image_free(rgb);
        g_has_frame = true;
    }

    int rem = g_rx_len - eoi;
    if (rem > 0) memmove(g_rx_buf, g_rx_buf + eoi, rem);
    g_rx_len = rem;
}

/* -------------------------------------------------------------------------- */
/* GUI & On-Screen Search Keyboard                                            */
/* -------------------------------------------------------------------------- */

static void draw_search_overlay(void) {
    int bx = 86, by = 104, bw = 468, bh = 276;
    fb_fill_rect(bx, by, bw, bh, 14, 15, 24);
    fb_draw_border(bx, by, bw, bh, 2, 0, 242, 234);

    fb_draw_text_aa(bx + 20, by + 16, &FONT_MD, "TikTok Search", 0, 242, 234, 14, 15, 24);
    fb_draw_text_aa(bx + 20, by + 40, &FONT_SM, "Press [+] to Search  |  [B] Backspace  |  [2] Close",
                    140, 152, 182, 14, 15, 24);

    /* Query input box */
    fb_fill_rect(bx + 20, by + 64, bw - 40, 34, 8, 9, 16);
    fb_draw_border(bx + 20, by + 64, bw - 40, 34, 2, 255, 0, 80);
    const char *shown_q = g_query[0] ? g_query : "type keywords...";
    fb_draw_text_aa(bx + 32, by + 72, &FONT_MD, shown_q,
                    g_query[0] ? 245 : 110, g_query[0] ? 247 : 120, g_query[0] ? 255 : 148,
                    8, 9, 16);

    /* 4x10 key grid */
    int kw = 38, kh = 32, gap = 4;
    int gx0 = bx + 26, gy0 = by + 114;
    for (int r = 0; r < 4; r++) {
        for (int c = 0; c < 10; c++) {
            int kx = gx0 + c * (kw + gap);
            int ky = gy0 + r * (kh + gap);
            bool sel = (r == g_kb_row && c == g_kb_col);
            u8 bg_r = sel ? 255 : 24;
            u8 bg_g = sel ? 0   : 26;
            u8 bg_b = sel ? 80  : 42;
            fb_fill_rect(kx, ky, kw, kh, bg_r, bg_g, bg_b);
            if (sel) fb_draw_border(kx, ky, kw, kh, 2, 0, 242, 234);

            char kstr[2] = { KB_ROWS[r][c], '\0' };
            int tw = fb_measure_text_aa(&FONT_MD, kstr);
            fb_draw_text_aa(kx + (kw - tw) / 2, ky + 7, &FONT_MD, kstr,
                            245, 247, 255, bg_r, bg_g, bg_b);
        }
    }
}

static void draw_viewport_online_state(void) {
    fb_fill_rect(VP_X, VP_Y, VP_W, VP_H, 14, 15, 24);
    fb_fill_rect(VP_X, VP_Y + VP_H - 6, VP_W, 6, 0, 242, 234);
    fb_draw_logo(VP_X + VP_W / 2 - 12, VP_Y + 112);

    if (g_clip_count == 0) {
        const char *hdr = g_server_ok ? "Search TikTok" : "Online Only";
        int hw = fb_measure_text_aa(&FONT_MD, hdr);
        fb_draw_text_aa(VP_X + (VP_W - hw) / 2, VP_Y + 178, &FONT_MD, hdr,
                        0, 242, 234, 14, 15, 24);

        const char *m1 = g_server_ok ? "Press [1] to search" : "Need yt-dlp server";
        int w1 = fb_measure_text_aa(&FONT_SM, m1);
        fb_draw_text_aa(VP_X + (VP_W - w1) / 2, VP_Y + 214, &FONT_SM, m1,
                        236, 240, 252, 14, 15, 24);

        const char *m2 = g_server_ok ? "or add URLs on web UI" : "Set tikwii/server.cfg";
        int w2 = fb_measure_text_aa(&FONT_SM, m2);
        fb_draw_text_aa(VP_X + (VP_W - w2) / 2, VP_Y + 238, &FONT_SM, m2,
                        150, 162, 192, 14, 15, 24);

        int sw = fb_measure_text_aa(&FONT_SM, g_status_msg);
        fb_draw_pill(VP_X + (VP_W - sw - 18) / 2, VP_Y + 290, g_status_msg,
                     32, 20, 34, 255, 130, 168);
        return;
    }

    const ClipItem *c = &g_clips[g_cur_idx];
    int tw = fb_measure_text_aa(&FONT_MD, c->author);
    fb_draw_text_aa(VP_X + (VP_W - tw) / 2, VP_Y + 178, &FONT_MD, c->author,
                    0, 242, 234, 14, 15, 24);

    char line1[32] = {0}, line2[32] = {0};
    snprintf(line1, sizeof(line1), "%.24s", c->title);
    int w1 = fb_measure_text_aa(&FONT_SM, line1);
    fb_draw_text_aa(VP_X + (VP_W - w1) / 2, VP_Y + 214, &FONT_SM, line1,
                    240, 244, 255, 14, 15, 24);
    if (strlen(c->title) > 24) {
        snprintf(line2, sizeof(line2), "%.24s", c->title + 24);
        int w2 = fb_measure_text_aa(&FONT_SM, line2);
        fb_draw_text_aa(VP_X + (VP_W - w2) / 2, VP_Y + 236, &FONT_SM, line2,
                        240, 244, 255, 14, 15, 24);
    }

    const char *hint = g_paused ? "PAUSED" : g_status_msg;
    int hw = fb_measure_text_aa(&FONT_SM, hint);
    fb_draw_pill(VP_X + (VP_W - hw - 18) / 2, VP_Y + 286, hint,
                 28, 30, 48, 255, 175, 195);
}

static void draw_ui(void) {
    fb_fill_bg();

    /* ---- Left Rail ---- */
    fb_draw_logo(24, 26);
    int tw = fb_measure_text_aa(&FONT_MD, "Tik");
    fb_draw_text_aa(54, 31, &FONT_MD, "Tik", 250, 252, 255, 8, 9, 16);
    fb_draw_text_aa(54 + tw, 31, &FONT_MD, "Wii", 0, 242, 234, 8, 9, 16);
    fb_draw_pill(118, 28, "BETA", 64, 14, 34, 255, 92, 138);
    fb_draw_text_aa(24, 68, &FONT_SM, "Online-Only yt-dlp", 136, 148, 178, 8, 9, 16);

    if (g_server_ok) {
        fb_draw_pill(24, 98, "ONLINE", 10, 52, 48, 0, 242, 234);
    } else {
        fb_draw_pill(24, 98, "CONNECTING", 58, 18, 30, 255, 110, 145);
    }

    char srv[40];
    snprintf(srv, sizeof(srv), "%.18s:%d", g_server_host, g_server_port);
    fb_draw_text_aa(24, 136, &FONT_SM, srv, 120, 132, 162, 10, 10, 18);

    char idx_str[32];
    if (g_clip_count > 0)
        snprintf(idx_str, sizeof(idx_str), "Video %d / %d", g_cur_idx + 1, g_clip_count);
    else
        snprintf(idx_str, sizeof(idx_str), "Video 0 / 0");
    fb_draw_text_aa(24, 164, &FONT_MD, idx_str, 245, 247, 255, 10, 10, 18);

    /* Controls card */
    fb_fill_rect(22, 212, 156, 224, 16, 17, 26);
    fb_draw_border(22, 212, 156, 224, 2, 34, 38, 60);
    fb_draw_text_aa(36, 226, &FONT_SM, "CONTROLS", 0, 242, 234, 16, 17, 26);
    fb_draw_text_aa(36, 254, &FONT_SM, "[1]    Search",   220, 226, 242, 16, 17, 26);
    fb_draw_text_aa(36, 280, &FONT_SM, "Up/Dn  Scroll",   220, 226, 242, 16, 17, 26);
    fb_draw_text_aa(36, 306, &FONT_SM, "[A]    Like",     220, 226, 242, 16, 17, 26);
    fb_draw_text_aa(36, 332, &FONT_SM, "[B]    Pause",    220, 226, 242, 16, 17, 26);
    fb_draw_text_aa(36, 358, &FONT_SM, "[+]    Retry",    220, 226, 242, 16, 17, 26);
    fb_draw_text_aa(36, 396, &FONT_SM, "[HOME] Exit",     255, 120, 150, 16, 17, 26);

    /* ---- Center 9:16 Viewport Frame ---- */
    fb_draw_border(VP_X - 4, VP_Y - 4, VP_W + 8, VP_H + 8, 2, 0, 242, 234);
    fb_draw_border(VP_X - 2, VP_Y - 2, VP_W + 4, VP_H + 4, 2, 255, 0, 80);
    if (!g_has_frame) draw_viewport_online_state();

    /* ---- Right Action Rail ---- */
    fb_fill_rect(462, 27, 156, 426, 16, 17, 26);
    fb_draw_border(462, 27, 156, 426, 2, 34, 38, 60);
    fb_draw_text_aa(480, 44, &FONT_SM, "TIKWII FEED", 255, 0, 80, 16, 17, 26);

    if (g_clip_count > 0) {
        const ClipItem *c = &g_clips[g_cur_idx];
        fb_draw_text_aa(480, 74, &FONT_MD, c->author, 0, 242, 234, 16, 17, 26);

        char tbuf[22];
        snprintf(tbuf, sizeof(tbuf), "%.20s", c->title);
        fb_draw_text_aa(480, 110, &FONT_SM, tbuf, 232, 236, 248, 16, 17, 26);
        if (strlen(c->title) > 20) {
            snprintf(tbuf, sizeof(tbuf), "%.20s", c->title + 20);
            fb_draw_text_aa(480, 130, &FONT_SM, tbuf, 200, 208, 228, 16, 17, 26);
        }

        fb_draw_heart(540, 220, c->liked);
        char lk[24];
        snprintf(lk, sizeof(lk), "%d", c->likes + (c->liked ? 1 : 0));
        int lkw = fb_measure_text_aa(&FONT_MD, lk);
        fb_draw_text_aa(540 - lkw / 2, 246, &FONT_MD, lk,
                        c->liked ? 255 : 238, c->liked ? 0 : 242, c->liked ? 80 : 252,
                        16, 17, 26);

        char dur[24];
        snprintf(dur, sizeof(dur), "Length: %ds", c->duration);
        fb_draw_text_aa(480, 326, &FONT_SM, dur, 145, 158, 188, 16, 17, 26);
    } else {
        fb_draw_text_aa(480, 86, &FONT_SM, "No video loaded", 160, 170, 198, 16, 17, 26);
        fb_draw_text_aa(480, 110, &FONT_SM, "Press [1] to search", 0, 242, 234, 16, 17, 26);
    }

    fb_draw_text_aa(480, 384, &FONT_SM, "v" TIKWII_VERSION, 100, 112, 142, 16, 17, 26);
    fb_draw_text_aa(480, 410, &FONT_SM, "yt-dlp powered", 0, 242, 234, 16, 17, 26);

    if (g_search_open) draw_search_overlay();
}

int main(int argc, char **argv) {
    (void)argc;
    (void)argv;

    VIDEO_Init();
    WPAD_Init();

    rmode = VIDEO_GetPreferredMode(NULL);
    xfb = MEM_K0_TO_K1(SYS_AllocateFramebuffer(rmode));
    VIDEO_Configure(rmode);
    VIDEO_SetNextFramebuffer(xfb);
    VIDEO_SetBlack(FALSE);
    VIDEO_Flush();
    VIDEO_WaitVSync();
    if (rmode->viTVMode & VI_NON_INTERLACE) VIDEO_WaitVSync();

    g_rx_buf = (uint8_t *)malloc(MAX_JPEG_BUF);

    if (fatInitDefault()) {
        DIR *sd = opendir("sd:/");
        if (sd) { closedir(sd); mkdir("sd:/tikwii", 0777); }
        DIR *usb = opendir("usb:/");
        if (usb) { closedir(usb); mkdir("usb:/tikwii", 0777); }
    }
    load_server_config();

    draw_ui();

    if (net_init() == 0) {
        char ip[32] = {0};
        if (if_config(ip, NULL, NULL, true, 5) >= 0 && ip[0] != '\0') g_net_ready = true;
        else if (net_gethostip() != 0) g_net_ready = true;
    }

    if (g_net_ready) {
        fetch_feed();
        open_stream_for_current();
    } else {
        snprintf(g_status_msg, sizeof(g_status_msg), "Wi-Fi required");
    }
    draw_ui();

    while (1) {
        WPAD_ScanPads();
        u32 down = WPAD_ButtonsDown(0);

        if (down & WPAD_BUTTON_HOME) break;

        if (g_search_open) {
            if (down & WPAD_BUTTON_UP)    { g_kb_row = (g_kb_row + 3) % 4; draw_ui(); }
            if (down & WPAD_BUTTON_DOWN)  { g_kb_row = (g_kb_row + 1) % 4; draw_ui(); }
            if (down & WPAD_BUTTON_LEFT)  { g_kb_col = (g_kb_col + 9) % 10; draw_ui(); }
            if (down & WPAD_BUTTON_RIGHT) { g_kb_col = (g_kb_col + 1) % 10; draw_ui(); }
            if (down & WPAD_BUTTON_A) {
                char ch = KB_ROWS[g_kb_row][g_kb_col];
                size_t ql = strlen(g_query);
                if (ch == '<') {
                    if (ql > 0) g_query[ql - 1] = '\0';
                } else if (ql + 1 < sizeof(g_query)) {
                    g_query[ql] = ch;
                    g_query[ql + 1] = '\0';
                }
                draw_ui();
            }
            if (down & WPAD_BUTTON_B) {
                size_t ql = strlen(g_query);
                if (ql > 0) g_query[ql - 1] = '\0';
                draw_ui();
            }
            if (down & WPAD_BUTTON_PLUS) {
                g_search_open = false;
                if (g_query[0]) {
                    run_search(g_query);
                    open_stream_for_current();
                }
                draw_ui();
            }
            if (down & WPAD_BUTTON_2) {
                g_search_open = false;
                draw_ui();
            }
        } else {
            if (down & WPAD_BUTTON_1 || down & WPAD_BUTTON_MINUS) {
                g_search_open = true;
                draw_ui();
            }
            if ((down & WPAD_BUTTON_DOWN) && g_clip_count > 0) {
                g_cur_idx = (g_cur_idx + 1) % g_clip_count;
                g_paused = false;
                open_stream_for_current();
                draw_ui();
            }
            if ((down & WPAD_BUTTON_UP) && g_clip_count > 0) {
                g_cur_idx = (g_cur_idx - 1 + g_clip_count) % g_clip_count;
                g_paused = false;
                open_stream_for_current();
                draw_ui();
            }
            if ((down & WPAD_BUTTON_A) && g_clip_count > 0) {
                g_clips[g_cur_idx].liked = !g_clips[g_cur_idx].liked;
                draw_ui();
            }
            if (down & WPAD_BUTTON_B) {
                g_paused = !g_paused;
                draw_ui();
            }
            if (down & WPAD_BUTTON_PLUS) {
                fetch_feed();
                open_stream_for_current();
                draw_ui();
            }
        }

        pump_mjpeg_stream();
        VIDEO_WaitVSync();
    }

    close_stream();
    if (g_rx_buf) free(g_rx_buf);
    net_deinit();
    return 0;
}
