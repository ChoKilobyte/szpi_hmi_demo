/* Host-side preview for the qinghua functional pages.
 *
 * Build/run (from repo root):
 *   cc -O2 -I main tools/preview_qh_pages.c main/ui_qh_pages.c \
 *      main/ui_qh_draw.c main/s3_hd_render.c main/ui_bitmap_font.c \
 *      main/ui_bitmap_font_data.c -lm -o /tmp/preview_qh
 *   /tmp/preview_qh /tmp/qh
 *
 * Produces one PPM per page; convert with ImageMagick/Pillow to PNG.
 */
#include <stdio.h>
#include <string.h>

#include "s3_hd_render.h"
#include "ui_qh_pages.h"

static uint16_t fb[S3_HD_WIDTH * S3_HD_HEIGHT];

static void write_ppm(const char *path)
{
    FILE *f = fopen(path, "wb");
    if (!f) return;
    fprintf(f, "P6\n%d %d\n255\n", S3_HD_WIDTH, S3_HD_HEIGHT);
    for (int y = 0; y < S3_HD_HEIGHT; y++) {
        for (int x = 0; x < S3_HD_WIDTH; x++) {
            uint16_t v = fb[y * S3_HD_WIDTH + x];
            unsigned char rgb[3] = {
                (unsigned char)(((v >> 11) & 0x1F) * 255 / 31),
                (unsigned char)(((v >> 5) & 0x3F) * 255 / 63),
                (unsigned char)((v & 0x1F) * 255 / 31),
            };
            fwrite(rgb, 1, 3, f);
        }
    }
    fclose(f);
}

static void base_state(ui_qh_state_t *st)
{
    memset(st, 0, sizeof(*st));
    st->online = true;
    st->home_valid = true;
    st->mqtt_online = true;
    st->bridge_online = true;
    st->bridge_age_ms = 1500;
    st->airplay_active = true;
    st->playing = true;
    strcpy(st->track, "起风了");
    strcpy(st->artist, "买辣椒也用券");
    st->pos_sec = 102;
    st->dur_sec = 222;
    st->volume = 68;
    st->brightness = 72;
    st->auto_on = true;
    st->auto_available = true;
    strcpy(st->ambient, "环境光 320 lx");
    st->rows = 3;
    st->dev[0] = (ui_qh_device_t){ .present = true, .power_known = true, .power = true,
                                   .slot = 0, .generation = 3, .name = "显示器挂灯", .type = "light" };
    st->dev[1] = (ui_qh_device_t){ .present = true, .power_known = true, .power = false,
                                   .slot = 1, .generation = 3, .name = "桌面加湿器", .type = "humidifier" };
    st->dev[2] = (ui_qh_device_t){ .present = true, .power_known = true, .power = false,
                                   .slot = 2, .generation = 3, .name = "智能插座", .type = "outlet" };
}

int main(int argc, char **argv)
{
    const char *prefix = argc > 1 ? argv[1] : "/tmp/qh";
    s3_hd_canvas_t c;
    if (!s3_hd_canvas_init(&c, fb, S3_HD_WIDTH, S3_HD_HEIGHT, S3_HD_WIDTH)) return 1;
    ui_qh_state_t st;
    base_state(&st);

    char path[256];
    const ui_qh_page_t pages[3] = { UI_QH_PAGE_MUSIC, UI_QH_PAGE_QUICK, UI_QH_PAGE_MIJIA };
    const char *names[3] = { "music", "quick", "mijia" };
    for (int i = 0; i < 3; i++) {
        s3_hd_fill_rect(&c, 0, 0, S3_HD_WIDTH, S3_HD_HEIGHT, 0xF7BE);
        ui_qh_pages_render(&c, pages[i], &st, 0);
        snprintf(path, sizeof(path), "%s_%s.ppm", prefix, names[i]);
        write_ppm(path);
        printf("wrote %s\n", path);
    }

    /* Offline / pending / stale variants for the state matrix. */
    st.airplay_active = false;
    st.playing = false;
    st.stale = true;
    st.cmd_pending = true;
    st.dev[0].pending = true;
    st.rows = 3;
    s3_hd_fill_rect(&c, 0, 0, S3_HD_WIDTH, S3_HD_HEIGHT, 0xF7BE);
    ui_qh_pages_render(&c, UI_QH_PAGE_MUSIC, &st, 0);
    snprintf(path, sizeof(path), "%s_music_off.ppm", prefix);
    write_ppm(path);
    s3_hd_fill_rect(&c, 0, 0, S3_HD_WIDTH, S3_HD_HEIGHT, 0xF7BE);
    ui_qh_pages_render(&c, UI_QH_PAGE_MIJIA, &st, 0);
    snprintf(path, sizeof(path), "%s_mijia_stale.ppm", prefix);
    write_ppm(path);
    printf("wrote variants\n");
    return 0;
}
