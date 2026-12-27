#include <stdio.h>
#include "esp32_s3_szp.h"
#include "airplay_esp32.h"
#include "esp_timer.h"
#include "freertos/semphr.h"


static const char *TAG = "esp32_s3_szp";

/******************************************************************************/
/***************************  I2C ↓ *******************************************/
static i2c_master_bus_handle_t bsp_i2c_bus_handle = NULL;

esp_err_t bsp_i2c_init(void)
{
    const i2c_master_bus_config_t i2c_bus_config = {
        .clk_source = I2C_CLK_SRC_DEFAULT,
        .i2c_port = BSP_I2C_NUM,
        .scl_io_num = BSP_I2C_SCL,
        .sda_io_num = BSP_I2C_SDA,
        .glitch_ignore_cnt = 7,
        .flags.enable_internal_pullup = true,
    };

    return i2c_new_master_bus(&i2c_bus_config, &bsp_i2c_bus_handle);
}

// 暴露 I2C 主总线句柄（音频 codec 等设备复用同一条总线）
i2c_master_bus_handle_t bsp_i2c_get_bus(void)
{
    return bsp_i2c_bus_handle;
}

// 在I2C总线上挂载一个设备
esp_err_t bsp_i2c_add_device(uint8_t dev_addr, i2c_master_dev_handle_t *dev_handle)
{
    const i2c_device_config_t dev_cfg = {
        .dev_addr_length = I2C_ADDR_BIT_LEN_7,
        .device_address = dev_addr,
        .scl_speed_hz = BSP_I2C_FREQ_HZ,
    };

    return i2c_master_bus_add_device(bsp_i2c_bus_handle, &dev_cfg, dev_handle);
}
/***************************  I2C ↑  *******************************************/
/*******************************************************************************/


/*******************************************************************************/
/***************************  姿态传感器 QMI8658 ↓   ****************************/

static i2c_master_dev_handle_t qmi8658_dev_handle = NULL;

// 读取QMI8658寄存器的值
esp_err_t qmi8658_register_read(uint8_t reg_addr, uint8_t *data, size_t len)
{
    return i2c_master_transmit_receive(qmi8658_dev_handle, &reg_addr, 1, data, len, 1000);
}

// 给QMI8658的寄存器写值
esp_err_t qmi8658_register_write_byte(uint8_t reg_addr, uint8_t data)
{
    uint8_t write_buf[2] = {reg_addr, data};

    return i2c_master_transmit(qmi8658_dev_handle, write_buf, sizeof(write_buf), 1000);
}

// 初始化qmi8658
void qmi8658_init(void)
{
    uint8_t id = 0; // 芯片的ID号
    esp_err_t err = ESP_FAIL;

    if (qmi8658_dev_handle == NULL) {
        ESP_ERROR_CHECK(bsp_i2c_add_device(QMI8658_SENSOR_ADDR, &qmi8658_dev_handle));
    }

    /* WHO_AM_I 重试有限次：读不到就报错返回。原实现是 while 死循环，
     * IMU 不在/虚焊时会把整机启动卡死。 */
    for (int i = 0; i < 10 && id != 0x05; i++) {
        err = qmi8658_register_read(QMI8658_WHO_AM_I, &id, 1);
        if (id != 0x05) {
            vTaskDelay(pdMS_TO_TICKS(100));
        }
    }
    if (id != 0x05) {
        ESP_LOGE(TAG, "QMI8658 未响应：WHO_AM_I=0x%02x err=%s（自动旋转/手势不可用）",
                 id, esp_err_to_name(err));
        return;
    }
    ESP_LOGI(TAG, "QMI8658 WHO_AM_I=0x%02x", id);

    qmi8658_register_write_byte(QMI8658_RESET, 0xb0);  // 复位
    vTaskDelay(pdMS_TO_TICKS(30));                     // 数据手册要求 ≥15ms，留余量

    err  = qmi8658_register_write_byte(QMI8658_CTRL1, 0x40); // CTRL1 设置地址自动增加
    err |= qmi8658_register_write_byte(QMI8658_CTRL7, 0x03); // CTRL7 允许加速度和陀螺仪
    err |= qmi8658_register_write_byte(QMI8658_CTRL2, 0x95); // CTRL2 设置ACC 4g 250Hz
    err |= qmi8658_register_write_byte(QMI8658_CTRL3, 0xd5); // CTRL3 设置GRY 512dps 250Hz

    /* 回读校验：配置没写进去时数据寄存器永远是垃圾/不更新，必须能看见 */
    uint8_t c1 = 0, c2 = 0, c3 = 0, c7 = 0, st = 0;
    qmi8658_register_read(QMI8658_CTRL1, &c1, 1);
    qmi8658_register_read(QMI8658_CTRL2, &c2, 1);
    qmi8658_register_read(QMI8658_CTRL3, &c3, 1);
    qmi8658_register_read(QMI8658_CTRL7, &c7, 1);
    qmi8658_register_read(QMI8658_STATUS0, &st, 1);
    ESP_LOGI(TAG, "QMI8658 cfg: CTRL1=0x%02x CTRL2=0x%02x CTRL3=0x%02x CTRL7=0x%02x "
             "STATUS0=0x%02x（期望 40/95/d5/03）%s",
             c1, c2, c3, c7, st, err == ESP_OK ? "" : " [有写失败]");
}

// 读取加速度和陀螺仪寄存器值
void qmi8658_Read_AccAndGry(t_sQMI8658 *p)
{
    uint8_t status = 0;
    int16_t buf[6];
    static uint32_t s_ready_cnt, s_err_cnt, s_notready_cnt;
    static int64_t s_last_log_us = 0;

    /* 只要求 ACC 就绪（bit0）：转屏/摇晃都只用加速度 */
    esp_err_t e1 = qmi8658_register_read(QMI8658_STATUS0, &status, 1);
    if (e1 != ESP_OK || (status & 0x01) == 0) {
        s_notready_cnt++;
    } else {
        esp_err_t e2 = qmi8658_register_read(QMI8658_AX_L, (uint8_t *)buf, 12);
        if (e2 != ESP_OK) {
            s_err_cnt++;
        } else {
            p->acc_x = buf[0];
            p->acc_y = buf[1];
            p->acc_z = buf[2];
            p->gyr_x = buf[3];
            p->gyr_y = buf[4];
            p->gyr_z = buf[5];
            s_ready_cnt++;
        }
    }

    /* 异常时每 5s 一行诊断；正常时完全静默 */
    int64_t now = esp_timer_get_time();
    if (now - s_last_log_us > 5000000LL && (s_err_cnt || s_notready_cnt)) {
        s_last_log_us = now;
        ESP_LOGW(TAG, "QMI8658 读数异常：ok=%u read_err=%u not_ready=%u status=0x%02x err=%s",
                 (unsigned)s_ready_cnt, (unsigned)s_err_cnt, (unsigned)s_notready_cnt,
                 status, esp_err_to_name(e1));
        s_err_cnt = s_notready_cnt = 0;
    }
}

// 获取XYZ轴的倾角值
void qmi8658_fetch_angleFromAcc(t_sQMI8658 *p)
{
    float temp;

    qmi8658_Read_AccAndGry(p); // 读取加速度和陀螺仪的寄存器值
    // 根据寄存器值 计算倾角值 并把弧度转换成角度
    temp = (float)p->acc_x / sqrt( ((float)p->acc_y * (float)p->acc_y + (float)p->acc_z * (float)p->acc_z) );
    p->AngleX = atan(temp)*57.29578f; // 180/π=57.29578
    temp = (float)p->acc_y / sqrt( ((float)p->acc_x * (float)p->acc_x + (float)p->acc_z * (float)p->acc_z) );
    p->AngleY = atan(temp)*57.29578f; // 180/π=57.29578
    temp = sqrt( ((float)p->acc_x * (float)p->acc_x + (float)p->acc_y * (float)p->acc_y) ) / (float)p->acc_z;
    p->AngleZ = atan(temp)*57.29578f; // 180/π=57.29578
}
/***************************  姿态传感器 QMI8658 ↑  ****************************/
/*******************************************************************************/


/***********************************************************/
/***************    IO扩展芯片 ↓   *************************/

static i2c_master_dev_handle_t pca9557_dev_handle = NULL;

/* PCA9557 输出口是「读—改—写」组合事务：I2C 驱动的事务锁只能保护单次传输，
 * 不能保护读到写之间的窗口。LCD_CS/PA_EN/DVP_PWDN 三个 bit 必须共用同一把锁，
 * 并用影子值避免回读期间被其它任务改掉。 */
static SemaphoreHandle_t pca9557_lock = NULL;
static uint8_t pca9557_out_shadow = 0x05;   /* LCD_CS=1, PA_EN=0, DVP_PWDN=1 */

// 读取PCA9557寄存器的值
esp_err_t pca9557_register_read(uint8_t reg_addr, uint8_t *data, size_t len)
{
    return i2c_master_transmit_receive(pca9557_dev_handle, &reg_addr, 1, data, len, 1000);
}

// 给PCA9557的寄存器写值
esp_err_t pca9557_register_write_byte(uint8_t reg_addr, uint8_t data)
{
    uint8_t write_buf[2] = {reg_addr, data};

    return i2c_master_transmit(pca9557_dev_handle, write_buf, sizeof(write_buf), 1000);
}

// 初始化PCA9557 IO扩展芯片
void pca9557_init(void)
{
    if (pca9557_dev_handle == NULL) {
        ESP_ERROR_CHECK(bsp_i2c_add_device(PCA9557_SENSOR_ADDR, &pca9557_dev_handle));
    }
    if (pca9557_lock == NULL) {
        pca9557_lock = xSemaphoreCreateMutex();
    }
    // 写入控制引脚默认值 DVP_PWDN=1  PA_EN = 0  LCD_CS = 1
    pca9557_out_shadow = 0x05;
    pca9557_register_write_byte(PCA9557_OUTPUT_PORT, pca9557_out_shadow);
    // 把PCA9557芯片的IO1 IO1 IO2设置为输出 其它引脚保持默认的输入
    pca9557_register_write_byte(PCA9557_CONFIGURATION_PORT, 0xf8);
}

// 设置PCA9557芯片的某个IO引脚输出高低电平
esp_err_t pca9557_set_output_state(uint8_t gpio_bit, uint8_t level)
{
    esp_err_t res;

    if (pca9557_lock && xSemaphoreTake(pca9557_lock, pdMS_TO_TICKS(1000)) != pdTRUE) {
        return ESP_ERR_TIMEOUT;
    }

    uint8_t next = SET_BITS(pca9557_out_shadow, gpio_bit, level);
    res = pca9557_register_write_byte(PCA9557_OUTPUT_PORT, next);
    if (res == ESP_OK) {
        pca9557_out_shadow = next;
    }

    if (pca9557_lock) {
        xSemaphoreGive(pca9557_lock);
    }
    return res;
}

// 控制 PCA9557_LCD_CS 引脚输出高低电平 参数0输出低电平 参数1输出高电平 
void lcd_cs(uint8_t level)
{
    pca9557_set_output_state(LCD_CS_GPIO, level);
}

// 控制 PCA9557_PA_EN 引脚输出高低电平 参数0输出低电平 参数1输出高电平 
void pa_en(uint8_t level)
{
    pca9557_set_output_state(PA_EN_GPIO, level);
}

// 控制 PCA9557_DVP_PWDN 引脚输出高低电平 参数0输出低电平 参数1输出高电平 
void dvp_pwdn(uint8_t level)
{
    pca9557_set_output_state(DVP_PWDN_GPIO, level);
}

/***************    IO扩展芯片 ↑   *************************/
/***********************************************************/


/***********************************************************/
/****************    LCD显示屏 ↓   *************************/

// 背光PWM初始化
esp_err_t bsp_display_brightness_init(void)
{
    // Setup LEDC peripheral for PWM backlight control
    const ledc_channel_config_t LCD_backlight_channel = {
        .gpio_num = BSP_LCD_BACKLIGHT,
        .speed_mode = LEDC_LOW_SPEED_MODE,
        .channel = LCD_LEDC_CH,
        .intr_type = LEDC_INTR_DISABLE,
        .timer_sel = 0,
        .duty = 0,
        .hpoint = 0,
        .flags.output_invert = true
    };
    const ledc_timer_config_t LCD_backlight_timer = {
        .speed_mode = LEDC_LOW_SPEED_MODE,
        .duty_resolution = LEDC_TIMER_10_BIT,
        .timer_num = 0,
        .freq_hz = 5000,
        .clk_cfg = LEDC_AUTO_CLK
    };

    ESP_ERROR_CHECK(ledc_timer_config(&LCD_backlight_timer));
    ESP_ERROR_CHECK(ledc_channel_config(&LCD_backlight_channel));

    return ESP_OK;
}

// 背光亮度设置
esp_err_t bsp_display_brightness_set(int brightness_percent)
{
    if (brightness_percent > 100) {
        brightness_percent = 100;
    } else if (brightness_percent < 0) {
        brightness_percent = 0;
    }

    ESP_LOGD(TAG, "Setting LCD backlight: %d%%", brightness_percent);
    // LEDC resolution set to 10bits, thus: 100% = 1023
    uint32_t duty_cycle = (1023 * brightness_percent) / 100;
    ESP_ERROR_CHECK(ledc_set_duty(LEDC_LOW_SPEED_MODE, LCD_LEDC_CH, duty_cycle));
    ESP_ERROR_CHECK(ledc_update_duty(LEDC_LOW_SPEED_MODE, LCD_LEDC_CH));
    ESP_LOGD(TAG, "LEDC backlight written: channel=%d duty=%lu/1023",
             LCD_LEDC_CH, (unsigned long)duty_cycle);

    return ESP_OK;
}

// 关闭背光
esp_err_t bsp_display_backlight_off(void)
{
    return bsp_display_brightness_set(0);
}

// 打开背光 最亮
esp_err_t bsp_display_backlight_on(void)
{
    return bsp_display_brightness_set(100);
}

// 定义液晶屏句柄
static esp_lcd_panel_handle_t panel_handle = NULL;
esp_lcd_panel_io_handle_t io_handle = NULL; 
static esp_lcd_touch_handle_t tp;   // 触摸屏句柄
static lv_disp_t *disp;      // 指向液晶屏
static lv_indev_t *disp_indev = NULL; // 指向触摸屏

// 液晶屏初始化
esp_err_t bsp_display_new(void)
{
    esp_err_t ret = ESP_OK;
    // 背光初始化
    ESP_RETURN_ON_ERROR(bsp_display_brightness_init(), TAG, "Brightness init failed");
    // 初始化SPI总线
    ESP_LOGD(TAG, "Initialize SPI bus");
    const spi_bus_config_t buscfg = {
        .sclk_io_num = BSP_LCD_SPI_CLK,
        .mosi_io_num = BSP_LCD_SPI_MOSI,
        .miso_io_num = GPIO_NUM_NC,
        .quadwp_io_num = GPIO_NUM_NC,
        .quadhd_io_num = GPIO_NUM_NC,
        .max_transfer_sz = BSP_LCD_H_RES * BSP_LCD_V_RES * sizeof(uint16_t),
    };
    ESP_RETURN_ON_ERROR(spi_bus_initialize(BSP_LCD_SPI_NUM, &buscfg, SPI_DMA_CH_AUTO), TAG, "SPI init failed");
    // 液晶屏控制IO初始化
    ESP_LOGD(TAG, "Install panel IO");
    const esp_lcd_panel_io_spi_config_t io_config = {
        .dc_gpio_num = BSP_LCD_DC,
        .cs_gpio_num = BSP_LCD_SPI_CS,
        .pclk_hz = BSP_LCD_PIXEL_CLOCK_HZ,
        .lcd_cmd_bits = LCD_CMD_BITS,
        .lcd_param_bits = LCD_PARAM_BITS,
        .spi_mode = 2,
        /* 每个 flush 块（6 行 × 320 × 2B = 3.84KB）远小于 bus 的 max_transfer_sz，
         * 因此一次 flush 只产生 1 个 SPI 事务；队列深度 20 是给「双缓冲 + 连续整页
         * 重绘」留足回收余量，避免 tx_param 等待 inflight 时被误判为事务池耗尽。 */
        .trans_queue_depth = 20,
    };
    ESP_GOTO_ON_ERROR(esp_lcd_new_panel_io_spi((esp_lcd_spi_bus_handle_t)BSP_LCD_SPI_NUM, &io_config, &io_handle), err, TAG, "New panel IO failed");
    // 初始化液晶屏驱动芯片ST7789
    ESP_LOGD(TAG, "Install LCD driver");
    const esp_lcd_panel_dev_config_t panel_config = {
        .reset_gpio_num = BSP_LCD_RST,
        .rgb_ele_order = LCD_RGB_ELEMENT_ORDER_RGB,
        .bits_per_pixel = BSP_LCD_BITS_PER_PIXEL,
    };
    ESP_GOTO_ON_ERROR(esp_lcd_new_panel_st7789(io_handle, &panel_config, &panel_handle), err, TAG, "New panel failed");
    
    esp_lcd_panel_reset(panel_handle);  // 液晶屏复位
    lcd_cs(0);  // 拉低CS引脚
    esp_lcd_panel_init(panel_handle);  // 初始化配置寄存器
    esp_lcd_panel_invert_color(panel_handle, true); // 颜色反转
    esp_lcd_panel_swap_xy(panel_handle, true);  // 显示翻转 
    esp_lcd_panel_mirror(panel_handle, true, false); // 镜像

    return ret;

err:
    if (panel_handle) {
        esp_lcd_panel_del(panel_handle);
    }
    if (io_handle) {
        esp_lcd_panel_io_del(io_handle);
    }
    spi_bus_free(BSP_LCD_SPI_NUM);
    return ret;
}

// LCD显示初始化
esp_err_t bsp_lcd_init(void)
{
    esp_err_t ret = ESP_OK;

    
    ret = bsp_display_new(); // 液晶屏驱动初始化
    lcd_set_color(0x0000); // 设置整屏背景黑色
    ret = esp_lcd_panel_disp_on_off(panel_handle, true); // 打开液晶屏显示
    ret = bsp_display_backlight_on(); // 打开背光显示

    return  ret;
}

// 液晶屏初始化+添加LVGL接口
static lv_disp_t *bsp_display_lcd_init(void)
{
    /* 初始化液晶屏 */
    bsp_display_new(); // 液晶屏驱动初始化
    lcd_set_color(0xffff); // 设置整屏背景白色
    esp_lcd_panel_disp_on_off(panel_handle, true); // 打开液晶屏显示

    /* 液晶屏添加LVGL接口 */
    ESP_LOGD(TAG, "Add LCD screen");
    const lvgl_port_display_cfg_t disp_cfg = {
        .io_handle = io_handle,
        .panel_handle = panel_handle,
        /* 画缓冲必须放内部 DMA 内存：放 PSRAM 时 SPI DMA 要从 PSRAM 取数，
         * AirPlay 抖动缓冲/解码一忙就 `spi_master: DMA TX underflow`，传输失败后
         * flush 完成回调不再触发，LVGL 会死等 → 整个 UI 卡死（实测复现）。
         * 6 行 × 320 × 2B × 2 缓冲 = 7.68KB 内部 RAM（原 12 行 15.36KB）。
         * 为什么从「12 行 × 双缓冲（15.36KB）」缩到 6 行：真机内部 RAM 最紧时
         * 只剩 3.6KB（largest 1KB），audio_play / MQTT / DVP 任务全部 NO_MEM。
         * 仍保留双缓冲（一块送屏时另一块继续画）+ 内部 DMA 内存
         * （不回到 PSRAM DMA 那个卡死根因）。 */
        .buffer_size = BSP_LCD_H_RES * BSP_LCD_DRAW_BUF_HEIGHT,   // LVGL缓存大小
        .double_buffer = true, // 双缓冲：一块送屏时另一块继续画
        .hres = BSP_LCD_H_RES, // 液晶屏的宽
        .vres = BSP_LCD_V_RES, // 液晶屏的高
        .monochrome = false,  // 是否单色显示器
        /* Rotation的值必须和液晶屏初始化里面设置的 翻转 和 镜像 一样 */
        .rotation = {
            .swap_xy = true,  // 是否翻转
            .mirror_x = true, // x方向是否镜像
            .mirror_y = false, // y方向是否镜像
        },
        .flags = {
            .buff_dma = true,    // 内部 DMA 内存（与 spiram 互斥）
            .buff_spiram = false,
        }
    };

    return lvgl_port_add_disp(&disp_cfg);
}

// 触摸屏初始化
esp_err_t bsp_touch_new(esp_lcd_touch_handle_t *ret_touch)
{
    /* Initialize touch */
    esp_lcd_touch_config_t tp_cfg = {
        .x_max = BSP_LCD_V_RES,
        .y_max = BSP_LCD_H_RES,
        .rst_gpio_num = GPIO_NUM_NC, // Shared with LCD reset
        .int_gpio_num = GPIO_NUM_NC, 
        .levels = {
            .reset = 0,
            .interrupt = 0,
        },
        .flags = {
            .swap_xy = 1,
            .mirror_x = 1,
            .mirror_y = 0,
        },
    };
    esp_lcd_panel_io_handle_t tp_io_handle = NULL;
    esp_lcd_panel_io_i2c_config_t tp_io_config = ESP_LCD_TOUCH_IO_I2C_FT5x06_CONFIG();
    tp_io_config.scl_speed_hz = BSP_I2C_FREQ_HZ; // IDF v6 要求显式指定SCL频率 宏里没有默认值

    ESP_RETURN_ON_ERROR(esp_lcd_new_panel_io_i2c(bsp_i2c_bus_handle, &tp_io_config, &tp_io_handle), TAG, "");
    ESP_ERROR_CHECK(esp_lcd_touch_new_i2c_ft5x06(tp_io_handle, &tp_cfg, ret_touch));

    return ESP_OK;
}

// 触摸屏初始化+添加LVGL接口
static lv_indev_t *bsp_display_indev_init(lv_disp_t *disp)
{
    /* 初始化触摸屏 */
    ESP_ERROR_CHECK(bsp_touch_new(&tp));
    assert(tp);

    /* 添加LVGL接口 */
    const lvgl_port_touch_cfg_t touch_cfg = {
        .disp = disp,
        .handle = tp,
    };

    return lvgl_port_add_touch(&touch_cfg);
}

/*---------------- 屏幕方向（0°/180° 硬件镜像） ----------------*/

/* 0° 基准（与 bsp_display_lcd_init / bsp_touch_new 的初始化一致） */
#define BSP_MIRROR_X_0DEG   true
#define BSP_MIRROR_Y_0DEG   false

esp_lcd_touch_handle_t bsp_touch_get_handle(void)
{
    return tp;
}

esp_err_t bsp_display_set_rotation(int deg)
{
    if (panel_handle == NULL) {
        return ESP_ERR_INVALID_STATE;
    }
    if (deg != 0 && deg != 180) {
        return ESP_ERR_NOT_SUPPORTED;   /* 竖屏 240×320 不支持（固定版式） */
    }

    /* 180° = 相对 0° 同时翻转 X/Y 镜像（MADCTL 的 MX/MY），像素在面板内硬件翻转，
     * LVGL 侧分辨率/坐标系完全不变，零额外开销。 */
    bool mx = BSP_MIRROR_X_0DEG;
    bool my = BSP_MIRROR_Y_0DEG;
    if (deg == 180) {
        mx = !mx;
        my = !my;
    }

    /* 切镜像只改 MADCTL，不会让面板里的旧 GRAM 内容消失。LVGL 只重绘脏区，
     * 如果这里只改镜像，屏幕上会出现「上半屏新内容 + 下半屏倒置旧内容」。
     * 因此必须在 LVGL 锁内改镜像，然后整屏标脏并立即重绘一次。
     * 锁同时保证 SPI flush 不在切换瞬间进行；镜像命令会排在已有传输之后。 */
    if (!lvgl_port_lock(0)) {
        ESP_LOGE(TAG, "rotation: cannot take LVGL lock");
        return ESP_ERR_TIMEOUT;
    }

    esp_err_t err = esp_lcd_panel_mirror(panel_handle, mx, my);
    if (err != ESP_OK) {
        lvgl_port_unlock();
        ESP_LOGE(TAG, "panel mirror failed: %s", esp_err_to_name(err));
        return err;
    }

    /* 触摸必须同步翻转，否则「屏转了但触点还是反的」。
     * 触摸驱动的 mirror 语义与初始化 flags 一致（swap_xy=1, mirror_x=1, mirror_y=0）。 */
    if (tp) {
        esp_lcd_touch_set_mirror_x(tp, mx);
        esp_lcd_touch_set_mirror_y(tp, my);
    }

    /* 全屏标脏 + 同步刷新：把旧方向留下的所有像素覆盖掉。
     * 这一步在调用者任务里执行（持有递归 LVGL 锁），不改变 LVGL 单线程纪律。 */
    lv_obj_invalidate(lv_scr_act());
    lv_refr_now(NULL);

    lvgl_port_unlock();

    ESP_LOGI(TAG, "display rotation -> %d deg (panel mirror x=%d y=%d, touch synced, full redraw)",
             deg, (int)mx, (int)my);
    return ESP_OK;
}

// 开发板显示初始化
void bsp_lvgl_start(void)
{
    /* 初始化LVGL —— 显式绑核：LVGL 归 Core 0（UI 核），优先级提到 5，
     * 避免与 Core 1 上的 AirPlay 收包/解码/播放任务互相抢占。
     * 说明见 README「任务绑核拓扑」。 */
    lvgl_port_cfg_t lvgl_cfg = ESP_LVGL_PORT_INIT_CONFIG();
    lvgl_cfg.task_priority = 5;
    lvgl_cfg.task_affinity = 0;
    lvgl_cfg.task_stack = 6144;      /* 原 4096：图片缩放 + 中文字体渲染更保险 */
    /* esp_lvgl_port 把 lv_timer_handler() 返回的 1ms 当作可长睡信号；
     * 默认 500ms 上限会让 20ms 的 UI 队列定时器规律性停顿约 500ms。
     * 将最长睡眠压到一个 FreeRTOS tick，定时器仍由 LVGL 的返回值正常调度。 */
    lvgl_cfg.task_max_sleep_ms = 10;
    ESP_ERROR_CHECK(lvgl_port_init(&lvgl_cfg));
    ESP_LOGI(TAG, "LVGL task pinned to core %d (prio %d, stack %d)",
             lvgl_cfg.task_affinity, lvgl_cfg.task_priority, lvgl_cfg.task_stack);

    /* 初始化液晶屏 并添加LVGL接口 */
    disp = bsp_display_lcd_init();
    ESP_LOGI(TAG, "LVGL draw buffers: %d lines x %d px, double-buffered, internal DMA RAM (%u B total)",
             BSP_LCD_DRAW_BUF_HEIGHT, BSP_LCD_H_RES,
             (unsigned)(BSP_LCD_H_RES * BSP_LCD_DRAW_BUF_HEIGHT * 2 * 2));
    ESP_LOGI(TAG, "LCD SPI: %d MHz, flush chunk %d B, trans_queue_depth 20, max_transfer %d B",
             BSP_LCD_PIXEL_CLOCK_HZ / 1000000,
             BSP_LCD_H_RES * BSP_LCD_DRAW_BUF_HEIGHT * 2,
             BSP_LCD_H_RES * BSP_LCD_V_RES * 2);
    ESP_LOGI(TAG, "internal heap after LVGL buffers: %u B free (largest %u B)",
             (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL),
             (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL));

    /* 初始化触摸屏 并添加LVGL接口 */
    disp_indev = bsp_display_indev_init(disp);

    /* 打开液晶屏背光 */
    bsp_display_backlight_on();

}

// 显示图片
void lcd_draw_pictrue(int x_start, int y_start, int x_end, int y_end, const unsigned char *gImage)
{
    // 分配内存 分配了需要的字节大小 且指定在外部SPIRAM中分配
    size_t pixels_byte_size = (x_end - x_start)*(y_end - y_start) * 2;
    uint16_t *pixels = (uint16_t *)heap_caps_malloc(pixels_byte_size, MALLOC_CAP_8BIT | MALLOC_CAP_SPIRAM);
    if (NULL == pixels)
    {
        ESP_LOGE(TAG, "Memory for bitmap is not enough");
        return;
    }
    memcpy(pixels, gImage, pixels_byte_size);  // 把图片数据拷贝到内存
    esp_lcd_panel_draw_bitmap(panel_handle, x_start, y_start, x_end, y_end, (uint16_t *)pixels); // 显示整张图片数据
    heap_caps_free(pixels);  // 释放内存
}

// 设置液晶屏颜色
void lcd_set_color(uint16_t color)
{
    // 分配内存 这里分配了液晶屏一行数据需要的大小
    uint16_t *buffer = (uint16_t *)heap_caps_malloc(BSP_LCD_H_RES * sizeof(uint16_t), MALLOC_CAP_8BIT | MALLOC_CAP_SPIRAM);
    
    if (NULL == buffer)
    {
        ESP_LOGE(TAG, "Memory for bitmap is not enough");
    }
    else
    {
        for (size_t i = 0; i < BSP_LCD_H_RES; i++) // 给缓存中放入颜色数据
        {
            buffer[i] = color;
        }
        for (int y = 0; y < 240; y++) // 显示整屏颜色
        {
            esp_lcd_panel_draw_bitmap(panel_handle, 0, y, 320, y+1, buffer);
        }
        free(buffer); // 释放内存
    }
}
/***************    LCD显示屏 ↑   *************************/
/***********************************************************/



/***********************************************************/
/*********************    音频 ↓   *************************/
/* 移植自例程 14-handheld：ES8311(播放, 8位地址0x30) + ES7210(四麦, 8位地址0x82)
 * I2C 部分改用 IDF v6 i2c_master 总线句柄（audio_codec_i2c_cfg_t.bus_handle），
 * esp_codec_dev 内部会 addr>>1 转成 7 位地址再挂到总线上。 */
static esp_codec_dev_handle_t play_dev_handle = NULL;    // 喇叭(ES8311)句柄
static esp_codec_dev_handle_t record_dev_handle = NULL;  // 麦克风(ES7210)句柄

static i2s_chan_handle_t i2s_tx_chan = NULL; // I2S 发送通道
static i2s_chan_handle_t i2s_rx_chan = NULL; // I2S 接收通道
static const audio_codec_data_if_t *i2s_data_if = NULL;  // codec 数据接口

// I2S 总线初始化（TX/RX 共用时钟脚）
static esp_err_t bsp_audio_init(void)
{
    esp_err_t ret = ESP_FAIL;
    if (i2s_tx_chan && i2s_rx_chan) {
        return ESP_OK;  // 已初始化
    }

    i2s_chan_config_t chan_cfg = I2S_CHANNEL_DEFAULT_CONFIG(BSP_I2S_NUM, I2S_ROLE_MASTER);
    /* TX/RX 共用这组参数：6×384 提供约 52.2ms 余量，内部 DMA 合计
     * 18432B，比旧 6×240 仅增加 6912B，给会话任务栈保留内部 RAM。 */
    chan_cfg.dma_desc_num = AIRPLAY_I2S_DMA_DESC_NUM;
    chan_cfg.dma_frame_num = AIRPLAY_I2S_DMA_FRAME_NUM;
    chan_cfg.auto_clear = true; // 自动清 DMA 残留数据
    ESP_ERROR_CHECK(i2s_new_channel(&chan_cfg, &i2s_tx_chan, &i2s_rx_chan));

    const i2s_std_config_t std_cfg_default = {
        .clk_cfg  = I2S_STD_CLK_DEFAULT_CONFIG(16000),   // 默认 16kHz
        .slot_cfg = I2S_STD_PHILIPS_SLOT_DEFAULT_CONFIG(16, I2S_SLOT_MODE_STEREO), // 16bit 双通道
        .gpio_cfg = {
            .mclk = GPIO_I2S_MCLK,
            .bclk = GPIO_I2S_SCLK,
            .ws   = GPIO_I2S_LRCK,
            .dout = GPIO_I2S_DOUT,
            .din  = GPIO_I2S_SDIN,
        },
    };

    ESP_GOTO_ON_ERROR(i2s_channel_init_std_mode(i2s_tx_chan, &std_cfg_default), err, TAG, "I2S tx init failed");
    ESP_GOTO_ON_ERROR(i2s_channel_enable(i2s_tx_chan), err, TAG, "I2S tx enable failed");
    ESP_GOTO_ON_ERROR(i2s_channel_init_std_mode(i2s_rx_chan, &std_cfg_default), err, TAG, "I2S rx init failed");
    ESP_GOTO_ON_ERROR(i2s_channel_enable(i2s_rx_chan), err, TAG, "I2S rx enable failed");

    audio_codec_i2s_cfg_t i2s_cfg = {
        .port = BSP_I2S_NUM,
        .rx_handle = i2s_rx_chan,
        .tx_handle = i2s_tx_chan,
    };
    i2s_data_if = audio_codec_new_i2s_data(&i2s_cfg);
    if (i2s_data_if == NULL) {
        goto err;
    }

    ESP_LOGI(TAG, "[mem] I2S DMA ready: internal=%u B (largest %u B)",
             (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL),
             (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL));
    return ESP_OK;

err:
    if (i2s_tx_chan) {
        i2s_del_channel(i2s_tx_chan);
        i2s_tx_chan = NULL;
    }
    if (i2s_rx_chan) {
        i2s_del_channel(i2s_rx_chan);
        i2s_rx_chan = NULL;
    }
    return ret;
}

// 初始化音频输出芯片 ES8311
static esp_codec_dev_handle_t bsp_audio_codec_speaker_init(void)
{
    if (i2s_data_if == NULL) {
        ESP_ERROR_CHECK(bsp_audio_init());
    }
    assert(i2s_data_if);

    const audio_codec_gpio_if_t *gpio_if = audio_codec_new_gpio();

    audio_codec_i2c_cfg_t i2c_cfg = {
        .addr = ES8311_CODEC_DEFAULT_ADDR,   // 0x30（8位地址，内部>>1得0x18）
        .bus_handle = bsp_i2c_get_bus(),     // 复用 BSP 已建好的 i2c_master 总线
    };
    const audio_codec_ctrl_if_t *i2c_ctrl_if = audio_codec_new_i2c_ctrl(&i2c_cfg);
    assert(i2c_ctrl_if);

    esp_codec_dev_hw_gain_t gain = {
        .pa_voltage = 5.0,
        .codec_dac_voltage = 3.3,
    };

    es8311_codec_cfg_t es8311_cfg = {
        .ctrl_if = i2c_ctrl_if,
        .gpio_if = gpio_if,
        .codec_mode = ESP_CODEC_DEV_WORK_MODE_DAC,
        .pa_pin = GPIO_PWR_CTRL,   // PA 使能经 PCA9557，此处不占 GPIO
        .pa_reverted = false,
        .master_mode = false,
        .use_mclk = true,
        .digital_mic = false,
        .invert_mclk = false,
        .invert_sclk = false,
        .hw_gain = gain,
    };
    const audio_codec_if_t *es8311_dev = es8311_codec_new(&es8311_cfg);
    assert(es8311_dev);

    esp_codec_dev_cfg_t codec_dev_cfg = {
        .dev_type = ESP_CODEC_DEV_TYPE_OUT,
        .codec_if = es8311_dev,
        .data_if = i2s_data_if,
    };
    return esp_codec_dev_new(&codec_dev_cfg);
}

// 初始化音频输入芯片 ES7210（四麦）
static esp_codec_dev_handle_t bsp_audio_codec_microphone_init(void)
{
    if (i2s_data_if == NULL) {
        ESP_ERROR_CHECK(bsp_audio_init());
    }
    assert(i2s_data_if);

    audio_codec_i2c_cfg_t i2c_cfg = {
        .addr = 0x82,                       // ES7210 8位地址（>>1 = 0x41）
        .bus_handle = bsp_i2c_get_bus(),
    };
    const audio_codec_ctrl_if_t *i2c_ctrl_if = audio_codec_new_i2c_ctrl(&i2c_cfg);
    assert(i2c_ctrl_if);

    es7210_codec_cfg_t es7210_cfg = {
        .ctrl_if = i2c_ctrl_if,
        .mic_selected = ES7210_SEL_MIC1 | ES7210_SEL_MIC2 | ES7210_SEL_MIC3 | ES7210_SEL_MIC4,
    };
    const audio_codec_if_t *es7210_dev = es7210_codec_new(&es7210_cfg);
    assert(es7210_dev);

    esp_codec_dev_cfg_t codec_es7210_dev_cfg = {
        .dev_type = ESP_CODEC_DEV_TYPE_IN,
        .codec_if = es7210_dev,
        .data_if = i2s_data_if,
    };
    return esp_codec_dev_new(&codec_es7210_dev_cfg);
}

// 设置采样率/位宽/通道（播放与录音一起重配）
esp_err_t bsp_codec_set_fs(uint32_t rate, uint32_t bits_cfg, i2s_slot_mode_t ch)
{
    esp_err_t ret = ESP_OK;

    esp_codec_dev_sample_info_t fs = {
        .sample_rate = rate,
        .channel = ch,
        .bits_per_sample = bits_cfg,
    };

    if (play_dev_handle) {
        ret = esp_codec_dev_close(play_dev_handle);
    }
    if (record_dev_handle) {
        ret |= esp_codec_dev_close(record_dev_handle);
        ret |= esp_codec_dev_set_in_gain(record_dev_handle, CODEC_DEFAULT_ADC_VOLUME);
    }

    if (play_dev_handle) {
        ret |= esp_codec_dev_open(play_dev_handle, &fs);
    }
    if (record_dev_handle) {
        ret |= esp_codec_dev_open(record_dev_handle, &fs);
    }
    return ret;
}

// 音频芯片初始化：ES8311 播放 + ES7210 录音
esp_err_t bsp_codec_init(void)
{
    play_dev_handle = bsp_audio_codec_speaker_init();
    assert((play_dev_handle) && "play_dev_handle not initialized");

    record_dev_handle = bsp_audio_codec_microphone_init();
    assert((record_dev_handle) && "record_dev_handle not initialized");

    bsp_codec_set_fs(CODEC_DEFAULT_SAMPLE_RATE, CODEC_DEFAULT_BIT_WIDTH, CODEC_DEFAULT_CHANNEL);
    esp_codec_dev_set_out_vol(play_dev_handle, VOLUME_DEFAULT);

    return ESP_OK;
}

// 播放（PCM 写入 I2S）
esp_err_t bsp_i2s_write(void *audio_buffer, size_t len, size_t *bytes_written, uint32_t timeout_ms)
{
    esp_err_t ret = esp_codec_dev_write(play_dev_handle, audio_buffer, len);
    *bytes_written = len;
    return ret;
}

/*---------------- I2S 仲裁接口 ----------------*/

// BSP 拥有的 I2S TX 句柄（AirPlay 直接写它，避免同一端口出现第二个 TX channel）
i2s_chan_handle_t bsp_i2s_get_tx_handle(void)
{
    return i2s_tx_chan;
}

// 裸写 I2S TX（绕过 esp_codec_dev 的格式缓存，AirPlay 播放任务用）
esp_err_t bsp_i2s_write_raw(const void *buf, size_t len, size_t *written, uint32_t timeout_ms)
{
    if (i2s_tx_chan == NULL) {
        return ESP_ERR_INVALID_STATE;
    }
    size_t w = 0;
    esp_err_t ret = i2s_channel_write(i2s_tx_chan, buf, len, &w, timeout_ms);
    if (written) {
        *written = w;
    }
    return ret;
}

// 只重配播放口（ES8311 + I2S TX）：先关再开，让时钟槽位与采样率一起切过去。
// 注意：RX 与 TX 在 I2S1 上是全双工对，共享 BCK/WS——切 TX 时钟前必须先关录音口
// （见 bsp_codec_mic_enable），否则 esp_codec_dev 会以「两侧采样率冲突」拒绝。
/* esp_codec_dev 的 open 路径会对"刚被 close 的通道"再 disable 一次，IDF 会打
 * `i2s_common: i2s_channel_disable: the channel has not been enabled yet`。
 * 这是组件的既定行为、返回码我们已单独处理，属于无害噪声：只在重配窗口里
 * 临时把该 tag 静音，窗口外仍保留正常错误输出。 */
static void i2s_disable_log_quiet(bool quiet)
{
    esp_log_level_set("i2s_common", quiet ? ESP_LOG_NONE : ESP_LOG_ERROR);
}

esp_err_t bsp_codec_set_out_fs(uint32_t rate, uint32_t bits, i2s_slot_mode_t ch)
{
    if (play_dev_handle == NULL) {
        return ESP_ERR_INVALID_STATE;
    }
    esp_codec_dev_sample_info_t fs = {
        .sample_rate = rate,
        .channel = ch,
        .bits_per_sample = bits,
    };
    /* ES8311 走 I2C，与触摸/IMU 共用总线，会话切换时偶发一次写失败
     * （真机日志见过 `I2C_If: Fail to write to dev 30`）。这里重试一次，
     * 比把 codec 停在半配置状态稳。 */
    esp_err_t err = ESP_FAIL;
    i2s_disable_log_quiet(true);
    for (int attempt = 0; attempt < 2; attempt++) {
        esp_codec_dev_close(play_dev_handle);
        err = esp_codec_dev_open(play_dev_handle, &fs);
        if (err == ESP_OK) {
            break;
        }
        ESP_LOGW(TAG, "播放口切 %uHz 失败（第 %d 次）：%s", (unsigned)rate,
                 attempt + 1, esp_err_to_name(err));
        vTaskDelay(pdMS_TO_TICKS(5));
    }
    i2s_disable_log_quiet(false);
    return err;
}

// 开/关录音口（ES7210 + I2S RX）
esp_err_t bsp_codec_mic_enable(bool enable, uint32_t rate)
{
    if (record_dev_handle == NULL) {
        return ESP_ERR_INVALID_STATE;
    }
    if (!enable) {
        i2s_disable_log_quiet(true);
        esp_err_t e = esp_codec_dev_close(record_dev_handle);
        i2s_disable_log_quiet(false);
        return e;
    }
    esp_codec_dev_sample_info_t fs = {
        .sample_rate = rate,
        .channel = ADC_I2S_CHANNEL,
        .bits_per_sample = CODEC_DEFAULT_BIT_WIDTH,
    };
    i2s_disable_log_quiet(true);
    esp_codec_dev_close(record_dev_handle);
    esp_err_t ret = esp_codec_dev_open(record_dev_handle, &fs);
    i2s_disable_log_quiet(false);
    esp_codec_dev_set_in_gain(record_dev_handle, CODEC_DEFAULT_ADC_VOLUME);
    return ret;
}

// 设置静音与否
esp_err_t bsp_codec_mute_set(bool enable)
{
    return esp_codec_dev_set_out_mute(play_dev_handle, enable);
}

// 设置喇叭音量 0~100
esp_err_t bsp_codec_volume_set(int volume, int *volume_set)
{
    esp_err_t ret = esp_codec_dev_set_out_vol(play_dev_handle, volume);
    ESP_LOGI(TAG, "ES8311 volume written: volume=%d result=%s", volume, esp_err_to_name(ret));
    if (volume_set) {
        *volume_set = volume;
    }
    return ret;
}

// 获取 MIC 通道数
int bsp_get_feed_channel(void)
{
    return ADC_I2S_CHANNEL;
}

// 读取麦克风数据（is_get_raw_channel=false 时重排成 esp-sr 需要的 3 通道顺序）
esp_err_t bsp_get_feed_data(bool is_get_raw_channel, int16_t *buffer, int buffer_len)
{
    esp_err_t ret = esp_codec_dev_read(record_dev_handle, (void *)buffer, buffer_len);

    if (!is_get_raw_channel) {
        int audio_chunksize = buffer_len / (sizeof(int16_t) * ADC_I2S_CHANNEL);
        for (int i = 0; i < audio_chunksize; i++) {
            int16_t ref = buffer[4 * i + 0];
            buffer[3 * i + 0] = buffer[4 * i + 1];
            buffer[3 * i + 1] = buffer[4 * i + 3];
            buffer[3 * i + 2] = ref;
        }
    }

    return ret;
}
/*********************    音频 ↑   *************************/
/***********************************************************/
