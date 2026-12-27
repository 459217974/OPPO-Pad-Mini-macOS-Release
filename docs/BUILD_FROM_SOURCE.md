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
| `board/opd2515/` | OPD2515 `board.toml`、DTS、驱动源码（`package/`）、`unixnu.lock`、固件 `.pins`、XNU 补丁（`patches/xnu/`）与 `setup_build.sh` 打到固定 UniXNU 提交上的补丁（`unixnu-patches/`）、打到它的 `drivers/AdrenoMetal` 上的补丁（`adrenometal-patches/`） |
| `tools/tablet/` | 随行应用与工具源码：`OPDTouchControl`、`OPDUpdater`、`OPDCamera`、`OPDUnlock`、`OPDPenBridge`、`OPDInputMethod`、`opd-hw-check.c`、`opd-colorspace` |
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
3. 把 `board/opd2515/unixnu-patches/` 打到 `work/UniXNU`、`board/opd2515/adrenometal-patches/` 打到 `work/UniXNU/drivers/AdrenoMetal` 的工作区，不提交，子模块指针（gitlink）保持不变；已打过的补丁跳过；
4. 自动检测 Homebrew `llvm` 路径并生成 `work/UniXNU/unixnu.local.toml`，同时暂存 `NativeAdrenoMetal.primelist`。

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

# 方式 2：或者在平板上从 p17 ESP 目录导入。按驱动找到 unixnu_esp，只读挂到一个目录（已经挂着就直接用 mount 显示的挂载点）
DEV=/dev/$(ioreg -r -c Opd2515EspBlockDevice -l | awk -F'"' '/"BSD Name" = /&&!n{n=$4} END{print n}')
sudo mkdir -p /private/tmp/opd-esp-ro && sudo diskutil mount readOnly -mountOptions nobrowse -mountPoint /private/tmp/opd-esp-ro "$DEV"
python3 scripts/prepare_runtime_inputs.py import-from-esp --esp-dir /private/tmp/opd-esp-ro
sudo diskutil unmount "$DEV"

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
   插件从 gitlink 指向的 AdrenoMetal 提交加 `board/opd2515/adrenometal-patches/` 编出。编之前先核对 `work/UniXNU/drivers/AdrenoMetal` 的工作区：补丁没打全、或者有补丁以外的改动，都会报错停下；gitlink 指向的提交里已经包含的补丁不需要再打。插件记录的 `component` 仍是 gitlink 的提交，所以打了补丁的构建要再对一次源码摘要 `metal_source_sha256`，不一致就不复用，要重新带 `--build-plugin`。可以随时用 `python3 scripts/adrenometal_patches.py check` 单独核对。

   信任的 `OPDCamera` CDHash 来自 `releases/companion/OPDCamera-kit.tar.zst`，再加上以前每次构建信任过的（记在 `runtime/opd2515-owner-trust-gpu.camera`，每行一个，套件里那份也记进去），所以换了套件版本后，平板上还没重装的旧 `OPDCamera` 照样能启动。平板上装的 `OPDCamera` 不在信任缓存里时，AMFI 拒绝启动它（`launchctl print gui/501/org.unixnu.opd-camera` 显示 `spawn failed`、`OS_REASON_EXEC`），整台机器没有摄像头。部署新的载荷前可以只读核对：
   ```bash
   # 通过 ssh 读平板上每个用户 ~/Library/OPDCamera 里那份的 CDHash，和 runtime/ 里的信任包比
   python3 scripts/prepare_runtime_inputs.py check-camera --pad <ssh 主机名>
   ```
   报 `FAIL` 时，要么用套件里的 `install.sh` 把平板上的 `OPDCamera` 换成套件那份，要么带上 `--camera-cdhash <报错里的哈希>` 重跑 `build-gpu-and-trust`，这个哈希之后的构建都会保留。以 `root@<主机>` 登录能读到所有用户的那份；普通用户只读得到自己的，其他用户的看不到。

   不再需要信任某个相机（比如 `--camera-cdhash` 打错了）时，带上 `--forget-camera-cdhash <哈希>` 重跑 `build-gpu-and-trust`：这个哈希从记录里删掉，这次和之后的构建都不再信任它。也可以直接删掉记录里那一行再重跑。套件里那份每次构建都会信任，删不掉。

   `check-camera` 退出码：`0` 在信任包里，`1` 不在，`3` 读不到相机签名（ssh 连不上或 60 秒内没结束、平板上没装 `OPDCamera`、`codesign` 读失败），`4` 核对本身没法做（信任包不存在或格式不对、`--cdhash` 不是 40 位十六进制）；`3`、`4` 都只打印一行 `ERROR`。`switch-os` 切系统版本时把这份记录连同 owner 模块一起带过去。`deploy_esp_kernel.sh` 在写载荷前自动跑这项核对，比的是要部署的 `kernel.macho.trustcache`：带 `--pad <ssh 主机名>`（或设 `OPD_PAD_HOST`）时经 ssh 读平板，在平板上运行时读本机各用户 `~/Library/OPDCamera` 里的那份。结果为 `1` 或 `4` 时停下不写，为 `3` 或没有可核对的平板时打印 `WARNING` 后照常部署。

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

---

## 四、编译开源随行应用与工具（`tools/tablet/`）

仓库 `releases/companion/` 已随附签名好的纯开源随行套件，你也可以随时在本地自行重编：

```bash
# 1. OPDTouchControl.app（液态玻璃控制中心 + 虚拟键盘 + 硬件监控 + 内置 opd-updater v2.0）
bash tools/tablet/OPDTouchControl/build_and_install.sh

# 2. OPDCamera（原生前后双摄 CMIOExtension）
bash tools/tablet/OPDCamera/build_and_install.sh

# 3. OPDUnlock（后台服务 + 可选的 PIN & 九宫格锁屏插件；默认仅构建，--deploy 推送并安装服务，再加 --with-pin 安装插件、--with-fast-exit 安装关机收尾 opd-exit）
bash tools/tablet/OPDUnlock/build_and_install.sh

# 4. OPDPenBridge（OPPO Pencil 3 桥接）
bash tools/tablet/OPDPenBridge/build_and_install.sh

# 5. OPDInputMethod（可选：本地配合 brew install librime 与 rime-ice 构建中文输入法）
bash tools/tablet/OPDInputMethod/build_and_install.sh

# 6. OPDKeyboard（独立虚拟键盘；只构建，在平板上安装见下）
bash tools/tablet/OPDKeyboard/build_and_install.sh

# 7. opd-hw-check（CLI 硬件体检工具）
clang -arch arm64e -O2 tools/tablet/opd-hw-check.c -o out/opd-hw-check
```

> 签名提示：各 `build_and_install.sh`、`OPDMark/build.sh` 和 `scripts/package_companions.sh` 在编译前选定签名身份，由 `scripts/codesign_identity.sh` 统一选择。设置了 `OPD_CODESIGN_ID` 时按原样使用（`-` 表示 ad-hoc 签名）；没有设置时，只使用钥匙串里团队 `expectedTeamID`（见 `tools/tablet/OPDUpdater/OPDUpdaterCore.swift`）的 `Developer ID Application` 证书，不会改用其他团队的证书，也不会自动改用 `Apple Development` 证书或 ad-hoc 签名。找不到这个团队的证书时，脚本报错退出，错误信息写明团队编号，这时要么导入该团队的证书，要么用 `OPD_CODESIGN_ID` 指定签名身份。ad-hoc 签名的套件不会被 `opd-updater` 安装。
>
> `opd-unlockd` 只执行它认识的控制中心发来的设置，因此 `OPDUnlock` 和 `OPDTouchControl` 要用同一个签名身份编译。有签名团队时比对团队和标识符。ad-hoc 签名没有团队，只认管理员确认过的那一次编译：`install.sh` 会确认 `/Applications` 里已有的控制中心，之后更换控制中心时，在它的「触控解锁」里输入管理员登录密码确认。
>
> 控制中心通过 launchd 的 Mach 服务 `org.unixnu.opd-unlockd` 联系后台服务，这个名字写在 `org.unixnu.opd-unlockd.plist` 里。launchd 只在重新加载任务时读取 plist，所以要用 `install.sh` 安装；`scripts/hot_deploy.py` 只替换可执行文件，平板上的 plist 没有这一项时会拒绝执行。

`OPDKeyboard` 与控制中心共用一份键盘代码，但作为单独的启动项运行，登录页和桌面各一个实例。把 `out/OPDKeyboard/` 整个目录复制到平板后执行 `sudo ./install.sh`，要求控制中心已经是能移交键盘的版本，脚本会检查。

- 键盘 app 运行时，控制中心只保留设置页，不显示自己的键盘。
- 回退：执行 `sudo "/Library/Application Support/org.unixnu.OPDKeyboard/uninstall.sh"`，控制中心随即恢复自带键盘。
- 自动弹出需要在「系统设置 → 隐私与安全性 → 辅助功能」里给 `OPDKeyboard` 授权；控制中心的授权不适用于它。
- 不授权时可以在控制中心的键盘设置里打开「不授权也自动弹出（实验性）」。它启用随包安装在 `/Library/Input Methods` 的 `OPDFocusHelper.app`，这是一个不显示在输入法菜单里的后台输入组件，只报告输入框何时开始和结束输入。默认关闭。


---

## 五、平板本机免电脑双槽 OTA（`source_build`）与维护者发版

### 5.1 平板本机初始化免电脑源码构建工作区（只需执行一次）

已经运行 macOS 27.3 并安装了新版 `OPDTouchControl.app`（内置 `opd-updater v2.0`）的用户，可在平板终端中运行一次初始化：

```bash
# 在平板 macOS 终端中执行（需先安装 Xcode Command Line Tools + Homebrew llvm/lld/dtc）
sudo opd-updater init-builder --fw-dir /Users/macos/Library/Firmware
```

初始化会自动：
1. 在 `/var/db/opd-ota-builder/` 克隆 `GuangYiDing/UniXNU`（`opd2515` 分支）；
2. 通过 HTTP Range 从 Apple 官方 CDN 拉取并校验 `26C5035r` 的 `k114cap` Erase 身份所指定的 KernelCache（当前为 `kernelcache.release.mac17j`，默认 SHA-256 锁定 `d1003b51…`；参见 [#78](https://github.com/GuangYiDing/OPPO-Pad-Mini-macOS-Release/issues/78)）；
3. 核验你本机提取并存放在 `--fw-dir` 中的 5 个构建期固件（`.pins` 校验）。

之后每次项目发布新版源码，只需打开平板上的 **「OPPO Pad 控制中心 → 系统更新」** 点击一键更新，平板会自动下载几 MB 的已验签纯开源源码包，用 8 核 Oryon 在本机增量编译 + 纯 Python `XnuPrelink` 并经 `BootGuard` 自动写入 `p17` `macos-next` 槽位试飞！

### 5.2 维护者签发合规 GitHub Release OTA 清单

- **纯开源 EFI + 随行套件模式（`oss_only`）**：
  ```bash
  python3 scripts/build_ota_manifest.py --mode oss-only \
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
  python3 scripts/build_ota_manifest.py --mode source-build \
    --unixnu-efi releases/efi/UniXNU.efi \
    --darwinboot-efi releases/efi/DarwinBoot.efi \
    --key /path/to/ota-release.ed25519.key \
    --out out/ota-src
  ```
  版本号写在 `board/opd2515/RELEASE`（现在是 `v0.5.3-own.1`）。不带 `--release` 时清单用这个版本；内核的 `kern.opd2515.build_info` 也报这个版本；设置了环境变量 `OPD_BUILD_RELEASE`（平板本机编译用清单的版本设置它）时报该变量，文件不存在时报最近的版本标签。`--release` 与文件不同时会警告，更新器按两者是否相等判断新内核是否已启动，所以要发的版本先改文件再提交。

  源码模式默认从同一提交读取控制中心、手写笔、相机、解锁和硬件检查工具。发布步骤：

  1. 运行 `bash scripts/package_companions.sh`，用更新器认可的开发者团队（`OPDUpdaterCore.swift` 的 `expectedTeamID`）签名重新打包五份套件，然后提交 `releases/`。套件过期、缺文件或由别的团队签名时，`build_ota_manifest.py` 拒绝生成清单；控制中心和解锁服务必须一起发布。
  2. 给该提交打版本标签，标签与 `board/opd2515/RELEASE` 相同，并且高于平板上的版本。
  3. 运行上面的命令，把输出目录里的全部文件上传到这个标签的 GitHub Release。

  平板上的更新器低于 2.1.0 时不能安装这种版本，要先装新的控制中心，再运行 `sudo opd-updater install-daemon`。可选套件只更新已安装的项目：解锁服务总是更新，锁屏插件和 `opd-exit` 只在平板上装过时才更新。

  更新先写入 Next 的五个文件并校验，最后才把默认启动项切到 Next；写入期间默认启动项是 Stable，断电后重启会进入 Stable，重新执行更新即可。随行套件在新内核启动后才替换。`UniXNU.efi` 和 `DarwinBoot.efi` 由两个槽位共用，不受这个保护：没有变化就不要带 `--unixnu-efi`、`--darwinboot-efi`；`local-offline-bootimg` 会把镜像里的 `DarwinBoot.efi` 一起放进包里，与平板上的相同时更新器不会重写它。

  每次源码 OTA 先把 UniXNU 切到源码包锁定的提交并同步子模块，再把源码包自带的 `board/opd2515/unixnu-patches/` 和 `adrenometal-patches/` 打到工作区，已打过的跳过，锁定提交里已经包含的补丁不打也不记录。构建目录的 `applied-patches/` 记着本机打进工作区、还没撤掉的补丁，每个补丁先记录再打（`init-builder` 跑完 `setup_build.sh` 也会记下它打的补丁）。UniXNU 要换提交、AdrenoMetal 不在锁定提交的 gitlink 上，或者源码包的补丁和记录不一样时，先按记录倒序撤补丁：撤之前把这条记录改名为 `<补丁>.reverting`，撤完删掉；涉及的文件已经和 HEAD 一致、或者内容已在 HEAD 里的补丁只删记录。构建中断会留下 `.pending`（正在打）或 `.reverting`（正在撤）记录，下次构建按每个文件判断这个补丁还有哪些部分在工作区里，撤掉这些部分再接着做。没有记录的构建机只能撤源码包里列着的补丁。撤完以后工作区若仍有挡住切换的改动，或者某个补丁涉及的文件被改过、撤不掉，构建会在切换提交之前停下。打完补丁后，UniXNU 和 AdrenoMetal 工作区的已跟踪文件以及补丁涉及的文件必须正好是 HEAD 加上源码包的补丁（未跟踪的构建产物不算）；补丁打不上，或者有别的改动（改过的文件、旧版本的补丁、源码包已经去掉的补丁），构建会在编译和写入 ESP 之前停下。停下时都报 `ERROR: …` 并列出恢复命令，处理方法见第六节。之后按 UniXNU 的 AdrenoMetal 子模块版本检查本机 GPU 插件，有 `adrenometal-patches/` 时还要核对打过补丁的源码摘要；工作区和源码包的补丁对不上时报 `ERROR: AdrenoMetal checkout does not match …` 并停止。版本变化时优先复用匹配的本地构建产物，否则从源码重编。请在构建用户的环境中准备 Python 3.11+、文首列出的 GPU 工具链和 Rust 依赖，首次构建需要联网。后台服务以 root 构建，默认使用 `/var/root/.cargo` 和 `/var/root/.rustup`，只装在个人账户里的 Rust 不会被用到；可以运行 `sudo -H /opt/homebrew/opt/rustup/bin/rustup toolchain install 1.98.0 --profile minimal --component rust-src` 安装。需要完整 Xcode 27 和 macOS 27 SDK，缺少的工具会在报错里列出。构建失败时会在写入 ESP 前停止。更新器在本次构建目录生成配对的 GPU 附加包和信任缓存，保留本机自动登录等数据。仅更新随行套件时不会编译 GPU。

  `build_ota_manifest.py` 会机械扫描源码归档，拒绝任何闭源二进制或私有固件进入发布包。源码包、UniXNU pin 与合规声明均取自同一次 Git HEAD 的提交快照；发布前请先提交需要进入源码包的更改。

---

## 六、常见问题与许可证说明

- **`./unixnu` 报 `ModuleNotFoundError: No module named 'tomllib'`**：当前 `python3` 是 macOS 自带的 3.9，请安装并前置 Homebrew Python 3.12（`export PATH="/opt/homebrew/opt/python@3.12/bin:$PATH"`）。
- **源码 OTA 报 `cannot move to …`、`patch … cannot be taken out`、`patch … does not apply to …` 或 `… has changes that … of the source does not make`**：构建机工作区里有补丁记录和源码包的补丁都解释不了的改动。报错末尾 `To recover` 下面列出了恢复命令：把涉及的文件恢复成 HEAD 的内容（后两种报错会恢复这个工作区全部的已跟踪改动和补丁涉及的文件），撤不掉或打不上补丁时还要删掉对应的 `applied-patches/` 记录目录。更新器的构建目录属于 root，在平板上用 `sudo` 逐条执行这些命令，再重新开始 OTA，源码包的补丁会重新打上。
- **Xcode 更新后 XNU 增量编译报 SDK 路径错误**：删除 `work/UniXNU/out/opd2515/.../tree/build/xnu/ios-obj` 缓存或重新运行 `(cd work/UniXNU && ./unixnu defconfig opd2515_macos_defconfig)`。
- **GBL 0 按键重启 Fork（可选）**：[GuangYiDing/gbl_root_canoe](https://github.com/GuangYiDing/gbl_root_canoe)（`opd2515` 分支，可通过 `bash scripts/setup_build.sh --with-gbl` 检出），基于 `SuperTurtleDev/gbl_root_canoe@74ed59f` 集成 `0x3d` 一键进 GBL Fastboot、`0x3e` 一次性切回原厂 Android 与链式启动 USB 恢复。
- **许可证与禁止再分发组合内核说明**：本仓库默认采用 `BSD-2-Clause-Patent`；`board/opd2515/package/qcom_iris/` 下源自 `UniXNU/QcomIris` / Linux kernel Iris 驱动的 25 个文件采用 `GPL-2.0-only`。由于本地构建生成的 `kernel.macho` / `boot.img` 同时包含用户本地提取的私有固件、Apple `26C5035r` 闭源 kext 与 `GPL-2.0-only` 组件，**本地构建产物仅供个人在自有设备上使用，严禁公开再分发**。详见根目录 [`LICENSE`](../LICENSE)、[`NOTICE`](../NOTICE)、[`THIRD_PARTY_NOTICES.md`](../THIRD_PARTY_NOTICES.md) 与 [`LICENSES/`](../LICENSES/)。
