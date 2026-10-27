#include "ui_fonts.h"

#include <stdbool.h>
#include <stdint.h>
#include <string.h>
#include "esp_err.h"
#include "esp_heap_caps.h"
#include "esp_log.h"

/* target_add_binary_data 生成的符号（见 main/CMakeLists.txt）：
 * _binary_UI_FONT_18_bin_start / _end 指向 Flash 内的原始 binfont。 */
extern const uint8_t ui_font_18_bin_start[] asm("_binary_UI_FONT_18_bin_start");
extern const uint8_t ui_font_18_bin_end[] asm("_binary_UI_FONT_18_bin_end");

#define UI_FONT_FS_LETTER 'M'
#define UI_FONT_18_PATH   "M:" "UI_FONT_18.bin"

static const char *TAG = "ui_fonts";
static const lv_font_t *s_font_cn;
static bool s_fs_ready;
/* lv_fs_drv_register 保存的是指针而不是副本，驱动结构必须常驻。 */
static lv_fs_drv_t s_mem_drv;

/*---------------- 只读内存 lv_fs 驱动 ----------------
 * LVGL 8.3 的 lv_font_load 只认 lv_fs 路径，但不需要真实文件系统：
 * open 返回一个游标，read/seek/tell 直接在 Flash 常量区上做 memcpy。
 * 文件句柄很小，按一次加载的生命周期分配/释放。 */
typedef struct {
    uint32_t pos;
    uint32_t size;
    const uint8_t *data;
} mem_file_t;

static void *mem_open(lv_fs_drv_t *drv, const char *path, lv_fs_mode_t mode)
{
    (void)drv;
    (void)path;   /* 驱动只挂一个字体文件 */
    if (mode != LV_FS_MODE_RD) return NULL;

    mem_file_t *f = lv_mem_alloc(sizeof(*f));
    if (f == NULL) return NULL;
    f->pos = 0;
    f->data = ui_font_18_bin_start;
    f->size = (uint32_t)(ui_font_18_bin_end - ui_font_18_bin_start);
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

esp_err_t ui_fonts_init(void)
{
    if (s_font_cn) return ESP_OK;

    mem_fs_register();

    size_t internal_before = heap_caps_get_free_size(MALLOC_CAP_INTERNAL);
    size_t psram_before = heap_caps_get_free_size(MALLOC_CAP_SPIRAM);

    lv_font_t *font = lv_font_load(UI_FONT_18_PATH);
    if (font == NULL) {
        /* 不把加载失败变成开机失败：退回 20 号全字库，版式仍可用。 */
        ESP_LOGW(TAG, "UI_FONT_18.bin load failed, fallback to font_alipuhui20");
        s_font_cn = &font_alipuhui20;
        return ESP_ERR_NOT_FOUND;
    }

    /* 元数据搬到 PSRAM：内部 RAM 只留 font/dsc 两个小结构。 */
    size_t moved = font_metadata_to_psram(font);

    /* 参考字库的 ASCII 标点子集不含 % - + ° · › 等字符，统一交给全字库兜底。
     * fallback 只在缺字时查询，不复制 alipuhui20 的字形数据。 */
    font->fallback = &font_alipuhui20;
    s_font_cn = font;

    ESP_LOGI(TAG, "UI_FONT_18 loaded: line=%d base=%d meta->PSRAM=%u B, "
             "internal %u->%u PSRAM %u->%u",
             (int)font->line_height, (int)font->base_line, (unsigned)moved,
             (unsigned)internal_before,
             (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL),
             (unsigned)psram_before,
             (unsigned)heap_caps_get_free_size(MALLOC_CAP_SPIRAM));
    return ESP_OK;
}

const lv_font_t *ui_font_cn(void)
{
    return s_font_cn ? s_font_cn : &font_alipuhui20;
}
