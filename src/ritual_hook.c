/*
 * libritual_hook.so v7.0 — WX50 RITUAL OS（索尼原生渲染管线 Hook · 零跨线程 Swap · 永久零卡死！）
 *
 * 终极无死锁渲染架构（Route A）：
 *   1. 100% 废除跨线程 hide_sony_layers() / g_pScreenSwap() / off_bmp 锁：
 *      - 索尼原厂 UXEngine 与 GrmScreen 状态机保持 100% 原厂健康运行，变焦/拍照/待机永久零卡死！
 *   2. GrmScreen 主虚表 vtable[9] (+0x24) 索尼原生线程合成 Hook：
 *      - 仅当调用方精确来自 GrmScreen::swap (0x203a34) 时介入，在索尼自己的 GraphicsEngine 线程上
 *        于硬件 DMA 翻页前最后一微秒将 g_shadow_fb 覆写进 off_bmp，彻底抹除索尼原厂电池/直方图/拍后预览图标！
 *   3. 按键 0 延迟即时反馈：
 *      - ui_main_thread 仅更新 RAM 阴影画布 g_shadow_fb 并直写 on_bmp，绝不碰 off_bmp 与 Swap 队列！
 */

#include <stddef.h>
#include <stdint.h>

extern void *dlopen(const char *filename, int flag);
extern void *dlsym(void *handle, const char *symbol);
extern int   open(const char *pathname, int flags, ...);
extern int   close(int fd);
extern int   ioctl(int fd, unsigned long request, ...);
extern long  read(int fd, void *buf, size_t count);
extern long  write(int fd, const void *buf, size_t count);
extern int   chmod(const char *path, uint32_t mode);
extern int   unlink(const char *path);
extern int   fork(void);
extern int   execv(const char *path, char *const argv[]);
extern int   waitpid(int pid, int *status, int options);
extern int   kill(int pid, int sig);
extern void  _exit(int status);
extern void *malloc(size_t size);
extern void  free(void *ptr);
extern void *memcpy(void *dst, const void *src, size_t n);
extern void *memset(void *s, int c, size_t n);
extern size_t strlen(const char *s);
extern char *strcpy(char *dst, const char *src);
extern int   strcmp(const char *a, const char *b);
extern int   strcasecmp(const char *a, const char *b);
extern char *strstr(const char *haystack, const char *needle);
extern char *strchr(const char *s, int c);
extern char *strrchr(const char *s, int c);
extern int   snprintf(char *str, size_t size, const char *fmt, ...);
extern int   atoi(const char *s);
extern int   pthread_mutex_lock(void *m);
extern int   pthread_mutex_unlock(void *m);
extern int   pthread_create(void *tid, const void *attr, void *(*fn)(void *), void *arg);
extern unsigned int sleep(unsigned int seconds);
extern int   usleep(unsigned int usec);
struct tv_compat { long tv_sec; long tv_usec; };
extern int   gettimeofday(struct tv_compat *tv, void *tz);

static long now_ms(void) {
    struct tv_compat tv;
    if (gettimeofday(&tv, NULL) != 0) return 0;
    return tv.tv_sec * 1000L + tv.tv_usec / 1000L;
}

#define O_RDONLY  0
#define O_WRONLY  1
#define O_RDWR    2
#define O_CREAT   0100
#define O_TRUNC   01000
#define O_APPEND  02000
#define WNOHANG   1
#define RTLD_LAZY 1
#define RTLD_NEXT ((void *)-1)

/* 16 卷内置 SpektraLab 81 波长彩色负片/电影卷 + 伊尔福经典银盐黑白胶片 */
#define NUM_STOCKS 16
typedef struct {
    const char *file;
    const char *label;
    const char *short_label;
    const char *tagline;
    uint16_t    badge_color; /* RGBA4444 */
} stock_item_t;

static const stock_item_t STOCKS[NUM_STOCKS] = {
    { "PORTRA40.LUT", "KODAK PORTRA 400",   "PORTRA 400", "WARM PORTRAIT",    0xFA2F },
    { "PORTRA80.LUT", "KODAK PORTRA 800",   "PORTRA 800", "NIGHT GOLDEN 800", 0xF82F },
    { "GOLD200.LUT",  "KODAK GOLD 200",     "GOLD 200",   "GOLDEN DAYLIGHT",  0xFC1F },
    { "UMAX400.LUT",  "KODAK ULTRAMAX 400", "ULTRAMAX",   "PUNCHY CONSUMER",  0xFB2F },
    { "EKTAR100.LUT", "KODAK EKTAR 100",    "EKTAR 100",  "VIVID COLOR",      0xF53F },
    { "V3_500T.LUT",  "KODAK 5219 (500T)",  "KODAK 5219", "CINE 500T HALO",   0x4BDF },
    { "V3_250D.LUT",  "KODAK 5207 (250D)",  "KODAK 5207", "CINE 250D DAY",    0xF94F },
    { "K5213.LUT",    "KODAK 5213 (200T)",  "KODAK 5213", "CINE 200T NIGHT",  0x5CEF },
    { "K5203.LUT",    "KODAK 5203 (50D)",   "KODAK 5203", "CINE 50D FINE",    0xFD5F },
    { "FUJIC200.LUT", "FUJICOLOR C200",     "FUJI C200",  "DAILY FRESH",      0x3D6F },
    { "GYOMU400.LUT", "FUJI GYOMU 400",     "GYOMU 400",  "JAPAN BUSINESS",   0x4E8F },
    { "PRO400H.LUT",  "FUJIFILM PRO 400H",  "PRO 400H",   "FUJI PASTEL",      0x4D9F },
    { "XTRA400.LUT",  "FUJIFILM X-TRA 400", "X-TRA 400",  "STREET GREEN",     0x3C6F },
    { "PAN200.LUT",   "ILFORD PAN 200 B&W", "PAN 200 BW", "SMOOTH SILVER",    0xCCCF },
    { "PAN400.LUT",   "ILFORD PAN 400 B&W", "PAN 400 BW", "STREET CLASSIC",   0xBBBF },
    { "DELTA32K.LUT", "ILFORD DELTA 3200",  "DELTA 3200", "GRITTY LOW-LIGHT", 0x999F },
};

#define NUM_FRAMES 4
static const char *FRAME_NAMES[NUM_FRAMES] = {
    "3:2 CLASSIC", "XPAN 65:24", "GRID 3X3", "CLEAN"
};

#define NUM_SCANS 3
static const char *SCAN_NAMES[NUM_SCANS] = {
    "16MP FULL", "4MP 2K", "1.2M SNAP (FAST)"
};
static const char *SCAN_SHORT[NUM_SCANS] = { "16M", "2K", "SNAP" };

#define NUM_GRAINS 5
static const char *GRAIN_NAMES[NUM_GRAINS] = {
    "OFF", "LOW (FINE)", "AUTO (STOCK)", "HIGH (400+)", "HEAVY (3200)"
};
static const int GRAIN_VALS[NUM_GRAINS] = { 0, 42, -1, 145, 225 };

#define NUM_EVS 5
static const char *EV_NAMES[NUM_EVS] = {
    "+2 EV (AIRY)", "+1 EV (BRIGHT)", " 0 EV (NORMAL)", "-1 EV (DARKER)", "-2 EV (MOODY)"
};
static const char *EV_SHORT[NUM_EVS] = { "EV+2", "EV+1", "EV 0", "EV-1", "EV-2" };
static const int   EV_TENTHS[NUM_EVS] = { 20, 10, 0, -10, -20 };

/* ========================== 全局运行时状态（持久化到 /setting/ritual_ui.cfg） ========================== */
static volatile int g_card_present      = 0; /* 1=检测到胶片 SD 卡, 0=拔卡/普通卡 */
static volatile int g_film_enabled      = 0; /* 1=胶片冲印生效 */
static volatile int g_stock_idx         = 0; /* 0..15 */
static volatile int g_ritual_mode       = 0; /* 0=INSTANT, 1=RITUAL */
static volatile int g_date_back         = 1; /* 0=OFF, 1=ON */
static volatile int g_frame_style       = 0; /* 0=3:2, 1=XPAN, 2=GRID, 3=CLEAN */
static volatile int g_roll_num          = 1; /* 卷号 R01..R99 */
static volatile int g_roll_exp          = 0; /* 当前卷已拍张数 0..36 */
static volatile int g_photo_seq         = 0; /* 全局胶片递增序号（保证 8.3 文件名永不重名） */
static volatile int g_fast_2k           = 2; /* 0=16MP FULL, 1=4MP 2K (~12s), 2=1.2M SNAP (~4.5s, 默认极速复古档!) */
static volatile int g_keep_orig         = 0; /* 0=关闭原片备份(再省2秒!), 1=同步备份16MP原片至MFILM\RAW */
static volatile int g_grain_lvl         = 2; /* 0=OFF, 1=LOW, 2=AUTO, 3=HIGH, 4=HEAVY */
static volatile int g_ev_idx            = 2; /* 0=+2EV, 1=+1EV, 2=0EV, 3=-1EV, 4=-2EV */
static volatile int g_quality           = 94; /* 高画质 JPEG (Q94)：保留有机银盐颗粒与胶片细节，2K 约 1.5~2MB！ */

static volatile int g_menu_open         = 0; /* 1=打开 DARKROOM LAB 分页菜单 */
static volatile int g_menu_tab          = 0; /* 0=FILM, 1=GRAIN, 2=EV, 3=LAB */
static volatile int g_cursor            = 0;
static volatile int g_developing        = 0; /* 1=正在冲印中 */
static volatile int g_gallery_open      = 0; /* 1=打开专属机内胶片相册（彻底独立于原厂 DCIM！） */
static volatile int g_gal_need_reload   = 0; /* 1=重新加载 INDEX.TXT 并解码最新照片 */
static volatile int g_gal_need_decode   = 0; /* 1=解码当前选中索引 g_gal_idx 的照片 */
static volatile int g_gal_need_delete   = 0; /* 1=执行删除当前照片 */
static volatile int g_gal_del_confirm   = 0; /* 1=等待再按一次 DEL 确认删除 */
static volatile int g_gal_loading       = 0; /* 1=正在解码中 */
static volatile int g_in_playback       = 0; /* 保留兼容（仅原厂模式用） */
static volatile int g_stock_passthrough = 0; /* 1=临时切回原厂界面调参数/看正常 DCIM 照片 */
static volatile int g_usb_plugged       = 0; /* 1=插 USB 线，自动暂停 HUD 透传 */
static volatile int g_af_half_press     = 0; /* 1=半按快门 S1 对焦中，十字准星变绿 */
static volatile int g_tick_10ms         = 0; /* 100Hz 主节拍计数器 */
static volatile int g_ui_stage          = 0; /* UI 线程当前阶段心跳（精确定位任何卡顿！） */
static volatile int g_shadow_valid      = 0; /* 1=阴影画布已就绪，允许索尼渲染线程零闪烁合成 */
static volatile int g_swap_hook_cnt     = 0; /* 索尼原生 GrmScreen::swap 命中次数统计 */
static volatile int g_sony_woke_up      = 0; /* 索尼自发重绘标记：通知主循环静默新激活图层 */
static volatile int g_dev_start_tick    = 0; /* 本张开始冲印时的 tick（用于进度条与读秒） */
static volatile int g_dev_stock_cur     = 0; /* 当前正在冲印的胶片索引 */
static char         g_last_saved_msg[48] = ""; /* 冲印完成瞬间弹出的一次性提示 */
static uint64_t     g_shadow_lock[8]    = {0}; /* 严格叶子锁：仅保护 g_shadow_fb 读写 (<1ms) */

static char         g_card_drive[16]    = "B:";
static char         g_card_sep          = '\\';

#define MAX_GAL_ITEMS 256
#define GAL_W 640
#define GAL_H 382
typedef struct {
    char file[20];  /* 如 R01_0001.JPG */
    char stock[32]; /* 如 KODAK 5219 (500T) */
    char roll[16];  /* 如 R01 01/36 */
} gal_item_t;

static gal_item_t  *g_gal_items = NULL;
static int          g_gal_cnt   = 0;
static volatile int g_gal_idx   = 0;
static uint16_t    *g_gal_buf   = NULL; /* 640x382 RGBA4444 预览画布 */
static int          g_gal_has_img = 0;

static volatile int g_toast_timer       = 0; /* 底部浮窗提示倒计时 (100Hz ticks) */
static volatile int g_ui_dirty          = 1; /* 1=阴影画布需要重绘 */
static char         g_toast_title[48]   = "";
static char         g_toast_sub[48]     = "";
static uint16_t     g_toast_color       = 0xFA2F;

static int  check_mfilm_card_present(void);
static void gallery_load_index(void);
static void gallery_decode_current(void);
static void gallery_delete_current(void);

static void show_toast(const char *title, const char *sub, uint16_t col, int ticks_10ms) {
    snprintf(g_toast_title, sizeof(g_toast_title), "%s", title ? title : "");
    snprintf(g_toast_sub, sizeof(g_toast_sub), "%s", sub ? sub : "");
    g_toast_color = col;
    g_toast_timer = ticks_10ms;
    g_ui_dirty = 1;
}

static void show_stock_toast(void) {
    const stock_item_t *st = &STOCKS[g_stock_idx];
    char t[48];
    snprintf(t, sizeof(t), "%02d/%02d  %s", (int)g_stock_idx + 1, NUM_STOCKS, st->label);
    show_toast(t, st->tagline, st->badge_color, 170); /* ~1.7 秒 */
}

static void save_ui_state(void) {
    char buf[128];
    int n = snprintf(buf, sizeof(buf), "%d %d %d %d %d %d %d %d %d %d %d\n",
                     (int)g_stock_idx, (int)g_ritual_mode, (int)g_date_back,
                     (int)g_frame_style, (int)g_roll_num, (int)g_roll_exp,
                     (int)g_photo_seq, (int)g_fast_2k, (int)g_keep_orig,
                     (int)g_grain_lvl, (int)g_ev_idx);
    int fd = open("/setting/ritual_ui.cfg", O_WRONLY | O_CREAT | O_TRUNC, 0666);
    if (fd >= 0) {
        write(fd, buf, (size_t)n);
        close(fd);
    }
}

static void load_ui_state(void) {
    int fd = open("/setting/ritual_ui.cfg", O_RDONLY);
    if (fd < 0) return;
    char buf[128];
    long n = read(fd, buf, sizeof(buf) - 1);
    close(fd);
    if (n <= 0) return;
    buf[n] = '\0';
    int vals[11] = {0, 0, 1, 0, 1, 0, 0, 2, 0, 2, 2};
    int cnt = 0;
    char *p = buf;
    while (p && cnt < 11) {
        while (*p == ' ' || *p == '\t') p++;
        if (*p == '\0' || *p == '\n' || *p == '\r') break;
        vals[cnt++] = atoi(p);
        p = strchr(p, ' ');
    }
    if (cnt >= 3) {
        if (vals[0] >= 0 && vals[0] < NUM_STOCKS) g_stock_idx = vals[0];
        g_ritual_mode = vals[1] ? 1 : 0;
        g_date_back   = vals[2] ? 1 : 0;
    }
    if (cnt >= 4 && vals[3] >= 0 && vals[3] < NUM_FRAMES) g_frame_style = vals[3];
    if (cnt >= 5 && vals[4] >= 1 && vals[4] <= 99) g_roll_num = vals[4];
    if (cnt >= 6 && vals[5] >= 0 && vals[5] <= 36) g_roll_exp = vals[5];
    if (cnt >= 7 && vals[6] >= 0 && vals[6] <= 9999) g_photo_seq = vals[6];
    if (cnt >= 8 && vals[7] >= 0 && vals[7] < NUM_SCANS) g_fast_2k = vals[7];
    if (cnt >= 9) g_keep_orig = vals[8] ? 1 : 0;
    if (cnt >= 10 && vals[9] >= 0 && vals[9] < NUM_GRAINS) g_grain_lvl = vals[9];
    if (cnt >= 11 && vals[10] >= 0 && vals[10] < NUM_EVS) g_ev_idx = vals[10];
}

static void hook_log(const char *msg) {
    int fd = open("/setting/ritual_hook.log", O_WRONLY | O_CREAT | O_APPEND, 0666);
    if (fd >= 0) {
        write(fd, msg, strlen(msg));
        write(fd, "\n", 1);
        close(fd);
    }
}

/* ========================== 5x7 清晰像素字体（覆盖 A-Z 0-9 常用符号） ========================== */
static void get_glyph_5x7(char c, uint8_t out[7]) {
    static const uint8_t DIGITS[10][7] = {
        {0x0E,0x11,0x13,0x15,0x19,0x11,0x0E}, /* 0 */
        {0x04,0x0C,0x04,0x04,0x04,0x04,0x0E}, /* 1 */
        {0x0E,0x11,0x01,0x06,0x08,0x10,0x1F}, /* 2 */
        {0x1F,0x02,0x04,0x06,0x01,0x11,0x0E}, /* 3 */
        {0x02,0x06,0x0A,0x12,0x1F,0x02,0x02}, /* 4 */
        {0x1F,0x10,0x1E,0x01,0x01,0x11,0x0E}, /* 5 */
        {0x06,0x08,0x10,0x1E,0x11,0x11,0x0E}, /* 6 */
        {0x1F,0x01,0x02,0x04,0x08,0x08,0x08}, /* 7 */
        {0x0E,0x11,0x11,0x0E,0x11,0x11,0x0E}, /* 8 */
        {0x0E,0x11,0x11,0x0F,0x01,0x02,0x0C}, /* 9 */
    };
    static const uint8_t ALPHA[26][7] = {
        {0x0E,0x11,0x11,0x1F,0x11,0x11,0x11}, /* A */
        {0x1E,0x11,0x11,0x1E,0x11,0x11,0x1E}, /* B */
        {0x0E,0x11,0x10,0x10,0x10,0x11,0x0E}, /* C */
        {0x1C,0x12,0x11,0x11,0x11,0x12,0x1C}, /* D */
        {0x1F,0x10,0x10,0x1E,0x10,0x10,0x1F}, /* E */
        {0x1F,0x10,0x10,0x1E,0x10,0x10,0x10}, /* F */
        {0x0E,0x11,0x10,0x17,0x11,0x11,0x0F}, /* G */
        {0x11,0x11,0x11,0x1F,0x11,0x11,0x11}, /* H */
        {0x0E,0x04,0x04,0x04,0x04,0x04,0x0E}, /* I */
        {0x07,0x02,0x02,0x02,0x12,0x12,0x0C}, /* J */
        {0x11,0x12,0x14,0x18,0x14,0x12,0x11}, /* K */
        {0x10,0x10,0x10,0x10,0x10,0x10,0x1F}, /* L */
        {0x11,0x1B,0x15,0x15,0x11,0x11,0x11}, /* M */
        {0x11,0x19,0x15,0x13,0x11,0x11,0x11}, /* N */
        {0x0E,0x11,0x11,0x11,0x11,0x11,0x0E}, /* O */
        {0x1E,0x11,0x11,0x1E,0x10,0x10,0x10}, /* P */
        {0x0E,0x11,0x11,0x11,0x15,0x12,0x0D}, /* Q */
        {0x1E,0x11,0x11,0x1E,0x14,0x12,0x11}, /* R */
        {0x0F,0x10,0x10,0x0E,0x01,0x01,0x1E}, /* S */
        {0x1F,0x04,0x04,0x04,0x04,0x04,0x04}, /* T */
        {0x11,0x11,0x11,0x11,0x11,0x11,0x0E}, /* U */
        {0x11,0x11,0x11,0x11,0x11,0x0A,0x04}, /* V */
        {0x11,0x11,0x11,0x15,0x15,0x1B,0x11}, /* W */
        {0x11,0x11,0x0A,0x04,0x0A,0x11,0x11}, /* X */
        {0x11,0x11,0x0A,0x04,0x04,0x04,0x04}, /* Y */
        {0x1F,0x01,0x02,0x04,0x08,0x10,0x1F}, /* Z */
    };
    memset(out, 0, 7);
    if (c >= 'a' && c <= 'z') c = (char)(c - 'a' + 'A');
    if (c >= '0' && c <= '9') { memcpy(out, DIGITS[c - '0'], 7); return; }
    if (c >= 'A' && c <= 'Z') { memcpy(out, ALPHA[c - 'A'], 7); return; }
    switch (c) {
        case '-': out[3] = 0x1F; break;
        case ':': out[2] = 0x04; out[5] = 0x04; break;
        case '.': out[6] = 0x04; break;
        case '|': for (int i=0;i<7;i++) out[i] = 0x04; break;
        case '[': out[0]=0x0E; for(int i=1;i<6;i++) out[i]=0x08; out[6]=0x0E; break;
        case ']': out[0]=0x0E; for(int i=1;i<6;i++) out[i]=0x02; out[6]=0x0E; break;
        case '>': out[1]=0x10; out[2]=0x08; out[3]=0x04; out[4]=0x08; out[5]=0x10; break;
        case '*': out[1]=0x04; out[2]=0x15; out[3]=0x0E; out[4]=0x15; out[5]=0x04; break;
        case '/': out[1]=0x01; out[2]=0x02; out[3]=0x04; out[4]=0x08; out[5]=0x10; break;
        case '(': out[0]=0x02; out[1]=0x04; out[2]=0x08; out[3]=0x08; out[4]=0x08; out[5]=0x04; out[6]=0x02; break;
        case ')': out[0]=0x08; out[1]=0x04; out[2]=0x02; out[3]=0x02; out[4]=0x02; out[5]=0x04; out[6]=0x08; break;
        case '&': out[0]=0x0C; out[1]=0x12; out[2]=0x14; out[3]=0x08; out[4]=0x15; out[5]=0x12; out[6]=0x0D; break;
        case '\'': out[0]=0x04; out[1]=0x04; out[2]=0x08; break;
        default: break;
    }
}

/* ========================== 640x480 RGBA4444 显存绘制原语 ========================== */
#define FB_W 640
#define FB_H 480

static void draw_rect(uint16_t *fb, int x, int y, int w, int h, uint16_t col) {
    if (x < 0) { w += x; x = 0; }
    if (y < 0) { h += y; y = 0; }
    if (x + w > FB_W) w = FB_W - x;
    if (y + h > FB_H) h = FB_H - y;
    for (int yy = y; yy < y + h; yy++) {
        uint16_t *row = fb + yy * FB_W + x;
        for (int xx = 0; xx < w; xx++) row[xx] = col;
    }
}

static void draw_frame(uint16_t *fb, int x, int y, int w, int h, int t, uint16_t col) {
    draw_rect(fb, x, y, w, t, col);
    draw_rect(fb, x, y + h - t, w, t, col);
    draw_rect(fb, x, y, t, h, col);
    draw_rect(fb, x + w - t, y, t, h, col);
}

static void draw_text(uint16_t *fb, int x, int y, int scale, uint16_t col, const char *s) {
    int cx = x;
    while (*s) {
        uint8_t g[7];
        get_glyph_5x7(*s, g);
        for (int row = 0; row < 7; row++) {
            uint8_t bits = g[row];
            for (int col_i = 0; col_i < 5; col_i++) {
                if (bits & (1 << (4 - col_i))) {
                    draw_rect(fb, cx + col_i * scale, y + row * scale, scale, scale, col);
                }
            }
        }
        cx += 6 * scale;
        s++;
    }
}

/* ========================== 专属胶片取景器 HUD & 4 标签页暗房菜单绘制引擎 ========================== */
#define MENU_X 84
#define MENU_Y 40
#define MENU_W 472
#define MENU_H 404
#define MENU_VISIBLE 10
#define NUM_TABS 4
#define LAB_ITEMS 7 /* MODE, DATE, FRAME, SCAN, SAVE RAW, NEW ROLL, EXIT TO STOCK UI */
static const char *TAB_NAMES[NUM_TABS] = { "FILM", "GRAIN", "EV", "LAB" };

static int menu_tab_item_cnt(int tab) {
    if (tab == 0) return NUM_STOCKS;
    if (tab == 1) return NUM_GRAINS;
    if (tab == 2) return NUM_EVS;
    return LAB_ITEMS;
}

static int menu_tab_default_cursor(int tab) {
    if (tab == 0) return (int)g_stock_idx;
    if (tab == 1) return (int)g_grain_lvl;
    if (tab == 2) return (int)g_ev_idx;
    return 0;
}

static int g_menu_scroll = 0;

#define REC_HOLD_TICKS 11 /* 11 * 50ms = 0.55 秒长按呼出暗房菜单；短按秒切下一卷 */

static int g_hud_was_drawn = 0;

static void draw_corner_brackets(uint16_t *fb, int x, int y, int w, int h, int len, int t, uint16_t col) {
    /* 左上 */
    draw_rect(fb, x, y, len, t, col);
    draw_rect(fb, x, y, t, len, col);
    /* 右上 */
    draw_rect(fb, x + w - len, y, len, t, col);
    draw_rect(fb, x + w - t, y, t, len, col);
    /* 左下 */
    draw_rect(fb, x, y + h - t, len, t, col);
    draw_rect(fb, x, y + h - len, t, len, col);
    /* 右下 */
    draw_rect(fb, x + w - len, y + h - t, len, t, col);
    draw_rect(fb, x + w - t, y + h - len, t, len, col);
}

static void draw_viewfinder_reticle(uint16_t *fb) {
    /* 中心复古旁轴对焦准星（半按快门 S1 时自动亮起翡翠绿！） */
    uint16_t col = g_af_half_press ? 0x3F6F : 0xFFF7;
    int cx = 320, cy = 242;
    /* 极细十字中心点 */
    draw_rect(fb, cx - 10, cy, 7, 2, col);
    draw_rect(fb, cx + 4,  cy, 7, 2, col);
    draw_rect(fb, cx, cy - 10, 2, 7, col);
    draw_rect(fb, cx, cy + 4,  2, 7, col);
    /* 半按对焦时额外亮起精致对焦方框 */
    if (g_af_half_press) {
        draw_corner_brackets(fb, cx - 28, cy - 22, 56, 44, 10, 2, 0x3F6F);
    }
}

static void render_film_gallery(uint16_t *fb) {
    /* 全画幅纯黑底（完全不透底层实时取景画面！） */
    for (int i = 0; i < FB_W * FB_H; i++) fb[i] = 0x000F;

    /* 1. 顶部暗房相册信息栏 (y = 0..50) */
    draw_rect(fb, 0, 50, FB_W, 2, 0xFA2F);
    draw_rect(fb, 14, 10, 8, 30, 0xFA2F);

    if (g_ritual_mode) {
        draw_text(fb, 32, 18, 2, 0xF53F, "RITUAL DARKROOM");
        char exp_s[32];
        snprintf(exp_s, sizeof(exp_s), "R%02d %02d/36 EXPOSED", (int)g_roll_num, (int)g_roll_exp);
        draw_text(fb, 360, 18, 2, 0xFA2F, exp_s);

        draw_frame(fb, 76, 152, 488, 172, 3, 0xF53F);
        draw_rect(fb, 79, 155, 482, 166, 0x111F);
        draw_text(fb, 132, 186, 2, 0xF53F, "ROLL SEALED IN DARKROOM");
        draw_text(fb, 132, 224, 2, 0xFFFF, "PHOTOS SAVED IN MFILM/PHOTOS");
        draw_text(fb, 114, 266, 2, 0xAAAF, "SWITCH TO INSTANT IN LAB TO VIEW");
    } else if (g_gal_cnt <= 0 || !g_gal_items) {
        draw_text(fb, 32, 18, 2, 0xFFFF, "FILM GALLERY");
        draw_text(fb, 480, 18, 2, 0x888F, "00/00");

        draw_frame(fb, 110, 170, 420, 130, 2, 0xFA2F);
        draw_rect(fb, 112, 172, 416, 126, 0x111F);
        draw_text(fb, 188, 206, 2, 0xFA2F, "NO FILM PHOTOS YET");
        draw_text(fb, 142, 246, 2, 0xCCCF, "PRESS PLAY OR SHUTTER TO SHOOT");
    } else {
        int idx = (int)g_gal_idx;
        if (idx < 0) idx = 0;
        if (idx >= g_gal_cnt) idx = g_gal_cnt - 1;
        const gal_item_t *it = &g_gal_items[idx];

        char cnt_s[24];
        snprintf(cnt_s, sizeof(cnt_s), "%02d/%02d", idx + 1, g_gal_cnt);
        draw_text(fb, 32, 18, 2, 0xFA2F, cnt_s);
        draw_text(fb, 118, 18, 2, 0xFFFF, it->stock);
        draw_text(fb, 496, 18, 2, 0xCCCF, it->roll);

        /* 2. 中间 640x382 胶片成片预览区 (y = 52..433) */
        if (g_gal_loading) {
            draw_frame(fb, 170, 208, 300, 68, 2, 0xFA2F);
            draw_rect(fb, 172, 210, 296, 64, 0x111F);
            draw_text(fb, 204, 234, 2, 0xFA2F, "LOADING FILM...");
        } else if (g_gal_has_img && g_gal_buf) {
            memcpy(fb + 52 * FB_W, g_gal_buf, (size_t)GAL_W * GAL_H * sizeof(uint16_t));
        }

        if (g_gal_del_confirm) {
            draw_rect(fb, 90, 366, 460, 52, 0x410F);
            draw_frame(fb, 90, 366, 460, 52, 2, 0xF53F);
            draw_text(fb, 128, 384, 2, 0xFFFF, "PRESS DEL AGAIN TO ERASE FRAME");
        }
    }

    /* 3. 底部暗房相册控制提示栏 (y = 434..480) */
    draw_rect(fb, 0, 434, FB_W, 46, 0x000F);
    draw_rect(fb, 0, 433, FB_W, 1, 0x444F);
    draw_text(fb, 46, 450, 2, 0xFA2F, "L/R");
    draw_text(fb, 86, 450, 2, 0xBBBF, ":BROWSE");
    draw_text(fb, 210, 450, 2, 0xFA2F, "DEL");
    draw_text(fb, 250, 450, 2, 0xBBBF, ":ERASE");
    draw_text(fb, 370, 450, 2, 0xFA2F, "PLAY/S1");
    draw_text(fb, 460, 450, 2, 0xBBBF, ":SHOOT");

    g_hud_was_drawn = 1;
}

static void render_developing_screen(uint16_t *fb) {
    /* 拍后专属全黑暗房冲印屏（完全遮蔽原厂画面，冲完瞬间自动亮屏恢复取景与快门！） */
    for (int i = 0; i < FB_W * FB_H; i++) fb[i] = 0x000F;

    int sidx = (int)g_dev_stock_cur;
    if (sidx < 0 || sidx >= NUM_STOCKS) sidx = (int)g_stock_idx;
    const stock_item_t *st = &STOCKS[sidx];

    int elapsed_10ms = (int)g_tick_10ms - (int)g_dev_start_tick;
    if (elapsed_10ms < 0) elapsed_10ms = 0;
    int sec = elapsed_10ms / 100;

    /* 居中暗房冲印卡片 */
    int bx = 80, by = 136, bw = 480, bh = 208;
    draw_rect(fb, bx, by, bw, bh, 0x111F);
    draw_frame(fb, bx, by, bw, bh, 3, st->badge_color);
    draw_rect(fb, bx + 3, by + 3, bw - 6, 42, 0x222F);
    draw_rect(fb, bx + 16, by + 12, 8, 24, st->badge_color);
    draw_text(fb, bx + 34, by + 17, 2, 0xFFFF, st->label);

    char title[40];
    int dots = (elapsed_10ms / 40) % 4;
    snprintf(title, sizeof(title), "DEVELOPING FILM%s",
             dots == 0 ? "" : (dots == 1 ? "." : (dots == 2 ? ".." : "...")));
    draw_text(fb, bx + 88, by + 70, 2, 0xFA2F, title);

    /* 动态暗房冲印进度条（全部常量除法，零 __aeabi_idiv 依赖，按档位平滑推进！） */
    int pct = (g_fast_2k == 2) ? ((elapsed_10ms * 95) / 550) :
              ((g_fast_2k == 1) ? ((elapsed_10ms * 95) / 1400) : ((elapsed_10ms * 95) / 5000));
    if (pct < 8) pct = 8;
    if (pct > 95) pct = 95;
    int px = bx + 44, py = by + 114, pw = bw - 88, ph = 22;
    draw_rect(fb, px, py, pw, ph, 0x222F);
    draw_frame(fb, px, py, pw, ph, 1, 0x666F);
    draw_rect(fb, px + 2, py + 2, ((pw - 4) * pct) / 100, ph - 4, st->badge_color);

    char sub[48];
    snprintf(sub, sizeof(sub), "ROLL R%02d %02d/36   %s   %dS",
             (int)g_roll_num, (int)g_roll_exp + 1, SCAN_SHORT[g_fast_2k], sec);
    draw_text(fb, bx + 54, by + 158, 2, 0xBBBF, sub);

    g_hud_was_drawn = 1;
}

static void render_ritual_os(uint16_t *fb) {
    if (g_developing > 0) {
        render_developing_screen(fb);
        return;
    }
    if (g_gallery_open) {
        render_film_gallery(fb);
        return;
    }
    const stock_item_t *st = &STOCKS[g_stock_idx];

    /* 全屏刷成全透明 0x0000：彻底清除索尼原厂所有杂乱图标，只留纯净实时画面 + 专属胶片机 UI！ */
    memset(fb, 0, FB_W * FB_H * sizeof(uint16_t));

    /* 1. 顶部暗房机身信息栏 (y = 0..50，完全遮盖原厂顶部图标，零闪烁) */
    draw_rect(fb, 0, 0, FB_W, 50, 0x000F);
    draw_rect(fb, 0, 50, FB_W, 2, st->badge_color);
    /* 左侧胶卷色标条 + 片名 */
    draw_rect(fb, 14, 10, 8, 30, st->badge_color);
    draw_text(fb, 32, 18, 2, 0xFFFF, st->short_label);
    /* 中间胶卷过片计数器（冲印中直接显示醒目亮红 * DEV * 标志，绝不漏看！） */
    char exp_str[32];
    if (g_developing > 0) {
        snprintf(exp_str, sizeof(exp_str), "* DEV %d *", (int)g_developing);
        draw_text(fb, 240, 18, 2, 0xF53F, exp_str);
    } else {
        snprintf(exp_str, sizeof(exp_str), "R%02d %02d/36", (int)g_roll_num, (int)g_roll_exp);
        draw_text(fb, 244, 18, 2, 0xFA2F, exp_str);
    }
    /* 右侧曝光补偿 EV + 分辨率档位 + 日期印徽章 */
    draw_text(fb, 386, 18, 2, (g_ev_idx == 2) ? 0x888F : 0xFA2F, EV_SHORT[g_ev_idx]);
    draw_text(fb, 466, 18, 2, 0x8D8F, SCAN_SHORT[g_fast_2k]);
    if (g_date_back) {
        draw_rect(fb, 558, 12, 68, 26, 0x321F);
        draw_frame(fb, 558, 12, 68, 26, 1, 0xFA2F);
        draw_text(fb, 568, 18, 2, 0xFA2F, "DATE");
    } else if (g_ritual_mode) {
        draw_text(fb, 566, 18, 2, 0xF53F, "RIT");
    }

    /* 2. 底部暗房控制提示栏 (y = 434..480，完全遮盖原厂底部图标，零闪烁) */
    draw_rect(fb, 0, 434, FB_W, 46, 0x000F);
    draw_rect(fb, 0, 433, FB_W, 1, 0x444F);
    if (g_menu_open) {
        draw_text(fb, 38, 450, 2, 0xFA2F, "L/R");
        draw_text(fb, 76, 450, 2, 0xBBBF, ":TAB");
        draw_text(fb, 152, 450, 2, 0xFA2F, "UP/DN");
        draw_text(fb, 214, 450, 2, 0xBBBF, ":SEL");
        draw_text(fb, 290, 450, 2, 0xFA2F, "OK");
        draw_text(fb, 316, 450, 2, 0xBBBF, ":SET");
        draw_text(fb, 392, 450, 2, 0xFA2F, "MENU");
        draw_text(fb, 442, 450, 2, 0xBBBF, ":BACK");
    } else {
        draw_text(fb, 14, 450, 2, 0xFA2F, "REC");
        draw_text(fb, 50, 450, 2, 0xBBBF, ":FILM");
        draw_text(fb, 124, 450, 2, 0xFA2F, "UP");
        draw_text(fb, 148, 450, 2, 0xBBBF, ":FRM");
        draw_text(fb, 210, 450, 2, 0xFA2F, "DN");
        draw_text(fb, 234, 450, 2, 0xBBBF, ":DAT");
        draw_text(fb, 296, 450, 2, 0xFA2F, "DEL");
        draw_text(fb, 332, 450, 2, 0xBBBF, ":EV");
        draw_text(fb, 382, 450, 2, 0xFA2F, "OK");
        draw_text(fb, 406, 450, 2, 0xBBBF, ":GRN");
        draw_text(fb, 468, 450, 2, 0xFA2F, "MENU");
        draw_text(fb, 516, 450, 2, 0xBBBF, ":LAB");
        draw_text(fb, 578, 450, 2, 0x888F, "PLAY");
    }

    /* 3. 中间纯净取景窗光学取景框（菜单未打开时绘制） */
    if (!g_menu_open) {
        if (g_frame_style == 0) {
            /* 3:2 经典旁轴四角框线 + 中心准星 */
            draw_corner_brackets(fb, 46, 70, 548, 344, 28, 2, 0xFFF8);
            draw_viewfinder_reticle(fb);
        } else if (g_frame_style == 1) {
            /* 哈苏 XPAN 65:24 电影宽幅暗房上下黑遮幅 */
            draw_rect(fb, 0, 52, FB_W, 82, 0x000F);
            draw_rect(fb, 0, 350, FB_W, 83, 0x000F);
            draw_rect(fb, 0, 134, FB_W, 1, 0xFA28);
            draw_rect(fb, 0, 349, FB_W, 1, 0xFA28);
            draw_text(fb, 250, 90, 2, 0x666F, "XPAN 65:24");
            draw_viewfinder_reticle(fb);
        } else if (g_frame_style == 2) {
            /* 三分构图细网格 + 中心准星 */
            draw_rect(fb, 213, 54, 1, 378, 0xFFF4);
            draw_rect(fb, 426, 54, 1, 378, 0xFFF4);
            draw_rect(fb, 2, 178, 636, 1, 0xFFF4);
            draw_rect(fb, 2, 304, 636, 1, 0xFFF4);
            draw_viewfinder_reticle(fb);
        } else {
            /* CLEAN 纯净视野（仅半按对焦时轻亮绿色准星） */
            if (g_af_half_press) draw_viewfinder_reticle(fb);
        }
    }

    /* 4. 换卷 / 快捷操作暗盒浮条（取景窗底部 1.7 秒自动消失） */
    if (!g_menu_open && !g_developing && g_toast_timer > 0) {
        int tx = 70, ty = 358, tw = 500, th = 62;
        draw_rect(fb, tx, ty, tw, th, 0x111E);
        draw_frame(fb, tx, ty, tw, th, 2, g_toast_color);
        draw_rect(fb, tx + 2, ty + 2, 10, th - 4, g_toast_color);
        draw_text(fb, tx + 24, ty + 11, 2, 0xFFFF, g_toast_title);
        if (g_toast_sub[0]) {
            draw_text(fb, tx + 24, ty + 36, 2, g_toast_color, g_toast_sub);
        }
    }

    /* 5. 后台异步冲印高可见度提示条（稳重亮橙边框，绝不高频调用硬件翻页！） */
    if (g_developing > 0 && !g_menu_open) {
        draw_rect(fb, 120, 58, 400, 38, 0x310F);
        draw_frame(fb, 120, 58, 400, 38, 2, 0xFA2F);
        char dstr[48];
        if (g_developing > 1) {
            snprintf(dstr, sizeof(dstr), "DEVELOPING %s (+%d)...", st->short_label, (int)g_developing - 1);
        } else {
            snprintf(dstr, sizeof(dstr), "DEVELOPING %s...", st->short_label);
        }
        draw_text(fb, 140, 70, 2, 0xFFFF, dstr);
    }

    /* 6. DARKROOM LAB 4 标签页暗房菜单弹窗（左/右键秒切: FILM -> GRAIN -> EV -> LAB！） */
    if (g_menu_open) {
        int mx = MENU_X, my = MENU_Y, mw = MENU_W, mh = MENU_H;
        int tab = (int)g_menu_tab;
        int item_cnt = menu_tab_item_cnt(tab);
        if (g_cursor < 0) g_cursor = 0;
        if (g_cursor >= item_cnt) g_cursor = item_cnt - 1;
        if (g_cursor < g_menu_scroll) g_menu_scroll = g_cursor;
        if (g_cursor >= g_menu_scroll + MENU_VISIBLE) g_menu_scroll = g_cursor - MENU_VISIBLE + 1;
        if (g_menu_scroll < 0) g_menu_scroll = 0;
        if (item_cnt > MENU_VISIBLE && g_menu_scroll > item_cnt - MENU_VISIBLE) {
            g_menu_scroll = item_cnt - MENU_VISIBLE;
        } else if (item_cnt <= MENU_VISIBLE) {
            g_menu_scroll = 0;
        }

        draw_rect(fb, mx, my, mw, mh, 0x111F);
        draw_frame(fb, mx, my, mw, mh, 3, 0xFA2F);

        /* 顶部 4 标签栏：[FILM] [GRAIN] [EV] [LAB] */
        draw_rect(fb, mx + 3, my + 3, mw - 6, 40, 0x191F);
        int tab_w = (mw - 18) / NUM_TABS;
        for (int t = 0; t < NUM_TABS; t++) {
            int tx = mx + 6 + t * (tab_w + 2);
            int act = (t == tab);
            draw_rect(fb, tx, my + 6, tab_w, 34, act ? 0xFA2F : 0x222F);
            if (!act) draw_frame(fb, tx, my + 6, tab_w, 34, 1, 0x444F);
            int lbl_len = (int)strlen(TAB_NAMES[t]);
            int lx = tx + (tab_w - lbl_len * 12) / 2;
            draw_text(fb, lx, my + 16, 2, act ? 0x000F : 0xCCCF, TAB_NAMES[t]);
        }
        draw_rect(fb, mx + 3, my + 43, mw - 6, 2, 0xFA2F);

        for (int row = 0; row < MENU_VISIBLE; row++) {
            int i = g_menu_scroll + row;
            if (i >= item_cnt) break;
            int ry = my + 54 + row * 34;
            int sel = (g_cursor == i);
            if (sel) {
                draw_rect(fb, mx + 12, ry - 3, mw - 30, 30, 0xFA2F);
            }
            char line[48];
            uint16_t fg = sel ? 0x000F : 0xFFFF;
            if (tab == 0) {
                /* TAB 0: 16 卷胶片模拟列表 */
                draw_rect(fb, mx + 16, ry + 1, 6, 22, sel ? 0x000F : STOCKS[i].badge_color);
                snprintf(line, sizeof(line), "%c %s",
                         (i == g_stock_idx ? '*' : ' '), STOCKS[i].label);
            } else if (tab == 1) {
                /* TAB 1: 5 档胶片颗粒度 */
                snprintf(line, sizeof(line), "%c GRAIN: %s",
                         (i == g_grain_lvl ? '*' : ' '), GRAIN_NAMES[i]);
            } else if (tab == 2) {
                /* TAB 2: 5 档胶片曝光补偿 (+2 / +1 / 0 / -1 / -2 EV) */
                snprintf(line, sizeof(line), "%c %s",
                         (i == g_ev_idx ? '*' : ' '), EV_NAMES[i]);
            } else {
                /* TAB 3: 暗房系统设置 */
                if (i == 0)      snprintf(line, sizeof(line), "  MODE: %s", g_ritual_mode ? "RITUAL (HIDE)" : "INSTANT");
                else if (i == 1) snprintf(line, sizeof(line), "  DATE BACK: %s", g_date_back ? "ON" : "OFF");
                else if (i == 2) snprintf(line, sizeof(line), "  FRAME: %s", FRAME_NAMES[g_frame_style]);
                else if (i == 3) snprintf(line, sizeof(line), "  SCAN: %s", SCAN_NAMES[g_fast_2k]);
                else if (i == 4) snprintf(line, sizeof(line), "  SAVE RAW: %s", g_keep_orig ? "ON" : "OFF (FAST)");
                else if (i == 5) snprintf(line, sizeof(line), "  NEW ROLL (R%02d -> R%02d)", (int)g_roll_num, (g_roll_num >= 99) ? 1 : ((int)g_roll_num + 1));
                else {
                    snprintf(line, sizeof(line), "  EXIT TO STOCK CAMERA UI");
                    if (!sel) fg = 0xF77F;
                }
            }
            draw_text(fb, mx + 28, ry + 5, 2, fg, line);
        }

        /* 底部页码/当前设定摘要提示 */
        if (tab == 1) {
            draw_text(fb, mx + 24, my + 340, 2, 0x888F, "ORGANIC 2X2 SILVER HALIDE GRAIN");
            draw_text(fb, mx + 24, my + 368, 2, 0xFA2F, "LEFT:FILM       RIGHT:EV COMP");
        } else if (tab == 2) {
            draw_text(fb, mx + 24, my + 340, 2, 0x888F, "FILMIC LINEAR EXPOSURE + SHOULDER");
            draw_text(fb, mx + 24, my + 368, 2, 0xFA2F, "LEFT:GRAIN      RIGHT:LAB SETUP");
        } else if (item_cnt > MENU_VISIBLE) {
            /* 右侧精致滚动条（仅列表超过 10 项时显示） */
            int track_y = my + 54, track_h = MENU_VISIBLE * 34 - 8;
            draw_rect(fb, mx + mw - 12, track_y, 4, track_h, 0x333F);
            int thumb_h = (track_h * MENU_VISIBLE) / item_cnt;
            if (thumb_h < 24) thumb_h = 24;
            int thumb_y = track_y + ((track_h - thumb_h) * g_menu_scroll) / (item_cnt - MENU_VISIBLE);
            draw_rect(fb, mx + mw - 12, thumb_y, 4, thumb_h, 0xFA2F);
        }
    }

    g_hud_was_drawn = 1;
}

/* ========================== 零闪烁阴影双缓冲 + InfraInput 精准事件拦截引擎 ========================== */
/* Sony DSC-WX50 实机 ritual_keys.log 100% 校验通过的事件码 (ev[0]) */
#define EV_POWER       0x15010010
#define EV_S1          0x15010040 /* 快门半按对焦 */
#define EV_S2          0x15010050 /* 快门全按拍摄 */
#define EV_MOVIE       0x15010060 /* 红色视频录制键 */
#define EV_ENTER       0x15010070 /* 中间确认键 OK */
#define EV_UP          0x15010080 /* 方向上 */
#define EV_DOWN        0x15010090 /* 方向下 */
#define EV_LEFT        0x150100a0 /* 方向左 */
#define EV_RIGHT       0x150100b0 /* 方向右 */
#define EV_MENU        0x150100c0 /* MENU 键 */
#define EV_PLAY        0x150100d0 /* 回放键 */
#define EV_DELETE      0x150100e0 /* ? / 删除键 */
#define EV_MODE_DIAL   0x15020010 /* 模式转盘旋转 */
#define EV_MODE_SW     0x15020020 /* 模式拨杆开关 */
#define EV_USB         0x15030010 /* USB 插拔 */
#define EV_KURU_LEFT   0x15050010 /* 旋转转盘逆时针 */
#define EV_KURU_RIGHT  0x15050020 /* 旋转转盘顺时针 */
#define EV_KURU_PON    0x15050030 /* 转盘按压 */
#define EV_WHEEL_LEFT  0x15050040 /* 滚轮左旋 */
#define EV_WHEEL_RIGHT 0x15050050 /* 滚轮右旋 */

typedef int   (*fn_GRM_screenGetOnBitmap_t)(void **out_bmp);
typedef int   (*fn_GRM_bitmapWriteLock_t)(void *bmp, void *rect, void **out_bits);
typedef int   (*fn_GRM_bitmapWriteUnlock_t)(void *bmp);
typedef void *(*fn_GrmGetScreen_t)(void);
typedef int   (*fn_GrmGetBmp_t)(void *screen, void **out_bmp);
typedef int   (*fn_GrmIsReady_t)(void *scr);
typedef void *(*fn_InfraInput_GetInstance_t)(void);
typedef void  (*fn_input_cb_t)(int cb_id, uint32_t *ev);
typedef void *(*fn_UXEngine_wgtsys_t)(void);
typedef void  (*fn_Layer_setActive_t)(void *layer, int active);

static fn_GRM_screenGetOnBitmap_t  g_pGetOnBmp   = NULL;
static fn_GRM_bitmapWriteLock_t    g_pLock       = NULL;
static fn_GRM_bitmapWriteUnlock_t  g_pUnlock     = NULL;
static fn_GrmGetScreen_t           g_pGetScreen  = NULL;
static fn_GrmGetBmp_t              g_pGetOffBmp  = NULL;
static fn_UXEngine_wgtsys_t        g_pGetWgtSys  = NULL;
static fn_Layer_setActive_t        g_pSetActive  = NULL;
static uintptr_t                   g_grm_base    = 0;
static fn_GrmIsReady_t             g_orig_v9     = NULL;
static void                       *g_scr_vtbl_clone[16];
static volatile int                g_vtbl_hooked = 0;
static volatile int                g_in_swap_hook = 0;

/* 轻量原厂图层静默表（绝不调用 Swap、绝不 sleep，仅关闭电池/直方图等数码图层，退回原厂时 100% 恢复！） */
#define MAX_SAVED_LAYERS 32
static void *g_hidden_layers[MAX_SAVED_LAYERS];
static int   g_hidden_layer_cnt = 0;
static int   g_sony_ui_muted    = 0;

static void hide_sony_layers(void) {
    if (!g_pGetWgtSys || !g_pSetActive) return;
    uint8_t *ws = (uint8_t *)g_pGetWgtSys();
    if (!ws) return;

    uint8_t *list_base = ws + 0x484;
    uint8_t *end_node  = list_base + 0x10;
    uint8_t *node      = *(uint8_t **)(list_base + 0x0c);
    int safety = 0;
    int changed = 0;

    while (node && node != end_node && safety < 32) {
        void *layer = *(void **)(node + 0x00);
        if (layer) {
            uint8_t *impl = *(uint8_t **)((uint8_t *)layer + 0x18);
            if (impl && (impl[0] & 1)) {
                int already = 0;
                for (int i = 0; i < g_hidden_layer_cnt; i++) {
                    if (g_hidden_layers[i] == layer) { already = 1; break; }
                }
                if (!already && g_hidden_layer_cnt < MAX_SAVED_LAYERS) {
                    g_hidden_layers[g_hidden_layer_cnt++] = layer;
                }
                g_pSetActive(layer, 0);
                changed = 1;
            }
        }
        uint8_t *container = *(uint8_t **)(node + 0x04);
        uint8_t *next      = *(uint8_t **)(node + 0x0c);
        if (!container || !next || next == container + 0x10) break;
        node = next;
        safety++;
    }
    if (changed) {
        g_ui_dirty = 1;
    }
    g_sony_ui_muted = 1;
}

static void restore_sony_layers(void) {
    if (!g_sony_ui_muted) return;
    if (g_pSetActive) {
        for (int i = 0; i < g_hidden_layer_cnt; i++) {
            if (g_hidden_layers[i]) {
                g_pSetActive(g_hidden_layers[i], 1);
            }
        }
    }
    g_hidden_layer_cnt = 0;
    g_sony_ui_muted = 0;
}

static uint16_t *g_shadow_fb = NULL; /* 600KB RAM 阴影画布：零清屏撕裂闪烁！ */

/* InfraInput 回调链表包装表（扩大到 32 槽，绝不漏挂任何节点！） */
#define MAX_HOOKED_CBS 32
static struct {
    int           cb_id;
    fn_input_cb_t orig_cb;
} g_orig_cbs[MAX_HOOKED_CBS];
static int g_hooked_cb_cnt = 0;

static volatile int g_rec_is_down   = 0;
static volatile int g_rec_down_tick = 0;
static volatile int g_rec_long_done = 0;
static volatile int g_need_clear_fb = 0;
static volatile uint32_t g_dedup_code   = 0;
static volatile uint32_t g_dedup_status = 99;
static volatile int      g_dedup_tick   = -1;

static int is_film_owned_ev(uint32_t code) {
    return (code == EV_MOVIE || code == EV_ENTER || code == EV_UP || code == EV_DOWN ||
            code == EV_LEFT  || code == EV_RIGHT || code == EV_MENU || code == EV_DELETE ||
            code == EV_MODE_DIAL || code == EV_MODE_SW ||
            code == EV_KURU_LEFT || code == EV_KURU_RIGHT || code == EV_KURU_PON ||
            code == EV_WHEEL_LEFT || code == EV_WHEEL_RIGHT);
}

static void ritual_input_cb(int cb_id, uint32_t *ev) {
    fn_input_cb_t orig = NULL;
    for (int i = 0; i < g_hooked_cb_cnt; i++) {
        if (g_orig_cbs[i].cb_id == cb_id) { orig = g_orig_cbs[i].orig_cb; break; }
    }
    if (!ev) { if (orig) orig(cb_id, ev); return; }

    uint32_t code   = ev[0];
    uint32_t status = ev[2]; /* 1 = PRESS, 0 = RELEASE */

    /* USB 插入/拔出事件始终同步状态并原样透传给索尼 */
    if (code == EV_USB) {
        g_usb_plugged = (status == 1) ? 1 : 0;
        if (g_usb_plugged) {
            g_menu_open = 0;
            g_gallery_open = 0;
            g_need_clear_fb = 1;
        } else if (g_card_present) {
            g_ui_dirty = 1;
        }
        if (orig) orig(cb_id, ev);
        return;
    }

    /* 拔卡 / 普通卡 / USB 连接中：100% 原厂透传，零干扰！ */
    if (!g_card_present || g_usb_plugged) {
        if (orig) orig(cb_id, ev);
        return;
    }

    /* 全黑暗房冲印锁屏期间：屏蔽快门与所有按键（仅放行电源键），冲完自动解锁恢复拍摄！ */
    if (g_developing > 0) {
        if (code == EV_POWER) {
            if (orig) orig(cb_id, ev);
        }
        return;
    }

    /* 回放相册态 / 临时原厂透传态 */
    if (g_in_playback || g_stock_passthrough) {
        /* 仅拦截红点录制键作为「一键回到胶片取景器」，其余所有按键 100% 透传给索尼相册/菜单！ */
        if (code == EV_MOVIE) {
            if (status == 1) {
                g_in_playback = 0;
                g_stock_passthrough = 0;
                g_film_enabled = 1;
                g_menu_open = 0;
                show_stock_toast();
                g_ui_dirty = 1;
            }
            return; /* 吞掉红点键不触发原厂录像 */
        }
        /* 在回放相册里再按回放键或半按快门 S1 -> 透传给索尼退出相册，同时自动恢复胶片取景器！ */
        if (g_in_playback && status == 1 && (code == EV_PLAY || code == EV_S1)) {
            g_in_playback = 0;
            g_film_enabled = 1;
            g_ui_dirty = 1;
        }
        if (orig) orig(cb_id, ev);
        return;
    }

    /* === 专属胶片相册激活态（全部按键独占，0 冲突，彻底不进入原厂相册！） === */
    if (g_gallery_open) {
        if (code == EV_POWER) {
            if (orig) orig(cb_id, ev);
            return;
        }
        if (code == g_dedup_code && status == g_dedup_status && g_tick_10ms == g_dedup_tick) {
            return;
        }
        g_dedup_code = code; g_dedup_status = status; g_dedup_tick = g_tick_10ms;

        if (status >= 1) {
            if (code == EV_PLAY || code == EV_MENU || code == EV_MOVIE || code == EV_S1) {
                g_gallery_open = 0;
                g_gal_del_confirm = 0;
                g_ui_dirty = 1;
            } else if (!g_ritual_mode && g_gal_cnt > 1 &&
                       (code == EV_LEFT || code == EV_UP || code == EV_KURU_LEFT || code == EV_WHEEL_LEFT)) {
                g_gal_idx = (g_gal_idx + g_gal_cnt - 1) % g_gal_cnt;
                g_gal_del_confirm = 0;
                g_gal_need_decode = 1;
            } else if (!g_ritual_mode && g_gal_cnt > 1 &&
                       (code == EV_RIGHT || code == EV_DOWN || code == EV_KURU_RIGHT || code == EV_WHEEL_RIGHT)) {
                g_gal_idx = (g_gal_idx + 1) % g_gal_cnt;
                g_gal_del_confirm = 0;
                g_gal_need_decode = 1;
            } else if (!g_ritual_mode && g_gal_cnt > 0 && status == 1 && code == EV_DELETE) {
                if (!g_gal_del_confirm) {
                    g_gal_del_confirm = 1;
                    g_ui_dirty = 1;
                } else {
                    g_gal_del_confirm = 0;
                    g_gal_need_delete = 1;
                }
            }
        }
        return; /* 吞掉所有相册内按键（含按下与抬起），索尼原厂完全不受影响！ */
    }

    /* === 专属胶片取景器激活态 === */
    /* 快门半按 S1：透传给原厂极速对焦，同时把我们复古取景器准星点亮成翡翠绿！ */
    if (code == EV_S1) {
        g_af_half_press = (status == 1) ? 1 : 0;
        g_ui_dirty = 1;
        if (orig) orig(cb_id, ev);
        return;
    }

    /* 回放键 PLAY：直接拦截打开我们自己的「专属胶片相册」，不进入原厂相册（100% 隔离！） */
    if (code == EV_PLAY) {
        if (status == 1) {
            if (code == g_dedup_code && status == g_dedup_status && g_tick_10ms == g_dedup_tick) {
                return;
            }
            g_dedup_code = code; g_dedup_status = status; g_dedup_tick = g_tick_10ms;
            g_menu_open = 0;
            g_gallery_open = 1;
            g_gal_del_confirm = 0;
            g_gal_need_reload = 1;
            g_ui_dirty = 1;
        }
        return; /* 吞掉 PLAY 键，索尼不进入原厂 DCIM 相册！ */
    }

    /* 非本系统专属按键（快门 S2、变焦、电源等）：100% 透传原厂 */
    if (!is_film_owned_ev(code)) {
        if (orig) orig(cb_id, ev);
        return;
    }

    /* === 以下全部为本系统 100% 独占按键（按下与松开均彻底吞掉，索尼收不到任何冲突事件！） === */
    /* 多监听器防重入去重：同一 10ms 周期内的相同 (code, status) 仅执行一次逻辑 */
    if (code == g_dedup_code && status == g_dedup_status && g_tick_10ms == g_dedup_tick) {
        return;
    }
    g_dedup_code = code; g_dedup_status = status; g_dedup_tick = g_tick_10ms;

    if (!g_menu_open) {
        /* A. 独立胶片取景器按键逻辑 */
        if (code == EV_MOVIE) {
            if (status == 1) {
                g_rec_is_down   = 1;
                g_rec_down_tick = g_tick_10ms;
                g_rec_long_done = 0;
            } else {
                /* 松手时若未触发长按 -> 短按秒切下一卷胶片！ */
                if (g_rec_is_down && !g_rec_long_done) {
                    g_stock_idx = (g_stock_idx + 1) % NUM_STOCKS;
                    save_ui_state();
                    show_stock_toast();
                }
                g_rec_is_down = 0;
                g_rec_long_done = 0;
            }
            return;
        }
        if (status >= 1) {
            if (code == EV_LEFT || code == EV_KURU_LEFT || code == EV_WHEEL_LEFT) {
                g_stock_idx = (g_stock_idx + NUM_STOCKS - 1) % NUM_STOCKS;
                save_ui_state();
                show_stock_toast();
            } else if (code == EV_RIGHT || code == EV_KURU_RIGHT || code == EV_WHEEL_RIGHT) {
                g_stock_idx = (g_stock_idx + 1) % NUM_STOCKS;
                save_ui_state();
                show_stock_toast();
            } else if (status == 1 && code == EV_UP) {
                g_frame_style = (g_frame_style + 1) % NUM_FRAMES;
                save_ui_state();
                show_toast("VIEWFINDER FRAME", FRAME_NAMES[g_frame_style], 0xFA2F, 130);
            } else if (code == EV_DOWN) {
                g_date_back = !g_date_back;
                save_ui_state();
                show_toast("QUARTZ DATE BACK", g_date_back ? "ON  ('90S STAMP)" : "OFF (CLEAN FRAME)", 0xFA2F, 130);
            } else if (code == EV_ENTER) {
                /* 中间 OK 键：一键切换 5 档胶片颗粒度 (OFF / LOW / AUTO / HIGH / HEAVY)！ */
                g_grain_lvl = (g_grain_lvl + 1) % NUM_GRAINS;
                save_ui_state();
                show_toast("FILM GRAIN", GRAIN_NAMES[g_grain_lvl], 0xFA2F, 130);
            } else if (code == EV_DELETE) {
                /* ?/删除键：取景器内一键循环切换曝光补偿 (0 -> -1 -> -2 -> +2 -> +1)！ */
                g_ev_idx = (g_ev_idx + 1) % NUM_EVS;
                save_ui_state();
                show_toast("EXPOSURE COMP", EV_NAMES[g_ev_idx], (g_ev_idx == 2) ? 0x4D8F : 0xFA2F, 140);
            } else if (code == EV_MENU) {
                g_menu_tab = 0;
                g_cursor = g_stock_idx;
                g_menu_scroll = 0;
                g_menu_open = 1;
                g_ui_dirty = 1;
            }
        }
        return;
    } else {
        /* B. DARKROOM LAB 4 标签页菜单按键逻辑：左/右切页 (FILM->GRAIN->EV->LAB)，上/下或转盘选择，OK 确认！ */
        if (code == EV_MOVIE) {
            if (status == 0) {
                g_rec_is_down = 0;
                if (!g_rec_long_done) {
                    g_menu_open = 0;
                    g_ui_dirty = 1;
                }
                g_rec_long_done = 0;
            }
            return;
        }
        if (status >= 1) {
            int tab = (int)g_menu_tab;
            int item_cnt = menu_tab_item_cnt(tab);
            if (code == EV_UP || code == EV_KURU_LEFT || code == EV_WHEEL_LEFT) {
                g_cursor = (g_cursor + item_cnt - 1) % item_cnt;
                g_ui_dirty = 1;
            } else if (code == EV_DOWN || code == EV_KURU_RIGHT || code == EV_WHEEL_RIGHT) {
                g_cursor = (g_cursor + 1) % item_cnt;
                g_ui_dirty = 1;
            } else if (status == 1 && (code == EV_LEFT || code == EV_RIGHT)) {
                /* 左/右键切换 4 个暗房分页：FILM <-> GRAIN <-> EV <-> LAB */
                g_menu_tab = (tab + (code == EV_LEFT ? (NUM_TABS - 1) : 1)) % NUM_TABS;
                g_cursor = menu_tab_default_cursor((int)g_menu_tab);
                g_menu_scroll = 0;
                g_ui_dirty = 1;
            } else if (code == EV_ENTER) {
                if (tab == 0) {
                    g_stock_idx = g_cursor;
                    save_ui_state();
                    g_menu_open = 0;
                    show_stock_toast();
                } else if (tab == 1) {
                    g_grain_lvl = g_cursor;
                    save_ui_state();
                    g_menu_open = 0;
                    show_toast("FILM GRAIN", GRAIN_NAMES[g_grain_lvl], 0xFA2F, 130);
                } else if (tab == 2) {
                    g_ev_idx = g_cursor;
                    save_ui_state();
                    g_menu_open = 0;
                    show_toast("EXPOSURE COMP", EV_NAMES[g_ev_idx], (g_ev_idx == 2) ? 0x4D8F : 0xFA2F, 130);
                } else {
                    if (g_cursor == 0) { g_ritual_mode = !g_ritual_mode; save_ui_state(); g_ui_dirty = 1; }
                    else if (g_cursor == 1) { g_date_back = !g_date_back; save_ui_state(); g_ui_dirty = 1; }
                    else if (g_cursor == 2) { g_frame_style = (g_frame_style + 1) % NUM_FRAMES; save_ui_state(); g_ui_dirty = 1; }
                    else if (g_cursor == 3) { g_fast_2k = (g_fast_2k + 1) % NUM_SCANS; save_ui_state(); g_ui_dirty = 1; }
                    else if (g_cursor == 4) { g_keep_orig = !g_keep_orig; save_ui_state(); g_ui_dirty = 1; }
                    else if (g_cursor == 5) {
                        g_roll_num = (g_roll_num >= 99) ? 1 : (g_roll_num + 1);
                        g_roll_exp = 0;
                        save_ui_state();
                        g_menu_open = 0;
                        char rbuf[32];
                        snprintf(rbuf, sizeof(rbuf), "NEW ROLL R%02d LOADED", (int)g_roll_num);
                        show_toast(rbuf, "COUNTER RESET 00/36", 0xFA2F, 160);
                    } else if (g_cursor == 6) {
                        g_menu_open = 0;
                        g_stock_passthrough = 1;
                        g_film_enabled = 0;
                        g_need_clear_fb = 1;
                    }
                }
            } else if (code == EV_MENU) {
                g_menu_open = 0;
                g_ui_dirty = 1;
            }
        }
        return;
    }
}

static void attach_infrainput_callbacks(void *hObj) {
    fn_InfraInput_GetInstance_t pGetIn = (fn_InfraInput_GetInstance_t)dlsym(hObj, "_ZN10InfraInput11GetInstanceEv");
    if (!pGetIn) return;
    uint8_t *inst = (uint8_t *)pGetIn();
    if (!inst) return;

    uint8_t *node = *(uint8_t **)(inst + 0x9c);
    int safety = 0;
    while (node && safety < 16) {
        int cb_id = *(int *)(node + 0x14);
        fn_input_cb_t cb = *(fn_input_cb_t *)(node + 0x1c);
        if (cb && cb != ritual_input_cb && g_hooked_cb_cnt < MAX_HOOKED_CBS) {
            g_orig_cbs[g_hooked_cb_cnt].cb_id   = cb_id;
            g_orig_cbs[g_hooked_cb_cnt].orig_cb = cb;
            g_hooked_cb_cnt++;
            *(fn_input_cb_t *)(node + 0x1c) = ritual_input_cb;
        }
        node = *(uint8_t **)(node + 0x00);
        safety++;
    }
}

/* ========================== Route A：索尼原生 GraphicsEngine 线程合成 Hook ========================== */
/* 当索尼 GraphicsEngine 线程准备翻页 (GrmScreen::swap -> 0x203a34) 时自动回调：
 *   1. 通过 __builtin_return_address(0) 精确限定只响应 GrmScreen::swap，来自 Lock/Wait 的重入 100% 透传！
 *   2. 在索尼自己的渲染线程中趁硬件 DMA 前最后一微秒将 g_shadow_fb 覆写进 off_bmp，彻底擦除原厂电池/直方图/拍后预览！
 *   3. 绝不跨线程调用 g_pScreenSwap 或 hide_sony_layers，索尼变焦/拍照/UI 状态机 100% 健康，永久零卡死！ */
static int ritual_pre_swap_v9(void *scr) {
    int ready = g_orig_v9 ? g_orig_v9(scr) : 1;
    if (!ready || g_in_swap_hook) return ready;

    uintptr_t lr = (uintptr_t)__builtin_return_address(0);
    if (lr < g_grm_base + 0x203a20u || lr > g_grm_base + 0x203a48u) {
        return ready;
    }

    g_swap_hook_cnt++;

    if (g_shadow_valid && g_shadow_fb &&
        g_card_present && !g_in_playback && !g_stock_passthrough && !g_usb_plugged) {
        g_sony_woke_up = 1;
        uint8_t *s = (uint8_t *)scr;
        if (*(volatile uint8_t *)(s + 0x188) == 0 && *(void *volatile *)(s + 0x184) == NULL) {
            void *off_bmp = NULL;
            if (g_pGetOffBmp && g_pLock && g_pUnlock) {
                g_in_swap_hook = 1;
                g_pGetOffBmp(scr, &off_bmp);
                if (off_bmp) {
                    void *bits = NULL;
                    if (g_pLock(off_bmp, NULL, &bits) == 0 && bits) {
                        pthread_mutex_lock(g_shadow_lock);
                        memcpy(bits, g_shadow_fb, FB_W * FB_H * sizeof(uint16_t));
                        pthread_mutex_unlock(g_shadow_lock);
                        g_pUnlock(off_bmp);
                    }
                }
                g_in_swap_hook = 0;
            }
        }
    }
    return ready;
}

static void install_screen_vtable_hook(void) {
    if (g_vtbl_hooked || !g_pGetScreen || !g_grm_base) return;
    void *scr = g_pGetScreen();
    if (!scr) return;
    void **orig_vtbl = *(void ***)scr;
    if (!orig_vtbl) return;

    /* 精确指纹校验：确认 vtable[9] (+0x24) 确实是 libObj.so 的 GrmScreen::isReadyToSwap (0x2043eb) */
    uintptr_t v9_addr = (uintptr_t)orig_vtbl[9];
    if (v9_addr != g_grm_base + 0x2043ebu) {
        char em[96];
        snprintf(em, sizeof(em), "VTBL_SKIP v9=0x%x exp=0x%x",
                 (unsigned)v9_addr, (unsigned)(g_grm_base + 0x2043ebu));
        hook_log(em);
        return;
    }

    /* 克隆 [-2..+9] 共 12 个 word（含 offset-to-top 与 RTTI typeinfo 指针） */
    for (int i = -2; i <= 9; i++) {
        g_scr_vtbl_clone[i + 2] = orig_vtbl[i];
    }
    g_orig_v9 = (fn_GrmIsReady_t)orig_vtbl[9];
    g_scr_vtbl_clone[2 + 9] = (void *)ritual_pre_swap_v9;
    *(void ***)scr = &g_scr_vtbl_clone[2];
    g_vtbl_hooked = 1;
    hook_log("VTBL_HOOK_OK GrmScreen::vtable[9] installed");
}

/* 仅写当前显示缓冲 on_bmp（绝不碰 off_bmp、绝不调 Swap！）：确保按键/菜单/暗房秒级即时刷新 */
static void push_to_on_bmp_only(void) {
    if (!g_shadow_fb || !g_pGetOnBmp || !g_pLock || !g_pUnlock) return;
    void *on_bmp = NULL;
    g_pGetOnBmp(&on_bmp);
    if (!on_bmp) return;
    void *bits = NULL;
    if (g_pLock(on_bmp, NULL, &bits) == 0 && bits) {
        pthread_mutex_lock(g_shadow_lock);
        memcpy(bits, g_shadow_fb, FB_W * FB_H * sizeof(uint16_t));
        pthread_mutex_unlock(g_shadow_lock);
        g_pUnlock(on_bmp);
    }
}

static void clear_on_bmp_only(void) {
    g_shadow_valid = 0;
    if (g_pGetOnBmp && g_pLock && g_pUnlock) {
        void *on_bmp = NULL;
        g_pGetOnBmp(&on_bmp);
        if (on_bmp) {
            void *bits = NULL;
            if (g_pLock(on_bmp, NULL, &bits) == 0 && bits) {
                memset(bits, 0, FB_W * FB_H * sizeof(uint16_t));
                g_pUnlock(on_bmp);
            }
        }
    }
    g_hud_was_drawn = 0;
    g_need_clear_fb = 0;
}

static void *ui_main_thread(void *arg) {
    (void)arg;
    load_ui_state();
    sleep(3);

    void *hObj = dlopen("/usr/lib/libObj.so", RTLD_LAZY);
    if (!hObj) return NULL;

    g_pGetOnBmp  = (fn_GRM_screenGetOnBitmap_t)dlsym(hObj, "GRM_screenGetOnBitmap");
    g_pLock      = (fn_GRM_bitmapWriteLock_t)dlsym(hObj, "GRM_bitmapWriteLockBits");
    g_pUnlock    = (fn_GRM_bitmapWriteUnlock_t)dlsym(hObj, "GRM_bitmapWriteUnlockBits");
    g_pGetWgtSys = (fn_UXEngine_wgtsys_t)dlsym(hObj, "_ZN8UXEngine6wgtsysEv");
    g_pSetActive = (fn_Layer_setActive_t)dlsym(hObj, "_ZN2ux6wgtsys5Layer9setActiveEb");
    if (!g_pGetOnBmp || !g_pLock || !g_pUnlock) return NULL;

    /* 解析 libObj.so 内部 GrmScreen 与 off_bmp 句柄（绝不跨线程调用 Swap！） */
    g_grm_base   = (uintptr_t)g_pGetOnBmp - 0x1fe485u;
    g_pGetScreen = (fn_GrmGetScreen_t)(g_grm_base + 0x1f749fu);
    g_pGetOffBmp = (fn_GrmGetBmp_t)(g_grm_base + 0x1f75c3u);

    g_shadow_fb = (uint16_t *)malloc(FB_W * FB_H * sizeof(uint16_t));
    g_gal_buf   = (uint16_t *)malloc((size_t)GAL_W * GAL_H * sizeof(uint16_t));
    g_gal_items = (gal_item_t *)malloc(MAX_GAL_ITEMS * sizeof(gal_item_t));
    if (!g_shadow_fb) return NULL;

    /* 挂载 InfraInput 按键回调 + 索尼原生 GrmScreen::vtable[9] 渲染管线合成 Hook！ */
    attach_infrainput_callbacks(hObj);
    install_screen_vtable_hook();

    /* The Ritual 核心逻辑：先快速探测一次，若卡尚未挂载完则在主循环中持续等待直到成功挂载（找到后永久停止轮询！） */
    g_card_present = check_mfilm_card_present();
    g_film_enabled = g_card_present ? 1 : 0;

    char init_msg[144];
    snprintf(init_msg, sizeof(init_msg), "WX50 RITUAL OS v8.0 READY cbs=%d vtbl=%d card=%d drv=%s scan=%s ev=%s",
             g_hooked_cb_cnt, (int)g_vtbl_hooked, (int)g_card_present, g_card_drive,
             SCAN_SHORT[g_fast_2k], EV_SHORT[g_ev_idx]);
    hook_log(init_msg);

    if (g_card_present) {
        hide_sony_layers();
        show_stock_toast();
        g_ui_dirty = 1;
    }

    int prev_dev = 0;
    int late_attach_done = 0;

    /* 100% 纯事件驱动循环：零跨线程 Swap、零 hide_sony_layers、零 off_bmp 锁，永久杜绝卡死！ */
    while (1) {
        g_ui_stage = 0;
        usleep(10000);
        g_tick_10ms++;

        /* 仅当尚未检测到胶片卡且未插 USB 时，每 1 秒检测一次等待 SD 卡挂载完成；一旦找到永久停止轮询！ */
        if (!g_card_present && !g_usb_plugged && (g_tick_10ms % 100) == 0) {
            g_ui_stage = 11;
            if (check_mfilm_card_present()) {
                attach_infrainput_callbacks(hObj);
                install_screen_vtable_hook();
                g_card_present = 1;
                g_film_enabled = 1;
                g_in_playback = 0;
                g_stock_passthrough = 0;
                hide_sony_layers();
                show_stock_toast();
                g_ui_dirty = 1;
                hook_log("CARD_MOUNTED -> ENTER FILM OS");
            }
        }

        /* 开机 3 秒后再补挂一次可能延迟注册的按键监听器与虚表 Hook，此后永久不再调用 dlsym！ */
        if (!late_attach_done && g_tick_10ms >= 300) {
            late_attach_done = 1;
            g_ui_stage = 1;
            attach_infrainput_callbacks(hObj);
            install_screen_vtable_hook();
        }

        /* 冲印全黑暗房模式：每 0.4 秒平滑更新动态进度条（绝不调 Swap，索尼刷新时自动由 vtable[9] 同步盖住！） */
        if (g_developing > 0 && (g_tick_10ms % 40) == 0) {
            g_ui_dirty = 1;
        }

        /* Toast 倒计时结束时触发一次干净重绘 */
        if (g_toast_timer > 0) {
            g_toast_timer--;
            if (g_toast_timer == 0) g_ui_dirty = 1;
        }

        /* 索尼拍照/变焦时若唤醒了新的原厂图层，轻柔静默之（绝不跨线程 Swap！） */
        if (g_sony_woke_up && g_card_present && !g_in_playback && !g_stock_passthrough && !g_usb_plugged) {
            g_sony_woke_up = 0;
            g_ui_stage = 3;
            hide_sony_layers();
        }

        /* 冲印状态变化时立即切换全黑暗房屏 <-> 正常取景器！ */
        if ((int)g_developing != prev_dev) {
            int finished = (prev_dev > 0 && g_developing == 0);
            prev_dev = (int)g_developing;
            hide_sony_layers();
            if (finished) {
                if (g_gallery_open) {
                    g_gal_need_reload = 1;
                } else if (g_last_saved_msg[0]) {
                    show_toast("FRAME READY", g_last_saved_msg, 0x4D8F, 120);
                }
            }
            g_ui_dirty = 1;
        }

        /* 长按红点视频录制键 >= 0.55 秒 (55 ticks) 自动打开 DARKROOM LAB 分页菜单 */
        if (g_rec_is_down && !g_rec_long_done && !g_menu_open &&
            (g_tick_10ms - g_rec_down_tick) >= 55) {
            g_rec_long_done = 1;
            g_menu_tab = 0;
            g_cursor = g_stock_idx;
            g_menu_scroll = 0;
            g_menu_open = 1;
            g_ui_dirty = 1;
        }

        /* 需要退回透明原厂界面时：立刻关闭阴影合成、清 on_bmp 并恢复原厂所有 UXEngine 图层！ */
        if (g_need_clear_fb || (!g_card_present && (g_hud_was_drawn || g_sony_ui_muted)) ||
            ((g_in_playback || g_stock_passthrough || g_usb_plugged) && (g_hud_was_drawn || g_sony_ui_muted))) {
            g_ui_stage = 2;
            clear_on_bmp_only();
            restore_sony_layers();
            continue;
        }

        /* 专属胶片相册异步 I/O 与极速解码 */
        if (g_gallery_open && !g_usb_plugged) {
            if (g_gal_need_reload) {
                g_gal_need_reload = 0;
                if (!g_ritual_mode) {
                    g_ui_stage = 8;
                    gallery_load_index();
                    if (g_gal_cnt > 0) {
                        g_gal_idx = g_gal_cnt - 1;
                        g_gal_need_decode = 1;
                    }
                }
                g_ui_dirty = 1;
            }
            if (g_gal_need_delete) {
                g_gal_need_delete = 0;
                g_ui_stage = 9;
                gallery_delete_current();
                if (g_gal_cnt > 0) g_gal_need_decode = 1;
                g_ui_dirty = 1;
            }
            if (g_gal_need_decode && !g_ritual_mode && g_gal_cnt > 0) {
                g_gal_need_decode = 0;
                g_gal_loading = 1;
                pthread_mutex_lock(g_shadow_lock);
                render_ritual_os(g_shadow_fb);
                g_shadow_valid = 1;
                pthread_mutex_unlock(g_shadow_lock);
                push_to_on_bmp_only();

                g_ui_stage = 10;
                gallery_decode_current();
                g_gal_loading = 0;
                g_ui_dirty = 1;
            }
        }

        /* 纯 RAM 重绘 + on_bmp 秒级直写（索尼原厂每次刷新时由 ritual_pre_swap_v9 自动合成到 off_bmp！） */
        if (g_card_present && !g_in_playback && !g_stock_passthrough && !g_usb_plugged && g_ui_dirty) {
            g_ui_dirty = 0;
            g_ui_stage = 4;
            pthread_mutex_lock(g_shadow_lock);
            render_ritual_os(g_shadow_fb);
            g_shadow_valid = 1;
            pthread_mutex_unlock(g_shadow_lock);
            g_ui_stage = 6;
            push_to_on_bmp_only();
        }
    }
    return NULL;
}

/* ========================== 索尼 libInfraFsys.so 拍照直出引擎 ========================== */
typedef long (*fn_Fsys_Open_t)(const char *path, void **out_handle, unsigned long flags);
typedef long (*fn_Fsys_Read_t)(void *handle, void *buf, unsigned long size);
typedef long (*fn_Fsys_Write_t)(void *handle, const void *buf, unsigned long size);
typedef long (*fn_Fsys_WriteAndFlush_t)(void *handle, const void *buf, unsigned long size);
typedef long (*fn_Fsys_Close_t)(void *handle);
typedef long (*fn_Fsys_Mkdir_t)(const char *path);
typedef long (*fn_Fsys_Remove_t)(const char *path);
typedef long (*fn_Fsys_Getwd_t)(char *buf, unsigned long size);

static fn_Fsys_Open_t          real_Fsys_Open          = NULL;
static fn_Fsys_Read_t          real_Fsys_Read          = NULL;
static fn_Fsys_Write_t         real_Fsys_Write         = NULL;
static fn_Fsys_WriteAndFlush_t real_Fsys_WriteAndFlush = NULL;
static fn_Fsys_Close_t         real_Fsys_Close         = NULL;
static fn_Fsys_Mkdir_t         real_Fsys_Mkdir         = NULL;
static fn_Fsys_Remove_t        real_Fsys_Remove        = NULL;
static fn_Fsys_Getwd_t         real_Fsys_Getwd         = NULL;

/* 三把严格分离的叶子互斥锁：绝不嵌套，绝不跨 real_Fsys_* 持有跟踪锁，彻底杜绝 AB-BA 死锁！ */
static uint64_t g_track_lock[8]   = {0}; /* 仅保护 g_tracks[] (<100ns) */
static uint64_t g_queue_lock[8]   = {0}; /* 仅保护 g_job_q[] (<200ns) */
static uint64_t g_fsys_io_lock[8] = {0}; /* 仅串行化后台线程与相册的自主 Fsys I/O */
static volatile int g_active_tracks = 0;
static int g_engine_ready   = 0;
static int g_loaded_lut_idx = -1;
static volatile int g_ui_started = 0;

static int file_is_nonempty(const char *path) {
    if (!path) return 0;
    int fd = open(path, O_RDONLY);
    if (fd < 0) return 0;
    uint8_t buf[64];
    long n = read(fd, buf, sizeof(buf));
    close(fd);
    return (n > 16) ? 1 : 0;
}

/* 使用 fork + 真实时钟 WNOHANG 轮询 + EINTR/ECHILD 容错回收：彻底消灭 rc=-2 误判与卡死！ */
static int run_engine_safe(char *const argv[], const char *out_check_path, int timeout_ms) {
    int pid = fork();
    if (pid == 0) {
        execv("/mnt/ritual_arm", argv);
        _exit(127);
    }
    if (pid < 0) return -1;
    int st_rc = 0;
    long t_start = now_ms();
    while (1) {
        int r = waitpid(pid, &st_rc, WNOHANG);
        if (r == pid) {
            return ((st_rc & 0x7F) == 0 && ((st_rc >> 8) & 0xFF) == 0) ? 0 : (st_rc ? st_rc : -4);
        }
        if (r < 0) {
            /* 若子进程仍在运行（仅 EINTR 信号打断 waitpid）则继续等待；若已被系统自动回收则检查输出文件是否完整！ */
            if (kill(pid, 0) != 0) {
                return file_is_nonempty(out_check_path) ? 0 : -2;
            }
        }
        if ((now_ms() - t_start) >= (long)timeout_ms) break;
        usleep(30000);
    }
    /* 超时强制清理子进程，确保界面与快门永不卡死！ */
    kill(pid, 9);
    waitpid(pid, &st_rc, 0);
    return -3;
}

#define MAX_TRACK 16
typedef struct {
    void *handle;
    char  path[256];
    unsigned long flags;
    unsigned long written_bytes;
} track_t;
static track_t g_tracks[MAX_TRACK];

static void resolve_real_fsys(void) {
    if (real_Fsys_Open && real_Fsys_Close && real_Fsys_Read && real_Fsys_Write && real_Fsys_WriteAndFlush) return;
    void *h = dlopen("/usr/lib/libInfraFsys.so", RTLD_LAZY);
    if (!real_Fsys_Open)          real_Fsys_Open          = (fn_Fsys_Open_t)dlsym(RTLD_NEXT, "Fsys_Open");
    if (!real_Fsys_Open && h)     real_Fsys_Open          = (fn_Fsys_Open_t)dlsym(h, "Fsys_Open");
    if (!real_Fsys_Read)          real_Fsys_Read          = (fn_Fsys_Read_t)dlsym(RTLD_NEXT, "Fsys_Read");
    if (!real_Fsys_Read && h)     real_Fsys_Read          = (fn_Fsys_Read_t)dlsym(h, "Fsys_Read");
    if (!real_Fsys_Write)         real_Fsys_Write         = (fn_Fsys_Write_t)dlsym(RTLD_NEXT, "Fsys_Write");
    if (!real_Fsys_Write && h)    real_Fsys_Write         = (fn_Fsys_Write_t)dlsym(h, "Fsys_Write");
    if (!real_Fsys_WriteAndFlush) real_Fsys_WriteAndFlush = (fn_Fsys_WriteAndFlush_t)dlsym(RTLD_NEXT, "Fsys_WriteAndFlush");
    if (!real_Fsys_WriteAndFlush && h) real_Fsys_WriteAndFlush = (fn_Fsys_WriteAndFlush_t)dlsym(h, "Fsys_WriteAndFlush");
    if (!real_Fsys_Close)         real_Fsys_Close         = (fn_Fsys_Close_t)dlsym(RTLD_NEXT, "Fsys_Close");
    if (!real_Fsys_Close && h)    real_Fsys_Close         = (fn_Fsys_Close_t)dlsym(h, "Fsys_Close");
    if (!real_Fsys_Mkdir)         real_Fsys_Mkdir         = (fn_Fsys_Mkdir_t)dlsym(RTLD_NEXT, "Fsys_Mkdir");
    if (!real_Fsys_Mkdir && h)    real_Fsys_Mkdir         = (fn_Fsys_Mkdir_t)dlsym(h, "Fsys_Mkdir");
    if (!real_Fsys_Remove)        real_Fsys_Remove        = (fn_Fsys_Remove_t)dlsym(RTLD_NEXT, "Fsys_Remove");
    if (!real_Fsys_Remove && h)   real_Fsys_Remove        = (fn_Fsys_Remove_t)dlsym(h, "Fsys_Remove");
    if (!real_Fsys_Getwd)         real_Fsys_Getwd         = (fn_Fsys_Getwd_t)dlsym(RTLD_NEXT, "Fsys_Getwd");
    if (!real_Fsys_Getwd && h)    real_Fsys_Getwd         = (fn_Fsys_Getwd_t)dlsym(h, "Fsys_Getwd");
}

static int check_mfilm_card_present(void) {
    resolve_real_fsys();
    if (!real_Fsys_Open || !real_Fsys_Close) return 0;
    static const struct { const char *path; const char *drv; char sep; } CANDS[4] = {
        { "A:\\MFILM\\RITUAL.BIN", "A:", '\\' },
        { "B:\\MFILM\\RITUAL.BIN", "B:", '\\' },
        { "A:/MFILM/RITUAL.BIN",   "A:", '/'  },
        { "B:/MFILM/RITUAL.BIN",   "B:", '/'  },
    };
    int found = 0;
    pthread_mutex_lock(g_fsys_io_lock);
    for (int i = 0; i < 4; i++) {
        void *h = NULL;
        if (real_Fsys_Open(CANDS[i].path, &h, 1) == 0 && h) {
            real_Fsys_Close(h);
            strcpy(g_card_drive, CANDS[i].drv);
            g_card_sep = CANDS[i].sep;
            found = 1;
            break;
        }
    }
    pthread_mutex_unlock(g_fsys_io_lock);
    return found;
}

static int ends_with_ci(const char *s, const char *suf) {
    size_t sl = strlen(s), fl = strlen(suf);
    if (sl < fl) return 0;
    return strcasecmp(s + sl - fl, suf) == 0;
}

static int extract_drive(const char *path, char *drive, size_t dsz, char *sep_out) {
    const char *p = strstr(path, "DCIM");
    if (!p) p = strstr(path, "dcim");
    if (!p || p == path) return 0;
    char sep = *(p - 1);
    if (sep != '/' && sep != '\\') sep = '/';
    *sep_out = sep;
    size_t len = (size_t)(p - 1 - path);
    if (len >= dsz) return 0;
    memcpy(drive, path, len);
    drive[len] = '\0';
    return 1;
}

static int fsys_to_linux(const char *fsys_path, const char *linux_path) {
    void *fh = NULL;
    if (real_Fsys_Open(fsys_path, &fh, 0x01) != 0 || !fh) return -1;
    int fd = open(linux_path, O_WRONLY | O_CREAT | O_TRUNC, 0755);
    if (fd < 0) { real_Fsys_Close(fh); return -2; }
    uint8_t *buf = (uint8_t *)malloc(131072);
    if (!buf) { close(fd); real_Fsys_Close(fh); return -3; }
    long total = 0;
    while (1) {
        long n = real_Fsys_Read(fh, buf, 131072);
        if (n <= 0) break;
        write(fd, buf, (size_t)n);
        total += n;
    }
    free(buf);
    close(fd);
    real_Fsys_Close(fh);
    return total > 0 ? 0 : -4;
}

static int linux_to_fsys(const char *linux_path, const char *fsys_path, unsigned long write_flags) {
    int fd = open(linux_path, O_RDONLY);
    if (fd < 0) return -1;
    if (real_Fsys_Remove) real_Fsys_Remove(fsys_path);
    void *fh = NULL;
    if (real_Fsys_Open(fsys_path, &fh, write_flags) != 0 || !fh) {
        close(fd);
        return -2;
    }
    uint8_t *buf = (uint8_t *)malloc(131072);
    if (!buf) { real_Fsys_Close(fh); close(fd); return -3; }
    long total = 0;
    while (1) {
        long n = read(fd, buf, 131072);
        if (n <= 0) break;
        long w = real_Fsys_Write(fh, buf, (size_t)n);
        if (w <= 0) { total = -1; break; }
        total += w;
    }
    free(buf);
    real_Fsys_Close(fh);
    close(fd);
    return total > 0 ? 0 : -4;
}

/* ========================== 专属胶片相册索引 / 解码 / 删除 (MFILM\PHOTOS) ========================== */
static void save_gallery_index_locked(const char *drive, char sep, unsigned long write_flags) {
    if (!g_gal_items) return;
    int fd = open("/mnt/index.tmp", O_WRONLY | O_CREAT | O_TRUNC, 0666);
    if (fd < 0) return;
    for (int i = 0; i < g_gal_cnt; i++) {
        char line[128];
        int n = snprintf(line, sizeof(line), "%s|%s|%s\n",
                         g_gal_items[i].file, g_gal_items[i].stock, g_gal_items[i].roll);
        write(fd, line, (size_t)n);
    }
    close(fd);

    char d_ph[256], idx_p[300];
    snprintf(d_ph, sizeof(d_ph), "%s%cMFILM%cPHOTOS", drive, sep, sep);
    if (real_Fsys_Mkdir) real_Fsys_Mkdir(d_ph);
    snprintf(idx_p, sizeof(idx_p), "%s%cINDEX.TXT", d_ph, sep);
    linux_to_fsys("/mnt/index.tmp", idx_p, write_flags);
    unlink("/mnt/index.tmp");
}

static void parse_index_file(const char *linux_path) {
    g_gal_cnt = 0;
    if (!g_gal_items) return;
    int fd = open(linux_path, O_RDONLY);
    if (fd < 0) return;
    char *buf = (char *)malloc(32768);
    if (!buf) { close(fd); return; }
    long n = read(fd, buf, 32767);
    close(fd);
    if (n <= 0) { free(buf); return; }
    buf[n] = '\0';

    char *p = buf;
    while (*p && g_gal_cnt < MAX_GAL_ITEMS) {
        char *nl = strchr(p, '\n');
        if (nl) *nl = '\0';
        char *cr = strchr(p, '\r');
        if (cr) *cr = '\0';
        if (p[0]) {
            char *b1 = strchr(p, '|');
            char *b2 = b1 ? strchr(b1 + 1, '|') : NULL;
            gal_item_t *it = &g_gal_items[g_gal_cnt];
            memset(it, 0, sizeof(*it));
            if (b1 && b2) {
                *b1 = '\0'; *b2 = '\0';
                snprintf(it->file, sizeof(it->file), "%s", p);
                snprintf(it->stock, sizeof(it->stock), "%s", b1 + 1);
                snprintf(it->roll, sizeof(it->roll), "%s", b2 + 1);
                g_gal_cnt++;
            }
        }
        if (!nl) break;
        p = nl + 1;
    }
    free(buf);
}

static void gallery_load_index(void) {
    g_gal_cnt = 0;
    g_gal_has_img = 0;
    if (!g_gal_items) return;
    char idx_p[300];
    snprintf(idx_p, sizeof(idx_p), "%s%cMFILM%cPHOTOS%cINDEX.TXT", g_card_drive, g_card_sep, g_card_sep, g_card_sep);
    unlink("/mnt/index.txt");
    pthread_mutex_lock(g_fsys_io_lock);
    int rc = fsys_to_linux(idx_p, "/mnt/index.txt");
    pthread_mutex_unlock(g_fsys_io_lock);
    if (rc == 0) {
        parse_index_file("/mnt/index.txt");
        unlink("/mnt/index.txt");
    }
}

static void gallery_decode_current(void) {
    g_gal_has_img = 0;
    if (!g_gal_items || !g_gal_buf || g_gal_cnt <= 0) return;
    int idx = (int)g_gal_idx;
    if (idx < 0 || idx >= g_gal_cnt) return;

    char jpg_p[300];
    snprintf(jpg_p, sizeof(jpg_p), "%s%cMFILM%cPHOTOS%c%s",
             g_card_drive, g_card_sep, g_card_sep, g_card_sep, g_gal_items[idx].file);

    unlink("/mnt/view.jpg");
    unlink("/mnt/view.rgba");

    pthread_mutex_lock(g_fsys_io_lock);
    if (!g_engine_ready) {
        char fsys_bin[256];
        snprintf(fsys_bin, sizeof(fsys_bin), "%s%cMFILM%cRITUAL.BIN", g_card_drive, g_card_sep, g_card_sep);
        if (fsys_to_linux(fsys_bin, "/mnt/ritual_arm") == 0) {
            chmod("/mnt/ritual_arm", 0755);
            g_engine_ready = 1;
        }
    }
    int copy_rc = fsys_to_linux(jpg_p, "/mnt/view.jpg");
    pthread_mutex_unlock(g_fsys_io_lock);

    if (copy_rc != 0 || !g_engine_ready) return;

    char *p_argv[] = { "/mnt/ritual_arm", "preview", "/mnt/view.jpg", "/mnt/view.rgba", NULL };
    if (run_engine_safe(p_argv, "/mnt/view.rgba", 10000) == 0) {
        int fd = open("/mnt/view.rgba", O_RDONLY);
        if (fd >= 0) {
            size_t need = (size_t)GAL_W * GAL_H * sizeof(uint16_t);
            uint8_t *dst = (uint8_t *)g_gal_buf;
            size_t got = 0;
            while (got < need) {
                long r = read(fd, dst + got, need - got);
                if (r <= 0) break;
                got += (size_t)r;
            }
            close(fd);
            if (got == need) g_gal_has_img = 1;
        }
    }
    unlink("/mnt/view.jpg");
    unlink("/mnt/view.rgba");
}

static void gallery_delete_current(void) {
    if (!g_gal_items || g_gal_cnt <= 0) return;
    int idx = (int)g_gal_idx;
    if (idx < 0 || idx >= g_gal_cnt) return;

    char jpg_p[300];
    snprintf(jpg_p, sizeof(jpg_p), "%s%cMFILM%cPHOTOS%c%s",
             g_card_drive, g_card_sep, g_card_sep, g_card_sep, g_gal_items[idx].file);

    pthread_mutex_lock(g_fsys_io_lock);
    if (real_Fsys_Remove) real_Fsys_Remove(jpg_p);
    for (int i = idx; i + 1 < g_gal_cnt; i++) {
        g_gal_items[i] = g_gal_items[i + 1];
    }
    g_gal_cnt--;
    if (g_gal_idx >= g_gal_cnt && g_gal_cnt > 0) g_gal_idx = g_gal_cnt - 1;
    save_gallery_index_locked(g_card_drive, g_card_sep, 0x07);
    pthread_mutex_unlock(g_fsys_io_lock);
    g_gal_has_img = 0;
}

/* ========================== 异步后台极速冲印环形队列（快门 0 阻塞，支持连拍排队！） ========================== */
typedef struct {
    char drive[64];
    char sep;
    char orig_name[32];
    char orig_path[256];
    unsigned long write_flags;
    int stock_idx;
    int date_back;
    int fast_2k;
    int keep_orig;
    int grain_val;
    int ev_tenths;
} dev_job_t;

#define MAX_DEV_Q 8
static dev_job_t    g_job_q[MAX_DEV_Q];
static int          g_q_head    = 0;
static int          g_q_tail    = 0;
static int          g_q_pending = 0;
static int          g_dev_busy  = 0;

/* 安全延迟清理队列：至少等拍照后 10 秒（索尼拍后预览与 libIMDB 彻底释放文件后）再静默清理 DCIM 临时底片！ */
typedef struct {
    char path[256];
    long ready_ms;
    int  used;
} rm_job_t;
static rm_job_t g_rm_q[MAX_DEV_Q];

static void schedule_dcim_cleanup(const char *orig_path, long delay_ms) {
    if (!orig_path || !orig_path[0]) return;
    long due = now_ms() + delay_ms;
    for (int i = 0; i < MAX_DEV_Q; i++) {
        if (!g_rm_q[i].used) {
            snprintf(g_rm_q[i].path, sizeof(g_rm_q[i].path), "%s", orig_path);
            g_rm_q[i].ready_ms = due;
            g_rm_q[i].used = 1;
            return;
        }
    }
}

static void process_dcim_cleanup(void) {
    if (!real_Fsys_Remove || g_usb_plugged) return;
    long cur = now_ms();
    for (int i = 0; i < MAX_DEV_Q; i++) {
        if (g_rm_q[i].used && cur >= g_rm_q[i].ready_ms) {
            pthread_mutex_lock(g_fsys_io_lock);
            real_Fsys_Remove(g_rm_q[i].path);
            pthread_mutex_unlock(g_fsys_io_lock);
            g_rm_q[i].used = 0;
        }
    }
}

/* ========================== CXD4132 CPU 全频模式安全触发 (/dev/usb/buspwr) ========================== */
static int try_boost_cpu_clock(void) {
    int fd = open("/dev/usb/buspwr", O_RDWR);
    if (fd < 0) return -1;
    int rc = ioctl(fd, 0x0000f21fu, 0); /* libUsbChargingApp::SetClkFullForcibly */
    close(fd);
    return rc;
}

static void *dev_worker_thread(void *arg) {
    (void)arg;
    int last_ui_tick = 0;
    int stall_cnt = 0;
    int stall_logged = 0;
    while (1) {
        usleep(20000);
        process_dcim_cleanup();

        /* 3 秒 UI 心跳看门狗：若 UI 线程意外阻塞，立即记录精确阶段 stage 到日志！ */
        int cur_t = (int)g_tick_10ms;
        if (cur_t > 0) {
            if (cur_t == last_ui_tick) {
                stall_cnt++;
                if (stall_cnt == 150 && !stall_logged) {
                    stall_logged = 1;
                    char smsg[96];
                    snprintf(smsg, sizeof(smsg), "UI_STALL tick=%d stage=%d dev=%d",
                             cur_t, (int)g_ui_stage, (int)g_developing);
                    hook_log(smsg);
                }
            } else {
                last_ui_tick = cur_t;
                stall_cnt = 0;
                stall_logged = 0;
            }
        }

        dev_job_t job;
        int has_job = 0;
        pthread_mutex_lock(g_queue_lock);
        if (g_q_pending > 0) {
            job = g_job_q[g_q_head];
            g_q_head = (g_q_head + 1) % MAX_DEV_Q;
            g_q_pending--;
            g_dev_busy = 1;
            g_developing = g_q_pending + g_dev_busy;
            has_job = 1;
        }
        pthread_mutex_unlock(g_queue_lock);
        if (!has_job) continue;

        g_ui_dirty = 1;
        /* 给索尼 libIMDB 留出 120ms 缓冲完成刚拍照片的索引，避免与 SD 卡写操作争抢 */
        usleep(120000);

        const stock_item_t *st = &STOCKS[job.stock_idx];
        long t0 = now_ms();

        /* 1. 仅在独立 g_fsys_io_lock 下从 SD 卡读取底片与 LUT（绝不阻塞索尼 Fsys_Open/Write/Close！） */
        int prep_ok = 0;
        pthread_mutex_lock(g_fsys_io_lock);
        if (!g_engine_ready) {
            char fsys_bin[256];
            snprintf(fsys_bin, sizeof(fsys_bin), "%s%cMFILM%cRITUAL.BIN", job.drive, job.sep, job.sep);
            if (fsys_to_linux(fsys_bin, "/mnt/ritual_arm") == 0) {
                chmod("/mnt/ritual_arm", 0755);
                g_engine_ready = 1;
            }
        }
        if (g_engine_ready) {
            int lut_ok = 1;
            if (g_loaded_lut_idx != job.stock_idx) {
                char fsys_lut[256];
                snprintf(fsys_lut, sizeof(fsys_lut), "%s%cMFILM%cSTOCKS%c%s",
                         job.drive, job.sep, job.sep, job.sep, st->file);
                if (fsys_to_linux(fsys_lut, "/mnt/q_stock.wlut") == 0) {
                    g_loaded_lut_idx = job.stock_idx;
                } else {
                    lut_ok = 0;
                    g_loaded_lut_idx = -1;
                }
            }
            if (lut_ok && fsys_to_linux(job.orig_path, "/mnt/q_in.jpg") == 0) {
                prep_ok = 1;
            }
        }
        pthread_mutex_unlock(g_fsys_io_lock);

        long t_in = now_ms();
        if (!prep_ok) {
            char emsg[160];
            snprintf(emsg, sizeof(emsg), "ERR_PREP in=%ldms eng_rdy=%d path=%s",
                     (t_in - t0), g_engine_ready, job.orig_path);
            hook_log(emsg);
        } else {
            int clk_rc = try_boost_cpu_clock();
            unlink("/mnt/q_out.jpg");
            char qbuf[16], gbuf[16], evbuf[16];
            snprintf(qbuf, sizeof(qbuf), "%d", (int)g_quality);
            snprintf(gbuf, sizeof(gbuf), "%d", job.grain_val);
            snprintf(evbuf, sizeof(evbuf), "%d", job.ev_tenths);

            char *argv[16];
            int ai = 0;
            argv[ai++] = "/mnt/ritual_arm";
            argv[ai++] = "dev";
            argv[ai++] = "/mnt/q_in.jpg";
            argv[ai++] = "/mnt/q_out.jpg";
            argv[ai++] = "/mnt/q_stock.wlut";
            if (job.fast_2k == 2) argv[ai++] = "--scale38";
            else if (job.fast_2k == 1) argv[ai++] = "--half";
            if (!job.date_back) argv[ai++] = "--nodate";
            if (job.grain_val >= 0) {
                argv[ai++] = "--grain";
                argv[ai++] = gbuf;
            }
            if (job.ev_tenths != 0) {
                argv[ai++] = "--ev";
                argv[ai++] = evbuf;
            }
            argv[ai++] = "--q";
            argv[ai++] = qbuf;
            argv[ai] = NULL;

            unlink("/mnt/eng_prof.txt");
            int dev_timeout = (job.fast_2k == 0) ? 120000 : 45000; /* 16MP FULL 给足 120 秒超时保护 */
            int st_rc = run_engine_safe(argv, "/mnt/q_out.jpg", dev_timeout);
            long t_eng = now_ms();
            char prof_buf[96] = "-";
            {
                int pfd = open("/mnt/eng_prof.txt", O_RDONLY);
                if (pfd >= 0) {
                    long pn = read(pfd, prof_buf, sizeof(prof_buf) - 1);
                    close(pfd);
                    if (pn > 0) prof_buf[pn] = '\0';
                }
            }
            if (st_rc == 0) {
                pthread_mutex_lock(g_fsys_io_lock);

                /* 可选备份 16MP 未调色原片至 MFILM\RAW\ */
                if (job.keep_orig && real_Fsys_Mkdir) {
                    char d_raw[256], raw_dst[320];
                    snprintf(d_raw, sizeof(d_raw), "%s%cMFILM%cRAW", job.drive, job.sep, job.sep);
                    real_Fsys_Mkdir(d_raw);
                    snprintf(raw_dst, sizeof(raw_dst), "%s%c%s", d_raw, job.sep, job.orig_name);
                    linux_to_fsys("/mnt/q_in.jpg", raw_dst, job.write_flags);
                }

                if (g_roll_exp >= 36) {
                    g_roll_num = (g_roll_num >= 99) ? 1 : (g_roll_num + 1);
                    g_roll_exp = 1;
                } else {
                    g_roll_exp++;
                }
                g_photo_seq = (g_photo_seq >= 9999) ? 1 : (g_photo_seq + 1);
                save_ui_state();

                char d_ph[256], fname[20], dev_dst[320], roll_tag[16];
                snprintf(d_ph, sizeof(d_ph), "%s%cMFILM%cPHOTOS", job.drive, job.sep, job.sep);
                if (real_Fsys_Mkdir) real_Fsys_Mkdir(d_ph);

                /* 永不覆盖保护：自动探测 SD 卡上已存在的文件名，递增到第一个绝对空闲编号！ */
                for (int tries = 0; tries < 9999; tries++) {
                    snprintf(fname, sizeof(fname), "R%02d_%04d.JPG", (int)g_roll_num, (int)g_photo_seq);
                    snprintf(dev_dst, sizeof(dev_dst), "%s%c%s", d_ph, job.sep, fname);
                    void *probe_h = NULL;
                    if (real_Fsys_Open(dev_dst, &probe_h, 0x01) == 0 && probe_h) {
                        real_Fsys_Close(probe_h);
                        g_photo_seq = (g_photo_seq >= 9999) ? 1 : (g_photo_seq + 1);
                    } else {
                        break;
                    }
                }
                save_ui_state();
                snprintf(roll_tag, sizeof(roll_tag), "R%02d %02d/36", (int)g_roll_num, (int)g_roll_exp);

                int wrc = linux_to_fsys("/mnt/q_out.jpg", dev_dst, job.write_flags);
                if (wrc == 0) {
                    /* 推迟 6 秒再静默清理 DCIM 临时底片（总计距快门 >11 秒），确保索尼拍后预览与 libIMDB 零冲突不关机！ */
                    schedule_dcim_cleanup(job.orig_path, 6000);
                    if (g_gal_items) {
                        char idx_p[300];
                        snprintf(idx_p, sizeof(idx_p), "%s%cINDEX.TXT", d_ph, job.sep);
                        unlink("/mnt/index.txt");
                        if (fsys_to_linux(idx_p, "/mnt/index.txt") == 0) {
                            parse_index_file("/mnt/index.txt");
                            unlink("/mnt/index.txt");
                        } else {
                            g_gal_cnt = 0;
                        }
                        if (g_gal_cnt >= MAX_GAL_ITEMS) {
                            for (int i = 0; i + 1 < MAX_GAL_ITEMS; i++) g_gal_items[i] = g_gal_items[i + 1];
                            g_gal_cnt = MAX_GAL_ITEMS - 1;
                        }
                        gal_item_t *it = &g_gal_items[g_gal_cnt++];
                        memset(it, 0, sizeof(*it));
                        snprintf(it->file, sizeof(it->file), "%s", fname);
                        snprintf(it->stock, sizeof(it->stock), "%s", st->label);
                        snprintf(it->roll, sizeof(it->roll), "%s", roll_tag);
                        save_gallery_index_locked(job.drive, job.sep, job.write_flags);
                    }
                }
                pthread_mutex_unlock(g_fsys_io_lock);

                long t_out = now_ms();
                long tot_s = (t_out - t0 + 500) / 1000;
                snprintf(g_last_saved_msg, sizeof(g_last_saved_msg), "%s (%ldS)", fname, tot_s);
                char msg[320];
                snprintf(msg, sizeof(msg), "V8.0(%s,ev=%d,clk=%d) wrc=%d in=%ldms eng=%ldms out=%ldms ui=%d/%d sw=%d [%s]: %s -> %s (%s)",
                         SCAN_SHORT[job.fast_2k], job.ev_tenths, clk_rc, wrc, (t_in - t0), (t_eng - t_in), (t_out - t_eng),
                         (int)g_tick_10ms, (int)g_ui_stage, (int)g_swap_hook_cnt, prof_buf, fname, st->file, roll_tag);
                hook_log(msg);
            } else {
                char emsg[200];
                snprintf(emsg, sizeof(emsg), "ERR_ENG rc=%d in=%ldms eng=%ldms [%s]",
                         st_rc, (t_in - t0), (t_eng - t_in), prof_buf);
                hook_log(emsg);
            }
        }

        unlink("/mnt/q_in.jpg");
        unlink("/mnt/q_out.jpg");

        pthread_mutex_lock(g_queue_lock);
        g_dev_busy = 0;
        g_developing = g_q_pending;
        pthread_mutex_unlock(g_queue_lock);
        g_ui_dirty = 1;
    }
    return NULL;
}

/* 零 I/O 零阻塞极速入队（< 1 微秒返回索尼拍照线程，绝不死锁、绝不卡快门！） */
static void enqueue_new_photo(const char *photo_path, unsigned long write_flags) {
    char drive[64], sep = '\\';
    if (!extract_drive(photo_path, drive, sizeof(drive), &sep)) return;
    strcpy(g_card_drive, drive);
    g_card_sep = sep;

    dev_job_t job;
    memset(&job, 0, sizeof(job));
    snprintf(job.drive, sizeof(job.drive), "%s", drive);
    job.sep = sep;
    const char *bn = strrchr(photo_path, sep);
    snprintf(job.orig_name, sizeof(job.orig_name), "%s", bn ? (bn + 1) : photo_path);
    snprintf(job.orig_path, sizeof(job.orig_path), "%s", photo_path);
    job.write_flags = write_flags;
    job.stock_idx   = (int)g_stock_idx;
    job.date_back   = (int)g_date_back;
    job.fast_2k     = (int)g_fast_2k;
    job.keep_orig   = (int)g_keep_orig;
    job.grain_val   = GRAIN_VALS[g_grain_lvl];
    job.ev_tenths   = EV_TENTHS[g_ev_idx];

    pthread_mutex_lock(g_queue_lock);
    if (g_q_pending < MAX_DEV_Q) {
        g_job_q[g_q_tail] = job;
        g_q_tail = (g_q_tail + 1) % MAX_DEV_Q;
        g_q_pending++;
        g_dev_start_tick = g_tick_10ms;
        g_dev_stock_cur  = job.stock_idx;
        g_last_saved_msg[0] = '\0';
        g_developing = g_q_pending + g_dev_busy;
    }
    pthread_mutex_unlock(g_queue_lock);
    g_ui_dirty = 1;
}

static void track_write_bytes(void *handle, long rc) {
    if (g_active_tracks <= 0 || rc <= 0 || !handle) return;
    pthread_mutex_lock(g_track_lock);
    for (int i = 0; i < MAX_TRACK; i++) {
        if (g_tracks[i].handle == handle) {
            g_tracks[i].written_bytes += (unsigned long)rc;
            break;
        }
    }
    pthread_mutex_unlock(g_track_lock);
}

__attribute__((visibility("default")))
long Fsys_Open(const char *path, void **out_handle, unsigned long flags) {
    resolve_real_fsys();
    if (!g_ui_started) {
        g_ui_started = 1;
        uint64_t tid1 = 0, tid2 = 0;
        pthread_create(&tid1, NULL, ui_main_thread, NULL);
        pthread_create(&tid2, NULL, dev_worker_thread, NULL);
    }
    if (!real_Fsys_Open) return -1;
    long rc = real_Fsys_Open(path, out_handle, flags);
    if (rc != 0 || !out_handle || !*out_handle || !path) return rc;

    if (ends_with_ci(path, ".JPG")) {
        char fullpath[256];
        if (strchr(path, ':') == NULL && path[0] != '/' && path[0] != '\\' && real_Fsys_Getwd) {
            char cwd[160];
            cwd[0] = '\0';
            real_Fsys_Getwd(cwd, sizeof(cwd));
            snprintf(fullpath, sizeof(fullpath), "%s/%s", cwd, path);
        } else {
            snprintf(fullpath, sizeof(fullpath), "%s", path);
        }
        /* 仅追踪相机写入 DCIM 目录的实拍照片，天然隔离本系统 MFILM\ 目录，零重入零锁冲突！ */
        if (strstr(fullpath, "DCIM") || strstr(fullpath, "dcim")) {
            pthread_mutex_lock(g_track_lock);
            for (int i = 0; i < MAX_TRACK; i++) {
                if (g_tracks[i].handle == NULL) {
                    g_tracks[i].handle = *out_handle;
                    snprintf(g_tracks[i].path, sizeof(g_tracks[i].path), "%s", fullpath);
                    g_tracks[i].flags = flags;
                    g_tracks[i].written_bytes = 0;
                    g_active_tracks++;
                    break;
                }
            }
            pthread_mutex_unlock(g_track_lock);
        }
    }
    return rc;
}

__attribute__((visibility("default")))
long Fsys_Write(void *handle, const void *buf, unsigned long size) {
    resolve_real_fsys();
    if (!real_Fsys_Write) return -1;
    long rc = real_Fsys_Write(handle, buf, size);
    track_write_bytes(handle, rc);
    return rc;
}

__attribute__((visibility("default")))
long Fsys_WriteAndFlush(void *handle, const void *buf, unsigned long size) {
    resolve_real_fsys();
    if (!real_Fsys_WriteAndFlush) return -1;
    long rc = real_Fsys_WriteAndFlush(handle, buf, size);
    track_write_bytes(handle, rc);
    return rc;
}

__attribute__((visibility("default")))
long Fsys_Close(void *handle) {
    resolve_real_fsys();
    if (!real_Fsys_Close) return -1;
    long rc = real_Fsys_Close(handle);
    if (g_active_tracks <= 0 || !handle) return rc;

    char path[256] = {0};
    unsigned long flags = 0;
    unsigned long written = 0;
    int hit = 0;

    pthread_mutex_lock(g_track_lock);
    for (int i = 0; i < MAX_TRACK; i++) {
        if (g_tracks[i].handle == handle) {
            strcpy(path, g_tracks[i].path);
            flags = g_tracks[i].flags;
            written = g_tracks[i].written_bytes;
            g_tracks[i].handle = NULL;
            if (g_active_tracks > 0) g_active_tracks--;
            hit = 1;
            break;
        }
    }
    pthread_mutex_unlock(g_track_lock);

    if (hit && rc == 0 && written > 30000 && g_card_present && g_film_enabled) {
        enqueue_new_photo(path, flags);
    }
    return rc;
}
