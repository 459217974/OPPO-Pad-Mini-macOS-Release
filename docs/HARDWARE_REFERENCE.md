# OPD2515 硬件架构与安全禁区速查（Hardware Reference）

> 本文件汇集 OPPO Pad Mini（`OPD2515` / `OP6548L1`，高通 SM8845P `canoe`）已实机验证的硬件物理地址、SMMU 禁区、重启原语与本地 `capture/` 目录布局约定。**不含任何专有固件、设备序列号或凭据**；所有驱动开发者与 AI 助手修改底层代码前必须先核对本页。

---

## 一、SMMU 禁区与核心硬件地址速查

| 子系统 | 关键地址 / 资源 | 状态与硬红线 |
|---|---|---|
| **SoC / 内存窗口** | SM8845P（`soc_id=727`，8-core Oryon），高位 RAM `0x9_8000_0000..0xB_0000_0000` | 低位保留区 `0xD4800000`（8 MiB UEFI UFS/DXE）与 `0xFC800000`（43 MiB `cont_splash_region`）必须留在 `owned_memory_outside_reserved` 中，**禁止**被 VM 回收 |
| **APPS SMMU** | `apps-smmu@15000000` | **严禁向 `S2CR[0]` 写入 `0x10000`（`TYPE=BYPASS`）**，高通 SMMU 会将其转为 FAULT 导致 SoC 立即复位 |
| **UFS 4.0 存储** | `CB0` + 高位 DDR 私有 `ownlist` + GIC SPI `265` | **严禁触碰 UEFI 遗留 `0xd48d9000` UTRL 区域**；UTRD 必须置 `DW0 bit 24 (UTP_REQ_DESC_INT_CMD)` 才会触发 `IS.UTRCS` 中断；写盘操作须遵循双系统分区护栏。`ufs-reset=1`（默认 0）：命令 30 秒（SYNC 60 秒）无应答时复位控制器并重发丢失的命令，缓存里可能有未落盘的写入时，Data 停写到重启，ESP 停写到 `esp_rw_lease` 关闭或过期后重新打开（之后要把文件重写一遍）；关闭自动休眠的 1 秒 NOP 超时不触发复位；`ufs-read-pipe` / `ufs-write-pipe`（1–4，默认 4）：一个大请求同时发出的命令数。`sudo sysctl -w kern.opd2515.ufs_spin_us=80`（默认 0，最大 200）：32 KB 以内的单个请求发出后先不拿队列锁、醒着等这么多微秒（写最多 30），没等到再睡下等中断；同时在途超过 2 条或控制器开始复位时立即停止，串口 `ufs diag` 打印次数和等到的次数。系统卷：启动参数 `root-read=1` 让系统卷接受 1 MB 的请求，每段用多条命令同时读（每个窗口 8 块缓冲从 256 KB 变成 1 MB，约多 6 MB）；`root-read=2` 另外把 64 KB 以上的请求交给 4 个专用线程，前一段校验时后一段已经在读。没有这个启动参数时每次仍是 256 KB，不多占内存。`kern.opd2515.root_read`（0–2，默认 0，初值取自启动参数）可在运行中切换：0 是 256 KB、由发起请求的线程自己做；没有启动参数时 1 没有效果，2 只启用线程。每个 4 KB 块都校验，通过后才交给请求者；`kern.opd2515.root_read_status` 里的 `integrity_failures` 应为 0。串口 `ufs inject reset`、`ufs inject timeout` 只在 `ufs-reset=1` 时可用 |
| **DPU13 显示** | `CB3`（`1680×2520 @ 120 Hz`，BOE XN254 OLED） | 零拷贝直出 + `vsync-fixed=1` + OLED DCS `0x28/0x10` ↔ `0x11/0x29` 息屏唤醒；修改或卸载外屏/DPU 路径必须先停帧 + AXI drain 再清 CB3 PTE |
| **Adreno 829 GPU** | `gen80900` + GMU（`kgsl-smmu@3da0000`） | 17 档 DCVS（`195–1225 MHz`）+ `HFI FEATURE_CTRL(IFPC=9)` + `MINBW` 帧间 GX 断电；固件经 `board/opd2515/configs/gpu-firmware.pins` 校验 |
| **温控 / 调频 / 休眠** | TSENS-v2（`0x0c229000..f000`，49 路），SCMI `0x13` FC（`dom0 set=0x19980118 get=0x17610120`，`dom1 set=0x1a980118 get=0x17610128`），RPMh `MC0@0x50000`/`SH0@0x50004`，PSCI OSI `C4=0x04`/`CL5=0x1000054`，PMIC-GLINK `op=0x300 prop=5` | **严禁写 SCMI RX `0x17610000` 或 64-bit RMW**（触发 `900e` Crashdump）；**严禁在无完整 ICC 投票时向 `MC0/SH0` 写入低带宽（`<16.5 GB/s`）**（会导致 UFS/APFS 哈希不匹配）；新增深度休眠/激进调频特性首轮验证默认 OFF，先串口热开关验稳 |
| **Audio（ADSP/TFA9866/WCD9378）** | `CB7` | 严禁在 `coreaudiod` 持有活跃音频流时直接 `rproc audio stop`（卸载 CB7 会触发 ADSP DMA 冲突进入 Crashdump `05c6:900e`） |
| **Goodix GT9966 触控** | `CB79` + GENI SPI | 原生 `IOHIDDevice`，默认开机 `mode=touch`（`touchmode=1`）；自动化测试严禁擅自切为 `trackpad` 模式 |
| **WCN7750 SNOC Wi-Fi** | `CB78`，BAR `0x41e00000`（2 MiB），WPSS `qcom,smp2p-wpss` | **严禁发送 QMI `SOC_WAKE (0x004f)`**（致 WPSS 崩溃）；单 MAC 射频（`hwModes=1, DBS=0`）下多 VDEV 须在扫描期暂停并发 Mgmt TX 并由 Host 闭环处理 RX `ADDBA_REQ` + 丢弃 `REO_EXC` `reoErrCode == 11`；ODM BDF 经 `wifi-bdf.pins` 校验 |
| **WCN7750 Orne Bluetooth** | QUP2 SE6 `0x00898000`（SPI `0x136`/INTID 342），`GPIO24..27` + 共享 `GPIO18`，`bt_en` SPMI PPID `0x38a` | `0x2001`（`LE_Set_Event_Mask`）必须清零高 5 字节（`lefix_mask=0x27`），否则入站 BLE ACL 静默归零；HFP/mSBC 必须将 `0x0428` 转为 `0x043D` 并配置片上转码（`air=0x05 ↔ host=0x04 Linear PCM 32000 B/s`） |
| **USB-C 串口与 ECM 网卡** | CDC-ACM `/dev/cu.usbmodemOPD25151`（`115200 8N1`）+ ECM `en1`（IPv6 Link-Local） | `s6` 命令单 worker 执行，须串行等待响应；`en1` 保持 `IOBuiltin=false` + 独立 MAC，绝不污染默认路由 |
| **0 按键重启机制 / SPMI v8** | SPMI v8（`core=0x0c400000`，`map=0x0c403000`，`own=0x0c42a000`，`obs=0x0c4c0000`，`chn=0x0c900000`，`EE=0`），`PPID=0x071`（`PMK8550 sdam@7100`：`reg 0x44` size=`0x04`，`reg 0x48` bits `[7:1]`），PSCI `SYSTEM_RESET (0x84000009)` | `0x04`（`0x02<<1`）只进原厂 **ABL Fastboot**（**严禁使用 `adb reboot bootloader`**）；`0x7a`（`reason=0x3d`）一次性 0 按键直进 **GBL Fastboot**（`product=canoe`）；`0x7c`（`reason=0x3e`）一次性 0 按键切回原厂 Android 且保留 BDS 默认项 |

---

## 二、串口与内核控制原语速查

### 1. USB-C 串口复位与体检命令
```bash
python3 scripts/usb_console.py --send 'reboot status'   # 纯只读检查 SPMI v8 sdam@7144/7148 与 PSCI
python3 scripts/usb_console.py --send 'reboot gbl'      # 写 sdam@7148=0x7a (0x3d) -> 0 按键直进 GBL Fastboot
python3 scripts/usb_console.py --send 'reboot android'  # 写 sdam@7148=0x7c (0x3e) -> 0 按键单次切回原厂 Android
python3 scripts/usb_console.py --send 'reboot'          # 干净软断开 USB + PSCI 正常重启至 BDS 默认项
python3 scripts/usb_console.py --send 'sys snap'        # 原子系统健康快照（SMMU / 电池 / 温度 / uptime）
python3 scripts/usb_console.py --send 'sys health'      # 全系统 SMMU 错误总账（验收要求 smmu_err=0）
python3 scripts/usb_console.py --send 'sys id'          # 打印运行中内核 build_id 与启动介质
```

### 2. macOS SSH 内核热控 `sysctl`（无需 `sudo`）
```bash
sysctl kern.opd2515.build_info                 # 查询运行中内核版本号 / git SHA / 构建时间
sysctl kern.opd2515.auto_refresh_status        # 自动刷新率：当前档位、切换与失败次数、耗时（微秒）
                                               # merged/split：一次触发发完全部命令 / 逐条发送的次数；merge=0：合并发送失败过，改为逐条
                                               # overrun：命令发完前下一帧已开始；late_seen：发现得晚，无法判断先后
                                               # verify_fail=0、merge_fail=0 只说明选帧率的第 1 条命令（0x2F）生效，其余 8 条用 fps_check 核对
sudo sysctl -w kern.opd2515.fps_check=1        # 亮屏时运行，约半秒：60/144 Hz 各切两次，读回面板寄存器，比较合并发送与逐条发送，最后回到当前档
sysctl kern.opd2515.fps_check_status           # match：一致；mismatch：不一致，已改为逐条发送；unreadable：读不到或读值不随档位变，不能下结论
                                               # 面板接受读命令却不应答时，显示命令通道可能卡住，亮度和换挡失效，需重启
sudo sysctl -w kern.opd2515.auto_refresh=2     # 只测量两帧之间的空隙，不切档（0 关闭，默认；1 静止时降到 60 Hz）
sudo sysctl -w kern.opd2515.dpu_fault_keep=1   # 屏幕读内存出错（SMMU fault）时只丢那一帧，继续直接显示；0（默认）：出错一次就改为 CPU 复制，直到重启
                                               # 2 秒内超过 8 次：改为 CPU 复制 5 秒再试；连续试 3 次仍这样就复制到重启。重新写 1 会清零
                                               # 外接屏单独计数，规则相同，重新插拔也会清零
                                               # 要在出错之前打开；已经退回复制（live=0）时打开不会恢复直接显示
sudo sysctl -w kern.opd2515.dpu_fault_inject=9 # 测试：接下来 9 帧各算一次平板屏幕出错，不碰硬件；先打开 dpu_fault_keep
                                               # 负数算在外接屏上，例如 -9，外接屏要已亮
sysctl kern.opd2515.dpu_fault_status           # mode（平板屏幕）和 dpout_mode（外接屏）：direct 直接显示 / paused 暂时复制 / off 复制到重启；sctlr 第 8 位为 1 表示出错后继续取数
sudo sysctl -w kern.opd2515.disp_cold_test=1   # 测试，不睡眠：熄屏，显示控制器断电 1 秒再重建，亮屏；写 n 做 n 遍（最多 100），第一次失败就停。先退出视频，拔掉外接屏
                                               # 串口 dpu cold test [次数] [断电毫秒]；测试期间电源键等它做完。重建不了时屏幕保持黑，每 5 秒重试，共 6 次，不会自动重启
                                               # 结论为 passed 要求面板接受全部唤醒命令、新画面被取走、一帧完整传完；帧计数跟随面板自己的脉冲，单靠它不能说明有画面
sysctl kern.opd2515.disp_cold_status           # 停在哪一步、出错原因、断电和重建耗时（微秒）、最近一次测试结论；串口 dpu cold。diff 是重建后和断电前读数不同的寄存器个数（时钟、PHY、DSI、DPU），状态类寄存器本来就会变；逐个列在串口日志的 dpu cold 行里
sudo sysctl -w kern.opd2515.disp_cold=1        # 每次系统睡眠都让显示控制器断电，醒来重建（0 不断电，默认）；详见第 9 节
sudo sysctl -w kern.opd2515.deep_sleep=1       # 系统睡眠时让芯片核心供电（CX）和主晶振断电（0 关闭，默认）；各项条件和看门狗见第 9 节
sysctl kern.opd2515.deep_sleep_status          # 最近 8 次睡眠：没有深睡的原因、完成了哪些条件、cxsd/aosd 毫秒数
sudo sysctl -w kern.opd2515.wifi_auto_rejoin=1 # 路由器不再认得平板时断开并重新连接 Wi-Fi（0 关闭，默认）；串口为 s6 wifi link auto on|off
sudo sysctl machdep.opd_slide_run=1            # 16 KiB 链接页缺的部分一次读完（0 逐页读，默认）；启动参数为 opd_slide_run=1
sudo sysctl -w kern.opd2515.bt_le_reset=1      # 蓝牙芯片拒绝全部旧式低功耗命令时复位蓝牙（0 只计数，默认），10 分钟内最多 3 次；启动参数 bt_le_reset=1
                                               # 计数在串口 bt status 的 leRefused(hits=)；复位时已连接的蓝牙设备会断开一次
sudo sysctl -w kern.opd2515.wifi_link_quality=0 # 不把 en0 的信号档位（好/差/很弱/断开）报给系统（默认 1，上报）；用 ifconfig -v en0 查看
sudo sysctl -w kern.opd2515.usbnet_lazy=1      # USB 网卡 en1 空闲时少查收包：1 秒无流量后 16 ms 一次，没有连接时 100 ms（0 为 4 / 20 ms，默认）
                                               # 停顿后的第一个包最多晚 12 ms；串口 usbnet 显示当前间隔和累计次数
sudo sysctl -w kern.opd2515.charge_rescue=1    # 快充线程 10 秒没有动静时，由电池驱动停掉快充、恢复普通充电，之后到重启前不再快充
                                               # （0 默认：只记日志和次数；次数看 kern.opd2515_fastchg_diag 的 guard 行）
sudo sysctl -w kern.opd2515.charge_guards=0    # 关掉充电的核对（1 默认）。打开时：充电泵停机后读回确认，没确认就留着泵自己的 1 秒看门狗并等它停泵；
                                               # 固件确认输入已关才启动泵，5 秒没确认就结束这次快充；batt suspend 恢复时，-1 得到确认才算恢复，否则每 1–2 秒重发；
                                               # SuperVOOC 里主泵的故障标志不论在哪一步读到都结束快充，200 ms 收不到充电头的帧就停泵，不存在的命令不回答；
                                               # 快充限温取默认档和当前性能档中更严的一个；电池读数的年龄把睡眠时间算进去
sudo sysctl -w kern.opd2515.bad_cable_hold=1   # 充电头报过「线材不良」后，到它断电（拔下）为止不再试 SuperVOOC，改用 PPS / 固定 PD / 普通充电
                                               # （0 默认：几秒后再试）；报过没有看 kern.opd2515_fastchg_diag 的 cableBad
sudo sysctl -w kern.opd2515.plain_charger_boost=1   # 普通 5 V 充电头（固件报类型 2）的输入电流从 0.5 A 逐级加到 2 A：0.5/0.9/1.2/1.5/1.75/2 A，
                                               # VBUS 连续两次低于 4.5 V（电池高于 4.1 V 时 4.55 V）就退一级；电脑口不经过这里（0 默认：固件的 0.5 A）；
                                               # 需要快充线程在工作（kern.opd2515_fastchg 不为 0）；现值和这个充电头的上限看 kern.opd2515_fastchg_diag 的 plain
sysctl kern.opd2515.plug_temp                  # 插头温度，只显示、不接任何动作：USB 口左右触点、USB 小板连接器、电池连接器；有人读才测，最多 2 秒一次。
                                               # 左触点和电池连接器经过 PMIC 的 GPIO（PM7550BA GPIO 6、PM8550 GPIO 2）：不归本处理器的不读不写，显示 not ours
sysctl -w kern.opd2515_usbcon_reconnect=1      # DWC3 软断开重连，原地恢复 /dev/cu.usbmodemOPD25151
sysctl -w kern.opd2515_reboot_gbl=1            # 0 按键一次性直进 GBL Fastboot (0x3d)
sysctl -w kern.opd2515_reboot_gbl=2            # 0 按键一次性单次切回原厂 Android (0x3e，保留 BDS 默认项)
sysctl -w kern.opd2515_reboot_gbl=3            # 普通 PSCI 复位至 BDS 默认项
```

### 3. 显卡卡死后自动恢复（默认关闭，需要 `sudo`）
```bash
sudo sysctl -w kern.opd2515.gpu_recover=1         # 打开；重启平板后回到关闭。在控制中心「电源与系统」里打开则重启后保留
sysctl kern.opd2515.gpu_recover_status            # 恢复次数、停在哪一步、最近一次卡死时的寄存器；串口为 gpu recover
sudo sysctl -w kern.opd2515.gpu_recover_inject=4  # 测试：显卡空闲时断电重启一次
sudo sysctl -w kern.opd2515.gpu_recover_inject=1  # 测试：驱动自己的命令卡死；2 = 下一个应用的命令，3 = 窗口服务的命令
sudo sysctl -w kern.opd2515.gpu_recover_inject=5  # 测试：显卡断电后不再启动，平板应有序重启（开机满 5 分钟后）；先保存好文件
sudo sysctl -w kern.opd2515.gpu_recover_inject=0  # 放行测试造成的卡死，不重启显卡
```

- **做什么**：看门狗每 2 秒检查一次，命令环至少 10 秒没有进展时（提交后约 10 到 12 秒），停止提交，断电重启显卡，丢掉卡死的命令和同一应用排在后面的命令，其余应用的命令按原顺序重新执行。
- **卡死的应用**：第一次收到出错计数，第二次起不能再提交，由应用自己的驱动报告设备丢失。窗口服务例外：只丢掉画面，不禁止提交。
- **断电前命令又有进展**：说明只是慢，不算卡死，不计出错；没完成的命令全部重新执行。卡死期间提交太多、要重新执行的命令已被覆盖时，未完成的命令全部丢掉。
- **限频**：10 分钟内最多重启 3 次，再卡死就给显卡断电，不再启动，按下一条重启平板；重新写入 `gpu_recover=1` 会清零计数。
- **显卡彻底起不来**：断电没有完成、三次上电都没成功，或 3 次重启已用完时，先让等显卡的线程退出（最多 5 秒），再像「重新启动」一样结束应用、写完文件并重启平板。应用里没保存的内容会丢。开机不到 5 分钟时，等满 5 分钟再重启，避免反复重启而没有时间处理；系统睡眠期间等到醒来。等待时画面停住，SSH 可用时写 `gpu_recover=0` 就取消重启。`gpu_recover=0` 时不会重启平板。
- **显卡没有启动或已停用时**：只能写 0，写 1 返回 `ENXIO`。控制中心里保存过「开」时仍显示为开，注明没有生效，可以关闭。
- **不会硬断电的情况**：显卡总线不确认停止，或显卡核心、CX 电源域没有真正断电。这时显卡停用，平板有序重启，未完成命令用到的内存不归还，状态里 `dead=1`，`step` 是停下的步骤。
- **重新上电没成功**：先确认显卡已断电，再试，共 3 次（间隔 20 毫秒、500 毫秒），状态里 `ups` 是用掉的次数。不能确认断电就不再试。TrustZone 回答忙（`-12`）时同一个调用最多重试约 1 秒。
- **重启时不关显卡的两个 LLCC 缓存分区**（SCID 9、11）：系统运行中关掉它们，约 1 秒后音频处理器会一直卡死；分区保持打开，重新上电时原样使用。
- **尚未在真机验证**：同一次开机内第二次上电（包括 TrustZone 重新认证 zap 着色器）。首次测试请连着串口，保存好文件，先用 `gpu_recover_inject=4`。

### 3.1 选择哪些程序用 NativeMetal（默认全部用 AdrenoMetal，需要 `sudo`）
先把 `NMAdrenoMetal.bundle` 装进 `/Library/GPUBundles`，并让它的 CDHash 进入信任缓存；没装时，名单里的程序找不到 Metal 设备。
```bash
sudo sysctl -w kern.opd2515.nm_list=OPDMark            # 只有这些程序用，逗号分隔，写完整进程名（最多 32 个字符）
sudo sysctl -w kern.opd2515.nm_list=/                  # 全部程序
sudo sysctl -w kern.opd2515.nm_list=/,-WindowServer    # 全部，除了窗口服务
sudo sysctl -w kern.opd2515.nm_list=off                # 谁都不用
sudo sysctl -w kern.opd2515.nm_list=boot               # 交回给启动参数，开机时就是这个值
sysctl kern.opd2515.nm_status                          # 生效的名单、来源、自动退回是否打开、计数、是否已退回
```
只影响之后启动的程序，已经打开的程序继续用原来的驱动。重启平板后回到 `boot`。

名单按这个顺序决定，第一个成立的生效：

| 顺序 | 条件 | 谁用 NativeMetal | 自动退回 |
|---|---|---|---|
| 1 | `nm_list` 不是 `boot` | `nm_list` 写的程序，不看启动参数 | 开；启动参数 `agx-nmfb=0` 关闭 |
| 2 | 启动参数 `agx-nmone=0` | `agx-nmv2=` 写的程序，写法与上面相同 | 关；`agx-nmfb=1` 打开 |
| 3 | 都没有（`agx-nmone` 默认为 1，此时不读 `agx-nmv2`） | 没有，全部用 AdrenoMetal | 不适用 |

**自动退回**：窗口服务用 NativeMetal 启动后没有出过画面就结束，或活了不到 1 分钟，记一次；连续两次后，之后启动的程序全部用 AdrenoMetal，直到重启平板或重新写入 `nm_list`。活过 1 分钟且出过画面则清零。结束是在下一个窗口服务启动时发现的，所以 1 分钟内连续两次注销也会算进去。窗口服务结束会带走整个登录会话，没保存的内容会丢。

### 3.2 后台大计算时给窗口服务让位（两个开关都默认关闭，需要 `sudo`）
显卡只有一条队列，先交先做，做到一半不能打断。一个程序一次交很多长任务时，桌面的下一帧要排在它们后面。
```bash
sudo sysctl -w kern.opd2515.gpu_share=8          # 其他程序没做完的任务到上限时，先等自己最早的那个做完再交新的
                                                 # 8：按任务长短定，1.5 毫秒以上 1 个，更短 4 个，不知道长短 2 个；1~7：固定个数；0：不限
sudo sysctl -w kern.opd2515.gpu_frame_fence=1    # 一帧只等交出时已在队列里的任务和窗口服务自己的任务，不等别的程序后来交的
sysctl kern.opd2515.gpu_share_status             # held：让位次数；job_us：最近一次让位的程序每个任务多久；shorter：少等了任务的帧数
```
- `gpu_share` 只在窗口服务 0.1 秒内画过东西、显卡已跑到当前允许的最高档附近时让位，每次最多等 0.2 秒。计算会变慢。
- 用 NativeMetal 的程序自己会等显卡，`gpu_share` 不再让它等；这次提交已经等过前一个任务的也不再等。
- `gpu_frame_fence` 如果等错任务，画面会撕裂或出现没画完的内容，看到就写回 0。
- 单个任务本身很长（例如 30 毫秒）时，两个开关都不能让桌面插到它前面。

### 4. 每个应用占用的显存
```bash
python3 scripts/usb_console.py --send 'gpu agx'
# [agx] TextInputSwitch(812): bo=207 own=323584K view=25600K big=131072K later=0K imp=0K made=350
# [agx]   K:n/nv 16:40/2 32:9/0 128:150/0 1024:1/1 4096:5/2 8192:1/1 131072:1/1 pvt=2/139264K 8M+=2/139264K
# [agx] END clients=22 busy=0 own=6889472K
```
上面的数字只是格式示例。每个连接先有两行，没有提交过命令的也列出。第一行：`bo` 是缓冲个数；`own` 是内核替它分配并锁住的物理内存（`footprint` 和 `vmmap` 里看不到）；`view` 是其中 CPU 映射过的部分；`big` 是 `own` 里最大的一块；`later` 是还没分配物理内存的缓冲（见下），不算在 `own` 里；`imp` 是应用自己的内存（IOSurface 等），不算在 `own` 里。末行 `own` 是合计，`busy` 是当时被占用、没有统计到的连接数；`made` 是这个连接累计新建过的缓冲数。

第二行按大小给 `own` 里的缓冲分档：`128:150/0` 表示大于 64 KiB、不超过 128 KiB 的缓冲有 150 个，其中 0 个没有 CPU 映射；最后一档写成 `>131072`。`nv` 只看缓冲当前有没有 CPU 映射。`pvt` 是样子像着色器私有内存的缓冲（没有 CPU 映射、大小是 2 的幂、至少 8 MiB）的个数和总大小；`8M+` 是所有不小于 8 MiB 的缓冲，不论有没有 CPU 映射。

`pvt` 是估计值，可能多算也可能少算。多算：应用自己的大纹理正好是这种大小。少算：Turnip 从“已释放、等待复用”的缓冲里取一块做私有内存时，只取有 CPU 映射的（要用 CPU 清零），而且可以比需要的大 1/4（例如需要 16 MiB，拿到 20 MiB），这样的块不计入 `pvt`。私有内存每块至少 8 MiB，所以 `8M+` 才是它的上限。

**各种缓冲的来源和大小**（Mesa Turnip 与 metal2vulkan 源码，Adreno 829）

| 来源 | 大小 | 在 `gpu agx` 里的样子 | 会不会还回去 |
|---|---|---|---|
| 着色器私有内存 | 4 个着色器处理器 × 4096 个线程 × 每线程字节数（按 2 的幂取整，至少 512 B），即 8、16、32、64、128、256 MiB…；按线程、按波次两种布局各一块 | 新建的计入 `pvt`；复用来的有 CPU 映射，只计入 `8M+` | 不会。需要更大的一块时新建，旧块仍被用过它的着色器引用；每种布局的新旧块合计小于最大一块的 2 倍 |
| 着色器代码 | 每块 128 KiB，多个着色器共用；更大的单独一块 | `128` 档，CPU 映射过，和 128 KiB 的命令流块分不开 | 不会。设备级的内存缓存一直引用编译过的着色器，应用释放管线也不减少 |
| 命令流 | 每个命令缓冲 7 条，首块 8 或 16 KiB，写满后下一块翻倍，最大约 4 MiB | 16 KiB 到 4 MiB 各档，CPU 映射过 | 重置时每条只留最后一块；最多保留 64 个空闲的命令池 |
| 可见性数据 | 32 ×（0x4040 + 0x1040）+ 256 B，约 0.63 MiB；溢出时加倍 | `1024` 档起；新建的没有 CPU 映射，复用来的有 | 加倍后不缩小 |
| 参数环 | 每块 2 MiB | `2048` 档，CPU 映射过 | 不会，保持在同时使用量的峰值 |
| 描述符池 | 每个设备一块，约 5 到 6 MiB | `8192` 档，CPU 映射过 | 固定 |
| 复制用的临时块 | 2 的幂，每种大小一块 | 各档；新建的没有 CPU 映射，8 MiB 起也计入 `pvt`；复用来的有 CPU 映射 | 不会，合计小于最大一块的 2 倍 |
| 内存池（缓冲、小纹理） | 每个单元 4 MiB，更大的单独分配 | `4096` 档 | 空闲约 5 秒后归还；单元里还有一个小对象时整个单元保留 |
| 已释放、等待复用的缓冲 | 原来的大小 | 原来的档 | 空闲约 2 秒后归还 |

**区分步骤**
1. 开机后、打开应用后、连续使用一段时间后各运行一次 `gpu agx`，按同一个 PID 比较两行。
2. 私有内存同时看 `pvt` 和 `8M+`：`8M+` 小，就能排除私有内存；`pvt` 小而 `8M+` 大，不能排除。`pvt` 变大而 `subs` 不变或没有 `subs` 行时，很可能是编译管线时新建了私有内存。
3. `128` 档增加可能是着色器代码，也可能是命令流，内核里看不出区别。命令流写满后按 16、32、64、128、256 KiB 翻倍，重置后每条只留最后一块，所以只有 `128` 档增加也不能排除命令流。反复做同样的操作：命令流会停在同时使用量的峰值，不再增加；每次打开没用过的界面或应用功能才增加、之后不回落的，更可能是着色器代码。
4. 停止操作 10 秒后再看：减少的部分是内存池和等待复用的缓冲。不减少的部分除了上表里“不会”还的，还有应用仍在使用的纹理和缓冲、被小对象占住的内存池单元、留下的命令流和描述符池，只看一次分不开。把同样的操作重复几轮，每轮停下 10 秒后记一次：逐轮升高的是在累积；持平的没有累积，但其中可能有一直占着的旧私有内存块。
5. `made` 增加很多而 `bo` 不变：缓冲在正常地新建和释放，没有累积。

以上大小和归还条件来自源码，`gpu agx` 的分档输出尚未在真机验证。Turnip 不在本仓库里，修改方案见下。

**减少占用的方案（未实现，要改 UniXNU 仓库里的 Mesa 补丁）**
- 旧的私有内存块不能只等显卡用完就释放：块的地址和大小写在每个着色器的命令里，用过旧块的着色器以后还会访问它。
- 改动较小的一种：创建设备时按环境变量给出的每线程字节数直接分配一块，默认不启用。之后不超过这个大小的着色器都用同一块，不会留下 8、16、32 MiB 等旧块；代价是用不到这么大的应用也会占用它。
- 彻底的一种：绑定管线时再写入私有内存地址，着色器不再引用旧块，旧块随命令缓冲用完后释放。要改动每种着色器的命令生成。
- 让设备级缓存不再长期引用着色器，能同时释放代码和旧的私有内存块；但不同管线缓存共用着色器依赖这份引用，要一起改。
- 先按上面的步骤用 `pvt`、`8M+` 和 `128` 档确认占用确实来自这两项，再决定是否修改。

**大块显存推迟到第一次使用时分配（默认关闭，需要 `sudo`）**
```bash
sudo sysctl -w kern.opd2515.gpu_lazy_mb=1    # 1 MiB 及以上的缓冲推迟分配；0 关闭；重启平板后回到关闭
```
- 只影响之后新建的缓冲，已经打开的应用要重新打开。
- 推迟的缓冲在 CPU 第一次映射它，或这个连接下一次提交命令之前分配。提交时不知道显卡会用到哪些缓冲，所以会把已经有显卡地址的一次分配齐：从不提交命令的进程能省下这部分内存，提交过命令的应用占用不变，第一次提交会慢一些。
- 开关关闭时，`subs` 行没有出现的连接（没提交过命令）的 `own - view` 大致就是能省下的上限。
- 提交时内存不够，应用会收到设备丢失，而不是创建管线失败。
- 尚未在真机验证。

### 5. 视频编码采用应用的设置（默认为 2，需要 `sudo`）
```bash
sudo sysctl -w kern.opd2515.vt_enc_props=0    # 0 关闭；1 收到第一帧才启动编码；2 再加上编码途中更新；重启平板后回到 2
```
- VideoToolbox 在创建编码会话时就让驱动启动，这时应用还没来得及设置属性。固件只在启动前接受的几项（档次、级别、帧率、颜色）因此一直是默认值，帧率固定按 30 算：60 帧的视频每帧分到两份码率，文件接近要求的两倍大；文件里没有颜色说明，HDR 录像会按普通颜色播放。
- 设为 1：设备在创建时准备好，收到第一帧才启动，启动前把应用的设置告诉固件。启动失败时应用在第一帧收到错误，而不是在创建时。文件和格式描述会写上应用给的色域、传输函数和矩阵；全范围（`420f`）画面直接编码并标明，不再先转成 `420v`。
- 设为 2：另外按每帧的时间戳实测帧率，变化超过 1/32 就在编码途中告诉固件，应用没给或给错帧率时码率才准。`RealTime` 会话不会低于应用给出的帧率。途中改颜色也会生效，并从一个关键帧开始。固件遇到不接受的属性会结束整个会话，发送失败时串口 `video status` 的失败阶段为 100（帧率）或 101（颜色）。
- 只影响之后新建的编码会话。真机上 1 导出的 HEVC 和 H.264 文件带有 bt709 颜色说明，帧数完整；2 尚未在真机验证途中更新。

### 6. 播放中途换分辨率的视频（默认打开，需要 `sudo`）
```bash
sudo sysctl -w kern.opd2515.vt_size_change=0    # 0 关闭；1 画面大小或位深变化时重新准备解码缓冲；重启平板后回到 1
```
- VP9 和 AV1 视频可以在关键帧直接换画面大小，文件或网页不会另外通知。关闭时解码器停在换大小的地方：AV1 要等无应答处理重建会话后才从下一个关键帧继续，VP9 不再出画面，Safari 重新打开前也播不了别的 VP9 视频。
- 设为 1：先把旧大小的画面全部交出，再停下输出、归还旧缓冲、按新大小准备，并让播放器一方建立新的像素缓冲。固件不接受时放掉这个解码会话，从下一个关键帧重新开始，串口 `video status` 的失败阶段为 103（停止输出）、104（归还缓冲）或 105（重新准备）。
- 开关对正在播放的视频也生效，从下一次换大小开始；已经停在换大小处的视频要重新打开。

### 7. 丢了一帧之后的视频解码（默认关闭，需要 `sudo`）
```bash
sudo sysctl -w kern.opd2515.vt_lost_frame=1    # 0 关闭；1 帧没能送进解码器时按下面处理；重启平板后回到 0
```
- 内存不够、分段送来的帧缺了一段、排队太多时，会有一帧没进解码器，按失败交还给播放器。播放停顿后重新启动解码会话要用“上一个关键帧以来的帧”，其中缺了这一帧，画面会一直错到下一个关键帧。
- 设为 1：这些留存的帧随丢失的帧一起清掉。VP9 和 AV1，或者丢的本身就是关键帧时，后面的帧直接按丢弃交还，直到下一个关键帧。H.264 和 HEVC 丢的是普通帧时照常往下解，画面会花到下一个关键帧，但不会停住。
- 设为 0 时，只有超过解码器输入缓冲大小的帧会清掉留存的帧，后面的帧不丢。
- 对正在播放的视频也生效：改回 0 后，等关键帧的视频从下一帧起照常解码。尚未在真机验证。

### 8. 解码画面的缓冲保持就绪（默认关闭，需要 `sudo`）
```bash
sudo sysctl -w kern.opd2515.vt_keep=1    # 0 关闭；1 播放器的画面缓冲在两帧之间保持锁定和映射；重启平板后回到 0
```
- 解码器直接写进播放器自己的画面缓冲，同样几个缓冲反复使用。设为 0 时每帧都要锁定内存、建立解码器的映射，交出画面后再拆掉；设为 1 时每个缓冲只做一次，之后每次使用前核对地址后面仍是同一块内存，不是就重新来。
- 空闲的缓冲会一直占着物理内存：每个解码会话最多 24 个、384 MiB，全部会话合计最多 512 MiB。系统内存紧张、播放暂停满 1 秒（既没有新的帧，也没有画面交出）、换画面大小或会话结束时放掉；内存紧张时最迟 1 秒内放掉。解码器手里正在用的缓冲不受影响。
- 可以在播放中切换，从下一帧开始生效。串口 `video keep` 查看统计，`video keep 0`、`video keep 1` 与上面的命令改同一个开关：`hits` 是直接复用的次数，`changed` 是同一个缓冲换了内存的次数，`tight` 是因为内存紧张或关掉开关而放掉的个数，`idle` 是当前空闲缓冲占的内存。
- 尚未在真机验证。

### 9. 调频与省电开关（默认关闭）

- **启动参数 `opd-gov-early=1`**：CPU 调频和温控在驱动启动后第 6 秒一起开始，不等到第 75 秒；大于 6000 的值按毫秒计。只在 `opd-stage7` 打开时有效，显卡调频、空闲休眠和内存自动档仍在第 75 秒开始。那时固件有任何一条请求没有答全就不启动，第 75 秒从头再问一遍。串口打印启动前两组核心的实际频率：`[s7] early gov on at 6000 ms, clocks before …`。
- **`sudo sysctl -w kern.opd2515.dark_busy_boost=1`**：息屏后某组核心连续满载 0.3 秒，上限从 1.2 GHz 提高到 2.016 GHz（核心 0～5）或 2.477 GHz（核心 6、7），负载降到一半以下就恢复。温控上限和低电量模式的上限仍然生效；温控关闭或读不到这组核心的温度时不提高；传感器没有供电或时钟时读数是 0.0 或 -0.1 °C，也算读不到。核心 6、7 的 3.8 GHz 加速用同一个判断。
- **`sudo sysctl -w kern.opd2515.thermal_blind=1`**：所有芯片温度传感器都读不到（或电池高于 5 °C 而芯片读数不高于 0 °C）满 1 秒，两组核心降到最低频率，显卡降到 195 MHz；写 `2` 时满 1 分钟还会直接断电，这一分钟从写入 `2` 且读不到温度时开始算，改回 `0` 或 `1` 就清零。打开后，显卡自己的传感器没有读数时按全片最高温限频。默认 0 只记录。睡眠期间和唤醒后 5 秒不计时。`sysctl kern.opd2515.thermal_blind_seen` 是开机以来的次数，应一直为 0，确认后再打开。
- **`sudo sysctl -w kern.opd2515.cpu_disk=1`**：读写存储时处理器待命。每秒完成 250 条以上存储命令时，两组核心不低于 1.7 GHz，持续时逐步加到 2.7 GHz，最后一条之后 60 毫秒结束；亮屏时这段时间核心只进浅空闲（WFI），不进 C4。温控、息屏、后台限频和用户设的上限仍然优先，低电量模式、压力 2 以上或读不到芯片温度时完全不起作用。读写期间 `poll_grid` 的节拍会退出，两个开关的功耗要分开测。默认 0。
- **`sudo sysctl -w kern.opd2515.cpu_wall=1`**：向固件查询一次两组核心的硬件限频温度（调频线程之外的一层硬件保护），只读，不改值。结果用 `sysctl kern.opd2515.cpu_wall_status` 看，单位是千分之一摄氏度；`rc=0` 表示有回答，`-1` 到 `-99` 是固件自己的错误码，`-101` 以下是没有完整的应答。串口 `s6 wall` 做同样的查询。写 `2` 时，对回答高于 95 °C 的那组核心写入 95 °C（和安卓相同，不会写别的值，也不会调高），写后读回；没有成功就每 5 秒再试，最多 60 次，每次系统睡眠醒来 5 秒后重新核对。状态开头是 `set`、`trying` 或 `NOT SET`。改回 `0` 只是不再重试，固件里的值留到重启。默认 0，不查询也不写。
- **`sudo sysctl -w kern.opd2515.sleep_charge_retry=1`**：系统睡眠前快充 5 秒内没有停下时，这次只睡约 60 秒，然后不亮屏醒来，让充电重新开始，再睡时重新等它停。连续失败时间隔依次加倍，最长 1 小时；快充正常停下或中间亮屏用过就重新从 60 秒算。更早的闹钟仍然优先。没有这一步时，充电输入会在整段睡眠里关着。写 `2` 供测试，每次睡眠都按没有停下处理。默认 0。
- **`sudo sysctl -w kern.opd2515.disp_cold=1`**：系统睡眠时显示控制器、DSI 和它们的时钟、PLL 全部停下，电源域断电；醒来先按睡前保存的寄存器重建，再唤醒面板。面板没有熄灭、五条通道没有进入 ULPS 或外接屏还在用时不断电，照常睡眠。重建失败，或面板随后第一次点亮时没有收到完整的一帧，都会每 5 秒重试，共 3 次，仍然不行就有序重启。显示供电（MMCX）的档位不变，因此这个开关本身不会让芯片进入更深的睡眠，要用下面的 `deep_sleep`。显示颜色处理模块（DSPP）不保存，重建后是直通状态。默认 0，尚未在真机验证；先用 `disp_cold_test` 单独验证。
- **`sudo sysctl -w kern.opd2515.deep_sleep=1`**：系统睡眠时芯片核心供电（CX）和主晶振断电。默认 0，重启后回到 0，整套流程尚未在真机验证。
  - 依次做：启动看门狗，等音频处理器休眠，显卡断电，显示按 `disp_cold` 的顺序断电，换上深睡用的投票；醒来反过来恢复。任何一步没做成，已经关掉的恢复，等显卡重新运行后，这次按普通睡眠处理，原因写在 `deep_sleep_status`。显卡没有回应或 8 秒内没有恢复时这次不睡，之后不再深睡，直到重新写 `deep_sleep`。
  - 下列情况按普通睡眠处理：快充没有停下，USB 控制器在工作，正在播放视频或使用摄像头，下一个闹钟不到 30 秒，或「唤醒以供网络访问」生效（`deep_sleep_net=1` 时仍深睡，但深睡中网络能否唤醒没有验证）。
  - `deep_sleep_parts` 是各项条件相加，默认 511，可以单独去掉：1 PCIe 状态管理器放手，2 告诉 AOP 允许 CX 断电，4 显卡断电，8 撤回 SN1、SN5、IP0 总线，16 撤回 nsp2，32 显示断电，64 显示供电（MMCX）降到 0，128 唤醒投票逐条等完成，256 要求音频处理器已休眠。64 必须同时有 32 和 128，否则自动去掉；显示没有确认断电时，64 不会生效。1、2 用过后到重启才能撤销；8 用过后，之后每次睡眠都继续撤回这三条总线，也到重启为止。所以排除条件时每组重启一次。
  - `deep_sleep_guard` 选卡死时怎么办。虚拟机管理程序的看门狗 30 秒没人喂就重启平板，而睡眠中没有程序能喂它。用看门狗时必须先关掉内存转储（`deep_sleep_status` 的 `dump=off, read back`），否则到期可能停在黑屏的转储模式，所以关不掉就按普通睡眠处理。`2`：始终分成 20 秒一段，段间醒来喂一次，全程有保护，代价是每 20 秒醒一次的耗电。`1`（默认）：先分段，直到本次开机有 3 次深睡确实断过 CX、并且唤醒投票自己完成（`proven=3`）；之后每段最长 5 分钟，处理器停下期间看门狗也停，醒来后先重新启动它、确认投票，再访问其他硬件；停下期间卡死只能长按电源键。`0`：不用看门狗。
  - 连续 3 次完成了 `deep_sleep_parts` 要求的条件、睡满 15 秒而 `cxsd` 仍是 0，就不再尝试，直到重新写 `deep_sleep`。读不到音频处理器的睡眠记录时，不把它算作没完成。
  - 状态里的 `votes` 是唤醒投票的结果：`done` 自己完成；`stale, sent again` 睡前读到的就是已完成，说明状态是旧的，已直接补投；`repeated` 10 毫秒内没完成，已补投；`not reported, answered directly` 硬件没有给出完成状态（这颗芯片总是这样），醒来后直接再投一次 CX、MX 和 mmcx 并得到应答，与 `done` 同样计入 `proven`；`not sent` 没有停核或没有撤票。
  - 深睡中合盖、开盖和插拔充电器的消息可能唤不醒处理器，最迟在下一段开始前处理：分段时 20 秒，不分段时 5 分钟。电源键和闹钟走单独的唤醒通路。
- **`sysctl -w kern.opd2515.ddr_auto=0`**：关闭内存自动档。开机第 75 秒驱动会自动打开它；在那之前写过 `0`（或串口 `ddr auto off`）就保持关闭，直到写 `1` 或重启。
- **`sudo sysctl -w kern.opd2515.poll_grid=1`**：画面静止、没有输入 1 秒且负载低时，Wi-Fi、蓝牙、USB、按键、手写笔充电、GPU、音频和调频线程都在同一个 16 ms 节拍上醒来，处理器才有整段空闲时间。写 `2` 时熄屏后也这样，节拍 30 ms。默认 0。触摸线程不参与；一有输入、动画或负载就恢复各自的周期。芯片到 60 °C 或正在限温时，调频线程仍每 12 ms 检查温度。`sysctl kern.opd2515.poll_grid_enters` 是进入次数。

### 10. 隔空投送（AWDL）发送开关：串口 `s6 wifi awdl …`
重启后回到默认值。`s6 wifi awdl status` 的 `switches` 行和 `tune` 行打印当前值。

| 命令 | 默认 | 作用 | 默认值的理由 |
|---|---|---|---|
| `nocabq <0\|1>` | 0 | 1：对 `vdev 1` 发 `WMI_VDEV_PARAM_DISABLE_CABQ`（`0x86`），固件不再把组播和管理帧留到休眠设备醒来的时刻。写入后立即发送，接口每次启动或重启后重发 | 效果只有 PR 174 作者在固件 16.0.8.310 上的自述；固件对这条命令没有应答，`sent` 只表示已发出。en0 不受影响 |
| `idlemif <0\|1>` | 0 | 1：两个接口不在同一信道、3 秒没有 AWDL 数据时，听到 -72 dBm 以上的设备，距上一个 MIF 满 250 ms（en0 忙时 500 ms）就回应；主设备刚到信道时为 450 / 750 ms。0：固定每 500 / 1000 ms 一个 | 管理帧太密时固件会整批拒发，连续 6 个就重启接口。先单独确认 `nocabq` 的效果再打开 |
| `tune cold <0-64>` | 0 | 不为 0：16 个时隙里只有 1–3 个在本信道的设备，只在时隙开头这么多 TU 内发送，从第一次起就用 6 Mbit/s，最多等 2 秒 | 设备整个时隙都在听时，这会减少可用时间，成批的帧会因此丢失；空闲的 iPhone 属于哪一种没有测过。要试用 24 |
| `tune sametail <0-32>` | 8 | 两个接口在同一信道时，设备离开前最后这么多 TU 不再发送 | 这条路上的帧只发一次，一次放进去的数量不限，留 3 TU 不够发完。不依赖固件行为 |

- `status` 的 `switches` 行还有：`stopTimeout`（`VDEV_STOP` 没有应答的次数）、`offLastErr`（最近一次 `WMI_OFFCHAN_DATA_TX` 失败的状态码）、`txWhileDown`（接口没有启动时拒绝的帧数）。
- 设备 1.5 秒内确认过单播帧时，连续 24 个管理帧被拒才重启接口，其余情况是 6 个；`txmode 3` 始终是 6 个。

---

## 三、本地 `capture/` 目录布局约定（gitignored，严禁入仓）

> **版权与合规提示**：`capture/` 目录已在 `.gitignore` 中排除，且受 `scripts/check_pr_hygiene.py` 强制拦截。如需开展底层驱动开发或离线真值对照，请从**你自己的设备**本地只读提取并按以下标准路径存放，**严禁提交到 Git 或 PR**：

| 类别 | 建议本地路径（gitignored） | 说明 |
|---|---|---|
| OPPO 官方开源内核参考源码（`oppo/sm8845_b_16.0_pad_mini`） | `capture/oppo-kernel/` | 浅克隆 OPPO 官方 `SM8845P` 三仓：`android_kernel_common_oppo_sm8845`（GKI 主干）、`android_kernel_oppo_sm8845`（构建入口/顶层工程）、`android_kernel_modules_and_devicetree_oppo_sm8845`（外设驱动 + DTS，查屏幕/触控/电池充电/音视频/传感器最有用），详见 [docs/DEV_WORKFLOW.md §5.1](DEV_WORKFLOW.md#51-oppo-官方开源内核仓库专对-oppo-pad-mini--sm8845p) |
| 实机设备树与内存映射 | `capture/live.dts`、`capture/iomem.txt`、`capture/gpt-tables.txt` | 物理地址、中断号、SMMU SID 与分区边界真值 |
| 原厂内核模块（`.ko`） | `capture/groundtruth/ko/vendor_dlkm/lib/modules/` | 供 `scripts/ko_decompile_cache.py` / `ko_disasm_cache.py` 本地建缓存 |
| 闭源固件分段（ELF / `Data.msc`） | `capture/groundtruth/wpss-fw/` | 供 `scripts/fw_cache.py` 本地建索引与解码日志 |
| 原厂运行态静态快照 | `capture/runtime-diff/<tag>/` | 由 `bash scripts/capture_android_runtime.sh <tag> --subsys=<...>` 自动生成 |
| 原厂动态 eBPF 轨迹与 Diff | `capture/live-trace/<tag>/` | 由 `bash scripts/trace_android_live.sh` 与 `scripts/diff_runtime_trace.py` 自动生成 |
| 离线反编译/反汇编/固件缓存 | `capture/.decompile_cache/`、`capture/.disasm_cache/`、`capture/.fw_cache/`、`capture/.macos_re_cache/` | 工具自动维护的本地加速缓存 |
