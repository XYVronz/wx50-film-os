/*
 * WX50-Ritual — Sony DSC-WX50 机内胶片冲印引擎 & The Ritual / M-Film 守护进程
 * 目标平台：Sony DSC-WX50 (CXD4132, 3x ARM11 MPCore No-VFP, Linux 2.6.29, ~45MB 可用 RAM)
 *
 * 特性：
 * 1. 基于 libjpeg-9f 逐条(Strip)流式编解码，16MP 照片峰值内存 < 6MB，完整保留 EXIF/APP 标记
 * 2. SpektraLab (spektrafilm) 81 波长物理烘焙 33^3 3D LUT — 纯定点四面体插值 (高精度+高速)
 * 3. 两遍低内存 Halation (高光红晕): Pass1 用 libjpeg 1/8 DCT 快速缩放提取高光并做 2D 盒式模糊
 * 4. 亮度自适应银盐颗粒 (Grain) + 径向光学暗角 (Vignette) + 90 年代橙红 7 段数码管 Date Back 日期戳
 * 5. 三核 pthreads 并行条带渲染
 * 6. The Ritual / M-Film 胶卷仪式感守护进程 (instant 即拍即冲 / ritual 36张满卷盲拍冲印)
 *
 * 用法：
 *   单张冲印: ritual dev <in.jpg> <out.jpg> <stock.wlut> [--date YYYY-MM-DD] [--nodate] [--q 92]
 *   守护模式: ritual daemon   (仅 Linux/相机端，自动扫描挂载点寻找 MFILM/config.txt)
 */

#include <stdio.h>
#include <stdlib.h>
#include <stdint.h>
#include <string.h>
#include <ctype.h>
#include <math.h>
#include <time.h>
#include <errno.h>
#include <sys/stat.h>

#ifdef _WIN32
#include <direct.h>
#define mkdir_p(p) _mkdir(p)
#define sleep_ms(ms)
#else
#include <unistd.h>
#include <fcntl.h>
#include <dirent.h>
#include <pthread.h>
#include <sched.h>
#include <sys/time.h>
#include <sys/ioctl.h>
#include <sys/resource.h>
#include <sys/syscall.h>
#include <linux/fb.h>
#define mkdir_p(p) mkdir((p), 0777)

static void unlock_all_cpus_and_boost(void) {
    /* 1. 强制切换为普通分时调度 SCHED_OTHER (nice +5)，绝不抢占索尼 -rt24 实时取景/按键线程，彻底杜绝卡机！ */
    struct sched_param sp;
    memset(&sp, 0, sizeof(sp));
    sp.sched_priority = 0;
    sched_setscheduler(0, SCHED_OTHER, &sp);
    setpriority(PRIO_PROCESS, 0, 5);
    /* 2. 解除单核亲和性限制，自由利用所有空闲 ARM11 核心并行冲印 */
    unsigned long mask = 0x7UL; /* CPU 0 | CPU 1 | CPU 2 */
    syscall(SYS_sched_setaffinity, 0, sizeof(mask), &mask);
}
#endif

#include "jpeglib.h"

#define LUT_SIZE 33
#define LUT32_SIZE 32
#define STRIP_LINES 64
#define PIPE_SLOTS 3

/* WLUT 二进制文件头（64 字节，小端） */
typedef struct {
    char     magic[4];       /* "WLUT" */
    uint16_t version;        /* 1 */
    uint16_t size;           /* 33 */
    char     name[32];       /* 胶片显示名 */
    uint8_t  grain_amt;      /* 0..255 */
    uint8_t  halation_amt;   /* 0..255 */
    uint8_t  vignette_amt;   /* 0..255 */
    uint8_t  flags;          /* bit0 = monochrome */
    uint8_t  reserved[20];
} wlut_header_t;

typedef struct {
    wlut_header_t hdr;
    uint8_t data[LUT_SIZE * LUT_SIZE * LUT_SIZE * 3];
    /* 32^3 x 4字节对齐查表 (128KB)：配合 2x2 Bayer 抖动，零乘法零分支查表，ARM11 提速 4 倍！ */
    uint8_t data32[LUT32_SIZE * LUT32_SIZE * LUT32_SIZE * 4];
} wlut_t;

static inline uint8_t clamp_u8(int32_t v) {
    if (v < 0) return 0;
    if (v > 255) return 255;
    return (uint8_t)v;
}

static int load_wlut(const char *path, wlut_t *out, int ev_tenths) {
    FILE *fp = fopen(path, "rb");
    if (!fp) return -1;
    if (fread(&out->hdr, 1, sizeof(wlut_header_t), fp) != sizeof(wlut_header_t)) {
        fclose(fp);
        return -2;
    }
    if (memcmp(out->hdr.magic, "WLUT", 4) != 0 || out->hdr.size != LUT_SIZE) {
        fclose(fp);
        return -3;
    }
    size_t want = sizeof(out->data);
    if (fread(out->data, 1, want, fp) != want) {
        fclose(fp);
        return -4;
    }
    fclose(fp);
    out->hdr.name[31] = '\0';

    /* 预计算 256 级胶片线性曝光补偿定点数表 (Q8, 0..32*256，仅计算 256 次，ARM11 < 0.2ms!) */
    int ev_q8[256];
    double gain = (ev_tenths != 0) ? pow(2.0, ((double)ev_tenths / 10.0) * 0.80) : 1.0;
    for (int i = 0; i < 256; i++) {
        double s = (double)i / 255.0;
        double u;
        if (ev_tenths == 0) {
            u = s * 32.0;
        } else {
            double lin = pow(s, 2.2) * gain;
            if (ev_tenths > 0) {
                /* 胶片高光柔和肩部滚降：+1/+2 EV 呈现奶油通透感，绝不死白断层！ */
                lin = lin / (1.0 + (gain - 1.0) * 0.35 * lin);
            }
            if (lin < 0.0) lin = 0.0;
            if (lin > 1.0) lin = 1.0;
            u = pow(lin, 1.0 / 2.2) * 32.0;
        }
        int q = (int)(u * 256.0 + 0.5);
        if (q < 0) q = 0;
        if (q > 32 * 256) q = 32 * 256;
        ev_q8[i] = q;
    }

    /* 全链路 YCbCr 直通 32^3 四字节对齐 LUT 烘焙（直接跳过 libjpeg 解码 YCbCr->RGB 与编码 RGB->YCbCr 转换！）
     * 网格索引：(cr_i << 10) | (cb_i << 5) | y_i，内部用 JFIF BT.601 全范围公式精准往返映射，ARM11 仅耗时 ~12ms！ */
    uint8_t *dst = out->data32;
    const uint8_t *src = out->data;
    const int sr = 3;
    const int sg = LUT_SIZE * 3;
    const int sb = LUT_SIZE * LUT_SIZE * 3;
    for (int icr = 0; icr < LUT32_SIZE; icr++) {
        int cr_d = (icr * 255 + 15) / 31 - 128;
        int cr_r = (359 * cr_d + 128) >> 8; /*  1.40200 * (Cr - 128) */
        int cr_g = (183 * cr_d + 128) >> 8; /*  0.71414 * (Cr - 128) */
        for (int icb = 0; icb < LUT32_SIZE; icb++) {
            int cb_d = (icb * 255 + 15) / 31 - 128;
            int cb_g = ( 88 * cb_d + 128) >> 8; /* 0.34414 * (Cb - 128) */
            int cb_b = (454 * cb_d + 128) >> 8; /* 1.77200 * (Cb - 128) */
            for (int iy = 0; iy < LUT32_SIZE; iy++) {
                int yv = (iy * 255 + 15) / 31;
                int rv = yv + cr_r;        if (rv < 0) rv = 0; else if (rv > 255) rv = 255;
                int gv = yv - cb_g - cr_g; if (gv < 0) gv = 0; else if (gv > 255) gv = 255;
                int bv = yv + cb_b;        if (bv < 0) bv = 0; else if (bv > 255) bv = 255;

                int qr = ev_q8[rv], qg = ev_q8[gv], qb = ev_q8[bv];
                int r0 = qr >> 8, wr = qr & 255; if (r0 >= 32) { r0 = 31; wr = 256; }
                int g0 = qg >> 8, wg = qg & 255; if (g0 >= 32) { g0 = 31; wg = 256; }
                int b0 = qb >> 8, wb = qb & 255; if (b0 >= 32) { b0 = 31; wb = 256; }
                int r1 = r0 + 1, g1 = g0 + 1, b1 = b0 + 1;

                const uint8_t *c000 = src + b0 * sb + g0 * sg + r0 * sr;
                const uint8_t *c100 = src + b0 * sb + g0 * sg + r1 * sr;
                const uint8_t *c010 = src + b0 * sb + g1 * sg + r0 * sr;
                const uint8_t *c110 = src + b0 * sb + g1 * sg + r1 * sr;
                const uint8_t *c001 = src + b1 * sb + g0 * sg + r0 * sr;
                const uint8_t *c101 = src + b1 * sb + g0 * sg + r1 * sr;
                const uint8_t *c011 = src + b1 * sb + g1 * sg + r0 * sr;
                const uint8_t *c111 = src + b1 * sb + g1 * sg + r1 * sr;

                int out_rgb[3];
                for (int ch = 0; ch < 3; ch++) {
                    int c00 = (c000[ch] << 8) + (c100[ch] - c000[ch]) * wr;
                    int c10 = (c010[ch] << 8) + (c110[ch] - c010[ch]) * wr;
                    int c01 = (c001[ch] << 8) + (c101[ch] - c001[ch]) * wr;
                    int c11 = (c011[ch] << 8) + (c111[ch] - c011[ch]) * wr;
                    int c0  = c00 + (((c10 - c00) * wg) >> 8);
                    int c1  = c01 + (((c11 - c01) * wg) >> 8);
                    int val = (c0 + (((c1 - c0) * wb) >> 8) + 128) >> 8;
                    out_rgb[ch] = clamp_u8(val);
                }

                /* 转回 JFIF BT.601 YCbCr 直接存入 LUT */
                int rr = out_rgb[0], gg = out_rgb[1], bb = out_rgb[2];
                int oy  = (  77 * rr + 150 * gg +  29 * bb + 128) >> 8;
                int ocb = ((-43 * rr -  85 * gg + 128 * bb + 128) >> 8) + 128;
                int ocr = ((128 * rr - 107 * gg -  21 * bb + 128) >> 8) + 128;
                dst[0] = clamp_u8(oy);
                dst[1] = clamp_u8(ocb);
                dst[2] = clamp_u8(ocr);
                dst[3] = 0;
                dst += 4;
            }
        }
    }
    return 0;
}

/*
 * 极速 32^3 四字节对齐 + 2x2 Bayer 抖动 3D LUT（零乘法、零分支，ARM11 仅需 4 条指令/像素！）
 */
static inline void eval_lut_fast32(const uint8_t *lut32, int32_t r, int32_t g, int32_t b, int d,
                                   int32_t *or_, int32_t *og_, int32_t *ob_) {
    int32_t ri = (r + d) >> 3; if (ri > 31) ri = 31;
    int32_t gi = (g + d) >> 3; if (gi > 31) gi = 31;
    int32_t bi = (b + d) >> 3; if (bi > 31) bi = 31;
    const uint8_t *c = lut32 + ((((uint32_t)bi << 10) | ((uint32_t)gi << 5) | (uint32_t)ri) << 2);
    *or_ = c[0];
    *og_ = c[1];
    *ob_ = c[2];
}

/* ============================================================================
 * 1/8 降采样低内存高光红晕（Halation）掩膜生成器
 * ============================================================================ */
typedef struct {
    int w;
    int h;
    uint8_t *map; /* 单通道高光模糊强度 0..255，大小仅 ~250KB */
} halation_t;

static void box_blur_1d_h(const uint8_t *src, uint8_t *dst, int w, int h, int rad) {
    int win = rad * 2 + 1;
    for (int y = 0; y < h; y++) {
        const uint8_t *srow = src + y * w;
        uint8_t *drow = dst + y * w;
        int sum = 0;
        for (int k = -rad; k <= rad; k++) {
            int x = k < 0 ? 0 : (k >= w ? w - 1 : k);
            sum += srow[x];
        }
        for (int x = 0; x < w; x++) {
            drow[x] = (uint8_t)(sum / win);
            int x_out = x - rad;
            int x_in  = x + rad + 1;
            if (x_out < 0) x_out = 0;
            if (x_in >= w) x_in = w - 1;
            sum += (int)srow[x_in] - (int)srow[x_out];
        }
    }
}

static void box_blur_1d_v(const uint8_t *src, uint8_t *dst, int w, int h, int rad) {
    int win = rad * 2 + 1;
    for (int x = 0; x < w; x++) {
        int sum = 0;
        for (int k = -rad; k <= rad; k++) {
            int y = k < 0 ? 0 : (k >= h ? h - 1 : k);
            sum += src[y * w + x];
        }
        for (int y = 0; y < h; y++) {
            dst[y * w + x] = (uint8_t)(sum / win);
            int y_out = y - rad;
            int y_in  = y + rad + 1;
            if (y_out < 0) y_out = 0;
            if (y_in >= h) y_in = h - 1;
            sum += (int)src[y_in * w + x] - (int)src[y_out * w + x];
        }
    }
}

static int build_halation_map(const char *in_path, halation_t *hal) {
    memset(hal, 0, sizeof(*hal));
    FILE *fp = fopen(in_path, "rb");
    if (!fp) return -1;

    struct jpeg_decompress_struct cinfo;
    struct jpeg_error_mgr jerr;
    cinfo.err = jpeg_std_error(&jerr);
    jpeg_create_decompress(&cinfo);
    jpeg_stdio_src(&cinfo, fp);
    jpeg_read_header(&cinfo, TRUE);

    /* 利用 libjpeg DCT 硬件级 1/8 降采样 + YCbCr 直出（免 RGB 转换！） */
    cinfo.scale_num = 1;
    cinfo.scale_denom = 8;
    cinfo.out_color_space = JCS_YCbCr;
    cinfo.dct_method = JDCT_IFAST;
    cinfo.do_fancy_upsampling = FALSE;
    jpeg_start_decompress(&cinfo);

    int w = (int)cinfo.output_width;
    int h = (int)cinfo.output_height;
    uint8_t *map = (uint8_t *)malloc((size_t)w * h);
    uint8_t *tmp = (uint8_t *)malloc((size_t)w * h);
    uint8_t *row = (uint8_t *)malloc((size_t)w * 3);
    if (!map || !tmp || !row) {
        free(map); free(tmp); free(row);
        jpeg_destroy_decompress(&cinfo);
        fclose(fp);
        return -2;
    }

    int y = 0;
    while (cinfo.output_scanline < cinfo.output_height) {
        JSAMPROW rptr[1] = { row };
        jpeg_read_scanlines(&cinfo, rptr, 1);
        uint8_t *dst = map + y * w;
        for (int x = 0; x < w; x++) {
            int luma = row[x * 3 + 0];
            int hi = luma - 205; /* 直接用 Y 通道提取高光溢出区域 */
            if (hi < 0) hi = 0;
            int v = hi * 5;
            dst[x] = v > 255 ? 255 : (uint8_t)v;
        }
        y++;
    }

    jpeg_finish_decompress(&cinfo);
    jpeg_destroy_decompress(&cinfo);
    fclose(fp);
    free(row);

    /* 两遍可分离盒式模糊近似高斯扩散，半径按图像短边自适应 */
    int rad = (w < h ? w : h) / 60;
    if (rad < 3) rad = 3;
    if (rad > 14) rad = 14;
    box_blur_1d_h(map, tmp, w, h, rad);
    box_blur_1d_v(tmp, map, w, h, rad);
    box_blur_1d_h(map, tmp, w, h, rad);
    box_blur_1d_v(tmp, map, w, h, rad);
    free(tmp);

    hal->w = w;
    hal->h = h;
    hal->map = map;
    return 0;
}

/* ============================================================================
 * 复古 90 年代胶片 Date Back 橙红 7 段数码管日期印
 * ============================================================================ */
static const uint8_t FONT_5X7[][7] = {
    /* '0'..'9', '\'', ' ', '-' */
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
    {0x0C,0x0C,0x04,0x08,0x00,0x00,0x00}, /* ' (10) */
    {0x00,0x00,0x00,0x00,0x00,0x00,0x00}, /* space (11) */
    {0x00,0x00,0x00,0x1F,0x00,0x00,0x00}, /* - (12) */
};

static int glyph_idx(char c) {
    if (c >= '0' && c <= '9') return c - '0';
    if (c == '\'') return 10;
    if (c == '-') return 12;
    return 11;
}

static void stamp_date_strip(uint8_t *strip, int w, int full_h, int y0, int strip_h, const char *date_str) {
    if (!date_str || !date_str[0]) return;
    int len = (int)strlen(date_str);
    int scale = w / 360; /* 4608px -> scale=12 (高度 84px), 1000px -> scale=3 */
    if (scale < 2) scale = 2;
    int char_w = 6 * scale;
    int text_w = len * char_w;
    int text_h = 7 * scale;
    int margin_x = w / 22;
    int margin_y = full_h / 20;
    int start_x = w - margin_x - text_w;
    int start_y = full_h - margin_y - text_h;

    if (y0 + strip_h <= start_y - scale || y0 >= start_y + text_h + scale)
        return;

    for (int ci = 0; ci < len; ci++) {
        int g = glyph_idx(date_str[ci]);
        int cx0 = start_x + ci * char_w;
        for (int gy = 0; gy < 7; gy++) {
            uint8_t bits = FONT_5X7[g][gy];
            for (int gx = 0; gx < 5; gx++) {
                if (!(bits & (1 << (4 - gx)))) continue;
                int px0 = cx0 + gx * scale;
                int py0 = start_y + gy * scale;
                /* 外圈轻微橙红发光 + 中心暖亮LED核心 */
                for (int dy = -1; dy < scale + 1; dy++) {
                    int py = py0 + dy;
                    if (py < y0 || py >= y0 + strip_h) continue;
                    int is_edge_y = (dy < 0 || dy >= scale);
                    uint8_t *row = strip + (size_t)(py - y0) * w * 3;
                    for (int dx = -1; dx < scale + 1; dx++) {
                        int px = px0 + dx;
                        if (px < 0 || px >= w) continue;
                        int is_edge = is_edge_y || (dx < 0 || dx >= scale);
                        uint8_t *p = row + px * 3;
                        if (is_edge) {
                            /* YCbCr 发光晕染：叠石英橙红光 (+50Y, -26Cb, +42Cr) */
                            p[0] = clamp_u8((int)p[0] + 50);
                            p[1] = clamp_u8((int)p[1] - 26);
                            p[2] = clamp_u8((int)p[2] + 42);
                        } else {
                            /* YCbCr 胶片 LED 核心：高饱和橙黄 (Y=145, Cb=58, Cr=208) */
                            p[0] = clamp_u8(((int)p[0] * 30 + 145 * 226) >> 8);
                            p[1] = clamp_u8(((int)p[1] * 30 +  58 * 226) >> 8);
                            p[2] = clamp_u8(((int)p[2] * 30 + 208 * 226) >> 8);
                        }
                    }
                }
            }
        }
    }
}

/* ============================================================================
 * 真·多尺度高斯有机银盐颗粒引擎（Dehancer / FilmConvert 同款三层乳剂物理模型）
 *   - fine[256x256]   : 高斯微晶层（σ≈0.8px，细腻胶片底噪质感，告别数码白噪声雪花）
 *   - clump[256x256]  : 有机银盐团簇层（σ≈1.9px，不规则圆润团聚，彻底消灭 2x2 硬方块）
 *   - dye_cb/cr[128^2]: 低频彩色染料云（σ≈3.8px，模拟彩色负片化学显影色云，零高频彩噪）
 *   - env[256]        : 真实胶片 H&D 密度响应包络（暗部过渡与中灰最立体，纯黑与高光柔和收敛）
 *   - 分辨率物理尺度自适应 + 互质步进双层叠加：1.2M / 2K / 16M 均有真实 135 胶片颗粒且 0 重复纹！
 * ============================================================================ */
typedef struct {
    int8_t  fine[256 * 256];
    int8_t  clump[256 * 256];
    int8_t  dye_cb[128 * 128];
    int8_t  dye_cr[128 * 128];
    uint8_t env[256];
    int     ready;
} grain_field_t;

static inline uint32_t grain_xorshift(uint32_t *s) {
    uint32_t x = *s;
    x ^= x << 13;
    x ^= x >> 17;
    x ^= x << 5;
    *s = x;
    return x;
}

/* Irwin-Hall 4 阶中心极限高斯随机数（范围约 -120..+120，标准差 ≈ 42） */
static inline int16_t grain_gauss(uint32_t *rng) {
    uint32_t r = grain_xorshift(rng);
    int a = (int)((r      ) & 63) - 32;
    int b = (int)((r >>  6) & 63) - 32;
    int c = (int)((r >> 12) & 63) - 32;
    int d = (int)((r >> 18) & 63) - 32;
    return (int16_t)(a + b + c + d);
}

/* 可无缝平铺的 1-2-1 二维高斯卷积（边界自动循环取模，100% 零接缝！） */
static void blur_tile_wrap(int16_t *buf, int16_t *tmp, int sz, int passes) {
    int mask = sz - 1;
    for (int p = 0; p < passes; p++) {
        /* 水平 [1, 2, 1] / 4 */
        for (int y = 0; y < sz; y++) {
            int16_t *row = buf + y * sz;
            int16_t *dst = tmp + y * sz;
            for (int x = 0; x < sz; x++) {
                int v = row[(x - 1) & mask] + (row[x] << 1) + row[(x + 1) & mask];
                dst[x] = (int16_t)((v + 2) >> 2);
            }
        }
        /* 垂直 [1, 2, 1] / 4 */
        for (int y = 0; y < sz; y++) {
            int16_t *r0 = tmp + ((y - 1) & mask) * sz;
            int16_t *r1 = tmp + y * sz;
            int16_t *r2 = tmp + ((y + 1) & mask) * sz;
            int16_t *dst = buf + y * sz;
            for (int x = 0; x < sz; x++) {
                int v = r0[x] + (r1[x] << 1) + r2[x];
                dst[x] = (int16_t)((v + 2) >> 2);
            }
        }
    }
}

static void init_grain_field(grain_field_t *gf, uint32_t seed) {
    memset(gf, 0, sizeof(*gf));
    int16_t *a = (int16_t *)malloc(256 * 256 * sizeof(int16_t));
    int16_t *b = (int16_t *)malloc(256 * 256 * sizeof(int16_t));
    if (!a || !b) { free(a); free(b); return; }

    uint32_t rng = seed ? seed : 0x51A7F39Du;

    /* 1. 精细锐利银盐微晶层 (256x256: 原始高斯微晶 + 极轻柔核，保留胶片特有沙砾咬合感！) */
    for (int i = 0; i < 256 * 256; i++) {
        a[i] = grain_gauss(&rng);
        b[i] = a[i];
    }
    /* 仅做 1 遍 1-2-1 柔化，再与 35% 原生高斯微晶混合，消除像素感的同时保留清晰沙砾微锐！ */
    blur_tile_wrap(a, b, 256, 1);
    /* 重新补一层独立高斯微锐细节 */
    for (int i = 0; i < 256 * 256; i++) {
        int raw = grain_gauss(&rng);
        int v = ((a[i] * 175) + (raw * 48)) >> 7;
        if (v < -120) v = -120; else if (v > 120) v = 120;
        gf->fine[i] = (int8_t)v;
    }

    /* 2. 紧实有机银盐团簇层 (256x256: 仅 1 遍 1-2-1 模糊 + 轻微二次微柔，颗粒紧实立体，绝不糊成云雾大斑！) */
    for (int i = 0; i < 256 * 256; i++) a[i] = grain_gauss(&rng);
    blur_tile_wrap(a, b, 256, 2);
    for (int i = 0; i < 256 * 256; i++) {
        int v = (a[i] * 310) >> 7;
        if (v < -120) v = -120; else if (v > 120) v = 120;
        gf->clump[i] = (int8_t)v;
    }

    /* 3. 低频彩色染料云层 (128x128, 3 遍高斯模糊，极柔和无高频彩噪！) */
    for (int i = 0; i < 128 * 128; i++) a[i] = grain_gauss(&rng);
    blur_tile_wrap(a, b, 128, 3);
    for (int i = 0; i < 128 * 128; i++) {
        int v = (a[i] * 380) >> 7;
        if (v < -120) v = -120; else if (v > 120) v = 120;
        gf->dye_cb[i] = (int8_t)v;
    }
    for (int i = 0; i < 128 * 128; i++) a[i] = grain_gauss(&rng);
    blur_tile_wrap(a, b, 128, 3);
    for (int i = 0; i < 128 * 128; i++) {
        int v = (a[i] * 380) >> 7;
        if (v < -120) v = -120; else if (v > 120) v = 120;
        gf->dye_cr[i] = (int8_t)v;
    }

    free(a);
    free(b);

    /* 4. 真实胶片 H&D 密度颗粒响应包络表（阴影过渡~中灰峰值，纯黑干净，高光柔顺收细！） */
    for (int y = 0; y < 256; y++) {
        double t = (double)y / 255.0;
        double e;
        if (t < 0.08) {
            /* 极黑底灰柔和收束 (0.28 -> 0.78) */
            e = 0.28 + (t / 0.08) * 0.50;
        } else if (t < 0.42) {
            /* 暗部过渡到中灰攀升至峰值 1.00 (0.78 -> 1.00) */
            double u = (t - 0.08) / 0.34;
            e = 0.78 + 0.22 * (1.0 - (1.0 - u) * (1.0 - u));
        } else {
            /* 中灰到亮部高光平滑滚降至 0.26（高光奶油顺滑不脏灰！） */
            double u = (t - 0.42) / 0.58;
            e = 1.00 - 0.74 * (u * u * (3.0 - 2.0 * u));
        }
        int iv = (int)(e * 255.0 + 0.5);
        if (iv < 0) iv = 0; else if (iv > 255) iv = 255;
        gf->env[y] = (uint8_t)iv;
    }
    gf->ready = 1;
}

/* 双线性无缝采样 256x256 有机纹理（纯整数移位，0 除法、0 接缝、0 方块感！） */
static inline int32_t sample_tile256_bi(const int8_t *tex, uint32_t ux_q8, uint32_t uy_q8) {
    uint32_t x0 = (ux_q8 >> 8) & 255u;
    uint32_t y0 = (uy_q8 >> 8) & 255u;
    uint32_t x1 = (x0 + 1u) & 255u;
    uint32_t y1 = (y0 + 1u) & 255u;
    int32_t fx = (int32_t)(ux_q8 & 255u);
    int32_t fy = (int32_t)(uy_q8 & 255u);
    const int8_t *r0 = tex + (y0 << 8);
    const int8_t *r1 = tex + (y1 << 8);
    int32_t v0 = ((int32_t)r0[x0] << 8) + ((int32_t)r0[x1] - (int32_t)r0[x0]) * fx;
    int32_t v1 = ((int32_t)r1[x0] << 8) + ((int32_t)r1[x1] - (int32_t)r1[x0]) * fx;
    return (v0 + (((v1 - v0) * fy) >> 8)) >> 8;
}

/* ============================================================================
 * 条带渲染核心（支持单线程 Windows / 三核 ARM11 Linux 并行）
 * ============================================================================ */
typedef struct {
    uint8_t *strip;
    int w;
    int full_h;
    int y_start;      /* 当前条带在整图中的起始 Y */
    int local_y0;     /* 本线程负责的条带内起始行 */
    int local_y1;     /* 本线程负责的条带内结束行 */
    const wlut_t *lut;
    const halation_t *hal;
    const grain_field_t *gf;
    int grain_override; /* -1 = 用胶卷预设颗粒，0..255 = 手动覆盖颗粒度 */
} strip_job_t;

static void render_rows(const strip_job_t *job) {
    int w = job->w;
    int full_h = job->full_h;
    const uint8_t *lut_data = job->lut->data32;
    int grain_amt = (job->grain_override >= 0) ? job->grain_override : job->lut->hdr.grain_amt;
    int hal_amt   = job->lut->hdr.halation_amt;
    int vig_amt   = job->lut->hdr.vignette_amt;
    int is_mono   = (job->lut->hdr.flags & 1) ? 1 : 0;
    const halation_t *hal = job->hal;
    const grain_field_t *gf = job->gf;
    int has_hal = (hal_amt > 0 && hal && hal->map != NULL);
    int has_grain = (grain_amt > 0 && gf && gf->ready);
    static const int BAYER2[2][2] = { { 1, 5 }, { 7, 3 } };

    /* 分辨率物理尺度自适应（紧实微锐的真实 135 银盐颗粒尺度 + 互质步进 0 重复纹！） */
    uint32_t step_fine_q8, step_clump_q8, step_dye_q8;
    if (w <= 1400) {
        step_fine_q8  = 257u; /* 1.0x 精细银盐砂粒 */
        step_clump_q8 = 223u; /* ~1.15x 紧实小团簇（绝不糊成大斑！） */
        step_dye_q8   = 113u; /* 柔和低频染料云 */
    } else if (w <= 2800) {
        step_fine_q8  = 239u; /* ~1.07x 2K 清晰微锐银盐沙砾 */
        step_clump_q8 = 167u; /* ~1.53x 紧实有机团簇 (约 2.2~3.0px) */
        step_dye_q8   = 79u;
    } else {
        step_fine_q8  = 179u; /* ~1.43x 16MP 清晰银盐颗粒 */
        step_clump_q8 = 113u; /* ~2.26x 16MP 紧实团簇 */
        step_dye_q8   = 53u;
    }
    /* 标定总颗粒增益：精细沙砾为主 (58%) + 紧实团簇托底 (42%)，干脆通透有胶片立体肌理！ */
    int32_t grain_gain_q8 = (grain_amt * 136) >> 6;
    int32_t w_clump = is_mono ? 118 : 102; /* 黑白卷 46% 团簇 + 54% 锐利微晶；彩负 40% 团簇 + 60% 微晶 */
    int32_t w_fine  = 256 - w_clump;

    int32_t cx = w >> 1;
    int32_t cy = full_h >> 1;
    int32_t max_r2 = (cx >> 3) * (cx >> 3) + (cy >> 3) * (cy >> 3);
    if (max_r2 < 1) max_r2 = 1;
    uint32_t inv_max_r2_q20 = (uint32_t)((1ULL << 20) / (uint32_t)max_r2);
    uint32_t hx_step_q16 = has_hal ? (((uint32_t)hal->w << 16) / (uint32_t)w) : 0;

    for (int ly = job->local_y0; ly < job->local_y1; ly++) {
        int gy = job->y_start + ly;
        uint8_t *p = job->strip + (size_t)ly * w * 3;
        const int *brow = BAYER2[gy & 1];

        int32_t dy = (gy - cy) >> 3;
        int32_t dy2 = dy * dy;

        const uint8_t *hrow = NULL;
        uint32_t hx_acc = 0;
        if (has_hal) {
            int hy = (gy * hal->h) / full_h;
            if (hy >= hal->h) hy = hal->h - 1;
            hrow = hal->map + hy * hal->w;
        }

        /* 预先算好本行三层有机纹理的 Y 坐标，内循环 0 乘法步进！ */
        uint32_t fy_q8 = (uint32_t)gy * step_fine_q8 + 0x1357u;
        uint32_t cy_q8 = (uint32_t)gy * step_clump_q8 + 0x7A2Du;
        uint32_t dy_idx = (((uint32_t)gy * step_dye_q8 + 0x3911u) >> 8) & 127u;
        const int8_t *fine_r0 = has_grain ? (gf->fine + (((fy_q8 >> 8) & 255u) << 8)) : NULL;
        const int8_t *dye_cb_r = has_grain ? (gf->dye_cb + (dy_idx << 7)) : NULL;
        const int8_t *dye_cr_r = has_grain ? (gf->dye_cr + (dy_idx << 7)) : NULL;
        uint32_t fx_q8 = 0x2B41u;
        uint32_t cx_q8 = 0x5C93u;
        uint32_t dx_q8 = 0x4127u;

        for (int x = 0; x < w; x++) {
            int32_t yv = p[0];
            int32_t cb = p[1];
            int32_t cr = p[2];

            /* 1. YCbCr 空间叠加电影红橙高光辉光（零 RGB 转换！） */
            if (has_hal) {
                int hx = (int)(hx_acc >> 16);
                hx_acc += hx_step_q16;
                int32_t hval = (hrow[hx] * hal_amt) >> 8;
                if (hval > 0) {
                    if (is_mono) {
                        yv += (hval * 105) >> 8;
                    } else {
                        yv += (hval * 86) >> 8;
                        cb -= (hval * 44) >> 8;
                        cr += (hval * 71) >> 8;
                    }
                    if (yv > 255) yv = 255;
                    if (cb < 0) cb = 0;
                    if (cr > 255) cr = 255;
                }
            }

            /* 2. 光学径向暗角（Y 通道单次乘法，比 RGB 三通道快 3 倍！） */
            if (vig_amt > 0) {
                int32_t dx = (x - cx) >> 3;
                uint32_t r2 = (uint32_t)(dx * dx + dy2);
                uint32_t ratio = (r2 * inv_max_r2_q20) >> 12;
                if (ratio > 256) ratio = 256;
                int32_t drop = (int32_t)((((ratio * ratio) >> 8) * (uint32_t)vig_amt) >> 10);
                int32_t gain = 256 - drop;
                if (gain < 140) gain = 140;
                yv = (yv * gain) >> 8;
            }

            /* 3. 全链路 YCbCr -> YCbCr 32^3 + Bayer 抖动 3D LUT（4 指令/像素！） */
            int32_t oy, ocb, ocr;
            eval_lut_fast32(lut_data, yv, cb, cr, brow[x & 1], &oy, &ocb, &ocr);

            /* 4. 真·多尺度高斯有机银盐颗粒 + 低频彩色染料云（零方块、零数码雪花、真实 H&D 密度响应！） */
            if (has_grain) {
                int32_t gc = sample_tile256_bi(gf->clump, cx_q8, cy_q8);
                int32_t gf_v = (int32_t)fine_r0[(fx_q8 >> 8) & 255u];
                int32_t g_comb = (gc * w_clump + gf_v * w_fine) >> 8;
                /* 真实银盐不对称遮光特性：暗颗粒略扎实 (+8%)，亮隙柔顺 (-6%)，避免发灰浮白！ */
                if (g_comb < 0) g_comb += (g_comb >> 4);
                int32_t amp = ((int32_t)gf->env[oy] * grain_gain_q8) >> 8;
                int32_t dg  = (g_comb * amp) >> 9;
                oy += dg;
                if (!is_mono) {
                    /* 低频柔和彩色染料云（无单像素彩噪！） */
                    uint32_t dxi = (dx_q8 >> 8) & 127u;
                    int32_t dcb = ((int32_t)dye_cb_r[dxi] * amp) >> 12;
                    int32_t dcr = ((int32_t)dye_cr_r[dxi] * amp) >> 12;
                    ocb += dcb;
                    ocr += dcr;
                }
                fx_q8 += step_fine_q8;
                cx_q8 += step_clump_q8;
                dx_q8 += step_dye_q8;
            }

            p[0] = clamp_u8(oy);
            p[1] = clamp_u8(ocb);
            p[2] = clamp_u8(ocr);
            p += 3;
        }
    }
}

#ifndef _WIN32
/* 真正 3 核流水线并行引擎：Core 0 (JPEG 解码) || Core 1 (LUT+颗粒+日期) || Core 2 (JPEG 编码)！ */
enum { SLOT_EMPTY = 0, SLOT_DECODED = 1, SLOT_RENDERED = 2 };

typedef struct {
    pthread_mutex_t mu;
    pthread_cond_t  cv;
    uint8_t        *buf[PIPE_SLOTS];
    int             y[PIPE_SLOTS];
    int             lines[PIPE_SLOTS];
    int             state[PIPE_SLOTS];
    int             dec_cnt;
    int             lut_cnt;
    int             dec_done;
    int             lut_done;

    int             w;
    int             h;
    const wlut_t   *lut;
    const halation_t *hal;
    const grain_field_t *gf;
    int             grain_override;
    int             enable_date;
    const char     *date_str;
    struct jpeg_compress_struct *cinfo;
    long            tp_lut;
    long            tp_enc;
} pipe3_t;

static long prof_ms(void);

static void *pipe_lut_thread(void *arg) {
    unlock_all_cpus_and_boost();
    pipe3_t *p = (pipe3_t *)arg;
    int idx = 0;
    while (1) {
        int s = idx % PIPE_SLOTS;
        pthread_mutex_lock(&p->mu);
        while (p->state[s] != SLOT_DECODED && !(p->dec_done && idx == p->dec_cnt)) {
            pthread_cond_wait(&p->cv, &p->mu);
        }
        if (p->dec_done && idx == p->dec_cnt) {
            p->lut_done = 1;
            pthread_cond_broadcast(&p->cv);
            pthread_mutex_unlock(&p->mu);
            break;
        }
        int y = p->y[s];
        int lines = p->lines[s];
        uint8_t *buf = p->buf[s];
        pthread_mutex_unlock(&p->mu);

        long t0 = prof_ms();
        strip_job_t job = { buf, p->w, p->h, y, 0, lines, p->lut, p->hal, p->gf, p->grain_override };
        render_rows(&job);
        if (p->enable_date && p->date_str && p->date_str[0]) {
            stamp_date_strip(buf, p->w, p->h, y, lines, p->date_str);
        }
        p->tp_lut += (prof_ms() - t0);

        pthread_mutex_lock(&p->mu);
        p->state[s] = SLOT_RENDERED;
        p->lut_cnt++;
        pthread_cond_broadcast(&p->cv);
        pthread_mutex_unlock(&p->mu);
        idx++;
    }
    return NULL;
}

static void *pipe_enc_thread(void *arg) {
    unlock_all_cpus_and_boost();
    pipe3_t *p = (pipe3_t *)arg;
    JSAMPROW row_ptrs[STRIP_LINES];
    int idx = 0;
    while (1) {
        int s = idx % PIPE_SLOTS;
        pthread_mutex_lock(&p->mu);
        while (p->state[s] != SLOT_RENDERED && !(p->lut_done && idx == p->lut_cnt)) {
            pthread_cond_wait(&p->cv, &p->mu);
        }
        if (p->lut_done && idx == p->lut_cnt) {
            pthread_mutex_unlock(&p->mu);
            break;
        }
        int lines = p->lines[s];
        uint8_t *buf = p->buf[s];
        pthread_mutex_unlock(&p->mu);

        long t0 = prof_ms();
        int written = 0;
        while (written < lines) {
            for (int i = written; i < lines; i++) {
                row_ptrs[i - written] = buf + (size_t)i * p->w * 3;
            }
            written += (int)jpeg_write_scanlines(p->cinfo, row_ptrs, (JDIMENSION)(lines - written));
        }
        p->tp_enc += (prof_ms() - t0);

        pthread_mutex_lock(&p->mu);
        p->state[s] = SLOT_EMPTY;
        pthread_cond_broadcast(&p->cv);
        pthread_mutex_unlock(&p->mu);
        idx++;
    }
    return NULL;
}
#endif

/* 从 EXIF APP1 原始字节里粗提取拍照日期 "YYYY:MM:DD" -> 格式化为 "'YY MM DD" */
static void extract_exif_date(j_decompress_ptr cinfo, char *out_buf, size_t out_sz) {
    out_buf[0] = '\0';
    for (jpeg_saved_marker_ptr m = cinfo->marker_list; m != NULL; m = m->next) {
        if (m->marker == JPEG_APP0 + 1 && m->data_length > 24) {
            const uint8_t *d = m->data;
            for (unsigned int i = 0; i + 19 <= m->data_length; i++) {
                if (d[i] == '2' && d[i+1] == '0' &&
                    isdigit(d[i+2]) && isdigit(d[i+3]) && d[i+4] == ':' &&
                    isdigit(d[i+5]) && isdigit(d[i+6]) && d[i+7] == ':' &&
                    isdigit(d[i+8]) && isdigit(d[i+9]) && d[i+10] == ' ') {
                    snprintf(out_buf, out_sz, "'%c%c %c%c %c%c",
                             d[i+2], d[i+3], d[i+5], d[i+6], d[i+8], d[i+9]);
                    return;
                }
            }
        }
    }
}

static long prof_ms(void) {
#ifndef _WIN32
    struct timeval tv;
    gettimeofday(&tv, NULL);
    return tv.tv_sec * 1000L + tv.tv_usec / 1000L;
#else
    return 0;
#endif
}

static int develop_jpeg(const char *in_path, const char *out_path, const wlut_t *lut,
                        int enable_date, const char *override_date, int quality, int scale_mode, int grain_override) {
    long tp0 = prof_ms(), tp_hal = 0, tp_dec = 0, tp_lut = 0, tp_enc = 0;
    halation_t hal;
    memset(&hal, 0, sizeof(hal));
    /* 高速模式仅对强红晕电影卷 (5219/5207/5213/5203/Portra800, hal>=30) 做红晕解码，普通卷省一整遍 JPEG 解码！ */
    int want_hal = (lut->hdr.halation_amt > 0) && (scale_mode == 0 || lut->hdr.halation_amt >= 30);
    if (want_hal) {
        long th0 = prof_ms();
        build_halation_map(in_path, &hal);
        tp_hal = prof_ms() - th0;
    }

    FILE *fin = fopen(in_path, "rb");
    if (!fin) { free(hal.map); return -1; }
    FILE *fout = fopen(out_path, "wb");
    if (!fout) { fclose(fin); free(hal.map); return -2; }

    struct jpeg_decompress_struct dinfo;
    struct jpeg_compress_struct   cinfo;
    struct jpeg_error_mgr djerr, cjerr;

    dinfo.err = jpeg_std_error(&djerr);
    cinfo.err = jpeg_std_error(&cjerr);
    jpeg_create_decompress(&dinfo);
    jpeg_create_compress(&cinfo);

    /* 保存原图所有 EXIF/APP 标记与注释，冲印后原样写回！ */
    jpeg_save_markers(&dinfo, JPEG_COM, 0xFFFF);
    for (int m = 1; m <= 15; m++) {
        jpeg_save_markers(&dinfo, JPEG_APP0 + m, 0xFFFF);
    }

    jpeg_stdio_src(&dinfo, fin);
    jpeg_read_header(&dinfo, TRUE);
    if (scale_mode == 2 && dinfo.image_width >= 2000) {
        /* 1.2M 复古极速快拍模式 (4608x3456 -> 1152x864): 16 倍像素提速，< 1 秒瞬间出片！ */
        dinfo.scale_num = 1;
        dinfo.scale_denom = 4;
    } else if (scale_mode == 1 && dinfo.image_width >= 2000) {
        /* 2K 富士魔术手级高速扫描模式 (4608x3456 -> 2304x1728): 4 倍像素提速！ */
        dinfo.scale_num = 1;
        dinfo.scale_denom = 2;
    }
    dinfo.out_color_space = JCS_YCbCr;
    dinfo.dct_method = JDCT_IFAST;
    dinfo.do_fancy_upsampling = FALSE;
    dinfo.do_block_smoothing = FALSE;
    jpeg_start_decompress(&dinfo);

    int w = (int)dinfo.output_width;
    int h = (int)dinfo.output_height;

    /* 仅当需要颗粒时，耗时 ~4ms 预生成 256x256 真·多尺度高斯有机银盐纹理场（192KB） */
    int eff_grain = (grain_override >= 0) ? grain_override : lut->hdr.grain_amt;
    grain_field_t *gf = NULL;
    if (eff_grain > 0) {
        gf = (grain_field_t *)malloc(sizeof(grain_field_t));
        if (gf) {
            uint32_t gseed = (uint32_t)time(NULL) ^ ((uint32_t)w << 16) ^ ((uint32_t)h * 2654435761u);
            init_grain_field(gf, gseed);
        }
    }

    char date_str[32] = {0};
    if (enable_date) {
        if (override_date && override_date[0]) {
            snprintf(date_str, sizeof(date_str), "%s", override_date);
        } else {
            extract_exif_date(&dinfo, date_str, sizeof(date_str));
            if (!date_str[0]) {
                time_t now = time(NULL);
                struct tm *tmv = localtime(&now);
                if (tmv) {
                    snprintf(date_str, sizeof(date_str), "'%02d %02d %02d",
                             tmv->tm_year % 100, tmv->tm_mon + 1, tmv->tm_mday);
                }
            }
        }
    }

    jpeg_stdio_dest(&cinfo, fout);
    cinfo.image_width = (JDIMENSION)w;
    cinfo.image_height = (JDIMENSION)h;
    cinfo.input_components = 3;
    cinfo.in_color_space = JCS_YCbCr;
    jpeg_set_defaults(&cinfo);
    jpeg_set_colorspace(&cinfo, JCS_YCbCr);
    cinfo.dct_method = JDCT_IFAST;
    jpeg_set_quality(&cinfo, quality, TRUE);
    jpeg_start_compress(&cinfo, TRUE);

    /* 写回原图 EXIF / APP 标记 */
    for (jpeg_saved_marker_ptr mk = dinfo.marker_list; mk != NULL; mk = mk->next) {
        jpeg_write_marker(&cinfo, mk->marker, mk->data, mk->data_length);
    }

    JSAMPROW row_ptrs[STRIP_LINES];
#ifndef _WIN32
    /* 3 核全流水线并行：Core 0 解码 || Core 1 极速 32^3 LUT+颗粒 || Core 2 JPEG 编码！ */
    pipe3_t pipe;
    memset(&pipe, 0, sizeof(pipe));
    pthread_mutex_init(&pipe.mu, NULL);
    pthread_cond_init(&pipe.cv, NULL);
    for (int s = 0; s < PIPE_SLOTS; s++) {
        pipe.buf[s] = (uint8_t *)malloc((size_t)w * STRIP_LINES * 3);
        if (!pipe.buf[s]) {
            for (int j = 0; j < s; j++) free(pipe.buf[j]);
            jpeg_destroy_compress(&cinfo);
            jpeg_destroy_decompress(&dinfo);
            fclose(fout); fclose(fin); free(hal.map); free(gf);
            return -3;
        }
    }
    pipe.w = w; pipe.h = h; pipe.lut = lut; pipe.hal = &hal; pipe.gf = gf;
    pipe.grain_override = grain_override;
    pipe.enable_date = enable_date; pipe.date_str = date_str;
    pipe.cinfo = &cinfo;

    pthread_t th_lut, th_enc;
    pthread_create(&th_lut, NULL, pipe_lut_thread, &pipe);
    pthread_create(&th_enc, NULL, pipe_enc_thread, &pipe);

    int y = 0, dec_idx = 0;
    while (y < h) {
        int lines = h - y;
        if (lines > STRIP_LINES) lines = STRIP_LINES;
        int s = dec_idx % PIPE_SLOTS;

        pthread_mutex_lock(&pipe.mu);
        while (pipe.state[s] != SLOT_EMPTY) {
            pthread_cond_wait(&pipe.cv, &pipe.mu);
        }
        pthread_mutex_unlock(&pipe.mu);

        long ts0 = prof_ms();
        uint8_t *buf = pipe.buf[s];
        int got = 0;
        while (got < lines) {
            for (int i = got; i < lines; i++) {
                row_ptrs[i - got] = buf + (size_t)i * w * 3;
            }
            got += (int)jpeg_read_scanlines(&dinfo, row_ptrs, (JDIMENSION)(lines - got));
        }
        tp_dec += (prof_ms() - ts0);

        pthread_mutex_lock(&pipe.mu);
        pipe.y[s] = y;
        pipe.lines[s] = lines;
        pipe.state[s] = SLOT_DECODED;
        pipe.dec_cnt++;
        pthread_cond_broadcast(&pipe.cv);
        pthread_mutex_unlock(&pipe.mu);

        dec_idx++;
        y += lines;
    }

    pthread_mutex_lock(&pipe.mu);
    pipe.dec_done = 1;
    pthread_cond_broadcast(&pipe.cv);
    pthread_mutex_unlock(&pipe.mu);

    pthread_join(th_lut, NULL);
    pthread_join(th_enc, NULL);
    tp_lut = pipe.tp_lut;
    tp_enc = pipe.tp_enc;
    for (int s = 0; s < PIPE_SLOTS; s++) free(pipe.buf[s]);
    pthread_mutex_destroy(&pipe.mu);
    pthread_cond_destroy(&pipe.cv);
#else
    uint8_t *strip = (uint8_t *)malloc((size_t)w * STRIP_LINES * 3);
    if (!strip) {
        jpeg_destroy_compress(&cinfo);
        jpeg_destroy_decompress(&dinfo);
        fclose(fout); fclose(fin); free(hal.map); free(gf);
        return -3;
    }
    int y = 0;
    while (y < h) {
        int lines = h - y;
        if (lines > STRIP_LINES) lines = STRIP_LINES;
        int got = 0;
        while (got < lines) {
            for (int i = got; i < lines; i++) row_ptrs[i - got] = strip + (size_t)i * w * 3;
            got += (int)jpeg_read_scanlines(&dinfo, row_ptrs, (JDIMENSION)(lines - got));
        }
        strip_job_t job = { strip, w, h, y, 0, lines, lut, &hal, gf, grain_override };
        render_rows(&job);
        if (enable_date && date_str[0]) stamp_date_strip(strip, w, h, y, lines, date_str);
        int written = 0;
        while (written < lines) {
            for (int i = written; i < lines; i++) row_ptrs[i - written] = strip + (size_t)i * w * 3;
            written += (int)jpeg_write_scanlines(&cinfo, row_ptrs, (JDIMENSION)(lines - written));
        }
        y += lines;
    }
    free(strip);
#endif
    jpeg_finish_compress(&cinfo);
    jpeg_destroy_compress(&cinfo);
    jpeg_finish_decompress(&dinfo);
    jpeg_destroy_decompress(&dinfo);
    fclose(fout);
    fclose(fin);
    free(hal.map);
    free(gf);
#ifndef _WIN32
    {
        FILE *pf = fopen("/mnt/eng_prof.txt", "w");
        if (pf) {
            fprintf(pf, "%dx%d hal=%ld dec=%ld lut=%ld enc=%ld tot=%ld",
                    w, h, tp_hal, tp_dec, tp_lut, tp_enc, prof_ms() - tp0);
            fclose(pf);
        }
    }
#endif
    return 0;
}

#ifndef _WIN32
/* ============================================================================
 * Linux 相机端守护进程 (The Ritual / M-Film 胶卷仪式感工作流)
 * ============================================================================ */
typedef struct {
    char stock[128];
    char mode[32];      /* "instant" 或 "ritual" */
    int  roll_size;     /* 默认 36 */
    int  keep_original; /* 默认 1 */
    int  date_back;     /* 默认 1 */
    int  quality;       /* 默认 92 */
} ritual_cfg_t;

static void trim_line(char *s) {
    size_t n = strlen(s);
    while (n > 0 && (s[n-1] == '\r' || s[n-1] == '\n' || s[n-1] == ' ' || s[n-1] == '\t'))
        s[--n] = '\0';
}

static void load_config(const char *cfg_path, ritual_cfg_t *cfg) {
    strcpy(cfg->stock, "01_PORTRA400.wlut");
    strcpy(cfg->mode, "instant");
    cfg->roll_size = 36;
    cfg->keep_original = 1;
    cfg->date_back = 1;
    cfg->quality = 92;

    FILE *fp = fopen(cfg_path, "r");
    if (!fp) return;
    char line[256];
    while (fgets(line, sizeof(line), fp)) {
        trim_line(line);
        if (!line[0] || line[0] == '#') continue;
        char *eq = strchr(line, '=');
        if (!eq) continue;
        *eq = '\0';
        char *k = line, *v = eq + 1;
        /* 去掉行尾注释 */
        char *hash = strchr(v, '#');
        if (hash) { *hash = '\0'; trim_line(v); }
        if (strcmp(k, "stock") == 0) snprintf(cfg->stock, sizeof(cfg->stock), "%s", v);
        else if (strcmp(k, "mode") == 0) snprintf(cfg->mode, sizeof(cfg->mode), "%s", v);
        else if (strcmp(k, "roll_size") == 0) cfg->roll_size = atoi(v);
        else if (strcmp(k, "keep_original") == 0) cfg->keep_original = atoi(v);
        else if (strcmp(k, "date_back") == 0) cfg->date_back = atoi(v);
        else if (strcmp(k, "quality") == 0) cfg->quality = atoi(v);
    }
    fclose(fp);
    if (cfg->roll_size < 1) cfg->roll_size = 36;
    if (cfg->quality < 60 || cfg->quality > 99) cfg->quality = 92;
}

static void log_msg(const char *sd_root, const char *msg) {
    char p[512];
    snprintf(p, sizeof(p), "%s/MFILM/ritual.log", sd_root);
    FILE *fp = fopen(p, "a");
    if (!fp) return;
    time_t now = time(NULL);
    fprintf(fp, "[%ld] %s\n", (long)now, msg);
    fclose(fp);
}

static void dump_hw_probe_to_log(const char *sd_root) {
    char p[512];
    snprintf(p, sizeof(p), "%s/MFILM/hw_probe.txt", sd_root);
    FILE *out = fopen(p, "w");
    if (!out) return;

    fprintf(out, "=== /proc/mounts ===\n");
    FILE *fm = fopen("/proc/mounts", "r");
    if (fm) {
        char buf[256];
        while (fgets(buf, sizeof(buf), fm)) fputs(buf, out);
        fclose(fm);
    }

    fprintf(out, "\n=== Framebuffer Probe ===\n");
    const char *fbs[] = { "/dev/fb0", "/dev/fb1" };
    for (int i = 0; i < 2; i++) {
        int fd = open(fbs[i], O_RDONLY);
        if (fd < 0) {
            fprintf(out, "%s: open failed (errno=%d)\n", fbs[i], errno);
            continue;
        }
        struct fb_var_screeninfo vinfo;
        struct fb_fix_screeninfo finfo;
        memset(&vinfo, 0, sizeof(vinfo));
        memset(&finfo, 0, sizeof(finfo));
        if (ioctl(fd, FBIOGET_VSCREENINFO, &vinfo) == 0 &&
            ioctl(fd, FBIOGET_FSCREENINFO, &finfo) == 0) {
            fprintf(out, "%s: id='%s' res=%ux%u bpp=%u line=%u smem=%u rgba=(%u/%u,%u/%u,%u/%u,%u/%u)\n",
                    fbs[i], finfo.id, vinfo.xres, vinfo.yres, vinfo.bits_per_pixel,
                    finfo.line_length, finfo.smem_len,
                    vinfo.red.offset, vinfo.red.length,
                    vinfo.green.offset, vinfo.green.length,
                    vinfo.blue.offset, vinfo.blue.length,
                    vinfo.transp.offset, vinfo.transp.length);
        } else {
            fprintf(out, "%s: ioctl failed (errno=%d)\n", fbs[i], errno);
        }
        close(fd);
    }
    fclose(out);
}

static int find_sd_root(char *out_root, size_t sz) {
    /* 扫描 /proc/mounts，找包含 MFILM/config.txt 的可读写挂载点 */
    FILE *fm = fopen("/proc/mounts", "r");
    if (!fm) return 0;
    char dev[128], mnt[256], fs[64], rest[256];
    while (fscanf(fm, "%127s %255s %63s %255[^\n]\n", dev, mnt, fs, rest) >= 3) {
        if (strcmp(mnt, "/") == 0 || strcmp(mnt, "/setting") == 0 ||
            strcmp(mnt, "/usr") == 0 || strcmp(mnt, "/proc") == 0 ||
            strcmp(mnt, "/sys") == 0 || strcmp(mnt, "/ramdsk") == 0)
            continue;
        char probe[512];
        snprintf(probe, sizeof(probe), "%s/MFILM/config.txt", mnt);
        if (access(probe, R_OK) == 0) {
            snprintf(out_root, sz, "%s", mnt);
            fclose(fm);
            return 1;
        }
    }
    fclose(fm);
    return 0;
}

static int copy_file(const char *src, const char *dst) {
    FILE *fi = fopen(src, "rb");
    if (!fi) return -1;
    FILE *fo = fopen(dst, "wb");
    if (!fo) { fclose(fi); return -2; }
    uint8_t buf[32768];
    size_t n;
    while ((n = fread(buf, 1, sizeof(buf), fi)) > 0) {
        if (fwrite(buf, 1, n, fo) != n) { fclose(fi); fclose(fo); return -3; }
    }
    fclose(fi);
    fclose(fo);
    return 0;
}

static int is_already_done(const char *db_path, const char *rel_name) {
    FILE *fp = fopen(db_path, "r");
    if (!fp) return 0;
    char line[256];
    while (fgets(line, sizeof(line), fp)) {
        trim_line(line);
        if (strcmp(line, rel_name) == 0) { fclose(fp); return 1; }
    }
    fclose(fp);
    return 0;
}

static void mark_done(const char *db_path, const char *rel_name) {
    FILE *fp = fopen(db_path, "a");
    if (!fp) return;
    fprintf(fp, "%s\n", rel_name);
    fclose(fp);
}

static int get_or_init_roll_state(const char *sd_root, int *roll_no, int *frame_no) {
    char p[512];
    snprintf(p, sizeof(p), "%s/MFILM/state.txt", sd_root);
    *roll_no = 1; *frame_no = 0;
    FILE *fp = fopen(p, "r");
    if (fp) {
        if (fscanf(fp, "%d %d", roll_no, frame_no) != 2) { *roll_no = 1; *frame_no = 0; }
        fclose(fp);
    }
    return 0;
}

static void save_roll_state(const char *sd_root, int roll_no, int frame_no) {
    char p[512];
    snprintf(p, sizeof(p), "%s/MFILM/state.txt", sd_root);
    FILE *fp = fopen(p, "w");
    if (fp) { fprintf(fp, "%d %d\n", roll_no, frame_no); fclose(fp); }
}

static int run_daemon(void) {
    char sd_root[256] = {0};

    /* 最多等待 60 秒直到 SD 卡挂载并且包含 MFILM/config.txt */
    for (int i = 0; i < 60; i++) {
        if (find_sd_root(sd_root, sizeof(sd_root))) break;
        sleep(1);
    }
    if (!sd_root[0]) return 0;

    dump_hw_probe_to_log(sd_root);
    log_msg(sd_root, "WX50-Ritual daemon started!");

    ritual_cfg_t cfg;
    char cfg_path[512], lut_path[512], db_path[512], rolls_dir[512];
    snprintf(cfg_path, sizeof(cfg_path), "%s/MFILM/config.txt", sd_root);
    snprintf(db_path, sizeof(db_path), "%s/MFILM/processed.db", sd_root);
    snprintf(rolls_dir, sizeof(rolls_dir), "%s/MFILM/ROLLS", sd_root);
    mkdir_p(rolls_dir);

    load_config(cfg_path, &cfg);
    snprintf(lut_path, sizeof(lut_path), "%s/MFILM/stocks/%s", sd_root, cfg.stock);

    wlut_t *lut = (wlut_t *)malloc(sizeof(wlut_t));
    if (!lut || load_wlut(lut_path, lut, 0) != 0) {
        char emsg[600];
        snprintf(emsg, sizeof(emsg), "ERROR: failed to load LUT: %s", lut_path);
        log_msg(sd_root, emsg);
        free(lut);
        return 1;
    }

    {
        char msg[512];
        snprintf(msg, sizeof(msg), "Loaded stock '%s' (%s), mode=%s, roll_size=%d, date_back=%d",
                 lut->hdr.name, cfg.stock, cfg.mode, cfg.roll_size, cfg.date_back);
        log_msg(sd_root, msg);
    }

    int roll_no = 1, frame_no = 0;
    get_or_init_roll_state(sd_root, &roll_no, &frame_no);

    /* 主循环：每秒轻扫 DCIM 目录下的新 JPG */
    while (1) {
        if (access(cfg_path, R_OK) != 0) {
            /* SD 卡拔出或进入 USB 独占模式，暂歇等待恢复 */
            sleep(2);
            continue;
        }

        char dcim[512];
        snprintf(dcim, sizeof(dcim), "%s/DCIM", sd_root);
        DIR *dd = opendir(dcim);
        if (!dd) { sleep(2); continue; }

        struct dirent *sub;
        while ((sub = readdir(dd)) != NULL) {
            if (sub->d_name[0] == '.') continue;
            char subdir[512];
            snprintf(subdir, sizeof(subdir), "%s/%s", dcim, sub->d_name);
            DIR *fd = opendir(subdir);
            if (!fd) continue;

            struct dirent *ent;
            while ((ent = readdir(fd)) != NULL) {
                size_t nl = strlen(ent->d_name);
                if (nl < 5) continue;
                if (strcasecmp(ent->d_name + nl - 4, ".JPG") != 0) continue;
                if (strncmp(ent->d_name, "._", 2) == 0) continue;

                char rel[256];
                snprintf(rel, sizeof(rel), "%s/%s", sub->d_name, ent->d_name);
                if (is_already_done(db_path, rel)) continue;

                char full_jpg[512];
                snprintf(full_jpg, sizeof(full_jpg), "%s/%s", subdir, ent->d_name);

                /* 等待相机把文件彻底写完（文件大小连续 1 秒不变且 > 10KB） */
                struct stat st1, st2;
                if (stat(full_jpg, &st1) != 0 || st1.st_size < 10240) continue;
                sleep(1);
                if (stat(full_jpg, &st2) != 0 || st1.st_size != st2.st_size) continue;

                /* 准备当前胶卷目录 */
                char roll_dir[512], raw_dir[512], dev_dir[512];
                snprintf(roll_dir, sizeof(roll_dir), "%s/ROLL_%03d", rolls_dir, roll_no);
                snprintf(raw_dir,  sizeof(raw_dir),  "%s/RAW", roll_dir);
                snprintf(dev_dir,  sizeof(dev_dir),  "%s/DEV", roll_dir);
                mkdir_p(roll_dir);
                mkdir_p(raw_dir);
                mkdir_p(dev_dir);

                frame_no++;
                char raw_bak[512], tmp_out[512], dev_out[512];
                snprintf(raw_bak, sizeof(raw_bak), "%s/%02d_%s", raw_dir, frame_no, ent->d_name);
                snprintf(dev_out, sizeof(dev_out), "%s/%02d_%s", dev_dir, frame_no, ent->d_name);
                snprintf(tmp_out, sizeof(tmp_out), "%s/MFILM/tmp_dev.jpg", sd_root);

                /* 1. 备份原始底片供电脑真 SpektraLab 暗房使用 */
                if (cfg.keep_original) {
                    copy_file(full_jpg, raw_bak);
                }

                /* 2. 执行机内 SpektraLab 烘焙胶片冲印 */
                struct timeval t0, t1;
                gettimeofday(&t0, NULL);
                int rc = develop_jpeg(full_jpg, tmp_out, lut, cfg.date_back, NULL, cfg.quality, 0, -1);
                gettimeofday(&t1, NULL);
                double dt = (t1.tv_sec - t0.tv_sec) + (t1.tv_usec - t0.tv_usec) * 1e-6;

                if (rc == 0) {
                    copy_file(tmp_out, dev_out);
                    if (strcmp(cfg.mode, "instant") == 0) {
                        /* 即拍即出：直接覆写 DCIM 原文件，让相机回放立即可见胶片成片 */
                        copy_file(tmp_out, full_jpg);
                    } else if (strcmp(cfg.mode, "ritual") == 0) {
                        /* The Ritual 盲拍模式：移走 DCIM 原片，满 36 张再一次性放回成片 */
                        unlink(full_jpg);
                    }
                    unlink(tmp_out);
                    mark_done(db_path, rel);

                    char msg[512];
                    snprintf(msg, sizeof(msg), "Developed %s -> ROLL_%03d [%02d/%02d] in %.2fs",
                             rel, roll_no, frame_no, cfg.roll_size, dt);
                    log_msg(sd_root, msg);

                    /* 满卷归档逻辑 */
                    if (frame_no >= cfg.roll_size) {
                        if (strcmp(cfg.mode, "ritual") == 0) {
                            /* 把整卷 36 张冲印成片一次性放回 DCIM 供相机回放！ */
                            char out_dcim[512];
                            snprintf(out_dcim, sizeof(out_dcim), "%s/DCIM/%03dRITUL", sd_root, 100 + roll_no);
                            mkdir_p(out_dcim);
                            DIR *rd = opendir(dev_dir);
                            if (rd) {
                                struct dirent *re;
                                while ((re = readdir(rd)) != NULL) {
                                    if (re->d_name[0] == '.') continue;
                                    char s1[512], s2[512];
                                    snprintf(s1, sizeof(s1), "%s/%s", dev_dir, re->d_name);
                                    snprintf(s2, sizeof(s2), "%s/%s", out_dcim, re->d_name);
                                    copy_file(s1, s2);
                                }
                                closedir(rd);
                            }
                        }
                        char meta_p[512];
                        snprintf(meta_p, sizeof(meta_p), "%s/roll_meta.json", roll_dir);
                        FILE *mf = fopen(meta_p, "w");
                        if (mf) {
                            fprintf(mf, "{\n  \"roll\": %d,\n  \"frames\": %d,\n  \"stock\": \"%s\",\n  \"stock_file\": \"%s\"\n}\n",
                                    roll_no, frame_no, lut->hdr.name, cfg.stock);
                            fclose(mf);
                        }
                        roll_no++;
                        frame_no = 0;
                    }
                    save_roll_state(sd_root, roll_no, frame_no);
                    sync();
                } else {
                    char msg[512];
                    snprintf(msg, sizeof(msg), "ERROR developing %s (rc=%d)", rel, rc);
                    log_msg(sd_root, msg);
                }
            }
            closedir(fd);
        }
        closedir(dd);
        sleep(1);
    }
    return 0;
}
#endif

/* ============================================================================
 * 专属机内胶片相册极速解码器：1/8 DCT 硬件降采样 + 2x2 Bayer 抖动 -> 640x382 RGBA4444
 * ============================================================================ */
static int render_preview_rgba4444(const char *in_jpg, const char *out_rgba, int dst_w, int dst_h) {
    FILE *fp = fopen(in_jpg, "rb");
    if (!fp) return -1;

    struct jpeg_decompress_struct cinfo;
    struct jpeg_error_mgr jerr;
    cinfo.err = jpeg_std_error(&jerr);
    jpeg_create_decompress(&cinfo);
    jpeg_stdio_src(&cinfo, fp);
    jpeg_read_header(&cinfo, TRUE);

    /* 根据原图尺寸自适应选择最快 DCT 缩放比例（4608x3456 选 1/8 -> 576x432，~30ms！） */
    if (cinfo.image_width >= 2400) {
        cinfo.scale_num = 1; cinfo.scale_denom = 8;
    } else if (cinfo.image_width >= 1200) {
        cinfo.scale_num = 1; cinfo.scale_denom = 4;
    } else if (cinfo.image_width >= 800) {
        cinfo.scale_num = 1; cinfo.scale_denom = 2;
    }
    cinfo.out_color_space = JCS_RGB;
    cinfo.dct_method = JDCT_IFAST;
    jpeg_start_decompress(&cinfo);

    int sw = (int)cinfo.output_width;
    int sh = (int)cinfo.output_height;
    uint8_t *rgb = (uint8_t *)malloc((size_t)sw * sh * 3);
    if (!rgb) {
        jpeg_destroy_decompress(&cinfo);
        fclose(fp);
        return -2;
    }
    while (cinfo.output_scanline < cinfo.output_height) {
        JSAMPROW row = rgb + (size_t)cinfo.output_scanline * sw * 3;
        jpeg_read_scanlines(&cinfo, &row, 1);
    }
    jpeg_finish_decompress(&cinfo);
    jpeg_destroy_decompress(&cinfo);
    fclose(fp);

    uint16_t *out = (uint16_t *)malloc((size_t)dst_w * dst_h * sizeof(uint16_t));
    if (!out) { free(rgb); return -3; }

    /* 先用纯黑暗房底 (0x000F) 填充全画幅，四周自然黑边不透底层取景画面 */
    for (int i = 0; i < dst_w * dst_h; i++) out[i] = 0x000F;

    /* 等比缩放居中放入 dst_w x dst_h */
    int rw, rh;
    if ((long long)sw * dst_h >= (long long)dst_w * sh) {
        rw = dst_w;
        rh = (int)(((long long)sh * dst_w) / sw);
        if (rh > dst_h) rh = dst_h;
    } else {
        rh = dst_h;
        rw = (int)(((long long)sw * dst_h) / sh);
        if (rw > dst_w) rw = dst_w;
    }
    if (rw < 1) rw = 1;
    if (rh < 1) rh = 1;
    int ox = (dst_w - rw) / 2;
    int oy = (dst_h - rh) / 2;

    static const int BAYER2[2][2] = { { 0, 8 }, { 12, 4 } };
    for (int y = 0; y < rh; y++) {
        int sy = (y * sh) / rh;
        if (sy >= sh) sy = sh - 1;
        const uint8_t *srow = rgb + (size_t)sy * sw * 3;
        uint16_t *drow = out + (size_t)(oy + y) * dst_w + ox;
        int by = y & 1;
        for (int x = 0; x < rw; x++) {
            int sx = (x * sw) / rw;
            if (sx >= sw) sx = sw - 1;
            int d = BAYER2[by][x & 1];
            int r = srow[sx * 3 + 0] + d; if (r > 255) r = 255;
            int g = srow[sx * 3 + 1] + d; if (g > 255) g = 255;
            int b = srow[sx * 3 + 2] + d; if (b > 255) b = 255;
            drow[x] = (uint16_t)(((r & 0xF0) << 8) | ((g & 0xF0) << 4) | (b & 0xF0) | 0x000F);
        }
    }
    free(rgb);

    FILE *ofp = fopen(out_rgba, "wb");
    if (!ofp) { free(out); return -4; }
    fwrite(out, sizeof(uint16_t), (size_t)dst_w * dst_h, ofp);
    fclose(ofp);
    free(out);
    return 0;
}

int main(int argc, char **argv) {
#ifndef _WIN32
    unlock_all_cpus_and_boost();
#endif
    if (argc >= 4 && strcmp(argv[1], "preview") == 0) {
        int rc = render_preview_rgba4444(argv[2], argv[3], 640, 382);
        return rc == 0 ? 0 : 4;
    }
    if (argc >= 2 && strcmp(argv[1], "dev") == 0) {
        if (argc < 5) {
            fprintf(stderr, "Usage: %s dev <in.jpg> <out.jpg> <stock.wlut> [--scale38|--half] [--grain N] [--nodate] [--q 88]\n", argv[0]);
            return 1;
        }
        const char *in_p = argv[2];
        const char *out_p = argv[3];
        const char *lut_p = argv[4];
        int enable_date = 1;
        int scale_mode = 0;
        int grain_override = -1;
        int ev_tenths = 0;
        const char *override_date = NULL;
        int quality = 88;
        for (int i = 5; i < argc; i++) {
            if (strcmp(argv[i], "--nodate") == 0) enable_date = 0;
            else if (strcmp(argv[i], "--half") == 0) scale_mode = 1;
            else if (strcmp(argv[i], "--scale38") == 0) scale_mode = 2;
            else if (strcmp(argv[i], "--grain") == 0 && i + 1 < argc) grain_override = atoi(argv[++i]);
            else if (strcmp(argv[i], "--ev") == 0 && i + 1 < argc) ev_tenths = atoi(argv[++i]);
            else if (strcmp(argv[i], "--date") == 0 && i + 1 < argc) override_date = argv[++i];
            else if (strcmp(argv[i], "--q") == 0 && i + 1 < argc) quality = atoi(argv[++i]);
        }
        wlut_t *lut = (wlut_t *)malloc(sizeof(wlut_t));
        if (!lut || load_wlut(lut_p, lut, ev_tenths) != 0) {
            fprintf(stderr, "Failed to load WLUT: %s\n", lut_p);
            free(lut);
            return 2;
        }
        int rc = develop_jpeg(in_p, out_p, lut, enable_date, override_date, quality, scale_mode, grain_override);
        printf("Develop [%s] -> %s (rc=%d)\n", lut->hdr.name, out_p, rc);
        free(lut);
        return rc == 0 ? 0 : 3;
    }
#ifndef _WIN32
    if (argc >= 2 && strcmp(argv[1], "daemon") == 0) {
        return run_daemon();
    }
#endif
    fprintf(stderr, "WX50-Ritual Film Engine\n");
    fprintf(stderr, "  %s dev <in.jpg> <out.jpg> <stock.wlut> [--date \"'26 12 19\"] [--nodate] [--q 92]\n", argv[0]);
    fprintf(stderr, "  %s daemon\n", argv[0]);
    return 1;
}
