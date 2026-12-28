# 换 macOS 版本：重新定位系统补丁与检查内核符号

`board/opd2515/board.toml` 里的 `text_fixups` 按文件偏移修改苹果签名文件中的指令，偏移只对 `os_profile` 指定的版本有效。换版本之前，用下面三个脚本在 Mac 上离线检查。它们只读系统文件，不连接平板，也不修改现有配置。

## 一、重新定位系统补丁

需要两套系统文件：当前版本 `26C5035r` 的 OS 与 SystemOS 镜像（`scripts/build_shngroot.py` 会把解密后的镜像留在 `.shngroot-cache/26C5035r/`），以及目标版本的系统文件。Mac 本身正在运行目标版本时，目标目录直接写 `/`。

```bash
# 1. 只读挂载当前版本的两个镜像（文件名以 .shngroot-cache 里的为准）
mkdir -p out/relocate/os out/relocate/systemos
hdiutil attach -readonly -nobrowse -mountpoint out/relocate/os .shngroot-cache/26C5035r/<OS>.dmg
hdiutil attach -readonly -nobrowse -mountpoint out/relocate/systemos .shngroot-cache/26C5035r/<SystemOS>.dmg

# 2. 重新定位，并生成新版本的配置草稿
python3 scripts/relocate_text_fixups.py \
  --source-root out/relocate/os --source-root out/relocate/systemos --target-root / \
  --report out/relocate/report.json --draft-dir out/relocate \
  --os-profile work/UniXNU/profiles/os/macos-27.3-26C5035r/profile.toml

# 3. 卸载
hdiutil detach out/relocate/os && hdiutil detach out/relocate/systemos
```

每条补丁的结果是以下四种之一：

| 结果 | 含义 | 处理 |
| :--- | :--- | :--- |
| `unique` | 只有一处匹配 | 没有 `review` 时直接采用；有 `review` 时先对照两版反汇编 |
| `ambiguous` | 多处匹配程度相同 | 人工选择 |
| `missing` | 没有足够相似的位置 | 从 `near neighbours` 列出的位置开始查，它们含相同的原指令，并且位于前后补丁之间 |
| `placed` | 位置由人工确认 | 写在 `board/opd2515/configs/text-fixup-places.toml`，只写偏移和理由 |

`review` 会指出以下情况，每一种都要对照反汇编：

- 周围有指令不同，或当前版本里有另一处相同的代码（匹配到的可能是那一处）。
- 新写入的调用或地址，是从上述不确定的位置推算出来的；跳转目的地附近的代码有改动。
- 被替换的调用或取地址指令，在目标版本里指向别处，或者无法确认指向同一处。

对照后确认没有问题的，把位置写进 `text-fixup-places.toml` 的 `["<当前版本>"."<目标版本>"]` 段。除了补丁本身的偏移，也可以写跳转目的地，或补丁内某条指令的偏移。

采用草稿作为新的 `board.toml` 后，工具按新的 `os_profile` 选择对应的段。旧版本的段不再使用，可以删除。

补丁里的 `bl`、`adrp`、`b`、`tbz` 等指令保存的是距离，脚本会按新地址重新编码。找不到目标地址时不会输出这条补丁。

草稿含有与 `board.toml` 相同格式的短指令，只写到 `--draft-dir`，不要提交。报告只有偏移、匹配分数和 SHA-256。`profile.<版本>.toml` 草稿把必须重新测量的值都写成 `TODO-<版本>`。

匹配成功只说明代码相同，不说明补丁在平板上仍有预期效果。

### 26C62 的结果

下表的 40 条全部有结果：36 条完全匹配，4 条的位置经反汇编对照后确认。没有在平板上测试。`dyld_shared_cache_arm64e.03` 的 `5af8268`（QuartzCore，显示缩放）不在表里，它在 26C62 中的位置还没有查。

| 文件 | 条数 | 偏移变化 |
| :--- | :--- | :--- |
| `dyld_shared_cache_arm64e.01`（圆角、菜单栏高度） | 11 | `+0x426c` |
| `dyld_shared_cache_arm64e.01`（光标限制） | 10 | `+0x5b00` |
| `dyld_shared_cache_arm64e.03`（QuartzCore） | 2 | `+0xa9558`、`+0xa9560` |
| `dyld_shared_cache_arm64e.03`（CoreUI、AppKit） | 3 | `+0x9c104`（两条）、`+0xe0d4` |
| `dyld_shared_cache_arm64e.07`、`.17`、`.40` | 4 | `+0x1cc3d8`、`+0x3c6000`（人工确认）、`+0xac0000`（两条） |
| `MenuBarAgent` | 6 | `+0xc654` 到 `+0xd054`，其中 `447874` 和 `44802c` 为人工确认 |
| `rapportd` | 2 | `+0xb18`，其中 `cf2ec` 为人工确认 |
| `appstoreagent`、`sharingd` | 2 | `+0x4000`、不变 |

有 7 条的字节也随地址改变，不能只换偏移：`appstoreagent`、菜单栏高度的 `246c624`、光标限制的 `24c0704`、`24c0724`、`24c0744`、`24c0754`，以及 `.17` 的 `162dcac`。

### 26C91（27.3.1）的结果

41 条全部有结果：37 条完全匹配，4 条的位置经反汇编对照后确认（`447874`、`44802c`、`cf2ec`、`.17` 的 `162dcac`），写在 `text-fixup-places.toml`。新值在 `board.toml` 的 `[os_overrides."macos-27.3.1-26C91".payload]`，顺序与 `[payload]` 相同；在 `[payload]` 增删条目时，这里要同时改。QuartzCore 显示缩放的 `5af8268` 在 26C91 中是 `5ba0b40`。没有在平板上测试。

`MenuBarAgent`、`rapportd`、`sharingd`、`appstoreagent` 与 26C62 逐字节相同；共享缓存与 26C62 不同，偏移不能共用。

账户凭据和锁屏延迟依靠的两处系统代码在 26C5035r 与 26C91 中相同（比较时不计地址和 12 位立即数）：内核集合里的 `AppleCredentialManager`，以及共享缓存里的 `MobileKeyBag`。`apfs`、`AppleMobileFileIntegrity`、`SkyLight`、`QuartzCore`、`VideoToolbox`、`loginwindow` 都有改动，相关功能要在平板上重新检查。

## 二、检查内核符号

```bash
python3 scripts/check_kext_symbols.py \
  --kernel <mach.development.bcm2837.unstripped> \
  --profile work/UniXNU/profiles/os/macos-27.3-26C5035r/profile.toml \
  --current work/UniXNU/out/ipsw/26C5035r/kernelcache.decompressed \
  --target <目标版本的 kernelcache.release.mac17j>
```

脚本列出目标版本的苹果驱动需要、而我们的内核没有定义的函数。没有 `mac17j` 的文件时，可以先用 Mac 自己的 `/System/Volumes/Preboot/*/restore/kernelcache.release.*` 检查：通用驱动引用的符号名与机型无关。最终结论以 `mac17j` 为准，驱动接口描述也必须从 `mac17j` 重新生成，因为地址不能通用。

26C62 比当前版本多出 3 个缺失的函数，都由 `AppleMobileFileIntegrity` 使用：`launch_constraint_data_get_is_exec`、`launch_constraint_data_get_caller_is_platform_binary`、`launch_constraint_data_get_caller_is_xpc_launcher`。UniXNU 主线的 `patches/xnu-12377/darwin26-launch-constraint-kpi.patch` 提供这 3 个函数。

这个补丁与我们启用的 `zzyc-owner-skip-launch-constraints.patch` 都修改 `security/mac_process.c` 的 `mac_proc_check_launch_constraints()`，但改的是不同的行：

- 两个补丁按任意顺序都能套用，改到的 3 个 C 文件单独编译通过。
- 启动参数 `no-lc=1` 让这个函数在开头直接返回，新增的三个字段不会被读取。这时补丁的作用只是提供链接所需的符号。
- 去掉 `no-lc=1` 后，AMFI 会读取这三个字段，需要在平板上重新验证系统服务能否启动。

26C91 缺的也是这 3 个函数，`profiles/os/macos-27.3.1-26C91` 已包含这个补丁。

`26C5035r` 的内核不需要这个补丁。新建目标版本的 OS 配置时，把它加在 `darwin26-kpi.patch` 之后。

## 三、其他与版本绑定的内容

```bash
python3 scripts/os_build_pins.py           # 按处理方式列出文件和行号
python3 scripts/os_build_pins.py --check   # 有未登记的使用，或重复的固定值不一致时报错
```

Gate C 会运行 `--check`。在新文件里使用版本号时，要在脚本的 `FILES` 中登记处理方式；只在注释里提到版本号不用登记。

## 四、重新生成驱动接口描述

`board/opd2515/scripts/*-<版本>.json` 和 UniXNU 的两张表记录苹果内核缓存里的地址、虚函数表和结构。脚本用当前版本的描述，在目标版本的 `mac17j` 内核缓存里找到同一个类并写出新描述：

```bash
python3 scripts/generate_driver_abi.py \
  --source-build 26C5035r --source work/UniXNU/out/ipsw/26C5035r/kernelcache.decompressed \
  --target-build <目标版本> --target <目标版本的 kernelcache.release.mac17j> \
  --out-dir board/opd2515/scripts --unixnu work/UniXNU --unixnu-out out/relocate/unixnu
```

虚函数的数量、签名标记或基类函数的内容不同时会报出来，要先对照再采用。源版本和目标版本都填当前版本时，输出与仓库里的文件逐字节相同。

## 五、编译 26C91

默认编译 `26C5035r`。环境变量 `OPD_OS_BUILD=26C91` 让下列脚本改用 27.3.1 的配置、固定值和输出目录 `out/opd2515/macos-27.3.1-26C91/`：`setup_build.sh`、`build_shngroot.py`、`prepare_runtime_inputs.py`、`build_and_audit.sh`、`deploy_esp_kernel.sh`、`kernel_text_room.py`、`preflight_audit.py`。

UniXNU 里的 27.3.1 配置由 `board/opd2515/os-profiles/macos-27.3.1-26C91/` 的两个补丁提供，`setup_build.sh` 会套用。仓库没有记录 27.3.1 安装包的下载地址，要用本地文件。

```bash
export OPD_OS_BUILD=26C91 UNIXNU_IPSW=<UniversalMac_27.3.1_26C91_Restore.ipsw>
bash scripts/setup_build.sh
python3 scripts/build_shngroot.py --ipsw "$UNIXNU_IPSW" --out ./shngroot-opd2515-26C91.img
python3 scripts/prepare_runtime_inputs.py switch-os --ipsw "$UNIXNU_IPSW" \
  --from-runtime work/UniXNU/out/opd2515/macos-27.3-26C5035r/opd2515_macos/runtime
bash scripts/build_and_audit.sh --build-only
```

`switch-os` 生成含 27.3.1 三个 TrustCache 和自己的签名模块的信任包，并把 `unixnu.local.toml` 的三个路径指到这个版本。切回来执行 `OPD_OS_BUILD=26C5035r python3 scripts/prepare_runtime_inputs.py switch-os`。路径与所选版本不一致时，`build_and_audit.sh` 会停止。

系统盘、内核、`.vroot`、信任包必须是同一个版本：内核只接受与 `.vroot` 相符的系统盘，`p16 unixnu` 上只能放一份系统盘。

本地构建器 `scripts/ota_local_build.py` 与上面的编译脚本使用相同的 `OPD_OS_BUILD`。26C91 从本地 `UNIXNU_IPSW` 读取内核缓存，核对安装包版本和内核缓存摘要。工作区中的缓存放在 `apple-cache/26C91/`，运行时文件放在所选系统的配置目录。内核打包后还会复核根卷内容摘要和三个 Apple 信任模块。工作区必须具备对应的 UniXNU 配置及同一系统的运行时文件。

平板上的旧版 OPDUpdater 只支持 `26C5035r`。27.3.1 的内核更新须等对应版本的更新器和启动恢复流程通过真机验证。

27.3.1 配置的 prelink roots 比 26C5035r 多 12 个苹果扩展：`smbfs`、`autofs`、`tmpfs`（连同在启动时加载它的 `AppleBSDKextStarterTMPFS`）、`cd9660`、`udf`，USB 串口的 `usb.serial`、`usb.cdc.acm`、`IOSerialFamily`、`usb.cdc`，以及 USB 网卡的 `usb.ethernet.asix`、`usb.realtek8153patcher`。系统盘里这些扩展都没有可执行代码，只能从内核集合加载。XnuPrelink 只保留 roots 的 IOKit personality，只作为依赖带进来的扩展会被去掉 personality：`IOSerialFamily` 要靠它的 `IOSerialBSDClient` 给串口建 `/dev/cu.*`，`usb.cdc` 要靠它的 `AppleUSBCDCCompositeDevice` 配置 bDeviceClass 为 2 的 CDC 设备，所以这两个也写进 roots。苹果的 26C91 内核集合里没有 `msdosfs`、`exfat`、`ntfs`，FAT、exFAT、NTFS 卷由 FSKit 挂载，内核这边靠 `lifs`。把集合里没有的扩展写进 roots，XnuPrelink 会报 `Missing prelink dependency` 并停止。`tests/test_os_build_tools.py` 检查这些 roots。

## 六、装到平板

换 macOS 版本要同时换系统盘和内核，与同一版本内更新内核不同：

- 写入 27.3.1 系统盘后，Stable 里的 26C5035r 内核不能启动，也不能用来自动退回。`first-boot` 把 `fallback` 设为 `macos-next`，避免切换到它。
- 反过来，只写回 26C5035r 系统盘，Next 里的 27.3.1 内核也不能启动。
- 27.3.1 启动过以后，数据卷可能已经被新系统改动，旧系统能否继续使用没有验证。

所以升级前要备份启动分区和数据区，回退时启动分区、系统盘、数据区三样必须全部恢复，再启动 macOS。步骤和命令见 [UPGRADE_GUIDE.md 第八节](UPGRADE_GUIDE.md#八换-macos-版本的升级)，用到两个脚本：

| 脚本 | 作用 |
| :--- | :--- |
| `scripts/android_partition.py` | 在原厂 Android 下备份、还原数据区，读写系统盘和启动分区；写系统盘前完整校验映像并显示版本，两端比较 SHA-256，写入后清缓存再回读 |
| `scripts/prepare_esp_upgrade.py --os-change` | 生成 `unixnu.toml`：`first-boot` 默认启动 Next 并把首次启动时限放宽到 600 秒，`finish` 把新内核放进两个启动项 |

26C91 没有在平板上启动过。
