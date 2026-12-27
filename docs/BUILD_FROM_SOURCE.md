# 从源码构建（Build from Source）

本指南说明如何在 **Apple Silicon macOS** 宿主机上从本仓库源码完整、可复现地构建 OPPO Pad Mini（`OPD2515` / `SM8845P`）的 macOS 27.3（`26C5035r`）本地启动镜像（`out/opd2515-stage6b.img`）与随行交互套件。

> **三源分离合规架构（为什么要本地构建）**：  
> 为严格遵守开源许可证（`BSD-2-Clause-Patent`、`GPL-2.0-only`）与第三方版权规范，本仓库与 GitHub Releases **不分发**任何包含 Apple 闭源二进制、高通/OPPO 私有固件或链接 `GPL-2.0-only` 的预编译镜像（`boot.img` / `kernel.macho` / `.opdpkg` / `data-*.dbr`）。本地构建所需组件清晰分为三路来源，全程可验证：
>
> | 来源 | 包含内容 | 获取方式 |
> |---|---|---|
> | **① 本仓库 & Fork（100% 开源）** | 板级驱动源码、XNU 补丁、UEFI 引导器（`UniXNU.efi` / `DarwinBoot.efi`）、随行套件（`OPDTouchControl` / `OPDCamera` / `OPDUnlock` / `OPDPenBridge`） | `git clone` + `bash scripts/setup_build.sh` |
> | **② Apple 官方 CDN** | `macOS 27.3 (26C5035r)` 官方 Restore IPSW（`OS`/`SystemOS`/`AppOS` 根卷、`KernelCache`、3 份官方 `TrustCache`） | 脚本通过 HTTP Range 按需拉取并逐项校验 SHA-256 |
> | **③ 你自己的 OPD2515 平板** | 5 个构建期固件（`gen80900_*`、`bdwlan.elf`、`regdb.bin`）+ 2 个运行期固件（`vpu40_1v.mbn`、本机 IMU 校准 `sensors_registry.bin`） | 在已 Root 原厂 Android 下只读执行 `bash scripts/extract_vendor_fw.sh --for-build` |
>
> **安全红线**：测试启动始终使用 `fastboot boot` 纯内存引导，**严禁**对 `boot_a`、`abl_*`、`xbl_*`、`efisp`、`persist`、`userdata` 执行 `flash`/`erase`/`format`。本地构建产物仅供个人在自有设备上使用，**严禁公开再分发**。

---

## 一、目录布局

| 路径 | 作用 |
|---|---|
| `board/sm8845/` | SM8845P 公共 DTSI、内核配置片段与 SoC 级 XNU 补丁 |
| `board/opd2515/` | OPD2515 `board.toml`、DTS、驱动源码（`package/`）、`unixnu.lock`、固件 `.pins` 与 XNU 补丁（`patches/xnu/`） |
| `tools/tablet/` | 随行应用与工具源码：`OPDTouchControl`、`OPDUpdater`、`OPDCamera`、`OPDUnlock`、`OPDPenBridge`、`OPDInputMethod`、`opd-hw-check.c`、`opd-colorspace`、`opd-tuned` |
| `tests/` | 宿主机同源 C/C++/Swift/Python 单元测试（Gate C，直接 `#include` 生产源码并以 ASan/UBSan 编译） |
| `scripts/setup_build.sh` | 一键拉取 OPD2515 `UniXNU` Fork（`opd2515` 分支，锁 `ec9c337`）并初始化子模块 |
| `scripts/extract_vendor_fw.sh` | 100% 只读从本机原厂 Android 提取运行期与构建期专有固件并对照 `.pins` 校验 |
| `scripts/prepare_runtime_inputs.py` | 一键准备并校验 `runtime/` 3 个负载文件（支持存量用户 3 秒导入，也支持新用户从零生成） |
| `scripts/build_and_audit.sh` | Fast-Fail Gate C + 增量编译内核与 payload + 打包 `out/opd2515-stage6b.img` + 四重门禁审计 |
| `scripts/preflight_audit.py` | 四重门禁（Gate A 栈帧/符号/ISV=1、Gate B 源码契约与 `.pins`、Gate C 宿主机单测、Gate D 镜像完整性） |
| `work/`、`inputs/`、`out/` | **已 `.gitignore`** — 本地 `UniXNU` 工作区、本机固件与构建产物 |

---

## 二、环境前置要求

- **宿主机**：
  - **推荐**：Apple Silicon Mac（macOS 15+，已安装完整 **Xcode**，含 `macosx` 与 `iphoneos` SDK，并执行过 `xcode-select -s /Applications/Xcode.app`）。
  - **没有物理 Mac 的用户**：构建 `16.395 GiB SHNGROOT v2`（`scripts/build_shngroot.py`）已支持 **Windows / Linux 原生运行**（只需 Python 3.11+ 与 `blacktop/ipsw`）；构建 ~184 MiB 的 `out/opd2515-stage6b.img` 可在**个人私有 GitHub 仓库**运行内置工作流 [`.github/workflows/private-personal-build.yml`](../.github/workflows/private-personal-build.yml)（内置私有仓库合规硬门禁，拒绝在公开仓运行），详见 **[docs/FIRST_TIME_INSTALL.md · 没有物理 Mac 的 0→1 装机方案](FIRST_TIME_INSTALL.md#没有物理-mac-的-01-装机方案windows--linux-用户必读)**。
- **基础构建工具链（所有 macOS 构建用户必需）**：
  ```bash
  brew install python@3.12 llvm lld zstd mtools dtc cmake unifdef android-platform-tools blacktop/tap/ipsw
  ```
  > **Python 版本提醒**：macOS 自带 `/usr/bin/python3` 通常为 `3.9`（缺少标准库 `tomllib`），而 `./unixnu` 需要 **Python ≥ 3.11**。请确保终端里 `python3 --version` ≥ `3.11`（例如 `export PATH="/opt/homebrew/opt/python@3.12/bin:/opt/homebrew/opt/llvm/bin:$PATH"`）。
- **全新从零编译 GPU 插件额外依赖**（仅从未装过、需要从源码编译 Mesa Turnip + `NativeAdrenoMetal` 的新用户需要；**已有 `v0.1.0`–`v0.4.0` 的存量用户可直接 3 秒复用自己 `p17` 的 `.gpuaddon`/`.trustcache`，无需安装以下依赖**）：
  ```bash
  brew install bison glslang shaderc spirv-tools meson ninja
  # 以及 Rust 1.98.0 + rust-src（build-adreno-metal-bridge.py 显式调用 cargo +1.98.0）
  rustup toolchain install 1.98.0 --profile minimal --component rust-src
  ```
- **磁盘空间**：建议预留 **≥ 35 GB**（全新用户含 `.shngroot-cache/` 临时解密缓存建议 **≥ 55 GB**，写入根盘后可清理缓存）。

---

## 三、完整构建步骤（6 步生成 `out/opd2515-stage6b.img`）

### 第 1 步：拉取仓库并初始化 `work/UniXNU`（OPD2515 Fork）

```bash
git clone https://github.com/GuangYiDing/OPPO-Pad-Mini-macOS-Release.git
cd OPPO-Pad-Mini-macOS-Release
bash scripts/setup_build.sh
```

> **存量老仓库用户注意**：因合规整改曾清理 Git 历史中的旧二进制提交，若你之前已经 `git clone` 过本仓库，请先执行一次同步对齐，再执行 `setup_build.sh`：
> ```bash
> git fetch origin && git reset --hard origin/main
> bash scripts/setup_build.sh
> git -C work/UniXNU fetch origin && git -C work/UniXNU checkout ec9c337
> git -C work/UniXNU submodule sync --recursive && git -C work/UniXNU submodule update --init --recursive
> ```

`setup_build.sh` 会自动：
1. 克隆 `https://github.com/GuangYiDing/UniXNU.git`（`opd2515` 分支）到 `work/UniXNU` 并锁定 `ec9c337`（含 `AppleUSBAudio` USB-C 数字音频预链接、DP 双屏与 FDT-less Boot Guard）；
2. 同步并初始化全部子模块（`DarwinBoot`、`RamBlock`、`ArmSmmu4K`、`XnuPrelink`、`AdrenoMetal` 5 个子模块直接指向 `GuangYiDing/*` 的 `opd2515` 分支，无需手工打补丁）；
3. 自动检测 Homebrew `llvm` 路径并生成 `work/UniXNU/unixnu.local.toml`，同时暂存 `NativeAdrenoMetal.primelist`。

### 第 2 步：从你自己的设备只读提取专有固件

将平板启动至 **已 Root 的原厂 ColorOS（`OPD2515_16.0.8.310(CN01)`）** 并开启 USB 调试，执行：

```bash
bash scripts/extract_vendor_fw.sh --for-build
```

脚本 100% 只读，将本机 7 个固件分别落盘到 gitignored 的 `inputs/`（构建期）与 `vendor-fw-out/`（运行期），并自动对照 `board/opd2515/configs/*.pins` 校验 SHA-256：
- `inputs/gpu-firmware/{gen80900_gmu.bin,gen80900_sqe.fw,gen80900_zap.mbn}`
- `inputs/wifi-bdf/{bdwlan.elf,regdb.bin}`
- `vendor-fw-out/{vpu40_1v.mbn,sensors_registry.bin}`

`gpu-firmware.pins` 允许同一文件列出多个已知的 SHA-256 与字节数配对。Issue #40 报告的 `OPD2515_16.0.10.500(CN01)` 的 `gen80900_zap.mbn` 构建期指纹与 `.310` 不同；两种指纹均可通过精确校验。`.500` 的 macOS 真机启动仍待确认。其他未知指纹须先核对本机提取来源，构建门禁会拒绝未列出的指纹。

### 第 3 步：生成内核配置并拉取锁定上游源码

```bash
# 确保 python3 >= 3.11 且 llvm 在 PATH 中
(cd work/UniXNU && ./unixnu defconfig opd2515_macos_defconfig && ./unixnu fetch)
```

> 每次更新 `board/opd2515/configs/opd2515_macos_defconfig` 或 `board/opd2515/board.toml` 后，都需要重跑一次 `./unixnu defconfig opd2515_macos_defconfig`。

### 第 4 步：准备 `runtime/` 3 个负载文件（按用户类型二选一）

`./unixnu payload` 需要以下 3 个文件位于 `work/UniXNU/out/opd2515/macos-27.3-26C5035r/opd2515_macos/runtime/`：
1. `opd2515-gpu-addon.bin`（`NativeAdrenoMetal` + `Shader Cache.app` + `BlueTool` + `AutoLogin`）
2. `opd2515-owner-trust-gpu.bundle`（Apple `26C5035r` 官方 3 个 `TrustCache` + 本地自建插件 CDHash）
3. `data-306g.dbr`（512 GB 默认；256 GB 机型为 `data-128g.dbr` 或 `data-96g.dbr`）

#### 路线 A：存量用户快车道（已有 `v0.1.0`–`v0.4.0` 安装，约 **3 秒**，免编 Mesa/Rust！）

如果你之前已装过 `v0.4.0`（本次发布的 `AdrenoMetal`、`.trustcache` 与 `scratch-data.img` 与 `v0.4.0` 完全兼容），直接从你自己的 `p17 unixnu_esp` 备份镜像、已挂载 ESP 目录或本地旧 `boot.img` 一键导入即可：

```bash
# 方式 1：从你的 p17 unixnu_esp 512 MiB 备份镜像导入（最推荐）
python3 scripts/prepare_runtime_inputs.py import-from-esp --esp-img esp-backup/unixnu_esp-backup.img

# 方式 2：或者从已挂载的 p17 ESP 目录导入（macOS 不会自动挂载它，先在 `diskutil list` 里找到 "OPD2515 unixnu_esp (p17)" 对应的 diskN 只读挂上）
diskutil mount readOnly diskN
python3 scripts/prepare_runtime_inputs.py import-from-esp --esp-dir /Volumes/UNIXNU_ESP

# 方式 3：或者从你电脑上保留的旧版本地 boot.img / .img.zst 导入
python3 scripts/prepare_runtime_inputs.py import-from-esp --boot-img /path/to/your-old-boot.img.zst
```

脚本会自动校验 `NGPUADD2` 结构、`ValidTrustCaches` 排序完整性与 `DBRDISK1` APFS UUID（`5D3CFD95-EC1B-400C-9CB9-58D9ADC72197`）；若你的平板是 **256 GB 机型**（例如 `128 GiB` / `96 GiB` 种子），还会自动把 `unixnu.local.toml` 中的 `data_ramdisk` 更新为 `data-128g.dbr` / `data-96g.dbr`！

#### 路线 B：全新用户从零生成（0→1，无需任何历史镜像）

1. **准备解密后的 Apple `26C5035r` `OS` DMG**（确切直链：`https://updates.cdn-apple.com/2026FallSeed/53df7654-4865-4259-8dae-30177b76f104/UniversalMac_27.3_26C5035r_Restore.ipsw`）：
   - 若同时需要本机生成 `16.395 GiB SHNGROOT v2` 根系统镜像（会自动缓存解密后的 `OS` DMG 到 `.shngroot-cache/26C5035r/`，不重复下载）：
     ```bash
     python3 scripts/build_shngroot.py --out ./shngroot-opd2515-26C5035r.img --delete-aea
     ```
   - 若已在 Windows/Linux 本地写好 `SHNGROOT v2`、仅需在 Mac/云 Mac 上编译 `184 MiB` 启动镜像（大幅节省磁盘）：
     ```bash
     python3 scripts/build_shngroot.py --extract-os-dmg-only --delete-aea
     ```
2. **基于缓存的 `OS` DMG 生成持久化 APFS Data 种子**（512 GB 用 `--gib 306`；256 GB 推荐 `--gib 128` 或 `--gib 96`）：
   ```bash
   # 内部自动调用 sudo make-opd2515-ram-data-seed.py 生成 2 GiB 基础种子，再无 sudo 扩容至目标容量并校验 UUID
   python3 scripts/prepare_runtime_inputs.py build-data-seed --gib 306
   ```
3. **从源码构建 `NativeAdrenoMetal` + `BlueTool` + `AutoLogin` 并从 Apple CDN 拉取 `26C5035r` 官方 `TrustCache`**：
   ```bash
   # --build-plugin 首次会编译 Mesa Turnip (macos27) + Rust AdrenoMetal bridge + NativeAdrenoMetal.bundle
   # 并自动编入 BlueTool、OPDCamera.systemextension 信任 CDHash 与 Apple 官方 3 份 TrustCache
   python3 scripts/prepare_runtime_inputs.py build-gpu-and-trust --build-plugin
   ```

   信任的 `OPDCamera` CDHash 来自 `releases/companion/OPDCamera-kit.tar.zst`，再加上以前每次构建信任过的（记在 `runtime/opd2515-owner-trust-gpu.camera`，每行一个，套件里那份也记进去），所以换了套件版本后，平板上还没重装的旧 `OPDCamera` 照样能启动。平板上装的 `OPDCamera` 不在信任缓存里时，AMFI 拒绝启动它（`launchctl print gui/501/org.unixnu.opd-camera` 显示 `spawn failed`、`OS_REASON_EXEC`），整台机器没有摄像头。部署新的载荷前可以只读核对：
   ```bash
   # 通过 ssh 读平板上每个用户 ~/Library/OPDCamera 里那份的 CDHash，和 runtime/ 里的信任包比
   python3 scripts/prepare_runtime_inputs.py check-camera --pad <ssh 主机名>
   ```
   报 `FAIL` 时，要么用套件里的 `install.sh` 把平板上的 `OPDCamera` 换成套件那份，要么带上 `--camera-cdhash <报错里的哈希>` 重跑 `build-gpu-and-trust`，这个哈希之后的构建都会保留。以 `root@<主机>` 登录能读到所有用户的那份；普通用户只读得到自己的，其他用户的看不到。

   不再需要信任某个相机（比如 `--camera-cdhash` 打错了）时，带上 `--forget-camera-cdhash <哈希>` 重跑 `build-gpu-and-trust`：这个哈希从记录里删掉，这次和之后的构建都不再信任它。也可以直接删掉记录里那一行再重跑。套件里那份每次构建都会信任，删不掉。

   `check-camera` 退出码：`0` 在信任包里，`1` 不在，`3` 读不到相机签名（ssh 连不上或 60 秒内没结束、平板上没装 `OPDCamera`、`codesign` 读失败），`4` 核对本身没法做（信任包不存在或格式不对、`--cdhash` 不是 40 位十六进制）；`3`、`4` 都只打印一行 `ERROR`。`deploy_esp_kernel.sh` 在写载荷前自动跑这项核对，比的是要部署的 `kernel.macho.trustcache`：带 `--pad <ssh 主机名>`（或设 `OPD_PAD_HOST`）时经 ssh 读平板，在平板上运行时读本机各用户 `~/Library/OPDCamera` 里的那份。结果为 `1` 或 `4` 时停下不写，为 `3` 或没有可核对的平板时打印 `WARNING` 后照常部署。

   平板本机构建时，`ota_local_build.py init` 在构建工作区里维护同一份记录：把 `--runtime-dir` 里的记录合并进来（ESP 上没有这份记录），再加上本机已装 `OPDCamera` 的 CDHash；记录或相机读不到时在日志里报 `WARNING`，不中断。`ota-gpu` 也信任记录里的相机，记录有坏行时报一行 `ERROR` 停下。

### 第 5 步：只读自检构建输入就绪度

```bash
python3 scripts/prepare_runtime_inputs.py check
```

看到 `Status: ALL READY — run bash scripts/build_and_audit.sh to build out/opd2515-stage6b.img!` 即可进入最后一步。

### 第 6 步：一键增量编译、打包与四重门禁审计

```bash
# （可选）仅跑宿主机同源单测（不需要 work/UniXNU 或固件，约数秒）
python3 scripts/preflight_audit.py --gate-c-only

# 完整编译内核 + payload + 打包 + 四重门禁审计（输出 out/opd2515-stage6b.img）
bash scripts/build_and_audit.sh

# 如内核与 payload 已编好，仅重打包和审计
bash scripts/build_and_audit.sh --pack-and-audit-only
```

> 说明：公开克隆不含私有原厂 `.ko` 转储（`capture/`），`scripts/preflight_audit.py` 会自动跳过 `.ko` 汇编逐条比对（也可显式传 `--public`），仍完整执行 Gate A（栈帧/弱符号/Gunyah EL2 `ISV=1`）、Gate B（源码契约 + Layer 1 不变量 + 编译期 `.pins` + 零静默审计）、Gate C（全部 40 项同源单测）与 Gate D（镜像大小与 SHA-256）。

编译通过后，进入 **GBL Fastboot**（`fastboot getvar product` 必须返回 `canoe`），纯内存临时启动测试：

```bash
bash scripts/boot_macos.sh
# 新装机用户请继续按 docs/FIRST_TIME_INSTALL.md 完成首次 --init-data；
# 存量升级用户请按 docs/UPGRADE_GUIDE.md 完成双槽无损升级（严禁 --init-data）！
```

### 可选：原生 Metal 驱动 NativeMetal（默认关闭）

默认图形驱动仍是 AdrenoMetal（metal2vulkan + Turnip）。NativeMetal 把 Metal 着色器和绘图命令直接编译成 Adreno 指令。它和默认驱动装在同一个镜像里，由启动参数决定用哪一个。默认驱动必须保留：内核回退时要用它。

**1. 编译并放进运行时输入**（先按上面的步骤准备好普通镜像，确认能启动）

```bash
python3 scripts/nativemetal.py add        # 编译固定提交，和默认驱动放在一起；默认驱动不变
python3 scripts/nativemetal.py status     # 查看固定的提交、已编译和已放入的版本
bash scripts/build_and_audit.sh           # 照常打包，之后的镜像两个驱动都有
```

只需要 Command Line Tools（含 macOS 27 SDK）。Python、Meson、Ninja、Bison、Rust 和 Mesa 按哈希下载到 `work/nativemetal/`，不装进系统，不需要 root；共约 2 GB，删掉该目录就清干净。全新生成运行时输入时，也可以用 `prepare_runtime_inputs.py build-gpu-and-trust --with-nativemetal` 一步完成。

**2. 打开**（二选一）

| 方式 | 命令 | 何时失效 |
|---|---|---|
| 单独的 RAM 镜像 | `bash scripts/build_and_audit.sh --pack-and-audit-only --gpu-backend nativemetal`，再用 `scripts/boot_macos.sh --image out/opd2515-stage6b-nativemetal.img` 启动 | 重启 |
| ESP 的 `macos-next` 启动项 | `python3 scripts/nativemetal.py select <unixnu.toml> on --apply` | 执行 `select … off --apply` |

`select` 只改 `macos-next` 的启动参数，原文件留作 `unixnu.toml.before-nm`。它拒绝改 `macos-stable`：Boot Guard 要靠这个启动项退回。

确认方法：`ioreg -rc IOAccelerator -l | grep MetalPluginName` 应显示 `NMAdrenoMetal`。只想给个别程序用：把启动参数写成 `agx-nmv2=程序名,程序名`，其他程序仍用默认驱动。

**3. 退回**

- 从启动项去掉：`python3 scripts/nativemetal.py select <unixnu.toml> off --apply`。
- 从运行时输入去掉：`python3 scripts/nativemetal.py remove`，两个文件恢复成加入前的内容。

**4. 自动回退**

| 情况 | 结果 |
|---|---|
| WindowServer 用 NativeMetal 启动后，还没显示画面就退出，连续两次（插件无法加载、签名不受信任、着色器编译失败等） | 内核在本次启动中改回默认驱动，下一个 WindowServer 使用 AdrenoMetal。不需要重启 |
| 内核崩溃，或 WindowServer 在 120 秒内没有稳定运行 | Boot Guard 重启；`macos-next` 连续失败两次后，改为启动 `macos-stable` |
| WindowServer 一直在运行，但亮屏累计 60 秒没有显示任何画面 | 内核结束这个 WindowServer，本次启动改回默认驱动 |
| WindowServer 显示过画面以后才退出 | 不计入，仍用 NativeMetal |
| 只有某个普通程序崩溃或显示错误 | 不会自动处理，改用上面按程序名打开的方式 |

每次启动都会重新尝试 NativeMetal，回退不会写入磁盘。第一种和第三种（内核内的回退）有主机单测（`tests/agx_nm_fallback_host_test.cpp`），也在真机上用两个故意弄坏的驱动包各触发过一次（一个启动就崩，一个卡住不出画面，用的是贡献者自己分支的内核），都自动换回了默认驱动。`agx-nmfb=0` 关闭内核回退。

**已知限制**：RAM 镜像不要用于首次初始化、导入运行时或升级 ESP。连续运行 2 小时以上还没有测过。

#### NativeMetal 供应链与更新规则

[`scripts/nativemetal.py`](../scripts/nativemetal.py) 只在执行 `build`、`add`、`--with-nativemetal` 或 `--gpu-backend nativemetal` 时下载并运行外部代码。默认构建、CI 和 Gate C 都不运行它。它以当前用户的权限运行，不是沙箱；不接受这些来源时，继续使用默认驱动即可。

| 输入 | 固定方式 |
|---|---|
| [GuangYiDing/NativeMetal](https://github.com/GuangYiDing/NativeMetal) 的 `opd2515` 分支（同步自贡献者 `Songyt1110/NativeMetal` 的 OPD2515 适配），由项目维护者镜像托管，不是 UniXNU 的官方发行版 | `REVISION` 写完整提交，不跟随分支。改动基于 [UniXNU/NativeMetal](https://github.com/UniXNU/NativeMetal)，来源和许可见该仓的 `NOTICE` |
| Mesa `1b7dfc3d56f45fedf0c2c76cf12c6804b3c45e49` | 核对 Git tree `b7eb8787f9d499670539a56cf22f57748a579eae`，再应用该仓 `patches/` 里的补丁。`MESA_REMOTE` 只改变下载地址，不取消校验 |
| Python、Meson、Ninja、Mako、MarkupSafe、PyYAML、packaging、Bison、Rust 1.98.0，以及 UniXNU 的 `rust-pac-rewrite.py` | 该仓 `manifests/bundle_downloads.txt` 逐个写明地址和 SHA-256，不符就停止 |
| Rust 依赖 | 该仓没有外部 crate；标准库的依赖取自 Rust 源码包，编译时不联网 |
| 编译器和 SDK | 由本机的 Command Line Tools 提供，未固定；版本写进 `build.txt` |

固定提交便于复核，但不能证明代码安全，也不保证在不同的 Mac 上逐字节相同。插件是本地 ad hoc 签名，`codesign --verify --strict` 只检查完整性。只有它的 CDHash 会加入信任缓存。

**更新**：在 PR 里写明旧提交和新提交，审阅两者之间的全部差异，重点看下载地址、构建脚本和补丁。改 `REVISION`，重跑 Gate C，在真机上跑驱动自带的测试并确认能退回默认驱动。校验失败时停止，不改用浮动版本。如果项目希望由维护者掌握来源，只需把 `SOURCE` 换成维护者的镜像仓，提交号不变。

RAM 镜像和启动路由的做法来自 Weverses 的 [PR #137](https://github.com/GuangYiDing/OPPO-Pad-Mini-macOS-Release/pull/137)。

---

## 四、编译开源随行应用与工具（`tools/tablet/`）

仓库 `releases/companion/` 已随附签名好的纯开源随行套件，你也可以随时在本地自行重编：

```bash
# 1. OPDTouchControl.app（液态玻璃控制中心 + 虚拟键盘 + 硬件监控 + 内置 opd-updater v2.0）
bash tools/tablet/OPDTouchControl/build_and_install.sh

# 2. OPDCamera（原生前后双摄 CMIOExtension）
bash tools/tablet/OPDCamera/build_and_install.sh

# 3. OPDUnlock（PIN & 九宫格锁屏插件；默认仅构建，加 --deploy 才推送）
bash tools/tablet/OPDUnlock/build_and_install.sh

# 4. OPDPenBridge（OPPO Pencil 3 桥接）
bash tools/tablet/OPDPenBridge/build_and_install.sh

# 5. OPDInputMethod（可选：本地配合 brew install librime 与 rime-ice 构建中文输入法）
bash tools/tablet/OPDInputMethod/build_and_install.sh

# 6. opd-hw-check（CLI 硬件体检工具）
clang -arch arm64e -O2 tools/tablet/opd-hw-check.c -o out/opd-hw-check

# 7. opd-tuned（可选：把系统设置里的能源模式交给驱动，并保存控制中心里的性能设置；不安装时驱动保持默认行为）
clang -arch arm64e -O2 -Wall tools/tablet/opd-tuned/opd-tuned.c -framework CoreFoundation -framework IOKit -o out/opd-tuned
# 在平板上：sudo sh tools/tablet/opd-tuned/install.sh install out/opd-tuned    （撤销：install.sh remove）
```

> 签名提示：各 `build_and_install.sh` 会自动查找本机 `Developer ID Application` 或 `Apple Development` 证书，未找到时自动回退为 ad-hoc 签名（也可显式设置 `OPD_CODESIGN_ID="-"`）。这些脚本和 `scripts/package_companions.sh`（OPDCamera-kit、opd-hw-check）在钥匙串里有多个团队的 `Developer ID Application` 时，优先用 `tools/tablet/OPDUpdater/OPDUpdaterCore.swift` 中 `expectedTeamID` 那个团队的证书（顺序见 `scripts/codesign_identity.sh`）。`scripts/package_companions.sh` 打发布包时只用这个团队的证书或显式设置的 `OPD_CODESIGN_ID`（`"-"` 为 ad-hoc），找不到就报错停下，因为 opd-updater 拒收别的团队签名或 ad-hoc 签名的包。

---

## 五、平板本机免电脑双槽 OTA（`source_build`）与维护者发版

### 5.1 平板本机初始化免电脑源码构建工作区（只需执行一次）

安装新版 `OPDTouchControl.app` 和配套更新服务后，首次初始化请按[升级指南第 3.1 节](UPGRADE_GUIDE.md)指定 `--runtime-dir` 或 `--esp-dir`。仅当工作区已有第 4 步的三个运行时文件时，才可只提供固件目录。示例路径按实际账户调整。

```bash
# 在平板 macOS 终端中执行（需先安装 Xcode Command Line Tools + Homebrew llvm/lld/dtc）
sudo opd-updater init-builder --fw-dir /Users/macos/Library/Firmware
```

初始化会自动：
1. 在默认工作区 `/Library/Application Support/OPDUpdater/builder/` 克隆 `GuangYiDing/UniXNU`（`opd2515` 分支）；
2. 通过 HTTP Range 从 Apple 官方 CDN 拉取并校验 `26C5035r` 的 `k114cap` Erase 身份所指定的 KernelCache（当前为 `kernelcache.release.mac17j`，默认 SHA-256 锁定 `d1003b51…`；参见 [#78](https://github.com/GuangYiDing/OPPO-Pad-Mini-macOS-Release/issues/78)）；
3. 导入或复用 5 个构建期固件。未指定 `--repo-dir` 时，初始化仅检查固件文件是否存在，不能据此认定已通过 `.pins` 校验。

之后每次项目发布新版源码，只需打开平板上的 **「OPPO Pad 控制中心 → 系统更新」** 点击一键更新，平板会自动下载几 MB 的已验签纯开源源码包，用 8 核 Oryon 在本机增量编译 + 纯 Python `XnuPrelink` 并经 `BootGuard` 自动写入 `p17` `macos-next` 槽位试飞！

### 5.2 维护者签发合规 GitHub Release OTA 清单

#### 从 v0.5.2 分两步升级

v0.5.2 自带的更新器 2.0.1 只支持单个应用的安装布局。维护者先构建并签名包含新版守护进程的控制中心，发布一个独立的 `oss_only` 过渡版本。清单仅包含控制中心，最低更新器版本设为 2.0.1。

```bash
python3 scripts/build_ota_manifest.py --mode oss-only --release <bridge-tag> \
  --min-updater-version 2.0.1 \
  --companion releases/companion/OPDTouchControl.app.tar.zst \
  --key /path/to/ota-release.ed25519.key --out out/ota-bridge
```

用户在系统更新中安装过渡版本，重新打开控制中心。若提示后台服务版本过低，先更新服务，用 `opd-updater status --json` 确认 `updaterVersion` 至少为 2.1.0。跳过过渡版本的用户可从该版本的 Release 下载官方签名的控制中心，按升级指南安装并更新后台服务。

随后用更高的版本号发布 `source_build` 清单。完整源码升级和多文件套件要求 2.1.0，避免旧客户端遗漏 GPU 或只替换部分文件。

#### 构建账户与依赖

后台服务以 root 运行，默认读取 `/var/root/.cargo` 和 `/var/root/.rustup`。仅在个人账户安装 Rust 时，需为构建账户安装同样的工具链，或显式配置受信任的 `CARGO_HOME`、`RUSTUP_HOME` 和 `PATH`。可用以下命令检查默认构建环境。

```bash
sudo -H /opt/homebrew/opt/rustup/bin/rustup toolchain install 1.98.0 --profile minimal --component rust-src
sudo -H xcrun --sdk macosx --show-sdk-version
sudo -H xcrun --find xcodebuild
```

需要完整 Xcode 27 和 macOS 27 SDK。缺少依赖时，按报错补齐后重试，或先在构建工作区准备匹配版本的图形插件。

#### 发布模式

- **纯开源 EFI + 随行套件模式（`oss_only`）**：
  ```bash
  python3 scripts/build_ota_manifest.py --mode oss-only --release <tag> \
    --unixnu-efi releases/efi/UniXNU.efi \
    --darwinboot-efi releases/efi/DarwinBoot.efi \
    --companion releases/companion/OPDTouchControl.app.tar.zst \
    --companion releases/companion/OPDCamera-kit.tar.zst \
    --companion releases/companion/OPDUnlock-kit.tar.zst \
    --companion releases/companion/OPDPenBridge-kit.tar.zst \
    --companion releases/companion/opd-hw-check.tar.zst \
    --key /path/to/ota-release.ed25519.key \
    --out out/ota-oss
  ```
- **零电脑平板本机源码编译双槽模式（`source_build`）**：
  ```bash
  python3 scripts/build_ota_manifest.py --mode source-build --release <tag> \
    --unixnu-efi releases/efi/UniXNU.efi \
    --darwinboot-efi releases/efi/DarwinBoot.efi \
    --key /path/to/ota-release.ed25519.key \
    --out out/ota-src
  ```
  发布前先运行 `bash scripts/package_companions.sh` 并提交更新后的套件。默认检查所有引用套件的新鲜度，指定 `--auto-repack-companions` 时使用本次检查和重打包后的本地文件。源码模式默认从同一提交读取控制中心、手写笔、相机、解锁和硬件检查工具。将输出目录中的五份版本化 `.tar.gz` 与源码包、清单和签名一起上传。可选套件只更新已安装的项目。

  每次源码 OTA 都按 UniXNU 的 AdrenoMetal 子模块版本检查本机 GPU 插件。版本变化时优先复用匹配的本地构建产物，否则从源码重编。请在构建用户的环境中准备 Python 3.11+、文首列出的 GPU 工具链和 Rust 依赖，首次构建需要联网。构建失败时会在写入 ESP 前停止。更新器在本次构建目录生成配对的 GPU 附加包和信任缓存，保留本机自动登录等数据。仅更新随行套件时不会编译 GPU。

  `build_ota_manifest.py` 会机械扫描源码归档，拒绝任何闭源二进制或私有固件进入发布包。源码包、UniXNU pin 与合规声明均取自同一次 Git HEAD 的提交快照；发布前请先提交需要进入源码包的更改。

---

## 六、常见问题与许可证说明

- **`./unixnu` 报 `ModuleNotFoundError: No module named 'tomllib'`**：当前 `python3` 是 macOS 自带的 3.9，请安装并前置 Homebrew Python 3.12（`export PATH="/opt/homebrew/opt/python@3.12/bin:$PATH"`）。
- **Xcode 更新后 XNU 增量编译报 SDK 路径错误**：删除 `work/UniXNU/out/opd2515/.../tree/build/xnu/ios-obj` 缓存或重新运行 `(cd work/UniXNU && ./unixnu defconfig opd2515_macos_defconfig)`。
- **GBL 0 按键重启 Fork（可选）**：[GuangYiDing/gbl_root_canoe](https://github.com/GuangYiDing/gbl_root_canoe)（`opd2515` 分支，可通过 `bash scripts/setup_build.sh --with-gbl` 检出），基于 `SuperTurtleDev/gbl_root_canoe@74ed59f` 集成 `0x3d` 一键进 GBL Fastboot、`0x3e` 一次性切回原厂 Android 与链式启动 USB 恢复。
- **许可证与禁止再分发组合内核说明**：本仓库默认采用 `BSD-2-Clause-Patent`；`board/opd2515/package/qcom_iris/` 下源自 `UniXNU/QcomIris` / Linux kernel Iris 驱动的 25 个文件采用 `GPL-2.0-only`。由于本地构建生成的 `kernel.macho` / `boot.img` 同时包含用户本地提取的私有固件、Apple `26C5035r` 闭源 kext 与 `GPL-2.0-only` 组件，**本地构建产物仅供个人在自有设备上使用，严禁公开再分发**。详见根目录 [`LICENSE`](../LICENSE)、[`NOTICE`](../NOTICE)、[`THIRD_PARTY_NOTICES.md`](../THIRD_PARTY_NOTICES.md) 与 [`LICENSES/`](../LICENSES/)。
