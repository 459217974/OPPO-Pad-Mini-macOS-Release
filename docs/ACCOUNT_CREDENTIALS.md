# 账户凭据（`aks-fv`）

> 状态：默认打开，启动参数 `aks-fv=0` 关闭。测试账户 `fvtest` 在 26C5035r 上真机通过：取得凭据、正确和错误密码、改密、连续输错后等待、重启后核对、关闭后回退。26C91 的 `opendirectoryd`、`PlistFile.bundle`、`sysadminctl` 与 26C62 逐字节相同，AppleKeyStore 框架的代码去掉地址后相同。主账户还没有凭据，做法见第八节。

## 一、解决什么问题

系统设置里的「仍要打开」等弹窗由 LocalAuthentication 校验密码。它每次都会附带一个授权上下文（ACM）。`opendirectoryd` 看到授权上下文后只接受 SEP 凭据，不看普通的密码哈希。账户没有 SEP 凭据时，密码正确也返回 5100。

AppleKeyStore 默认用软件实现这套凭据，和真 Mac 一样不需要额外设置：

1. 用密码和校验值核对密码。
2. 核对访问令牌。
3. 两项都通过，并且调用方给了授权上下文，才向 AppleCredentialManager 写入两条「密码已验证」记录。写入失败时整次校验返回失败。
4. 查询状态时报告账户是卷的所有者。

启动参数写 `aks-fv=0` 时，这些接口返回「不支持」，用于回退。没有 `acm_fastsim=1`（默认启动参数里有）或读不到芯片编号时也一样。只写 `aks-fv` 或写其他非 0 值等于打开。同一个参数写了多次时，内核取最后一个值。

接口可用时，内核提供只读的 `kern.opd2515_aks_fv`，值为 1；不可用时没有这一项。

## 二、接口

请求是 DER `SEQUENCE`，每个字段是 `OCTET STRING`，第一个字段是可以为空的参数。

| 编号 | 作用 | 参数之后的字段 |
|---|---|---|
| 74 | 签发访问令牌 | 密码、校验值、令牌 UUID |
| 75 | 校验登录 | 密码、校验值、令牌、授权上下文（0 或 16 字节） |
| 76 | 新建校验值 | 密码、账户 UUID |
| 77 | 更换密码 | 旧密码、旧校验值、账户 UUID、新密码 |
| 78 | 查询长度 | 1 是令牌，2 是校验值 |
| 84 | 操作 3 绑定令牌；操作 17 查询设备是否支持所有权 | 密码、校验值、令牌 |
| 85 | 查询状态 | 校验值或令牌 |

编号 74、75、76、77、84 用标量传请求的地址和长度，位置不同：74 和 77 是「地址、长度」，75 是「地址、长度、选项」，76 是「选项、地址、长度」，84 是「操作、参数、地址、长度」。78 和 85 的请求在结构输入里。

85 的回答是 DER `SET`。`libaks` 要求 `kid`、`id`、`sr` 是 `OCTET STRING`，令牌的 `kt` 等于 1，否则不接受这份状态。`opendirectoryd` 校验密码前先读令牌的状态。

- 调用者要有 `com.apple.keystore.filevault` 权限，不看是不是 root，和真 Mac 的 AppleSEPKeyStore 一样。26C91 上带这个权限的有 `opendirectoryd`、`authd`、`authorizationhost`、`coreauthd`、`storagekitd`、`keybagd`、`applekeystored`、`syspolicyd`、`fdesetup`，以及以登录用户身份为 LocalAuthentication 画密码框的 `coreautha`（系统设置、「密码」App 和其他要求验证机主的 App 的密码框）。`coreautha` 先读 85 号的令牌状态再用 75 号核对，凭据才会进入弹窗的授权上下文（未上机验证）。没有权限的 root 进程（例如 `sysadminctl`，它经 `opendirectoryd` 调用）不能直接调用。
- 空密码、含 NUL 的密码、超过 1024 字节的密码、格式或长度不符的请求一律拒绝。
- 密码不写日志，用过的缓冲区会清零。
- 每个账户前 9 次输错没有等待。第 10 次起依次等待 30 秒、1 分钟、5 分钟，之后每次 15 分钟。等待期间不校验任何密码，输对也会被拒绝。计数只在内存里，密码正确或重启后清零，不会永久锁定账户。
- 令牌属于整台设备，所有账户共用，所以只核对它的校验码，不与账户 UUID 比较。
- 84 的操作 17 回答「设备不支持所有权」。`opendirectoryd` 因此不更新启动安全策略，新建管理员时也不需要转移所有权。

## 三、数据布局的依据

| 内容 | 依据 | 结论 |
|---|---|---|
| 授权上下文的命令包（88 和 112 字节）、标志位、UUID 顺序 | 26C5035r 内核集合里的 AppleCredentialManager 反汇编，与平板同一版本 | 一致 |
| 请求格式、标量顺序、状态字段名和类型 | `libaks` 反汇编，26C5035r 与 26C62 的代码相同；Mac 上的 `libaks` 与 `handleFv` 互通测试 | 一致 |
| 所有者标志（`f` 的第 12 位）、等待时间、`DisabledTags` 的效果 | `PlistFile.bundle` 反汇编，26C5035r 与 26C62 的代码相同 | 一致，效果需要实测 |
| 数据卷能否保存登录记录 | 26C5035r 内核集合里 APFS 的反汇编：设备树 `/defaults` 要有 `no-effaceable-storage`（`board.toml`），否则写第一条记录时返回错误 6 | 需要实测 |
| 密码记录偏移 4 的 8 字节、令牌记录偏移 36 的 16 字节、状态字段 `sr` | 用途没有查明 | 填 0 |

请求与预期不符时返回参数错误。AppleCredentialManager 会检查每类记录的长度，长度不符就拒绝，校验随之失败。没有 `acm_fastsim=1` 时它会等待不存在的 SEP，所以接口不可用，也不向它发送请求。

## 四、安全边界

- 校验值由密码经 100000 轮 PBKDF2 计算，再用芯片编号派生的密钥做 HMAC。芯片编号不是秘密，它只把校验值绑定到这台平板。拿到文件和芯片编号的人可以离线猜密码，等待时间拦不住，要靠强密码。
- 凭据不含磁盘密钥，不能用于 FileVault。
- 令牌那条记录会同时进入 AppleCredentialManager 的全局集合，这是它自己的行为。

## 五、登录怎样判断密码

账户同时有 SEP 凭据和密码哈希时，`opendirectoryd` 按下面的规则判断：

| 情况 | 结果 |
|---|---|
| 校验附带授权上下文（弹窗） | 只看 SEP 凭据 |
| 普通登录，两边结论相同 | 按这个结论 |
| 普通登录，凭据正在等待 | 拒绝，正确密码也一样 |
| 普通登录，两边结论不同或凭据不可用 | 按密码哈希 |

- 普通登录通过不能说明凭据可用。要看 `opendirectoryd` 的日志：`Successful SecureToken authentication for <账户 UUID>`、`Failed SecureToken authentication for …`、`Verifier state for … account temporarily locked`。
- 登录记录（校验值）存在数据卷上，访问令牌是另一个文件，都不在 `dslocal` 里。`diskutil apfs listCryptoUsers /System/Volumes/Data` 可以列出登录记录。恢复 `dslocal` 不会恢复或删除它们。
- 改密中途断电后，两边可能对应不同的密码。普通登录按密码哈希，弹窗按登录记录。
- 自动登录的账户带有标记，只核对密码哈希，不经过这些接口。

## 六、账户标记与回退

`;DisabledTags;SecureToken` 和 SEP 凭据不能同时生效。带标记的账户，系统不当作 SecureToken 账户，按密码哈希登录。

- 带标记的账户不受这些接口影响，它的「仍要打开」也不会通过。
- 卷上没有任何登录记录时，没有标记的管理员在设置密码或下次用密码登录（包括自动登录）时就会取得第一个凭据。卷上已经有别的账户的记录时不会自动取得：`PlistFile.bundle` 记下 `not adding first user SEP credential, 1 SEP credential exists`。这个判断在 `opendirectoryd` 每次启动后只做一次，结论为「不添加」后，同一次开机里不再尝试。
- 新装的平板第一次登录时，主账户就会取得凭据，和真 Mac 设置完第一个账户一样。
- 内核不提供这些接口时，取得过凭据而没有标记的账户仍能用密码哈希普通登录，但改密和弹窗会失败。`opd-unlockd` 启动时会检查所有本地账户：读不到 `kern.opd2515_aks_fv=1` 时，给有 `;SecureToken;` 而没有标记的账户补上标记。`opendirectoryd` 启动较慢时最多重试 2 分钟。
- 换回不含这些接口的内核、AppleKeyStore 没有启动、或启动参数写了 `aks-fv=0` 时，也会补标记，不看启动参数里其他的 `aks-fv` 值。
- 去掉 `aks-fv=0` 不会自动去掉标记。登录记录还在，去掉标记后凭据重新生效。
- 没有标记、并且是最后一个凭据账户时，`opendirectoryd` 拒绝删除（`Last SEP credential user cannot be deleted`），也拒绝给它补标记（`User is the last SEP credential user, cannot disable`）。内核不提供这些接口时补标记能成功：`fvtest` 是唯一凭据账户时，第七节第 6 步的回退在真机上通过。
- 按反汇编，带标记的账户不算 SecureToken 账户，可以删除，它的登录记录留在数据卷上；`PlistFile.bundle` 的 `SecureTokenPurgeOrphaned` 删掉没有对应账户的记录，记录全部删完时一并删除访问令牌。这两点没有真机验证。

`opd-unlockd` 没有运行时，用 root 手动补上：

```bash
sudo dscl . -append /Users/fvtest AuthenticationAuthority ';DisabledTags;SecureToken'
```

## 七、真机验证（只用新建的测试账户 `fvtest`）

用 `tools/tablet/aks-fv-check.sh`。每次运行一步，不加 `--run` 只打印这一步将要做的事。检查不符合就停下，不做后面的事。它不改启动参数、自动登录和 `/etc/kcpassword`，也不重启平板。它接受 26C5035r 和 26C91。

`fvtest` 的密码随机生成，保存在只有 root 能读的 `/private/var/root/opd-aks-fv-check`，不打印。

准备：先更新 `opd-unlockd`，再换内核。脚本会确认安装的 `opd-unlockd` 认识 `kern.opd2515_aks_fv`，并且正在运行的就是这个文件。确认 SSH 和串口都能取得 root。

1. **关闭状态**：启动参数加 `aks-fv=0`。
   ```bash
   sudo bash aks-fv-check.sh preflight --run
   sudo bash aks-fv-check.sh backup --run
   ```
2. **新建账户**：去掉 `aks-fv=0` 重启，运行 `create`。它新建管理员 `fvtest`，确认取得凭据，并核对正确、错误和空密码。
3. **改密和等待**：运行 `change-password`，再运行 `lockout`。`lockout` 等待期间，主账户应能正常解锁。
4. **重启**：重启后运行 `after-reboot`。
5. **弹窗**：在终端里运行 `set-password`，给 `fvtest` 设置一个你知道的密码。登录 `fvtest`，对一个可信的 app 点「仍要打开」。先输错一次，应被拒绝；再输对，应通过。
6. **回退演练**：加上 `aks-fv=0` 重启，运行 `rollback-check`。确认主账户的自动登录和手动登录不变。
7. **收尾**：去掉 `aks-fv=0` 重启，运行 `untag`。`fvtest` 是唯一有凭据的账户时，`delete` 会拒绝删除它；运行 `demote` 取消管理员权限，保留账户。另一个账户取得凭据之后再运行 `delete`。

任何一步异常：加上 `aks-fv=0` 重启，用主账户登录。`fvtest` 没有标记时手动补上。仍不能登录就用 `/private/var/root/opd-aks-fv-check/backup-<时间>` 恢复 `dslocal`。备份含有密码哈希和钥匙串，不要复制到别处，用完删除。

主账户在第 6 步通过、并且单独确认之前不要去掉标记。

## 八、主账户取得凭据

数据卷上已经有 `fvtest` 的登录记录，主账户不会自动取得凭据（见第六节）。脚本是 `tools/tablet/aks-main-enable.sh`，用法和 `aks-fv-check.sh` 相同，每次一步，不加 `--run` 只打印。它不读取、不保存、不传递任何密码，不改自动登录和 `/etc/kcpassword`，不动主账户的密码哈希，也不重启平板。只有 `rollback-fv`、`undo-rollback-fv` 两步改启动参数。

### 首选：用 `fvtest` 授权

这是 Apple 支持的做法：已有凭据的管理员授权，给另一个账户加凭据。用户在平板上一共输入 4 次密码：给 `fvtest` 设的新密码 2 次，主账户密码 1 次，`fvtest` 的新密码 1 次。不用重启。

1. `aks-main-enable.sh backup --run`；再 `aks-fv-check.sh backup --run`，刷新它保存的账户快照。
2. 用户在平板的「终端」里运行 `sudo bash aks-fv-check.sh untag --run`（去掉 `fvtest` 的标记，脚本用它保存的随机密码核对），再运行 `sudo bash aks-fv-check.sh set-password --run`，给 `fvtest` 设一个自己知道、和主账户不同的密码，输两次。
3. `aks-main-enable.sh untag-main --run`：去掉主账户的标记。卷上已有 `fvtest` 的记录，所以什么都不会自动发生。这一步之后 `aks-fv-check.sh` 的大多数步骤会停下，因为主账户没有标记也没有凭据；所以第 2 步要在它之前做。
4. `aks-main-enable.sh grant-main --run` 检查状态并打印命令。用户在平板的终端里运行：
   ```bash
   sysadminctl -secureTokenOn <主账户> -password - -adminUser fvtest -adminPassword -
   ```
   它要两个密码，提示里写着账户名。终端里输入密码时屏幕上什么都不显示（没有圆点），用屏幕键盘输完按回车。密码不对时 `sysadminctl` 报错退出，什么都不改。
5. `aks-main-enable.sh confirm-main --run`：主账户的 SecureToken 为 ENABLED，卷上有它的记录。
6. `aks-fv-check.sh backup --run`，然后 `aks-fv-check.sh delete --run` 删除 `fvtest`；最后 `aks-main-enable.sh finish --run`。

真机上还没验证过的地方：用户授权给第二个账户加凭据的路径（`fvtest` 是在新建账户时取得凭据的）。

### 备选：删除 `fvtest`，主账户成为第一个凭据账户

首选做法被拒绝、又查不出原因时用。`retire-fvtest` 把 `fvtest` 的账户记录、个人文件夹和管理员身份保存到 `/private/var/root/opd-aks-main`，删除账户，再调用 `SecureTokenPurgeOrphaned` 清掉它的记录。卷上变为 0 条记录后运行 `untag-main`，重启；主账户下一次用密码登录（包括自动登录）时取得凭据，然后 `confirm-main`、`finish`。不用任何密码，但要多重启一次。

它依赖第六节最后一条没有验证过的推断。平板上 `fvtest` 记录的 `APFSCryptoUserType` 是 `Unknown`（正常的记录是 `Local Open Directory User`），清理可能不处理它；清不掉时脚本停下，运行 `restore-fvtest` 再重启，`fvtest` 带着标记回来。

### 回退

主账户的密码哈希全程不变，所以普通登录和自动登录一直按原来的密码工作。

| 出问题的地方 | 怎样恢复 |
|---|---|
| `sysadminctl -secureTokenOn` 报错 | 什么都没改。不再继续时运行 `restore-main`：主账户这时没有凭据，补标记一定成功 |
| `retire-fvtest` 删除被拒绝 | 脚本恢复 `fvtest` 的管理员身份并核对后停下；没恢复成功时会打印手动命令 |
| 删掉了 `fvtest`，记录没有清掉 | 运行 `restore-fvtest` 再重启，`fvtest` 带着标记回来。主账户没有动过 |
| 主账户取得凭据之后出问题 | 先运行 `restore-main`，它只补标记。主账户是唯一的凭据账户时 `opendirectoryd` 可能拒绝，这时运行 `rollback-fv` 并重启 |
| 只想先关掉账户凭据 | `rollback-fv` 并重启 |

`restore-main` 的手动命令：

```bash
sudo dscl . -append /Users/<主账户> AuthenticationAuthority ';DisabledTags;SecureToken'
```

`rollback-fv` 给启动分区 `\EFI\UniXNU\unixnu.toml` 里 `macos-stable` 和 `macos-next` 两项的 `args` 末尾加上 `aks-fv=0`，原文件保存到 `/private/var/root/opd-aks-main`。写法和装内核相同：取得 `kern.opd2515.esp_rw_lease` 写入许可，挂到私有挂载点，改完读回核对，再跑 `fsck_msdos -n`。每项 `args` 不能超过 1019 字节（`scripts/prepare_esp_upgrade.py` 的 `MAX_BOOT_ARGS_BYTES`），超出就不写。重启后内核不提供凭据，`opd-unlockd` 在约 2 分钟内给主账户补上标记。升级内核时手加的启动参数会保留，`aks-fv=0` 也一样；不再需要时运行 `undo-rollback-fv` 再重启。

Boot Guard 在 Next 连续两次起不来时切到 Stable。Stable 装的是不默认提供凭据的旧内核时，效果和 `aks-fv=0` 相同。

取得凭据后，系统设置里「打开 FileVault」的按钮可以点了；平板没有 `AKSFileVaultServices`，打开会卡住，不要点。
