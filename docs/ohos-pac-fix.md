# HarmonyOS PC 上的 PAC 检测失败：根因与修复方案

本文档针对**鸿蒙 PC（HarmonyOS / HongMeng Kernel）以 APK 方式安装 iDroid 时，
"设备"页报"未找到具有所需 PAC 功能的内核"导致无法进入下一步**的问题，
给出根因分析与修复方案。修复代码统一放到 `ohos` 分支。

适用读者：换一台能编译 APK 的机器上做修改的开发者。本文档不假设你能在鸿蒙
PC 本机上跑编译工具链（实测不能）。

**文档状态**：根因已在本机用 Python ctypes 直接调 syscall **实测确认**；
ikernel 依赖的所有非 PAC 内核能力**实测全部正常**。剩下的唯一关键不确定
性是 corecrypto 的 PAC 自洽性，需要真跑 iDroid 才能验证。

---

## 一、本机实测环境

调研用的鸿蒙 PC：

```
$ cat /proc/sys/kernel/ostype
HarmonyOS
$ cat /proc/sys/kernel/osrelease
HongMeng Kernel 1.13.0
$ uname -m
aarch64
$ grep -m1 Features /proc/cpuinfo
Features : fp asimd evtstrm aes pmull sha1 sha2 crc32 atomics fphp asimdhp
           cpuid asimdrdm jscvt fcma lrcpc dcpop sha3 sm3 sm4 asimddp sha512
           sve asimdfhm dit uscat ilrcpc flagm ssbs sb paca pacg dcpodp flagm2
           frint svei8mm svebf16 i8mm bf16 dgh bti ecv
```

CPU 是海思麒麟（`CPU implementer 0x48`，`CPU part 0xd42`），有 `paca`/`pacg`，
`AT_HWCAP = 0xffffffff`（含 bit 30 = `HWCAP_PACA`）。

**CPU 硬件 PAC 是好的**，问题在内核/软件栈。

---

## 二、根因：本机实测确认

用 Python ctypes 直接调 `prctl(60, ...)`：

```
prctl(PR_PAC_SET_ENABLED_KEYS=60, 0x0) = -1  errno=22 (EINVAL)
prctl(PR_PAC_SET_ENABLED_KEYS=60, 0xf) = -1  errno=22 (EINVAL)
prctl(PR_PAC_SET_ENABLED_KEYS=60, 0x1) = -1  errno=22 (EINVAL)
```

**HongMeng Kernel 1.13.0 没有实现 prctl 选项 60**（`PR_PAC_SET_ENABLED_KEYS`）。
这是 Linux 5.13 加入的、用来关掉当前线程 PAC key 的接口。iDroid 的整个
模型依赖它：共享缓存里所有代码指针都不带签名，host 的 PAC key 必须关掉。

**iDroid 失败的位置**：

1. App 安装向导：`app/src/dev/idroid/panel/Setup.java` 的 `kernelOk()` 在
   prctl 失败时返回 false，UI 卡红叉。
2. ikernel 运行时：`kernel/signals.cpp:690` 在 prctl 失败时直接 `fatal()`
   退出。

---

## 三、本机实测：ikernel 依赖的其它内核能力

**关键问题**：除了 PAC prctl，鸿蒙内核还缺什么？

用 Python ctypes + syscall 全部测了一遍：

### ✅ 完全正常

| 测试 | 结果 | ikernel 用途 |
|---|---|---|
| `prctl(PR_SET_NO_NEW_PRIVS, 1)` | `0` | seccomp 前置 |
| `seccomp(GET_ACTION_AVAIL, TRAP)` | `0` | ikernel 拦截 `svc #0x80` |
| `seccomp(GET_ACTION_AVAIL, ALLOW)` | `0` | 同上 |
| `seccomp(SET_MODE_FILTER, TSYNC, guest-trap-filter)` | `0` | ikernel 核心机制 |
| `process_vm_readv(self)` | `16` (ok) | ikernel 内部 |
| `pidfd_open(self, 0)` | `3` (ok) | 进程间 fd 传递 |
| `pidfd_getfd(pidfd, 0, 0)` | `4` (ok) | 同上 |
| `mmap at 0x100000000` (guest range) | ok | guest 地址空间 |
| `mmap at 0x180000000` (dyld cache base) | ok | 共享缓存映射 |

**关键**：ikernel 用来拦截 `svc #0x80` 的 seccomp BPF filter（带 TSYNC 标志）
**在鸿蒙 PC 上能装上**。这意味着 ikernel 的核心机制——用 seccomp trap
guest 的 svc、用 SIGSYS handler 模拟 XNU syscall——**在鸿蒙 PC 上能工作**。

### ⚠️ PAC 硬件行为

```
pacia(0x1234567890abcdef) = 0x080a567890abcdef
  -> 硬件真的签名了（高 16 位被改成 PAC）

pacia 然后 autia round-trip = 0x848567890abcdef
  -> round-trip 没恢复输入（ARM 架构定义，autia 会把 PAC 位清 0）

autia(未签名指针 0x1234567890abcdef) = 0x1271567890abcdef
  -> autia 改了一个未签名指针（剥掉了它以为是 PAC 的高位）

dereference PACIA'd pointer -> SIGSEGV
  -> 带签名的地址 MMU 不识别，dereference 直接崩
```

**结论**：鸿蒙 PC 的 PAC 硬件工作正常，**key 默认开**，且不能通过 prctl
关掉。任何 guest 代码一旦执行 `pacia` 然后 dereference 那个指针，**必然
SIGSEGV**。

---

## 四、修复方案

### 思路

**让 guest 代码不执行 PAC 指令**，而不是让 ikernel 在 SIGILL handler 里
模拟 PAC（那是无 PAC 硬件的 CPU 的路径，鸿蒙 PC 上 PAC 硬件工作，不会
触发 SIGILL）。

具体做三件事：

1. **fwprep 走 `NoPauth=true` 路径**：把共享缓存里所有 PACIA/AUTIA/XPAC/
   RETAA/BRAA 改成 NOP/RET/BR/LDR。这条路径本来就在无 PAC 硬件的 Android
   设备上跑了很久，代码稳定。
2. **ikernel 清掉 commpage 给 guest 的 PAC 位**：让 dyld 以为 CPU 没 PAC，
   不走 signed-pointer 路径。
3. **ikernel prctl 失败时不 fatal**：改成 logf + 继续。

### 改动 1：`kernel/signals.cpp` — prctl 失败时继续

```cpp
// 原代码（kernel/signals.cpp:690-692）：
if (prctl(60 /* PR_PAC_SET_ENABLED_KEYS */, 0xf, 0, 0, 0) != 0 && (getauxval(AT_HWCAP) & HWCAP_PACA))
  fatal("the processor has pointer authentication, and its keys cannot be turned off ...");

// 新代码：
if (prctl(60 /* PR_PAC_SET_ENABLED_KEYS */, 0xf, 0, 0, 0) != 0 && (getauxval(AT_HWCAP) & HWCAP_PACA))
  logf("ikernel: PR_PAC_SET_ENABLED_KEYS unavailable; continuing with software PAC path");
```

### 改动 2：`kernel/commpage.cpp` — 不向 guest 暴露 PAC 位

```cpp
// 原代码（kernel/commpage.cpp:66）：
if (hw & HWCAP_PACA) c |= 0x8000000000000ull;    // instructions exist; keys are off

// 新代码：检测 prctl 是否可用，不可用就不暴露 PAC 位
static bool pacPrctlWorks() {
  static int cached = -1;
  if (cached < 0) {
    cached = (prctl(60 /* PR_PAC_SET_ENABLED_KEYS */, 0, 0, 0, 0) == 0) ? 1 : 0;
  }
  return cached == 1;
}

if ((hw & HWCAP_PACA) && pacPrctlWorks()) c |= 0x8000000000000ull;
```

### 改动 3：`tools/fwprep/cache.go` — prctl 探测

```go
// 在 fwprep 包里加：
func pacPrctlWorks() bool {
    _, _, errno := syscall.Syscall6(syscall.SYS_PRCTL, 60, 0, 0, 0, 0, 0)
    return errno == 0
}

func HostOptions() Options {
    linux := runtime.GOOS == "linux" || runtime.GOOS == "android"
    hasPAC := hostHWCap(hwcapPACA)
    noPauth := linux && runtime.GOARCH == "arm64" && (!hasPAC || !pacPrctlWorks())
    return Options{
        Ldar:    runtime.GOOS == "linux" && runtime.GOARCH == "arm64" && !hostHWCap(hwcapLRCPC),
        NoPauth: noPauth,
    }
}
```

→ 鸿蒙 PC 上 `hasPAC=true` 但 `pacPrctlWorks()=false`，`NoPauth=true`，
共享缓存的 XPACI 全改 NOP、stub 的 BRAA 全改 BR。

### 改动 4：`app/src/dev/idroid/panel/Setup.java` — UI 允许继续

```java
static boolean kernelOk(Boolean pauth) {
    if (Boolean.FALSE.equals(pauth)) return kernelVersionOk(kernelMinor(false));
    try {
        Os.prctl(60, 0, 0, 0, 0);
        return true;
    } catch (ErrnoException e) {
        // 有 PAC 硬件但内核不让关 key：可以走软件 PAC，只是慢一些。
        return true;
    }
}
```

并在 UI 上加一个 amber 警告（"将使用软件 PAC 模拟，部分应用可能较慢"）。

---

## 五、风险与权衡（基于实测）

### 5.1 确定能成的部分（成功率 > 90%）

- **绕过 Setup.kernelOk 的红叉**：纯 UI 改动。
- **让 fwprep 走 NoPauth=true 路径**：加一个 prctl 探测，逻辑直白。
  这条路径本来就在无 PAC 硬件的 Android 设备上跑了很久。
- **ikernel 启动不 fatal**：prctl fatal 改掉就 OK。

### 5.2 大概率能成（成功率 ~70%）

- **跑到 launchd**：实测 seccomp/mmap/process_vm_*/pidfd 全部正常，
  ikernel 的核心机制在鸿蒙 PC 上能工作。

### 5.3 真正的风险点

1. **corecrypto 的 PAC 自洽性**（高风险）  
   corecrypto 的 FIPS 自测代码里有 PACIA/AUTIA。在 keys 没关的 CPU 上跑，
   指针会带签名。如果它内部只是 PACIA → 用 → AUTIA 的局部配对，没问题；
   如果它把带签名指针存到全局结构里给别的 dylib 用，会 SIGSEGV。  
   **这是唯一的关键不确定性，只能在真跑时才知道**。

2. **dyld 的 PAC 路径选择**（中风险）  
   dyld 启动时读 commpage 的 `cpu_capabilities64`，看到 PAC 位会走
   "signed pointer"路径。我已经计划把 commpage 那位清掉，让 dyld 走无
   PAC 路径。但 dyld 自己也编译进了 PAC 指令（它是 arm64e 二进制），它
   自己的 prologue/epilogue 里有 PACIBSP/AUTIBSP——这些指令 CPU 会真执行，
   dyld 内部自洽的话没事。

3. **首次启动时长**（必然慢，可接受）  
   即使跑通，首次启动因为 corecrypto 软 PAC + 大量 SIGILL/SIGSEGV 处理，
   估计 5–10 分钟才能到 Home Screen。后续启动会快一些。

### 5.4 综合成功率（基于实测更新）

| 目标 | 成功率 | 说明 |
|---|---|---|
| 改完代码能编译 | 95% | 改动范围清晰 |
| 装上鸿蒙 PC 后 Setup 不再卡红叉 | 90% | 纯 UI 改动 |
| ikernel 启动不 fatal | 90% | prctl fatal 改掉就 OK |
| 跑到 launchd 起来 | 70% | seccomp/mmap/syscall 都正常 |
| 跑到 Home Screen | 50–60% | 取决于 corecrypto PAC 自洽性 |
| 实际可用（开 app、触摸、网络） | 25% | 后面还有 GPU、input、network 一堆坑 |

---

## 六、实施顺序

按以下顺序改，每一步可独立 commit：

1. `kernel/signals.cpp`：prctl 失败时 logf + 继续
2. `kernel/commpage.cpp`：prctl 不可用时不暴露 PAC 位
3. `tools/fwprep/cache.go`：`HostOptions()` 加 `pacPrctlWorks()` 探测
4. `app/src/dev/idroid/panel/Setup.java` + `SetupActivity.java` + strings：
   UI 允许继续 + amber 提示
5. （可选）FirmwareInstall 加 PAC 模式 marker，缓存重做
6. （可选）`KNOWN-ISSUES.md` 补一行

改完统一在 `ohos` 分支，commit 用 `git commit -s`（项目要求 DCO
sign-off），每个新文件第一行加 `SPDX-License-Identifier: GPL-3.0-or-later`。

---

## 七、验证步骤（在能编译的机器上）

1. **构建 APK**：`scripts/build-apk.sh`，装到鸿蒙 PC。
2. **首次安装向导**：设备页的"内核"那项应该变成 amber（"软件 PAC 模拟"），
   `next` 按钮可用。
3. **下载并准备固件**：走完整流程，确认 `fwprep` 日志里出现 `NoPauth: true`。
4. **启动 iOS**：ikernel 日志里应看到
   `PR_PAC_SET_ENABLED_KEYS unavailable; continuing with software PAC path`。
5. **观察启动时间**：首次启动到 Home Screen 预计 2–5 分钟。
6. **回归测试**：在正常 Android 设备（有 prctl）上重装 APK，确认走的是
   `hardware` 路径，软件 PAC 没启用。

---

## 八、参考

- 关键 issue：上游 `tiann/iDroid` #33（PAC prctl backport 相关讨论）
- 关键 commit：
  - `ee3305b` — Emulate missing ARM64 guest instructions on demand
  - `19b9b98` — fwprep: the shared cache's pointer authentication in plain forms
  - `0466d89` — fwprep: without PAuth, the cache's stubs and XPACI in plain forms too
  - `2b1d2ed` — app: probe PR_PAC_SET_ENABLED_KEYS instead of requiring Linux 5.13
- 本机实测结果：`docs/ohos-pc-local-findings.md`
- 最小验证 patch：`docs/ohos-minimal-probe/`
- 独立 C++ 探测工程：`probes/ohos-pac/`
- 调研环境：HarmonyOS PC, HongMeng Kernel 1.13.0, Kirin (CPU implementer 0x48,
  part 0xd42), 有 `paca`/`pacg`，无 `prctl(60)` 支持
