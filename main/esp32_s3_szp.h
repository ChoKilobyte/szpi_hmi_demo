#pragma once

#include <string.h>
#include "math.h"
#include "esp_err.h"
#include "esp_log.h"
#include "esp_check.h"
#include "driver/i2c_master.h"
#include "driver/spi_master.h"
#include "driver/ledc.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "esp_lcd_types.h"
#include "esp_lcd_panel_io.h"
#include "esp_lcd_io_i2c.h"
#include "esp_lcd_panel_vendor.h"
#include "esp_lcd_panel_ops.h"
#include "esp_lcd_touch_ft5x06.h"
#include "esp_lvgl_port.h"

#include "esp_codec_dev.h"
#include "esp_codec_dev_defaults.h"
#include "driver/i2s_std.h"

/******************************************************************************/
/***************************  I2C ↓ *******************************************/
#define BSP_I2C_SDA           (GPIO_NUM_1)   // SDA引脚
#define BSP_I2C_SCL           (GPIO_NUM_2)   // SCL引脚

#define BSP_I2C_NUM           (0)            // I2C外设
#define BSP_I2C_FREQ_HZ       100000         // 100kHz

esp_err_t bsp_i2c_init(void);   // 初始化I2C接口

/* 在 BSP 的 I2C0 总线上临时挂载一个设备（调用方负责 i2c_master_bus_rm_device）。
 * 摄像头适配层用它做上电后的 PID 探测；正式 SCCB 事务仍由 esp_video 持有。 */
esp_err_t bsp_i2c_add_device(uint8_t dev_addr, i2c_master_dev_handle_t *dev_handle);
/***************************  I2C ↑  *******************************************/
/*******************************************************************************/


/*******************************************************************************/
/***************************  姿态传感器 QMI8658 ↓   ****************************/
#define  QMI8658_SENSOR_ADDR       0x6A   // QMI8658 I2C地址

// QMI8658寄存器地址
enum qmi8658_reg
{
    QMI8658_WHO_AM_I,
    QMI8658_REVISION_ID,
    QMI8658_CTRL1,
    QMI8658_CTRL2,
    QMI8658_CTRL3,
    QMI8658_CTRL4,
    QMI8658_CTRL5,
    QMI8658_CTRL6,
    QMI8658_CTRL7,
    QMI8658_CTRL8,
    QMI8658_CTRL9,
    QMI8658_CATL1_L,
    QMI8658_CATL1_H,
    QMI8658_CATL2_L,
    QMI8658_CATL2_H,
    QMI8658_CATL3_L,
    QMI8658_CATL3_H,
    QMI8658_CATL4_L,
    QMI8658_CATL4_H,
    QMI8658_FIFO_WTM_TH,
    QMI8658_FIFO_CTRL,
    QMI8658_FIFO_SMPL_CNT,
    QMI8658_FIFO_STATUS,
    QMI8658_FIFO_DATA,
    QMI8658_STATUSINT = 45,
    QMI8658_STATUS0,
    QMI8658_STATUS1,
    QMI8658_TIMESTAMP_LOW,
    QMI8658_TIMESTAMP_MID,
    QMI8658_TIMESTAMP_HIGH,
    QMI8658_TEMP_L,
    QMI8658_TEMP_H,
    QMI8658_AX_L,
    QMI8658_AX_H,
    QMI8658_AY_L,
    QMI8658_AY_H,
    QMI8658_AZ_L,
    QMI8658_AZ_H,
    QMI8658_GX_L,
    QMI8658_GX_H,
    QMI8658_GY_L,
    QMI8658_GY_H,
    QMI8658_GZ_L,
    QMI8658_GZ_H,
    QMI8658_COD_STATUS = 70,
    QMI8658_dQW_L = 73,
    QMI8658_dQW_H,
    QMI8658_dQX_L,
    QMI8658_dQX_H,
    QMI8658_dQY_L,
    QMI8658_dQY_H,
    QMI8658_dQZ_L,
    QMI8658_dQZ_H,
    QMI8658_dVX_L,
    QMI8658_dVX_H,
    QMI8658_dVY_L,
    QMI8658_dVY_H,
    QMI8658_dVZ_L,
    QMI8658_dVZ_H,
    QMI8658_TAP_STATUS = 89,
    QMI8658_STEP_CNT_LOW,
    QMI8658_STEP_CNT_MIDL,
    QMI8658_STEP_CNT_HIGH,
    QMI8658_RESET = 96
};

// 倾角结构体
typedef struct{
    int16_t acc_x;
	int16_t acc_y;
	int16_t acc_z;
	int16_t gyr_x;
	int16_t gyr_y;
	int16_t gyr_z;
	float AngleX;
	float AngleY;
	float AngleZ;
}t_sQMI8658;

void qmi8658_init(void);  // QMI8658初始化
void qmi8658_fetch_angleFromAcc(t_sQMI8658 *p);  // 获取倾角

/***************************  姿态传感器 QMI8658 ↑  ****************************/
/*******************************************************************************/

/******************************************************************************/
/***************************   I2S 音频 ↓    **********************************/
/* I2S1：MCLK=38 BCK=14 WS=13 DOUT=45(ES8311 播放) SDIN=12(ES7210 四麦) */
#define BSP_I2S_NUM         I2S_NUM_1
#define GPIO_I2S_LRCK       (GPIO_NUM_13)
#define GPIO_I2S_MCLK       (GPIO_NUM_38)
#define GPIO_I2S_SCLK       (GPIO_NUM_14)
#define GPIO_I2S_SDIN       (GPIO_NUM_12)
#define GPIO_I2S_DOUT       (GPIO_NUM_45)
#define GPIO_PWR_CTRL       (GPIO_NUM_NC)   /* PA 使能走 PCA9557，不用 GPIO */

#define ADC_I2S_CHANNEL              (4)      /* ES7210 四麦 */
#define VOLUME_DEFAULT               (70)     /* 默认音量 0~100 */
#define CODEC_DEFAULT_SAMPLE_RATE    (16000)
#define CODEC_DEFAULT_BIT_WIDTH      (16)
#define CODEC_DEFAULT_ADC_VOLUME     (24.0)
#define CODEC_DEFAULT_CHANNEL        (2)

/* 音频初始化与播放/录音接口（移植自例程14，I2C 改用 v6 i2c_master 总线句柄） */
esp_err_t bsp_codec_init(void);
esp_err_t bsp_i2s_write(void *audio_buffer, size_t len, size_t *bytes_written, uint32_t timeout_ms);
esp_err_t bsp_codec_set_fs(uint32_t rate, uint32_t bits_cfg, i2s_slot_mode_t ch);
esp_err_t bsp_codec_mute_set(bool enable);
esp_err_t bsp_codec_volume_set(int volume, int *volume_set);
int bsp_get_feed_channel(void);
esp_err_t bsp_get_feed_data(bool is_get_raw_channel, int16_t *buffer, int buffer_len);

/* 暴露 I2C 主总线句柄（音频 codec 复用同一条总线） */
i2c_master_bus_handle_t bsp_i2c_get_bus(void);

/* 暴露触摸句柄（屏幕旋转时同步翻转触摸坐标） */
esp_lcd_touch_handle_t bsp_touch_get_handle(void);

/* 设置屏幕方向：0° / 180°（硬件镜像，分辨率不变；触摸坐标同步翻转）。
 * 90/270 需要 240×320 视口，本工程 UI 是固定 320×240 版式，不支持。 */
esp_err_t bsp_display_set_rotation(int deg);

/*---------------- I2S 仲裁接口（AirPlay 与提示音共用一个 TX） ----------------
 * 同一 I2S 端口只能有一个 TX channel：AirPlay 不再自建通道，改为借用 BSP 的
 * TX 句柄；采样率切换由 BSP 统一负责（含 ES8311 重配），见 README「I2S 仲裁」。 */
i2s_chan_handle_t bsp_i2s_get_tx_handle(void);          /* BSP 的 I2S1 TX 句柄 */
esp_err_t bsp_i2s_write_raw(const void *buf, size_t len, size_t *written, uint32_t timeout_ms);
esp_err_t bsp_codec_set_out_fs(uint32_t rate, uint32_t bits, i2s_slot_mode_t ch);  /* 只重配播放口 */
esp_err_t bsp_codec_mic_enable(bool enable, uint32_t rate);                        /* 开/关录音口 */
/***************************   I2S 音频 ↑    **********************************/
/*******************************************************************************/


/***********************************************************/
/***************    IO扩展芯片 ↓   *************************/
#define PCA9557_INPUT_PORT              0x00
#define PCA9557_OUTPUT_PORT             0x01
#define PCA9557_POLARITY_INVERSION_PORT 0x02
#define PCA9557_CONFIGURATION_PORT      0x03

#define LCD_CS_GPIO                 BIT(0)    // PCA9557_GPIO_NUM_1
#define PA_EN_GPIO                  BIT(1)    // PCA9557_GPIO_NUM_2
#define DVP_PWDN_GPIO               BIT(2)    // PCA9557_GPIO_NUM_3

#define PCA9557_SENSOR_ADDR             0x19        /*!< Slave address of the MPU9250 sensor */

#define SET_BITS(_m, _s, _v)  ((_v) ? (_m)|((_s)) : (_m)&~((_s)))

void pca9557_init(void);
void lcd_cs(uint8_t level);
void pa_en(uint8_t level);
void dvp_pwdn(uint8_t level);
/***************    IO扩展芯片 ↑   *************************/
/***********************************************************/


/***********************************************************/
/****************    LCD显示屏 ↓   *************************/
#define BSP_LCD_PIXEL_CLOCK_HZ     (80 * 1000 * 1000)
#define BSP_LCD_SPI_NUM            (SPI3_HOST)
#define LCD_CMD_BITS               (8)
#define LCD_PARAM_BITS             (8)
#define BSP_LCD_BITS_PER_PIXEL     (16)
#define LCD_LEDC_CH          LEDC_CHANNEL_0

#define BSP_LCD_H_RES              (320)
#define BSP_LCD_V_RES              (240)

#define BSP_LCD_SPI_MOSI      (GPIO_NUM_40)
#define BSP_LCD_SPI_CLK       (GPIO_NUM_41)
#define BSP_LCD_SPI_CS        (GPIO_NUM_NC)
#define BSP_LCD_DC            (GPIO_NUM_39)
#define BSP_LCD_RST           (GPIO_NUM_NC)
#define BSP_LCD_BACKLIGHT     (GPIO_NUM_42)  

/* 6 行 × 320 × 2B = 3.84KB/块，双缓冲合计 7.68KB 内部 DMA RAM。
 * 12 行双缓冲要 15.36KB，真机内部 RAM 最紧时连 4KB 任务栈都建不起来。 */
#define BSP_LCD_DRAW_BUF_HEIGHT    (6)

esp_err_t bsp_display_brightness_init(void);
esp_err_t bsp_display_brightness_set(int brightness_percent);
esp_err_t bsp_display_backlight_off(void);
esp_err_t bsp_display_backlight_on(void);
esp_err_t bsp_lcd_init(void);
void lcd_set_color(uint16_t color);
void lcd_draw_pictrue(int x_start, int y_start, int x_end, int y_end, const unsigned char *gImage);
void bsp_lvgl_start(void);
/***************    LCD显示屏 ↑   *************************/
/***********************************************************/


/***********************************************************/
/****************    摄像头 ↓   ****************************/
/* GC0308 DVP（架构文档《架构_摄像头环境光.md》§2.1）：这里是引脚唯一来源。
 * 采集由 esp_video 的 /dev/video2 完成；本 BSP 只负责上电/PWDN 与共享 I2C0。 */
#define BSP_CAM_SCCB_ADDR       (0x21)       /* GC0308 7 位地址 */
#define BSP_CAM_PID_REG         (0x00)       /* 芯片 ID 寄存器 */
#define BSP_CAM_PID_EXPECTED    (0x9B)       /* GC0308 PID */

#define BSP_CAM_XCLK            (GPIO_NUM_5)
#define BSP_CAM_PCLK            (GPIO_NUM_7)
#define BSP_CAM_VSYNC           (GPIO_NUM_3)
#define BSP_CAM_HREF            (GPIO_NUM_46)  /* DVP DE */
#define BSP_CAM_D0              (GPIO_NUM_16)
#define BSP_CAM_D1              (GPIO_NUM_18)
#define BSP_CAM_D2              (GPIO_NUM_8)
#define BSP_CAM_D3              (GPIO_NUM_17)
#define BSP_CAM_D4              (GPIO_NUM_15)
#define BSP_CAM_D5              (GPIO_NUM_6)
#define BSP_CAM_D6              (GPIO_NUM_4)
#define BSP_CAM_D7              (GPIO_NUM_9)
/********************    摄像头 ↑   *************************/
/***********************************************************/
