# 第三方素材与代码归属（THIRD-PARTY NOTICES）

本工程 `main/s3_hd_render.c`、`main/s3_hd_render.h`、`main/pet_p4_image.h`
派生自 **HachimoDock**（https://github.com/YizhengWw/HachimoDock），
作者 YizhengWw，许可为 **非商业源码可见（non-commercial source available）**。

- `main/pet_p4_image.h`：逐字节复制自上游 `firmware/main/pet_p4_image.h`（sha256 一致）
- `main/s3_hd_render.c/h`：从上游 `firmware/main/pet_p4_renderer.c` 提取绘制原语后改写
  （剥离 PPA / 硬件 JPEG / H.264 / MIPI-DSI 依赖，改软件最近邻缩放）

**使用限制**：仅用于本人毕业设计（非商业用途）。如需商用或公开发布衍生作品，
须遵守上游许可并另行取得授权。

## 角色美术素材

`毕业设计esp32/龙娘素材/` 中的白龙娘 Q 版素材来自
**fywdy/chatgpt-chibi-pets**（https://github.com/fywdy/chatgpt-chibi-pets），
美术资产许可 **CC BY-NC 4.0**（署名 + 禁止商用）。

- 角色为非官方同人创作，与 OpenAI 无任何关联，不构成官方形象
- 论文/答辩材料中使用时须标注来源与作者
