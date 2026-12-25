# BOE XN254 OLED 原厂 QDCM 屏幕校色提取指南 / Display Color Calibration (Optional)

> 本仓库**不分发** OPPO / BOE 专有校色文件或成品 `.icc`。本文档介绍如何使用纯开源工具 `scripts/extract_display_icc.py`，从**你本人设备**的原厂 ColorOS 分区中只读提取 QDCM 面板校色数据，并在本地生成通过 macOS ColorSync 校验的 `.icc` 配置文件。

---

## 一、背景与定位（与 `opd-colorspace` 的区别）

- **BOE XN254 硬件特性**：实测原生 OLED 色域约达 **~112% DCI-P3**，未校准原生白点偏冷（约 **6853 K**）。在标准 `Display P3.icc` 下色彩会显得略微过饱和、偏艳丽。
- **与现有 `tools/tablet/opd-colorspace.c` 的关系**：
  - `opd-colorspace`（绑定 macOS 系统内置 `Display P3.icc`）主打 **零 `ColorSync/pow()` 软件转换开销（性能与 120/144Hz 帧率优先）**；
  - 本脚本生成的 QDCM `.icc` 是**可选的「高色准」方案**，利用本机 ColorOS `/odm/etc/display/qdcm_calib_data_*XN254*.json` 中的 `PostBlendGamut`（17×17×17 3D LUT）与 `PostBlendGC`（Gamma 2.2 + D65 白平衡）还原 ColorOS 原厂观感，二者互不冲突，可随时在「系统设置 → 显示器 → 颜色描述文件」一键来回切换。
- **注意冷启动安全**：请仅在进入桌面后通过「系统设置 → 显示器」或登录后的用户态工具切换自定义 `.icc`，避免在冷开机 WindowServer 初始化完成前强制覆盖。

---

## 二、提取并生成本机 `.icc`（100% 只读）

### 方式 A：从已 Root 的原厂 ColorOS 通过 ADB 直接只读提取

```bash
python3 scripts/extract_display_icc.py --adb
```

### 方式 B：从本地已备份的 ColorOS QDCM 文件离线生成

```bash
python3 scripts/extract_display_icc.py \
  --qdcm /path/to/qdcm_calib_data_XN254_P_D_A0040_dsc_cmd_mode_panel.json
```

脚本会在 `vendor-fw-out/display-icc/` 下生成两个通过 ICC v2.4 / ColorSync 校验的配置文件：
- `OPD2515-BOE-XN254-ColorOS.icc`：原厂实测原生色域 + Gamma 2.2 + D65 白平衡；
- `OPD2515-BOE-XN254-Warm.icc`：原厂色域 + 柔和暖白护眼白平衡。

---

## 三、安装与随时回滚（macOS）

```bash
# 1. 复制到平板 macOS 的 ColorSync 目录
scp vendor-fw-out/display-icc/OPD2515-BOE-XN254-*.icc macos@<TABLET_IP>:/tmp/
ssh macos@<TABLET_IP> 'sudo cp /tmp/OPD2515-BOE-XN254-*.icc /Library/ColorSync/Profiles/ && rm -f /tmp/OPD2515-BOE-XN254-*.icc'
```

安装完成后，在平板 macOS 打开 **「系统设置 → 显示器 → 颜色描述文件」** 即可自由切换：
- 选 **OPPO Pad Mini · ColorOS 原厂校色 (BOE XN254)** 或 **柔和暖白**；
- 随时可切回 **Display P3**，或删除 `/Library/ColorSync/Profiles/OPD2515-BOE-XN254-*.icc` 彻底移除。
