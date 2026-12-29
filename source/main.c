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

#define TIKWII_VERSION       "0.2.2-beta"
#define DEFAULT_SERVER_HOST  "192.168.1.175"
#define DEFAULT_SERVER_PORT  8096
#define MAX_CLIPS            24
#define MAX_JPEG_BUF         (256 * 1024)

/* Centered 9:16 vertical viewport inside 640x480 */
#define VP_W   240
#define VP_H   426
#define VP_X   ((640 - VP_W) / 2)
#define VP_Y   27

/* Wii Hand pointer sprite (20x24) */
#define HAND_W 20
#define HAND_H 24

typedef struct {
    char id[32];
    char title[72];
    char author[36];
    int  likes;
    bool liked;
    int  duration;
} ClipItem;

typedef struct {
    int x, y, w, h;
    int id;
} UiBtn;

enum {
    BTN_NONE = 0,
    BTN_SEARCH,
    BTN_REFRESH,
    BTN_EXIT,
    BTN_PREV,
    BTN_NEXT,
    BTN_LIKE,
    BTN_PAUSE,
    BTN_KB_SEARCH,
    BTN_KB_SPACE,
    BTN_KB_DEL,
    BTN_KB_CLOSE
};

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

/* Pointer / Wii Hand state */
static int  g_ptr_x = 320;
static int  g_ptr_y = 240;
static bool g_ptr_valid = false;
static int  g_hover_btn = BTN_NONE;
static bool g_cursor_drawn = false;
static int  g_cursor_sx = 0;
static int  g_cursor_sy = 0;
static u32  g_cursor_save[HAND_H][(HAND_W / 2) + 2];

/* Streaming MJPEG state */
static int      g_stream_sock = -1;
static uint8_t *g_rx_buf = NULL;
static int      g_rx_len = 0;
static bool     g_has_frame = false;

/* Clickable GUI buttons */
static const UiBtn MAIN_BTNS[] = {
    { 24,  218, 152, 34, BTN_SEARCH  },
    { 24,  260, 152, 34, BTN_REFRESH },
    { 24,  396, 152, 34, BTN_EXIT    },
    { 474, 174, 132, 34, BTN_PREV    },
    { 474, 214, 132, 56, BTN_LIKE    },
    { 474, 276, 132, 34, BTN_PAUSE   },
    { 474, 316, 132, 34, BTN_NEXT    },
};
static const int NUM_MAIN_BTNS = (int)(sizeof(MAIN_BTNS) / sizeof(MAIN_BTNS[0]));

/* 4x10 on-screen keyboard layout */
static const char *KB_ROWS[4] = {
    "1234567890",
    "qwertyuiop",
    "asdfghjkl@",
    "zxcvbnm._-"
};

/* Classic white gloved Wii Hand bitmap ('.'=transparent, '#'=outline, 'W'=white, 'C'=cyan cuff) */
static const char *HAND_SPRITE[HAND_H] = {
    "....###.............",
    "...#WWW#............",
    "...#WWW#............",
    "...#WWW#............",
    "...#WWW#............",
    "...#WWW#.##.........",
    "...#WWW##WW#.##.....",
    "...#WWWW#WW##WW#.##.",
    ".###WWWWWWWW#WW##WW#",
    "#WW#WWWWWWWWWWWW#WW#",
    "#WWW#WWWWWWWWWWWWWW#",
    "#WWWWWWWWWWWWWWWWWW#",
    ".#WWWWWWWWWWWWWWWWW#",
    ".#WWWWWWWWWWWWWWWWW#",
    "..#WWWWWWWWWWWWWWW#.",
    "..#WWWWWWWWWWWWWWW#.",
    "...#WWWWWWWWWWWWW#..",
    "...#WWWWWWWWWWWWW#..",
    "....#WWWWWWWWWWW#...",
    "....#CCCCCCCCCCC#...",
    "....#CCCCCCCCCCC#...",
    "....#CCCCCCCCCCC#...",
    ".....###########....",
    "...................."
};

/* -------------------------------------------------------------------------- */
/* YCbYCr framebuffer primitives                                              */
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

static void fb_put_pixel(int x, int y, u8 r, u8 g, u8 b) {
    if (!xfb || !rmode) return;
    int fbw = rmode->fbWidth;
    int fbh = rmode->xfbHeight;
    if (x < 0 || y < 0 || x >= fbw || y >= fbh) return;

    int yv = (299 * r + 587 * g + 114 * b) / 1000;
    int cb = (-16874 * r - 33126 * g + 50000 * b + 12800000) / 100000;
    int cr = (50000 * r - 41869 * g - 8131 * b + 12800000) / 100000;

    u32 *fb = (u32 *)xfb;
    u32 *word = &fb[y * (fbw >> 1) + (x >> 1)];
    u32 cur = *word;
    if ((x & 1) == 0) {
        *word = ((u32)(yv & 0xFF) << 24) |
                ((u32)(cb & 0xFF) << 16) |
                (cur & 0x0000FF00) |
                ((u32)(cr & 0xFF));
    } else {
        *word = (cur & 0xFF000000) |
                ((u32)(cb & 0xFF) << 16) |
                ((u32)(yv & 0xFF) << 8) |
                ((u32)(cr & 0xFF));
    }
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
        for (int px = x0; px < x1; px += 2) row[px >> 1] = color;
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
    fb_draw_circle(x + 9,  y + 21, 7, 0, 242, 234);
    fb_fill_rect(x + 13, y + 3, 5, 19, 0, 242, 234);
    fb_draw_circle(x + 13, y + 23, 7, 255, 0, 80);
    fb_fill_rect(x + 17, y + 5, 5, 19, 255, 0, 80);
    fb_draw_circle(x + 11, y + 22, 7, 250, 252, 255);
    fb_fill_rect(x + 15, y + 4, 5, 19, 250, 252, 255);
}

static void fb_draw_heart(int cx, int cy, bool filled, u8 bg_r, u8 bg_g, u8 bg_b) {
    u8 r = filled ? 255 : 220;
    u8 g = filled ? 0   : 224;
    u8 b = filled ? 80  : 238;
    fb_draw_circle(cx - 5, cy - 2, 5, r, g, b);
    fb_draw_circle(cx + 5, cy - 2, 5, r, g, b);
    for (int i = 0; i < 11; i++) {
        int hw = 10 - i;
        if (hw <= 0) break;
        fb_fill_rect(cx - hw, cy + i, hw * 2, 1, r, g, b);
    }
    if (!filled) {
        fb_draw_circle(cx - 5, cy - 2, 2, bg_r, bg_g, bg_b);
        fb_draw_circle(cx + 5, cy - 2, 2, bg_r, bg_g, bg_b);
        for (int i = 0; i < 6; i++) {
            int hw = 5 - i;
            if (hw <= 0) break;
            fb_fill_rect(cx - hw, cy + i, hw * 2, 1, bg_r, bg_g, bg_b);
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
    u32 *word = &fb[y * (fbw >> 1) + (x >> 1)];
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

static void fb_draw_button(int x, int y, int w, int h, const char *label,
                           bool hovered, u8 bg_r, u8 bg_g, u8 bg_b,
                           u8 ac_r, u8 ac_g, u8 ac_b) {
    u8 fr = hovered ? (u8)(bg_r + 18) : bg_r;
    u8 fg = hovered ? (u8)(bg_g + 22) : bg_g;
    u8 fb = hovered ? (u8)(bg_b + 30) : bg_b;
    fb_fill_rect(x, y, w, h, fr, fg, fb);
    fb_draw_border(x, y, w, h, 2,
                   hovered ? 0   : ac_r,
                   hovered ? 242 : ac_g,
                   hovered ? 234 : ac_b);
    int tw = fb_measure_text_aa(&FONT_SM, label);
    fb_draw_text_aa(x + (w - tw) / 2, y + (h - 14) / 2, &FONT_SM, label,
                    245, 247, 255, fr, fg, fb);
}

/* -------------------------------------------------------------------------- */
/* Flicker-free Wii Hand IR cursor (save/restore patch)                       */
/* -------------------------------------------------------------------------- */

static void cursor_restore(void) {
    if (!g_cursor_drawn || !xfb || !rmode) return;
    int fbw = rmode->fbWidth;
    int fbh = rmode->xfbHeight;
    int stride = fbw >> 1;
    u32 *fb = (u32 *)xfb;

    int x0 = g_cursor_sx & ~1;
    int words = (HAND_W / 2) + 2;
    for (int row = 0; row < HAND_H; row++) {
        int py = g_cursor_sy + row;
        if (py < 0 || py >= fbh) continue;
        for (int wi = 0; wi < words; wi++) {
            int wx = (x0 >> 1) + wi;
            if (wx >= 0 && wx < stride) {
                fb[py * stride + wx] = g_cursor_save[row][wi];
            }
        }
    }
    g_cursor_drawn = false;
}

static void cursor_draw(void) {
    if (!g_ptr_valid || !xfb || !rmode) return;
    int fbw = rmode->fbWidth;
    int fbh = rmode->xfbHeight;
    int stride = fbw >> 1;
    u32 *fb = (u32 *)xfb;

    /* Hotspot offset so fingertip aligns with (g_ptr_x, g_ptr_y) */
    g_cursor_sx = g_ptr_x - 5;
    g_cursor_sy = g_ptr_y - 1;
    int x0 = g_cursor_sx & ~1;
    int words = (HAND_W / 2) + 2;

    for (int row = 0; row < HAND_H; row++) {
        int py = g_cursor_sy + row;
        if (py < 0 || py >= fbh) continue;
        for (int wi = 0; wi < words; wi++) {
            int wx = (x0 >> 1) + wi;
            if (wx >= 0 && wx < stride) {
                g_cursor_save[row][wi] = fb[py * stride + wx];
            }
        }
    }

    for (int row = 0; row < HAND_H; row++) {
        const char *line = HAND_SPRITE[row];
        for (int col = 0; col < HAND_W; col++) {
            char p = line[col];
            if (p == '#')      fb_put_pixel(g_cursor_sx + col, g_cursor_sy + row, 14, 16, 26);
            else if (p == 'W') fb_put_pixel(g_cursor_sx + col, g_cursor_sy + row, 250, 252, 255);
            else if (p == 'C') fb_put_pixel(g_cursor_sx + col, g_cursor_sy + row, 0, 242, 234);
        }
    }
    g_cursor_drawn = true;
}

static void blit_rgb_to_viewport(const unsigned char *rgb, int iw, int ih) {
    if (!rgb || iw <= 0 || ih <= 0 || !xfb || !rmode) return;
    cursor_restore();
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
    cursor_draw();
}

static int hit_test_rect(int px, int py, int x, int y, int w, int h) {
    return px >= x && px < x + w && py >= y && py < y + h;
}

static int hit_test_main_buttons(int px, int py) {
    for (int i = 0; i < NUM_MAIN_BTNS; i++) {
        const UiBtn *b = &MAIN_BTNS[i];
        if (hit_test_rect(px, py, b->x, b->y, b->w, b->h)) return b->id;
    }
    return BTN_NONE;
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
        if (isalnum(c) || c == '-' || c == '_' || c == '.') dst[j++] = (char)c;
        else if (c == ' ') dst[j++] = '+';
        else { dst[j++] = '%'; dst[j++] = hex[(c >> 4) & 0xF]; dst[j++] = hex[c & 0xF]; }
    }
    dst[j] = '\0';
}

static bool json_get_str(const char *obj, const char *key, char *out, size_t out_sz) {
    char pat[48];
    snprintf(pat, sizeof(pat), "\"%s\"", key);
    const char *p = strstr(obj, pat);
    if (!p) return false;
    p += strlen(pat);
    while (*p == ' ' || *p == '\t') p++;
    if (*p != ':') return false;
    p++;
    while (*p == ' ' || *p == '\t') p++;
    if (*p != '"') return false;
    p++;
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
    snprintf(pat, sizeof(pat), "\"%s\"", key);
    const char *p = strstr(obj, pat);
    if (!p) return fallback;
    p += strlen(pat);
    while (*p == ' ' || *p == '\t') p++;
    if (*p != ':') return fallback;
    p++;
    while (*p == ' ' || *p == '\t') p++;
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
        if (!he || !he->h_addr_list || !he->h_addr_list[0]) { net_close(s); return -1; }
        memcpy(&addr.sin_addr, he->h_addr_list[0], sizeof(addr.sin_addr));
    }
    if (net_connect(s, (struct sockaddr *)&addr, sizeof(addr)) < 0) { net_close(s); return -1; }
    return s;
}

static void fetch_path(const char *api_path) {
    if (!g_net_ready) { g_server_ok = false; snprintf(g_status_msg, sizeof(g_status_msg), "No internet"); return; }
    int s = connect_server();
    if (s < 0) { g_server_ok = false; snprintf(g_status_msg, sizeof(g_status_msg), "Server unreachable"); return; }
    g_server_ok = true;

    char req[384];
    int rlen = snprintf(req, sizeof(req),
                        "GET %s HTTP/1.1\r\nHost: %s:%d\r\nConnection: close\r\n\r\n",
                        api_path, g_server_host, g_server_port);
    net_send(s, req, rlen, 0);

    char *buf = (char *)malloc(32768);
    if (!buf) { net_close(s); return; }
    int total = 0;
    while (total < 32767) {
        int n = net_recv(s, buf + total, 32767 - total, 0);
        if (n <= 0) break;
        total += n;
    }
    buf[total] = '\0';
    net_close(s);

    const char *body = strstr(buf, "\r\n\r\n");
    if (!body) { free(buf); snprintf(g_status_msg, sizeof(g_status_msg), "Bad server reply"); return; }
    body += 4;

    int count = 0;
    const char *p = strstr(body, "\"id\"");
    while (p && count < MAX_CLIPS) {
        const char *colon = p + 4;
        while (*colon == ' ' || *colon == '\t') colon++;
        if (*colon != ':') {
            p = strstr(p + 4, "\"id\"");
            continue;
        }
        ClipItem *c = &g_clips[count];
        memset(c, 0, sizeof(*c));
        json_get_str(p, "id", c->id, sizeof(c->id));
        json_get_str(p, "title", c->title, sizeof(c->title));
        json_get_str(p, "author", c->author, sizeof(c->author));
        c->likes = json_get_int(p, "likes", 0);
        c->duration = json_get_int(p, "duration", 15);
        if (!c->title[0]) snprintf(c->title, sizeof(c->title), "TikTok Video");
        if (!c->author[0]) snprintf(c->author, sizeof(c->author), "@tiktok");
        if (c->id[0]) count++;
        p = strstr(p + 6, "\"id\"");
    }
    free(buf);
    g_clip_count = count;
    g_cur_idx = 0;
    snprintf(g_status_msg, sizeof(g_status_msg), count > 0 ? "Found %d video(s)" : "No results", count);
}

static void fetch_feed(void) { fetch_path("/api/feed"); }

static void run_search(const char *q) {
    char enc[128], path[160];
    url_encode(q, enc, sizeof(enc));
    snprintf(path, sizeof(path), "/api/search?q=%s", enc);
    snprintf(g_status_msg, sizeof(g_status_msg), "Searching TikTok...");
    fetch_path(path);
}

static void close_stream(void) {
    if (g_stream_sock >= 0) { net_close(g_stream_sock); g_stream_sock = -1; }
    g_rx_len = 0;
    g_has_frame = false;
}

static void open_stream_for_current(void) {
    close_stream();
    if (!g_net_ready || !g_server_ok || g_clip_count == 0) return;
    int s = connect_server();
    if (s < 0) { snprintf(g_status_msg, sizeof(g_status_msg), "Stream failed"); return; }

    char req[320];
    int rlen = snprintf(req, sizeof(req),
                        "GET /api/stream/%s HTTP/1.1\r\nHost: %s:%d\r\nConnection: close\r\n\r\n",
                        g_clips[g_cur_idx].id, g_server_host, g_server_port);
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
    if (soi < 0) { if (g_rx_len > MAX_JPEG_BUF / 2) g_rx_len = 0; return; }
    int eoi = -1;
    for (int i = soi + 2; i < g_rx_len - 1; i++) {
        if (g_rx_buf[i] == 0xFF && g_rx_buf[i + 1] == 0xD9) { eoi = i + 2; break; }
    }
    if (eoi < 0) {
        if (soi > 0) { memmove(g_rx_buf, g_rx_buf + soi, g_rx_len - soi); g_rx_len -= soi; }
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
    int bx = 86, by = 82, bw = 468, bh = 316;
    fb_fill_rect(bx, by, bw, bh, 14, 15, 24);
    fb_draw_border(bx, by, bw, bh, 2, 0, 242, 234);

    fb_draw_text_aa(bx + 20, by + 16, &FONT_MD, "TikTok Search", 0, 242, 234, 14, 15, 24);
    fb_draw_text_aa(bx + 20, by + 40, &FONT_SM, "Point with Wii Hand & press [A]  |  or use D-Pad",
                    140, 152, 182, 14, 15, 24);

    fb_fill_rect(bx + 20, by + 62, bw - 40, 34, 8, 9, 16);
    fb_draw_border(bx + 20, by + 62, bw - 40, 34, 2, 255, 0, 80);
    const char *shown_q = g_query[0] ? g_query : "type keywords...";
    fb_draw_text_aa(bx + 32, by + 70, &FONT_MD, shown_q,
                    g_query[0] ? 245 : 110, g_query[0] ? 247 : 120, g_query[0] ? 255 : 148,
                    8, 9, 16);

    int kw = 38, kh = 32, gap = 4;
    int gx0 = bx + 26, gy0 = by + 110;
    for (int r = 0; r < 4; r++) {
        for (int c = 0; c < 10; c++) {
            int kx = gx0 + c * (kw + gap);
            int ky = gy0 + r * (kh + gap);
            bool sel = (r == g_kb_row && c == g_kb_col) ||
                       (g_ptr_valid && hit_test_rect(g_ptr_x, g_ptr_y, kx, ky, kw, kh));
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

    /* Clickable bottom action row */
    int ay = by + 262;
    fb_draw_button(bx + 26,  ay, 96,  34, "SPACE",  g_hover_btn == BTN_KB_SPACE,  24, 28, 46, 52, 60, 88);
    fb_draw_button(bx + 130, ay, 84,  34, "DEL",    g_hover_btn == BTN_KB_DEL,    36, 20, 32, 110, 44, 68);
    fb_draw_button(bx + 222, ay, 132, 34, "SEARCH", g_hover_btn == BTN_KB_SEARCH, 12, 64, 60, 0, 242, 234);
    fb_draw_button(bx + 362, ay, 80,  34, "CLOSE",  g_hover_btn == BTN_KB_CLOSE,  38, 18, 28, 180, 44, 78);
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

        const char *m1 = g_server_ok ? "Click Search on left" : "Need yt-dlp server";
        int w1 = fb_measure_text_aa(&FONT_SM, m1);
        fb_draw_text_aa(VP_X + (VP_W - w1) / 2, VP_Y + 214, &FONT_SM, m1,
                        236, 240, 252, 14, 15, 24);

        const char *m2 = g_server_ok ? "or press [1] to type" : "Set tikwii/server.cfg";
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
    cursor_restore();
    fb_fill_bg();

    /* ---- Left Rail ---- */
    fb_draw_logo(24, 26);
    int tw = fb_measure_text_aa(&FONT_MD, "Tik");
    fb_draw_text_aa(54, 31, &FONT_MD, "Tik", 250, 252, 255, 8, 9, 16);
    fb_draw_text_aa(54 + tw, 31, &FONT_MD, "Wii", 0, 242, 234, 8, 9, 16);
    fb_draw_pill(118, 28, "BETA", 64, 14, 34, 255, 92, 138);
    fb_draw_text_aa(24, 68, &FONT_SM, "Online-Only yt-dlp", 136, 148, 178, 8, 9, 16);

    if (g_server_ok) fb_draw_pill(24, 98, "ONLINE", 10, 52, 48, 0, 242, 234);
    else             fb_draw_pill(24, 98, "CONNECTING", 58, 18, 30, 255, 110, 145);

    char srv[40];
    snprintf(srv, sizeof(srv), "%.18s:%d", g_server_host, g_server_port);
    fb_draw_text_aa(24, 136, &FONT_SM, srv, 120, 132, 162, 10, 10, 18);

    char idx_str[32];
    if (g_clip_count > 0) snprintf(idx_str, sizeof(idx_str), "Video %d / %d", g_cur_idx + 1, g_clip_count);
    else                  snprintf(idx_str, sizeof(idx_str), "Video 0 / 0");
    fb_draw_text_aa(24, 164, &FONT_MD, idx_str, 245, 247, 255, 10, 10, 18);

    /* Clickable Left Buttons */
    fb_draw_button(24, 218, 152, 34, "Search TikTok", g_hover_btn == BTN_SEARCH,  16, 44, 52, 0, 242, 234);
    fb_draw_button(24, 260, 152, 34, "Refresh Feed",  g_hover_btn == BTN_REFRESH, 22, 24, 38, 48, 54, 82);
    fb_draw_text_aa(26, 314, &FONT_SM, "Point & click [A]", 118, 130, 160, 10, 10, 18);
    fb_draw_text_aa(26, 336, &FONT_SM, "or Up/Dn scroll",   118, 130, 160, 10, 10, 18);
    fb_draw_button(24, 396, 152, 34, "Exit [HOME]",   g_hover_btn == BTN_EXIT,    46, 18, 28, 160, 38, 66);

    /* ---- Center 9:16 Viewport Frame ---- */
    fb_draw_border(VP_X - 4, VP_Y - 4, VP_W + 8, VP_H + 8, 2, 0, 242, 234);
    fb_draw_border(VP_X - 2, VP_Y - 2, VP_W + 4, VP_H + 4, 2, 255, 0, 80);
    if (!g_has_frame) draw_viewport_online_state();

    /* ---- Right Action Rail ---- */
    fb_fill_rect(462, 27, 156, 426, 16, 17, 26);
    fb_draw_border(462, 27, 156, 426, 2, 34, 38, 60);
    fb_draw_text_aa(476, 44, &FONT_SM, "TIKWII FEED", 255, 0, 80, 16, 17, 26);

    if (g_clip_count > 0) {
        const ClipItem *c = &g_clips[g_cur_idx];
        fb_draw_text_aa(476, 70, &FONT_MD, c->author, 0, 242, 234, 16, 17, 26);
        char tbuf[22];
        snprintf(tbuf, sizeof(tbuf), "%.20s", c->title);
        fb_draw_text_aa(476, 104, &FONT_SM, tbuf, 232, 236, 248, 16, 17, 26);
        if (strlen(c->title) > 20) {
            snprintf(tbuf, sizeof(tbuf), "%.20s", c->title + 20);
            fb_draw_text_aa(476, 124, &FONT_SM, tbuf, 200, 208, 228, 16, 17, 26);
        }

        /* Clickable Prev / Like / Pause / Next buttons */
        fb_draw_button(474, 174, 132, 34, "Prev Video", g_hover_btn == BTN_PREV, 24, 26, 42, 52, 58, 86);

        bool lk_hov = (g_hover_btn == BTN_LIKE);
        u8 lb_r = lk_hov ? 44 : 24;
        u8 lb_g = lk_hov ? 20 : 26;
        u8 lb_b = lk_hov ? 38 : 42;
        fb_fill_rect(474, 214, 132, 56, lb_r, lb_g, lb_b);
        fb_draw_border(474, 214, 132, 56, 2,
                       lk_hov ? 0 : (c->liked ? 255 : 52),
                       lk_hov ? 242 : (c->liked ? 0 : 58),
                       lk_hov ? 234 : (c->liked ? 80 : 86));
        fb_draw_heart(504, 241, c->liked, lb_r, lb_g, lb_b);
        char lk[20];
        snprintf(lk, sizeof(lk), "%d", c->likes + (c->liked ? 1 : 0));
        fb_draw_text_aa(528, 232, &FONT_MD, lk,
                        c->liked ? 255 : 242, c->liked ? 60 : 244, c->liked ? 110 : 255,
                        lb_r, lb_g, lb_b);

        fb_draw_button(474, 276, 132, 34, g_paused ? "Resume" : "Pause",
                       g_hover_btn == BTN_PAUSE, 24, 26, 42, 52, 58, 86);
        fb_draw_button(474, 316, 132, 34, "Next Video", g_hover_btn == BTN_NEXT, 24, 26, 42, 52, 58, 86);
    } else {
        fb_draw_text_aa(476, 86, &FONT_SM, "No video loaded", 160, 170, 198, 16, 17, 26);
        fb_draw_button(474, 174, 132, 34, "Open Search", g_hover_btn == BTN_PREV, 16, 44, 52, 0, 242, 234);
    }

    fb_draw_text_aa(476, 386, &FONT_SM, "v" TIKWII_VERSION, 100, 112, 142, 16, 17, 26);
    fb_draw_text_aa(476, 410, &FONT_SM, "yt-dlp powered", 0, 242, 234, 16, 17, 26);

    if (g_search_open) draw_search_overlay();
    cursor_draw();
}

static void handle_button_click(int btn_id) {
    if (btn_id == BTN_SEARCH) {
        g_search_open = true;
        draw_ui();
    } else if (btn_id == BTN_REFRESH) {
        fetch_feed();
        open_stream_for_current();
        draw_ui();
    } else if (btn_id == BTN_PREV) {
        if (g_clip_count == 0) { g_search_open = true; }
        else { g_cur_idx = (g_cur_idx - 1 + g_clip_count) % g_clip_count; g_paused = false; open_stream_for_current(); }
        draw_ui();
    } else if (btn_id == BTN_NEXT && g_clip_count > 0) {
        g_cur_idx = (g_cur_idx + 1) % g_clip_count;
        g_paused = false;
        open_stream_for_current();
        draw_ui();
    } else if (btn_id == BTN_LIKE && g_clip_count > 0) {
        g_clips[g_cur_idx].liked = !g_clips[g_cur_idx].liked;
        draw_ui();
    } else if (btn_id == BTN_PAUSE) {
        g_paused = !g_paused;
        draw_ui();
    }
}

int main(int argc, char **argv) {
    (void)argc;
    (void)argv;

    VIDEO_Init();
    WPAD_Init();
    WPAD_SetDataFormat(WPAD_CHAN_ALL, WPAD_FMT_BTNS_ACC_IR);
    WPAD_SetVRes(WPAD_CHAN_ALL, 640, 480);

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

    /* Default hand position visible cleanly even before IR picks up */
    g_ptr_x = 120;
    g_ptr_y = 235;
    g_ptr_valid = true;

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
        u32 held = WPAD_ButtonsHeld(0);

        if (down & WPAD_BUTTON_HOME) break;

        /* Update Wii Hand from IR pointer (real Wii Remote / Dolphin mouse) */
        ir_t ir;
        WPAD_IR(WPAD_CHAN_0, &ir);
        bool moved = false;
        if (ir.valid || ir.smooth_valid) {
            int nx = (int)ir.x;
            int ny = (int)ir.y;
            if (nx < 0) nx = 0; if (nx > 639) nx = 639;
            if (ny < 0) ny = 0; if (ny > 479) ny = 479;
            if (nx != g_ptr_x || ny != g_ptr_y) {
                cursor_restore();
                g_ptr_x = nx;
                g_ptr_y = ny;
                moved = true;
            }
            g_ptr_valid = true;
        } else if (ir.raw_valid) {
            int nx = (int)((ir.sx * 640) / 1024);
            int ny = (int)((ir.sy * 480) / 768);
            if (nx < 0) nx = 0; if (nx > 639) nx = 639;
            if (ny < 0) ny = 0; if (ny > 479) ny = 479;
            if (nx != g_ptr_x || ny != g_ptr_y) {
                cursor_restore();
                g_ptr_x = nx;
                g_ptr_y = ny;
                moved = true;
            }
            g_ptr_valid = true;
        }

        /* Fallback: if IR bar isn't seen, check accelerometer tilt when holding B */
        if (!ir.valid && !ir.smooth_valid && (held & WPAD_BUTTON_B)) {
            orient_t ori;
            WPAD_Orientation(WPAD_CHAN_0, &ori);
            int tdx = (int)(ori.roll * 0.25f);
            int tdy = (int)(ori.pitch * 0.25f);
            if (abs(tdx) > 1 || abs(tdy) > 1) {
                int nx = g_ptr_x + tdx;
                int ny = g_ptr_y - tdy;
                if (nx < 0) nx = 0; if (nx > 639) nx = 639;
                if (ny < 0) ny = 0; if (ny > 479) ny = 479;
                if (nx != g_ptr_x || ny != g_ptr_y) {
                    cursor_restore();
                    g_ptr_x = nx;
                    g_ptr_y = ny;
                    moved = true;
                }
            }
        }

        /* Also allow smooth D-Pad / Nunchuk stick movement of Wii Hand */
        int dx = 0, dy = 0;
        if (held & WPAD_BUTTON_LEFT)  dx -= 6;
        if (held & WPAD_BUTTON_RIGHT) dx += 6;
        if (held & WPAD_BUTTON_UP)    dy -= 6;
        if (held & WPAD_BUTTON_DOWN)  dy += 6;

        expansion_t exp;
        WPAD_Expansion(WPAD_CHAN_0, &exp);
        if (exp.type == WPAD_EXP_NUNCHUK) {
            int jx = (int)exp.nunchuk.js.pos.x - (int)exp.nunchuk.js.center.x;
            int jy = (int)exp.nunchuk.js.pos.y - (int)exp.nunchuk.js.center.y;
            if (abs(jx) > 12) dx += jx / 12;
            if (abs(jy) > 12) dy -= jy / 12;
        }

        if (dx != 0 || dy != 0) {
            int nx = g_ptr_x + dx;
            int ny = g_ptr_y + dy;
            if (nx < 0) nx = 0; if (nx > 639) nx = 639;
            if (ny < 0) ny = 0; if (ny > 479) ny = 479;
            if (nx != g_ptr_x || ny != g_ptr_y) {
                cursor_restore();
                g_ptr_x = nx;
                g_ptr_y = ny;
                moved = true;
            }
            g_ptr_valid = true;
        }

        /* Hover hit-testing */
        int prev_hover = g_hover_btn;
        if (g_search_open) {
            int bx = 86, by = 82, ay = by + 262;
            g_hover_btn = BTN_NONE;
            if (hit_test_rect(g_ptr_x, g_ptr_y, bx + 26,  ay, 96,  34)) g_hover_btn = BTN_KB_SPACE;
            else if (hit_test_rect(g_ptr_x, g_ptr_y, bx + 130, ay, 84,  34)) g_hover_btn = BTN_KB_DEL;
            else if (hit_test_rect(g_ptr_x, g_ptr_y, bx + 222, ay, 132, 34)) g_hover_btn = BTN_KB_SEARCH;
            else if (hit_test_rect(g_ptr_x, g_ptr_y, bx + 362, ay, 80,  34)) g_hover_btn = BTN_KB_CLOSE;
        } else {
            g_hover_btn = hit_test_main_buttons(g_ptr_x, g_ptr_y);
        }

        if (g_hover_btn != prev_hover) {
            draw_ui();
            VIDEO_Flush();
        } else if (moved) {
            cursor_draw();
            VIDEO_Flush();
        }

        if (g_search_open) {
            if (down & WPAD_BUTTON_B) {
                size_t ql = strlen(g_query);
                if (ql > 0) g_query[ql - 1] = '\0';
                draw_ui();
            }
            if (down & WPAD_BUTTON_2) {
                g_search_open = false;
                draw_ui();
            }
            if (down & WPAD_BUTTON_PLUS) {
                g_search_open = false;
                if (g_query[0]) { run_search(g_query); open_stream_for_current(); }
                draw_ui();
            }
            if (down & WPAD_BUTTON_A) {
                if (g_hover_btn == BTN_KB_SPACE) {
                    size_t ql = strlen(g_query);
                    if (ql + 1 < sizeof(g_query)) { g_query[ql] = ' '; g_query[ql + 1] = '\0'; }
                } else if (g_hover_btn == BTN_KB_DEL) {
                    size_t ql = strlen(g_query);
                    if (ql > 0) g_query[ql - 1] = '\0';
                } else if (g_hover_btn == BTN_KB_SEARCH) {
                    g_search_open = false;
                    if (g_query[0]) { run_search(g_query); open_stream_for_current(); }
                } else if (g_hover_btn == BTN_KB_CLOSE) {
                    g_search_open = false;
                } else {
                    int bx = 86, by = 82, kw = 38, kh = 32, gap = 4;
                    int gx0 = bx + 26, gy0 = by + 110;
                    for (int r = 0; r < 4; r++) {
                        for (int c = 0; c < 10; c++) {
                            if (hit_test_rect(g_ptr_x, g_ptr_y, gx0 + c * (kw + gap), gy0 + r * (kh + gap), kw, kh)) {
                                g_kb_row = r; g_kb_col = c;
                                size_t ql = strlen(g_query);
                                if (ql + 1 < sizeof(g_query)) { g_query[ql] = KB_ROWS[r][c]; g_query[ql + 1] = '\0'; }
                            }
                        }
                    }
                }
                draw_ui();
            }
        } else {
            if (down & WPAD_BUTTON_1 || down & WPAD_BUTTON_MINUS) {
                g_search_open = true;
                draw_ui();
            }
            if (down & WPAD_BUTTON_B) {
                handle_button_click(BTN_PAUSE);
            }
            if (down & WPAD_BUTTON_PLUS) {
                handle_button_click(BTN_REFRESH);
            }
            if (down & WPAD_BUTTON_A) {
                if (g_hover_btn == BTN_EXIT) break;
                if (g_hover_btn != BTN_NONE) handle_button_click(g_hover_btn);
                else if (g_clip_count > 0) handle_button_click(BTN_LIKE);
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
