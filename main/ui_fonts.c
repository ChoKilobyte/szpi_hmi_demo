#include "ui_fonts.h"

#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include "esp_err.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "asset_io.h"
#include "asset_store.h"

#define UI_FONT_FS_LETTER 'M'
#define UI_FONT_18_PATH   "M:" "UI_FONT_18.bin"

#define UI_FONT_MIN_BYTES       4096U
#define UI_FONT_MAX_BYTES       (4U * 1024U * 1024U)
#define UI_FONT_IO_TIMEOUT_MS   8000
#define UI_FONT_PARSE_TIMEOUT_MS 5000

static const char *TAG = "ui_fonts";
static const lv_font_t *s_font_cn;
static bool s_fs_ready;
static bool s_font_from_lfs;
/* lv_fs_drv_register 保存的是指针而不是副本，驱动结构必须常驻。 */
static lv_fs_drv_t s_mem_drv;

/* 启动时先把 LittleFS 中的字体整块读入 PSRAM，再由内存 lv_fs 交给
 * lv_font_load。旧实现直接让 lv_font_load 走 VFS：binfont 的字形描述
 * nbits=30（非 8 位对齐），LVGL 会对 7000+ 字形按字节调用 lv_fs_read，
 * 百万次单字节 VFS/LittleFS 读取且不让出 CPU，启动既慢又容易触发看门狗。 */
static const uint8_t *s_font_blob;
static size_t s_font_blob_size;

static int64_t s_parse_deadline_us;
static uint32_t s_parse_read_calls;
static bool s_parse_timed_out;

typedef struct {
    uint32_t pos;
    uint32_t size;
    const uint8_t *data;
} mem_file_t;

static lv_fs_res_t mem_read(lv_fs_drv_t *drv, void *file_p, void *buf,
                            uint32_t btr, uint32_t *br);

static void *mem_open(lv_fs_drv_t *drv, const char *path, lv_fs_mode_t mode)
{
    (void)drv;
    (void)path;   /* 驱动只挂一个字体文件 */
    if (mode != LV_FS_MODE_RD) return NULL;
    if (!s_font_blob || s_font_blob_size == 0) {
        ESP_LOGW(TAG, "memory font not preloaded");
        return NULL;
    }
    mem_file_t *f = lv_mem_alloc(sizeof(*f));
    if (f == NULL) return NULL;
    f->pos = 0;
    f->data = s_font_blob;
    f->size = (uint32_t)s_font_blob_size;
    s_parse_read_calls = 0;
    s_parse_timed_out = false;
    s_parse_deadline_us =
        esp_timer_get_time() + (int64_t)UI_FONT_PARSE_TIMEOUT_MS * 1000;
    return f;
}

static lv_fs_res_t mem_close(lv_fs_drv_t *drv, void *file_p)
{
    (void)drv;
    lv_mem_free(file_p);
    return LV_FS_RES_OK;
}

static lv_fs_res_t mem_read(lv_fs_drv_t *drv, void *file_p, void *buf,
                            uint32_t btr, uint32_t *br)
{
    (void)drv;
    mem_file_t *f = (mem_file_t *)file_p;
    if (!f) return LV_FS_RES_INV_PARAM;
    if (br) *br = 0;

    s_parse_read_calls++;
    if ((s_parse_read_calls & 0x3FFu) == 0) {
        if (esp_timer_get_time() > s_parse_deadline_us) {
            s_parse_timed_out = true;
            ESP_LOGE(TAG, "font memory parse timeout after %u read calls (%d ms limit)",
                     (unsigned)s_parse_read_calls, UI_FONT_PARSE_TIMEOUT_MS);
            return LV_FS_RES_UNKNOWN;
        }
    }
    if ((s_parse_read_calls & 0x7FFFu) == 0) {
        vTaskDelay(1); /* 保证长解析过程也不饿死 IDLE */
    }

    uint32_t remain = f->size - f->pos;
    uint32_t n = btr < remain ? btr : remain;
    if (n) memcpy(buf, f->data + f->pos, n);
    f->pos += n;
    if (br) *br = n;
    return LV_FS_RES_OK;
}

static lv_fs_res_t mem_seek(lv_fs_drv_t *drv, void *file_p, uint32_t pos,
                            lv_fs_whence_t whence)
{
    (void)drv;
    mem_file_t *f = (mem_file_t *)file_p;
    if (!f) return LV_FS_RES_INV_PARAM;
    uint32_t base;
    switch (whence) {
    case LV_FS_SEEK_SET: base = 0; break;
    case LV_FS_SEEK_CUR: base = f->pos; break;
    case LV_FS_SEEK_END: base = f->size; break;
    default: return LV_FS_RES_INV_PARAM;
    }
    if (pos > f->size - base) return LV_FS_RES_INV_PARAM;
    f->pos = base + pos;
    return LV_FS_RES_OK;
}

static lv_fs_res_t mem_tell(lv_fs_drv_t *drv, void *file_p, uint32_t *pos_p)
{
    (void)drv;
    if (!file_p || !pos_p) return LV_FS_RES_INV_PARAM;
    *pos_p = ((mem_file_t *)file_p)->pos;
    return LV_FS_RES_OK;
}

/*---------------- 元数据迁移 ----------------
 * lv_font_load 会把 cmap 结构、稀疏 unicode_list、format0 偏移表和 kern 数组
 * 分配在内部 RAM（单块都 <4KB，绕过了 SPIRAM_MALLOC_ALWAYSINTERNAL）。
 * 这些表只读且访问频率低，复制到 PSRAM 后释放内部副本，可把字体新增的
 * 内部 RAM 从约 9KB 压到 <1KB；字形位图与 glyph 描述本来就在 PSRAM。 */
static void *psram_dup(const void *src, size_t size)
{
    if (src == NULL || size == 0) return NULL;
    void *copy = heap_caps_malloc(size, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (copy) memcpy(copy, src, size);
    return copy;
}

/* 复制到 PSRAM 成功后才释放原内部副本；失败时保持原指针可用。 */
static void *psram_takeover(const void *src, size_t size)
{
    void *copy = psram_dup(src, size);
    if (copy) lv_mem_free((void *)src);
    return copy;
}

static size_t font_metadata_to_psram(lv_font_t *font)
{
    lv_font_fmt_txt_dsc_t *dsc = (lv_font_fmt_txt_dsc_t *)font->dsc;
    if (dsc == NULL) return 0;

    size_t moved = 0;

    if (dsc->cmaps) {
        size_t size = dsc->cmap_num * sizeof(lv_font_fmt_txt_cmap_t);
        void *copy = psram_dup(dsc->cmaps, size);
        if (copy) {
            lv_mem_free((void *)dsc->cmaps);
            dsc->cmaps = copy;
            moved += size;
        }
    }

    lv_font_fmt_txt_cmap_t *cmaps = (lv_font_fmt_txt_cmap_t *)dsc->cmaps;
    for (int i = 0; cmaps && i < dsc->cmap_num; i++) {
        if (cmaps[i].unicode_list) {
            size_t size = (size_t)cmaps[i].list_length * sizeof(uint16_t);
            void *copy = psram_takeover(cmaps[i].unicode_list, size);
            if (copy) {
                cmaps[i].unicode_list = copy;
                moved += size;
            }
        }
        if (cmaps[i].glyph_id_ofs_list) {
            size_t size = (cmaps[i].type == LV_FONT_FMT_TXT_CMAP_FORMAT0_FULL)
                              ? cmaps[i].range_length
                              : (size_t)cmaps[i].list_length * sizeof(uint16_t);
            void *copy = psram_takeover(cmaps[i].glyph_id_ofs_list, size);
            if (copy) {
                cmaps[i].glyph_id_ofs_list = copy;
                moved += size;
            }
        }
    }

    if (!dsc->kern_classes && dsc->kern_dsc) {
        lv_font_fmt_txt_kern_pair_t *kern = (lv_font_fmt_txt_kern_pair_t *)dsc->kern_dsc;
        if (kern->glyph_ids) {
            size_t size = (size_t)kern->pair_cnt * 2 * (kern->glyph_ids_size ? 2 : 1);
            void *copy = psram_takeover(kern->glyph_ids, size);
            if (copy) {
                kern->glyph_ids = copy;
                moved += size;
            }
        }
        if (kern->values) {
            void *copy = psram_takeover(kern->values, kern->pair_cnt);
            if (copy) {
                kern->values = copy;
                moved += (size_t)kern->pair_cnt;
            }
        }
    }

    return moved;
}

static void mem_fs_register(void)
{
    if (s_fs_ready) return;

    lv_fs_drv_init(&s_mem_drv);
    s_mem_drv.letter = UI_FONT_FS_LETTER;
    s_mem_drv.open_cb = mem_open;
    s_mem_drv.close_cb = mem_close;
    s_mem_drv.read_cb = mem_read;
    s_mem_drv.seek_cb = mem_seek;
    s_mem_drv.tell_cb = mem_tell;
    lv_fs_drv_register(&s_mem_drv);
    s_fs_ready = true;
}

static uint16_t rd16le(const uint8_t *p)
{
    return (uint16_t)(p[0] | ((uint16_t)p[1] << 8));
}

static uint32_t rd32le(const uint8_t *p)
{
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) |
           ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

/* 在送进 LVGL 解析器前先做结构与边界校验，避免截断/损坏文件让
 * lv_font_load 按 bogus 计数分配巨量内存或长时间空转。 */
static bool validate_font_bin(const uint8_t *b, size_t sz, const char **why)
{
#define FAIL(msg) do { *why = (msg); return false; } while (0)
    if (!b || sz < 56) FAIL("file too small");
    uint32_t header_len = rd32le(b);
    if (header_len < 48 || header_len > sz || header_len > 512) FAIL("bad head length");
    if (memcmp(b + 4, "head", 4) != 0) FAIL("missing head label");
    uint32_t version = rd32le(b + 8);
    uint16_t tables = rd16le(b + 12);
    uint16_t font_size = rd16le(b + 14);
    if (version != 1 || tables < 3 || tables > 16) FAIL("unsupported head version/tables");
    if (font_size == 0 || font_size > 64) FAIL("bad font size");
    uint8_t loc_fmt = b[34];
    if (loc_fmt != 0 && loc_fmt != 1) FAIL("bad loca format");
    if (b[37] == 0 || b[37] > 8) FAIL("bad bits_per_pixel");

    size_t cmap_start = header_len;
    if (cmap_start + 12 > sz) FAIL("cmap out of range");
    if (memcmp(b + cmap_start + 4, "cmap", 4) != 0) FAIL("missing cmap label");
    uint32_t cmap_len = rd32le(b + cmap_start);
    if (cmap_len < 12 || cmap_start + cmap_len > sz) FAIL("bad cmap length");
    uint32_t cmap_num = rd32le(b + cmap_start + 8);
    if (cmap_num == 0 || cmap_num > 128) FAIL("bad cmap count");
    if ((size_t)cmap_num * 16u + 12u > cmap_len) FAIL("cmap table overflow");

    size_t loca_start = cmap_start + cmap_len;
    if (loca_start + 12 > sz) FAIL("loca out of range");
    if (memcmp(b + loca_start + 4, "loca", 4) != 0) FAIL("missing loca label");
    uint32_t loca_len = rd32le(b + loca_start);
    if (loca_len < 12 || loca_start + loca_len > sz) FAIL("bad loca length");
    uint32_t loca_count = rd32le(b + loca_start + 8);
    if (loca_count == 0 || loca_count > 20000) FAIL("bad loca count");
    size_t loca_need = 12u + (size_t)loca_count * (loc_fmt == 0 ? 2u : 4u);
    if (loca_len < loca_need) FAIL("loca truncated");

    size_t glyph_start = loca_start + loca_len;
    if (glyph_start + 8 > sz) FAIL("glyf out of range");
    if (memcmp(b + glyph_start + 4, "glyf", 4) != 0) FAIL("missing glyf label");
    uint32_t glyph_len = rd32le(b + glyph_start);
    if (glyph_len == 0 || glyph_start + glyph_len > sz) FAIL("bad glyf length");

    if (tables >= 4) {
        size_t kern_start = glyph_start + glyph_len;
        if (kern_start + 8 > sz) FAIL("kern out of range");
        if (memcmp(b + kern_start + 4, "kern", 4) != 0) FAIL("missing kern label");
        uint32_t kern_len = rd32le(b + kern_start);
        if (kern_start + kern_len > sz) FAIL("bad kern length");
    }
#undef FAIL
    return true;
}

static esp_err_t load_font_from_lfs(lv_font_t **out_font)
{
    *out_font = NULL;
    if (!asset_store_is_mounted()) {
        ESP_LOGW(TAG, "LittleFS not mounted; skip UI_FONT_18 load");
        return ESP_ERR_INVALID_STATE;
    }
    const char *path = asset_store_font18_path();
    uint8_t *blob = NULL;
    size_t blob_sz = 0;
    esp_err_t err = asset_io_load_file(TAG, path, UI_FONT_MIN_BYTES,
                                       UI_FONT_MAX_BYTES, UI_FONT_IO_TIMEOUT_MS,
                                       &blob, &blob_sz);
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "UI_FONT_18 preload failed: %s", esp_err_to_name(err));
        return err;
    }

    const char *why = "unknown";
    if (!validate_font_bin(blob, blob_sz, &why)) {
        ESP_LOGE(TAG, "UI_FONT_18 invalid (%s): %u B", why, (unsigned)blob_sz);
        heap_caps_free(blob);
        return ESP_ERR_INVALID_RESPONSE;
    }
    ESP_LOGI(TAG, "UI_FONT_18 header valid: %u B, starting LVGL parse",
             (unsigned)blob_sz);

    s_font_blob = blob;
    s_font_blob_size = blob_sz;
    int64_t t0 = esp_timer_get_time();
    lv_font_t *font = lv_font_load(UI_FONT_18_PATH);
    int64_t parse_ms = (esp_timer_get_time() - t0) / 1000;
    bool timed_out = s_parse_timed_out;
    s_font_blob = NULL;
    s_font_blob_size = 0;
    heap_caps_free(blob);

    if (font == NULL) {
        ESP_LOGE(TAG, "lv_font_load failed after %lld ms%s",
                 (long long)parse_ms, timed_out ? " (timeout)" : "");
        return timed_out ? ESP_ERR_TIMEOUT : ESP_ERR_INVALID_RESPONSE;
    }
    ESP_LOGI(TAG, "lv_font_load done in %lld ms (%u read calls)",
             (long long)parse_ms, (unsigned)s_parse_read_calls);
    *out_font = font;
    return ESP_OK;
}

esp_err_t ui_fonts_init(void)
{
    if (s_font_cn) return ESP_OK;

    mem_fs_register();

    size_t internal_before = heap_caps_get_free_size(MALLOC_CAP_INTERNAL);
    size_t psram_before = heap_caps_get_free_size(MALLOC_CAP_SPIRAM);
    int64_t t0 = esp_timer_get_time();

    lv_font_t *font = NULL;
    esp_err_t err = load_font_from_lfs(&font);
    if (err != ESP_OK || font == NULL) {
        /* 不把加载失败变成开机失败：退回内嵌的 20 号小字符集字库。 */
        ESP_LOGW(TAG, "UI_FONT_18 fallback to embedded font_alipuhui20 (%s, %lld ms)",
                 esp_err_to_name(err), (long long)((esp_timer_get_time() - t0) / 1000));
        s_font_from_lfs = false;
        s_font_cn = &font_alipuhui20;
        return err != ESP_OK ? err : ESP_ERR_NOT_FOUND;
    }

    /* 元数据搬到 PSRAM：内部 RAM 只留 font/dsc 两个小结构。 */
    size_t moved = font_metadata_to_psram(font);

    /* 18 号 binfont 缺 % - + ° · › 等标点时回退到内嵌的小字符集 20 号字库。 */
    font->fallback = &font_alipuhui20;
    s_font_from_lfs = true;
    s_font_cn = font;

    ESP_LOGI(TAG, "UI_FONT_18 loaded: line=%d base=%d meta->PSRAM=%u B, "
             "internal %u->%u PSRAM %u->%u (total %lld ms)",
             (int)font->line_height, (int)font->base_line, (unsigned)moved,
             (unsigned)internal_before,
             (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL),
             (unsigned)psram_before,
             (unsigned)heap_caps_get_free_size(MALLOC_CAP_SPIRAM),
             (long long)((esp_timer_get_time() - t0) / 1000));
    return ESP_OK;
}

const lv_font_t *ui_font_cn(void)
{
    return s_font_cn ? s_font_cn : &font_alipuhui20;
}

bool ui_fonts_from_littlefs(void)
{
    return s_font_from_lfs;
}
